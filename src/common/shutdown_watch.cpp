// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/nx2_hitch.h"
#include "common/shutdown_progress.h"
#include "common/shutdown_watch.h"
#include "common/string_util.h"
#include "common/thread.h"

#ifdef _WIN32
#include <windows.h>
#include <wct.h>
#endif

namespace Common::ShutdownWatch {

#ifdef HEADCHI_PGO_GEN
extern "C" int __llvm_profile_dump(void);
#endif

// Shared by OnShutdownBegin and by EndProcess / EndProcessAfter. One once_flag,
// so a GUI thread and a TerminateProcess thread cannot both write. LLVM 22.1.8
// also sets the dumped flag, and a second __llvm_profile_dump does not double
// the counts. HEADCHI_PGO_DUMP_AT_STOP=0 leaves the write to process exit.
void DumpPgoProfileAtStop() {
#ifdef HEADCHI_PGO_GEN
    static std::once_flag once;
    std::call_once(once, [] {
        const char* value = std::getenv("HEADCHI_PGO_DUMP_AT_STOP");
        if (value != nullptr && value[0] == '0' && value[1] == '\0') {
            return;
        }
        const int result = __llvm_profile_dump();
        LOG_INFO(Frontend, "HEADCHI_PGO_DUMP_AT_STOP: profile written at stop (result {})", result);
    });
#endif
}

namespace {

using namespace std::chrono_literals;

constexpr size_t MaxSteps = 48;
constexpr size_t MaxWaits = 16;
constexpr size_t NoWait = ~size_t{0};
constexpr u64 LongWaitNs = 500'000'000ULL;
constexpr u64 DumpAfterReportNs = 20'000'000'000ULL;

u64 Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

int SecondsSwitch(const char* name, int fallback) {
    const char* const value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    return (std::max)(std::atoi(value), 0);
}

/// HEADCHI_EXIT_TRACE: log the steps as they begin and report a stuck exit sooner.
bool ExitTrace() {
    static const bool on = SecondsSwitch("HEADCHI_EXIT_TRACE", 0) != 0;
    return on;
}

int WatchSeconds() {
    static const int seconds = SecondsSwitch("FRITCHII_SHUTDOWN_WATCH_S", ExitTrace() ? 3 : 5);
    return seconds;
}

int ExitSeconds() {
    static const int seconds = SecondsSwitch("FRITCHII_SHUTDOWN_EXIT_S", 0);
    return seconds;
}

struct StepEntry {
    const char* name{};
    u64 ns{};
};

/// One wait (WaitScope); free while `what` is null. A long one that is over keeps its slot until the
/// trace thread has read it.
struct WaitEntry {
    const char* what{};
    u64 ns{};
    u64 end_ns{};
    unsigned long thread{};
    bool reported{};
};

struct State {
    std::mutex mutex;
    std::condition_variable cv;
    bool armed{};
    bool exiting{};
    bool thread_started{};
    u64 begin_ns{};
    u64 epoch{}; ///< bumps at every step
    unsigned long main_thread{};
    std::array<StepEntry, MaxSteps> steps{};
    size_t step_count{}; ///< all steps since Begin; the ring keeps the last MaxSteps
    u64 end_ns{};        ///< when End disarmed the watch (HEADCHI_EXIT_TRACE only)
};

/// HEADCHI_EXIT_TRACE only. Its lock is held for copies, never while something is written, asked of
/// Windows or logged, so a WaitScope cannot hold up the exit.
struct Trace {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic_bool started{};
    std::atomic_bool on{}; ///< a stop is in progress
    std::atomic<unsigned long> main_thread{};
    std::array<WaitEntry, MaxWaits> waits{};
    size_t missed{};              ///< waits that found no free slot
    unsigned long chain_thread{}; ///< whose wait chain is being asked for, 0 = none
};

/// Never freed: the watch thread keeps running while the process's statics are destroyed, which
/// is one of the places it watches.
State& GetState() {
    static State* const state = new State;
    return *state;
}

/// Never freed, for the same reason.
Trace& GetTrace() {
    static Trace* const trace = new Trace;
    return *trace;
}

#ifdef _WIN32
/// The note of a stuck exit (Windows, without HEADCHI_EXIT_TRACE). One per process: once the
/// frontend's own close is done (Exiting), a step that lasts 2 seconds is written to
/// <log file>.exit-<process id>.txt with the waits a WaitScope names. In 69 traced clean closes
/// (24 December 2026) no step after that point lasted 1.3 s.
/// Its thread and path are made when the close begins, its file is opened at Exiting. After that it
/// takes no lock of the program, allocates nothing and uses neither the log nor any object the exit
/// destroys. Nothing ever waits for it. The text holds string literals and numbers only.
constexpr u64 StuckExitMs = 2000;

struct NoteWait {
    std::atomic<unsigned long> thread{}; ///< 0 = free
    std::atomic<const char*> what{};
    std::atomic<u64> since_ms{};
};

struct ExitNote {
    std::atomic<u32> version{}; ///< odd while a step is being stored
    std::atomic<const char*> step{};
    std::atomic<u64> step_ms{}; ///< when the step began
    std::atomic<unsigned long> step_thread{};
    std::atomic_bool exiting{};
    std::atomic<HANDLE> begin{}; ///< set together with `exiting`
    std::array<NoteWait, MaxWaits> waits{};
    std::atomic<u32> missed{};        ///< waits that found no free slot
    std::array<wchar_t, 1024> path{}; ///< written before the thread starts, never after
};
constinit ExitNote exit_note;
static_assert(std::is_trivially_destructible_v<ExitNote>);

/// With the state's lock held, so there is one writer at a time.
void NoteStep(const char* step) {
    ++exit_note.version;
    exit_note.step = step;
    exit_note.step_ms = GetTickCount64();
    exit_note.step_thread = GetCurrentThreadId();
    ++exit_note.version;
}

void NoteExiting() {
    exit_note.exiting = true;
    if (const HANDLE begin = exit_note.begin) {
        SetEvent(begin);
    }
}

size_t BeginNoteWait(const char* what) {
    if (!exit_note.exiting) {
        return NoWait;
    }
    for (size_t i = 0; i < exit_note.waits.size(); ++i) {
        NoteWait& wait = exit_note.waits[i];
        unsigned long free = 0;
        if (wait.thread.compare_exchange_strong(free, GetCurrentThreadId())) {
            wait.since_ms = GetTickCount64();
            wait.what = what;
            return i;
        }
    }
    ++exit_note.missed;
    return NoWait;
}

void EndNoteWait(size_t slot) {
    exit_note.waits[slot].what = nullptr;
    exit_note.waits[slot].thread = 0;
}

/// On the note's own stack; what does not fit is left out.
struct NoteText {
    std::array<char, 3072> data;
    DWORD size{};

    NoteText& Text(const char* text) {
        for (; *text != '\0' && size < data.size(); ++text) {
            data[size++] = *text;
        }
        return *this;
    }
    NoteText& Number(u64 value) {
        char digits[21]{};
        size_t first = sizeof(digits) - 1;
        do {
            digits[--first] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value != 0);
        return Text(digits + first);
    }
};

bool SetDeleted(HANDLE file, bool deleted) {
    FILE_DISPOSITION_INFO info{.DeleteFile = deleted};
    return SetFileInformationByHandle(file, FileDispositionInfo, &info, sizeof(info)) != FALSE;
}

/// Never returns: the end of a thread runs code of every DLL. The process exit ends it.
DWORD WINAPI RunExitNote(void*) {
    while (!exit_note.exiting) {
        WaitForSingleObject(exit_note.begin, INFINITE);
    }
    // Opened now, because opening allocates, and marked as deleted: a normal exit leaves no file.
    // CREATE_NEW: a file from an earlier process with this ID is not touched.
    const HANDLE file = CreateFileW(exit_note.path.data(), GENERIC_WRITE | DELETE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE && !SetDeleted(file, true)) {
        CloseHandle(file);
        DeleteFileW(exit_note.path.data());
        Sleep(INFINITE);
    }
    while (file != INVALID_HANDLE_VALUE) {
        Sleep(250);
        const u32 version = exit_note.version;
        const char* const step = exit_note.step;
        const u64 step_ms = exit_note.step_ms;
        const unsigned long step_thread = exit_note.step_thread;
        const u64 now = GetTickCount64();
        if (version % 2 != 0 || now - step_ms < StuckExitMs) {
            continue;
        }
        NoteText note;
        note.Text("Exit wait: thread ").Number(step_thread).Text(" has been in step '").Text(step);
        note.Text("' for ").Number(now - step_ms).Text(" ms\r\n");
        for (const NoteWait& wait : exit_note.waits) {
            const unsigned long thread = wait.thread;
            const u64 since_ms = wait.since_ms;
            const char* const what = wait.what;
            if (what != nullptr) {
                note.Text("Exit wait: thread ").Number(thread).Text(" waits for '").Text(what);
                note.Text("' since ").Number(now - (std::min)(since_ms, now)).Text(" ms\r\n");
            }
        }
        if (const u32 missed = exit_note.missed; missed != 0) {
            note.Text("Exit wait: ").Number(missed).Text(" waits had no free slot\r\n");
        }
        if (exit_note.version != version) {
            continue; // the exit moved on: step and waits may not belong together
        }
        if (SetDeleted(file, false)) {
            DWORD written = 0;
            WriteFile(file, note.data.data(), note.size, &written, nullptr);
        }
        CloseHandle(file);
        break;
    }
    Sleep(INFINITE);
    return 0;
}

/// On the watch's thread when it starts, without a lock: the closing thread does none of this.
void StartExitNote() {
    if (ExitTrace()) {
        return; // its trace writes this file
    }
    try {
        std::filesystem::path path = Common::Log::FilePath();
        if (path.empty()) {
            return;
        }
        path += fmt::format(".exit-{}.txt", GetCurrentProcessId());
        const std::wstring& name = path.native();
        if (name.size() >= exit_note.path.size()) {
            return;
        }
        std::copy(name.begin(), name.end(), exit_note.path.begin());
    } catch (...) {
        return; // no memory: no note, the watch goes on
    }
    const HANDLE begin = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (begin == nullptr) {
        return;
    }
    exit_note.begin = begin;
    // Not std::thread: nothing of the C++ runtime is needed on it, and nothing here can throw.
    if (const HANDLE thread = CreateThread(nullptr, 0, RunExitNote, nullptr, 0, nullptr)) {
        CloseHandle(thread);
    }
}
#endif

const char* CurrentStep(const State& state) {
    return state.step_count == 0 ? "?" : state.steps[(state.step_count - 1) % MaxSteps].name;
}

void AddStep(State& state, const char* step) {
    state.steps[state.step_count % MaxSteps] = {step, Now()};
    ++state.step_count;
    ++state.epoch;
#ifdef _WIN32
    NoteStep(step);
#endif
}

/// Called without the state's lock: the log may be what is stuck.
void LogStep(const char* step, u64 since_begin_ns) {
    if (ExitTrace()) {
        LOG_INFO(Frontend, "Exit trace: +{:.3f} s {}",
                 static_cast<double>(since_begin_ns) / 1e9, step);
    }
}

#ifdef _WIN32
BOOL CALLBACK CollectOwnWindow(HWND window, LPARAM param) {
    DWORD pid = 0;
    const DWORD thread = GetWindowThreadProcessId(window, &pid);
    if (pid != GetCurrentProcessId()) {
        return TRUE;
    }
    wchar_t class_name[128]{};
    wchar_t title[128]{};
    GetClassNameW(window, class_name, static_cast<int>(std::size(class_name)));
    // Not GetWindowText: within one process that sends a message to the window's thread and would
    // wait for the very thread that is stuck.
    InternalGetWindowText(window, title, static_cast<int>(std::size(title)));
    reinterpret_cast<std::vector<std::string>*>(param)->push_back(fmt::format(
        "class '{}', title '{}', thread {}, {}, {}", Common::UTF16ToUTF8(std::wstring_view{class_name}),
        Common::UTF16ToUTF8(std::wstring_view{title}), thread,
        IsWindowVisible(window) ? "visible" : "hidden",
        GetWindow(window, GW_OWNER) != nullptr ? "owned" : "not owned"));
    return TRUE;
}
#endif

unsigned long CurrentThread() {
#ifdef _WIN32
    return GetCurrentThreadId();
#else
    return 0;
#endif
}

#ifdef _WIN32
/// "'JoyconScanThread' (1234)", or "'main' (1234)" for the thread that began the stop.
std::string ThreadLabel(unsigned long thread) {
    const bool is_main = thread == GetTrace().main_thread;
    std::string name = is_main ? "main" : "unnamed";
    using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static const auto get_description = reinterpret_cast<GetDescription>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"KernelBase.dll"), "GetThreadDescription")));
    if (!is_main && get_description != nullptr) {
        if (const HANDLE handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, thread)) {
            PWSTR text = nullptr;
            if (SUCCEEDED(get_description(handle, &text)) && text != nullptr) {
                if (text[0] != L'\0') {
                    name = Common::UTF16ToUTF8(std::wstring_view{text});
                }
                LocalFree(text);
            }
            CloseHandle(handle);
        }
    }
    return fmt::format("'{}' ({})", name, thread);
}

/// What Windows says the thread waits for (Wait Chain Traversal: threads being joined, mutexes,
/// critical sections, window messages, COM). Condition variables and events are not covered.
std::string WaitChain(unsigned long thread) {
    const HWCT session = OpenThreadWaitChainSession(0, nullptr);
    if (session == nullptr) {
        return fmt::format("not available (error {})", GetLastError());
    }
    std::array<WAITCHAIN_NODE_INFO, WCT_MAX_NODE_COUNT> nodes{};
    DWORD count = static_cast<DWORD>(nodes.size());
    BOOL cycle = FALSE;
    const BOOL ok = GetThreadWaitChain(session, 0, 0, thread, &count, nodes.data(), &cycle);
    const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    CloseThreadWaitChainSession(session);
    if (!ok && error != ERROR_MORE_DATA) {
        return fmt::format("not available (error {})", error);
    }
    static constexpr std::array<const char*, 13> types{
        "?",          "critical section", "window message", "mutex",          "ALPC",
        "COM call",   "thread wait",      "process wait",   "thread",         "COM activation",
        "unknown",    "socket",           "file share"};
    static constexpr std::array<const char*, 11> states{
        "?",     "no access", "running",   "blocked", "other process", "other process",
        "owned", "not owned", "abandoned", "unknown", "error"};
    std::string text;
    const size_t shown = (std::min)(static_cast<size_t>(count), nodes.size());
    for (size_t i = 0; i < shown; ++i) {
        const WAITCHAIN_NODE_INFO& node = nodes[i];
        const auto type = static_cast<size_t>(node.ObjectType);
        const auto status = static_cast<size_t>(node.ObjectStatus);
        text += i == 0 ? "" : " -> ";
        if (node.ObjectType == WctThreadType) {
            const DWORD pid = node.ThreadObject.ProcessId;
            text += pid == GetCurrentProcessId()
                        ? "thread " + ThreadLabel(node.ThreadObject.ThreadId)
                        : fmt::format("thread {} of process {}", node.ThreadObject.ThreadId, pid);
        } else {
            text += type < types.size() ? types[type] : "?";
        }
        text += fmt::format(" [{}]", status < states.size() ? states[status] : "?");
    }
    return text + (cycle ? " (DEADLOCK: the chain is a circle)" : "");
}

/// A handle of the trace's own: the application's log, the settings it reads and the C streams may
/// be gone while the trace still runs.
HANDLE OpenTraceFile(const std::filesystem::path& path) {
    return CreateFileW(path.c_str(), FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

void WriteTrace(HANDLE file, const std::string& line) {
    DWORD written = 0;
    WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

/// Asks Windows for wait chains, on a thread of its own because the question itself may block.
void RunTraceChains(const std::filesystem::path& path) {
    Common::SetCurrentThreadName("HeadchiExitChain");
    const HANDLE file = OpenTraceFile(path);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    Trace& trace = GetTrace();
    std::unique_lock lock{trace.mutex};
    for (;;) {
        trace.cv.wait(lock, [&trace] { return trace.chain_thread != 0; });
        const unsigned long thread = trace.chain_thread;
        lock.unlock();
        WriteTrace(file, fmt::format("Exit wait: wait chain of thread {}: {}\n", ThreadLabel(thread),
                                     WaitChain(thread)));
        lock.lock();
        trace.chain_thread = 0;
    }
}

/// Writes every wait and every step of 500 ms or more: once while it lasts, once when it is over.
/// The length of a step that is over comes from the recorded steps, so none falls between two looks.
void RunTrace(const std::filesystem::path& path) {
    struct Item {
        const char* what;
        u64 ns;
        unsigned long thread;
        bool step;
        bool over;
    };
    Common::SetCurrentThreadName("HeadchiExitTrace");
    const HANDLE file = OpenTraceFile(path);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    State& state = GetState();
    Trace& trace = GetTrace();
    u64 seen_begin = 0;
    size_t next_step = 0;
    bool step_reported = false;
    for (;;) {
        std::this_thread::sleep_for(100ms);
        std::array<Item, MaxWaits + MaxSteps> items{};
        size_t count = 0;
        size_t missed = 0;
        {
            std::scoped_lock lock{trace.mutex};
            const u64 now = Now();
            missed = std::exchange(trace.missed, 0);
            for (WaitEntry& entry : trace.waits) {
                if (entry.what == nullptr) {
                    continue;
                }
                const bool over = entry.end_ns != 0;
                const u64 ns = (over ? entry.end_ns : now) - entry.ns;
                if (ns >= LongWaitNs && (over || !entry.reported)) {
                    items[count++] = {entry.what, ns, entry.thread, false, over};
                    entry.reported = true;
                }
                if (over) {
                    entry = {};
                }
            }
        }
        // Not waited for: the watch may hold this lock while it logs. The next look catches up.
        if (const std::unique_lock lock{state.mutex, std::try_to_lock}; lock.owns_lock()) {
            const u64 now = Now();
            const size_t oldest = state.step_count > MaxSteps ? state.step_count - MaxSteps : 0;
            if (state.begin_ns != seen_begin || next_step < oldest) {
                next_step = oldest;
                seen_begin = state.begin_ns;
                step_reported = false;
            }
            while (next_step < state.step_count) {
                const StepEntry& step = state.steps[next_step % MaxSteps];
                const bool last = next_step + 1 == state.step_count;
                const bool over = !last || !state.armed;
                const u64 end = !last ? state.steps[(next_step + 1) % MaxSteps].ns
                                      : (over ? state.end_ns : now);
                const u64 ns = end - step.ns;
                if (ns >= LongWaitNs && (over || !step_reported)) {
                    items[count++] = {step.name, ns, trace.main_thread, true, over};
                    step_reported = true;
                }
                if (!over) {
                    break;
                }
                ++next_step;
                step_reported = false;
            }
        }
        if (missed != 0) {
            WriteTrace(file, fmt::format("Exit wait: {} waits not recorded (no free slot)\n", missed));
        }
        unsigned long chain_thread = 0;
        for (size_t i = 0; i < count; ++i) {
            const Item& item = items[i];
            const u64 ms = item.ns / 1'000'000;
            if (item.step) {
                WriteTrace(file, fmt::format("Exit wait: step '{}' {} {} ms\n", item.what,
                                             item.over ? "took" : "is still going after", ms));
            } else {
                WriteTrace(file, fmt::format("Exit wait: thread {} {} {} ms for '{}'\n",
                                             ThreadLabel(item.thread),
                                             item.over ? "waited" : "has been waiting", ms, item.what));
            }
            if (!item.over && chain_thread == 0) {
                chain_thread = item.thread;
            }
        }
        if (chain_thread == 0) {
            continue;
        }
        bool busy = false;
        {
            std::scoped_lock lock{trace.mutex};
            busy = trace.chain_thread != 0;
            if (!busy) {
                trace.chain_thread = chain_thread;
            }
        }
        if (busy) {
            WriteTrace(file, "Exit wait: no new wait chain, the last question is not answered yet\n");
        } else {
            trace.cv.notify_one();
        }
    }
}
#endif

/// A stop begins: from here on waits are recorded. The threads run until the process ends.
void StartTrace() {
#ifdef _WIN32
    Trace& trace = GetTrace();
    if (!trace.started.exchange(true)) {
        trace.main_thread = GetCurrentThreadId();
        try {
            std::filesystem::path path = Common::Log::FilePath();
            if (path.empty()) {
                return;
            }
            path += fmt::format(".exit-{}.txt", GetCurrentProcessId());
            std::thread{RunTrace, path}.detach();
            std::thread{RunTraceChains, path}.detach();
        } catch (const std::system_error&) {
            // No thread to be had: the close goes on without the trace.
        }
    }
    trace.on = true;
#endif
}

/// The top-level windows this process still has (Windows; nothing elsewhere).
void LogOwnWindows() {
#ifdef _WIN32
    std::vector<std::string> windows;
    EnumWindows(CollectOwnWindow, reinterpret_cast<LPARAM>(&windows));
    LOG_CRITICAL(Frontend, "Shutdown watch: {} top-level windows of this process", windows.size());
    for (const std::string& window : windows) {
        LOG_CRITICAL(Frontend, "Shutdown watch: window {}", window);
    }
#endif
}

std::string StepList(const State& state) {
    std::string text;
    const size_t first = state.step_count > MaxSteps ? state.step_count - MaxSteps : 0;
    if (first != 0) {
        text = fmt::format("({} earlier) ", first);
    }
    for (size_t i = first; i < state.step_count; ++i) {
        const StepEntry& entry = state.steps[i % MaxSteps];
        text += fmt::format("{}{} +{:.2f} s", i == first ? "" : ", ", entry.name,
                            static_cast<double>(entry.ns - state.begin_ns) / 1e9);
    }
    return text;
}

[[noreturn]] void EndProcess() {
    DumpPgoProfileAtStop();
    Common::Log::Stop(); // flushes the log
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 2);
#endif
    std::_Exit(2);
}

void Run() {
    Common::SetCurrentThreadName("HeadchiShutdownWatch");
#ifdef _WIN32
    StartExitNote();
#endif
    State& state = GetState();
    u64 seen_epoch = ~u64{0};
    u64 seen_progress = 0;
    u64 quiet_since = 0;
    u64 reported_at = 0;
    bool reported = false;
    bool dumped = false;
    std::unique_lock lock{state.mutex};
    for (;;) {
        if (!state.armed) {
            state.cv.wait(lock, [&state] { return state.armed; });
            seen_epoch = ~u64{0};
        }
        state.cv.wait_for(lock, 250ms);
        if (!state.armed) {
            continue;
        }
        const u64 now = Now();
        const u64 progress = Common::ShutdownProgress();
        if (state.epoch != seen_epoch || progress != seen_progress) {
            if (reported && seen_epoch != ~u64{0}) {
                LOG_CRITICAL(Frontend,
                             "Shutdown watch: moving again after {:.1f} s (now in step '{}')",
                             static_cast<double>(now - quiet_since) / 1e9, CurrentStep(state));
            }
            seen_epoch = state.epoch;
            seen_progress = progress;
            quiet_since = now;
            reported = false;
            dumped = false;
            continue;
        }
        const u64 quiet = now - quiet_since;
        const int seconds = WatchSeconds();
        if (!reported && quiet >= static_cast<u64>(seconds) * 1'000'000'000ULL) {
            reported = true;
            reported_at = now;
            const std::string step = CurrentStep(state);
            const std::string steps = StepList(state);
            const double since_begin = static_cast<double>(now - state.begin_ns) / 1e9;
            const bool exiting = state.exiting;
            const unsigned long main_thread = state.main_thread;
            lock.unlock();
            LOG_CRITICAL(Frontend,
                         "Shutdown watch: no progress for {:.1f} s in step '{}' ({:.1f} s since "
                         "the stop began{}, teardown counter {}; FRITCHII_SHUTDOWN_WATCH_S={}, 0 "
                         "turns it off). One report per stuck step, read only",
                         static_cast<double>(quiet) / 1e9, step, since_begin,
                         exiting ? ", the frontend's close is done" : "", progress, seconds);
            LOG_CRITICAL(Frontend, "Shutdown watch: steps: {}", steps);
            Common::Nx2Hitch::LogThreadReport("Shutdown watch", true, main_thread);
            if (ExitTrace()) {
                LogOwnWindows();
            }
            lock.lock();
            continue;
        }
        if (reported && !dumped && now - reported_at >= DumpAfterReportNs) {
            dumped = true;
            if (Common::Nx2Hitch::HangDumpSwitch()) {
                lock.unlock();
                LOG_CRITICAL(Frontend, "Shutdown watch: still stuck after {:.1f} s, minidump "
                                       "(FRITCHII_HANG_DUMP=1) {}",
                             static_cast<double>(now - quiet_since) / 1e9,
                             Common::Nx2Hitch::WriteHangDumpNow());
                lock.lock();
                continue;
            }
        }
        const int exit_seconds = ExitSeconds();
        if (reported && state.exiting && exit_seconds > 0 &&
            quiet >= static_cast<u64>(exit_seconds) * 1'000'000'000ULL) {
            LOG_CRITICAL(Frontend,
                         "Shutdown watch: process exit stuck for {:.1f} s in step '{}', ending "
                         "the process (FRITCHII_SHUTDOWN_EXIT_S={})",
                         static_cast<double>(quiet) / 1e9, CurrentStep(state), exit_seconds);
            EndProcess();
        }
    }
}

} // Anonymous namespace

void Begin(const char* step) {
    if (WatchSeconds() <= 0) {
        return;
    }
    State& state = GetState();
    u64 since_begin = 0;
    {
        std::scoped_lock lock{state.mutex};
        if (!state.armed) {
            state.armed = true;
            state.exiting = false;
            state.begin_ns = Now();
            state.step_count = 0;
#ifdef _WIN32
            state.main_thread = GetCurrentThreadId();
#endif
        }
        AddStep(state, step);
        since_begin = Now() - state.begin_ns;
        if (!state.thread_started) {
            state.thread_started = true;
            // Detached: it runs until the process ends, through the statics' destruction.
            std::thread{Run}.detach();
        }
    }
    state.cv.notify_all();
    if (ExitTrace()) {
        StartTrace();
    }
    LogStep(step, since_begin);
}

void Step(const char* step) {
    if (WatchSeconds() <= 0) {
        return;
    }
    State& state = GetState();
    u64 since_begin = 0;
    {
        std::scoped_lock lock{state.mutex};
        if (!state.armed) {
            return;
        }
        AddStep(state, step);
        since_begin = Now() - state.begin_ns;
    }
    LogStep(step, since_begin);
}

void TraceStep(const char* step) {
    if (ExitTrace()) {
        Step(step);
    }
}

void Exiting(const char* step) {
    if (WatchSeconds() <= 0) {
        return;
    }
    State& state = GetState();
    u64 since_begin = 0;
    {
        std::scoped_lock lock{state.mutex};
        if (!state.armed) {
            return;
        }
        state.exiting = true;
        AddStep(state, step);
        since_begin = Now() - state.begin_ns;
    }
#ifdef _WIN32
    NoteExiting();
#endif
    LogStep(step, since_begin);
}

void End() {
    if (WatchSeconds() <= 0) {
        return;
    }
    State& state = GetState();
    {
        std::scoped_lock lock{state.mutex};
        if (!state.armed) {
            return;
        }
        state.armed = false;
        state.exiting = false;
        ++state.epoch;
        if (ExitTrace()) {
            state.end_ns = Now();
            GetTrace().on = false;
        }
    }
    state.cv.notify_all();
}

WaitScope::WaitScope(const char* what) : slot{NoWait} {
#ifdef _WIN32
    if (!ExitTrace()) {
        slot = BeginNoteWait(what);
        return;
    }
#endif
    if (!ExitTrace() || !GetTrace().on) {
        return;
    }
    Trace& trace = GetTrace();
    std::scoped_lock lock{trace.mutex};
    for (size_t i = 0; i < trace.waits.size(); ++i) {
        if (trace.waits[i].what == nullptr) {
            trace.waits[i] = {what, Now(), 0, CurrentThread(), false};
            slot = i;
            return;
        }
    }
    ++trace.missed;
}

WaitScope::~WaitScope() {
    if (slot == NoWait) {
        return;
    }
#ifdef _WIN32
    if (!ExitTrace()) {
        EndNoteWait(slot);
        return;
    }
#endif
    Trace& trace = GetTrace();
    std::scoped_lock lock{trace.mutex};
    WaitEntry& entry = trace.waits[slot];
    const u64 now = Now();
    if (now - entry.ns >= LongWaitNs) {
        entry.end_ns = now; // the trace thread writes it and frees the slot
    } else {
        entry = {};
    }
}

void EndProcessNow() {
    EndProcess();
}

void EndProcessAfter(std::chrono::seconds delay) {
    try {
        std::thread([delay] {
            std::this_thread::sleep_for(delay);
            // No log flush here: the log may be what is stuck.
            DumpPgoProfileAtStop();
#ifdef _WIN32
            TerminateProcess(GetCurrentProcess(), 2);
#endif
            std::_Exit(2);
        }).detach();
    } catch (const std::system_error&) {
        // No thread to be had: the caller goes on without the safety net.
    }
}

} // namespace Common::ShutdownWatch
