// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#include <boost/container/small_vector.hpp>

#include <fmt/format.h>

#include "common/game_presets.h"
#include "common/loading_signal.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "video_core/renderer_vulkan/nvn/nvn_debug.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_impl.h"

namespace Vulkan::Nvn {

namespace {
bool AllowLiveGplOptimization(u64 title_id, const Device& device) {
    if (title_id != Settings::MarioKartWorldProgramId ||
        (!device.IsNvidia() && device.GetDriverID() != VK_DRIVER_ID_AMD_PROPRIETARY)) {
        return true;
    }
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_NVN_GPL_OPTIMIZE");
        if (value && std::string_view{value} == "1") {
            return true;
        }
        LOG_INFO(Render_Vulkan, "[nvn] Mario Kart World: keeping fast-linked graphics pipelines "
                                "during play to avoid competing whole-pipeline builds");
        return false;
    }();
    return enabled;
}

}

bool PipelineCache::Impl::ShaderSet::QueriesMatch(const TextureOracle& oracle) const {
    for (const StageArtifact& stage : translated.stages) {
        if (!stage.record) {
            continue;
        }
        for (const TextureQuery& query : stage.record->queries) {
            if (!query.Matches(oracle.Query(query.stage, query.record))) {
                return false;
            }
        }
    }
    return true;
}

TranslationReads PipelineCache::Impl::ShaderSet::Reads() const {
    const auto& stages = translated.stages;
    const bool geometry = stages[STAGE_GEOMETRY].record != nullptr;
    return {
        .input_types = stages[STAGE_VERTEX].record ? stages[STAGE_VERTEX].record->input_types : 0U,
        .vertex_types = stages[STAGE_VERTEX].record ? stages[STAGE_VERTEX].types_read : 0U,
        .color_outputs = stages[STAGE_FRAGMENT].record ? stages[STAGE_FRAGMENT].types_read : 0U,
        .topology = geometry,
        .point_size = geometry || stages[STAGE_MESH].record != nullptr,
    };
}

bool PipelineCache::Impl::ShaderSet::StateMatches(const TranslationState& current) const {
    const auto reads = Reads();
    const auto wanted = VisibleState(current, reads);
    return std::ranges::any_of(states, [&](const TranslationState& state) {
        const auto known = VisibleState(state, reads);
        return std::memcmp(&known, &wanted, sizeof(known)) == 0;
    });
}

std::shared_ptr<PipelineCache::Impl::ShaderSet> PipelineCache::Impl::FindShaderSet(
    const TranslationKey& key, const TextureOracle& oracle) {
    std::scoped_lock lock{translation_mutex};
    const auto it = translations.find(key);
    if (it == translations.end()) {
        return nullptr;
    }
    for (const std::shared_ptr<ShaderSet>& set : it->second) {
        if (set->StateMatches(key.state) && set->QueriesMatch(oracle)) {
            if (!warming_thread &&
                std::ranges::none_of(set->states, [&](const TranslationState& state) {
                    return std::memcmp(&state, &key.state, sizeof(state)) == 0;
                })) {
                ++stat_sets_other_state;
            }
            return set;
        }
    }
    return nullptr;
}

void PipelineCache::Impl::NoteShaderSetMiss(const TranslationKey& key) {
    std::scoped_lock lock{translation_mutex};
    const auto it = translations.find(key);
    if (it == translations.end()) {
        ++stat_set_misses_new;
    } else if (std::ranges::any_of(it->second, [&](const std::shared_ptr<ShaderSet>& set) {
                   return set->StateMatches(key.state);
               })) {
        ++stat_set_misses_textures;
    } else {
        ++stat_set_misses_state;
    }
}

std::shared_ptr<PipelineCache::Impl::ShaderSet> PipelineCache::Impl::AddShaderSet(
    const TranslationKey& key, TranslateOutput translated) {
    auto set = std::make_shared<ShaderSet>();
    set->translated = std::move(translated);
    set->states.push_back(key.state);
    std::scoped_lock lock{translation_mutex};
    translations[key].push_back(set);
    return set;
}

PipelineCache::Impl::TranslationHold::TranslationHold(Impl& impl_, const TranslationKey& key_)
    : impl{impl_}, key{key_} {
    {
        std::scoped_lock registry{impl.translation_mutex};
        auto& slot = impl.translation_flights[key];
        if (!slot) {
            slot = std::make_shared<TranslationFlight>();
        }
        flight = slot;
        ++flight->users;
    }
    lock = std::unique_lock{flight->mutex, std::try_to_lock};
    if (!lock.owns_lock()) {
        const auto start = std::chrono::steady_clock::now();
        lock.lock();
        if (!warming_thread) {
            auto& activity = impl.warmup_activity;
            const u64 ns = NanosecondsSince(start);
            ++activity.hold_waits;
            activity.hold_wait_ns += ns;
            RaiseTo(activity.hold_wait_longest_ns, ns);
        }
    }
}

PipelineCache::Impl::TranslationHold::~TranslationHold() {
    lock.unlock();
    std::scoped_lock registry{impl.translation_mutex};
    if (--flight->users == 0) {
        impl.translation_flights.erase(key);
    }
}

void PipelineCache::Impl::CreateShaderSetObjects(
    ShaderSet& set, const std::shared_ptr<const SharedPipelineLayout>& layout) {
    std::call_once(set.created, [&] {
        for (const StageArtifact& stage : set.translated.stages) {
            if (!stage.record) {
                continue;
            }
            const auto& words = stage.record->spirv;
            const size_t size = words.size() * sizeof(u32);
            const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(words.data()), size);
            auto& shared = set.modules[stage.record->stage];
            {
                std::scoped_lock lock{translation_mutex};
                const auto [first, last] = shader_modules.equal_range(hash);
                const auto it = std::find_if(first, last, [&](const auto& item) {
                    return item.second->source->spirv == words;
                });
                if (it != last) {
                    shared = it->second;
                    ++stat_gpl_modules_reused;
                } else {
                    shared = std::make_shared<SharedModule>();
                    shared->source = stage.record;
                    shader_modules.emplace(hash, shared);
                }
            }
            std::call_once(shared->created, [&] {
                shared->module = device.GetLogical().CreateShaderModule({
                    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                    .codeSize = size,
                    .pCode = words.data(),
                });
            });
        }
        set.layout = layout;
        set.objects_ready.store(true, std::memory_order_release);
    });
}

bool PipelineCache::Impl::MayOptimize(std::chrono::steady_clock::time_point requested) const {
    constexpr std::chrono::seconds LONGEST_HOLD{60};
    constexpr float BUSY_GPU = 0.6f;
    if (Common::Loading::GpuLoad() < BUSY_GPU && MayWarmPrograms() && warmup_ready.load() &&
        warmup_backlog.load() != 0 && WarmWorkerLimit() != 0 &&
        std::chrono::steady_clock::now() - requested < LONGEST_HOLD) {
        return false;
    }
    return async_outstanding == 0 &&
           (Common::Loading::Active() ||
            (optimizing == 0 && std::chrono::steady_clock::now() >= optimize_resume));
}

void PipelineCache::Impl::QueueOptimize(std::shared_ptr<GraphicsPipeline> linked,
                                        std::shared_ptr<ShaderSet> shaders,
                                        const GraphicsFixedState& state,
                                        const RenderPassKey& targets) {
    if (!optimize_workers || !AllowLiveGplOptimization(options.title_id, device)) {
        return;
    }
    {
        std::scoped_lock lock{gpl_mutex};
        ++gpl_outstanding;
    }
    optimize_workers->QueueWork([this, pipeline = std::move(linked), set = std::move(shaders),
                                 state, targets,
                                 requested = std::chrono::steady_clock::now()] {
        {
            std::unique_lock lock{async_mutex};
            while (!stopping.load() && !MayOptimize(requested)) {
                async_cv.wait_for(lock, std::chrono::milliseconds{20});
            }
            ++optimizing;
        }
        const auto began = std::chrono::steady_clock::now();
        if (!stopping.load()) {
            const auto start = std::chrono::steady_clock::now();
            try {
                boost::container::small_vector<VkPipelineShaderStageCreateInfo,
                                               GRAPHICS_STAGE_COUNT>
                    stage_infos;
                bool has_tessellation = false;
                for (const u32 stage : PIPELINE_ORDER) {
                    if (!set->translated.stages[stage].record) {
                        continue;
                    }
                    has_tessellation |= stage == STAGE_TESS_CONTROL || stage == STAGE_TESS_EVAL;
                    stage_infos.push_back({
                        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                        .pNext = nullptr,
                        .flags = 0,
                        .stage = VkStageOf(stage),
                        .module = *set->modules[stage]->module,
                        .pName = "main",
                        .pSpecializationInfo = nullptr,
                    });
                }
                std::vector<std::string> issues;
                GraphicsPipelineDescription description;
                DescribeGraphicsPipeline(
                    device,
                    GraphicsPipelineParams{
                        .state = &state,
                        .targets = &targets,
                        .render_pass = pipeline->render_pass,
                        .layout = pipeline->layout,
                        .stages = stage_infos,
                        .viewport_count = pipeline->viewport_count,
                        .attributes_read = pipeline->attributes_read,
                        .color_outputs_written = pipeline->color_outputs_written,
                        .has_tessellation = has_tessellation,
                        .mesh = pipeline->mesh,
                        .vertex_input = vertex_input_mode,
                        .dynamic_fixed = pipeline->dynamic_fixed,
                        .dynamic_blend = pipeline->dynamic_blend,
                        .dynamic_alpha_to_coverage = pipeline->dynamic_alpha_to_coverage,
                    },
                    description, issues);
                pipeline->optimized =
                    device.GetLogical().CreateGraphicsPipeline(description.ci, *vk_cache);
                pipeline->optimized_handle.store(*pipeline->optimized,
                                                 std::memory_order_release);
                ++stat_gpl_optimized;
                ++new_since_vk_write;
            } catch (const std::exception& e) {
                ++stat_gpl_optimize_failed;
                NoteIssue(fmt::format("pipeline: optimized compile of a fast-linked pipeline "
                                      "failed (the fast-linked one stays): {}",
                                      FirstLine(e.what())));
            }
            const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - start)
                                                .count());
            stat_gpl_optimize_ns += ns;
            if (ns > 50'000'000) {
                ++stat_gpl_optimize_slow;
            }
            RaiseTo(stat_optimize_delay_max_ns, NanosecondsSince(requested));
        }
        {
            constexpr std::chrono::steady_clock::duration LONGEST_REST =
                std::chrono::milliseconds{100};
            std::scoped_lock lock{async_mutex};
            --optimizing;
            const auto now = std::chrono::steady_clock::now();
            optimize_resume = now + (std::min)(now - began, LONGEST_REST);
        }
        {
            std::scoped_lock lock{gpl_mutex};
            --gpl_outstanding;
        }
        gpl_cv.notify_all();
    });
}

void PipelineCache::Impl::DeferOptimize(std::shared_ptr<GraphicsPipeline> pipeline,
                                        std::shared_ptr<ShaderSet> set,
                                        const GraphicsFixedState& state,
                                        const RenderPassKey& targets) {
    if (!optimize_workers || !pipeline || !AllowLiveGplOptimization(options.title_id, device)) {
        return;
    }
    std::scoped_lock lock{gpl_mutex};
    if (stopping.load()) {
        return;
    }
    pipeline->optimize_last_present.store(0, std::memory_order_relaxed);
    pipeline->optimize_present_count = 0;
    GraphicsPipeline* const key = pipeline.get();
    deferred_optimizes.emplace(
        key, DeferredOptimize{std::move(pipeline), std::move(set), state, targets});
    key->optimize_deferred.store(true, std::memory_order_release);
}

void PipelineCache::Impl::NoteGraphicsUsed(GraphicsPipeline& pipeline) {
    if (!pipeline.optimize_deferred.load(std::memory_order_acquire)) {
        return;
    }
    const u64 cur = present_counter.load(std::memory_order_relaxed);
    if (pipeline.optimize_last_present.load(std::memory_order_relaxed) == cur) {
        return;
    }
    std::optional<DeferredOptimize> ready;
    {
        std::scoped_lock lock{gpl_mutex};
        if (!pipeline.optimize_deferred.load(std::memory_order_relaxed) ||
            pipeline.optimize_last_present.load(std::memory_order_relaxed) == cur) {
            return;
        }
        pipeline.optimize_last_present.store(cur, std::memory_order_relaxed);
        if (++pipeline.optimize_present_count < options.gpl_optimize_after_presents) {
            return;
        }
        pipeline.optimize_deferred.store(false, std::memory_order_release);
        if (const auto it = deferred_optimizes.find(&pipeline); it != deferred_optimizes.end()) {
            ready = std::move(it->second);
            deferred_optimizes.erase(it);
        }
    }
    if (ready && !stopping.load()) {
        QueueOptimize(std::move(ready->pipeline), std::move(ready->set), ready->state,
                      ready->targets);
    }
}

std::shared_ptr<PipelineCache::Impl::ShaderSet> PipelineCache::Impl::FindShaderSetOf(
    const TranslationKey& key, const std::array<StageArtifact, GRAPHICS_STAGE_COUNT>& stages) {
    std::scoped_lock lock{translation_mutex};
    const auto it = translations.find(key);
    if (it == translations.end()) {
        return nullptr;
    }
    for (const std::shared_ptr<ShaderSet>& set : it->second) {
        bool same = true;
        for (u32 stage = 0; stage < GRAPHICS_STAGE_COUNT && same; ++stage) {
            const auto& have = set->translated.stages[stage].record;
            const auto& want = stages[stage].record;
            same = static_cast<bool>(have) == static_cast<bool>(want) &&
                   (!have || have->id == want->id);
        }
        if (same) {
            if (!set->StateMatches(key.state)) {
                set->states.push_back(key.state);
            }
            return set;
        }
    }
    return nullptr;
}

std::shared_ptr<PipelineCache::Impl::ShaderSet> PipelineCache::Impl::SavedShaderSet(
    const TranslationKey& key, const std::array<StageArtifact, GRAPHICS_STAGE_COUNT>& artifacts) {
    const TranslationHold hold{*this, key};
    if (auto set = FindShaderSetOf(key, artifacts)) {
        return set;
    }
    TranslateOutput translated;
    translated.stages = artifacts;
    return AddShaderSet(key, std::move(translated));
}

void PipelineCache::Impl::WarmShaderParts(
    const Disk::GraphicsPipelineRecord& record,
    const std::array<StageArtifact, GRAPHICS_STAGE_COUNT>& artifacts, const TranslationKey& key) {
    const auto set = SavedShaderSet(key, artifacts);
    std::array<const StageArtifact*, GRAPHICS_STAGE_COUNT> stages{};
    for (u32 stage = 0; stage < GRAPHICS_STAGE_COUNT; ++stage) {
        if (set->translated.stages[stage].record) {
            stages[stage] = &set->translated.stages[stage];
        }
    }
    AssembleGraphics(record.state, record.targets, stages, set, Assembly::WarmParts);
}

void PipelineCache::Impl::QueueWarmShaderParts(
    const std::vector<Disk::GraphicsPipelineRecord>& records,
    const std::unordered_map<Disk::ContentId, StageArtifact, Disk::ContentIdHash>& shaders) {
    if (stat_gpl_fast_links.load(std::memory_order_relaxed) == 0 ||
        !AllowSpeculativeLibraryWarmup(options.title_id, device)) {
        return;
    }
    constexpr size_t WARM_JOBS = 4;
    struct Item {
        Disk::GraphicsPipelineRecord record;
        std::array<StageArtifact, GRAPHICS_STAGE_COUNT> artifacts;
        TranslationKey key;
    };
    std::array<std::vector<Item>, WARM_JOBS> jobs;
    std::unordered_set<std::string> seen;
    size_t count = 0;
    for (auto it = records.rbegin(); it != records.rend() && count < MAX_WARMED_SHADER_SETS;
         ++it) {
        Item item;
        bool complete = true;
        std::string identity;
        for (u32 stage = 0; stage < GRAPHICS_STAGE_COUNT; ++stage) {
            if (it->shaders[stage].IsZero()) {
                continue;
            }
            const auto found = shaders.find(it->shaders[stage]);
            if (found == shaders.end() || found->second.record->stage != stage) {
                complete = false;
                break;
            }
            item.artifacts[stage] = found->second;
            item.key.hashes[stage] = found->second.record->program_hash;
            identity.append(reinterpret_cast<const char*>(&it->shaders[stage]),
                            sizeof(it->shaders[stage]));
        }
        if (!complete) {
            continue;
        }
        item.record = *it;
        item.key.state = MakeTranslationState(it->state, it->targets, vertex_input_mode,
                                              must_emulate_scaled_formats);
        item.key.try_switch_hash = TrySwitchesHash();
        item.key.Finalize();
        identity.append(reinterpret_cast<const char*>(&item.key.hash), sizeof(item.key.hash));
        if (!seen.insert(std::move(identity)).second) {
            continue;
        }
        jobs[count % WARM_JOBS].push_back(std::move(item));
        ++count;
    }
    for (std::vector<Item>& items : jobs) {
        if (items.empty()) {
            continue;
        }
        {
            std::scoped_lock lock{gpl_mutex};
            ++gpl_outstanding;
        }
        workers->QueueWork([this, batch = std::move(items)] {
            for (const Item& item : batch) {
                if (stopping.load()) {
                    break;
                }
                try {
                    WarmShaderParts(item.record, item.artifacts, item.key);
                } catch (const std::exception& e) {
                    NoteIssue(fmt::format("pipeline: warming shader parts failed: {}",
                                          FirstLine(e.what())));
                }
            }
            {
                std::scoped_lock lock{gpl_mutex};
                --gpl_outstanding;
            }
            gpl_cv.notify_all();
        });
    }
}

}
