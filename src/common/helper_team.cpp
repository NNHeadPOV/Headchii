// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>

#include "common/helper_team.h"
#include "common/thread.h"

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace Common {

void SpinPause(u32 round) {
    constexpr u32 ROUNDS_BEFORE_YIELD = 2048;
    if (round >= ROUNDS_BEFORE_YIELD) {
        std::this_thread::yield();
        return;
    }
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

HelperTeam::HelperTeam(std::string name, u32 helpers) : thread_name{std::move(name)} {
    threads.reserve(helpers);
    for (u32 i = 0; i < helpers; ++i) {
        threads.emplace_back([this, i] { HelperLoop(i + 1); });
    }
}

HelperTeam::~HelperTeam() {
    {
        std::lock_guard lock{mutex};
        stopping = true;
    }
    wake.notify_all();
    for (std::thread& thread : threads) {
        thread.join();
    }
}

void HelperTeam::RunJob(Job next) {
    {
        std::lock_guard lock{mutex};
        job = next;
        ++generation;
    }
    wake.notify_all();
    next.invoke(next.context, 0);
    std::unique_lock lock{mutex};
    job = {};
    idle.wait(lock, [this] { return active == 0; });
}

void HelperTeam::HelperLoop(size_t index) {
    SetCurrentThreadName(thread_name.c_str());
    SetCurrentThreadPriority(ThreadPriority::VeryHigh);
    u64 seen = 0;
    std::unique_lock lock{mutex};
    while (true) {
        wake.wait(lock, [&] { return stopping || (generation != seen && job.invoke); });
        if (stopping) {
            return;
        }
        seen = generation;
        const Job current = job;
        ++active;
        lock.unlock();
        current.invoke(current.context, index);
        lock.lock();
        if (--active == 0) {
            idle.notify_all();
        }
    }
}

}
