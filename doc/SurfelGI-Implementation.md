# Vulkan Deferred 的 GIBS 单次漫反射

当前实现以 SIGGRAPH 2021《Global Illumination Based on Surfels》为准，采用相机中心网格、单半球径向深度、双向预算与射线分桶。页码以课程 PDF 封面为第 1 页。讲义给出了这三项机制和流程，未给出网格尺寸、精确坐标映射、矩累积系数或配额取整等工程参数。下文给出本实现采用的公式与代码位置。 [课程与讲义](https://www.realtimerendering.com/advances/s2021/index.html#global-illumination-based-on-surfels) · [上一版实现](https://github.com/iqifa/Tsundere/blob/a2a33bc9db65bbbb15a2b43ee8212d72299e4be6/doc/SurfelGI-Implementation.md)

## 1. 相机中心均匀格与六个主轴梯形格

均匀格适用于 Pica Pica 小场景。到大场景后，远处维持相同屏幕尺寸所需的世界半径变大。单一格宽若随远处半径增大，近处每格就会堆积更多无关 surfel。讲义将相机附近保留为均匀立方格，沿正负三个主轴接六个截锥体，径向切片随距离变厚，横截面也随距离放大。渲染时一个接收点只定位它所在的一格。 [第 30–34 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=30) · [第 35–40 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=35) · [网格坐标和线性寻址 L67](../res/shaders/include/SurfelGrid.glsl#L67)

设 $x=p-c$ 是点相对相机中心 $c$ 的坐标，中心格边长 $h=0.16$，每轴 $N=32$ 格，中心立方体半边长 $H=Nh/2=2.56$。取 $d=\max_i |x_i|$。若 $d<H$，中心格坐标为 $\lfloor(x+H)/h\rfloor$。其余点按绝对值最大坐标轴与符号选面。若 $a,b$ 是该面的两条切向坐标，梯形区的格坐标为

$$
u=\left\lfloor\frac{N}{2}\left(1+\frac{x_a}{d}\right)\right\rfloor,\qquad
v=\left\lfloor\frac{N}{2}\left(1+\frac{x_b}{d}\right)\right\rfloor,\qquad
k=\left\lfloor\frac{\log(d/H)}{\log g}\right\rfloor,\qquad
g=1+2/N=1.0625 .
$$

角格索引夹到 $[0,N-1]$，每面有 192 层。第 $k$ 层深度边界是 $Hg^k$、$Hg^{k+1}$，层厚为 $Hg^k(g-1)$。中心区与外围第一层的厚度和交界面格宽都为 $h$。例如沿正 X 轴从相机中心走到 $x=(2.60,0.04,0.04)$，该点位于正 X 面第 0 层，径向区间为 $[2.56,2.72]$，角格为 $(16,16)$。第 1 层厚度为 $0.17$。随着相机移动，相同世界点会重新求格坐标。 [第 36–38 页原图](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=36) · [网格坐标和线性寻址 L67](../res/shaders/include/SurfelGrid.glsl#L67)

每帧用新的投影尺寸更新存量 surfel 的半径，再重建格索引。透视下每像素约为 $q=2z_v/(H_{\mathrm{px}}|P_{yy}|)$，正交下 $q=2/(H_{\mathrm{px}}|P_{yy}|)$。半径为

$$
r=\min\left(\max(12q,0.0125),\;0.45h\max(1,d/H)\right).
$$

投影缩小时，原 surfel 缩小，缺口可生成新 surfel。投影放大后，半径超过历史最小值的 1.2 倍时，代码会检查其中心及圆周内的八个位置是否已由保留记录覆盖，并在覆盖充分时回收。每帧仍做 $16\times16$ 低覆盖候选搜索。几何法线和设备深度每帧重建一次，缺口搜索、光照重建和上采样复用。缺口搜索中权重非负，部分和超过当前候选阈值即可终止该点的收集，仍检查原有的像素和生成阈值。 [第 17 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=17) · [第 23–24 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=23) · [重建几何表面 L132](../res/shaders/SurfelGI.shader#L132) · [投影半径 L163](../res/shaders/SurfelGI.shader#L163) · [过密与池压力回收 L323](../res/shaders/SurfelGI.shader#L323) · [存量记录的半径更新 L888](../res/shaders/SurfelGI.shader#L888) · [16×16 缺口搜索 L419](../res/shaders/SurfelGI.shader#L419)

登记时先枚举可能相交的格，再将格的六个半空间投影到 surfel 切平面。设投影后的可行域为 $a_i\cdot y\le b_i$，从圆心寻找可行域内距离最小的点。最近点只可能是圆心、圆心到一条活动边的投影，或两条边的交点。若该距离 $\le r$，就在该格登记。相同圆盘可登记到中心区和外围，也可跨两个主轴面或两个径向切片。半径上限使圆盘最多进入 8 个中心格和每个相交外围面至多 $3\times3\times2$ 个格，最多 3 个外围面，所以每个记录预留 64 个链接。使用线性格索引，查询没有原五档世界空间哈希的链表碰撞。 [第 32–34 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=32) · [圆盘与格的半空间相交 L122](../res/shaders/include/SurfelGrid.glsl#L122) · [跨格登记 L177](../res/shaders/SurfelGI.shader#L177)

上屏取接收格中最多 48 个有正局部权重的记录。候选先检查局部半径、法线与方向可见性，零权重记录不占名额。局部总权重 $W<1$ 时，用该格的加权平均辐照度 $\bar E_{\rm cell}$ 补上 $(1-W)\bar E_{\rm cell}$。格平均以 $1/[1+(D/r)^2]$ 加权，并对每项使用同一方向深度可见性，以免回填恢复已遮挡的能量。覆盖和 irradiance 分开输出，Deferred 用有效覆盖混合环境漫反射。 [第 40 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=40) · [局部重建与格平均回填 L358](../res/shaders/SurfelGI.shader#L358) · [Deferred 合成 L77](../res/shaders/DeferredTileLightSimple.shader#L77)

## 2. 单半球径向深度

每个 surfel 只存法线侧的一张 $4\times4$ 方向图。初始每 texel 的深度和深度平方为 $(2r,(2r)^2)$。同时追踪单次漫反射时，只有场景求交命中且距离 $d\le2r$ 的射线才写深度矩。未命中和直径外的命中不写，在全局预算里也没有专用深度射线。 [第 46–54 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=46) · [第 56–57 页单半球原图](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=56) · [单半球映射 L229](../res/shaders/SurfelGI.shader#L229) · [有效命中与矩更新 L245](../res/shaders/SurfelGI.shader#L245) · [积分与径向深度回写 L676](../res/shaders/SurfelGI.shader#L676)

方向先转到局部切线坐标 $(x,y,z)$，在 $z\ge0$ 的半球内以 $\lVert(x,y,z)\rVert_1$ 归一化，再将切向分量旋成正方形坐标。每个一阶和二阶矩以真实命中的世界距离累计，记该 texel 的有效命中数为 $n$：

$$
m_1\gets m_1+\frac{d-m_1}{n},\qquad
m_2\gets m_2+\frac{d^2-m_2}{n}.
$$

当半径缩小且该 texel 历史最大命中距离超出新直径时，该 texel 视为未观测，下一次有效命中开始重新积累。矩用世界单位保存，直径中的未观测 texel 随当前半径初始化。GPU 用饱和命中计数避免计数溢出。 [第 53–54 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=53) · [有效命中与矩更新 L245](../res/shaders/SurfelGI.shader#L245) · [直径变化与空 texel L261](../res/shaders/SurfelGI.shader#L261)

接收点按方向双线性读取两个矩，令 $\mu=m_1$、$\sigma^2=\max(0,m_2-m_1^2)$。用讲义的单侧 Chebyshev 深度权重

$$
V(t)=
\begin{cases}
1,&t\le\mu,\\
\displaystyle\frac{\sigma^2}{\sigma^2+(t-\mu)^2},&t>\mu .
\end{cases}
$$

例如 $\mu=0.40$、$\sigma^2=0.01$、$t=0.80$ 时，$V\approx0.0588$，直接使用该权重。格平均查询将比较距离限制在图实际记录的直径范围内。背半球的贡献权重为零，切平面附近留有 $0.025r$ 的数值容差。 [第 55–57 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=55) · [可见性读取与查询 L267](../res/shaders/SurfelGI.shader#L267) · [单侧 Chebyshev 公式 L6](../res/shaders/include/SurfelFilters.glsl#L6)

## 3. 双向全局预算与射线分桶

第 76–79 页用短期方差、生成后帧数和距上次贡献可见光照的帧数形成每个 surfel 的请求。先求总请求 $Q$，再按 $B/Q$ 上调或下调。这里以请求的独占前缀 $P_i$ 取整，避免每条独立四舍五入造成总量漂移：

$$
n_i=\left\lfloor\frac{B(P_i+q_i)}{Q}\right\rfloor-
    \left\lfloor\frac{BP_i}{Q}\right\rfloor \quad (Q>0).
$$

区间相接，因此 $Q>0$ 时实际分配总量恰等于 $B$，$Q=0$ 时不发射。请求 $12,2,2$，预算 8 时分成 $6,1,1$，预算 32 时分成 $24,4,4$。GPU 用浮点估计整数商，再比较完整整数乘积校正，避免 FP32 截断少一条。默认预算为每帧 32,768 条漫反射射线。命中点到光源的可见性查询另计。 [第 76–79 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=76) · [第 78 页双向配置](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=78) · [每个 surfel 的请求 L560](../res/shaders/SurfelGI.shader#L560) · [双向实际配额 L588](../res/shaders/SurfelGI.shader#L588) · [整数前缀取整 L26](../res/shaders/include/SurfelFilters.glsl#L26)

第 123–126 页用 12 位空间键和 4 位方向键排序以提高射线遍历的局部性。这里将格坐标展平为 $I$，用 $(I\oplus(I\gg12))\mathbin{\&}4095$ 得到空间键 $S$。世界方向进入 $4\times4$ 的八面体方向量化，得到方向键 $O$。桶号为 $(S\ll4)\,|\,O$。先统计 65,536 个桶的大小，并给每条射线记录桶内序号。两层前缀扫描产生全局起点，将射线写到「桶起点＋序号」。追踪按重排后的索引逐射线执行，结果写回原索引，每个 surfel 再按原连续区间处理辐照度及方向深度。 [第 123–126 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=123) · [空间和方向键 L44](../res/shaders/include/SurfelFilters.glsl#L44) · [计数与桶内序号 L609](../res/shaders/SurfelGI.shader#L609) · [两层扫描和 Scatter L633](../res/shaders/SurfelGI.shader#L633) · [按分桶顺序追踪 L665](../res/shaders/SurfelGI.shader#L665) · [RenderGraph 调度 L239](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L239)

## 4. 单次漫反射与估计器

这条路径保留 Vulkan Deferred 的单次漫反射范围。余弦半球 PDF 为 $p(\omega)=(n\cdot\omega)_+/\pi$，估计 $E/\pi$ 时 PDF 与余弦项抵消，从而以 $\frac1N\sum L_i$ 累积整批。每条射线只计算首次命中的灯光可见性、漫反射和自发光，不在命中处读取 surfel 间接光。阴影开关只控制主光照路径，GI 自身仍需要 Ray Query 和它的 TLAS。Surfel GI 默认关闭，启用时与 Lightmap 互斥。 [第 62 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=62) · [第 80 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=80) · [单次漫反射求交 L503](../res/shaders/SurfelGI.shader#L503) · [GI 独立硬件场景 L748](../SandBox/src/Editor_Panel/VulkanExample.cpp#L748)

命中点采用讲义的多灯 reservoir 抽样。候选数 $N=\min(8,M)$，$M$ 是场景灯数。最多八盏时遍历候选全集，其余情况均匀随机抽取八个候选。以未遮挡直接漫反射的亮度 $w_i$ 作为权重，每个候选以 $w_i/\sum_{k\le i}w_k$ 的概率替换当前赢家。只对赢家做可见性查询，其贡献乘 $\frac{M}{N}\frac{\sum_i w_i}{w_\star}$。例如 Sponza 的三盏灯都会进入候选，即使其中两盏对命中点没有贡献，抽样也能选到有贡献的灯。 [第 141–145 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=141) · [第 183 页的八样本配置](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=183) · [灯光 reservoir L503](../res/shaders/SurfelGI.shader#L503)

同帧射线先按 surfel 汇总，然后在进入 MSME 前进行空间共享。邻居须通过法线、点到平面距离、交叠范围与双向径向可见性检验。方差高或批内有效射线少时，加大兼容邻居的权重。若第 $j$ 批有 $n_j$ 条射线、均值 $\mu_j$、二阶矩 $m_{2,j}$，空间核权重为 $k_j$，则

$$
\mu=\frac{\sum_j n_j k_j\mu_j}{\sum_j n_jk_j},\qquad
v=\max\left(0,\frac{\sum_j n_jk_jm_{2,j}}{\sum_j n_jk_j}-\mu^2\right),\qquad
n_{\mathrm{eff}}=\frac{(\sum_j n_jk_j)^2}{\sum_j n_jk_j^2}.
$$

自身批次取 $k_j=1$。有效样本数用于 MSME 的置信度，累计射线数仍只统计本 surfel 自己的射线。 [第 116–122 页的辐照度共享](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=116) · [第 179 页的空间与时间滤波顺序](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=179) · [空间共享与时间积分 L703](../res/shaders/SurfelGI.shader#L703)

MSME 保留长短期均值和方差。批内方差以 $\max(0,\operatorname{mean}(L_i^2)-\operatorname{mean}(L_i)^2)$ 计算。本批有效样本数 $n$ 按相对置信度 $2n/(n+4)$ 调整时间混合，完成第 76 页所示的从实际射线数到估计器的反馈。已知灯光编辑仍可在 12 帧内将时间混合提升到至少 0.45。固定池生命周期、半径、深度 UV 和整数分配用上文列出的 Tsundere 参数。 [第 74–76 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=74) · [批次置信度与时间积分 L6](../res/shaders/include/SurfelMean.glsl#L6) · [灯光编辑窗口 L197](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L197)

讲义第 179 页的上屏阶段以四分之一像素面积计算 GI，再上采样。当前在每个 $2\times2$ 像素块选取代表，最终输出分辨率与 Deferred 视口一致。上采样核按几何法线与点到平面距离剔除跨薄墙样本，找不到兼容的有效样本时直接重建该接收点。 [第 179 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=179) · [深度及法线感知上采样 L778](../res/shaders/SurfelGI.shader#L778)

## 5. Sponza 回归定位与 GPU 验证

RX 7800 XT、Vulkan Debug、1600×900、每帧 32,768 条照明射线。修复前后沿用同一场景、光源、薄墙、镜头路径、探针筛选、预热和计时范围。GI 开关各取 60 帧，计时时关闭调试视图。首次用原程序复测得到 54.3% P95，与 [77f88bd 的 54.0% 记录](https://github.com/iqifa/Tsundere/blob/77f88bd926c8cba59baa06abe03d57a3823c8042/doc/SurfelGI-Implementation.md#5-gpu-%E9%AA%8C%E8%AF%81) 一致。下表前后两列都来自增加逐探针统计与分阶段时间戳后的程序。 [计时入口 L423](../tests/VulkanSurfelGISponza.cpp#L423) · [移动与改灯 L476](../tests/VulkanSurfelGISponza.cpp#L476) · [薄墙断言 L577](../tests/VulkanSurfelGISponza.cpp#L577)

- **镜头移动。** 最差的 5% 读数中，有 97.2% 的覆盖仍超过 99%。按探针位置计算，留在同一格的样本 P95 为 55.1%，跨格为 51.7%。第 0 帧镜头还在原位，P95 已达 16.8%。原子链表的插入顺序会变，扫描原始前 48 项时，零权重记录会挤掉有效近邻，再由变化更大的格平均补光。单独修正候选计数后，全程 P95 从 52.8% 降到 22.2%，第 0 帧降到 0.23%。 [第 40 页](https://www.realtimerendering.com/advances/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=40) · [局部重建与格平均回填 L358](../res/shaders/SurfelGI.shader#L358)
- **改灯收敛。** 只修候选计数时，改灯收敛从第 37 帧提前到第 26 帧。在此基础上单独换成多灯 reservoir，收敛提前到第 3 帧，移动 P95 也降到 12.6%。最终版加入了空间共享，沿用原有的 12 帧灯光编辑窗口和 0.45 混合下限。 [灯光 reservoir L503](../res/shaders/SurfelGI.shader#L503) · [灯光编辑窗口 L197](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L197)
- **GPU 耗时。** 原版占时最多的是四分之一面积重建，预算和分桶约 0.04 ms。外围梯形格将角网格从每面 $16\times16$ 提到 $32\times32$，径向切片从 96 提到 192，减少每格候选。重建与上采样复用几何数据，同一工作组对相同 surfel 去重后更新最近贡献时间，发生哈希碰撞时仍正常更新。修复后重建与上采样合计中位数约少 2.45 ms。更细的格、几何缓存的预计算和空间共享增加了其他阶段的成本，因此整体少 1.33 ms。 [重建几何表面 L132](../res/shaders/SurfelGI.shader#L132) · [最近使用标记 L108](../res/shaders/SurfelGI.shader#L108)

| 指标 | 同套测试修复前 | 修复后 |
| --- | ---: | ---: |
| 2 cm 薄墙暗侧／亮侧红光均值 | 0.0% | 0.0% |
| 薄墙暗侧最低覆盖 | 100.0% | 100.0% |
| 移动亮度相对误差中位数／P95 | 4.3%／52.8% | 1.1%／11.1% |
| 移动期间最低有效覆盖 | 99.6% | 100.0% |
| 灯光翻倍后首次进入稳态 ±10% 并持续 8 帧 | 第 37 帧 | 第 3 帧 |
| 关灯 12 帧后残留相对翻倍稳态 | 0.08% | 0.08% |
| GI 关，渲染图 GPU 中位数／P95 | 1.61／1.76 ms | 1.59／1.74 ms |
| GI 开，渲染图 GPU 中位数／P95 | 7.79／8.55 ms | 6.28／6.93 ms |
| SurfelGI Pass GPU 中位数／P95 | 5.97／6.11 ms | 4.64／5.14 ms |

| SurfelGI GPU 阶段 | 修复前中位数 | 修复后中位数 |
| --- | ---: | ---: |
| 网格、几何与生成 | 1.490 ms | 2.181 ms |
| 配额与分桶 | 0.035 ms | 0.035 ms |
| 追踪与时间积分（修复后含空间共享） | 0.245 ms | 0.685 ms |
| 四分之一面积重建 | 3.118 ms | 1.086 ms |
| 上采样 | 1.036 ms | 0.620 ms |

修改后的移动与收敛指标优于更早的 [a2a33bc 记录](https://github.com/iqifa/Tsundere/blob/a2a33bc9db65bbbb15a2b43ee8212d72299e4be6/doc/SurfelGI-Implementation.md)，SurfelGI Pass 仍比其 4.08 ms 高约 0.56 ms。两次修复后运行的移动 P95 为 9.4% 和 11.1%。表中最后一次运行共采到 16,676 次共同可见探针读数，薄墙暗侧单点最大红光为 0。1600×900 下，几何缓存使用约 22.0 MiB，增密的格链表头比上一版多约 4.0 MiB，射线批统计使用 1.0 MiB。

小场景关闭光追阴影后仍有屏幕外反弹。Deferred RGB 为 0.5826／0.0245／0.0123，覆盖 100%。移除反射体后红光归零，关闭 GI 后绿色 Lightmap 恢复。该帧请求 4,544 条，实际分配并重排 8,192 条，近处遮挡写入 111 个方向格。 [小场景脚本](../tests/RunVulkanSurfelGITests.cmd) · [Sponza 脚本](../tests/RunVulkanSurfelGISponza.cmd)

阶段计时和收敛序列写入 `build/surfel-gi-tests/sponza.csv`。逐探针坐标、亮度与覆盖写入 `build/surfel-gi-tests/sponza-motion.csv`。

## 6. GI 与 surfel 调试视图

在编辑器开启 Surfel GI 后，从视口 **Preview** 选择 **Surfel GI (irradiance)** 查看单次漫反射辐照度，A 通道可检查覆盖。选择 **Surfel disks** 查看实际圆盘在当前可见几何上的覆盖。颜色区分缓存槽位，浅色圆点是圆心，深色轮廓是圆盘外缘。编辑器仅在选择圆盘视图时分配并绘制该调试纹理。**Disk display stride** 默认显示固定的约八分之一圆盘，便于看清交叠。选择 1 显示全部，该选项只影响调试视图。 [视口调试入口 L28](../SandBox/src/Editor_Panel/VulkanExample.cpp#L28) · [圆盘输出 L819](../res/shaders/SurfelGI.shader#L819)

下面两张图使用 Sponza 同一镜头的真实 GPU 输出。GI 图将覆盖乘入辐照度，显示曲线为 $\sqrt{x/(1+x)}$。在 x64 开发者命令行运行 `tests\RunVulkanSurfelGISponza.cmd path\to\sponza.obj --capture-views` 可重建两张 PPM。

![Sponza GI 辐照度](assets/sponza-surfel-gi.png)

![Sponza surfel 圆盘](assets/sponza-surfel-disks.png)
