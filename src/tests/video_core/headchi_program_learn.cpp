// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_program_learn.h"
#include "video_core/headchi_program_store.h"

namespace {

using namespace Headchii::ProgramLearn;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};
constexpr auto NoStage = TessellationStage::None;

/// A program the lowering takes (ampere_uniform_immediate_shift.cpp), another one for each value.
std::vector<Instruction> Native(u32 value) {
    return {Instruction{{0x3f057499, value, 0x08010604, 0x000fe200}}, Exit};
}

LoweredProgram Expected(u32 value) {
    return LowerAhead(Native(value), NoStage);
}

Program ProgramOf(u32 value, TessellationStage stage = NoStage) {
    Program program;
    program.stage = stage;
    program.native = Native(value);
    return program;
}

FileContents ReadBytes(const std::string& bytes, const Limits& limits = {}) {
    std::istringstream in{bytes, std::ios::binary};
    return ReadRecords(in, limits);
}

FileContents ReadFile(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    return ReadRecords(in);
}

bool Holds(const FileContents& contents, u32 value) {
    return std::ranges::any_of(contents.programs, [&](const Program& program) {
        return program.Is(Native(value), NoStage);
    });
}

struct TempFile {
    TempFile() {
        static int number = 0;
        path = std::filesystem::current_path() /
               ("headchii_program_learn_test_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
                std::to_string(number++) + ".bin");
    }
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(Beside(), ec);
    }
    std::filesystem::path Beside() const {
        std::filesystem::path beside = path;
        beside += ".new";
        return beside;
    }
    void Fill(const std::string& bytes) const {
        std::ofstream out{path, std::ios::binary};
        out << bytes;
    }
    std::filesystem::path path;
};

template <typename Condition>
bool WaitFor(Condition&& condition) {
    for (int i = 0; i < 2000 && !condition(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return condition();
}

bool WaitLoaded(const Store& store) {
    return WaitFor([&] { return store.Loaded(); });
}

/// A first use of `value`; `lowered_here` counts the lowerings on the spot.
LoweredProgram Meet(Store& store, int mode, u32 value, int& lowered_here) {
    const std::vector<Instruction> native = Native(value);
    return Lower(store, mode, native, NoStage, [&] {
        ++lowered_here;
        return LowerAhead(native, NoStage);
    });
}

} // namespace

TEST_CASE("ProgramLearn: switch values", "[video_core]") {
    CHECK(ParseMode(nullptr) == 0);
    CHECK(ParseMode("") == 0);
    CHECK(ParseMode("0") == 0);
    CHECK(ParseMode("1") == 1);
    CHECK(ParseMode("2") == 2);
    CHECK(ParseMode("3") == 0);
    CHECK(ParseMode("10") == 0);
    CHECK(ParseMode("-1") == 0);
}

TEST_CASE("ProgramLearn: each step has its count, sum and longest", "[video_core]") {
    Stats stats;
    stats.Note(Step::Lower, 5);
    stats.Note(Step::Lower, 9);
    stats.Note(Step::Lower, 3);
    stats.Note(Step::Hash, 2);
    const Row& lower = stats.steps[static_cast<size_t>(Step::Lower)];
    CHECK(lower.count.load() == 3);
    CHECK(lower.ns.load() == 17);
    CHECK(lower.longest_ns.load() == 9);
    CHECK(stats.steps[static_cast<size_t>(Step::Hash)].ns.load() == 2);
    CHECK(stats.steps[static_cast<size_t>(Step::Read)].count.load() == 0);
    stats.Reset();
    CHECK(lower.count.load() == 0);
    CHECK(lower.ns.load() == 0);
    CHECK(lower.longest_ns.load() == 0);
}

TEST_CASE("ProgramLearn: lowering ahead is the lowering of the first use", "[video_core]") {
    // The address and the trap list are what a first use gives besides the instructions.
    for (const u32 value : {0U, 1U, 0x12345678U, ~0U}) {
        const std::vector<Instruction> native = Native(value);
        for (const auto stage :
             {NoStage, TessellationStage::Control, TessellationStage::Evaluation}) {
            const LoweredProgram here = Shader::Ampere::LowerToMaxwell(
                native, {.geometry = false,
                         .tensor = true,
                         .native_code_address = 0x81234567080,
                         .verified_traps = {},
                         .tessellation_stage = stage});
            const LoweredProgram ahead = LowerAhead(native, stage);
            REQUIRE(ahead);
            CHECK(Same(here, ahead));
        }
    }
    CHECK_FALSE(Same(Expected(1), Expected(2)));
}

TEST_CASE("ProgramLearn: a guarded trap is lowered ahead as well", "[video_core]") {
    // ampere_trap_guards.cpp: without the list of traps the lowering refuses it.
    const std::array<Instruction, 5> guarded{{
        {{0xff037624, 0, 0x078e00ff, 0}},
        {{0x0300720c, 255, 0x03f06270, 0}},
        {{0x0947, 16, 0x03800000, 0}},
        {{0x795c, 4, 0x00300000, 0}},
        Exit,
    }};
    CHECK(TrapOffsets(guarded) == std::vector<u32>{48});
    CHECK(LowerAhead(guarded, NoStage));
    CHECK(TrapOffsets(Native(1)).empty());
}

TEST_CASE("ProgramLearn: a program is known by every byte and its stage", "[video_core]") {
    const Program program = ProgramOf(7);
    CHECK(program.Is(Native(7), NoStage));
    CHECK_FALSE(program.Is(Native(8), NoStage));
    CHECK_FALSE(program.Is(Native(7), TessellationStage::Control));
    std::vector<Instruction> longer = Native(7);
    longer.push_back(Exit);
    CHECK_FALSE(program.Is(longer, NoStage));
    // The scheduling bits count too: they are bytes of the program.
    std::vector<Instruction> other = Native(7);
    other[0].words[3] ^= 0x200;
    CHECK_FALSE(program.Is(other, NoStage));

    CHECK(HashOf(Native(7), NoStage) == HashOf(Native(7), NoStage));
    CHECK(HashOf(Native(7), NoStage) != HashOf(Native(8), NoStage));
    CHECK(HashOf(Native(7), NoStage) != HashOf(Native(7), TessellationStage::Control));
}

TEST_CASE("ProgramLearn: an equal hash is not enough, the bytes decide", "[video_core]") {
    // All programs have one hash here, so only the comparison of the bytes tells them apart:
    // without it the code of program 5 would be drawn with for program 6.
    const HashFunction one_for_all = [](std::span<const Instruction>, TessellationStage) -> u64 {
        return 1;
    };
    const TempFile file;
    file.Fill(RecordOf(ProgramOf(5)));
    Store store{Limits{}, one_for_all};
    store.Open(file.path);
    REQUIRE(WaitLoaded(store));
    REQUIRE(store.Size() == 1);
    int lowered_here = 0;
    CHECK(Same(Meet(store, 1, 6, lowered_here), Expected(6)));
    CHECK(lowered_here == 1);
    CHECK(g_stats.taken.load() == 0);
    // The same bytes in another stage are another program.
    CHECK(store.Find(Native(5), TessellationStage::Control) == nullptr);
    // One more instruction after the same ones, or one less.
    std::vector<Instruction> longer = Native(5);
    longer.push_back(Exit);
    CHECK(store.Find(longer, NoStage) == nullptr);
    CHECK(store.Find(std::span{longer}.first(1), NoStage) == nullptr);
    // Program 5 itself is taken still.
    CHECK(Same(Meet(store, 1, 5, lowered_here), Expected(5)));
    CHECK(lowered_here == 1);
    CHECK(g_stats.taken.load() == 1);
}

TEST_CASE("ProgramLearn: the file gives back what was written", "[video_core]") {
    const std::string bytes = RecordOf(ProgramOf(1)) +
                              RecordOf(ProgramOf(2, TessellationStage::Evaluation)) +
                              RecordOf(ProgramOf(3));
    CHECK(bytes.size() == 3 * RecordBytes(2));
    const FileContents contents = ReadBytes(bytes);
    REQUIRE(contents.programs.size() == 3);
    CHECK(contents.good_bytes == bytes.size());
    CHECK(contents.programs[0].Is(Native(1), NoStage));
    CHECK(contents.programs[1].Is(Native(2), TessellationStage::Evaluation));
    CHECK(contents.programs[2].Is(Native(3), NoStage));
    CHECK(ReadBytes({}).programs.empty());

    // No more than the limits.
    Limits two_programs;
    two_programs.file_programs = 2;
    CHECK(ReadBytes(bytes, two_programs).programs.size() == 2);
    CHECK(ReadBytes(bytes, two_programs).good_bytes == 2 * RecordBytes(2));
    Limits few_bytes;
    few_bytes.file_bytes = 2 * RecordBytes(2) - 1;
    CHECK(ReadBytes(bytes, few_bytes).programs.size() == 1);
}

TEST_CASE("ProgramLearn: a damaged file is read up to the damage", "[video_core]") {
    const std::string one = RecordOf(ProgramOf(1));
    const std::string two = RecordOf(ProgramOf(2));
    // Cut off anywhere in the second.
    for (size_t size = one.size(); size < one.size() + two.size(); ++size) {
        const FileContents contents = ReadBytes((one + two).substr(0, size));
        CHECK(contents.programs.size() == 1);
        CHECK(contents.good_bytes == one.size());
    }
    // Any byte of the second that counts is wrong.
    for (size_t at = 0; at < two.size(); ++at) {
        if (at >= offsetof(RecordHeader, unused) && at < offsetof(RecordHeader, hash)) {
            continue;
        }
        std::string wrong = two;
        wrong[at] = static_cast<char>(wrong[at] ^ 1);
        const FileContents contents = ReadBytes(one + wrong + one);
        CHECK(contents.programs.size() == 1);
        CHECK(contents.good_bytes == one.size());
    }
    CHECK(ReadBytes("not one of ours, and long enough for a header").programs.empty());
}

TEST_CASE("ProgramLearn: the first run learns, the second has them ready", "[video_core]") {
    const TempFile file;
    int lowered_here = 0;
    {
        Store store;
        store.Open(file.path);
        REQUIRE(WaitLoaded(store));
        CHECK(Same(Meet(store, 1, 5, lowered_here), Expected(5)));
        CHECK(lowered_here == 1);
        CHECK(Same(Meet(store, 1, 5, lowered_here), Expected(5))); // met again in the same run
        CHECK(lowered_here == 1);
        CHECK(g_stats.taken.load() == 1);
        CHECK(g_stats.lowered.load() == 1);
        store.Close(); // writes
        CHECK(store.Size() == 0);
        CHECK(store.HeldBytes() == 0);
    }
    CHECK(std::filesystem::file_size(file.path) == RecordBytes(2));
    {
        Store store;
        store.Open(file.path);
        REQUIRE(WaitLoaded(store));
        CHECK(store.Size() == 1);
        CHECK(Same(Meet(store, 1, 5, lowered_here), Expected(5)));
        CHECK(lowered_here == 1); // not lowered again
        // Mode 2 lowers all the same and compares.
        CHECK(Same(Meet(store, 2, 5, lowered_here), Expected(5)));
        CHECK(lowered_here == 2);
        CHECK(g_stats.checked.load() == 1);
        CHECK(g_stats.differ.load() == 0);
    }
    // Used again, not written again.
    CHECK(std::filesystem::file_size(file.path) == RecordBytes(2));
}

TEST_CASE("ProgramLearn: another version of the game learns its own programs", "[video_core]") {
    const TempFile file;
    file.Fill(RecordOf(ProgramOf(1)) + RecordOf(ProgramOf(2)));
    int lowered_here = 0;
    {
        Store store;
        store.Open(file.path);
        REQUIRE(WaitLoaded(store));
        // Program 1 is in both versions, 2 has become 12.
        CHECK(Same(Meet(store, 1, 1, lowered_here), Expected(1)));
        CHECK(lowered_here == 0);
        CHECK(Same(Meet(store, 1, 12, lowered_here), Expected(12)));
        CHECK(lowered_here == 1);
    }
    const FileContents contents = ReadFile(file.path);
    CHECK(contents.programs.size() == 3);
    CHECK(Holds(contents, 1));
    CHECK(Holds(contents, 2)); // back to the old version: still there
    CHECK(Holds(contents, 12));
}

TEST_CASE("ProgramLearn: mode 2 reports a difference and keeps the program lowered now",
          "[video_core]") {
    const TempFile file;
    Store store;
    store.Open(file.path);
    REQUIRE(WaitLoaded(store));
    store.Add(Native(5), NoStage, Expected(9)); // wrong on purpose
    int lowered_here = 0;
    CHECK(Same(Meet(store, 2, 5, lowered_here), Expected(5)));
    CHECK(lowered_here == 1);
    CHECK(g_stats.checked.load() == 1);
    CHECK(g_stats.differ.load() == 1);
}

TEST_CASE("ProgramLearn: a damaged end is cut off before new ones are added", "[video_core]") {
    const TempFile file;
    const std::string one = RecordOf(ProgramOf(1));
    file.Fill(one + one.substr(0, one.size() / 2));
    {
        Store store;
        store.Open(file.path);
        REQUIRE(WaitLoaded(store));
        CHECK(store.Size() == 1);
        store.Add(Native(2), NoStage, Expected(2));
    }
    const FileContents contents = ReadFile(file.path);
    CHECK(contents.programs.size() == 2);
    CHECK(Holds(contents, 2));
    CHECK(contents.good_bytes == std::filesystem::file_size(file.path));
}

TEST_CASE("ProgramLearn: a full file is made anew from the programs in use", "[video_core]") {
    const TempFile file;
    file.Fill(RecordOf(ProgramOf(1)) + RecordOf(ProgramOf(2)) + RecordOf(ProgramOf(3)));
    Limits limits;
    SECTION("full by the number of programs") {
        limits.file_programs = 3;
    }
    SECTION("full by its size") {
        limits.file_bytes = 3 * RecordBytes(2) + 1;
    }
    limits.write_every = std::chrono::milliseconds{1};
    int lowered_here = 0;
    Store store{limits};
    store.Open(file.path);
    REQUIRE(WaitLoaded(store));
    CHECK(Same(Meet(store, 1, 2, lowered_here), Expected(2)));
    CHECK(lowered_here == 0);
    CHECK(Same(Meet(store, 1, 4, lowered_here), Expected(4))); // the one too many
    // (Not by looking into the file: an open file can't be replaced.)
    REQUIRE(WaitFor([&] { return store.FileBytes() == 2 * RecordBytes(2); }));
    CHECK(ReadFile(file.path).programs.size() == 2);
    CHECK(Holds(ReadFile(file.path), 2));
    CHECK(Holds(ReadFile(file.path), 4));
    // Program 1 was dropped from the file, not from memory. Used after all, it comes back.
    CHECK(Same(Meet(store, 1, 1, lowered_here), Expected(1)));
    CHECK(lowered_here == 1);
    REQUIRE(WaitFor([&] { return store.FileBytes() == 3 * RecordBytes(2); }));
    CHECK(Holds(ReadFile(file.path), 1));
    // Full again with what this run uses: the file stays as it is, the game goes on.
    CHECK(Same(Meet(store, 1, 5, lowered_here), Expected(5)));
    store.Close();
    const FileContents contents = ReadFile(file.path);
    CHECK(contents.programs.size() == 3);
    CHECK_FALSE(Holds(contents, 3));
    CHECK_FALSE(Holds(contents, 5));
    CHECK(contents.good_bytes == std::filesystem::file_size(file.path));
    CHECK_FALSE(std::filesystem::exists(file.Beside()));
}

TEST_CASE("ProgramLearn: no more memory than allowed", "[video_core]") {
    const TempFile file;
    u64 for_one = 0;
    {
        Store store;
        store.Open(file.path);
        store.Add(Native(1), NoStage, Expected(1));
        for_one = store.HeldBytes();
        REQUIRE(for_one > 2 * sizeof(Instruction));
    }
    Limits limits;
    limits.memory_bytes = 4 * for_one;
    int lowered_here = 0;
    {
        Store store{limits};
        store.Open(file.path);
        REQUIRE(WaitLoaded(store));
        for (u32 value = 1; value <= 20; ++value) {
            CHECK(Same(Meet(store, 1, value, lowered_here), Expected(value)));
            CHECK(store.HeldBytes() <= limits.memory_bytes);
        }
        CHECK(store.Size() < 20);
        CHECK(lowered_here == 19); // all but the one of the first run
    }
    // The file's programs get half of it: the rest is for new ones.
    std::string many;
    for (u32 value = 1; value <= 20; ++value) {
        many += RecordOf(ProgramOf(value));
    }
    file.Fill(many);
    Store store{limits};
    store.Open(file.path);
    REQUIRE(WaitLoaded(store));
    CHECK(store.Size() > 0);
    CHECK(store.HeldBytes() <= limits.memory_bytes / 2);
    const size_t from_file = store.Size();
    CHECK(Same(Meet(store, 1, 99, lowered_here), Expected(99)));
    CHECK(store.Size() == from_file + 1);
}

TEST_CASE("ProgramLearn: an exit while the thread still lowers loses nothing", "[video_core]") {
    const TempFile file;
    constexpr u32 Many = 4000;
    std::string bytes;
    for (u32 value = 0; value < Many; ++value) {
        bytes += RecordOf(ProgramOf(value));
    }
    for (int round = 0; round < 5; ++round) {
        file.Fill(bytes);
        Store store;
        store.Open(file.path);
        store.Add(Native(Many + 1), NoStage, Expected(Many + 1));
        std::this_thread::sleep_for(std::chrono::milliseconds{round});
        store.Close();
        CHECK(store.Size() == 0);
        const FileContents contents = ReadFile(file.path);
        CHECK(contents.good_bytes == std::filesystem::file_size(file.path));
        CHECK(contents.programs.size() == Many + 1);
        CHECK(Holds(contents, Many + 1));
    }
    // Closed and opened again at once, as when another game starts.
    Store store;
    store.Open(file.path);
    store.Open(file.path);
    REQUIRE(WaitLoaded(store));
    CHECK(store.Size() == Many + 1);
}

TEST_CASE("ProgramLearn: a file that can't be written stops nothing", "[video_core]") {
    const TempFile file;
    file.Fill("in the way");
    int lowered_here = 0;
    Store store;
    store.Open(file.path / "programs.bin"); // a file is no folder
    REQUIRE(WaitLoaded(store));
    CHECK(Same(Meet(store, 1, 5, lowered_here), Expected(5)));
    CHECK(Same(Meet(store, 1, 5, lowered_here), Expected(5)));
    CHECK(lowered_here == 1);
    store.Close();
    CHECK(std::filesystem::file_size(file.path) == 10);
}

TEST_CASE("ProgramLearn: what can't be lowered is not kept, a closed store takes nothing",
          "[video_core]") {
    const TempFile file;
    Store store;
    store.Add(Native(1), NoStage, Expected(1));
    CHECK(store.Size() == 0);
    store.Open(file.path);
    REQUIRE(WaitLoaded(store));
    const std::vector<Instruction> endless{Native(1).front()}; // no EXIT
    const LoweredProgram refused = LowerAhead(endless, NoStage);
    REQUIRE_FALSE(refused);
    store.Add(endless, NoStage, refused);
    CHECK(store.Size() == 0);
    store.Close();
    CHECK_FALSE(std::filesystem::exists(file.path));
}
