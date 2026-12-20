#ifndef MOER_RHI_QUEUE_TOPOLOGY_H
#define MOER_RHI_QUEUE_TOPOLOGY_H

#include "misc/Types.h"

namespace Moer::Render {

enum class EQueueType : uint8 {
    Graphics,
    Compute,
    Copy,
    Num,
    Ignore
};

/**
 * Backend-neutral physical queue identity. native_queue_id distinguishes
 * independently ordered native queues; family_id distinguishes explicit
 * queue-family ownership domains (Vulkan) and may be shared by otherwise
 * independent queues.
 */
struct RHIQueueBinding {
    EQueueType queue           = EQueueType::Ignore;
    uint32     native_queue_id = 0;
    uint32     family_id       = 0;
    /** False when the backend does not expose this logical submission role. */
    bool available = true;

    friend bool operator==(const RHIQueueBinding&, const RHIQueueBinding&) = default;
};

struct RHIQueueTopology {
    RHIQueueBinding graphics{EQueueType::Graphics, 0, 0};
    RHIQueueBinding compute{EQueueType::Compute, 0, 0};
    RHIQueueBinding copy{EQueueType::Copy, 0, 0};

    [[nodiscard]] static constexpr RHIQueueTopology SingleQueue() { return {}; }

    [[nodiscard]] static constexpr RHIQueueTopology DedicatedQueues() {
        return {{EQueueType::Graphics, 0, 0}, {EQueueType::Compute, 1, 1}, {EQueueType::Copy, 2, 2}};
    }

    [[nodiscard]] constexpr RHIQueueBinding Resolve(EQueueType queue) const {
        switch (queue) {
            case EQueueType::Graphics:
                return graphics;
            case EQueueType::Compute:
                return compute;
            case EQueueType::Copy:
                return copy;
            case EQueueType::Num:
            case EQueueType::Ignore:
                return {};
        }
        return {};
    }

    friend bool operator==(const RHIQueueTopology&, const RHIQueueTopology&) = default;
};

} // namespace Moer::Render

#endif // MOER_RHI_QUEUE_TOPOLOGY_H
