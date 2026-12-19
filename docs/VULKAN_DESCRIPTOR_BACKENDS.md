# Vulkan 描述符后端与绑定选择

## 从约束划分责任

Pass 只声明 shader 参数并传入资源。set、binding、数组下标仍然是 shader 接口的一部分，选择原生存储方式属于 Vulkan RHI。设备支持某个扩展，并不意味着每个 pipeline 都必须使用它。

GPU 执行晚于 CPU 录制。每次 draw/dispatch 使用的描述符、索引参数和资源都必须活到使用结束；分配方式改变不能取消这条约束。传统 sets 把描述符存储交给驱动，Heap 把字节存储交给引擎，完成条件仍由已有提交系统提供。

## 从反射到绑定

Vulkan 设备启动时读取一次 `MOER_AUTO_BINDLESS`。所有图形和计算管线采用相同的资源访问方式。两种模式共用一份 C++ 参数声明和业务 HLSL，编译缓存按模式区分。更换模式后需要重启进程。

| Shader 资源访问方式 | Set 0～4 | Set 5～7 | Set 8～12 |
|---|---|---|---|
| 自动 Bindless（默认或 `1`） | Set 0 的 Binding 0 存放用户常量和资源索引组成的 UBO | 共享缓冲区、采样纹理和采样器表，显式句柄和自动索引共用槽位 | 按需使用提交预留的表页 |
| 普通绑定（`0`） | 每个阶段独立分配 binding，直接绑定传入的视图 | 显式场景和材质句柄仍可访问共享表 | 无自动索引表 |

普通模式下，VS 和 PS 独立编译时可以各自使用 Binding 0。为避免两个不同资源占用同一位置，PS 或 CS 使用 Set 0，VS 或 Mesh 使用 Set 1，HS 或 Task 使用 Set 2，DS 使用 Set 3，GS 使用 Set 4。反射按名称匹配 C++ 参数，同一参数可以写入多个阶段的 binding。每次绘制或派发只上传一次用户常量，各阶段的 `moer_parameters` 都指向这份 UBO。外部 `ConstantBuffer<T>` 直接绑定原缓冲区。

自动 Bindless 模式下，外部 `ConstantBuffer<T>` 保持独立，参数 UBO 只写入访问 Set 12 的索引。仅使用显式表且没有常量的管线无需参数 UBO。关闭自动索引后，依赖显式 GPU 句柄的材质仍然要求设备支持相应的 Bindless 表。

`PackedParameterLayout` 以 C++ 参数声明顺序分配偏移。用户常量按已有布局从 0 开始，索引区从下一个 16 字节边界开始。标量索引占 4 字节，数组从 16 字节边界开始，以 `uint4[]` 连续存放。阶段独立编译时即使省略了部分资源，其他字段的偏移也保持一致。DXC 展开 HLSL 后，编译器把用户常量和索引合成同一块。SPIR-V 反射提供活跃索引的位置和资源类型。创建 PSO 时校验偏移、跨阶段类型、表容量和设备的 `maxUniformBufferRange`。

同一资源参数跨阶段只写一个索引。反射合并阶段可见性，资源访问校验仍按 C++ 实参和实际使用阶段执行。资源数组按上限预留槽位，传入短数组时用最后一个视图填满剩余位置。

普通阶段的 `VulkanSetLayout` 可以包含多个 binding，按反射得到的编号排序。Set 5 及以上的资源表只有 Binding 0。管线只绑定活跃的表。自动模式下，设备缺少所需的表能力或活跃资源未能转换时，管线创建报错。

## 设备能力与 pipeline 策略

设备支持并启用 `VK_EXT_descriptor_heap` 和所需的 maintenance5 时，默认选择 Heap。其他设备使用传统 Sets。Heap 通过 binding mapping 保留现有 shader 接口，无需 untyped pointers。Push descriptors 是 Sets 路径的可选能力。

设备后端在初始化时由 `ResolveVulkanDescriptorMode` 统一决定，输入为设备能力和可选的显式请求。`ReadDescriptorModeOverride` 只读取并解析环境变量：未设置或 `auto` 表示没有请求，此时才采用默认优先级；指定后端则必须通过可用性检查，否则报错。请求不作为额外设备状态保存，设备只保存最终选择。这个入口用于在同一设备上验证和比较不同后端，不改变各 pipeline 根据自身限制回退的规则。

Push descriptors 的覆盖入口只允许禁用。`ReadPushDescriptorDisableOverride` 读取禁用请求，初始化时将设备支持与请求合并为最终可用状态：`设备支持 && !请求禁用`。环境变量只有值为 `0` 时禁用，其他值及未设置均沿用设备能力，不能强行启用不支持的功能。

Sets 按编号升序绑定。仅当 Set 0 中只有参数 UBO 且设备启用了 Push Descriptor 时，录制器直接推送这一个描述符。其他阶段 set 按创建管线时统计的各类型描述符数量从命令上下文的池中分配，每个池最多分配 64 个 set。共享表和临时表页直接绑定已有的 set。

Heap 通过 `VkShaderDescriptorSetAndBindingMappingInfoEXT` 保留相同的 SPIR-V 接口。一次绑定的普通资源描述符共用一段连续空间，各 binding 的相对偏移在创建管线时确定。Push Data 保存该区间的基址、普通采样器索引及所需的资源表偏移。启用 robust buffer access 时，参数 UBO 也通过包含访问范围的描述符定位。其余情况直接传入缓冲区地址。采样器表固定从零开始。若 Push Data 容量不足，管线改用 Sets，Shader 的资源访问方式保持不变。

## 存储与生命周期

| 对象 | 状态含义与回收条件 |
|---|---|
| `VulkanPipelineState` | 持有后端选择、原生布局和录制所需的绑定信息。Heap 的原生映射数组仅用于创建管线 |
| `VulkanDescriptorHeap` | 仅在 Heap 模式创建设备级描述符编码缓存、resource heap 和 sampler heap |
| 提交的 descriptor lease | 普通资源描述符、参数描述符与临时表的不可变字节区间，录制合流后 flush，GPU 完成或全部录制被丢弃后回收 |
| `VulkanCommandList` | 阶段 set 的临时池和纹素缓冲区视图，已有 command context 完成并允许重新 Begin 时释放 |
| `VulkanBindlessTables` | 设备级 storage buffer、采样图像和采样器表，持有兼容的原生 sets 及其 layout |
| `DirectBindlessArray` | 手动注册的视图及注册次数。录制的命令独立保留使用时的成员快照 |
| `VulkanAutomaticDescriptors` | 持有共享视图以及本次提交专用的 Set 8～12 描述符页和纹素缓冲区视图 |

Heap 的持久槽位可能与 GPU 正在读取的相邻槽位共享一个非一致内存原子，因此描述符存储要求 host-coherent 内存，写入新槽位不必刷新相邻字节。

Heap 模式使用一块 resource heap 和一块 sampler heap，预留驱动要求的 reserved range。Resource heap 按设备上限缩减，最多使用 64 MiB 的应用空间。Bindless 持久表和提交临时区间使用同一个已有分配器，但 lease 的结束条件不同：前者随设备结束，后者随提交完成。驱动 reserved range 不交给应用分配器。

参数数据写入独占的新范围，不覆盖仍被 GPU 使用的数据。CPU 编码缓存仍由资源持有，slot 编号不是 shader 下标，也不是 GPU 地址。原生编码成功、缓存发布成功之后才把 slot 视为有效；失败时回收未发布的 slot。

传统 bindless sets 使用 update-after-bind。Set 5 和 6 各容纳 8192 个描述符，0 号保留。单个注册集合仍按创建时的容量限制不同视图的总数，同一视图在不同集合或自动绑定中共享物理槽位。Set 7 按 sampler 参数直接编号。CPU 只写尚未发布的新槽位，最后一个注册、录制快照和自动绑定的提交引用全部释放后才能复用。切换回兼容 sets 时索引不变。

## 当前选择的代价

设备为 Set 5～7 统一保留一套兼容的传统 sets。这样使用 Heap 的管线回退时可以直接复用相同的索引。代价是多占一份驱动描述符存储，创建新槽位时还要写入兼容的 set。不同注册集合共用这套存储。

参数 UBO 和临时表页使用已有的上传与提交完成机制。普通模式可能在多个阶段重复写入同一资源的描述符。自动模式通过一次参数写入共享资源索引，访问资源时需要读取索引。布局为跨阶段共享预留的空位会增加部分上传量。表页按上限预留，回收见[描述符预留](VULKAN_DESCRIPTOR_RESERVATION.md)。

默认选择 heap 是能力策略，不是跨硬件的性能结论。实际成本取决于 descriptor 编码、拷贝、pool 分配、pipeline 切换以及 shader 访问方式；须在相同场景和构建配置下测量。

## 验证和对比入口

开发环境可以在启动进程前设置：

```powershell
$env:MOER_AUTO_BINDLESS = '0' # 0 普通绑定，1 自动 Bindless（默认）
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

GPU 测试将普通绑定和自动 Bindless 分别与 auto、heap、sets 以及 Push Descriptor 开关组合，共十二组。可通过 `--bindings ordinary` 或 `--bindings bindless` 单独验证一种模式。每组 1,536 次 dispatch，8 批提交，每 4 批等待 GPU 完成。检查普通阶段的独立绑定、自动模式下大常量与索引共用 UBO、40 元素资源数组、显式和自动索引共享、深度采样、TLAS 及多阶段图形管线回读。使用 `--reservation-pressure` 可以验证描述符空间耗尽后的提交拒绝和恢复。

集成验证同时统一了采样深度图的描述符 layout 与资源屏障规则，并显式声明 Hi-Z、光追后处理和环境图拷贝 storage images 的实际格式。这些约束在两种后端上都成立，不能依赖某一路径恰好容忍不一致。

矩阵日志和 `results.json` 写入 `build/descriptor-backends`。计时包含 Debug、验证层、录制和完成等待，只用于发现异常和形成后续对照入口，不作为性能优化结论。性能比较应使用 Release、相同场景与分辨率，分开比较 CPU 录制、GPU 时间、峰值描述符占用和分配失败；先通过回读正确性再测量。
