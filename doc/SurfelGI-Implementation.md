# Vulkan Deferred 的 GIBS 单次漫反射实现

实现以 EA SEED / Frostbite 的 SIGGRAPH 2021 GIBS 讲义为基准，保留 Tsundere 的 Vulkan Ray Query、Deferred 合成和开关入口。重做的部分包括基于覆盖的 surfel 生成、多尺度索引、方向深度可见性、多尺度均值积分和自适应射线预算。这里采用单次漫反射，命中点向灯光采样后结束路径。多次反弹的缓存回读、探针、射线引导与分桶，以及动态物体上的局部空间附着，属于讲义中的其他机制。 [2021 课程与原始讲义](https://www.realtimerendering.com/advances/s2021/index.html#global-illumination-based-on-surfels)

旧版的固定距离表面层、单槽轮换和光照版本替换是早期原型的做法。原型的公式和数据可在对应提交中查阅。 [早期原型说明](https://github.com/iqifa/Tsundere/blob/ff4a019575c4bf87de0cc0aca21fdbcd6116c778/doc/SurfelGI-Implementation.md) · [同期 Sponza 数据](SurfelGI-Sponza-Validation.md)

## 1. 用已覆盖的程度决定在哪里生成

每帧从 G-buffer 的设备深度还原世界位置，法线也来自 G-buffer。对每个 16×16 像素块，向已有 surfel 收集几何覆盖权重，在 GPU 上归约找出覆盖最低的像素。只有低于随机门槛的候选才能生成。生成概率还取决于像素投影到世界表面后的面积，让像素块大致按表面面积争用固定池中的空槽。着色时记录哪些 surfel 最近贡献过光照，长时间用不到的槽可回收。过去已经覆盖的区域不会仅因为镜头移动就重新均匀撒点。 [讲义的覆盖缺口生成](https://advances.realtimerendering.com/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=17) · [Tsundere 的 FindGap 和 SpawnSurfel](../res/shaders/SurfelGI.shader)

透视相机下，设 $z_v$ 为正的视图深度、$H$ 为视口高度、$P_{yy}$ 为投影矩阵纵向缩放。世界单位每像素约为 $q=2z_v/(H|P_{yy}|)$，生成半径为 $r=\operatorname{clamp}(12q,r_{\min},r_{\max})$。正交相机用 $q=2/(H|P_{yy}|)$。对一个面朝相机的点，若横向深度翻倍，同样像素半径对应的世界半径也近似翻倍。这样可以用较少的远处 surfel 覆盖较大表面。 [讲义的屏幕尺度](https://advances.realtimerendering.com/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=23)

## 2. 用多尺度网格找覆盖该点的 surfel

实现用固定的 surfel 池持有位置、半径、法线和照明。每帧按当前有效 surfel 重建索引。网格有五档，格宽为 $h_l=0.08\cdot2^l$。根据半径选取满足 $h_l\ge2.01r$ 的最细档。同一个 surfel 登记到其包围球 AABB 涉及的所有格，每轴最多跨两格，所以最多登记八次。格子通过哈希定位链表，链表可持有多个 surfel。读取核对尺度和整数格坐标，并以实际半径和法线过滤包围球产生的多余候选。

例如 $r=0.06$ 时，最细可用档为 $h_1=0.16$。若中心 $x=0.14$，包围区间 $[0.08,0.20]$ 同时涉及 X 格 0 和 1。格线两边的接收点都能查询到同一个 surfel。格线因此无需充当光照的切割边界。这里采用世界空间锚定的倍增哈希网格和保守包围球登记，格尺度和遍历上限是 Tsundere 的参数。 [讲义的邻格登记与非均匀网格](https://advances.realtimerendering.com/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=33) · [Tsundere 的 InsertSurfel 和 Gather](../res/shaders/SurfelGI.shader)

## 3. 用实际命中距离判断重建可见性

每个 surfel 的正反半球各有一张 4×4 径向深度图，以局部方向查找。每个方向格存归一化命中距离 $d/r$ 的一、二阶矩，初始化为直径距离 $2r$。追踪时截断到直径，再将深度及其平方以指数平均更新。除产生辐照度的余弦射线外，预算中还分给径向深度射线一部分，用于补充背半球和掠射方向的数据。

重建时，对从 surfel 出发指向接收像素的方向双线性取样。设方向矩为 $\mu,m_2$，查询距离为 $D$，权重的可见性项为

$$
\sigma^2=\max(m_2-\mu^2,10^{-4}),\qquad
b=\max(D/r-\mu,0),\qquad
V=\left(\frac{\sigma^2}{\sigma^2+b^2}\right)^3.
$$

例如方向格的平均阻挡深度是 $0.40r$、方差是 $0.01$，而接收点在 $0.80r$ 处，Chebyshev 权重的底数为 $0.01/(0.01+0.16)\approx0.059$。三次方后约为 $0.0002$，被遮挡的贡献显著降低。合成时继续乘上方向一致性、表面贴合和半径权重。$V$ 是深度矩给出的可见性估计，方向图分辨率、观测数量和样本分布会影响结果。 [讲义的径向深度、Chebyshev 与分辨率](https://advances.realtimerendering.com/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=47) · [Chebyshev 深度测试](https://advances.realtimerendering.com/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=55)

## 4. 单次漫反射与时序估计

余弦半球采样的概率密度为 $p(\omega)=(n\cdot\omega)_+/\pi$。所以估计 $E/\pi$ 时，余弦项与 PDF 抵消，得到 $\frac1N\sum_i L_i$，其中 $N$ 只统计辐照度射线。每次命中计算自发光，加上采样灯光在该命中点的可见漫反射。若有 $M$ 盏灯，等概率采一盏时将贡献乘以 $M$。方向深度专用射线只更新遮挡矩。接收材质在 Deferred 合成时再乘自身的漫反射系数。 [Tsundere 的 TraceBounce 与 Deferred 合成](../res/shaders/SurfelGI.shader) · [Deferred 光照](../res/shaders/include/DeferredShading.glsl#L161)

时间积分采用 Multi-Scale Mean Estimator。短期均值 $m$ 和方差 $v$ 提供当前分布，长期均值 $L$ 给出显示用的辐照度。样本批均值为 $x$ 时，基础更新为

$$
\delta=x-m,\qquad
m'=m+0.08\delta,\qquad
v'=\operatorname{lerp}(v,\delta(x-m'),0.04),\qquad
L'=\operatorname{lerp}(L,x,\alpha).
$$

$\alpha$ 由短期与长期统计的标准差归一化差异和噪声决定。持续接近的两个均值只需缓慢更新，持续分离会加快追赶。Tsundere 对编辑器已经通知的光照改变增加了一个短期加速窗口。窗口持续 12 帧，活跃 surfel 提高射线请求数，短期均值和长期均值的混合因子至少为 0.45，暂时跳过亮样本裁剪。表面覆盖和旧均值可以继续为更新间隙提供数据。几何版本改变时，缓存重新建立。 [Ray Tracing Gems 第 25 章的估计器](https://colinbarrebrisebois.com/wp-content/uploads/2022/06/2019-ray-tracing-gems-chapter-25-barre-brisebois-et-al.pdf#page=26) · [Tsundere 的估计器](../res/shaders/include/SurfelMean.glsl) · [灯光编辑检测](../T_Core/src/Pipeline/Passes/SurfelGIPass.h)

## 5. 自适应射线预算与上屏

新 surfel、方差较大和最近贡献过像素的 surfel 请求更多射线。长期未用的 surfel 低频更新。先求所有请求之和 $Q$，再依据全局预算 $B$ 缩放每个请求的前缀区间。若 surfel 请求 $q_i$ 条、独占前缀为 $P_i$，当 $Q>B$ 时实际分配为

$$
n_i=\left\lfloor B(P_i+q_i)/Q\right\rfloor-
    \left\lfloor BP_i/Q\right\rfloor.
$$

例如请求数为 $12,2,2$，预算为 8，分配为 $6,1,1$。前缀区间相接，分配总数为预算。默认全局预算为每帧 32,768 条，覆盖照明和径向深度射线。命中点到灯的可见性射线还会另外产生，至多每条照明射线产生一条。 [讲义的两阶段射线分配](https://advances.realtimerendering.com/s2021/SIGGRAPH%20Advances%202021%20-%20Surfel%20GI.pdf#page=78)

RenderGraph 执行清理、索引重建、覆盖归约、生成、预算计算、追踪和重建。光照结果和置信度输出到 `SurfelGI.Irradiance`。Deferred 以置信度在环境漫反射和 surfel 漫反射之间插值，镜面 IBL 单独求值。Surfel GI 默认关闭，启用时暂停叠加 Lightmap。关闭光追阴影仍能通过 GI 自身的场景更新取得 TLAS。 [Pass 调度](../T_Core/src/Pipeline/Passes/SurfelGIPass.h) · [编辑器与场景调度](../SandBox/src/Editor_Panel/VulkanExample.cpp)

## 6. Sponza 对照验证

使用 RX 7800 XT、Vulkan Debug 和 1600×900 视口，复用上一版的贴图、光源、镜头路径、2 cm 隔墙和 GPU 计时区间。采样覆盖 G-buffer、Deferred 基础光照、clustered local lighting 和 ForwardOpaque，开启时计入 SurfelGI。GI 开关各取 60 帧。 [既有测试条件与复现命令](SurfelGI-Sponza-Validation.md#测试条件)

| 指标 | 固定分层原型 | GIBS 单次反弹 |
| --- | ---: | ---: |
| 薄墙暗侧／亮侧红光均值 | 0.0% | 0.0% |
| 薄墙暗侧最低覆盖置信度 | 79.6% | 100.0% |
| 镜头移动期间亮度误差中位数 | 6.1% | 2.0% |
| 镜头移动期间亮度误差 P95 | 44.1% | 15.4% |
| 镜头移动期间最低有效覆盖率 | 91.8% | 98.7% |
| 灯光翻倍后进入稳态 ±10% 并持续 8 帧的首帧 | 第 4 帧 | 第 25 帧 |
| GI 关闭，渲染图 GPU 中位数／P95 | 1.38／2.23 ms | 1.63／1.88 ms |
| GI 开启，渲染图 GPU 中位数／P95 | 2.31／3.70 ms | 5.81／6.95 ms |
| SurfelGI Pass GPU 中位数／P95 | 0.48／1.12 ms | 4.08／4.70 ms |

关灯后第 12 帧的有效间接亮度为 0.000297，约为关灯前稳态的 0.08%。新路径提高了移动中共同可见表面的覆盖与稳定性，本轮耗时更高，改灯收敛也慢于旧原型的直接替换。镜头移动指标采用起始帧与移动帧共同可见的世界空间采样点。

小场景回归验证了屏幕外颜色反弹、关闭光追阴影、Lightmap 互斥、方向深度权重以及比例分配的射线配额。 [小场景 GPU 断言](../tests/VulkanSurfelGITests.cpp) · [Sponza 验收程序](../tests/VulkanSurfelGISponza.cpp)
