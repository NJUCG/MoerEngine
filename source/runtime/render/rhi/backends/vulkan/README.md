# Vulkan RHI

## Design Notes

* [Swapchain 与 Present 的逻辑模型演进](../../../../../../docs/VULKAN_PRESENTATION_REFACTOR.md)：完成条件、资源生命周期和职责边界的逐步拆分，以及 Copy / Direct 路径的取舍。
* [描述符绑定与分配模型](../../../../../../docs/VULKAN_DESCRIPTOR_DESIGN.md)：API 表达、存储所有权及生命周期的区别。
* [临时描述符预留](../../../../../../docs/VULKAN_DESCRIPTOR_RESERVATION.md)：提交前预留、录制游标和失败重录的责任边界。

## Source responsibilities

| Source | Responsibility |
|---|---|
| `VulkanDevice.cpp` | Device initialization, capabilities, fault handling and resource entry points. |
| `VulkanPipelineCreation.cpp` | Shader binding reflection and graphics/compute pipeline construction; implements the existing device entry points. |
| `VulkanPipeline.cpp` | Pipeline-owned layouts and binding metadata. |
| `VulkanRaytracingResource.cpp` | BLAS/TLAS storage, stable scene instance slots and generation of instance updates. |
| `VulkanNativeQueue.cpp` | Native queue submission and semaphore/label operations. |
| `VulkanQueue.cpp` | Reserve logical submission values, submit native commands, reject requests and hand ownership to Completion. |
| `VulkanCommandRecorder.*` | Device-owned recording workspace per logical queue; owns reusable/quarantined Contexts and recording profiles. |
| `VulkanCommandRecording.cpp` | Validate and replay compiled Graphics/Compute RHI commands into Vulkan command buffers. |
| `VulkanCopyCommandRecording.cpp` | Validate Copy queries and record Copy commands using the same Recorder workspace model. |
| `VulkanSubmission.h` | Owning packets shared by Recorder, Submission and Completion, independent of queue wrapper types. |
| `VulkanQueueCompletion.cpp` | Confirm GPU outcomes, publish results/callbacks and return safe Contexts to Recorder. |
| `VulkanQueuePresentation.cpp` | Presentation-source transactions, swapchain acquisition and presentation-private command recording. |
| `VulkanBarrier.cpp` | Validate and translate explicit ranges, stages, accesses, layouts and ownership transfers. |
| `VulkanCopyQueue.cpp` | Copy queue handoff, submission and completion. |
| `VulkanCommandProfiler.*` | Recorder-owned timestamp collection and CPU recording profiles. |
| `VulkanSurfaceSupport.cpp` | Swapchain surface support queries. |

Executor explicitly sequences queue reservation, Recorder recording, queue
submission and Completion retirement. Device owns one Recorder per logical
queue; the previous queue-owned Context pools and profiles move there, without
duplicating storage or adding a worker. Active Contexts remain owned by submission
packets. Completion returns them only after GPU confirmation, query publication
and Context callbacks; failed work follows the existing abandon/quarantine rules.
Device drains and destroys queues before destroying Recorders.

The existing transferable gate lease travels with the packet from reservation
through the native submission decision. It serializes mutable recording state,
not GPU execution. `VulkanQueueInternal.h` only declares shared submission helpers;
it introduces no additional runtime owner. Application dependency scheduling belongs to RDG. Vulkan rejects nonempty
non-Compiled submissions and inferred barriers; no backend reorderer, tracker
or preferred-state restore remains.

Creation calls requiring `VK_SUCCESS` use a check that throws in every build
configuration. Partial pipeline construction releases shader modules, layouts
and the pipeline object on failure. Expected runtime statuses still follow the
existing retry/recreate/fault classification. External-memory creation chains
are local values whose lifetime covers the native allocation call.

Scene instance IDs name stable array slots. Free/reuse updates that same slot;
native instance bytes are generated for each prepared update instead of kept
in a second persistent CPU array. Prepared commands retain their native input
resources through the existing submission lifetime.

## Descriptor storage and binding

The shader-facing set/binding interface is preserved. The device selects native
**descriptor heap > descriptor buffer > descriptor sets** from its capabilities;
ordinary and bindless pipelines both use that backend. Pipeline reflection only
selects traditional sets for concrete fallback constraints: input attachments in
the current implementation or a complete heap push-data layout over the device limit.

Heap pipelines use shader binding mappings and push data. Buffer pipelines may
combine descriptor-buffer offsets with one push descriptor set when the device
supports bufferless push descriptors. Pass authors do not select these APIs.

| Owner | Responsibility |
|---|---|
| `VulkanDescriptorHeap` | Encode/cache native descriptors and own the selected backend's GPU storage; no descriptor byte storage in sets mode. |
| `VulkanDescriptorBufferAllocator` | Reserve byte ranges and recycle them under existing submission or persistent-array lifetime guarantees. |
| `VulkanBindlessTables` | Share storage buffers, sampled images and samplers across manual and automatic bindings. Keep compatible sets and their layouts alive for pipeline fallback. |
| `VulkanPipelineState` | Retain backend choice, layouts or heap mappings, binding offsets, and immediate-data metadata. |
| `VulkanCommandList` / `VulkanDescriptorBinding.cpp` | Write/bind descriptors and immediate data; own transient native pools and texel views until context completion. |

See [Vulkan descriptor backends](../../../../../../docs/VULKAN_DESCRIPTOR_BACKENDS.md)
for selection rules, lifetime guarantees, the cost of maintaining fallback sets,
and the reproducible GPU readback matrix.

## Lifetime boundaries

Resources retain their CPU cache slot references until destruction. A cached
descriptor handle does not own the resource; the resource must remain alive
while its descriptor is copied or used by the GPU.

A submission lease owns ranges reserved before native command recording.
An immutable plan assigns ranges to commands; each recorder consumes them with
a local cursor. Failed recording discards its command buffers before recycling the lease.
Writes are flushed after recording, and storage is recycled after GPU completion or after all referencing
work has been discarded. Dropping a shared pointer alone does not authorize reuse
of GPU storage. Persistent bindless tables retain their own leases.

## Validation

`VulkanHeaderContract` checks the shared Vulkan header contract, and
`VulkanDescriptorBufferAllocatorContract` exercises allocation, concurrent
recording, atomic allocation failure, and retirement without requiring a Vulkan GPU.
`VulkanFailureContract` verifies failure propagation with assertions disabled;
`VulkanRaytracingInstanceContract` covers growth, slot reuse and invalid frees.

Integration-test observers, scripted failures, and submission probes live in
`source/test/vulkan`. Ordinary builds exclude their registration state and
runtime branches. On a Vulkan-capable platform, explicitly enable them before
building the integration executable:

```sh
cmake -S . -B build -DMOER_VULKAN_TEST_SUPPORT=ON
cmake --build build --target TestRHIParallelRecordVulkan
```

Set `MOER_VULKAN_TEST_SUPPORT=OFF` (the default) to return to the ordinary build.
An observer's storage must still outlive all observed work; enabling test support
does not change submission ownership or callback lifetime rules.

`VulkanFaultInjection` in the test directory owns process-local trigger counters.
Configure it before device/worker startup. Fault CLI arguments and descriptor
tests using `--inject-worker-failure` require the same opt-in build; normal
device initialization and queue constructors carry no injection parameters.

The macOS Render target currently excludes the Vulkan backend. A successful
macOS engine build or CPU contract test does not validate Vulkan GPU execution.
 * Add dummy descriptor when set or binding are not consistent in shader code.
 * Fix RT pipleine running errors.
