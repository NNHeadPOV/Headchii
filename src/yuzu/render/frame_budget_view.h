// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include <QCoreApplication>
#include <QString>

#include "common/frame_budget.h"
#include "common/settings.h"
#include "video_core/nx2_perf.h"

// The performance overlays' time rows (View > Frame Times), shared by both overlay looks: where
// a frame's time goes (common/frame_budget.h) in milliseconds per frame, and what holds the
// frame rate down.
namespace FrameBudgetView {

enum class Limit { None, Capped, Gpu, Front, Back, Render, Game, Worker, Sync };

struct View {
    bool valid{};
    double frame_ms{};
    double gpu_ms = -1;      ///< -1: not measured (yet)
    double gpu_share = -1;   ///< GPU busy share of the wall time
    bool gpu_unsupported{};  ///< "n/a"
    double cpu_share = -1;   ///< Fritchii's share of the whole CPU
    /// Busiest thread of each group, ms of work per frame, its waits taken off (-1: no such
    /// thread).
    std::array<double, Common::FrameBudget::Groups> ms{-1, -1, -1, -1, -1};
    Limit limit{};
    Limit second{}; ///< as good as level with `limit`, None when nothing is
};

/// The caps in effect now: the pacing of the game's frames, the speed limit where nothing paces
/// them, and a vsync mode that shows one frame per refresh.
inline double CapMsNow() {
    namespace Perf = VideoCommon::Nx2Perf;
    const bool limited = Settings::SpeedLimitEnabled() && Settings::SpeedLimit() != 0;
    const double target = Settings::values.oot_30fps.GetValue() ? 30.0 : 60.0;
    const int mode = Perf::g_present_mode.load(std::memory_order_relaxed);
    return Common::FrameBudget::CapMs({
        .pace_ns = limited ? Perf::g_guest_frame_interval_ns.load(std::memory_order_relaxed) : 0,
        .unpaced = Perf::g_guest_unpaced.load(std::memory_order_relaxed),
        .fallback_ms = limited ? 1e5 / (target * Settings::SpeedLimit()) : 0.0,
        .display_ns = Perf::g_display_refresh_ns.load(std::memory_order_relaxed),
        .fifo = mode == static_cast<int>(Settings::VSyncMode::Fifo) ||
                mode == static_cast<int>(Settings::VSyncMode::FifoRelaxed),
    });
}

inline Limit LimitOf(Common::FrameBudget::Stage stage) {
    using Common::FrameBudget::Stage;
    switch (stage) {
    case Stage::Front:
        return Limit::Front;
    case Stage::Back:
        return Limit::Back;
    case Stage::Render:
        return Limit::Render;
    case Stage::Game:
        return Limit::Game;
    case Stage::Worker:
        return Limit::Worker;
    case Stage::Gpu:
        return Limit::Gpu;
    case Stage::Other:
        break;
    }
    return Limit::None;
}

/// The rows from a Take. `fps` is the overlay's own frame rate: whether there is one at all, and
/// the frame time when the Take saw no frame end (its window is not quite the Take's).
inline View Make(const Common::FrameBudget::Sample& sample, double fps) {
    View view;
    view.gpu_unsupported = sample.gpu_unsupported;
    if (!sample.valid || !(fps > 1.0)) {
        return view;
    }
    view.valid = true;
    view.frame_ms = sample.frame_ms > 0 ? sample.frame_ms : 1000.0 / fps;
    view.cpu_share = sample.cpu;
    if (sample.gpu >= 0) {
        view.gpu_share = sample.gpu;
        view.gpu_ms = sample.gpu * view.frame_ms;
    }
    for (size_t i = 0; i < view.ms.size(); ++i) {
        view.ms[i] = sample.busy[i] >= 0 ? sample.busy[i] * view.frame_ms : -1;
    }

    // Held at a cap, nothing else is the limit.
    if (Common::FrameBudget::AtCap(view.frame_ms, CapMsNow(), sample.loads)) {
        view.limit = Limit::Capped;
        return view;
    }
    view.limit = LimitOf(sample.verdict.first);
    if (view.limit == Limit::None) {
        // Nobody holds it: the threads wait on each other (drains, read-backs, the present).
        view.limit = Limit::Sync;
        return view;
    }
    view.second = LimitOf(sample.verdict.second);
    return view;
}

inline QString Tr(const char* text) {
    return QCoreApplication::translate("FrameBudgetView", text);
}

/// "GPU", "front", ...: a stage's name where two are close.
inline QString LimitName(Limit limit) {
    switch (limit) {
    case Limit::Gpu:
        return Tr("GPU");
    case Limit::Front:
        return Tr("front");
    case Limit::Back:
        return Tr("back");
    case Limit::Render:
        return Tr("render");
    case Limit::Game:
        return Tr("game");
    case Limit::Worker:
        return Tr("worker");
    case Limit::Sync:
    case Limit::Capped:
    case Limit::None:
        break;
    }
    return {};
}

/// "Limited by back", or "Limit: back/GPU" when two are close (short enough for the row),
/// "Capped", empty for none.
inline QString LimitText(const View& view) {
    if (view.second != Limit::None) {
        return Tr("Limit: %1/%2").arg(LimitName(view.limit), LimitName(view.second));
    }
    switch (view.limit) {
    case Limit::Capped:
        return Tr("Capped");
    case Limit::Gpu:
        return Tr("Limited by GPU");
    case Limit::Front:
        return Tr("Limited by front");
    case Limit::Back:
        return Tr("Limited by back");
    case Limit::Render:
        return Tr("Limited by render");
    case Limit::Game:
        return Tr("Limited by game");
    case Limit::Worker:
        return Tr("Limited by worker");
    case Limit::Sync:
        return Tr("Limited by sync");
    case Limit::None:
        break;
    }
    return {};
}

/// "9.8" (ms), "-" when unknown.
inline QString Ms(double ms) {
    return ms < 0 ? QStringLiteral("-") : QString::number(ms, 'f', 1);
}

/// "62%", "-" when unknown.
inline QString Percent(double share) {
    return share < 0 ? QStringLiteral("-") : QStringLiteral("%1%").arg(std::lround(share * 100));
}

} // namespace FrameBudgetView
