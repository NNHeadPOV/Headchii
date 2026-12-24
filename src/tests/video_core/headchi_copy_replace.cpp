// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <random>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/copy_replace.h"

using Vulkan::UploadBatch;
using Vulkan::CopyReplace::Contents;
using Vulkan::CopyReplace::CountWrong;
using Vulkan::CopyReplace::Dropped;
using Vulkan::CopyReplace::Original;
using Vulkan::CopyReplace::Outcome;
using Vulkan::CopyReplace::Recorder;
using Vulkan::CopyReplace::Replace;

namespace {

VkBuffer Handle(size_t index) {
    return reinterpret_cast<VkBuffer>(uintptr_t{index + 1});
}

const VkBuffer STREAM = Handle(0);
const VkBuffer OTHER = Handle(1);
const VkBuffer TARGET = Handle(2);
const VkBuffer SECOND = Handle(3);

void Add(UploadBatch& batch, VkBuffer src, VkBuffer dst, VkBufferCopy copy) {
    const std::array region{copy};
    REQUIRE(batch.CanAdd(src, dst, region));
    batch.Add(src, dst, region);
}

Outcome Try(UploadBatch& batch, VkBuffer src, VkBuffer dst, VkBufferCopy copy) {
    Dropped dropped;
    return Replace(batch, src, dst, copy, dropped);
}

std::vector<Original> List(const UploadBatch& batch) {
    std::vector<Original> list;
    for (const UploadBatch::Group& group : batch.groups) {
        for (u32 i = group.first; i < group.first + group.count; ++i) {
            list.push_back({group.src, group.dst, batch.copies[i]});
        }
    }
    return list;
}

bool Same(const UploadBatch& batch, const std::vector<Original>& want) {
    const std::vector<Original> have = List(batch);
    // Every copy is in exactly one group.
    return have.size() == batch.copies.size() &&
           std::ranges::equal(have, want, [](const Original& a, const Original& b) {
               return a.src == b.src && a.dst == b.dst && a.copy.srcOffset == b.copy.srcOffset &&
                      a.copy.dstOffset == b.copy.dstOffset && a.copy.size == b.copy.size;
           });
}

constexpr size_t Buffers = 5;
constexpr size_t Bytes = 48;
using Memory = std::array<std::array<u32, Bytes>, Buffers>;

Memory Fresh() {
    Memory memory;
    u32 value = 0;
    for (auto& buffer : memory) {
        for (u32& byte : buffer) {
            byte = ++value;
        }
    }
    return memory;
}

size_t Index(VkBuffer buffer) {
    return static_cast<size_t>(reinterpret_cast<uintptr_t>(buffer)) - 1;
}

void Run(Memory& memory, const Memory& sources, const Original& it) {
    for (size_t i = 0; i < it.copy.size; ++i) {
        memory[Index(it.dst)][it.copy.dstOffset + i] =
            sources[Index(it.src)][it.copy.srcOffset + i];
    }
}

/// The recorders' clock: only Wait moves it.
Recorder::Time g_now{std::chrono::hours{1}};
Recorder::Time TestClock() {
    return g_now;
}
void Wait(int milliseconds) {
    g_now += std::chrono::milliseconds{milliseconds};
}

Contents Leave(const std::vector<Original>& originals) {
    Contents contents;
    for (const Original& it : originals) {
        contents.Copy(it.src, it.dst, it.copy);
    }
    return contents;
}

/// Scheduler::RecordUpload and FlushUploads around one Recorder, with the card's memory.
struct Machine {
    explicit Machine(int mode, u32 seed = 0, bool each_ = false)
        : each{each_}, recorder{mode, each_, &TestClock}, random{seed} {}

    void Upload(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies) {
        for (const VkBufferCopy& copy : copies) {
            const std::span<const VkBufferCopy> region{&copy, 1};
            const bool refused = !batch.Empty() && !batch.CanAdd(src, dst, region);
            const bool replaced = recorder.Take(batch, src, dst, copy, copies.size(), refused);
            if (refused && !replaced) {
                Flush(true);
            }
            if (!replaced) {
                batch.Add(src, dst, region);
            }
            recorder.Join(src, dst, copy);
            ++regions;
        }
    }

    void Flush(bool refused) {
        if (batch.Empty()) {
            return;
        }
        ++batches;
        pairs += each ? batch.copies.size() : 1;
        largest = (std::max)(largest, batch.copies.size());
        hazards += UploadBatch::CountHazards(batch.copies, batch.groups);
        wrong += recorder.Recorded(batch, refused, each);
        // The card runs the copies of one batch in any order and at once: all read what was there
        // before the batch, and they write in a random order.
        std::vector<Original> list = List(batch);
        std::ranges::shuffle(list, random);
        const Memory before = memory;
        for (const Original& it : list) {
            Run(memory, before, it);
        }
        batch.copies.clear();
        batch.groups.clear();
        recorder.Clear();
    }

    bool each;
    Recorder recorder;
    std::mt19937 random;
    UploadBatch batch;
    Memory memory = Fresh();
    u64 regions{};
    u64 batches{};
    u64 pairs{};
    u64 hazards{};
    u64 wrong{};
    size_t largest{};
};

Recorder::Second Sum(const Recorder& recorder) {
    Recorder::Second sum;
    for (const Recorder::Second& second : recorder.Now().seconds) {
        sum.recorded.batches += second.recorded.batches;
        sum.recorded.pairs += second.recorded.pairs;
        sum.other.batches += second.other.batches;
        sum.other.pairs += second.other.pairs;
        sum.replaced += second.replaced;
    }
    return sum;
}

} // namespace

TEST_CASE("A copy of the same bytes takes the earlier one's place", "[video_core][copy_replace]") {
    UploadBatch batch;
    Add(batch, STREAM, TARGET, {0, 0, 16});
    Add(batch, STREAM, TARGET, {16, 64, 16});
    Add(batch, STREAM, SECOND, {32, 64, 16});
    Dropped dropped;
    CHECK(Replace(batch, STREAM, TARGET, {48, 64, 16}, dropped) == Outcome::Exact);
    CHECK(dropped.copies == 1);
    CHECK(dropped.bytes == 16);
    // The same offsets in the other destination are not touched.
    CHECK(Same(batch, {{STREAM, TARGET, {0, 0, 16}},
                       {STREAM, SECOND, {32, 64, 16}},
                       {STREAM, TARGET, {48, 64, 16}}}));
    // And again: only the newest stays.
    CHECK(Replace(batch, STREAM, TARGET, {64, 64, 16}, dropped) == Outcome::Exact);
    CHECK(batch.copies.size() == 3);
    CHECK(batch.copies.back().srcOffset == 64);
}

TEST_CASE("Another source buffer keeps the groups right", "[video_core][copy_replace]") {
    UploadBatch batch;
    Add(batch, STREAM, TARGET, {0, 0, 16});
    Add(batch, STREAM, TARGET, {16, 16, 16});
    Add(batch, STREAM, TARGET, {32, 32, 16});
    CHECK(Try(batch, OTHER, TARGET, {0, 16, 16}) == Outcome::Exact);
    CHECK(Same(batch, {{STREAM, TARGET, {0, 0, 16}},
                       {STREAM, TARGET, {32, 32, 16}},
                       {OTHER, TARGET, {0, 16, 16}}}));
    // The only copy of a batch: its group goes with it, and its source is free to be written.
    UploadBatch single;
    Add(single, STREAM, TARGET, {0, 0, 16});
    CHECK(Try(single, OTHER, TARGET, {0, 0, 16}) == Outcome::Exact);
    REQUIRE(single.groups.size() == 1);
    CHECK(single.groups[0].src == OTHER);
    CHECK(single.CanAdd(OTHER, STREAM, std::array{VkBufferCopy{0, 0, 16}}));
}

TEST_CASE("A copy that covers whole copies takes their place", "[video_core][copy_replace]") {
    UploadBatch batch;
    Add(batch, STREAM, TARGET, {0, 0, 16});
    Add(batch, STREAM, TARGET, {16, 32, 16});
    Add(batch, OTHER, TARGET, {0, 48, 16});
    Add(batch, STREAM, TARGET, {32, 64, 16});
    CHECK(Try(batch, STREAM, TARGET, {64, 24, 40}) == Outcome::Covered);
    CHECK(Same(batch, {{STREAM, TARGET, {0, 0, 16}},
                       {STREAM, TARGET, {32, 64, 16}},
                       {STREAM, TARGET, {64, 24, 40}}}));
}

TEST_CASE("Whatever is not written again whole ends the batch", "[video_core][copy_replace]") {
    UploadBatch batch;
    Add(batch, STREAM, TARGET, {0, 16, 16});
    Add(batch, STREAM, TARGET, {16, 32, 16});
    Add(batch, OTHER, SECOND, {0, 0, 16});
    const std::vector<Original> before = List(batch);
    CHECK(Try(batch, STREAM, TARGET, {64, 16, 8}) == Outcome::Partial);  // smaller
    CHECK(Try(batch, STREAM, TARGET, {64, 24, 8}) == Outcome::Partial);
    CHECK(Try(batch, STREAM, TARGET, {64, 16, 24}) == Outcome::Partial); // one whole, one not
    CHECK(Try(batch, STREAM, TARGET, {64, 8, 16}) == Outcome::Partial);
    CHECK(Try(batch, SECOND, TARGET, {64, 16, 16}) == Outcome::Conflict); // reads a written buffer
    CHECK(Try(batch, TARGET, SECOND, {64, 0, 16}) == Outcome::Conflict);
    CHECK(Try(batch, SECOND, STREAM, {64, 16, 16}) == Outcome::Conflict); // writes a read one
    CHECK(Try(batch, STREAM, TARGET, {64, 48, 16}) == Outcome::Full);     // nothing in its way
    CHECK(Same(batch, before));
}

TEST_CASE("A full batch still takes a copy of the same bytes", "[video_core][copy_replace]") {
    UploadBatch batch;
    for (u32 i = 0; i < UploadBatch::MaxCopies; ++i) {
        Add(batch, STREAM, TARGET, {i * 16, i * 16, 16});
    }
    CHECK(Try(batch, STREAM, TARGET, {4096, 160, 16}) == Outcome::Exact);
    CHECK(batch.copies.size() == UploadBatch::MaxCopies);
    CHECK(UploadBatch::CountHazards(batch.copies, batch.groups) == 0);
    CHECK(Try(batch, STREAM, TARGET, {4096, 8192, 16}) == Outcome::Full);
}

TEST_CASE("The check notices a wrong batch", "[video_core][copy_replace]") {
    const std::vector<Original> originals{{STREAM, TARGET, {0, 0, 16}},
                                          {STREAM, TARGET, {16, 32, 16}},
                                          {STREAM, TARGET, {32, 0, 16}}};
    const auto wrong = [&](const std::vector<Original>& batch_list) {
        UploadBatch batch;
        for (const Original& it : batch_list) {
            batch.Add(it.src, it.dst, std::array{it.copy});
        }
        return CountWrong(Leave(originals), batch.copies, batch.groups);
    };
    CHECK(wrong({originals[1], originals[2]}) == 0);
    CHECK(wrong({originals[2], originals[1]}) == 0);
    CHECK(wrong({originals[0], originals[1]}) != 0); // the old bytes
    CHECK(wrong({originals[2]}) != 0);               // a copy lost
    CHECK(wrong(originals) != 0);                    // both writers in one batch
    CHECK(wrong({{STREAM, TARGET, {32, 0, 8}}, originals[1]}) != 0);
    CHECK(wrong({{OTHER, TARGET, {32, 0, 16}}, originals[1]}) != 0);
    CHECK(wrong({originals[1], originals[2], {STREAM, SECOND, {0, 0, 16}}}) != 0);
    // A copy of the batch that reads what another one of it writes, before it or after it.
    const std::vector<Original> chain{{STREAM, TARGET, {0, 0, 16}}, {TARGET, SECOND, {8, 0, 16}}};
    UploadBatch batch;
    for (const Original& it : chain) {
        batch.Add(it.src, it.dst, std::array{it.copy});
    }
    CHECK(CountWrong(Leave(chain), batch.copies, batch.groups) != 0);
    const std::vector<Original> turned{{STREAM, TARGET, {0, 0, 16}}, {OTHER, STREAM, {0, 8, 16}}};
    UploadBatch second;
    for (const Original& it : turned) {
        second.Add(it.src, it.dst, std::array{it.copy});
    }
    CHECK(CountWrong(Leave(turned), second.copies, second.groups) != 0);
}

TEST_CASE("What copies leave is followed through the copies before", "[video_core][copy_replace]") {
    // TARGET 0-16 from STREAM 100, 4 bytes in it again from OTHER 200, then SECOND from TARGET 4.
    const Contents contents = Leave({{STREAM, TARGET, {100, 0, 16}},
                                     {OTHER, TARGET, {200, 6, 4}},
                                     {TARGET, SECOND, {4, 32, 16}}});
    const auto origin = [&](VkBuffer buffer, VkDeviceSize offset) {
        return contents.Origin({std::bit_cast<u64>(buffer), offset});
    };
    const auto byte = [](VkBuffer buffer, VkDeviceSize offset) {
        return Contents::Byte{std::bit_cast<u64>(buffer), offset};
    };
    CHECK(origin(TARGET, 5) == byte(STREAM, 105));
    CHECK(origin(TARGET, 6) == byte(OTHER, 200));
    CHECK(origin(TARGET, 10) == byte(STREAM, 110));
    CHECK(origin(TARGET, 16) == byte(TARGET, 16));
    CHECK(origin(SECOND, 31) == byte(SECOND, 31));
    CHECK(origin(SECOND, 33) == byte(STREAM, 105));
    CHECK(origin(SECOND, 34) == byte(OTHER, 200));
    CHECK(origin(SECOND, 43) == byte(STREAM, 115));
    CHECK(origin(SECOND, 44) == byte(TARGET, 16));
    CHECK(origin(SECOND, 48) == byte(SECOND, 48));
}

TEST_CASE("The check allows writing what a copy taken out read", "[video_core][copy_replace]") {
    const std::vector<Original> originals{{STREAM, TARGET, {0, 0, 16}},
                                          {OTHER, TARGET, {0, 0, 16}},
                                          {OTHER, STREAM, {0, 0, 16}}};
    Memory ordered = Fresh();
    for (const Original& it : originals) {
        const Memory before = ordered;
        Run(ordered, before, it);
    }
    for (const int mode : {1, 2, 3}) {
        Machine machine{mode};
        for (const Original& it : originals) {
            machine.Upload(it.src, it.dst, std::array{it.copy});
        }
        machine.Flush(false);
        CHECK(machine.wrong == 0);
        CHECK(machine.hazards == 0);
        CHECK(machine.memory == ordered);
        // One batch instead of two, and no fallback in the barriers.
        const Recorder::Second sum = Sum(machine.recorder);
        CHECK(sum.replaced == 1);
        CHECK(sum.recorded.batches == (mode == 1 ? 2U : 1U));
        CHECK(sum.recorded.pairs == (mode == 1 ? 2U : 1U));
        if (mode != 2) {
            CHECK(sum.other.batches == (mode == 1 ? 1U : 2U));
            CHECK(sum.other.pairs == (mode == 1 ? 1U : 2U));
        }
    }
}

TEST_CASE("A replacement and the batch it saves are in one window", "[video_core][copy_replace]") {
    const std::array first{VkBufferCopy{0, 0, 16}};
    const std::array again{VkBufferCopy{16, 0, 16}};
    for (const int mode : {1, 2, 3}) {
        for (const int late : {-1, 0, 1, 25'000}) {
            Machine machine{mode};
            machine.Upload(STREAM, TARGET, first);
            machine.Flush(false); // starts the first window
            machine.Upload(STREAM, TARGET, first);
            CHECK(Sum(machine.recorder).recorded.batches == 1);
            Wait(10'000 + late);
            machine.Upload(STREAM, TARGET, again);
            // One step: the replacement with the batch that ended because of it (recorded in mode
            // 1, today's in mode 3), in the same second of the same window. 35 s are five seconds
            // into the fourth window.
            const bool same_window = late < 0;
            const size_t second = same_window ? 9 : late == 25'000 ? 5 : 0;
            const Recorder::Second step = machine.recorder.Now().seconds[second];
            CHECK(step.replaced == 1);
            CHECK(step.recorded.batches == (mode == 1 ? 1U : 0U));
            CHECK(step.other.batches == (mode == 3 ? 1U : 0U));
            const Recorder::Second sum = Sum(machine.recorder);
            CHECK(sum.replaced == 1);
            CHECK(sum.recorded.batches == (same_window ? 1U : 0U) + (mode == 1 ? 1U : 0U));
            machine.Flush(false);
            const Recorder::Second all = Sum(machine.recorder);
            CHECK(all.recorded.batches == sum.recorded.batches + 1);
            CHECK(all.other.batches == sum.other.batches + (mode == 2 ? 0U : 1U));
        }
    }
}

TEST_CASE("A batch recorded after a pause is in that second", "[video_core][copy_replace]") {
    const std::array copy{VkBufferCopy{0, 0, 16}};
    for (const int mode : {1, 2, 3}) {
        Machine machine{mode};
        machine.Upload(STREAM, TARGET, copy);
        machine.Flush(false);
        machine.Upload(STREAM, TARGET, copy);
        Wait(5500);
        machine.Flush(false);
        const Recorder::Counts counts = machine.recorder.Now();
        CHECK(counts.seconds[0].recorded.batches == 1);
        CHECK(counts.seconds[5].recorded.batches == 1);
        CHECK(counts.seconds[5].other.batches == (mode == 2 ? 0U : 1U));
        CHECK(counts.regions == 2);
        // Regions go with their batch: this one is in the next window as a whole.
        machine.Upload(STREAM, TARGET, copy);
        Wait(5000);
        machine.Flush(false);
        CHECK(machine.recorder.Now().regions == 1);
        CHECK(Sum(machine.recorder).recorded.batches == 1);
    }
}

TEST_CASE("Barriers are counted as they are recorded", "[video_core][copy_replace]") {
    // Two copies, then one that covers both.
    for (const bool each : {false, true}) {
        for (const int mode : {1, 3}) {
            Machine machine{mode, 0, each};
            machine.Upload(STREAM, TARGET, std::array{VkBufferCopy{0, 0, 16}});
            machine.Upload(STREAM, TARGET, std::array{VkBufferCopy{16, 16, 16}});
            machine.Upload(STREAM, TARGET, std::array{VkBufferCopy{0, 0, 32}});
            machine.Flush(false);
            const Recorder::Second sum = Sum(machine.recorder);
            const Recorder::Made& today = mode == 1 ? sum.recorded : sum.other;
            const Recorder::Made& replacing = mode == 1 ? sum.other : sum.recorded;
            CHECK(today.batches == 2);
            CHECK(replacing.batches == 1);
            CHECK(today.pairs == (each ? 3U : 2U));
            CHECK(replacing.pairs == 1);
        }
    }
    // A wrong batch: the originals are recorded instead, each with its own pair.
    Recorder recorder{3, false, &TestClock};
    UploadBatch batch;
    for (u32 i = 0; i < 3; ++i) {
        const VkBufferCopy copy{i * 16, i * 16, 16};
        CHECK_FALSE(recorder.Take(batch, STREAM, TARGET, copy, 1, false));
        Add(batch, STREAM, TARGET, copy);
        recorder.Join(STREAM, TARGET, copy);
    }
    const std::vector<Original> originals = List(batch);
    batch.copies[1].srcOffset = 0;
    CHECK(recorder.Recorded(batch, false, false) != 0);
    CHECK(recorder.Wrong() != 0);
    CHECK(Sum(recorder).recorded.batches == 1);
    CHECK(Sum(recorder).recorded.pairs == 3);
    CHECK(Sum(recorder).other.pairs == 1);
    recorder.Restore(batch);
    CHECK(Same(batch, originals));
}

TEST_CASE("The check does not grow with the copies taken out", "[video_core][copy_replace]") {
    Contents contents;
    for (u32 i = 0; i < 5000; ++i) {
        contents.Copy(STREAM, TARGET, {i * 16, 0, 16});
        contents.Copy(STREAM, TARGET, {i * 16, 64, 16});
    }
    CHECK(contents.pieces.size() == 2);
    CHECK(contents.Origin({std::bit_cast<u64>(TARGET), 65}) ==
          Contents::Byte{std::bit_cast<u64>(STREAM), 4999U * 16U + 1U});
}

TEST_CASE("Random copies leave the bytes the copies in order leave", "[video_core][copy_replace]") {
    u64 replaced = 0;
    u64 covered = 0;
    u64 several = 0;
    u64 saved = 0;
    for (u32 seed = 0; seed < 400; ++seed) {
        std::mt19937 random{seed};
        const bool each = seed % 4 == 3;
        const auto pick = [&](u32 count) { return static_cast<size_t>(random() % count); };
        Machine today{1, seed, each};
        Machine on{2, seed, each};
        Machine checked{3, seed, each};
        Memory ordered = Fresh();
        for (u32 step = 0; step < 200; ++step) {
            if (pick(12) == 0) {
                // Another command, a chunk for the worker or a submission: all sees the memory.
                today.Flush(false);
                on.Flush(false);
                checked.Flush(false);
                REQUIRE(today.memory == ordered);
                REQUIRE(on.memory == ordered);
                REQUIRE(checked.memory == ordered);
                continue;
            }
            // Mostly two sources and two destinations, now and then any pair.
            const bool any = pick(seed % 2 == 0 ? 16 : 3) == 0;
            const size_t src = any ? pick(Buffers) : pick(2);
            size_t dst = any ? pick(Buffers) : 2 + pick(2);
            if (src == dst) {
                dst = (dst + 1) % Buffers;
            }
            std::vector<VkBufferCopy> copies(pick(8) == 0 ? 2 + pick(2) : 1);
            for (VkBufferCopy& copy : copies) {
                copy.size = 4 * (1 + pick(3));
                copy.srcOffset = pick(static_cast<u32>(Bytes - copy.size + 1));
                copy.dstOffset = 4 * pick(static_cast<u32>((Bytes - copy.size) / 4 + 1));
                const Memory before = ordered;
                Run(ordered, before, {Handle(src), Handle(dst), copy});
            }
            today.Upload(Handle(src), Handle(dst), copies);
            on.Upload(Handle(src), Handle(dst), copies);
            checked.Upload(Handle(src), Handle(dst), copies);
        }
        today.Flush(false);
        on.Flush(false);
        checked.Flush(false);
        REQUIRE(today.memory == ordered);
        REQUIRE(on.memory == ordered);
        REQUIRE(checked.memory == ordered);
        REQUIRE(today.hazards + on.hazards + checked.hazards == 0);
        REQUIRE(checked.wrong == 0);
        REQUIRE((std::max)(on.largest, checked.largest) <= UploadBatch::MaxCopies);
        // Counting (1) foretells what replacing (2) records, and the check (3) knows both.
        REQUIRE(on.batches == checked.batches);
        REQUIRE(on.batches <= today.batches);
        // The clock stands still, so all of it is in one window.
        const Recorder::Second counted = Sum(today.recorder);
        const Recorder::Second both = Sum(checked.recorder);
        REQUIRE(counted.recorded.batches == today.batches);
        REQUIRE(counted.recorded.pairs == today.pairs);
        REQUIRE(counted.other.batches == on.batches);
        REQUIRE(counted.other.pairs == on.pairs);
        REQUIRE(both.recorded.batches == checked.batches);
        REQUIRE(both.recorded.pairs == checked.pairs);
        REQUIRE(both.other.batches == today.batches);
        REQUIRE(both.other.pairs == today.pairs);
        REQUIRE(Sum(on.recorder).recorded.pairs == on.pairs);
        REQUIRE(today.recorder.Now().regions == today.regions);
        REQUIRE(checked.recorder.Now().regions == checked.regions);
        REQUIRE(today.recorder.Now().outcomes == checked.recorder.Now().outcomes);
        const auto& outcomes = checked.recorder.Now().outcomes;
        replaced += outcomes[static_cast<size_t>(Outcome::Exact)];
        covered += outcomes[static_cast<size_t>(Outcome::Covered)];
        several += outcomes[static_cast<size_t>(Outcome::Several)];
        saved += today.batches - on.batches;
    }
    CHECK(replaced > 1000);
    CHECK(covered > 1000);
    CHECK(several > 100);
    CHECK(saved > 1000);
}
