// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "video_core/dirty_flags.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/vertex_input_stride.h"

namespace {

using Tegra::Engines::Maxwell3D;
using VideoCommon::Dirty::VertexBuffer0;
using VideoCommon::Dirty::VertexBuffers;

u32 StreamMethod(u32 stream, u32 word) {
    return static_cast<u32>(MAXWELL3D_REG_INDEX(vertex_streams) +
                            stream * (sizeof(Maxwell3D::Regs::VertexStream) / sizeof(u32)) + word);
}

} // namespace

TEST_CASE("A vertex stream stride write marks VertexBuffers and not a later cache flag",
          "[video_core][dirty_flags]") {
    Maxwell3D::DirtyState::Tables tables{};
    VideoCommon::Dirty::SetupDirtyFlags(tables);

    for (u32 stream = 0; stream < Maxwell3D::Regs::NumVertexArrays; ++stream) {
        const u32 stride = StreamMethod(stream, 0);
        const u32 address_high = StreamMethod(stream, 1);
        const u32 address_low = StreamMethod(stream, 2);
        const u32 frequency = StreamMethod(stream, 3);

        CHECK(tables[0][stride] == static_cast<u8>(VertexBuffer0 + stream));
        CHECK(tables[1][stride] == VertexBuffers);
        CHECK(tables[0][address_high] == static_cast<u8>(VertexBuffer0 + stream));
        CHECK(tables[1][address_high] == VertexBuffers);
        CHECK(tables[0][address_low] == static_cast<u8>(VertexBuffer0 + stream));
        CHECK(tables[1][address_low] == VertexBuffers);

        // Frequency is the divisor word. The common table leaves it clear; the Vulkan table
        // maps it to VertexInput.
        CHECK(tables[0][frequency] == VideoCommon::Dirty::NullEntry);
        CHECK(tables[1][frequency] == VideoCommon::Dirty::NullEntry);
    }
}

TEST_CASE("Clearing VertexBuffers after a stride write leaves both UpdateVertexInput flags clear",
          "[video_core][dirty_flags]") {
    Maxwell3D::DirtyState::Tables tables{};
    VideoCommon::Dirty::SetupDirtyFlags(tables);

    Maxwell3D::DirtyState::Flags flags{};
    const u32 stride = StreamMethod(0, 0);
    flags[tables[0][stride]] = true;
    flags[tables[1][stride]] = true;

    CHECK(flags[VertexBuffers]);
    CHECK(flags[VertexBuffer0]);

    // BufferCache::UpdateVertexBuffers clears VertexBuffers before the draw records vertex input.
    flags[VertexBuffers] = false;
    // BindHostVertexBuffers then clears the per-stream bit.
    flags[VertexBuffer0] = false;

    CHECK_FALSE(flags[VertexBuffers]);
    CHECK_FALSE(flags[VertexBuffer0]);
}

TEST_CASE("Dynamic vertex input detects a stride change against the last recorded strides",
          "[video_core][vertex_input_stride]") {
    std::array<u32, 32> recorded{};
    recorded[0] = 12;
    recorded[3] = 48;
    recorded[4] = 48;

    std::array<u32, 32> current = recorded;
    const auto get_stride = [&current](u32 stream) { return current[stream]; };

    CHECK_FALSE(VideoCommon::VertexInputStrideChanged(recorded, 32, get_stride));

    current[5] = 64;
    CHECK(VideoCommon::VertexInputStrideChanged(recorded, 32, get_stride));

    current = recorded;
    current[3] = 52;
    CHECK(VideoCommon::VertexInputStrideChanged(recorded, 32, get_stride));

    CHECK(VideoCommon::EffectiveVertexStride(48, 2, 0) == 48);
    CHECK(VideoCommon::EffectiveVertexStride(48, 2, 1U << 2) == 72);
}
