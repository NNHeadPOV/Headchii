// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <utility>

#include "video_core/renderer_vulkan/fixed_pipeline_state.h"

namespace Vulkan::RecipeState {

// Match FixedPipelineState::Refresh on devices that cannot use the last vertex.
// For static colour writes, prepare the recorded mask as the enabled variant.
// BlendingFor maps disabled writes to RGBA on dynamic devices. A static draw
// with writes disabled has a distinct zero mask in its key and cannot hit this
// variant. Never reconstruct a missing vertex layout or other dynamic state.
inline void Adapt(FixedPipelineState& state, const DynamicFeatures& features) noexcept {
    if (!features.has_provoking_vertex_last_mode) {
        state.provoking_vertex_last.Assign(0);
    }
    if (!features.has_color_write_enable) {
        state.color_write_enable_dynamic.Assign(0);
    }
}

// Invalidate old skipped entries and checkpoints only on affected devices.
inline const char* StampSuffix(const DynamicFeatures& features) noexcept {
    return features.has_provoking_vertex_last_mode && features.has_color_write_enable
               ? ""
               : " recipe-state-v2";
}

// Use the very same comparisons to reject a key and to explain its rejection.
using Flags = std::array<std::pair<bool, bool>, 7>;
inline Flags DynamicStates(const FixedPipelineState& state, const DynamicFeatures& features) noexcept {
    return {{
        {state.extended_dynamic_state != 0, features.has_extended_dynamic_state},
        {state.extended_dynamic_state_2 != 0, features.has_extended_dynamic_state_2},
        {state.extended_dynamic_state_2_logic_op != 0, features.has_extended_dynamic_state_2_logic_op},
        {state.extended_dynamic_state_3_blend != 0, features.has_extended_dynamic_state_3_blend},
        {state.extended_dynamic_state_3_enables != 0, features.has_extended_dynamic_state_3_enables},
        {state.color_write_enable_dynamic != 0, features.has_color_write_enable},
        {state.dynamic_vertex_input != 0, features.has_dynamic_vertex_input},
    }};
}

} // namespace Vulkan::RecipeState
