// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/engines/topology_override.h"

using Regs = Tegra::Engines::Maxwell3D::Regs;
using Override = Regs::PrimitiveTopologyOverride;
using Topology = Regs::PrimitiveTopology;
using Tegra::Engines::OverriddenTopology;

TEST_CASE("Topology override: legacy values name the usual shapes", "[video_core]") {
    // Kingdom Hearts Final Mix draws its first weapon swing with 0x1015.
    REQUIRE(OverriddenTopology(Override{0x1015}, Topology::Points) == Topology::TriangleFan);
    REQUIRE(OverriddenTopology(Override::LegacyPoints, Topology::Lines) == Topology::Points);
    REQUIRE(OverriddenTopology(Override::LegacyLines, Topology::Points) == Topology::Lines);
    REQUIRE(OverriddenTopology(Override::LegacyLineStrip, Topology::Points) == Topology::LineStrip);
    REQUIRE(OverriddenTopology(Override::LegacyTriangles, Topology::Points) == Topology::Triangles);
    REQUIRE(OverriddenTopology(Override::LegacyTriangleStrip, Topology::Points) ==
            Topology::TriangleStrip);
}

TEST_CASE("Topology override: no value passes on a shape that does not exist", "[video_core]") {
    for (u32 value = 0; value < 0x2000; ++value) {
        const auto topology = OverriddenTopology(Override{value}, Topology::Quads);
        REQUIRE(topology <= Topology::Patches);
    }
    REQUIRE(OverriddenTopology(Override::None, Topology::Quads) == Topology::Quads);
    REQUIRE(OverriddenTopology(Override{0x1004}, Topology::Quads) == Topology::Quads);
}
