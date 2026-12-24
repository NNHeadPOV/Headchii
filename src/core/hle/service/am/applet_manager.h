// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <mutex>

#include "core/hle/service/am/am_types.h"

namespace Core {
class System;
}

namespace Service {
class Process;
}

namespace Service::AM {

class WindowSystem;

enum class LaunchType {
    FrontendInitiated,
    ApplicationInitiated,
};

struct FrontendAppletParameters {
    ProgramId program_id{};
    AppletId applet_id{};
    AppletType applet_type{};
    LaunchType launch_type{};
    s32 program_index{};
    s32 previous_program_index{-1};
};

class AppletManager {
public:
    explicit AppletManager(Core::System& system);
    ~AppletManager();

    void CreateAndInsertByFrontendAppletParameters(std::unique_ptr<Process> process,
                                                   const FrontendAppletParameters& params);
    void RequestExit();
    /// At shutdown, once the guest cores have stopped: releases the process AM never took (the boot
    /// closed before AM started), while the kernel that owns it still runs. The next boot would
    /// otherwise free it into its own.
    void DropPendingProcess();
    void OperationModeChanged();

public:
    void SetWindowSystem(WindowSystem* window_system);
    /// The two steps of SetWindowSystem that hold the lock. In between AM creates the application
    /// and may sleep for a service: a close can stop its guest core for good there, and this
    /// manager outlives the game, so the lock must be free.
    std::unique_ptr<Process> TakePendingProcess(WindowSystem* window_system,
                                                FrontendAppletParameters& out_params);
    /// Whether an exit was requested since TakePendingProcess.
    [[nodiscard]] bool FinishStart();
    [[nodiscard]] WindowSystem* GetWindowSystem() const { return m_window_system; }

private:
    Core::System& m_system;

    std::mutex m_lock;
    std::condition_variable m_cv;

    WindowSystem* m_window_system{};
    bool m_docked{}; // console mode the applets were last told about
    bool m_starting{};       // between TakePendingProcess and FinishStart
    bool m_exit_requested{}; // while m_starting

    FrontendAppletParameters m_pending_parameters{};
    std::unique_ptr<Process> m_pending_process{};
};

} // namespace Service::AM
