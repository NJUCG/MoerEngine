# Vulkan 描述符后端与绑定选择

## 从约束划分责任

Pass 只声明 shader 参数并传入资源。set、binding、数组下标仍然是 shader 接口的一部分，选择原生存储方式属于 Vulkan RHI。设备支持某个扩展，并不意味着每个 pipeline 都必须使用它。

GPU 执行晚于 CPU 录制。每次 draw/dispatch 使用的描述符、索引参数和资源都必须活到使用结束；分配方式改变不能取消这条约束。传统 sets 把描述符存储交给驱动，Heap 把字节存储交给引擎，完成条件仍由已有提交系统提供。

## 从反射到绑定

每个 Vulkan pipeline 使用相同的参数规则。每次绘制或派发把用户常量和资源索引写入一个 `moer_parameters` UBO，位置固定在 Set 0、Binding 0。只用显式表且没有常量的管线无需这个 UBO。所有资源通过表访问，外部传入的 `ConstantBuffer<T>` 也只把索引写进参数区，原缓冲区保持独立。

`PackedParameterLayout` 以 C++ 参数声明顺序分配偏移。用户常量按已有布局从 0 开始，索引区从下一个 16 字节边界开始。标量索引占 4 字节，数组从 16 字节边界开始，以 `uint4[]` 连续存放。阶段独立编译时即使省略了部分资源，其他字段的偏移也保持一致。DXC 展开 HLSL 后，编译器把用户常量和索引合成同一块。SPIR-V 反射提供活跃索引的位置和资源类型。创建 PSO 时校验偏移、跨阶段类型、表容量和设备的 `maxUniformBufferRange`。

同一资源参数跨阶段只写一个索引。反射合并阶段可见性，资源访问校验仍按 C++ 实参和实际使用阶段执行。资源数组按上限预留槽位，传入短数组时用最后一个视图填满剩余位置。

每个 `VulkanSetLayout` 只有一个 binding。Set 5～7 使用设备共享表，Set 8～12 使用提交预留的表页。管线只绑定需要的表。设备缺少所需的表能力或活跃资源未能转换时，管线创建报错。

## 设备能力与 pipeline 策略

设备支持并启用 `VK_EXT_descriptor_heap` 和所需的 maintenance5 时，默认选择 Heap。其他设备使用传统 Sets。Heap 通过 binding mapping 保留现有 shader 接口，无需 untyped pointers。Push descriptors 是 Sets 路径的可选能力。

设备后端在初始化时由 `ResolveVulkanDescriptorMode` 统一决定，输入为设备能力和可选的显式请求。`ReadDescriptorModeOverride` 只读取并解析环境变量：未设置或 `auto` 表示没有请求，此时才采用默认优先级；指定后端则必须通过可用性检查，否则报错。请求不作为额外设备状态保存，设备只保存最终选择。这个入口用于在同一设备上验证和比较不同后端，不改变各 pipeline 根据自身限制回退的规则。

Push descriptors 的覆盖入口只允许禁用。`ReadPushDescriptorDisableOverride` 读取禁用请求，初始化时将设备支持与请求合并为最终可用状态：`设备支持 && !请求禁用`。环境变量只有值为 `0` 时禁用，其他值及未设置均沿用设备能力，不能强行启用不支持的功能。

Sets 按编号升序绑定。支持且启用 Push Descriptor 时直接推送 Set 0 的 UBO 描述符，否则从当前命令上下文的池中分配一个 set。两者使用同一份上传数据。每个池最多提供 64 个参数 set，每个 set 恰好消耗一个 UBO 描述符。

Heap 通过 `VkShaderDescriptorSetAndBindingMappingInfoEXT` 保留同一个 SPIR-V 接口。Push Data 只保存资源表字节偏移和参数 UBO 的位置。启用 robust buffer access 时，UBO 通过包含访问范围的描述符定位。其余情况直接传入缓冲区地址。采样器表固定从零开始。若这些位置超出设备的 Push Data 容量，管线改用 Sets。用户常量大小只影响参数 UBO。

## 存储与生命周期

| 对象 | 状态含义与回收条件 |
|---|---|
| `VulkanPipelineState` | 持有后端选择、原生布局和录制所需的绑定信息。Heap 的原生映射数组仅用于创建管线 |
| `VulkanDescriptorHeap` | 仅在 Heap 模式创建设备级描述符编码缓存、resource heap 和 sampler heap |
| 提交的 descriptor lease | 参数描述符与临时表的不可变字节区间，录制合流后 flush，GPU 完成或全部录制被丢弃后回收 |
| `VulkanCommandList` | 参数 set 的临时池，已有 command context 完成并允许重新 Begin 时释放 |
| `VulkanBindlessTables` | 设备级 storage buffer、采样图像和采样器表，持有兼容的原生 sets 及其 layout |
| `DirectBindlessArray` | 手动注册的视图及注册次数。录制的命令独立保留使用时的成员快照 |
| `VulkanAutomaticDescriptors` | 持有共享视图以及本次提交专用的 Set 8～12 描述符页和纹素缓冲区视图 |

Heap 的持久槽位可能与 GPU 正在读取的相邻槽位共享一个非一致内存原子，因此描述符存储要求 host-coherent 内存，写入新槽位不必刷新相邻字节。

Heap 模式使用一块 resource heap 和一块 sampler heap，预留驱动要求的 reserved range。Resource heap 按设备上限缩减，最多使用 64 MiB 的应用空间。Bindless 持久表和提交临时区间使用同一个已有分配器，但 lease 的结束条件不同：前者随设备结束，后者随提交完成。驱动 reserved range 不交给应用分配器。

参数数据写入独占的新范围，不覆盖仍被 GPU 使用的数据。CPU 编码缓存仍由资源持有，slot 编号不是 shader 下标，也不是 GPU 地址。原生编码成功、缓存发布成功之后才把 slot 视为有效；失败时回收未发布的 slot。

传统 bindless sets 使用 update-after-bind。Set 5 和 6 各容纳 8192 个描述符，0 号保留。单个注册集合仍按创建时的容量限制不同视图的总数，同一视图在不同集合或自动绑定中共享物理槽位。Set 7 按 sampler 参数直接编号。CPU 只写尚未发布的新槽位，最后一个注册、录制快照和自动绑定的提交引用全部释放后才能复用。切换回兼容 sets 时索引不变。

## 当前选择的代价

设备为 Set 5～7 统一保留一套兼容的传统 sets。这样使用 Heap 的管线回退时可以直接复用相同的索引。代价是多占一份驱动描述符存储，创建新槽位时还要写入兼容的 set。不同注册集合共用这套存储。

参数 UBO 和临时表页使用已有的上传与提交完成机制。每次绘制仍有一次参数写入，访问外部资源时还需要读取索引。布局为跨阶段共享预留的空位会增加部分上传量。表页按上限预留，回收见[描述符预留](VULKAN_DESCRIPTOR_RESERVATION.md)。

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

GPU 测试组合 auto、heap、sets 和 Push Descriptor 开关，共六组。每组 1,536 次 dispatch，8 批提交，每 4 批等待 GPU 完成。检查大常量与索引共用 UBO、40 元素资源数组、显式和自动索引共享、深度采样、TLAS 及多阶段图形管线回读。使用 `--reservation-pressure` 可以验证描述符空间耗尽后的提交拒绝和恢复。

集成验证同时统一了采样深度图的描述符 layout 与资源屏障规则，并显式声明 Hi-Z、光追后处理和环境图拷贝 storage images 的实际格式。这些约束在两种后端上都成立，不能依赖某一路径恰好容忍不一致。

矩阵日志和 `results.json` 写入 `build/descriptor-backends`。计时包含 Debug、验证层、录制和完成等待，只用于发现异常和形成后续对照入口，不作为性能优化结论。性能比较应使用 Release、相同场景与分辨率，分开比较 CPU 录制、GPU 时间、峰值描述符占用和分配失败；先通过回读正确性再测量。
