// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifndef _WIN32
#include <shared_mutex>
#endif

namespace Common {

#ifdef _WIN32

class SlimSharedMutex {
public:
    SlimSharedMutex() = default;
    SlimSharedMutex(const SlimSharedMutex&) = delete;
    SlimSharedMutex& operator=(const SlimSharedMutex&) = delete;

    void lock();
    [[nodiscard]] bool try_lock();
    void unlock();

    void lock_shared();
    [[nodiscard]] bool try_lock_shared();
    void unlock_shared();

private:
    void* state{};
};

#else

using SlimSharedMutex = std::shared_mutex;

#endif

}
