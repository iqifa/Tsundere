# Vulkan Deferred Surfel GI 实现与改动原理

Surfel 是一个位于世界空间表面上的带法线采样点。Tsundere 用它跨像素、跨帧复用漫反射间接光。第一阶段接通了 Vulkan Deferred 的单次反弹、跨帧缓存和 Lightmap 互斥。第二阶段用 Sponza 测出薄墙串光和改灯时的短暂变暗，随后细分了缓存的表面层，并调整了光照历史的更新方式。以下公式对应当前分支中的实现。

## 渲染入口和数据流

`G-buffer → 放置 surfel → Ray Query 估算入射光 → 重建逐像素 GI → DeferredLight`

Surfel GI 默认关闭。启用时，渲染图在 G-buffer 之后、Deferred 基础光照之前插入 `SurfelGI`。它复用 Vulkan Ray Query 场景的 TLAS、几何、材质和光源。GI 本身就会触发完整场景更新，所以即使关闭编辑器里的 `Ray Query Shadows`，反弹点仍能查询到光源的遮挡。反弹射线遍历 TLAS，屏幕外几何也能提供反弹光。输出 `SurfelGI.Irradiance` 是一张线性 HDR RGBA16F 纹理，RGB 存归一化辐照度，A 存重建置信度。 [帧调度](../SandBox/src/Editor_Panel/VulkanExample.cpp#L737) · [RenderGraph 资源与调度](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L76)

G-buffer 提供设备深度 $d$ 和世界空间法线。设像素中心的归一化坐标为 $(u,v)$，使用本帧绘制 G-buffer 的带抖动视图投影矩阵 $VP_j$ 还原世界坐标。背景、法线无效或材质为 Unlit 的像素会跳过。

$$
q = (VP_j)^{-1}(2u-1,\;2v-1,\;d,\;1)^{\mathsf{T}},
\qquad p = q_{xyz}/\max(q_w,10^{-6}).
$$

使用同一份带抖动矩阵，可以让 surfel 放置和当前帧实际写入的深度对齐。缓存按 $p$ 的世界坐标索引，镜头移动后仍可查询先前已经建立的表面样本。 [像素读取](../res/shaders/SurfelGI.shader#L81) · [世界坐标重建](../res/shaders/include/ScreenSpaceCommon.glsl#L33)

## 1. 世界空间怎么划分

**第一阶段**使用边长 $h=0.35$ 世界单位的均匀立方格，格坐标为 $\lfloor p/h\rfloor$，逐分量取整。法线方向再按主轴和正负号分成六档。若 $a$ 是绝对值最大的法线分量对应的轴，方向档为 $b=2a+\mathbf{1}_{n_a<0}$。空间索引使着色时只需找附近格子，也让不同朝向的表面拥有不同的缓存键。

**第二阶段**保留另外两轴上的粗格，在法线主轴上改用厚度 $s=h/20=0.0175$ 的薄层。间距很小、法线相近的表面可以共享切向格，同时各自保有样本。划层时先把局部表面平面沿主轴投影到切向格的中心。这样同一斜面在一个切向格内取不同像素，仍能得到一致的层号。

设 $g=\lfloor p/h\rfloor$。令 $\delta$ 指向格中心在两个切向轴上的坐标，主轴分量取零。把表面点移到格中心的切向坐标，再沿主轴移动 $t$，让新点满足平面方程 $n\cdot(\delta+t\,e_a)=0$，其中 $e_a$ 为主轴单位向量。得到主轴坐标 $q_a$ 和层号 $\ell$。

$$
\begin{aligned}
\delta_i &= (g_i+\tfrac12)h-p_i \quad(i\ne a), &\delta_a &= 0,\\
q_a &= p_a-\frac{n\cdot\delta}{n_a}, &
\ell &= \left\lfloor\frac{q_a}{s}\right\rfloor.
\end{aligned}
$$

用 $\ell$ 替换 $g_a$ 得到最终格坐标，和方向档 $b$ 一起哈希。设缓存容量 $C=32{,}768$，用 `hash & (C - 1)` 定位对应的 GPU 槽。读取时还会核对存储的格坐标和样本年龄，重建时再按法线和距离筛选。固定容量约束内存，也意味着不同格可能争用同一个槽。缓存本体为 $32{,}768\times64$ 字节，即 2 MiB。 [方向分档、平面投影与哈希](../res/shaders/SurfelGI.shader#L47) · [缓存容量](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L185)

**算例。** 取两块法线均为 $+Z$ 的平行表面，分别位于 $z=0$ 和 $z=0.02$，选取同一切向格里的点。旧方案的 Z 格号都是 $\lfloor z/0.35\rfloor=0$。新方案的层号分别是 $\lfloor0/0.0175\rfloor=0$ 和 $\lfloor0.02/0.0175\rfloor=1$。对于法线 $n=(0.6,0,0.8)$ 的斜面，若点的 $(x,z)=(0.10,0.20)$，所在格的切向中心 $x=0.175$，投影后的 $z$ 为 $0.20-0.6(0.175-0.10)/0.8=0.14375$。同一斜面上的 $(0.16,0.155)$ 投影后也得到 $0.14375$，两点同属第 8 层。

## 2. 样本如何放置与分批更新

放置阶段把屏幕分成 4×4 像素块。每块每帧挑一个像素，偏移由块坐标的哈希和帧号决定，16 帧循环遍历块内的 16 个偏移。投到同一缓存槽的候选通过 `atomicMin` 保留最小的线性像素编号。匹配原有表面的候选继续积累样本。不同表面争用一个槽时，最近 12 帧内见过的旧样本优先保留。超过 240 帧未见的样本退出重建。

每帧在槽数组上选择一个可以回绕的窗口。设 $C$ 为容量、$U$ 为当帧更新预算，$o_t$ 为当前窗口起点。窗口内有有效候选且允许写入的槽才会追踪。

$$
\operatorname{slot}_t(i)=(o_t+i)\bmod C,\quad 0\le i<U,
\qquad o_{t+1}=(o_t+U)\bmod C.
$$

默认 $U=8192$，四帧扫过全部槽。每次实际更新发出 4 条半球射线，每条在命中后最多再发 1 条到采样灯光的可见性射线。因此默认每帧最多 32,768 条半球射线，以及最多同量的可见性射线。候选不足、射线未命中或灯光采样被拒绝时，实际数量会更少。 [放置、分批更新与回收](../res/shaders/SurfelGI.shader#L129) · [每帧预算与 Dispatch](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L12)

## 3. 单次漫反射怎么计算

在位置 $x$、法线 $n$ 的 surfel 上，入射辐照度为 $E(x)$。实现使用余弦加权的半球采样，方向 $\omega$ 的概率密度为 $p(\omega)=(n\cdot\omega)_+/\pi$，其中 $(z)_+=\max(z,0)$。实际采样时取两个独立均匀随机数 $\xi_1,\xi_2\in[0,1)$，令 $r=\sqrt{\xi_1}$、$\phi=2\pi\xi_2$，在法线的正交切向基 $(t,b)$ 上构造 $\omega=t\,r\cos\phi+b\,r\sin\phi+n\sqrt{1-\xi_1}$。余弦项和概率密度抵消，4 条射线得到的入射辐亮度均值就是对 $E/\pi$ 的估计。

$$
\begin{aligned}
E(x) &= \int_{\Omega^+} L_i(x,\omega)\,(n\cdot\omega)_+\,d\omega,\\
\widehat{E(x)/\pi}
 &= \frac{1}{4}\sum_{k=1}^{4}
     \frac{L_i(x,\omega_k)(n\cdot\omega_k)_+}{\pi\,p(\omega_k)}
  = \frac{1}{4}\sum_{k=1}^{4}L_i(x,\omega_k).
\end{aligned}
$$

若射线命中表面 $y$，先取命中正面的自发光，再从场景的 $M$ 盏灯中等概率选一盏。采样方向位于命中点的几何法线一侧，且到灯的射线无遮挡时，加上该灯在 $y$ 产生的漫反射光。系数 $M$ 抵消了只采到该灯的概率 $1/M$。射线未命中时，使用已启用的线性天空辐亮度，未启用时取零。

$$
\widehat L_i(x,\omega)=
L_e(y)+V(y,j)\,M\,L_j(y)\,(n_y\cdot\omega_j)_+
\frac{\rho_y(1-m_y)}{\pi}.
$$

$L_e$ 是命中面的自发光，$V$ 是灯光可见性，$n_y$ 是命中面的着色法线，$\omega_j$ 指向灯光采样点，$\rho_y$ 是材质底色乘以贴图颜色，$m_y$ 是金属度。$L_j$ 是 `PBRSampleLight` 返回的光源采样量，已经包含适用的距离衰减或面光源采样权重。在 $y$ 计算完局部受光后结束路径，因此这里得到的是一次漫反射反弹。

**算例。** 某 surfel 的 4 条射线分别读到红通道 $0.8$、$0.4$、$0$、$0$，该批的 $E/\pi$ 红通道是 $0.30$。若接收面的有效漫反射系数为 $0.8$，在置信度为 1 时，输出红通道为 $0.24$。缓存已经存了 $E/\pi$，接收面只需乘漫反射系数。 [余弦采样](../res/shaders/include/PathTraceCommon.glsl#L155) · [反弹估算](../res/shaders/SurfelGI.shader#L92) · [光源采样](../res/shaders/include/PBR.glsl#L134)

## 4. 如何重建逐像素光照并抑制漏光

每个有效像素会在两个切向轴上各查相邻 2 格，并在每个切向格中查相邻 2 个投影层，合计最多 8 次槽查询。对候选样本 $i$，设其位置为 $p_i$、法线为 $n_i$，目标像素与它的位移为 $\Delta_i=p-p_i$。用位移在两边法线上的投影最大值衡量平面间距 $\eta_i$。设 $S_{a,b}(x)=\operatorname{smoothstep}(a,b,x)$。

$$
\begin{aligned}
\eta_i &= \max\bigl(|\Delta_i\cdot n_i|,\ |\Delta_i\cdot n|\bigr),\\
w_i &= S_{0.85,0.99}(n\cdot n_i)
      \bigl[1-S_{0.3s,s}(\eta_i)\bigr]
      \bigl[1-S_{0.1,1.6}(\|\Delta_i\|/h)\bigr],\\
B(p) &= \frac{\sum_i w_i B_i}{\max(10^{-5},\sum_i w_i)},&
A(p) &= \max_i (w_i c_i).
\end{aligned}
$$

这里 $B_i$ 是 surfel 缓存的 $E_i/\pi$，$c_i$ 是该 surfel 的几何覆盖置信度。三个权重分别限制法线差、离开平面的距离和空间距离。输出置信度取最可信候选的加权支持。没有有效权重时，$B$ 和 $A$ 均为零，Deferred 使用环境漫反射回退。

回到间距为 $0.02$ 的平行表面。旧方案在间距达到 $0.18h=0.063$ 时才将平面间距权重压到零，所以 $0.02$ 处这一项约为 **0.96**。新方案在 $\eta_i\ge s=0.0175$ 时该项为 **0**。分层先减少缓存写入时的串样，双向平面距离再排除重建时的跨层插值。Sponza 的 2 cm 隔墙试件中，暗侧平均红光从亮侧的 **46.2% 降至 0.0%**，暗侧最低置信度仍为 **79.6%**。该结果覆盖这个试件及其测点。 [重建代码](../res/shaders/SurfelGI.shader#L171) · [Sponza 验证结果](SurfelGI-Sponza-Validation.md#画质和收敛)

合成用 $A$ 混合原有环境漫反射 $L_{\mathrm{fallback}}$ 与 surfel 漫反射。$k_d$ 是接收材质的有效漫反射系数，有 IBL 时带上原有的能量补偿。AO 权重包含在回退分量中，镜面 IBL 作为单独分量加回。高置信度时由 surfel 接管环境漫反射，避免两个漫反射来源重复累计天空光。

$$
L_{\mathrm{indirect}}
=(1-A)L_{\mathrm{fallback}}+A\,k_d B+L_{\mathrm{IBL,specular}}.
$$

例如某通道 $A=0.75$、回退漫反射为 $0.10$、surfel 漫反射为 $0.48$，合成漫反射为 $0.385$。直接光和材质自发光在 Deferred 中按各自的项参与合成。视口启用 Surfel GI 时会暂停叠加烘焙 Lightmap，因为两者都贡献漫反射间接光。 [Deferred 合成](../res/shaders/DeferredLight.shader#L85) · [IBL 漫反射与镜面](../res/shaders/include/DeferredShading.glsl#L161) · [Lightmap 绘制条件](../T_Core/src/Pipeline/Passes/DeferredLight.h#L1191)

## 5. 时间累积与改灯后的收敛

一个 surfel 每次得到 4 条射线的新均值 $\bar B$。记上次用于累积的样本数为 $N_{\mathrm{prev}}$，旧辐照度缓存为 $B_{\mathrm{prev}}$。样本数封顶 64，所以封顶前相当于对已累积样本取平均，封顶后每批以 $4/64$ 的权重更新。

$$
\begin{aligned}
N &= \min(N_{\mathrm{prev}}+4,\,64),\\
B_{\mathrm{new}} &= (1-4/N)\,B_{\mathrm{prev}}+(4/N)\,\bar B,\\
c_{\mathrm{new}} &= \min(1,\,c_{\mathrm{prev}}+4/16).
\end{aligned}
$$

例如旧值为 $0.4$、已有 12 个样本，新 4 条平均为 $0.8$，更新后是 $0.75\times0.4+0.25\times0.8=0.5$。改灯触发新光照版本时，首次轮到更新的 surfel 令 $N_{\mathrm{prev}}=0$，于是第一批新结果以权重 1 替换旧光照，表面位置和覆盖置信度可继续使用。尚未轮到更新的槽可暂时提供旧光照，满 8 帧后，仍属于旧版本的样本退出重建。几何版本变化则清空缓存，因为旧位置和法线可能已经脱离表面。

第一阶段在灯光改变时整表清空，既丢照明又丢覆盖。第二阶段把几何失效和重新照明分开。Sponza 全部灯光强度翻倍的测试中，首帧有效间接亮度从改灯前的 **15.6% 提高到 121.1%**，进入稳态 ±10% 的首帧从 **第 15 帧缩到第 4 帧**。关灯后第 12 帧读数为 0。 [版本检测](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L96) · [光照累积](../res/shaders/SurfelGI.shader#L155) · [收敛验证](SurfelGI-Sponza-Validation.md#画质和收敛)

## 6. 实测取舍

在 RX 7800 XT、1600×900 的 Deferred Sponza 测试中，开启 GI 后渲染图 GPU 中位耗时由 **1.38 ms** 增至 **2.31 ms**，SurfelGI Pass 的中位耗时为 **0.48 ms**。镜头移动时，共同可见探针的亮度相对误差中位数由 **6.4% 降到 6.1%**，P95 由 **34.1% 升到 44.1%**，最低有效覆盖率由 **94.0% 降到 91.8%**。更严格的表面筛选解决了该试件的串光，移动测试同时记录到了少部分探针仍有明显波动。 [测试条件、P95 和复现方式](SurfelGI-Sponza-Validation.md)
