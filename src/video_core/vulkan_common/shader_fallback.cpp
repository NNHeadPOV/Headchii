// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/cityhash.h"
#include "common/logging.h"
#include "video_core/vulkan_common/driver_allocator.h"
#include "video_core/vulkan_common/shader_fallback.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"

namespace Vulkan::vk::ShaderFallback {

namespace {
using Words = std::shared_ptr<const std::vector<u32>>;

struct Held {
    Words original;
    u32 modules{}; ///< Drivers may give equal modules one handle
};

struct State {
    std::mutex mutex;
    std::unordered_map<VkShaderModule, Held> held;
    Counts counts;
    u32 logged{};
};

/// Never destroyed: a module can be destroyed later than this file's statics.
State& GetState() {
    static State& state = *new State;
    return state;
}

int ForcedFailure() {
    static const int value = [] {
        const char* const text = std::getenv("HEADCHI_ROUTE_DIRECT_FAIL");
        const int read = text != nullptr && (text[0] == '1' || text[0] == '2') && text[1] == '\0'
                             ? text[0] - '0'
                             : 0;
        if (read != 0) {
            LOG_WARNING(Render_Vulkan,
                        "HEADCHI_ROUTE_DIRECT_FAIL={} (test): every {} is treated as refused by "
                        "the driver",
                        read, read == 1 ? "changed shader module" : "pipeline of a changed shader");
        }
        return read;
    }();
    return value;
}

/// A driver that refuses many programs does not fill the log: the first ones are written, the
/// report of HEADCHI_ROUTE_DIRECT has the counts.
constexpr u32 MostLogged = 32;

void Hold(VkShaderModule module, std::span<const u32> original) {
    auto words = std::make_shared<const std::vector<u32>>(original.begin(), original.end());
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    Held& held = state.held[module];
    if (held.modules == 0) {
        held.original = std::move(words);
        state.counts.held_bytes += original.size_bytes();
        state.counts.most_bytes = (std::max)(state.counts.most_bytes, state.counts.held_bytes);
    }
    ++held.modules;
    Detail::modules_held.fetch_add(1, std::memory_order_relaxed);
}

Words Find(VkShaderModule module) {
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    const auto it = state.held.find(module);
    return it != state.held.end() ? it->second.original : nullptr;
}

std::string Name(std::span<const u32> code) {
    return fmt::format("{:016x} ({} words)",
                       Common::CityHash64(reinterpret_cast<const char*>(code.data()),
                                          code.size_bytes()),
                       code.size());
}

VkShaderModuleCreateInfo ModuleInfo(std::span<const u32> code) {
    return {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = code.size_bytes(),
        .pCode = code.data(),
    };
}

/// Not a lost device (nothing can be built on it) and not VK_PIPELINE_COMPILE_REQUIRED (the caller
/// asked not to compile). VK_INCOMPLETE with a pipeline is accepted, as without this.
bool Refused(VkResult result, VkPipeline pipeline) {
    if (result == VK_ERROR_DEVICE_LOST || result == VK_PIPELINE_COMPILE_REQUIRED) {
        return false;
    }
    return result < 0 || pipeline == VK_NULL_HANDLE;
}

std::span<const VkPipelineShaderStageCreateInfo> Stages(const VkGraphicsPipelineCreateInfo& ci) {
    return {ci.pStages, ci.pStages != nullptr ? ci.stageCount : 0};
}

std::span<const VkPipelineShaderStageCreateInfo> Stages(const VkComputePipelineCreateInfo& ci) {
    return {&ci.stage, 1};
}

VkResult Create(VkDevice device, const DeviceDispatch& dld, VkPipelineCache cache,
                VkGraphicsPipelineCreateInfo ci,
                std::span<const VkPipelineShaderStageCreateInfo> stages, VkPipeline* pipeline) {
    ci.pStages = stages.data();
    const PipelineBuildMemory build_memory;
    return dld.vkCreateGraphicsPipelines(device, cache, 1, &ci, nullptr, pipeline);
}

VkResult Create(VkDevice device, const DeviceDispatch& dld, VkPipelineCache cache,
                VkComputePipelineCreateInfo ci,
                std::span<const VkPipelineShaderStageCreateInfo> stages, VkPipeline* pipeline) {
    ci.stage = stages.front();
    const PipelineBuildMemory build_memory;
    return dld.vkCreateComputePipelines(device, cache, 1, &ci, nullptr, pipeline);
}

template <typename CreateInfo>
VkResult Answer(VkDevice device, const DeviceDispatch& dld, VkPipelineCache cache,
                const CreateInfo& ci, VkResult result, VkPipeline& pipeline) {
    const bool refused = Refused(result, pipeline);
    const bool forced = !refused && ForcedFailure() == 2 && pipeline != VK_NULL_HANDLE;
    if (!refused && !forced) [[likely]] {
        return result;
    }
    const auto given = Stages(ci);
    std::vector<VkPipelineShaderStageCreateInfo> stages{given.begin(), given.end()};
    std::vector<ShaderModule> modules;
    std::string names;
    VkResult again = VK_SUCCESS;
    for (VkPipelineShaderStageCreateInfo& stage : stages) {
        const Words original = Find(stage.module);
        if (!original) {
            continue;
        }
        names += fmt::format("{}stage {:#x} {}", names.empty() ? "" : ", ",
                             static_cast<u32>(stage.stage), Name(*original));
        const VkShaderModuleCreateInfo module_ci = ModuleInfo(*original);
        VkShaderModule module = VK_NULL_HANDLE;
        again = dld.vkCreateShaderModule(device, &module_ci, nullptr, &module);
        if (again == VK_SUCCESS && module == VK_NULL_HANDLE) {
            again = VK_ERROR_UNKNOWN;
        }
        if (again != VK_SUCCESS) {
            break;
        }
        modules.emplace_back(module, device, dld);
        stage.module = module;
    }
    if (names.empty()) {
        return result; // No changed program in it
    }
    if (forced) {
        dld.vkDestroyPipeline(device, pipeline, nullptr);
        result = VK_ERROR_UNKNOWN;
    }
    pipeline = VK_NULL_HANDLE;
    if (again == VK_SUCCESS) {
        again = Create(device, dld, cache, ci, stages, &pipeline);
    }
    const bool built = again >= 0 && pipeline != VK_NULL_HANDLE;
    bool logged = false;
    {
        State& state = GetState();
        std::scoped_lock lock{state.mutex};
        ++state.counts.pipelines;
        state.counts.failed += built ? 0U : 1U;
        logged = state.logged < MostLogged;
        state.logged += logged ? 1U : 0U;
    }
    if (logged) {
        LOG_WARNING(Render_Vulkan,
                    "HEADCHI_ROUTE_DIRECT: the driver refused a pipeline with changed shaders "
                    "({}{}): {}; {}",
                    string_VkResult(result), forced ? ", forced" : "", names,
                    built ? std::string{"built with the original ones"}
                          : fmt::format("the original ones failed too ({})",
                                        string_VkResult(again)));
    }
    return again;
}
} // Anonymous namespace

Counts GetCounts() {
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    return state.counts;
}

ShaderModule CreateModule(const Device& device, std::span<const u32> changed,
                          std::span<const u32> original) {
    VkResult result = VK_ERROR_UNKNOWN;
    if (ForcedFailure() != 1) {
        try {
            ShaderModule module = device.CreateShaderModule(ModuleInfo(changed));
            if (module) {
                Hold(*module, original);
                return module;
            }
        } catch (const Exception& exception) {
            result = exception.GetResult();
            if (result == VK_ERROR_DEVICE_LOST) {
                throw;
            }
        }
    }
    bool logged = false;
    {
        State& state = GetState();
        std::scoped_lock lock{state.mutex};
        ++state.counts.modules;
        logged = state.logged < MostLogged;
        state.logged += logged ? 1U : 0U;
    }
    if (logged) {
        LOG_WARNING(Render_Vulkan,
                    "HEADCHI_ROUTE_DIRECT: the driver refused a changed shader module ({}): {}; "
                    "the original one is used",
                    string_VkResult(result), Name(original));
    }
    return device.CreateShaderModule(ModuleInfo(original));
}

void Forget(VkShaderModule module) noexcept {
    State& state = GetState();
    Words freed; // After the lock
    std::scoped_lock lock{state.mutex};
    const auto it = state.held.find(module);
    if (it == state.held.end()) {
        return;
    }
    Detail::modules_held.fetch_sub(1, std::memory_order_relaxed);
    if (--it->second.modules == 0) {
        freed = std::move(it->second.original);
        state.counts.held_bytes -= freed->size() * sizeof(u32);
        state.held.erase(it);
    }
}

VkResult Checked(VkDevice device, const DeviceDispatch& dld, VkPipelineCache cache,
                 const VkGraphicsPipelineCreateInfo& ci, VkResult result, VkPipeline& pipeline) {
    return Answer(device, dld, cache, ci, result, pipeline);
}

VkResult Checked(VkDevice device, const DeviceDispatch& dld, VkPipelineCache cache,
                 const VkComputePipelineCreateInfo& ci, VkResult result, VkPipeline& pipeline) {
    return Answer(device, dld, cache, ci, result, pipeline);
}

} // namespace Vulkan::vk::ShaderFallback
