// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include "video_core/framebuffer_config.h"
#include "video_core/ocarina_upscale.h"

// The Legend of Zelda: Ocarina of Time in HDR. The game has tone mapping passes of its own for an HDR
// display: the same curve as in SDR up to a knee, then a shoulder up to a peak, so the picture they write
// can go above 1. Our DLSS input is cut at 1, which is right for the SDR picture. Without the cut whatever
// the game hands over above 1 stays.
namespace VideoCommon::OcarinaHdr {

/// HEADCHI_ZELDA_HDR (boot). Unset it follows the setting "HDR output" (ChooseMode).
enum class Mode : std::uint32_t {
    Off = 0,         ///< the picture is cut at 1
    On = 1,          ///< DLSS takes and gives linear light without the cut at 1, on an HDR display
    OnMeasured = 2,  ///< a test: as On, and the values around DLSS are read back and logged
    MeasureOnly = 3, ///< a test: the picture as with 0, and the same values logged
};

constexpr Mode ParseMode(int value) {
    return value >= 1 && value <= 3 ? static_cast<Mode>(value) : Mode::Off;
}

/// HEADCHI_ZELDA_HDR is unset or empty.
constexpr int NOT_SET = std::numeric_limits<int>::min();

/// The switch decides when it is set. Without it the setting "HDR output" does: Off is 0, On and Auto
/// are 1.
constexpr Mode ChooseMode(int value, bool hdr_output) {
    if (value != NOT_SET) {
        return ParseMode(value);
    }
    return hdr_output ? Mode::On : Mode::Off;
}

inline int SwitchValue() {
    static const int value = OcarinaSwitch::Read("HEADCHI_ZELDA_HDR", NOT_SET);
    return value;
}

/// `hdr_output`: the setting "HDR output" is not Off. It can change between two games of one run, so
/// only the switch is read once.
inline Mode RunMode(bool hdr_output) {
    return ChooseMode(SwitchValue(), hdr_output);
}

constexpr bool Measures(Mode mode) {
    return mode == Mode::OnMeasured || mode == Mode::MeasureOnly;
}

/// Whether this run measures: 2 or 3, which only the switch gives.
inline bool Measuring() {
    static const bool measuring = Measures(ChooseMode(SwitchValue(), false));
    return measuring;
}

/// How a frame goes to DLSS, and why not in HDR. Everything but Hdr is the way it goes with 0.
enum class Way : std::uint32_t {
    Hdr,
    SwitchOff,  ///< 0, or only measured
    NotDlss,    ///< FSR
    MotionView, ///< shows no picture
    DlssSdr,    ///< EDEN_NX2_DLSS_HDR=0 keeps DLSS in its SDR mode, whatever the picture is
    SdrDisplay, ///< the game was told that the display is SDR
};

constexpr Way ChooseWay(Mode mode, bool dlss, bool motion_view, bool dlss_hdr_allowed,
                        bool told_hdr) {
    if (mode == Mode::Off) {
        return Way::SwitchOff;
    }
    if (!dlss) {
        return Way::NotDlss;
    }
    if (motion_view) {
        return Way::MotionView;
    }
    if (mode == Mode::MeasureOnly) {
        return Way::SwitchOff;
    }
    if (!dlss_hdr_allowed) {
        return Way::DlssSdr;
    }
    return told_hdr ? Way::Hdr : Way::SdrDisplay;
}

constexpr const char* WayText(Way way) {
    switch (way) {
    case Way::Hdr:
        return "DLSS takes linear light without the cut at 1";
    case Way::SwitchOff:
        return "DLSS as before, only measured";
    case Way::NotDlss:
        return "as before, FSR is on";
    case Way::MotionView:
        return "as before, the motion view is on";
    case Way::DlssSdr:
        return "DLSS as before, EDEN_NX2_DLSS_HDR=0 keeps it in SDR";
    case Way::SdrDisplay:
        return "DLSS as before, the display is SDR";
    }
    return "";
}

/// The game's fragment programs that show whether it draws for an SDR or an HDR display.
struct GameProgram {
    std::uint64_t hash;
    const char* text;
    bool last_pass; ///< writes the picture the game presents
};
constexpr std::array GAME_PROGRAMS{
    GameProgram{0xbded5ce917183214ULL, "SDR tone mapping outdoors", false},
    GameProgram{0x6cb06edf14be1d79ULL, "SDR tone mapping indoors", false},
    GameProgram{0xb1241f3de67311d3ULL, "SDR tone mapping variant 1", false},
    GameProgram{0x84febe2961ed9ac1ULL, "SDR tone mapping variant 2", false},
    GameProgram{0xa39986d351a37cb4ULL, "SDR tone mapping variant 3", false},
    GameProgram{0x52402d8e8ab55263ULL, "SDR last pass", true},
    GameProgram{0x3ac011bd2d772994ULL, "HDR tone mapping outdoors", false},
    GameProgram{0x96d6efdbfe52605cULL, "HDR tone mapping indoors", false},
    GameProgram{0x5b1e35e21d880a91ULL, "HDR10 last pass", true},
};

/// Which of them a draw's fragment program is, GAME_PROGRAMS.size() for any other.
constexpr std::size_t FindGameProgram(std::uint64_t fragment_hash) {
    std::size_t index = 0;
    while (index < GAME_PROGRAMS.size() && GAME_PROGRAMS[index].hash != fragment_hash) {
        ++index;
    }
    return index;
}

/// What a presented picture holds. PQ is only set once the game asked and was told that the display is
/// HDR (Service::Nx2NativeImageColorSpace).
constexpr const char* WindowText(Service::android::PixelFormat format, Tegra::ColorSpace space) {
    using Service::android::PixelFormat;
    if (format == PixelFormat::Rgba1010102) {
        return space == Tegra::ColorSpace::RGB2020_PQ ? "10 bits, HDR10" : "10 bits, SDR";
    }
    return format == PixelFormat::RgbaFp16 ? "16 bit floats" : "8 bits, SDR";
}

/// Which of the game's programs were recorded for the card in the newest frame that had one. Only the
/// thread that records for the card uses it.
class RecordedPrograms {
public:
    /// `counted`: the draw's size was known and not zero. `target`: the image it writes.
    void Draw(std::uint64_t frame, std::size_t program, bool counted, const void* target) {
        if (frame_ != frame) {
            *this = {};
            frame_ = frame;
        }
        (counted ? counted_ : uncounted_)[program] = true;
        if (counted && GAME_PROGRAMS[program].last_pass) {
            last_target_ = target;
        }
    }

    /// Whether the frame's last pass wrote `image`.
    bool LastPassWrote(std::uint64_t frame, const void* image) const {
        return frame_ == frame && image != nullptr && last_target_ == image;
    }

    std::string Text(std::uint64_t frame) const {
        std::string text;
        for (std::size_t i = 0; frame_ == frame && i < GAME_PROGRAMS.size(); ++i) {
            if (counted_[i] || uncounted_[i]) {
                text += text.empty() ? "" : ", ";
                text += GAME_PROGRAMS[i].text;
                text += counted_[i] ? "" : " (size not known)";
            }
        }
        return text.empty() ? "none of the game's HDR and SDR programs" : text;
    }

private:
    std::optional<std::uint64_t> frame_;
    std::array<bool, GAME_PROGRAMS.size()> counted_{};
    std::array<bool, GAME_PROGRAMS.size()> uncounted_{};
    const void* last_target_{};
};

/// The game's picture as the presentation found it.
struct PresentSource {
    std::uint64_t frame;
    const void* image;
    Service::android::PixelFormat pixel_format;
    Tegra::ColorSpace color_space;
    std::uint32_t width;
    std::uint32_t height;
};

/// HEADCHI_ZELDA_HDR=2 and 3: ties what was drawn and what was presented to the measured frame.
struct Probe {
    // The thread that hands work to the scheduler.
    std::optional<std::uint64_t> measured_frame;
    std::optional<PresentSource> source;
    // The thread that records for the card.
    RecordedPrograms recorded;
};
inline Probe g_probe;

/// The largest value every channel of the R11G11B10 picture DLSS's result goes into holds.
constexpr float LARGEST = 64512.0f;

/// What DLSS gets for one channel: the game hands over the square root of linear light.
/// As in ocarina_dlss_color_hdr.comp, which drops the whole pixel for one bad channel.
constexpr float LinearInput(float encoded) {
    if ((std::bit_cast<std::uint32_t>(encoded) & 0x7f800000u) == 0x7f800000u) {
        return 0.0f;
    }
    const float value = encoded > 0.0f ? encoded : 0.0f;
    const float light = value * value;
    return light < LARGEST ? light : LARGEST;
}

/// ocarina_hdr_values.comp: what it writes for each picture. Linear light in the picture's own numbers;
/// how many nits 1 is depends on the game's last pass and is not known here.
enum ValueWord : std::uint32_t {
    LargestBits, ///< of all channels, as float bits
    AboveOne,    ///< pixels with a channel above 1
    WellAbove,   ///< above 1.5
    NotFinite,   ///< pixels left out of the values above and of the light
    LightLow,    ///< the light of all other pixels in sixteenths, 64 bits in two words
    LightHigh,
    Pixels, ///< all, the not finite ones too
    ValueWords,
};
/// The game's picture as DLSS's input pass reads it, DLSS's input, DLSS's output.
constexpr std::uint32_t MEASURED_PICTURES = 3;

struct PictureValues {
    float largest{};
    std::uint32_t above_one{};  ///< pixels
    std::uint32_t well_above{}; ///< pixels
    double mean{};              ///< of the finite pixels, 0 without any
    std::uint32_t not_finite{};
    std::uint32_t pixels{}; ///< 0: not measured, DLSS failed

    bool operator==(const PictureValues&) const = default;
};

constexpr PictureValues ReadValues(const std::array<std::uint32_t, ValueWords>& words) {
    PictureValues result{};
    result.pixels = words[Pixels];
    if (result.pixels == 0) {
        return result;
    }
    result.largest = std::bit_cast<float>(words[LargestBits]);
    result.above_one = words[AboveOne];
    result.well_above = words[WellAbove];
    result.not_finite = words[NotFinite];
    if (result.pixels > result.not_finite) {
        const double light = (words[LightHigh] * 4294967296.0 + words[LightLow]) / 16.0;
        result.mean = light / (result.pixels - result.not_finite);
    }
    return result;
}

} // namespace VideoCommon::OcarinaHdr
