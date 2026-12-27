// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "shader_recompiler/vtx/program_header.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_disk.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_library.h"
#include "video_core/renderer_vulkan/nvn/nvn_program_warmup.h"
#include "video_core/renderer_vulkan/nvn/nvn_recipe_schedule.h"

TEST_CASE("NVN warmup reports the first draw before or after a slow compile", "[nvn]") {
    using namespace Vulkan::Nvn;
    Detail::ProgramWarmup warmup;
    const auto code = std::make_shared<std::vector<u8>>(sizeof(VtxShader::ProgramHeader));
    GraphicsRequest request{};
    request.stages[STAGE_VERTEX] = {1, code.get(), code.get()};
    request.stages[STAGE_FRAGMENT] = {2, code.get(), code.get()};
    warmup.Enqueue(request.stages, code);
    const auto finished = Detail::ProgramWarmup::Clock::now();
    CHECK_FALSE(warmup.FinishSlow(request.stages, finished));
    CHECK(warmup.TakeSlowUses().empty());
    warmup.Observe(request);
    const auto uses = warmup.TakeSlowUses();
    REQUIRE(uses.size() == 1);
    CHECK(uses.front().geometry == 1);
    CHECK(uses.front().fragment == 2);
    CHECK(uses.front().after >= Detail::ProgramWarmup::Clock::duration::zero());
    CHECK(warmup.FinishSlow(request.stages, finished) == finished + uses.front().after);
}

TEST_CASE("NVN disk cache accepts compatible builds and rejects stale translations", "[nvn]") {
    namespace Disk = Vulkan::Nvn::Disk;
    Disk::Header header{
        .revision = "old",
        .translation_key = "epoch-A",
        .driver_version = 12,
        .profile_hash = 345,
    };
    auto image = Disk::EncodeHeader(header);
    const Disk::ComputePipelineRecord record{.shader = {1, 2}, .local_memory_size = 256};
    const auto frame = Disk::EncodeComputePipeline(record);
    image.insert(image.end(), frame.begin(), frame.end());

    header.revision = "new";
    Disk::Contents contents;
    const auto valid = Disk::Parse(image, header, contents);
    REQUIRE(valid.status == Disk::LoadStatus::Loaded);
    REQUIRE(contents.compute.size() == 1);
    CHECK(contents.compute.front().shader == record.shader);
    CHECK(contents.compute.front().local_memory_size == record.local_memory_size);

    SECTION("translation changed") {
        header.translation_key = "epoch-B";
    }
    SECTION("driver changed") {
        ++header.driver_version;
    }
    SECTION("device capabilities changed") {
        ++header.profile_hash;
    }
    Disk::Contents rejected;
    CHECK(Disk::Parse(image, header, rejected).status == Disk::LoadStatus::Rejected);
    CHECK(rejected.compute.empty());
}

TEST_CASE("GPL: a busy worker cannot delay caller-completed parts or retry a failure", "[nvn]") {
    using namespace std::chrono_literals;
    const bool fail = GENERATE(false, true);
    Common::ThreadWorker worker{1, "PartTest"};
    std::promise<void> blocked;
    std::promise<void> release;
    auto gate = release.get_future().share();
    worker.QueueWork([&] {
        blocked.set_value();
        gate.wait();
    });
    blocked.get_future().wait();
    std::array<std::atomic<u32>, 4> calls{};
    auto run = std::async(std::launch::async, [&] {
        static constexpr std::array<size_t, 4> missing{0, 1, 2, 3};
        Vulkan::Nvn::CompileLibraryParts(worker, missing, [&](size_t index) {
            ++calls[index];
            if (fail && index == 2) {
                throw std::runtime_error{"compile failed"};
            }
        });
    });
    const auto status = run.wait_for(2s);
    release.set_value();
    worker.WaitForRequests();
    CHECK(status == std::future_status::ready);
    if (fail) {
        CHECK_THROWS_AS(run.get(), std::runtime_error);
    } else {
        run.get();
    }
    for (const auto& count : calls) {
        CHECK(count.load() == 1);
    }
}

TEST_CASE("GPL: the vertex input part of a mesh pipeline has valid vertex input state", "[nvn]") {
    VkGraphicsPipelineCreateInfo mesh_ci{};
    mesh_ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    const auto library = [](VkGraphicsPipelineLibraryFlagsEXT flags) {
        return VkGraphicsPipelineLibraryCreateInfoEXT{
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
            .pNext = nullptr,
            .flags = flags,
        };
    };
    const auto vertex_input_library =
        library(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
    const VkGraphicsPipelineCreateInfo part =
        Vulkan::Nvn::MakeLibraryPartCreateInfo(mesh_ci, vertex_input_library, {});
    REQUIRE(part.pVertexInputState != nullptr);
    REQUIRE(part.pInputAssemblyState != nullptr);
    CHECK(part.pVertexInputState->vertexBindingDescriptionCount == 0);
    CHECK(part.pVertexInputState->vertexAttributeDescriptionCount == 0);
    CHECK(part.pInputAssemblyState->primitiveRestartEnable == VK_FALSE);
    CHECK(part.stageCount == 0);
    CHECK(part.layout == VK_NULL_HANDLE);
    CHECK((part.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) != 0);

    for (const VkGraphicsPipelineLibraryFlagsEXT flags :
         {VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
          VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
          VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT}) {
        const auto other_library = library(flags);
        const VkGraphicsPipelineCreateInfo other =
            Vulkan::Nvn::MakeLibraryPartCreateInfo(mesh_ci, other_library, {});
        CHECK(other.pVertexInputState == nullptr);
        CHECK(other.pInputAssemblyState == nullptr);
    }

    const VkPipelineVertexInputStateCreateInfo vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo input_assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST};
    VkGraphicsPipelineCreateInfo vertex_ci = mesh_ci;
    vertex_ci.pVertexInputState = &vertex_input;
    vertex_ci.pInputAssemblyState = &input_assembly;
    const VkGraphicsPipelineCreateInfo own =
        Vulkan::Nvn::MakeLibraryPartCreateInfo(vertex_ci, vertex_input_library, {});
    CHECK(own.pVertexInputState == &vertex_input);
    CHECK(own.pInputAssemblyState == &input_assembly);
}

TEST_CASE("Recorded pipelines of the programs a game has loaded are prepared first",
          "[nvn][pipeline-lookahead]") {
    using Vulkan::Nvn::Detail::RecipeSchedule;
    constexpr size_t COUNT = 100;
    std::vector<RecipeSchedule::Hashes> recipes(COUNT);
    for (size_t index = 0; index < COUNT; ++index) {
        recipes[index][Vulkan::Nvn::STAGE_VERTEX] = 1000 + index / 2;
        recipes[index][Vulkan::Nvn::STAGE_FRAGMENT] = 2000 + index;
    }
    RecipeSchedule schedule{recipes};
    CHECK(schedule.LoadedDone());

    schedule.OnProgramLoaded(1030, 0);
    CHECK(schedule.LoadedDone());
    schedule.OnProgramLoaded(2061, 0);
    CHECK_FALSE(schedule.LoadedDone());
    const auto urgent = schedule.Next();
    REQUIRE(urgent);
    CHECK(urgent->index == 61);
    CHECK(urgent->loaded);
    CHECK(schedule.LoadedDone());

    const auto other = schedule.Next();
    REQUIRE(other);
    CHECK(other->index == 0);
    CHECK_FALSE(other->loaded);
    schedule.OnProgramLoaded(1000, 0);
    schedule.OnProgramLoaded(2000, 0);
    schedule.OnProgramLoaded(2061, 0);
    CHECK(schedule.LoadedDone());

    std::set<size_t> seen{61, 0};
    for (const u64 hash : {1005, 2011, 2010, 1020, 2041, 2040}) {
        schedule.OnProgramLoaded(hash, hash % 1000 < 20 ? 1 : 2);
    }
    for (const size_t index : {40, 41, 10, 11}) {
        const auto pick = schedule.Next();
        REQUIRE(pick);
        CHECK(pick->loaded);
        CHECK(pick->index == index);
        seen.insert(index);
    }
    while (const auto pick = schedule.Next()) {
        CHECK_FALSE(pick->loaded);
        CHECK(seen.insert(pick->index).second);
    }
    CHECK(seen.size() == COUNT);
}
