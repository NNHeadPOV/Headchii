// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "lichii/configuration/settings_entry.h"
#include "video_core/hdr_tuning.h"
#include "video_core/hdr_tuning_settings.h"
#include "video_core/renderer_vulkan/present/hdr_convert.h"

// The Windows SDK aliases the settings method name to LoadStringA or LoadStringW.
#ifdef LoadString
#undef LoadString
#endif

namespace {

using Catch::Approx;
using namespace VideoCommon::HdrTuning;

constexpr f32 White = 250.0f;
constexpr f32 Peak = 550.0f;
constexpr f32 PeakValue = Peak / White; // 2.2
constexpr f32 MidGreyNits = MidGrey * White; // 45
constexpr u32 LastMapper = static_cast<u32>(Mapper::Last);

constexpr u32 Id(Mapper mapper) {
    return static_cast<u32>(mapper);
}

/// "Picture tuning" on, every control at its default.
Controls On() {
    Controls c{};
    c.enabled = true;
    return c;
}

/// The stage of a game's layer on an HDR frame, as the renderer makes it.
Stage StageFor(const Controls& c, bool sdr_input, f32 white, f32 peak) {
    Stage stage{MakeParams(c, true, sdr_input, true), white, peak};
    ResolveWhiteClip(stage.params, sdr_input, white, peak);
    return stage;
}

/// A game's HDR layer, reference white 250 nits, peak 550 nits.
Stage GameStage(const Controls& c) {
    return StageFor(c, false, White, Peak);
}

/// A game's SDR layer on the same frame.
Stage SdrStage(const Controls& c) {
    return StageFor(c, true, White, Peak);
}

Color Grey(f32 nits) {
    return {nits, nits, nits};
}

f32 GreyOut(const Stage& stage, f32 nits) {
    return Luminance(Apply(stage, Grey(nits)));
}

bool SameBits(const Color& a, const Color& b) {
    return std::bit_cast<std::array<u32, 3>>(a) == std::bit_cast<std::array<u32, 3>>(b);
}

/// Neither infinite nor not a number, by the bits.
bool Finite(f32 value) {
    return (std::bit_cast<u32>(value) & 0x7F800000U) != 0x7F800000U;
}

bool Finite(const Color& c) {
    return Finite(c[0]) && Finite(c[1]) && Finite(c[2]);
}

f32 Largest(const Color& c) {
    return MaxChannel(Abs(c));
}

f32 Lowest(const Color& c) {
    return (std::min)({c[0], c[1], c[2]});
}

/// BT.709 nits as BT.2020 nits and back.
Color Wide(const Color& c) {
    return Bt709ToBt2020(c);
}

Color From2020(const Color& c) {
    return Bt2020ToBt709(c);
}

f32 HueAngle(const Color& c) {
    const Color lab = ToOklab(c);
    return std::atan2(lab[2], lab[1]);
}

f32 Chroma(const Color& c) {
    const Color lab = ToOklab(c);
    return std::hypot(lab[1], lab[2]);
}

/// From the smallest HDR10 step to 12000 nits the brightness never falls under the highest
/// value before.
bool Rising(const Stage& stage) {
    f32 top = -1.0f;
    for (f32 nits = 0.00004f; nits < 12000.0f; nits *= 1.02f) {
        const f32 out = GreyOut(stage, nits);
        if (!(out >= top * (1.0f - 1e-5f))) {
            return false;
        }
        top = (std::max)(top, out);
    }
    return true;
}

const std::array<Color, 4> Samples{{
    {200.0f, 100.0f, 50.0f},
    {20.0f, 10.0f, 5.0f},
    {30.0f, 400.0f, 120.0f},
    {5.0f, 60.0f, 900.0f},
}};

/// What a port of RenoDX's formulas in double precision gives for a tone mapper and a scaling
/// with every control at its default, reference white 250 nits, peak 550 nits: grey at 10, 45,
/// 250, 550 and 1500 nits, then the colour 300 / 150 / 60 nits.
struct Reference {
    u32 mapper;
    u32 scaling;
    std::array<f32, 5> grey;
    Color colour;
};

constexpr std::array<Reference, 15> References{{
    {1, 0, {10.0000f, 45.0000f, 250.0000f, 550.0000f, 550.0000f}, {300.0000f, 150.0000f, 60.0000f}},
    {1, 1, {10.0000f, 45.0000f, 250.0000f, 550.0000f, 550.0000f}, {300.0000f, 150.0000f, 60.0000f}},
    {1, 2, {10.0000f, 45.0000f, 250.0000f, 550.0000f, 550.0000f}, {300.0000f, 150.0000f, 60.0000f}},
    {2, 0, {10.0000f, 45.0000f, 250.0000f, 550.0000f, 550.0000f}, {300.0000f, 150.0000f, 60.0000f}},
    {2, 1, {10.0000f, 45.0000f, 250.0000f, 550.0000f, 550.0000f}, {300.0000f, 150.0000f, 60.0000f}},
    {2, 2, {10.0000f, 45.0000f, 250.0000f, 550.0000f, 550.0000f}, {300.0000f, 150.0000f, 60.0000f}},
    {3, 0, {10.6588f, 44.9563f, 182.6596f, 288.4483f, 415.4319f}, {242.9428f, 121.4714f, 48.5885f}},
    {3, 1, {10.6588f, 44.9563f, 182.6596f, 288.4483f, 415.4319f}, {215.2020f, 121.9757f, 61.8700f}},
    {3, 2, {10.6588f, 44.9563f, 182.6596f, 288.4483f, 415.4319f}, {205.7124f, 102.8562f, 41.1424f}},
    {4, 0, {9.3628f, 45.0000f, 201.1880f, 317.0751f, 441.2995f}, {247.8895f, 136.7973f, 62.0967f}},
    {4, 1, {9.3628f, 45.0000f, 201.1880f, 317.0751f, 441.2995f}, {247.8895f, 136.7973f, 62.0967f}},
    {4, 2, {9.3628f, 45.0000f, 201.1880f, 317.0751f, 441.2995f}, {247.8895f, 136.7973f, 62.0967f}},
    {5, 0, {3.4177f, 45.0000f, 273.0617f, 397.2767f, 502.5719f}, {310.6149f, 194.7142f, 80.6104f}},
    {5, 1, {3.4177f, 45.0000f, 273.0617f, 397.2767f, 502.5719f}, {310.6149f, 194.7142f, 80.6104f}},
    {5, 2, {3.4177f, 45.0000f, 273.0617f, 397.2767f, 502.5719f}, {310.6149f, 194.7142f, 80.6104f}},
}};

/// BT.2020 colours whose three cone signals are positive, and what RenoDX's psychotm_test35
/// gives for them without any guard of ours (the port in doubles, every control at its default,
/// reference white 250 nits, peak 550 nits), both in BT.2020 nits.
struct WideReference {
    Color in;
    Color out;
};

constexpr std::array<WideReference, 26> PsychoVWide{{
    {{0.0f, 0.0f, 40.0f}, {0.3610f, 0.0000f, 39.0299f}},
    {{0.0f, 0.0f, 400.0f}, {0.0000f, 17.3877f, 270.5095f}},
    {{0.0f, 40.0f, 0.0f}, {0.0000f, 39.2715f, 0.4171f}},
    {{0.0f, 40.0f, 40.0f}, {0.0000f, 39.8479f, 39.8375f}},
    {{0.0f, 40.0f, 400.0f}, {6.4304f, 53.0265f, 272.2100f}},
    {{0.0f, 400.0f, 0.0f}, {33.1635f, 297.5153f, 0.8667f}},
    {{0.0f, 400.0f, 40.0f}, {40.4947f, 292.5404f, 40.8579f}},
    {{0.0f, 400.0f, 400.0f}, {84.6734f, 271.5680f, 270.6477f}},
    {{40.0f, 0.0f, 0.0f}, {37.1111f, 0.0000f, 0.1209f}},
    {{40.0f, 0.0f, 40.0f}, {39.1788f, 0.0000f, 39.3021f}},
    {{40.0f, 0.0f, 400.0f}, {34.1000f, 18.3146f, 271.5991f}},
    {{40.0f, 40.0f, 0.0f}, {39.8731f, 39.8146f, 0.0000f}},
    {{40.0f, 40.0f, 40.0f}, {39.9761f, 39.9761f, 39.9761f}},
    {{40.0f, 40.0f, 400.0f}, {40.6535f, 54.7686f, 271.6058f}},
    {{40.0f, 400.0f, 0.0f}, {59.7977f, 296.4329f, 0.6091f}},
    {{40.0f, 400.0f, 40.0f}, {66.3188f, 291.6423f, 40.7602f}},
    {{40.0f, 400.0f, 400.0f}, {106.9153f, 271.1836f, 270.4552f}},
    {{400.0f, 0.0f, 0.0f}, {362.6900f, 1.8802f, 0.5145f}},
    {{400.0f, 0.0f, 40.0f}, {358.4051f, 3.6736f, 40.1950f}},
    {{400.0f, 0.0f, 400.0f}, {302.5851f, 31.1919f, 271.5548f}},
    {{400.0f, 40.0f, 0.0f}, {348.0843f, 41.2309f, 1.6068f}},
    {{400.0f, 40.0f, 40.0f}, {341.6242f, 43.1888f, 41.5846f}},
    {{400.0f, 40.0f, 400.0f}, {294.5813f, 66.2109f, 271.0677f}},
    {{400.0f, 400.0f, 0.0f}, {269.9744f, 283.8284f, 1.8018f}},
    {{400.0f, 400.0f, 40.0f}, {269.9290f, 280.7405f, 42.4095f}},
    {{400.0f, 400.0f, 400.0f}, {269.7195f, 269.7195f, 269.7195f}},
}};

/// The six primaries and secondaries.
struct Family {
    Color unit;
    std::size_t channel; ///< the only channel of a primary, the missing one of a secondary
    bool primary;
};

constexpr std::array<Family, 6> Families{{
    {{1.0f, 0.0f, 0.0f}, 0, true},
    {{0.0f, 1.0f, 0.0f}, 1, true},
    {{0.0f, 0.0f, 1.0f}, 2, true},
    {{1.0f, 1.0f, 0.0f}, 2, false},
    {{0.0f, 1.0f, 1.0f}, 0, false},
    {{1.0f, 0.0f, 1.0f}, 1, false},
}};

/// Whether a colour still belongs to its family: the only channel of a primary is the largest,
/// the missing channel of a secondary the smallest. A colour that has become a grey (its channels
/// within 5 %) has no family to keep; RenoDX's ICtCp grey is 4 % off BT.709's.
bool KeepsFamily(const Family& family, const Color& out) {
    const f32 top = MaxChannel(out);
    const f32 bottom = Lowest(out);
    if (!(top - bottom > 0.05f * top)) {
        return true;
    }
    return family.primary ? out[family.channel] == top : out[family.channel] == bottom;
}

/// The step between two outputs as a share of the allowed one: a hundredth of a nit and two
/// ten-thousandths of the brightest channel. The second part is the rounding of single precision,
/// not a step (IctcpYellowAllowance is the one place it comes near). The steps this guards
/// against were whole colours: 152 nits, a blue turned yellow, a red turned white.
f32 Apart(const Color& a, const Color& b) {
    f32 step = 0.0f;
    for (std::size_t i = 0; i < 3; ++i) {
        step = (std::max)(step, std::abs(a[i] - b[i]));
    }
    return step / (0.01f + 2e-4f * (std::max)(Largest(a), Largest(b)));
}

/// One case may take more than one allowed step: Clip on each colour channel with the raised
/// sliders and hue processor ICtCp, around the yellow of the line from red to green. A float
/// holds a PQ code nine times coarser than the brightness, and the peak limiter multiplies that
/// on a colour with a channel far outside BT.709. Over the 24,000 neighbouring inputs of "the
/// yellow between red and green" below, single precision gives 1.36 allowed steps at most and
/// double precision 0.009.
constexpr f32 IctcpYellowAllowance = 3.0f;

/// The largest step of the stage between two neighbouring inputs on the line a..b, as a share of
/// the allowed one: the line is cut in 24 parts and every part is halved, always keeping the
/// half with the larger change, until its ends are neighbours.
f32 LargestStep(const Stage& stage, const Color& a, const Color& b) {
    const auto at = [&](double u) {
        Color c{};
        for (std::size_t i = 0; i < 3; ++i) {
            c[i] = static_cast<f32>(static_cast<double>(a[i]) +
                                    (static_cast<double>(b[i]) - static_cast<double>(a[i])) * u);
        }
        return Apply(stage, c);
    };
    f32 worst = 0.0f;
    Color previous = at(0.0);
    for (int part = 0; part < 24; ++part) {
        double lo = part / 24.0;
        double hi = (part + 1) / 24.0;
        Color out_lo = previous;
        Color out_hi = at(hi);
        previous = out_hi;
        for (int halving = 0; halving < 32; ++halving) {
            const double mid = 0.5 * (lo + hi);
            const Color out_mid = at(mid);
            if (Apart(out_lo, out_mid) >= Apart(out_mid, out_hi)) {
                hi = mid;
                out_hi = out_mid;
            } else {
                lo = mid;
                out_lo = out_mid;
            }
        }
        worst = (std::max)(worst, Apart(out_lo, out_hi));
    }
    return worst;
}

/// The float beside `value`, in or against the direction's sign; the value itself for 0.
f32 Beside(f32 value, f32 direction, bool with_it) {
    if (direction == 0.0f) {
        return value;
    }
    const f32 infinity = std::numeric_limits<f32>::infinity();
    return std::nextafter(value, (direction > 0.0f) == with_it ? infinity : -infinity);
}

/// The three sets of sliders the continuity tests run with.
Controls Graded(u32 grade) {
    Controls c = On();
    if (grade == 1) {
        c.exposure = 120;
        c.highlights = 150;
        c.shadows = 150;
        c.contrast = 120;
        c.saturation = 130;
        c.highlight_saturation = 150;
        c.blowout = 30;
        c.flare = 30;
    } else if (grade == 2) {
        c.exposure = 80;
        c.highlights = 60;
        c.shadows = 50;
        c.contrast = 80;
        c.saturation = 70;
        c.highlight_saturation = 60;
        c.hue_correction = 50;
    }
    return c;
}

/// The fixed-seed generator of the fuzz test: a 32-bit linear congruential one, so that the same
/// numbers can be drawn in any language. It counts what it drew: the test asserts the counts, so
/// that a fault in the generator cannot pass for a test that held.
struct Fuzz {
    u32 state{0x2F6E2B1};
    u32 not_a_number{};
    u32 plus_infinity{};
    u32 minus_infinity{};
    std::array<u32, 8> ends_drawn{};

    /// The upper 24 bits: the low bits of such a generator repeat after a few draws (the lowest
    /// one alternates), so a choice of 2, 4, 8 or 16 made from them never reaches most of its
    /// values.
    u32 Next() {
        state = state * 1664525U + 1013904223U;
        return state >> 8;
    }

    /// A channel in the layer's own unit: 0, not a number, an infinity, one of the ends by name,
    /// or 1e-30 to 65504 on a logarithmic scale, three times in sixteen under 0.
    f32 Channel() {
        const u32 kind = Next() % 16;
        if (kind == 0) {
            return 0.0f;
        }
        if (kind == 1) {
            ++not_a_number;
            return std::numeric_limits<f32>::quiet_NaN();
        }
        if (kind == 2) {
            const f32 infinity = std::numeric_limits<f32>::infinity();
            if ((Next() & 1U) != 0) {
                ++plus_infinity;
                return infinity;
            }
            ++minus_infinity;
            return -infinity;
        }
        if (kind == 6) {
            // The cap of the DLSS HDR output, the largest half float, the smallest value of the
            // range, 2^-20, the smallest normal float, an 8192nd of it, the smallest float, 1.
            const std::array<f32, 8> ends{64512.0f,
                                          65504.0f,
                                          1e-30f,
                                          0x1p-20f,
                                          std::numeric_limits<f32>::min(),
                                          std::numeric_limits<f32>::min() / 8192.0f,
                                          std::numeric_limits<f32>::denorm_min(),
                                          1.0f};
            const u32 which = Next() % 8;
            ++ends_drawn[which];
            const f32 value = ends[which];
            return (Next() & 1U) != 0 ? -value : value;
        }
        const f32 value = std::pow(10.0f, -30.0f + static_cast<f32>(Next() % 100000) / 100000.0f *
                                                       (std::log10(65504.0f) + 30.0f));
        return kind >= 3 && kind <= 5 ? -value : value;
    }
};

/// A value as a half float stores it (round to nearest even), as a float again: infinite from
/// 65520 on, the middle between the largest half float and the next power of two.
f32 AsHalf(f32 value) {
    if (IsNotANumber(value)) {
        return value;
    }
    const f32 size = std::abs(value);
    if (size >= 65520.0f) {
        return std::copysign(std::numeric_limits<f32>::infinity(), value);
    }
    if (size == 0.0f) {
        return value;
    }
    // Ten bits behind the leading one; under 2^-14 the steps stay 2^-24.
    const f32 step = std::ldexp(1.0f, (std::max)(std::ilogb(size) - 10, -24));
    return std::copysign(std::nearbyint(size / step) * step, value);
}

/// A tuned layer blended over a layer that holds the largest or the lowest value a tuned layer
/// puts out, as the presentation does it: colour and alpha stored as half floats (80 nits a
/// unit), then source + destination * (1 - alpha) for a premultiplied layer and source * alpha +
/// destination * (1 - alpha) for a plain one, stored as a half float again. True when every
/// result is finite.
bool BlendsFinite(const Color& nits, f32 alpha) {
    const f32 stored_alpha = AsHalf(alpha);
    const f32 cap = AsHalf(MaxOutNits / 80.0f);
    for (const f32 value : nits) {
        const f32 units = value / 80.0f;
        for (const f32 under : {cap, -cap}) {
            const f32 premultiplied = AsHalf(AsHalf(units * alpha) + under * (1.0f - stored_alpha));
            const f32 plain = AsHalf(AsHalf(units) * stored_alpha + under * (1.0f - stored_alpha));
            if (!Finite(premultiplied) || !Finite(plain)) {
                return false;
            }
        }
    }
    return true;
}

/// The grey in nits whose compressed brightness is y_c, where two pieces of BT.2446 method A
/// meet.
f32 JoinGrey(f32 white, f32 y_c) {
    const f32 p_sdr = 1.0f + 32.0f * std::pow(white / 10000.0f, 1.0f / 2.4f);
    return white * std::pow((std::pow(p_sdr, y_c) - 1.0f) / (p_sdr - 1.0f), 2.4f);
}

} // Anonymous namespace

TEST_CASE("HDR tuning: off or neutral sends nothing", "[video_core][hdr_tuning]") {
    const Params none{};
    REQUIRE(none.flags == 0);
    Controls moved = On();
    moved.exposure = 150;
    moved.saturation = 50;
    moved.tone_mapper = Id(Mapper::Aces);
    moved.gamma = 1;
    moved.sdr_boost = 100;
    Controls moved_off = moved;
    moved_off.enabled = false;
    for (const bool game : {false, true}) {
        for (const bool sdr_input : {false, true}) {
            for (const bool hdr_output : {false, true}) {
                // The default settings.
                CHECK(MakeParams(Controls{}, game, sdr_input, hdr_output) == none);
                // The checkbox ticked, no control moved.
                CHECK(MakeParams(On(), game, sdr_input, hdr_output) == none);
                // Controls moved, the checkbox not ticked.
                CHECK(MakeParams(moved_off, game, sdr_input, hdr_output) == none);
            }
            // An SDR layer on an SDR frame is never converted, so it is never tuned.
            if (sdr_input) {
                CHECK(MakeParams(moved, game, true, false) == none);
            }
        }
    }
    // The choices beside the tone mapper do nothing while it is Off.
    Controls choices = On();
    choices.scaling = ScalingMaxChannel;
    choices.working_space = SpaceAp1;
    choices.hue_processor = HueDtucs;
    choices.sdr_to_hdr = 2;
    choices.white_clip = 4000;
    choices.hue_correction = 0;
    CHECK(MakeParams(choices, true, false, true) == none);
    CHECK(MakeParams(choices, true, true, true) == none);
    // Without a stage bit the colour comes back bit for bit, whatever else the values say and
    // whatever the colour is: the picture is exactly what it was without the tuning.
    Stage stage{none, White, Peak};
    stage.params.exposure = 2.0f;
    stage.params.saturation = 0.0f;
    for (const Color& c : Samples) {
        CHECK(SameBits(Apply(stage, c), c));
    }
    const Color odd{1e9f, -5.0f, std::numeric_limits<f32>::infinity()};
    CHECK(SameBits(Apply(stage, odd), odd));
    CHECK(SanitizeAlpha(0, 7.0f) == 7.0f);
}

TEST_CASE("HDR tuning: each control reaches the layers it is for", "[video_core][hdr_tuning]") {
    Controls c = On();
    c.exposure = 120;
    CHECK(MakeParams(c, true, false, true).flags == FlagBrightness);
    c = On();
    c.flare = 1;
    CHECK(MakeParams(c, true, false, true).flags == FlagBrightness);
    c = On();
    c.blowout = 1;
    CHECK(MakeParams(c, true, false, true).flags == FlagColour);
    c = On();
    c.highlight_saturation = 99;
    CHECK(MakeParams(c, true, false, true).flags == FlagColour);

    // Everything at once.
    c = On();
    c.gamma = 2;
    c.sdr_to_hdr = 2;
    c.sdr_boost = 50;
    c.exposure = 120;
    c.saturation = 80;
    c.tone_mapper = Id(Mapper::RenoDrt);
    c.scaling = ScalingPerChannel;
    c.working_space = SpaceBt2020;
    c.hue_processor = HueIctcp;
    const u32 grade = FlagBrightness | FlagColour;
    const u32 mapper = (3U << MapperShift) | (ScalingPerChannel << ScalingShift) |
                       (HueIctcp << HueProcessorShift) | (SpaceBt2020 << WorkingSpaceShift);
    // A game's SDR layer on an HDR frame: all of it.
    CHECK(MakeParams(c, true, true, true).flags ==
          (grade | mapper | (2U << GammaShift) | (2U << SdrToHdrShift)));
    // A game's HDR layer on an HDR frame: no gamma correction, no SDR stretch.
    const Params hdr = MakeParams(c, true, false, true);
    CHECK(hdr.flags == (grade | mapper));
    CHECK(MapperOf(hdr.flags) == Id(Mapper::RenoDrt));
    CHECK(GradesItself(MapperOf(hdr.flags)));
    CHECK(ScalingOf(hdr.flags) == ScalingPerChannel);
    CHECK(HueProcessorOf(hdr.flags) == HueIctcp);
    CHECK(WorkingSpaceOf(hdr.flags) == SpaceBt2020);
    // A game's HDR layer on an SDR frame (a screenshot): graded; the SDR roll-off is the mapper.
    CHECK(MakeParams(c, true, false, false).flags == grade);
    // A system layer (applet): the gamma correction of its SDR picture, nothing else.
    CHECK(MakeParams(c, false, true, true).flags == 2U << GammaShift);
    CHECK(MakeParams(c, false, false, true).flags == 0);
    // The six choices keep their numbers: saved settings and the shader hold them.
    CHECK(Id(Mapper::Off) == 0);
    CHECK(Id(Mapper::Clip) == 1);
    CHECK(Id(Mapper::RollOff) == 2);
    CHECK(Id(Mapper::RenoDrt) == 3);
    CHECK(Id(Mapper::PsychoV) == 4);
    CHECK(Id(Mapper::Aces) == 5);
    CHECK(LastMapper == 5);
    for (u32 id = 1; id <= LastMapper; ++id) {
        c = On();
        c.tone_mapper = id;
        CHECK(MapperOf(MakeParams(c, true, false, true).flags) == id);
    }
    CHECK(GradesItself(Id(Mapper::PsychoV)));
    CHECK_FALSE(GradesItself(Id(Mapper::Aces)));
    CHECK_FALSE(GradesItself(Id(Mapper::RollOff)));

    // The numbers the shader gets.
    c = On();
    c.exposure = 150;
    c.contrast = 120;
    c.flare = 50;
    c.highlights = 80;
    c.shadows = 200;
    c.saturation = 30;
    c.highlight_saturation = 0;
    c.blowout = 40;
    c.hue_correction = 25;
    c.white_clip = 2000;
    const Params p = MakeParams(c, true, false, true);
    CHECK(p.exposure == Approx(1.5f));
    CHECK(p.contrast == Approx(1.2f));
    // RenoDX's flare scale: 0.10 * (slider * 0.02) ^ 10.
    CHECK(p.flare == Approx(0.1f));
    CHECK(FlareOf(0) == 0.0f);
    CHECK(FlareOf(100) == Approx(102.4f));
    CHECK(p.highlights == Approx(0.8f));
    CHECK(p.shadows == Approx(1.75f));
    CHECK(p.saturation == Approx(0.3f));
    CHECK(p.highlight_blowout == Approx(1.0f));
    CHECK(p.dechroma == Approx(0.4f));
    CHECK(p.hue_correction == Approx(0.25f));
    CHECK(p.white_clip == Approx(2000.0f));
    c.highlight_saturation = 200;
    CHECK(MakeParams(c, true, false, true).highlight_blowout == Approx(-1.0f));
    // Values from outside the settings' ranges are brought inside.
    c.highlights = 0;
    c.contrast = 0;
    c.exposure = 0;
    c.tone_mapper = 99;
    c.scaling = 7;
    const Params held = MakeParams(c, true, false, true);
    CHECK(held.highlights == Approx(0.5f));
    CHECK(held.contrast == Approx(0.5f));
    CHECK(held.exposure == Approx(0.1f));
    CHECK(MapperOf(held.flags) == LastMapper);
    CHECK(ScalingOf(held.flags) == ScalingMaxChannel);

    // The shader reads these twelve values in this order behind its first 48 bytes.
    CHECK(offsetof(Params, flags) == 0);
    CHECK(offsetof(Params, exposure) == 4);
    CHECK(offsetof(Params, contrast) == 8);
    CHECK(offsetof(Params, flare) == 12);
    CHECK(offsetof(Params, highlights) == 16);
    CHECK(offsetof(Params, shadows) == 20);
    CHECK(offsetof(Params, saturation) == 24);
    CHECK(offsetof(Params, highlight_blowout) == 28);
    CHECK(offsetof(Params, dechroma) == 32);
    CHECK(offsetof(Params, hue_correction) == 36);
    CHECK(offsetof(Params, white_clip) == 40);
    CHECK(offsetof(Params, sdr_boost) == 44);
}

TEST_CASE("HDR tuning: each brightness control moves the picture its way",
          "[video_core][hdr_tuning]") {
    const f32 dark = 2.0f;     // nits, well under mid-grey (45)
    const f32 bright = 200.0f; // well over it

    SECTION("exposure") {
        Controls c = On();
        c.exposure = 150;
        CHECK(GreyOut(GameStage(c), 100.0f) == Approx(150.0f));
        c.exposure = 50;
        CHECK(GreyOut(GameStage(c), 100.0f) == Approx(50.0f));
        CHECK(GreyOut(GameStage(c), 0.0f) == 0.0f);
    }
    SECTION("contrast turns around mid-grey") {
        Controls c = On();
        c.contrast = 150;
        Stage more = GameStage(c);
        CHECK(GreyOut(more, MidGreyNits) == Approx(MidGreyNits).epsilon(1e-4));
        CHECK(GreyOut(more, bright) == Approx(421.637f).epsilon(1e-3));
        CHECK(GreyOut(more, dark) == Approx(0.422f).epsilon(1e-2));
        CHECK(Rising(more));
        c.contrast = 50;
        Stage less = GameStage(c);
        CHECK(GreyOut(less, MidGreyNits) == Approx(MidGreyNits).epsilon(1e-4));
        CHECK(GreyOut(less, bright) < bright * 0.75f);
        CHECK(GreyOut(less, dark) > dark * 2.0f);
        CHECK(GreyOut(less, 0.0f) == 0.0f);
        CHECK(Rising(less));
    }
    SECTION("highlights leave mid tones and shadows") {
        Controls c = On();
        c.highlights = 150;
        Stage up = GameStage(c);
        CHECK(GreyOut(up, bright) == Approx(417.657f).epsilon(1e-3));
        CHECK(GreyOut(up, MidGreyNits) == Approx(MidGreyNits).epsilon(1e-4));
        CHECK(GreyOut(up, dark) == Approx(dark).epsilon(1e-4));
        CHECK(Rising(up));
        c.highlights = 50;
        Stage down = GameStage(c);
        CHECK(GreyOut(down, bright) < bright * 0.75f);
        CHECK(GreyOut(down, dark) == Approx(dark).epsilon(1e-4));
        // The lowest the control goes: still rising everywhere. (Under 50 RenoDX's formula turns
        // back on itself, which is why the setting stops there.)
        CHECK(Rising(down));
        c.highlights = 200;
        CHECK(Rising(GameStage(c)));
    }
    SECTION("shadows leave mid tones and highlights") {
        Controls c = On();
        c.shadows = 150;
        Stage up = GameStage(c);
        CHECK(GreyOut(up, dark) == Approx(2.143f).epsilon(1e-3));
        CHECK(GreyOut(up, MidGreyNits) == Approx(MidGreyNits).epsilon(1e-4));
        CHECK(GreyOut(up, bright) == Approx(bright).epsilon(1e-4));
        CHECK(Rising(up));
        c.shadows = 200;
        Stage most = GameStage(c);
        CHECK(GreyOut(most, dark) > GreyOut(up, dark));
        CHECK(GreyOut(most, 0.0f) == 0.0f);
        // The smallest HDR10 step above black stays far under a tenth of a nit: no grey veil.
        CHECK(GreyOut(most, 0.00004f) < 0.1f);
        CHECK(Rising(most));
        c.shadows = 50;
        Stage down = GameStage(c);
        CHECK(GreyOut(down, dark) < dark * 0.95f);
        CHECK(GreyOut(down, bright) == Approx(bright).epsilon(1e-4));
        CHECK(Rising(down));
        c.shadows = 0;
        Stage least = GameStage(c);
        CHECK(GreyOut(least, 0.5f) >= 0.0f);
        CHECK(GreyOut(least, 0.5f) < 0.01f);
        CHECK(Rising(least));
    }
    SECTION("the shadows formula in the form that needs no division") {
        // RenoDX's version 4 with lowering stopped at black (the port in doubles).
        CHECK(GradeShadows(0.01f, 1.3f) == Approx(0.0104471f).epsilon(1e-4));
        CHECK(GradeShadows(0.05f, 0.5f) == Approx(0.0493763f).epsilon(1e-4));
        CHECK(GradeShadows(0.17f, 0.0f) >= 0.0f);
        // A value so small that RenoDX's divisor rounds to 0 in a float.
        const f32 tiny = GradeShadows(1e-33f, 1.75f);
        CHECK(Finite(tiny));
        CHECK(tiny == Approx(5.035e-11f).epsilon(1e-2));
        // Reference white 250, a grey of 0.04 nits, flare 39, shadows 200 %, tone mapper Off.
        Controls c = On();
        c.flare = 39;
        c.shadows = 200;
        const f32 out = GreyOut(GameStage(c), 0.04f);
        CHECK(Finite(out));
        CHECK(out >= 0.0f);
        CHECK(out < 1e-6f);
    }
    SECTION("flare takes near-black to black and leaves mid-grey and above") {
        Controls c = On();
        c.flare = 50;
        Stage some = GameStage(c);
        CHECK(GreyOut(some, dark) < 0.01f);
        CHECK(GreyOut(some, 20.0f) == Approx(18.072f).epsilon(1e-2));
        CHECK(GreyOut(some, MidGreyNits) == Approx(MidGreyNits).epsilon(1e-4));
        CHECK(GreyOut(some, White) == Approx(White).epsilon(1e-4));
        CHECK(GreyOut(some, 0.0f) == 0.0f);
        CHECK(Rising(some));
        c.flare = 100;
        Stage most = GameStage(c);
        CHECK(GreyOut(most, 40.0f) < 20.0f);
        CHECK(GreyOut(most, White) == Approx(White).epsilon(1e-4));
        CHECK(Rising(most));
    }
    SECTION("the colour is scaled with the brightness") {
        Controls c = On();
        c.exposure = 130;
        c.contrast = 140;
        c.highlights = 160;
        c.shadows = 70;
        c.flare = 40;
        const Stage stage = GameStage(c);
        for (const Color& in : Samples) {
            const Color out = Apply(stage, in);
            const f32 ratio = Luminance(out) / Luminance(in);
            for (std::size_t i = 0; i < 3; ++i) {
                CHECK(out[i] == Approx(in[i] * ratio).epsilon(1e-4));
            }
        }
    }
}

TEST_CASE("HDR tuning: colour controls keep hue and lightness", "[video_core][hdr_tuning]") {
    const Color dim{20.0f, 10.0f, 5.0f};
    const Color lit{500.0f, 250.0f, 125.0f};

    SECTION("saturation") {
        for (const u32 percent : {50U, 150U}) {
            Controls c = On();
            c.saturation = percent;
            const Stage stage = GameStage(c);
            for (const Color& in : {dim, lit}) {
                const Color out = Apply(stage, in);
                CHECK(HueAngle(out) == Approx(HueAngle(in)).margin(1e-3));
                CHECK(Chroma(out) == Approx(Chroma(in) * static_cast<f32>(percent) / 100.0f)
                                         .epsilon(1e-3));
                CHECK(ToOklab(out)[0] == Approx(ToOklab(in)[0]).epsilon(1e-4));
            }
        }
        Controls c = On();
        c.saturation = 0;
        const Color grey = Apply(GameStage(c), lit);
        CHECK(grey[0] == Approx(grey[1]).epsilon(1e-3));
        CHECK(grey[1] == Approx(grey[2]).epsilon(1e-3));
    }
    SECTION("highlight saturation acts on the bright parts") {
        Controls c = On();
        c.highlight_saturation = 0;
        Stage less = GameStage(c);
        CHECK(Chroma(Apply(less, dim)) / Chroma(dim) == Approx(0.954f).epsilon(1e-2));
        CHECK(Chroma(Apply(less, lit)) / Chroma(lit) == Approx(0.3062f).epsilon(1e-2));
        CHECK(HueAngle(Apply(less, lit)) == Approx(HueAngle(lit)).margin(1e-3));
        c.highlight_saturation = 200;
        Stage more = GameStage(c);
        CHECK(Chroma(Apply(more, dim)) / Chroma(dim) == Approx(1.046f).epsilon(1e-2));
        CHECK(Chroma(Apply(more, lit)) / Chroma(lit) == Approx(1.6938f).epsilon(1e-2));
    }
    SECTION("blowout fades colour as brightness rises") {
        Controls c = On();
        c.blowout = 50;
        Stage half = GameStage(c);
        CHECK(Chroma(Apply(half, dim)) / Chroma(dim) == Approx(0.9783f).epsilon(1e-2));
        CHECK(Chroma(Apply(half, lit)) / Chroma(lit) == Approx(0.8915f).epsilon(1e-2));
        CHECK(HueAngle(Apply(half, lit)) == Approx(HueAngle(lit)).margin(1e-3));
        c.blowout = 100;
        const Color grey = Apply(GameStage(c), lit);
        CHECK(grey[0] == Approx(grey[1]).epsilon(1e-3));
        CHECK(grey[1] == Approx(grey[2]).epsilon(1e-3));
    }
    SECTION("the colour models come back where they started") {
        // A colour model and its inverse are exact in the reals; in single precision the result is
        // off by a share of the colour's LARGEST channel, not of each channel. So the margin is a
        // ten-thousandth of the largest channel.
        for (const Color& nits : Samples) {
            const Color in = Scale(nits, 1.0f / White);
            // ICtCp goes through the PQ curve: 4e-6 of the largest channel off at most here; with
            // RenoDX's own form of the curve 4e-5 (0.04 nits on the 5 of 5 / 60 / 900 nits).
            const Color through_ictcp = FromIctcp(ToIctcp(in));
            for (std::size_t i = 0; i < 3; ++i) {
                CHECK(std::abs(through_ictcp[i] - in[i]) <= 2e-5f * Largest(in));
            }
            const std::array<Color, 6> back{
                Bt709ToBt2020(Bt2020ToBt709(in)), ToBt709(FromBt709(in, SpaceAp1), SpaceAp1),
                FromOklab(ToOklab(in)),           FromIctcp(ToIctcp(in)),
                FromDtucs(ToDtucs(in)),           FromPerceptual(ToPerceptual(in, HueOklab), HueOklab),
            };
            const f32 margin = 1e-4f + 1e-4f * Largest(in);
            for (const Color& out : back) {
                for (std::size_t i = 0; i < 3; ++i) {
                    CHECK(out[i] == Approx(in[i]).epsilon(2e-3).margin(margin));
                }
            }
        }
        // The guarded way back gives the same colour for a colour inside the range.
        for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
            const Color in = Scale(Samples[0], 1.0f / White);
            const Color back = FromPerceptualSafe(ToPerceptual(in, processor), processor);
            for (std::size_t i = 0; i < 3; ++i) {
                CHECK(back[i] == Approx(in[i]).epsilon(2e-3).margin(2e-4));
            }
        }
    }
}

TEST_CASE("HDR tuning: the PQ curve inside ICtCp keeps single precision",
          "[video_core][hdr_tuning]") {
    // The curve itself, in doubles, at the float values.
    const auto encode = [](double v) {
        const double y = std::pow(v * 0.01, 0.1593017578125);
        return std::pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
    };
    const auto decode = [](double code) {
        const double e = std::pow(code, 1.0 / 78.84375);
        return std::pow((std::max)(e - 0.8359375, 0.0) / (18.8515625 - 18.6875 * e),
                        1.0 / 0.1593017578125) * 100.0;
    };
    // 0.01 to 10000 nits (the unit is 100 nits), 40,001 values.
    double worst_code = 0.0;
    double worst_back = 0.0;
    double worst_trip = 0.0;
    bool rising = true;
    f32 previous = 0.0f;
    for (int i = 0; i <= 40000; ++i) {
        const f32 v = static_cast<f32>(std::pow(10.0, -2.0 + 6.0 * i / 40000.0) / 100.0);
        const f32 code = PqEncode(v, 100.0f);
        const f32 back = PqDecode(code, 100.0f);
        worst_code = (std::max)(worst_code, std::abs(static_cast<double>(code) - encode(v)));
        worst_back = (std::max)(worst_back, std::abs(static_cast<double>(back) - decode(code)) / decode(code));
        worst_trip = (std::max)(worst_trip, std::abs(static_cast<double>(back) - v) / v);
        rising = rising && code >= previous;
        previous = code;
    }
    // A code, a brightness against its code's exact value, and a brightness after both ways:
    // 1.3e-7, 1.7e-6 and 2.8e-6 off in single precision; with RenoDX's own form of the curve
    // 1.2e-5, 3.6e-5 and 1.3e-4.
    CHECK(worst_code < 5e-7);
    CHECK(worst_back < 6e-6);
    CHECK(worst_trip < 1e-5);
    CHECK(rising);
    // The ends: black's code is c1 to the power m2 and decodes to nothing, 10000 nits is code 1.
    CHECK(PqEncode(0.0f, 100.0f) == Approx(7.3095590e-7).epsilon(1e-4));
    CHECK(PqDecode(0.0f, 100.0f) == 0.0f);
    CHECK(PqDecode(PqEncode(0.0f, 100.0f), 100.0f) == Approx(0.0).margin(1e-6));
    CHECK(PqEncode(100.0f, 100.0f) == Approx(1.0).epsilon(1e-6));
    CHECK(PqDecode(1.0f, 100.0f) == Approx(100.0).epsilon(1e-6));
    // No code decodes to less than the code under it: 4,000 neighbours from each of eight codes.
    bool never_falls = true;
    for (const f32 start : {0.2f, 0.43f, 0.5f, 0.6f, 0.685f, 0.75f, 0.9f, 0.99f}) {
        f32 code = start;
        f32 last = PqDecode(code, 100.0f);
        for (int n = 0; n < 4000; ++n) {
            code = std::nextafter(code, 2.0f);
            const f32 now = PqDecode(code, 100.0f);
            never_falls = never_falls && now >= last;
            last = now;
        }
    }
    CHECK(never_falls);
}

TEST_CASE("HDR tuning: every tone mapper gives what RenoDX's formulas give",
          "[video_core][hdr_tuning]") {
    for (const Reference& reference : References) {
        Controls c = On();
        c.tone_mapper = reference.mapper;
        c.scaling = reference.scaling;
        const Stage stage = GameStage(c);
        CAPTURE(reference.mapper, reference.scaling);
        const std::array<f32, 5> greys{10.0f, 45.0f, 250.0f, 550.0f, 1500.0f};
        for (std::size_t i = 0; i < greys.size(); ++i) {
            CHECK(GreyOut(stage, greys[i]) == Approx(reference.grey[i]).epsilon(1e-3).margin(1e-3));
        }
        const Color out = Apply(stage, {300.0f, 150.0f, 60.0f});
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(out[i] == Approx(reference.colour[i]).epsilon(1e-3).margin(1e-3));
        }
    }
}

TEST_CASE("HDR tuning: every tone mapper is finite, keeps black and never passes the peak",
          "[video_core][hdr_tuning]") {
    const std::array<f32, 9> levels{0.0f, 10.0f, 100.0f, 274.0f, 400.0f, 550.0f, 800.0f, 2000.0f, 10000.0f};
    for (u32 mapper = 1; mapper <= LastMapper; ++mapper) {
        for (const u32 scaling : {ScalingLuminance, ScalingPerChannel, ScalingMaxChannel}) {
            for (const bool raised : {false, true}) {
                Controls c = On();
                c.tone_mapper = mapper;
                c.scaling = scaling;
                if (raised) {
                    // As a user would who needs the tone mapper.
                    c.exposure = 150;
                    c.highlights = 150;
                    c.saturation = 150;
                }
                const Stage stage = GameStage(c);
                CAPTURE(mapper, scaling, raised);
                // Black stays black (to a thousandth of a nit: ACES has a darkest output of its
                // own, 0.0001 nits).
                const Color black = Apply(stage, Grey(0.0f));
                CHECK(Finite(black));
                CHECK(Largest(black) < 1e-3f);
                CHECK(Rising(stage));
                bool finite = true;
                f32 worst = 0.0f;
                f32 worst_wide = 0.0f;
                for (const f32 r : levels) {
                    for (const f32 g : levels) {
                        for (const f32 b : levels) {
                            const Color out = Apply(stage, {r, g, b});
                            finite = finite && Finite(out);
                            worst = (std::max)(worst, MaxChannel(out));
                            worst_wide = (std::max)(worst_wide, MaxChannel(Wide(out)));
                        }
                    }
                }
                CHECK(finite);
                // PsychoV fits into BT.2020's range itself; every other choice ends with our limit
                // in BT.709, which is the tighter one.
                if (mapper != Id(Mapper::PsychoV)) {
                    CHECK(worst <= Peak * 1.00001f);
                }
                // BT.2020, what an HDR10 frame holds: each channel is a weighted mean of the
                // BT.709 ones.
                CHECK(worst_wide <= Peak * 1.0001f);
            }
        }
    }
}

TEST_CASE("HDR tuning: RenoDRT with the curve RenoDX's template uses", "[video_core][hdr_tuning]") {
    Controls c = On();
    c.tone_mapper = Id(Mapper::RenoDrt);
    const Stage neutral = GameStage(c);
    CHECK(GradesItself(MapperOf(neutral.params.flags)));
    // The Daniele curve bends the whole picture and approaches the peak.
    CHECK(GreyOut(neutral, MidGreyNits) == Approx(44.9563f).epsilon(1e-3));
    CHECK(GreyOut(neutral, 250000.0f) > 500.0f);
    CHECK(GreyOut(neutral, 250000.0f) <= Peak * 1.00001f);
    // The curve itself: nothing in, nothing out; with no toe (flare 0) a value far too small for
    // its square to be a float still comes out as a number (RenoDX's ts * ts / (ts + 0) is 0 / 0
    // there).
    CHECK(Daniele(0.0f, PeakValue * 100.0f, 1.0f, MidGrey, 18.0f, 0.0f) == 0.0f);
    const f32 smallest = Daniele(1e-30f, PeakValue * 100.0f, 2.0f, MidGrey, 18.0f, 0.0f);
    CHECK(Finite(smallest));
    CHECK(smallest >= 0.0f);
    c.contrast = 200;
    CHECK(Finite(Apply(GameStage(c), Grey(1e-30f))));
    // Darktable UCS: saturation 150 % on 125 / 100 / 100 nits really changes the colour.
    c = On();
    c.tone_mapper = Id(Mapper::RenoDrt);
    c.hue_processor = HueDtucs;
    const Color plain = Apply(GameStage(c), {125.0f, 100.0f, 100.0f});
    c.saturation = 150;
    const Color vivid = Apply(GameStage(c), {125.0f, 100.0f, 100.0f});
    CHECK(plain[0] == Approx(112.698f).epsilon(2e-3));
    CHECK(vivid[0] == Approx(121.760f).epsilon(2e-3));
    CHECK(vivid[1] == Approx(87.704f).epsilon(2e-3));
    // ... and a strong setting ends at the edge of the range: blue stays blue (it turned yellow
    // from 160 % on).
    for (const u32 percent : {159U, 160U, 200U}) {
        c.saturation = percent;
        const Color blue = Apply(GameStage(c), {0.0f, 0.0f, 250.0f});
        CAPTURE(percent);
        CHECK(Finite(blue));
        CHECK(blue[2] == Approx(310.797f).epsilon(2e-3));
        CHECK(blue[0] < 1.0f);
        CHECK(blue[1] < 1.0f);
    }
    // Saturation one percent up or down moves a very bright BT.2020 blue by less than 3 nits
    // (largest channel, ICtCp: it fell by 152 nits from 100 to 101 %).
    c = On();
    c.tone_mapper = Id(Mapper::RenoDrt);
    c.scaling = ScalingMaxChannel;
    c.hue_processor = HueIctcp;
    const Color blue2020 = From2020({0.0f, 0.0f, 10000.0f});
    std::array<Color, 3> saturation_samples{};
    for (const u32 k : {0U, 1U, 2U}) {
        c.saturation = 99 + k;
        saturation_samples[k] = Apply(GameStage(c), blue2020);
    }
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(std::abs(saturation_samples[0][i] - saturation_samples[1][i]) < 3.0f);
        CHECK(std::abs(saturation_samples[1][i] - saturation_samples[2][i]) < 3.0f);
    }
}

TEST_CASE("HDR tuning: PsychoV as RenoDX's Ocarina of Time mod calls it",
          "[video_core][hdr_tuning]") {
    Controls c = On();
    c.tone_mapper = Id(Mapper::PsychoV);
    const Stage neutral = GameStage(c);
    CHECK(GradesItself(MapperOf(neutral.params.flags)));
    // The adaptation grey stays where it is; the response approaches the peak and never reaches
    // it; a picture that already ends at the peak is bent (550 nits come out at 317).
    CHECK(GreyOut(neutral, MidGreyNits) == Approx(MidGreyNits).epsilon(1e-4));
    CHECK(GreyOut(neutral, Peak) == Approx(317.075f).epsilon(1e-3));
    CHECK(GreyOut(neutral, 250000.0f) == Approx(549.485f).epsilon(1e-3));
    CHECK(GreyOut(neutral, 250000.0f) <= Peak);
    // A colour outside BT.709 comes back with a negative BT.709 channel: it is inside BT.2020.
    const Color blue = Apply(neutral, {0.0f, 0.0f, 500.0f});
    CHECK(blue[0] == Approx(-5.41f).margin(0.05));
    CHECK(blue[2] == Approx(320.382f).epsilon(1e-3));
    const Color wide = Wide(blue);
    CHECK(wide[0] >= -1e-3f);
    CHECK(wide[1] >= -1e-3f);
    // The sliders go into the model itself: exposure moves the output grey, saturation is its
    // purity scale, highlights, shadows and contrast are its own.
    c.exposure = 120;
    c.highlights = 130;
    c.shadows = 80;
    c.contrast = 120;
    c.saturation = 90;
    const Color graded = Apply(GameStage(c), {300.0f, 150.0f, 60.0f});
    CHECK(graded[0] == Approx(400.674f).epsilon(1e-3));
    CHECK(graded[1] == Approx(269.831f).epsilon(1e-3));
    CHECK(graded[2] == Approx(176.191f).epsilon(1e-3));
    c = On();
    c.tone_mapper = Id(Mapper::PsychoV);
    c.saturation = 150;
    const Color vivid = Apply(GameStage(c), {300.0f, 150.0f, 60.0f});
    CHECK(vivid[0] == Approx(299.865f).epsilon(1e-3));
    CHECK(vivid[2] == Approx(5.557f).epsilon(2e-2));
    // The pieces: the mean of equal parts is exact, and a grey has no colour part to fit.
    CHECK(P35Mean({0.3f, 0.3f, 0.3f}) == 0.3f);
    const Color grey = PsychoV35(neutral.params, {1.0f, 1.0f, 1.0f}, PeakValue);
    CHECK(grey[0] == Approx(grey[1]).epsilon(1e-4));
    CHECK(grey[1] == Approx(grey[2]).epsilon(1e-4));

    SECTION("a colour with three positive cone signals is not touched by the guard") {
        // The guard is a floor at 0 on the cone signals. For a colour inside the cone space,
        // the wide ones of BT.2020 included, the floor gives the same bits, so the result is
        // RenoDX's own: compared here with its unguarded function (the port in doubles).
        for (const WideReference& reference : PsychoVWide) {
            const Color in = From2020(reference.in);
            const Color lms = Mul(P35Bt709ToLms, Scale(in, 1.0f / White));
            CAPTURE(reference.in[0], reference.in[1], reference.in[2]);
            CHECK(Lowest(lms) > 0.0f);
            CHECK(SameBits(ClampFloor(lms), lms));
            CHECK(SameBits(IntoBt2020(Scale(in, 1.0f / White)), Scale(in, 1.0f / White)));
            const Color out = Wide(Apply(neutral, in));
            for (std::size_t i = 0; i < 3; ++i) {
                CHECK(out[i] == Approx(reference.out[i]).epsilon(1e-3).margin(0.02));
            }
        }
        // BT.2020 green of 400 nits by name.
        const Color green = Wide(Apply(neutral, From2020({0.0f, 400.0f, 0.0f})));
        CHECK(green[0] == Approx(33.16f).epsilon(1e-3));
        CHECK(green[1] == Approx(297.52f).epsilon(1e-4));
        CHECK(green[2] == Approx(0.87f).margin(0.01));
    }
    SECTION("a colour with a negative cone signal counts as having none there") {
        // RenoDX takes the logarithm of every cone signal and says itself that a negative one
        // fails there.
        const std::array<Color, 5> outside{{
            {50.0f, -10.0f, 20.0f},
            {50.0f, 20.0f, -10.0f},
            {10.0f, 10.0f, -50.0f},
            {-80.0f, -80.0f, -80.0f},
            {0x1p-20f * 80.0f, 0.0f, -0x1p-20f * 80.0f}, // scRGB 2^-20 / 0 / -2^-20
        }};
        for (const Color& in : outside) {
            const Color out = Apply(neutral, in);
            CAPTURE(in[0], in[1], in[2]);
            CHECK(Finite(out));
            CHECK(MaxChannel(Wide(out)) <= Peak);
            CHECK(Largest(out) <= Largest(in) * 1.01f + 1e-3f);
        }
        const Color black = Apply(neutral, {-80.0f, -80.0f, -80.0f});
        CHECK(Largest(black) == 0.0f);
    }
    SECTION("the response for a very bright grey") {
        // For compression 1 the deficit is the logistic tail in every one of RenoDX's three
        // forms; in a float its middle forms take the logarithm of 0 from a latent of 18 on.
        f32 log_u{};
        f32 log_deficit{};
        P35ResponseLogs(18.103f, 0.5f, 1.0f, log_u, log_deficit);
        CHECK(Finite(log_u));
        CHECK(Finite(log_deficit));
        CHECK(log_u == Approx(0.0f).margin(1e-6));
        CHECK(log_deficit == Approx(-18.103f).epsilon(1e-5));
        P35ResponseLogs(60.0f, 0.07f, 1.08f, log_u, log_deficit);
        CHECK(Finite(log_deficit));
        P35ResponseLogs(-30.0f, 0.07f, 1.08f, log_u, log_deficit);
        CHECK(Finite(log_u));
        CHECK(log_deficit == Approx(0.0f).margin(1e-6));
        // A grey of 5000 nits with contrast and highlights at 200 %.
        c = On();
        c.tone_mapper = Id(Mapper::PsychoV);
        c.contrast = 200;
        c.highlights = 200;
        const Color out = Apply(GameStage(c), Grey(5000.0f));
        CHECK(Finite(out));
        CHECK(out[0] == Approx(Peak).epsilon(1e-4));
        CHECK(MaxChannel(out) <= Peak * 1.00001f);
    }
    SECTION("signals too small for a float to divide by") {
        // A red of 1e-14 nits with exposure, contrast and saturation at 200 %: the colour part
        // left is 4e-40 of the peak.
        c = On();
        c.tone_mapper = Id(Mapper::PsychoV);
        c.exposure = 200;
        c.contrast = 200;
        c.saturation = 200;
        const Color faint = Apply(GameStage(c), {1e-14f, 0.0f, 0.0f});
        CHECK(Finite(faint));
        CHECK(Largest(faint) < 1e-6f);
        // The smallest floats there are, with reference white 1 nit so that they stay what they
        // are: black, not the peak.
        for (const f32 nits : {std::numeric_limits<f32>::denorm_min(),
                               std::numeric_limits<f32>::min() / 8192.0f,
                               std::numeric_limits<f32>::min(), 1e-35f, 1e-30f}) {
            for (const u32 percent : {50U, 100U, 200U}) {
                c = On();
                c.tone_mapper = Id(Mapper::PsychoV);
                c.contrast = percent;
                c.shadows = percent;
                const Stage stage = StageFor(c, false, 1.0f, 1000.0f);
                CAPTURE(nits, percent);
                for (const Color& in : {Grey(nits), Color{nits, 0.0f, 0.0f}, Color{0.0f, nits, -nits}}) {
                    const Color out = Apply(stage, in);
                    CHECK(Finite(out));
                    CHECK(Largest(out) < 1e-3f);
                }
            }
        }
    }
}

TEST_CASE("HDR tuning: ACES as RenoDX's ApplyACES", "[video_core][hdr_tuning]") {
    Controls c = On();
    c.tone_mapper = Id(Mapper::Aces);
    const Stage neutral = GameStage(c);
    CHECK_FALSE(GradesItself(MapperOf(neutral.params.flags)));
    // Mid-grey stays; the film contrast raises reference white; the top reaches the peak; the
    // darkest output is ACES's own 0.0001 nits.
    CHECK(GreyOut(neutral, MidGreyNits) == Approx(MidGreyNits).epsilon(1e-4));
    CHECK(GreyOut(neutral, White) == Approx(273.062f).epsilon(1e-3));
    CHECK(GreyOut(neutral, Peak) == Approx(397.277f).epsilon(1e-3));
    CHECK(GreyOut(neutral, 250000.0f) == Approx(Peak).epsilon(1e-4));
    CHECK(GreyOut(neutral, 0.0f) == Approx(1e-4f).epsilon(1e-2));
    const Color red = Apply(neutral, {500.0f, 0.0f, 0.0f});
    CHECK(red[0] == Approx(440.616f).epsilon(1e-3));
    CHECK(red[1] == Approx(13.379f).epsilon(1e-2));
    CHECK(red[2] == Approx(3.008f).epsilon(2e-2));
    // Our sliders run before it.
    c.exposure = 150;
    c.saturation = 150;
    const Color raised = Apply(GameStage(c), {300.0f, 150.0f, 60.0f});
    CHECK(raised[0] == Approx(420.879f).epsilon(1e-3));
    CHECK(raised[1] == Approx(244.102f).epsilon(1e-3));
    CHECK(raised[2] == Approx(40.167f).epsilon(1e-2));

    // The pieces. The spline for this peak: darkest and brightest output in nits, mid-grey at
    // 4.8 nits of ACES's own 48-nit scale.
    const AcesOdtConfig config = AcesCreateOdtConfig(0.0001f / White / 1.8f * 48.0f, PeakValue / 1.8f * 48.0f);
    CHECK(config.y_min[0] == Approx(-5.260177f).epsilon(1e-4));
    CHECK(config.y_max[0] == Approx(1.342080f).epsilon(1e-4));
    CHECK(config.coefs_low[2] == Approx(-3.954393f).epsilon(1e-4));
    CHECK(config.coefs_high[2] == Approx(1.649213f).epsilon(1e-4));
    CHECK(AcesSsts(0.18f, config) == Approx(4.8f).epsilon(1e-4));
    CHECK(AcesSsts(1.0f, config) == Approx(29.12658f).epsilon(1e-3));
    CHECK(AcesSsts(1000.0f, config) == Approx(58.66667f).epsilon(1e-4));
    CHECK(AcesSsts(0.0f, config) == Approx(1.0666667e-5f).epsilon(1e-3));
    // The reference gamut compression leaves colours well inside AP1 alone and brings a
    // negative channel back above 0.
    const Color in_gamut = AcesGamutCompress({1.0f, 0.5f, 0.3f});
    CHECK(in_gamut[1] == Approx(0.5f).epsilon(1e-6));
    CHECK(in_gamut[2] == Approx(0.3f).epsilon(1e-6));
    const Color compressed = AcesGamutCompress({1.0f, -0.2f, 0.1f});
    CHECK(compressed[1] == Approx(0.010919f).epsilon(1e-2));
    CHECK(compressed[2] == Approx(0.101406f).epsilon(1e-3));
    CHECK(AcesGamutCompressChannel(1.264f, 1.264f, 0.803f) == Approx(1.0f).epsilon(1e-4));
    // As RenoDX: a colour whose largest channel is 0 has no achromatic value and comes out black.
    CHECK(SameBits(AcesGamutCompress({0.0f, -1.0f, -2.0f}), Color{}));
    CHECK(SameBits(AcesGamutCompress({0.0f, 0.0f, 0.0f}), Color{}));
    // The reference rendering transform keeps a grey and dims a saturated red (its red modifier
    // and global desaturation).
    const Color rrt_grey = AcesRrt({0.18f, 0.18f, 0.18f});
    CHECK(rrt_grey[0] == Approx(0.18f).epsilon(1e-4));
    CHECK(rrt_grey[2] == Approx(0.18f).epsilon(1e-4));
    const Color rrt_red = AcesRrt({0.5f, 0.1f, 0.05f});
    CHECK(rrt_red[0] == Approx(0.570631f).epsilon(1e-3));
    CHECK(rrt_red[1] == Approx(0.085395f).epsilon(1e-3));
    CHECK(rrt_red[2] == Approx(0.059364f).epsilon(1e-3));
    // A colour whose squares do not fit a float: its chroma is taken on the colour over its
    // largest channel.
    CHECK(Finite(AcesRrt({1e25f, 3e24f, 1e20f})));
    // Reference white 80, a red of 65504 scRGB units, exposure, contrast and highlights at 200 %.
    c = On();
    c.tone_mapper = Id(Mapper::Aces);
    c.exposure = 200;
    c.contrast = 200;
    c.highlights = 200;
    const Color brightest = Apply(StageFor(c, false, 80.0f, Peak), {65504.0f * 80.0f, 0.0f, 0.0f});
    CHECK(Finite(brightest));
    CHECK(MaxChannel(brightest) <= Peak * 1.00001f);
    // scRGB -16.046875 / -3.06640625 / 0.7666015625 at reference white 80.
    c = On();
    c.tone_mapper = Id(Mapper::Aces);
    const Color negative = Apply(StageFor(c, false, 80.0f, Peak),
                                 {-16.046875f * 80.0f, -3.06640625f * 80.0f, 0.7666015625f * 80.0f});
    CHECK(Finite(negative));
    CHECK(MaxChannel(negative) <= Peak * 1.00001f);
}

TEST_CASE("HDR tuning: Roll off leaves a picture alone that ends at the peak",
          "[video_core][hdr_tuning]") {
    Controls c = On();
    c.tone_mapper = Id(Mapper::RollOff);
    c.hue_correction = 0;
    const Stage stage = GameStage(c);
    // With nothing raised the automatic white clip is the peak, and the roll-off is then the
    // identity up to it.
    CHECK(stage.params.white_clip == Approx(Peak));
    for (const f32 nits : {0.5f, 10.0f, 45.0f, 250.0f, 400.0f, 549.0f}) {
        CHECK(GreyOut(stage, nits) == Approx(nits).epsilon(1e-3));
    }
    const Color in{300.0f, 150.0f, 60.0f};
    const Color out = Apply(stage, in);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(out[i] == Approx(in[i]).epsilon(1e-3));
    }
    // Exposure 150 %: what ended at the peak ends at 825 nits and lands on the peak again.
    c.exposure = 150;
    const Stage raised = GameStage(c);
    CHECK(raised.params.white_clip == Approx(825.0f).epsilon(1e-3));
    CHECK(GreyOut(raised, Peak) == Approx(Peak).epsilon(3e-3));
    CHECK(GreyOut(raised, 100.0f) > 100.0f);
}

TEST_CASE("HDR tuning: the automatic white clip follows the controls", "[video_core][hdr_tuning]") {
    Controls c = On();
    c.tone_mapper = Id(Mapper::RollOff);
    c.highlights = 150;
    const Stage lifted = GameStage(c);
    CHECK(lifted.params.white_clip == Approx(1922.816f).epsilon(1e-3));
    CHECK(GreyOut(lifted, Peak) == Approx(Peak).epsilon(1e-3));
    CHECK(GreyOut(lifted, 400.0f) == Approx(506.249f).epsilon(1e-3));
    CHECK(Rising(lifted));
    // Controls that dim: never under the peak, so no curve stretches.
    c.highlights = 50;
    CHECK(GameStage(c).params.white_clip == Approx(Peak));
    // RenoDRT grades itself: it gets the peak times the exposure.
    c = On();
    c.tone_mapper = Id(Mapper::RenoDrt);
    c.exposure = 150;
    c.highlights = 150;
    CHECK(GameStage(c).params.white_clip == Approx(825.0f).epsilon(1e-3));
    // An SDR layer ends at reference white; the stretch takes that to the peak.
    c = On();
    c.tone_mapper = Id(Mapper::RollOff);
    c.sdr_boost = 100;
    c.exposure = 150;
    CHECK(SdrStage(c).params.white_clip == Approx(825.0f).epsilon(1e-3));
    c.sdr_boost = 0;
    CHECK(SdrStage(c).params.white_clip == Approx(Peak)); // 375 nits, under the peak
    // A value the user set stays; Off and Clip at peak have no white clip.
    c.white_clip = 3000;
    CHECK(SdrStage(c).params.white_clip == 3000.0f);
    c.white_clip = 0;
    c.tone_mapper = Id(Mapper::Clip);
    CHECK(GameStage(c).params.white_clip == 0.0f);
}

TEST_CASE("HDR tuning: our roll-off", "[video_core][hdr_tuning]") {
    Controls c = On();
    c.tone_mapper = Id(Mapper::RollOff);
    const Stage stage = GameStage(c);
    // Up to half the peak nothing changes.
    for (const f32 r : {0.0f, 10.0f, 100.0f, 274.0f}) {
        const Color in{r, 100.0f, 50.0f};
        const Color out = Apply(stage, in);
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(out[i] == Approx(in[i]).epsilon(1e-5));
        }
    }
    // The curve itself, in units of reference white: a white clip of 4 (1000 nits).
    const f32 clip = 1000.0f / White;
    CHECK(RollOff(clip, PeakValue, clip) == PeakValue);
    CHECK(RollOff(20.0f, PeakValue, clip) == PeakValue);
    CHECK(RollOff(400.0f / White, PeakValue, clip) * White == Approx(366.558f).epsilon(1e-4));
    // No jump at the knee (half the peak).
    CHECK(RollOff(275.5f / White, PeakValue, clip) * White == Approx(275.4992f).epsilon(1e-5));
    // A white clip at the peak: the identity.
    CHECK(RollOff(1.9f, PeakValue, PeakValue) == Approx(1.9f).epsilon(1e-5));

    // By brightness: hue and saturation stay while no channel would pass the peak.
    c.white_clip = 1000;
    const Stage clipped = GameStage(c);
    const Color in{700.0f, 650.0f, 600.0f};
    const Color out = Apply(clipped, in);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(out[i] / in[i] == Approx(0.71056f).epsilon(1e-3));
    }
    // A channel that would pass it comes back by fading towards grey: the brightness stays.
    const Color blue = Apply(stage, {0.0f, 0.0f, 5000.0f});
    CHECK(blue[2] == Approx(Peak));
    CHECK(blue[0] == Approx(346.253f).epsilon(1e-3));
    CHECK(Luminance(blue) == Approx(360.962f).epsilon(1e-3));

    // Clip at peak.
    c = On();
    c.tone_mapper = Id(Mapper::Clip);
    const Stage clip_stage = GameStage(c);
    CHECK(GreyOut(clip_stage, 549.0f) == Approx(549.0f));
    CHECK(GreyOut(clip_stage, 3000.0f) == Approx(Peak));
}

TEST_CASE("HDR tuning: each colour channel through a curve", "[video_core][hdr_tuning]") {
    // A channel under 0 (a colour outside BT.709) follows the most compressed channel, so the
    // rule has no seam at 0: scRGB 25 / 0 / 0 and 25 / -2^-24 / 0 give the same colour (the two
    // went through different paths before, and the hue flipped between them).
    for (const Mapper mapper : {Mapper::Clip, Mapper::RollOff}) {
        for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
            for (const u32 strength : {0U, 100U}) {
                Controls c = On();
                c.tone_mapper = Id(mapper);
                c.scaling = ScalingPerChannel;
                c.hue_processor = processor;
                c.hue_correction = strength;
                const Stage stage = GameStage(c);
                const Color at_zero = Apply(stage, {25.0f * 80.0f, 0.0f, 0.0f});
                const Color under = Apply(stage, {25.0f * 80.0f, -0x1p-24f * 80.0f, 0.0f});
                CAPTURE(Id(mapper), processor, strength);
                CHECK(Finite(at_zero));
                CHECK(Apart(at_zero, under) <= 1.0f);
            }
        }
    }
    // The curve on the channels directly.
    const Color clipped = ApplyPlainCurve(Id(Mapper::Clip), ScalingPerChannel, {8.0f, 1.0f, -0.5f}, PeakValue, PeakValue);
    CHECK(clipped[0] == PeakValue);
    CHECK(clipped[1] == 1.0f);
    CHECK(clipped[2] == Approx(-0.5f * PeakValue / 8.0f));
    const Color inside = ApplyPlainCurve(Id(Mapper::Clip), ScalingPerChannel, {1.0f, 0.5f, -0.5f}, PeakValue, PeakValue);
    CHECK(SameBits(inside, Color{1.0f, 0.5f, -0.5f}));
}

TEST_CASE("HDR tuning: hue correction brings the colour tone back in every hue processor",
          "[video_core][hdr_tuning]") {
    const Color in{900.0f, 500.0f, 300.0f};
    Controls c = On();
    c.tone_mapper = Id(Mapper::RollOff);
    c.white_clip = 2200;
    c.scaling = ScalingPerChannel;
    c.hue_correction = 0;
    const Color drifted = Apply(GameStage(c), in);
    // Per channel alone: orange drifts towards yellow.
    const f32 drift = std::abs(HueAngle(drifted) - HueAngle(in));
    CHECK(drift > 0.2f);
    c.hue_correction = 100;
    for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
        c.hue_processor = processor;
        const Color kept = Apply(GameStage(c), in);
        CAPTURE(processor);
        CHECK(Finite(kept));
        // Measured in Oklab whatever the processor: each brings most of the drift back.
        CHECK(std::abs(HueAngle(kept) - HueAngle(in)) < drift * 0.35f);
    }
    // In Oklab itself the hue is the input's and the colour strength the per-channel result's.
    c.hue_processor = HueOklab;
    const Color kept = Apply(GameStage(c), in);
    CHECK(HueAngle(kept) == Approx(HueAngle(in)).margin(2e-3));
    CHECK(Chroma(kept) == Approx(Chroma(drifted)).epsilon(1e-3));
    // RenoDX's function directly: strength 0 changes nothing.
    CHECK(SameBits(CorrectHue(drifted, in, 0.0f, HueIctcp), drifted));

    SECTION("a very bright BT.2020 red stays red") {
        // The two neighbouring 10-bit PQ codes 792 and 793 (1227.61 and 1238.66 nits): with each
        // colour channel, darktable UCS and hue correction 100 % the first came out white and
        // the second green.
        const std::array<f32, 2> codes{1227.6125f, 1238.6603f};
        for (const Mapper mapper : {Mapper::Clip, Mapper::RollOff}) {
            for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
                Controls red = On();
                red.tone_mapper = Id(mapper);
                red.scaling = ScalingPerChannel;
                red.hue_processor = processor;
                red.hue_correction = 100;
                const Stage stage = GameStage(red);
                std::array<Color, 2> out{};
                for (std::size_t k = 0; k < 2; ++k) {
                    out[k] = Wide(Apply(stage, From2020({codes[k], 0.0f, 0.0f})));
                    CAPTURE(Id(mapper), processor, codes[k]);
                    CHECK(Finite(out[k]));
                    CHECK(out[k][0] > 300.0f);
                    CHECK(std::abs(out[k][1]) < 0.02f * out[k][0]);
                    CHECK(std::abs(out[k][2]) < 0.02f * out[k][0]);
                }
                for (std::size_t i = 0; i < 3; ++i) {
                    CHECK(std::abs(out[0][i] - out[1][i]) < 1.0f);
                }
            }
        }
    }
    SECTION("colours darktable UCS has no place for") {
        Controls dt = On();
        dt.tone_mapper = Id(Mapper::Clip);
        dt.scaling = ScalingPerChannel;
        dt.hue_processor = HueDtucs;
        const Stage stage = GameStage(dt);
        // No lightness: both colour vectors are 0 and there is no angle to take.
        CHECK(Finite(Apply(stage, {-80.0f, 0.0f, 0.0f})));
        // The colour whose homogeneous divisor is 0.
        const Color pole{-0.625f * White, -0.25f * White, 1.7543312311172485f * White};
        CHECK(Finite(Apply(stage, pole)));
        CHECK(Finite(ToDtucs({-0.625f, -0.25f, 1.7543312311172485f})));
        CHECK(Finite(FromDtucs({1.0f, 0.3f, -0.2f})));
        CHECK(Finite(FromDtucs({1.0f, 5.0f, 5.0f})));
        CHECK(Finite(CorrectHue({0.0f, 0.0f, 0.0f}, {1.0f, 0.5f, 0.2f}, 1.0f, HueDtucs)));
        CHECK(Finite(CorrectHue({1.0f, 0.5f, 0.2f}, {0.0f, 0.0f, 0.0f}, 1.0f, HueDtucs)));
    }
    SECTION("ICtCp beyond the pole of PQ") {
        // PQ's decode has a pole at 1.992; the way back from ICtCp is held inside 0..1.
        Controls ic = On();
        ic.tone_mapper = Id(Mapper::RenoDrt);
        ic.hue_processor = HueIctcp;
        ic.saturation = 200;
        ic.highlight_saturation = 200;
        const Color luminance = Apply(GameStage(ic), {0.0f, -550.0f, 2000.0f});
        CHECK(Finite(luminance));
        CHECK(MaxChannel(luminance) <= Peak * 1.00001f);
        ic.scaling = ScalingMaxChannel;
        const Color largest = Apply(GameStage(ic), {-2000.0f, 550.0f, 2000.0f});
        CHECK(Finite(largest));
        CHECK(MaxChannel(largest) <= Peak * 1.00001f);
        CHECK(Finite(FromIctcp({0.9f, 0.5f, -0.5f})));
        CHECK(Finite(FromIctcp({2.0f, 0.0f, 0.0f})));
    }
}

TEST_CASE("HDR tuning: an SDR picture stretched into HDR", "[video_core][hdr_tuning]") {
    for (const u32 method : {1U, 2U}) {
        Controls c = On();
        c.sdr_to_hdr = method;
        c.sdr_boost = 100;
        const Stage full = SdrStage(c);
        CAPTURE(method);
        // White lands on the peak, black stays, it rises all the way and stays under the peak.
        CHECK(GreyOut(full, White) == Approx(Peak).epsilon(1e-3));
        CHECK(GreyOut(full, 0.0f) == 0.0f);
        f32 last = -1.0f;
        bool rising = true;
        for (f32 nits = 0.0f; nits <= White; nits += 1.0f) {
            const f32 out = GreyOut(full, nits);
            rising = rising && out >= last;
            last = out;
        }
        CHECK(rising);
        for (const f32 r : {0.0f, 100.0f, White}) {
            for (const f32 g : {0.0f, 100.0f, White}) {
                for (const f32 b : {0.0f, 100.0f, White}) {
                    CHECK(MaxChannel(Apply(full, {r, g, b})) <= Peak * 1.0001f);
                }
            }
        }
        c.sdr_boost = 50;
        CHECK(GreyOut(SdrStage(c), White) == Approx(400.0f).epsilon(1e-3));
    }
    Controls c = On();
    c.sdr_boost = 100;
    // RenoDX's inverse Neutwo leaves dark and middle tones nearly alone.
    const Stage neutwo = SdrStage(c);
    CHECK(GreyOut(neutwo, 2.5f) == Approx(2.5001f).epsilon(1e-3));
    CHECK(GreyOut(neutwo, MidGreyNits) == Approx(45.59f).epsilon(1e-3));
    CHECK(GreyOut(neutwo, 125.0f) == Approx(139.610f).epsilon(1e-4));
    CHECK(InverseNeutwoUnit(0.5f, PeakValue) == Approx(0.55844f).epsilon(1e-4));
    // BT.2446 method A also lifts the middle tones.
    c.sdr_to_hdr = 2;
    CHECK(GreyOut(SdrStage(c), MidGreyNits) == Approx(59.057f).epsilon(1e-2));
    // A game's own HDR picture is not touched by it.
    CHECK(MakeParams(c, true, false, true).flags == 0);

    SECTION("inverse Neutwo for a very large stretch") {
        // RenoDX's clip^2 - x^2 * (clip^2 - 1) rounds to 0 in a float for a stretch of 10000
        // times at x = 1 and divides by its root. Written as clip^2 * (1 - x^2) + x^2 it is 1.
        CHECK(InverseNeutwoUnit(1.0f, 10000.0f) == Approx(10000.0f).epsilon(1e-5));
        CHECK(InverseNeutwoUnit(1.0f, 100.0f) == Approx(100.0f).epsilon(1e-5));
        CHECK(InverseNeutwoUnit(0.0f, 10000.0f) == 0.0f);
        CHECK(Finite(InverseNeutwoUnit(std::nextafter(1.0f, 0.0f), 10000.0f)));
        // Reference white 1 nit, peak 10000 nits, full strength, at white.
        Controls stretch = On();
        stretch.sdr_boost = 100;
        const Stage stage = StageFor(stretch, true, 1.0f, 10000.0f);
        const Color out = Apply(stage, Grey(1.0f));
        CHECK(Finite(out));
        CHECK(MaxChannel(out) > 1.0f);
        CHECK(MaxChannel(out) <= 10000.0f * 1.0001f);
    }
    SECTION("BT.2446 method A rises across its two joins") {
        // The standard's three pieces do not quite meet where it joins them, and RenoDX's choice
        // between them lets the brightness fall there: at reference white 250 and peak 550 a
        // grey of 75.648 nits came out at 100.768 nits, the grey just under it at 101.119. Here
        // the middle piece is held between the joins, so the curve is level there and never
        // falls; this is the one place the method differs from RenoDX.
        Controls bt = On();
        bt.sdr_to_hdr = 2;
        bt.sdr_boost = 100;
        const Stage named = SdrStage(bt);
        CHECK(GreyOut(named, 75.64f) == Approx(101.1078f).epsilon(1e-4));
        CHECK(GreyOut(named, 75.66f) == Approx(101.1190f).epsilon(1e-4));
        CHECK(GreyOut(named, 75.66f) >= GreyOut(named, 75.64f));
        for (const f32 white : {80.0f, 100.0f, 203.0f, 250.0f, 400.0f}) {
            for (const u32 strength : {1U, 25U, 50U, 75U, 100U}) {
                for (const f32 peak : {550.0f, 1000.0f, 4000.0f}) {
                    bt.sdr_boost = strength;
                    const Stage stage = StageFor(bt, true, white, peak);
                    bool rising = true;
                    // Level stretches may differ by the rounding of a float (two hundred-
                    // thousandths); RenoDX's fall was 3.5 thousandths.
                    const auto ramp = [&](f32 from, f32 to, int steps) {
                        f32 last = -1.0f;
                        for (int i = 0; i <= steps; ++i) {
                            const f32 nits = from + (to - from) * static_cast<f32>(i) / static_cast<f32>(steps);
                            if (nits > white) {
                                break;
                            }
                            const f32 out = GreyOut(stage, nits);
                            rising = rising && out >= last - (2e-5f * last + 1e-6f);
                            last = (std::max)(last, out);
                        }
                    };
                    ramp(0.0f, white, 4000);
                    for (const f32 y_c : {0.7399f * 1.0770f, 0.99545f}) {
                        const f32 centre = JoinGrey(white, y_c);
                        ramp(centre * 0.999f, centre * 1.001f, 2000);
                    }
                    CAPTURE(white, strength, peak);
                    CHECK(rising);
                    CHECK(LargestStep(stage, Grey(0.0f), Grey(white)) <= 1.0f);
                }
            }
        }
    }
}

TEST_CASE("HDR tuning: gamma correction darkens the dark tones", "[video_core][hdr_tuning]") {
    for (const u32 gamma : {0U, 1U, 2U}) {
        CHECK(DecodeSdr(0.0f, gamma) == 0.0f);
        CHECK(DecodeSdr(1.0f, gamma) == Approx(1.0f));
    }
    CHECK(DecodeSdr(0.5f, 0) == Approx(0.21404f).epsilon(1e-3));
    CHECK(DecodeSdr(0.5f, 1) == Approx(0.21764f).epsilon(1e-3));
    CHECK(DecodeSdr(0.5f, 2) == Approx(0.18946f).epsilon(1e-3));
    CHECK(DecodeSdr(0.1f, 1) < DecodeSdr(0.1f, 0) * 0.7f);
    CHECK(DecodeSdr(0.1f, 2) < DecodeSdr(0.1f, 1) * 0.7f);
    // Gamma correction alone is in the decode, not in the stage: a finite colour passes bit for
    // bit, and a colour that is not a number is still made one.
    Controls gamma = On();
    gamma.gamma = 2;
    const Params only_gamma = MakeParams(gamma, true, true, true);
    CHECK(only_gamma.flags == 2U << GammaShift);
    CHECK_FALSE(Tuning(only_gamma.flags));
    const Stage stage{only_gamma, White, Peak};
    CHECK(SameBits(Apply(stage, Samples[0]), Samples[0]));
    const Color mended = Apply(stage, {std::numeric_limits<f32>::quiet_NaN(), 7.0f, 3.0f});
    CHECK(SameBits(mended, Color{0.0f, 7.0f, 3.0f}));
    CHECK(SanitizeAlpha(only_gamma.flags, std::numeric_limits<f32>::quiet_NaN()) == 0.0f);
}

TEST_CASE("HDR tuning: an SDR picture from its coded values, each gamma correction and stretch",
          "[video_core][hdr_tuning]") {
    // An SDR layer end to end, as the shader takes it: the coded value through the gamma choice
    // into units of reference white, then the stage. The numbers are a port of the formulas in
    // double precision.
    const auto from_coded = [](const Color& coded, u32 gamma) {
        return Color{DecodeSdr(coded[0], gamma) * White, DecodeSdr(coded[1], gamma) * White,
                     DecodeSdr(coded[2], gamma) * White};
    };
    struct Expected {
        u32 gamma;
        u32 method;
        Color colour; ///< coded 0.8 / 0.5 / 0.2 at exposure 120 % and saturation 130 %
        f32 grey;     ///< coded 0.5 with neutral sliders
    };
    const std::array<Expected, 6> expected{{
        {0, 1, {219.3819f, 56.5589f, -6.1471f}, 54.5101f},
        {0, 2, {310.2645f, 72.5233f, -13.0491f}, 70.6461f},
        {1, 1, {222.6411f, 57.5915f, -7.7574f}, 55.4615f},
        {1, 2, {310.3078f, 75.2420f, -13.3180f}, 71.8750f},
        {2, 1, {213.1108f, 48.3542f, -8.7770f}, 48.0554f},
        {2, 2, {293.4494f, 65.1292f, -12.0002f}, 62.2711f},
    }};
    for (const Expected& e : expected) {
        CAPTURE(e.gamma, e.method);
        Controls c = On();
        c.gamma = e.gamma;
        c.sdr_to_hdr = e.method;
        c.sdr_boost = 100;
        // Neutral sliders, full boost: black stays black, the coded white lands on the peak, and
        // the 1024 codes of a 10-bit grey ramp never fall.
        const Stage neutral = SdrStage(c);
        const Color black = Apply(neutral, from_coded(Grey(0.0f), e.gamma));
        const Color white = Apply(neutral, from_coded(Grey(1.0f), e.gamma));
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(black[i] == 0.0f);
            CHECK(white[i] == Approx(Peak).epsilon(1e-4));
        }
        CHECK(Apply(neutral, from_coded(Grey(0.5f), e.gamma))[0] == Approx(e.grey).epsilon(1e-3));
        bool rising = true;
        f32 previous = -1.0f;
        for (int code = 0; code <= 1023; ++code) {
            const f32 coded = static_cast<f32>(code) / 1023.0f;
            const f32 out = Luminance(Apply(neutral, from_coded(Grey(coded), e.gamma)));
            rising = rising && out >= previous;
            previous = out;
        }
        CHECK(rising);
        c.exposure = 120;
        c.saturation = 130;
        const Color out = Apply(SdrStage(c), from_coded({0.8f, 0.5f, 0.2f}, e.gamma));
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(out[i] == Approx(e.colour[i]).epsilon(1e-3).margin(1e-2));
        }
    }
}

TEST_CASE("HDR tuning: what comes in and what goes out is a colour an output can hold",
          "[video_core][hdr_tuning]") {
    const f32 nan = std::numeric_limits<f32>::quiet_NaN();
    const f32 infinity = std::numeric_limits<f32>::infinity();
    // The pieces.
    CHECK(IsNotANumber(nan));
    CHECK_FALSE(IsNotANumber(infinity));
    CHECK_FALSE(IsNotANumber(0.0f));
    CHECK(SameBits(Sanitize({nan, infinity, -infinity}, MaxNits), Color{0.0f, MaxNits, -MaxNits}));
    CHECK(SameBits(Sanitize({1.0f, -2.0f, 3.0f}, MaxOutNits), Color{1.0f, -2.0f, 3.0f}));
    // What comes in may be anything a half float holds; what goes out stops 1.5 % under it, at
    // the cap of the DLSS HDR output.
    CHECK(MaxNits == 65504.0f * 80.0f);
    CHECK(MaxOutNits == 64512.0f * 80.0f);
    // The alpha of a tuned layer (premultiplied scRGB 1 / 1 / 1 with an alpha that is not a
    // number came back as not a number after the colour had been mended).
    CHECK(SanitizeAlpha(FlagBrightness, nan) == 0.0f);
    CHECK(SanitizeAlpha(FlagBrightness, 7.0f) == 1.0f);
    CHECK(SanitizeAlpha(FlagBrightness, -1.0f) == 0.0f);
    CHECK(SanitizeAlpha(FlagBrightness, 0.5f) == 0.5f);
    CHECK(SanitizeAlpha(0, 0.5f) == 0.5f);

    // Tone mapper Off: a half float output must not overflow whatever the sliders make.
    Controls c = On();
    c.contrast = 200;
    // A grey of 250 scRGB units (20000 nits): contrast alone makes 111,111 units of it.
    Color out = Apply(GameStage(c), Grey(250.0f * 80.0f));
    CHECK(Finite(out));
    CHECK(MaxChannel(out) <= MaxOutNits);
    CHECK(Finite(Apply(GameStage(c), {nan, 50.0f, 20.0f})));
    CHECK(Apply(GameStage(c), {nan, 50.0f, 20.0f})[0] == 0.0f);
    CHECK(Finite(Apply(GameStage(c), {infinity, 50.0f, 20.0f})));
    CHECK(Finite(Apply(GameStage(c), {-infinity, nan, infinity})));
    // An ordinary grey of 550 nits with exposure, highlights and contrast at 200 %: 200,837 units.
    c.exposure = 200;
    c.highlights = 200;
    out = Apply(GameStage(c), Grey(550.0f));
    CHECK(Finite(out));
    CHECK(MaxChannel(out) == MaxOutNits);

    SECTION("two layers blended and stored as half floats") {
        // The store itself.
        CHECK(AsHalf(1.0f) == 1.0f);
        CHECK(AsHalf(65504.0f) == 65504.0f);
        CHECK(AsHalf(65519.0f) == 65504.0f);
        CHECK_FALSE(Finite(AsHalf(65520.0f)));
        CHECK(AsHalf(2.0f / 3.0f) == 0.66650390625f);
        CHECK(AsHalf(65504.0f * (2.0f / 3.0f)) == 43680.0f);
        CHECK(AsHalf(0x1p-24f) == 0x1p-24f);
        CHECK(AsHalf(0x1p-26f) == 0.0f);
        // Two game layers, tone mapper Off, exposure, contrast and highlights at 200 %: a grey of
        // 517.76 nits (PQ code 696 under a premultiplied 464 with alpha 2 of 3) is graded to
        // the largest value a tuned layer puts out. At the largest half float the blend of the
        // two would be 43680 + 65504 * (1 - 0.66650390625) = 65525.3, which a half float
        // stores as infinity; with the room it is finite.
        CHECK_FALSE(Finite(AsHalf(43680.0f + 65504.0f * (1.0f - 0.66650390625f))));
        const Color top = Apply(GameStage(c), Grey(517.76f));
        CHECK(SameBits(top, Grey(MaxOutNits)));
        CHECK(BlendsFinite(top, 2.0f / 3.0f));
        // Every alpha a half float holds from 0 to 1 in steps of 1 / 2048, and the thirds.
        bool finite = true;
        for (u32 step = 0; step <= 2048; ++step) {
            finite = finite && BlendsFinite({MaxOutNits, -MaxOutNits, MaxOutNits}, static_cast<f32>(step) / 2048.0f);
        }
        for (u32 third = 1; third < 3; ++third) {
            finite = finite && BlendsFinite(Grey(MaxOutNits), static_cast<f32>(third) / 3.0f);
        }
        CHECK(finite);
    }
    SECTION("signals a float cannot divide by") {
        // ACES with flare 100 %: a grey of 8.09 nits is 1e-40 after the contrast; its chroma is
        // taken on each channel over the largest one, not on a reciprocal that is no float.
        Controls aces = On();
        aces.tone_mapper = Id(Mapper::Aces);
        aces.flare = 100;
        const Color floor = Apply(GameStage(aces), Grey(8.0908203125f));
        CHECK(Finite(floor));
        CHECK(Lowest(floor) >= 0.0f);
        CHECK(MaxChannel(floor) < 1.1e-4f);
        CHECK(Finite(AcesRrt({1e-40f, 1e-40f, 1e-40f})));
        CHECK(Finite(AcesRrt({1e-40f, 0.0f, 3e-41f})));
        // Flare on a value so small that (n + flare) / n is no float.
        Controls flare = On();
        flare.flare = 50;
        CHECK(SameBits(Apply(GameStage(flare), Grey(1e-36f)), Grey(0.0f)));
        CHECK(SameBits(Apply(StageFor(flare, false, 1.0f, 1000.0f), Grey(std::numeric_limits<f32>::denorm_min())),
                       Grey(0.0f)));
        Params p{};
        p.flare = FlareOf(50);
        CHECK(Contrast(p, 1e-40f) == 0.0f);
        // At the seam of that test the two forms agree: n = flare / 63.
        const f32 n = p.flare / 63.0f;
        CHECK(Contrast(p, n * MidGrey) == Approx(Contrast(p, std::nextafter(n, 1.0f) * MidGrey)).epsilon(1e-3));
    }

    // Nothing is cut in BT.709 before the conversion to BT.2020: a PQ red of 10000 nits with
    // exposure 99 % comes out at 9900 nits of BT.2020 red (a cut at 10000 in BT.709 made 5860).
    c = On();
    c.exposure = 99;
    const Color red = Wide(Apply(GameStage(c), From2020({10000.0f, 0.0f, 0.0f})));
    CHECK(red[0] == Approx(9900.0f).epsilon(1e-4));
    CHECK(std::abs(red[1]) < 0.5f);
    CHECK(std::abs(red[2]) < 0.5f);

    // A colour outside BT.2020 is brought to its edge; one inside, or on its edge with the
    // rounding of a decode on it, is not touched.
    const Color inside = From2020({0.3f, 0.0f, 0.06f});
    CHECK(SameBits(IntoBt2020(inside), inside));
    const Color edge = From2020({300.0f, -0.02f, 60.0f});
    CHECK(SameBits(IntoBt2020(edge), edge));
    const Color brought = Wide(IntoBt2020(From2020({300.0f, -30.0f, 60.0f})));
    CHECK(brought[0] == Approx(300.0f).epsilon(1e-4));
    CHECK(brought[1] == Approx(-0.03f).margin(0.005));
    CHECK(brought[2] == Approx(60.0f).epsilon(1e-4));
}

TEST_CASE("HDR tuning: each control changes the picture", "[video_core][hdr_tuning]") {
    // A control that is wired to nothing would pass every other test: at a value that is not
    // neutral the picture must differ from the neutral one, for every tone mapper and hue
    // processor.
    struct Move {
        u32 Controls::* control;
        u32 value;
        Color sample;
        bool psychov; ///< PsychoV takes five sliders itself; the other three belong to the rest
    };
    const Color dark{6.0f, 2.5f, 1.2f};
    const Color lit{125.0f, 100.0f, 100.0f};
    const Color bright{400.0f, 300.0f, 300.0f};
    const std::array<Move, 9> moves{{
        {&Controls::exposure, 150, lit, true},
        {&Controls::highlights, 150, bright, true},
        {&Controls::shadows, 150, dark, true},
        {&Controls::contrast, 150, lit, true},
        {&Controls::saturation, 150, lit, true},
        {&Controls::saturation, 50, lit, true},
        {&Controls::highlight_saturation, 150, bright, false},
        {&Controls::blowout, 50, lit, false},
        {&Controls::flare, 60, dark, false},
    }};
    for (u32 mapper = 0; mapper <= LastMapper; ++mapper) {
        for (std::size_t index = 0; index < moves.size(); ++index) {
            const Move& move = moves[index];
            if (mapper == Id(Mapper::PsychoV) && !move.psychov) {
                continue;
            }
            for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
                Controls c = On();
                c.tone_mapper = mapper;
                c.hue_processor = processor;
                const Color base = Apply(GameStage(c), move.sample);
                c.*(move.control) = move.value;
                const Color out = Apply(GameStage(c), move.sample);
                f32 change = 0.0f;
                for (std::size_t i = 0; i < 3; ++i) {
                    change = (std::max)(change, std::abs(out[i] - base[i]));
                }
                CAPTURE(mapper, index, processor);
                CHECK(change > 1e-3f * MaxChannel(move.sample));
            }
        }
    }
    // The choices too: scaling, working colour space, hue processor and hue correction each
    // change what a tone mapper that uses them makes of a bright colour.
    const Color colour{900.0f, 500.0f, 300.0f};
    Controls c = On();
    c.tone_mapper = Id(Mapper::RenoDrt);
    const Color by_brightness = Apply(GameStage(c), colour);
    c.scaling = ScalingPerChannel;
    const Color per_channel = Apply(GameStage(c), colour);
    CHECK(Apart(by_brightness, per_channel) > 10.0f);
    c.hue_correction = 0;
    const Color drifted = Apply(GameStage(c), colour);
    CHECK(Apart(per_channel, drifted) > 10.0f);
    c.working_space = SpaceBt2020;
    CHECK(Apart(drifted, Apply(GameStage(c), colour)) > 10.0f);
    c.working_space = SpaceAp1;
    CHECK(Apart(drifted, Apply(GameStage(c), colour)) > 10.0f);
    c = On();
    c.tone_mapper = Id(Mapper::RenoDrt);
    c.scaling = ScalingPerChannel;
    const Color oklab = Apply(GameStage(c), colour);
    c.hue_processor = HueIctcp;
    CHECK(Apart(oklab, Apply(GameStage(c), colour)) > 1.0f);
    c.hue_processor = HueDtucs;
    CHECK(Apart(oklab, Apply(GameStage(c), colour)) > 1.0f);
    c = On();
    c.tone_mapper = Id(Mapper::RollOff);
    c.exposure = 150;
    const Color automatic = Apply(GameStage(c), Grey(500.0f));
    c.white_clip = 4000;
    CHECK(Apart(automatic, Apply(GameStage(c), Grey(500.0f))) > 10.0f);
}

TEST_CASE("HDR tuning: saturation keeps every primary and secondary in its hue family",
          "[video_core][hdr_tuning]") {
    // 0 to 200 % in steps of 1 %, for saturation and highlight saturation, every hue processor:
    // inside BT.2020, and the only channel of a primary stays the largest, the missing channel of
    // a secondary the smallest. (PsychoV has a purity scale of its own and is in the sweep of
    // the next test.)
    for (const Mapper mapper : {Mapper::Off, Mapper::Clip, Mapper::RollOff, Mapper::RenoDrt, Mapper::Aces}) {
        for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
            for (const bool highlight : {false, true}) {
                bool kept = true;
                u32 fault_percent = 0;
                std::size_t fault_family = 0;
                Color fault{};
                for (u32 percent = 0; percent <= 200 && kept; ++percent) {
                    Controls c = On();
                    c.tone_mapper = Id(mapper);
                    c.hue_processor = processor;
                    (highlight ? c.highlight_saturation : c.saturation) = percent;
                    const Stage stage = GameStage(c);
                    for (std::size_t family = 0; family < Families.size() && kept; ++family) {
                        const Color out = Apply(stage, Scale(Families[family].unit, 250.0f));
                        const Color wide = Wide(out);
                        if (!Finite(out) || Lowest(wide) < -2e-3f * (std::max)(1.0f, MaxChannel(wide)) ||
                            !KeepsFamily(Families[family], out)) {
                            kept = false;
                            fault_percent = percent;
                            fault_family = family;
                            fault = out;
                        }
                    }
                }
                CAPTURE(Id(mapper), processor, highlight, fault_percent, fault_family, fault[0], fault[1], fault[2]);
                CHECK(kept);
            }
        }
    }
}

TEST_CASE("HDR tuning: BT.2020 primaries and secondaries from 1 to 10000 nits",
          "[video_core][hdr_tuning]") {
    // Every tone mapper, scaling, hue processor and hue correction 0 / 50 / 100 %, at 99, 100
    // and 101 % saturation: a finite colour inside the range, its hue family kept, no step at
    // 100 %, and one percent of saturation never moves a channel by more than 2 nits and 3 % of
    // the brightest one.
    const std::array<f32, 7> levels{1.0f, 10.0f, 100.0f, 550.0f, 1000.0f, 4000.0f, 10000.0f};
    u32 colours = 0;
    for (u32 mapper = 0; mapper <= LastMapper; ++mapper) {
        for (const u32 scaling : {ScalingLuminance, ScalingPerChannel, ScalingMaxChannel}) {
            for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
                for (const u32 strength : {0U, 50U, 100U}) {
                    std::array<Stage, 3> stages{};
                    for (const u32 k : {0U, 1U, 2U}) {
                        Controls c = On();
                        c.tone_mapper = mapper;
                        c.scaling = scaling;
                        c.hue_processor = processor;
                        c.hue_correction = strength;
                        c.saturation = 99 + k;
                        stages[k] = GameStage(c);
                    }
                    // The stage of 99 % with the saturation one float under, at and over 1.
                    std::array<Stage, 3> fine{stages[0], stages[0], stages[0]};
                    fine[0].params.saturation = std::nextafter(1.0f, 0.0f);
                    fine[1].params.saturation = 1.0f;
                    fine[2].params.saturation = std::nextafter(1.0f, 2.0f);
                    bool held = true;
                    std::size_t fault_family = 0;
                    f32 fault_level = 0.0f;
                    u32 fault_kind = 0;
                    // Every family and level also after a fault: the count below is of all of them.
                    for (std::size_t family = 0; family < Families.size(); ++family) {
                        for (const f32 level : levels) {
                            const Color in = From2020(Scale(Families[family].unit, level));
                            std::array<Color, 3> out{};
                            u32 kind = 0;
                            for (const u32 k : {0U, 1U, 2U}) {
                                const Color bt709 = Apply(stages[k], in);
                                out[k] = Wide(bt709);
                                ++colours;
                                // ACES ends in its own colour space, AP1, whose red and green lie
                                // a little outside BT.2020.
                                const Color range = mapper == Id(Mapper::Aces) ? Mul(Bt709ToAp1Matrix, bt709) : out[k];
                                if (!Finite(bt709) || Lowest(range) < -2e-3f * (std::max)(1.0f, MaxChannel(range))) {
                                    kind = 1;
                                } else if (!KeepsFamily(Families[family], out[k])) {
                                    kind = 2;
                                }
                            }
                            f32 step = 0.0f;
                            f32 top = 0.0f;
                            for (std::size_t i = 0; i < 3; ++i) {
                                step = (std::max)({step, std::abs(out[0][i] - out[1][i]), std::abs(out[1][i] - out[2][i])});
                                top = (std::max)({top, out[0][i], out[1][i], out[2][i]});
                            }
                            // PsychoV's saturation is RenoDX's purity scale on the cone signals:
                            // on a pure BT.2020 green of 10000 nits one percent moves a channel by
                            // 44 nits, without a step (the check after this one). The limit on the
                            // step per percent is for the others.
                            if (kind == 0 && mapper != Id(Mapper::PsychoV) && step > 2.0f + 0.03f * top) {
                                kind = 3;
                            }
                            const Color under = Apply(fine[0], in);
                            const Color at = Apply(fine[1], in);
                            const Color over = Apply(fine[2], in);
                            if (kind == 0 && (Apart(under, at) > 1.0f || Apart(at, over) > 1.0f)) {
                                kind = 4;
                            }
                            if (kind != 0 && held) {
                                held = false;
                                fault_family = family;
                                fault_level = level;
                                fault_kind = kind;
                            }
                        }
                    }
                    // fault_kind: 1 not finite or outside the range, 2 hue family lost, 3 a step
                    // from one percent to the next, 4 a step at 100 %.
                    CAPTURE(mapper, scaling, processor, strength, fault_family, fault_level, fault_kind);
                    CHECK(held);
                }
            }
        }
    }
    CHECK(colours == 20412);
}

TEST_CASE("HDR tuning: no branch on the sign or the size of the input moves the result",
          "[video_core][hdr_tuning]") {
    // Two float neighbours on each side of every threshold the stage branches on, and a search
    // for the largest step along lines that cross them, for every tone mapper, scaling and hue
    // processor with the sliders neutral, raised and lowered.
    const Color lms_edge = Mul(P35LmsToBt709, {100.0f, 0.0f, 50.0f});
    const Color lms_side = Mul(P35LmsToBt709, {0.0f, 1.0f, 0.0f});
    const Color wide_side = From2020({0.0f, 1.0f, 0.0f});
    struct Threshold {
        Color at;
        Color direction;
    };
    const std::array<Threshold, 13> thresholds{{
        {Grey(0.0f), {1.0f, 1.0f, 1.0f}},                // black
        {Grey(MidGreyNits / 16.0f), {1.0f, 1.0f, 1.0f}}, // a sixteenth of mid-grey (shadows)
        {Grey(MidGreyNits), {1.0f, 1.0f, 1.0f}},         // mid-grey (highlights, shadows, flare)
        {Grey(Peak / 2.0f), {1.0f, 1.0f, 1.0f}},         // half the peak (the roll-off's knee)
        {Grey(Peak), {1.0f, 1.0f, 1.0f}},                // the peak
        {{2000.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}},     // green at 0 beside a bright red
        {{0.0f, 100.0f, 50.0f}, {1.0f, 0.0f, 0.0f}},     // red at 0
        {{100.0f, 50.0f, 0.0f}, {0.0f, 0.0f, 1.0f}},     // blue at 0
        {{100.0f, 100.0f, 100.0f}, {1.0f, 0.0f, -1.0f}}, // a grey between two hues
        {From2020({300.0f, 0.0f, 60.0f}), wide_side},    // the edge of BT.2020
        {From2020({300.0f, -0.03f, 60.0f}), wide_side},  // a ten-thousandth outside it
        {From2020({300.0f, -0.3f, 60.0f}), wide_side},   // a thousandth outside it
        {lms_edge, lms_side},                            // a cone signal at 0
    }};
    struct Line {
        Color from;
        Color to;
    };
    const std::array<Line, 12> lines{{
        {Grey(-4.0f), Grey(12000.0f)},
        {{2000.0f, -5.0f, 0.0f}, {2000.0f, 5.0f, 0.0f}},
        {{-5.0f, 100.0f, 50.0f}, {5.0f, 100.0f, 50.0f}},
        {From2020({300.0f, -2.0f, 60.0f}), From2020({300.0f, 2.0f, 60.0f})},
        {Grey(0.0f), From2020({10000.0f, 0.0f, 0.0f})},
        {Grey(0.0f), {0.0f, 0.0f, 3000.0f}},
        {Grey(0.0f), {5000.0f, 2000.0f, 500.0f}},
        {{600.0f, 0.0f, 0.0f}, {0.0f, 600.0f, 0.0f}},
        {{0.0f, 600.0f, 0.0f}, {0.0f, 0.0f, 600.0f}},
        {{0.0f, 0.0f, 600.0f}, {600.0f, 0.0f, 0.0f}},
        {{101.0f, 100.0f, 99.0f}, {99.0f, 100.0f, 101.0f}},
        {{lms_edge[0] - 5.0f * lms_side[0], lms_edge[1] - 5.0f * lms_side[1], lms_edge[2] - 5.0f * lms_side[2]},
         {lms_edge[0] + 5.0f * lms_side[0], lms_edge[1] + 5.0f * lms_side[1], lms_edge[2] + 5.0f * lms_side[2]}},
    }};
    for (u32 mapper = 0; mapper <= LastMapper; ++mapper) {
        for (const u32 scaling : {ScalingLuminance, ScalingPerChannel, ScalingMaxChannel}) {
            for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
                for (const u32 grade : {0U, 1U, 2U}) {
                    Controls c = Graded(grade);
                    c.tone_mapper = mapper;
                    c.scaling = scaling;
                    c.hue_processor = processor;
                    const Stage stage = GameStage(c);
                    f32 worst = 0.0f;
                    std::size_t worst_threshold = 0;
                    for (std::size_t index = 0; index < thresholds.size(); ++index) {
                        const Threshold& threshold = thresholds[index];
                        Color below{};
                        Color above{};
                        for (std::size_t i = 0; i < 3; ++i) {
                            below[i] = Beside(threshold.at[i], threshold.direction[i], false);
                            above[i] = Beside(threshold.at[i], threshold.direction[i], true);
                        }
                        const Color middle = Apply(stage, threshold.at);
                        const f32 step =
                            (std::max)(Apart(Apply(stage, below), middle), Apart(middle, Apply(stage, above)));
                        if (step > worst) {
                            worst = step;
                            worst_threshold = index;
                        }
                    }
                    f32 worst_on_line = 0.0f;
                    std::size_t worst_line = 0;
                    for (std::size_t index = 0; index < lines.size(); ++index) {
                        // Line 7 is the one from red to green.
                        const bool yellow_case = processor == HueIctcp && mapper == Id(Mapper::Clip) &&
                                                 scaling == ScalingPerChannel && grade == 1 && index == 7;
                        const f32 step = LargestStep(stage, lines[index].from, lines[index].to) /
                                         (yellow_case ? IctcpYellowAllowance : 1.0f);
                        if (step > worst_on_line) {
                            worst_on_line = step;
                            worst_line = index;
                        }
                    }
                    CAPTURE(mapper, scaling, processor, grade, worst_threshold, worst_line);
                    CHECK(worst <= 1.0f);
                    CHECK(worst_on_line <= 1.0f);
                }
            }
        }
    }
    // The SDR layers: both stretches, on decoded values (the gamma correction is in the decode;
    // "an SDR picture from its coded values" goes through it).
    for (const u32 method : {1U, 2U}) {
        Controls c = On();
        c.sdr_to_hdr = method;
        c.sdr_boost = 100;
        c.exposure = 120;
        c.saturation = 130;
        const Stage stage = SdrStage(c);
        CAPTURE(method);
        CHECK(LargestStep(stage, Grey(0.0f), Grey(White)) <= 1.0f);
        CHECK(LargestStep(stage, {White, 0.0f, 0.0f}, {0.0f, White, White}) <= 1.0f);
    }
}

TEST_CASE("HDR tuning: the yellow between red and green, every neighbouring input",
          "[video_core][hdr_tuning]") {
    // Clip on each colour channel with the raised sliders, where the line from red to green of
    // the test above passes its yellow: 24,001 consecutive floats of red (300 nits and 12,000
    // steps of 1/32768 to each side), green 600 - red. Not a search: every pair is compared.
    for (const u32 processor : {HueOklab, HueIctcp, HueDtucs}) {
        Controls c = Graded(1);
        c.tone_mapper = Id(Mapper::Clip);
        c.scaling = ScalingPerChannel;
        c.hue_processor = processor;
        const Stage stage = GameStage(c);
        const auto at = [&stage](int i) {
            const f32 red = 300.0f + static_cast<f32>(i) / 32768.0f;
            return Apply(stage, {red, 600.0f - red, 0.0f});
        };
        f32 worst = 0.0f;
        int worst_at = 0;
        Color previous = at(-12000);
        for (int i = -11999; i <= 12000; ++i) {
            const Color out = at(i);
            const f32 step = Apart(previous, out);
            if (step > worst) {
                worst = step;
                worst_at = i;
            }
            previous = out;
        }
        CAPTURE(processor, worst_at);
        CHECK(worst <= (processor == HueIctcp ? IctcpYellowAllowance : 1.0f));
    }
}

TEST_CASE("HDR tuning: fuzz, every choice with random colours and the sliders at their ends",
          "[video_core][hdr_tuning]") {
    // Every tone mapper x scaling x working colour space x hue processor x layer encoding (SDR,
    // HDR10, scRGB), 420 fixed-seed cases each: channels of 0, tiny, huge (to the largest half
    // float, the cap of the DLSS HDR output among them), under 0, not a number and infinite, an
    // alpha drawn the same way, every slider at its lowest, default or highest value, reference
    // white 1 to 500 nits, peak from reference white to 10000 nits. The result is a finite
    // colour inside the range a tuned layer puts out and under the peak, the alpha inside 0..1,
    // and the layer blended over another one and stored as a half float is finite too. What the
    // generator drew is counted and asserted at the end.
    struct Ends {
        u32 Controls::* control;
        std::array<u32, 3> values;
    };
    const std::array<Ends, 11> ends{{
        {&Controls::exposure, {10, 100, 200}},
        {&Controls::highlights, {50, 100, 200}},
        {&Controls::shadows, {0, 100, 200}},
        {&Controls::contrast, {50, 100, 200}},
        {&Controls::saturation, {0, 100, 200}},
        {&Controls::highlight_saturation, {0, 100, 200}},
        {&Controls::blowout, {0, 0, 100}},
        {&Controls::flare, {0, 0, 100}},
        {&Controls::hue_correction, {0, 100, 100}},
        {&Controls::white_clip, {0, 0, 10000}},
        {&Controls::sdr_boost, {0, 0, 100}},
    }};
    const std::array<f32, 4> whites{1.0f, 80.0f, 250.0f, 500.0f};
    Fuzz draw;
    std::array<u32, 32> tuples{}; // SDR to HDR method x reference white x peak
    u32 alpha_not_a_number = 0;
    u32 cases = 0;
    u32 tuned = 0;
    u32 bad = 0;
    u32 bad_case = 0;
    u32 bad_flags = 0;
    f32 bad_white = 0.0f;
    f32 bad_peak = 0.0f;
    Color bad_in{};
    Color bad_out{};
    for (u32 mapper = 0; mapper <= LastMapper; ++mapper) {
        for (u32 scaling = 0; scaling < 3; ++scaling) {
            for (u32 space = 0; space < 3; ++space) {
                for (u32 processor = 0; processor < 3; ++processor) {
                    for (u32 encoding = 0; encoding < 3; ++encoding) { // SDR, HDR10, scRGB
                        for (u32 n = 0; n < 420; ++n) {
                            Controls c = On();
                            c.tone_mapper = mapper;
                            c.scaling = scaling;
                            c.working_space = space;
                            c.hue_processor = processor;
                            for (const Ends& end : ends) {
                                c.*(end.control) = end.values[draw.Next() % 3];
                            }
                            c.gamma = draw.Next() % 3;
                            c.sdr_to_hdr = 1 + draw.Next() % 2;
                            const u32 white_index = draw.Next() % 4;
                            const u32 peak_index = draw.Next() % 4;
                            const f32 white = whites[white_index];
                            const std::array<f32, 4> peaks{white, 550.0f, 1000.0f, 10000.0f};
                            const f32 peak = peaks[peak_index];
                            ++tuples[(c.sdr_to_hdr - 1) * 16 + white_index * 4 + peak_index];
                            const bool sdr_input = encoding == 0;
                            const Stage stage = StageFor(c, sdr_input, white, peak);
                            const f32 unit = encoding == 2 ? 80.0f : 1.0f;
                            Color in{};
                            for (f32& channel : in) {
                                channel = draw.Channel() * unit;
                            }
                            if (encoding == 1) {
                                // What a PQ decode can give, in BT.2020, as BT.709.
                                for (f32& channel : in) {
                                    channel = IsNotANumber(channel) ? 0.0f : std::clamp(channel, 0.0f, 10000.0f);
                                }
                                in = From2020(in);
                            }
                            const f32 raw_alpha = draw.Channel();
                            if (IsNotANumber(raw_alpha)) {
                                ++alpha_not_a_number;
                            }
                            const f32 alpha = SanitizeAlpha(stage.params.flags, raw_alpha);
                            ++cases;
                            if (stage.params.flags == 0) {
                                continue; // no stage: the colour passes as it came
                            }
                            ++tuned;
                            const Color out = Apply(stage, in);
                            bool ok = Finite(out) && Largest(out) <= MaxOutNits && alpha >= 0.0f && alpha <= 1.0f;
                            const u32 chosen = MapperOf(stage.params.flags);
                            if (ok && chosen != Id(Mapper::Off)) {
                                // PsychoV fits into BT.2020 itself; the others end with our limit
                                // in BT.709.
                                const bool wide = chosen == Id(Mapper::PsychoV);
                                const f32 top = wide ? MaxChannel(Wide(out)) : MaxChannel(out);
                                ok = top <= (std::max)(peak, white) * (wide ? 1.001f : 1.00001f);
                            }
                            ok = ok && BlendsFinite(out, alpha);
                            if (!ok) {
                                if (bad == 0) {
                                    bad_case = cases;
                                    bad_flags = stage.params.flags;
                                    bad_white = white;
                                    bad_peak = peak;
                                    bad_in = in;
                                    bad_out = out;
                                }
                                ++bad;
                            }
                        }
                    }
                }
            }
        }
    }
    CAPTURE(bad_case, bad_flags, bad_white, bad_peak, bad_in[0], bad_in[1], bad_in[2], bad_out[0], bad_out[1],
            bad_out[2]);
    CHECK(cases == 204120);
    CHECK(tuned > 190000);
    CHECK(bad == 0);
    // What was drawn: both infinities, every named end, channels and alphas that are not a
    // number, and all 32 of method x reference white x peak. (With the low bits of the generator
    // none of the infinities, one of the eight ends and four of the 32 came up.) The counts of
    // this seed: 24949 and 19279 infinities, 45366 channels and 6807 alphas that are not a
    // number, 3402 of the rarest end, 2267 of the rarest of the 32.
    CAPTURE(draw.plus_infinity, draw.minus_infinity, draw.not_a_number, alpha_not_a_number);
    CHECK(draw.plus_infinity > 5000);
    CHECK(draw.minus_infinity > 5000);
    CHECK(draw.not_a_number > 30000);
    CHECK(alpha_not_a_number > 5000);
    for (std::size_t end = 0; end < draw.ends_drawn.size(); ++end) {
        CAPTURE(end);
        CHECK(draw.ends_drawn[end] > 2000);
    }
    for (std::size_t tuple = 0; tuple < tuples.size(); ++tuple) {
        CAPTURE(tuple);
        CHECK(tuples[tuple] > 2000);
    }
}

TEST_CASE("HDR tuning: the presentation gets one whole set of controls", "[video_core][hdr_tuning]") {
    // The settings are written on the thread that applies them while frames are presented on
    // another. The presentation never reads them: it takes the set last published, whole.
    const auto set_of = [](u32 n) {
        Controls c{};
        c.enabled = true;
        c.tone_mapper = n;
        c.scaling = n;
        c.working_space = n;
        c.hue_processor = n;
        c.white_clip = n;
        c.hue_correction = n;
        c.gamma = n;
        c.sdr_to_hdr = n;
        c.sdr_boost = n;
        c.exposure = n;
        c.highlights = n;
        c.shadows = n;
        c.contrast = n;
        c.saturation = n;
        c.highlight_saturation = n;
        c.blowout = n;
        c.flare = n;
        return c;
    };
    const auto whole = [](const Controls& c) {
        const u32 n = c.tone_mapper;
        return c.enabled && c.scaling == n && c.working_space == n && c.hue_processor == n && c.white_clip == n &&
               c.hue_correction == n && c.gamma == n && c.sdr_to_hdr == n && c.sdr_boost == n && c.exposure == n &&
               c.highlights == n && c.shadows == n && c.contrast == n && c.saturation == n &&
               c.highlight_saturation == n && c.blowout == n && c.flare == n;
    };
    PublishControls(set_of(1));
    std::atomic<bool> stop{false};
    std::atomic<u32> torn{0};
    std::atomic<u32> reads{0};
    std::thread reader{[&] {
        while (!stop.load(std::memory_order_relaxed)) {
            if (!whole(PublishedControls())) {
                torn.fetch_add(1, std::memory_order_relaxed);
            }
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    }};
    // The reader reads before the first change and again between the changes, not only after
    // the last one.
    const auto wait_for_a_read = [&reads] {
        const u32 seen = reads.load(std::memory_order_relaxed);
        while (reads.load(std::memory_order_relaxed) == seen) {
            std::this_thread::yield();
        }
    };
    wait_for_a_read();
    for (u32 n = 2; n <= 200000; ++n) {
        PublishControls(set_of(n));
        if (n % 50000 == 0) {
            wait_for_a_read();
        }
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    CHECK(torn.load() == 0);
    CHECK(reads.load() > 0);
    CHECK(PublishedControls().tone_mapper == 200000);
    CHECK(whole(PublishedControls()));
    // Off until a set is published, and off again here for whatever runs next.
    PublishControls(Controls{});
    CHECK_FALSE(PublishedControls().enabled);
}

TEST_CASE("HDR tuning: the settings' profile is what gets published", "[video_core][hdr_tuning]") {
    auto& values = Settings::values;
    const bool tuning = values.hdr_tuning.GetValue();
    const auto profile = values.hdr_profile.GetValue();
    const auto tone_mapper = values.hdr_tone_mapper.GetValue();
    const auto exposure = values.hdr_exposure.GetValue();

    values.hdr_tuning.SetValue(false);
    values.hdr_profile.SetValue(Settings::HdrProfile::RenoDxZelda);
    CHECK_FALSE(ControlsFromSettings().enabled);

    values.hdr_tuning.SetValue(true);
    // RenoDX Zelda: the tone mapper of RenoDX's Ocarina of Time mod with gamma correction 2.2,
    // whatever the controls below it say.
    values.hdr_tone_mapper.SetValue(Settings::HdrToneMapper::Clip);
    values.hdr_exposure.SetValue(150);
    Controls c = ControlsFromSettings();
    CHECK(c.enabled);
    CHECK(c.tone_mapper == Id(Mapper::PsychoV));
    CHECK(c.gamma == 1);
    CHECK(c.exposure == 100);
    // Neutral: every control at its default.
    values.hdr_profile.SetValue(Settings::HdrProfile::Neutral);
    c = ControlsFromSettings();
    CHECK(c.enabled);
    CHECK(MakeParams(c, true, false, true).flags == 0);
    // Custom: the controls themselves; the settings' tone mapper numbers are the stage's.
    values.hdr_profile.SetValue(Settings::HdrProfile::Custom);
    c = ControlsFromSettings();
    CHECK(c.tone_mapper == Id(Mapper::Clip));
    CHECK(c.exposure == 150);
    CHECK(c.sdr_to_hdr == 1);
    CHECK(static_cast<u32>(Settings::HdrToneMapper::RenoDrt) == Id(Mapper::RenoDrt));
    CHECK(static_cast<u32>(Settings::HdrToneMapper::PsychoV) == Id(Mapper::PsychoV));
    CHECK(static_cast<u32>(Settings::HdrToneMapper::Aces) == Id(Mapper::Aces));
    // Published, it is what the presentation reads.
    PublishSettings();
    CHECK(PublishedControls().exposure == 150);
    CHECK(PublishedControls().tone_mapper == Id(Mapper::Clip));

    values.hdr_tuning.SetValue(tuning);
    values.hdr_profile.SetValue(profile);
    values.hdr_tone_mapper.SetValue(tone_mapper);
    values.hdr_exposure.SetValue(exposure);
    PublishControls(Controls{});
}

// ---------------------------------------------------------------------------------------------
// The preview of a settings window (PublishedControls, PreviewProgram, ShowPreview, EndPreview,
// ProgramStarted, ProgramChanging, ProgramChanged, ProgramStopping) and the store of its rows
// (StoreForAllGames).
// ---------------------------------------------------------------------------------------------

namespace {
Controls WithExposure(u32 exposure) {
    Controls c{};
    c.enabled = true;
    c.exposure = exposure;
    return c;
}

// A case starts with a running program and no preview. Afterwards the published set and the
// program's state (running, being replaced) are what they were before the case; every number
// the case read is dead.
struct PreviewCase {
    PreviewCase() {
        {
            std::scoped_lock lock{Detail::published_mutex};
            overrides.swap(Detail::overrides);
            global = Detail::global_controls;
            owner = Detail::settings_owner;
            current = Detail::current_program;
            pid = Detail::current_pid;
            running = Detail::program_running;
            changing = Detail::program_changing;
            Detail::program_changing = false;
        }
        ProgramStarted();
    }
    ~PreviewCase() {
        std::scoped_lock lock{Detail::published_mutex};
        Detail::NewProgramStateLocked();
        Detail::overrides.swap(overrides);
        Detail::global_controls = global;
        Detail::settings_owner = owner;
        Detail::current_program = current;
        Detail::current_pid = pid;
        Detail::program_running = running;
        Detail::program_changing = changing;
    }
    decltype(Detail::overrides) overrides;
    Controls global;
    u64 owner;
    u64 current;
    u64 pid;
    bool running;
    bool changing;
};

// Puts a switchable setting back as it was: both values and which one is used.
template <typename SettingType>
struct SettingRestore {
    explicit SettingRestore(SettingType& setting_)
        : setting{setting_}, using_global{setting_.UsingGlobal()} {
        setting.SetGlobal(true);
        for_all_games = setting.GetValue();
        setting.SetGlobal(false);
        own = setting.GetValue();
        setting.SetGlobal(using_global);
    }
    ~SettingRestore() {
        setting.SetGlobal(true);
        setting.SetValue(for_all_games);
        setting.SetGlobal(false);
        setting.SetValue(own);
        setting.SetGlobal(using_global);
    }
    SettingType& setting;
    bool using_global;
    std::remove_cvref_t<decltype(std::declval<SettingType&>().GetValue())> for_all_games{};
    std::remove_cvref_t<decltype(std::declval<SettingType&>().GetValue())> own{};
};

// Settings::RestoreGlobalState puts every switchable setting on its value for all games and
// clears a flag. A case that calls it puts all of that back as it found it.
struct SelectionsRestore {
    SelectionsRestore() : squashed{Settings::values.use_squashed_iterated_blend} {
        for (const auto& [category, settings] : Settings::values.linkage.by_category) {
            for (Settings::BasicSetting* const setting : settings) {
                if (setting->Switchable()) {
                    selections.emplace_back(setting, setting->UsingGlobal());
                }
            }
        }
    }
    ~SelectionsRestore() {
        for (const auto& [setting, using_global] : selections) {
            setting->SetGlobal(using_global);
        }
        Settings::values.use_squashed_iterated_blend = squashed;
    }
    std::vector<std::pair<Settings::BasicSetting*, bool>> selections;
    bool squashed;
};

// What the graphics tab of a settings window for all games does with the preview: it reads the
// number when it is built and ends its preview when it is destroyed.
struct TuningTab {
    TuningTab() : program{PreviewProgram()} {}
    ~TuningTab() {
        if (program != 0) {
            EndPreview(program);
        }
    }
    bool Show(u32 exposure) const {
        return ShowPreview(program, WithExposure(exposure));
    }
    u64 program;
};

// What MainWindow::OpenGlobalConfiguration does around its window: the hold, the window, the
// window's event loop (inside: what arrives while it runs), the window destroyed, the release.
// closed: what MainWindow::SettingsEntryClosed answers at that moment. False when the request was
// dropped.
bool OpenSettings(SettingsEntry& entry, bool closed,
                  const std::function<void(TuningTab&)>& inside) {
    const SettingsEntry::Hold hold{entry, closed};
    if (!hold) {
        return false;
    }
    TuningTab tab;
    inside(tab);
    return true;
}
} // namespace

TEST_CASE("HDR tuning preview: shown over the applied set, which it never replaces",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));
    const u64 window = PreviewProgram();
    REQUIRE(window != 0);
    // Reading the number changes nothing.
    CHECK(PublishedControls().exposure == 110);

    REQUIRE(ShowPreview(window, WithExposure(175)));
    CHECK(PublishedControls().exposure == 175);
    CHECK(AppliedControls().exposure == 110);

    // Settings applied from elsewhere meanwhile are kept under the preview, not lost and not shown.
    PublishControls(WithExposure(120));
    CHECK(PublishedControls().exposure == 175);
    CHECK(AppliedControls().exposure == 120);

    // A preview with the tuning switched off shows the picture without tuning.
    REQUIRE(ShowPreview(window, Controls{}));
    CHECK_FALSE(PublishedControls().enabled);

    // The end shows the applied set again; the window can show once more while its program state
    // lasts (the tab drops its number at the end and does not).
    REQUIRE(EndPreview(window));
    CHECK(PublishedControls().exposure == 120);
    CHECK(AppliedControls().exposure == 120);
}

TEST_CASE("HDR tuning preview: captures and successor programs use only their applied values",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    ProgramStarted(1);
    PublishControls(WithExposure(125), WithExposure(105));
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(175)));
    CHECK(PublishedControls().exposure == 175);
    CHECK(AppliedControls().exposure == 125);
    ProgramChanging();
    CHECK(AppliedControls().exposure == 125);
    ProgramChanged(2);
    CHECK(PublishedControls().exposure == 105);
    // A settings refresh still reads the booted game's override.
    PublishControls(WithExposure(130), WithExposure(110));
    CHECK(AppliedControls().exposure == 110);
    CHECK(PublishedControls().exposure == 110);
    ProgramChanging();
    ProgramChanged(1);
    CHECK(PublishedControls().exposure == 130);
}

TEST_CASE("HDR tuning preview: per-game apply belongs to the edited title",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    const SelectionsRestore selections;
    auto& values = Settings::values;
    const SettingRestore tuning{values.hdr_tuning};
    const SettingRestore profile{values.hdr_profile};
    const SettingRestore exposure{values.hdr_exposure};
    const SettingRestore contrast{values.hdr_contrast};
    Settings::RestoreGlobalState(false);
    values.hdr_contrast.SetValue(100);
    values.hdr_tuning.SetValue(true);
    values.hdr_profile.SetValue(Settings::HdrProfile::Custom);
    values.hdr_exposure.SetValue(105);
    ProgramStarted(1);
    values.hdr_exposure.SetGlobal(false);
    values.hdr_exposure.SetValue(125);
    PublishSettings();
    ProgramChanging();
    ProgramChanged(2);
    SettingsLoaded(2);
    values.hdr_contrast.SetValue(135);
    values.hdr_exposure.SetValue(140);
    PublishSettings();
    CHECK(PublishedControls().exposure == 140);
    CHECK(AppliedControls().exposure == 140);

    ProgramChanging();
    ProgramChanged(1);
    CHECK(PublishedControls().exposure == 125);
    CHECK(PublishedControls().contrast == 135);
    // The editor for 2 can still apply after returning to 1.
    values.hdr_exposure.SetValue(150);
    values.hdr_exposure.SetGlobal(true);
    values.hdr_exposure.SetValue(110);
    values.hdr_exposure.SetGlobal(false);
    PublishSettings();
    CHECK(AppliedControls().exposure == 125);
    ProgramChanging();
    ProgramChanged(3);
    CHECK(AppliedControls().exposure == 110);
    ProgramChanging();
    ProgramChanged(2);
    CHECK(PublishedControls().exposure == 150);

    // Restore inheritance for 2 and change the global value from the editor for 1.
    values.hdr_exposure.SetGlobal(true);
    PublishSettings();
    CHECK(TuningUsesGlobalValues());
    ProgramChanging();
    ProgramChanged(1);
    CHECK_FALSE(TuningUsesGlobalValues());
    ProgramChanging();
    ProgramChanged(2);
    SettingsLoaded(1);
    values.hdr_exposure.SetValue(115);
    values.hdr_exposure.SetGlobal(false);
    values.hdr_exposure.SetValue(125);
    PublishSettings();
    CHECK(PublishedControls().exposure == 115);
    ProgramStarted(3);
    CHECK(AppliedControls().exposure == 115);
    ProgramChanging();
    ProgramChanged(1);
    CHECK(AppliedControls().exposure == 115);
}

TEST_CASE("HDR tuning preview: queued frames retain their program across a handoff",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    ProgramStarted(1);
    PublishControls(WithExposure(125), WithExposure(105));
    const auto first = FrameOwner();
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(175)));
    CHECK(PublishedControls(first).exposure == 175);
    CHECK(AppliedControls(first).exposure == 125);
    ProgramChanging();
    const auto during = FrameOwner();
    CHECK(PublishedControls().exposure == 125);
    ProgramChanged(2);
    const auto second = FrameOwner();
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(180)));
    CHECK(PublishedControls(second).exposure == 180);
    CHECK(PublishedControls(first).exposure == 125);
    CHECK(AppliedControls(during).exposure == 125);
    CHECK(PublishedControls(during).exposure == 125);
    ProgramChanging();
    CHECK(AppliedControls().exposure == 105);
    ProgramChanged(1);
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(185)));
    CHECK(PublishedControls(first).exposure == 125);
    CHECK(PublishedControls(second).exposure == 105);
    CHECK(AppliedControls(second).exposure == 105);
    CHECK(PublishedControls(FrameOwner()).exposure == 185);

    // The next process is another instance of the same title.
    ProgramChanging();
    const auto between = FrameOwner();
    ProgramChanged(1);
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(190)));
    CHECK(PublishedControls(FrameOwner()).exposure == 190);
    CHECK(PublishedControls(between).exposure == 125);
    CHECK(AppliedControls(between).exposure == 125);
}

TEST_CASE("HDR tuning preview: closing another editor restores active rows",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    const SelectionsRestore selections;
    auto& values = Settings::values;
    const SettingRestore exposure{values.hdr_exposure};
    const SettingRestore profile{values.hdr_profile};
    Settings::RestoreGlobalState(false);
    values.hdr_exposure.SetValue(105);
    ProgramStarted(1);
    PublishSettings();

    ProgramChanging();
    ProgramChanged(2);
    SettingsLoaded(2);
    values.hdr_exposure.SetGlobal(false);
    values.hdr_exposure.SetValue(140);
    values.hdr_profile.SetGlobal(false);
    values.hdr_profile.SetValue(Settings::HdrProfile::Neutral);
    SECTION("Cancel before returning to the global editor") {
        Settings::RestoreGlobalState(true);
        RestoreActiveTuning();
        ProgramChanging();
        ProgramChanged(1);
        REQUIRE(RestoreActiveTuning() == PreviewProgram());
        CHECK(values.hdr_exposure.UsingGlobal());
        CHECK(values.hdr_profile.UsingGlobal());
        CHECK(values.hdr_exposure.GetValue() == 105);
        CHECK(TuningUsesGlobalValues());
        CHECK(ShowPreview(PreviewProgram(), WithExposure(175)));
    }
    SECTION("Apply while another title is presenting, then revisit both titles") {
        ProgramChanging();
        ProgramChanged(1);
        PublishSettings();
        RestoreActiveTuning();
        CHECK(values.hdr_exposure.UsingGlobal());
        CHECK(TuningUsesGlobalValues());
        values.hdr_exposure.SetValue(110);
        PublishSettings();
        ProgramChanging();
        ProgramChanged(2);
        RestoreActiveTuning();
        CHECK_FALSE(TuningUsesGlobalValues());
        CHECK_FALSE(values.hdr_exposure.UsingGlobal());
        CHECK(values.hdr_exposure.GetValue() == 140);
        CHECK(values.hdr_exposure.GetValue(true) == 110);
        CHECK_FALSE(values.hdr_profile.UsingGlobal());
        CHECK(values.hdr_profile.GetValue() == Settings::HdrProfile::Neutral);
        ProgramStopping();
        Settings::RestoreGlobalState(false);
        CHECK(RestoreActiveTuning() == 0);
        CHECK(values.hdr_exposure.UsingGlobal());
    }
}

TEST_CASE("HDR tuning preview: producers retain ownership across acquire and composition",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    ProgramStarted(1);
    PublishControls(WithExposure(125), WithExposure(105));
    const FrameProducer game{1, 11};
    const FrameProducer home{2, 22};
    const auto queued = FrameOwner(game);
    ProgramChanging();
    const auto during = FrameOwner(home);
    CHECK(PublishedControls(during).exposure == 105);
    ProgramChanged(2, 22);
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(180)));
    const auto active = FrameOwner(home);
    const auto late = FrameOwner(game);
    CHECK(PublishedControls(late).exposure == 125);

    std::array<Tegra::FramebufferConfig, 3> layers{};
    layers[0].tuning_program = queued;
    layers[1].tuning_program = during;
    layers[2].tuning_program = active;
    Vulkan::HdrPresent display;
    display.ReadTuning(layers, false);
    CHECK(display.TuningFor(queued).exposure == 125);
    CHECK(display.TuningFor(during).exposure == 105);
    CHECK(display.TuningFor(active).exposure == 180);
    Vulkan::HdrPresent capture;
    capture.ReadTuning(std::span{layers}.subspan(1), true);
    CHECK(capture.TuningFor(active).exposure == 105);

    ProgramChanging();
    ProgramChanged(2, 33);
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(190)));
    CHECK(PublishedControls(FrameOwner(home)).exposure == 105);
    CHECK(PublishedControls(FrameOwner({2, 33})).exposure == 190);
    CHECK(display.TuningFor(active).exposure == 180);
}

TEST_CASE("HDR tuning preview: a native present keeps its caller across a fence wait",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    ProgramStarted(1);
    PublishControls(WithExposure(125), WithExposure(105));
    const auto before_wait = FrameOwner({1, 11});
    ProgramChanging();
    ProgramChanged(2, 22);
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(180)));

    // VI2 constructs its layer after waiting. Only untagged trace layers need a fallback.
    std::array<Tegra::FramebufferConfig, 3> layers{};
    layers[0].tuning_program = before_wait;
    Tegra::SetMissingTuningOwners(layers);
    CHECK(layers[0].tuning_program == before_wait);
    CHECK(layers[1].tuning_program == FrameOwner());
    CHECK(layers[2].tuning_program == layers[1].tuning_program);
    CHECK(PublishedControls(layers[0].tuning_program).exposure == 125);
    CHECK(AppliedControls(layers[0].tuning_program).exposure == 125);
    CHECK(PublishedControls(layers[1].tuning_program).exposure == 180);
    ProgramChanging();
    ProgramChanged(2, 33);
    REQUIRE(ShowPreview(PreviewProgram(), WithExposure(190)));
    Tegra::SetMissingTuningOwners(layers);
    CHECK(PublishedControls(layers[1].tuning_program).exposure == 105);
}

TEST_CASE("HDR tuning preview: no number, no preview", "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));
    CHECK_FALSE(ShowPreview(0, WithExposure(175)));
    CHECK_FALSE(EndPreview(0));
    // A number that was never given out.
    CHECK_FALSE(ShowPreview(PreviewProgram() + 1, WithExposure(175)));
    CHECK(PublishedControls().exposure == 110);
}

TEST_CASE("HDR tuning preview: a window built in an earlier program state cannot show",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));

    // The window reads the number, builds its rows, and the program is replaced before the first
    // row moves.
    const u64 before_change = PreviewProgram();
    REQUIRE(before_change != 0);
    ProgramChanging();
    ProgramChanged();
    CHECK_FALSE(ShowPreview(before_change, WithExposure(175)));
    CHECK(PreviewProgram() != before_change);

    // The same with a stop request, and with a stop and the start of the next program: the
    // number of the program before is not good for the next one.
    const u64 before_stop = PreviewProgram();
    REQUIRE(before_stop != 0);
    ProgramStopping();
    CHECK_FALSE(ShowPreview(before_stop, WithExposure(175)));
    ProgramStarted();
    CHECK_FALSE(ShowPreview(before_stop, WithExposure(175)));
    CHECK_FALSE(ShowPreview(before_change, WithExposure(175)));
    CHECK(PublishedControls().exposure == 110);

    // A window built now shows, and the refused ones ended nothing.
    const u64 window = PreviewProgram();
    REQUIRE(ShowPreview(window, WithExposure(175)));
    CHECK_FALSE(EndPreview(before_stop));
    CHECK_FALSE(EndPreview(before_change));
    CHECK(PublishedControls().exposure == 175);
}

TEST_CASE("HDR tuning preview: none from the stop request until the next program starts",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));
    const u64 window = PreviewProgram();
    REQUIRE(ShowPreview(window, WithExposure(175)));

    // The stop is asked for; the program still runs for a while and nobody has acted on it yet.
    ProgramStopping();
    CHECK(PublishedControls().exposure == 110);
    CHECK_FALSE(ShowPreview(window, WithExposure(175)));
    CHECK(PreviewProgram() == 0);
    // The teardown asks again; a program change inside it opens nothing either.
    ProgramStopping();
    ProgramChanging();
    CHECK(PreviewProgram() == 0);
    ProgramChanged();
    CHECK(PreviewProgram() == 0);
    CHECK_FALSE(ShowPreview(window, WithExposure(175)));
    CHECK(PublishedControls().exposure == 110);

    ProgramStarted();
    CHECK_FALSE(ShowPreview(window, WithExposure(175)));
    const u64 next = PreviewProgram();
    REQUIRE(next != 0);
    REQUIRE(ShowPreview(next, WithExposure(130)));
    CHECK(PublishedControls().exposure == 130);
}

TEST_CASE("HDR tuning preview: closed while one program is being replaced by another",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    // Program A runs on the values for all games; its window drags exposure to 175.
    PublishControls(WithExposure(110));
    const u64 window_a = PreviewProgram();
    REQUIRE(ShowPreview(window_a, WithExposure(175)));

    // The service thread starts the change and is held up before B's process and id are written.
    ProgramChanging();
    CHECK(PublishedControls().exposure == 110);
    // A window that opens inside that interval reads no number, so its rows show nothing ...
    const u64 inside = PreviewProgram();
    CHECK(inside == 0);
    CHECK_FALSE(ShowPreview(inside, WithExposure(160)));
    // ... and the window of A is refused there too, to show and to end.
    CHECK_FALSE(ShowPreview(window_a, WithExposure(175)));
    CHECK_FALSE(EndPreview(window_a));
    CHECK(PublishedControls().exposure == 110);

    // B is current. Neither the number read before the interval nor the one read inside it
    // shows over B, on any later try.
    ProgramChanged();
    CHECK_FALSE(ShowPreview(window_a, WithExposure(175)));
    CHECK_FALSE(ShowPreview(inside, WithExposure(160)));
    CHECK_FALSE(EndPreview(window_a));
    CHECK(PublishedControls().exposure == 110);

    // A window built after the change is B's.
    const u64 window_b = PreviewProgram();
    REQUIRE(window_b != 0);
    REQUIRE(window_b != window_a);
    REQUIRE(ShowPreview(window_b, WithExposure(90)));
    CHECK_FALSE(ShowPreview(window_a, WithExposure(175)));
    CHECK_FALSE(EndPreview(window_a));
    CHECK(PublishedControls().exposure == 90);
    REQUIRE(EndPreview(window_b));
    CHECK(PublishedControls().exposure == 110);
}

TEST_CASE("HDR tuning preview: the end of a program change does not undo a stop asked inside it",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));
    const u64 window = PreviewProgram();
    REQUIRE(ShowPreview(window, WithExposure(175)));

    ProgramChanging();
    // Another thread asks for the stop while the change is under way.
    ProgramStopping();
    ProgramChanged();
    CHECK(PreviewProgram() == 0);
    CHECK_FALSE(ShowPreview(window, WithExposure(175)));
    CHECK(PublishedControls().exposure == 110);

    // And a program that starts inside a change stays closed until the change is over.
    ProgramChanging();
    ProgramStarted();
    CHECK(PreviewProgram() == 0);
    ProgramChanged();
    const u64 next = PreviewProgram();
    REQUIRE(next != 0);
    REQUIRE(ShowPreview(next, WithExposure(130)));
    CHECK(PublishedControls().exposure == 130);
}

TEST_CASE("HDR tuning preview: a stop request closes it before the frontend is told",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));
    // Scratch: the users of this system are not read from the shared file and none is written.
    Core::System system{Service::Account::ProfileStorage::Scratch};

    // The running program asks to exit (Core::System::Exit). The frontend's callback stands for
    // both consumers of that request, neither of which has done anything yet when it runs.
    const u64 window = PreviewProgram();
    REQUIRE(ShowPreview(window, WithExposure(175)));
    u64 number_at_request = 1;
    bool shown_at_request = true;
    u32 picture_at_request = 0;
    u32 requests = 0;
    system.RegisterExitCallback([&] {
        ++requests;
        number_at_request = PreviewProgram();
        shown_at_request = ShowPreview(window, WithExposure(175));
        picture_at_request = PublishedControls().exposure;
    });
    system.Exit();
    REQUIRE(requests == 1);
    CHECK(number_at_request == 0);
    CHECK_FALSE(shown_at_request);
    CHECK(picture_at_request == 110);
    // Still closed while the interface and the emulation thread have yet to act.
    CHECK(PreviewProgram() == 0);
    CHECK_FALSE(ShowPreview(window, WithExposure(175)));
    CHECK_FALSE(EndPreview(window));
    CHECK(PublishedControls().exposure == 110);

    // The stop asked for by the frontend (Core::System::SetShuttingDown) closes it the same way,
    // and clearing that flag for the next launch opens nothing: only a started program does.
    ProgramStarted();
    const u64 next = PreviewProgram();
    REQUIRE(ShowPreview(next, WithExposure(130)));
    system.SetShuttingDown(true);
    CHECK(PublishedControls().exposure == 110);
    CHECK(PreviewProgram() == 0);
    CHECK_FALSE(ShowPreview(next, WithExposure(130)));
    system.SetShuttingDown(false);
    CHECK(PreviewProgram() == 0);
    CHECK_FALSE(ShowPreview(next, WithExposure(130)));
    CHECK(PublishedControls().exposure == 110);
}

TEST_CASE("HDR tuning preview: closing a window publishes nothing",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));

    // A live window closes with its values applied: the settings are published under the
    // preview, then the preview ends. The applied values show before and after.
    const u64 live = PreviewProgram();
    REQUIRE(ShowPreview(live, WithExposure(160)));
    PublishControls(WithExposure(160));
    CHECK(PublishedControls().exposure == 160);
    REQUIRE(EndPreview(live));
    CHECK(PublishedControls().exposure == 160);
    CHECK(AppliedControls().exposure == 160);

    // A window drags, the program is replaced, and the window closes without another change:
    // its end is refused, and neither set is touched by it.
    const u64 stale = PreviewProgram();
    REQUIRE(ShowPreview(stale, WithExposure(175)));
    ProgramChanging();
    ProgramChanged();
    PublishControls(WithExposure(140));
    CHECK_FALSE(EndPreview(stale));
    CHECK(PublishedControls().exposure == 140);
    CHECK(AppliedControls().exposure == 140);

    // The same after the program stopped: the store of an idle program is not written.
    const u64 stopped = PreviewProgram();
    REQUIRE(ShowPreview(stopped, WithExposure(175)));
    ProgramStopping();
    CHECK_FALSE(EndPreview(stopped));
    CHECK(PublishedControls().exposure == 140);
    CHECK(AppliedControls().exposure == 140);
}

TEST_CASE("HDR tuning preview: the old window is refused on every try from the change on",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(110));
    const u64 window = PreviewProgram();
    REQUIRE(ShowPreview(window, WithExposure(175)));

    // The window keeps sending from its thread while the program is replaced on another. It also
    // reads a number on every round, as a window that opens just then would, and tries with it.
    // A try that started after ProgramChanging returned must be refused, inside the change and
    // after it, and the store must give the applied set from then on. What a frame presents that
    // took its copy before is not checked here.
    std::atomic<bool> stop{false};
    // 0 before the change, 1 inside it, 2 while it ends (not counted), 3 after it has ended
    std::atomic<u32> phase{0};
    std::atomic<u32> tries_before{0};
    std::atomic<u32> tries_inside{0};
    std::atomic<u32> tries_after{0};
    std::atomic<u32> old_accepted{0};
    std::atomic<u32> numbers_inside{0};
    std::thread sender{[&] {
        while (!stop.load()) {
            const u32 at = phase.load();
            const u64 fresh = PreviewProgram();
            const bool shown = ShowPreview(window, WithExposure(175));
            if (at == 0) {
                ++tries_before;
                continue;
            }
            if (shown) {
                ++old_accepted;
            }
            if (at == 1) {
                ++tries_inside;
                // Phase 1 ends before ProgramChanged is called: a number only counts as read
                // inside while the change was still under way after it was read.
                if (fresh != 0 && phase.load() == 1) {
                    ++numbers_inside;
                }
            } else if (at == 3) {
                // This try began after ProgramChanged had returned.
                ++tries_after;
            }
        }
    }};
    while (tries_before.load() == 0) {
        std::this_thread::yield();
    }
    u32 wrong = 0;
    ProgramChanging();
    phase.store(1);
    while (tries_inside.load() < 1000) {
        if (PublishedControls().exposure != 110) {
            ++wrong;
        }
    }
    // The end of the change is a phase of its own: a try that overlaps ProgramChanged is counted
    // neither as inside nor as after (it must still be refused). After counts from its return.
    phase.store(2);
    ProgramChanged();
    phase.store(3);
    while (tries_after.load() < 1000) {
        if (PublishedControls().exposure != 110) {
            ++wrong;
        }
    }
    stop.store(true);
    sender.join();
    REQUIRE(tries_before.load() > 0);
    REQUIRE(tries_inside.load() >= 1000);
    REQUIRE(tries_after.load() >= 1000);
    CHECK(old_accepted.load() == 0);
    CHECK(numbers_inside.load() == 0);
    CHECK(wrong == 0);
    CHECK(PublishedControls().exposure == 110);
}

TEST_CASE("HDR tuning rows: an edit for all games is stored when a game with its own value started",
          "[video_core][hdr_tuning]") {
    auto& exposure = Settings::values.hdr_exposure;
    const SettingRestore restore{exposure};
    const SettingRestore restore_switch{Settings::values.hdr_tuning};
    const SettingRestore restore_profile{Settings::values.hdr_profile};
    Settings::values.hdr_tuning.SetGlobal(true);
    Settings::values.hdr_tuning.SetValue(true);
    Settings::values.hdr_profile.SetGlobal(true);
    Settings::values.hdr_profile.SetValue(Settings::HdrProfile::Custom);
    // The window opens on the value for all games, 100, and the row is moved to 160.
    exposure.SetGlobal(true);
    exposure.SetValue(100);
    const bool global_at_entry = exposure.UsingGlobal();
    REQUIRE(global_at_entry);
    // Another game starts under the open window and loads its own 140.
    exposure.SetGlobal(false);
    exposure.SetValue(140);

    StoreForAllGames(exposure, global_at_entry, "160");
    // The edit is in the value for all games; the running game keeps using its own.
    CHECK(exposure.GetValue(true) == 160);
    CHECK_FALSE(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 140);
    CHECK(exposure.ToStringGlobal() == "160");
    // What gets published is still the running game's value.
    CHECK(ControlsFromSettings().exposure == 140);
}

TEST_CASE("HDR tuning rows: a row that showed a game's own value is never stored for all games",
          "[video_core][hdr_tuning]") {
    auto& exposure = Settings::values.hdr_exposure;
    const SettingRestore restore{exposure};
    // The window opens while a game uses its own 140: the row shows 140 and is locked.
    exposure.SetGlobal(true);
    exposure.SetValue(100);
    exposure.SetGlobal(false);
    exposure.SetValue(140);
    const bool global_at_entry = exposure.UsingGlobal();
    REQUIRE_FALSE(global_at_entry);
    // The game stops under the open window: the value for all games is used again.
    exposure.SetGlobal(true);

    StoreForAllGames(exposure, global_at_entry, "140");
    CHECK(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 100);

    // And while the game still runs: neither value changes.
    exposure.SetGlobal(false);
    StoreForAllGames(exposure, global_at_entry, "140");
    CHECK_FALSE(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 140);
    CHECK(exposure.GetValue(true) == 100);
}

TEST_CASE("HDR tuning rows: with no game change the row is stored as before",
          "[video_core][hdr_tuning]") {
    auto& values = Settings::values;
    const SettingRestore restore_exposure{values.hdr_exposure};
    const SettingRestore restore_switch{values.hdr_tuning};
    const SettingRestore restore_profile{values.hdr_profile};
    values.hdr_exposure.SetGlobal(true);
    values.hdr_tuning.SetGlobal(true);
    values.hdr_profile.SetGlobal(true);
    values.hdr_exposure.SetValue(100);
    values.hdr_tuning.SetValue(false);
    values.hdr_profile.SetValue(Settings::HdrProfile::Custom);

    StoreForAllGames(values.hdr_exposure, true, "160");
    StoreForAllGames(values.hdr_tuning, true, "true");
    StoreForAllGames(values.hdr_profile, true,
                     std::to_string(static_cast<u32>(Settings::HdrProfile::Neutral)));
    CHECK(values.hdr_exposure.UsingGlobal());
    CHECK(values.hdr_exposure.GetValue() == 160);
    CHECK(values.hdr_tuning.GetValue());
    CHECK(values.hdr_profile.GetValue() == Settings::HdrProfile::Neutral);
    CHECK(TuningUsesGlobalValues());
}

TEST_CASE("HDR tuning rows: after a launch that was given up the row is the one for all games",
          "[video_core][hdr_tuning]") {
    const SelectionsRestore selections;
    auto& exposure = Settings::values.hdr_exposure;
    const SettingRestore restore{exposure};
    const bool squashed = Settings::values.use_squashed_iterated_blend;
    // All games: 100. A launch loads game A's own 140 and is then given up (user selection
    // cancelled): the interface puts the settings for all games back, as it does when a game
    // stops (Settings::RestoreGlobalState with nothing powered on).
    exposure.SetGlobal(true);
    exposure.SetValue(100);
    exposure.SetGlobal(false);
    exposure.SetValue(140);
    Settings::RestoreGlobalState(false);
    Settings::values.use_squashed_iterated_blend = squashed;

    // The window for all games opens with nothing running: the row starts at 100 ...
    const bool global_at_entry = exposure.UsingGlobal();
    REQUIRE(global_at_entry);
    CHECK(exposure.GetValue() == 100);
    // ... its edit to 160 is kept ...
    StoreForAllGames(exposure, global_at_entry, "160");
    CHECK(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 160);
    CHECK(exposure.ToStringGlobal() == "160");
    // ... and A's own value is still 140.
    exposure.SetGlobal(false);
    CHECK(exposure.GetValue() == 140);

    // Without that restore the same row showed A's 140 and its edit was dropped.
    exposure.SetGlobal(true);
    exposure.SetValue(100);
    exposure.SetGlobal(false);
    const bool own_at_entry = exposure.UsingGlobal();
    REQUIRE_FALSE(own_at_entry);
    StoreForAllGames(exposure, own_at_entry, "160");
    CHECK(exposure.GetValue(true) == 100);
}

TEST_CASE("HDR tuning preview: a second settings window is not built while one is open",
          "[video_core][hdr_tuning]") {
    const PreviewCase preview_case;
    PublishControls(WithExposure(100));
    SettingsEntry entry;

    // The window for all games is open over a running game and its row is dragged to 160. The
    // shortcut for the settings is pressed again on the controller: the request is queued and
    // arrives inside the window's event loop.
    u32 built = 0;
    bool second = true;
    bool third = true;
    REQUIRE(OpenSettings(entry, false, [&](TuningTab& outer) {
        ++built;
        REQUIRE(outer.Show(160));
        second = OpenSettings(entry, false, [&](TuningTab&) { ++built; });
        // The dropped request released nothing, so the next one is dropped too ...
        CHECK(entry.Held());
        third = OpenSettings(entry, false, [&](TuningTab&) { ++built; });
        CHECK(entry.Held());
        // ... and the open window still shows, and can go on showing.
        CHECK(PublishedControls().exposure == 160);
        CHECK(outer.Show(170));
        CHECK(PublishedControls().exposure == 170);
    }));
    CHECK_FALSE(second);
    CHECK_FALSE(third);
    CHECK(built == 1);
    // The window is destroyed: its preview ended, the entry is free.
    CHECK(PublishedControls().exposure == 100);
    CHECK_FALSE(entry.Held());

    // Opening the settings again afterwards works as ever.
    REQUIRE(OpenSettings(entry, false, [&](TuningTab& again) {
        ++built;
        REQUIRE(again.Show(130));
        CHECK(PublishedControls().exposure == 130);
    }));
    CHECK(built == 2);
    CHECK(PublishedControls().exposure == 100);
    CHECK_FALSE(entry.Held());

    // Without the entry the second window was built, and closing it untouched took the first
    // one's preview away: the row at 160, the picture at 100.
    {
        const TuningTab outer;
        REQUIRE(outer.Show(160));
        { const TuningTab inner; }
        CHECK(PublishedControls().exposure == 100);
    }
}

TEST_CASE("HDR tuning rows: no settings window is built while a launch is on its way",
          "[video_core][hdr_tuning]") {
    const SelectionsRestore selections;
    auto& exposure = Settings::values.hdr_exposure;
    const SettingRestore restore{exposure};
    const bool squashed = Settings::values.use_squashed_iterated_blend;
    SettingsEntry entry;
    u32 built = 0;

    // All games: 100. A launch begins (MainWindow::BootGame sets boot_in_progress), loads game
    // A's own 140 and asks which user plays.
    exposure.SetGlobal(true);
    exposure.SetValue(100);
    bool launch_in_progress = true;
    exposure.SetGlobal(false);
    exposure.SetValue(140);

    // The settings are asked for while that question is open: no window.
    CHECK_FALSE(OpenSettings(entry, launch_in_progress, [&](TuningTab&) { ++built; }));
    CHECK(built == 0);
    CHECK_FALSE(entry.Held());
    // Built there, its row showed A's 140 as the value for all games and its edit was dropped.
    {
        const bool own_at_entry = exposure.UsingGlobal();
        REQUIRE_FALSE(own_at_entry);
        StoreForAllGames(exposure, own_at_entry, "160");
        CHECK(exposure.GetValue(true) == 100);
    }

    // The question is cancelled: the launch puts the settings for all games back and is over.
    Settings::RestoreGlobalState(false);
    Settings::values.use_squashed_iterated_blend = squashed;
    launch_in_progress = false;

    // Now the window is built, on the value for all games, and its edit is kept.
    REQUIRE(OpenSettings(entry, launch_in_progress, [&](TuningTab&) {
        ++built;
        const bool global_at_entry = exposure.UsingGlobal();
        REQUIRE(global_at_entry);
        CHECK(exposure.GetValue() == 100);
        StoreForAllGames(exposure, global_at_entry, "160");
    }));
    CHECK(built == 1);
    CHECK(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 160);
    // A's own value is still 140.
    exposure.SetGlobal(false);
    CHECK(exposure.GetValue() == 140);
    exposure.SetGlobal(true);

    // A window that was open before the launch began keeps its entry through it.
    REQUIRE(OpenSettings(entry, false, [&](TuningTab&) {
        ++built;
        launch_in_progress = true;
        CHECK_FALSE(OpenSettings(entry, launch_in_progress, [&](TuningTab&) { ++built; }));
        CHECK(entry.Held());
        launch_in_progress = false;
    }));
    CHECK(built == 2);
    CHECK_FALSE(entry.Held());
}

TEST_CASE("HDR tuning rows: no settings window is built while a game session is ending",
          "[video_core][hdr_tuning]") {
    const SelectionsRestore selections;
    auto& exposure = Settings::values.hdr_exposure;
    const SettingRestore restore{exposure};
    SettingsEntry entry;
    u32 built = 0;
    const auto count = [&](TuningTab&) { ++built; };
    // Both ways in ask the same question (MainWindow::SettingsEntryClosed): the window for all
    // games, and the window of the running game, which asks before it looks that game up.
    const auto both_refused = [&](const SettingsEntry::Session& now) {
        const bool all_games = OpenSettings(entry, SettingsEntry::Closed(now), count);
        const bool this_game = OpenSettings(entry, SettingsEntry::Closed(now), count);
        return !all_games && !this_game && !entry.Held();
    };

    // Nothing runs: open. A launch: closed.
    CHECK_FALSE(SettingsEntry::Closed({}));
    CHECK(SettingsEntry::Closed({.launch_in_progress = true}));

    // All games: 100. Game A runs on its own 140.
    exposure.SetGlobal(true);
    exposure.SetValue(100);
    exposure.SetGlobal(false);
    exposure.SetValue(140);
    SettingsEntry::Session session{.open = true, .powered_on = true};
    // While it runs a settings window opens as ever.
    REQUIRE(OpenSettings(entry, SettingsEntry::Closed(session), count));
    CHECK(built == 1);

    // The stop is asked for: by the interface (either way of stopping), or by the emulation
    // thread's teardown after the game asked to exit, before the interface heard of it.
    session.shutting_down = true;
    CHECK(both_refused(session));
    // The emulation thread has taken the program away; the interface has not cleaned up yet.
    session.powered_on = false;
    CHECK(both_refused(session));
    // Lost power alone closes it, whatever the flag says.
    session.shutting_down = false;
    CHECK(both_refused(session));
    session.shutting_down = true;
    CHECK(built == 1);

    // Asked only whether a launch is in progress, the request got in here. The core looks
    // idle, so the row is built enabled, on A's 140, and its edit to 160 is dropped.
    {
        REQUIRE_FALSE(session.launch_in_progress);
        const bool own_at_entry = exposure.UsingGlobal();
        REQUIRE_FALSE(own_at_entry);
        StoreForAllGames(exposure, own_at_entry, "160");
        CHECK(exposure.GetValue(true) == 100);
    }

    // The interface's cleanup begins: the session is no longer open, and the settings for all
    // games are not back yet.
    session.open = false;
    session.restoring = true;
    CHECK(both_refused(session));
    CHECK(built == 1);

    // They are back. The core's flag stays set until the next launch and must not keep the
    // settings shut while nothing runs.
    Settings::RestoreGlobalState(false);
    session.restoring = false;
    REQUIRE(session.shutting_down);
    REQUIRE_FALSE(session.powered_on);
    REQUIRE(OpenSettings(entry, SettingsEntry::Closed(session), [&](TuningTab&) {
        ++built;
        const bool global_at_entry = exposure.UsingGlobal();
        REQUIRE(global_at_entry);
        CHECK(exposure.GetValue() == 100);
        StoreForAllGames(exposure, global_at_entry, "160");
    }));
    CHECK(built == 2);
    CHECK(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 160);
    // A's own value is still 140.
    exposure.SetGlobal(false);
    CHECK(exposure.GetValue() == 140);
    exposure.SetGlobal(true);

    // A window that was open while the game ran keeps its entry through the whole stop; the
    // requests that arrive meanwhile are dropped and release nothing.
    session = {.open = true, .powered_on = true};
    REQUIRE(OpenSettings(entry, SettingsEntry::Closed(session), [&](TuningTab&) {
        ++built;
        session.shutting_down = true;
        CHECK_FALSE(OpenSettings(entry, SettingsEntry::Closed(session), count));
        session.powered_on = false;
        CHECK_FALSE(OpenSettings(entry, SettingsEntry::Closed(session), count));
        session.open = false;
        session.restoring = true;
        CHECK_FALSE(OpenSettings(entry, SettingsEntry::Closed(session), count));
        session.restoring = false;
        // Restored, but the first window is still open.
        CHECK_FALSE(OpenSettings(entry, SettingsEntry::Closed(session), count));
        CHECK(entry.Held());
    }));
    CHECK(built == 3);
    CHECK_FALSE(entry.Held());
    REQUIRE(OpenSettings(entry, SettingsEntry::Closed(session), count));
    CHECK(built == 4);
}

TEST_CASE("HDR tuning rows: a row on a game's own value stays locked when the core stops under "
          "the window being built",
          "[video_core][hdr_tuning]") {
    const SelectionsRestore selections;
    auto& exposure = Settings::values.hdr_exposure;
    const SettingRestore restore{exposure};
    SettingsEntry entry;
    // How Widget builds a row of the settings for all games and stores it: one reading of
    // which value the setting uses, the lock from SettingsEntry::RowEditable, the store through
    // StoreForAllGames. exposure can be changed while a game runs and can hold a game's own
    // value.
    struct Row {
        bool global_at_entry;
        bool editable;
    };
    const auto build_row = [&](bool idle) {
        const bool global_at_entry = exposure.UsingGlobal();
        return Row{global_at_entry, SettingsEntry::RowEditable(idle, exposure.RuntimeModifiable(),
                                                               exposure.Switchable(),
                                                               global_at_entry)};
    };
    REQUIRE(exposure.RuntimeModifiable());
    REQUIRE(exposure.Switchable());

    // All games: 100. Game A runs on its own 140.
    exposure.SetGlobal(true);
    exposure.SetValue(100);
    exposure.SetGlobal(false);
    exposure.SetValue(140);
    SettingsEntry::Session session{.open = true, .powered_on = true};

    bool edited = false;
    REQUIRE(OpenSettings(entry, SettingsEntry::Closed(session), [&](TuningTab&) {
        // The request is admitted while the game runs. Before the builder looks at the core,
        // the game asks to exit and the emulation thread takes the program away. The interface
        // has done nothing yet: the game's own values are still in use.
        session.shutting_down = true;
        session.powered_on = false;
        const bool idle = !session.powered_on;
        REQUIRE(idle);
        const Row row = build_row(idle);
        CHECK_FALSE(row.global_at_entry);
        // The row shows A's 140 and is locked, although the core looks idle.
        CHECK_FALSE(row.editable);
        CHECK(exposure.GetValue() == 140);

        // The same row by the rule before this repair (locked only if the builder saw a
        // running core) was editable here.
        const bool editable_before = (idle || exposure.RuntimeModifiable()) &&
                                     (idle || exposure.UsingGlobal());
        CHECK(editable_before);

        // The interface's cleanup runs inside the window's event loop.
        session.open = false;
        Settings::RestoreGlobalState(false);
        // The locked row cannot be moved; the window is accepted with what it shows.
        edited = row.editable;
        StoreForAllGames(exposure, row.global_at_entry, "140");
    }));
    CHECK_FALSE(edited);
    // Nothing was written: all games still 100, A's own still 140.
    CHECK(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 100);
    exposure.SetGlobal(false);
    CHECK(exposure.GetValue() == 140);
    exposure.SetGlobal(true);

    // What the editable row of before did with an edit to 160, accepted after the cleanup:
    // the store dropped it (the fault) ...
    StoreForAllGames(exposure, false, "160");
    CHECK(exposure.GetValue() == 100);
    // ... where 3b53dbc9, which asked at accept time, wrote it.
    if (exposure.UsingGlobal()) {
        exposure.LoadString("160");
    }
    CHECK(exposure.GetValue() == 160);
    exposure.SetValue(100);

    // A window opened now, with nothing running, has the row on 100 and editable; its edit to
    // 160 is stored and A's own 140 is untouched.
    REQUIRE(OpenSettings(entry, SettingsEntry::Closed(session), [&](TuningTab&) {
        const Row row = build_row(!session.powered_on);
        REQUIRE(row.global_at_entry);
        REQUIRE(row.editable);
        CHECK(exposure.GetValue() == 100);
        StoreForAllGames(exposure, row.global_at_entry, "160");
    }));
    CHECK(exposure.UsingGlobal());
    CHECK(exposure.GetValue() == 160);
    exposure.SetGlobal(false);
    CHECK(exposure.GetValue() == 140);
    exposure.SetGlobal(true);

    // The rule in every state. Nothing running: every row editable. A running game: a row on
    // the value for all games is editable if the setting can change while a game runs; a row
    // on the game's own value never is. A row outside the settings for all games, or of a
    // setting without own values, is not concerned.
    CHECK(SettingsEntry::RowEditable(true, false, true, true));
    CHECK(SettingsEntry::RowEditable(true, true, true, true));
    CHECK(SettingsEntry::RowEditable(false, true, true, true));
    CHECK_FALSE(SettingsEntry::RowEditable(false, false, true, true));
    CHECK_FALSE(SettingsEntry::RowEditable(false, true, true, false));
    CHECK_FALSE(SettingsEntry::RowEditable(true, true, true, false));
    CHECK_FALSE(SettingsEntry::RowEditable(true, false, true, false));
    CHECK(SettingsEntry::RowEditable(true, false, false, false));
    CHECK(SettingsEntry::RowEditable(false, true, false, false));
    CHECK_FALSE(SettingsEntry::RowEditable(false, false, false, true));
}

TEST_CASE("HDR tuning rows: the offer of the running game's settings ends with its session",
          "[video_core][hdr_tuning]") {
    // The window for all games offers "Running game" for the session it was built in
    // (MainWindow::OpenGlobalConfiguration) and can stay open past it.
    const int session_a = 0;
    const int session_b = 0;
    // The session still runs: the hand-over is good.
    CHECK(SettingsEntry::SameSession(true, &session_a, &session_a));
    // The game exited and was cleaned up under the open window: nothing runs.
    CHECK_FALSE(SettingsEntry::SameSession(false, nullptr, nullptr));
    CHECK_FALSE(SettingsEntry::SameSession(false, &session_a, &session_a));
    // Another game was started since: not the session the offer was made for, also when the
    // new one sits where the old one was (the offer's pointer went null with its session).
    CHECK_FALSE(SettingsEntry::SameSession(true, &session_a, &session_b));
    CHECK_FALSE(SettingsEntry::SameSession(true, nullptr, &session_b));
}

TEST_CASE("HDR tuning preview: a profile means in the window what it means in the settings",
          "[video_core][hdr_tuning]") {
    Controls custom{};
    custom.tone_mapper = Id(Mapper::Clip);
    custom.exposure = 150;
    custom.sdr_to_hdr = 1;

    // Off: no tuning, whatever the profile.
    CHECK_FALSE(ResolveControls(false, Settings::HdrProfile::RenoDxZelda, custom).enabled);
    CHECK(MakeParams(ResolveControls(false, Settings::HdrProfile::Custom, custom), true, false, true)
              .flags == 0);
    // RenoDX Zelda and Neutral ignore the controls below them.
    Controls c = ResolveControls(true, Settings::HdrProfile::RenoDxZelda, custom);
    CHECK(c.enabled);
    CHECK(c.tone_mapper == Id(Mapper::PsychoV));
    CHECK(c.gamma == 1);
    CHECK(c.exposure == 100);
    c = ResolveControls(true, Settings::HdrProfile::Neutral, custom);
    CHECK(c.enabled);
    CHECK(MakeParams(c, true, false, true).flags == 0);
    // Custom: the controls, switched on.
    c = ResolveControls(true, Settings::HdrProfile::Custom, custom);
    CHECK(c.enabled);
    CHECK(c.tone_mapper == Id(Mapper::Clip));
    CHECK(c.exposure == 150);
}

TEST_CASE("HDR tuning preview: only while no tuning setting holds a game's own value",
          "[video_core][hdr_tuning]") {
    auto& values = Settings::values;
    REQUIRE(TuningUsesGlobalValues());
    const auto own = [](auto& setting) {
        setting.SetGlobal(false);
        const bool global = TuningUsesGlobalValues();
        setting.SetGlobal(true);
        return !global;
    };
    CHECK(own(values.hdr_tuning));
    CHECK(own(values.hdr_profile));
    CHECK(own(values.hdr_tone_mapper));
    CHECK(own(values.hdr_tone_scaling));
    CHECK(own(values.hdr_working_space));
    CHECK(own(values.hdr_hue_processor));
    CHECK(own(values.hdr_white_clip));
    CHECK(own(values.hdr_hue_correction));
    CHECK(own(values.hdr_gamma_correction));
    CHECK(own(values.hdr_sdr_to_hdr));
    CHECK(own(values.hdr_sdr_boost));
    CHECK(own(values.hdr_exposure));
    CHECK(own(values.hdr_highlights));
    CHECK(own(values.hdr_shadows));
    CHECK(own(values.hdr_contrast));
    CHECK(own(values.hdr_saturation));
    CHECK(own(values.hdr_highlight_saturation));
    CHECK(own(values.hdr_blowout));
    CHECK(own(values.hdr_flare));
    CHECK(TuningUsesGlobalValues());
}
