// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

// HEADCHI_SIBLING_GUARD=1 (boot, default 0; Windows x64 with WAITPKG and the TSC clock). GPUBack owns
// a whole performance core but uses one of its two logical processors; the other one is in none of
// our masks, so Windows may run another program there, sharing the core's units with GPUBack for as
// long as it likes (priority cannot stop that: it is a different logical processor). Measured with
// FRITCHII_SIBLING_CENSUS=1 in the 180 degree turn: 93 ms/s of others there with little load on the
// PC (4.75 us a draw), 852 ms/s under load (6.69 us; the lower CPU clock is part of that rise).
// With the switch on, PinCurrentThread gives GPUBack the lower logical processor of its core and a
// guard thread of ours, time critical, takes the higher one: it waits there in TPAUSE (C0.2 asked,
// 100 us at a time), so nothing of a lower priority is scheduled on it while the core's units stay
// with GPUBack. Every 1 ms it steps aside (Sleep(0)) for a ready thread of equal priority. It waits
// blocked while the game is paused or not started, and ends when the emulation ends.
// Off: nothing is read or started past the switch. Without WAITPKG (or without the TSC clock) the
// switch is refused, logged once, and nothing changes: there is no pause-loop version.
// GPU's core is left out: device interrupts land on its lower half (HEADCHI_QUIET_HALF).
namespace Common::SiblingGuard {

/// The switch as it applies on this CPU: 0 when off or refused. Read and logged once.
[[nodiscard]] int Mode();

/// Starts the guard on group 0 logical processor `processor` once (a no-op when one runs there).
/// `role` names the core in its lines (a string literal). Called by PinCurrentThread.
void Start(u32 processor, const char* role);

/// The game runs (true) or is paused / stopped (false): the guards wait blocked while false.
/// Called by Core::System's Run and Pause.
void SetRunning(bool running);

/// Ends every guard (the emulation's end). Start makes them again for the next session.
void StopAll();

} // namespace Common::SiblingGuard
