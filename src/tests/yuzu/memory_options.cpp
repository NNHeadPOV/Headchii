// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "yuzu/util/memory_options.h"

namespace {

using namespace MemoryOptions;
using namespace PerformanceProfile;

constexpr std::uint64_t MiB = 1024 * 1024;

Switches Use(Table& table, Option option, bool at_start = true) {
    std::vector<std::string> notes;
    const Switches applied = Apply(table, SwitchesOf(option), at_start, notes, FromOption);
    CHECK(notes.empty());
    return applied;
}

void Set(Table& table, const std::string& name, const std::string& value, int source) {
    table.values[name] = value;
    table.origin[name] = source;
}

} // Anonymous namespace

TEST_CASE("Without saved rows textures are off and buffers automatic", "[yuzu][memory_options]") {
    for (const char* const ini :
         {"", "[UI]\ntextures_ahead\\default=true\ntextures_ahead=true\n"
              "keep_freed_buffers\\default=true\nkeep_freed_buffers=1\n",
          "[UI]\ntextures_ahead=true\nkeep_freed_buffers=1\n",
          "[Renderer]\ntextures_ahead\\default=false\ntextures_ahead=true\n",
          "[UI]\ntextures_ahead\\default=false\ntextures_ahead=maybe\n"
          "keep_freed_buffers\\default=false\nkeep_freed_buffers=3\n"}) {
        const Saved saved = ReadSaved(ini);
        CHECK_FALSE(saved.textures_ahead);
        CHECK(saved.keep_buffers == Keep::Automatic);
    }
}

TEST_CASE("The saved rows are read as the settings write them", "[yuzu][memory_options]") {
    const Saved on = ReadSaved("[UI]\r\nkeep_freed_buffers\\default=false\r\n"
                               "keep_freed_buffers=1\r\nperformance_profile\\default=true\r\n"
                               "performance_profile=0\r\ntextures_ahead\\default=false\r\n"
                               "textures_ahead=true\r\n");
    CHECK(on.textures_ahead);
    CHECK(on.keep_buffers == Keep::On);
    const Saved off = ReadSaved("[UI]\ntextures_ahead\\default=false\ntextures_ahead=false\n"
                                "keep_freed_buffers\\default=false\nkeep_freed_buffers=2\n");
    CHECK_FALSE(off.textures_ahead);
    CHECK(off.keep_buffers == Keep::Off);
}

TEST_CASE("Automatic keeps buffers from 16 GB up", "[yuzu][memory_options]") {
    CHECK_FALSE(KeepsOnCard(true, 0));
    CHECK_FALSE(KeepsOnCard(true, 8188 * MiB));
    CHECK_FALSE(KeepsOnCard(true, 12282 * MiB));
    CHECK(KeepsOnCard(true, 15992 * MiB));
    CHECK(KeepsOnCard(true, 16376 * MiB));
    CHECK(KeepsOnCard(true, 32187 * MiB));
    // Graphics that share the PC's memory, and a card pretended to be smaller.
    CHECK_FALSE(KeepsOnCard(false, 48000 * MiB));
    CHECK_FALSE(KeepsOnCard(true, 32187 * MiB, 8192));
    CHECK(KeepsOnCard(true, 32187 * MiB, 16376));
    // The line is the profiles' own.
    for (const std::uint64_t mib : {15359ULL, 15360ULL, 15992ULL, 16384ULL}) {
        CHECK(KeepsOnCard(true, mib * MiB) == (ForCard(true, mib * MiB) == Profile::From16Gb));
        CHECK(KeepsOnCard(true, mib * MiB) == (mib >= 15360));
    }
}

TEST_CASE("A row's switches win over built-in values and the profile", "[yuzu][memory_options]") {
    Table table;
    Set(table, "HEADCHI_VIEW_ONCE", "0", FromBuiltIn);
    Set(table, "EDEN_NX2_TC_CEILING_MIB", "7680", FromBuiltIn);
    Set(table, "HEADCHI_BUFFER_GC_RETAIN", "0", FromProfile);
    // Without the row nothing changes: the ceiling stays the built-in one.
    CHECK(FindOverrides(table, Option::TexturesAhead).empty());
    CHECK(Use(table, Option::TexturesAhead) == SwitchesOf(Option::TexturesAhead));
    CHECK(Use(table, Option::KeepBuffers, false) == SwitchesOf(Option::KeepBuffers));
    CHECK(table.values == Switches{{"EDEN_NX2_TC_CEILING_MIB", "auto"},
                                   {"HEADCHI_BUFFER_GC_RETAIN", "1536"},
                                   {"HEADCHI_TEXTURE_AHEAD", "1500"},
                                   {"HEADCHI_TEXTURE_AHEAD_NEAR", "6144"},
                                   {"HEADCHI_VIEW_ONCE", "2"}});
    CHECK(table.origin["HEADCHI_VIEW_ONCE"] == FromOption);
    // A profile settled later leaves them alone.
    std::vector<std::string> notes;
    CHECK(Apply(table, {{"HEADCHI_VIEW_ONCE", "1"}}, false, notes).empty());
    CHECK(table.values["HEADCHI_VIEW_ONCE"] == "2");
    CHECK(FindOverrides(table, Option::TexturesAhead).empty());
    CHECK(FindOverrides(table, Option::KeepBuffers).empty());
}

TEST_CASE("HEADCHI_VIEW_ONCE stays the profile's when textures are made ahead too",
          "[yuzu][memory_options]") {
    const Switches file{{"HEADCHI_COPY_SHARE", "8"}, {"HEADCHI_VIEW_ONCE", "2"}};
    std::vector<std::string> notes;
    Table table;
    Set(table, "HEADCHI_VIEW_ONCE", "0", FromBuiltIn);
    CHECK(Apply(table, Shared(file, file), true, notes) == file);
    CHECK_FALSE(Use(table, Option::TexturesAhead).contains("HEADCHI_VIEW_ONCE"));
    CHECK(table.origin["HEADCHI_VIEW_ONCE"] == FromProfile);
    CHECK(Apply(table, file, false, notes).empty()); // the first game settles the profile
    CHECK(table.values["HEADCHI_VIEW_ONCE"] == "2");
    CHECK(UsedText(table, file.size()) ==
          "2 of its 2 switches used: HEADCHI_COPY_SHARE=8, HEADCHI_VIEW_ONCE=2");

    // A profile file without it or with another value: the row sets its own.
    for (const Switches& other : {Switches{}, Switches{{"HEADCHI_VIEW_ONCE", "0"}}}) {
        Table changed;
        Set(changed, "HEADCHI_VIEW_ONCE", "0", FromBuiltIn);
        Apply(changed, other, true, notes);
        CHECK(Use(changed, Option::TexturesAhead) == SwitchesOf(Option::TexturesAhead));
        CHECK(changed.values["HEADCHI_VIEW_ONCE"] == "2");
        CHECK(changed.origin["HEADCHI_VIEW_ONCE"] == FromOption);
    }

    // The player's own value wins over both, wherever it is set.
    for (const int source :
         {int{FromUserFile}, int{FromExeFile}, int{FromProfilingMode}, int{FromEnvironment}}) {
        Table own;
        if (source == FromEnvironment) {
            own.environment = {{"HEADCHI_VIEW_ONCE", "0"}};
        } else {
            Set(own, "HEADCHI_VIEW_ONCE", "0", source);
        }
        CHECK(Apply(own, file, true, notes) == Switches{{"HEADCHI_COPY_SHARE", "8"}});
        CHECK_FALSE(Use(own, Option::TexturesAhead).contains("HEADCHI_VIEW_ONCE"));
        CHECK(own.values.contains("HEADCHI_VIEW_ONCE") == (source != FromEnvironment));
        CHECK(FindProfileOverrides(own, file).size() == 1);
        CHECK(FindOverrides(own, Option::TexturesAhead).size() == 1);
    }
    CHECK(notes.empty());
}

TEST_CASE("Switch files, profiling mode and the environment win over a row",
          "[yuzu][memory_options]") {
    for (const int source : {int{FromUserFile}, int{FromExeFile}, int{FromProfilingMode}}) {
        Table table;
        Set(table, "HEADCHI_BUFFER_GC_RETAIN", "0", source);
        CHECK(Use(table, Option::KeepBuffers).empty());
        CHECK(table.values["HEADCHI_BUFFER_GC_RETAIN"] == "0");
        const auto found = FindOverrides(table, Option::KeepBuffers);
        REQUIRE(found.size() == 1);
        CHECK(found[0].name == "HEADCHI_BUFFER_GC_RETAIN");
        CHECK(found[0].value == "0");
        CHECK(found[0].source == source);
        CHECK(FindOverrides(table, Option::TexturesAhead).empty());
    }
    // The environment comes before a file's value of the same name.
    Table table;
    table.environment = {{"HEADCHI_TEXTURE_AHEAD_NEAR", "2560"}};
    Set(table, "HEADCHI_TEXTURE_AHEAD_NEAR", "4096", FromUserFile);
    CHECK(Use(table, Option::TexturesAhead) ==
          Switches{{"EDEN_NX2_TC_CEILING_MIB", "auto"},
                   {"HEADCHI_TEXTURE_AHEAD", "1500"},
                   {"HEADCHI_VIEW_ONCE", "2"}});
    const auto found = FindOverrides(table, Option::TexturesAhead);
    REQUIRE(found.size() == 1);
    CHECK_FALSE(found[0].goes_with);
    CHECK(found[0].name == "HEADCHI_TEXTURE_AHEAD_NEAR");
    CHECK(found[0].value == "2560");
    CHECK(found[0].source == FromEnvironment);
}

TEST_CASE("A switch set elsewhere shows under the profile when it differs from the profile's",
          "[yuzu][memory_options]") {
    const Switches profile{{"EDEN_NX2_WARM_VIEW", "1"}, {"HEADCHI_COPY_SHARE", "8"}};
    std::vector<std::string> notes;
    Table table;
    table.environment = {{"HEADCHI_COPY_SHARE", "4"}};
    Set(table, "EDEN_NX2_WARM_VIEW", "0", FromUserFile);
    CHECK(Apply(table, profile, true, notes).empty()); // neither of the profile's values is used
    const auto found = FindProfileOverrides(table, profile);
    REQUIRE(found.size() == 2);
    CHECK(found[0].name == "EDEN_NX2_WARM_VIEW");
    CHECK(found[0].value == "0");
    CHECK(found[0].source == FromUserFile);
    CHECK(found[1].name == "HEADCHI_COPY_SHARE");
    CHECK(found[1].value == "4");
    CHECK(found[1].source == FromEnvironment);

    // The profile's own value set elsewhere changes nothing, and a built-in value does not win.
    Table same;
    Set(same, "EDEN_NX2_WARM_VIEW", "1", FromExeFile);
    Set(same, "HEADCHI_COPY_SHARE", "0", FromBuiltIn);
    CHECK(FindProfileOverrides(same, profile).empty());
    CHECK(Apply(same, profile, true, notes) == Switches{{"HEADCHI_COPY_SHARE", "8"}});
    CHECK(FindProfileOverrides(same, profile).empty());
    // HEADCHI_PROFILE=0: no profile, nothing to win over.
    CHECK(FindProfileOverrides(table, {}).empty());
}

TEST_CASE("HEADCHI_VIEW_ONCE set elsewhere shows when it differs from the row's",
          "[yuzu][memory_options]") {
    Table table;
    Set(table, "HEADCHI_VIEW_ONCE", "0", FromUserFile);
    CHECK_FALSE(Use(table, Option::TexturesAhead).contains("HEADCHI_VIEW_ONCE"));
    auto found = FindOverrides(table, Option::TexturesAhead);
    REQUIRE(found.size() == 1);
    CHECK(found[0].name == "HEADCHI_VIEW_ONCE");
    CHECK(found[0].value == "0");
    CHECK(found[0].source == FromUserFile);
    CHECK(FindOverrides(table, Option::KeepBuffers).empty());
    Set(table, "HEADCHI_VIEW_ONCE", "2", FromUserFile);
    CHECK(FindOverrides(table, Option::TexturesAhead).empty());
    // Several at once are all named.
    Set(table, "HEADCHI_VIEW_ONCE", "1", FromExeFile);
    Set(table, "HEADCHI_TEXTURE_AHEAD", "0", FromUserFile);
    CHECK(FindOverrides(table, Option::TexturesAhead).size() == 2);
}

TEST_CASE("A texture ceiling set elsewhere wins over textures made ahead and shows",
          "[yuzu][memory_options]") {
    for (const char* const value : {"0", "7680", "12000"}) {
        for (const int source : {int{FromUserFile}, int{FromExeFile}, int{FromEnvironment}}) {
            Table table;
            if (source == FromEnvironment) {
                table.environment = {{"EDEN_NX2_TC_CEILING_MIB", value}};
            } else {
                Set(table, "EDEN_NX2_TC_CEILING_MIB", value, source);
            }
            const Switches applied = Use(table, Option::TexturesAhead);
            CHECK_FALSE(applied.contains("EDEN_NX2_TC_CEILING_MIB"));
            CHECK(applied.size() == 3);
            const auto found = FindOverrides(table, Option::TexturesAhead);
            REQUIRE(found.size() == 1);
            CHECK(found[0].name == "EDEN_NX2_TC_CEILING_MIB");
            CHECK(found[0].value == value);
            CHECK(found[0].source == source);
            CHECK(found[0].goes_with); // the window shows it only while the box is ticked
            CHECK(FindOverrides(table, Option::KeepBuffers).empty());
        }
    }
    Table same;
    Set(same, "EDEN_NX2_TC_CEILING_MIB", "auto", FromUserFile);
    CHECK(FindOverrides(same, Option::TexturesAhead).empty());
}
