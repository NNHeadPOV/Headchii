// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <random>
#include <span>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/uniform_stream_reuse.h"
#include "video_core/headchi_uniform_once.h"

namespace {
namespace Once = Headchii::UniformOnce;

struct GuestMemory {
    std::array<u8, 16384> bytes{};
    void ReadBlockUnsafe(u64 address, void* to, u32 size) const {
        std::memcpy(to, bytes.data() + address, size);
    }
    const u8* GetSpan(u64 address, u32) const {
        return bytes.data() + address;
    }
};

/// `Id`: a type, and so a reuse state, of its own for each loop.
template <int Id>
struct FakeRuntime {
    struct StreamUniformRef {
        u32 allocation;
    };
    struct UniformEntry {
        u32 allocation;
        u32 size;
        bool operator==(const UniformEntry&) const = default;
    };
    std::vector<std::vector<u8>> allocations;
    std::vector<UniformEntry> pushed;
    StreamUniformRef last{};
    u64 epoch{1};
    bool readable{true};
    u32 pushes{};

    u64 StreamEpoch() const {
        return epoch;
    }
    StreamUniformRef LastStreamUniformRef() const {
        return last;
    }
    std::span<u8> AllocateStreamUniform(u32 size) {
        last = StreamUniformRef{static_cast<u32>(allocations.size())};
        return allocations.emplace_back(size);
    }
    std::span<u8> BindMappedUniformBuffer(size_t, u32, u32 size) {
        const std::span<u8> room = AllocateStreamUniform(size);
        RebindStreamUniform(last, size);
        return room;
    }
    void RebindStreamUniform(const StreamUniformRef& ref, u32 size) {
        pushed.push_back(MakeUniformEntry(true, ref, size));
    }
    bool UniformEntryForm() const {
        return true;
    }
    UniformEntry MakeUniformEntry(bool, const StreamUniformRef& ref, u32 size) const {
        return {ref.allocation, size};
    }
    void PushUniformEntries(std::span<const UniformEntry> entries) {
        pushed.insert(pushed.end(), entries.begin(), entries.end());
        ++pushes;
    }
    std::span<const UniformEntry> NewestUniformEntries(u32 count) const {
        if (!readable || pushed.size() < count) {
            return {};
        }
        return std::span{pushed}.last(count);
    }
    bool SameUniformEntry(bool, const UniformEntry& a, const UniformEntry& b) const {
        return a == b;
    }
    const u8* UniformCardBytes(const StreamUniformRef& ref, u32 size) const {
        return ref.allocation < allocations.size() && allocations[ref.allocation].size() == size
                   ? allocations[ref.allocation].data()
                   : nullptr;
    }
};

using New = FakeRuntime<0>;
using Old = FakeRuntime<1>;
template <class R>
using ReuseOf = VideoCommon::UniformStreamReuse<typename R::StreamUniformRef>;
static_assert(Once::OnceRuntime<New>);
static_assert(VideoCommon::StreamUniformReusable<Old>);
static_assert(ReuseOf<New>::NumSlots == Once::MaxBatch);

/// Today's code as the game runs it: compares in place.
struct InPlace {
    int before = VideoCommon::g_ubo_inplace_switch.exchange(1);
    ~InPlace() {
        VideoCommon::g_ubo_inplace_switch.store(before);
    }
};

struct Bench {
    GuestMemory memory;
    New runtime;
    std::unique_ptr<ReuseOf<New>> reuse = std::make_unique<ReuseOf<New>>();
    std::unique_ptr<Once::BindCheck<ReuseOf<New>>> check =
        std::make_unique<Once::BindCheck<ReuseOf<New>>>();
    Once::Batch<New> batch;

    auto Read(u64 address, u32 size) {
        return [this, address, size](u8* to) { memory.ReadBlockUnsafe(address, to, size); };
    }
    void Bind(u32 slot, u64 address, u32 size) {
        Once::BindStream(*reuse, runtime, 0, slot, address, size, memory.GetSpan(address, size),
                         [&](const auto& ref) {
                             batch.Add(runtime.MakeUniformEntry(true, ref, size), slot, size);
                         });
    }
    /// `body` in place of the bind.
    template <class Body>
    auto Checked(u32 slot, u64 address, u32 size, Body&& body) {
        check->Before(runtime, Read(address, size));
        body();
        return check->After(*reuse, runtime, 0, slot, size, Read(address, size));
    }
};
} // namespace

TEST_CASE("HEADCHI_UNIFORM_ONCE is off unless it is exactly 1 or 2", "[video_core]") {
    for (const char* const value : {static_cast<const char*>(nullptr), "", "0", "3", "1x", "10",
                                    " 1", "-1", "on"}) {
        REQUIRE(Once::ParseMode(value) == Once::Off);
    }
    REQUIRE(Once::ParseMode("1") == Once::Use);
    REQUIRE(Once::ParseMode("2") == Once::Check);
}

TEST_CASE("The uniform loop binds what today's code binds", "[video_core]") {
    const InPlace in_place;
    VideoCommon::ResetUniformStreamReuse<New>();
    VideoCommon::ResetUniformStreamReuse<Old>();
    auto& new_reuse = VideoCommon::UniformStreamReuseState<New::StreamUniformRef>();
    auto& old_reuse = VideoCommon::UniformStreamReuseState<Old::StreamUniformRef>();
    new_reuse.rebinds = old_reuse.rebinds = 0;
    auto memory = std::make_unique<GuestMemory>();
    New runtime;
    Old old;
    std::mt19937 random{7};
    const auto below = [&](u32 limit) { return static_cast<u32>(random() % limit); };
    for (u32 stage_bind = 0; stage_bind < 6000; ++stage_bind) {
        if (below(23) == 0) {
            ++runtime.epoch;
            ++old.epoch;
        }
        const size_t stage = below(5);
        Once::Batch<New> batch;
        for (u32 slot = 0; slot < Once::MaxBatch; ++slot) {
            if (below(3) == 0) {
                continue;
            }
            // Few ranges and sizes, so that slots see the same bytes, other bytes and other sizes.
            const u64 address = below(6) * 512;
            const u32 size = 16 + below(3) * 100;
            if (below(9) == 0) {
                memory->bytes[address + below(size)] ^= static_cast<u8>(1 + below(255));
            }
            Once::BindStream(new_reuse, runtime, stage, slot, address, size,
                             memory->GetSpan(address, size), [&](const auto& ref) {
                                 batch.Add(runtime.MakeUniformEntry(true, ref, size), slot, size);
                             });
            REQUIRE(VideoCommon::BindSmallUniformReusing(old, *memory, stage, slot, 0, address,
                                                         size));
            REQUIRE(std::memcmp(runtime.allocations[batch.entries[batch.count - 1].allocation]
                                    .data(),
                                memory->bytes.data() + address, size) == 0);
        }
        runtime.PushUniformEntries(batch.Entries());
        REQUIRE(Once::BatchRight(new_reuse, runtime, stage, batch) == true);
    }
    REQUIRE(runtime.pushed.size() == old.pushed.size());
    for (size_t i = 0; i < old.pushed.size(); ++i) {
        REQUIRE(runtime.pushed[i].allocation == old.pushed[i].allocation);
        REQUIRE(runtime.pushed[i].size == old.pushed[i].size);
    }
    REQUIRE(runtime.allocations == old.allocations);
    REQUIRE(new_reuse.rebinds == old_reuse.rebinds);
    REQUIRE(new_reuse.rebinds > 1000);
    REQUIRE(runtime.allocations.size() > 1000);
    for (size_t stage = 0; stage < 5; ++stage) {
        for (u32 slot = 0; slot < Once::MaxBatch; ++slot) {
            const auto& a = new_reuse.slots[stage][slot];
            const auto& b = old_reuse.slots[stage][slot];
            REQUIRE((a.copy == b.copy && a.serial == b.serial && a.misses == b.misses &&
                     a.direct == b.direct));
            REQUIRE(new_reuse.copies[a.copy].address == old_reuse.copies[b.copy].address);
            REQUIRE(new_reuse.copies[a.copy].tick == old_reuse.copies[b.copy].tick);
        }
    }
}

TEST_CASE("The uniform check passes right binds and finds wrong ones", "[video_core]") {
    Bench bench;
    constexpr u32 Slot = 3;
    constexpr u64 Address = 256;
    constexpr u32 Size = 200;
    const auto bind = [&] { bench.Bind(Slot, Address, Size); };
    const auto first = bench.Checked(Slot, Address, Size, bind);
    REQUIRE((first.wrong == 0 && !first.moved));

    SECTION("a byte written before or after the look at it is no difference") {
        auto result = bench.Checked(Slot, Address, Size, [&] {
            bench.memory.bytes[Address + 9] ^= 0x40;
            bind();
        });
        REQUIRE((result.wrong == 0 && result.moved));
        bench.batch.count = 0;
        result = bench.Checked(Slot, Address, Size, [&] {
            bind();
            bench.memory.bytes[Address + 9] ^= 0x20;
        });
        REQUIRE((result.wrong == 0 && result.moved));
    }
    SECTION("the old copy bound though a byte changed") {
        bench.memory.bytes[Address + 5] ^= 0x40;
        REQUIRE(bench.Checked(Slot, Address, Size, [] {}).wrong == Once::WrongBytes);
    }
    SECTION("another byte written meanwhile does not excuse it") {
        bench.memory.bytes[Address + 5] ^= 0x40;
        const auto result = bench.Checked(
            Slot, Address, Size, [&] { bench.memory.bytes[Address + 6] ^= 0x40; });
        REQUIRE((result.wrong == Once::WrongBytes && result.moved));
    }
    SECTION("nor does the same byte written meanwhile") {
        bench.memory.bytes[Address + 5] = 0x46;
        const auto result =
            bench.Checked(Slot, Address, Size, [&] { bench.memory.bytes[Address + 5] = 0x66; });
        REQUIRE(result.wrong == Once::WrongBytes);
    }
    SECTION("the last byte counts") {
        bench.memory.bytes[Address + Size - 1] ^= 1;
        REQUIRE(bench.Checked(Slot, Address, Size, [] {}).wrong == Once::WrongBytes);
    }
    SECTION("an allocation of an older epoch") {
        ++bench.runtime.epoch;
        REQUIRE(bench.Checked(Slot, Address, Size, [] {}).wrong == Once::WrongEpoch);
        bench.batch.count = 0;
        REQUIRE(bench.Checked(Slot, Address, Size, bind).wrong == 0);
        bench.batch.count = 0;
        REQUIRE(bench
                    .Checked(Slot, Address, Size,
                             [&] {
                                 bind();
                                 ++bench.runtime.epoch;
                             })
                    .wrong == 0);
    }
    SECTION("a copy that is another bind's") {
        auto& copy = bench.reuse->copies[bench.reuse->slots[0][Slot].copy];
        REQUIRE(bench.Checked(Slot, Address, Size, [&] { ++copy.serial; }).wrong ==
                Once::WrongSlot);
        REQUIRE((bench.Checked(Slot, Address, Size - 16, [] {}).wrong & Once::WrongSlot) != 0);
    }
    SECTION("the card's memory is read every so often, and only its bytes count") {
        const u32 allocation = bench.batch.entries[0].allocation;
        bench.runtime.allocations[allocation][Size - 1] ^= 1;
        u32 read = 0;
        u32 wrong = 0;
        for (u32 i = 0; i < 2 * Once::CardEvery; ++i) {
            bench.batch.count = 0;
            const auto result = bench.Checked(Slot, Address, Size, bind);
            read += result.card ? 1 : 0;
            wrong += result.wrong == Once::WrongCard ? 1 : 0;
            REQUIRE((result.wrong & ~Once::WrongCard) == 0);
        }
        REQUIRE((read == 2 && wrong == 2));
        bench.runtime.allocations.clear();
        u32 unseen = 0;
        for (u32 i = 0; i < Once::CardEvery; ++i) {
            const auto result = bench.Checked(Slot, Address, Size, [] {});
            unseen += result.card_unseen ? 1 : 0;
            REQUIRE((result.wrong == 0 && !result.card));
        }
        REQUIRE(unseen == 1);
    }
}

TEST_CASE("The uniform check reads a stage's descriptors back", "[video_core]") {
    Bench bench;
    for (const u32 slot : {1U, 4U, 9U}) {
        bench.memory.bytes[slot * 256] = static_cast<u8>(slot);
        bench.Bind(slot, slot * 256, 64 + slot * 16);
    }
    const auto right = [&] {
        return Once::BatchRight(*bench.reuse, bench.runtime, 0, bench.batch);
    };
    bench.runtime.PushUniformEntries(bench.batch.Entries());
    REQUIRE((bench.batch.count == 3 && bench.batch.last_size == 64 + 9 * 16));
    REQUIRE(right() == true);

    auto& pushed = bench.runtime.pushed;
    SECTION("two swapped") {
        std::swap(pushed[0], pushed[1]);
        REQUIRE(right() == false);
    }
    SECTION("one missing or one too many") {
        pushed.pop_back();
        REQUIRE(!right().has_value());
        pushed.insert(pushed.begin(), New::UniformEntry{77, 64});
        REQUIRE(right() == false);
        pushed = {bench.batch.entries[0], bench.batch.entries[1], bench.batch.entries[2],
                  bench.batch.entries[2]};
        REQUIRE(right() == false);
    }
    SECTION("another size, or another allocation in both the packet and the list pushed") {
        ++pushed[2].size;
        REQUIRE(right() == false);
        --pushed[2].size;
        REQUIRE(right() == true);
        bench.batch.entries[1].allocation = 0;
        pushed[1].allocation = 0;
        REQUIRE(right() == false);
    }
    SECTION("recorded at once: not readable is not right") {
        bench.runtime.readable = false;
        REQUIRE(!right().has_value());
    }
}

TEST_CASE("The uniform check counts every difference", "[video_core]") {
    Once::Stats stats;
    Once::BindCheck<ReuseOf<New>>::Result result;
    stats.NoteBind(result, 0, 0, 0, 16);
    result.wrong = Once::WrongBytes | Once::WrongSlot;
    result.moved = result.card = true;
    stats.NoteBind(result, 0, 0, 0, 16);
    REQUIRE((stats.compared == 2 && stats.moved == 1 && stats.card == 1 && stats.differ == 1));
    stats.NoteBatch(std::nullopt, 0, 3);
    stats.NoteBatch(true, 0, 3);
    REQUIRE((stats.batches_unseen == 1 && stats.batches_compared == 1 && stats.differ == 1));
    stats.NoteBatch(false, 0, 3);
    REQUIRE((stats.batches_compared == 2 && stats.differ == 2));
    for (u32 i = 0; i < 40; ++i) {
        stats.NoteBind(result, 0, 0, 0, 16);
    }
    REQUIRE(stats.differ == 42);
}
