// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

#include "video_core/texture_cache/early_texture_stats.h"
#include "video_core/texture_cache/image_base.h"

namespace Tegra {
class MemoryManager;
}

namespace VideoCommon::Early {

class Probe {
public:
    Probe();
    ~Probe();
    Probe(const Probe&) = delete;
    Probe& operator=(const Probe&) = delete;

    void Table(Tegra::MemoryManager& mm, u64 pool, u32 limit, u64 channel, bool compute);
    void Visit(Tegra::MemoryManager& mm, u64 pool, u32 index, const TICEntry& tic);
    void Begin();
    void End(bool success);
    void BeforeInsert(const ImageBase& image, u32 conflicts, bool stale);
    void Register(u32 id, u64 space, u64 gpu, u64 device, u64 bytes);
    void Remove(u32 id);
    void Tick();

    // Timing belongs to an attempted descriptor miss only from Begin until End.
    // Unowned image, refresh and view work stays in the denominator.
    void Time(char kind, u64 start, u64 finish);
    void Uploaded(const ImageBase& image, Lease lease);
    bool Measuring(const ImageBase& image) const;

    static u64 Now();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    u64 serial{};
    u64 current{};
    const ImageBase* target{};
    bool making{};
};

} // namespace VideoCommon::Early
