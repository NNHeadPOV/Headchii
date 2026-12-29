// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/engines/maxwell_3d.h"

namespace Tegra::Engines {

/// The topology a draw uses when the separate topology register is in effect. The override has its
/// own numbers: points, lines and line strips are one higher than in draw.begin, and the legacy
/// values (0x1001 and up) name the same shapes again. A value with no shape keeps the draw's own.
[[nodiscard]] constexpr Maxwell3D::Regs::PrimitiveTopology OverriddenTopology(
    Maxwell3D::Regs::PrimitiveTopologyOverride value, Maxwell3D::Regs::PrimitiveTopology own) {
    using Override = Maxwell3D::Regs::PrimitiveTopologyOverride;
    using Topology = Maxwell3D::Regs::PrimitiveTopology;
    switch (value) {
    case Override::None:
        return own;
    case Override::Points:
    case Override::LegacyPoints:
        return Topology::Points;
    case Override::Lines:
    case Override::LegacyLines:
    case Override::LegacyLinesImm:
    case Override::LegacyIndexedLines:
    case Override::LegacyIndexedLines2:
        return Topology::Lines;
    case Override::LineStrip:
    case Override::LegacyLineStrip:
    case Override::LegacyIndexedLineStrip:
        return Topology::LineStrip;
    case Override::Triangles:
    case Override::LegacyTriangles:
    case Override::LegacyIndexedTriangles:
    case Override::LegacyIndexedTriangles2:
        return Topology::Triangles;
    case Override::TriangleStrip:
    case Override::LegacyTriangleStrip:
    case Override::LegacyIndexedTriangleStrip:
        return Topology::TriangleStrip;
    case Override::LegacyTriangleFan:
    case Override::LegacyIndexedTriangleFan:
    case Override::LegacyTriangleFanImm:
        return Topology::TriangleFan;
    case Override::LinesAdjacency:
        return Topology::LinesAdjacency;
    case Override::LineStripAdjacency:
        return Topology::LineStripAdjacency;
    case Override::TrianglesAdjacency:
        return Topology::TrianglesAdjacency;
    case Override::TriangleStripAdjacency:
        return Topology::TriangleStripAdjacency;
    case Override::Patches:
        return Topology::Patches;
    }
    return own;
}

} // namespace Tegra::Engines
