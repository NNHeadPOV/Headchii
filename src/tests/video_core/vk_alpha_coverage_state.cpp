// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Alpha-to-coverage and alpha-to-one are dynamic state (VK_EXT_extended_dynamic_state3) whose
// value RasterizerVulkan derives from one register, two bits of it, and from the bound pipeline:
// they are enabled only for a fragment shader that writes colour 0. A write to that register has to
// mark both for recording, and each draw compares the value it would record with the last one
// recorded in the command buffer, so a pipeline that changes the answer records it too.

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

namespace {
using Tegra::Engines::Maxwell3D;

struct Channel {
    Channel() {
        channel.memory_manager = &memory;
        channel.Init(system, 0);
        channel.BindRasterizer(&rasterizer);
        tracker.SetupTables(channel);
        tracker.ChangeChannel(channel);
    }

    Maxwell3D& Engine() {
        return channel.payload->maxwell_3d;
    }

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    Tegra::Control::ChannelState channel{0};
    Vulkan::StateTracker tracker;
};
} // Anonymous namespace

TEST_CASE("A write to the alpha control register marks alpha-to-coverage and alpha-to-one",
          "[vulkan_state_tracker]") {
    Channel f;
    constexpr u32 method = MAXWELL3D_REG_INDEX(anti_alias_alpha_control);
    for (const u32 value : {0x1U, 0x11U, 0x10U, 0x0U}) {
        CAPTURE(value);
        f.Engine().dirty.flags.reset();
        f.Engine().CallMethod(f.system, method, value, true);
        CHECK(f.tracker.TouchAlphaToCoverageEnable());
        CHECK(f.tracker.TouchAlphaToOneEnable());
    }
}

TEST_CASE("Alpha-to-coverage and alpha-to-one are recorded when their value changes",
          "[vulkan_state_tracker]") {
    Vulkan::StateTracker tracker;
    // Nothing recorded yet in the command buffer: the first draw records.
    CHECK(tracker.ChangeAlphaToCoverage(false));
    CHECK(tracker.ChangeAlphaToOne(false));
    // The same answer, as with the same registers and pipeline: nothing to record.
    CHECK_FALSE(tracker.ChangeAlphaToCoverage(false));
    CHECK_FALSE(tracker.ChangeAlphaToOne(false));
    // A pipeline that writes colour 0 with the registers unchanged turns them on.
    CHECK(tracker.ChangeAlphaToCoverage(true));
    CHECK(tracker.ChangeAlphaToOne(true));
    // A depth-only pipeline next: recorded off again.
    CHECK(tracker.ChangeAlphaToCoverage(false));
    CHECK(tracker.ChangeAlphaToOne(false));
    // A new command buffer has nothing recorded.
    tracker.InvalidateCommandBufferState();
    CHECK(tracker.ChangeAlphaToCoverage(false));
    CHECK(tracker.ChangeAlphaToOne(false));
    tracker.InvalidateState();
    CHECK(tracker.ChangeAlphaToCoverage(false));
    CHECK(tracker.ChangeAlphaToOne(false));
}

TEST_CASE("A pipeline change alone marks alpha-to-coverage and alpha-to-one before the fast path",
          "[vulkan_state_tracker]") {
    Vulkan::StateTracker tracker;
    // Draw A: a pipeline that writes colour 0, with alpha-to-coverage and alpha-to-one on in the
    // registers, recorded both on.
    CHECK(tracker.ChangeAlphaToCoverage(true));
    CHECK(tracker.ChangeAlphaToOne(true));
    tracker.TouchAlphaToCoverageEnable();
    tracker.TouchAlphaToOneEnable();

    SECTION("draw B's pipeline writes no colour 0: both are marked") {
        tracker.MarkChangedAlphaStates(true, false, true, false);
        CHECK(tracker.TouchAlphaToCoverageEnable());
        CHECK(tracker.TouchAlphaToOneEnable());
    }
    SECTION("draw B's pipeline also writes colour 0: nothing is marked") {
        tracker.MarkChangedAlphaStates(true, true, true, true);
        CHECK_FALSE(tracker.TouchAlphaToCoverageEnable());
        CHECK_FALSE(tracker.TouchAlphaToOneEnable());
    }
    SECTION("only the states the device records as dynamic are marked") {
        tracker.MarkChangedAlphaStates(true, false, false, false);
        CHECK(tracker.TouchAlphaToCoverageEnable());
        CHECK_FALSE(tracker.TouchAlphaToOneEnable());
    }
    SECTION("a new command buffer has nothing recorded: any value is marked") {
        tracker.InvalidateCommandBufferState();
        tracker.TouchAlphaToCoverageEnable();
        tracker.TouchAlphaToOneEnable();
        tracker.MarkChangedAlphaStates(true, true, true, true);
        CHECK(tracker.TouchAlphaToCoverageEnable());
        CHECK(tracker.TouchAlphaToOneEnable());
    }
}
