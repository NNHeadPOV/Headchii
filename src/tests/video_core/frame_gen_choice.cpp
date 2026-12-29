// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/frame_gen_choice.h"

namespace {

using Settings::FrameGenType;
using VideoCore::ActiveFrameGenType;
using VideoCore::BlockedDlssg;
using VideoCore::DlssgBlock;
using VideoCore::DlssgSession;

constexpr DlssgSession OCARINA{
    .streamline = true,
    .dlss = true,
    .program_id = VideoCore::OCARINA_PROGRAM_ID,
    .loaded = true,
};

} // Anonymous namespace

TEST_CASE("DLSS Frame Generation runs only for a game with inputs, else optical flow",
          "[video_core]") {
    REQUIRE(BlockedDlssg(OCARINA) == DlssgBlock::None);
    REQUIRE(ActiveFrameGenType(FrameGenType::NvidiaDlssG, DlssgBlock::None) ==
            FrameGenType::NvidiaDlssG);

    DlssgSession fire_emblem = OCARINA;
    fire_emblem.program_id = 0x04007EF01F8AE000ULL;
    fire_emblem.loaded = false;
    REQUIRE(BlockedDlssg(fire_emblem) == DlssgBlock::NoGameInputs);

    DlssgSession no_dlss = OCARINA;
    no_dlss.dlss = false;
    REQUIRE(BlockedDlssg(no_dlss) == DlssgBlock::DlssOff);

    DlssgSession not_loaded = OCARINA;
    not_loaded.loaded = false;
    REQUIRE(BlockedDlssg(not_loaded) == DlssgBlock::NotLoaded);

    DlssgSession linux_build = OCARINA;
    linux_build.streamline = false;
    REQUIRE(BlockedDlssg(linux_build) == DlssgBlock::NoStreamline);

    for (const DlssgBlock block : {DlssgBlock::NoStreamline, DlssgBlock::DlssOff,
                                   DlssgBlock::NoGameInputs, DlssgBlock::NotLoaded}) {
        REQUIRE(ActiveFrameGenType(FrameGenType::NvidiaDlssG, block) == FrameGenType::OpticalFlow);
    }
    REQUIRE(ActiveFrameGenType(FrameGenType::Lsfg, DlssgBlock::NotLoaded) == FrameGenType::Lsfg);
    REQUIRE(ActiveFrameGenType(FrameGenType::OpticalFlow, DlssgBlock::None) ==
            FrameGenType::OpticalFlow);
    REQUIRE(ActiveFrameGenType(FrameGenType::Lsfg4, DlssgBlock::NotLoaded) == FrameGenType::Lsfg4);
}

TEST_CASE("LSFG 4.0 keeps fixed sample times when present buffers run short", "[video_core]") {
    using VideoCore::SelectLsfg4Outputs;
    for (u32 multiplier : {2U, 3U, 4U}) {
        REQUIRE(VideoCore::Lsfg4Multiplier(multiplier, 0) == multiplier);
        REQUIRE(VideoCore::Lsfg4Multiplier(multiplier, 120) == 2);
        for (size_t slots = 0; slots <= 4; ++slots) {
            const auto [first, count] = SelectLsfg4Outputs(multiplier, slots);
            REQUIRE(count <= slots);
            REQUIRE(first + count < multiplier);
            for (size_t i = 0; i < count; ++i) {
                REQUIRE((first + i + 1) * (count + 1) == (i + 1) * multiplier);
            }
        }
        REQUIRE(SelectLsfg4Outputs(multiplier, multiplier - 1).count == multiplier - 1);
    }
    REQUIRE(SelectLsfg4Outputs(3, 1).count == 0);
    REQUIRE(SelectLsfg4Outputs(4, 2).first == 1);
    REQUIRE(SelectLsfg4Outputs(4, 1).count == 1);
}
