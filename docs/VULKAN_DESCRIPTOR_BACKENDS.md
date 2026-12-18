# Vulkan 描述符后端与绑定选择

## 从约束划分责任

Pass 只声明 shader 参数并传入资源。set、binding、数组下标仍然是 shader 接口的一部分，选择原生存储方式属于 Vulkan RHI。设备支持某个扩展，并不意味着每个 pipeline 都必须使用它。

GPU 执行晚于 CPU 录制。每次 draw/dispatch 使用的描述符、索引参数和资源都必须活到使用结束；分配方式改变不能取消这条约束。传统 sets 把描述符存储交给驱动，Heap 把字节存储交给引擎，完成条件仍由已有提交系统提供。

## 从反射到绑定

`VulkanPipelineReflection` 按 set 和 binding 编号合并各个 shader 阶段的声明。`VulkanSetLayout::kind` 区分普通 set、push descriptor set 和索引表。每个 set 的 `VulkanBindingInfo` 按 binding 编号排序，允许跳号。`reflection` 保存描述符类型、数量、编号和阶段可见性。普通和 push 两类 set 用 `source` 区分 C++ 参数与自动生成的索引块，`source_index` 从各自的数组取值。索引表独占一个 set 的 binding 0，录制时直接绑定整张表。

`VulkanPipelineState` 接管这份布局，按后端补上存储偏移。Heap 写入普通描述符时，地址为本次分配的起点加上 set 的 `draw_byte_offset` 和 binding 的 `set_byte_offset`。普通 set 的大小仅在创建时累加到整次分配的大小。索引表从设备共享表或提交预留的页面取得起点，临时表按 `table_page_bytes` 预留空间。每次调用传入的实际资源由命令持有。

## 设备能力与 pipeline 策略

设备支持并启用 `VK_EXT_descriptor_heap` 和所需的 maintenance5 时，默认选择 Heap。其他设备使用传统 Sets。Heap 通过 binding mapping 保留现有 shader 接口，无需 untyped pointers。Push descriptors 是 Sets 路径的可选能力。

设备后端在初始化时由 `ResolveVulkanDescriptorMode` 统一决定，输入为设备能力和可选的显式请求。`ReadDescriptorModeOverride` 只读取并解析环境变量：未设置或 `auto` 表示没有请求，此时才采用默认优先级；指定后端则必须通过可用性检查，否则报错。请求不作为额外设备状态保存，设备只保存最终选择。这个入口用于在同一设备上验证和比较不同后端，不改变各 pipeline 根据自身限制回退的规则。

Push descriptors 的覆盖入口只允许禁用。`ReadPushDescriptorDisableOverride` 读取禁用请求，初始化时将设备支持与请求合并为最终可用状态：`设备支持 && !请求禁用`。环境变量只有值为 `0` 时禁用，其他值及未设置均沿用设备能力，不能强行启用不支持的功能。

| Pipeline 条件 | 原生实现 |
|---|---|
| 设备选择 heap，且 pipeline 没有回退限制 | Native resource/sampler heap，shader set/binding 映射到 heap 偏移，以 push data 传参数和表基址 |
| 设备选择 sets、pipeline 使用当前实现需回退的 input attachment，或 heap 的完整 push data 超限 | 传统 sets；满足条件的一个纯 UB 普通 set 使用 push descriptors，其余从 descriptor pool 分配，bindless 表使用持久化数组 sets |

普通参数和 bindless 参数都默认使用设备选定的后端，仅因具体限制回退。是否存在 bindless 表决定参数的布局和访问方式，不决定描述符存储后端。未将“普通参数可能更适合 push descriptors”固化为 Sets 偏好；这需要针对实际工作负载的性能证据。

Heap 先从用户常量声明范围的末尾开始，按对齐要求计算各 set 的基址、采样器索引和直接传入的缓冲区地址占用的 push data。容量足够时，`LayoutHeapPushData` 按同一套规则写入 `heap_base_push_offset` 和可选的 `heap_value_push_offset`，再创建原生映射。超限时布局保留反射结果，无需清理 Heap 偏移。

Heap 超限后直接回退 Sets。Heap 设备保留兼容的 Sets，供受限的 pipeline 使用。选择 Sets 的设备跳过 Heap 创建和字节区间预留，自动绑定的索引表仍按提交分配 Sets 页面。

Push descriptors 只负责少量显式 UB 绑定的临时描述符存储，将这部分分配和回收交给命令缓冲区及驱动；UB 数据的上传、资源存活和 GPU 使用结束仍由已有资源与提交机制保证。这是引擎的用途约束，不是 Vulkan 只支持推送 UB，也不以 UB 是否持久化作为条件。

`SelectPushUniformBufferSet` 只考虑所有非空 binding 均为 `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER` 的普通 set。它从不超过 `maxPushDescriptors` 的候选中选择 UB 描述符最多的一个，数量相同时选择较小的 set 编号。Vulkan 限制一个 pipeline layout 至多有一个 push descriptor set。

包含 SSBO、纹理、sampler 等资源的混合 set 整体沿用普通存储。Sets 路径关闭或不支持 push 时，UB 同样从 descriptor pool 分配，command context 保证描述符活到 GPU 使用结束。Heap 的 push data 映射独立于此开关。

Sets 路径按 set 编号升序绑定普通 sets 和推送 UB。布局切换时，低编号 set 的重新绑定可能使高编号 set 失效，因此需要先处理低编号的 UB set。

Heap 路径通过 `VkShaderDescriptorSetAndBindingMappingInfoEXT` 保留现有 SPIR-V 的 set/binding 接口，原生 pipeline 不创建 `VkPipelineLayout`。Push data 包含用户常量和资源表字节偏移。启用 robust buffer access 时仍编码 buffer descriptor，保留范围语义；只有未启用该保证时，单个普通 buffer 才可以使用 push address 映射。

Push descriptors 直接更新一个传统 set 的绑定状态；push data 提供 heap shader 的立即数据。两者不是同一操作。Heap 与非 heap pipeline 可以在同一命令录制中使用，每次绑定重新建立需要的原生状态，不依赖另一种路径留下的状态。

## 存储与生命周期

| 对象 | 状态含义与回收条件 |
|---|---|
| `VulkanPipelineState` | 持有后端选择、原生布局和录制所需的绑定信息。Heap 的原生映射数组仅用于创建管线 |
| `VulkanDescriptorHeap` | 仅在 Heap 模式创建设备级描述符编码缓存、resource heap 和 sampler heap |
| 提交的 descriptor lease | 普通参数的不可变字节区间；录制合流后 flush，GPU 完成或全部录制被丢弃后回收 |
| `VulkanCommandList` | 传统临时 descriptor pools 和 texel buffer views；已有 command context 完成并允许重新 Begin 时释放 |
| `VulkanBindlessTables` | 设备级 storage buffer、采样图像和采样器表，持有兼容的原生 sets 及其 layout |
| `DirectBindlessArray` | 手动注册的视图及注册次数。录制的命令独立保留使用时的成员快照 |
| `VulkanAutomaticDescriptors` | 持有共享视图以及本次提交专用的 Set 8～12 描述符页 |

Heap 的持久槽位可能与 GPU 正在读取的相邻槽位共享一个非一致内存原子，因此描述符存储要求 host-coherent 内存，写入新槽位不必刷新相邻字节。

Heap 模式使用一块 resource heap 和一块 sampler heap，预留驱动要求的 reserved range。Resource heap 按设备上限缩减，最多使用 64 MiB 的应用空间。Bindless 持久表和提交临时区间使用同一个已有分配器，但 lease 的结束条件不同：前者随设备结束，后者随提交完成。驱动 reserved range 不交给应用分配器。

普通参数写入独占的新范围，不覆盖仍被 GPU 使用的数据。CPU 编码缓存仍由资源持有，slot 编号不是 shader 下标，也不是 GPU 地址。原生编码成功、缓存发布成功之后才把 slot 视为有效；失败时回收未发布的 slot。

传统 bindless sets 使用 update-after-bind。Set 5 和 6 各容纳 8192 个描述符，0 号保留。单个注册集合仍按创建时的容量限制不同视图的总数，同一视图在不同集合或自动绑定中共享物理槽位。Set 7 按 sampler 参数直接编号。CPU 只写尚未发布的新槽位，最后一个注册、录制快照和自动绑定的提交引用全部释放后才能复用。切换回兼容 sets 时索引不变。

## 当前选择的代价

设备为 Set 5～7 统一保留一套兼容的传统 sets。这样使用 Heap 的管线回退时可以直接复用相同的索引。代价是多占一份驱动描述符存储，创建新槽位时还要写入兼容的 set。不同注册集合共用这套存储。

CPU 描述符字节缓存和固定资源表容量继续保留。临时资源表采用[提交前批量预留、录制时本地游标](VULKAN_DESCRIPTOR_RESERVATION.md)，GPU 完成后的 lease 回收继续复用提交系统。Heap 不会消除所有 CPU 副本，也不意味着无需容量规划。普通 sets 的临时 pools 按 command context 回收，没有再加入全局 set 缓存或独立完成队列。每个 pool 记录剩余 set 数和各类型描述符数量，只有完整 layout 能容纳时才从中分配，不能根据本次活跃写入数量推断 pool 消耗。

默认选择 heap 是能力策略，不是跨硬件的性能结论。实际成本取决于 descriptor 编码、拷贝、pool 分配、pipeline 切换以及 shader 访问方式；须在相同场景和构建配置下测量。

## 验证和对比入口

开发环境可以在启动进程前设置：

```powershell
$env:MOER_VULKAN_DESCRIPTORS = 'auto' # auto / heap / sets
$env:MOER_VULKAN_PUSH_DESCRIPTORS = '0' # 关闭 push descriptors，用于对照；不关闭 heap push data
```

显式请求不可用的后端或传入旧值 `buffer` 会报错。删除该环境变量或设置为 `auto` 可按设备能力选择后端。Pass API 与 shader bindings 不需要改动。

```powershell
cmake --build build --config Debug --target MoerEditor TestVulkanDescriptorBackend TestVulkanDescriptorPolicy TestVulkanDescriptorBufferAllocator TestVulkanDeviceInitialization --parallel 16
ctest --test-dir build -C Debug -R '^(VulkanDescriptorPolicyContract|VulkanDescriptorBufferAllocatorContract|VulkanDeviceInitializationContract)$' --output-on-failure
python tools/descriptor_backends/run_matrix.py --validation-layer-dir build/descriptor-validation/layer
```

矩阵需要本机安装支持对应扩展的 Vulkan 驱动，以及能理解 heap 扩展的验证层。`--validation-layer-dir` 可省略以使用系统配置；它不下载或安装验证层。不要在 editor 或测试进程仍运行时构建：项目构建步骤会覆盖进程正在加载的 DXC DLL。

GPU 测试使用同一工作负载，组合 auto、heap、sets 和 push descriptors 开关，共六组。每项包含 1,536 次 dispatch、8 批提交、每 4 批一次 GPU 完成等待，检查每个输出值；覆盖 UBO、普通 storage/texel buffer、bindless buffer/image/sampler、真实深度纹理、40 元素数组、binding/set 空洞、模式切换及分配器复用。纯 UB set 与 UB/SSBO 混合 set 在同一命令缓冲区中交替使用，检查只有前者按能力启用 push，并验证包含更高编号 set 的布局切换。设备允许 256 B push constants 时还覆盖大常量 pipeline；本机 256 B heap push data 限制使它回退到传统 sets，并验证同一 bindless array 可继续访问。

CPU 合约检查能力缺失、push 独立性、pipeline 接口限制，以及原有分配器的并发、回滚和回收；完整 Heap 布局超限后的回退由 GPU 测试覆盖。Push constant 反射保留完整声明范围，同时只上传活跃参数；shader cache 格式版本已升级，旧反射缓存会重建。Shader constants 合约检查手动句柄不会挤占用户常量空间。混合绑定测试对比两条路径在 GPU 收到的实际索引，并校验同一纹理切换 sampler 后的结果。

集成验证同时统一了采样深度图的描述符 layout 与资源屏障规则，并显式声明 Hi-Z、光追后处理和环境图拷贝 storage images 的实际格式。这些约束在两种后端上都成立，不能依赖某一路径恰好容忍不一致。

矩阵日志和 `results.json` 写入 `build/descriptor-backends`。计时包含 Debug、验证层、录制和完成等待，只用于发现异常和形成后续对照入口，不作为性能优化结论。性能比较应使用 Release、相同场景与分辨率，分开比较 CPU 录制、GPU 时间、峰值描述符占用和分配失败；先通过回读正确性再测量。
