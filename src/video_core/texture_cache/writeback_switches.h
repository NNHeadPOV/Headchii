// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "common/settings.h"

namespace VideoCommon::WritebackSwitches {

inline constexpr u64 DuskbloodsNetworkTestProgramId = 0x0400D1D02399A000ULL;
inline constexpr u64 KirbyForgottenLandNs2eProgramId = 0x04004D300C5AE001ULL;
inline constexpr u64 KirbyAirRidersProgramId = 0x040077201BE50000ULL;
inline constexpr u64 FireEmblemFortunesWeaveProgramId = 0x04007EF01F8AE000ULL;

/// Titles whose collector write-backs and stale-page uploads are on, and but for the ones
/// JoinWritebackDefault leaves out their join write-backs too: they sample
/// GPU-written images the collector would drop, which otherwise show recycled host memory
/// (The Duskbloods' rainbow-noise characters, Kirby's garbled loading text, #2422, Kirby Air
/// Riders' black mode cards after leaving the lessons, Fortune's Weave's striped sky and white
/// bloom after menus, #1951). Fortune's Weave write-backs are enabled on Vulkan only.
[[nodiscard]] constexpr bool WritebackDefault(u64 program_id, Settings::RendererBackend backend) {
    return program_id == DuskbloodsNetworkTestProgramId ||
           program_id == KirbyForgottenLandNs2eProgramId ||
           program_id == KirbyAirRidersProgramId ||
           (program_id == FireEmblemFortunesWeaveProgramId &&
            backend == Settings::RendererBackend::Vulkan);
}

[[nodiscard]] inline bool WritebackDefault() {
    return WritebackDefault(Settings::GetCurrentProgramID(),
                            Settings::values.renderer_backend.GetValue());
}

/// Of the titles above, those whose GPU-written images are also written back when a new image is
/// made over them. Kirby Air Riders goes without: its cards are lost only when the collector drops
/// them, and the old images stay cached, where the collector still writes them back.
[[nodiscard]] constexpr bool JoinWritebackDefault(u64 program_id,
                                                  Settings::RendererBackend backend) {
    return program_id != KirbyAirRidersProgramId && WritebackDefault(program_id, backend);
}

[[nodiscard]] inline bool JoinWritebackDefault() {
    return JoinWritebackDefault(Settings::GetCurrentProgramID(),
                                Settings::values.renderer_backend.GetValue());
}

/// Titles whose render targets go without the write-back of the old one they are made over at
/// another size. Kirby changes its resolution during play, with up to 22 waits for old targets in
/// one frame, and draws the new ones whole but for the channels ReplacesResizedTarget checks. The
/// others have not been checked for that.
[[nodiscard]] constexpr bool SkipsResizedTargets(u64 program_id) {
    return program_id == KirbyForgottenLandNs2eProgramId;
}

[[nodiscard]] inline bool AnyWritebackOn() {
    return WritebackDefault();
}

[[nodiscard]] inline bool UploadStale() {
    return WritebackDefault();
}

} // namespace VideoCommon::WritebackSwitches
