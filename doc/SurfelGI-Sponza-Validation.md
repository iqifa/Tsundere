# Surfel GI 的 Deferred Sponza 验证

> **历史基线（固定分层缓存原型）。** 当前版本的测试方法与对比数据见 [GIBS 单次漫反射实现：GPU 验证](SurfelGI-Implementation.md#5-sponza-回归定位与-gpu-验证)。下面的 0.48 ms 是旧原型的 SurfelGI Pass 中位耗时，不是 GIBS 的结果。

当前数据、故障定位、阶段计时与调试视图见 [当前 Sponza 回归验证](SurfelGI-Implementation.md#5-sponza-回归定位与-gpu-验证)。

## 测试条件

AMD Radeon RX 7800 XT，Vulkan Debug，1600 × 900。Sponza OBJ 以 0.01 缩放导入，共 393 个子网格、262,267 个三角形、24 个带漫反射贴图的材质。测试用 G-buffer 材质渲染不透明几何，灯光为一盏方向光和两盏点光。测试关闭 Ray Query Shadows、IBL、TAA 和 Lightmap，保留每帧 8,192 个 surfel 更新上限。

GPU 时间戳覆盖 G-buffer、Deferred 基础与 clustered local lighting、ForwardOpaque 合成，以及开启时的 SurfelGI Pass。计时采用关／开／开／关顺序，每段预热 16 帧后采集 30 帧。计时区间排除了交换链呈现、后处理、首次 BLAS/TLAS 构建和探针读回。

## GPU 耗时

| 同一镜头与同一光照 | 中位数 | P95 |
| --- | ---: | ---: |
| GI 关闭 | 1.38 ms | 2.23 ms |
| GI 开启 | 2.31 ms | 3.70 ms |
| SurfelGI Pass | 0.48 ms | 1.12 ms |

## 画质和收敛

| 指标 | 第一阶段实现 | 本次实现 |
| --- | ---: | ---: |
| 薄墙暗侧／亮侧红光均值 | 46.2% | 0.0% |
| 移动期间共同可见探针的亮度相对误差中位数 | 6.4% | 6.1% |
| 移动期间共同可见探针的亮度相对误差 P95 | 34.1% | 44.1% |
| 移动期间最低有效覆盖率 | 94.0% | 91.8% |
| 灯光强度翻倍后首帧亮度／改灯前 | 15.6% | 121.1% |
| 灯光翻倍后进入稳态 ±10% 并持续 8 帧的首帧 | 第 15 帧 | 第 4 帧 |

薄墙试件放在 Sponza 中庭，隔板厚 0.02 世界单位（按米制标定为 2 cm），两侧各有 9 个探针。关闭场景灯后，屏幕外红色发光面只照亮隔板一侧。逐点核对探针深度和暗侧 surfel 覆盖，再比较乘过置信度的红色辐照度。修正后暗侧最低置信度为 79.6%。

镜头沿横向最多移动 0.85 世界单位并回到起点，共读回 33 帧。追踪起始画面中有可靠覆盖且变化期间仍可见的世界空间采样点。P95 的上升表明少数像素在这一轨迹上仍有更明显的波动。该指标覆盖共同可见表面，新显露区域的稳定性需要另测。

灯光测试将全部灯强翻倍，以最终 16 帧的平均有效间接亮度作为稳态。随后关闭所有场景灯，12 帧后的有效间接亮度为 0。改灯时保留已建立的表面覆盖，以新光照样本替换旧照明，旧样本最多过渡 8 帧。几何变化仍清除相关缓存历史。

## 复现

在 x64 Visual Studio Developer Command Prompt 中先构建 Vulkan Debug，再执行下面的脚本。

```bat
tests\RunVulkanSurfelGISponza.cmd path\to\Sponza\sponza.obj
```

OBJ 和 MTL 引用的纹理沿用本地资产，逐帧 GPU 时间和探针指标写入 `build/surfel-gi-tests/sponza.csv`。
