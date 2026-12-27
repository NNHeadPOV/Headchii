// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <compare>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <variant>
#include <vector>

#include "common/game_presets.h"
#include "video_core/renderer_vulkan/nvn/nvn_input_use.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_cache.h"

namespace Vulkan::Nvn::Detail {

class ProgramWarmup {
public:
    using Clock = std::chrono::steady_clock;
    using Stages = std::array<StageProgram, STAGE_COUNT>;

    struct WorkerLimits {
        size_t play;
        size_t light;
        size_t loading;
        bool defer_guesses;

        [[nodiscard]] static WorkerLimits ForDevice(size_t threads, bool nvidia,
                                                    const PipelineCacheOptions& options) {
            return {
                .play = std::clamp<size_t>(threads / 4, 1, 4),
                .light = std::clamp<size_t>(threads / 2, 1, 8),
                .loading = std::clamp<size_t>(threads * 3 / 4, 1, 12),
                .defer_guesses = nvidia && options.async_compile &&
                                 options.title_id != Settings::MarioKartWorldProgramId,
            };
        }

        [[nodiscard]] size_t ForFrame(bool is_loading, bool light_frames, bool cache_only) const {
            if (defer_guesses && cache_only) {
                return 0;
            }
            if (is_loading) {
                return loading;
            }
            return light_frames ? light : (defer_guesses ? 0 : play);
        }
    };

    struct Recipe {
        GraphicsFixedState state;
        RenderPassKey targets;
    };

    struct Work {
        Stages stages;
        std::shared_ptr<const void> owner;
        Recipe recipe;
        std::optional<Clock::time_point> created{};
    };

    struct ComputeWork {
        StageProgram program;
        std::shared_ptr<const void> owner;
        std::optional<Clock::time_point> created{};
    };

    struct SlowUse {
        u64 geometry{};
        u64 fragment{};
        Clock::duration after{};
    };

    struct FirstUses {
        static constexpr std::array<u32, 4> AGE_LIMITS_MS{100, 1000, 5000, 20000};
        std::array<u64, AGE_LIMITS_MS.size() + 1> ages{};
        u64 unannounced{};
        u64 unprepared{};
        u64 other_recipe{};
        u64 same_recipe{};
        u64 alternate_recipe{};
        std::array<u64, AGE_LIMITS_MS.size() + 1> unprepared_ages{};
        u64 recipes_prepared{};
        u64 alternates_prepared{};
        u64 corrected{};
        u64 released{};
    };

    struct LateUse {
        u64 geometry{};
        u64 fragment{};
        u64 age_ms{};
    };

    struct Activity {
        std::atomic<u64> yielded_ns{};
        std::atomic<u64> translate_ns{};
        std::atomic<u64> build_ns{};
        std::atomic<u64> hold_waits{};
        std::atomic<u64> hold_wait_ns{};
        std::atomic<u64> hold_wait_longest_ns{};
    };

    class Inbox;

    explicit ProgramWarmup(bool feeds_missing_inputs_ = false)
        : feeds_missing_inputs{feeds_missing_inputs_} {}

    void Observe(const GraphicsRequest& request);
    void Enqueue(const Stages& stages, const std::shared_ptr<const void>& owner);
    void EnqueueCompute(const StageProgram& program, const std::shared_ptr<const void>& owner,
                        bool first = false);
    [[nodiscard]] std::optional<Work> Next();
    [[nodiscard]] std::optional<ComputeWork> NextCompute();

    std::optional<Clock::time_point> FinishSlow(const Stages& stages, Clock::time_point finished);
    [[nodiscard]] std::vector<SlowUse> TakeSlowUses() {
        return std::exchange(slow_uses, {});
    }
    [[nodiscard]] bool Ready() const {
        return !first_compute.empty() || !pending_compute.empty() ||
               (!by_output.empty() && (!pending.Empty() || !guesses.Empty() ||
                                       !alternates.Empty() ||
                                       (profiles_changed && !settled.empty())));
    }

    struct Sizes {
        size_t pending{};
        size_t guesses{};
        size_t alternates{};
    };

    [[nodiscard]] const FirstUses& Uses() const {
        return first_uses;
    }

    [[nodiscard]] Sizes Backlog() const {
        return {pending.Size(), guesses.Size(), alternates.Size()};
    }

    [[nodiscard]] bool TakeChanged() {
        return std::exchange(uses_changed, false);
    }

    [[nodiscard]] std::vector<LateUse> TakeLateUses() {
        return std::exchange(late_uses, {});
    }

private:
    static constexpr size_t MAX_OBSERVATIONS = 16384;
    static constexpr size_t MAX_PROGRAMS = 16384;
    static constexpr size_t MAX_CHOICES = 8;
    static constexpr size_t MAX_LATE_USES = 256;
    static constexpr size_t MAX_RECIPES = 3;
    static constexpr size_t SCAN_LIMIT = 64;
    static constexpr size_t VERTEX_TYPES = 8;

    template <size_t N>
    struct Interface {
        std::array<u8, N> inputs;
        u32 colors;
        u32 depth_and_mask;
        u32 stage_mask;

        auto operator<=>(const Interface&) const = default;
    };
    struct Signature {
        Interface<16> vertex;
        Interface<32> fragment;
    };
    struct Output {
        u32 colors;
        bool mesh;

        auto operator<=>(const Output&) const = default;
    };

    struct Choice {
        Recipe recipe;
        size_t uses{};
    };
    using Choices = std::vector<Choice>;
    using Program = std::array<u64, STAGE_COUNT>;

    struct Shape {
        u64 geometry{};
        u64 fragment{};
        u64 pass{};
        bool small_geometry{};
    };
    struct ShapeUse {
        u32 created{};
        u32 drawn{};

        [[nodiscard]] float DrawnShare(float expected, float weight) const {
            return (static_cast<float>(drawn) + weight * expected) /
                   (static_cast<float>(created) + weight);
        }
    };
    struct ShapeUses {
        ShapeUse* geometry{};
        ShapeUse* fragment{};
        ShapeUse* pass{};
        bool small_geometry{};
        const float* nearness{};

        [[nodiscard]] float Likelihood() const;
    };

    struct Candidate {
        Stages stages;
        std::weak_ptr<const void> owner;
        std::optional<Signature> signature;
        u64 order{};
        ShapeUses uses{};
        float rank{};
    };
    struct Queue {
        struct List {
            std::map<u64, Candidate> by_order;
            std::set<std::pair<float, u64>> by_rank;
        };

        void Push(Candidate candidate);
        [[nodiscard]] Candidate Pop();
        void RankAgain();
        [[nodiscard]] float HighestRank() const;

        [[nodiscard]] size_t Size() const {
            return mesh.by_order.size() + other.by_order.size();
        }
        [[nodiscard]] bool Empty() const {
            return Size() == 0;
        }

        List mesh;
        List other;
        bool newest_taken{};
    };
    struct History {
        std::optional<Clock::time_point> created;
        Clock::time_point last_created{};
        u32 creations{};
        u32 releases{};
        std::optional<Clock::time_point> started;
        std::vector<u64> recipes;
        InputUse input_use;
        Stages latest_stages{};
        std::weak_ptr<const void> latest_owner;
        bool queued{};
        u64 position{};
        std::optional<Clock::time_point> slow_finished;
        std::optional<Clock::time_point> first_used;
    };
    struct Selection {
        std::vector<Recipe> recipes;
        bool matched{};
    };
    struct Observation {
        Program program;
        Signature signature;
        Shape shape;
        Recipe recipe;
        Clock::time_point time;
    };
    struct Announcement {
        Stages stages;
        std::weak_ptr<const void> owner;
        Clock::time_point time;
        Shape shape{};
    };
    struct ComputeCandidate {
        StageProgram program;
        std::weak_ptr<const void> owner;
        bool first{};
        Clock::time_point created{};
    };
    struct Correction {
        Program program;
        InputUse use;
        u64 guessed{};
        u64 corrected{};
    };

    [[nodiscard]] static std::optional<Observation> NoteOf(const GraphicsRequest& request);
    [[nodiscard]] static std::optional<Announcement> NoteOf(
        const Stages& stages, const std::shared_ptr<const void>& owner);
    [[nodiscard]] static std::optional<ComputeCandidate> NoteOf(
        const StageProgram& program, const std::shared_ptr<const void>& owner, bool first);
    [[nodiscard]] static std::optional<Correction> NoteOf(const Work& work, const Recipe& corrected,
                                                          const InputUse& use);
    void Apply(const Observation& note);
    void Apply(const Correction& note);
    void Apply(const Announcement& note);
    void Apply(const ComputeCandidate& note);

    [[nodiscard]] static bool IsGraphicsProgram(const Stages& stages);
    [[nodiscard]] static Program Identify(const Stages& stages);
    [[nodiscard]] static Signature Describe(const Stages& stages);
    [[nodiscard]] static Shape ShapeOf(const Stages& stages);
    [[nodiscard]] ShapeUses UsesOf(const Shape& shape);
    void NoteDrawnPosition(u64 position);
    [[nodiscard]] static Interface<16> Locations(Interface<16> key);
    [[nodiscard]] static Output OutputOf(const Signature& signature);
    [[nodiscard]] static bool ReadsLocation(const Signature& signature, u32 location);
    [[nodiscard]] static u64 Fingerprint(const Signature& signature, const Recipe& recipe);
    void Record(Choices& choices, const Recipe& recipe, bool same_targets_only);
    void NoteFirstUse(const Observation& note);
    [[nodiscard]] std::optional<Recipe> BorrowRecipe(const Output& output) const;
    [[nodiscard]] Selection Select(const Signature& signature) const;
    void UseCommonVertexTypes(const Signature& signature, Recipe& recipe) const;
    [[nodiscard]] static Recipe Adjusted(const History& history, Recipe recipe, bool feeds);
    [[nodiscard]] bool TriedFirstChoice(const History& history, const Signature& signature,
                                        const Selection& selection) const;
    [[nodiscard]] std::shared_ptr<const void> Revive(Candidate& candidate);
    [[nodiscard]] std::optional<Work> Take(Candidate candidate);

    std::map<Interface<16>, Choices> by_vertex;
    std::map<Interface<16>, Choices> by_location;
    std::map<Interface<32>, Choices> by_fragment;
    std::map<Output, Choices> by_output;
    std::array<std::array<u32, VERTEX_TYPES>, MAX_VERTEX_ATTRIBUTES> location_types{};
    std::set<Program> observed;
    std::map<Program, History> programs;
    std::vector<LateUse> late_uses;
    std::vector<SlowUse> slow_uses;
    Queue pending;
    Queue guesses;
    Queue alternates;
    std::deque<Candidate> settled;
    bool feeds_missing_inputs{};
    std::map<u64, ShapeUse> geometry_shapes;
    std::map<u64, ShapeUse> fragment_shapes;
    std::map<u64, ShapeUse> passes;
    std::map<u64, float> nearness;
    bool shapes_drawn{};
    bool profiles_changed{};
    u64 last_order{};
    FirstUses first_uses;
    bool uses_changed{};

    std::set<u64> attempted_compute;
    std::deque<ComputeCandidate> first_compute;
    std::deque<ComputeCandidate> pending_compute;
};

class ProgramWarmup::Inbox {
public:
    struct Timing {
        u64 count{};
        u64 total_ns{};
        u64 longest_ns{};
    };

    void Observe(const GraphicsRequest& request);
    void Enqueue(const Stages& stages, const std::shared_ptr<const void>& owner);
    void EnqueueCompute(const StageProgram& program, const std::shared_ptr<const void>& owner,
                        bool first);
    void Correct(const Work& work, const Recipe& corrected, const InputUse& use);
    void Deliver(ProgramWarmup& warmup);
    void Clear();

    [[nodiscard]] bool Waiting() const {
        return waiting.load(std::memory_order_acquire);
    }
    [[nodiscard]] Timing Times() const;

private:
    using Note = std::variant<Observation, Announcement, ComputeCandidate, Correction>;
    static constexpr size_t MAX_NOTES = 65536;

    template <typename... Args>
    void Post(const Args&... args);

    mutable std::mutex mutex;
    std::vector<Note> notes;
    std::atomic<bool> waiting{};
    Timing timing;
};

}
