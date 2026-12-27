// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "common/common_types.h"

namespace Common {

void SpinPause(u32 round);

template <typename Predicate>
void SpinUntil(Predicate&& done) {
    for (u32 round = 0; !done(); ++round) {
        SpinPause(round);
    }
}

class HelperTeam {
public:
    HelperTeam(std::string name, u32 helpers);
    ~HelperTeam();

    HelperTeam(const HelperTeam&) = delete;
    HelperTeam& operator=(const HelperTeam&) = delete;

    template <typename Function>
    void Run(Function&& function) {
        using Callable = std::remove_reference_t<Function>;
        RunJob({[](void* context, size_t index) { (*static_cast<Callable*>(context))(index); },
                const_cast<void*>(static_cast<const void*>(&function))});
    }

private:
    struct Job {
        void (*invoke)(void*, size_t){};
        void* context{};
    };

    void RunJob(Job next);
    void HelperLoop(size_t index);

    const std::string thread_name;
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable idle;
    Job job;
    u64 generation = 0;
    u32 active = 0;
    bool stopping = false;
    std::vector<std::thread> threads;
};

}
