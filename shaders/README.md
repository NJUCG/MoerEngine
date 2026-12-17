# Shader 目录与依赖

找一个 Pass 时，先看它读取的资源由谁定义。依赖特定 GBuffer 编码或阴影数据布局的实现跟随对应渲染器。只处理图像、历史帧或曝光的实现按后处理功能归类。C++ 负责选择入口和编排帧内顺序，目录只描述代码归属。

## 从一个反射像素看边界

1. [几何阶段](pipelines/raster/geometry/GBuffer.hlsli)写出法线、金属度、粗糙度、材质 AO 等信息。普通几何和曲面细分共用这份编码。
2. [延迟光照](pipelines/raster/lighting/RasterLightingPass.frag.hlsl)读取 GBuffer。开启 SSR 时，它把间接镜面反射留给后续的反射阶段。
3. [SSR](pipelines/raster/reflections/Ssr.frag.hlsl)用同一份 GBuffer 追踪屏幕内的交点。射线离开屏幕时沿用[环境光](pipelines/raster/environment/EnvironmentLighting.hlsli)提供的预过滤天空。两种路径对间接镜面反射只计算一次权重。
4. [追踪测试](test/ShaderSsrTraceRegression.hlsl)只需相机、射线和深度，直接复用 [SsrTrace.hlsli](pipelines/raster/reflections/SsrTrace.hlsli)，无需引入材质、环境纹理或像素入口。

SSR 因此放在 `raster/reflections/`。RTAO 虽然使用 Ray Query，但它和 SSAO、SSDO 共用光栅几何输入、运动矢量和合成约定，放在 `raster/ao/`。

## 目录速查

以下路径从 `shaders/pipelines/` 起算。

| 目录 | 入口与职责 |
| --- | --- |
| [raster/culling](pipelines/raster/culling/) · [geometry](pipelines/raster/geometry/) | 可见性、Hi-Z、几何与 GBuffer。阴影深度复用 `GeometryPass.vert.hlsl` 和 `GeometryPass.frag.hlsl` 的 `SHADOW_DEPTH_PASS` 变体。 |
| [raster/shadows](pipelines/raster/shadows/) · [lighting](pipelines/raster/lighting/) | 级联与过滤生成阴影遮罩。光照入口组合直射光、环境光和自发光，单独输出供 AO 使用的间接漫反射。 |
| [raster/environment](pipelines/raster/environment/) · [reflections](pipelines/raster/reflections/) | 天空盒、环境预过滤、镜面反射权重、屏幕空间反射。 |
| [raster/ao](pipelines/raster/ao/) | AO 输入、历史、SSAO、RTAO、SSDO、RTAO 降噪与合成。 |
| [raster/gizmos](pipelines/raster/gizmos/) | 相机和级联阴影的辅助几何。 |
| [raytracing/gbuffer](pipelines/raytracing/gbuffer/) · [lighting](pipelines/raytracing/lighting/) | 内联光追 GBuffer、光源准备与环境贴图处理。 |
| [raytracing/restir_di](pipelines/raytracing/restir_di/) | `presample/` 预采样，随后生成初始样本、时域和空域重采样，最后着色。Reservoir 的存取与索引同在 `Reservoirs.hlsli`。 |
| [raytracing/output](pipelines/raytracing/output/) · [basic](pipelines/raytracing/basic/) | 主管线的合成与可视化放在 `output/`。独立的 RayGen、Miss、ClosestHit 示例保留在 `basic/`。 |
| [postprocess/aa](pipelines/postprocess/aa/) · [bloom](pipelines/postprocess/bloom/) · [filters](pipelines/postprocess/filters/) | FXAA、SMAA、TAA，辉光，双边滤波、上采样和标量拷贝。 |
| [postprocess/tonemapping](pipelines/postprocess/tonemapping/) | `raster/` 和 `raytracing/` 各有直方图、曝光、色调映射三个入口。光栅侧用结构化直方图缓冲区，光追侧用带格式的缓冲区，各自保留参数布局。两边复用 [Histogram.hlsli](core/common/Histogram.hlsli) 的分桶权重。 |

## 共享代码与入口

- [core](core/) 提供数学、资源访问与基础工具。例如光栅、阴影和 SMAA 都用 [ScreenSpace.hlsli](core/math/ScreenSpace.hlsli) 从深度重建世界位置。
- [materials](materials/) 管理材质采样、切线空间和 BRDF。[RayHit.hlsli](materials/RayHit.hlsli) 供光追 GBuffer 和 ReSTIR DI 读取命中点材质。调用方先声明 Bindless 资源。
- [features](features/) 放置高斯渲染、UI 和调试功能。[external](external/) 保存第三方库。
- `pipelines/` 下的单阶段文件使用 `.vert.hlsl`、`.frag.hlsl` 或 `.comp.hlsl`。同一文件包含多个阶段时使用 `.hlsl`，由 C++ 指定入口名，例如 `TessellatedSurface.hlsl`、`SmaaPass.hlsl`。仅供包含的代码使用 `.hlsli`。`basic/` 的独立光追示例保留原有阶段扩展名。
- 工程内的 `#include` 以 `shaders/` 或 `source/runtime/render/shaderheaders/` 为根。入口和测试复用头文件，避免互相包含可执行入口。`core/` 和 `materials/` 不依赖 `pipelines/`。
- 移动文件时同步更新 C++ 加载路径、HLSL 引用和测试。

## HLSL 资源绑定

普通资源直接声明，名称与 C++ 的 `DEFINE_SHADER_BUFFER`、`DEFINE_SHADER_TEX` 等参数一致。不要在业务 Shader 中填写 `register`、`space` 或 `vk::binding`。例如同一个 `surface_data` 可以被多个阶段读取。

```hlsl
ConstantBuffer<Moer::TessellatedSurfaceData> surface_data;
```

C++ 只传一次 `surface_data`。DXC 独立编译每个入口，RHI 按名称将同一参数映射到各阶段实际反射出的槽位。D3D12 读取 DXIL 的寄存器、空间和资源类型。Vulkan 在编译时用 `-auto-binding-space` 指定普通资源的 Set，由 DXC 在 Set 内分配 Binding。缓存中的 SPIR-V 与反射信息已对应，创建 PSO 时无需重排。

| Vulkan Set | 传统图形管线 | Mesh 管线 | 计算管线 |
|---|---|---|---|
| 0 | PS | PS | CS |
| 1 | VS | Mesh | — |
| 2 | HS | Task | — |
| 3 | DS | — | — |
| 4 | GS | — | — |
| 5～8 | 依次为存储缓冲区、采样纹理、采样器、加速结构，各阶段共享 | 同左 | 同左 |
| 9～12 | 依次为存储图像、只读纹素缓冲区、读写纹素缓冲区、常量缓冲区，各阶段共享 | 同左 | 同左 |

传统图形管线允许 `VS → HS → DS → GS → PS`。HS 和 DS 成对使用，GS 可独立启用。例如 HS 和 GS 都由 DXC 分配到 Binding 0 时，它们分别读取 Set 2 和 Set 4 的资源。

Mesh 管线使用 `Task → Mesh → PS`，其中 Task 可选。Task 在 D3D12 中称为 Amplification Shader，代码枚举为 `ST_AMPLIFICATION`。同一个 PSO 只能选用一条几何处理路径，因此 Mesh 可以复用 VS 的 Set 1，Task 可以复用 HS 的 Set 2。

Vulkan 按管线布局中最高的 Set 编号加一检查 `maxBoundDescriptorSets`，中间空缺也计入上限。用到 Set 7 需要至少 8 个 Set，用到 Set 8 的加速结构表需要至少 9 个，用到 Set 12 的常量缓冲区表需要至少 13 个。调整 `VulkanStageSet` 或共享表编号时，同步更新 Shader 缓存版本，避免加载旧布局的字节码和反射信息。

当前光追渲染器通过 CS 执行内联光追，普通资源使用 Set 0。单独编译的 RayGen、Miss 和 ClosestHit 示例分别使用 Set 0、1 和 2。

* 需要从材质或场景数据里动态读取 GPU 句柄时，引入 `core/common/Bindless.hlsl` 并调用 `DECLARE_BINDLESS_RESOURCES()`。用 `DEFINE_SHADER_CONSTANT` 或 `DEFINE_SHADER_CONSTANTS` 声明随绘制传入的参数，通过 `moer_constants` 读取。仅使用手动句柄时不需要额外的常量声明。
* 单独传递的常量块可使用 `core/common/ShaderAttributes.hlsli` 中的 `MOER_PUSH_CONSTANT ConstantBuffer<T> param;`。普通常量缓冲区直接声明为 `ConstantBuffer<T>`。有明确存储格式要求的 UAV 保留 `MOER_IMAGE_FORMAT(...)`。
* 需要包含绘制起始偏移的顶点或实例编号时，使用 `core/common/DrawIndices.hlsli` 的 `Moer::DrawIndices` 和 `VertexIndex()`、`InstanceIndex()`。

### 自动 Bindless

同一条 Draw 或 Dispatch 的资源视图由 C++ 确定时，业务 HLSL 仍按名称声明资源。以 `core/utils/CopyTexture.cs.hlsl` 为例，`src_color` 和 `spl` 分别是纹理和采样器，`dst_color` 是输出 UAV。C++ 仍按原顺序传三个参数。只使用自动索引的着色器无需声明手动资源表，也无需传入 `bdls`。

普通模式是默认值。用 `ShaderManager::Compute` 创建计算管线，或用 `ShaderManager::Raster()` 组装图形管线时，都可以在管线类中选择自动模式。

```cpp
static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
```

图形管线的类设置作用于所有以 `ShaderAsset` 提供的阶段。已经编译好的 `Shader` 会保留原有的绑定方式。

例如，Geometry Pass 的实例、顶点和材质缓冲区在一次绘制中固定，C++ 直接把缓冲区传给 `Gfx`。像素着色器要根据材质选择纹理，因此材质记录里仍保存纹理句柄，管线仍传 `bdls`。`GeometryPassParam` 只保存变换矩阵、透明度测试和调试模式等常量。切换普通绑定时，两类资源仍按相同方式传参。

也可以将 `ShaderAsset::environment.binding_mode` 设成同一个值，再把这个资产传给计算或图形管线的对应阶段。设置环境变量 `MOER_AUTO_BINDLESS=0` 后重新启动，可使这些管线走普通绑定。开启后，管线按反射中实际使用的资源检查设备能力。若设备不支持某个所需的表，对应阶段改用普通绑定。手动句柄路径独立于这个开关。

1. DXC 展开宏和 include，引擎记录依赖，改写顶层的单个资源声明。每个阶段有一块 `moer_resource_indices`。D3D12 从描述符堆取视图，Vulkan 通过上表对应的数组访问资源。业务着色器保留原有采样、加载和写入代码。
2. 编译后的反射决定索引块的槽位和有效字段的字节偏移。缓存按绑定模式隔离。DXIL 的堆访问会丢失原资源名，所以涉及结构化缓冲区、带格式的缓冲区或常量缓冲区时，冷编译还会从原声明反射元素步长、格式或常量布局。缓存命中时直接复用这些数据。
3. 创建 PSO 时按名称匹配 C++ 参数。录制命令时按视图取索引，按各阶段的反射偏移上传索引块。同一缓冲区的不同偏移、格式或读写类型可以对应不同视图。RDG 仍需声明实际读写关系，切换视图不会自动同步两次访问。
4. D3D12 为每次提交独占一组持续映射的 64 KiB 上传页。索引块和根常量缓冲区按 256 字节对齐分配。队列确认 GPU 完成后才把页交还给设备复用。常量数据的布局转换仍走原来的打包规则。

| 资源 | 可自动转换的 HLSL 声明 |
| --- | --- |
| 采样纹理和采样器 | `Texture2D`、`Texture2DArray`、`Texture3D`、`TextureCube`、`TextureCubeArray`、`SamplerState` |
| 原始或结构化缓冲区 | `ByteAddressBuffer`、`StructuredBuffer<T>` 及其 `RW` 形式 |
| 存储图像 | `RWTexture2D`、`RWTexture2DArray`、`RWTexture3D`，保留 `MOER_IMAGE_FORMAT` 指定的格式 |
| 带格式的缓冲区 | `Buffer<T>`、`RWBuffer<T>` |
| 常量缓冲区 | 普通 `ConstantBuffer<T>`，保留常量缓冲区布局 |
| 加速结构 | `RaytracingAccelerationStructure` |

资源数组、显式绑定、多变量声明、其他带属性的声明、`cbuffer` 块、`MOER_PUSH_CONSTANT` 和 `moer_constants` 继续使用原路径。Vulkan 对常量缓冲区直接生成按索引取块的表达式，遇到可能与局部变量或成员同名的情况会保留普通绑定。请为编译器保留 `moer_resource_indices`、`moer_index_*`、`moer_table_*` 和 `moer_load_*` 这些名称。

### 手动和自动路径如何共享资源

在 D3D12 和 Vulkan 上，两种写法只决定谁提供索引。每次绘制固定的参数由引擎生成索引块。若每个像素需要根据材质决定纹理，材质数据就要保存手动注册的索引。两者可以在同一个阶段使用，同一设备上同时有效的相同采样纹理视图或原始只读 buffer 视图共享槽位。Shader 直接用槽位访问描述符。

以同一张纹理配两种采样器为例，C++ 只需要注册一次视图。

```cpp
const uint32 texture = bdls->AllocateTexture(view);
const uint32 repeat = SamplerIndex(Sampler(SF_LINEAR, SAM_REPEAT));
const uint32 clamp = SamplerIndex(Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE));
const uint32 tiled = SampledTexture(texture, repeat);
const uint32 decal = SampledTexture(texture, clamp);
```

`tiled` 和 `decal` 可以直接放进现有的 32 位材质字段。低 24 位选择纹理，高 8 位选择设备预建的 sampler。`TextureHandle(tiled).SampleLevel<float4>(uv, 0)` 会分别取这两个索引。两个索引分开存储时，HLSL 可用 `MoerSampledTexture(textureIndex, samplerIndex)` 组合。只组合数值不增加注册次数。使用结束后对上面的注册调用一次 `bdls->UnbindTexture(texture)`。`AllocateSampledTexture(view, sampler)` 是一次注册加一次组合，每次调用都要配对释放。Buffer 直接使用 `AllocateBuffer(view)` 返回的索引，通过 `ArrayBuffer(index)` 读取，最后调用 `UnbindBuffer(index)`。

传入 `bdls` 时，命令保留已注册视图的快照。注销只移除本次注册，已录制的命令继续使用原槽位。跨帧材质必须持有注册，不能保存一次自动绑定临时取得的编号。替换视图时应更新后续使用的材质数据，还需保证在途命令能读取旧数据。RDG 仍须声明所有可能访问的候选资源。两种后端都无需额外提交 `UpdateBindlessArray`，Metal 的旧式 argument buffer 仍使用该命令。

Vulkan 的 Set 5、6、7 分别存放 storage buffer、采样图像和采样器。Set 8～12 的自动绑定按提交分配。`tlas` 和 `prev_tlas` 分别按实参取索引。BLAS 由 TLAS 实例引用，构建顺序、前后帧切换以及 RDG 的加速结构依赖保持不变。

## 维护与检查

从仓库根目录运行以下只读检查。它直接读取源文件，能发现 Windows 上容易忽略的大小写错误和失效路径。CMake 会复制资源，旧构建目录里可能仍有已经迁走的文件。

```powershell
python -B tools/shaders/test_shader_paths.py
```

检查覆盖工程内 HLSL 的直接引用，以及渲染器、测试和回归脚本中直接写出的 `pipelines/` 入口路径。涉及宏变体或实际资源绑定时，还需编译对应入口、运行相关场景。

`shaders/scripts/fix_hlsl_includes.ps1` 和 `fix_cpp_includes.ps1` 会改写文件，并跳过同名文件。两个 `Histogram.comp.hlsl` 应按各自的参数布局选择完整路径。删除旧实现前先核对入口、宏变体和调用方，历史版本可从 Git 查阅。
