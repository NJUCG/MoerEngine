# 🎨 Shaders Architecture

## 🏗️ 目录结构总览

```mermaid
graph TD
    Root[Shaders] --> Core[Core: 基础设施]
    Root --> Ext[External: 第三方库]
    Root --> Feat[Features: 独立特性]
    Root --> Mat[Materials: 材质定义]
    Root --> Pipe[Pipelines: 渲染管线]
    
    Pipe --> Raster[Raster: 光栅化]
    Pipe --> RT[Raytracing: 光线追踪]
    Pipe --> PP[PostProcess: 后处理]
    
    RT --> Light[Lighting: 光照库*]
```

> **注意**：目前的 `lighting` 模块位于 `pipelines/raytracing` 下，虽然包含通用的光照定义（如 `Lighting.hlsl`），但目前主要供Raytracing pipeline使用。

## 📂 详细目录字典

### 1. Core (核心层)

**路径**: `shaders/core/`
所有 Shader 的基石。这里的代码**严禁依赖**其他任何上层模块。

*   **`math/`**: 纯数学库（STL, Math）。
*   **`common/`**: 引擎级通用定义（Bindless 宏, 全屏三角形 VS）。
*   **`utils/`**: 工具函数（纹理拷贝, HiZ 构建）。

### 2. Pipelines (管线层)

**路径**: `shaders/pipelines/`
具体的渲染流程实现。

*   **`raster/`**: 传统光栅化管线。
    *   `deferred/`: 延迟渲染 GBuffer 和 Lighting Pass。
    *   `forward/`: 前向渲染 Pass。目前没有实现。
*   **`raytracing/`**: 光线追踪管线。
    *   `basic/`: 基础光追入口 (RGen, RMiss, RChit)。
    *   `passes/`: 具体的 RT Pass (如 GBufferRT, Composition)。
    *   `restir_di/`: ReSTIR DI 算法的具体实现 Pass。
    *   **`lighting/`**: 光追光照计算核心库（包含 ReSTIR 算法库、预计算逻辑）。
*   **`postprocess/`**: 后处理特效。
    *   `aa/`: 抗锯齿 (TAA, FXAA, SMAA)。
    *   `denoise/`: 降噪器 (Bilateral, NRD 适配)。
    *   `lighting_effects/`: 光照相关的后处理 (SSR, SSAO, SSDO)。

### 3. Materials (材质层)

**路径**: `shaders/materials/`
定义表面的物理属性和材质模型。

*   `Material.hlsl`: 材质数据结构定义。
*   `PbrMaterial.frag.hlsl`: (Legacy) 包含 PBR 计算的 Pass。建议拆分为 `PBR.hlsli`。

### 4. Features (特性层)

**路径**: `shaders/features/`
独立于主渲染管线的功能模块，即插即用。

*   高斯渲染将在 P2 按当前架构重新实现；废弃的旧版 `3dgs/` Shader 已删除。
*   `ui/`: 用户界面渲染 (Imgui 等)。
*   `debug/`: 调试工具 (Meshlet Debug, Cull Debug)。

---

## 📏 开发规范 (Guidelines)

为了维护 Shader 代码的整洁和可维护性，请遵循以下规范：

### 1. 文件命名约定

*   **`.hlsl`**: **可编译的 Shader 源文件**。通常包含 `main`, `VSMain`, `raygen` 等入口函数。
    *   *示例*: `GBufferVert.hlsl`, `ToneMappingPass.hlsl`
*   **`.hlsli`**: **头文件/库文件**。仅包含结构体、函数定义，不包含入口点，不可单独编译。
    *   *示例*: `Math.hlsli`, `Lighting.hlsl` (注: 建议库文件统一使用 `.hlsli` 后缀，目前部分历史文件仍为 `.hlsl`)。

### 2. Include 路径规范

*   **绝对路径优先**：所有 `#include` 必须基于 `shaders/` 根目录。
*   **禁止相对回溯**：严禁使用 `../` 回溯路径。
    *   ✅ 正确: `#include "core/math/Math.hlsli"`
    *   ❌ 错误: `#include "../../core/math/Math.hlsli"`
*   **第三方库例外**：`external/` 下的库可能包含其内部的相对引用，请勿随意修改其源码。

### 3. 依赖原则

*   **单向依赖**：`Pipelines` -> `Materials` -> `Core`。
*   **禁止反向依赖**：`Core` 中的文件绝不能 include `Pipelines` 中的文件。
*   **同层引用**：同一管线内的 Pass 可以互相引用（如 `raytracing/passes` 引用 `raytracing/inline`）。

### 4. HLSL 资源绑定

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
| 5～8 | 各阶段共享的 Bindless Buffer、Texture、Sampler、Acceleration Structure，按此顺序保留编号 | 同左 | 同左 |

传统图形管线允许 `VS → HS → DS → GS → PS`。HS 和 DS 成对使用，GS 可独立启用。例如 HS 和 GS 都由 DXC 分配到 Binding 0 时，它们分别读取 Set 2 和 Set 4 的资源。

Mesh 管线使用 `Task → Mesh → PS`，其中 Task 可选。Task 在 D3D12 中称为 Amplification Shader，代码枚举为 `ST_AMPLIFICATION`。同一个 PSO 只能选用一条几何处理路径，因此 Mesh 可以复用 VS 的 Set 1，Task 可以复用 HS 的 Set 2。

Vulkan 按管线布局中最高的 Set 编号加一检查 `maxBoundDescriptorSets`，中间空缺也计入上限。用到 Set 7 需要至少 8 个 Set，用到 Set 8 的加速结构表需要至少 9 个。调整 `VulkanStageSet` 或共享表编号时，同步更新 Shader 缓存版本，避免加载旧布局的字节码和反射信息。

当前光追渲染器通过 CS 执行内联光追，普通资源使用 Set 0。单独编译的 RayGen、Miss 和 ClosestHit 示例分别使用 Set 0、1 和 2。

* 需要从材质或场景数据里动态读取 GPU 句柄时，引入 `core/common/Bindless.hlsl` 并调用 `DECLARE_BINDLESS_RESOURCES()`。用 `DEFINE_SHADER_CONSTANT` 或 `DEFINE_SHADER_CONSTANTS` 声明随绘制传入的参数，通过 `moer_constants` 读取。只需要索引表地址时使用 `DEFINE_SHADER_BINDLESS_CONSTANTS()`。
* 单独传递的常量块可使用 `core/common/ShaderAttributes.hlsli` 中的 `MOER_PUSH_CONSTANT ConstantBuffer<T> param;`。普通常量缓冲区直接声明为 `ConstantBuffer<T>`。有明确存储格式要求的 UAV 保留 `MOER_IMAGE_FORMAT(...)`。
* 需要包含绘制起始偏移的顶点或实例编号时，使用 `core/common/DrawIndices.hlsli` 的 `Moer::DrawIndices` 和 `VertexIndex()`、`InstanceIndex()`。

#### 自动 Bindless

同一条 Draw 或 Dispatch 的输入视图由 C++ 确定时，业务 HLSL 仍按名称声明资源。以 `core/utils/CopyTexture.cs.hlsl` 为例，`src_color` 和 `spl` 分别是纹理和采样器，`dst_color` 是输出 UAV。C++ 仍按原顺序传三个参数。只使用自动索引的着色器无需声明手动资源表，也无需传入 `bdls`。

普通模式是默认值。通过 `ShaderManager::Compute` 创建的管线可以在类中选择自动模式。

```cpp
static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
```

也可以将 `ShaderAsset::environment.binding_mode` 设成同一个值，再把这个资产传给计算或图形管线的对应阶段。设置环境变量 `MOER_AUTO_BINDLESS=0` 后重新启动，可使这些管线走普通绑定。目标设备无法提供所需资源表时，管线在查询缓存前选择普通模式。手动句柄路径独立于这个开关。

1. DXC 展开宏和 include，编译器记录依赖。引擎只改写顶层、单个、无修饰的资源声明。它生成每阶段的 `moer_resource_indices` 常量缓冲区和同名资源别名，保留采样、加载和光追代码。D3D12 通过两个描述符堆读取，Vulkan 通过上表中的类型化数组读取。
2. 编译后的反射决定索引块的槽位和各有效字段的字节偏移。缓存按绑定模式隔离，同时保存原参数名和类型。DXIL 的堆访问不保留具名结构化缓冲区，包含此类声明的着色器在冷编译时还会从原声明提取元素步长。
3. 创建 PSO 时按名称匹配 C++ 参数。录制命令时从视图取得描述符索引，按各阶段的反射偏移上传索引块。纹理与采样器可独立复用。相同视图在 D3D12 录制器或 Vulkan 提交的同一表页内复用。资源状态、RDG 读写声明和 GPU 完成后的回收仍由原有流程负责。

当前支持 `Texture2D`、`Texture2DArray`、`Texture3D`、`TextureCube`、`TextureCubeArray`、`SamplerState`、`ByteAddressBuffer`、`StructuredBuffer<T>` 和 `RaytracingAccelerationStructure`。资源数组、显式绑定、带属性声明、`Buffer<T>`、UAV、常量缓冲区和推送常量保留原路径。引擎生成的 `moer_resource_indices`、`moer_index_*` 和 `moer_table_*` 名称留给编译器使用。

Vulkan 管线带有手动 `bdls` 参数时，Set 5～7 归手动表使用。这些类别的普通输入保留普通绑定，自动 TLAS 使用 Set 8。`tlas` 和 `prev_tlas` 分别按实参取索引。BLAS 由 TLAS 实例引用，构建顺序、前后帧切换以及 RDG 的加速结构依赖保持不变。自动索引只在该次录制对应的表中有效，不能保存到跨帧材质数据中。

### 5. 废弃代码

*   不要直接删除不再使用的 Shader。
*   将其移动到 **`shaders/deprecated/`** 目录下，保持原有的目录结构，以便未来查阅或恢复。

---

### 🛠️ 常用维护指令

* 这几个脚本，在./shaders目录下直接就行。会从零扫描所有文件，修正引用路径（多执行不会出错，放心用）

**修正hlsl中的 Shader 路径：**

```
./scripts/fix_hlsl_includes.ps1
```

**修正 C++ 中的 Shader 路径:**

```powershell
./scripts/fix_cpp_includes.ps1
```

**查找并移动未引用的 Shader (僵尸代码):**

```powershell
./scripts/isolate_unused_shaders.ps1
```

