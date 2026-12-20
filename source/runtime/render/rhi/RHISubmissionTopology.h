#pragma once

#include "misc/Types.h"

namespace Moer::Render {

// Translation is parallel by default. SerialControl is an explicit CPU-side
// scheduling barrier; it does not change the queue on which GPU work executes.
enum class ERHITranslateExecutionClass : uint8 {
    Parallel      = 0,
    SerialControl = 1,
};

struct SubmissionKey {
    uint64 op_seq{0};
    uint32 submit_idx{0};

    friend constexpr bool operator==(const SubmissionKey&, const SubmissionKey&) = default;

    friend constexpr bool operator<(const SubmissionKey& _lhs, const SubmissionKey& _rhs) {
        return _lhs.op_seq < _rhs.op_seq ||
               (_lhs.op_seq == _rhs.op_seq && _lhs.submit_idx < _rhs.submit_idx);
    }
};

} // namespace Moer::Render
