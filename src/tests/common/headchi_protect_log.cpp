// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#ifdef _WIN32
#include <windows.h>

#include "common/windows/crash_handler.h"
#endif

#include "common/headchi_protect_log.h"

using namespace Common::HeadchiProtectLog;

namespace {
constexpr u64 Ms = 1'000'000;

void Take(Place& place, const char* name, u32 id) {
    for (size_t i = 0; name[i] != '\0' && i + 1 < place.name.size(); ++i) {
        place.name[i] = name[i];
    }
    place.thread_id.store(id);
}
} // namespace

TEST_CASE("ProtectLog: the switch", "[common]") {
    REQUIRE(ParseThresholdNs(nullptr) == 0);
    REQUIRE(ParseThresholdNs("0") == 0);
    REQUIRE(ParseThresholdNs("-3") == 0);
    REQUIRE(ParseThresholdNs("2") == 2 * Ms);
    REQUIRE(ParseThresholdNs("5000") == 100 * Ms);
}

TEST_CASE("ProtectLog: off, a scope notes nothing", "[common]") {
    REQUIRE_FALSE(On());
    const u32 before = Places().taken.load();
    u32 off = 0;
    u32 on = 0;
    size_t calls_in = 0;
    size_t calls_after = 0;
    size_t calls_on = 0;
    // A thread of its own: one that has a place already would not take another.
    std::thread{[&] {
        {
            const Scope scope{Call::Map, u64{0x1000}, 4096};
            calls_in = CallsIn(Places(), 0, ~u64{0}).size();
        }
        calls_after = CallsIn(Places(), 0, ~u64{0}).size();
        off = Places().taken.load();
        // What the scope would have done with the log on, so that the checks above can fail.
        if (Slot* const slot = Enter(Call::Map, 0x1000, 4096, Stage::InCall)) {
            calls_on = CallsIn(Places(), 0, ~u64{0}).size();
            Leave(*slot);
        }
        on = Places().taken.load();
    }}.join();
    REQUIRE(off == before);
    REQUIRE(calls_in == 0);
    REQUIRE(calls_after == 0);
    REQUIRE(on == before + 1);
    REQUIRE(calls_on == 1);
}

TEST_CASE("ProtectLog: time before our lock and in the host's call are told apart", "[common]") {
    Slot slot;
    REQUIRE(slot.Begin(Call::Protect, 0x1000, 4096, Stage::InCall, 10 * Ms));
    slot.SetStage(Stage::WaitsForOurLock, 12 * Ms);
    REQUIRE(slot.Open()->stage == Stage::WaitsForOurLock);
    slot.SetStage(Stage::InCall, 17 * Ms);
    const CallInfo info = slot.Ending(20 * Ms);
    REQUIRE(info.lock_ns == 5 * Ms);
    REQUIRE(info.end - info.begin == 10 * Ms);
    // A call that ends while it still waits counts that wait too.
    slot.SetStage(Stage::WaitsForOurLock, 20 * Ms);
    REQUIRE(slot.Ending(23 * Ms).lock_ns == 8 * Ms);
}

TEST_CASE("ProtectLog: a call inside another one is the outer one's", "[common]") {
    Slot slot;
    REQUIRE(slot.Begin(Call::Map, 0x1000, 4096, Stage::InCall, Ms));
    REQUIRE_FALSE(slot.Begin(Call::Commit, 0x2000, 4096, Stage::InCall, 2 * Ms));
    REQUIRE(slot.Open()->call == Call::Map);
    slot.End(3 * Ms);
    REQUIRE_FALSE(slot.Open());
    REQUIRE(slot.Begin(Call::Commit, 0x2000, 4096, Stage::InCall, 4 * Ms));
}

TEST_CASE("ProtectLog: short calls are not kept, of the long ones the newest", "[common]") {
    Slot slot;
    std::vector<CallInfo> calls;
    REQUIRE(slot.Begin(Call::Unmap, 0, 1, Stage::InCall, 100));
    slot.End(100 + KeepNs - 1);
    slot.Finished(calls);
    REQUIRE(calls.empty());
    for (u64 i = 0; i < Kept + 2; ++i) {
        REQUIRE(slot.Begin(Call::Unmap, i, 1, Stage::InCall, i * Ms));
        slot.End(i * Ms + KeepNs);
    }
    slot.Finished(calls);
    REQUIRE(calls.size() == Kept);
    for (const CallInfo& info : calls) {
        REQUIRE(info.address >= 2);
    }
}

TEST_CASE("ProtectLog: the calls that ran during a wait", "[common]") {
    const auto table = std::make_unique<Table>();
    table->taken = 4;
    Take(table->places[0], "GPUBack", 11);
    Take(table->places[1], "ZeroTrim", 12);
    Take(table->places[2], "CPUCore_1", 13);
    // Before the wait (10 to 20 ms), across its start, still open, and after it.
    REQUIRE(table->places[0].slot.Begin(Call::DriverFree, 0, 1, Stage::InCall, 5 * Ms));
    table->places[0].slot.End(9 * Ms);
    REQUIRE(table->places[1].slot.Begin(Call::TrimUnlock, 0, 1, Stage::InCall, 8 * Ms));
    table->places[1].slot.End(19 * Ms);
    REQUIRE(table->places[2].slot.Begin(Call::Map, 0, 1, Stage::WaitsForOurLock, 15 * Ms));
    const std::vector<Other> others = CallsIn(*table, 10 * Ms, 20 * Ms);
    REQUIRE(others.size() == 2);
    REQUIRE(others[0].thread == "ZeroTrim");
    REQUIRE(others[0].thread_id == 12);
    REQUIRE(others[1].thread == "CPUCore_1");
    REQUIRE(others[1].info.end == 0);
    // The fourth place is taken but not filled in yet, the first one's call is found earlier.
    REQUIRE(CallsIn(*table, 6 * Ms, 7 * Ms).size() == 1);
    REQUIRE(CallsIn(*table, 0, 4 * Ms).empty());
}

TEST_CASE("ProtectLog: the text of a call", "[common]") {
    CallInfo info{.call = Call::Protect,
                  .detail = 0x02 | PathUnlocked,
                  .address = 0x7000,
                  .bytes = 8192,
                  .begin = 10 * Ms,
                  .end = 24 * Ms};
    REQUIRE(CallText(info, 10 * Ms, 30 * Ms) ==
            "protect 8 KiB at 0x7000 to read-only, without our lock, began 0.00 ms before, took "
            "14.00 ms (0.00 ms before our lock)");
    info = {.call = Call::Map,
            .stage = Stage::WaitsForOurLock,
            .bytes = 4096,
            .begin = 12 * Ms,
            .stage_begin = 13 * Ms};
    REQUIRE(CallText(info, 10 * Ms, 20 * Ms) ==
            "map 4 KiB, began 2.00 ms in, still in it after 8.00 ms (7.00 ms before our lock)");
}

TEST_CASE("ProtectLog: the memory before a wait", "[common]") {
    MemoryRing ring;
    REQUIRE(ring.Before(5).at == 0);
    for (u64 i = 1; i <= 300; ++i) {
        ring.Note({.at = i * 10, .page_faults = i});
    }
    REQUIRE(ring.Before(2995).page_faults == 299);
    REQUIRE(ring.Before(2990).page_faults == 299);
    REQUIRE(ring.Before(99999).page_faults == 300);
    REQUIRE(ring.Before(1).page_faults == 45); // the oldest still there
}

TEST_CASE("ProtectLog: whose stack is read first", "[common]") {
    REQUIRE(RankOf(2, 0) == Rank::Runs);
    REQUIRE(RankOf(1, 6) == Rank::Runs);
    REQUIRE(RankOf(5, 9) == Rank::WaitsOddly);  // page in
    REQUIRE(RankOf(5, 0) == Rank::WaitsOddly);  // a driver's own wait
    REQUIRE(RankOf(5, 28) == Rank::WaitsLock);  // push lock
    REQUIRE(RankOf(5, 6) == Rank::Usual);       // WaitForSingleObject
    REQUIRE(RankOf(5, 37) == Rank::Usual);      // SRW lock, condition variable
    REQUIRE(RankOf(4, 0) == Rank::Usual);
    REQUIRE(Rank::Runs < Rank::WaitsOddly);
    REQUIRE(Rank::WaitsOddly < Rank::WaitsLock);
    REQUIRE(StateText(5, 28) == "waits: push lock (28)");
    REQUIRE(StateText(2, 28) == "running");
}

TEST_CASE("ProtectLog: a call is read whole while its thread writes", "[common]") {
    Cell cell;
    std::atomic<bool> stop{false};
    std::thread writer{[&] {
        for (u64 i = 1; !stop.load(std::memory_order_relaxed); ++i) {
            cell.Store({.call = Call::Map, .address = i, .bytes = i, .begin = i, .end = i});
        }
    }};
    u64 torn = 0;
    u64 read = 0;
    for (int i = 0; i < 200'000; ++i) {
        if (const auto info = cell.Load()) {
            ++read;
            torn += info->address != info->bytes || info->bytes != info->begin ||
                    info->begin != info->end;
        }
    }
    stop = true;
    writer.join();
    REQUIRE(torn == 0);
    cell.Store({.call = Call::Map, .address = 7});
    REQUIRE(cell.Load()->address == 7);
    static_cast<void>(read);
}

#ifdef _WIN32
TEST_CASE("ProtectLog: a system call is named", "[common]") {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    REQUIRE(ntdll != nullptr);
    const auto address = reinterpret_cast<uintptr_t>(GetProcAddress(ntdll, "NtClose"));
    REQUIRE(Common::Windows::CodeName(address + 3) == "ntdll.dll!NtClose+0x3");
}

TEST_CASE("ProtectLog: the stack of a waiting thread", "[common]") {
    const HANDLE wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<u32> id{0};
    std::thread waiter{[&] {
        id = GetCurrentThreadId();
        WaitForSingleObject(wake, INFINITE);
    }};
    while (id == 0) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    std::array<unsigned long long, Common::Windows::ThreadStackFrames> frames{};
    unsigned long long read_ns = 0;
    const int depth = Common::Windows::ReadThreadStack(id, frames, read_ns);
    const std::string first = depth > 0 ? Common::Windows::CodeName(frames[0]) : std::string{};
    SetEvent(wake);
    waiter.join();
    CloseHandle(wake);
    REQUIRE(depth > 1);
    REQUIRE(first.starts_with("ntdll.dll!NtWaitForSingleObject+"));
    REQUIRE(read_ns != 0);
}
#endif
