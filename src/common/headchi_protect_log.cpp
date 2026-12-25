// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include <winternl.h>

#include "common/windows/crash_handler.h"
#endif

#include "common/headchi_protect_log.h"
#include "common/logging.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"

namespace Common::HeadchiProtectLog {

void Cell::Store(const CallInfo& info) noexcept {
    const std::array<u64, Words> values{
        static_cast<u64>(info.call) | (static_cast<u64>(info.stage) << 8) |
            (static_cast<u64>(info.detail) << 32),
        info.address,
        info.bytes,
        info.begin,
        info.stage_begin,
        info.lock_ns,
        info.end,
    };
    const u32 before = sequence.load(std::memory_order_relaxed);
    sequence.store(before + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    for (size_t i = 0; i < Words; ++i) {
        words[i].store(values[i], std::memory_order_relaxed);
    }
    sequence.store(before + 2, std::memory_order_release);
}

std::optional<CallInfo> Cell::Load() const noexcept {
    for (int attempt = 0; attempt < 8; ++attempt) {
        const u32 before = sequence.load(std::memory_order_acquire);
        if ((before & 1) != 0) {
            continue;
        }
        std::array<u64, Words> values;
        for (size_t i = 0; i < Words; ++i) {
            values[i] = words[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (sequence.load(std::memory_order_relaxed) != before) {
            continue;
        }
        const Call call = static_cast<Call>(values[0] & 0xff);
        if (call == Call::None) {
            return std::nullopt;
        }
        return CallInfo{
            .call = call,
            .stage = static_cast<Stage>((values[0] >> 8) & 0xff),
            .detail = static_cast<u32>(values[0] >> 32),
            .address = values[1],
            .bytes = values[2],
            .begin = values[3],
            .stage_begin = values[4],
            .lock_ns = values[5],
            .end = values[6],
        };
    }
    return std::nullopt;
}

bool Slot::Begin(Call call, u64 address, u64 bytes, Stage first, u64 now) noexcept {
    if (mine.call != Call::None) {
        return false;
    }
    mine = CallInfo{.call = call,
                    .stage = first,
                    .address = address,
                    .bytes = bytes,
                    .begin = now,
                    .stage_begin = now};
    open.Store(mine);
    return true;
}

void Slot::SetStage(Stage stage, u64 now) noexcept {
    if (mine.stage == Stage::WaitsForOurLock) {
        mine.lock_ns += now - mine.stage_begin;
    }
    mine.stage = stage;
    mine.stage_begin = now;
    open.Store(mine);
}

void Slot::SetDetail(u32 detail) noexcept {
    mine.detail = detail;
    open.Store(mine);
}

CallInfo Slot::Ending(u64 now) const noexcept {
    CallInfo info = mine;
    if (info.stage == Stage::WaitsForOurLock) {
        info.lock_ns += now - info.stage_begin;
    }
    info.end = now;
    return info;
}

void Slot::End(u64 now) noexcept {
    // Kept before it stops being open: a reader sees it at least once.
    if (const CallInfo info = Ending(now); now - info.begin >= KeepNs) {
        kept[next++ % Kept].Store(info);
    }
    mine = {};
    open.Store(mine);
}

void Slot::Finished(std::vector<CallInfo>& out) const {
    for (const Cell& cell : kept) {
        if (const auto info = cell.Load()) {
            out.push_back(*info);
        }
    }
}

namespace {

constexpr size_t CallerFrames = 14;

/// A protection that took the threshold or longer.
struct LongCall {
    CallInfo info;
    u32 thread_id{};
    std::array<char, 16> name{};
    std::array<void*, CallerFrames> frames{};
    u32 depth{};
};

Table g_table;

// Only a protection past the threshold and the watching thread take this lock.
std::mutex g_long_mutex;
constexpr size_t MaxLongCalls = 48;
std::array<LongCall, MaxLongCalls> g_long_calls;
size_t g_long_count{};
u64 g_long_dropped{};

u32 ThisThreadId() noexcept {
#ifdef _WIN32
    return GetCurrentThreadId();
#else
    static std::atomic<u32> last{};
    thread_local const u32 id = last.fetch_add(1, std::memory_order_relaxed) + 1;
    return id;
#endif
}

Place* TakePlace() noexcept {
    const u32 index = g_table.taken.fetch_add(1, std::memory_order_relaxed);
    if (index >= g_table.places.size()) {
        g_table.without.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    Place& place = g_table.places[index];
    place.name = Nx2Hitch::t_thread_name;
    place.thread_id.store(ThisThreadId(), std::memory_order_release);
    return &place;
}

#ifdef _MSC_VER
__declspec(noinline)
#else
__attribute__((noinline))
#endif
void NoteLong(const CallInfo& info) noexcept {
    LongCall call{.info = info, .thread_id = ThisThreadId(), .name = Nx2Hitch::t_thread_name};
#ifdef _WIN32
    call.depth =
        RtlCaptureStackBackTrace(1, static_cast<ULONG>(CallerFrames), call.frames.data(), nullptr);
#endif
    std::scoped_lock lock{g_long_mutex};
    if (g_long_count == g_long_calls.size()) {
        ++g_long_dropped;
        return;
    }
    g_long_calls[g_long_count++] = call;
}

} // Anonymous namespace

Slot* Enter(Call call, u64 address, u64 bytes, Stage first) noexcept {
    thread_local Place* const place = TakePlace();
    if (place == nullptr ||
        !place->slot.Begin(call, address, bytes, first, Nx2Hitch::NowNs())) {
        return nullptr;
    }
    return &place->slot;
}

void Leave(Slot& slot) noexcept {
    const u64 now = Nx2Hitch::NowNs();
    const u64 threshold = g_threshold_ns.load(std::memory_order_relaxed);
    const CallInfo info = slot.Ending(now);
    if (info.call == Call::Protect && threshold != 0 && now - info.begin >= threshold)
        [[unlikely]] {
        // Before the place is cleared: the watching thread writes when no protection is held up
        // any more, and finds this one then.
        NoteLong(info);
    }
    slot.End(now);
}

const Table& Places() noexcept {
    return g_table;
}

u64 ParseThresholdNs(const char* value) noexcept {
    const long ms = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return ms <= 0 ? 0 : static_cast<u64>((std::min)(ms, 100L)) * 1'000'000;
}

std::vector<Other> CallsIn(const Table& table, u64 begin, u64 end) {
    std::vector<Other> others;
    std::vector<CallInfo> calls;
    const size_t taken =
        (std::min)(size_t{table.taken.load(std::memory_order_relaxed)}, table.places.size());
    for (size_t i = 0; i < taken; ++i) {
        const Place& place = table.places[i];
        const u32 thread_id = place.thread_id.load(std::memory_order_acquire);
        if (thread_id == 0) {
            continue;
        }
        // The open one first: one that ends in between is then found among the finished ones too,
        // and only counted once.
        calls.clear();
        const auto open = place.slot.Open();
        place.slot.Finished(calls);
        if (open && std::ranges::find(calls, open->begin, &CallInfo::begin) == calls.end()) {
            calls.push_back(*open);
        }
        for (const CallInfo& info : calls) {
            if (info.begin <= end && (info.end == 0 || info.end >= begin)) {
                others.push_back({std::string{place.name.data()}, thread_id, info});
            }
        }
    }
    std::ranges::stable_sort(others, {}, [](const Other& other) { return other.info.begin; });
    return others;
}

namespace {

constexpr std::array<const char*, static_cast<size_t>(Call::Count)> CallNames{
    "none",
    "map",
    "unmap",
    "protect",
    "commit",
    "allocate pages",
    "free pages",
    "unlock (cold hint)",
    "unlock (zero-page pass)",
    "warm view batch",
    "working set question",
    "graphics driver allocate",
    "graphics driver free",
};

double Ms(u64 ns) {
    return static_cast<double>(ns) / 1e6;
}

const char* ProtectionText(u32 detail) {
    switch (detail & 0xff) { // PAGE_NOACCESS, PAGE_READONLY, PAGE_READWRITE
    case 0x01:
        return "no access";
    case 0x02:
        return "read-only";
    case 0x04:
        return "read-write";
    default:
        return "unknown";
    }
}

const char* PathText(u32 detail) {
    switch (detail & ~u32{0xff}) {
    case PathUnlocked:
        return "without our lock";
    case PathFallback:
        return "refused, then under our lock";
    default:
        return "redone under our lock";
    }
}

} // Anonymous namespace

std::string CallText(const CallInfo& info, u64 from, u64 now) {
    std::string text{CallNames[(std::min)(static_cast<size_t>(info.call), CallNames.size() - 1)]};
    text += fmt::format(" {} KiB", info.bytes >> 10);
    if (info.address != 0) {
        text += fmt::format(" at {:#x}", info.address);
    }
    if (info.call == Call::Protect) {
        text += fmt::format(" to {}, {}", ProtectionText(info.detail), PathText(info.detail));
    }
    text += info.begin <= from ? fmt::format(", began {:.2f} ms before", Ms(from - info.begin))
                               : fmt::format(", began {:.2f} ms in", Ms(info.begin - from));
    u64 lock_ns = info.lock_ns;
    if (info.end != 0) {
        text += fmt::format(", took {:.2f} ms", Ms(info.end - info.begin));
    } else {
        text += fmt::format(", still in it after {:.2f} ms", Ms(now - info.begin));
        if (info.stage == Stage::WaitsForOurLock) {
            lock_ns += now - info.stage_begin;
        }
    }
    text += fmt::format(" ({:.2f} ms before our lock)", Ms(lock_ns));
    return text;
}

Memory MemoryRing::Before(u64 time) const noexcept {
    const size_t stored = (std::min)(count, entries.size());
    Memory found{};
    for (size_t back = 1; back <= stored; ++back) {
        found = entries[(count - back) % entries.size()];
        if (found.at <= time) {
            break;
        }
    }
    return found;
}

Rank RankOf(u32 state, u32 reason) noexcept {
    switch (state) {
    case 1: // Ready
    case 2: // Running
    case 3: // Standby
    case 7: // DeferredReady
        return Rank::Runs;
    case 5: // Waiting
        break;
    case 4: // Terminated
        return Rank::Usual;
    default: // Transition, GateWait: the kernel's own
        return Rank::WaitsOddly;
    }
    // KWAIT_REASON (wdm.h)
    switch (reason) {
    case 4:  // DelayExecution
    case 5:  // Suspended
    case 6:  // UserRequest
    case 11: // WrDelayExecution
    case 12: // WrSuspended
    case 13: // WrUserRequest
    case 15: // WrQueue
    case 16: // WrLpcReceive
    case 17: // WrLpcReply
    case 21: // WrKeyedEvent
    case 37: // WrAlertByThreadId
        return Rank::Usual;
    case 27: // WrResource
    case 28: // WrPushLock
    case 29: // WrMutex
    case 34: // WrFastMutex
    case 35: // WrGuardedMutex
    case 36: // WrRundown
        return Rank::WaitsLock;
    default:
        return Rank::WaitsOddly;
    }
}

std::string StateText(u32 state, u32 reason) {
    switch (state) {
    case 1:
    case 3:
    case 7:
        return "ready to run";
    case 2:
        return "running";
    case 5:
        break;
    default:
        return fmt::format("state {}", state);
    }
    const char* const name = [reason] {
        switch (reason) {
        case 0:
        case 7:
            return "executive";
        case 1:
        case 8:
            return "a free page";
        case 2:
        case 9:
            return "page in";
        case 3:
        case 10:
            return "pool memory";
        case 18:
            return "virtual memory";
        case 19:
            return "page out";
        case 27:
            return "resource lock";
        case 28:
            return "push lock";
        case 29:
            return "mutex";
        case 34:
            return "fast mutex";
        case 35:
            return "guarded mutex";
        case 36:
            return "rundown";
        default:
            return "reason";
        }
    }();
    return fmt::format("waits: {} ({})", name, reason);
}

namespace {

constexpr u32 MaxEvents = 60;
constexpr size_t MaxStacks = 24;
constexpr u32 MaxSamples = 3;
constexpr u64 NextSampleNs = 4'000'000;

struct ThreadState {
    u32 id{};
    u32 state{};
    u32 reason{};
    Rank rank{};
};

/// One look at every thread while a protection was held up. Nothing here allocates while it is
/// taken: an allocation could wait behind the same block.
struct Sample {
    struct Stack {
        ThreadState thread;
        u64 at{};
        u64 read_ns{}; ///< to get its registers; long = it could not be stopped for that time
        int depth{};
#ifdef _WIN32
        std::array<unsigned long long, Windows::ThreadStackFrames> frames{};
#endif
    };
    u64 at{};
    u64 states_ns{}; ///< to get the states of all threads
    bool have_states{};
    std::array<u32, 4> ranks{};
    std::array<Stack, MaxStacks> stacks;
    size_t stack_count{};
    size_t left_out{}; ///< not read: over MaxStacks, or the protection was through
};

class WatchThread {
public:
    WatchThread() : thread{[this](std::stop_token stop) { Run(stop); }} {}

private:
    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("HeadchiProtect");
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        // Written once, so that no page of it is missing while the address space is held.
        process_list.assign(ProcessListBytes, std::byte{1});
#endif
        states.assign(1024, ThreadState{});
        states.clear();
        held.reserve(g_table.places.size());
        for (Sample& sample : samples) {
            for (Sample::Stack& stack : sample.stacks) {
                stack.read_ns = 1;
            }
        }
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::microseconds{500});
            Poll();
        }
    }

    void Poll() {
        const u64 now = Nx2Hitch::NowNs();
        if (events >= MaxEvents) {
            return;
        }
        const u64 pause = last_poll != 0 ? now - last_poll : 0;
        FindHeld(now);
        if (!held.empty()) {
            ++looks;
            longest_pause = (std::max)(longest_pause, pause);
            if (sample_count == 0 ||
                (sample_count < MaxSamples && now - samples[sample_count - 1].at >= NextSampleNs)) {
                TakeSample(samples[sample_count++], now);
            }
        } else {
            size_t count = 0;
            u64 dropped = 0;
            if (looks != 0 || now - last_emptied > 20'000'000) {
                last_emptied = now;
                std::scoped_lock lock{g_long_mutex};
                count = g_long_count;
                std::copy_n(g_long_calls.begin(), count, through.begin());
                g_long_count = 0;
                dropped = std::exchange(g_long_dropped, 0);
            }
            if (count != 0) {
                longest_pause = (std::max)(longest_pause, pause);
                ++events;
                Write(std::span<const LongCall>{through.data(), count}, dropped, now);
            }
            sample_count = 0;
            looks = 0;
            longest_pause = 0;
        }
        NoteMemory();
        last_poll = Nx2Hitch::NowNs();
    }

    /// The threads whose protection is past the threshold now.
    void FindHeld(u64 now) {
        held.clear();
        const u64 threshold = g_threshold_ns.load(std::memory_order_relaxed);
        const size_t taken = (std::min)(size_t{g_table.taken.load(std::memory_order_relaxed)},
                                        g_table.places.size());
        for (size_t i = 0; i < taken; ++i) {
            const Place& place = g_table.places[i];
            const u32 id = place.thread_id.load(std::memory_order_acquire);
            if (id == 0) {
                continue;
            }
            const auto open = place.slot.Open();
            if (open && open->call == Call::Protect && now > open->begin &&
                now - open->begin >= threshold) {
                held.push_back(id);
            }
        }
    }

    void NoteMemory() {
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS counters{};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
            memory.Note({Nx2Hitch::NowNs(), counters.PageFaultCount, counters.WorkingSetSize,
                         counters.PagefileUsage});
        }
#endif
    }

    void TakeSample(Sample& sample, u64 now) {
        sample.at = now;
        sample.states_ns = 0;
        sample.have_states = false;
        sample.ranks = {};
        sample.stack_count = 0;
        sample.left_out = 0;
#ifdef _WIN32
        // Not a Toolhelp snapshot: that maps a section, and would wait with everyone else.
        ULONG bytes = 0;
        sample.have_states =
            NtQuerySystemInformation(SystemProcessInformation, process_list.data(),
                                     static_cast<ULONG>(process_list.size()), &bytes) >= 0;
        sample.states_ns = Nx2Hitch::NowNs() - now;
        states.clear();
        if (sample.have_states) {
            ReadStates();
        }
        for (const ThreadState& state : states) {
            ++sample.ranks[static_cast<size_t>(state.rank)];
        }
        std::ranges::sort(states, {}, &ThreadState::rank);
        for (const ThreadState& state : states) {
            if (state.rank == Rank::Usual) {
                break;
            }
            // Only while a protection is held up: later stacks would show what came after it.
            const u64 at = Nx2Hitch::NowNs();
            if (!held.empty()) {
                FindHeld(at);
            }
            if (sample.stack_count == MaxStacks || held.empty()) {
                ++sample.left_out;
                continue;
            }
            Sample::Stack& stack = sample.stacks[sample.stack_count++];
            stack.thread = state;
            stack.at = at;
            stack.depth = Windows::ReadThreadStack(state.id, stack.frames, stack.read_ns);
        }
#endif
    }

#ifdef _WIN32
    static_assert(sizeof(void*) != 8 || (sizeof(SYSTEM_PROCESS_INFORMATION) == 0x100 &&
                                         sizeof(SYSTEM_THREAD_INFORMATION) == 0x50));

    void ReadStates() {
        const u32 self = GetCurrentThreadId();
        const std::byte* at = process_list.data();
        for (;;) {
            const auto* const process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(at);
            if (reinterpret_cast<uintptr_t>(process->UniqueProcessId) == GetCurrentProcessId()) {
                const auto* const threads =
                    reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(process + 1);
                for (ULONG i = 0; i < process->NumberOfThreads; ++i) {
                    const u32 id = static_cast<u32>(
                        reinterpret_cast<uintptr_t>(threads[i].ClientId.UniqueThread));
                    // The held ones' own callers are noted when they are through.
                    if (id == self || std::ranges::find(held, id) != held.end() ||
                        states.size() == states.capacity()) {
                        continue;
                    }
                    const u32 state = threads[i].ThreadState;
                    const u32 reason = threads[i].WaitReason;
                    states.push_back({id, state, reason, RankOf(state, reason)});
                }
                return;
            }
            if (process->NextEntryOffset == 0) {
                return;
            }
            at += process->NextEntryOffset;
        }
    }
#endif

    void Write(std::span<const LongCall> calls, u64 dropped, u64 now) {
        u64 begin = ~u64{0};
        u64 end = 0;
        for (const LongCall& call : calls) {
            begin = (std::min)(begin, call.info.begin);
            end = (std::max)(end, call.info.end);
        }
        NoteMemory();
        const Memory before = memory.Before(begin);
        const Memory after = memory.Before(now + 1'000'000'000);
        const auto change = [](u64 from, u64 to) {
            return static_cast<double>(static_cast<s64>(to - from)) / (1024.0 * 1024.0);
        };
        LOG_INFO(HW_Memory,
                 "Protect log: {} page protections held up for {:.2f} ms together{}; the process "
                 "from {:.2f} ms before to {:.2f} ms after it: page faults {}, working set "
                 "{:+.1f} MiB, private commit {:+.1f} MiB; this log looked {} times, longest "
                 "pause {:.2f} ms ({} of at most {})",
                 calls.size(), Ms(end - begin),
                 dropped != 0 ? fmt::format(" ({} more not noted)", dropped) : std::string{},
                 before.at < begin ? Ms(begin - before.at) : 0.0,
                 after.at > end ? Ms(after.at - end) : 0.0, after.page_faults - before.page_faults,
                 change(before.working_set, after.working_set), change(before.commit, after.commit),
                 looks, Ms(longest_pause), events, MaxEvents);
        for (const LongCall& call : calls) {
            LOG_INFO(HW_Memory, "Protect log: held: {} {}: {}; from {}", call.name.data(),
                     call.thread_id, CallText(call.info, begin, now), CallerText(call));
        }
        size_t written = 0;
        for (const Other& other : CallsIn(g_table, begin, end)) {
            const bool is_held = std::ranges::any_of(calls, [&other](const LongCall& call) {
                return call.thread_id == other.thread_id && call.info.begin == other.info.begin;
            });
            if (is_held) {
                continue;
            }
            ++written;
            LOG_INFO(HW_Memory, "Protect log: in it: {} {}: {}", other.thread, other.thread_id,
                     CallText(other.info, begin, now));
        }
        if (written == 0) {
            LOG_INFO(HW_Memory,
                     "Protect log: in it: no other noted memory call of {:.2f} ms or more ({} "
                     "threads without a place)",
                     Ms(KeepNs), g_table.without.load(std::memory_order_relaxed));
        }
        for (u32 i = 0; i < sample_count; ++i) {
            WriteSample(samples[i], begin);
        }
        if (sample_count == 0) {
            LOG_INFO(HW_Memory, "Protect log: over before this log could look at the threads");
        }
    }

    static std::string CallerText([[maybe_unused]] const LongCall& call) {
        std::string text;
#ifdef _WIN32
        for (u32 i = 0; i < call.depth; ++i) {
            text += i == 0 ? "" : " < ";
            text += Windows::CodeName(reinterpret_cast<uintptr_t>(call.frames[i]));
        }
#endif
        return text.empty() ? "(no stack)" : text;
    }

    static void WriteSample(const Sample& sample, u64 begin) {
        LOG_INFO(HW_Memory,
                 "Protect log: threads at {:.2f} ms ({}, {:.2f} ms to ask): {} run or are ready, "
                 "{} wait oddly, {} wait for a lock in Windows, {} wait as usual; stacks of {}, "
                 "{} left out",
                 Ms(sample.at - begin), sample.have_states ? "known" : "not known",
                 Ms(sample.states_ns), sample.ranks[0], sample.ranks[1], sample.ranks[2],
                 sample.ranks[3], sample.stack_count, sample.left_out);
#ifdef _WIN32
        for (size_t i = 0; i < sample.stack_count; ++i) {
            const Sample::Stack& stack = sample.stacks[i];
            std::string frames;
            for (int frame = 0; frame < stack.depth; ++frame) {
                frames += frame == 0 ? "" : " < ";
                frames += Windows::CodeName(stack.frames[static_cast<size_t>(frame)]);
            }
            LOG_INFO(HW_Memory,
                     "Protect log: thread {} {}, {}; asked at {:.2f} ms, stopped after {:.2f} ms: "
                     "{}",
                     Windows::ThreadNameOf(stack.thread.id), stack.thread.id,
                     StateText(stack.thread.state, stack.thread.reason), Ms(stack.at - begin),
                     Ms(stack.read_ns),
                     frames.empty() ? std::string{"(no stack)"} : frames);
        }
#endif
    }

#ifdef _WIN32
    static constexpr size_t ProcessListBytes = size_t{8} << 20;
    std::vector<std::byte> process_list;
#endif
    std::vector<ThreadState> states;
    std::vector<u32> held;
    std::array<LongCall, MaxLongCalls> through; ///< the ones being written
    std::array<Sample, MaxSamples> samples;
    u32 sample_count{};
    u32 events{};
    u32 looks{}; ///< with a protection held up, since the last lines
    u64 longest_pause{};
    u64 last_poll{};
    u64 last_emptied{};
    MemoryRing memory;
    std::jthread thread; ///< last: the members above exist before it runs
};

} // Anonymous namespace

bool Start() {
    const u64 threshold = ParseThresholdNs(std::getenv("HEADCHI_PROTECT_LOG"));
    if (threshold == 0) {
        return false;
    }
    LOG_INFO(HW_Memory,
             "HEADCHI_PROTECT_LOG={}: what held up every page protection of guest memory that "
             "takes {} ms or longer, at most {} times. A diagnostic: it stops threads for a "
             "moment, so no fps from this launch counts",
             threshold / 1'000'000, threshold / 1'000'000, MaxEvents);
    static WatchThread watch;
    g_threshold_ns.store(threshold, std::memory_order_relaxed);
    return true;
}

} // namespace Common::HeadchiProtectLog
