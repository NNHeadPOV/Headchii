// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>

#include "common/common_types.h"

// What holds the frame rate down, for the performance overlay (common/frame_budget.h measures,
// this decides). Plain arithmetic on shares of the wall time: no clock, no thread, no Qt, so the
// tests feed it recorded and made-up frames (tests/common/frame_limit.cpp).
namespace Common::FrameBudget {

/// The stages a frame passes. The threads, up to the Vulkan worker, have their time on the overlay
/// from here (common/frame_budget.h, Groups); the GPU's is measured apart. Other: a lock, or a wait
/// whose other side is not one of these.
enum class Stage : u8 { Front, Back, Render, Game, Worker, Gpu, Other };
inline constexpr size_t Stages = static_cast<size_t>(Stage::Other);
inline constexpr size_t WaitTargets = Stages + 1;

/// One stage over a window, each value a share of the wall time (0..1).
struct StageLoad {
    bool present{};
    double work{};                          ///< running, without the time it spun in a wait
    std::array<double, WaitTargets> wait{}; ///< waiting (spinning or asleep), by who ends it
};
using Loads = std::array<StageLoad, Stages>;

/// Other as `first`: nobody, the stages wait on each other. Other as `second`: no close second.
struct Verdict {
    Stage first = Stage::Other;
    Stage second = Stage::Other;
    double held{};                      ///< how much of the time somebody on the path worked
    std::array<double, Stages> part{};  ///< each stage's part of it
};

/// Below this the path is mostly waiting: no stage is the limit.
inline constexpr double HeldLeast = 0.45;
/// A second stage with this much of the first one's part is named with it.
inline constexpr double ClosePart = 0.8;
/// So is one that is busy this much of the time while another stage measurably waits for it:
/// making the first one faster gains at most the rest before this one is full.
inline constexpr double CloseBusy = 0.85;
inline constexpr double CloseWaited = 0.02;
/// A card this full: a thread blocked for no known reason is blocked by it (the driver's waits).
inline constexpr double CardFull = 0.95;

namespace LimitDetail {

/// Only the part of an upstream wait that overlaps a downstream wait moves on.
/// Counters are cumulative. A missed reading leaves the time with the immediate target.
struct Path {
    u64 render{};
    u64 gpu{};
};

constexpr Path Forward(Stage target, u64 elapsed, Path before, Path after) {
    const u64 gpu = after.gpu > before.gpu ? (std::min)(elapsed, after.gpu - before.gpu) : 0;
    const u64 render = target == Stage::Back && after.render > before.render
                           ? (std::min)(elapsed - gpu, after.render - before.render)
                           : 0;
    return {render, gpu};
}

/// Spinning consumed CPU. Sleeping did not, but neither can be work even on a coarse CPU clock.
constexpr double Work(double cpu, double spun, double waited) {
    return std::clamp(cpu - spun, 0.0, (std::max)(0.0, 1.0 - waited));
}

using Rates = std::array<std::array<double, Stages>, Stages>;

constexpr size_t Index(Stage stage) {
    return static_cast<size_t>(stage);
}

/// The stage that does `stage`'s work in this configuration (no render thread: the back records,
/// no back: the front does it all), Other when there is none.
constexpr Stage Resolve(const Loads& loads, Stage stage) {
    if (stage == Stage::Other || loads[Index(stage)].present) {
        return stage;
    }
    constexpr std::array chain{Stage::Worker, Stage::Render, Stage::Back, Stage::Front};
    auto it = std::find(chain.begin(), chain.end(), stage);
    for (; it != chain.end(); ++it) {
        if (loads[Index(*it)].present) {
            return *it;
        }
    }
    return Stage::Other;
}

/// Who waits for whom: rates[a][b] is the share of the time a waited for b.
constexpr Rates WaitRates(const Loads& loads) {
    Rates rates{};
    const auto add = [&](Stage from, Stage to, double share) {
        to = Resolve(loads, to);
        if (to != Stage::Other && to != from && share > 0) {
            rates[Index(from)][Index(to)] += share;
        }
    };
    const StageLoad& gpu = loads[Index(Stage::Gpu)];
    for (const Stage stage : {Stage::Front, Stage::Back, Stage::Render, Stage::Worker}) {
        const StageLoad& load = loads[Index(stage)];
        if (!load.present) {
            continue;
        }
        double known = load.work;
        for (size_t target = 0; target < WaitTargets; ++target) {
            add(stage, static_cast<Stage>(target), load.wait[target]);
            known += load.wait[target];
        }
        if (gpu.present && gpu.work >= CardFull) {
            add(stage, Stage::Gpu, 1.0 - known);
        }
    }
    if (const StageLoad& game = loads[Index(Stage::Game)]; game.present) {
        // An idle guest core waits for the frame before it to get through, which the back runs.
        const double card = game.wait[Index(Stage::Gpu)];
        add(Stage::Game, Stage::Gpu, card);
        add(Stage::Game, Stage::Back, 1.0 - game.work - card);
    }
    if (gpu.present) {
        // An idle card waits for whoever feeds it.
        const Stage feeder = Resolve(loads, Stage::Worker);
        add(Stage::Gpu, feeder == Stage::Other ? Stage::Game : feeder, 1.0 - gpu.work);
    }
    for (size_t from = 0; from < Stages; ++from) {
        double total = 0;
        for (const double rate : rates[from]) {
            total += rate;
        }
        for (size_t to = 0; to < Stages; ++to) {
            if (total > 1.0) {
                rates[from][to] /= total;
            }
            // A trace of every pair, so that the walk below has one answer whoever is missing.
            if (from != to && loads[from].present && loads[to].present) {
                rates[from][to] += 0.001;
            }
        }
    }
    return rates;
}

/// Where a walk that steps from each stage to the one it waits for spends its time (the
/// stationary distribution, by Grassmann-Taksar-Heyman elimination: no subtraction, so no
/// cancellation). It stays longest at the stage the others wait for and that waits for nobody.
constexpr std::array<double, Stages> Walk(const Loads& loads, Rates rates) {
    std::array<size_t, Stages> order{};
    size_t count = 0;
    for (size_t i = 0; i < Stages; ++i) {
        if (loads[i].present) {
            order[count++] = i;
        }
    }
    std::array<double, Stages> time{};
    if (count == 0) {
        return time;
    }
    for (size_t n = count - 1; n > 0; --n) {
        double out = 0;
        for (size_t j = 0; j < n; ++j) {
            out += rates[order[n]][order[j]];
        }
        for (size_t i = 0; i < n; ++i) {
            rates[order[i]][order[n]] /= out;
            for (size_t j = 0; j < n; ++j) {
                if (i != j) {
                    rates[order[i]][order[j]] +=
                        rates[order[i]][order[n]] * rates[order[n]][order[j]];
                }
            }
        }
    }
    double sum = 1;
    time[order[0]] = 1;
    for (size_t n = 1; n < count; ++n) {
        double in = 0;
        for (size_t i = 0; i < n; ++i) {
            in += time[order[i]] * rates[order[i]][order[n]];
        }
        time[order[n]] = in;
        sum += in;
    }
    for (double& value : time) {
        value /= sum;
    }
    return time;
}

} // namespace LimitDetail

/// The stage that holds the frame rate: not the busiest one, the one the others wait for.
constexpr Verdict Decide(const Loads& loads) {
    using LimitDetail::Index;
    Verdict verdict;
    const LimitDetail::Rates rates = LimitDetail::WaitRates(loads);
    const std::array<double, Stages> time = LimitDetail::Walk(loads, rates);
    size_t top = Stages;
    for (size_t i = 0; i < Stages; ++i) {
        const StageLoad& load = loads[i];
        if (!load.present) {
            continue;
        }
        // Waiting for a lock is the stage's own time: no other stage here would end it. A guest
        // core's Other is its idle time, which WaitRates sent to the back.
        const double own =
            i == Index(Stage::Game) ? load.work : load.work + load.wait[Index(Stage::Other)];
        verdict.part[i] = time[i] * (std::clamp)(own, 0.0, 1.0);
        verdict.held += verdict.part[i];
        if (top == Stages || verdict.part[i] > verdict.part[top]) {
            top = i;
        }
    }
    if (top == Stages || verdict.held < HeldLeast) {
        return verdict;
    }
    verdict.first = static_cast<Stage>(top);

    size_t second = Stages;
    for (size_t i = 0; i < Stages; ++i) {
        if (i != top && loads[i].present && verdict.part[i] >= ClosePart * verdict.part[top] &&
            (second == Stages || verdict.part[i] > verdict.part[second])) {
            second = i;
        }
    }
    if (second == Stages) {
        for (size_t i = 0; i < Stages; ++i) {
            if (i == top || !loads[i].present || loads[i].work < CloseBusy) {
                continue;
            }
            double waited = 0;
            for (size_t from = 0; from < Stages; ++from) {
                // Without the trace WaitRates added.
                waited += from == i || !loads[from].present ? 0.0 : rates[from][i] - 0.001;
            }
            if (waited >= CloseWaited &&
                (second == Stages || loads[i].work > loads[second].work)) {
                second = i;
            }
        }
    }
    if (second != Stages) {
        verdict.second = static_cast<Stage>(second);
    }
    return verdict;
}

/// Show the first label immediately. Require two matching windows for a change, including
/// the close second. Keep the current window's numbers and raw decision for diagnostics.
class StableLimit {
public:
    constexpr void Apply(Verdict& verdict) {
        const std::array next{verdict.first, verdict.second};
        if (!started || next == previous) {
            shown = next;
        } else if (next[0] == previous[0] && next[0] != shown[0]) {
            // A flickering runner-up must not hold the old primary label indefinitely.
            shown = {next[0], Stage::Other};
        }
        started = true;
        previous = next;
        verdict.first = shown[0];
        verdict.second = shown[1];
    }

private:
    bool started{};
    std::array<Stage, 2> previous{};
    std::array<Stage, 2> shown{};
};

/// What can cap the frame rate now.
struct CapInputs {
    long long pace_ns{};    ///< the period the game's frames are paced at, 0: none (or unknown)
    bool unpaced{};         ///< known to run without pacing (a high refresh mode with no cap)
    double fallback_ms{};   ///< the speed limit's frame period for games without pacing, 0: none
    long long display_ns{}; ///< the display's refresh period, 0: unknown
    bool fifo{};            ///< vsync: one frame per refresh
};

/// The shortest frame the caps allow in ms, 0 when nothing caps.
inline double CapMs(const CapInputs& in) {
    double cap = in.pace_ns > 0 ? static_cast<double>(in.pace_ns) / 1e6
                 : in.unpaced   ? 0.0
                                : in.fallback_ms;
    if (in.fifo && in.display_ns > 0) {
        cap = (std::max)(cap, static_cast<double>(in.display_ns) / 1e6);
    }
    return cap;
}

/// Whether the cap holds the frame rate: frames arrive at its period (3% either way: a rate above
/// the cap proves it is not in effect), and no stage is full, which would hold it there by itself.
inline bool AtCap(double frame_ms, double cap_ms, const Loads& loads) {
    if (!(cap_ms > 0) || !(frame_ms > 0) || frame_ms < cap_ms * 0.97 || frame_ms > cap_ms * 1.03) {
        return false;
    }
    return std::none_of(loads.begin(), loads.end(), [](const StageLoad& load) {
        return load.present && load.work >= 0.97;
    });
}

} // namespace Common::FrameBudget
