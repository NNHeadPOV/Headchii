// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "yuzu/util/performance_profile.h"

namespace {

using namespace PerformanceProfile;

constexpr std::uint64_t MiB = 1024 * 1024;

Table BuiltIn() {
    Table table;
    table.values = {{"HEADCHI_COPY_SHARE", "0"}, {"HEADCHI_CARD_COPIES", "2"}};
    table.origin = {{"HEADCHI_COPY_SHARE", FromBuiltIn}, {"HEADCHI_CARD_COPIES", FromBuiltIn}};
    return table;
}

} // Anonymous namespace

TEST_CASE("A profile file's lines are read, comments and blank lines skipped",
          "[yuzu][performance_profile]") {
    const Contents contents = Parse("\xEF\xBB\xBF# first\r\n\r\n  HEADCHI_COPY_SHARE = 8 \r\n"
                                    "EDEN_NX2_WARM_VIEW=1\n#HEADCHI_TEXTURE_AHEAD=1500\n"
                                    "HEADCHI_LIST_AHEAD=1\nHEADCHI_LIST_AHEAD=2");
    CHECK(contents.switches == Switches{{"EDEN_NX2_WARM_VIEW", "1"},
                                        {"HEADCHI_COPY_SHARE", "8"},
                                        {"HEADCHI_LIST_AHEAD", "2"}});
    CHECK(contents.notes.empty());
}

TEST_CASE("A bad line in a profile file is left out alone and noted",
          "[yuzu][performance_profile]") {
    const Contents contents =
        Parse("no value here\nHEADCHI_PROFILE=0\nPATH=1\nFRITCHII_OCCLUSION_VISIBLE=1\n"
              "headchi_copy_share=8\nHEADCHI_COPY_SHARE=9\nHEADCHI_COPY_SHARE=-1\n"
              "HEADCHI_COPY_SHARE=\nHEADCHI_COPY_SHARE=0x8\nHEADCHI_COPY_SHARE=8 # eight\n"
              "HEADCHI_VIEW_ONCE=99999999999999999999\nHEADCHI_FLOAT_ATOMICS=1\n");
    CHECK(contents.switches == Switches{{"HEADCHI_FLOAT_ATOMICS", "1"}});
    CHECK(contents.notes.size() == 11);
}

TEST_CASE("A profile may not hold what costs card memory", "[yuzu][performance_profile]") {
    const Contents contents = Parse("HEADCHI_TEXTURE_AHEAD=1500\nHEADCHI_TEXTURE_AHEAD_NEAR=6144\n"
                                    "HEADCHI_BUFFER_GC_RETAIN=1536\nHEADCHI_COPY_SHARE=8\n");
    CHECK(contents.switches == Switches{{"HEADCHI_COPY_SHARE", "8"}});
    CHECK(contents.notes.size() == 3);
}

TEST_CASE("A bad value does not undo an earlier good one", "[yuzu][performance_profile]") {
    const Contents contents = Parse("HEADCHI_COPY_SHARE=4\nHEADCHI_COPY_SHARE=lots\n");
    CHECK(contents.switches == Switches{{"HEADCHI_COPY_SHARE", "4"}});
    CHECK(contents.notes.size() == 1);
}

TEST_CASE("An empty or broken profile file sets nothing and says so",
          "[yuzu][performance_profile]") {
    using namespace std::string_view_literals;
    const std::string huge(MaxFileBytes + 1, '\n');
    for (const std::string_view text :
         {""sv, "\n\n"sv, "# only a comment"sv, "H\0E\0A\0D\0=\0"sv, std::string_view{huge}}) {
        const Contents contents = Parse(text);
        CHECK(contents.switches.empty());
        CHECK(contents.notes.size() == 1);
    }
}

TEST_CASE("What a note quotes stays short and printable", "[yuzu][performance_profile]") {
    const Contents contents = Parse(std::string(5000, 'x') + "\n\x1b[31mred\n");
    REQUIRE(contents.notes.size() == 3);
    CHECK(contents.notes[0].size() < 120);
    CHECK(contents.notes[1].find('\x1b') == std::string::npos);
}

TEST_CASE("The saved choice is read as the settings write it", "[yuzu][performance_profile]") {
    CHECK(ReadChoice("") == Choice::Automatic);
    // The numbers are saved: 1 stays the larger cards' profile and 2 the smaller ones'.
    CHECK(static_cast<std::uint32_t>(Choice::From16Gb) == 1);
    CHECK(static_cast<std::uint32_t>(Choice::Under16Gb) == 2);
    CHECK(ReadChoice("[UI]\r\nperformance_profile\\default=false\r\nperformance_profile=1\r\n") ==
          Choice::From16Gb);
    CHECK(ReadChoice("[UI]\nperformance_profile=2\nperformance_profile\\default=false") ==
          Choice::Under16Gb);
    // The settings use the default while the twin says so or is missing.
    CHECK(ReadChoice("[UI]\nperformance_profile\\default=true\nperformance_profile=1\n") ==
          Choice::Automatic);
    CHECK(ReadChoice("[UI]\nperformance_profile=1\n") == Choice::Automatic);
    // Another section, and values the box does not have.
    CHECK(ReadChoice("[Renderer]\nperformance_profile\\default=false\nperformance_profile=1\n") ==
          Choice::Automatic);
    CHECK(ReadChoice("[UI]\nperformance_profile\\default=false\nperformance_profile=3\n") ==
          Choice::Automatic);
    CHECK(ReadChoice("[UI]\nperformance_profile\\default=false\nperformance_profile=over\n") ==
          Choice::Automatic);
}

TEST_CASE("The card's memory picks the profile", "[yuzu][performance_profile]") {
    CHECK(ForCard(true, 0) == Profile::Under16Gb);
    CHECK(ForCard(true, 8188 * MiB) == Profile::Under16Gb);
    CHECK(ForCard(true, 12282 * MiB) == Profile::Under16Gb);
    CHECK(ForCard(true, 15360 * MiB - 1) == Profile::Under16Gb);
    CHECK(ForCard(true, 15360 * MiB) == Profile::From16Gb);
    // Cards sold as 16 GB.
    CHECK(ForCard(true, 15992 * MiB) == Profile::From16Gb);
    CHECK(ForCard(true, 16376 * MiB) == Profile::From16Gb);
    CHECK(ForCard(true, 16384 * MiB) == Profile::From16Gb);
    CHECK(ForCard(true, 24564 * MiB) == Profile::From16Gb);
    CHECK(ForCard(true, 32187 * MiB) == Profile::From16Gb);
    // Graphics that share the PC's memory report a large part of it.
    CHECK(ForCard(false, 48000 * MiB) == Profile::Under16Gb);
    // A card pretended to be smaller counts as that one, a limit above the card changes nothing.
    CHECK(ForCard(true, 32187 * MiB, 8192) == Profile::Under16Gb);
    CHECK(ForCard(true, 32187 * MiB, 16384) == Profile::From16Gb);
    CHECK(ForCard(true, 12282 * MiB, 24576) == Profile::Under16Gb);
}

TEST_CASE("HEADCHI_PROFILE turns the profile off or names one", "[yuzu][performance_profile]") {
    CHECK(ParseForced("0") == Profile::None);
    CHECK(ParseForced("off") == Profile::None);
    CHECK(ParseForced("16gb-or-more") == Profile::From16Gb);
    CHECK(ParseForced("under-16gb") == Profile::Under16Gb);
    // The names of the test builds before the line moved still pick the profile in their place.
    CHECK(ParseForced("over-16gb") == Profile::From16Gb);
    CHECK(ParseForced("16gb-or-less") == Profile::Under16Gb);
    CHECK_FALSE(ParseForced("").has_value());
    CHECK_FALSE(ParseForced("1").has_value());
    CHECK_FALSE(ParseForced("none").has_value());
}

TEST_CASE("A profile beats a built-in value and nothing else", "[yuzu][performance_profile]") {
    Table table = BuiltIn();
    table.environment = {{"HEADCHI_FLOAT_ATOMICS", "0"}};
    table.values["HEADCHI_LIST_AHEAD"] = "0";
    table.origin["HEADCHI_LIST_AHEAD"] = FromUserFile;
    table.values["HEADCHI_LIST_AHEAD_CUT"] = "0";
    table.origin["HEADCHI_LIST_AHEAD_CUT"] = FromExeFile;
    table.values["HEADCHI_LIST_AHEAD_KNOWN"] = "0";
    table.origin["HEADCHI_LIST_AHEAD_KNOWN"] = FromProfilingMode;
    std::vector<std::string> notes;
    const Switches applied = Apply(table,
                                   {{"HEADCHI_COPY_SHARE", "8"},
                                    {"HEADCHI_FLOAT_ATOMICS", "1"},
                                    {"HEADCHI_LIST_AHEAD", "2"},
                                    {"HEADCHI_LIST_AHEAD_CUT", "1"},
                                    {"HEADCHI_LIST_AHEAD_KNOWN", "2"},
                                    {"EDEN_NX2_WARM_VIEW", "1"}},
                                   true, notes);
    CHECK(applied == Switches{{"EDEN_NX2_WARM_VIEW", "1"}, {"HEADCHI_COPY_SHARE", "8"}});
    CHECK(table.values["HEADCHI_COPY_SHARE"] == "8");
    CHECK(table.origin["HEADCHI_COPY_SHARE"] == FromProfile);
    CHECK(table.origin["EDEN_NX2_WARM_VIEW"] == FromProfile);
    CHECK(table.values["HEADCHI_LIST_AHEAD"] == "0");
    CHECK(table.values["HEADCHI_LIST_AHEAD_CUT"] == "0");
    CHECK(table.values["HEADCHI_LIST_AHEAD_KNOWN"] == "0");
    CHECK_FALSE(table.values.contains("HEADCHI_FLOAT_ATOMICS"));
    CHECK(table.values["HEADCHI_CARD_COPIES"] == "2");
    CHECK(notes.empty());
    // The log names what it set and nothing else.
    CHECK(UsedText(table, 6) ==
          "2 of its 6 switches used: EDEN_NX2_WARM_VIEW=1, HEADCHI_COPY_SHARE=8");
}

TEST_CASE("A profile that sets nothing is a short log line", "[yuzu][performance_profile]") {
    CHECK(UsedText(BuiltIn(), 0) == "0 of its 0 switches used");
}

TEST_CASE("Automatic sets the shared lines at the start and the rest with the card",
          "[yuzu][performance_profile]") {
    const Switches over{{"EDEN_NX2_WARM_VIEW", "1"},
                        {"HEADCHI_COPY_SHARE", "8"},
                        {"HEADCHI_FLOAT_ATOMICS", "1"}};
    const Switches up_to{{"EDEN_NX2_WARM_VIEW", "1"}, {"HEADCHI_COPY_SHARE", "4"}};
    Table table = BuiltIn();
    std::vector<std::string> notes;
    CHECK(Apply(table, Shared(over, up_to), true, notes) == Switches{{"EDEN_NX2_WARM_VIEW", "1"}});
    CHECK(table.values["HEADCHI_COPY_SHARE"] == "0");
    CHECK(Apply(table, over, false, notes) ==
          Switches{{"HEADCHI_COPY_SHARE", "8"}, {"HEADCHI_FLOAT_ATOMICS", "1"}});
    CHECK(table.origin["EDEN_NX2_WARM_VIEW"] == FromProfile);
    CHECK(notes.empty());
}

TEST_CASE("A switch read at the start cannot follow the card", "[yuzu][performance_profile]") {
    const Switches over{{"EDEN_NX2_WARM_VIEW", "1"}, {"HEADCHI_COPY_SHARE", "8"}};
    const Switches up_to{{"EDEN_NX2_WARM_VIEW", "0"}, {"HEADCHI_COPY_SHARE", "8"}};
    Table table = BuiltIn();
    std::vector<std::string> notes;
    CHECK(Apply(table, Shared(over, up_to), true, notes) == Switches{{"HEADCHI_COPY_SHARE", "8"}});
    CHECK(Apply(table, over, false, notes).empty());
    CHECK_FALSE(table.values.contains("EDEN_NX2_WARM_VIEW"));
    CHECK(notes.size() == 1);
}
