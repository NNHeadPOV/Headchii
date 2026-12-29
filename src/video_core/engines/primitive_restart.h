// SPDX-FileCopyrightText: Copyright 2026 the ScarletNX contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from ScarletNX src/nx/gpu/vk/render.c at e1ceb819bd2b48d11322bafc7852584c6c0a5c84

#pragma once

#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/topology_override.h"

namespace Tegra::Engines {

// Adapted from ScarletNX src/nx/gpu/maxwell/maxwell3d.c at e1ceb819bd2b48d11322bafc7852584c6c0a5c84
inline Maxwell3D::Regs::PrimitiveTopology EffectiveTopology(
    const Maxwell3D::Regs& regs, Maxwell3D::Regs::PrimitiveTopology topology) {
    using Regs = Maxwell3D::Regs;
    if (regs.primitive_topology_control != Regs::PrimitiveTopologyControl::UseSeparateState) {
        return topology;
    }
    return OverriddenTopology(regs.topology_override, topology);
}

constexpr u32 CustomRestartIndex(Maxwell3D::Regs::PrimitiveRestart restart,
                                 Maxwell3D::Regs::PrimitiveTopology topology,
                                 Maxwell3D::Regs::IndexFormat format) {
    using Topology = Maxwell3D::Regs::PrimitiveTopology;
    using Format = Maxwell3D::Regs::IndexFormat;
    if (!restart.enabled || restart.index == ~0U) {
        return ~0U;
    }
    switch (topology) {
    case Topology::TriangleFan:
    case Topology::TriangleStrip:
    case Topology::LineStrip:
    case Topology::TriangleStripAdjacency:
    case Topology::LineStripAdjacency: {
        const u32 mask = format == Format::UnsignedByte ? 0xffU
                       : format == Format::UnsignedShort ? 0xffffU : ~0U;
        const u32 index = restart.index & mask;
        return index == mask ? ~0U : index;
    }
    default:
        return ~0U;
    }
}

} // namespace Tegra::Engines
