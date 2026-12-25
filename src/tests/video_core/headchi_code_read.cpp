// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/headchi_code_read.h"

namespace {

using namespace Headchii::CodeRead;

struct SwitchScope {
    SwitchScope(bool why, bool check) : why_before{Why()}, check_before{Checking()} {
        SetForTest(why, check);
        for (size_t i = 0; i < NumWaited; ++i) {
            compared[i] = g_stats.compared[i].load();
            differed[i] = g_stats.differed[i].load();
        }
    }
    ~SwitchScope() {
        SetForTest(why_before, check_before);
    }
    [[nodiscard]] u64 Compared(Waited waited) const {
        const auto i = static_cast<size_t>(waited);
        return g_stats.compared[i].load() - compared[i];
    }
    [[nodiscard]] u64 Differed(Waited waited) const {
        const auto i = static_cast<size_t>(waited);
        return g_stats.differed[i].load() - differed[i];
    }
    bool why_before;
    bool check_before;
    std::array<u64, NumWaited> compared{};
    std::array<u64, NumWaited> differed{};
};

using Bytes = std::array<u8, 64>;
constexpr size_t NoDifference = ~size_t{0};

/// A read whose flushes park for each of `parks`; the last one brings a new byte 5 if asked.
/// Returns where the difference was reported.
template <size_t N>
size_t ReadWith(Bytes& memory, Bytes& out, const std::array<u32, N>& parks, bool changes) {
    size_t reported = NoDifference;
    Run(
        out.data(), out.size(),
        [&](void* to) {
            for (const u32 reasons : parks) {
                if (t_reading.active) {
                    t_reading.NoteParked(reasons);
                }
            }
            if (changes) {
                memory[5] ^= 0xFF;
            }
            std::memcpy(to, memory.data(), memory.size());
        },
        [&](void* to) { std::memcpy(to, memory.data(), memory.size()); },
        [&](Waited, size_t offset) { reported = offset; });
    return reported;
}

} // Anonymous namespace

TEST_CASE("HEADCHI_CODE_READ_CHECK: what a read waited for", "[video_core]") {
    for (u32 reasons = 0; reasons < NumReasonSets; ++reasons) {
        Reading reading;
        REQUIRE(reading.Result() == Waited::No);
        reading.NoteParked(reasons);
        const bool queue = reasons == 0 || reasons == RenderBehind;
        REQUIRE(reading.Result() == (queue ? Waited::OnlyQueue : Waited::Other));
        reading.NoteParked(RenderBehind);
        REQUIRE(reading.Result() == (queue ? Waited::OnlyQueue : Waited::Other));
    }
}

TEST_CASE("HEADCHI_CODE_READ_CHECK: off is the plain read", "[video_core]") {
    const SwitchScope scope{false, false};
    Bytes memory{1, 2, 3};
    Bytes out{};
    bool active = true;
    bool peeked = false;
    Run(
        out.data(), out.size(),
        [&](void* to) {
            active = t_reading.active;
            std::memcpy(to, memory.data(), memory.size());
        },
        [&](void*) { peeked = true; }, [](Waited, size_t) {});
    REQUIRE(out == memory);
    REQUIRE_FALSE(active);
    REQUIRE_FALSE(peeked);
    REQUIRE(scope.Compared(Waited::No) == 0);
}

TEST_CASE("HEADCHI_FLUSH_WHY alone marks the read and compares nothing", "[video_core]") {
    const SwitchScope scope{true, false};
    Bytes memory{1, 2, 3};
    Bytes out{};
    REQUIRE(ReadWith(memory, out, std::array{u32{RenderBehind}}, true) == NoDifference);
    REQUIRE(out == memory);
    REQUIRE(scope.Compared(Waited::OnlyQueue) == 0);
}

TEST_CASE("HEADCHI_CODE_READ_CHECK: every read is compared, mixed reasons too", "[video_core]") {
    const SwitchScope scope{false, true};
    Bytes memory{1, 2, 3};
    Bytes out{};
    const std::array<u32, 0> none{};
    const std::array queue{u32{RenderBehind}, u32{RenderBehind}};
    const std::array mixed{u32{RenderBehind}, u32{ImagePage | RenderBehind}};

    REQUIRE(ReadWith(memory, out, none, false) == NoDifference);
    REQUIRE(ReadWith(memory, out, queue, false) == NoDifference);
    REQUIRE(ReadWith(memory, out, mixed, false) == NoDifference);
    for (const Waited waited : {Waited::No, Waited::OnlyQueue, Waited::Other}) {
        REQUIRE(scope.Compared(waited) == 1);
        REQUIRE(scope.Differed(waited) == 0);
    }

    REQUIRE(ReadWith(memory, out, none, true) == 5);
    REQUIRE(out == memory); // the read returns what it always did
    REQUIRE(ReadWith(memory, out, queue, true) == 5);
    REQUIRE(ReadWith(memory, out, mixed, true) == 5);
    REQUIRE(out == memory);
    for (const Waited waited : {Waited::No, Waited::OnlyQueue, Waited::Other}) {
        REQUIRE(scope.Compared(waited) == 2);
        REQUIRE(scope.Differed(waited) == 1);
    }
    REQUIRE_FALSE(t_reading.active);
}

TEST_CASE("HEADCHI_FLUSH_WHY: ten second totals by reason", "[video_core]") {
    Window window;
    REQUIRE_FALSE(window.Due(5));
    window.Note(true, RenderBehind, 100);
    window.Note(true, RenderBehind, 300);
    window.Note(false, ImagePage | RenderBehind, 50);
    const auto& code = window.rows[1][RenderBehind];
    REQUIRE(code.count == 2);
    REQUIRE(code.ns == 400);
    REQUIRE(code.longest_ns == 300);
    REQUIRE(window.rows[0][ImagePage | RenderBehind].count == 1);
    REQUIRE_FALSE(window.Due(10'000'000'004ULL));
    REQUIRE(window.Due(10'000'000'005ULL));
    window.Restart(10'000'000'005ULL);
    REQUIRE(window.rows[1][RenderBehind].count == 0);
    REQUIRE_FALSE(window.Due(10'000'000'006ULL));
}
