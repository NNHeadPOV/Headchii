// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include "common/thread.h"

namespace Vulkan::Nvn::Detail {

class CompileThread {
public:
    CompileThread() = default;
    CompileThread(const CompileThread&) = delete;
    CompileThread& operator=(const CompileThread&) = delete;

#ifdef _WIN32
    ~CompileThread() {
        if (handle) {
            CloseHandle(handle);
        }
    }

    void Raise(Common::ThreadPriority priority = Common::ThreadPriority::High) {
        const int wanted = priority == Common::ThreadPriority::High ? THREAD_PRIORITY_ABOVE_NORMAL
                                                                    : THREAD_PRIORITY_NORMAL;
        if (handle && previous < wanted) {
            SetThreadPriority(handle, wanted);
        }
    }

    void Restore() {
        if (handle && previous != THREAD_PRIORITY_ERROR_RETURN) {
            SetThreadPriority(handle, previous);
        }
    }

private:
    HANDLE handle{OpenThread(THREAD_SET_INFORMATION, FALSE, GetCurrentThreadId())};
    int previous{GetThreadPriority(GetCurrentThread())};
#else
    void Raise(Common::ThreadPriority = Common::ThreadPriority::High) {}
    void Restore() {}
#endif
};

} // namespace Vulkan::Nvn::Detail
