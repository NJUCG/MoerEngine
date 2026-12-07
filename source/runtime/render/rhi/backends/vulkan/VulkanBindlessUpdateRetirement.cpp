#include "VulkanBindlessArray.h"
#include "rhi/RHIBindlessUpdateLifecycle.h"

#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace Moer::Render {

namespace {

uint64 ValidateUpdateCommandToken(const Array<BindlessArray::UpdateCmd>& updates) {
    using TextureUpdateInfo = BindlessArray::TextureUpdateInfo;
    using BufferUpdateInfo  = BindlessArray::BufferUpdateInfo;
    uint64 command_token    = 0;
    for (const BindlessArray::UpdateCmd& update : updates) {
        std::visit(
            [&](const auto& _cmd) {
                using TCmd = std::decay_t<decltype(_cmd)>;
                if constexpr (std::is_same_v<TCmd, TextureUpdateInfo> ||
                              std::is_same_v<TCmd, BufferUpdateInfo>) {
                    if (_cmd.command_token == 0) {
                        throw std::runtime_error("bindless update command has no lifecycle token");
                    }
                    if (command_token == 0) {
                        command_token = _cmd.command_token;
                    } else if (command_token != _cmd.command_token) {
                        throw std::runtime_error("bindless update command mixes lifecycle tokens");
                    }
                }
            },
            update
        );
    }
    return command_token;
}

template<typename TCmd>
constexpr bool k_is_texture_update = std::is_same_v<TCmd, BindlessArray::TextureUpdateInfo>;

template<typename TCmd>
RHIResource* GetUpdateResource(const TCmd& _cmd) noexcept {
    if constexpr (k_is_texture_update<TCmd>) {
        return _cmd.texture.Get();
    } else {
        return _cmd.buffer.Get();
    }
}

template<typename TCmd>
constexpr std::string_view GetUpdateKindName() noexcept {
    return k_is_texture_update<TCmd> ? "texture" : "buffer";
}

struct SlotMutationTracker {
    UnorderedSet<uint32> global_slots;
    UnorderedSet<uint32> texture_slots;
    UnorderedSet<uint32> buffer_slots;
    std::string_view     context;

    template<typename TCmd>
    void ReserveMutation(const TCmd& _cmd) {
        if (!global_slots.emplace(_cmd.array_idx).second) {
            throw std::runtime_error(
                "duplicate " + std::string(context) + " bindless global-slot mutation"
            );
        }
        auto& slots = k_is_texture_update<TCmd> ? texture_slots : buffer_slots;
        if (!slots.emplace(_cmd.slot).second) {
            throw std::runtime_error(
                "duplicate " + std::string(context) + " bindless " +
                std::string(GetUpdateKindName<TCmd>()) + "-slot mutation"
            );
        }
    }
};

} // namespace

struct VulkanBindlessArray::UpdateCompletionPlan {
    Array<std::pair<const TextureUpdateInfo*, bool>> texture_restores;
    Array<std::pair<const BufferUpdateInfo*, bool>>  buffer_restores;
    Array<const TextureUpdateInfo*>                  texture_retirements;
    Array<const BufferUpdateInfo*>                   buffer_retirements;
    UnorderedMap<uint64, uint32>                     resource_decrements;
    UnorderedMap<TextureSubresourceKeyT<VulkanTexture>, uint32, TextureSubresourceKeyHashT<VulkanTexture>>
                         view_decrements;
    UnorderedSet<uint32> global_claims;
    UnorderedSet<uint32> texture_claims;
    UnorderedSet<uint32> buffer_claims;

    template<typename TCmd>
    void ReserveClaim(
        const TCmd&          _cmd,
        const Array<uint64>& _array_generations,
        const Array<uint64>& _slot_generations,
        std::string_view     _context
    ) {
        if (_array_generations[_cmd.array_idx] == std::numeric_limits<uint64>::max()) {
            throw std::runtime_error(
                std::string(_context) + "bindless global-slot generation exhausted"
            );
        }
        if (!global_claims.emplace(_cmd.array_idx).second) {
            throw std::runtime_error(
                "duplicate " + std::string(_context) + "bindless global-slot claim"
            );
        }
        if (_slot_generations[_cmd.slot] == std::numeric_limits<uint64>::max()) {
            throw std::runtime_error(
                std::string(_context) + "bindless " + std::string(GetUpdateKindName<TCmd>()) +
                "-slot generation exhausted"
            );
        }
        auto& claims = k_is_texture_update<TCmd> ? texture_claims : buffer_claims;
        if (!claims.emplace(_cmd.slot).second) {
            throw std::runtime_error(
                "duplicate " + std::string(_context) + "bindless " +
                std::string(GetUpdateKindName<TCmd>()) + "-slot claim"
            );
        }
    }
};

bool VulkanBindlessArray::BeginUpdateCommand(const Array<BindlessArray::UpdateCmd>& _updates) {
    std::unique_lock<std::mutex> lk(mtx);

    const uint64 command_token = ValidateUpdateCommandToken(_updates);

    auto generation_matches = [&](const auto& _cmd) {
        using TCmd = std::decay_t<decltype(_cmd)>;
        if constexpr (std::is_same_v<TCmd, TextureUpdateInfo> ||
                      std::is_same_v<TCmd, BufferUpdateInfo>) {
            const auto& slot_gens =
                k_is_texture_update<TCmd> ? texture_slot_generations : buffer_slot_generations;
            const auto& slot_claims =
                k_is_texture_update<TCmd> ? texture_slot_claim_tokens : buffer_slot_claim_tokens;
            return GetUpdateResource(_cmd) != nullptr && _cmd.array_idx != 0 &&
                   _cmd.array_idx < array_slot_generations.size() && _cmd.slot != 0 &&
                   _cmd.slot < slot_gens.size() &&
                   ClassifyBindlessUpdateSlot(
                       array_slot_generations[_cmd.array_idx],
                       slot_gens[_cmd.slot],
                       array_slot_claim_tokens[_cmd.array_idx],
                       slot_claims[_cmd.slot],
                       _cmd.array_generation,
                       _cmd.slot_generation,
                       _cmd.command_token
                   ) == BindlessUpdateSlotState::Original;
        } else {
            return true;
        }
    };

    bool all_current = true;
    for (const BindlessArray::UpdateCmd& update : _updates) {
        std::visit([&](const auto& _cmd) { all_current &= generation_matches(_cmd); }, update);
    }

    UnorderedSet<uint32> global_claims;
    UnorderedSet<uint32> texture_claims;
    UnorderedSet<uint32> buffer_claims;
    for (const BindlessArray::UpdateCmd& update : _updates) {
        std::visit(
            [&](const auto& _cmd) {
                using TCmd = std::decay_t<decltype(_cmd)>;
                if constexpr (std::is_same_v<TCmd, TextureUpdateInfo> ||
                              std::is_same_v<TCmd, BufferUpdateInfo>) {
                    constexpr bool texture = k_is_texture_update<TCmd>;
                    if (!generation_matches(_cmd) || (!_cmd.free && all_current)) {
                        return;
                    }
                    const auto& generations = texture ? texture_slot_generations : buffer_slot_generations;
                    const auto& claim_tokens =
                        texture ? texture_slot_claim_tokens : buffer_slot_claim_tokens;
                    auto& claims = texture ? texture_claims : buffer_claims;
                    if (array_slot_generations[_cmd.array_idx] == std::numeric_limits<uint64>::max() ||
                        generations[_cmd.slot] == std::numeric_limits<uint64>::max()) {
                        throw std::runtime_error(
                            texture ? "bindless texture update generation exhausted" :
                                      "bindless buffer update generation exhausted"
                        );
                    }
                    if (array_slot_claim_tokens[_cmd.array_idx] != 0 || claim_tokens[_cmd.slot] != 0) {
                        throw std::runtime_error(
                            texture ? "bindless texture slot already has a lifecycle claim" :
                                      "bindless buffer slot already has a lifecycle claim"
                        );
                    }
                    if (!global_claims.emplace(_cmd.array_idx).second || !claims.emplace(_cmd.slot).second) {
                        throw std::runtime_error(
                            texture ? "duplicate bindless texture update generation claim" :
                                      "duplicate bindless buffer update generation claim"
                        );
                    }
                }
            },
            update
        );
    }
    ApplySlotClaims(global_claims, texture_claims, buffer_claims, command_token);
    return all_current;
}

void VulkanBindlessArray::FinalizeUpdateCommand(
    const Array<UpdateCmd>& _updates,
    bool                    _gpu_update_succeeded
) {
    std::unique_lock<std::mutex> lock(mtx);
    const uint64                 command_token = ValidateUpdateCommandToken(_updates);
    if (command_token == 0) {
        return;
    }
    const UpdateCompletionPlan plan = BuildFinalizationPlan(_updates, _gpu_update_succeeded);
    ValidateReferenceDecrements(plan);
    ApplyCompletionPlan(plan, command_token);
}

void VulkanBindlessArray::DiscardUpdateCommand(const Array<UpdateCmd>& _updates) {
    std::unique_lock<std::mutex> lock(mtx);
    const uint64                 command_token = ValidateUpdateCommandToken(_updates);
    if (command_token == 0) {
        return;
    }
    const UpdateCompletionPlan plan = BuildDiscardPlan(_updates);
    ValidateReferenceDecrements(plan);
    ApplyCompletionPlan(plan, command_token);
}

VulkanBindlessArray::UpdateCompletionPlan
VulkanBindlessArray::BuildFinalizationPlan(const Array<UpdateCmd>& updates, bool gpu_update_succeeded) const {
    UpdateCompletionPlan plan;
    SlotMutationTracker  tracker{.context = "pending"};

    auto plan_entry = [&](const auto& _cmd) {
        using TCmd             = std::decay_t<decltype(_cmd)>;
        constexpr bool texture = k_is_texture_update<TCmd>;
        constexpr auto expected_type = texture ? EResourceType::Texture : EResourceType::Buffer;
        const auto&    slot_gens     = texture ? texture_slot_generations : buffer_slot_generations;
        const auto&    slot_claims   = texture ? texture_slot_claim_tokens : buffer_slot_claim_tokens;
        RHIResource*   resource      = GetUpdateResource(_cmd);
        const std::string kind(GetUpdateKindName<TCmd>());

        if (resource == nullptr || _cmd.array_idx == 0 || _cmd.array_idx >= bindings.size() ||
            _cmd.slot == 0 || _cmd.slot >= slot_gens.size()) {
            throw std::runtime_error("invalid pending bindless " + kind + " retirement");
        }
        const BindlessUpdateSlotState state = ClassifyBindlessUpdateSlot(
            array_slot_generations[_cmd.array_idx],
            slot_gens[_cmd.slot],
            array_slot_claim_tokens[_cmd.array_idx],
            slot_claims[_cmd.slot],
            _cmd.array_generation,
            _cmd.slot_generation,
            _cmd.command_token
        );
        const BindlessUpdateFinalizationAction action =
            GetBindlessUpdateFinalizationAction(state, _cmd.free, gpu_update_succeeded);
        if (action == BindlessUpdateFinalizationAction::Ignore) {
            return;
        }

        const BindingRecord& binding = bindings[_cmd.array_idx];
        const bool           binding_mismatch =
            binding.resource != nullptr &&
            (binding.resource != resource || binding.descriptor_slot != _cmd.slot ||
             binding.type != expected_type);

        if (action == BindlessUpdateFinalizationAction::Restore) {
            if (binding_mismatch) {
                throw std::runtime_error("rejected bindless " + kind + " release lost slot ownership");
            }
            const auto allocation = resource_allocation_counts.find(uint64(resource));
            if (allocation == resource_allocation_counts.end() || allocation->second.count == 0) {
                throw std::runtime_error("rejected bindless " + kind + " release lost resource ownership");
            }
            if constexpr (texture) {
                const auto& key = texture_view_infos[_cmd.array_idx];
                if (key.texture != ResourceCast(_cmd.texture.Get())) {
                    throw std::runtime_error("rejected bindless texture release lost its view");
                }
                const auto tex_entry = texture_view_ref_counts.find(uint64(key.texture));
                if (tex_entry == texture_view_ref_counts.end()) {
                    throw std::runtime_error("rejected bindless texture release has no texture entry");
                }
                const auto view = tex_entry->second.find(key);
                if (view == tex_entry->second.end() || view->second == 0) {
                    throw std::runtime_error("rejected bindless texture release has no view ownership");
                }
            }
            tracker.ReserveMutation(_cmd);
            if constexpr (texture) {
                plan.texture_restores.emplace_back(
                    &_cmd, state == BindlessUpdateSlotState::ClaimedByCommand
                );
            } else {
                plan.buffer_restores.emplace_back(
                    &_cmd, state == BindlessUpdateSlotState::ClaimedByCommand
                );
            }
            return;
        }

        if (_cmd.free) {
            if (binding.resource != nullptr) {
                throw std::runtime_error("pending bindless " + kind + " release slot is not empty");
            }
        } else if (binding_mismatch) {
            throw std::runtime_error("pending bindless " + kind + " cancellation lost slot ownership");
        }

        if (state == BindlessUpdateSlotState::Original) {
            plan.ReserveClaim(_cmd, array_slot_generations, slot_gens, "pending ");
        }
        tracker.ReserveMutation(_cmd);
        ++plan.resource_decrements[uint64(resource)];
        if constexpr (texture) {
            const auto& key = texture_view_infos[_cmd.array_idx];
            if (key.texture != ResourceCast(_cmd.texture.Get())) {
                throw std::runtime_error("pending bindless texture release lost its view");
            }
            ++plan.view_decrements[key];
            plan.texture_retirements.push_back(&_cmd);
        } else {
            plan.buffer_retirements.push_back(&_cmd);
        }
    };

    // Validate the whole retirement transaction before changing membership
    // or exposing any slot to another producer.
    for (const BindlessArray::UpdateCmd& update : updates) {
        std::visit(
            [&](const auto& _cmd) {
                using TCmd = std::decay_t<decltype(_cmd)>;
                if constexpr (std::is_same_v<TCmd, TextureUpdateInfo> ||
                              std::is_same_v<TCmd, BufferUpdateInfo>) {
                    plan_entry(_cmd);
                }
            },
            update
        );
    }

    return plan;
}

VulkanBindlessArray::UpdateCompletionPlan
VulkanBindlessArray::BuildDiscardPlan(const Array<UpdateCmd>& updates) const {
    UpdateCompletionPlan plan;
    SlotMutationTracker  tracker{.context = "discarded"};

    auto plan_entry = [&](const auto& _cmd) {
        using TCmd             = std::decay_t<decltype(_cmd)>;
        constexpr bool texture = k_is_texture_update<TCmd>;
        constexpr auto expected_type = texture ? EResourceType::Texture : EResourceType::Buffer;
        const auto&    slot_gens     = texture ? texture_slot_generations : buffer_slot_generations;
        const auto&    slot_claims   = texture ? texture_slot_claim_tokens : buffer_slot_claim_tokens;
        RHIResource*   resource      = GetUpdateResource(_cmd);
        const std::string kind(GetUpdateKindName<TCmd>());

        if (resource == nullptr || _cmd.array_idx == 0 || _cmd.array_idx >= bindings.size() ||
            _cmd.slot == 0 || _cmd.slot >= slot_gens.size()) {
            throw std::runtime_error("invalid discarded bindless " + kind + " update");
        }
        const BindlessUpdateSlotState state = ClassifyBindlessUpdateSlot(
            array_slot_generations[_cmd.array_idx],
            slot_gens[_cmd.slot],
            array_slot_claim_tokens[_cmd.array_idx],
            slot_claims[_cmd.slot],
            _cmd.array_generation,
            _cmd.slot_generation,
            _cmd.command_token
        );
        if (state == BindlessUpdateSlotState::Stale) {
            return;
        }

        const BindingRecord& binding = bindings[_cmd.array_idx];
        const bool           binding_mismatch =
            binding.resource != nullptr &&
            (binding.resource != resource || binding.descriptor_slot != _cmd.slot ||
             binding.type != expected_type);

        if (_cmd.free) {
            if (state != BindlessUpdateSlotState::Original) {
                return;
            }
            if (binding_mismatch) {
                throw std::runtime_error("discarded bindless " + kind + " release lost slot ownership");
            }
            tracker.ReserveMutation(_cmd);
            if constexpr (texture) {
                plan.texture_restores.emplace_back(&_cmd, false);
            } else {
                plan.buffer_restores.emplace_back(&_cmd, false);
            }
            return;
        }

        if (binding_mismatch) {
            throw std::runtime_error("discarded bindless " + kind + " allocation lost slot ownership");
        }
        tracker.ReserveMutation(_cmd);
        if (state == BindlessUpdateSlotState::Original) {
            plan.ReserveClaim(_cmd, array_slot_generations, slot_gens, "discarded ");
        }
        ++plan.resource_decrements[uint64(resource)];
        if constexpr (texture) {
            const auto& key = texture_view_infos[_cmd.array_idx];
            if (key.texture != ResourceCast(_cmd.texture.Get())) {
                throw std::runtime_error("discarded bindless texture allocation lost its view");
            }
            ++plan.view_decrements[key];
            plan.texture_retirements.push_back(&_cmd);
        } else {
            plan.buffer_retirements.push_back(&_cmd);
        }
    };

    for (const BindlessArray::UpdateCmd& update : updates) {
        std::visit(
            [&](const auto& _cmd) {
                using TCmd = std::decay_t<decltype(_cmd)>;
                if constexpr (std::is_same_v<TCmd, TextureUpdateInfo> ||
                              std::is_same_v<TCmd, BufferUpdateInfo>) {
                    plan_entry(_cmd);
                }
            },
            update
        );
    }

    return plan;
}

void VulkanBindlessArray::ValidateReferenceDecrements(const UpdateCompletionPlan& plan) const {
    for (const auto& [resource, decrement] : plan.resource_decrements) {
        const auto allocation = resource_allocation_counts.find(resource);
        if (allocation == resource_allocation_counts.end() || allocation->second.count < decrement) {
            throw std::runtime_error("bindless resource retirement exceeds its reference count");
        }
    }
    for (const auto& [key, decrement] : plan.view_decrements) {
        const auto texture = texture_view_ref_counts.find(uint64(key.texture));
        if (texture == texture_view_ref_counts.end()) {
            throw std::runtime_error("pending bindless texture retirement has no texture entry");
        }
        const auto view = texture->second.find(key);
        if (view == texture->second.end() || view->second < decrement) {
            throw std::runtime_error("bindless texture retirement exceeds its view reference count");
        }
    }
}

void VulkanBindlessArray::ApplySlotClaims(
    const UnorderedSet<uint32>& array_slots,
    const UnorderedSet<uint32>& texture_slots,
    const UnorderedSet<uint32>& buffer_slots,
    uint64                      command_token
) {
    for (const uint32 slot : array_slots) {
        ++array_slot_generations[slot];
        array_slot_claim_tokens[slot] = command_token;
    }
    for (const uint32 slot : texture_slots) {
        ++texture_slot_generations[slot];
        texture_slot_claim_tokens[slot] = command_token;
    }
    for (const uint32 slot : buffer_slots) {
        ++buffer_slot_generations[slot];
        buffer_slot_claim_tokens[slot] = command_token;
    }
}

void VulkanBindlessArray::ApplyCompletionPlan(const UpdateCompletionPlan& plan, uint64 command_token) {
    // All entries and reference decrements have been validated under mtx.
    ApplySlotClaims(plan.global_claims, plan.texture_claims, plan.buffer_claims, command_token);

    // A rejected free never reached a GPU ordering point. Roll it back to
    // an active CPU binding instead of recycling the descriptor while
    // older submissions may still read it. This command is the only owner
    // allowed to undo its generation claim.
    auto restore_entries = [&](const auto& restores, auto& slot_gens, auto& slot_claims, EResourceType type, const char* kind) {
        for (const auto& [restore, claimed] : restores) {
            if (claimed && !RollbackBindlessUpdateSlotClaim(
                               array_slot_generations[restore->array_idx],
                               slot_gens[restore->slot],
                               array_slot_claim_tokens[restore->array_idx],
                               slot_claims[restore->slot],
                               restore->array_generation,
                               restore->slot_generation,
                               restore->command_token
                           )) {
                throw std::runtime_error(
                    std::string("rejected bindless ") + kind + " release lost its lifecycle claim"
                );
            }
            bindings[restore->array_idx] = BindingRecord{
                .resource        = GetUpdateResource(*restore),
                .descriptor_slot = restore->slot,
                .type            = type,
            };
        }
    };

    restore_entries(
        plan.texture_restores,
        texture_slot_generations,
        texture_slot_claim_tokens,
        EResourceType::Texture,
        "texture"
    );
    restore_entries(
        plan.buffer_restores,
        buffer_slot_generations,
        buffer_slot_claim_tokens,
        EResourceType::Buffer,
        "buffer"
    );

    for (const TextureUpdateInfo* retirement : plan.texture_retirements) {
        bindings[retirement->array_idx] = BindingRecord{};
        UntrackResource(uint64(retirement->texture.Get()));
        UntrackTextureView(retirement->array_idx);
    }
    for (const BufferUpdateInfo* retirement : plan.buffer_retirements) {
        bindings[retirement->array_idx] = BindingRecord{};
        UntrackResource(uint64(retirement->buffer.Get()));
    }
    // Publish free slots only after every membership change is complete.
    for (const TextureUpdateInfo* retirement : plan.texture_retirements) {
        free_slots.push_back(retirement->array_idx);
        free_texture_slots.push_back(retirement->slot);
    }
    for (const BufferUpdateInfo* retirement : plan.buffer_retirements) {
        free_slots.push_back(retirement->array_idx);
        free_buffer_slots.push_back(retirement->slot);
    }
}

} // namespace Moer::Render
