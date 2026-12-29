// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Frame generation selection and presentation constraints.

#pragma once

#include <cstddef>

#include "common/common_types.h"
#include "common/settings_enums.h"

namespace VideoCore {

// LSFG 4.0 fixes its interpolation times when creating the session. Target-rate pacing may
// alternate between zero and one midpoint without rebuilding the model on every frame.
[[nodiscard]] constexpr u32 Lsfg4Multiplier(u32 manual, u32 target_rate) {
    return target_rate == 0 ? manual : 2;
}

struct Lsfg4Outputs {
    size_t first;
    size_t count;
};

/// Present only equally spaced frames. A 4x session can supply a midpoint when short on
/// buffers. Neither of the 3x samples would be at the right time for 2x.
[[nodiscard]] constexpr Lsfg4Outputs SelectLsfg4Outputs(u32 multiplier, size_t available) {
    if (multiplier < 2 || multiplier > 4 || available == 0) {
        return {};
    }
    if (available >= multiplier - 1) {
        return {0, multiplier - 1};
    }
    return multiplier == 4 ? Lsfg4Outputs{1, 1} : Lsfg4Outputs{};
}

/// The Legend of Zelda: Ocarina of Time. Its DLSS evaluation hands DLSS Frame Generation the
/// depth, the motion vectors and the camera (vk_ocarina_camera_motion.cpp); no other game does yet.
constexpr u64 OCARINA_PROGRAM_ID = 0x0400486024DEC000ULL;

/// Why NVIDIA DLSS Frame Generation can't run this session.
enum class DlssgBlock : u8 {
    None,
    NoStreamline, ///< Built without NVIDIA Streamline (Windows x64 builds have it)
    DlssOff,      ///< "Use NVIDIA DLSS" is off, and DLSS-G's inputs come from the DLSS evaluation
    NoGameInputs, ///< The game hands no depth, motion vectors and camera
    NotLoaded,    ///< Streamline could not load DLSS-G or turned it off (scRGB output); it logs why
};

struct DlssgSession {
    bool streamline;  ///< Built with NVIDIA Streamline
    bool dlss;        ///< "Use NVIDIA DLSS" is on
    u64 program_id;   ///< The running game
    bool loaded;      ///< Streamline attached DLSS-G and nothing turned it off since
};

[[nodiscard]] constexpr DlssgBlock BlockedDlssg(const DlssgSession& session) {
    if (!session.streamline) {
        return DlssgBlock::NoStreamline;
    }
    if (!session.dlss) {
        return DlssgBlock::DlssOff;
    }
    if (session.program_id != OCARINA_PROGRAM_ID) {
        return DlssgBlock::NoGameInputs;
    }
    if (!session.loaded) {
        return DlssgBlock::NotLoaded;
    }
    return DlssgBlock::None;
}

/// The frame generation that runs: the chosen type, except that NVIDIA DLSS Frame Generation
/// gives way to Lichii Optical Flow Frame Generation while it is blocked.
[[nodiscard]] constexpr Settings::FrameGenType ActiveFrameGenType(Settings::FrameGenType chosen,
                                                                  DlssgBlock block) {
    if (chosen == Settings::FrameGenType::NvidiaDlssG && block != DlssgBlock::None) {
        return Settings::FrameGenType::OpticalFlow;
    }
    return chosen;
}

} // namespace VideoCore
