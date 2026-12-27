// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/background_writer.h"

#include <exception>
#include <utility>

#include "common/thread.h"

namespace Common {

BackgroundWriter::BackgroundWriter(Sink sink_, std::size_t max_pending_)
    : sink{std::move(sink_)}, max_pending{max_pending_}, thread{[this] { Run(); }} {}

BackgroundWriter::~BackgroundWriter() {
    Finish();
}

bool BackgroundWriter::Append(std::string_view text) {
    {
        std::scoped_lock lock{mutex};
        if (finished) {
            sink(text, 0);
            return true;
        }
        if (dropped != 0 || pending.size() + text.size() > max_pending) {
            ++dropped;
            return false;
        }
        try {
            pending.append(text);
        } catch (const std::exception&) {
            ++dropped;
            return false;
        }
        queued.fetch_add(1, std::memory_order_relaxed);
    }
    wake.notify_one();
    return true;
}

bool BackgroundWriter::Drain(std::chrono::milliseconds limit) const {
    const u64 target = queued.load(std::memory_order_relaxed);
    const auto end = std::chrono::steady_clock::now() + limit;
    while (written.load(std::memory_order_acquire) < target) {
        if (std::chrono::steady_clock::now() >= end) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

void BackgroundWriter::Finish() {
    {
        std::scoped_lock lock{mutex};
        stop = true;
    }
    wake.notify_one();
    if (thread.joinable()) {
        thread.join();
    }
}

void BackgroundWriter::Run() {
    SetCurrentThreadName("BackgroundWriter");
    std::string batch;
    std::unique_lock lock{mutex};
    while (true) {
        wake.wait(lock, [this] { return stop || !pending.empty(); });
        if (pending.empty()) {
            finished = true;
            return;
        }
        batch.clear();
        std::swap(batch, pending);
        const u64 lost = std::exchange(dropped, 0);
        const u64 target = queued.load(std::memory_order_relaxed);
        lock.unlock();
        sink(batch, lost);
        written.store(target, std::memory_order_release);
        lock.lock();
    }
}

}
