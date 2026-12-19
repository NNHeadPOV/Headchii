// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_recipe_state.h"

namespace {
bool Compatible(const Vulkan::FixedPipelineState& state, const Vulkan::DynamicFeatures& device) {
    const auto flags = Vulkan::RecipeState::DynamicStates(state, device);
    return std::all_of(flags.begin(), flags.end(), [](auto flag) {
        return flag.first == flag.second;
    });
}
} // namespace

TEST_CASE("Recipe preparation matches the draw's provoking vertex and colour masks", "[vulkan]") {
    Vulkan::FixedPipelineState recorded;
    std::memset(&recorded, 0, sizeof(recorded));
    recorded.provoking_vertex_last.Assign(1);
    recorded.color_write_enable_dynamic.Assign(1);
    recorded.dynamic_vertex_input.Assign(1);
    recorded.color_formats[0] = 0xd5;
    recorded.attachments[0].raw = 0xf;
    recorded.attachments[1].raw = 0x5;

    for (bool last : {false, true}) {
        for (bool color : {false, true}) {
            Vulkan::DynamicFeatures device{};
            device.has_provoking_vertex_last_mode = last;
            device.has_color_write_enable = color;
            device.has_dynamic_vertex_input = true;
            auto key = recorded;
            Vulkan::RecipeState::Adapt(key, device);
            REQUIRE(Compatible(key, device));
            REQUIRE(key.provoking_vertex_last.Value() == static_cast<u32>(last));
            REQUIRE(key.color_write_enable_dynamic.Value() == static_cast<u32>(color));
            REQUIRE(key.attachments[0].raw == 0xf);
            REQUIRE(key.attachments[1].raw == 0x5);
            REQUIRE(std::string_view{Vulkan::RecipeState::StampSuffix(device)}.empty() ==
                    (last && color));
            if (!color) {
                auto disabled = key;
                disabled.attachments[0].raw = 0;
                REQUIRE(std::memcmp(&key, &disabled, key.Size()) != 0);
            }
            auto again = key;
            Vulkan::RecipeState::Adapt(again, device);
            REQUIRE(std::memcmp(&key, &again, sizeof(key)) == 0);
        }
    }
}

TEST_CASE("Adapting a recipe preserves independent device mismatches", "[vulkan]") {
    Vulkan::FixedPipelineState state;
    std::memset(&state, 0, sizeof(state));
    Vulkan::DynamicFeatures device{};
    state.provoking_vertex_last.Assign(1);
    state.color_write_enable_dynamic.Assign(1);
    state.dynamic_vertex_input.Assign(1);
    Vulkan::RecipeState::Adapt(state, device);
    REQUIRE_FALSE(Compatible(state, device));
    device.has_dynamic_vertex_input = true;
    REQUIRE(Compatible(state, device));
    state.extended_dynamic_state_2_logic_op.Assign(1);
    state.dynamic_state.logic_op_enable.Assign(1);
    Vulkan::RecipeState::Adapt(state, device);
    REQUIRE_FALSE(Compatible(state, device));
    device.has_extended_dynamic_state_2_logic_op = true;
    device.has_extended_dynamic_state_3_blend = true;
    REQUIRE_FALSE(Compatible(state, device));
    device.has_extended_dynamic_state_3_blend = false;
    device.has_color_write_enable = true;
    Vulkan::RecipeState::Adapt(state, device);
    REQUIRE_FALSE(Compatible(state, device));
}
