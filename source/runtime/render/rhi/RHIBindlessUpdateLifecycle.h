#pragma once

#include "misc/Types.h"
#include <limits>

namespace Moer::Render {

enum class BindlessUpdateSlotState : uint8 {
    Stale,
    Original,
    ClaimedByCommand,
};

enum class BindlessUpdateFinalizationAction : uint8 {
    Ignore,
    Retire,
    Restore,
};

// A bindless mutation owns two slots: one entry in the shader-visible handle
// array and one entry in the typed descriptor array. Treat the pair as one
// lifecycle unit so an old command can never act on only half of a reused
// binding.
constexpr BindlessUpdateSlotState ClassifyBindlessUpdateSlot(
    uint64 current_array_generation,
    uint64 current_typed_generation,
    uint64 array_claim_token,
    uint64 typed_claim_token,
    uint64 command_array_generation,
    uint64 command_typed_generation,
    uint64 command_token
) {
    if (command_token == 0) {
        return BindlessUpdateSlotState::Stale;
    }

    if (current_array_generation == command_array_generation &&
        current_typed_generation == command_typed_generation &&
        array_claim_token == 0 && typed_claim_token == 0) {
        return BindlessUpdateSlotState::Original;
    }

    if (command_array_generation != std::numeric_limits<uint64>::max() &&
        command_typed_generation != std::numeric_limits<uint64>::max() &&
        current_array_generation == command_array_generation + 1 &&
        current_typed_generation == command_typed_generation + 1 &&
        array_claim_token == command_token && typed_claim_token == command_token) {
        return BindlessUpdateSlotState::ClaimedByCommand;
    }

    return BindlessUpdateSlotState::Stale;
}

constexpr BindlessUpdateFinalizationAction GetBindlessUpdateFinalizationAction(
    BindlessUpdateSlotState state,
    bool                    is_free,
    bool                    gpu_update_succeeded
) {
    if (state == BindlessUpdateSlotState::Stale) {
        return BindlessUpdateFinalizationAction::Ignore;
    }
    if (gpu_update_succeeded) {
        return is_free ? BindlessUpdateFinalizationAction::Retire
                        : BindlessUpdateFinalizationAction::Ignore;
    }
    return is_free ? BindlessUpdateFinalizationAction::Restore
                    : BindlessUpdateFinalizationAction::Retire;
}

constexpr bool RollbackBindlessUpdateSlotClaim(
    uint64& current_array_generation,
    uint64& current_typed_generation,
    uint64& array_claim_token,
    uint64& typed_claim_token,
    uint64  command_array_generation,
    uint64  command_typed_generation,
    uint64  command_token
) {
    if (ClassifyBindlessUpdateSlot(
            current_array_generation,
            current_typed_generation,
            array_claim_token,
            typed_claim_token,
            command_array_generation,
            command_typed_generation,
            command_token
        ) != BindlessUpdateSlotState::ClaimedByCommand) {
        return false;
    }
    current_array_generation = command_array_generation;
    current_typed_generation = command_typed_generation;
    array_claim_token         = 0;
    typed_claim_token         = 0;
    return true;
}

} // namespace Moer::Render
