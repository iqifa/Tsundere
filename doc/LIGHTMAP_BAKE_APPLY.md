# 静态光照贴图的 Bake 与 Apply

在检视器里将接收或遮挡间接光的网格实体标为 **Static**。打开 **Window → Lightmap**，选择每个采样点的射线数并点 **Bake**，后台完成后勾选 **Apply**。保存场景会一起保存图集与开关，重新打开可以直接显示。新增光照项是一次漫反射反弹和可见自发光面的贡献，适合观察彩色反射光与间接阴影。场景里的实时灯继续负责直接光与高光。

## 从场景到屏幕

```mermaid
flowchart TD
    A["活动静态网格、实例变换、材质、场景灯光"] --> B["主线程 Gather 快照"]
    B --> C["后台 BuildSceneBVH 构建遮挡数据"]
    C --> D["逐个子网格实例生成三角形 UV 图块"]
    D --> E["余弦半球射线寻找反弹面"]
    E --> F["反弹面自发光 + 灯光可见性与漫反射"]
    F --> G["按图集峰值归一化，保存线性 RGBA8 与 HDR 范围"]
    G --> H["Bake 完成后在主线程发布"]
    H --> I["SceneSerializer 保存或加载 .tscene"]
    H --> J["Apply 勾选"]
    I --> J
    J --> K["Geometry 或 ForwardOpaque 绘制末尾"]
    K --> L["原场景深度相等处累加到 HDR SceneColor"]
    L --> M["透明渲染、TAA、后处理"]
```

## 分段实现

| 修改位置 | 数据与行为 | 设计理由 |
| --- | --- | --- |
| `T_Core/src/Panels/EditorWindows.h`、`ImGuiLayer.cpp`、`ComponentInspectors.h` | Window 菜单增加 Lightmap，Static 勾选变化通知 InstanceSet。 | 沿用引擎已有实体静态标记；烘焙期间改变参与对象可被检测。 |
| `SandBox/src/Editor_Panel/LightmapPanel.cpp`、`VulkanExample.h/.cpp` | `DrawLightmapPanel` 管理工作线程、射线数和 Apply 开关。在主线程逐帧轮询 future，对比场景 Revision 和 SceneChanges。若切换场景或改动参与数据，丢弃本轮结果并提示重试。 | 耗时射线查询离开 UI 线程，失败不会覆盖上次成果。成功重新烘焙后新图集先进入待应用状态。 |
| `T_Core/src/Scene/LightmapBake.h/.cpp` 的 `Gather`、`StartBake` | 仅采集层级启用、标记 Static 的活动子网格；排除透明和 Unlit 材质、不可逆变换。几何按 Mesh 去重，实例单独保存世界矩阵、稳定 UID、SourceIndex 和材质。复用 `GatherLocalLights`、`ExtractMaterial`；快照后工作线程不持 ECS、RHI 或材质对象。 | 同一模型多个实例能收到不同反射光。模型尚在加载时提示重试，防止生成看似成功但缺物体的图集。 |
| 同文件 `Incident`、`Bounce` | 使用现有 CPU TLAS/BLAS 查询。主射线按余弦加权半球采样；命中点收到方向灯、点灯、聚光灯和面光源后，向光源再投一条有限长度遮挡射线。解析灯贡献乘反弹面漫反射色和 `(1-metallic)/π`，再加自发光。射线未命中时贡献为零。 | 只有命中一次静态表面后才计入解析灯光，开启 Apply 不会把接收面原有的实时直接光再加一遍。 |
| 同文件 `BakeAtlas` 与 `LightmapData.h/.cpp` | 每个子网格实例有独立正方形纹理。每个三角形分到 6×6 图块，三条边的顶点位于 texel 中心，内部有 10 个重心采样点。外侧及斜边填充最近的边缘值。图块位置只取决于三角形顺序。 | 自动生成不重叠 UV，适用于缺少 UV2 或 UV0 平铺的模型；边缘填充供线性过滤，材质 UV0 仍可独立平铺。 |
| `T_Core/src/Scene/Scene.h`、`SceneSerializer.h`、`LightmapData.cpp` | Scene 拥有 CPU 结果。带图集的场景使用版本 8，末尾写入 Apply 状态、实体 UID、子网格编号、三角形数、几何指纹、变换、峰值和十六进制像素。无图集仍保存为版本 7。加载版本 3～7 默认无图集。读入时先校验整份文件再替换当前场景。 | 模型共享、材质共享、重开编辑器都不混用贴图。无需管理额外旁文件。限额及截断、重复标识、非有限参数检查避免部分载入。 |
| `T_Core/src/Pipeline/Passes/LightmapApply.h` 的 `PrepareGeometry`、`BindReceiver` | 首次应用时生成带图集 UV 和材质 UV 的独立轻量网格，上传图集与接收材质常量。运行时按实例静态标记、活动状态、网格身份/版本、几何指纹与变换校验；每种资源只在变化时重建。 | 实例的烘焙纹理与共享模型分离；变换或拓扑改动后的接收体不会误用旧图。 |
| `GeometryPass.h`、`DeferredLight.h` 内 `ForwardOpaquePass`、`res/shaders/LightmapApply.shader` | 在各自不透明阶段末尾，用同一抖动相机矩阵和深度 Equal 重绘静态表面。着色器解码图集峰值，乘当前材质漫反射颜色与基色纹理。颜色采用 One + One 混合，输出透明度与速度增量均为零；前向路径沿用当前 MSAA 样本数。 | 光照在透明、TAA、色调映射之前进入线性 HDR 图像，保持原有深度、覆盖率和运动矢量。管线使用独立的纹理与常量绑定。 |

## 成本和边界

- 图集 texel 总数上限为 4,194,304，内存中的每 texel 为四字节，场景文本中的每字节用两位十六进制保存。图集按实例使用同一峰值还原 HDR，极亮与极暗区域同时出现时有 8 位量化误差。
- 面板每个有效采样点允许 4～64 条半球射线。三角形获得相同 UV 面积，特别大的三角形可出现低频细节不足。提高射线数能减少积分误差；需要更密空间采样时可细分接收几何。
- 反弹面的材质使用常量基色、金属度和自发光；接收面的基色纹理、平铺和偏移在运行时取样。面光源使用带面积与朝向的中心近似，点灯和聚光灯使用距离、范围与锥角衰减。烘焙为单次漫反射，不包含环境贴图反弹、镜面焦散或多次反弹。路径追踪继续使用自己的积分器。
- 图集是静态快照。编辑灯光、遮挡者或反弹材质后重新 Bake 可更新场景间接光。关闭 Apply 可以随时查看纯实时结果。

## 验证

从仓库根目录运行，先生成并构建 OpenGL Debug x64，再在 x64 VS Developer Prompt 中执行 `tests\RunLightmapTests.cmd`、`tests\RunActivationTests.cmd OpenGL_For_Render`。切换 Vulkan 时使用 `premake5 vs2022 --renderer=vulkan`，重新构建。

| 检查 | 实际结果 |
| --- | --- |
| 新增 `tests/LightmapTests.cpp` | 大面积红色自发光面得到线性 2.0 的图集值。加入黑色遮挡板后降到零。绿色方向光经静态表面反弹得到绿色贡献，移开反弹面后实时直射单独不产生图集能量。 |
| 场景与旧版本 | 版本 8 的 Apply 状态、像素往返一致。截断图集被拒绝。原有 ActivationTests 的启用层级、旧场景版本与场景往返检查通过。 |
| GPU 回读 | AMD Radeon RX 7800 XT，OpenGL 4.6 隐藏上下文。基线 0.25 加图集 2.0 得到红通道 2.25。前景遮挡、关闭 Apply 或移动接收体后保持 0.25。Alpha 和速度附件的预置值保持不变。 |
| 双后端构建 | OpenGL 与 Vulkan 的 Debug x64 全工程均成功编译并链接 SandBox。 |
| Vulkan 实机读回 | AMD Radeon RX 7800 XT，启用 Khronos 校验层。使用临时的 16×16 离屏颜色、深度和速度附件，经过正式的 LightmapApply 绘制，再由计算着色器读取中心像素。颜色为 (2.25, 0.25, 0.25, 1)，速度为 (0.5, 0.25)，运行成功。 |
| 着色器 | `glslc --target-env=vulkan1.3` 编译顶点、片元两个阶段，`spirv-val --target-env vulkan1.3` 校验均通过。 |

人工复核时，可在静态地板上方放置朝下的红色自发光面，分别切换前向与延迟模式，观察 Apply 对地板红色间接光的影响，再保存并重新打开场景。
