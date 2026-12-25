// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/memory_detect.h"
#include "video_core/nx2_profile.h"

/// HEADCHI_FRAME_ZONES=<ms> (boot, default 0 = off, up to 1000): the GPU back and render threads
/// each log one line for every frame of theirs of that many ms or more: the zones of
/// EDEN_NX2_GPU_PROFILE in that one frame, beside the mean of the shorter frames. The profile's own
/// line sums at least 200 ms, in which the two long frames of a camera turn disappear. It needs
/// EDEN_NX2_GPU_PROFILE (2 for the fine zones); without it one line says so and nothing is measured.
///
/// It only reads what the zones have counted. Off: one test and a not-taken branch in each place.
///
/// A frame here goes from one RasterizerVulkan::TickFrame to the next, each end seen by the thread
/// at its next batch or packet. So it holds exactly the draws of one frame, but its length differs
/// from the present gap of the Hitch line. A zone that is open at the end belongs to the frame it
/// ends in.
namespace Headchii::FrameZones {

namespace Profile = VideoCommon::Nx2Profile;

inline constexpr size_t Zones = static_cast<size_t>(Profile::Zone::Count);
/// A thread stops at so many lines (loading screens are long frames too).
inline constexpr u32 MaxLines = 2000;
/// Shorter frames the mean goes back over, about.
inline constexpr u32 MeanFrames = 16;

[[nodiscard]] inline u32 ParseMs(const char* value) noexcept {
    const long ms = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return ms <= 0 ? 0 : static_cast<u32>((std::min)(ms, 1000L));
}

[[nodiscard]] inline u32 OverMs() noexcept {
    static const u32 ms = ParseMs(std::getenv("HEADCHI_FRAME_ZONES"));
    return ms;
}

[[nodiscard]] inline bool On() noexcept {
    return OverMs() != 0 && Profile::Enabled();
}

/// Work that has no zone of its own: its time is inside the zones' times as well.
struct Part {
    u64 ticks{};
    u64 count{};
    u64 bytes{};
    u64 longest{}; ///< ticks

    void Note(u64 took, u64 size) noexcept {
        ticks += took;
        ++count;
        bytes += size;
        longest = (std::max)(longest, took);
    }
};

struct Parts {
    Part uploads; ///< BufferCache::UploadMemory: reads game memory, records the copy
    Part buffers; ///< BufferCache::CreateBuffer: a new buffer, the older ones joined into it
};
inline thread_local Parts t_parts;

/// Times its scope as `part` of the calling thread while the switch is on.
class PartScope {
public:
    explicit PartScope(Part Parts::*part_, u64 bytes_ = 0) noexcept : part{part_}, bytes{bytes_} {
        if (On()) [[unlikely]] {
            start = Profile::Ticks();
        }
    }
    ~PartScope() {
        if (start != 0) [[unlikely]] {
            (t_parts.*part).Note(Profile::Ticks() - start, bytes);
        }
    }
    PartScope(const PartScope&) = delete;
    PartScope& operator=(const PartScope&) = delete;

    void SetBytes(u64 bytes_) noexcept {
        bytes = bytes_;
    }

private:
    Part Parts::*part;
    u64 bytes;
    u64 start{};
};

/// The zones' totals as the profile keeps them: they grow until it logs and starts again at zero.
struct Totals {
    std::array<u64, Zones> ticks{};
    std::array<u64, Zones> count{};
};

/// One thread's frames. Without clocks, so that the test can bring its own.
class Keeper {
public:
    /// Adds what the zones counted since the last call.
    void Take(const Totals& now) noexcept {
        for (size_t i = 0; i < Zones; ++i) {
            sum.ticks[i] += now.ticks[i] - base.ticks[i];
            sum.count[i] += now.count[i] - base.count[i];
        }
        base = now;
    }

    /// The profile started its totals again. `taken`: Take has had all of them.
    void Restarted(bool taken) noexcept {
        base = {};
        whole &= taken;
    }

    /// A frame of `ms` ends, `ticks` long, after Take. Returns its line if it is a long one. A
    /// frame that lost counts gives no line and is not in the mean; Lost() counts it.
    [[nodiscard]] std::string End(double ms, u64 ticks, const Parts& parts, u64 faults,
                                  double over_ms) {
        std::string line;
        const double ms_per_tick = ticks != 0 ? ms / static_cast<double>(ticks) : 0.0;
        if (!whole) {
            ++lost;
        } else if (ms >= over_ms) {
            line = Line(ms, ms_per_tick, parts, faults);
        } else {
            AddToMean(ms, ms_per_tick, parts, faults);
        }
        Drop();
        return line;
    }

    /// Forgets the frame so far: the first one began before the thread looked.
    void Drop() noexcept {
        sum = {};
        whole = true;
    }

    [[nodiscard]] u64 Lost() const noexcept {
        return lost;
    }

private:
    struct Mean {
        double ms{};
        std::array<double, Zones> zone_ms{};
        std::array<double, Zones> zone_count{};
        double uploads_ms{};
        double uploads{};
        double upload_mib{};
        double buffers_ms{};
        double buffers{};
        double faults{};
    };

    static constexpr double MiB = 1024.0 * 1024.0;

    void AddToMean(double ms, double ms_per_tick, const Parts& parts, u64 faults) noexcept {
        frames = (std::min)(frames + 1, MeanFrames);
        const auto add = [this](double& to, double value) { to += (value - to) / frames; };
        add(mean.ms, ms);
        for (size_t i = 0; i < Zones; ++i) {
            add(mean.zone_ms[i], static_cast<double>(sum.ticks[i]) * ms_per_tick);
            add(mean.zone_count[i], static_cast<double>(sum.count[i]));
        }
        add(mean.uploads_ms, static_cast<double>(parts.uploads.ticks) * ms_per_tick);
        add(mean.uploads, static_cast<double>(parts.uploads.count));
        add(mean.upload_mib, static_cast<double>(parts.uploads.bytes) / MiB);
        add(mean.buffers_ms, static_cast<double>(parts.buffers.ticks) * ms_per_tick);
        add(mean.buffers, static_cast<double>(parts.buffers.count));
        add(mean.faults, static_cast<double>(faults));
    }

    /// Every zone of the frame, the largest growth over the mean first. Those under 0.05 ms in
    /// both are one sum, so that the numbers add up to the frame.
    [[nodiscard]] std::string Line(double ms, double ms_per_tick, const Parts& parts,
                                   u64 faults) const {
        std::array<double, Zones> zone_ms;
        std::vector<size_t> order;
        double zoned{};
        double under{};
        for (size_t i = 0; i < Zones; ++i) {
            zone_ms[i] = static_cast<double>(sum.ticks[i]) * ms_per_tick;
            zoned += zone_ms[i];
            if (zone_ms[i] >= 0.05 || mean.zone_ms[i] >= 0.05) {
                order.push_back(i);
            } else {
                under += zone_ms[i];
            }
        }
        std::ranges::sort(order, [&](size_t a, size_t b) {
            return zone_ms[a] - mean.zone_ms[a] > zone_ms[b] - mean.zone_ms[b];
        });
        std::string text = fmt::format("{:.1f} ms (mean of {} shorter frames {:.1f}); own ms, mean, "
                                       "entries, mean:",
                                       ms, frames, mean.ms);
        for (const size_t i : order) {
            text += fmt::format(" {} {:.2f} ({:.2f}) {} ({:.0f}),", Profile::zone_names[i],
                                zone_ms[i], mean.zone_ms[i], sum.count[i], mean.zone_count[i]);
        }
        text += fmt::format(" smaller zones {:.2f}, in no zone {:.2f}", under, ms - zoned);
        const auto part_ms = [&](u64 ticks) { return static_cast<double>(ticks) * ms_per_tick; };
        text += fmt::format("; inside those zones: buffer uploads {:.2f} ms ({:.2f}), {} ({:.0f}), "
                            "{:.1f} MiB ({:.1f}), longest {:.2f} ms; buffers made {:.2f} ms ({:.2f}), "
                            "{} ({:.0f}), {:.1f} MiB, longest {:.2f} ms",
                            part_ms(parts.uploads.ticks), mean.uploads_ms, parts.uploads.count,
                            mean.uploads, static_cast<double>(parts.uploads.bytes) / MiB,
                            mean.upload_mib, part_ms(parts.uploads.longest),
                            part_ms(parts.buffers.ticks), mean.buffers_ms, parts.buffers.count,
                            mean.buffers, static_cast<double>(parts.buffers.bytes) / MiB,
                            part_ms(parts.buffers.longest));
        text += fmt::format("; page faults of the whole process {} ({:.0f})", faults, mean.faults);
        return text;
    }

    Totals base;
    Totals sum;
    Mean mean;
    u32 frames{}; ///< in the mean, at most MeanFrames
    u64 lost{};
    bool whole{true};
};

/// Frames ended, from RasterizerVulkan::TickFrame.
inline std::atomic<u64> g_frame{};

inline void NextFrame() noexcept {
    if (On()) [[unlikely]] {
        g_frame.fetch_add(1, std::memory_order_relaxed);
    }
}

struct Thread {
    Keeper keeper;
    u64 frame{};
    u64 ns{};
    u64 ticks{};
    u64 faults{};
    u32 lines{};
    bool started{};
};

[[nodiscard]] inline Totals ReadTotals() noexcept {
    return Totals{.ticks = Profile::t_data.exclusive_ns, .count = Profile::t_data.count};
}

/// After the last batch of a frame, on the thread itself.
inline void EndFrame(Thread& thread, u64 frame, const char* name) {
    const u64 ns = Profile::Now();
    const u64 ticks = Profile::Ticks();
    const u64 faults = Common::GetProcessPageFaults();
    thread.keeper.Take(ReadTotals());
    const Parts parts = std::exchange(t_parts, Parts{});
    // The first frame began before the thread looked; two at once cannot be told apart.
    if (!thread.started || frame != thread.frame + 1) {
        thread.keeper.Drop();
    } else {
        const std::string line =
            thread.keeper.End(static_cast<double>(ns - thread.ns) / 1e6, ticks - thread.ticks,
                              parts, faults - thread.faults, static_cast<double>(OverMs()));
        if (!line.empty() && thread.lines < MaxLines) {
            LOG_INFO(HW_GPU, "Frame zones: {}, frame {}, {}", name, frame, line);
            if (++thread.lines == MaxLines) {
                LOG_INFO(HW_GPU, "Frame zones: {}, no more lines after {}; {} frames had no line "
                                 "because counts were lost",
                         name, MaxLines, thread.keeper.Lost());
            }
        }
    }
    thread.started = true;
    thread.frame = frame;
    // Writing the line is not part of the next frame.
    thread.ns = Profile::Now();
    thread.ticks = Profile::Ticks();
    thread.faults = Common::GetProcessPageFaults();
}

/// In place of Nx2Profile::Report where the back and the render thread call it: the same call, and
/// around it this thread's frames.
inline void Report(const char* name) {
    if (OverMs() == 0) [[likely]] {
        Profile::Report(name);
        return;
    }
    if (!Profile::Enabled()) {
        static std::atomic<bool> said{};
        if (!said.exchange(true, std::memory_order_relaxed)) {
            LOG_ERROR(HW_GPU, "HEADCHI_FRAME_ZONES={} needs EDEN_NX2_GPU_PROFILE (2 for the fine "
                              "zones), without EDEN_NX2_SAMPLE_PROFILE; off",
                      OverMs());
        }
        return;
    }
    thread_local std::unique_ptr<Thread> thread;
    if (!thread) {
        thread = std::make_unique<Thread>();
        LOG_INFO(HW_GPU, "HEADCHI_FRAME_ZONES={}: a line for every frame of the {} of {} ms or more",
                 OverMs(), name, OverMs());
    }
    if (const u64 frame = g_frame.load(std::memory_order_relaxed); frame != thread->frame) {
        EndFrame(*thread, frame, name);
    }
    // Report starts the totals again once its window is over. It reads the clock itself, a moment
    // after this: from 1 ms before the end on, take them each time.
    const u64 window_start = Profile::t_data.window_start;
    const bool taken = window_start == 0 ||
                       Profile::Now() - window_start + 1'000'000 >= Profile::WindowNs();
    if (taken) {
        thread->keeper.Take(ReadTotals());
    }
    Profile::Report(name);
    // A first call only sets the window's start and leaves the totals.
    if (window_start != 0 && Profile::t_data.window_start != window_start) {
        thread->keeper.Restarted(taken);
    }
}

} // namespace Headchii::FrameZones
