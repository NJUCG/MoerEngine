# Vulkan 临时描述符：提交预留与录制游标

## 从约束推导边界

GPU 按表基址和槽位读取资源描述符。每张临时表页需要一段连续且对齐的区间，各页可以独立分配。Heap 后端将一次绑定的所有普通资源描述符放在同一连续区间，各阶段按绑定映射使用相对偏移。需要范围校验的参数 UBO 描述符也放在这一区间。UBO 内容本身由命令上下文的临时缓冲区分配器管理。

描述符一旦被录制的命令引用，必须保留到该命令不再可能执行，或其 GPU 执行完成。对于非 coherent 内存，flush 的边界还必须避免触及其他仍在写入的提交所拥有的 memory atom。

预留时只需保证单张表页或单次绑定的描述符区间的连续性。每次绑定都可以从提交预留的多个区间中选择可用位置。

原来的路径在 `BindShaderArguments` 中锁定提交 lease，推进末尾 block 的游标；尾部不足时，再从共享 free list 申请按 64 KiB 取整的 block。因此容量检查发生在录制中途，小提交也会保留一个完整 block。共享 lease 的并行 context 还需要逐次争用同一把锁。

## 新的所有权模型

| 对象 | 责任 | 有效期 |
|---|---|---|
| 全局 allocator | 管理未分配区间，完成整批预留和归还时的相邻区间合并 | Device |
| 提交 lease | 独占预留区间，提供 flush 范围，承接既有 Completion 回收 | 提交准备至 GPU 完成或确认丢弃 |
| Recording plan | 记录每条命令可以使用的不可变区间序列 | CPU 录制及必要的失败重录 |
| Context 的 cursor | 按绑定顺序消耗当前命令的区间，区间用尽后切换下一段 | 当前命令的一次录制 |

预留跟随命令分配，而不是池中的 context 编号。调度器原本就保证一条命令同一时刻只交给一个 context；录制这个命令的 context 因而独占其区间。一个 context 可以依次取得多条命令的游标，一条命令也可以跨多个区间。RDG 编译执行后，每个 source 按已编译顺序录制，独立 source 可以并行翻译；预留不依赖线程或 context 的编号。

普通资源和参数 UBO 描述符的录制游标可在录制结束时丢弃，提交 lease 继续持有 GPU 存储。存在自动索引参数时，命令上下文保留对应的视图引用、临时表和录制计划，直到 GPU 使用结束。设备持久表使用独立的 lease，手动注册与录制快照共同决定各个槽位的有效期。

## 预留与录制

1. 提交进入 preprocessing 和 native command recording 之前，通过 `VulkanPipelineState::GetResourceDescriptorSize()` 收集每次绑定需要的连续描述符总大小。普通采样器索引和直接传入的 UBO 地址不占这段空间。`VulkanAutomaticDescriptors::Reserve` 另按资源类型和数组长度为 Set 8～12 预留表页。Dispatch 和 SetDrawState 各一次，MultiDraw 按 batch element 逐次计算。TLAS 实例更新最多一次内部绑定。手动注册直接写入持久槽位，无需预留更新命令。Sets 和 Push Descriptor 无需预留 Heap 描述符。Heap 的临时表页仍需独立预留。
2. allocator 在候选 free list 中按绑定顺序做 first-fit。每次绑定保持连续，同一命令的相邻区间合并；整个批次可以利用多个空洞。
3. 只有各个 lease 占用区间的末端向 `max(descriptor alignment, nonCoherentAtomSize)` 取整。一个 lease 内的命令可以共享 atom，但不同 lease 不共享。临时预留不再逐 block 向 64 KiB 取整。
4. CPU 元数据和 GPU 区间全部准备成功后，一次提交 allocator 状态变更。空间不足或准备时 CPU 分配失败不会留下部分 GPU 预留。
5. 录制时只查找命令的预留并推进本地 cursor。游标越界表示预算与实际绑定不一致，是逻辑错误；此处不再扩容、等待或访问 allocator 锁。描述符编码和 CPU 字节缓存仍有原来的同步责任。

只有预留和归还接触共享 free list。不同提交仍可能同时准备或完成，这一层保留同步。归还所需的 free-list 容量在分配阶段预留，避免 Completion 为归还 GPU 区间再申请 CPU 内存。

## 失败与回收

容量不足现在使用已有的“录制前可恢复拒绝”路径。整批命令尚未执行 preprocessing，不会出现部分 payload 被消耗后再尝试重放的问题；其完成通知仍由现有提交系统处理，不把普通容量不足标记成 device fault。

录制失败后，未提交的命令缓冲在解除引用后回收其预留；已提交的前缀仍随 Completion 退休。Vulkan 不再保留分层 worker 失败后的串行重录路径，也不需要 descriptor checkpoint/rewind。预留所有权与提交完成边界承担回收责任。

成功录制后，在所有写入者结束时 flush。正常提交继续在 GPU 完成后归还 lease；未提交的工作在确认不会执行后归还；GPU 失败而无法确认完成时仍保留原来的不复用规则。

## 改善与代价

容量改善来自两点：允许一个录制任务利用多个空洞，以及去掉临时提交的 64 KiB 尾部取整。去掉逐次 allocator 锁改善的是 CPU 录制竞争，不能代替容量管理。

Resource heap 的总容量仍然有限。一个 bind 本身过大、碎片不能容纳该 bind，或未完成提交占用过多时，预留仍会失败。First-fit 也不保证找到所有理论上存在的排列。本实现采用立即、可恢复的整批拒绝，没有增加隐式 GPU 等待、自动切分提交或 heap 迁移；调用方若要重试，必须保留或重新构造被拒绝的工作。

前置预留引入一次需求遍历和每条有需求命令的元数据。绑定稀少、单线程录制时，这些成本可能超过省下的锁开销；绑定密集或共享 lease 的并行录制更容易获益。使用固定且明确的容量边界，换取录制期间无需争用 allocator、不会因正常容量不足而半途失败。

可复现的容量、性能和 GPU 验证入口见 [测试说明](../tools/descriptor_reservation/README.md)。
