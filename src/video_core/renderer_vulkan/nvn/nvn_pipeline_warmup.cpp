// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include "common/game_presets.h"
#include "common/loading_signal.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "video_core/renderer_vulkan/nvn/nvn_debug.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_impl.h"

namespace Vulkan::Nvn {

bool AllowSpeculativeLibraryWarmup(u64 title_id, const Device& device) {
    constexpr u64 LIMITED_VRAM = u64{8} << 30;
    return title_id != Settings::MarioKartWorldProgramId || !device.IsNvidia() ||
           device.GetMainHeapSize() > LIMITED_VRAM;
}

namespace {
struct WarmupChoiceTimes {
    std::atomic<u64> total_ns{};
    std::atomic<u64> longest_ns{};
};
WarmupChoiceTimes warmup_choice_times;

constexpr std::chrono::milliseconds SLOW_WARMUP{100};

s64 Milliseconds(std::chrono::steady_clock::duration time) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
}

void ReportFirstUses(std::mutex& mutex, Detail::ProgramWarmup& warmup,
                     Detail::ProgramWarmup::Inbox& inbox,
                     const Detail::ProgramWarmup::Activity& activity,
                     const GraphicsPipelineLibraryCache& libraries) {
    std::unique_lock lock{mutex, std::try_to_lock};
    if (!lock) {
        return;
    }
    inbox.Deliver(warmup);
    if (!warmup.TakeChanged()) {
        return;
    }
    const auto uses = warmup.Uses();
    const auto backlog = warmup.Backlog();
    const auto late_uses = warmup.TakeLateUses();
    const auto slow_uses = warmup.TakeSlowUses();
    lock.unlock();
    LOG_INFO(Render_Vulkan,
             "[nvn] first use of programs after creation: {} within 0.1 s, {} within 1 s, {} "
             "within 5 s, {} within 20 s, {} later, {} not announced; prepared with the same "
             "recipe {}, with an alternate {}, with another recipe {}, not prepared {} ({} of them "
             "within 1 s, {} later); prepared {} recipes and {} alternates, {} vertex type guesses corrected from the program; {} deleted before they were "
             "prepared; still to prepare: {} matched or new, {} guesses, {} alternates",
             uses.ages[0], uses.ages[1], uses.ages[2], uses.ages[3], uses.ages[4],
             uses.unannounced, uses.same_recipe, uses.alternate_recipe, uses.other_recipe,
             uses.unprepared, uses.unprepared_ages[0] + uses.unprepared_ages[1],
             uses.unprepared_ages[2] + uses.unprepared_ages[3] + uses.unprepared_ages[4],
             uses.recipes_prepared, uses.alternates_prepared, uses.corrected, uses.released, backlog.pending,
             backlog.guesses, backlog.alternates);
    for (const auto& late : late_uses) {
        LOG_INFO(Render_Vulkan,
                 "[nvn] program drawn before it was prepared: {:016x} {:016x}, {} ms after its "
                 "creation",
                 late.geometry, late.fragment, late.age_ms);
    }
    for (const auto& slow_use : slow_uses) {
        LOG_INFO(Render_Vulkan,
                 "[nvn] slow program {:016x} {:016x} first drawn {} ms after it was finished",
                 slow_use.geometry, slow_use.fragment, Milliseconds(slow_use.after));
    }
    constexpr u64 MS = 1'000'000;
    const auto parts = libraries.WaitsForWarmParts();
    const auto slow = libraries.SlowDrawParts();
    LOG_INFO(Render_Vulkan,
             "[nvn] program warmup: draws waited {} times, {} ms in total (longest {} ms) for a "
             "part in the warmup and {} times, {} ms (longest {} ms) for a translation in another "
             "thread; draws compiled {} parts of 2 ms or more themselves, {} ms (longest {} ms); the "
             "warmup workers stood back {} ms for live compiles and spent {} ms on translation and {} "
             "ms on pipeline parts",
             parts.count, parts.total_ns / MS, parts.longest_ns / MS, activity.hold_waits.load(),
             activity.hold_wait_ns.load() / MS, activity.hold_wait_longest_ns.load() / MS,
             slow.count, slow.total_ns / MS, slow.longest_ns / MS,
             activity.yielded_ns.load() / MS, activity.translate_ns.load() / MS,
             activity.build_ns.load() / MS);
    const auto notes = inbox.Times();
    LOG_INFO(Render_Vulkan,
             "[nvn] program warmup notes: {} left by draws and program creation, {} us in total "
             "(longest {} us); workers chose their next program in {} us in total (longest {} us)",
             notes.count, notes.total_ns / 1000, notes.longest_ns / 1000,
             warmup_choice_times.total_ns.load() / 1000,
             warmup_choice_times.longest_ns.load() / 1000);
}
}

void PipelineCache::Impl::OnPresent() {
    constexpr u64 REPORT_INTERVAL = 600;
    const u64 present = present_counter.fetch_add(1, std::memory_order_relaxed);
    if (warm_workers && present % REPORT_INTERVAL == REPORT_INTERVAL - 1) {
        ReportFirstUses(warmup_mutex, program_warmup, warmup_inbox, warmup_activity,
                        *library_cache);
        warmup_ready = true;
        LOG_INFO(Render_Vulkan,
                 "[nvn] compute compiles that joined one in flight: {}, waited {} us",
                 stat_compute_joined.load(), stat_compute_joined_ns.load() / 1000);
        const std::array<u64, 5> sets{
            stat_gpl_reused.load(),          stat_sets_other_state.load(),
            stat_set_misses_new.load(),      stat_set_misses_state.load(),
            stat_set_misses_textures.load(),
        };
        if (std::exchange(reported_sets, sets) != sets) {
            LOG_INFO(Render_Vulkan,
                     "[nvn] shader sets for draws: {} found translated ({} of them for a state that "
                     "differs only where the shaders do not look); translated by the draw: {} new "
                     "programs, {} for another state, {} for other textures",
                     sets[0], sets[1], sets[2], sets[3], sets[4]);
        }
    }
    QueueProgramWarmup();
}

void PipelineCache::Impl::ObserveProgram(const GraphicsRequest& request) {
    if (GplEnabled() && options.prefetch_graphics) {
        warmup_inbox.Observe(request);
        QueueProgramWarmup();
    }
}

bool PipelineCache::Impl::DrawPipelinesMissing() const {
    return async_outstanding.load() > movie_outstanding.load();
}

bool PipelineCache::Impl::WarmupMustYield() const {
    return stopping.load() || DrawPipelinesMissing() ||
           live_recipe_compiles.load() >= warm_limits.play;
}

size_t PipelineCache::Impl::WarmWorkerLimit() const {
    return warm_limits.ForFrame(Common::Loading::Active(), Common::Loading::LightFrames(),
                                stat_loaded.load() != 0 && stat_compiled.load() == 0);
}

bool PipelineCache::Impl::MayWarmPrograms() const {
    return warm_workers && options.prefetch_graphics &&
           (loader_done.load() || loaded_recipes_done.load()) && !stopping.load() &&
           AllowSpeculativeLibraryWarmup(options.title_id, device) && !ShaderLog::Enabled() &&
           Debug::Get().dump_spirv.empty();
}

bool PipelineCache::Impl::WarmComputePromptly(const StageProgram& program,
                                              const std::shared_ptr<const void>& owner) {
    if (!prompt_workers || !owner || !program.hash || !program.code || !program.control ||
        !MayWarmPrograms()) {
        return false;
    }
    {
        std::scoped_lock lock{gpl_mutex};
        if (prompt_seen.contains(program.hash)) {
            return true;
        }
        if (warmups_paused || prompt_running >= prompt_threads) {
            return false;
        }
        prompt_seen.insert(program.hash);
        ++prompt_running;
        ++gpl_outstanding;
    }
    const auto done = [this] {
        {
            std::scoped_lock lock{gpl_mutex};
            --prompt_running;
            --gpl_outstanding;
        }
        gpl_cv.notify_all();
    };
    try {
        prompt_workers->QueueWork(
            [this, done,
             work = ProgramWarmup::ComputeWork{program, owner, ProgramWarmup::Clock::now()}] {
                SCOPE_EXIT { done(); };
                if (stopping.load()) {
                    return;
                }
                try {
                    WarmCompute(work);
                } catch (const std::exception& e) {
                    LOG_DEBUG(Render_Vulkan, "[nvn] skipped compute warmup: {}", e.what());
                }
            });
    } catch (...) {
        done();
        throw;
    }
    return true;
}

void PipelineCache::Impl::QueueProgramWarmup() {
    if (!MayWarmPrograms()) {
        return;
    }
    {
        std::scoped_lock lock{gpl_mutex};
        if (warmups_paused || warming_programs >= WarmWorkerLimit() ||
            !(warmup_inbox.Waiting() || warmup_ready.load())) {
            return;
        }
        ++warming_programs;
        ++gpl_outstanding;
    }
    const auto done = [this] {
        {
            std::scoped_lock lock{gpl_mutex};
            --warming_programs;
            --gpl_outstanding;
        }
        gpl_cv.notify_all();
    };
    try {
        warm_workers->QueueWork([this, done] {
            SCOPE_EXIT { done(); };
            if (ShaderLog::Enabled() || !Debug::Get().dump_spirv.empty()) {
                return;
            }
            warming_thread = true;
            SCOPE_EXIT { warming_thread = false; };
            auto& activity = warmup_activity;
            while (!stopping.load()) {
                {
                    std::scoped_lock lock{gpl_mutex};
                    if (warming_programs > WarmWorkerLimit()) {
                        return;
                    }
                }
                if (WarmupMustYield()) {
                    const auto start = std::chrono::steady_clock::now();
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                    activity.yielded_ns += NanosecondsSince(start);
                    continue;
                }
                try {
                    std::optional<ProgramWarmup::ComputeWork> compute_work;
                    std::optional<ProgramWarmup::Work> work;
                    bool more = false;
                    {
                        std::scoped_lock lock{warmup_mutex};
                        const auto start = std::chrono::steady_clock::now();
                        warmup_inbox.Deliver(program_warmup);
                        compute_work = program_warmup.NextCompute();
                        if (!compute_work) {
                            work = program_warmup.Next();
                        }
                        const bool ready = program_warmup.Ready();
                        warmup_ready = ready;
                        const auto backlog = program_warmup.Backlog();
                        warmup_backlog = backlog.pending + backlog.guesses;
                        more = !compute_work && !work && (ready || warmup_inbox.Waiting());
                        const u64 ns = NanosecondsSince(start);
                        warmup_choice_times.total_ns += ns;
                        if (ns > warmup_choice_times.longest_ns.load()) {
                            warmup_choice_times.longest_ns = ns;
                        }
                    }
                    if (more) {
                        continue;
                    }
                    if (compute_work) {
                        WarmCompute(*compute_work);
                        continue;
                    }
                    if (!work) {
                        return;
                    }
                    const auto began = std::chrono::steady_clock::now();
                    const bool warmed = WarmProgram(*work);
                    const auto finished = std::chrono::steady_clock::now();
                    if (warmed && finished - began >= SLOW_WARMUP) {
                        std::optional<std::chrono::steady_clock::time_point> first_used;
                        {
                            std::scoped_lock lock{warmup_mutex};
                            first_used = program_warmup.FinishSlow(work->stages, finished);
                        }
                        const bool mesh = work->stages[STAGE_MESH].hash != 0;
                        LOG_INFO(Render_Vulkan,
                                 "[nvn] slow program {:016x} {:016x} prepared: started {} ms after "
                                 "its creation, took {} ms, {}",
                                 work->stages[mesh ? STAGE_MESH : STAGE_VERTEX].hash,
                                 work->stages[STAGE_FRAGMENT].hash,
                                 work->created ? Milliseconds(began - *work->created) : -1,
                                 Milliseconds(finished - began),
                                 first_used ? fmt::format("first drawn {} ms before it was finished",
                                                          Milliseconds(finished - *first_used))
                                            : std::string{"not drawn yet"});
                    }
                } catch (const std::exception& e) {
                    LOG_DEBUG(Render_Vulkan, "[nvn] skipped program warmup: {}", e.what());
                }
            }
        });
    } catch (...) {
        done();
        throw;
    }
}

void PipelineCache::Impl::WarmCompute(const ProgramWarmup::ComputeWork& work) {
    const StageProgram& program = work.program;
    const ComputeKey key{.hash = program.hash, .try_switch_hash = TrySwitchesHash()};
    {
        std::scoped_lock lock{pipeline_mutex};
        if (compute.contains(key) || pending_compute.contains(key)) {
            return;
        }
    }
    const VC::NvnEnvironmentOptions environment{};
    TranslateInput input;
    input.purpose = TranslateInput::Purpose::ProgramHint;
    input.oracle = &DEFAULT_ORACLE;
    input.environment = &environment;
    input.programs[STAGE_COMPUTE] = &program;
    TranslateOutput translated;
    if (!Translate(input, translated) || stopping.load()) {
        return;
    }
    const StageArtifact& stage = translated.stages[STAGE_COMPUTE];
    if (!AssembleCompute(stage, translated.compute_layout, false)) {
        return;
    }
    ++new_since_vk_write;
    ++stat_compute_warmed;
}

bool PipelineCache::Impl::WarmProgram(const ProgramWarmup::Work& work, bool may_correct) {
    const auto& [state, targets] = work.recipe;
    auto translation =
        MakeTranslationState(state, targets, vertex_input_mode, must_emulate_scaled_formats);
    if (vertex_input_mode == VertexInputMode::Dynamic && work.stages[STAGE_VERTEX].hash) {
        const auto vertex = GetLowered(work.stages[STAGE_VERTEX], STAGE_VERTEX).program;
        if (vertex && vertex->error.empty()) {
            for (u32 location = 0; location < MAX_VERTEX_ATTRIBUTES; ++location) {
                if ((vertex->attributes_read_mask & (1U << location)) == 0) {
                    translation.vertex_types[location] =
                        static_cast<u8>(VtxShader::AttributeType::Disabled);
                }
            }
        }
    }
    TranslateInput input;
    input.purpose = TranslateInput::Purpose::ProgramHint;
    input.oracle = &DEFAULT_ORACLE;
    input.translation = &translation;
    for (u32 stage = 0; stage < GRAPHICS_STAGE_COUNT; ++stage) {
        if (work.stages[stage].hash) {
            input.programs[stage] = &work.stages[stage];
        }
    }

    TranslationKey key;
    for (u32 stage = 0; stage < GRAPHICS_STAGE_COUNT; ++stage) {
        key.hashes[stage] = work.stages[stage].hash;
    }
    key.state = translation;
    key.try_switch_hash = TrySwitchesHash();
    key.Finalize();
    std::shared_ptr<ShaderSet> set;
    ProgramWarmup::Recipe corrected = work.recipe;
    InputUse use;
    bool wrong_guess = false;
    {
        const TranslationHold hold{*this, key};
        set = FindShaderSet(key, DEFAULT_ORACLE);
        if (!set) {
            TranslateOutput translated;
            const auto start = std::chrono::steady_clock::now();
            const bool translates = Translate(input, translated);
            warmup_activity.translate_ns += NanosecondsSince(start);
            if (!translates || stopping.load()) {
                return false;
            }
            use = translated.stages[STAGE_VERTEX].input_use;
            wrong_guess = may_correct && use.Correct(corrected.state.vertex_types);
            if (!wrong_guess) {
                set = AddShaderSet(key, std::move(translated));
                if (feed_missing_inputs && (use.integers & ~use.floats) != 0) {
                    warmup_inbox.Correct(work, work.recipe, use);
                }
            }
        }
    }
    if (wrong_guess) {
        warmup_inbox.Correct(work, corrected, use);
        return WarmProgram({work.stages, work.owner, corrected}, false);
    }
    std::array<const StageArtifact*, GRAPHICS_STAGE_COUNT> stages{};
    for (u32 stage = 0; stage < GRAPHICS_STAGE_COUNT; ++stage) {
        if (set->translated.stages[stage].record) {
            stages[stage] = &set->translated.stages[stage];
        }
    }
    const auto start = std::chrono::steady_clock::now();
    AssembleGraphics(state, targets, stages, set, Assembly::WarmParts);
    warmup_activity.build_ns += NanosecondsSince(start);
    return true;
}

void PipelineCache::Impl::PrepareProgram(const std::array<StageProgram, STAGE_COUNT>& stages,
                                         std::shared_ptr<const void> owner) {
    if (!prepare_workers || !owner || stopping.load(std::memory_order_relaxed)) {
        return;
    }
    if (GplEnabled() && options.prefetch_graphics) {
        warmup_inbox.Enqueue(stages, owner);
        QueueProgramWarmup();
    }
    constexpr size_t MAX_STAGES = 128;
    constexpr size_t MAX_BYTES = 8U << 20;
    size_t bytes = 0;
    for (const auto& stage : stages) {
        if (stage.code && stage.control) {
            bytes += stage.code->size() + stage.control->size();
        }
    }
    u32 mask = 0;
    {
        std::scoped_lock lock{lowered_mutex};
        if (preparation_stages >= MAX_STAGES || bytes > MAX_BYTES - preparation_bytes) {
            return;
        }
        for (u32 i = 0; i < stages.size(); ++i) {
            const auto& stage = stages[i];
            if (stage.hash && stage.code && stage.control && !lowered.contains(stage.hash)) {
                lowered.emplace(stage.hash, std::make_shared<Lowering>());
                mask |= 1U << i;
                if (preparation_stages + std::popcount(mask) == MAX_STAGES) {
                    break;
                }
            }
        }
        if (!mask) {
            return;
        }
        preparation_stages += std::popcount(mask);
        preparation_bytes += bytes;
    }
    {
        std::scoped_lock lock{gpl_mutex};
        ++gpl_outstanding;
    }
    const auto done = [this, mask, bytes] {
        {
            std::scoped_lock lock{lowered_mutex};
            preparation_stages -= std::popcount(mask);
            preparation_bytes -= bytes;
        }
        {
            std::scoped_lock lock{gpl_mutex};
            --gpl_outstanding;
        }
        gpl_cv.notify_all();
    };
    try {
        prepare_workers->QueueWork([this, stages, mask, done, keep_alive = std::move(owner)] {
            SCOPE_EXIT { done(); };
            try {
                for (u32 i = 0; i < stages.size() && !stopping.load(); ++i) {
                    if (mask & (1U << i)) {
                        (void)GetLowered(stages[i], i, true);
                    }
                }
            } catch (const std::exception& e) {
                LOG_WARNING(Render_Vulkan, "[nvn] background shader preparation failed: {}", e.what());
            }
        });
    } catch (...) {
        done();
        throw;
    }
}

}
