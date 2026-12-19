// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <optional>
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
            REQUIRE(std::string_view{Vulkan::RecipeState::StampSuffix(device, true)}.empty() ==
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

TEST_CASE("Only native task and mesh sequences can omit the recorded layout", "[vulkan]") {
    using Shader::Stage;
    const auto mesh = [](std::initializer_list<Stage> stages) {
        return Vulkan::RecipeState::IsMeshSequence(stages.size(),
                                                  [&](size_t i) { return stages.begin()[i]; });
    };
    REQUIRE(mesh({Stage::Mesh}));
    REQUIRE(mesh({Stage::Task, Stage::Mesh}));
    REQUIRE(mesh({Stage::Mesh, Stage::Fragment}));
    REQUIRE(mesh({Stage::Task, Stage::Mesh, Stage::Fragment}));
    REQUIRE_FALSE(mesh({}));
    REQUIRE_FALSE(mesh({Stage::Task}));
    REQUIRE_FALSE(mesh({Stage::VertexB, Stage::Fragment}));
    REQUIRE_FALSE(mesh({Stage::Task, Stage::VertexB, Stage::Fragment}));
    REQUIRE_FALSE(mesh({Stage::Mesh, Stage::VertexB}));
    REQUIRE_FALSE(mesh({Stage::Mesh, Stage::Fragment, Stage::Fragment}));
    REQUIRE_FALSE(mesh({Stage::Task, Stage::Mesh, Stage::Fragment, Stage::Fragment}));
    REQUIRE_FALSE(Vulkan::RecipeState::IsMeshSequence(2, [](size_t i) -> std::optional<Stage> {
        if (i == 0) {
            return Stage::Mesh;
        }
        return std::nullopt;
    }));
}

TEST_CASE("Static mesh preparation matches the draw without changing shared vertex records",
          "[vulkan]") {
    using namespace Vulkan;
    FixedPipelineState recorded{};
    recorded.dynamic_vertex_input.Assign(1);
    recorded.extended_dynamic_state.Assign(1);
    recorded.attributes[2].raw = 7;
    recorded.binding_divisors[5] = 9;
    recorded.vertex_strides[4] = 32;
    recorded.attachments[1].raw = 5;
    DynamicFeatures device{};
    device.has_extended_dynamic_state = true;
    device.has_provoking_vertex_last_mode = true;
    device.has_color_write_enable = true;
    recorded.color_write_enable_dynamic.Assign(1);
    auto vertex = recorded;
    REQUIRE_FALSE(RecipeState::AdaptMesh(vertex, device, true, false));
    REQUIRE_FALSE(RecipeState::AdaptMesh(vertex, device, false, true));
    REQUIRE_FALSE(Compatible(vertex, device));
    REQUIRE(std::memcmp(&recorded, &vertex, sizeof(vertex)) == 0);
    auto mesh = recorded;
    REQUIRE(RecipeState::AdaptMesh(mesh, device, true, true));
    REQUIRE(Compatible(mesh, device));
    REQUIRE(mesh.Size() == 368);
    REQUIRE(mesh.attribute_types == 0);
    REQUIRE(mesh.attributes[2].raw == 0);
    REQUIRE(mesh.binding_divisors[5] == 0);
    REQUIRE(mesh.vertex_strides[4] == 0);
    REQUIRE(mesh.attachments[1].raw == 5);
    REQUIRE_FALSE(RecipeState::AdaptMesh(mesh, device, true, true));
    REQUIRE_FALSE(std::string_view{RecipeState::StampSuffix(device, true)}.empty());
    REQUIRE(std::string_view{RecipeState::StampSuffix(device, false)}.empty());
    device.has_color_write_enable = false;
    REQUIRE(std::string_view{RecipeState::StampSuffix(device, true)} ==
            " recipe-state-v2 recipe-static-mesh-v1");
    device.has_color_write_enable = true;
    device.has_dynamic_vertex_input = true;
    REQUIRE_FALSE(RecipeState::AdaptMesh(vertex, device, true, true));
    REQUIRE(Compatible(vertex, device));
    REQUIRE(std::string_view{RecipeState::StampSuffix(device, true)}.empty());
}
