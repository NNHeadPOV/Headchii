// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "core/hle/service/os/multi_wait_holder.h"

namespace Kernel {
class KernelCore;
class KProcess;
} // namespace Kernel

namespace Service::AM {

struct Applet;

/// Waits for an applet's process. It keeps both until it is freed: the window system may let go of
/// the applet, or start its process again, before the observer has seen the last signal.
class ProcessHolder : public MultiWaitHolder, public Common::IntrusiveListBaseNode<ProcessHolder> {
public:
    explicit ProcessHolder(Kernel::KernelCore& kernel, std::shared_ptr<Applet> applet);
    ~ProcessHolder();

    const std::shared_ptr<Applet>& GetApplet() const {
        return m_applet;
    }

    /// The process waited for. The applet has another one if it was started again.
    Kernel::KProcess& GetProcess() const {
        return *m_process;
    }

private:
    Kernel::KernelCore& m_kernel;
    std::shared_ptr<Applet> m_applet;
    Kernel::KProcess* m_process;
};

} // namespace Service::AM
