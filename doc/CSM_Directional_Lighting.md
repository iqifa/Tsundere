# 方向光级联阴影实现方案

光栅渲染为首个启用的方向光分配四张级联阴影图。默认光栅管线、延迟全屏管线和内置前向受光材质使用同一套深度比较规则。环境光、IBL、自发光、其他光源的贡献在各自的累加步骤中独立计算。

## 一帧如何生成阴影

~~~mermaid
flowchart TD
    Camera["未抖动的相机 View / Projection<br/>near、far"] --> Fit["DirectionalCSM::Fit<br/>四段视锥、重叠区和稳定正交投影"]
    Sun["启用的方向光实体和朝向"] --> Fit
    Fit --> Shadow["ShadowMapPass<br/>四组 VP、逐 tile 设置 viewport / scissor"]
    Mesh["场景内启用的实体与不透明网格"] --> Shadow
    Shadow --> Atlas["RDG ShadowMap.Depth<br/>2048 × 2048 深度图集"]
    Shadow --> Data["帧数据<br/>VP、tile、分段、过渡起点、视深行"]
    Sun --> ID["按实体匹配 Light.params.w"]
    Data --> Frag["DirectionalVisibility<br/>线性视深选级 + 3×3 PCF"]
    Atlas --> Frag
    ID --> Shade["当前灯的直接光贡献"]
    Frag --> Shade
    Shade --> Output["与其他灯、间接光和自发光求和"]
~~~

## 分段修改

| 代码位置 | 实现与理由 |
| --- | --- |
| [DirectionalCascades.h](../T_Core/src/Pipeline/Passes/DirectionalCascades.h) 的 `Fit` | 从相机的未抖动投影反投影四条视空间射线，按线性视深截取八个角点。每级计算包围球，再在光空间按实际 tile 的世界空间 texel 尺寸吸附中心 XY。光源垂直朝下时选择 Z 轴作参考上方向。 |
| [PassCommon.h](../T_Core/src/Pipeline/Passes/PassCommon.h) 的 `RGFrameData` | 增加选中方向光的 ECS 实体和本帧级联数据。生产者与消费者通过 RDG 对深度纹理的读写建立先后关系。其他系统仍可按实体查询已有的阴影槽。 |
| [ShadowMapPass.h](../T_Core/src/Pipeline/Passes/ShadowMapPass.h) 的 `Setup`、`Execute` | 导出 D24S8 深度纹理和灰度预览。每帧重置旧状态，为主方向光预留前四个槽，再排聚光灯的单槽和点光灯的六个连续槽。根据最终槽数算出 tile 尺寸后拟合投影。复用 `VisitReadyMeshes` 的材质默认值和网格启用规则，每帧收集一次不透明投影物，每个槽绑定一个 VP 和裁剪矩形并画列表。注册名与图资源前缀统一为 `ShadowMap`。 |
| [LocalLights.h](../T_Core/src/Scene/LocalLights.h) 的 `GatherLocalLights`、[Lighting.glsl](../res/shaders/include/Lighting.glsl) 的 `Light` | 调用方可传入投影方向光实体。方向光专用的 `params.w` 保存匹配标记，`params.x` 继续保存光源角半径。空间重合、朝向相同的两盏灯仍可独立着色。灯光结构保持 64 字节。 |
| [DeferredLight.h](../T_Core/src/Pipeline/Passes/DeferredLight.h) 的 `Setup`、`Execute` 及描述符初始化 | 显式读取 `ShadowMap.Depth`，每帧更新级联 UBO。在初始化和每帧重新绑定时都设置 UBO 6 和深度纹理 20，使 Vulkan 管线创建时的布局与实际执行一致。关闭阴影 Pass 时，使用默认纹理并取消投影灯标记。 |
| [DeferredTileLightSimple.shader](../res/shaders/DeferredTileLightSimple.shader)、[DeferredTileLightComplex.shader](../res/shaders/DeferredTileLightComplex.shader)、[DeferredDirectionalComplex.shader](../res/shaders/DeferredDirectionalComplex.shader)、[DeferredLight.shader](../res/shaders/DeferredLight.shader) | 在逐灯循环中将主方向光的可见度乘到该灯的 BRDF 结果。默认的 8×8 计算着色分级、可选的全屏 Complex 及 Uber 模式共用同一实现。Unlit 分支保持独立。 |
| [ForwardMeshRenderer.h](../T_Core/src/Pipeline/Passes/ForwardMeshRenderer.h) 的 `UploadFrame`、`GetShaderState` 和描述符绑定 | 对声明 `PerPass_DirectionalCSM` 的前向材质绑定 UBO 0，深度纹理沿用 13。已有帧块仍保留大小及成员位置。旧单矩阵材质的 VP 带上第一级的图集变换。 |
| [MaterialTest.shader](../res/shaders/MaterialTest.shader)、[SceneModelPreview.shader](../res/shaders/SceneModelPreview.shader)、[Lit.shader](../res/shaders/Lit.shader)、[Lamber.shader](../res/shaders/Lamber.shader) | PBR 材质在逐灯循环中应用标记，Lit 与 Lambert 材质在主方向光的漫反射和高光项中应用可见度。采样器显式写在各个顶层 shader 中，使引擎的 OpenGL 绑定分配器保留纹理单元。 |
| [DirectionalCSM.glsl](../res/shaders/include/DirectionalCSM.glsl) 的 `DirectionalVisibility` 和 `SampleDirectionalCascade` | 用世界坐标点乘视图的负 Z 行取得正向线性视深，选择级联。光空间 XY 映射到对应 tile，使用随法线倾斜程度变化的深度偏置。九个 PCF tap 分别裁剪到 tile 像素边缘。重叠区取相邻两级结果并用 `smoothstep` 混合。 |
| [DirectLightingConsistencyTests.cpp](../tests/DirectLightingConsistencyTests.cpp) | 对 NO、ZO 两种相机投影检查视锥八角和线性视深。通过 OpenGL 深度附件实际绘制四个 tile 并读回深度。再使用由明暗图块组成的测试图集，对比前向与延迟的像素结果。 |

## 划分、图集与边界

- 令 `n = camera.near`，`f = min(camera.far, 50)`，第 `i` 个远端取 `t = (i + 1) / 4` 与 `0.35 × (n + t × (f − n)) + 0.65 × n × (f / n)^t`。每级尾部的 10% 与下一级交叠。最后一级向完全受光淡出。相机近平面达到 50 时跳过方向光分配。
- 2048² 图集只含一个投影方向光时采用 2×2 排列，每级 1024²。加入局部灯时按槽总数选择 3×3 或 4×4，使用整数 tile 尺寸及相应 UV 偏移。每帧总预算 16 槽。点光灯仅在剩余六个连续槽时分配。
- 光视锥上游留 40 个世界单位供屏外投影物进入。所有不透明网格按实际模型矩阵投影。透明网格跳过。二值 Alpha 裁剪、顶点着色器自定义形变和超出阴影视距的投影均在本实现的覆盖范围之外。
- `DirectionalCSM::Uniforms` 采用 std140 布局。四个 VP 共 256 字节，四个 tile 的缩放及偏移共 64 字节，分界距离、混合起点和视深行各 16 字节，合计 368 字节。GL 在阴影写入期间使用 `GL_ZERO_TO_ONE`，Vulkan 使用正高度 viewport。二者都以正交投影的 Z 直接比较深度。
- 阴影 Pass 关闭或场景中无方向光时，可见度为 1。多个方向光场景按 ECS 遍历顺序选择第一盏启用的方向光作为主光。其余方向光照常贡献直接光。路径追踪使用其原有可见性查询。

## 验证与复查入口

1. 在工作树根目录运行 `tests\RunDirectLightingConsistencyTests.cmd`。该程序编译相关 shader 的 OpenGL/Vulkan 变体，并在隐藏的 OpenGL 4.5 上下文中读回渲染结果。136 项原有光照组合和本次增加的级联测试均通过。
2. 四块深度图测试逐级检查已写入中心像素与投影深度的误差小于 0.0001，并检查图块角落仍为清除深度 1。受光像素测试覆盖分段切换、相邻级等权混合、图块边缘过滤、最远级淡出、超过视距、取消阴影和第二盏方向光独立累加。
3. 使用 `premake5.exe vs2022 --renderer=opengl` 或 `--renderer=vulkan` 生成工程，以 VS 18 的 v145 工具链构建 `Tsundere.sln` 的 Debug x64。两种后端均完成编辑器构建。GPU 像素读回使用 OpenGL。Vulkan 已验证着色器和应用构建，编辑器视口画面待人工复查。
4. 在编辑器载入含地面、遮挡体和方向光的场景，使用 Render Pass 面板的 `ShadowMap` 切换阴影，在 `Shadow Map` 窗口查看灰度图集。沿视线经过近景遮挡体并移向 50 单位边界时可对照观察过渡。增加第二盏方向光并分别旋转，可检查另外一盏的照明仍独立。
