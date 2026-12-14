# Vulkan Deferred 的 GIBS 单次漫反射

这次实现以 SIGGRAPH 2021《Global Illumination Based on Surfels》为准，重做了相机中心网格、径向深度和射线预算及排序。页码以课程 PDF 封面为第 1 页。讲义给出了这三项机制和流程，未给出网格尺寸、精确坐标映射、矩累积系数或配额取整等工程参数。下文给出本实现采用的公式与代码位置。 [课程与讲义](https://www.realtimerendering.com/advances/s2021/index.html#global-illumination-based-on-surfels) · [上一版实现](https://github.com/iqifa/Tsundere/blob/a2a33bc9db65bbbb15a2b43ee8212d72299e4be6/doc/SurfelGI-Implementation.md)

## 1. 相机中心均匀格与六个主轴梯形格

均匀格适用于 Pica Pica 小场景。到大场景后，远处维持相同屏幕尺寸所需的世界半径变大。单一格宽若随远处半径增大，近处每格就会堆积更多无关 surfel。讲义将相机附近保留为均匀立方格，沿正负三个主轴接六个截锥体，径向切片随距离变厚，横截面也随距离放大。渲染时一个接收点只定位它所在的一格。 [第 30–34 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=30) · [第 35–40 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=35) · [网格坐标和线性寻址 L67](../res/shaders/include/SurfelGrid.glsl#L67)

设 $x=p-c$ 是点相对相机中心 $c$ 的坐标，中心格边长 $h=0.16$，每轴 $N=16$ 格，中心立方体半边长 $H=Nh/2=1.28$。取 $d=\max_i |x_i|$。若 $d<H$，中心格坐标为 $\lfloor(x+H)/h\rfloor$。其余点按绝对值最大坐标轴与符号选面。若 $a,b$ 是该面的两条切向坐标，梯形区的格坐标为

$$
u=\left\lfloor\frac{N}{2}\left(1+\frac{x_a}{d}\right)\right\rfloor,\qquad
v=\left\lfloor\frac{N}{2}\left(1+\frac{x_b}{d}\right)\right\rfloor,\qquad
k=\left\lfloor\frac{\log(d/H)}{\log g}\right\rfloor,\qquad
g=1+2/N=1.125 .
$$

角格索引夹到 $[0,N-1]$，每面有 96 层。第 $k$ 层深度边界是 $Hg^k$、$Hg^{k+1}$，层厚为 $Hg^k(g-1)$。中心区与外围第一层的厚度和交界面格宽都为 $h$。例如沿正 X 轴从相机中心走到 $x=(1.30,0.04,0.04)$，该点位于正 X 面第 0 层，径向区间为 $[1.28,1.44]$，角格为 $(8,8)$。第 1 层厚度变为 $0.18$。随着相机移动，相同世界点会重新求格坐标。 [第 36–38 页原图](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=36) · [网格坐标和线性寻址 L67](../res/shaders/include/SurfelGrid.glsl#L67)

每帧用新的投影尺寸更新存量 surfel 的半径，再重建格索引。透视下每像素约为 $q=2z_v/(H_{\mathrm{px}}|P_{yy}|)$，正交下 $q=2/(H_{\mathrm{px}}|P_{yy}|)$。半径为

$$
r=\min\left(\max(12q,0.0125),\;0.45h\max(1,d/H)\right).
$$

投影缩小时，原 surfel 缩小，缺口可生成新 surfel。投影放大后，半径超过历史最小值的 1.2 倍时，代码会检查其中心及圆周内的八个位置是否已由保留记录覆盖，并在覆盖充分时回收。每帧仍做 $16\times16$ 低覆盖候选搜索。候选和查询使用从邻像素深度重建的几何法线。 [第 17 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=17) · [第 23–24 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=23) · [重建几何表面 L106](../res/shaders/SurfelGI.shader#L106) · [投影半径 L130](../res/shaders/SurfelGI.shader#L130) · [过密与池压力回收 L290](../res/shaders/SurfelGI.shader#L290) · [存量记录的半径更新 L708](../res/shaders/SurfelGI.shader#L708) · [16×16 缺口搜索 L382](../res/shaders/SurfelGI.shader#L382)

登记时先枚举可能相交的格，再将格的六个半空间投影到 surfel 切平面。设投影后的可行域为 $a_i\cdot y\le b_i$，从圆心寻找可行域内距离最小的点。最近点只可能是圆心、圆心到一条活动边的投影，或两条边的交点。若该距离 $\le r$，就在该格登记。相同圆盘可登记到中心区和外围，也可跨两个主轴面或两个径向切片。半径上限使圆盘最多进入 8 个中心格和每个相交外围面至多 $3\times3\times2$ 个格，最多 3 个外围面，所以每个记录预留 64 个链接。使用线性格索引，查询没有原五档世界空间哈希的链表碰撞。 [第 32–34 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=32) · [圆盘与格的半空间相交 L122](../res/shaders/include/SurfelGrid.glsl#L122) · [跨格登记 L144](../res/shaders/SurfelGI.shader#L144)

上屏取接收格的前 48 个记录做局部距离、方向与可见性加权。局部总权重 $W<1$ 时，用该格的加权平均辐照度 $\bar E_{\rm cell}$ 补上 $(1-W)\bar E_{\rm cell}$。格平均以 $1/[1+(D/r)^2]$ 加权，并对每项使用同一方向深度可见性，以免回填恢复已遮挡的能量。覆盖和 irradiance 分开输出，Deferred 用有效覆盖混合环境漫反射。 [第 40 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=40) · [局部重建与格平均回填 L325](../res/shaders/SurfelGI.shader#L325) · [Deferred 合成 L77](../res/shaders/DeferredTileLightSimple.shader#L77)

## 2. 单半球径向深度

每个 surfel 只存法线侧的一张 $4\times4$ 方向图。初始每 texel 的深度和深度平方为 $(2r,(2r)^2)$。同时追踪单次漫反射时，只有场景求交命中且距离 $d\le2r$ 的射线才写深度矩。未命中和直径外的命中不写，在全局预算里也没有专用深度射线。 [第 46–54 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=46) · [第 56–57 页单半球原图](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=56) · [单半球映射 L196](../res/shaders/SurfelGI.shader#L196) · [有效命中与矩更新 L212](../res/shaders/SurfelGI.shader#L212) · [积分与径向深度回写 L616](../res/shaders/SurfelGI.shader#L616)

方向先转到局部切线坐标 $(x,y,z)$，在 $z\ge0$ 的半球内以 $\lVert(x,y,z)\rVert_1$ 归一化，再将切向分量旋成正方形坐标。每个一阶和二阶矩以真实命中的世界距离累计，记该 texel 的有效命中数为 $n$：

$$
m_1\gets m_1+\frac{d-m_1}{n},\qquad
m_2\gets m_2+\frac{d^2-m_2}{n}.
$$

当半径缩小且该 texel 历史最大命中距离超出新直径时，该 texel 视为未观测，下一次有效命中开始重新积累。矩用世界单位保存，直径中的未观测 texel 随当前半径初始化。GPU 用饱和命中计数避免计数溢出。 [第 53–54 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=53) · [有效命中与矩更新 L212](../res/shaders/SurfelGI.shader#L212) · [直径变化与空 texel L228](../res/shaders/SurfelGI.shader#L228)

接收点按方向双线性读取两个矩，令 $\mu=m_1$、$\sigma^2=\max(0,m_2-m_1^2)$。用讲义的单侧 Chebyshev 深度权重

$$
V(t)=
\begin{cases}
1,&t\le\mu,\\
\displaystyle\frac{\sigma^2}{\sigma^2+(t-\mu)^2},&t>\mu .
\end{cases}
$$

例如 $\mu=0.40$、$\sigma^2=0.01$、$t=0.80$ 时，$V\approx0.0588$，直接使用该权重。格平均查询将比较距离限制在图实际记录的直径范围内。背半球的贡献权重为零，切平面附近留有 $0.025r$ 的数值容差。 [第 55–57 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=55) · [可见性读取与查询 L234](../res/shaders/SurfelGI.shader#L234) · [单侧 Chebyshev 公式 L6](../res/shaders/include/SurfelFilters.glsl#L6)

## 3. 双向全局预算与射线分桶

第 76–79 页用短期方差、生成后帧数和距上次贡献可见光照的帧数形成每个 surfel 的请求。先求总请求 $Q$，再按 $B/Q$ 上调或下调。这里以请求的独占前缀 $P_i$ 取整，避免每条独立四舍五入造成总量漂移：

$$
n_i=\left\lfloor\frac{B(P_i+q_i)}{Q}\right\rfloor-
    \left\lfloor\frac{BP_i}{Q}\right\rfloor \quad (Q>0).
$$

区间相接，因此 $Q>0$ 时实际分配总量恰等于 $B$，$Q=0$ 时不发射。请求 $12,2,2$，预算 8 时分成 $6,1,1$，预算 32 时分成 $24,4,4$。GPU 用浮点估计整数商，再比较完整整数乘积校正，避免 FP32 截断少一条。默认预算为每帧 32,768 条漫反射射线。命中点到光源的可见性查询另计。 [第 76–79 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=76) · [第 78 页双向配置](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=78) · [每个 surfel 的请求 L500](../res/shaders/SurfelGI.shader#L500) · [双向实际配额 L528](../res/shaders/SurfelGI.shader#L528) · [整数前缀取整 L26](../res/shaders/include/SurfelFilters.glsl#L26)

第 123–126 页用 12 位空间键和 4 位方向键排序以提高射线遍历的局部性。这里将格坐标展平为 $I$，用 $(I\oplus(I\gg12))\mathbin{\&}4095$ 得到空间键 $S$。世界方向进入 $4\times4$ 的八面体方向量化，得到方向键 $O$。桶号为 $(S\ll4)\,|\,O$。先统计 65,536 个桶的大小，并给每条射线记录桶内序号。两层前缀扫描产生全局起点，将射线写到「桶起点＋序号」。追踪按重排后的索引逐射线执行，结果写回原索引，每个 surfel 再按原连续区间处理辐照度及方向深度。 [第 123–126 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=123) · [空间和方向键 L44](../res/shaders/include/SurfelFilters.glsl#L44) · [计数与桶内序号 L549](../res/shaders/SurfelGI.shader#L549) · [两层扫描和 Scatter L573](../res/shaders/SurfelGI.shader#L573) · [按分桶顺序追踪 L605](../res/shaders/SurfelGI.shader#L605) · [RenderGraph 调度 L196](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L196)

## 4. 单次漫反射与估计器

这条路径保留 Vulkan Deferred 的单次漫反射范围。余弦半球 PDF 为 $p(\omega)=(n\cdot\omega)_+/\pi$，估计 $E/\pi$ 时 PDF 与余弦项抵消，从而以 $\frac1N\sum L_i$ 累积整批。每条射线只计算首次命中的灯光可见性、漫反射和自发光，不在命中处读取 surfel 间接光。阴影开关只控制主光照路径，GI 自身仍需要 Ray Query 和它的 TLAS。Surfel GI 默认关闭，启用时与 Lightmap 互斥。 [第 62 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=62) · [第 80 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=80) · [单次漫反射求交 L465](../res/shaders/SurfelGI.shader#L465) · [GI 独立硬件场景 L741](../SandBox/src/Editor_Panel/VulkanExample.cpp#L741)

MSME 保留长短期均值和方差。批内方差以 $\max(0,\operatorname{mean}(L_i^2)-\operatorname{mean}(L_i)^2)$ 计算。实际射线数 $n$ 按相对置信度 $2n/(n+4)$ 调整时间混合，完成第 76 页所示的从实际射线数到估计器的反馈。已知灯光编辑仍可在 12 帧内将时间混合提升到至少 0.45。固定池生命周期、半径、深度 UV 和整数分配用上文列出的 Tsundere 参数。 [第 74–76 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=74) · [批次置信度与时间积分 L6](../res/shaders/include/SurfelMean.glsl#L6) · [灯光编辑窗口 L157](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L157)

讲义第 179 页的上屏阶段以四分之一像素面积计算 GI，再上采样。当前在每个 $2\times2$ 像素块选取代表，最终输出分辨率与 Deferred 视口一致。上采样核按几何法线与点到平面距离剔除跨薄墙样本，找不到兼容的有效样本时直接重建该接收点。 [第 179 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=179) · [深度及法线感知上采样 L651](../res/shaders/SurfelGI.shader#L651)

## 5. GPU 验证

使用 RX 7800 XT 与 Vulkan Debug。小场景关闭主光照的 Ray Query Shadows，验证屏幕外红色反弹、移除反射体后红光清零及 Lightmap 恢复。GPU 另验证中心/梯形交界、径向切片交界、两个主轴面交界和仅包围盒相交的圆盘。读取真实队列检查每条射线出现恰好一次、桶内序号正确，读取单半球矩验证近处命中写入而远命中与 miss 不写入。 [小场景脚本](../tests/RunVulkanSurfelGITests.cmd) · [数学与格结构断言 L195](../tests/VulkanSurfelGITests.cpp#L195) · [真实分桶与深度验证 L39](../tests/shaders/SurfelGIReadback.shader#L39)

小场景通过。关闭 GI 时红光为 0。打开后 Deferred RGB 为 0.5916／0.0249／0.0125，覆盖 100.0%。移除反射体后红光为 0，关闭 GI 后绿色 Lightmap 恢复到 1。该次真实 GPU 帧请求 1,696 条，实际向上分配并重排 8,192 条，近遮挡体写入了 362 个方向格。

Sponza 使用 1600×900、原薄墙夹具和原相机路径。GI 开关各采 60 帧，切换顺序和计时范围沿用 [Sponza 测试条件](SurfelGI-Sponza-Validation.md#测试条件)。本实现使用默认 32,768 条照明射线预算。旧数据来自 [上一版运行记录](https://github.com/iqifa/Tsundere/blob/a2a33bc9db65bbbb15a2b43ee8212d72299e4be6/doc/SurfelGI-Implementation.md#6-sponza-%E5%AF%B9%E7%85%A7%E9%AA%8C%E8%AF%81)。 [本次测试脚本](../tests/RunVulkanSurfelGISponza.cmd) · [Sponza 薄墙验收 L447](../tests/VulkanSurfelGISponza.cpp#L447)

| 指标 | 上一版 a2a33bc | 本次 |
| --- | ---: | ---: |
| 2 cm 薄墙暗侧／亮侧红光均值 | 0.0% | 0.0% |
| 薄墙暗侧最低覆盖置信度 | 100.0% | 100.0% |
| 移动时同一表面亮度相对误差中位数 | 2.0% | 4.2% |
| 移动时同一表面亮度相对误差 P95 | 15.4% | 54.0% |
| 移动期间最低有效覆盖率 | 98.7% | 99.6% |
| 灯光翻倍后进入稳态 ±10% 并持续 8 帧的首帧 | 第 25 帧 | 第 33 帧 |
| GI 关闭，渲染图 GPU 中位数／P95 | 1.63／1.88 ms | 1.61／1.72 ms |
| GI 开启，渲染图 GPU 中位数／P95 | 5.81／6.95 ms | 7.65／8.58 ms |
| SurfelGI Pass GPU 中位数／P95 | 4.08／4.70 ms | 5.94／6.14 ms |

薄墙夹具亮侧红光均值为 0.898709，暗侧单探针最大值为 0.000000。移动统计包含 16,557 次共同可见探针读数。
关灯后第 12 帧的有效间接亮度为 0.000279，等于翻倍稳态亮度的 0.08%。
本次在同一镜头下开启 GI 使渲染图 GPU 中位数增加 6.04 ms。
GPU 逐帧记录由脚本写入 `build/surfel-gi-tests/sponza.csv`。
