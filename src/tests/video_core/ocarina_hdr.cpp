// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string_view>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "video_core/ocarina_hdr.h"

namespace {

using Catch::Approx;
using namespace VideoCommon::OcarinaHdr;

using Color = std::array<float, 3>;

/// The four numbers the game hands its HDR tone mapping. The values used below are examples for the
/// shape of the curve; what the game sends is not known here.
struct Shoulder {
    float knee;       ///< up to here the picture equals the SDR one
    float peak;       ///< the largest value, in the picture's own numbers
    float power;      ///< how the shoulder bends
    float saturation; ///< more colour where the shoulder brightens
};

/// The curve the game uses in SDR and HDR (Narkowicz' fit of ACES), one channel.
float Fit(float x) {
    return std::clamp(x * (2.51f * x + 0.03f) / (x * (2.43f * x + 0.59f) + 0.14f), 0.0f, 1.0f);
}

/// What the game's HDR passes do with the SDR result.
Color Extend(const Color& sdr, const Shoulder& c) {
    const float light = 0.2989f * sdr[0] + 0.5866f * sdr[1] + 0.1144f * sdr[2];
    float out = light;
    if (light >= c.knee) {
        const float range = 1.000001f - c.knee;
        const float x = (light - c.knee) / range;
        const float height = (c.peak - c.knee) / range;
        out = c.knee + range * (height * x /
                                (1.0f + (height - 1.0f) * std::pow(std::abs(1.0f - x), c.power)));
    }
    const float colour = 1.0f + (out - light) * c.saturation;
    Color result{};
    for (size_t i = 0; i < 3; ++i) {
        const float value = out * (1.0f + colour * (sdr[i] / (light + 0.000001f) - 1.0f));
        result[i] = std::min(std::max(0.0f, value), c.peak);
    }
    return result;
}

Color Grey(float x) {
    return {Fit(x), Fit(x), Fit(x)};
}

constexpr Shoulder EXAMPLE{0.5f, 4.0f, 1.5f, 0.2f};

} // namespace

TEST_CASE("OoT HDR: the switch is off unless it is 1, 2 or 3", "[video_core][ocarina]") {
    STATIC_REQUIRE(ParseMode(0) == Mode::Off);
    STATIC_REQUIRE(ParseMode(1) == Mode::On);
    STATIC_REQUIRE(ParseMode(2) == Mode::OnMeasured);
    STATIC_REQUIRE(ParseMode(3) == Mode::MeasureOnly);
    STATIC_REQUIRE(ParseMode(4) == Mode::Off);
    STATIC_REQUIRE(ParseMode(-1) == Mode::Off);
}

TEST_CASE("OoT HDR: without the switch the setting HDR output decides, with it the switch does",
          "[video_core][ocarina]") {
    STATIC_REQUIRE(ChooseMode(NOT_SET, false) == Mode::Off);
    STATIC_REQUIRE(ChooseMode(NOT_SET, true) == Mode::On);
    for (const bool hdr_output : {false, true}) {
        CHECK(ChooseMode(0, hdr_output) == Mode::Off);
        CHECK(ChooseMode(1, hdr_output) == Mode::On);
        CHECK(ChooseMode(2, hdr_output) == Mode::OnMeasured);
        CHECK(ChooseMode(3, hdr_output) == Mode::MeasureOnly);
        CHECK(ChooseMode(4, hdr_output) == Mode::Off);
        CHECK(ChooseMode(-1, hdr_output) == Mode::Off);
    }
    // The setting alone never measures.
    STATIC_REQUIRE_FALSE(Measures(ChooseMode(NOT_SET, true)));
    // The switch over a setting that is Off: the game is told SDR then, so the picture stays as it is.
    STATIC_REQUIRE(ChooseWay(ChooseMode(1, false), true, false, true, false) == Way::SdrDisplay);
    if (std::getenv("HEADCHI_ZELDA_HDR") == nullptr) {
        CHECK(SwitchValue() == NOT_SET);
        CHECK(RunMode(false) == Mode::Off);
        CHECK(RunMode(true) == Mode::On);
        CHECK_FALSE(Measuring());
    }
}

TEST_CASE("OoT HDR: only the two test values measure", "[video_core][ocarina]") {
    STATIC_REQUIRE_FALSE(Measures(Mode::Off));
    STATIC_REQUIRE_FALSE(Measures(Mode::On));
    STATIC_REQUIRE(Measures(Mode::OnMeasured));
    STATIC_REQUIRE(Measures(Mode::MeasureOnly));
}

TEST_CASE("OoT HDR: anything that isn't DLSS in HDR on an HDR display goes the way of 0",
          "[video_core][ocarina]") {
    // mode, dlss, motion view, DLSS may work in HDR, the game was told HDR
    STATIC_REQUIRE(ChooseWay(Mode::On, true, false, true, true) == Way::Hdr);
    STATIC_REQUIRE(ChooseWay(Mode::OnMeasured, true, false, true, true) == Way::Hdr);
    STATIC_REQUIRE(ChooseWay(Mode::Off, true, false, true, true) == Way::SwitchOff);
    STATIC_REQUIRE(ChooseWay(Mode::MeasureOnly, true, false, true, true) == Way::SwitchOff);
    STATIC_REQUIRE(ChooseWay(Mode::On, false, false, true, true) == Way::NotDlss);
    STATIC_REQUIRE(ChooseWay(Mode::On, true, true, true, true) == Way::MotionView);
    // EDEN_NX2_DLSS_HDR=0: linear light must not reach DLSS's SDR mode.
    STATIC_REQUIRE(ChooseWay(Mode::On, true, false, false, true) == Way::DlssSdr);
    STATIC_REQUIRE(ChooseWay(Mode::OnMeasured, true, false, false, true) == Way::DlssSdr);
    STATIC_REQUIRE(ChooseWay(Mode::On, true, false, true, false) == Way::SdrDisplay);
}

TEST_CASE("OoT HDR: the game's SDR and HDR programs are told apart", "[video_core][ocarina]") {
    STATIC_REQUIRE(FindGameProgram(0) == GAME_PROGRAMS.size());
    STATIC_REQUIRE(FindGameProgram(0x3ddfb1d7a854c849ULL) == GAME_PROGRAMS.size()); // its fog
    for (std::size_t i = 0; i < GAME_PROGRAMS.size(); ++i) {
        CHECK(FindGameProgram(GAME_PROGRAMS[i].hash) == i); // each hash once
    }
    const auto hdr = [](std::uint64_t hash) {
        return std::string_view{GAME_PROGRAMS[FindGameProgram(hash)].text}.starts_with("HDR");
    };
    CHECK_FALSE(hdr(0xbded5ce917183214ULL));
    CHECK_FALSE(hdr(0x6cb06edf14be1d79ULL));
    CHECK_FALSE(hdr(0xb1241f3de67311d3ULL));
    CHECK_FALSE(hdr(0x84febe2961ed9ac1ULL));
    CHECK_FALSE(hdr(0xa39986d351a37cb4ULL));
    CHECK_FALSE(hdr(0x52402d8e8ab55263ULL));
    CHECK(hdr(0x3ac011bd2d772994ULL));
    CHECK(hdr(0x96d6efdbfe52605cULL));
    CHECK(hdr(0x5b1e35e21d880a91ULL));
    for (const GameProgram& program : GAME_PROGRAMS) {
        CHECK(std::string_view{program.text}.ends_with("last pass") == program.last_pass);
    }
}

TEST_CASE("OoT HDR: what a frame recorded is told for that frame only", "[video_core][ocarina]") {
    constexpr std::string_view none = "none of the game's HDR and SDR programs";
    const std::size_t tone = FindGameProgram(0x3ac011bd2d772994ULL);
    const std::size_t last = FindGameProgram(0x5b1e35e21d880a91ULL);
    const int window = 0, other = 0; // two images
    RecordedPrograms recorded;
    CHECK(recorded.Text(0) == none);
    CHECK_FALSE(recorded.LastPassWrote(0, &window));

    recorded.Draw(7, tone, true, &other);
    CHECK_FALSE(recorded.LastPassWrote(7, &other)); // tone mapping is not the last pass
    recorded.Draw(7, last, true, &window);
    CHECK(recorded.Text(7) == "HDR tone mapping outdoors, HDR10 last pass");
    CHECK(recorded.LastPassWrote(7, &window));
    CHECK_FALSE(recorded.LastPassWrote(7, &other));
    CHECK_FALSE(recorded.LastPassWrote(7, nullptr));
    CHECK(recorded.Text(6) == none);
    CHECK(recorded.Text(8) == none);
    CHECK_FALSE(recorded.LastPassWrote(8, &window));

    // The next frame starts empty. A draw whose size only the card knows proves nothing.
    recorded.Draw(8, last, false, &window);
    CHECK(recorded.Text(7) == none);
    CHECK(recorded.Text(8) == "HDR10 last pass (size not known)");
    CHECK_FALSE(recorded.LastPassWrote(8, &window));
    recorded.Draw(8, last, true, nullptr); // no image known
    CHECK(recorded.Text(8) == "HDR10 last pass");
    CHECK_FALSE(recorded.LastPassWrote(8, nullptr));
}

TEST_CASE("OoT HDR: a 10-bit picture is only called HDR10 with PQ", "[video_core][ocarina]") {
    using Service::android::PixelFormat;
    using Tegra::ColorSpace;
    const auto text = [](PixelFormat format, ColorSpace space) {
        return std::string_view{WindowText(format, space)};
    };
    CHECK(text(PixelFormat::Rgba1010102, ColorSpace::RGB2020_PQ) == "10 bits, HDR10");
    CHECK(text(PixelFormat::Rgba1010102, ColorSpace::RGB709) == "10 bits, SDR");
    CHECK(text(PixelFormat::Rgba8888, ColorSpace::RGB709) == "8 bits, SDR");
    CHECK(text(PixelFormat::RgbaFp16, ColorSpace::RGB709_Linear) == "16 bit floats");
}

TEST_CASE("OoT HDR: the game's curve equals SDR below the knee", "[video_core][ocarina]") {
    for (float x = 0.0f; x < 20.0f; x += 0.01f) {
        const Color sdr = Grey(x);
        if (sdr[0] >= EXAMPLE.knee) {
            break;
        }
        CHECK(Extend(sdr, EXAMPLE)[0] == Approx(sdr[0]).margin(0.00001));
    }
    // With a peak of 1 there is no shoulder left: SDR everywhere.
    const Shoulder flat{0.5f, 1.0f, 1.5f, 0.2f};
    for (float x = 0.0f; x < 20.0f; x += 0.05f) {
        CHECK(Extend(Grey(x), flat)[0] == Approx(Fit(x)).margin(0.00001));
    }
}

TEST_CASE("OoT HDR: the game's curve rises to the display's peak and stops there",
          "[video_core][ocarina]") {
    float last = 0.0f;
    for (float x = 0.0f; x < 40.0f; x += 0.01f) {
        const float out = Extend(Grey(x), EXAMPLE)[0];
        CHECK(out >= last - 0.00001f);
        CHECK(out <= EXAMPLE.peak);
        last = out;
    }
    CHECK(last == Approx(EXAMPLE.peak).margin(0.001));
    // Continuous at the knee.
    const float below = Extend({0.4999f, 0.4999f, 0.4999f}, EXAMPLE)[0];
    const float above = Extend({0.5001f, 0.5001f, 0.5001f}, EXAMPLE)[0];
    CHECK(above - below < 0.01f);
}

TEST_CASE("OoT HDR: DLSS's input keeps what the cut at 1 would throw away",
          "[video_core][ocarina]") {
    bool above = false;
    for (float x = 0.0f; x < 20.0f; x += 0.05f) {
        const float light = Extend(Grey(x), EXAMPLE)[0];
        const float encoded = std::sqrt(light); // as the game hands it over
        CHECK(LinearInput(encoded) == Approx(light).margin(0.0001));
        const float cut = std::min(encoded, 1.0f); // ocarina_dlss_color.comp
        if (light > 1.0f) {
            above = true;
            CHECK(cut * cut == 1.0f);
        } else {
            CHECK(cut * cut == Approx(LinearInput(encoded)).margin(0.0001));
        }
    }
    CHECK(above);
}

TEST_CASE("OoT HDR: DLSS's input stays in range", "[video_core][ocarina]") {
    CHECK(LinearInput(-1.0f) == 0.0f);
    CHECK(LinearInput(0.0f) == 0.0f);
    CHECK(LinearInput(1.0f) == 1.0f);
    CHECK(LinearInput(2.0f) == 4.0f);
    CHECK(LinearInput(65408.0f) == LARGEST); // the largest shared exponent value
    CHECK(LinearInput(std::numeric_limits<float>::infinity()) == 0.0f);
    CHECK(LinearInput(-std::numeric_limits<float>::infinity()) == 0.0f);
    CHECK(LinearInput(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
}

TEST_CASE("OoT HDR: the measured words read as values", "[video_core][ocarina]") {
    std::array<std::uint32_t, ValueWords> words{};
    CHECK(ReadValues(words) == PictureValues{}); // DLSS failed: not measured
    words[LargestBits] = std::bit_cast<std::uint32_t>(2.25f);
    words[AboveOne] = 36864;
    words[WellAbove] = 3686;
    words[NotFinite] = 1;
    words[LightLow] = 3686399 * 4;
    words[Pixels] = 3686400; // 2560 x 1440
    const PictureValues values = ReadValues(words);
    CHECK(values.largest == 2.25f);
    CHECK(values.above_one == 36864);
    CHECK(values.well_above == 3686);
    CHECK(values.mean == Approx(0.25)); // of the finite pixels
    CHECK(values.not_finite == 1);
    CHECK(values.pixels == 3686400);
}

TEST_CASE("OoT HDR: the mean of a bright 4K picture does not wrap", "[video_core][ocarina]") {
    constexpr std::uint32_t pixels = 3840 * 2160;
    constexpr std::uint64_t light = std::uint64_t{pixels} * 64 * 16; // 64 everywhere
    STATIC_REQUIRE(light > std::numeric_limits<std::uint32_t>::max());
    std::array<std::uint32_t, ValueWords> words{};
    words[LightLow] = static_cast<std::uint32_t>(light);
    words[LightHigh] = static_cast<std::uint32_t>(light >> 32);
    words[Pixels] = pixels;
    CHECK(ReadValues(words).mean == Approx(64.0));
    words[NotFinite] = pixels; // nothing left to take a mean of
    CHECK(ReadValues(words).mean == 0.0);
}
