# 延迟渲染的分簇局部光照

在编辑器的 **Render Pass Manager** 中启用 **Gbuffer** 和 **DeferredLight** 后，**Clustered local lights** 默认开启。点光源和聚光灯按屏幕位置与视空间深度分簇，在 HDR 基础光照之后叠加。关闭该选项可以用原有 stencil 光体积观察同一场景。两种方式都从场景的 Light / Transform 组件读取位置、朝向、颜色、强度、影响半径和锥角。

## Lighting Benchmark

打开 **Render Pass Manager → Lighting Benchmark**，启用 Gbuffer 和 DeferredLight。在有可见延迟材质的场景中固定相机。默认使用场景灯，勾选 **Replace local lights temporarily** 后，两条延迟局部光照路径共用同一批测试灯。测试灯在相机前方的立方体内均匀生成，Box half-size 控制半边长，Center depth 控制中心距离。修改生成参数或点击 Recenter 会以当时的相机重新布置。生成后灯的位置固定在世界空间，关闭面板恢复场景灯。前向渲染和场景文件不受影响。

- 可调 Tile、深度层数和每簇容量。松开滑块后重建渲染图，Effective tile 显示受 32 MiB 预算约束后的实际边长。设为 1 层可观察没有深度切片时的表现。
- Heatmap 显示可见受光表面所在簇的占用率。蓝色为空，绿色为半满，红色为满，品红为溢出。热力图取代局部光照计算，后处理可能改变显示颜色。
- GPU counters 使用 binding 3，统计所有簇的平均和最大候选灯数、空簇率、溢出率。关闭热力图还会统计实际调用光照函数的次数，包括溢出回退。数据延迟一帧。统计会继续遍历溢出簇、使用原子操作并读回，可能显著增加耗时。
- 保持 Profiler 开启且未暂停，点击 **Run Stencil + Clustered**。每条路径先舍弃 30 个有效 GPU 样本，再采集默认 240 个新结果。自动关闭诊断、热力图和分阶段计时，完成或取消后恢复之前的路径。移动相机或改变视口会中断测试。测试期间请保持场景内容不变。
- 曲线和平均值、P95 只比较局部光照 Pass。横轴为各自的有效样本序号。CPU 耗时和绘制计数来自采样时的提交帧，GPU 查询异步返回，两者不逐帧对齐。Render graph GPU 为整张渲染图最近的异步读数。

OpenGL Debug 构建后，运行 `tests\RunLightingBenchmarkTests.cmd` 可用受控的 Profiler 样本验证 ImGui 面板的采样与恢复逻辑。

## 渲染图和数据流

```mermaid
flowchart LR
    L[活动点光源和聚光灯] --> U[每帧上传灯 SSBO]
    C[抖动投影和近远裁剪面] --> K[ClusterLightCulling]
    U --> K
    K -->|簇计数和灯索引| B[StorageBuffer 屏障]
    B --> S[ClusterLocalLight]
    U --> S
    G[Gbuffer 的材质和深度] --> S
    D[DeferredLight 基础 HDR] --> S
    S -->|原位叠加 RGB| F[ForwardOpaque 后续合成]
```

普通前向材质与透明物体继续由自己的前向着色器处理。方向光和面积光的贡献由 DeferredLight 计算。仅在分层延迟模式中插入上述局部光 Pass，Uber 比较模式本身已遍历全部灯光。

## 各段实现

| 文件及入口 | 修改与理由 |
| --- | --- |
| `SandBox/src/Editor_Panel/VulkanExample.h`、`VulkanExample.cpp` 的 Pass Manager 与 `BuildRenderGraph` | 增加视口级开关。切换后重建 RDG，在 DeferredLight 与 ForwardOpaque 之间选择 ClusteredLocalLight 或 DeferredLocalLight，保证每盏点光源与聚光灯只叠加一次。OpenGL 和 Vulkan 编辑器都使用这个 Layer。旧 ExampleLayer 已在 SandBox 的 Premake 配置中被排除，其 DeferredLighting.shader 使用早期灯结构。 |
| `T_Core/src/Pipeline/Passes/ClusteredLocalLightPass.h` 的 `Setup` | 从实际 DeferredLight.Light 取得图像尺寸，声明对该 RGBA16F 图像的存储读写和对 GBuffer 纹理的采样。下游使用原有资源名，RDG 据此建立依赖并完成图像布局转换。 |
| 同文件的 `Execute` 与描述符绑定 | 每帧收集活动灯，筛出正强度且有正影响半径的点光源、聚光灯。沿用 64 字节 LocalLightData，分别上传当前相机帧参数和灯数组，按需分配 GPU 簇列表。先执行剔除 dispatch，再插入 SSBO 屏障，最后执行着色 dispatch。无局部光时保留基础 HDR 并跳过两次 dispatch。 |
| `T_Core/src/Platform/GL/GLCommandBuffer.cpp` 的 `ResourceBarrier` | ForwardOpaque 随后用 glCopyImageSubData 复制 HDR 结果。RDG 对 CopySrc 派发 TextureFetch 标志，OpenGL 将它映射到纹理采样和纹理更新屏障，后者保证复制能看到 imageStore 的结果。Vulkan 的同一标志已覆盖 TRANSFER_READ。 |
| `res/shaders/include/ClusteredLighting.glsl` | 统一剔除与着色阶段的 std140 相机布局、簇坐标线性化和深度切片公式，保证两端使用同一组屏幕格和切片。视空间前方取负 Z，着色使用正的观察深度。 |
| `res/shaders/ClusterLightCulling.shader` | 以 4×4×1 工作组处理相邻的簇，每个 invocation 写一个独占区段。根据抖动投影矩阵的行和实际像素边界构造四个侧平面，再用深度上下界与灯的范围球进行保守相交测试。聚光锥包含在范围球内，精确锥角留给光照函数。 |
| `res/shaders/ClusterLocalLight.shader` | 用 8×8 工作组覆盖视口；以逆抖动 VP 重建世界位置，计算像素所在簇，从索引列表读取灯并调用现有 `EvaluateComplexLight`。该函数分派 DefaultLit、ClearCoat 和 Subsurface。天空、无有效法线、Unlit 和空簇直接返回；HDR 累加保留原 alpha。 |
| `tests/ClusteredLightingTests.cpp` 和 `tests/RunClusteredLightingTests.cmd` | 编译两种后端着色器，用隐藏的 OpenGL 4.5 上下文执行实际剔除与着色。将簇索引路径的逐像素读回值，与强制遍历全部灯的同一 BRDF 输出比较。 |

## 内存、边界与开销

- 默认一格起始为 **64×64 像素**，深度分为 **24 层**。第 `i` 个分界为 `near × exp(log(far/near) × i / 24)`，近裁剪面附近有更细的深度分辨率。屏幕末端不足一格的列、行按实际尺寸裁剪，读写都检查范围。
- 灯 SSBO 使用 binding 1。簇列表使用 binding 2，默认每簇固定分配 33 个 uint，第一个字为计数，随后最多 32 个索引。一个簇发现第 33 盏灯时写入溢出标记，着色阶段仅对该簇内的像素遍历全部局部灯，避免密集灯光被截断。无须清空整个缓冲区，每帧剔除均重写有效簇的计数。
- 1920×1080 下，列表需要 `30 × 17 × 24 × 33 × 4 = 1,615,680` 字节。单视口列表超过 32 MiB 时，CPU 倍增屏幕格边长，直到满足预算。灯数据缓冲按需增长，列表与描述符归 Pass 所有。
- 剔除的最坏开销是簇数乘以灯数。普通像素按簇中的灯数着色；大范围灯或密集重叠会提高候选数量，并可能触发逐灯回退。这里的保守剔除不计算光照遮挡或阴影。
- binding 0 的 UBO 包含 View、抖动 Projection、逆抖动 VP、相机位置、网格参数、灯数与深度范围。着色阶段以 binding 5 的 storage image 原位加光，每个 invocation 独占一个像素；10 至 15 沿用 GBuffer 的采样槽位。

## 验证和复现

在具备项目依赖和 Vulkan SDK 的 Windows 环境，从仓库根目录运行 `tests\RunClusteredLightingTests.cmd`。测试通过引擎的 ShaderCompiler 编译 OpenGL 与 Vulkan 目标，使用 OpenGL 的 glCopyImageSubData 复制最终 HDR 后逐像素读回。测试采用 131×93 的非整除视口、平移旋转并带亚像素抖动的相机、两个深度平面、简单及复杂材质、Unlit 和天空。测试使用较小网格，以覆盖更多簇边界。

| 场景灯数 | 空簇数 / 120 | 溢出簇数 / 120 | 已检验结果 |
| --- | ---: | ---: | --- |
| 0 | 120 | 0 | 基础 HDR 的四通道全部保留 |
| 4 | 48 | 0 | 点光和聚光经簇索引后，两个深度平面均受光，与全灯参考一致 |
| 40 | 48 | 60 | 同一帧中普通簇和溢出簇均输出正确，全图与全灯参考一致 |

上述三组共检查 36,549 个像素，要求每通道绝对误差小于 0.001，天空与 Unlit 必须保持原值。还检查了列表初始化、索引范围和 GL 错误。OpenGL 和 Vulkan 的 Debug x64 SandBox 工程均用本机 VS v145、Windows SDK 10.0.28000.0 构建，像素比对仅在 OpenGL 后端执行。

手动复核时，在编辑器内分别启用 Clustered 与 Stencil 路径，移动灯光和相机，观察视口边缘、物体背面及近远距离物体。
