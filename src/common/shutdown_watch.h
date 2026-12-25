// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstddef>

namespace Common::ShutdownWatch {

// Shutdown watch (2026-11-16, a test whose stop sat at 0% CPU forever after the frontend had
// saved its settings, with nothing in the log). From the moment a stop or a close begins, the
// frontend and the teardown name the step they are in. A "FritchiiShutdownWatch" thread logs a
// "Shutdown watch:" block at Critical when no step and no teardown progress
// (Common::ShutdownProgress) came for FRITCHII_SHUTDOWN_WATCH_S seconds (boot, default 5,
// 0 = off): the step, the steps so far with their times, and the hang report's thread part
// (Nx2Hitch::LogThreadReport: stall snapshot and every thread's stack). 20 s later, still stuck,
// FRITCHII_HANG_DUMP=1 adds a minidump. One report per stuck step; read only.
// FRITCHII_SHUTDOWN_EXIT_S (boot, default 0 = off): once the frontend's own close is done
// (Exiting), that many seconds without progress end the process (exit code 2) after the report:
// everything is saved by then, and a process left hanging holds its memory and its window class.
// HEADCHI_EXIT_TRACE=1 (boot, default 0 = off): every step is also logged as it begins, with its
// time since the stop, the report comes after 3 seconds instead of 5 (FRITCHII_SHUTDOWN_WATCH_S
// still wins) and lists this process's own top-level windows. On Windows, every wait named by a
// WaitScope and every step of 500 ms or more is also written to <log file>.exit-<process id>.txt,
// with Windows' own wait chain, by threads of its own: neither the closing thread nor the watch
// waits for them, and they never use the application's log, which the exit destroys. Read only.
// Without it (Windows), a process exit that stays in one step for 2 seconds after the frontend's
// close (Exiting) writes one short note to the same file: the step, its thread's ID and the waits
// named by a WaitScope. FRITCHII_SHUTDOWN_WATCH_S=0 turns it off too.

/// Arms the watch (a stop or a close begins), or names the next step if it is armed already.
/// `step` must live for the whole process (a string literal).
void Begin(const char* step);
/// Names the next step (a string literal); nothing while the watch is not armed.
void Step(const char* step);
/// Step, but with HEADCHI_EXIT_TRACE=1 only: without it nothing changes, the watch's timer included.
void TraceStep(const char* step);
/// Names a step after the frontend's close: only the process exit is left.
void Exiting(const char* step);
/// Disarms (a stop finished and the app stays open).
void End();
/// Names one blocking wait of the calling thread for its lifetime (HEADCHI_EXIT_TRACE=1 and an armed
/// watch, or Windows after Exiting). `what` must live for the whole process (a string literal).
class WaitScope {
public:
    explicit WaitScope(const char* what);
    ~WaitScope();
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;

private:
    std::size_t slot;
};
/// Flushes the log and ends the process at once (exit code 2), without DLL detach: for when
/// nothing can be saved any more (the GPU driver lost the Vulkan device).
[[noreturn]] void EndProcessNow();
/// A safety net for a report made on the way out: ends the process after `delay` whatever the
/// other threads are doing, without flushing the log.
void EndProcessAfter(std::chrono::seconds delay);
/// One process-wide profile write for every stop path. Empty unless HEADCHI_PGO_GEN.
void DumpPgoProfileAtStop();

} // namespace Common::ShutdownWatch
