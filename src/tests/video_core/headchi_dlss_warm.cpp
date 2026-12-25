// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_dlss_warm.h"

namespace Warm = VideoCommon::DlssWarm;

namespace {
constexpr bool Has(Warm::Ahead ahead, std::string_view words) {
    return Warm::Text(ahead).find(words) != std::string_view::npos;
}

/// What is told, in its order: the note, the work (9), the end.
constexpr std::array<std::size_t, 3> Told() {
    std::array<std::size_t, 3> told{7, 7, 7};
    std::size_t count = 0;
    const auto tell = [&](std::size_t value) { told[count++] = value; };
    {
        const Warm::LoadingNote note{tell};
        told[count++] = 9;
    }
    return told;
}
} // Anonymous namespace

TEST_CASE("HEADCHI_DLSS_WARM is off unless it is 1 or 2", "[dlss_warm]") {
    STATIC_REQUIRE(Warm::ParseSwitch(nullptr) == Warm::Switch::Off);
    STATIC_REQUIRE(Warm::ParseSwitch("") == Warm::Switch::Off);
    STATIC_REQUIRE(Warm::ParseSwitch("0") == Warm::Switch::Off);
    STATIC_REQUIRE(Warm::ParseSwitch("1") == Warm::Switch::Warm);
    STATIC_REQUIRE(Warm::ParseSwitch("2") == Warm::Switch::Measure);
    STATIC_REQUIRE(Warm::ParseSwitch("3") == Warm::Switch::Off);
    STATIC_REQUIRE(Warm::ParseSwitch("10") == Warm::Switch::Off);
}

TEST_CASE("A refused evaluation or release is named, and nothing is called a success",
          "[dlss_warm]") {
    using Warm::Ahead;
    STATIC_REQUIRE(Warm::Judge(false, false) == Ahead::NotMade);
    STATIC_REQUIRE(Warm::Judge(false, true) == Ahead::NotMade);
    STATIC_REQUIRE(Warm::Judge(true, false) == Ahead::NotReleased);
    STATIC_REQUIRE(Warm::Judge(true, true) == Ahead::Unconfirmed);
    STATIC_REQUIRE(Warm::Text(Ahead::NotMade).starts_with("NOT made"));
    STATIC_REQUIRE(Has(Ahead::NotReleased, "NOT released"));
    // Both calls taken still says where NVIDIA's own errors are.
    STATIC_REQUIRE(Has(Ahead::Unconfirmed, "NGX ... failed"));
    STATIC_REQUIRE_FALSE(Has(Ahead::NotMade, "succe") || Has(Ahead::NotMade, "made ahead"));
    STATIC_REQUIRE_FALSE(Has(Ahead::NotReleased, "succe") || Has(Ahead::NotReleased, "made ahead"));
    STATIC_REQUIRE_FALSE(Has(Ahead::Unconfirmed, "succe") || Has(Ahead::Unconfirmed, "made ahead"));
}

TEST_CASE("The loading screen names the DLSS work, and only that", "[dlss_warm]") {
    STATIC_REQUIRE(Warm::IsLoadingNote(true, Warm::LOADING_NOTE, 0));
    // What every start sends: Prepare 0 of 0, Build n of m, Complete 0 of 0.
    STATIC_REQUIRE_FALSE(Warm::IsLoadingNote(true, 0, 0));
    STATIC_REQUIRE_FALSE(Warm::IsLoadingNote(false, 0, 0));
    STATIC_REQUIRE_FALSE(Warm::IsLoadingNote(false, 1, 0));
    STATIC_REQUIRE_FALSE(Warm::IsLoadingNote(false, 1, 5000));
    STATIC_REQUIRE_FALSE(Warm::IsLoadingNote(true, 1, 5000));

    STATIC_REQUIRE(Told() == std::array<std::size_t, 3>{Warm::LOADING_NOTE, 9, 0});
}

TEST_CASE("The note is taken back when the DLSS work throws", "[dlss_warm]") {
    std::vector<std::size_t> told;
    const std::function<void(std::size_t)> tell = [&](std::size_t value) { told.push_back(value); };
    try {
        const Warm::LoadingNote note{tell};
        throw std::runtime_error{"no memory"};
    } catch (const std::runtime_error&) {
    }
    REQUIRE(told == std::vector<std::size_t>{Warm::LOADING_NOTE, 0});
}

TEST_CASE("DLSS is made ahead at the sizes Ocarina's first scene uses", "[dlss_warm]") {
    // Max Resolution, output Auto: 4K from the 1440p scene; Native keeps the scene's size.
    STATIC_REQUIRE(Warm::OcarinaSizes(true, 1440, 0, false) == Warm::Sizes{2560, 1440, 3840, 2160});
    STATIC_REQUIRE(Warm::OcarinaSizes(true, 1440, 0, true) == Warm::Sizes{2560, 1440, 2560, 1440});
    // An output of 1440p is the game's own target.
    STATIC_REQUIRE(Warm::OcarinaSizes(true, 1440, 1440, false) ==
                   Warm::Sizes{2560, 1440, 2560, 1440});
    // A lowered scene (oot_render_height).
    STATIC_REQUIRE(Warm::OcarinaSizes(true, 720, 1080, false) ==
                   Warm::Sizes{1280, 720, 1920, 1080});
    // Without Max Resolution: 1080p to the game's 1440p target, or 1x anti-aliasing.
    STATIC_REQUIRE(Warm::OcarinaSizes(false, 1440, 0, false) ==
                   Warm::Sizes{1920, 1080, 2560, 1440});
    STATIC_REQUIRE(Warm::OcarinaSizes(false, 1440, 1080, false) ==
                   Warm::Sizes{1920, 1080, 1920, 1080});
}
