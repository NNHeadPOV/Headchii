// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/renderer_vulkan/spirv_direct_routes.h"
#include "video_core/vulkan_common/shader_fallback.h"

// HEADCHI_ROUTE_DIRECT: a changed program the driver refuses is built from the untouched words. The
// driver here is a table of functions: it knows a program by its first word.

namespace {

using namespace Vulkan;
namespace Fallback = vk::ShaderFallback;

constexpr u32 Changed = 100; ///< + a number: that program after the change
constexpr u32 Original = 200;
constexpr u32 Plain = 300; ///< Never changed

template <typename Handle>
Handle ToHandle(std::uintptr_t value) {
    return (Handle)value; // A pointer or, on 32-bit hosts, a number
}

struct Driver {
    /// One pipeline creation: the first word of each stage's program.
    using Call = std::vector<u32>;

    std::map<VkShaderModule, std::vector<u32>> modules;
    std::map<VkShaderModule, u32> module_users;
    std::set<VkPipeline> pipelines;
    std::vector<Call> calls;
    std::vector<VkPipelineShaderStageCreateInfo> last_stages;
    VkPipelineCreateFlags last_flags{};
    std::set<u32> refused_modules;   ///< First words
    std::set<u32> refused_pipelines; ///< First words of any stage
    VkResult answer{VK_ERROR_UNKNOWN};
    bool pipeline_with_answer{}; ///< The refusal's code comes with a pipeline
    bool one_handle{};           ///< Equal programs get one module handle
    std::uintptr_t next{0x1000};
};
Driver* g_driver{};

VKAPI_ATTR VkResult VKAPI_CALL FakeCreateModule(VkDevice, const VkShaderModuleCreateInfo* ci,
                                                const VkAllocationCallbacks*,
                                                VkShaderModule* module) {
    Driver& driver = *g_driver;
    std::vector<u32> code(ci->pCode, ci->pCode + ci->codeSize / sizeof(u32));
    if (driver.refused_modules.contains(code[0])) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (driver.one_handle) {
        for (const auto& [handle, words] : driver.modules) {
            if (words == code) {
                ++driver.module_users[handle];
                *module = handle;
                return VK_SUCCESS;
            }
        }
    }
    *module = ToHandle<VkShaderModule>(driver.next += 0x10);
    driver.modules.emplace(*module, std::move(code));
    driver.module_users[*module] = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL FakeDestroyModule(VkDevice, VkShaderModule module,
                                             const VkAllocationCallbacks*) {
    if (--g_driver->module_users.at(module) == 0) {
        g_driver->module_users.erase(module);
        g_driver->modules.erase(module);
    }
}

VkResult Build(std::span<const VkPipelineShaderStageCreateInfo> stages, VkPipelineCreateFlags flags,
               VkPipeline* pipeline) {
    Driver& driver = *g_driver;
    Driver::Call call;
    bool refused = false;
    for (const auto& stage : stages) {
        call.push_back(driver.modules.at(stage.module)[0]); // Throws for a destroyed module
        refused = refused || driver.refused_pipelines.contains(call.back());
    }
    driver.calls.push_back(std::move(call));
    driver.last_stages.assign(stages.begin(), stages.end());
    driver.last_flags = flags;
    *pipeline = VK_NULL_HANDLE;
    if (refused && !driver.pipeline_with_answer) {
        return driver.answer;
    }
    *pipeline = ToHandle<VkPipeline>(driver.next += 0x10);
    driver.pipelines.insert(*pipeline);
    return refused ? driver.answer : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeCreateGraphics(VkDevice, VkPipelineCache, u32,
                                                  const VkGraphicsPipelineCreateInfo* ci,
                                                  const VkAllocationCallbacks*,
                                                  VkPipeline* pipeline) {
    return Build({ci->pStages, ci->stageCount}, ci->flags, pipeline);
}

VKAPI_ATTR VkResult VKAPI_CALL FakeCreateCompute(VkDevice, VkPipelineCache, u32,
                                                 const VkComputePipelineCreateInfo* ci,
                                                 const VkAllocationCallbacks*,
                                                 VkPipeline* pipeline) {
    return Build({&ci->stage, 1}, ci->flags, pipeline);
}

VKAPI_ATTR void VKAPI_CALL FakeDestroyPipeline(VkDevice, VkPipeline pipeline,
                                               const VkAllocationCallbacks*) {
    g_driver->pipelines.erase(pipeline);
}

VKAPI_ATTR void VKAPI_CALL FakeDestroyDevice(VkDevice, const VkAllocationCallbacks*) {}

vk::DeviceDispatch Functions() {
    vk::DeviceDispatch dld{};
    dld.vkCreateShaderModule = FakeCreateModule;
    dld.vkDestroyShaderModule = FakeDestroyModule;
    dld.vkCreateGraphicsPipelines = FakeCreateGraphics;
    dld.vkCreateComputePipelines = FakeCreateCompute;
    dld.vkDestroyPipeline = FakeDestroyPipeline;
    dld.vkDestroyDevice = FakeDestroyDevice;
    return dld;
}

struct Fixture {
    Driver driver;
    vk::DeviceDispatch dld{Functions()};
    vk::Device device{ToHandle<VkDevice>(0x10), dld};
    Fallback::Counts before{Fallback::GetCounts()};

    Fixture() {
        g_driver = &driver;
    }

    static std::vector<u32> Code(u32 first) {
        return {first, 1, 2, 3, 4, 5, 6, 7};
    }

    /// Program `number` as BuildShader hands it over: changed, with its untouched words.
    vk::ShaderModule Make(u32 number) const {
        return Fallback::CreateModule(device, Code(Changed + number), Code(Original + number));
    }

    vk::ShaderModule MakePlain() const {
        const std::vector<u32> code = Code(Plain);
        return device.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .codeSize = code.size() * sizeof(u32),
            .pCode = code.data(),
        });
    }

    static VkPipelineShaderStageCreateInfo Stage(VkShaderStageFlagBits stage,
                                                 const vk::ShaderModule& module,
                                                 const void* next = nullptr) {
        return {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = next,
            .flags = 0,
            .stage = stage,
            .module = *module,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        };
    }

    vk::Pipeline Compute(const vk::ShaderModule& module, const void* next = nullptr) const {
        return device.CreateComputePipeline({
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT,
            .stage = Stage(VK_SHADER_STAGE_COMPUTE_BIT, module, next),
            .layout = VK_NULL_HANDLE,
            .basePipelineHandle = VK_NULL_HANDLE,
            .basePipelineIndex = 0,
        });
    }

    vk::Pipeline Graphics(std::span<const VkPipelineShaderStageCreateInfo> stages) const {
        VkGraphicsPipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        ci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        ci.stageCount = static_cast<u32>(stages.size());
        ci.pStages = stages.empty() ? nullptr : stages.data();
        return device.CreateGraphicsPipeline(ci);
    }

    u64 Modules() const {
        return Fallback::GetCounts().modules - before.modules;
    }
    u64 Pipelines() const {
        return Fallback::GetCounts().pipelines - before.pipelines;
    }
    u64 Failed() const {
        return Fallback::GetCounts().failed - before.failed;
    }
    static u64 Bytes() {
        return Fallback::GetCounts().held_bytes;
    }
};

using Calls = std::vector<Driver::Call>;

} // Anonymous namespace

TEST_CASE("Shader fallback: an accepted program is built once and its words go with the module",
          "[video_core]") {
    Fixture f;
    REQUIRE(!Fallback::Holding());
    vk::ShaderModule module = f.Make(1);
    REQUIRE(Fallback::Holding());
    REQUIRE(Fixture::Bytes() == 8 * sizeof(u32));
    const vk::Pipeline pipeline = f.Compute(module);
    REQUIRE(bool(pipeline));
    REQUIRE(f.driver.calls == Calls{{Changed + 1}});
    // A second build of the same module (the optimized one) can still need them.
    REQUIRE(Fallback::Holding());
    module.reset();
    REQUIRE(!Fallback::Holding());
    REQUIRE(Fixture::Bytes() == 0);
    REQUIRE(f.Modules() == 0);
    REQUIRE(f.Pipelines() == 0);
}

TEST_CASE("Shader fallback: a refused module is made from the untouched words", "[video_core]") {
    Fixture f;
    f.driver.refused_modules = {Changed + 1};
    const vk::ShaderModule module = f.Make(1);
    REQUIRE(f.driver.modules.at(*module) == Fixture::Code(Original + 1));
    REQUIRE(!Fallback::Holding());
    REQUIRE(f.Modules() == 1);
    REQUIRE(bool(f.Compute(module)));
    REQUIRE(f.driver.calls == Calls{{Original + 1}});
}

TEST_CASE("Shader fallback: with both modules refused the error is the caller's", "[video_core]") {
    Fixture f;
    f.driver.refused_modules = {Changed + 1, Original + 1};
    REQUIRE_THROWS_AS(f.Make(1), vk::Exception);
    REQUIRE(!Fallback::Holding());
    REQUIRE(f.driver.modules.empty());
}

TEST_CASE("Shader fallback: a refused compute pipeline is built from the untouched program",
          "[video_core]") {
    Fixture f;
    f.driver.refused_pipelines = {Changed + 1};
    const vk::ShaderModule module = f.Make(1);
    const int chained{};
    const vk::Pipeline pipeline = f.Compute(module, &chained);
    REQUIRE(bool(pipeline));
    REQUIRE(f.driver.pipelines.contains(*pipeline));
    REQUIRE(f.driver.calls == Calls{{Changed + 1}, {Original + 1}});
    REQUIRE(f.driver.last_flags ==
            VkPipelineCreateFlags{VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT});
    REQUIRE(f.driver.last_stages[0].pNext == &chained);
    REQUIRE(f.driver.last_stages[0].stage == VK_SHADER_STAGE_COMPUTE_BIT);
    REQUIRE(std::string{f.driver.last_stages[0].pName} == "main");
    REQUIRE(f.driver.modules.size() == 1); // The untouched one was destroyed after the build
    REQUIRE(f.Pipelines() == 1);
    REQUIRE(f.Failed() == 0);
}

TEST_CASE("Shader fallback: a graphics pipeline keeps the stages that were not changed",
          "[video_core]") {
    const auto stages = GENERATE(
        std::array{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
                   VK_SHADER_STAGE_FRAGMENT_BIT},
        std::array{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
                   VK_SHADER_STAGE_FRAGMENT_BIT});
    Fixture f;
    f.driver.refused_pipelines = {Changed + 2};
    const vk::ShaderModule first = f.Make(1);
    const vk::ShaderModule plain = f.MakePlain();
    const vk::ShaderModule last = f.Make(2);
    const std::array infos{Fixture::Stage(stages[0], first), Fixture::Stage(stages[1], plain),
                           Fixture::Stage(stages[2], last)};
    const vk::Pipeline pipeline = f.Graphics(infos);
    REQUIRE(bool(pipeline));
    REQUIRE(f.driver.calls ==
            Calls{{Changed + 1, Plain, Changed + 2}, {Original + 1, Plain, Original + 2}});
    REQUIRE(f.driver.last_flags == VkPipelineCreateFlags{VK_PIPELINE_CREATE_LIBRARY_BIT_KHR});
    for (size_t i = 0; i < stages.size(); ++i) {
        REQUIRE(f.driver.last_stages[i].stage == stages[i]);
    }
    REQUIRE(f.driver.last_stages[1].module == *plain);
    REQUIRE(f.driver.modules.size() == 3);
}

TEST_CASE("Shader fallback: with both programs refused nothing is left behind", "[video_core]") {
    Fixture f;
    f.driver.refused_pipelines = {Changed + 1, Original + 1};
    const vk::ShaderModule module = f.Make(1);
    REQUIRE_THROWS_AS(f.Compute(module), vk::Exception);
    REQUIRE(f.driver.calls == Calls{{Changed + 1}, {Original + 1}});
    REQUIRE(f.driver.modules.size() == 1);
    REQUIRE(f.driver.pipelines.empty());
    REQUIRE(f.Failed() == 1);
}

TEST_CASE("Shader fallback: a pipeline without a changed program is not built twice",
          "[video_core]") {
    Fixture f;
    f.driver.refused_pipelines = {Plain};
    const vk::ShaderModule plain = f.MakePlain();
    REQUIRE_THROWS_AS(f.Compute(plain), vk::Exception);
    const vk::ShaderModule other = f.Make(1); // Another build's changed module is alive
    REQUIRE_THROWS_AS(f.Compute(plain), vk::Exception);
    REQUIRE(f.driver.calls == Calls{{Plain}, {Plain}});
    REQUIRE(f.Pipelines() == 0);
    REQUIRE(bool(f.Graphics({}))); // Linked libraries: no stage at all
}

TEST_CASE("Shader fallback: a lost device and a compile not asked for are not refusals",
          "[video_core]") {
    const VkResult answer = GENERATE(VK_ERROR_DEVICE_LOST, VK_PIPELINE_COMPILE_REQUIRED);
    Fixture f;
    f.driver.refused_pipelines = {Changed + 1};
    f.driver.answer = answer;
    const vk::ShaderModule module = f.Make(1);
    REQUIRE_THROWS_AS(f.Compute(module), vk::Exception);
    REQUIRE(f.driver.calls == Calls{{Changed + 1}});
}

TEST_CASE("Shader fallback: VK_INCOMPLETE counts by whether a pipeline came with it",
          "[video_core]") {
    const bool with_pipeline = GENERATE(false, true);
    Fixture f;
    f.driver.refused_pipelines = {Changed + 1};
    f.driver.answer = VK_INCOMPLETE;
    f.driver.pipeline_with_answer = with_pipeline;
    const vk::ShaderModule module = f.Make(1);
    const std::array infos{Fixture::Stage(VK_SHADER_STAGE_VERTEX_BIT, module)};
    REQUIRE(bool(f.Graphics(infos)));
    REQUIRE(f.driver.calls.size() == (with_pipeline ? 1U : 2U));
}

TEST_CASE("Shader fallback: one handle for equal modules holds the words until the last goes",
          "[video_core]") {
    Fixture f;
    f.driver.one_handle = true;
    f.driver.refused_pipelines = {Changed + 1};
    std::optional<vk::ShaderModule> first{f.Make(1)};
    const vk::ShaderModule second = f.Make(1);
    REQUIRE(**first == *second);
    first.reset();
    REQUIRE(bool(f.Compute(second)));
    REQUIRE(f.driver.calls == Calls{{Changed + 1}, {Original + 1}});
}

TEST_CASE("Direct routes: the stamp names the switch only when it is on", "[video_core]") {
    using namespace Vulkan::DirectRoutes;
    REQUIRE(Stamp(0) == 0);
    REQUIRE(StampText(Stamp(0)).empty()); // The stamp of the releases without the switch
    REQUIRE(Stamp(1) != Stamp(2));
    REQUIRE(StampText(Stamp(1)) == " route-direct 5");
    // The checkpoint is read with the stamp as its first line.
    REQUIRE(StampText(Stamp(2)).find('\n') == std::string::npos);
}
