// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Picture tuning for presented layers: brightness and colour controls in linear light and a
// choice of tone mappers, between the decode and the encode of vulkan_hdr_convert.frag.
//
// The controls and the formulas follow RenoDX (https://github.com/clshortfuse/renodx, MIT,
// Copyright (c) 2025 Carlos Lopez Jr.; licence text and the other authors in
// LICENSES/MIT-RenoDX.txt), which reaches them by replacing a game's shaders; here they run on
// the finished picture of any game. Every function marked "RenoDX" is ported from the named file
// and function of its src/shaders folder at commit b3ed3694, with RenoDX's parameter names and
// defaults.
//
// This header holds what the shader is sent (Params) and a copy of the shader's arithmetic for
// the unit tests. The shader is the one that draws: a change in one needs the same change in the
// other.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <map>
#include <mutex>

#include "common/common_types.h"
#include "video_core/hdr_tuning_frame.h"

namespace VideoCommon::HdrTuning {

/// The tone mapper choices, as Settings::HdrToneMapper and the shader number them.
enum class Mapper : u32 {
    Off = 0,
    Clip = 1,    ///< ours: cut at the peak
    RollOff = 2, ///< ours: extended Reinhard above half the peak
    RenoDrt = 3, ///< RenoDX reno_drt.hlsl with daniele.hlsl, the curve its template uses
    PsychoV = 4, ///< RenoDX psychov/test35.hlsl, the version its Ocarina of Time mod uses
    Aces = 5,    ///< RenoDX aces.hlsl with ApplyACES of tonemap.hlsl
    Last = Aces,
};

inline constexpr u32 ScalingLuminance = 0;
inline constexpr u32 ScalingPerChannel = 1;
inline constexpr u32 ScalingMaxChannel = 2;
inline constexpr u32 HueOklab = 0;
inline constexpr u32 HueIctcp = 1;
inline constexpr u32 HueDtucs = 2;
inline constexpr u32 SpaceBt709 = 0;
inline constexpr u32 SpaceBt2020 = 1;
inline constexpr u32 SpaceAp1 = 2;

/// The controls as the settings hold them: percent, nits and choices.
struct Controls {
    bool enabled{};                ///< "Picture tuning"
    u32 tone_mapper{};             ///< Mapper
    u32 scaling{};                 ///< 0 by brightness, 1 each colour channel, 2 largest channel
    u32 working_space{};           ///< 0 BT.709, 1 BT.2020, 2 AP1 (RenoDRT)
    u32 hue_processor{};           ///< 0 Oklab, 1 ICtCp, 2 darktable UCS
    u32 white_clip{};              ///< nits that land on the peak; 0 = automatic (AutoWhiteClip)
    u32 hue_correction{100};       ///< percent
    u32 gamma{};                   ///< 0 off, 1 = 2.2, 2 = 2.4 (SDR layers on an HDR frame)
    u32 sdr_to_hdr{1};             ///< 1 inverse Neutwo, 2 BT.2446 method A (SDR layers on an HDR frame)
    u32 sdr_boost{};               ///< percent; 0 = no stretch
    u32 exposure{100};             ///< percent, 10 to 200
    u32 highlights{100};           ///< percent, 50 to 200 (below 50 the formula turns back on itself)
    u32 shadows{100};              ///< percent, 0 to 200
    u32 contrast{100};             ///< percent, 50 to 200
    u32 saturation{100};           ///< percent
    u32 highlight_saturation{100}; ///< percent
    u32 blowout{};                 ///< percent
    u32 flare{};                   ///< RenoDX's flare slider, 0 to 100
};

/// Bits of Params::flags, as the shader reads them.
inline constexpr u32 FlagBrightness = 1U << 0; ///< exposure, contrast, flare, highlights, shadows
inline constexpr u32 FlagColour = 1U << 1;     ///< saturation, highlight saturation, blowout
inline constexpr u32 MapperShift = 2;          ///< five bits: the tone mapper
inline constexpr u32 ScalingShift = 7;         ///< two bits
inline constexpr u32 GammaShift = 9;           ///< two bits: the gamma correction
inline constexpr u32 SdrToHdrShift = 11;       ///< two bits: 0 none, 1 inverse Neutwo, 2 BT.2446-A
inline constexpr u32 HueProcessorShift = 13;   ///< two bits
inline constexpr u32 WorkingSpaceShift = 15;   ///< two bits
/// The bits that change the decoded colour. Gamma correction alone is part of the decode.
inline constexpr u32 StageMask = ~(3U << GammaShift);

/// What the shader gets behind its other push constants. flags == 0: the stage is skipped and the
/// shader does exactly what it did without it.
struct Params {
    u32 flags{};
    f32 exposure{1.0f};
    f32 contrast{1.0f};
    f32 flare{};
    f32 highlights{1.0f};
    f32 shadows{1.0f};
    f32 saturation{1.0f};
    f32 highlight_blowout{}; ///< RenoDX "blowout": above 0 fades the colour of bright parts
    f32 dechroma{};          ///< RenoDX "dechroma", the Blowout slider
    f32 hue_correction{};
    f32 white_clip{}; ///< nits; a 0 from the setting is filled in by ResolveWhiteClip
    f32 sdr_boost{};

    bool operator==(const Params&) const = default;
};
static_assert(sizeof(Params) == 48);

constexpr u32 MapperOf(u32 flags) {
    return (flags >> MapperShift) & 31U;
}
constexpr u32 ScalingOf(u32 flags) {
    return (flags >> ScalingShift) & 3U;
}
constexpr u32 GammaOf(u32 flags) {
    return (flags >> GammaShift) & 3U;
}
constexpr u32 SdrToHdrOf(u32 flags) {
    return (flags >> SdrToHdrShift) & 3U;
}
constexpr u32 HueProcessorOf(u32 flags) {
    return (flags >> HueProcessorShift) & 3U;
}
constexpr u32 WorkingSpaceOf(u32 flags) {
    return (flags >> WorkingSpaceShift) & 3U;
}
/// RenoDRT and PsychoV apply the sliders themselves, in their own order and colour model.
constexpr bool GradesItself(u32 mapper) {
    return mapper == static_cast<u32>(Mapper::RenoDrt) || mapper == static_cast<u32>(Mapper::PsychoV);
}

/// Whether the stage changes the decoded colour.
constexpr bool Tuning(u32 flags) {
    return (flags & StageMask) != 0;
}

/// RenoDX draw.hlsl, ToneMapPass: its flare slider (0 to 100, times 0.02) to the flare value.
inline f32 FlareOf(u32 slider) {
    return 0.10f * std::pow(static_cast<f32>((std::min)(slider, 100U)) * 0.02f, 10.0f);
}

/// The stage for one layer.
/// `game_layer`: the game's own picture; system layers (applets) only get the gamma correction.
/// `sdr_input`: the layer is sRGB. `hdr_output`: the frame is HDR10 or scRGB.
/// Off, every control at its default, or an SDR layer on an SDR frame: all zero.
inline Params MakeParams(const Controls& c, bool game_layer, bool sdr_input, bool hdr_output) {
    if (!c.enabled || (sdr_input && !hdr_output)) {
        return {};
    }
    u32 flags = 0;
    if (sdr_input) {
        flags |= (std::min)(c.gamma, 2U) << GammaShift;
        if (game_layer && c.sdr_boost != 0) {
            flags |= std::clamp(c.sdr_to_hdr, 1U, 2U) << SdrToHdrShift;
        }
    }
    if (game_layer) {
        if (c.exposure != 100 || c.contrast != 100 || c.flare != 0 || c.highlights != 100 ||
            c.shadows != 100) {
            flags |= FlagBrightness;
        }
        if (c.saturation != 100 || c.highlight_saturation != 100 || c.blowout != 0) {
            flags |= FlagColour;
        }
        if (hdr_output && c.tone_mapper != 0) {
            flags |= (std::min)(c.tone_mapper, static_cast<u32>(Mapper::Last)) << MapperShift;
            flags |= (std::min)(c.scaling, 2U) << ScalingShift;
            flags |= (std::min)(c.hue_processor, 2U) << HueProcessorShift;
            flags |= (std::min)(c.working_space, 2U) << WorkingSpaceShift;
        }
    }
    if (flags == 0) {
        return {};
    }
    // The settings' own ranges, kept here too: a value from outside them never reaches the
    // shader.
    const auto percent = [](u32 value, u32 low, u32 high) {
        return static_cast<f32>(std::clamp(value, low, high)) / 100.0f;
    };
    const f32 shadows = percent(c.shadows, 0, 200);
    return {
        .flags = flags,
        .exposure = percent(c.exposure, 10, 200),
        .contrast = percent(c.contrast, 50, 200),
        .flare = FlareOf(c.flare),
        .highlights = percent(c.highlights, 50, 200),
        // Raising ends at 1.75: towards 2 the formula lifts the darkest tones to a fixed floor
        // while pure black stays black, which shows as noise in dark areas.
        .shadows = shadows > 1.0f ? 1.0f + 0.75f * (shadows - 1.0f) : shadows,
        .saturation = percent(c.saturation, 0, 200),
        .highlight_blowout = 1.0f - percent(c.highlight_saturation, 0, 200),
        .dechroma = percent(c.blowout, 0, 100),
        .hue_correction = percent(c.hue_correction, 0, 100),
        .white_clip = static_cast<f32>((std::min)(c.white_clip, 10000U)),
        .sdr_boost = percent(c.sdr_boost, 0, 100),
    };
}

// ---------------------------------------------------------------------------------------------
// The shader's arithmetic, function for function (vulkan_hdr_convert.frag, "Picture tuning").
// Units are RenoDX's: linear BT.709, 1.0 = reference white, unless a function says nits.
// ---------------------------------------------------------------------------------------------

using Color = std::array<f32, 3>;
using Matrix = std::array<Color, 3>; ///< rows

/// A layer's stage with the two luminances the shader has beside it.
struct Stage {
    Params params{};
    f32 reference_white{203.0f}; ///< nits
    f32 peak{1000.0f};           ///< nits
};

inline constexpr f32 MidGrey = 0.18f;

constexpr Color Scale(const Color& c, f32 s) {
    return {c[0] * s, c[1] * s, c[2] * s};
}

constexpr Color Mul(const Matrix& m, const Color& v) {
    return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
            m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
            m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
}

constexpr f32 Dot(const Color& a, const Color& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

constexpr f32 MaxChannel(const Color& c) {
    return (std::max)({c[0], c[1], c[2]});
}

constexpr Color Abs(const Color& c) {
    return {c[0] < 0 ? -c[0] : c[0], c[1] < 0 ? -c[1] : c[1], c[2] < 0 ? -c[2] : c[2]};
}

constexpr f32 SignOf(f32 v) {
    return v > 0.0f ? 1.0f : (v < 0.0f ? -1.0f : 0.0f);
}

constexpr f32 DivideSafe(f32 a, f32 b, f32 fallback) {
    return b == 0.0f ? fallback : a / b;
}

// RenoDX color/rgb.hlsl.
inline constexpr Matrix Bt709ToBt2020Matrix{{{0.627403896f, 0.3292830384f, 0.04331306566f},
                                             {0.06909728939f, 0.9195403951f, 0.01136231562f},
                                             {0.01639143883f, 0.08801330783f, 0.8955952532f}}};
inline constexpr Matrix Bt2020ToBt709Matrix{{{1.660491002f, -0.5876411387f, -0.07284986325f},
                                             {-0.1245504746f, 1.132899897f, -0.008349422594f},
                                             {-0.01815076335f, -0.1005788981f, 1.118729661f}}};
inline constexpr Matrix Bt709ToAp1Matrix{{{0.6130974024f, 0.3395231462f, 0.0473794514f},
                                          {0.0701937225f, 0.9163538791f, 0.0134523985f},
                                          {0.0206155929f, 0.1095697729f, 0.8698146342f}}};
inline constexpr Matrix Ap1ToBt709Matrix{{{1.7050509927f, -0.6217921207f, -0.0832588720f},
                                          {-0.1302564175f, 1.1408047366f, -0.0105483191f},
                                          {-0.0240033568f, -0.1289689761f, 1.1529723329f}}};
inline constexpr Matrix Bt709ToXyzMatrix{{{0.4123907993f, 0.3575843394f, 0.1804807884f},
                                          {0.2126390059f, 0.7151686788f, 0.0721923154f},
                                          {0.0193308187f, 0.1191947798f, 0.9505321522f}}};
inline constexpr Matrix XyzToBt709Matrix{{{3.2409699419f, -1.5373831776f, -0.4986107603f},
                                          {-0.9692436363f, 1.8759675015f, 0.0415550574f},
                                          {0.0556300797f, -0.2039769589f, 1.0569715142f}}};
inline constexpr Color YBt709{0.2126390059f, 0.7151686788f, 0.0721923154f};
inline constexpr Color YBt2020{0.2627002120f, 0.6779980715f, 0.0593017165f};
inline constexpr Color YAp1{0.2722287168f, 0.6740817658f, 0.0536895174f};

constexpr f32 Luminance(const Color& c) {
    return Dot(c, YBt709);
}

constexpr Color Bt709ToBt2020(const Color& c) {
    return Mul(Bt709ToBt2020Matrix, c);
}

constexpr Color Bt2020ToBt709(const Color& c) {
    return Mul(Bt2020ToBt709Matrix, c);
}

/// RenoDX color/convert.hlsl: a working colour space from and to BT.709.
constexpr Color FromBt709(const Color& c, u32 space) {
    return space == SpaceBt2020 ? Mul(Bt709ToBt2020Matrix, c)
                                : (space == SpaceAp1 ? Mul(Bt709ToAp1Matrix, c) : c);
}

constexpr Color ToBt709(const Color& c, u32 space) {
    return space == SpaceBt2020 ? Mul(Bt2020ToBt709Matrix, c)
                                : (space == SpaceAp1 ? Mul(Ap1ToBt709Matrix, c) : c);
}

constexpr f32 LuminanceIn(const Color& c, u32 space) {
    return Dot(c, space == SpaceBt2020 ? YBt2020 : (space == SpaceAp1 ? YAp1 : YBt709));
}

constexpr Color ClampFloor(const Color& c) {
    return {(std::max)(c[0], 0.0f), (std::max)(c[1], 0.0f), (std::max)(c[2], 0.0f)};
}

/// RenoDX color/clamp.hlsl, bt709::clamp::AP1.
constexpr Color ClampAp1(const Color& bt709) {
    return Mul(Ap1ToBt709Matrix, ClampFloor(Mul(Bt709ToAp1Matrix, bt709)));
}

inline f32 SignedCbrt(f32 v) {
    return v < 0.0f ? -std::pow(-v, 1.0f / 3.0f) : std::pow(v, 1.0f / 3.0f);
}

/// RenoDX color/oklab.hlsl (Oklab by Bjorn Ottosson): lightness, green-red, blue-yellow.
inline Color ToOklab(const Color& c) {
    const f32 l = SignedCbrt(0.4122214708f * c[0] + 0.5363325363f * c[1] + 0.0514459929f * c[2]);
    const f32 m = SignedCbrt(0.2119034982f * c[0] + 0.6806995451f * c[1] + 0.1073969566f * c[2]);
    const f32 s = SignedCbrt(0.0883024619f * c[0] + 0.2817188376f * c[1] + 0.6299787005f * c[2]);
    return {0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
            1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
            0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s};
}

inline Color FromOklab(const Color& lab) {
    const f32 l_ = lab[0] + 0.3963377774f * lab[1] + 0.2158037573f * lab[2];
    const f32 m_ = lab[0] - 0.1055613458f * lab[1] - 0.0638541728f * lab[2];
    const f32 s_ = lab[0] - 0.0894841775f * lab[1] - 1.2914855480f * lab[2];
    const f32 l = l_ * l_ * l_;
    const f32 m = m_ * m_ * m_;
    const f32 s = s_ * s_ * s_;
    return {4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s,
            -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s,
            -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s};
}

inline constexpr f32 PqM1 = 0.1593017578125f;
inline constexpr f32 PqM2 = 78.84375f;
inline constexpr f32 PqC1 = 0.8359375f;
inline constexpr f32 PqC2 = 18.8515625f;
inline constexpr f32 PqC3 = 18.6875f;

/// RenoDX color/pq.hlsl with its scaling argument. Ours, the form: RenoDX's carries the root r
/// of a code, which is close to 1 for anything bright, so a float loses most of 1 - r, the part
/// the result depends on. This carries d = 1 - r: d = D (1 - y) / (1 + c3 y) and back
/// y = (D - d) / (D + c3 d), with D = 1 - c1 = c2 - c3. The substitution is exact; log(1 - d)
/// and exp(x) - 1 are short series, at most 3e-12 and 6e-14 of the value off.
inline constexpr f32 PqD0 = 0.1640625f;

/// log(1 - d) for d from -0.009 to PqD0, as -2 atanh(d / (2 - d)).
inline f32 Log1m(f32 d) {
    const f32 s = d / (2.0f - d);
    const f32 q = s * s;
    return -2.0f * s *
           (1.0f + q * (1.0f / 3.0f + q * (1.0f / 5.0f + q * (1.0f / 7.0f + q * (1.0f / 9.0f)))));
}

/// exp(x) - 1 for x from -0.18 to 0.
inline f32 Expm1(f32 x) {
    return x * (1.0f + x * (1.0f / 2.0f) * (1.0f + x * (1.0f / 3.0f) * (1.0f + x * (1.0f / 4.0f) *
           (1.0f + x * (1.0f / 5.0f) * (1.0f + x * (1.0f / 6.0f) * (1.0f + x * (1.0f / 7.0f) *
           (1.0f + x * (1.0f / 8.0f) * (1.0f + x * (1.0f / 9.0f)))))))));
}

/// v: not under 0.
inline f32 PqEncode(f32 v, f32 scaling) {
    const f32 y = std::pow(v * (scaling / 10000.0f), PqM1);
    const f32 d = PqD0 * (1.0f - y) / (1.0f + PqC3 * y);
    return std::exp(PqM2 * Log1m(d));
}

/// v: a code from 0 to 1. Under the code of black (log(c1) = -0.1792) the result is 0.
inline f32 PqDecode(f32 v, f32 scaling) {
    const f32 x = (std::max)(std::log((std::max)(v, 1e-30f)) / PqM2, -0.18f);
    const f32 d = -Expm1(x);
    return std::pow((std::max)(PqD0 - d, 0.0f) / (PqD0 + PqC3 * d), 1.0f / PqM1) * (10000.0f / scaling);
}

// RenoDX color/ictcp.hlsl (ICtCp by Dolby), scaling 100; the matrices are RenoDX's own products.
inline constexpr Matrix Bt709ToDolbyLms{{{0.3027377353f, 0.6117495665f, 0.09035532439f},
                                         {0.1620859767f, 0.7139109355f, 0.1237074041f},
                                         {0.0392856878f, 0.1400891479f, 0.8122365101f}}};
inline constexpr Matrix DolbyLmsToBt709{{{6.097747624f, -5.248918041f, 0.1211051942f},
                                         {-1.374399251f, 2.626965223f, -0.247207255f},
                                         {-0.05788435854f, -0.1992054805f, 1.267947624f}}};
inline constexpr Matrix PlmsToIctcp{{{0.5f, 0.5f, 0.0f},
                                     {1.613699924f, -3.323396061f, 1.709696137f},
                                     {4.378062463f, -4.245539832f, -0.1325226311f}}};
inline constexpr Matrix IctcpToPlms{{{1.0f, 0.008606474169f, 0.1110335308f},
                                     {1.0f, -0.008606474169f, -0.1110335308f},
                                     {1.0f, 0.5600463089f, -0.3206319458f}}};

inline Color ToIctcp(const Color& c) {
    const Color lms = ClampFloor(Mul(Bt709ToDolbyLms, c));
    return Mul(PlmsToIctcp, {PqEncode(lms[0], 100.0f), PqEncode(lms[1], 100.0f), PqEncode(lms[2], 100.0f)});
}

inline Color FromIctcp(const Color& ictcp) {
    // Ours: held inside PQ's own range. Above 1 its decode has a pole (at 1.992).
    Color plms = Mul(IctcpToPlms, ictcp);
    for (f32& value : plms) {
        value = std::clamp(value, 0.0f, 1.0f);
    }
    return Mul(DolbyLmsToBt709, {PqDecode(plms[0], 100.0f), PqDecode(plms[1], 100.0f), PqDecode(plms[2], 100.0f)});
}

// RenoDX color/dtucs.hlsl: darktable UCS (darktable Uniform Color Space), Copyright 2022
// Aurelien Pierre / darktable project,
// https://eng.aurelienpierre.com/2022/02/color-saturation-control-for-the-21th-century/, MIT;
// as (Y, u, v).
inline constexpr Matrix DtXyToUvd{{{-0.783941002840055f, 0.277512987809202f, 0.153836578598858f},
                                   {0.745273540913283f, -0.205375866083878f, -0.165478376301988f},
                                   {0.318707282433486f, 2.16743692732158f, 0.291320554395942f}}};
inline constexpr Matrix DtUvToXyd{{{0.167171472114775f, 0.141299802443708f, -0.00801531300850582f},
                                   {-0.150959086409163f, -0.155185060382272f, -0.00843312433578007f},
                                   {0.940254742367256f, 1.0f, -0.0256325967652889f}}};
inline constexpr f32 DtLWhite = 0.98805049351f;

inline Color ToDtucs(const Color& bt709) {
    const Color xyz = Mul(Bt709ToXyzMatrix, bt709);
    const f32 total = xyz[0] + xyz[1] + xyz[2];
    if (xyz[1] == 0.0f || total == 0.0f) {
        return {};
    }
    const Color uvd = Mul(DtXyToUvd, {xyz[0] / total, xyz[1] / total, 1.0f});
    // Ours: a colour far outside the visible range can put the homogeneous divisor at 0; it has
    // no place in this colour model and counts as having no colour.
    if (std::abs(uvd[2]) < 1e-6f) {
        return {xyz[1], 0.0f, 0.0f};
    }
    const f32 u = uvd[0] / uvd[2];
    const f32 v = uvd[1] / uvd[2];
    const f32 us = 1.39656225667f * u / (std::abs(u) + 1.49217352929f);
    const f32 vs = 1.4513954287f * v / (std::abs(v) + 1.52488637914f);
    return {xyz[1], -1.124983854323892f * us - 0.980483721769325f * vs,
            1.86323315098672f * us + 1.971853092390862f * vs};
}

inline Color FromDtucs(const Color& yuv) {
    const f32 us = -5.037522385190711f * yuv[1] - 2.504856328185843f * yuv[2];
    const f32 vs = 4.760029407436461f * yuv[1] + 2.874012963239247f * yuv[2];
    // Ours: the two divisors are held away from 0 (they reach it only outside the colour model).
    const f32 u = -1.49217352929f * us / (std::min)(std::abs(us) - 1.39656225667f, -1e-6f);
    const f32 v = -1.52488637914f * vs / (std::min)(std::abs(vs) - 1.4513954287f, -1e-6f);
    const Color xyd = Mul(DtUvToXyd, {u, v, 1.0f});
    const f32 x = DivideSafe(xyd[0], xyd[2], 0.0f);
    const f32 y = DivideSafe(xyd[1], xyd[2], 0.0f);
    if (y == 0.0f) {
        return {};
    }
    return Mul(XyzToBt709Matrix, {x * yuv[0] / y, yuv[0], (1.0f - x - y) * yuv[0] / y});
}

/// A colour as lightness and two colour axes in the chosen hue processor, and back.
inline Color ToPerceptual(const Color& c, u32 processor) {
    return processor == HueIctcp ? ToIctcp(c) : (processor == HueDtucs ? ToDtucs(c) : ToOklab(c));
}

inline Color FromPerceptual(const Color& p, u32 processor) {
    return processor == HueIctcp ? FromIctcp(p) : (processor == HueDtucs ? FromDtucs(p) : FromOklab(p));
}

/// RenoDX colorcorrect.hlsl and reno_drt.hlsl: the colour axes (elements 1 and 2) of `incorrect`
/// blended towards those of `correct`, with the length they had.
inline void BlendKeepLength(Color& incorrect, const Color& correct, f32 strength) {
    const f32 before = std::hypot(incorrect[1], incorrect[2]);
    const f32 a = std::lerp(incorrect[1], correct[1], strength);
    const f32 b = std::lerp(incorrect[2], correct[2], strength);
    const f32 keep = DivideSafe(before, std::hypot(a, b), 1.0f);
    incorrect[1] = a * keep;
    incorrect[2] = b * keep;
}

/// Whether a colour of the hue processor's model lies where the model can be turned back into
/// a colour, and that colour inside BT.2020, the widest range an output holds (to a thousandth of
/// its largest channel, the float error of the models' round trips).
inline bool PerceptualInRange(const Color& p, u32 processor, Color& bt709) {
    bt709 = {};
    if (processor == HueDtucs) {
        // The steps of FromDtucs. The homogeneous divisor is negative for every real colour.
        const f32 us = -5.037522385190711f * p[1] - 2.504856328185843f * p[2];
        const f32 vs = 4.760029407436461f * p[1] + 2.874012963239247f * p[2];
        if (std::abs(us) >= 0.98f * 1.39656225667f || std::abs(vs) >= 0.98f * 1.4513954287f) {
            return false;
        }
        const f32 u = -1.49217352929f * us / (std::abs(us) - 1.39656225667f);
        const f32 v = -1.52488637914f * vs / (std::abs(vs) - 1.4513954287f);
        const Color xyd = Mul(DtUvToXyd, {u, v, 1.0f});
        if (xyd[2] > -1e-3f || xyd[1] > 1e-3f * xyd[2]) {
            return false;
        }
    } else if (processor == HueIctcp) {
        for (const f32 value : Mul(IctcpToPlms, p)) {
            if (value < 0.0f || value > 1.0f) {
                return false;
            }
        }
    }
    bt709 = FromPerceptual(p, processor);
    const Color wide = Bt709ToBt2020(bt709);
    return (std::min)({wide[0], wide[1], wide[2]}) >= -1e-3f * MaxChannel(Abs(wide));
}

/// A colour of the hue processor's model back as a colour. Ours: when it lies outside the model's
/// own domain or outside BT.2020, its two colour axes are shortened towards the grey of the same
/// lightness until it is inside (24 halvings). Every hue or saturation change comes back through
/// here.
inline Color FromPerceptualSafe(const Color& p, u32 processor) {
    Color result{};
    if (PerceptualInRange(p, processor, result)) {
        return result;
    }
    f32 low = 0.0f;
    f32 high = 1.0f;
    for (int i = 0; i < 24; ++i) {
        const f32 middle = 0.5f * (low + high);
        if (PerceptualInRange({p[0], p[1] * middle, p[2] * middle}, processor, result)) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return FromPerceptual({p[0], p[1] * low, p[2] * low}, processor);
}

/// The two colour axes of a colour in the hue processor's model times k, as RenoDX does it, and
/// back through the guard above.
inline Color ScaleChroma(const Color& p, f32 k, u32 processor) {
    return FromPerceptualSafe({p[0], p[1] * k, p[2] * k}, processor);
}

/// RenoDX colorcorrect.hlsl, renodx::color::correct::Hue (HueOKLab, HueICtCp, HuedtUCS).
inline Color CorrectHue(const Color& incorrect, const Color& correct, f32 strength, u32 processor) {
    if (strength == 0.0f) {
        return incorrect;
    }
    if (processor == HueDtucs) {
        const Color a = ToDtucs(incorrect);
        const Color b = ToDtucs(correct);
        const f32 len_a = std::hypot(a[1], a[2]);
        const f32 len_b = std::hypot(b[1], b[2]);
        if (len_a == 0.0f || len_b == 0.0f) {
            return incorrect;
        }
        const f32 hat_a = std::pow((std::max)(a[0], 0.0f), 0.631651345306265f);
        const f32 l_a = 2.098883786377f * hat_a / (hat_a + 1.12426773749357f);
        const f32 hat_b = std::pow((std::max)(b[0], 0.0f), 0.631651345306265f);
        const f32 l_b = 2.098883786377f * hat_b / (hat_b + 1.12426773749357f);
        const f32 c_a = 15.932993652962535f * std::pow(l_a, 0.6523997524738018f) *
                        std::pow(len_a * len_a, 0.6007557017508491f) / DtLWhite;
        const f32 c_b = 15.932993652962535f * std::pow(l_b, 0.6523997524738018f) *
                        std::pow(len_b * len_b, 0.6007557017508491f) / DtLWhite;
        Color blended{0.0f, c_a * a[1] / len_a, c_a * a[2] / len_a};
        BlendKeepLength(blended, {0.0f, c_b * b[1] / len_b, c_b * b[2] / len_b}, strength);
        // Ours: with no lightness both vectors are 0 and there is no angle to take.
        if (blended[1] == 0.0f && blended[2] == 0.0f) {
            return incorrect;
        }
        const f32 h = std::atan2(blended[2], blended[1]);
        const f32 m =
            l_a > 0.0f ? std::pow(c_a * DtLWhite / (15.932993652962535f * std::pow(l_a, 0.6523997524738018f)),
                                  0.8322850678616855f)
                       : 0.0f;
        const f32 y = std::pow(-1.12426773749357f * l_a / (l_a - 2.098883786377f), 1.5831518565279648f);
        return ClampAp1(FromPerceptualSafe({y, m * std::cos(h), m * std::sin(h)}, HueDtucs));
    }
    Color a = ToPerceptual(incorrect, processor);
    BlendKeepLength(a, ToPerceptual(correct, processor), strength);
    return ClampAp1(FromPerceptualSafe(a, processor));
}

constexpr f32 Quintic(f32 t) {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

/// RenoDX colorgrade.hlsl, renodx::color::grade::Highlights, version 4.
inline f32 GradeHighlights(f32 x, f32 highlights, f32 mid_grey = MidGrey) {
    if (highlights == 1.0f || x <= mid_grey) {
        return x;
    }
    const f32 t = Quintic(std::clamp(std::log2(x / mid_grey) / std::log2(1.0f / mid_grey), 0.0f, 1.0f));
    const f32 power = highlights > 1.0f ? highlights : 2.0f - highlights;
    const f32 mixed = std::lerp(x, mid_grey * std::pow(x / mid_grey, power), t);
    if (highlights > 1.0f) {
        return mixed;
    }
    return mixed != 0.0f ? x * x / mixed : x;
}

/// RenoDX colorgrade.hlsl, renodx::color::grade::Shadows, version 4. Ours: lowering stops at
/// black, and the change is written as mid^3 * (ratio^(2 - power) - ratio) * t, which is RenoDX's
/// x * (x * mid / ratio^power - mid^2) without the division (in float the divisor rounds to 0 for
/// a value near 1e-33).
inline f32 GradeShadows(f32 x, f32 shadows, f32 mid_grey = MidGrey) {
    if (shadows == 1.0f || x <= 0.0f || x >= mid_grey) {
        return x;
    }
    const f32 ratio = x / mid_grey;
    f32 t = 1.0f;
    if (x > mid_grey / 16.0f) {
        t = std::clamp(std::log2(ratio) / std::log2(1.0f / 16.0f), 0.0f, 1.0f);
    }
    t = Quintic(t);
    const f32 exponent = 2.0f - (shadows > 1.0f ? shadows : 2.0f - shadows);
    const f32 powered = exponent == 0.0f ? 1.0f : std::pow(ratio, exponent);
    const f32 delta = mid_grey * mid_grey * mid_grey * (powered - ratio) * t;
    return shadows > 1.0f ? x + delta : (std::max)(x - delta, 0.0f);
}

/// RenoDX colorgrade.hlsl, renodx::color::grade::Contrast.
inline f32 GradeContrast(f32 x, f32 contrast, f32 mid_grey = MidGrey) {
    return x > 0.0f ? std::pow(x / mid_grey, contrast) * mid_grey : 0.0f;
}

/// An SDR value as an HDR frame shows it, in units of reference white: the sRGB curve, or, as
/// RenoDX's correct::Gamma gives it, the plain power a 2.2 or 2.4 screen has (gamma 1 or 2).
inline f32 DecodeSdr(f32 value, u32 gamma) {
    const f32 v = std::clamp(value, 0.0f, 1.0f);
    if (gamma != 0) {
        return std::pow(v, gamma == 1 ? 2.2f : 2.4f);
    }
    return v < 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

/// RenoDX reno_drt.hlsl (the contrast and flare step of renodrt::BT709): contrast around
/// mid-grey; flare raises the exponent below mid-grey and leaves it alone above. Ours: the raise
/// stops at 64 times.
inline f32 Contrast(const Params& p, f32 y) {
    if (p.contrast == 1.0f && p.flare == 0.0f) {
        return y;
    }
    const f32 n = y / MidGrey;
    // (n + flare) / n is 64 or more exactly when n <= flare / 63; asked that way a very small n
    // is never divided by.
    const f32 raise = p.flare > 0.0f && n <= p.flare / 63.0f ? 64.0f : (n + p.flare) / n;
    const f32 computed_flare = std::lerp((std::min)(raise, 64.0f), 1.0f, std::clamp(n, 0.0f, 1.0f));
    return MidGrey * std::pow(n, p.contrast * computed_flare);
}

/// Exposure, then contrast, highlights and shadows on the brightness; the colour is scaled with
/// it, so hue and saturation stay.
inline Color Brightness(const Params& p, Color c) {
    c = Scale(c, p.exposure);
    const f32 y = Luminance(c);
    if (y > 0.0f) {
        c = Scale(c, GradeShadows(GradeHighlights(Contrast(p, y), p.highlights), p.shadows) / y);
    }
    return c;
}

/// RenoDX reno_drt.hlsl and colorgrade.hlsl: the blowout factor ("dechroma") and the highlight
/// saturation factor ("blowout") for a brightness, then saturation.
inline f32 ChromaScale(const Params& p, f32 y) {
    f32 k = p.saturation;
    if (p.dechroma != 0.0f) {
        const f32 e = 1.0f - p.dechroma;
        k *= 1.0f - (e > 0.0f ? std::clamp(std::pow((std::max)(y, 0.0f) / 100.0f, e), 0.0f, 1.0f) : 1.0f);
    }
    if (p.highlight_blowout != 0.0f) {
        const f32 change =
            std::pow(1.0f - std::clamp(y / 100.0f, 0.0f, 1.0f), 100.0f * std::abs(p.highlight_blowout));
        k *= p.highlight_blowout < 0.0f ? 2.0f - change : change;
    }
    return k;
}

/// Saturation, highlight saturation and blowout: the two colour axes of Oklab scaled, back
/// through the guard (inside BT.2020).
inline Color Colour(const Params& p, const Color& c) {
    return ScaleChroma(ToOklab(c), ChromaScale(p, Luminance(c)), HueOklab);
}

// ---- The curves. x in units of reference white. ----

/// RenoDX tonemap/neutwo.hlsl, inverse::Neutwo(x, peak, clip) for peak 1: takes 0..1 to 0..clip.
/// Ours: the same value written as clip * x / sqrt(clip^2 * (1 - x^2) + x^2); RenoDX's
/// clip^2 - x^2 * (clip^2 - 1) rounds clip^2 - 1 to clip^2 in float for a large clip and then
/// divides by the root of 0 at x = 1.
inline f32 InverseNeutwoUnit(f32 x, f32 clip) {
    const f32 cc = clip * clip;
    const f32 xx = x * x;
    return clip * x / std::sqrt((std::max)(cc * (1.0f - xx) + xx, 1e-30f));
}

/// RenoDX tonemap/daniele.hlsl, ToneMap, as RenoDRT sets it up. Ours: 0 at and below 0.
inline f32 Daniele(f32 x, f32 n, f32 g, f32 c, f32 c_d, f32 t_1) {
    if (x <= 0.0f) {
        return 0.0f;
    }
    const f32 n_r = 100.0f;
    const f32 m_0 = n / n_r;
    const f32 m_1 = 0.5f * (m_0 + std::sqrt(m_0 * (m_0 + 4.0f * t_1)));
    const f32 r_hit = 128.0f + (256.0f - 128.0f) * (std::log(m_0) / std::log(10000.0f / 100.0f));
    const f32 u = std::pow((r_hit / m_1) / ((r_hit / m_1) + 1.0f), g);
    const f32 m = m_1 / u;
    const f32 c_t = c_d / n_r;
    const f32 g_ip = 0.5f * (c_t + std::sqrt(c_t * (c_t + 4.0f * t_1)));
    const f32 g_ipp2 = -m_1 * std::pow(g_ip / m, 1.0f / g) / (std::pow(g_ip / m, 1.0f / g) - 1.0f);
    const f32 w_2 = c / g_ipp2;
    const f32 s_2 = w_2 * m_1;
    const f32 u_2 = std::pow((r_hit / m_1) / ((r_hit / m_1) + w_2), g);
    const f32 m_2 = m_1 / u_2;
    const f32 ts = std::pow(x / (x + s_2), g) * m_2;
    // Ours: with no toe the value is ts itself (ts * ts / (ts + 0) is 0 / 0 for a ts that rounds
    // to 0).
    return t_1 == 0.0f ? (std::max)(0.0f, ts) : (std::max)(0.0f, ts * ts / (ts + t_1));
}

// ---- PsychoV 35 ----
// RenoDX tonemap/psychov/test35.hlsl (Copyright (C) 2026 Carlos Lopez, MIT): psychotm_test35 with
// the options RenoDX's own Ocarina of Time mod calls it with (src/games/zelda-oot-oz,
// scene_tonemap.slangi): no human-gamut conditioning, no gamut fill, fit mode 2, fit power 0,
// compression 1, target BT.2020. RenoDX marks this version experimental.
inline constexpr Matrix P35Bt709ToLms{{{0.2896057766f, 0.6972466442f, 0.07637127862f},
                                       {0.09018375762f, 0.7073490257f, 0.1122031464f},
                                       {0.01552874012f, 0.05360930731f, 0.5097978305f}}};
inline constexpr Matrix P35LmsToBt709{{{4.96761965f, -4.922379529f, 0.3391991812f},
                                       {-0.6196828788f, 2.051750652f, -0.3587439844f},
                                       {-0.08615200402f, -0.065819383f, 1.988954483f}}};
inline constexpr Matrix P35LmsToBt2020{{{2.908921354f, -2.415564245f, 0.1808342948f},
                                        {-0.227553273f, 1.545796661f, -0.2838427127f},
                                        {-0.05027123211f, 0.04094895167f, 1.755283912f}}};
inline constexpr Color P35YfWeights{0.68990272f, 0.34832189f, 0.0f};
inline constexpr Color P35D65WhiteLms{1.063223699f, 0.9097359297f, 0.5789358779f};

/// test35.hlsl, psycho35_Mean.
constexpr f32 P35Mean(const Color& v) {
    return v[0] + ((v[1] - v[0]) + (v[2] - v[0])) / 3.0f;
}

/// test35.hlsl, psycho35_TargetResidual.
constexpr Color P35TargetResidual(const Color& normalized_lms, bool wide) {
    const Color physical{normalized_lms[0] * P35D65WhiteLms[0], normalized_lms[1] * P35D65WhiteLms[1],
                         normalized_lms[2] * P35D65WhiteLms[2]};
    return Mul(wide ? P35LmsToBt2020 : P35LmsToBt709, physical);
}

/// test35.hlsl, psycho35_ResponseLogs for compression 1. There its three forms of the deficit
/// are one number, the logarithm of the logistic tail, which is used directly (ours: in float
/// RenoDX's middle forms round 1 + exp(-18) to 1 and take the logarithm of 0).
inline void P35ResponseLogs(f32 log_q, f32 k, f32 n, f32& log_u, f32& log_deficit) {
    const f32 latent = std::log(k) - std::log(1.0f - k) + n * log_q;
    const f32 correction = std::log(1.0f + std::exp(-std::abs(latent)));
    log_u = (std::min)(latent, 0.0f) - correction;
    log_deficit = -(std::max)(latent, 0.0f) - correction;
}

/// test35.hlsl, psychotm_test35 with psycho35_ReferenceAt. Exposure moves the output grey, as
/// the Ocarina mod does it; saturation is its purity scale.
inline Color PsychoV35(const Params& p, const Color& bt709, f32 peak) {
    const f32 compression = 1.0f;
    // Ours: a negative cone signal counts as 0. test35.hlsl takes the logarithm of every cone
    // signal and says itself that a negative one fails there. A colour whose three cone signals
    // are positive, the wide ones of BT.2020 included, is not touched.
    Color input_lms = ClampFloor(Mul(P35Bt709ToLms, bt709));
    const Color anchor_in = Mul(P35Bt709ToLms, {MidGrey, MidGrey, MidGrey});
    const Color anchor_out = Scale(anchor_in, p.exposure);
    if (p.highlights != 1.0f || p.shadows != 1.0f) {
        const f32 input_yf = Dot(P35YfWeights, input_lms);
        const f32 anchor_yf = Dot(P35YfWeights, anchor_in);
        f32 graded_y = input_yf;
        if (p.highlights != 1.0f && graded_y > 0.0f) {
            const f32 ratio = graded_y / anchor_yf;
            const f32 blend = Quintic(
                graded_y > anchor_yf ? std::clamp(std::log2(ratio) / std::log2(1.0f / anchor_yf), 0.0f, 1.0f)
                                     : 0.0f);
            const f32 shaped = std::pow(ratio, std::abs(p.highlights - 1.0f));
            graded_y = p.highlights > 1.0f ? graded_y * std::lerp(1.0f, shaped, blend)
                                           : graded_y / std::lerp(1.0f, shaped, blend);
        }
        if (p.shadows != 1.0f && graded_y > 0.0f) {
            const f32 ratio = graded_y / anchor_yf;
            const f32 blend = Quintic(graded_y > anchor_yf * std::exp2(-4.0f)
                                          ? std::clamp(std::log2(ratio) / -4.0f, 0.0f, 1.0f)
                                          : 1.0f);
            const f32 y2 = anchor_yf * anchor_yf;
            const f32 target_y = p.shadows > 1.0f
                                     ? graded_y * (1.0f - y2) + y2 * anchor_yf * std::pow(ratio, 2.0f - p.shadows)
                                     : graded_y * (1.0f + y2) - y2 * anchor_yf * std::pow(ratio, p.shadows);
            // Ours: lowering stops at black.
            graded_y = (std::max)(std::lerp(graded_y, target_y, blend), 0.0f);
        }
        if (input_yf != 0.0f) {
            input_lms = Scale(input_lms, graded_y / input_yf);
        }
    }
    Color source_ratio{input_lms[0] / anchor_in[0], input_lms[1] / anchor_in[1], input_lms[2] / anchor_in[2]};
    if (p.saturation != p.contrast) {
        const f32 neutral_ratio = Dot(P35YfWeights, input_lms) / Dot(P35YfWeights, anchor_in);
        const Color purity_direction{source_ratio[0] - neutral_ratio, source_ratio[1] - neutral_ratio,
                                     source_ratio[2] - neutral_ratio};
        f32 purity_amount = p.saturation / p.contrast;
        const bool raise = source_ratio[0] >= 0.0f && source_ratio[1] >= 0.0f && source_ratio[2] >= 0.0f &&
                           neutral_ratio > 0.0f && purity_amount > 1.0f;
        if (raise) {
            for (const f32 direction : purity_direction) {
                if (direction < 0.0f) {
                    purity_amount = (std::min)(purity_amount, neutral_ratio / -direction);
                }
            }
        }
        for (std::size_t i = 0; i < 3; ++i) {
            source_ratio[i] = neutral_ratio + purity_amount * purity_direction[i];
            if (raise) {
                source_ratio[i] = (std::max)(source_ratio[i], 0.0f);
            }
        }
    }
    // Ours: nothing under 0 goes on to the logarithms.
    source_ratio = ClampFloor(source_ratio);
    Color anchor_power{};
    Color input_exponent{};
    for (std::size_t i = 0; i < 3; ++i) {
        anchor_power[i] = std::pow(anchor_out[i] / (P35D65WhiteLms[i] * peak), compression);
        input_exponent[i] = p.contrast * compression / (1.0f - anchor_power[i]);
    }
    // Black is black. Ours: so is a signal too small to divide by (under 1e-30 of the grey the
    // model is anchored on, far below a visible signal).
    const f32 drive = MaxChannel(Abs(source_ratio));
    if (drive < 1e-30f) {
        return {};
    }
    const Color ratio = Scale(source_ratio, 1.0f / drive);
    const f32 stops_log = std::log2(drive) * std::log(2.0f);
    Color response{};
    Color deficit{1.0f, 1.0f, 1.0f};
    for (std::size_t i = 0; i < 3; ++i) {
        if (ratio[i] > 0.0f) {
            f32 log_u{};
            f32 log_deficit{};
            P35ResponseLogs(std::log(ratio[i]) + stops_log, anchor_power[i], input_exponent[i], log_u, log_deficit);
            response[i] = std::exp(log_u);
            deficit[i] = std::exp(log_deficit);
        }
    }
    const f32 response_mean = P35Mean(response);
    const f32 deficit_mean = P35Mean(deficit);
    Color residual{};
    for (std::size_t i = 0; i < 3; ++i) {
        residual[i] = response_mean > 0.5f ? deficit_mean - deficit[i] : response[i] - response_mean;
    }
    const f32 residual_scale = MaxChannel(Abs(residual));
    const f32 mean = peak * response_mean;
    // No colour part: the grey. Ours: so is a colour part under 1e-30 of the peak, which a float
    // cannot divide by.
    if (residual_scale < 1e-30f) {
        return {mean, mean, mean};
    }
    const Color scaled = Scale(residual, 1.0f / residual_scale);
    const f32 scaled_radius = std::sqrt(Dot(scaled, scaled));
    const f32 radius = residual_scale * scaled_radius;
    Color direction = scaled_radius > 0.0f ? Scale(scaled, 1.0f / scaled_radius) : Color{};
    const f32 ratio_mean = P35Mean(ratio);
    const Color source{ratio[0] - ratio_mean, ratio[1] - ratio_mean, ratio[2] - ratio_mean};
    const f32 source_radius = std::sqrt(Dot(source, source));
    if (source_radius > 0.0f && radius > 0.0f) {
        const Color midpoint{source[0] / source_radius + direction[0], source[1] / source_radius + direction[1],
                             source[2] / source_radius + direction[2]};
        const f32 midpoint_length = std::sqrt(Dot(midpoint, midpoint));
        if (midpoint_length > 0.0f) {
            direction = Scale(midpoint, 1.0f / midpoint_length);
        }
    }
    const f32 headroom = peak * deficit_mean;
    const Color actual_residual = Scale(direction, peak * radius);
    if (actual_residual[0] == 0.0f && actual_residual[1] == 0.0f && actual_residual[2] == 0.0f) {
        return {mean, mean, mean};
    }
    // The exact fit into the target's range (BT.2020): the smallest face support. Written as a
    // division only where the colour part is larger than its room: elsewhere RenoDX's quotient
    // is 1 or more and changes nothing, and a float cannot hold the quotient by a very small part.
    const Color displacement = P35TargetResidual(actual_residual, true);
    f32 fit = 1.0f;
    for (const f32 channel : displacement) {
        if (channel > headroom) {
            fit = (std::min)(fit, headroom / channel);
        } else if (-channel > mean) {
            fit = (std::min)(fit, mean / -channel);
        }
    }
    const Color fitted = P35TargetResidual(Scale(actual_residual, fit), false);
    return {mean + fitted[0], mean + fitted[1], mean + fitted[2]};
}

// ---- ACES ----
// RenoDX tonemap/aces.hlsl and ApplyACES in tonemap.hlsl: the Academy Color Encoding System's
// reference gamut compression, reference rendering transform and output transform with the
// segmented spline per AP1 channel, for a free peak.
inline constexpr Matrix Ap0ToAp1Matrix{{{1.451439316f, -0.2365107469f, -0.2149285693f},
                                        {-0.07655377328f, 1.1762297f, -0.09967592644f},
                                        {0.008316148397f, -0.006032449794f, 0.9977163014f}}};
inline constexpr Matrix Ap1ToAp0Matrix{{{0.6954522413f, 0.1406786965f, 0.1638690622f},
                                        {0.04479456338f, 0.8596711184f, 0.0955343182f},
                                        {-0.005525882568f, 0.004025210277f, 1.001500672f}}};

using Point = std::array<f32, 2>;

struct AcesOdtConfig {
    Point y_min{};
    Point y_mid{};
    Point y_max{};
    std::array<f32, 6> coefs_low{};
    std::array<f32, 6> coefs_high{};
};

/// aces.hlsl, Interpolate1D on a table of two points.
constexpr f32 AcesInterpolate(const Point& first, const Point& second, f32 p) {
    if (p < first[0]) {
        return first[1];
    }
    if (p >= second[0]) {
        return second[1];
    }
    const f32 s = (p - first[0]) / (second[0] - first[0]);
    return first[1] * (1.0f - s) + second[1] * s;
}

/// aces.hlsl, CreateODTConfig: the spline for a darkest and a brightest output in nits.
inline AcesOdtConfig AcesCreateOdtConfig(f32 min_y, f32 max_y) {
    const Color mid_pt{0.18f, 4.8f, 1.55f};
    const f32 min_lum_log10 = std::log10(min_y);
    const f32 max_lum_log10 = std::log10(max_y);
    const f32 aces_min =
        0.18f * std::exp2(AcesInterpolate({-4.0f, -15.0f}, {std::log10(0.02f), -6.5f}, min_lum_log10));
    const f32 aces_max =
        0.18f * std::exp2(AcesInterpolate({std::log10(48.0f), 6.5f}, {4.0f, 18.0f}, max_lum_log10));
    const Point log_min{std::log10(aces_min), min_lum_log10};
    const Point log_mid{std::log10(mid_pt[0]), std::log10(mid_pt[1])};
    const Point log_max{std::log10(aces_max), max_lum_log10};
    AcesOdtConfig config;
    const f32 knot_inc_low = (log_mid[0] - log_min[0]) / 3.0f;
    config.coefs_low[0] = log_min[1];
    config.coefs_low[1] = log_min[1];
    const f32 min_coef = log_mid[1] - mid_pt[2] * log_mid[0];
    config.coefs_low[3] = mid_pt[2] * (log_mid[0] - 0.5f * knot_inc_low) + min_coef;
    config.coefs_low[4] = mid_pt[2] * (log_mid[0] + 0.5f * knot_inc_low) + min_coef;
    config.coefs_low[5] = config.coefs_low[4];
    const f32 pct_low = AcesInterpolate({-15.0f, 0.18f}, {-6.5f, 0.35f}, std::log2(aces_min / 0.18f));
    config.coefs_low[2] = log_min[1] + pct_low * (log_mid[1] - log_min[1]);
    const f32 knot_inc_high = (log_max[0] - log_mid[0]) / 3.0f;
    config.coefs_high[0] = mid_pt[2] * (log_mid[0] - 0.5f * knot_inc_high) + min_coef;
    config.coefs_high[1] = mid_pt[2] * (log_mid[0] + 0.5f * knot_inc_high) + min_coef;
    config.coefs_high[3] = log_max[1];
    config.coefs_high[4] = log_max[1];
    config.coefs_high[5] = log_max[1];
    const f32 pct_high = AcesInterpolate({6.5f, 0.89f}, {18.0f, 0.90f}, std::log2(aces_max / 0.18f));
    config.coefs_high[2] = log_mid[1] + pct_high * (log_max[1] - log_mid[1]);
    config.y_min = log_min;
    config.y_mid = log_mid;
    config.y_max = log_max;
    return config;
}

/// aces.hlsl, SSTS (the segmented spline) with its matrix M: a value in, nits out.
constexpr f32 AcesSpline(f32 t, f32 c0, f32 c1, f32 c2) {
    return t * t * (0.5f * c0 - c1 + 0.5f * c2) + t * (c1 - c0) + 0.5f * (c0 + c1);
}

inline f32 AcesSsts(f32 x, const AcesOdtConfig& config) {
    const f32 log_x = std::log10((std::max)(x, 1.175494351e-38f));
    f32 log_y{};
    if (log_x > config.y_max[0]) {
        log_y = config.y_max[1];
    } else if (log_x >= config.y_mid[0]) {
        const f32 knot_coord = 3.0f * (log_x - config.y_mid[0]) / (config.y_max[0] - config.y_mid[0]);
        const std::size_t j = (std::min)(static_cast<std::size_t>(knot_coord), std::size_t{3});
        log_y = AcesSpline(knot_coord - static_cast<f32>(j), config.coefs_high[j], config.coefs_high[j + 1],
                           config.coefs_high[j + 2]);
    } else if (log_x > config.y_min[0]) {
        const f32 knot_coord = 3.0f * (log_x - config.y_min[0]) / (config.y_mid[0] - config.y_min[0]);
        const std::size_t j = (std::min)(static_cast<std::size_t>(knot_coord), std::size_t{3});
        log_y = AcesSpline(knot_coord - static_cast<f32>(j), config.coefs_low[j], config.coefs_low[j + 1],
                           config.coefs_low[j + 2]);
    } else {
        log_y = config.y_min[1];
    }
    return std::pow(10.0f, log_y);
}

/// aces.hlsl, GamutCompressChannel (power 1.2).
inline f32 AcesGamutCompressChannel(f32 dist, f32 lim, f32 thr) {
    const f32 pwr = 1.2f;
    if (dist < thr) {
        return dist;
    }
    const f32 scl =
        (lim - thr) / std::pow(std::pow((1.0f - thr) / (lim - thr), -pwr) - 1.0f, 1.0f / pwr);
    const f32 nd = (dist - thr) / scl;
    return thr + scl * nd / std::pow(1.0f + std::pow(nd, pwr), 1.0f / pwr);
}

/// aces.hlsl, GamutCompress (the reference gamut compression), in AP1.
inline Color AcesGamutCompress(const Color& lin_ap1) {
    const f32 ach = MaxChannel(lin_ap1);
    if (ach == 0.0f) {
        // As RenoDX: the distances count as 0 and the colour comes out as ach, which is 0.
        return {};
    }
    const f32 abs_ach = std::abs(ach);
    return {ach - AcesGamutCompressChannel((ach - lin_ap1[0]) / abs_ach, 1.147f, 0.815f) * abs_ach,
            ach - AcesGamutCompressChannel((ach - lin_ap1[1]) / abs_ach, 1.264f, 0.803f) * abs_ach,
            ach - AcesGamutCompressChannel((ach - lin_ap1[2]) / abs_ach, 1.312f, 0.880f) * abs_ach};
}

/// aces.hlsl, RRT: AP0 in, AP1 out.
inline Color AcesRrt(Color aces) {
    // Glow module.
    const f32 min_rgb = (std::min)({aces[0], aces[1], aces[2]});
    const f32 max_rgb = MaxChannel(aces);
    const f32 saturation = ((std::max)(max_rgb, 1e-10f) - (std::max)(min_rgb, 1e-10f)) / (std::max)(max_rgb, 1e-2f);
    // Ours: worked on the colour over its largest channel, so that the squares of a very bright
    // colour stay floats.
    const f32 largest = MaxChannel(Abs(aces));
    // Each channel divided itself: the reciprocal of a very small largest channel is no float.
    const Color unit = largest > 0.0f ? Color{aces[0] / largest, aces[1] / largest, aces[2] / largest} : Color{};
    const f32 chroma =
        largest * std::sqrt((std::max)(unit[2] * (unit[2] - unit[1]) + unit[1] * (unit[1] - unit[0]) +
                                           unit[0] * (unit[0] - unit[2]),
                                       0.0f));
    const f32 yc_in = (aces[2] + aces[1] + aces[0] + 1.75f * chroma) / 3.0f;
    const f32 sigmoid_x = (saturation - 0.4f) / 0.2f;
    const f32 sigmoid_t = (std::max)(1.0f - std::abs(0.5f * sigmoid_x), 0.0f);
    f32 glow_gain = 0.05f * 0.5f * (1.0f + SignOf(sigmoid_x) * (1.0f - sigmoid_t * sigmoid_t));
    const f32 glow_mid = 0.08f;
    if (yc_in >= 2.0f * glow_mid) {
        glow_gain = 0.0f;
    } else if (yc_in > 2.0f / 3.0f * glow_mid) {
        glow_gain *= glow_mid / yc_in - 0.5f;
    }
    aces = Scale(aces, 1.0f + glow_gain);

    // Red modifier.
    f32 hue = 0.0f;
    if (!(aces[0] == aces[1] && aces[1] == aces[2])) {
        hue = std::atan2(std::sqrt(3.0f) * (aces[1] - aces[2]), 2.0f * aces[0] - aces[1] - aces[2]) *
              (180.0f / 3.14159265359f);
    }
    if (hue < 0.0f) {
        hue += 360.0f;
    }
    f32 centered_hue = std::clamp(hue, 0.0f, 360.0f);
    if (centered_hue > 180.0f) {
        centered_hue -= 360.0f;
    }
    const f32 edge = std::clamp(1.0f - std::abs(2.0f * centered_hue / 135.0f), 0.0f, 1.0f);
    f32 hue_weight = edge * edge * (3.0f - 2.0f * edge); // smoothstep(0, 1, edge)
    hue_weight *= hue_weight;
    aces[0] += hue_weight * saturation * (0.03f - aces[0]) * (1.0f - 0.82f);

    // To the rendering space, then the global desaturation.
    for (f32& channel : aces) {
        channel = std::clamp(channel, 0.0f, 65535.0f);
    }
    Color rgb_pre = Mul(Ap0ToAp1Matrix, aces);
    for (f32& channel : rgb_pre) {
        channel = std::clamp(channel, 0.0f, 65504.0f);
    }
    const f32 y = Dot(rgb_pre, YAp1);
    return {std::lerp(y, rgb_pre[0], 0.96f), std::lerp(y, rgb_pre[1], 0.96f), std::lerp(y, rgb_pre[2], 0.96f)};
}

/// tonemap.hlsl, ApplyACES (gamma correction left out: ours is in the decode) with aces.hlsl,
/// RGCAndRRTAndODT. `c` in units of reference white.
inline Color Aces(const Color& c, f32 peak, f32 reference_white) {
    const f32 mid_gray_scale = 0.18f / 0.10f;
    const f32 aces_min = 0.0001f / (std::max)(reference_white, 1.0f) / mid_gray_scale;
    const f32 aces_max = peak / mid_gray_scale;
    const Color rgb_pre = AcesRrt(Mul(Ap1ToAp0Matrix, AcesGamutCompress(Mul(Bt709ToAp1Matrix, c))));
    const AcesOdtConfig config = AcesCreateOdtConfig(aces_min * 48.0f, aces_max * 48.0f);
    Color tonescaled{};
    for (std::size_t i = 0; i < 3; ++i) {
        tonescaled[i] = std::clamp(AcesSsts(rgb_pre[i], config), 0.0f, 65535.0f);
    }
    return Scale(Mul(Ap1ToBt709Matrix, tonescaled), mid_gray_scale / 48.0f);
}

/// Our own roll-off: nothing up to half the peak, then extended Reinhard that reaches the peak
/// at the white clip and joins with slope 1.
constexpr f32 RollOff(f32 x, f32 peak, f32 clip) {
    const f32 k = 0.5f * peak;
    if (x <= k) {
        return x;
    }
    if (x >= clip) {
        return peak;
    }
    const f32 t = (x - k) / (peak - k);
    const f32 w = (clip - k) / (peak - k);
    return k + (peak - k) * t * (1.0f + t / (w * w)) / (1.0f + t);
}

/// One of our two plain curves on a value.
constexpr f32 PlainCurve(u32 mapper, f32 x, f32 peak, f32 clip) {
    return mapper == static_cast<u32>(Mapper::Clip) ? (std::min)(x, peak) : RollOff(x, peak, clip);
}

/// A plain curve on a colour: by the brightness, per channel, or by the largest channel.
inline Color ApplyPlainCurve(u32 mapper, u32 scaling, const Color& c, f32 peak, f32 clip) {
    if (scaling == ScalingPerChannel) {
        // The curve on each channel that is above 0. Ours: a channel under 0 (a colour outside
        // BT.709) is scaled by the ratio of the most compressed channel; at 0 this meets the
        // curve without a step.
        Color mapped{};
        f32 ratio = 1.0f;
        for (std::size_t i = 0; i < 3; ++i) {
            const f32 positive = (std::max)(c[i], 0.0f);
            mapped[i] = PlainCurve(mapper, positive, peak, clip);
            if (positive > 0.0f) {
                ratio = (std::min)(ratio, mapped[i] / positive);
            }
        }
        for (std::size_t i = 0; i < 3; ++i) {
            mapped[i] += (std::min)(c[i], 0.0f) * ratio;
        }
        return mapped;
    }
    const f32 key = scaling == ScalingMaxChannel ? MaxChannel(Abs(c)) : Luminance(c);
    if (key <= 0.0f) {
        return c;
    }
    return Scale(c, PlainCurve(mapper, key, peak, clip) / key);
}

/// RenoDX tonemap/reno_drt.hlsl, renodrt::BT709(float3, Config) with the Daniele curve (the
/// tone map method RenoDX's template uses), and the sliders as RenoDX's tonemap.hlsl hands them
/// over: mid-grey 0.18 in and out, no clamp colour space, no clamp peak.
inline Color RenoDrt(const Params& p, const Color& bt709, f32 peak) {
    const u32 space = WorkingSpaceOf(p.flags);
    const u32 scaling = ScalingOf(p.flags);
    Color input_color = FromBt709(bt709, space);
    if (space == SpaceAp1) {
        input_color = ClampFloor(input_color);
    }
    f32 y_original = LuminanceIn(input_color, space);
    // Ours: a brightness under 0 counts as 0 (see the shader).
    f32 y = (std::max)(y_original, 0.0f) * p.exposure;
    y = GradeHighlights(y, p.highlights);
    y = GradeShadows(y, p.shadows);
    const f32 n = peak * 100.0f;
    const auto curve = [&](f32 v) {
        return std::clamp(Daniele(v, n, p.contrast, MidGrey, 18.0f, p.flare), 0.0f, peak);
    };
    Color color_output{};
    if (scaling == ScalingPerChannel) {
        const Color per_channel_color = Scale(input_color, y_original > 0.0f ? y / y_original : 0.0f);
        color_output = {curve(per_channel_color[0]), curve(per_channel_color[1]), curve(per_channel_color[2])};
    } else {
        if (scaling == ScalingMaxChannel) {
            input_color = Scale(input_color, y_original > 0.0f ? y / y_original : 1.0f);
            y_original = MaxChannel(Abs(input_color));
            y = y_original;
        }
        color_output = Scale(input_color, y_original > 0.0f ? curve(y) / y_original : 0.0f);
    }
    color_output = ToBt709(color_output, space);
    if (p.dechroma != 0.0f || p.saturation != 1.0f || p.hue_correction != 0.0f ||
        p.highlight_blowout != 0.0f) {
        const u32 processor = HueProcessorOf(p.flags);
        Color perceptual = ToPerceptual(color_output, processor);
        if (p.hue_correction != 0.0f) {
            BlendKeepLength(perceptual, ToPerceptual(bt709, processor), p.hue_correction);
        }
        color_output = ScaleChroma(perceptual, ChromaScale(p, y_original), processor);
    }
    return color_output;
}

/// No channel above the peak: the brightness first, then the colour towards grey of that
/// brightness. Ours; RenoDX's own "clamp peak" cuts each channel, which shifts the hue.
inline Color Limit(Color c, f32 peak) {
    f32 y = Luminance(c);
    if (y > peak) {
        c = Scale(c, peak / y);
        y = peak;
    }
    const f32 m = MaxChannel(c);
    if (m > peak && m > y) {
        const f32 pull = (peak - y) / (m - y);
        for (f32& channel : c) {
            channel = y + (channel - y) * pull;
        }
    }
    for (f32& channel : c) {
        channel = (std::min)(channel, peak);
    }
    return c;
}

/// The white clip in units of reference white, never under the peak.
inline f32 ClipOf(const Stage& s, f32 peak) {
    return (std::max)(s.params.white_clip / (std::max)(s.reference_white, 1.0f), peak);
}

/// The tone mapper. `c` in units of reference white; `peak` = peak / reference white.
inline Color ToneMap(const Stage& s, const Color& c, f32 peak) {
    const u32 mapper = MapperOf(s.params.flags);
    // PsychoV fits its result into BT.2020's range itself: no BT.2020 channel above the peak. The
    // limit below would change its colours.
    if (mapper == static_cast<u32>(Mapper::PsychoV)) {
        return PsychoV35(s.params, c, peak);
    }
    Color mapped{};
    if (mapper == static_cast<u32>(Mapper::RenoDrt)) {
        mapped = RenoDrt(s.params, c, peak);
    } else if (mapper == static_cast<u32>(Mapper::Aces)) {
        mapped = Aces(c, peak, s.reference_white);
    } else {
        const u32 scaling = ScalingOf(s.params.flags);
        mapped = ApplyPlainCurve(mapper, scaling, c, peak, ClipOf(s, peak));
        if (scaling == ScalingPerChannel && s.params.hue_correction > 0.0f) {
            mapped = CorrectHue(mapped, c, s.params.hue_correction, HueProcessorOf(s.params.flags));
        }
    }
    return Limit(mapped, peak);
}

/// An SDR picture stretched into the HDR range. 1: RenoDX neutwo.hlsl, inverse::Neutwo, by the
/// brightness. 2: RenoDX inverse_tonemap.hlsl, bt2446a::BT709 (ITU-R BT.2446 method A).
inline Color SdrToHdr(const Stage& s, const Color& c, f32 peak) {
    const f32 target = 1.0f + ((std::max)(peak, 1.0f) - 1.0f) * s.params.sdr_boost;
    if (target <= 1.0f) {
        return c;
    }
    if (SdrToHdrOf(s.params.flags) == 2) {
        const Color wide = Bt709ToBt2020(c);
        Color color{};
        for (std::size_t i = 0; i < 3; ++i) {
            color[i] = std::pow(std::clamp(wide[i], 0.0f, 1.0f), 1.0f / 2.4f);
        }
        const f32 y_tmo = Dot(color, YBt2020);
        const Color chromas_bt2020{2.0f - 2.0f * YBt2020[0], 2.0f - 2.0f * YBt2020[1],
                                   2.0f - 2.0f * YBt2020[2]};
        const Color chromas_sdr{(color[0] - y_tmo) / chromas_bt2020[0], (color[1] - y_tmo) / chromas_bt2020[1],
                                (color[2] - y_tmo) / chromas_bt2020[2]};
        const f32 y_sdr = y_tmo + (std::max)(0.1f * chromas_sdr[0], 0.0f);
        const f32 gamma = 1.0f / 2.4f;
        const f32 sdr_nits = (std::max)(s.reference_white, 1.0f);
        const f32 p_sdr = 1.0f + 32.0f * std::pow(sdr_nits / 10000.0f, gamma);
        const f32 y_c = std::log(y_sdr * (p_sdr - 1.0f) + 1.0f) / std::log(p_sdr);
        const f32 y_p_0 = y_c / 1.0770f;
        const f32 y_p_2 = (y_c - 0.5f) / 0.5f;
        const f32 y_p_1 = (-2.7811f + std::sqrt((std::max)(4.83307641f - 4.604f * y_c, 0.0f))) / -2.302f;
        // Ours, the one place this method differs from RenoDX: the three pieces of ITU-R BT.2446
        // do not quite meet at its two joins (0.7399 and 0.9909 are rounded), and RenoDX's choice
        // between them lets the brightness fall there. The middle piece is held between the two
        // joins and the upper piece takes over where it is the larger one, so the curve has no
        // step and never falls. Everywhere else the value is RenoDX's.
        const f32 y_p = y_p_0 <= 0.7399f ? y_p_0 : (std::max)(std::clamp(y_p_1, 0.7399f, 0.9909f), y_p_2);
        const f32 p_hdr = 1.0f + 32.0f * std::pow(target * sdr_nits / 10000.0f, gamma);
        const f32 y_hdr = (std::pow(p_hdr, y_p) - 1.0f) / (p_hdr - 1.0f);
        const f32 col_scale = y_hdr > 0.0f ? y_sdr / (1.1f * y_hdr) : 1.0f;
        for (std::size_t i = 0; i < 3; ++i) {
            color[i] = std::pow(std::clamp(chromas_bt2020[i] * chromas_sdr[i] / col_scale + y_hdr, 0.0f, 1.0f),
                                2.4f) *
                       target;
        }
        return Bt2020ToBt709(color);
    }
    const f32 x = std::clamp(Luminance(c), 0.0f, 1.0f);
    if (x <= 0.0f) {
        return c;
    }
    return Scale(c, InverseNeutwoUnit(x, target) / x);
}

/// The white clip the tone mappers use when the setting is 0: what the brightness controls make
/// of a grey at the layer's top, in nits, never under the peak. An HDR layer ends at the peak
/// (the game tone maps to the peak it is told), an SDR layer at reference white, after the
/// stretch. So a tone mapper brings back what the controls raised on a grey, and with nothing
/// raised Roll off changes no colour inside BT.709 (the peak limit after it can still move a
/// wider one). For a tone mapper that takes the sliders itself the value is the one before
/// highlights, shadows and contrast (neither of the two reads it).
inline f32 AutoWhiteClip(const Params& p, bool sdr_input, f32 reference_white, f32 peak) {
    const f32 white = (std::max)(reference_white, 1.0f);
    const f32 peak_value = (std::max)(peak / white, 1.0f);
    f32 top = sdr_input ? 1.0f : peak_value;
    if (SdrToHdrOf(p.flags) != 0) {
        top = 1.0f + (peak_value - 1.0f) * p.sdr_boost;
    }
    if (GradesItself(MapperOf(p.flags))) {
        return (std::max)(top * p.exposure, peak_value) * white;
    }
    Color c{top, top, top};
    if ((p.flags & FlagBrightness) != 0) {
        c = Brightness(p, c);
    }
    return (std::max)(Luminance(c), peak_value) * white;
}

/// Puts the automatic white clip in place of a 0 for a layer that is tone mapped.
inline void ResolveWhiteClip(Params& p, bool sdr_input, f32 reference_white, f32 peak) {
    if (MapperOf(p.flags) > static_cast<u32>(Mapper::Clip) && !(p.white_clip > 0.0f)) {
        p.white_clip = AutoWhiteClip(p, sdr_input, reference_white, peak);
    }
}

/// The largest value a scRGB picture can hold: a half float, 65504 units of 80 nits. What comes
/// into the tuning is held inside it.
inline constexpr f32 MaxNits = 65504.0f * 80.0f;
/// The largest value a tuned layer puts out: 64512 units of 80 nits, 1.5 % under the largest half
/// float (and the cap of the DLSS HDR output). The room is for the blend that follows: a layer's
/// premultiplied colour and its alpha are rounded to half floats separately, and
/// 65504 * a + 65504 * (1 - a) then rounds past the largest half float, which is stored as
/// infinity. A PQ output is held to its own 10000 nits by its encoder, in BT.2020.
inline constexpr f32 MaxOutNits = 64512.0f * 80.0f;

/// Whether a float is not a number, by its bits (a compiler told that floats are always numbers
/// may drop std::isnan).
constexpr bool IsNotANumber(f32 value) {
    const u32 bits = std::bit_cast<u32>(value);
    return (bits & 0x7F800000U) == 0x7F800000U && (bits & 0x007FFFFFU) != 0;
}

/// A value that is not a number counts as 0, and everything is held inside -limit..limit.
constexpr Color Sanitize(const Color& c, f32 limit) {
    Color out{};
    for (std::size_t i = 0; i < 3; ++i) {
        out[i] = IsNotANumber(c[i]) ? 0.0f : std::clamp(c[i], -limit, limit);
    }
    return out;
}

/// The alpha of a tuned layer: a value that is not a number counts as 0, and it stays in 0..1.
/// Without tuning (flags 0) it is used as it is.
constexpr f32 SanitizeAlpha(u32 flags, f32 alpha) {
    if (flags == 0) {
        return alpha;
    }
    return IsNotANumber(alpha) ? 0.0f : std::clamp(alpha, 0.0f, 1.0f);
}

/// A colour outside BT.2020 (a scRGB layer can hold one) is brought to its edge: a BT.2020
/// channel is held at a ten-thousandth of the largest one under 0. A colour inside BT.2020, and
/// one on its edge with the rounding of a decode on it, is not touched; the floor is not 0 so
/// that the two cases meet without a step.
constexpr Color IntoBt2020(const Color& c) {
    const Color wide = Bt709ToBt2020(c);
    const f32 lowest = -1e-4f * MaxChannel(Abs(wide));
    if ((std::min)({wide[0], wide[1], wide[2]}) >= lowest) {
        return c;
    }
    return Bt2020ToBt709({(std::max)(wide[0], lowest), (std::max)(wide[1], lowest), (std::max)(wide[2], lowest)});
}

/// The stage: linear BT.709 nits in and out. With no flag set the colour comes back as it went
/// in. With any, the gamma correction alone included, what comes in is made a finite colour first
/// and what goes out is held inside the range a half float output can store and blend, whatever
/// the controls and the tone mapper choice, Off included.
inline Color Apply(const Stage& s, const Color& nits) {
    const u32 flags = s.params.flags;
    if (flags == 0) {
        return nits;
    }
    if (!Tuning(flags)) {
        // The gamma correction alone: it is in the decode, nothing more to do here.
        return Sanitize(nits, MaxOutNits);
    }
    const f32 white = (std::max)(s.reference_white, 1.0f);
    const f32 peak = (std::max)(s.peak / white, 1.0f);
    Color c = IntoBt2020(Scale(Sanitize(nits, MaxNits), 1.0f / white));
    if (SdrToHdrOf(flags) != 0) {
        c = SdrToHdr(s, c, peak);
    }
    const u32 mapper = MapperOf(flags);
    if (!GradesItself(mapper)) {
        if ((flags & FlagBrightness) != 0) {
            c = Brightness(s.params, c);
        }
        if ((flags & FlagColour) != 0) {
            c = Colour(s.params, c);
        }
    }
    if (mapper != static_cast<u32>(Mapper::Off)) {
        c = ToneMap(s, c, peak);
    }
    return Sanitize(Scale(c, white), MaxOutNits);
}

// ---------------------------------------------------------------------------------------------
// The controls as the presentation reads them. The settings are written on the thread that
// applies them and read while a frame is presented, so the reader never touches the settings: a
// whole set of controls is published under a lock after every load, restore or apply
// (Core::System::ApplySettings), and the presentation takes one copy for a frame.
//
// A settings window can show a set that is not applied yet. That set lies over the published
// one and never replaces it. The running program's present state has a number. It changes, and
// the shown set goes, where the program starts, starts to be replaced by another, or is asked
// to stop (ProgramStarted, ProgramChanging, ProgramStopping). A window reads the number before
// it builds its rows (PreviewProgram) and can show and end with it only while it still stands.
// There is no number to read, and none stands, while no program runs, from a stop request
// until the next start, and while one program is being replaced by another. All of it is
// checked under the lock that guards the sets, so a window of an earlier program state cannot
// change the picture.
// ---------------------------------------------------------------------------------------------

namespace Detail {
inline std::mutex published_mutex;
// The switchable settings belong to the last program the frontend loaded. This can
// differ from both the active program and the one whose frame is ready to present.
struct TitleControls {
    Controls applied;
    // Only explicit values by setting id. Inherited fields follow later global edits.
    std::map<u32, u32> own;
};
inline std::map<u64, TitleControls> overrides;
inline Controls global_controls{};
inline u64 settings_owner{};
inline u64 current_program{};
inline u64 current_pid{};

inline Controls AppliedLocked(u64 id) {
    const auto it = overrides.find(id);
    return it == overrides.end() ? global_controls : it->second.applied;
}

inline Controls preview_controls{};
inline bool preview_shown{};
inline u64 program_number{1};
inline bool program_running{};
inline bool program_changing{};

// With published_mutex held: the program's state is another one from here on.
inline void NewProgramStateLocked() {
    ++program_number;
    preview_shown = false;
}

// With published_mutex held: whether program is the number of the present state of a running
// program that is neither being replaced nor asked to stop.
[[nodiscard]] inline bool StandsLocked(u64 program) {
    return program != 0 && program_running && !program_changing && program == program_number;
}
} // namespace Detail

// A refresh without a title still reads the same switchable settings, even after
// an in-session application switch. Only loading another configuration changes ownership.
inline void SettingsLoaded(u64 title_id) {
    std::scoped_lock lock{Detail::published_mutex};
    Detail::settings_owner = title_id;
}

inline void PublishControls(const Controls& controls, const Controls& global,
                            bool use_global = false) {
    std::scoped_lock lock{Detail::published_mutex};
    if (use_global) {
        Detail::overrides.erase(Detail::settings_owner);
    } else {
        Detail::overrides[Detail::settings_owner] = {.applied = controls, .own = {}};
    }
    Detail::global_controls = global;
}

inline void PublishControls(const Controls& controls) {
    PublishControls(controls, controls, true);
}

[[nodiscard]] inline FrameProgram FrameOwner() {
    std::scoped_lock lock{Detail::published_mutex};
    return {Detail::current_program, Detail::program_number, Detail::current_pid};
}

// The producer belongs to the layer, even if another application is now active.
// Take the generation at queue time under the same lock as the AM handover.
[[nodiscard]] inline FrameProgram FrameOwner(FrameProducer producer) {
    std::scoped_lock lock{Detail::published_mutex};
    return {producer.id, Detail::program_number, producer.pid};
}

// An old frame can outlive a switch and even a return to the same title. Never
// apply a later window's preview to it. Untagged callers read the active program.
namespace Detail {
[[nodiscard]] inline Controls ForFrameLocked(FrameProgram frame, bool capture) {
    if (capture) {
        return AppliedLocked(frame.generation ? frame.id : current_program);
    }
    if (frame.generation != 0 && (frame.generation != Detail::program_number ||
                                  frame.id != Detail::current_program ||
                                  (Detail::current_pid && frame.pid != Detail::current_pid))) {
        return Detail::AppliedLocked(frame.id);
    }
    return Detail::preview_shown ? Detail::preview_controls
                                 : Detail::AppliedLocked(Detail::current_program);
}

} // namespace Detail

[[nodiscard]] inline Controls PublishedControls(FrameProgram frame = {}) {
    std::scoped_lock lock{Detail::published_mutex};
    return Detail::ForFrameLocked(frame, false);
}

[[nodiscard]] inline Controls AppliedControls(FrameProgram frame = {}) {
    std::scoped_lock lock{Detail::published_mutex};
    return Detail::ForFrameLocked(frame, true);
}

/// The number of the running program's present state, for ShowPreview and EndPreview. 0 while
/// no program runs, while the running one is being replaced, and once it was asked to stop.
[[nodiscard]] inline u64 PreviewProgram() {
    std::scoped_lock lock{Detail::published_mutex};
    return Detail::StandsLocked(Detail::program_number) ? Detail::program_number : 0;
}

/// Shows controls over the published set, for a window that read program from PreviewProgram
/// before it built its rows. False, with nothing changed, when that number no longer stands.
inline bool ShowPreview(u64 program, const Controls& controls) {
    std::scoped_lock lock{Detail::published_mutex};
    if (!Detail::StandsLocked(program)) {
        return false;
    }
    Detail::preview_controls = controls;
    Detail::preview_shown = true;
    return true;
}

/// Ends the preview of that window: the published set shows again. False, with nothing changed,
/// when the number no longer stands.
inline bool EndPreview(u64 program) {
    std::scoped_lock lock{Detail::published_mutex};
    if (!Detail::StandsLocked(program)) {
        return false;
    }
    Detail::preview_shown = false;
    return true;
}

// Each of the four below is called where it happens, on the thread that does it.

/// A program starts (its renderer is created).
inline void ProgramStarted(u64 program_id = 0) {
    std::scoped_lock lock{Detail::published_mutex};
    Detail::overrides.clear();
    Detail::current_pid = 0;
    Detail::settings_owner = program_id;
    Detail::current_program = program_id;
    Detail::NewProgramStateLocked();
    Detail::program_running = true;
}

/// Another program is about to become the running one inside the same session: nothing shows
/// and no number can be read until ProgramChanged.
inline void ProgramChanging() {
    std::scoped_lock lock{Detail::published_mutex};
    Detail::NewProgramStateLocked();
    Detail::program_changing = true;
}

/// The other program is the running one now. A stop asked for in between stays asked for.
inline void ProgramChanged(u64 program_id = 0, u64 pid = 0) {
    std::scoped_lock lock{Detail::published_mutex};
    // A replacement process can have the same title ID. Frames submitted in
    // the transition must never pick up its new preview.
    Detail::NewProgramStateLocked();
    Detail::current_program = program_id;
    Detail::current_pid = pid;
    Detail::program_changing = false;
}

/// The running program is asked to stop, or is torn down: nothing shows and no number can be
/// read until the next program starts.
inline void ProgramStopping() {
    std::scoped_lock lock{Detail::published_mutex};
    Detail::NewProgramStateLocked();
    Detail::program_running = false;
}

} // namespace VideoCommon::HdrTuning
