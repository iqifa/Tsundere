# Surfel GI（GIBS）实现与改动完整总结文档

> [!NOTE]
> 本文档基于当前 `codex/surfel-gi` 分支（含已 rebase 到 `Sandbox` `53d4972` 之上的 8 个提交，以及当前工作区尚未提交的全部修改与新增文件），对照原始分支 `Sandbox`（`53d4972`）进行**逐文件、逐阶段、无省略**的完整拆解。

---

## 0. 总体变更概览

相对 `Sandbox`（`53d4972`），本分支累计涉及 **75 个文件**（65 个已跟踪文件修改/新增 + 10 个当前工作区未跟踪新增文件），全部围绕 **基于 Vulkan Ray Query 的 GIBS（Global Illumination Based on Surfels）实时全局光照系统** 及其配套基础设施展开：

| 模块 | 数量 | 核心职责 |
|---|---:|---|
| **RHI / Vulkan / Shader 编译器** | 12 | `fragmentStoresAndAtomics`、`shaderStorageImageExtendedFormats`、顶点输入反射裁剪、Buffer SSBO/Transfer 标记、GPU 蒙皮与 BLAS 同步 |
| **Scene / 蒙皮 / BVH / 光追场景** | 12 | `SkinPose`、`SkinMesh.shader`、增量式 GPU 蒙皮与 `layoutKey` 锚点稳定、`PathTraceBaseColorCache`、`PathTraceScene` 光源/透明/Alpha Cutout 状态 |
| **Surfel GI 核心管线与 Shader** | 18 | `SurfelGIPass`（28 个 Compute Stage）、`SurfelLightTree`、7 个入口 Shader 与 9 个 GLSL 算法库 |
| **渲染管线与编辑器集成** | 22 | `RenderGraph`、`DepthPrepass`、`GBufferPass`、`DeferredLight`、`ForwardMeshRenderer`、`TransparentPass`、`TAA`、`LightmapPanel`、`VulkanExample` |
| **测试、验证工具与文档** | 11 | 8 组 Vulkan 单元测试套件、Crytek Sponza 性能/收敛/质量基准、3 个测试 Shader、2 个 `.cmd` 构建运行脚本、`README.md` |

> [!TIP]
> **提交与工作区划分说明**：
> - 已提交的 8 个 commit 实现了基础单跳 GIBS、混合格网、径向深度、Ray Binning、MSME 时域滤波与调试视图。
> - 当前工作区未提交的改动进一步补全了 **GPU 蒙皮与动态三角面锚点跟踪**、**多跳漫反射 GI**、**6×6 方向引导（Ray Guiding）**、**Stochastic Lightcuts 光源树**、**密集格网子划分（Dense Grid）与多平面 CellMeans**、**透明物体 4 级环形 SH 体积探针** 以及 **Alpha Cutout 镂空材质支持**（同时删除了早期提交在 `doc/SurfelGI-*.md` 中的旧版文档和截图）。

### 整体单帧数据流架构

```mermaid
flowchart TD
    A["Scene / MeshRender::SetSkinningPalette"] --> B["BVHBuilder::UpdateIncremental"]
    B --> C["VulkanRayTracingScene::Update (SkinMesh.shader -> BLAS Refit/Build -> TLAS)"]
    C --> D["PathTraceScene (Lights / Materials / BaseColorCache)"]
    D --> E["DepthPrepass & GBufferPass (DrawMesh + AlphaCutoff)"]
    E --> F["SurfelGIPass: Stage 0 grid/spawn (Clear -> Reconstruct -> RebuildGrid -> Spawn -> Grid Scan/Scatter -> DenseGrid -> MarkRetired)"]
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

定义于 [SurfelGIPass.h](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L583-L609) 与各 `Surfel*.glsl`：

- **Surfel 池容量**：`CAPACITY = 32,768`（每个 `Surfel` 占 `96 B`，总池 `3.0 MiB`）。
- **GIBS 混合格网**：中心均匀立方体 `32×32×32`（边长 `0.16 m`，半宽 `2.56 m`）+ 6 个对数深度视锥面（每面 `32×32` 角度槽 × `192` 深度层，增长率 `1.0625`），总格网单元 `SURFEL_GRID_CELLS = 1,212,416`，单个 Surfel 最多注册 `GRID_LINKS = 64` 个单元（总注册表 `2,097,152`）。
- **密集单元子划分与多平面均值**：单格查询上限 `QUERY_SURFELS = 48`，超出则分配最多 `DENSE_CELLS = 1,024` 个 `4×4×4` 子格网（复用 `u_Registrations` 前 `1,638,400` uint）；`u_Registrations` 尾部剩余 `458,752` uint 复用存放多平面 `CellMeans`。
- **光线预算与分桶**：`MAX_RAYS = 131,072`（默认 `32,768`，范围 `[2048, 131072]`）；分桶数 `SURFEL_BIN_COUNT = 65,536`（12-bit 空间桶 + 4-bit 八面体方向）。
- **径向深度图谱**：每个 Surfel 占 `4×4` 纹素，图谱尺寸 `1024×512`（`RG16F` 或兼容模式 `RGBA16F`）。
- **方向引导**：每个 Surfel 维护 `6×6 = 36` 个等立体角半球直方图分桶（`GUIDE_SIZE = 36`）。
- **透明体积探针**：4 级环形 `8×8×8`（512 个/级）Clipmap，双缓冲 + 1 行头部 = `512×113` `RGBA32F` 纹理。

### 2.2 UBO、Push Constants 与 34 个 Descriptor Bindings

- **Push Constant**（`uvec4 pc.stage`）：`x` = 阶段枚举 `Stage (0..31)`，`y` = 参数（如 `m_VisualStride`），`z` = 调试视图类型 `DebugView (0..4)`，`w` = 0。
- **UBO `SurfelFrame`（Binding 0，288 B）**：包含 `invViewProj`、`viewProj`、`view`、`camera`、`gridOrigin`（按 `0.16 m` 对齐的相机格网原点）、`projection`（`x` = 单位深度世界像素尺寸、`y` = 透视标志、`z` = 光照编辑混合下限、`w` = 天空强度）、`config`（`{lightCount, width, height, rayBudget}`）、`geometry`（`{remapFlag, prevInstCount, currInstCount, flags}`，其中 `flags` 位域编码了 `multiBounce`、`hasCutout`、`probeReset`、`relighting`、`editFrame0`、`cosineOnly`、`lightcutSize << 6`）、`frame`（`{frameNumber, resetFlag, tiles.x, tiles.y}`）。

| Binding | 资源 | 用途 |
|---:|---|---|
| 0 | `m_FrameUBO` | 288 B 帧参数 UBO |
| 1 | `m_Output` (`u_Accum`) | 全分辨率输出 GI Irradiance（`RGBA16F`，导出给 `DeferredLight`） |
| 2 / 3 / 4 / 5 | `Materials` / `Lights` / `Sky` / `BaseColor` | 共享 `PathTraceScene` 材质、光源、天空盒与烘焙基色缓存 |
| 6 | `m_Pool` (`u_Surfels[32768]`) | 96 B/个 Surfel 主池 |
| 7 | `m_Grid` | `u_CellCounts` / `u_CellStarts` / `u_CellIds` 混合格网 CSR 结构 |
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
| 30 / 31 | `m_Anchors` / `m_InstanceRemap` | 16 B 三角形重心锚点 `{instance, triangleAndSide, bary}` 与实例重映射表 |
| 33 | `m_LightTree` | Stochastic Lightcuts 构建坐标系矩阵 `u_BuildFrame` 与 `2N-1` 节点数组 |

### 2.3 核心结构体布局

- **`Surfel`（96 B，[SurfelGIImpl.glsl](../res/shaders/include/SurfelGIImpl.glsl#L52-L60)）**：
  - `positionRadius`（位置 + 当前半径）、`normal`（几何法线 + 历史最小半径 `minR`，用于判断放大后是否冗余）
  - `mean`（长期辐照度/π + MSME 方差衰减系数 `.a`）、`shortMean`（短期均值 + 不一致度 `.a`）、`variance`（RGB 方差 + 深度图谱是否有效标志 `.w`）
  - `state`（`x`: 出生帧号，0 表示空闲；`y`: 所在格网单元；`z`: 累计样本数上限 65535；`w`: 上次追踪帧号）
- **7 个 Compute 入口 Shader 与兼容性回退**：
  - [SurfelGI.shader](../res/shaders/SurfelGI.shader) / [SurfelGICompat.shader](../res/shaders/SurfelGICompat.shader)：常规格网/滤波/引导调度（`Compat` 定义 `TS_SURFEL_RGBA_DEPTH` 以在不支持 `RG16F` Storage Image 的设备上回退 `RGBA16F`）。
  - [SurfelGIScreen.shader](../res/shaders/SurfelGIScreen.shader)：定义 `TS_SURFEL_SCREEN`，专用于屏幕重建、CellMeans、Resolve、Upsample、Visualize（不绑定读写型 `u_DepthAtlas`）。
  - [SurfelGITrace.shader](../res/shaders/SurfelGITrace.shader) / [SurfelGITraceCompat.shader](../res/shaders/SurfelGITraceCompat.shader)：开启 `GL_EXT_ray_query` 与 `TS_SURFEL_TRACE`（默认 8 候选 RIS 光源采样）。
  - [SurfelGILightcuts.shader](../res/shaders/SurfelGILightcuts.shader) / [SurfelGILightcutsCompat.shader](../res/shaders/SurfelGILightcutsCompat.shader)：额外定义 `TS_SURFEL_LIGHTCUTS`，仅在用户开启 Lightcuts 时延迟编译。

---

## 3. 第三部分：Surfel GI 单帧执行管线逐步拆解

在进入 GPU Compute 调度前，[SurfelGIPass::Execute](../T_Core/src/Pipeline/Passes/SurfelGIPass.h#L249-L350) 执行 CPU 预处理：
1. 调用 `m_BaseColors.Prepare()` 确保纹理缓存最新；
2. 若场景变更则完全重置池与状态；若仅几何变更（如新增/删除实例、蒙皮/BLAS 重建）则调用 `UpdateInstanceRemap()`，按 `{entityID, primitiveLayoutKey}` 生成旧实例到新实例的映射表 `m_InstanceRemap`（非不透明或已删除实例置为 `UINT32_MAX`）；
3. 监测天空盒或 `ShadingRevision` 变化，记录 `m_LastLightingEdit`，驱动后续 12 帧的快速重照加速（`relighting`）与 36 帧的多跳收敛下限；
4. 若开启 Lightcuts 且光源版本变更，调用 [SurfelLightTree::Build](../T_Core/src/Pipeline/Passes/SurfelLightTree.h#L59-L116) 在 CPU 构建空间光源树并上传至 `m_LightTree`；
5. 上传 `SurfelFrame` UBO 并绑定 34 个 Descriptor。

随后 GPU 按 5 个 Profiler 计时阶段顺序执行 **28 个 Compute Stage**（除最后 `Upsample`/`Visualize` 外，每次 Dispatch 均带 `StorageBuffer` 屏障，间接调度前附加 `IndirectCommand` 屏障）：

---

### 阶段 0：`grid/spawn` — 几何重建、锚点跟随、生成、混合格网构建与回收

1. **`Clear`（Stage 0）**：清空上一帧触达的 `u_CellCounts`（重置帧全清 `1,212,416` 格）、清空 `65,536` 个 `u_BinCounts` 与 4 个全局计数器。
2. **`Reconstruct`（Stage 18，[SurfelGIImpl.glsl:266-294](../res/shaders/include/SurfelGIImpl.glsl#L266-L294)）**：全分辨率从 `u_Depth` 计算最小深度差有限差分（`dx, dy`）重建几何法线（单像素轮廓退回 G-Buffer 着色法线），写入 `u_SurfaceData`。
3. **`RebuildGrid`（Stage 1，[SurfelGIImpl.glsl:1492-1524](../res/shaders/include/SurfelGIImpl.glsl#L1492-L1524)）**：遍历全部 32,768 个槽位：
   - 若已死亡、超过 `180` 帧未使用或 `RemapSurfel()` 失败，则标记 `state.x = 0` 并压入空闲栈 `u_Slots`。
   - **锚点重映射与变形响应（`RemapSurfel`，[SurfelGIImpl.glsl:176-226](../res/shaders/include/SurfelGIImpl.glsl#L176-L226)）**：用 `u_InstanceRemap` 更新实例索引，通过 `AnchorSurface` 按 `{instance, triangleAndSide, bary}` 从当前 `BVHTriangles` 重新计算世界位置与法线；若存在 Alpha Cutout 则用 [SurfelCoverage.glsl](../res/shaders/include/SurfelCoverage.glsl#L7-L17) 的 `PT_Covered()` 检查是否被镂空（镂空则直接淘汰浮空 Surfel）。若位移 `> 4r` 或法线夹角 `dot < 0.9`，重置辐照度与引导历史；若为平滑蒙皮变形，则将 `state.z` 截断到 `12` 并清零径向深度（法线 `z` 翻号时同步重置 6×6 引导直方图以适配 Duff 基底翻转）。
   - **半径更新与径向深度滞后重置**：视锥内按 `SurfelRadius`（基于 900p 归一化 `12 px` 屏幕覆盖半径，下限 `0.0125 m`，上限受 `SurfelGridRadiusLimit` 约束）更新半径，直径超出当前 2 的幂次 `u_DepthScale` 或小于 `0.25×` 时重置 4×4 深度图谱；随后调用 `InsertSurfel` 将圆盘注册到所有相交格网。
4. **`Spawn`（Stage 3，[SurfelGIImpl.glsl:627-678](../res/shaders/include/SurfelGIImpl.glsl#L627-L678)）**：消费上一帧 `Resolve` 写出的每 Tile 缺口候选像素。当空闲槽位紧张（`< 1/8` 或 `< 1/16`）时，启用随机起始偏移与 2D 循环剪切排列，避免新 Surfel 扎堆在屏幕顶部。将候选像素重投影到当前 `u_SurfaceData` 校验深度/法线一致后，发射一条短法向 RayQuery（`PT_IntersectScene`）获取精确 `{instance, primitive, bary, side}` 锚点，弹出空闲槽初始化 `Surfel` 并插入格网。
5. **混合格网精确求交与三级前缀和构建（Stage 21–26，`PrepareGrid` -> `ScanGridCells` -> `ScanGridBlocks` -> `ScanGridSuperblocks` -> `FinalizeGrid` -> `ScatterGrid`）**：
   - [SurfelGrid.glsl](../res/shaders/include/SurfelGrid.glsl#L155-L199) 的 `SurfelDiskIntersectsCell` 将格网单元的 6 个半空间平面投影到圆盘切平面，通过精确的半平面剪裁、边最近点与两两交点测试判定**有向圆盘**是否真正与格网相交（避免 AABB 过估计浪费名额），且 `SurfelGridRadiusLimit` 保证每个圆盘最多注册 `64` 个单元。
   - 通过三级 64-wide 共享内存排他前缀和计算每个非空单元在 `u_CellIds` 中的起始偏移 `u_CellStarts`。
   - `FinalizeGrid` 对超过 `48` 个 Surfel 的溢出单元分配密集格网槽位（`u_DenseSlots` / `u_DenseCells`，上限 `1024`）。
   - `ScatterGrid` 同步构造紧凑活跃列表 `u_Slots[0..u_ActiveArgs.w-1]` 并把 Surfel ID 散列写入 `u_CellIds`。
6. **`BuildDenseGrid`（Stage 31，[SurfelDenseGrid.glsl:67-95](../res/shaders/include/SurfelDenseGrid.glsl#L67-L95)）**：对每个溢出单元派遣 1 个 64 线程工作组（对应 `4×4×4` 子格），在 `ScatterGrid` 后已闲置的 `u_Registrations` 中原地打包每个子格最多 48 个 16-bit Surfel ID，使后续 `SurfelQuery()` 可在 O(1) 内透明切换到子格网查询。
7. **`MarkRetired`（Stage 14，[SurfelGIImpl.glsl:444-498](../res/shaders/include/SurfelGIImpl.glsl#L444-L498)）**：在紧凑活跃列表上运行 `RecycleSurfel`，保护 12 帧内的新生 Surfel；根据池压力与 `u_LastUsed`（包含屏幕、多跳、探针、滤波贡献）以及 `u_LastScreen` 概率回收长期未用或离屏失活的 Surfel；当格网密度 `> 48` 或半径膨胀 `r/minR > 1.5` 时，随机抽查最多 12 个邻居，若发现 `≥ 2` 个共面且更大/相近的邻居覆盖重叠，则按概率淘汰冗余 Surfel。

---

### 阶段 1：`request/binning` — 自适应光线预算分配、方向引导采样与相干分桶

8. **`RequestRays`（Stage 4，[SurfelGIImpl.glsl:817-840](../res/shaders/include/SurfelGIImpl.glsl#L817-L840)）**：每个活跃 Surfel 申请 `0..24` 条光线——新生/冷启动（`< 8` 帧或 `< 8` 样本）或处于 12 帧重照期申请满额 `24` 条；离屏超 8 帧仅每 12 帧维持 `1` 条；正常状态按 `max(shortMean.a, RelativeNoise)` 平滑映射到 `1..24` 条，并原子累加到 `u_TotalRequested`。
9. **`AllocateRays`（Stage 5，[SurfelFilters.glsl:26-36](../res/shaders/include/SurfelFilters.glsl#L26-L36)）**：使用无需 64-bit 扩展的 `umulExtended` 精确比例映射 `SurfelRayPrefix(prefix, budget, total)`，将所有请求无误差映射到 `[0, rayBudget)` 并填充 `u_RayOwners`。
10. **`PrepareRays`（Stage 29）**：根据 `u_TotalRequested` 写入间接调度参数 `u_RayArgs`。
11. **`CountBins`（Stage 6，[SurfelGIImpl.glsl:855-931](../res/shaders/include/SurfelGIImpl.glsl#L855-L931)）**：
    - `SampleDirection`：若启用 Ray Guiding 且非重照期，以混合权重 `0.5 * smoothstep(24, 128, trainedRays)` 在 6×6 引导 CDF（二分查找）与余弦半球采样之间做 MIS 混合，并输出精确混合 PDF 到 `u_RayDirection.w`。
    - 在圆盘内抖动起点偏移（`u_RayOffset`），用 `SurfelRayBin`（12-bit 空间莫顿/视锥分桶 `SurfelSpatialBin` + 4-bit 八面体方向）计算 16-bit 桶号（`0..65535`）并原子计数。
12. **`ScanBins` -> `ScanBinBlocks` -> `ScatterRays`（Stage 7–9，[SurfelGIImpl.glsl:1030-1060](../res/shaders/include/SurfelGIImpl.glsl#L1030-L1060)）**：两级前缀和计数排序，将原始光线索引按空间+方向相干顺序写入 `u_SortedRays`，最大化后续硬件 Ray Query 的缓存命中率。

---

### 阶段 2：`trace/integrate` — 相干光追、Lightcuts、体积探针、引导训练与时空滤波

13. **`TraceSortedRays`（Stage 10，[SurfelGIImpl.glsl:743-807, 1065-1075](../res/shaders/include/SurfelGIImpl.glsl#L743-L807)）**：
    - 按 `u_SortedRays` 顺序执行硬件 Ray Query（`PT_IntersectScene`）。未命中则采样环境天空盒；命中则计算自发光 + 漫反射基色（`PT_SampleBaseColor`）。
    - **多跳间接光（`HitIrradiance`，[SurfelGIImpl.glsl:680-738](../res/shaders/include/SurfelGIImpl.glsl#L680-L738)）**：开启 `m_MultiBounce` 时，在命中点查询周围 Surfel 格网叠加已有辐照度，并调用 `MarkBounce` 刷新命中的离屏中继 Surfel 的 `u_LastUsed`，避免中继链被回收。
    - **直接光照（两条路径）**：
      - *默认 RIS 路径*：最多抽取 8 个候选光源，按 `luma(radiance * diffuseTerm)` 做蓄水池采样，仅对胜出光源发射 1 条阴影光线。
      - *Stochastic Lightcuts 路径*（[SurfelLightTree.h](../T_Core/src/Pipeline/Passes/SurfelLightTree.h) + [SurfelLightcuts.glsl](../res/shaders/include/SurfelLightcuts.glsl#L22-L139)）：CPU 端将光源变换到构建帧视图空间，分 `Local` / `Directional` 两类按 30-bit 莫顿码排序构建 `2N-1` 二叉树（`Mixed` 根确保局部光与方向光子树分离）；GPU 端 `TraceLightcut` 贪心拆分最高优先级节点至 `2..8` 个割节点，每节点由 `SampleLightSubtree` 按 `LightBound` 权重随机下探并累计精确 `pdf` 发射阴影光线，在千级光源场景下大幅降低方差。
14. **`TraceProbes`（Stage 30，[SurfelProbes.glsl:100-179](../res/shaders/include/SurfelProbes.glsl#L100-L179)，仅当场景含透明材质时执行）**：
    - 维护 4 级环形 `8×8×8` Clipmap（步长 `0.5 / 2.0 / 8.0 / 32.0 m`），每级每个探针占 `m_Probes` 的 14 行（SH 9 系数 + MSME 状态 + 世界坐标 Key + 2 个局部遮挡平面 `planeA/planeB`）。
    - `ProbeBlockers` 沿 `±X/±Y/±Z` 发射 6 条短射线记录最近的两个遮挡平面用于防漏光；新滑入的细层探针通过 `SeedProbe` 从上一帧粗层三线性播种冷启动。
    - 按噪声发射 `1..4` 条 R2 准随机球面光线调用 `TraceBounce`（若该探针被透明片段 `u_ProbeUsed` 标记使用，则把 `frame - 1` 传给 `MarkBounce` 维持离屏 Surfel 活性），将结果投影到 9 系数多项式 SH 并以 DC 分量驱动 `UpdateSurfelMean` 统一更新高阶 SH 系数。
15. **`TrainGuide`（Stage 28，[SurfelGIImpl.glsl:1082-1126](../res/shaders/include/SurfelGIImpl.glsl#L1082-L1126)，开启 Ray Guiding 时执行）**：解包 8-bit RGB × FP16 共享尺度，用本帧光线结果按 `clamp(0.22 / (2π·pdf), 0.04, 0.35)` EMA 更新对应 6×6 方向桶，重新归一化并构建带 `0.003` 均匀底噪的 `u_GuideCdf`。
16. **`Integrate`（Stage 11，[SurfelGIImpl.glsl:1129-1167](../res/shaders/include/SurfelGIImpl.glsl#L1129-L1167)）**：
    - 对成熟的多跳 Surfel 启用**控制变量估计器**：`baseline = s.mean.rgb * (1 - smoothstep(0.10, 0.35, relVar))`，`contribution = baseline + (L - baseline) * (cos / (π·pdf))`，在不引入自归一化偏差的前提下抑制掠射角引导方差。
    - 调用 `RecordDepth` 将命中距离（按 `u_DepthScale` 归一化）以八面体菱形映射写入 4×4 `u_DepthAtlas` 的 `(z, z²)` 矩，并把本帧批量一/二阶矩写入 `u_BatchMean`、`u_BatchSecond`。
17. **`FilterAndAccumulate`（Stage 17，[SurfelGIImpl.glsl:1172-1255](../res/shaders/include/SurfelGIImpl.glsl#L1172-L1255)）**：
    - **时域前空间共享**：在高噪声或低光线数时，与同格内共面（`dot > 0.9`、平面距 `< 0.12·minR`）且双向 Chebyshev 可见的邻居共享本帧 `RayBatches`，计算有效样本数 `round(mass² / Σw²)`。
    - **MSME 时域滤波（[SurfelMean.glsl](../res/shaders/include/SurfelMean.glsl#L6-L40)）**：前 16 个样本走精确均值与 Welford 方差冷启动；成熟后执行基于 `shortTerm + 0.1 + 8σ` 的异常值截断（重照期放开），通过短期/长期分歧度驱动 `inconsistency` 与自适应追赶混合系数，兼顾静态收敛平滑与动态光照快速响应。

---

### 阶段 3：`resolve` — 多平面格网均值、1/4 面积汇聚与缺口选点

18. **`CellMeans`（Stage 27，[SurfelCellMeans.glsl:15-70](../res/shaders/include/SurfelCellMeans.glsl#L15-L70)）**：对每个非空单元，若单元内所有 Surfel 均无径向深度遮挡（`variance.w == 0`），则按共面条件（`dot ≥ 0.995`、平面距 `≤ 0.025·minR`）聚类为最多 `4` 个平面组计算面积加权均值（1 平面内联存 `u_CellMean`，2–4 平面存 `u_Registrations` 尾部），用于填补覆盖率不足区域而不跨薄墙漏光。
19. **`Resolve`（Stage 12，[SurfelGIImpl.glsl:506-624, 1403-1453](../res/shaders/include/SurfelGIImpl.glsl#L506-L624)）**：
    - 每 `8×8` 工作组负责一个 `16×16` 全分辨率 Tile（每线程处理一个 `2×2` 像素块的右下角代表像素），调用 `Gather(p, n, coverage)`：
      - 结合法线对齐权重与单边 Chebyshev 径向深度可见性（[SurfelFilters.glsl:6-13](../res/shaders/include/SurfelFilters.glsl#L6-L13) `SurfelVisibility`）以及径向核 `1 - smoothstep(0.35r, r, len)` 汇聚辐照度；未覆盖部分由 `MatchCellMean` 或内联回退补齐。
      - `MarkUsed` 通过 128 槽共享内存哈希表在工作组内去重后合并原子更新全局 `u_LastUsed` / `u_LastScreen`，大幅减少全局原子争用。
    - 额外轮询 `2×2` 块内的其它子像素（`frame % 3`）以捕捉 1 像素宽的细前景条带，随后通过 64 线程共享内存归约 `StoreGap` 选出该 `16×16` Tile 中覆盖率最低的缺口像素，按投影面积概率写入 `u_TileCandidates` 供下一帧 `Spawn`。

---

### 阶段 4：`upsample` — 双边上采样与调试可视化

20. **`Upsample`（Stage 16，[SurfelGIImpl.glsl:1266-1304](../res/shaders/include/SurfelGIImpl.glsl#L1266-L1304)）**：`2×2` 代表像素直接精确拷贝；其余 3 个像素对 `u_LowAccum` 做 2×2 双边上采样（法线相似度 × 平面距离权重，预乘 alpha 插值），若双边权重归零（几何边缘）则自动回退到全分辨率 `ResolveAt(p, n)` 写入最终 `u_Accum`（`SurfelGI.Irradiance`）。若场景无材质则执行 `ClearOutput`（Stage 13）。
21. **`Visualize`（Stage 19，[SurfelGIImpl.glsl:1307-1363](../res/shaders/include/SurfelGIImpl.glsl#L1307-L1363)，可选）**：输出 5 种调试视图到 `SurfelGI.Disks`：
    - `0: Disks`（彩色圆盘 + 暗边 + 亮中心，支持 `m_VisualStride` 抽稀）
    - `1: Occupancy`（格网占用热力图，阈值 16 / 48 / 128）
    - `2: Rays`（每 Surfel 分配光线数热力图，阈值 1 / 2 / 8）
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
- **[DeferredLight.h](../T_Core/src/Pipeline/Passes/DeferredLight.h#L45-L624,L1165-L1212)**：
  - `Setup` 读取 `"SurfelGI.Irradiance"`；`Execute` 将可用标志写入 `DeferredLightDrawUBO::ViewPos.w`，在 Vulkan 下将贴图绑定至全屏与分块计算管线的 `binding = 26`。
  - `ForwardOpaquePass` 中当 `m_FrameData->SurfelGIActive` 为真时暂停 `m_Lightmap.Draw()`，避免与烘焙 Lightmap 叠加重复间接光。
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
- **[VulkanExample.h](../SandBox/src/Editor_Panel/VulkanExample.h#L93-L120)** & **[VulkanExample.cpp](../SandBox/src/Editor_Panel/VulkanExample.cpp#L25-L40,L400-L416,L621-L656,L773-L825,L1158-L1215)**：
  - Viewport 预览下拉框新增 6 个 Surfel GI 视图（Irradiance + 5 种调试图）及热力图图例、Disk Stride 滑条。
  - 控制面板新增 Surfel GI 开关、Multi-bounce、Ray Guiding、Stochastic Lightcuts、Lights per hit（2–8）、Rays per frame（2048–131072）参数控制。
  - `ExecuteRenderGraph` 在启用 Surfel GI 时以 `shadowsOnly = false` 更新共享 `HardwareScene`，并管理 `SurfelGIPass` 生命周期与重置；`BuildRenderGraph` 将 `m_SurfelGI` 插入 `DeferredLight` 之前。
- **[README.md](../README.md#L18-L31)**：新增 `### Surfel GI（实验功能）` 章节说明功能、用法与限制。

---

## 5. 第五部分：自动化测试与验证体系

### 5.1 既有测试增强
- **[DefaultMaterialLightingTests.cpp](../tests/DefaultMaterialLightingTests.cpp)**：为 `SceneModelPreview.shader` 绑定单元 16 的 1×1 `GL_R32F` `u_AO` 纹理，并断言 AO 仅衰减环境光而不影响直接光。
- **[DeferredGBufferTests.cpp](../tests/DeferredGBufferTests.cpp)**：验证 Vulkan `GBuffer.shader` 顶点反射仅消费 location `0`/`4` 而未消费骨骼流 `5`/`6`；同时验证显式声明 location `5`/`6` 的自定义 Shader 能正确保留稀疏骨骼输入掩码。

### 5.2 Vulkan Surfel GI 单元测试套件
- 运行脚本：[RunVulkanSurfelGITests.cmd](../tests/RunVulkanSurfelGITests.cmd)
- 读回校验 Shader：[SurfelGIReadback.shader](../tests/shaders/SurfelGIReadback.shader)（单 Shader 并行校验间接调度参数、空闲栈、65536 桶排列与单位方向/正 PDF、原始单跳估计矩、引导光线计数、格网/密集格网/多平面 CellMeans、16 纹素径向深度图谱、4 级 SH 探针世界 Key 与冷启动计数，以及 `SurfelVisibility`、`SurfelRayPrefix`、混合格网接缝与精确圆盘求交的 GPU 单元测试）。
- 主测试程序：[VulkanSurfelGITests.cpp](../tests/VulkanSurfelGITests.cpp)（8 大 Suite + `--probe-fallback` 模拟无 `fragmentStoresAndAtomics` 设备）：
  1. **`Suite::Preview`**：验证 `ModelPreview` 序列化、有/无 `DepthPrepass` 进入延迟 G-Buffer 接收 Surfel GI、纯前向兼容、背面剔除不误遮挡、显式前向 Shader 绕过 G-Buffer、异步空槽自动填充。
  2. **`Suite::Skin`**：双骨骼含非法骨骼 ID（`-1`/`41`）的共享网格双实例测试：验证 20 步增量姿态 GPU 蒙皮 + BLAS Refit（`blasBuilt == 0`、`ShadingRevision` 不变）、与 CPU `BVHBuilder` 误差 `< 1e-5`、Surfel 锚点跟随误差 `< 0.0002`、NaN 姿态抛异常不污染网格、全 BLAS 重建不重分配静态缓冲、实例销毁与退回绑定姿势稳定。
  3. **`Suite::Cutout`**：2×1 Alpha Cutout 纹理测试：验证光栅 Alpha Test 与 Ray Query 锚点/次级命中/阴影光线一致、UV 偏移自动淘汰新开孔上的浮空 Surfel、1 像素细前景条带在 1/4 分辨率 Resolve 下仍可生成 Surfel、材质切透明后精准淘汰原不透明锚点。
  4. **`Suite::Guiding`**：地平线小亮窗解析参考对比（128×128 数值积分）：验证自适应光线分配、余弦与引导均值均在解析解 8% 内、引导使单光线方差降至 `< 0.7×` 且命中率提升 `> 1.5×`。
  5. **`Suite::Lightcuts`**：验证单灯不建树；混合方向/点/聚光/矩形面/圆盘面光 8 割与 RIS 一致；1400 灯场景下 4 割方差降至 `< 0.3×`、命中率 `> 5×`；相机移动/切割与几何变换不重建光源树、光源移动触发重建、280 重合莫顿码能量守恒。
  6. **`Suite::Energy`**：128 等分方向光蓄水池守恒、3 档预算（2K/32K/128K）守恒、1400 异质光 RGB 无偏、闭合漫反射盒（`albedo=0.92, emission=0.1`，解析解 `1.25`）600 帧收敛误差 `< 4%` 且关灯 200 帧内衰减至 `< 10%`。
  7. **`Suite::Probes`**：均匀红天 + 大透明接收面：验证 4 级环形探针世界 Key 完整（512/级）、滚动暴露细探针从粗层播种、跨越 3 个 Clipmap 过渡区与负坐标回绕无跳变。
  8. **`Suite::Main`**：端到端综合测试——开关与 Lightmap 互斥、独立于 `ShadowTLAS` 运行、SSAO 保留、径向深度遮挡与快速衰减、刚体位移跟随、纯自发光多跳中继与 3 跳接力链（每帧推进 1 跳、12 帧重照后第 13 帧恢复引导、240 帧离屏保活与空视口清零）、密集格网缩放裁剪与薄墙双面 CellMeans、以及透明玻璃在有无 `SupportsFragmentAtomics()` 下的离屏中继保活差异。

### 5.3 Crytek Sponza 真实场景基准验证
- 运行脚本：[RunVulkanSurfelGISponza.cmd](../tests/RunVulkanSurfelGISponza.cmd)
- 辅助 Shader：[SurfelGISponzaProbes.shader](../tests/shaders/SurfelGISponzaProbes.shader)（32×18 屏幕探针捕获、运动重投影追踪与 65536 桶光线统计）、[SurfelGIViewCapture.shader](../tests/shaders/SurfelGIViewCapture.shader)（2× 下采样色调映射并导出 PPM 图像）。
- 基准程序：[VulkanSurfelGISponza.cpp](../tests/VulkanSurfelGISponza.cpp)，支持 7 种模式：默认 / `--single-bounce` / `--lightcuts`（GPU 分阶段计时 + 运动稳定性 + 2× 重照/关灯响应 + 2 cm 薄墙防漏光 `≤ 5%`）、`--model-preview`、`--capture-views`、`--budget-sweep`（2K–128K 预算与分桶统计 CSV）、`--convergence`（4 次独立冷启动对比 384 帧 128K 光线参考）、`--resolution-sweep`（1281×721 至 4K 多分辨率镜头切换覆盖率与回收验证）。
