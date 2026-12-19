// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise the same guest register state on the recording and playback device profiles.
// No Vulkan device is needed to build these draw keys.

#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_vulkan/vk_recipe_state.h"

namespace {

using Maxwell = Tegra::Engines::Maxwell3D;
using Regs = Maxwell::Regs;
using Vulkan::DynamicFeatures;
using Vulkan::FixedPipelineState;
using Vulkan::RecipeState::Adapt;

constexpr u32 kRgba = 0xf;
constexpr u32 kPartialRb = 0x5; // R and B, matching BlendingAttachment mask bits 0 and 2

DynamicFeatures RecipeDevice() {
    DynamicFeatures features{};
    features.driver_id = 1;
    features.driver_version = 1;
    features.has_extended_dynamic_state = true;
    features.has_extended_dynamic_state_2 = true;
    features.has_extended_dynamic_state_2_logic_op = true;
    features.has_extended_dynamic_state_3_blend = false;
    features.has_extended_dynamic_state_3_enables = false;
    features.has_dynamic_vertex_input = true;
    features.has_color_write_enable = true;
    features.has_provoking_vertex = true;
    features.has_provoking_vertex_first_mode = true;
    features.has_provoking_vertex_last_mode = true;
    return features;
}

DynamicFeatures StaticColourDevice() {
    auto features = RecipeDevice();
    features.has_color_write_enable = false;
    features.has_provoking_vertex_last_mode = false;
    return features;
}

void SetTargetMask(Regs& regs, size_t index, bool r, bool g, bool b, bool a) {
    regs.color_mask[index].R.Assign(r ? 1 : 0);
    regs.color_mask[index].G.Assign(g ? 1 : 0);
    regs.color_mask[index].B.Assign(b ? 1 : 0);
    regs.color_mask[index].A.Assign(a ? 1 : 0);
}

void SetAllMasks(Regs& regs, bool r, bool g, bool b, bool a) {
    for (size_t index = 0; index < Regs::NumRenderTargets; ++index) {
        SetTargetMask(regs, index, r, g, b, a);
    }
}

u32 MaskBits(const FixedPipelineState::BlendingAttachment& attachment) {
    return attachment.raw & 0xf;
}

bool SameKey(const FixedPipelineState& left, const FixedPipelineState& right) {
    return left.Size() == right.Size() && std::memcmp(&left, &right, left.Size()) == 0;
}

// Draw-side key: Refresh, then CanonicalizeNative, matching native draws when
// canonical keys are on. RecordedKeyForThisDevice also rewrites driver fields
// and may run CanonicalizeKeyState; those live in vk_pipeline_cache.cpp.
FixedPipelineState DrawKey(Maxwell& maxwell3d, DynamicFeatures features) {
    maxwell3d.dirty.flags.set();
    FixedPipelineState state;
    std::memset(&state, 0, sizeof(state));
    state.Refresh(maxwell3d, features);
    state.CanonicalizeNative(~0U);
    return state;
}

FixedPipelineState AdaptedRecord(Maxwell& maxwell3d, DynamicFeatures record_features,
                                 DynamicFeatures device_features) {
    auto recorded = DrawKey(maxwell3d, record_features);
    recorded.driver_id = device_features.driver_id;
    recorded.driver_version = device_features.driver_version;
    Adapt(recorded, device_features);
    recorded.CanonicalizeNative(~0U);
    return recorded;
}

struct DrawEngine {
    DrawEngine() : memory{system, device_memory, 32, 1ULL << 31}, maxwell3d{memory} {
        maxwell3d.regs.rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        maxwell3d.regs.color_mask_common = 0;
        maxwell3d.regs.provoking_vertex = Regs::ProvokingVertex::Last;
        maxwell3d.draw_manager.draw_state.topology = Regs::PrimitiveTopology::Triangles;
        SetAllMasks(maxwell3d.regs, true, true, true, true);
    }

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory;
    Maxwell maxwell3d;
};

} // namespace

TEST_CASE("BlendingFor remaps a fully disabled mask only with dynamic colour writes",
          "[vulkan][recipe_draw_state]") {
    DrawEngine engine;
    SetAllMasks(engine.maxwell3d.regs, false, false, false, false);

    FixedPipelineState dynamic_writes;
    std::memset(&dynamic_writes, 0, sizeof(dynamic_writes));
    dynamic_writes.color_write_enable_dynamic.Assign(1);
    const auto remapped = dynamic_writes.BlendingFor(engine.maxwell3d.regs, 0);
    REQUIRE(MaskBits(remapped) == kRgba);

    FixedPipelineState static_writes;
    std::memset(&static_writes, 0, sizeof(static_writes));
    static_writes.color_write_enable_dynamic.Assign(0);
    const auto kept_zero = static_writes.BlendingFor(engine.maxwell3d.regs, 0);
    REQUIRE(MaskBits(kept_zero) == 0);

    SetTargetMask(engine.maxwell3d.regs, 0, true, false, true, false);
    REQUIRE(MaskBits(dynamic_writes.BlendingFor(engine.maxwell3d.regs, 0)) == kPartialRb);
    REQUIRE(MaskBits(static_writes.BlendingFor(engine.maxwell3d.regs, 0)) == kPartialRb);

    SetAllMasks(engine.maxwell3d.regs, true, true, true, true);
    REQUIRE(MaskBits(dynamic_writes.BlendingFor(engine.maxwell3d.regs, 0)) == kRgba);
    REQUIRE(MaskBits(static_writes.BlendingFor(engine.maxwell3d.regs, 0)) == kRgba);
}

TEST_CASE("Refresh stores the enabled-variant mask before Adapt sees the record",
          "[vulkan][recipe_draw_state]") {
    DrawEngine engine;
    const auto recipe = RecipeDevice();

    SetAllMasks(engine.maxwell3d.regs, false, false, false, false);
    const auto recorded_off = DrawKey(engine.maxwell3d, recipe);
    REQUIRE(recorded_off.color_write_enable_dynamic.Value() == 1);
    REQUIRE(MaskBits(recorded_off.attachments[0]) == kRgba);
    REQUIRE(recorded_off.provoking_vertex_last.Value() == 1);

    SetAllMasks(engine.maxwell3d.regs, true, true, true, true);
    const auto recorded_on = DrawKey(engine.maxwell3d, recipe);
    REQUIRE(recorded_on.color_write_enable_dynamic.Value() == 1);
    REQUIRE(MaskBits(recorded_on.attachments[0]) == kRgba);
    REQUIRE(SameKey(recorded_off, recorded_on));

    SetTargetMask(engine.maxwell3d.regs, 0, true, false, true, false);
    for (size_t index = 1; index < Regs::NumRenderTargets; ++index) {
        SetTargetMask(engine.maxwell3d.regs, index, true, false, true, false);
    }
    const auto recorded_partial = DrawKey(engine.maxwell3d, recipe);
    REQUIRE(MaskBits(recorded_partial.attachments[0]) == kPartialRb);
    REQUIRE_FALSE(SameKey(recorded_partial, recorded_on));
}

TEST_CASE("Adapted recorded draw state matches static Refresh for enabled writes",
          "[vulkan][recipe_draw_state]") {
    DrawEngine engine;
    const auto recipe = RecipeDevice();
    const auto static_device = StaticColourDevice();

    SetAllMasks(engine.maxwell3d.regs, true, true, true, true);
    const auto adapted_on = AdaptedRecord(engine.maxwell3d, recipe, static_device);
    const auto draw_on = DrawKey(engine.maxwell3d, static_device);
    REQUIRE(adapted_on.color_write_enable_dynamic.Value() == 0);
    REQUIRE(adapted_on.provoking_vertex_last.Value() == 0);
    REQUIRE(MaskBits(adapted_on.attachments[0]) == kRgba);
    REQUIRE(draw_on.color_write_enable_dynamic.Value() == 0);
    REQUIRE(draw_on.provoking_vertex_last.Value() == 0);
    REQUIRE(MaskBits(draw_on.attachments[0]) == kRgba);
    REQUIRE(SameKey(adapted_on, draw_on));

    SetAllMasks(engine.maxwell3d.regs, false, false, false, false);
    const auto adapted_recorded_off = AdaptedRecord(engine.maxwell3d, recipe, static_device);
    SetAllMasks(engine.maxwell3d.regs, true, true, true, true);
    const auto draw_enabled = DrawKey(engine.maxwell3d, static_device);
    REQUIRE(MaskBits(adapted_recorded_off.attachments[0]) == kRgba);
    REQUIRE(SameKey(adapted_recorded_off, draw_enabled));
}

TEST_CASE("Static writes-off Refresh stays a distinct zero-mask key",
          "[vulkan][recipe_draw_state]") {
    DrawEngine engine;
    const auto recipe = RecipeDevice();
    const auto static_device = StaticColourDevice();

    SetAllMasks(engine.maxwell3d.regs, false, false, false, false);
    const auto adapted_recorded_off = AdaptedRecord(engine.maxwell3d, recipe, static_device);
    const auto draw_off = DrawKey(engine.maxwell3d, static_device);
    REQUIRE(MaskBits(adapted_recorded_off.attachments[0]) == kRgba);
    REQUIRE(draw_off.color_write_enable_dynamic.Value() == 0);
    REQUIRE(MaskBits(draw_off.attachments[0]) == 0);
    REQUIRE_FALSE(SameKey(adapted_recorded_off, draw_off));

    SetAllMasks(engine.maxwell3d.regs, true, true, true, true);
    const auto draw_on = DrawKey(engine.maxwell3d, static_device);
    REQUIRE_FALSE(SameKey(draw_on, draw_off));

    SetTargetMask(engine.maxwell3d.regs, 0, true, false, true, false);
    for (size_t index = 1; index < Regs::NumRenderTargets; ++index) {
        SetTargetMask(engine.maxwell3d.regs, index, true, false, true, false);
    }
    const auto adapted_partial = AdaptedRecord(engine.maxwell3d, recipe, static_device);
    const auto draw_partial = DrawKey(engine.maxwell3d, static_device);
    REQUIRE(MaskBits(adapted_partial.attachments[0]) == kPartialRb);
    REQUIRE(SameKey(adapted_partial, draw_partial));
    REQUIRE_FALSE(SameKey(adapted_partial, draw_on));
    REQUIRE_FALSE(SameKey(adapted_partial, draw_off));
}

TEST_CASE("A static record that already has colour-write 0 and mask 0 matches writes-off Refresh",
          "[vulkan][recipe_draw_state]") {
    DrawEngine engine;
    const auto static_device = StaticColourDevice();

    SetAllMasks(engine.maxwell3d.regs, false, false, false, false);
    auto recorded = DrawKey(engine.maxwell3d, static_device);
    REQUIRE(recorded.color_write_enable_dynamic.Value() == 0);
    REQUIRE(MaskBits(recorded.attachments[0]) == 0);

    Adapt(recorded, static_device);
    recorded.CanonicalizeNative(~0U);
    const auto draw_off = DrawKey(engine.maxwell3d, static_device);
    REQUIRE(SameKey(recorded, draw_off));

    auto reverse = recorded;
    auto colour_device = RecipeDevice();
    Adapt(reverse, colour_device);
    REQUIRE(reverse.color_write_enable_dynamic.Value() == 0);
    const auto flags = Vulkan::RecipeState::DynamicStates(reverse, colour_device);
    REQUIRE(flags[5].first != flags[5].second);
}

TEST_CASE("Adapt keeps a recorded mask and does not invent the BlendingFor remap",
          "[vulkan][recipe_draw_state]") {
    DrawEngine engine;
    const auto recipe = RecipeDevice();
    const auto static_device = StaticColourDevice();

    SetAllMasks(engine.maxwell3d.regs, false, false, false, false);
    auto malformed = DrawKey(engine.maxwell3d, recipe);
    REQUIRE(MaskBits(malformed.attachments[0]) == kRgba);
    malformed.attachments[0].raw = (malformed.attachments[0].raw & ~0xfU);
    REQUIRE(malformed.color_write_enable_dynamic.Value() == 1);
    REQUIRE(MaskBits(malformed.attachments[0]) == 0);

    Adapt(malformed, static_device);
    malformed.CanonicalizeNative(~0U);
    const auto draw_off = DrawKey(engine.maxwell3d, static_device);
    SetAllMasks(engine.maxwell3d.regs, true, true, true, true);
    const auto draw_on = DrawKey(engine.maxwell3d, static_device);
    REQUIRE(malformed.color_write_enable_dynamic.Value() == 0);
    REQUIRE(MaskBits(malformed.attachments[0]) == 0);
    REQUIRE(SameKey(malformed, draw_off));
    REQUIRE_FALSE(SameKey(malformed, draw_on));
}

TEST_CASE("RefreshBlending writes the same attachments Refresh stores",
          "[vulkan][recipe_draw_state]") {
    DrawEngine engine;
    const auto recipe = RecipeDevice();
    SetAllMasks(engine.maxwell3d.regs, false, false, false, false);

    const auto refreshed = DrawKey(engine.maxwell3d, recipe);
    FixedPipelineState blending = refreshed;
    engine.maxwell3d.dirty.flags.set();
    blending.RefreshBlending(engine.maxwell3d);
    blending.CanonicalizeNative(~0U);
    REQUIRE(MaskBits(blending.attachments[0]) == kRgba);
    REQUIRE(std::memcmp(refreshed.attachments.data(), blending.attachments.data(),
                        sizeof(refreshed.attachments)) == 0);
}
