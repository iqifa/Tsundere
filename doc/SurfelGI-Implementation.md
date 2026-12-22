# Surfel GI（GIBS）实现与改动完整总结文档

> [!NOTE]
> 本文以 `Sandbox`（`53d4972`）为基准，记录 `codex/surfel-gi` 分支及工作区中的实现和验证方法。

---

[已解决的问题与复测](#6-已解决的问题与复测) · [转动条带](#61-转动相机时新露出的边缘出现条带) · [近景闪烁](#62-靠近墙角后停住仍闪烁) · [球面色带](#63-光滑球面出现色带和黑缝) · [导入模型](#64-导入模型没有间接光) · [离屏传播与局部运动](#65-离屏传播与局部运动)

## 0. 总体变更概览

下表按模块统计相对 `Sandbox`（`53d4972`）改动的文件。第 6 节的对照图和 CSV 单独存放在 [文档资源目录](assets/surfel-gi/)，未计入表中。

| 模块 | 数量 | 核心职责 |
|---|---:|---|
| **RHI / Vulkan / Shader 编译器** | 13 | `fragmentStoresAndAtomics`、`shaderStorageImageExtendedFormats`、顶点输入反射裁剪、Buffer SSBO/Transfer 标记、GPU 蒙皮与 BLAS 同步 |
| **Scene / 蒙皮 / BVH / 光追场景** | 12 | `SkinPose`、`SkinMesh.shader`、增量式 GPU 蒙皮与 `layoutKey` 锚点稳定、`PathTraceBaseColorCache`、`PathTraceScene` 光源/透明/Alpha Cutout 状态 |
| **Surfel GI 核心管线与 Shader** | 19 | `SurfelGIPass`、`SurfelLightTree`、7 个入口 Shader 与 10 个 GLSL 算法库 |
| **渲染管线与编辑器集成** | 22 | `RenderGraph`、`DepthPrepass`、`GBufferPass`、`DeferredLight`、`ForwardMeshRenderer`、`TransparentPass`、`TAA`、`LightmapPanel`、`VulkanExample` |
| **测试、验证工具与文档** | 11 | 12 组 Vulkan 单元测试套件、Crytek Sponza 性能/收敛/质量基准、3 个测试 Shader、2 个 `.cmd` 构建运行脚本、`README.md` |

> 本项目在 GIBS 的屏幕缺口路径上增加了两种预热方式。转动时沿即将入镜的边缘查询 TLAS，开启多跳时还会利用已有的漫反射命中点补齐离屏表面。仅前者增加几何定位射线。

### 整体单帧数据流架构

```mermaid
flowchart TD
    A["Scene / MeshRender::SetSkinningPalette"] --> B["BVHBuilder::UpdateIncremental"]
    B --> C["VulkanRayTracingScene::Update (SkinMesh.shader -> BLAS Refit/Build -> TLAS)"]
    C --> D["PathTraceScene (Lights / Materials / BaseColorCache)"]
    D --> E["DepthPrepass & GBufferPass (DrawMesh + AlphaCutoff)"]
    E --> F["SurfelGIPass: Stage 0 grid/spawn (Reconstruct -> FindAhead? -> Clear -> RebuildGrid -> Spawn -> SpawnAhead? -> SpawnBounceSeeds? -> Grid Scan/Scatter -> DenseGrid -> MarkRetired)"]
    F --> G["SurfelGIPass: Stage 1 request/binning (RequestRays -> AllocateRays -> CountBins -> ScanBins -> ScatterRays)"]
    G --> H["SurfelGIPass: Stage 2 trace/integrate (TraceSortedRays + TraceProbes -> TrainGuide -> Integrate -> FilterAndAccumulate)"]
    H --> I["SurfelGIPass: Stage 3 resolve (CellMeans -> Resolve + Gap Reduction)"]
    I --> J["SurfelGIPass: Stage 4 upsample (Bilateral Upsample -> Visualize)"]
    J --> K["DeferredLightPass (binding 26 u_SurfelIrradiance)"]
    K --> L["TAA (整像素对齐修补)"]
    L --> M["TransparentPass (u_SurfelProbes SH 采样 + binding 28 ProbeUsage 原子反馈)"]
    M -. "下一帧反馈保活" .-> H
```

---

## 1. 第一部分：底层底座改造（RHI / 蒙皮 / 光追场景）

Surfel GI 依赖三个关键底层能力：**硬件扩展支持**（片段原子写、扩展 Storage Image 格式）、**GPU 蒙皮与光追几何零回读同步**、以及 **与 PathTracer 共享的材质/光源/贴图缓存**。

### 1.1 Vulkan 硬件特性与缓冲用途

- **[RHIVulkanContext.h](../T_Core/src/Platform/RHI/RHIVulkanContext.h#L27-L31)** / **[VulkanContext.h](../T_Core/src/Platform/Vulkan/VulkanContext.h#L42-L61)** / **[VulkanContext.cpp](../T_Core/src/Platform/Vulkan/VulkanContext.cpp#L656-L661)**
  - 在 `createLogicalDevice` 中从 `supportedFeatures.features` 开启了 `shaderStorageImageExtendedFormats`（供 Surfel GI 使用 `rg16f` 径向深度图谱等扩展存储格式）和 `fragmentStoresAndAtomics`（供透明物体片段着色器向 `SurfelProbeUsage` 执行 `atomicOr` 反馈），并暴露 `SupportsFragmentAtomics()` 接口。
- **[VulkanBuffer.cpp](../T_Core/src/Platform/Vulkan/VulkanBuffer.cpp#L22-L31)**
  - 为 `BufferUsage::Vertex` 和 `BufferUsage::Index` 追加 `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`，使 GPU 蒙皮 Compute Shader（`SkinMesh.shader`）可以直接以 SSBO 形式读写顶点/索引缓冲。
  - 为 `BufferUsage::Storage` 追加 `VK_BUFFER_USAGE_TRANSFER_SRC_BIT`，使 `VulkanRayTracingScene::Update` 能直接用 `vkCmdCopyBuffer` 将蒙皮后的展平三角形缓冲拷贝到 BLAS 构建输入缓冲。
- **[VulkanMesh.h](../T_Core/src/Platform/Vulkan/VulkanMesh.h#L20-L24)**
  - 新增 `VertexBuffer()` 和 `IndexBuffer()` 只读访问器，供 `VulkanRayTracingScene::RecordSkinning` 绑定蒙皮输入/输出缓冲。

### 1.2 着色器反射与顶点流裁剪

- **[RHIShaderReflection.h](../T_Core/src/Platform/RHI/RHIShaderReflection.h#L64-L98)**
  - `ShaderReflection` 新增 `uint32_t VertexInputMask = UINT32_MAX` 与 `UsesVertexInput(uint32_t location)`。因为 `Vertex` 结构体携带骨骼 ID/权重（location 5/6），但经过预蒙皮后的普通光栅化 Shader 并不声明这两个输入，记录掩码后可按需裁剪，避免 Vulkan 验证层报错，同时保留自定义 Shader 主动读取骨骼流的能力。
  - `IsSceneTexture` 将 `"u_SurfelProbes"` 加入场景系统纹理列表，防止材质参数反射将其误识别为用户材质贴图。
- **[ShaderCompiler.h](../T_Core/src/Platform/ShaderCompiler.h#L36-L40)** / **[ShaderCompiler.cpp](../T_Core/src/Platform/ShaderCompiler.cpp#L320-L790)** / **[VulkanShader.cpp](../T_Core/src/Platform/Vulkan/VulkanShader.cpp#L23-L28)**
  - `CompileShaderFile` / `CompileToSpirv` 新增 `bool fragmentAtomics = false` 参数。`VulkanShader.cpp` 从 `RHIVulkanContext::SupportsFragmentAtomics()` 获取设备能力，在编译 Vulkan Fragment Shader 时自动注入 `#define TS_FRAGMENT_ATOMICS 1`。
  - `ReflectModule` 在反射 Vertex Shader 时遍历 SPIRV-Cross 的 `SPVC_RESOURCE_TYPE_STAGE_INPUT` 填充 `VertexInputMask`（遇到无 Location、结构体、数组、矩阵或 >32-bit 宽属性时回退为 `UINT32_MAX`）。
- **[VulkanPipeline.cpp](../T_Core/src/Platform/Vulkan/VulkanPipeline.cpp#L262-L285)**
  - 创建光栅管线时跳过 `!UsesVertexInput(attribute.location)` 的顶点属性，并将顶点绑定判空条件改为 `!attributeDescriptions.empty()`。

### 1.3 GPU 蒙皮与动态 BLAS/TLAS/BVH 同步

为了让动态蒙皮角色在**光栅 G-Buffer**、**光追 BLAS/TLAS** 和 **Surfel 重心坐标锚点**三处保持严格几何一致（且避免 CPU 回读与重复蒙皮）：

- **[Vertex.h](../T_Core/src/Scene/Vertex.h#L24-L25)** & **[Mesh.h](../T_Core/src/Scene/Mesh.h#L73-L99)**
  - `Vertex::Tangent` 与 `Bitangent` 默认初始化为 `{0.0f}`，防止未初始化的 NaN 污染蒙皮矩阵运算。
  - 从 `Mesh::setupMesh()` 抽出静态函数 `Mesh::CreateGPU(vertices, indices)`，供蒙皮输出网格复用统一顶点布局。
- **[Skinning.h](../T_Core/src/Scene/Skinning.h#L1-L104)**（新增）
  - 定义 `SkinPose` 与子网格状态 `SkinPose::Part`：维护骨骼矩阵数组 `matrices`、版本号 `revision`/`uploadedRevision`、设备端 `palette` SSBO，以及每个子网格独立的 `MeshGeometryId identity` 和输出 `Ref<RHIMesh> output`。
  - `Resolve()` 校验所有索引越界与顶点有限性以确定 `gpuEligible`；`Deform()` 提供与 GPU 一致的 CPU 回退蒙皮（归一化骨骼权重、`transpose(inverse(linear))` 变换法线）。
- **[Component.h](../T_Core/src/Scene/Component.h#L7-L166)**
  - `Component::MeshRender` 新增 `SetSkinningPalette(matrices)`（校验矩阵有限性、写时复制 `m_Pose`、递增 `revision` 并触发 `SceneChanges::Category::MeshGeometry`；空数组恢复绑定姿势）以及 `DrawMesh(index, mesh)`（若 GPU 蒙皮已完成提交 `drawnRevision == revision` 则直接返回 GPU 蒙皮结果，否则自动执行 CPU 回退蒙皮）。
- **[SkinMesh.shader](../res/shaders/SkinMesh.shader#L1-L81)**（新增）
  - 64 线程 Compute Shader，通过 `pc.range = {vertexCount, triangleCount, triangleOffset, stage}` 分两阶段执行：
    - `stage = 0`（`Deform`）：读取 88 字节（22 uint）绑定姿势 `BindPose`（binding 0）与 `SkinPalette`（binding 2），4 骨骼线性混合变形位置、法线、切线、副切线并写入 `DrawVertices`（binding 3）。
    - `stage = 1`（`ExpandTriangle`）：按 `Indices`（binding 1）读取变形后顶点，计算几何法线兜底并写入展平的 `Positions`（binding 4）与 `Shading` 属性（binding 5），直接供光追与 Surfel GI 消费。
- **[BVHBuilder.h](../T_Core/src/Scene/BVHBuilder.h)** / **[BVHBuilder.cpp](../T_Core/src/Scene/BVHBuilder.cpp)**
  - 新增 `GetPrimitiveLayoutKey(slot)`：对 `topologyHash ^ source.GeometryId` 和 `sourceTriangles` 做 FNV-1a 哈希，生成独立于 BLAS 分配/Refit/重建生命周期的稳定图元布局键，供 `SurfelGIPass` 的实例重映射（`InstanceRemap`）跟踪蒙皮或重建后的三角形锚点。
  - `UpdateIncremental` 针对 GPU 蒙皮走快速路径：姿态变化时仅递增 `refitCount` 或标记 `poseRebuilt = true`，不触发 CPU 变形、不重新上传静态场景几何，而是收集 `RHISkinningBatch m_Skinning`（包含每个需更新的 `Job` 与目标 `triangles`/`attribs` 缓冲），并在光追更新成功后通过 `CommitSkinning()` 将 `drawnRevision` 置为 `poseRevision`。
- **[RHIRayTracing.h](../T_Core/src/Platform/RHI/RHIRayTracing.h#L23-L75)** / **[VulkanRayTracing.h](../T_Core/src/Platform/Vulkan/VulkanRayTracing.h)** / **[VulkanRayTracing.cpp](../T_Core/src/Platform/Vulkan/VulkanRayTracing.cpp#L281-L720)**
  - `RHIRayTracingScene::Update` 新增可选参数 `const RHISkinningBatch& skin = {}`，`RHIRayTracingBuildStats` 新增 `skinnedMeshes`。
  - `VulkanRayTracingScene::RecordSkinning` 静态断言 `Vertex` 字节布局与 `SkinMesh.shader` 完全匹配（`sizeof == 88`），在 BLAS 构建/Refit 之前录制两阶段蒙皮调度，随后用 `vkCmdCopyBuffer` 将蒙皮后的展平三角形范围直接拷贝到 BLAS 临时顶点缓冲并插入 `TRANSFER -> ACCELERATION_STRUCTURE_BUILD` 屏障，实现零回读同步。

### 1.4 共享材质缓存、Alpha Cutout 与 PathTraceScene 扩展

- **[Material.cpp](../T_Core/src/Core/Material.cpp#L403-L408)**：将 `u_AlphaCutoff` 默认值初始化为 `0.0f`（避免误伤默认不透明材质）。
- **[PathTraceBaseColorCache.h](../T_Core/src/Pipeline/PathTracing/PathTraceBaseColorCache.h#L1-L52)**（新增）& **[PathTracingPass.h](../T_Core/src/Pipeline/Passes/PathTracingPass.h#L20-L250)**：将原本内联在 `PathTracingPass` 中的 `PathTraceBaseColor.shader` 贴图烘焙逻辑抽离为独立辅助类，供 `PathTracingPass` 与 `SurfelGIPass` 共同复用。
- **[PathTraceScene.h](../T_Core/src/Pipeline/PathTracing/PathTraceScene.h#L147-L173)** & **[PathTraceScene.cpp](../T_Core/src/Pipeline/PathTracing/PathTraceScene.cpp#L84-L406)**：
  - `ConvertMaterial` 读取 `u_AlphaCutoff`，若 `> 0` 则将其 `floatBitsToUint` 打包进 `out.flags` 并保留 `u_BaseColor.a`。
  - `UpdateGeometry` 将 `m_Geometry.GetSkinningBatch()` 传入 `m_RayTracing->Update` 并在成功后调用 `CommitSkinning()`，同时统计 `m_HasTransparent`（实例掩码 `0xfe`）。
  - 新增 `GetLights()`、`GetLightRevision()`（供光源树按需重建）、`GetShadingRevision()`（仅在材质/光源变化时递增，排除网格运动，用于区分“光照编辑”与“几何运动”）、`HasCutoutMaterials()`、`HasTransparentMaterials()`、`IsOpaqueRayTarget()`。
- **[PathTraceCommon.glsl](../res/shaders/include/PathTraceCommon.glsl)**：用 `#ifndef PT_CUSTOM_FRAME` 包裹 `PerPass_PathTrace` UBO 与 `u_Accum` 检查，允许 Surfel GI 复用光追公共函数而使用自定义 Frame UBO。
- **[PathTraceTraceRayQuery.glsl](../res/shaders/include/PathTraceTraceRayQuery.glsl)**：
  - 新增可覆盖的 `#ifndef PT_RAY_INSTANCE_MASK`（默认 `0xFFu`，Surfel GI 可屏蔽透明实例）。
  - 新增 `PT_QueryFlags()`：仅在 `TS_SURFEL_TRACE` 且场景实际存在 Alpha Cutout 材质（`(u_Geometry.w & 2u) != 0u`）时使用 `gl_RayFlagsNoOpaqueEXT`，否则走快速 `gl_RayFlagsOpaqueEXT`。
  - 在 `PT_IntersectScene` 与 `PT_Occluded` 中加入候选中交测试（`gl_RayQueryCandidateIntersectionTriangleEXT`），调用 `SurfelCoverage.glsl` 的 `PT_Covered()` 判定 Alpha 镂空后决定是否 `rayQueryConfirmIntersectionEXT`。
- **[MaterialSampling.glsl](../res/shaders/include/MaterialSampling.glsl)**：移除 `MaterialSampleBaseColor` 中 `(flags & 1u) == 0u` 的硬件双线性快速退出，统一走软件双线性插值，确保光栅 Alpha Test 与 Ray Query 采样纹理中心的小数 UV 权重完全一致，消除边缘镂空分歧。

---

## 2. 第二部分：Surfel GI 核心数据结构与 Binding 布局

### 2.1 核心常量与容量规格

定义于 [SurfelGIPass.h](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L683-L710) 与各 `Surfel*.glsl`：

- **[Surfel 池容量](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L20)**为 `CAPACITY = 32,768`（每个 `Surfel` 占 `96 B`，总池 `3.0 MiB`）。
- **GIBS 混合格网**：中心均匀立方体 `32×32×32`（边长 `0.16 m`，半宽 `2.56 m`）+ 6 个对数深度视锥面（每面 `32×32` 角度槽 × `192` 深度层，增长率 `1.0625`），总格网单元 `SURFEL_GRID_CELLS = 1,212,416`，单个 Surfel 最多注册 `GRID_LINKS = 64` 个单元（总注册表 `2,097,152`）。
- **密集单元与多平面均值**。常规查询最多读取 48 个圆盘。格网构建阶段复用 `u_Registrations` 的前 1,638,400 个 uint，最多容纳 1,024 个 4×4×4 子格网。未用槽位可供局部再细分，末尾 458,752 个 uint 仍供多平面 `CellMeans` 使用。
- **光线预算与分桶**：`MAX_RAYS = 131,072`（默认 `32,768`，范围 `[2048, 131072]`）；分桶数 `SURFEL_BIN_COUNT = 65,536`（12-bit 空间桶 + 4-bit 八面体方向）。
- **径向深度图谱**：每个 Surfel 占 `4×4` 纹素，图谱尺寸 `1024×512`（`RG16F` 或兼容模式 `RGBA16F`）。
- **方向引导**：每个 Surfel 维护 `6×6 = 36` 个等立体角半球直方图分桶（`GUIDE_SIZE = 36`）。
- **透明体积探针**：4 级环形 `8×8×8`（512 个/级）Clipmap，双缓冲 + 1 行头部 = `512×113` `RGBA32F` 纹理。

### 2.2 UBO、Push Constants 与 35 个 Descriptor Bindings

- **Push Constant**（`uvec4 pc.stage`）用 `x` 选择阶段。`Visualize` 用 `yz` 传递显示步长和视图类型。`FindAhead` 用 `yz` 传递有符号的横向、纵向条带宽度，`w` 传递本轮采样数。`SpawnAhead` 用 `y` 接收同一数量。
- **UBO `SurfelFrame`（Binding 0，304 B）**：包含 `invViewProj`、`viewProj`、`view`、`camera`、`gridOrigin`（按 `0.16 m` 对齐的相机格网原点）、`projection`（`x` = 单位深度世界像素尺寸、`y` = 透视标志、`z` = 光照编辑混合下限、`w` = 天空强度）、`config`（`{lightCount, width, height, rayBudget}`）、`geometry`（`{remapFlag, prevInstCount, currInstCount, flags}`，其中 `flags` 位域编码了 `multiBounce`、`hasCutout`、`probeReset`、`relighting`、`editFrame0`、`cosineOnly`、`lightcutSize << 6`）、`frame`（`{frameNumber, resetFlag, tiles.x, tiles.y}`）、`disk`（目标像素半径、世界空间最小半径、最长未使用帧数、预留）。

| Binding | 资源 | 用途 |
|---:|---|---|
| 0 | `m_FrameUBO` | 304 B 帧参数 UBO |
| 1 | `m_Output` (`u_Accum`) | 全分辨率输出 GI Irradiance（`RGBA16F`，导出给 `DeferredLight`） |
| 2 / 3 / 4 / 5 | `Materials` / `Lights` / `Sky` / `BaseColor` | 共享 `PathTraceScene` 材质、光源、天空盒与烘焙基色缓存 |
| 6 | `m_Pool` (`u_Surfels[32768]`) | 96 B/个 Surfel 主池 |
| 7 | `m_Grid` | `u_CellCounts` / `u_CellStarts` / `u_CellIds` 混合格网 CSR 结构，末尾的 `u_BuiltGridOrigin` 保存已构建格网的原点（16 B） |
| 8 | `m_Work` | 4 个原子计数器、`u_Slots`（空闲/活跃栈）、`u_LastUsed`、`u_LastScreen`、`u_Requests`、`u_Reach`（双缓冲活跃触达标记） |
| 9 / 11 / 12 / 13 | `BVHInstances` / `Triangles` / `Attribs` / `TLAS` | 硬件光追几何与加速结构 |
| 10 / 14 | `Gbuffer.Normal` / `Gbuffer.Depth` | 本帧 G-Buffer 法线与深度 |
| 15 / 26 | `m_DepthAtlas` | 1024×512 径向深度图谱（Binding 15 读写 Image，Binding 26 线性采样器） |
| 16 | `m_Candidates` | 每个 16×16 Tile 选出的缺口生成候选像素（位置+法线） |
| 17 / 18 | `m_Rays` / `m_Bins` | 光线所有者/排名/排序索引/方向/偏移/结果，及 65536 桶计数/前缀和 |
| 19 | `m_LowOutput` (`u_LowAccum`) | 1/4 面积（半宽高）低分辨率 Resolve 输出 |
| 20 | `m_RayBatches` | 每帧每个 Surfel 的本帧光线均值（`u_BatchMean`）与二阶矩（`u_BatchSecond`） |
| 21 | `m_SurfaceData` | 全分辨率重建的几何法线 `.xyz` + 深度 `.w`（`RGBA32F`） |
| 22 | `m_SurfelView` | 调试可视化输出图 |
| 23 | `m_GridBuild` | `u_TouchedCells`、复用型 `u_Registrations`、格网二级前缀和块、`u_DenseSlots`/`u_DenseCells` |
| 24 | `m_Indirect` | 5 组间接调度参数（`GridArgs`、`GridBlockArgs`、`RayArgs`、`DenseArgs`、`ActiveArgs`） |
| 25 | `m_CellMeans` | 每格单平面均值或指向 `u_Registrations` 尾部的多平面均值指针 |
| 27 / 32 | `m_Probes` / `m_ProbeUsage` | 512×113 双缓冲 SH 探针图谱与 2048 项透明片段使用反馈标志 |
| 28 / 29 | `m_DepthScale` / `m_Guide` | 每 Surfel 2 的幂次深度归一化尺度；6×6 方向引导 RGB + CDF + 状态 |
| 30 / 31 | `m_Anchors` / `m_InstanceRemap` | 每个槽位 16 B 三角形锚点和 16 B 采光法线，分两个数组存放。`u_BounceSeeds` 占 4 KiB，暂存最多 256 个反弹命中点。`u_Ahead` 占 32 KiB，保存最多 2,048 个边缘候选。绑定 31 提供实例重映射表 |
| 33 | `m_LightTree` | Stochastic Lightcuts 构建坐标系矩阵 `u_BuildFrame` 与 `2N-1` 节点数组 |
| 34 | `m_DiskStatsReadback` | 16 字节 `uvec4`，依次记录新建、删除、保留和未分配到槽位的请求数 |

### 2.3 核心结构体布局

- **`Surfel`（96 B，[SurfelGIImpl.glsl](../res/shaders/include/SurfelGIImpl.glsl#L53-L61)）**：
  - `positionRadius`（位置 + 当前半径）、`normal`（几何法线 + 历史最小半径 `minR`，用于判断放大后是否冗余）
  - `mean`（长期辐照度/π + MSME 方差衰减系数 `.a`）、`shortMean`（短期均值 + 不一致度 `.a`）、`variance`（RGB 方差 + 深度图谱是否有效标志 `.w`）
  - `state`（`x`: 出生帧号，0 表示空闲；`y`: 所在格网单元；`z`: 累计样本数上限 65535；`w`: 上次追踪帧号）
- **[锚点与采光法线](../res/shaders/include/SurfelGIImpl.glsl#L152-L201)** 共用绑定 30，按槽位分两个数组保存。`u_Anchors` 记录实例、三角面、朝向和重心坐标。`u_LightingNormal` 记录世界空间采光法线及其与几何法线的点积，增加 512 KiB。锚点创建或变形时，着色器按重心插值当前顶点法线，再用实例的逆转置矩阵变换到世界空间。退化法线回退到面法线。离屏和蒙皮网格沿用同一条路径。
- **7 个 Compute 入口 Shader 与兼容性回退**：
  - [SurfelGI.shader](../res/shaders/SurfelGI.shader) / [SurfelGICompat.shader](../res/shaders/SurfelGICompat.shader)：常规格网/滤波/引导调度（`Compat` 定义 `TS_SURFEL_RGBA_DEPTH` 以在不支持 `RG16F` Storage Image 的设备上回退 `RGBA16F`）。
  - [SurfelGIScreen.shader](../res/shaders/SurfelGIScreen.shader)：定义 `TS_SURFEL_SCREEN`，专用于屏幕重建、CellMeans、Resolve、Upsample、Visualize（不绑定读写型 `u_DepthAtlas`）。
  - [SurfelGITrace.shader](../res/shaders/SurfelGITrace.shader) / [SurfelGITraceCompat.shader](../res/shaders/SurfelGITraceCompat.shader)：开启 `GL_EXT_ray_query` 与 `TS_SURFEL_TRACE`（默认 8 候选 RIS 光源采样）。
  - [SurfelGILightcuts.shader](../res/shaders/SurfelGILightcuts.shader) / [SurfelGILightcutsCompat.shader](../res/shaders/SurfelGILightcutsCompat.shader)：额外定义 `TS_SURFEL_LIGHTCUTS`，仅在用户开启 Lightcuts 时延迟编译。

---

## 3. 第三部分：Surfel GI 单帧执行管线逐步拆解

在进入 GPU Compute 调度前，[SurfelGIPass::Execute](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L293-L412) 执行 CPU 预处理：
1. 调用 `m_BaseColors.Prepare()` 确保纹理缓存最新；
2. 若场景变更则完全重置池与状态；若仅几何变更（如新增/删除实例、蒙皮/BLAS 重建）则调用 `UpdateInstanceRemap()`，按 `{entityID, primitiveLayoutKey}` 生成旧实例到新实例的映射表 `m_InstanceRemap`（非不透明或已删除实例置为 `UINT32_MAX`）；
3. 监测天空盒或 `ShadingRevision` 变化，记录 `m_LastLightingEdit`，驱动后续 12 帧的快速重照加速（`relighting`）与 36 帧的多跳收敛下限；
4. 若开启 Lightcuts 且光源版本变更，调用 [SurfelLightTree::Build](../T_Core/src/Pipeline/Passes/SurfelLightTree.h#L59-L116) 在 CPU 构建空间光源树并上传至 `m_LightTree`；
5. 上传 `SurfelFrame` UBO 并绑定 35 个 Descriptor。

GPU 按 5 个阶段计时。正常输出最多执行 30 次 Compute Dispatch，具体数量取决于引导、透明探针、相机转动和调试开关。间接调度前会附加 `IndirectCommand` 屏障。

---

### 阶段 0：`grid/spawn` — 几何重建、锚点跟随、生成、混合格网构建与回收

1. **[Reconstruct](../res/shaders/include/SurfelGIImpl.glsl#L305-L345)**（Stage 18）用深度差分重建几何法线。夹角处仅选深度差最小的邻点可能跨面。若两侧斜率不一致且有足够的有效采样，再沿各方向多看一个像素，优先从投影深度线性延续的一侧取差分。单像素轮廓仍可回退到 G-Buffer 着色法线。
   - **[FindAhead](../res/shaders/include/SurfelLookahead.glsl#L10-L86)（Stage 32，可选）** 在清空格网前查询新露出的一侧。[LookaheadTiles](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L627-L646) 把当前前向向量（`w = 0`）投影到前后两帧未抖动的视图中，排除平移和 TAA 抖动。按视野边缘的角速度估算 12 帧的位移，上限约为半屏。约四分之一的定位射线落在屏内靠近边缘的位置，其余射线按距离从密到疏分布在屏外。靠近边缘时提高补盘概率，优先填补刚入镜的位置。正交投影、历史无效、重置、无显著转动或前后朝向夹角达到 60° 时跳过。
   - 每帧最多向当前 TLAS 发射 2,048 条定位射线，沿横向和纵向条带分层采样。斜向转动时，两条带各自向外展开，分别覆盖新露出交角的一半，定位射线总数保持不变。射线遵守 GI 实例掩码和镂空测试，屏内命中还必须通过当前 G-buffer 的位置与法线校验。用 `u_BuiltGridOrigin` 查询旧格网，低于覆盖阈值的命中才写入 `u_Ahead`。已在屏内的位置只补较大的缺口，以免新盘覆盖已经预热的圆盘。屏内和屏外的覆盖阈值最高分别为 0.2 和 0.6，空闲槽位越少越接近 0.1。超过 4 帧未更新且有效贡献权重大于 0.02 的旧圆盘可刷新 `u_LastUsed`，不改变 `u_LastScreen` 或多跳来源。
2. **`Clear`（Stage 0）**：清空上一帧触达的 `u_CellCounts`（重置帧全清 `1,212,416` 格）、清空 `65,536` 个 `u_BinCounts` 与 4 个全局计数器。
3. **`RebuildGrid`（Stage 1，[SurfelGIImpl.glsl:1743-1775](../res/shaders/include/SurfelGIImpl.glsl#L1743-L1775)）**：遍历全部 32,768 个槽位：
   - 若已死亡、未使用时间超过 `Max unused frames`（默认 180 帧）或 `RemapSurfel()` 失败，则标记 `state.x = 0` 并压入空闲栈 `u_Slots`。
   - **锚点重映射与变形响应（`RemapSurfel`，[SurfelGIImpl.glsl:206-265](../res/shaders/include/SurfelGIImpl.glsl#L206-L265)）**：用 `u_InstanceRemap` 更新实例索引，通过 `AnchorSurface` 按 `{instance, triangleAndSide, bary}` 从当前 `BVHTriangles` 重新计算世界位置与法线；若存在 Alpha Cutout 则用 [SurfelCoverage.glsl](../res/shaders/include/SurfelCoverage.glsl#L7-L17) 的 `PT_Covered()` 检查是否被镂空（镂空则直接淘汰浮空 Surfel）。若位移 `> 4r` 或法线夹角 `dot < 0.9`，重置辐照度与引导历史；若为平滑蒙皮变形，则将 `state.z` 截断到 `12` 并清零径向深度（采光法线的 `z` 分量翻号时同步重置 6×6 引导直方图以适配 Duff 基底翻转）。
   - **投影面积与半径**　`SurfelRadius` 使用面板设置的像素半径（默认 12）。开启分辨率缩放时，CPU 将其乘以 `sqrt(max(1, width × height / (1600 × 900)))` 后写入 `u_Disk.x`。透视投影下，令 `z` 为视深、`N` 为单位几何法线、`P` 为圆盘中心、`C` 为相机位置。斜面半径再乘 `1 / sqrt(clamp(abs(dot(N, P - C)) / z, 0.5, 1))`，最多扩大到 √2 倍。屏内缺口、预判入镜、反弹命中和已有圆盘共用此公式。最小世界半径取 `u_Disk.y`（默认 0.0125），最终半径受 `SurfelGridRadiusLimit` 限制。
   - **径向深度与格网**　直径超过当前 `u_DepthScale` 或小于其四分之一时，重置 4×4 深度图谱。`InsertSurfel` 将圆盘注册到所有相交格网。
4. **`Spawn`（Stage 3，[SurfelGIImpl.glsl:743-798](../res/shaders/include/SurfelGIImpl.glsl#L743-L798)）**：消费上一帧 `Resolve` 写出的每 Tile 缺口候选像素。当空闲槽位紧张（`< 1/8` 或 `< 1/16`）时，启用随机起始偏移与 2D 循环剪切排列，避免新 Surfel 扎堆在屏幕顶部。将候选像素重投影到当前 `u_SurfaceData` 校验深度/法线一致后，发射一条短法向 RayQuery（`PT_IntersectScene`）获取精确 `{instance, primitive, bary, side}` 锚点，弹出空闲槽初始化 `Surfel` 并插入格网。
   - **[SpawnAhead](../res/shaders/include/SurfelLookahead.glsl#L88)（Stage 33，可选）** 在常规 `Spawn` 之后使用剩余槽位。按命中点预计进入屏幕边缘时的深度估算半径，减少斜视下的过密铺设。新圆盘直接参与当帧的格网构建和光照采样。离屏锚点的 `u_LastScreen` 为零，直到实际参与屏幕光照。
   - **`SpawnBounceSeeds`（Stage 34，多跳）** 在屏内缺口和边缘候选之后处理上一帧的反弹命中点。重置时清空候选。重建格网时若空闲槽位不足五分之一，同样跳过本轮补盘。其余候选共用 `RefreshAnchor` 做实例重映射和镂空复核，再用当前三角面更新位置、法线并剔除背向相机的一侧。透视投影根据表面到眼点的向量判断朝向，正交投影使用平行视线。新圆盘不会伪造屏幕可见记录。
5. **混合格网精确求交与三级前缀和构建（Stage 21–26，`PrepareGrid` -> `ScanGridCells` -> `ScanGridBlocks` -> `ScanGridSuperblocks` -> `FinalizeGrid` -> `ScatterGrid`）**：
   - [SurfelGrid.glsl](../res/shaders/include/SurfelGrid.glsl#L155-L199) 的 `SurfelDiskIntersectsCell` 将格网单元的 6 个半空间平面投影到圆盘切平面，通过精确的半平面剪裁、边最近点与两两交点测试判定**有向圆盘**是否真正与格网相交（避免 AABB 过估计浪费名额），且 `SurfelGridRadiusLimit` 保证每个圆盘最多注册 `64` 个单元。
   - 通过三级 64-wide 共享内存排他前缀和计算每个非空单元在 `u_CellIds` 中的起始偏移 `u_CellStarts`。
   - `FinalizeGrid` 对超过 `48` 个 Surfel 的溢出单元分配密集格网槽位（`u_DenseSlots` / `u_DenseCells`，上限 `1024`）。
   - `ScatterGrid` 同步构造紧凑活跃列表 `u_Slots[0..u_ActiveArgs.w-1]` 并把 Surfel ID 散列写入 `u_CellIds`。
6. **[BuildDenseGrid](../res/shaders/include/SurfelDenseGrid.glsl#L75-L153)**（Stage 31）每组 64 个线程各负责一个子格。子格碰到第 49 个相交圆盘时，再按 2×2×2 划分，中心区的格宽由 4 cm 缩至 2 cm。`u_DenseArgs.w` 逐帧清零，统计细分申请。成功分配后，列表头的最高位置位并指向八个子列表。[SurfelQuery](../res/shaders/include/SurfelDenseGrid.glsl#L20-L41) 最多跟随一次这个指针。空间耗尽时保留原来的短列表。需要细分的子格先写到工作组共享列表中，再由 64 个线程分担每个待细分子格的 8 个子列表。
7. **`MarkRetired`（Stage 14，[SurfelGIImpl.glsl:504-578](../res/shaders/include/SurfelGIImpl.glsl#L504-L578)）**：在紧凑活跃列表上运行 `RecycleSurfel`，保护 12 帧内的新生 Surfel；根据池压力与 `u_LastUsed`（包含屏幕、多跳、探针、滤波贡献）以及 `u_LastScreen` 概率回收长期未用或离屏失活的 Surfel；当格网密度 `> 48` 或半径膨胀 `r/minR > 1.5` 时，随机抽查最多 12 个邻居，若发现 `≥ 2` 个共面且更大/相近的邻居覆盖重叠，则按概率淘汰冗余 Surfel。
   - 池中空闲槽位少于四分之一且仍在申请新圆盘时，离屏已久的区域最多检查 32 个邻居。至少两个半径相近的共面邻居位于 1.2 倍较小半径内，且其中存在优先保留的邻居，才增加额外的回收概率。优先级由槽位哈希确定，避免整片同时清空。

---

### 阶段 1：`request/binning` — 自适应光线预算分配、方向引导采样与相干分桶

8. **[RequestRays](../res/shaders/include/SurfelGIImpl.glsl#L998-L1059)（Stage 4）** 给活跃圆盘分配相对权重。实际光线数由下一阶段按预算统一缩放。
   - 新盘的初始权重是 16。首次采光前每多等一帧，最低权重增加 16，上限为 72，避免低预算时未采光的新盘因无法产生屏幕反馈而持续等待。累计 1 到 8 条采光样本期间，基础权重平滑过渡到由相对噪声和短期变化决定的 1 到 24。最近两帧仍可见、超过 3 帧未采光的盘，按等待帧数逐步提高最低权重，最高为 72。
   - 预测命中且超过 4 帧未采光的旧盘可提高到 96。尚未入镜、出生不满 8 帧的新盘可提高到 72，累计 8 到 32 个样本期间逐渐撤去这部分预热加权。[OffscreenWeight](../res/shaders/include/SurfelGIImpl.glsl#L998-L1008) 按当前视锥侧面与圆心的距离调整这两种加权。在屏外 2 个半径处全额加权，接近到 1 个半径时恢复常规需求。
   - 重照时最近 8 帧内使用过的盘请求 24。超过 8 帧未使用的盘，只有在超过 12 帧未采光时才请求 1。
9. **`AllocateRays`（Stage 5，[SurfelFilters.glsl:39-49](../res/shaders/include/SurfelFilters.glsl#L39-L49)）**：使用无需 64-bit 扩展的 `umulExtended` 精确比例映射 `SurfelRayPrefix(prefix, total, budget)`，将所有请求无误差映射到 `[0, rayBudget)` 并填充 `u_RayOwners`。
10. **`PrepareRays`（Stage 29）**：根据 `u_TotalRequested` 写入间接调度参数 `u_RayArgs`。
    - `MarkRetired` 每回收一个圆盘就在 `u_GridBlockArgs.w` 中累加一次。`PrepareGridDispatch` 每帧清零该分量，间接调度只使用 `xyz`。
    - `PrepareRays` 用 `CAPACITY - u_FreeCount - u_GridBlockArgs.w` 得到保留数。`RebuildGrid` 已释放过期或失效的锚点，`MarkRetired` 不会回收当帧的新盘。新建数为 `min(u_SpawnCount, u_FreeCount)`，其余请求计入 `Unfilled requests`。
    - `u_RayArgs.w` 保存当前存活数，供下一帧减去保留数得到删除数。同一槽位被复用时，原盘计入删除，新盘计入新建。缓存重置后从空池重新统计。CPU 在下一帧已有的围栏等待结束后读取四项数据，无需额外等待 GPU。
11. **`CountBins`（Stage 6，[SurfelGIImpl.glsl:1074-1150](../res/shaders/include/SurfelGIImpl.glsl#L1074-L1150)）**：
    - `SampleDirection`：若启用 Ray Guiding 且非重照期，以混合权重 `0.5 * smoothstep(24, 128, trainedRays)` 在 6×6 引导 CDF（二分查找）与余弦半球采样之间做 MIS 混合，并输出精确混合 PDF 到 `u_RayDirection.w`。
    - 余弦采样、方向引导和概率密度计算都使用插值后的采光法线。几何法线决定圆盘朝向、射线起点偏移和遮挡半球。落到三角面背后的方向不发射射线，也不写径向深度。
    - 在圆盘内抖动起点偏移（`u_RayOffset`），用 `SurfelRayBin`（12-bit 空间莫顿/视锥分桶 `SurfelSpatialBin` + 4-bit 八面体方向）计算 16-bit 桶号（`0..65535`）并原子计数。
12. **`ScanBins` -> `ScanBinBlocks` -> `ScatterRays`（Stage 7–9，[SurfelGIImpl.glsl:1250-1280](../res/shaders/include/SurfelGIImpl.glsl#L1250-L1280)）**：两级前缀和计数排序，将原始光线索引按空间+方向相干顺序写入 `u_SortedRays`，最大化后续硬件 Ray Query 的缓存命中率。

---

### 阶段 2：`trace/integrate` — 相干光追、Lightcuts、体积探针、引导训练与时空滤波

13. **`TraceSortedRays`（Stage 10，[SurfelGIImpl.glsl:924-988, 1255-1272](../res/shaders/include/SurfelGIImpl.glsl#L924-L988)）**：
    - 按 `u_SortedRays` 顺序执行硬件 Ray Query（`PT_IntersectScene`）。未命中则采样环境天空盒；命中则计算自发光 + 漫反射基色（`PT_SampleBaseColor`）。
    - **多跳间接光（`HitIrradiance`，[SurfelGIImpl.glsl:851-919](../res/shaders/include/SurfelGIImpl.glsl#L851-L919)）**：开启 `m_MultiBounce` 时，在命中点查询周围 Surfel 格网叠加已有辐照度，并调用 `MarkBounce` 刷新命中的离屏中继 Surfel 的 `u_LastUsed`，避免中继链被回收。
    - **离屏采光**　若路径在最近 8 帧内连接到可见表面，且命中点的局部支持权重低于 0.02、共面回退权重低于 0.05，`SaveBounceSeed` 可以保存其三角形锚点。活跃槽位达到约 80% 时暂停保存。每帧把排序后的漫反射射线分成至多 256 段，每段至少 64 条（尾段可更短），随机抽一个位置。只允许该位置写入对应槽，透明探针不写入。下一帧的新圆盘要从总预算中分配自己的射线，当前命中的辐亮度不会被当作新圆盘的历史。
    - **直接光照（两条路径）**：
      - *默认 RIS 路径*：最多抽取 8 个候选光源，按 `luma(radiance * diffuseTerm)` 做蓄水池采样，仅对胜出光源发射 1 条阴影光线。
      - *Stochastic Lightcuts 路径*（[SurfelLightTree.h](../T_Core/src/Pipeline/Passes/SurfelLightTree.h) + [SurfelLightcuts.glsl](../res/shaders/include/SurfelLightcuts.glsl#L22-L139)）：CPU 端将光源变换到构建帧视图空间，分 `Local` / `Directional` 两类按 30-bit 莫顿码排序构建 `2N-1` 二叉树（`Mixed` 根确保局部光与方向光子树分离）；GPU 端 `TraceLightcut` 贪心拆分最高优先级节点至 `2..8` 个割节点，每节点由 `SampleLightSubtree` 按 `LightBound` 权重随机下探并累计精确 `pdf` 发射阴影光线，在千级光源场景下大幅降低方差。
14. **`TraceProbes`（Stage 30，[SurfelProbes.glsl:100-179](../res/shaders/include/SurfelProbes.glsl#L100-L179)，仅当场景含透明材质时执行）**：
    - 维护 4 级环形 `8×8×8` Clipmap（步长 `0.5 / 2.0 / 8.0 / 32.0 m`），每级每个探针占 `m_Probes` 的 14 行（SH 9 系数 + MSME 状态 + 世界坐标 Key + 2 个局部遮挡平面 `planeA/planeB`）。
    - `ProbeBlockers` 沿 `±X/±Y/±Z` 发射 6 条短射线记录最近的两个遮挡平面用于防漏光；新滑入的细层探针通过 `SeedProbe` 从上一帧粗层三线性播种冷启动。
    - 按噪声发射 `1..4` 条 R2 准随机球面光线调用 `TraceBounce`（若该探针被透明片段 `u_ProbeUsed` 标记使用，则把 `frame - 1` 传给 `MarkBounce` 维持离屏 Surfel 活性），将结果投影到 9 系数多项式 SH 并以 DC 分量驱动 `UpdateSurfelMean` 统一更新高阶 SH 系数。
15. **`TrainGuide`（Stage 28，[SurfelGIImpl.glsl:1309-1353](../res/shaders/include/SurfelGIImpl.glsl#L1309-L1353)，开启 Ray Guiding 时执行）**：解包 8-bit RGB × FP16 共享尺度，用本帧光线结果按 `clamp(0.22 / (2π·pdf), 0.04, 0.35)` EMA 更新对应 6×6 方向桶，重新归一化并构建带 `0.003` 均匀底噪的 `u_GuideCdf`。
16. **`Integrate`（Stage 11，[SurfelGIImpl.glsl:1356-1398](../res/shaders/include/SurfelGIImpl.glsl#L1356-L1398)）**：
    - 记几何法线为 Ng，采光法线为 Ns。仅在两个半球的交集上积分，该区域的余弦加权立体角为 `π(1 + Ng·Ns)/2`。有效方向的权重为 `w = 2 max(Ns·ω, 0) / (π (1 + Ng·Ns) pdf)`，背面方向的权重为零。成熟的多跳 Surfel 用历史均值作控制变量，累加 `baseline + (L - baseline) w`。
    - 调用 `RecordDepth` 将命中距离（按 `u_DepthScale` 归一化）以八面体菱形映射写入 4×4 `u_DepthAtlas` 的 `(z, z²)` 矩，并把本帧批量一/二阶矩写入 `u_BatchMean`、`u_BatchSecond`。
17. **`FilterAndAccumulate`（Stage 17，[SurfelGIImpl.glsl:1403-1500](../res/shaders/include/SurfelGIImpl.glsl#L1403-L1500)）**：
    - **时域前空间共享**：在高噪声或低光线数时，与同格内共面（`dot > 0.9`、平面距 `< 0.12·minR`）且双向 Chebyshev 可见的邻居共享本帧 `RayBatches`，计算有效样本数 `round(mass² / Σw²)`。在前 48 个局部样本内，若两个圆盘的法线点积至少为 0.995、平面间距小于 `0.025·minR` 且都没有近距离遮挡记录，空间核半径从通常值的两倍逐渐恢复到通常值。共享样本不计入圆盘自己的采光次数。
    - **MSME 时域滤波（[SurfelMean.glsl](../res/shaders/include/SurfelMean.glsl#L6-L40)）**：前 16 个样本走精确均值与 Welford 方差冷启动；成熟后执行基于 `shortTerm + 0.1 + 8σ` 的异常值截断（重照期放开），通过短期/长期分歧度驱动 `inconsistency` 与自适应追赶混合系数，兼顾静态收敛平滑与动态光照快速响应。

---

### 阶段 3：`resolve` — 多平面格网均值、1/4 面积汇聚与缺口选点

18. **`CellMeans`（Stage 27，[SurfelCellMeans.glsl:15-70](../res/shaders/include/SurfelCellMeans.glsl#L15-L70)）**：对每个非空单元，若单元内所有 Surfel 均无径向深度遮挡（`variance.w == 0`），则按共面条件（`dot ≥ 0.995`、平面距 `≤ 0.025·minR`）聚类为最多 `4` 个平面组计算面积加权均值（1 平面内联存 `u_CellMean`，2–4 平面存 `u_Registrations` 尾部），用于填补覆盖率不足区域而不跨薄墙漏光。
19. **`Resolve`（Stage 12，[SurfelGIImpl.glsl:584-740, 1624-1674](../res/shaders/include/SurfelGIImpl.glsl#L584-L740)）**：
    - 每 `8×8` 工作组负责一个 `16×16` 全分辨率 Tile（每线程处理一个 `2×2` 像素块的右下角代表像素），调用 `Gather(p, n, coverage)`：
      - [曲面接缝判断](../res/shaders/include/SurfelFilters.glsl#L15-L26)同时用于屏幕汇聚、多跳查询和空间滤波。当两个面的几何法线点积至少为 0.97，且采光法线偏向相邻面时，允许同一圆盘覆盖相邻面上的点。该点到圆盘平面的距离不能超过半径的 15%，连接两点的弦线还需夹在两个面之间，容差为半径的 2.5%。平面均值仍按原来的共面条件筛选。
      - 结合法线对齐权重与单边 Chebyshev 径向深度可见性（[SurfelFilters.glsl:6-13](../res/shaders/include/SurfelFilters.glsl#L6-L13) `SurfelVisibility`）以及径向核 `1 - smoothstep(0.35r, r, len)` 汇聚辐照度；未覆盖部分由 `MatchCellMean` 或内联回退补齐。
      - `MarkUsed` 通过 128 槽共享内存哈希表在工作组内去重后合并原子更新全局 `u_LastUsed` / `u_LastScreen`，大幅减少全局原子争用。
    - 轮询 2×2 块内其余子像素，捕捉 1 像素宽的前景。每个 16×16 Tile 只保留覆盖率最低的候选。生成概率为 `min(0.9 × 投影面积 / 圆盘面积, 0.85)`。近景半径达到世界空间下限时，一个圆盘可能覆盖多个 Tile，取消固定的 15% 概率下限可以减少同时申请。
    - [AlreadyCovered](../res/shaders/include/SurfelGIImpl.glsl#L662-L687) 在 `StoreGap` 中只为通过概率筛选且查询列表已满的候选复核原格子的覆盖率。它与 `Gather` 共用几何、可见性和权重计算，达到本轮阈值即停止，不更新圆盘使用时间。每帧执行 `grid/spawn` 属正常行为，实际新增量可从 `min(u_SpawnCount, u_FreeCount)` 读取。

---

### 阶段 4：`upsample` — 双边上采样与调试可视化

20. **`Upsample`（Stage 16，[SurfelGIImpl.glsl:1511-1549](../res/shaders/include/SurfelGIImpl.glsl#L1511-L1549)）**：`2×2` 代表像素直接精确拷贝；其余 3 个像素对 `u_LowAccum` 做 2×2 双边上采样（法线相似度 × 平面距离权重，预乘 alpha 插值），若双边权重归零（几何边缘）则自动回退到全分辨率 `ResolveAt(p, n)` 写入最终 `u_Accum`（`SurfelGI.Irradiance`）。若场景无材质则执行 `ClearOutput`（Stage 13）。
21. **`Visualize`（Stage 19，[SurfelGIImpl.glsl:1552-1608](../res/shaders/include/SurfelGIImpl.glsl#L1552-L1608)，可选）**：输出 5 种调试视图到 `SurfelGI.Disks`：
    - `0: Disks`（彩色圆盘 + 暗边 + 亮中心，支持 `m_VisualStride` 抽稀）
    - `1: Occupancy`（格网占用热力图，阈值 16 / 48 / 128）
    - `2: Rays / RayCount`（每 Surfel 分配光线数热力图，阈值 1 / 2 / 8）
    - `3: Guiding`（方向引导权重热力图，阈值 0.125 / 0.25 / 0.5）
    - `4: Noise`（相对噪声热力图，阈值 0.25 / 0.75 / 1.8）

---

## 4. 第四部分：渲染管线与编辑器 UI 集成

### 4.1 RenderGraph 与公共帧数据
- **[RenderGraph.cpp](../T_Core/src/Pipeline/RenderGraph.cpp#L392-L396)**：`ExecutePass` 在为读资源插入纹理 SRV/Depth 屏障前增加 `type != RGResourceType::Texture` 守卫，支持 `TransparentPass` 读取 Buffer 资源 `SurfelGI.ProbeUsage`。
- **[PassCommon.h](../T_Core/src/Pipeline/Passes/PassCommon.h#L52-L57)**：`RGFrameData` 新增 `bool SurfelGIActive` 与 `Ref<RHIBuffer> SurfelProbeFeedback`，用于跨 Pass 协调烘焙光照贴图开关与探针反馈缓冲。

### 4.2 深度预通、G-Buffer 与模型预览材质
- **[DepthPrepass.h](../T_Core/src/Pipeline/Passes/DepthPrepass.h#L89-L137)**：改为 `CullMode::Back`（防止被剔除的背面错误遮挡前景），并在延迟路径下跳过 `u_AlphaCutoff > 0` 的镂空材质，交由 `GBufferPass` 执行 Alpha Test 后写入真实深度。
- **[GBufferPass.h](../T_Core/src/Pipeline/Passes/GBufferPass.h#L221-L285)**：移除 `materials.empty()` 提前退出，改调 `ForwardMeshRenderer::EnsureMaterialSlots` 使异步导入模型立即可进 G-Buffer；并将网格绘制统一替换为 `meshrender.DrawMesh(i, mesh)` 以渲染蒙皮网格。
- **[GBuffer.shader](../res/shaders/GBuffer.shader)**：在 `MaterialParams` 中引入 `float u_AlphaCutoff`，采样保留 Alpha 并执行 `if (u_AlphaCutoff > 0.0 && base.a < clamp(u_AlphaCutoff, 0.0, 1.0)) discard;`。
- **[SceneModelPreview.shader](../res/shaders/SceneModelPreview.shader)**：移除 `#render_pass forward`，使默认模型预览材质进入延迟 G-Buffer 并参与 Surfel GI（纯前向管线仍保留原片元着色）。

### 4.3 延迟光照消费 Surfel GI
- **[DeferredLight.h](../T_Core/src/Pipeline/Passes/DeferredLight.h#L45-L624)**：
  - `Setup` 读取 `"SurfelGI.Irradiance"`；`Execute` 将可用标志写入 `DeferredLightDrawUBO::ViewPos.w`，在 Vulkan 下将贴图绑定至全屏与分块计算管线的 `binding = 26`。
  - [`ForwardOpaquePass`](../T_Core/src/Pipeline/Passes/DeferredLight.h#L1198-L1212) 中当 `m_FrameData->SurfelGIActive` 为真时暂停 `m_Lightmap.Draw()`，避免与烘焙 Lightmap 叠加重复间接光。
- **[DeferredShading.glsl](../res/shaders/include/DeferredShading.glsl)** 与 4 个延迟光照 Shader（[DeferredLight.shader](../res/shaders/DeferredLight.shader)、[DeferredDirectionalComplex.shader](../res/shaders/DeferredDirectionalComplex.shader)、[DeferredTileLightSimple.shader](../res/shaders/DeferredTileLightSimple.shader)、[DeferredTileLightComplex.shader](../res/shaders/DeferredTileLightComplex.shader)）：
  - 定义 `TS_DEFERRED_SURFEL_GI`，通过 `DeferredSurfelIrradiance(pixel, u_ViewPos.w > 0.0)` 获取 `vec4(irradiance, coverage)`。
  - 在 `EvaluateIBL` 中按 `surfel.a` 混合漫反射 IBL 与 `kD * surfel.rgb * aoFactor`（保留镜面 IBL 与 SSAO/GTAO 遮蔽）；无 IBL 时按 `surfel.a` 混合环境光与 `surf.diffuseColor * surfel.rgb * aoFactor`。

### 4.4 TAA 与透明物体体积探针
- **[TAA.shader](../res/shaders/TAA.shader)**：采样坐标改为 `ivec2 offset = ivec2(floor(u_CurrentJitter * vec2(size) + 0.5)); pixel = clamp(ivec2(gl_FragCoord.xy) + offset, ...)`, 当输入发生整像素抖动偏移时同步移动颜色、深度和速度，确保 TAA 之后的透明折射与深度测试轮廓严格对齐。
- **[ForwardMeshRenderer.h](../T_Core/src/Pipeline/Passes/ForwardMeshRenderer.h#L21-L479)**：
  - `SceneTextures` 新增 `surfelProbes` 与 `surfelFeedback`；提取 `EnsureMaterialSlots`；`VisitReadyMeshes` 改用 `renderer.DrawMesh(i, mesh)`。
  - 反射校验允许透明非 G-Buffer Shader 在 `set=0, binding=28` 声明 `SurfelProbeUsage` SSBO（未提供反馈时绑定 4 字节兜底缓冲 `m_EmptyFeedback`）；G-Buffer 材质若声明 `u_AlphaCutoff` 则开启 `depthWrite = true`。
- **[TransparentPass.h](../T_Core/src/Pipeline/Passes/TransparentPass.h#L34-L172)** & **[Transparent.shader](../res/shaders/Transparent.shader)**：
  - Pass 读取 `"SurfelGI.Probes"` 与 `"SurfelGI.ProbeUsage"`（后者同时声明 `WriteBuffer` 以同步原子写）。
  - 透明 Shader 输出世界坐标 `v_Position`，在 Vulkan 下引入 `SurfelProbes.glsl`，当 `u_Tint.a > 0` 时叠加 `tint * SampleSurfelProbes(v_Position, normalize(v_Normal))`（含 4 级平滑过渡、遮挡平面防漏光、Sloan 窗函数去振铃及 `TS_FRAGMENT_ATOMICS` 下的轮询原子反馈）。

### 4.5 编辑器 UI 与文档
- **[LightmapPanel.cpp](../SandBox/src/Editor_Panel/LightmapPanel.cpp#L369-L382)**：当 `SurfelGIActive` 为真时禁用 Lightmap 的 `Apply` 复选框并提示“Disable Surfel GI to display baked lightmaps.”。
- **[VulkanExample.h](../SandBox/src/Editor_Panel/VulkanExample.h#L92-L114)** & **[VulkanExample.cpp](../SandBox/src/Editor_Panel/VulkanExample.cpp#L24-L39)**：
  - [视口预览](../SandBox/src/Editor_Panel/VulkanExample.cpp#L406-L427) 提供间接光和 5 种调试图，支持调整圆盘显示步长，热力图附带图例。
  - [控制面板](../SandBox/src/Editor_Panel/VulkanExample.cpp#L636-L661) 新增 Surfel GI 开关、Multi-bounce、Ray Guiding、Stochastic Lightcuts、Lights per hit（2–8）、Rays per frame（2048–131072）参数控制。
  - [Surfel GI 窗口](../SandBox/src/Editor_Panel/SurfelGIPanel.h) 可从 **Window → Surfel GI**、**Render Pass Manager → Surfel GI settings...** 或视口中的 **Disks** 数字打开。窗口与原面板共用采样设置。
  - [`ExecuteRenderGraph`](../SandBox/src/Editor_Panel/VulkanExample.cpp#L790-L838) 在启用 Surfel GI 时以 `shadowsOnly = false` 更新共享 `HardwareScene`，并管理 `SurfelGIPass` 生命周期与重置。[`BuildRenderGraph`](../SandBox/src/Editor_Panel/VulkanExample.cpp#L1172-L1229) 将 `m_SurfelGI` 插入 `DeferredLight` 之前。
- [README 的 Surfel GI 章节](../README.md#surfel-gi实验功能) 说明启用条件、预算和材质限制。

---

## 5. 第五部分：自动化测试与验证体系

### 5.1 既有测试增强
- **[DefaultMaterialLightingTests.cpp](../tests/DefaultMaterialLightingTests.cpp)**：为 `SceneModelPreview.shader` 绑定单元 16 的 1×1 `GL_R32F` `u_AO` 纹理，并断言 AO 仅衰减环境光而不影响直接光。
- **[DeferredGBufferTests.cpp](../tests/DeferredGBufferTests.cpp)**：验证 Vulkan `GBuffer.shader` 顶点反射仅消费 location `0`/`4` 而未消费骨骼流 `5`/`6`；同时验证显式声明 location `5`/`6` 的自定义 Shader 能正确保留稀疏骨骼输入掩码。

### 5.2 Vulkan Surfel GI 单元测试套件

在支持 Vulkan Ray Query 的设备上，先编译工程的 Vulkan Debug x64 配置。打开 VS 2022 x64 开发者命令提示符，进入仓库根目录。以下命令依次运行俯仰专项、全部转动专项、全部 12 组测试，以及禁用透明片元反馈的兼容性测试。

```bat
tests\RunVulkanSurfelGITests.cmd --pitch-only
tests\RunVulkanSurfelGITests.cmd --turn-only
tests\RunVulkanSurfelGITests.cmd
tests\RunVulkanSurfelGITests.cmd --probe-fallback
```

`--pitch-only` 还会在小半径下压满圆盘池，再切换到大半径。测试独立扫描槽位和出生帧，核对新建、删除、保留、分配失败以及重置后的首帧，检查重复应用参数和修改预览步长不会清空缓存。

复测[第 6 节](#6-已解决的问题与复测)的其他问题时，可将第一行的 `--pitch-only` 替换为对应的单项参数。测试程序会自行创建场景，无需加载 Cornell 工程资源。

- 运行脚本：[RunVulkanSurfelGITests.cmd](../tests/RunVulkanSurfelGITests.cmd)
- 读回校验 Shader：[SurfelGIReadback.shader](../tests/shaders/SurfelGIReadback.shader)（单 Shader 并行校验间接调度参数、空闲栈、65536 桶排列与单位方向/正 PDF、原始单跳估计矩、引导光线计数、格网/密集格网/多平面 CellMeans、16 纹素径向深度图谱、4 级 SH 探针世界 Key 与冷启动计数，以及 `SurfelVisibility`、`SurfelRayPrefix`、混合格网接缝与精确圆盘求交的 GPU 单元测试）。
- 主测试程序：[VulkanSurfelGITests.cpp](../tests/VulkanSurfelGITests.cpp)（12 组 Suite + `--probe-fallback` 模拟无 `fragmentStoresAndAtomics` 设备）：
  1. **`Suite::Preview`**：验证 `ModelPreview` 序列化、有/无 `DepthPrepass` 进入延迟 G-Buffer 接收 Surfel GI、纯前向兼容、背面剔除不误遮挡、显式前向 Shader 绕过 G-Buffer、异步空槽自动填充。
  2. **`Suite::Skin`**：双骨骼含非法骨骼 ID（`-1`/`41`）的共享网格双实例测试：验证 20 步增量姿态 GPU 蒙皮 + BLAS Refit（`blasBuilt == 0`、`ShadingRevision` 不变）、与 CPU `BVHBuilder` 误差 `< 1e-5`、Surfel 锚点跟随误差 `< 0.0002`、NaN 姿态抛异常不污染网格、全 BLAS 重建不重分配静态缓冲、实例销毁与退回绑定姿势稳定。
  3. **`Suite::Cutout`**：2×1 Alpha Cutout 纹理测试：验证光栅 Alpha Test 与 Ray Query 锚点/次级命中/阴影光线一致、UV 偏移自动淘汰新开孔上的浮空 Surfel、1 像素细前景条带在 1/4 分辨率 Resolve 下仍可生成 Surfel、材质切透明后精准淘汰原不透明锚点。
  4. **`Suite::Guiding`**：地平线小亮窗解析参考对比（128×128 数值积分）：验证自适应光线分配、余弦与引导均值均在解析解 8% 内、引导使单光线方差降至 `< 0.7×` 且命中率提升 `> 1.5×`。
  5. **`Suite::Lightcuts`**：验证单灯不建树；混合方向/点/聚光/矩形面/圆盘面光 8 割与 RIS 一致；1400 灯场景下 4 割方差降至 `< 0.3×`、命中率 `> 5×`；相机移动/切割与几何变换不重建光源树、光源移动触发重建、280 重合莫顿码能量守恒。
  6. **`Suite::Energy`**：128 等分方向光蓄水池守恒、3 档预算（2K/32K/128K）守恒、1400 异质光 RGB 无偏、闭合漫反射盒（`albedo=0.92, emission=0.1`，解析解 `1.25`）600 帧收敛误差 `< 4%` 且关灯 200 帧内衰减至 `< 10%`。
  7. **`Suite::Probes`**：均匀红天 + 大透明接收面：验证 4 级环形探针世界 Key 完整（512/级）、滚动暴露细探针从粗层播种、跨越 3 个 Clipmap 过渡区与负坐标回绕无跳变。
  8. **`Suite::Main`**：端到端综合测试——开关与 Lightmap 互斥、独立于 `ShadowTLAS` 运行、SSAO 保留、径向深度遮挡与快速衰减、刚体位移跟随、纯自发光多跳中继与 3 跳接力链（每帧推进 1 跳、12 帧重照后第 13 帧恢复引导、240 帧离屏保活与空视口清零）、密集格网缩放裁剪与薄墙双面 CellMeans、以及透明玻璃在有无 `SupportsFragmentAtomics()` 下的离屏中继保活差异。
  9. **`Suite::Sphere`** 用离屏发光墙照亮程序生成的 UV 球，再做非均匀缩放。测试检查圆盘朝向与采光法线、光线 PDF、背面裁剪、曲面覆盖、平行薄层和硬折边。单独运行可用 `tests\RunVulkanSurfelGITests.cmd --sphere-only`。
  10. **`Suite::Close`** 用垂直相交的墙和地板复现 Cornell 近景。相机在 48 帧内推近，停住 80 帧后再连续测 32 帧。测试要求有子格触发二次细分，新增圆盘总数不超过 16 个，全屏没有覆盖缺口或异常暗点，中心 8×8 的红通道均值帧间绝对差之和低于亮度总和的 1%。单独运行可用 `tests\RunVulkanSurfelGITests.cmd --close-only`。
  11. **`Suite::Turn`** 固定视点并开启 TAA 抖动，以 2°/帧从 −30° 横转至 +30° 再返回。去程每帧 32,768 条间接光射线，回程 8,192 条。每帧核对实际光线数与新露出一侧的 16 像素，要求 GI 覆盖缺口低于 0.5%、异常暗点低于 1%、单帧最差缺口低于 8%。中途还检查未入镜的锚点已有采光且没有伪造屏幕反馈，以及超过 75% 即将重新入镜的旧锚点在最近 8 帧得到更新。最后同时以每帧 2° 水平转动和 1.5° 仰角转动，检查右上角两个轴都超出视野的位置已有独立采光的圆盘。单独运行 `tests\RunVulkanSurfelGITests.cmd --turn-only`。
  12. **[`Suite::Pitch`](../tests/VulkanSurfelGITests.cpp#L508-L734)** 在一个开口朝向相机的五面盒子中，使用 Cornell 的相机位置、偏航角和 45° 垂直视场角。1920×1080、每帧 32,768 条射线，开启多跳，关闭抖动。先确认没有入镜的天花板已有采光，再抬头和低头各 60 帧。读回上下各 16 行，逐帧核对光线预算和有效几何。两个方向的平均 GI 缺口必须低于 0.5%，单帧最差低于 5%，同角度的整条边缘亮度差低于 8%。
      - 再把相机固定在盒内，抬头和低头各测 32,768 和 8,192 两种预算。每轮单独重置并预热 48 帧，从 −20° 或 +20° 开始，以每帧 1.5° 转动 10 帧。只比较同一面墙上圆心投影距入镜边缘 0 到 24 像素与 72 到 144 像素的两组圆盘。每帧边缘与内侧的每盘射线数之比必须在 0.6 到 1.5 之间，整段比值与 1 的平均绝对偏差小于 0.25。同时检查边缘 GI 的覆盖率和亮度。仍在视野内的屏幕新盘不能连续 6 帧以上没有首次采光。`--pitch-only` 可单独运行这一组，`--turn-only` 同时运行 `Turn` 和 `Pitch`。

### 5.3 Crytek Sponza 真实场景基准验证

Sponza 基准需要另行提供场景文件。把示例中的路径替换为本机 OBJ 路径。第一条命令检查贴图材质、运动、重照和薄墙遮挡，第二条检查默认预览材质。

```bat
tests\RunVulkanSurfelGISponza.cmd "path\to\sponza.obj"
tests\RunVulkanSurfelGISponza.cmd "path\to\sponza.obj" --model-preview
```

- 运行脚本：[RunVulkanSurfelGISponza.cmd](../tests/RunVulkanSurfelGISponza.cmd)
- 辅助 Shader：[SurfelGISponzaProbes.shader](../tests/shaders/SurfelGISponzaProbes.shader)（32×18 屏幕探针捕获、运动重投影追踪与 65536 桶光线统计）、[SurfelGIViewCapture.shader](../tests/shaders/SurfelGIViewCapture.shader)（2× 下采样色调映射并导出 PPM 图像）。
- 基准程序：[VulkanSurfelGISponza.cpp](../tests/VulkanSurfelGISponza.cpp)，除默认模式外还支持 7 个可选参数。默认模式 / `--single-bounce` / `--lightcuts`（GPU 分阶段计时 + 运动稳定性 + 2× 重照/关灯响应 + 2 cm 薄墙防漏光 `≤ 5%`）、`--model-preview`、`--capture-views`、`--budget-sweep`（2K–128K 预算与分桶统计 CSV）、`--convergence`（4 次独立冷启动对比 384 帧 128K 光线参考）、`--resolution-sweep`（1281×721 至 4K 多分辨率镜头切换覆盖率与回收验证）。

---

## 6. 已解决的问题与复测

启用 Surfel GI 后，[视口 **Preview** 旁](../SandBox/src/Editor_Panel/VulkanExample.cpp#L355-L374)和 [**Surfel rays per frame** 下方](../SandBox/src/Editor_Panel/VulkanExample.cpp#L648-L650)都会显示 `Disks 存活数 / 32768`。这个数字取自上一帧，包含离屏保留的圆盘，不受 **Disk display stride** 影响。 需要判断是否满池时，点击数字打开[圆盘统计和参数窗口](#圆盘统计与满池排查)。

在视口 **Preview** 中先区分覆盖不足和亮度变化。

- 选 **Surfel GI (irradiance)**，用 RGB 看间接光，用 A 看覆盖率。A 接近 1 时仍可能出现采光噪声。
- 选 **Surfel disks**，将 **Disk display stride** 从默认的 `8` 改为 `1`，显示全部可见圆盘。抽稀显示会留下空隙，格网均值也能补足局部光照，所以圆盘图上的空隙和 GI 缺口并不一一对应。
- 选 **Surfel ray count**，检查已入镜的圆盘在当前帧分到的采光射线数。

以下记录来自 2026-12-17 至 18 日的 Vulkan 测试。每组截图分别对照该问题修复前后的结果。Cornell 盒子的截图来自引擎场景，[自动回归](#52-vulkan-surfel-gi-单元测试套件) 使用可重复生成的测试几何，统计区域会单独标明。

### 6.1 转动相机时新露出的边缘出现条带

固定视点向右转时，**条带贴着右边缘移动**。正常画面、间接光和圆盘视图都能看到，向左转时换到另一侧。格网会跟随相机位置移动，但距离相机近并不保证圆盘已经生成或刚刚采过光。

- **首次入镜时**，屏幕外没有 G-buffer。原先第 N 帧的 `StoreGap` 发现缺口，第 N+1 帧的 `Spawn` 才能补盘。相机继续转动，下一片新表面又会经历同样的等待。
- **转回旧区域时**，离屏圆盘仍在格网里，但部分圆盘已多帧没有分到采光射线。只补新盘会留下旧的亮度估计。

[LookaheadTiles](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L627-L646) 用未抖动的相机朝向预测下一段可见区域。[FindAhead 和 SpawnAhead](../res/shaders/include/SurfelLookahead.glsl) 在即将入镜的一侧查询真实三角面，斜转时两条边各覆盖交角的一半。屏内缺口优先使用空闲槽，剩余槽位用于当帧提前建盘。对已有覆盖但长时间未采光的离屏圆盘，[Request](../res/shaders/include/SurfelGIImpl.glsl#L998-L1059) 提高其采光优先级。对于这些旧圆盘，预测命中只刷新使用时间，屏幕可见时间和多跳贡献的来源帧保持不变。

#### Cornell 盒子横转对照（2026-12-17）

在 RTX 4060 上以 1280×720 渲染，开启多跳和方向引导，关闭 TAA，每帧 32,768 条间接光射线。相机位置为 `(0, 1.25, 0.75)`，垂直视场角 45°，朝向为 `(sin θ, −0.2, −cos θ)`。静止 64 帧后用 60 帧将 θ 从 −65° 转到 +65°，停 16 帧后原路返回。

**第 72 帧的白色箱体右边缘**最容易看出差别。左列为修复前，右列为修复后。从上到下依次为合成画面、间接光和圆盘。

![Cornell 横转前后对照，右列白色箱体边缘的缺盘和亮斑明显减少](assets/surfel-gi/cornell-turn.png)

| 去程 60 帧的统计范围 | 修复前 | 修复后 |
|---|---:|---:|
| 最右 16 px 的 GI 覆盖缺口 | 41,571 / 172,766（24.06%） | 0 / 172,766（0%） |
| 最右 16 px 的圆盘覆盖率 | 0% | 99.12% |
| 最右 96 px 的间接光往返亮度差 | 30.75% | 9.17% |
| 最右 96 px 的合成画面往返亮度差 | 6.38% | 2.00% |

[逐帧数据 CSV](assets/surfel-gi/cornell-turn.csv) 每个版本各 60 行。每个 2×2 像素块采一个点，只计来回同一视角都有几何表面的点。GI 的 A 通道低于 0.99 计为缺口。往返亮度差为同角度亮度绝对差之和除以回程亮度之和，间接光按覆盖率加权。表中比值按 60 帧的分子、分母分别求和后相除，CSV 最后两列给出各帧的比值。

往返亮度差衡量相同视角的一致性，也受采样噪声和多跳收敛影响。**0% 缺口仅适用于这条路线的最右 16 px**，整幅画面仍有 306 / 13,823,965 个采样点覆盖不足。

提前采样是本项目的扩展。转动时每帧最多额外发射 2,048 条几何定位射线，间接光预算保持不变。关闭调试图单独计时，去程 Surfel GI 耗时中位数从 1.13 ms 增至 1.28 ms，静止时两版约为 0.80 ms。

**只有透视相机连续转动时才会发射边缘定位射线。** 纯平移、仅有 TAA 抖动、正交投影、历史无效或单帧转向达到 60° 时跳过预测。多跳反弹命中点的收集不依赖相机运动。突然切镜后，缺少历史的新区域仍需积累光照。

[`--turn-only`](../tests/VulkanSurfelGITests.cpp#L735-L840) 在开启 TAA 抖动的平面场景中检查左右边缘。去程和回程均未测到缺口或异常暗点。回程预算降到每帧 8,192 条射线后，检查 583 个即将重新入镜的旧圆盘在最近 8 帧内是否得到更新。仅提前补盘时有 292 个更新，加上旧盘优先刷新后，全套回归和单项复测分别有 565 个和 561 个更新，均超过 75% 的通过阈值。斜向测试在右上角视野外检测到 251 个已有采光且没有屏幕反馈的圆盘。

#### Cornell 盒子俯仰对照

从盒子外往里看，低头再抬头时，画面上沿会跟着视野移动一整条暗带。转回地面时问题出现在下沿。2026-12-18 用 `Assets/CornellBox.tscene` 对照了横转修复后的 `d7da834` 和盒外俯仰修复版。下列数据记录的是调整盒内 RayCount 之前的结果。

**上沿缺盘和整条偏暗有两个原因。**

- 斜看地面和天花板时，同样一块屏幕投影到更大的表面。旧版按视深决定半径，在 1080p 的第 105 帧申请了 1,692 个新圆盘，当帧只有 364 个空闲槽位。修复后按[投影面积](../res/shaders/include/SurfelGIImpl.glsl#L357-L377)调整半径，屏内生成、提前建盘和重新入镜用同一规则。整个往返过程的最少空闲槽位从 31 个提高到 5,527 个，池容量仍为 32,768。
- 首次入镜的圆盘即使覆盖完整，反弹命中的离屏表面也可能从未采过光。720p 大幅抬头时，旧版上沿的往返亮度差为 17.55%，关闭多跳后降到 1.71%。现在用已有漫反射射线的[真实命中点](../res/shaders/include/SurfelGIImpl.glsl#L831-L919)在[下一帧补盘](../res/shaders/include/SurfelGIImpl.glsl#L802-L826)。每帧增加一次小规模计算调度和 4 KiB 常驻候选存储，新增圆盘和其他圆盘共用采光预算。

**第 105 帧的天花板上沿**最容易看出差别。左列为修复前，右列为修复后。由上到下是正常画面、间接光、圆盘和覆盖缺口。最后一排的橙色表示 GI 覆盖率低于 0.99，黑色是盒子外的背景。上沿 4,724 个有效采样点中，缺光点从 1,933 个降到 0 个。

![Cornell 抬头时的上沿，左侧天花板的黑块与橙色缺口在右侧消失](assets/surfel-gi/cornell-pitch.png)

固定场景保存的位置 `(0.0450, 1.5566, 1.8718)`、偏航角 −88.7° 和垂直视场角 45°。在 −37.3° 静止 64 帧，60 帧抬头到 +23.7°，停 16 帧后用 60 帧原路返回，往返均经过默认俯仰角 −9.3° 附近。RTX 4060，1920×1080，每帧 32,768 条间接光射线，开启多跳和方向引导，关闭 TAA。

| 统计项 | 抬头 · 修复前 | 抬头 · 修复后 | 低头 · 修复前 | 低头 · 修复后 |
|---|---:|---:|---:|---:|
| GI 覆盖缺口 | 5,434 / 209,972 | 4 / 209,972 | 1,398 / 303,950 | 5 / 303,950 |
| 单帧最大缺口比例 | 40.92% | 0.039% | 4.04% | 0.020% |
| 整条 GI 往返亮度差 | 20.23% | 3.13% | 12.86% | 2.69% |
| 单帧最大 GI 往返亮度差 | 57.12% | 9.03% | 56.17% | 8.33% |
| 整条合成画面往返亮度差 | 8.21% | 1.26% | 2.87% | 0.75% |

[逐帧 CSV](assets/surfel-gi/cornell-pitch.csv) 按每 3×3 像素中心一点读回，抬头统计上沿 24 像素，低头统计下沿 24 像素。仅比较同角度、两次都有几何的采样点。每帧先分别求出两条边缘的线性亮度总和，再取两者差的绝对值，跨帧相加后除以反方向的亮度总和。GI 亮度乘以覆盖率。整条亮度差关注成片明暗变化，逐像素绝对差还包含局部采样噪声。第 64、140 帧作为各自方向的静止起点，不计入该方向的 60 帧汇总。没有几何时留空。

从场景保存的 **−9.3° 直接起转**，另测了两条路线。

- 抬头到 +12.7°，新旧版各测三次。上沿整段 GI 亮度差从 2.12%、2.52%、2.87% 变为 2.25%、2.20%、1.54%，三次均值从 2.50% 降到 2.00%。单帧最大亮度差的三次均值从 6.80% 降到 4.79%。第一组的整段亮度差略有增加，短距离转动仍受采样噪声影响。
- 低头到 −44.3°，下沿单帧最大 GI 亮度差从 11.92% 降到 8.20%，整段从 5.86% 降到 2.34%。

另测 2560×1440、1344×1008 每三帧转动一次、1537×917 开启投影抖动三种情况，上下沿的 GI 缺口比例均低于 0.01%。1080p 下将射线预算减到 8,192 和 2,048 条时，缺口比例同样低于 0.01%，但上沿整条 GI 往返亮度差分别升到 3.99% 和 8.39%。低预算下仍有可见的采样波动。

在同一台 RTX 4060 上另用 1600×900 的 Sponza 固定视角交替测量。两版各预热 64 帧，按 ABBA 和 BAAB 交替切换，每组 36 帧取后 24 帧，每版共 192 帧。按 Sponza 测试的分位数算法，Surfel GI 整个 Pass 的 GPU 耗时中位数从 4.61 ms 变为 4.81 ms，P95 从 6.83 ms 变为 6.84 ms。组间波动大于两版中位数之差，实际开销还会随场景和负载变化。

自动复测可运行 `tests\RunVulkanSurfelGITests.cmd --pitch-only`。它使用五面开口盒并完整读回上下各 16 行。旧版在上沿最差一帧缺光 59.93%。修复后的整套回归中，转动前天花板已有 242 个离屏采光圆盘，上沿和下沿的整条 GI 亮度差分别为 1.86% 和 2.21%。

#### 盒内原地俯仰与 RayCount

**在盒内原地抬头时，上沿出现一排黄红色的高射线圆盘。** 低头时亮带出现在下沿。即使 GI 覆盖完整，也能看到这条带。靠近墙面后，整面墙都偏暖还可能是因为可见盘数量减少。诊断时要比较同一帧边缘和内侧的每盘分配量。

[Request](../res/shaders/include/SurfelGIImpl.glsl#L1010-L1059) 先分配采光权重，屏幕合成阶段才记录旧圆盘的当帧可见性。刚进入屏幕的盘可能仍携带离屏预热权重 72 或刷新权重 96。原来新盘还会在相同帧龄成批退出固定权重 24，造成随视野边缘移动的分界线。

修复后，用当前视锥、圆盘半径和累计采光样本控制预热加权，圆盘边缘接触视野时撤去离屏加权。新盘逐步过渡到方差采样，等待首次采光的圆盘和多帧未分到射线的可见盘会得到补偿。将部分定位射线集中在视野边缘，屏内只补明显缺口。定位查询仍然每帧最多 2,048 条。采光预算、调试色标和间接光滤波范围保持不变。权重和衰减距离是本项目的调度参数。

2026-12-18 用 `Assets/CornellBox.tscene`，固定机位 `(0, 1.25, 0.75)` 和偏航 −90°，垂直视场角 45°。两轮独立启动，分别从 −45.5° 抬头至 +45.5°，以及从 +45.5° 低头至 −45.5°。起点静止 64 帧，转动 60 帧，停 16 帧，再原路返回 60 帧。1920×1080，RTX 4060，开启多跳和方向引导，关闭 TAA。对照基线是上一节的盒外俯仰修复版。

[查看开始转动时的 25 帧动图](assets/surfel-gi/cornell-inside-rays.gif)。左列为调整前，右列为调整后。上排是抬头第 66 帧的上沿，下排是低头第 67 帧的下沿。这是旧版两个方向射线比最高的帧。蓝色代表 0 条，青色 1 条，黄色 2 条，红色 8 条及以上。

![Cornell 盒内抬头与低头时的 RayCount，左列旧版边缘的黄红色高射线带在右列消退](assets/surfel-gi/cornell-inside-rays.png)

[逐帧 CSV](assets/surfel-gi/cornell-inside-rays.csv) 以 `u_LastScreen` 等于当前帧为筛选条件，包含刚在屏内创建的圆盘。读取实际分配量，计入零条并保留超过 8 条的数值。按圆心投影，分别计算距入镜边缘 0 到 24 像素与 72 到 144 像素的两组均值，再用前者除以后者。比值为 1 表示两组每盘均值相同。两轮各统计第 65 到 124 帧，表中亮度差沿用上一节的同角度往返口径。

| 指标 | 抬头修复前 | 抬头修复后 | 低头修复前 | 低头修复后 |
| --- | ---: | ---: | ---: | ---: |
| 截图帧边缘每盘射线数 | 5.48 | 1.88 | 4.48 | 1.57 |
| 截图帧内侧每盘射线数 | 1.72 | 1.75 | 1.91 | 1.75 |
| 整段边缘与内侧比值的峰值 | 3.18 | 1.35 | 2.35 | 1.27 |
| 比值与 1 的平均绝对偏差 | 0.273 | 0.058 | 0.261 | 0.063 |
| GI 覆盖缺口，分母 307,200 | 4 | 4 | 60 | 27 |
| GI 往返亮度差 | 2.49% | 2.77% | 2.59% | 2.90% |
| 合成画面往返亮度差 | 1.43% | 1.50% | 0.82% | 0.89% |

图中两帧的边缘与内侧比值分别由 3.18 降至 1.08、由 2.35 降至 0.90。整段的新版峰值出现在其他角度。逐帧校验了每轮 200 帧的相机矩阵和分配总数。重置首帧无采样，后续 199 帧每帧各分配 32,768 条。表中亮度差包含采样噪声与多跳收敛造成的变化。

在截图帧，再从 RayCount 画面读取每条边缘的 5,120 个采样点。颜色对应每盘至少 4 条射线的采样点，抬头时由 2,134 个降至 0 个，低头时由 2,782 个降至 0 个。CSV 最后一列统计显示颜色，和按盘计数的 `edge_4plus_ray_disks` 分开。靠近墙面或预算较大时，个别盘仍可分到 4 条以上，代码没有给单盘设这个上限。

[分轮数据和其他盒内机位](assets/surfel-gi/cornell-inside-runs.csv) 包含上图这一轮。固定机位的两个方向各独立运行四次。先分别求每次的峰值，再取算术平均。抬头的平均峰值从 3.165 降至 1.355，低头从 2.335 降至 1.251。**射线带减弱后，亮度一致性仍有差异。** 抬头的 GI 往返亮度差均值从 2.26% 升至 2.70%，合成画面从 1.27% 升至 1.49%。低头的 GI 亮度差从 2.75% 降至 2.67%，合成画面从 0.86% 降至 0.82%。

在默认预算下，两轮各 60 帧的入镜边缘分别新建 531 和 679 个盘，全部在出生当帧采光。把抬头预算改为每帧 8,192 条，边缘与内侧的射线比峰值由 2.98 降至 1.12。新版 537 个边缘新盘中，当帧采光 196 个，等待 1、2、3 帧的分别为 236、84、21 个。之后仍按需求分配，单帧 RayCount 显示 0 并不表示该盘没有历史光照。

还从场景保存的位置沿初始视线前进 1.25 个场景单位，停在 `(0.0730, 1.3546, 0.6385)`，静止 24 帧。接下来只调用 [ProcessMouseLook](../T_Core/src/Trans/SceneCamera.cpp#L142-L158) 输入俯仰增量。分别从 −9.3° 转到 +35.7° 和 −49.3°，新版上沿、下沿峰值均为内侧的 1.12 倍。低头的合成画面往返亮度差由 0.88% 变为 0.96%。

下列路线各做一次对照。表中列的是新露出一侧与内侧的每盘射线数之比在 60 帧内的最高值。相机坐标和俯仰角范围见分轮数据。

| 路线 | 修复前 | 修复后 |
| --- | ---: | ---: |
| 盒子中央抬头 | 1.78 | 1.10 |
| 近距离抬头 | 1.87 | 1.22 |
| 靠墙抬头 | 1.40 | 1.10 |
| 每三帧改变一次俯仰角 | 1.55 | 1.21 |
| 开启投影抖动 | 3.12 | 1.34 |

同样采用上述两段俯仰路线，按编辑器的[前进步长](../SandBox/src/Editor_Panel/VulkanExample.cpp#L516-L523)模拟按住 W 两帧和三帧，沿初始视线分别前进 1.0 和 1.5 个场景单位。停住后，抬头和低头的峰值依次为 1.19 和 1.14、1.10 和 1.12。在主测试机位以先加速后减速的方式抬头，1424×802 和 2560×1440 的峰值分别为 1.39 和 1.40。

自动复测使用 `tests\RunVulkanSurfelGITests.cmd --pitch-only`。用旧着色器运行新回归，盒外覆盖检查通过，盒内抬头射线比峰值达到 3.39，触发条带断言。最终版首次完整回归中，同一墙面上的抬头和低头峰值分别为 1.27 和 1.29。改用 8,192 条预算后，峰值分别为 1.23 和 1.17，首次采光最长等待 1 帧。计入转动专项和另外四次复测，六次运行共检查 24 组方向与预算组合。默认预算下该墙面新盘均当帧采光，低预算下最长等 2 帧。

**在编辑器中复现**

1. 加载 Cornell 盒子，使用延迟渲染，开启 `Surfel GI`、`Multi-bounce diffuse` 和 `Surfel ray guiding`，将 `Surfel rays per frame` 设为 32,768。
2. 在视口按住鼠标右键，轻点 W 进入盒子。松开移动键，保持右键按下，只沿竖直方向移动鼠标。可以先低头看地面，再抬头看天花板，然后反向操作。
3. 在 [Output](../SandBox/src/Editor_Panel/VulkanExample.cpp#L395-L424) 中选择 `Surfel ray count`，观察新露出的上沿或下沿，再对照 `Surfel GI (irradiance)` 和 `Scene color (before post)`。编辑器在 RayCount 调试视图中[关闭投影抖动](../SandBox/src/Editor_Panel/VulkanExample.cpp#L862)。

### 6.2 靠近墙角后停住仍闪烁

在 Cornell 矮箱子和地板交界处，**相机停住后仍有大量圆盘反复生成**。近景圆盘达到最小世界半径后，一个圆盘能覆盖多个屏幕块。密集子格的查询列表只返回前 48 个成员，可能漏掉已经覆盖该点的圆盘。多个屏幕块因此重复申请，旧盘回收后又要重新采光。

[密集格网](../res/shaders/include/SurfelDenseGrid.glsl) 对溢出的子格再细分。若候选所在列表仍满，[AlreadyCovered](../res/shaders/include/SurfelGIImpl.glsl#L659-L687) 会回查原格的完整列表。单个圆盘在屏幕上覆盖的块越多，每块申请新盘的概率就越低。排查时要区分调度和新增量，`grid/spawn` 每帧都会执行，实际新增圆盘数为 `min(u_SpawnCount, u_FreeCount)`。

两版使用同一条相机轨迹，均在第 64 帧停住。统计[第 177 至 240 帧的逐帧数据](assets/surfel-gi/cornell-close.csv)后，累计新增圆盘从 **3,257 个降至 2 个**，相邻帧 GI 亮度绝对差之和占当前帧亮度总和的比例从 **2.53% 降至 0.20%**。

独立的 [`--close-only`](../tests/VulkanSurfelGITests.cpp#L452-L507) 墙角测试在静止采样的 32 帧内新增 0 个圆盘，全屏无覆盖缺口或异常暗点。

<details>
<summary>查看近景圆盘与帧差热图</summary>

左列为修复前，右列为修复后。上排显示最后一帧的圆盘，下排显示 64 帧的平均相对亮度变化。暖色表示变化更大。

![静止近景修复后，地板交界处的圆盘密度下降，帧差热图中的连续高亮区域消失](assets/surfel-gi/cornell-close.png)

</details>

#### 圆盘统计与满池排查

打开 **Window → Surfel GI** 或点击视口的 **Disks** 数字。**Disk changes** 中的百分比统一按 **数量 ÷ 全池容量 × 100%** 计算。当前容量为 32,768 个槽位，包含空槽、离屏保留盘和屏内盘。预览抽稀不影响统计。

- **Current** 显示保留盘（蓝）、新建盘（绿）和当前空槽（灰）。下方的 **Empty now** 列显示当前空槽的数量和占比。
- **Previous** 显示保留盘（蓝）、本帧删除的旧盘（橙红）和上一帧空槽（灰）。悬停可查看该帧的存活数和空槽数。

每条色带的全宽都代表 32,768 个槽位。同一个槽位可以先删除旧盘再创建新盘，因此删除和新建分别画在两条色带上。

![Cornell 盒内转头时的 Surfel GI 窗口，两条色带的灰色部分表示各帧空槽](assets/surfel-gi/cornell-disk-settings.png)

上图是第 76 帧窗口显示的第 75 帧统计。保留 27,701 个（84.537%），新建 560 个（1.709%），当前空槽 4,507 个（13.754%）。删除的 507 个旧盘占全池 1.547%，与保留盘相加可还原上一帧的 28,208 个存活盘。

**Unfilled requests** 单独显示“未分配到槽位的请求数 / 生成请求总数”。下方直方图记录最近 120 个渲染帧的失败次数，最右侧为最新帧。生成先于回收，所以即使帧末有空槽，也可能发生分配失败。例如同一轮测试的第 196 帧有 2,057 次请求，其中 1,492 次未拿到槽位，随后回收了 619 个盘，帧末占用率为 98.11%。

- **Disk radius (px)** 调整目标半径（4–48 像素）。保留 **Scale with resolution** 时，1920×1080 下的默认目标半径是 14.4 像素。关闭缩放可直接输入当前分辨率下的目标半径。面板同时显示直径。更大半径能减少用盘量，也可能抹平局部细节。
- **World size and lifetime** 控制最小世界半径和最长未使用帧数。槽位紧张时可提前回收。拖动半径期间仅预览目标值，松手后才重建缓存。**Rebuild disks** 主动清空缓存，**Restore defaults** 恢复面板参数。
- 分配失败持续出现时，先把参考半径从 12 调到 16，重复同一段镜头。若静止后失败数为 0 且新建和删除已降至低位，继续对照 **Surfel ray count** 和 **Surfel relative noise**，检查采样噪声。

2026-12-18 在 `Assets/CornellBox.tscene` 内固定相机位置 `(0.045, 1.35, 0.43)`，预热 60 帧后，用 180 帧左右转动并俯仰。偏航为 `−90° + 82° × sin(2πt)`，俯仰为 `40° × sin(4πt)`，`t` 从 0 变化到 1。分辨率 1920×1080，每帧 32,768 条射线，开启多跳、引导和分辨率缩放，关闭投影抖动。下表为单次实测，调度顺序会引起波动。

| 参考半径 | 目标半径 | 发生分配失败的帧数（共 180 帧） | 单帧失败峰值 |
|---|---|---:|---:|
| 8 px | 9.6 px | 141 | 4,333 |
| 12 px | 14.4 px | 91 | 1,468 |
| 16 px | 19.2 px | 0 | 0 |
| 20 px | 24.0 px | 0 | 0 |

回到起始角度停住后，最后 60 帧四组均无分配失败。12 和 16 像素两组的间接光仍有少量逐帧变化。仅凭占用接近上限，无法把静止时的闪烁都归因于槽位不足。

固定参考半径为 16 像素，单独比较每帧 32,768、65,536 和 131,072 条射线。最后 60 帧的间接光平均相对变化依次为 0.227%、0.167%、0.118%。统计在 320×180 个采样点上对原始 GI 取亮度，逐帧计算相邻两帧亮度差绝对值之和除以本帧亮度之和，再对这 60 帧取平均。该指标反映间接光变化，未经过 TAA 和后处理。提高射线预算会增加 GPU 开销。

### 6.3 光滑球面出现色带和黑缝

**G-buffer 法线平滑，间接光却沿球面三角形分块。**逐面几何法线使采光方向跳变，严格的共面判断又拒绝了曲面相邻三角形之间的有效贡献。

[AnchorSurface](../res/shaders/include/SurfelGIImpl.glsl#L167-L201) 分开保存几何法线和插值后的采光法线。前者决定圆盘朝向、起点偏移和背面裁剪，后者用于采光与方向引导。[SurfelSmoothNeighbor](../res/shaders/include/SurfelFilters.glsl#L15-L26) 只允许符合曲面连续条件的邻面共享光照，保留硬折边和薄层的隔离。

在近景球面的 806,853 个采样点中，覆盖率为零的点从 **10,622 个降至 0 个**。[`--sphere-only`](../tests/VulkanSurfelGITests.cpp#L841-L917) 分别检查原球和非均匀缩放后的球，两次均未发现覆盖缺口或异常暗点。

<details>
<summary>查看球面法线与间接光对照</summary>

从左至右依次是 G-buffer 法线、修复前的间接光、修复后的间接光。上排看色带，下排看近景黑缝。

![球面法线连续，修复后沿经纬方向的间接光色带减弱，近景黑缝消失](assets/surfel-gi/sphere-comparison.png)

</details>

### 6.4 导入模型没有间接光

同一场景中 Cornell 材质能接收 GI，导入模型的 `ModelPreview` 却没有间接光。原预览材质强制走 Forward，异步加载的网格还可能在首次绘制时缺少材质槽。两种情况都会导致接收面没有写入 G-buffer。

[GBufferPass](../T_Core/src/Pipeline/Passes/GBufferPass.h#L221-L285) 在绘制前补齐材质槽。[ModelPreview](../res/shaders/SceneModelPreview.shader) 在延迟视图走内置 G-buffer，保留纯前向绘制能力。判断其他材质时，先看模型是否写入 `Gbuffer.Normal` 和深度。

| 材质 | 如何接收间接光 |
|---|---|
| 默认 `ModelPreview` 和写入 G-buffer 的不透明材质 | 延迟光照读取 `SurfelGI.Irradiance`。 |
| 显式指定 `#render_pass forward` 的自定义不透明材质 | 绕过 G-buffer，当前不会自动获得这条延迟 GI。要复用它，需让材质写入兼容的 G-buffer。 |
| 内置透明材质 | 通过世界坐标采样四级 SH 探针，透明片段反馈取决于设备能力。 |

`--preview-only` 在有、无深度预通时均测得覆盖率 1。[Sponza 的 `--model-preview` 测试](../tests/VulkanSurfelGISponza.cpp#L715-L776) 以 A ≥ 0.5 统计覆盖，检查了 393 个材质槽。静止时 576 个可见采样点全部获得覆盖，运动时跟踪点的最低覆盖率为 99.80%。

### 6.5 离屏传播与局部运动

| 原先的问题 | 处理方式 | 本次 Vulkan 回归 |
|---|---|---|
| 多跳路径中，离屏中继面失去贡献 | 每帧读取上一轮辐照度，沿路径传递真实屏幕来源。仍在贡献的离屏圆盘可以保留，循环反弹不会自行延长来源时间。 | `--main-only` 中 两块中继面 A、B 和接收面分别在第 1、2、3 帧首次亮起。第 240 帧仍有 355 和 386 个离屏贡献圆盘，关灯 40 帧后接收面红通道降至关灯前的 2% 以下。 |
| 移动局部物体影响全场方向引导 | 单独处理几何版本与光照版本，按实例和三角形重映射锚点。只有受影响的圆盘需要衰减或重置历史。 | `--main-only` 连续移动 120 帧，静态接收面覆盖率最低为 1，光照版本未变。 |
| 蒙皮变形后圆盘脱离表面 | 光栅和光追共用变形后的几何，锚点按重心坐标更新位置和法线。 | `--skin-only` 覆盖 20 次 BLAS 更新、双实例独立姿态和恢复绑定姿势，位置、法线和深度最大误差均低于 `2 × 10⁻⁷`。 |
| 镂空区域残留圆盘，薄墙背面漏光 | 光栅与 Ray Query 共用透明度裁剪规则，按平面和可见性筛选格网贡献。 | `--cutout-only` 中原来有 91 个锚点的区域在 UV 移动形成开孔后，残留锚点为 0。Sponza 的 2 cm 薄墙测试中，背面与受光面红通道之比为 0。 |
