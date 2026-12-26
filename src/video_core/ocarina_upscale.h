// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string_view>

#include "common/common_types.h"

namespace VideoCommon {

enum class OcarinaUpscaleBackend { Native, Fsr, Dlss };

/// The game's output passes the temporal upscaler can replace.
enum class OcarinaUpscalePass {
    None,
    /// The 3/4 upscale (1080p to 1440p docked, 810p to 1080p handheld).
    ThreeQuarter,
    /// The output pass at 1:1: 2560x1440 docked and 1920x1080 handheld with the Max Resolution
    /// add-on.
    OneToOne,
    /// The upscale from a 16:9 scene the game's dynamic resolution or the DLSS render scale shrank.
    Scaled,
};

/// The compute pass whose depth texture is the scene depth the upscaler reprojects.
constexpr u64 OcarinaDepthReaderKey = 0x20ab4117f4db5bdbULL; // shader 1fc7a0423116281f

/// Passes are matched by native program key, which only the game's code decides: the shader hash
/// changes with every lowering change that touches the program.
constexpr OcarinaUpscalePass FindOcarinaUpscalePass(u64 native_key, u64 shader_hash) {
    using enum OcarinaUpscalePass;
    switch (native_key) {
    case 0x6f9367bd41dc0b58ULL: // shader e40f5efb5480e692
        return ThreeQuarter;
    case 0xda6df3e54c716df2ULL: // shader 6bd913e1f34e83eb
        return OneToOne;
    case 0xe4cda162ff6009e2ULL: // shader 9302bc0d6d1d9bc1, in the field (#903)
    case 0xd8efd9f0c95abd80ULL: // shader 03bf0ffc7d2d0bed, handheld (#1866)
    case 0x6093c9143ba0904dULL: // shader 4fc573c197e2879c, in menus (#903)
        return Scaled;
    }
    // No capture of the other two programs has their native key yet. Neither ran in a v131072
    // session on RADV, handheld with and without Max Resolution, into the Deku Tree.
    switch (shader_hash) {
    case 0xef542df87cacfe9eULL:
        return ThreeQuarter;
    case 0x4c1ae2fe58f30a97ULL: // an older hash of 6093c9143ba0904d
        return Scaled;
    case 0xc033c3ddc9f0897bULL:
        return OneToOne;
    }
    return None;
}

/// Whether a pass draws the scene at a size the upscaler takes. The full-size and scaled passes take
/// any scene up to their target that is 16:9, or has the target's shape: 21:9 with an ultrawide mod
/// (#1665). full_size_target: a full-size or scaled pass to 2560x1440.
constexpr bool OcarinaUpscaleSizesMatch(OcarinaUpscalePass pass, bool full_size_target,
                                        u32 scene_width, u32 scene_height, u32 target_width,
                                        u32 target_height) {
    if (full_size_target || pass == OcarinaUpscalePass::Scaled) {
        const auto has_shape = [&](s64 width, s64 height) {
            const s64 skew = scene_width * height - scene_height * width;
            return (skew < 0 ? -skew : skew) <= width * 2;
        };
        return scene_width <= target_width && scene_height <= target_height &&
               (has_shape(16, 9) || has_shape(target_width, target_height));
    }
    if (pass == OcarinaUpscalePass::OneToOne) {
        return target_width == scene_width && target_height == scene_height;
    }
    return target_width == scene_width * 4 / 3 && target_height == scene_height * 4 / 3;
}

/// render_scaled: a DLSS render-scale patch shrank the scene to a size FSR 3.1 takes, so FSR 3.1
/// reconstructs it when DLSS can't run.
/// resolution_scaled: the resolution setting is not 1x. The upscaler refuses the rescaled scene on
/// every frame, and its retries would switch No sharpening off and on.
constexpr OcarinaUpscaleBackend SelectOcarinaUpscaler(bool fsr_enabled, bool dlss_enabled,
                                                    bool dlss_available, bool render_scaled,
                                                    std::string_view override,
                                                    bool resolution_scaled = false) {
    if (resolution_scaled || override == "native") {
        return OcarinaUpscaleBackend::Native;
    }
    if (override == "fsr") {
        return OcarinaUpscaleBackend::Fsr;
    }
    if ((dlss_enabled || override == "dlss") && dlss_available) {
        return OcarinaUpscaleBackend::Dlss;
    }
    return fsr_enabled || render_scaled ? OcarinaUpscaleBackend::Fsr
                                        : OcarinaUpscaleBackend::Native;
}

/// EDEN_NX2_DLSS_GLOW: exactly "0" turns the glow repair below off. Not set (empty here) and any
/// other value leave it to the preset.
constexpr bool OcarinaDlssGlowAllowed(std::string_view value) {
    return value != "0";
}

/// Whether DLSS is handed motion that points outside the picture where the game's glows and
/// particles changed it, which is meant to keep it from reusing its last picture there. Square
/// blocks in them were observed with preset M, so only with that preset. allowed:
/// OcarinaDlssGlowAllowed. frame_gen: DLSS Frame Generation is requested in an available session
/// (Streamline::FrameGenActive); it would move pixels by the same motion, so never then. failed:
/// the upscaler failed and records no more frames.
constexpr bool OcarinaDlssGlowWanted(bool allowed, bool preset_m, bool frame_gen, bool failed) {
    return allowed && preset_m && !frame_gen && !failed;
}

/// Whether the scene the fog was drawn into can be marked for an upscaler that works at
/// width x height: a scene of exactly that size, and for DLSS also the target the game pads (DLSS
/// Balanced draws 2276x1280 into 2288x1280; under 16 pixels per dimension, as the camera accepts
/// it). The marks keep the upscaler's size and read the scene's top left corner.
constexpr bool OcarinaEffectsSceneFits(bool dlss, u32 scene_width, u32 scene_height, u32 width,
                                       u32 height) {
    if (scene_width == width && scene_height == height) {
        return true;
    }
    return dlss && width >= 640 && height >= 360 && scene_width >= width &&
           scene_height >= height && scene_width - width < 16 && scene_height - height < 16;
}

/// The horizontal motion, in render pixels, that ocarina_dlss_glow_motion.comp writes for a cut
/// pixel in column x (the shader holds the same rule): it must point outside the last picture and
/// stay within Streamline's [-1, 1] range after the 16-bit float image stored it. A width that
/// such a float holds exactly (11 significant bits: every width to 2048, even ones to 4096) goes
/// one picture width to the farther side. Any other width would be rounded, 2049 to 2048 (inside
/// the picture from column 0) and 2051 to 2052 (out of range), so it goes the largest power of two
/// in the width, which is more than half of it, to the nearer side.
constexpr f32 OcarinaDlssGlowMotionX(u32 width, u32 x) {
    u32 top = 0; // the highest set bit, GLSL's findMSB
    while ((width >> top) > 1) {
        ++top;
    }
    const u32 drop = top > 10 ? top - 10 : 0;
    const bool left = x < width / 2;
    if (((width >> drop) << drop) == width) {
        return left ? static_cast<f32>(width) : -static_cast<f32>(width);
    }
    const f32 reach = static_cast<f32>(u32{1} << top);
    return left ? -reach : reach;
}

/// Which frames' effects (the game's glows and particles) are saved and marked, for the passes of
/// vk_ocarina_camera_motion.cpp. A new set of images starts from a new one of these.
struct OcarinaEffectsMarks {
    std::optional<u64> base_frame;
    std::optional<u64> marked_frame;
    std::optional<u64> previous_marked_frame;
    std::optional<u64> consumed_frame;

    /// The scene before the effects was saved. drop_mark: a mark already made in this frame
    /// belongs to an earlier save, so it counts for nothing until this save's scene is marked.
    constexpr void Save(u64 frame, bool drop_mark) {
        if (drop_mark && marked_frame == frame) {
            marked_frame.reset();
        }
        base_frame = frame;
    }

    /// Whether the frame's effects can be marked: only against a scene saved in the same frame.
    [[nodiscard]] constexpr bool CanMark(u64 frame) const {
        return base_frame == frame;
    }

    constexpr void Mark(u64 frame) {
        previous_marked_frame = marked_frame;
        marked_frame = frame;
    }

    /// The frame's scene could not be saved after all: nothing of it is marked or will be.
    constexpr void Drop(u64 frame) {
        if (base_frame == frame) {
            base_frame.reset();
        }
        if (marked_frame == frame) {
            marked_frame.reset();
        }
    }

    [[nodiscard]] constexpr bool Marked(u64 frame) const {
        return marked_frame == frame;
    }

    /// The frame's marks were handed to the upscaler: Record made its image from them.
    constexpr void Consume(u64 frame) {
        consumed_frame = frame;
    }

    /// Whether the frame before's marks were handed to the upscaler. A frame can be marked and
    /// still go without them (another preset at its evaluation, frame generation requested).
    [[nodiscard]] constexpr bool ConsumedBefore(u64 frame) const {
        return frame != 0 && consumed_frame == frame - 1;
    }

    /// Whether the frame before was marked too, so that its marks say where an effect just was.
    /// history_kept: for DLSS, the frame before's marks were handed to it (ConsumedBefore) and it
    /// keeps the picture it made of that frame (false for the first frame, after a frame it
    /// declined, a camera cut or a change of its sizes or options). FSR reads its mask without
    /// this and passes true.
    [[nodiscard]] constexpr bool HasPrevious(u64 frame, bool history_kept) const {
        return history_kept && frame != 0 && previous_marked_frame == frame - 1;
    }
};

/// Whether Record makes the upscaler's image from a frame's marks: the upscaler wants it (always
/// for FSR, OcarinaDlssGlowWanted for DLSS at the evaluation), the effects did not fail, the frame
/// is marked and the marks have the frame's size.
constexpr bool OcarinaEffectsConsumed(bool wanted, bool failed, bool marked, bool same_size) {
    return wanted && !failed && marked && same_size;
}

/// The motion DLSS is handed for a frame, and whether it is the cut one.
template <typename View, typename Image>
struct OcarinaDlssMotion {
    View view;
    Image image;
    bool cut; ///< StreamlineDlssUpscaler::Inputs::motion_cut
};

/// With the glow motion made for the frame, that view and image together with the flag that
/// withholds the frame's depth and motion tags from DLSS Frame Generation; else the scene's.
template <typename View, typename Image>
constexpr OcarinaDlssMotion<View, Image> SelectOcarinaDlssMotion(bool glow_made, View glow_view,
                                                                 Image glow_image, View scene_view,
                                                                 Image scene_image) {
    return glow_made ? OcarinaDlssMotion<View, Image>{glow_view, glow_image, true}
                     : OcarinaDlssMotion<View, Image>{scene_view, scene_image, false};
}

/// Texture LOD bias added to Ocarina's mipmapped samplers while FSR upscales. AMD recommends
/// log2(render / output) - 1: -1.58 for docked 1440p -> 4K.
constexpr float OcarinaFsrLodBias(OcarinaUpscaleBackend backend) {
    return backend == OcarinaUpscaleBackend::Fsr ? -1.58f : 0.0f;
}

/// Whether a sampler with that bias keeps it for an image: only docked (handheld isn't measured),
/// not for images the GPU wrote (render targets would read a mip too sharp), and not once the
/// upscaler failed this session (the game's own pass runs again).
constexpr bool KeepOcarinaFsrLodBias(bool docked, bool upscaler_failed, bool gpu_written) {
    return docked && !upscaler_failed && !gpu_written;
}

} // namespace VideoCommon
