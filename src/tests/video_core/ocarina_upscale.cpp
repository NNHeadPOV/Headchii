// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <initializer_list>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include "common/settings_enums.h"
#include "video_core/dlss_mode.h"
#include "video_core/ocarina_upscale.h"
#include "video_core/fsr.h"
#include "video_core/oot_network.h"
#include "video_core/renderer_vulkan/vk_ocarina_camera_motion.h"
#include "video_core/vulkan_common/streamline_frame_gen.h"

TEST_CASE("OoT temporal backend selection is opt-in and vendor neutral", "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::SelectOcarinaUpscaler;
    CHECK(SelectOcarinaUpscaler(false, false, false, false, "") == Native);
    CHECK(SelectOcarinaUpscaler(false, false, true, false, "") == Native);
    CHECK(SelectOcarinaUpscaler(true, false, false, false, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(true, false, true, false, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(false, true, false, false, "") == Native);
    CHECK(SelectOcarinaUpscaler(false, true, true, false, "") == Dlss);
    CHECK(SelectOcarinaUpscaler(true, true, false, false, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(true, true, true, false, "") == Dlss);
    CHECK(SelectOcarinaUpscaler(true, true, true, false, "native") == Native);
    CHECK(SelectOcarinaUpscaler(false, true, true, false, "fsr") == Fsr);
    CHECK(SelectOcarinaUpscaler(false, false, false, false, "fsr") == Fsr);
    CHECK(SelectOcarinaUpscaler(false, false, false, false, "dlss") == Native);
    CHECK(SelectOcarinaUpscaler(false, false, true, false, "dlss") == Dlss);
    CHECK(SelectOcarinaUpscaler(false, true, true, false, "dlss") == Dlss);
    CHECK(SelectOcarinaUpscaler(false, false, false, false, "garbage") == Native);
    // The DLSS render scale shrank the scene: FSR 3.1 reconstructs it when DLSS can't run.
    CHECK(SelectOcarinaUpscaler(false, true, false, true, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(false, true, true, true, "") == Dlss);
    CHECK(SelectOcarinaUpscaler(false, true, false, true, "native") == Native);
}

TEST_CASE("OoT's DLSS glow repair is eligible with preset M alone", "[video_core][ocarina]") {
    using VideoCommon::OcarinaDlssGlowAllowed;
    using VideoCommon::OcarinaDlssGlowWanted;
    // EDEN_NX2_DLSS_GLOW: only exactly "0" turns it off. Not set is the empty string here.
    CHECK(OcarinaDlssGlowAllowed(""));
    CHECK_FALSE(OcarinaDlssGlowAllowed("0"));
    CHECK(OcarinaDlssGlowAllowed("1"));
    CHECK(OcarinaDlssGlowAllowed("00"));
    CHECK(OcarinaDlssGlowAllowed("0x"));
    CHECK(OcarinaDlssGlowAllowed(" 0"));
    CHECK(OcarinaDlssGlowAllowed("-1"));
    CHECK(OcarinaDlssGlowAllowed("99999999999999999999"));
    CHECK(OcarinaDlssGlowAllowed("garbage"));

    // allowed, preset M, frame generation requested in an available session, upscaler failed.
    CHECK(OcarinaDlssGlowWanted(true, true, false, false));
    // No other preset gets it, whatever the switch says. The first version of this rule,
    // !generating && (set < 0 ? preset_m : set != 0), gave true for a set switch here.
    CHECK_FALSE(OcarinaDlssGlowWanted(true, false, false, false));
    // Switched off.
    CHECK_FALSE(OcarinaDlssGlowWanted(false, true, false, false));
    CHECK_FALSE(OcarinaDlssGlowWanted(false, false, false, false));
    // Not while frame generation is requested in an available session; an idle session (frame
    // generation off) is the false above.
    CHECK_FALSE(OcarinaDlssGlowWanted(true, true, true, false));
    CHECK_FALSE(OcarinaDlssGlowWanted(true, false, true, false));
    // Not for an upscaler that failed: it records no more frames.
    CHECK_FALSE(OcarinaDlssGlowWanted(true, true, false, true));
    CHECK_FALSE(OcarinaDlssGlowWanted(true, true, true, true));
}

TEST_CASE("OoT's glow motion is chosen with the preset the frame is evaluated with",
          "[video_core][ocarina]") {
    using VideoCommon::OcarinaDlssGlowWanted;
    using VideoCommon::OcarinaEffectsConsumed;
    using VideoCommon::SelectOcarinaDlssMotion;
    using Vulkan::Streamline::FrameGenTakesInputs;
    // The functions Record calls, in its order: wanted at the evaluation, then whether the
    // frame's marks are made into the glow motion, then which motion DLSS is handed. Numbers
    // stand in for the views and images.
    constexpr int scene_view = 1;
    constexpr int scene_image = 2;
    constexpr int glow_view = 3;
    constexpr int glow_image = 4;
    struct Frame {
        bool preset_m = true;
        bool frame_gen = false;
        bool failed = false;
        bool marked = true;
        bool same_size = true;
    };
    const auto handed = [&](const Frame& frame) {
        const bool wanted = OcarinaDlssGlowWanted(true, frame.preset_m, frame.frame_gen, false);
        const bool made =
            OcarinaEffectsConsumed(wanted, frame.failed, frame.marked, frame.same_size);
        return SelectOcarinaDlssMotion(made, glow_view, glow_image, scene_view, scene_image);
    };
    const auto is_scene = [&](const Frame& frame) {
        const auto motion = handed(frame);
        return motion.view == scene_view && motion.image == scene_image && !motion.cut;
    };
    // Marked at the fog draw with preset M and still M at the evaluation: the glow's view and
    // image together, with the flag that withholds the frame's tags from DLSS-G.
    const auto glow = handed({});
    CHECK(glow.view == glow_view);
    CHECK(glow.image == glow_image);
    CHECK(glow.cut);
    CHECK_FALSE(FrameGenTakesInputs(true, glow.cut));
    // The preset changed to another one after the fog draw: that preset gets the scene's
    // motion, and DLSS-G may take the frame.
    CHECK(is_scene({.preset_m = false}));
    CHECK(FrameGenTakesInputs(true, handed({.preset_m = false}).cut));
    // The preset changed to M after the fog draw: nothing was marked, so nothing is cut.
    CHECK(is_scene({.marked = false}));
    // Frame generation was requested after the fog draw.
    CHECK(is_scene({.frame_gen = true}));
    CHECK(FrameGenTakesInputs(true, handed({.frame_gen = true}).cut));
    // The effects failed (no memory for a pass, an image or a descriptor set), or the marks
    // are of another size than the frame.
    CHECK(is_scene({.failed = true}));
    CHECK(is_scene({.same_size = false}));
    // The view and the image never come from different sides.
    for (const bool made : {false, true}) {
        const auto motion =
            SelectOcarinaDlssMotion(made, glow_view, glow_image, scene_view, scene_image);
        CHECK((motion.view == glow_view) == made);
        CHECK((motion.image == glow_image) == made);
        CHECK(motion.cut == made);
    }
}

namespace {

/// What a 16-bit float image stores for a whole number below 65520: 11 significant bits, ties
/// to even.
f32 StoredInHalf(f32 value) {
    const f32 size = std::fabs(value);
    const int top = std::ilogb(size); // size is in [2^top, 2^(top + 1))
    const f32 step = top > 10 ? std::ldexp(1.0f, top - 10) : 1.0f;
    return std::copysign(std::nearbyint(size / step) * step, value);
}

} // Anonymous namespace

TEST_CASE("OoT's glow motion leaves the picture at every width once stored",
          "[video_core][ocarina]") {
    using VideoCommon::OcarinaDlssGlowMotionX;
    REQUIRE(StoredInHalf(2048.0f) == 2048.0f);
    REQUIRE(StoredInHalf(2049.0f) == 2048.0f);
    REQUIRE(StoredInHalf(2051.0f) == 2052.0f);
    REQUIRE(StoredInHalf(2560.0f) == 2560.0f);
    REQUIRE(StoredInHalf(-3840.0f) == -3840.0f);
    for (const u32 width : {640u, 854u, 1280u, 1920u, 2047u, 2048u, 2049u, 2050u, 2051u, 2276u,
                            2560u, 3839u, 3840u, 4095u, 4096u, 4097u, 4098u, 5120u, 7681u}) {
        CAPTURE(width);
        // Both edges and both sides of the middle.
        for (const u32 x : {0u, width / 2 - 1, width / 2, width - 1}) {
            CAPTURE(x);
            const f32 stored = StoredInHalf(OcarinaDlssGlowMotionX(width, x));
            // Where DLSS looks in the last picture: the pixel's centre moved by the motion.
            const f32 previous = static_cast<f32>(x) + 0.5f + stored;
            CHECK((previous < 0.0f || previous >= static_cast<f32>(width)));
            // Streamline takes motion within [-1, 1] of the picture.
            CHECK(std::fabs(stored) <= static_cast<f32>(width));
        }
    }
    // A width the image holds exactly: one picture width to the farther side, as measured.
    for (const u32 width : {2048u, 2560u, 3840u}) {
        CAPTURE(width);
        CHECK(OcarinaDlssGlowMotionX(width, 0) == static_cast<f32>(width));
        CHECK(OcarinaDlssGlowMotionX(width, width / 2 - 1) == static_cast<f32>(width));
        CHECK(OcarinaDlssGlowMotionX(width, width / 2) == -static_cast<f32>(width));
        CHECK(OcarinaDlssGlowMotionX(width, width - 1) == -static_cast<f32>(width));
    }
    // A width it rounds: the largest power of two in it, to the nearer side.
    CHECK(OcarinaDlssGlowMotionX(2049, 0) == -2048.0f);
    CHECK(OcarinaDlssGlowMotionX(2049, 2048) == 2048.0f);
    CHECK(OcarinaDlssGlowMotionX(2051, 1024) == -2048.0f);
    CHECK(OcarinaDlssGlowMotionX(2051, 1025) == 2048.0f);
    // The first version wrote one picture width at every width. Stored, 2049 stays inside the
    // picture from column 0 and 2051 is out of Streamline's range.
    CHECK(0.5f + StoredInHalf(2049.0f) < 2049.0f);
    CHECK(StoredInHalf(2051.0f) > 2051.0f);
}

TEST_CASE("OoT's effects are marked on a padded scene only for DLSS", "[video_core][ocarina]") {
    using VideoCommon::OcarinaEffectsSceneFits;
    // The scene's own size, for both upscalers.
    CHECK(OcarinaEffectsSceneFits(false, 2560, 1440, 2560, 1440));
    CHECK(OcarinaEffectsSceneFits(true, 2560, 1440, 2560, 1440));
    CHECK(OcarinaEffectsSceneFits(false, 854, 480, 854, 480));
    // DLSS Balanced: 2276x1280 drawn into 2288x1280. FSR keeps the exact size.
    CHECK(OcarinaEffectsSceneFits(true, 2288, 1280, 2276, 1280));
    CHECK_FALSE(OcarinaEffectsSceneFits(false, 2288, 1280, 2276, 1280));
    // Under 16 pixels per dimension, as the camera accepts it.
    CHECK(OcarinaEffectsSceneFits(true, 2291, 1295, 2276, 1280));
    CHECK_FALSE(OcarinaEffectsSceneFits(true, 2292, 1280, 2276, 1280));
    CHECK_FALSE(OcarinaEffectsSceneFits(true, 2276, 1296, 2276, 1280));
    // A scene smaller than the upscaler's size has no top left corner of that size.
    CHECK_FALSE(OcarinaEffectsSceneFits(true, 2275, 1280, 2276, 1280));
    CHECK_FALSE(OcarinaEffectsSceneFits(true, 2276, 1279, 2276, 1280));
    CHECK_FALSE(OcarinaEffectsSceneFits(true, 1280, 720, 2560, 1440));
    // Below the camera's smallest scene only the exact size counts.
    CHECK_FALSE(OcarinaEffectsSceneFits(true, 648, 360, 639, 360));
    CHECK_FALSE(OcarinaEffectsSceneFits(true, 640, 368, 640, 359));
    CHECK(OcarinaEffectsSceneFits(true, 320, 180, 320, 180));
}

TEST_CASE("OoT's effects marks follow the frames they were made in", "[video_core][ocarina]") {
    using VideoCommon::OcarinaEffectsMarks;
    SECTION("frame after frame") {
        OcarinaEffectsMarks marks;
        CHECK_FALSE(marks.CanMark(10));
        CHECK_FALSE(marks.Marked(10));
        marks.Save(10, true);
        REQUIRE(marks.CanMark(10));
        CHECK_FALSE(marks.CanMark(11));
        CHECK_FALSE(marks.Marked(10)); // saved, not marked yet
        marks.Mark(10);
        CHECK(marks.Marked(10));
        CHECK_FALSE(marks.HasPrevious(10, true)); // the first marked frame
        marks.Save(11, true);
        marks.Mark(11);
        CHECK(marks.Marked(11));
        CHECK(marks.HasPrevious(11, true));
        // DLSS dropped its last picture (camera cut, declined frame, changed options): the
        // marks of the frame before say nothing about it.
        CHECK_FALSE(marks.HasPrevious(11, false));
        // The next frame is not marked just because the last one was.
        CHECK_FALSE(marks.Marked(12));
    }
    SECTION("a frame whose mark was missed") {
        OcarinaEffectsMarks marks;
        marks.Save(10, true);
        marks.Mark(10);
        marks.Save(11, true); // nothing overwrote the scene: no mark
        CHECK_FALSE(marks.Marked(11));
        marks.Save(12, true);
        marks.Mark(12);
        CHECK(marks.Marked(12));
        CHECK_FALSE(marks.HasPrevious(12, true)); // the frame before was 10, not 11
        // A mark without a save in its own frame is refused.
        CHECK_FALSE(marks.CanMark(13));
    }
    SECTION("a second save in one frame") {
        OcarinaEffectsMarks marks;
        marks.Save(10, true);
        marks.Mark(10);
        marks.Save(11, true);
        marks.Mark(11);
        // DLSS: the mark belongs to the first save, so it counts for nothing until the second
        // save's scene is marked.
        marks.Save(11, true);
        CHECK_FALSE(marks.Marked(11));
        CHECK(marks.CanMark(11));
        marks.Mark(11);
        CHECK(marks.Marked(11));
        CHECK_FALSE(marks.HasPrevious(11, true)); // frame 10's place went to the dropped mark
        // FSR keeps the frame's earlier mark, as it always did.
        OcarinaEffectsMarks fsr;
        fsr.Save(11, false);
        fsr.Mark(11);
        fsr.Save(11, false);
        CHECK(fsr.Marked(11));
    }
    SECTION("a scene that could not be saved or whose view is gone") {
        OcarinaEffectsMarks marks;
        marks.Save(10, true);
        marks.Mark(10);
        marks.Save(11, true);
        marks.Mark(11);
        marks.Drop(11);
        CHECK_FALSE(marks.Marked(11));
        CHECK_FALSE(marks.CanMark(11));
        // Another frame's state is left alone.
        marks.Save(12, true);
        marks.Drop(11);
        CHECK(marks.CanMark(12));
    }
    SECTION("new images after a resize start unmarked") {
        OcarinaEffectsMarks marks;
        marks.Save(10, true);
        marks.Mark(10);
        marks = {};
        CHECK_FALSE(marks.Marked(10));
        marks.Save(11, true);
        marks.Mark(11);
        CHECK_FALSE(marks.HasPrevious(11, true));
    }
}

TEST_CASE("OoT's previous marks count only while DLSS keeps the picture they belong to",
          "[video_core][ocarina]") {
    using VideoCommon::DlssMode::KeepsHistory;
    // StreamlineDlssUpscaler asks this of its last evaluation, in Upscale and for Record.
    const VideoCommon::DlssMode::Options last_options{
        {2560, 1440}, {2560, 1440}, false, Settings::NvidiaDlssQuality::Native,
        Settings::NvidiaDlssPreset::M};
    CHECK(KeepsHistory(last_options, last_options));
    // No evaluation yet.
    CHECK_FALSE(KeepsHistory(std::nullopt, last_options));
    // The render size is the same and the output size is not.
    VideoCommon::DlssMode::Options next_options = last_options;
    next_options.output = {3840, 2160};
    CHECK_FALSE(KeepsHistory(last_options, next_options));
    next_options = last_options;
    next_options.output.height = 1441;
    CHECK_FALSE(KeepsHistory(last_options, next_options));
    // Another render size.
    next_options = last_options;
    next_options.render = {1280, 720};
    CHECK_FALSE(KeepsHistory(last_options, next_options));
    // HDR input switched.
    next_options = last_options;
    next_options.hdr = true;
    CHECK_FALSE(KeepsHistory(last_options, next_options));
    // Another quality or preset.
    next_options = last_options;
    next_options.quality = Settings::NvidiaDlssQuality::Balanced;
    CHECK_FALSE(KeepsHistory(last_options, next_options));
    next_options = last_options;
    next_options.preset = Settings::NvidiaDlssPreset::K;
    CHECK_FALSE(KeepsHistory(last_options, next_options));

    // A frame can be marked and still go without its marks (another preset at its evaluation,
    // frame generation requested, no descriptor set). The frame after it does not read them.
    VideoCommon::OcarinaEffectsMarks marks;
    marks.Save(10, true);
    marks.Mark(10);
    marks.Consume(10);
    marks.Save(11, true);
    marks.Mark(11);
    REQUIRE(marks.ConsumedBefore(11));
    CHECK(marks.HasPrevious(11, marks.ConsumedBefore(11)));
    // Frame 11 is marked and bypassed.
    marks.Save(12, true);
    marks.Mark(12);
    CHECK_FALSE(marks.ConsumedBefore(12));
    CHECK_FALSE(marks.HasPrevious(12, marks.ConsumedBefore(12)));
    marks.Consume(12);
    marks.Save(13, true);
    marks.Mark(13);
    CHECK(marks.HasPrevious(13, marks.ConsumedBefore(13)));
    // The first frame has none before it.
    CHECK_FALSE(VideoCommon::OcarinaEffectsMarks{}.ConsumedBefore(0));
}

namespace {

// Names that X11's headers don't define as macros: on Linux the Vulkan headers bring them in.
enum class Failure {
    NoFailure,
    DeviceMemory,
    HostMemory,
    ShaderError,
    CppBadAlloc,
    DeviceLoss,
    UnrelatedError,
};

/// One stage of an optional pass's setup: fails when told to, and counts the ones alive.
struct SetupStage {
    SetupStage(int index, int fail_at, Failure failure, int& alive_) : alive{alive_} {
        if (index == fail_at) {
            switch (failure) {
            case Failure::NoFailure:
                break;
            case Failure::DeviceMemory:
                throw Vulkan::vk::Exception(VK_ERROR_OUT_OF_DEVICE_MEMORY);
            case Failure::HostMemory:
                throw Vulkan::vk::Exception(VK_ERROR_OUT_OF_HOST_MEMORY);
            case Failure::ShaderError:
                throw Vulkan::vk::Exception(VK_ERROR_INVALID_SHADER_NV);
            case Failure::CppBadAlloc:
                throw std::bad_alloc{};
            case Failure::DeviceLoss:
                throw Vulkan::vk::Exception(VK_ERROR_DEVICE_LOST);
            case Failure::UnrelatedError:
                throw std::logic_error{"not a setup failure"};
            }
        }
        ++alive;
    }
    ~SetupStage() {
        --alive;
    }
    SetupStage(const SetupStage&) = delete;
    SetupStage& operator=(const SetupStage&) = delete;

    int& alive;
};

/// Three stages made together, as the effects' three passes and their four images are.
struct SetupParts {
    SetupParts(int fail_at, Failure failure, int& alive)
        : first{0, fail_at, failure, alive}, second{1, fail_at, failure, alive},
          third{2, fail_at, failure, alive} {}

    SetupStage first;
    SetupStage second;
    SetupStage third;
};

} // Anonymous namespace

TEST_CASE("OoT's optional passes are made whole or not at all", "[video_core][ocarina]") {
    using Vulkan::TryMakeOcarinaParts;
    int alive = 0;
    SECTION("no failure") {
        std::unique_ptr<SetupParts> parts;
        CHECK(TryMakeOcarinaParts(parts, -1, Failure::NoFailure, alive) == VK_SUCCESS);
        REQUIRE(parts);
        CHECK(alive == 3);
    }
    SECTION("a failure at each stage leaves nothing and does not throw") {
        const std::pair<Failure, VkResult> failures[]{
            {Failure::DeviceMemory, VK_ERROR_OUT_OF_DEVICE_MEMORY},
            {Failure::HostMemory, VK_ERROR_OUT_OF_HOST_MEMORY},
            {Failure::ShaderError, VK_ERROR_INVALID_SHADER_NV},
            {Failure::CppBadAlloc, VK_ERROR_OUT_OF_HOST_MEMORY},
            // Reported by the caller (Device::ReportLoss), not taken for a lack of memory.
            {Failure::DeviceLoss, VK_ERROR_DEVICE_LOST},
        };
        for (const auto& [failure, result] : failures) {
            for (int stage = 0; stage < 3; ++stage) {
                CAPTURE(static_cast<int>(failure), stage);
                std::unique_ptr<SetupParts> parts;
                VkResult got = VK_SUCCESS;
                REQUIRE_NOTHROW(got = TryMakeOcarinaParts(parts, stage, failure, alive));
                CHECK(got == result);
                CHECK_FALSE(parts);
                CHECK(alive == 0);
            }
        }
    }
    SECTION("a failed replacement keeps what was there") {
        std::unique_ptr<SetupParts> parts;
        REQUIRE(TryMakeOcarinaParts(parts, -1, Failure::NoFailure, alive) == VK_SUCCESS);
        const SetupParts* const before = parts.get();
        CHECK(TryMakeOcarinaParts(parts, 2, Failure::DeviceMemory, alive) ==
              VK_ERROR_OUT_OF_DEVICE_MEMORY);
        CHECK(parts.get() == before);
        CHECK(alive == 3);
    }
    SECTION("an error that is no setup failure is not swallowed") {
        std::unique_ptr<SetupParts> parts;
        CHECK_THROWS_AS(TryMakeOcarinaParts(parts, 1, Failure::UnrelatedError, alive),
                        std::logic_error);
        CHECK_FALSE(parts);
        CHECK(alive == 0);
    }
    SECTION("the first version made the three passes one by one") {
        // It tested only the first pointer before making all three, so a failure at the
        // second left one pass behind and the next call used passes that were never made.
        std::unique_ptr<SetupStage> first;
        std::unique_ptr<SetupStage> second;
        std::unique_ptr<SetupStage> third;
        CHECK_THROWS_AS(([&] {
                            first = std::make_unique<SetupStage>(0, 1, Failure::DeviceMemory,
                                                                 alive);
                            second = std::make_unique<SetupStage>(1, 1, Failure::DeviceMemory,
                                                                  alive);
                            third = std::make_unique<SetupStage>(2, 1, Failure::DeviceMemory,
                                                                 alive);
                        }()),
                        Vulkan::vk::Exception);
        CHECK(first);
        CHECK_FALSE(second);
        CHECK(alive == 1);
    }
}

TEST_CASE("DLSS-G starts only from frames whose motion was not cut", "[video_core][ocarina]") {
    using namespace Vulkan::Streamline;
    // The frames in the order they are presented, true where glows were cut out of the
    // motion. Gives the present at which DLSS-G may turn on, counted from 1, or 0 for never.
    const auto turns_on_at = [](std::initializer_list<bool> cut_frames) -> u32 {
        u32 with_inputs = 0;
        u32 without_inputs = 0;
        u32 presents = 0;
        for (const bool cut : cut_frames) {
            ++presents;
            CountFrameGenPresent(FrameGenTakesInputs(true, cut), with_inputs, without_inputs);
            if (FrameGenMayTurnOn(with_inputs)) {
                return presents;
            }
        }
        return 0;
    };
    REQUIRE(FRAMES_TO_TURN_ON == 3u);
    // Frame generation is switched on while two frames with cut motion still wait to be
    // presented: the three frames DLSS-G starts from all come after them.
    CHECK(turns_on_at({true, true, false, false}) == 0u);
    CHECK(turns_on_at({true, true, false, false, false}) == 5u);
    // A cut frame between others starts the count again: three presents are not enough.
    CHECK(turns_on_at({false, false, true, false, false}) == 0u);
    CHECK(turns_on_at({false, false, true, false, false, false}) == 6u);
    CHECK(turns_on_at({false, false, false}) == 3u);
    // Never from cut frames, and as before never without the camera.
    CHECK(turns_on_at({true, true, true, true, true, true, true, true}) == 0u);
    CHECK_FALSE(FrameGenTakesInputs(true, true));
    CHECK_FALSE(FrameGenTakesInputs(false, false));
    CHECK_FALSE(FrameGenTakesInputs(false, true));
    CHECK(FrameGenTakesInputs(true, false));

    // A frame without the camera between good ones starts the count again, like a cut one.
    u32 with_inputs = 0;
    u32 without_inputs = 0;
    for (const bool camera : {true, true, false, true, true}) {
        CountFrameGenPresent(FrameGenTakesInputs(camera, false), with_inputs, without_inputs);
        CHECK_FALSE(FrameGenMayTurnOn(with_inputs));
    }
    CHECK(with_inputs == 2u);
    CHECK(without_inputs == 0u);
    CountFrameGenPresent(FrameGenTakesInputs(true, false), with_inputs, without_inputs);
    CHECK(FrameGenMayTurnOn(with_inputs));
    // Each count ends the other one. DLSS-G that is on is turned off at FRAMES_TO_TURN_OFF
    // frames without inputs in a row, so it stays on through fewer cut frames than that.
    REQUIRE(FRAMES_TO_TURN_OFF == 3u);
    CountFrameGenPresent(FrameGenTakesInputs(true, true), with_inputs, without_inputs);
    CHECK(with_inputs == 0u);
    CHECK(without_inputs == 1u);
    CountFrameGenPresent(FrameGenTakesInputs(true, true), with_inputs, without_inputs);
    CHECK(without_inputs < FRAMES_TO_TURN_OFF);
    CountFrameGenPresent(FrameGenTakesInputs(true, true), with_inputs, without_inputs);
    CHECK(without_inputs == FRAMES_TO_TURN_OFF);
    CountFrameGenPresent(FrameGenTakesInputs(true, false), with_inputs, without_inputs);
    CHECK(with_inputs == 1u);
    CHECK(without_inputs == 0u);
}

TEST_CASE("OoT keeps No sharpening on every frame at a resolution other than 1x",
          "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::SelectOcarinaUpscaler;
    // The upscaler refuses a rescaled scene: four tries, then a pause of 30 frames.
    const auto bypassed_frames = [](VideoCommon::OcarinaUpscaleBackend backend) {
        u64 retry_frame = 0;
        u32 declines = 0;
        u32 bypassed = 0;
        for (u64 frame = 1; frame <= 330; ++frame) {
            if (VideoCommon::OotNetwork::BypassOotNetworkNow(backend != Native, retry_frame,
                                                             frame)) {
                ++bypassed;
            } else if (++declines % 4 == 0) {
                retry_frame = frame + 30;
            }
        }
        return bypassed;
    };
    CHECK(bypassed_frames(SelectOcarinaUpscaler(false, true, true, false, "", true)) == 330);
    CHECK(bypassed_frames(SelectOcarinaUpscaler(true, false, false, false, "", true)) == 330);
    CHECK(bypassed_frames(SelectOcarinaUpscaler(false, true, true, true, "dlss", true)) == 330);
    // Off, it is bypassed on every frame at any resolution.
    CHECK(bypassed_frames(SelectOcarinaUpscaler(false, false, true, false, "", true)) == 330);
}

TEST_CASE("OoT FSR texture LOD bias follows the upscaler, the console mode and failure",
          "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::KeepOcarinaFsrLodBias;
    using VideoCommon::OcarinaFsrLodBias;
    CHECK(OcarinaFsrLodBias(Fsr) == -1.58f);
    CHECK(OcarinaFsrLodBias(Dlss) == 0.0f);
    CHECK(OcarinaFsrLodBias(Native) == 0.0f);
    CHECK(KeepOcarinaFsrLodBias(true, false, false));
    CHECK_FALSE(KeepOcarinaFsrLodBias(false, false, false));
    CHECK_FALSE(KeepOcarinaFsrLodBias(true, false, true));
    CHECK_FALSE(KeepOcarinaFsrLodBias(true, true, false));
    CHECK_FALSE(KeepOcarinaFsrLodBias(true, true, true));
}

TEST_CASE("FSR temporal sharpness uses the existing stops slider", "[video_core][fsr][ocarina]") {
    CHECK(FSR::RcasSharpnessFromStops(0.0f) == 1.0f);
    CHECK(FSR::RcasSharpnessFromStops(0.81f) == 0.595f);
    CHECK(FSR::RcasSharpnessFromStops(1.0f) == 0.5f);
    CHECK(FSR::RcasSharpnessFromStops(2.0f) == 0.0f);
    CHECK(FSR::RcasSharpnessFromStops(3.0f) == 0.0f);
    CHECK(FSR::RcasSharpnessFromStops(-1.0f) == 1.0f);
}

TEST_CASE("OoT upscale passes are recognised by native program key", "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscalePass;
    using VideoCommon::FindOcarinaUpscalePass;
    // Each key with the shader hash its program lowers to at nx2 f2c6d533ef, and with another one.
    CHECK(FindOcarinaUpscalePass(0x6f9367bd41dc0b58ULL, 0xe40f5efb5480e692ULL) == ThreeQuarter);
    CHECK(FindOcarinaUpscalePass(0x6f9367bd41dc0b58ULL, 0x0123456789abcdefULL) == ThreeQuarter);
    CHECK(FindOcarinaUpscalePass(0xda6df3e54c716df2ULL, 0x6bd913e1f34e83ebULL) == OneToOne);
    CHECK(FindOcarinaUpscalePass(0xda6df3e54c716df2ULL, 0x0123456789abcdefULL) == OneToOne);
    CHECK(FindOcarinaUpscalePass(0xe4cda162ff6009e2ULL, 0x9302bc0d6d1d9bc1ULL) == Scaled);
    CHECK(FindOcarinaUpscalePass(0xe4cda162ff6009e2ULL, 0x0123456789abcdefULL) == Scaled);
    CHECK(FindOcarinaUpscalePass(0xd8efd9f0c95abd80ULL, 0x03bf0ffc7d2d0bedULL) == Scaled);
    CHECK(FindOcarinaUpscalePass(0xd8efd9f0c95abd80ULL, 0x0123456789abcdefULL) == Scaled);
    CHECK(FindOcarinaUpscalePass(0x6093c9143ba0904dULL, 0x4fc573c197e2879cULL) == Scaled);
    CHECK(FindOcarinaUpscalePass(0x6093c9143ba0904dULL, 0x0123456789abcdefULL) == Scaled);
    CHECK(VideoCommon::OcarinaDepthReaderKey == 0x20ab4117f4db5bdbULL);
    // A shader hash alone no longer identifies a pass whose native key is known.
    CHECK(FindOcarinaUpscalePass(0x0123456789abcdefULL, 0xe40f5efb5480e692ULL) == None);
    CHECK(FindOcarinaUpscalePass(0x0123456789abcdefULL, 0x6bd913e1f34e83ebULL) == None);
    CHECK(FindOcarinaUpscalePass(0x0123456789abcdefULL, 0x9302bc0d6d1d9bc1ULL) == None);
    CHECK(FindOcarinaUpscalePass(0x0123456789abcdefULL, 0x03bf0ffc7d2d0bedULL) == None);
    // Passes without a captured native key yet.
    CHECK(FindOcarinaUpscalePass(0, 0xef542df87cacfe9eULL) == ThreeQuarter);
    CHECK(FindOcarinaUpscalePass(0, 0x4c1ae2fe58f30a97ULL) == Scaled);
    CHECK(FindOcarinaUpscalePass(0, 0xc033c3ddc9f0897bULL) == OneToOne);
}

TEST_CASE("OoT's 1440p program at 1:1 is the full-size pass", "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscalePass;
    using VideoCommon::FindOcarinaUpscalePass;
    CHECK(FindOcarinaUpscalePass(0xda6df3e54c716df2ULL, 0x6bd913e1f34e83ebULL) == OneToOne);
    CHECK(FindOcarinaUpscalePass(0xda6df3e54c716df2ULL, 0) == OneToOne);
    CHECK(FindOcarinaUpscalePass(0xd8efd9f0c95abd80ULL, 0) == Scaled);
    CHECK(FindOcarinaUpscalePass(0xe4cda162ff6009e2ULL, 0) == Scaled);
    CHECK(FindOcarinaUpscalePass(0x6f9367bd41dc0b58ULL, 0) == ThreeQuarter);
    CHECK(FindOcarinaUpscalePass(0, 0xc033c3ddc9f0897bULL) == OneToOne);
    CHECK(FindOcarinaUpscalePass(0, 0) == None);
}

TEST_CASE("OoT upscale passes take a scene with their target's shape", "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscalePass;
    using VideoCommon::OcarinaUpscaleSizesMatch;
    // The scaled pass with an ultrawide mod's scene (#1665).
    CHECK(OcarinaUpscaleSizesMatch(Scaled, false, 3440, 1440, 3440, 1440));
    CHECK(OcarinaUpscaleSizesMatch(Scaled, false, 2560, 1080, 2560, 1080));
    CHECK(OcarinaUpscaleSizesMatch(Scaled, false, 3416, 1440, 3416, 1440));
    CHECK(OcarinaUpscaleSizesMatch(Scaled, false, 2580, 1080, 3440, 1440));
    CHECK(OcarinaUpscaleSizesMatch(Scaled, false, 2560, 1440, 3440, 1440));
    CHECK_FALSE(OcarinaUpscaleSizesMatch(Scaled, false, 1920, 1440, 3440, 1440));
    CHECK_FALSE(OcarinaUpscaleSizesMatch(Scaled, false, 3440, 1440, 2580, 1080));
    // The full-size pass is 1:1, whatever its shape.
    CHECK(OcarinaUpscaleSizesMatch(OneToOne, false, 3440, 1440, 3440, 1440));
    CHECK(OcarinaUpscaleSizesMatch(OneToOne, false, 1920, 1080, 1920, 1080));
    CHECK_FALSE(OcarinaUpscaleSizesMatch(OneToOne, false, 1280, 720, 1920, 1080));
    // The 3/4 pass.
    CHECK(OcarinaUpscaleSizesMatch(ThreeQuarter, false, 1920, 1080, 2560, 1440));
    CHECK(OcarinaUpscaleSizesMatch(ThreeQuarter, false, 1440, 810, 1920, 1080));
    CHECK_FALSE(OcarinaUpscaleSizesMatch(ThreeQuarter, false, 2560, 1440, 2560, 1440));
}

TEST_CASE("OoT upscale passes to a 16:9 target take the same scenes as before",
          "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscalePass;
    // The rule of nx2 ee09ba2e04, for every scene size around 16:9.
    const auto before = [](u32 w, u32 h, u32 target_w, u32 target_h) {
        const s64 skew = s64{w} * 9 - s64{h} * 16;
        return w <= target_w && h <= target_h && (skew < 0 ? -skew : skew) <= 32;
    };
    struct Target {
        VideoCommon::OcarinaUpscalePass pass;
        bool full_size;
        u32 width;
        u32 height;
    };
    for (const auto& target : {Target{OneToOne, true, 2560, 1440}, Target{Scaled, true, 2560, 1440},
                               Target{ThreeQuarter, true, 2560, 1440},
                               Target{Scaled, false, 1920, 1080},
                               Target{Scaled, false, 1280, 720}}) {
        u32 taken = 0;
        u32 different = 0;
        for (u32 h = 1; h <= target.height + 8; ++h) {
            for (u32 w = h * 16 / 9 > 40 ? h * 16 / 9 - 40 : 1; w <= h * 16 / 9 + 40; ++w) {
                const bool now = VideoCommon::OcarinaUpscaleSizesMatch(
                    target.pass, target.full_size, w, h, target.width, target.height);
                taken += now;
                different += now != before(w, h, target.width, target.height);
            }
        }
        CHECK(taken > 0);
        CHECK(different == 0);
    }
}
