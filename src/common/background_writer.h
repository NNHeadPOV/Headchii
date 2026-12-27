// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "common/common_types.h"

namespace Common {

class BackgroundWriter {
public:
    using Sink = std::function<void(std::string_view text, u64 dropped)>;

    explicit BackgroundWriter(Sink sink_, std::size_t max_pending_ = 32 * 1024 * 1024);
    ~BackgroundWriter();

    BackgroundWriter(const BackgroundWriter&) = delete;
    BackgroundWriter& operator=(const BackgroundWriter&) = delete;

    bool Append(std::string_view text);
    [[nodiscard]] bool Drain(std::chrono::milliseconds limit) const;
    void Finish();

private:
    void Run();

    const Sink sink;
    const std::size_t max_pending;
    std::mutex mutex;
    std::condition_variable wake;
    std::string pending;
    u64 dropped{};
    bool stop{};
    bool finished{};
    std::atomic<u64> queued{};
    std::atomic<u64> written{};
    std::thread thread;
};

}
