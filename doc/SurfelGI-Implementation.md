# Vulkan Deferred 的 GIBS 单次漫反射

## 范围

此版按 [Issue #5](https://github.com/iqifa/Tsundere/issues/5) 处理单次漫反射路径。命中点求自发光和可见直接漫反射，射线不读取第二次间接光。Surfel GI 默认关闭，激活时暂停应用烘焙 Lightmap，并独立于主光照的 Ray Query Shadows 开关。讲义页码以 PDF 封面为第 1 页。 [SIGGRAPH 2021 课程](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=1) · [路径与反弹，第 62、80 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=62) · [单次反射与 reservoir L672](../res/shaders/include/SurfelGIImpl.glsl#L672)

## 1. 网格、生成和回收

设 $p$ 为世界位置，$c$ 为相机位置，中心格宽 $h=0.16$。以 $c_g=h\,\mathrm{round}(c/h)$ 为网格原点，计算 $x=p-c_g$。中心是 $32^3$ 均匀格，半边长 $H=2.56$。若 $d=\max_i|x_i|\ge H$，用绝对值最大的轴及符号选外面之一。两个切向坐标 $x_a,x_b$ 与切片序号分别为

$$
u=\left\lfloor 16(1+x_a/d)\right\rfloor,\quad
v=\left\lfloor 16(1+x_b/d)\right\rfloor,\quad
k=\left\lfloor\log_{1.0625}(d/H)\right\rfloor.
$$

角格坐标钳到 $[0,31]$，每个面有 192 个切片。第 $k$ 层的范围为 $[H(1.0625)^k,H(1.0625)^{k+1}]$。例如 $x=(2.60,0.04,0.04)$ 落在正 X 面第一层的 $(16,16)$。存量半径每帧按真实相机的投影尺寸重新计算，再用当前格宽限制圆盘的最大跨格数。中心与外围、角面及径向层之间仍做精确的圆盘与六个半空间相交。 [第 23–24、30–40 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=30) · [网格寻址 L67](../res/shaders/include/SurfelGrid.glsl#L67) · [圆盘与格相交 L155](../res/shaders/include/SurfelGrid.glsl#L155)

GPU 先统计每个活跃格的成员数 $C_i$，扫描得到独占前缀 $O_i=\sum_{j<i}C_j$，再把 surfel ID 写入 `[O_i, O_i+C_i)`。登记阶段保留每个 surfel 最多 64 个格槽的暂存并显式检查上界。查询遍历紧凑成员区间。64 线程扫描由块、超块两级组成，间接派发由实际活跃格产生，空格不参与扫描。 [第 32–40 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=32) · [登记上界 L276](../res/shaders/include/SurfelGIImpl.glsl#L276) · [紧凑扫描与 scatter L864](../res/shaders/include/SurfelGIImpl.glsl#L864) · [管线与间接派发 L306](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L306)

上屏与 Gap 共用一个四分之一面积 dispatch。每个 $16\times16$ 全分辨率块由一个 $8\times8$ 工作组处理。代表像素的着色收集直接提供几何覆盖，代表像素未覆盖几何时，再检查其余三个像素以拾取细小表面。块内归约选择最低覆盖点，次帧重投影确认表面还存在后生成。每个通过验证的新 surfel 最多追加一条实例锚点短射线，该射线与灯光可见性查询都不计入照明射线预算。池压力、距上次贡献的时间和距离控制休眠记录的回收概率，单格占用和半径增长控制过密区域的回收。种子随帧变化，位于视锥内或最近八帧上屏的记录只在明显放大或池压下的高密度区域参与低概率剪枝。槽位没有永久豁免，也没有九点重查。 [第 17、25–29、179 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=17) · [共用覆盖收集与 Gap L570](../res/shaders/include/SurfelGIImpl.glsl#L570) · [生成与重投影 L619](../res/shaders/include/SurfelGIImpl.glsl#L619) · [概率回收 L399](../res/shaders/include/SurfelGIImpl.glsl#L399)

## 2. 单半球方向深度与格平均

每个 surfel 只有一张 $4\times4$ 的正半球深度矩图，放在 1024×512 的 RG16F 图集。硬件以双线性读取两个矩，坐标钳在该 tile 内侧 texel 的中心之间。硬件缺少 RG16F 存储或线性过滤时，以 RGBA16F 存储同样的两个矩。每个 tile 按二次幂世界尺度 $S$ 归一化。尺度有迟滞，跨出可表示范围时该 tile 重建。未见遮挡时填 $(1,1)$，它表示不小于直径的空深度。

命中直径内的距离先建立遮挡记录，后续用指数平均 $m'=(1-\alpha)m+\alpha(z,z^2)$ 更新。已有记录遇到远命中或 miss 时，以 $z=2r/S$、较小增益 $\alpha=0.10$ 释放遮挡。近命中增益为 $0.20$。远样本不在空方向上生成遮挡。接收点用 $t=\min(D,2r)/S$。当 $t\le m_1$，可见性为 1，否则

$$
V(t)=\frac{\sigma^2}{\sigma^2+(t-m_1)^2},\qquad
\sigma^2=\max(0,m_2-m_1^2).
$$

例如原来某方向的近遮挡是 $0.2S$，连续的远样本会把均值往直径移，遮挡体移开后旧阴影可以衰减。讲义第 49 页展示直径内命中更新。远样本释放、FP16 尺度和增益是本实现的动态扩展。 [第 46–57 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=46) · [方向矩更新 L362](../res/shaders/include/SurfelGIImpl.glsl#L362) · [硬件线性过滤与可见性 L381](../res/shaders/include/SurfelGIImpl.glsl#L381)

光照先按接收距离、方向和可见性收集最多 48 个正局部权重的记录。局部径向权重为 $1-\operatorname{smoothstep}(0.35,1,D/r)$，将其按单位圆盘平均 $0.47675$ 归一化用于光照混合，生成用的几何覆盖采用原始权重。对共面、无遮挡记录的近均匀格，GPU 聚合按面积与置信度加权的格平均，重建时用预存值填补 $1-W$。对混合格采用同一遍收集中最多 48 个合格回填候选。此时格平均为 $\sum_i w_i V_i E_i/\sum_i w_i V_i$，分子和分母使用相同可见性。硬件图集与几何法线均跨重建阶段复用。Deferred 的环境漫反射与 surfel 漫反射都乘材质 AO 及 SSAO/GTAO 合成项，直接光和镜面沿用各自路径。 [第 40、55 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=40) · [预聚合格均值 L435](../res/shaders/include/SurfelGIImpl.glsl#L435) · [局部重建和受限回填 L487](../res/shaders/include/SurfelGIImpl.glsl#L487) · [IBL 与 Surfel 的 AO L187](../res/shaders/include/DeferredShading.glsl#L187)

## 3. 单次射线、方向引导和预算

引导表按方位角 $\phi$ 与法线余弦 $z=\cos\theta$ 分成 $6\times6$ 个等立体角分区，每格固体角是 $2\pi/36$。相对 RGB 用每通道 8 位保存，共用半精度尺度。每帧追踪后用未乘 PDF 权重的入射辐亮度更新表，再按亮度积累 CDF。混合权重随样本数从 0 提到至多 0.5。已知灯光编辑期间先留余弦采样给新分布积累观测。

$$
p=(1-\lambda)\frac{z}{\pi}+\lambda\frac{P(\text{bin})}{2\pi/36},\qquad
\frac{E}{\pi}\approx\frac1N\sum_i\frac{L_i\,z_i}{\pi\,p(\omega_i)}.
$$

例如亮窗集中到少数角格时，CDF 会更多地选中这些角格，而 PDF 分母保持估计器正确缩放。发射点在切平面圆盘内均匀抖动，半径取 $\min(0.25r,0.01)$。用于写深度的近处命中方向以圆盘**中心**重建。生成时保存方向、PDF、起点偏移，分桶、求交和积分复用同一条射线数据。 [第 80–110 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=80) · [方向混合 PDF L783](../res/shaders/include/SurfelGIImpl.glsl#L783) · [生成和缓存射线 L825](../res/shaders/include/SurfelGIImpl.glsl#L825) · [引导表与 CDF L972](../res/shaders/include/SurfelGIImpl.glsl#L972)

命中点沿用第 141–145 页的候选 reservoir。候选数 $N=\min(8,M)$，$M$ 为灯数。按未遮挡漫反射亮度 $w_i$ 抽一个赢家，只对赢家做可见性查询，赢家贡献乘 $(M/N)\sum_i w_i/w_\star$。仍只有一次漫反射。时间均值前按空间兼容性共享同帧辐照度，位置、法线和双向径向深度决定邻居权重。使用实际有效样本数 $n_{\rm eff}=(\sum n_i k_i)^2/\sum n_i k_i^2$ 提供 MSME 批次置信度。 [第 74–78、116–122、141–145 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=116) · [单次反射与 reservoir L672](../res/shaders/include/SurfelGIImpl.glsl#L672) · [空间共享与时间估计 L1048](../res/shaders/include/SurfelGIImpl.glsl#L1048)

每条可见记录的请求范围为 1–24 条，生成和灯光变化时优先更新。空间共享用到的邻居也会更新最近贡献时间。该反馈由真实上屏记录发起，避免贡献经链式传播而长期保活。设总请求 $Q$，条目的独占前缀 $P_i$，请求 $q_i$，预算 $B$。GPU 配额仍双向调整：

$$
n_i=\left\lfloor\frac{B(P_i+q_i)}Q\right\rfloor-\left\lfloor\frac{BP_i}Q\right\rfloor.
$$

例如请求 $(12,2,2)$、预算 32 时分 $(24,4,4)$，预算 8 时分 $(6,1,1)$。空间键使用中心区粗格 Morton 编码，六面使用各自的粗角格和切片带，保留讲义的 12 位空间键和 4 位方向键。射线生成、重排、追踪由 GPU 计算间接派发范围。建格与统计、Vulkan Ray Query、屏幕重建使用三个独立计算管线。 [第 76–79、123–126 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=123) · [自适应请求 L730](../res/shaders/include/SurfelGIImpl.glsl#L730) · [粗空间键 L98](../res/shaders/include/SurfelGrid.glsl#L98) · [管线与间接派发 L306](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L306)

## 4. 实例跟随

创建时用短射线把 G-buffer 样本绑定到 TLAS 实例、三角形和重心坐标 $(u,v)$。重建位置用 $p=A+u(B-A)+v(C-A)$，法线由变换后的两条边叉乘得到。CPU 在 TLAS 重排时按实体标识与 BLAS 键重映射，几何同拓扑 refit 可保留三角形关联。发生位移的记录重置自身光照、深度和引导估计。删除或无法匹配的几何只回收相关记录。 [第 18–20、29 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=18) · [重心锚点 L144](../res/shaders/include/SurfelGIImpl.glsl#L144) · [实例重映射 L386](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L386)

本次范围保持不透明、单次漫反射。后端的材质与 Ray Query 路径仍使用强制不透明实例，alpha-test 需要独立的材质覆盖和候选确认支持。粗糙镜面、多次弹射与体积/半透明留在该范围之外。已知光照变化仍触发 12 帧编辑窗口，基础 MSME 的反应参数保持区分。

## 5. 验证

使用同一 RX 7800 XT、Vulkan Debug、1600×900、32,768 条照明射线，保留相同场景、镜头、光源和时间戳范围。GI 开关各取 60 帧。基线是 [fc8c0e6 的同测记录](https://github.com/iqifa/Tsundere/blob/fc8c0e643453e463429f165b57d7af4386324bed/doc/SurfelGI-Implementation.md#5-sponza-回归定位与-gpu-验证)。

| Sponza 指标 | fc8c0e6 | 本次 |
| --- | ---: | ---: |
| 移动亮度误差中位数／P95 | 1.1%／11.1% | 1.0%／13.4% |
| 移动最低有效覆盖 | 100.0% | 99.8% |
| 改灯进入稳态 ±10% 且连续 8 帧 | 第 3 帧 | 第 3 帧 |
| 关灯 12 帧残留相对翻倍稳态 | 0.08% | 0.08% |
| GI 关闭，整图 GPU 中位数／P95 | 1.59／1.74 ms | 1.59／1.71 ms |
| GI 开启，整图 GPU 中位数／P95 | 6.28／6.93 ms | 3.88／4.14 ms |
| SurfelGI Pass GPU 中位数／P95 | 4.64／5.14 ms | 2.25／2.44 ms |
| 薄墙暗侧／亮侧，暗侧最低覆盖 | 0.0%／100.0% | 0.0%／100.0% |

建格与生成、配额与分桶、追踪与积分、重建、上采样的 GPU 中位数分别为 0.321、0.049、0.678、0.893、0.277 ms。本次移动 P95 高于前版的 11.1%。同一中间版分别关掉吸附、圆盘起点抖动和引导后，P95 为 19.5%、21.1%、20.2%。关闭格均值缓存得到 20.1%，仅停概率回收得到 14.1%。回收是本轮找到的主要额外波动来源，提交版对视锥内或近期上屏记录，只在明显放大或高密度池压时做低概率回收。

GPU 常驻资源净增约 35 MiB，主要用于注册暂存和显示格平均、方向引导及缓存射线。深度由 8 MiB 的 SSBO 换为约 2.125 MiB 的 RG16F 图集与尺度表。

小场景覆盖 AO 合成、关主光追阴影时的屏幕外红色反弹、Lightmap 恢复、GPU 分桶排列、近命中方向深度与实例平移。诊断帧请求 4,139 条，实际重排 8,192 条，其中 8,028 条使用混合 PDF。近处遮挡写入 172 个方向格，Rigid Transform 后 GPU 读回 787 个跟随接收面且保有历史身份的锚点。 [小场景脚本](../tests/RunVulkanSurfelGITests.cmd) · [Sponza 脚本](../tests/RunVulkanSurfelGISponza.cmd)

## 6. 调试视图

编辑器视口 **Preview → Surfel GI (irradiance)** 显示辐照度，A 通道显示覆盖。**Surfel disks** 显示可见面上的实际圆盘，圆心用浅色标记。**Disk display stride** 设为 1 显示全部。使用 `tests\RunVulkanSurfelGISponza.cmd path\to\sponza.obj --capture-views` 可复现两张图。 [生成调试视图](../SandBox/src/Editor_Panel/VulkanExample.cpp) · [测试入口](../tests/VulkanSurfelGISponza.cpp)

![Sponza GI 辐照度](assets/sponza-surfel-gi.png)

![Sponza surfel 圆盘](assets/sponza-surfel-disks.png)
