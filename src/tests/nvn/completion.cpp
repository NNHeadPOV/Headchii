// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <functional>
#include <memory>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"

TEST_CASE("VTX shutdown retains submitted uploads across timeline timeouts", "[nvn][vtx]") {
    using namespace Vulkan::Nvn;
    NvnTest::HeadlessVulkan vulkan;
    auto context = std::make_unique<Context::Impl>(*vulkan.device, vulkan.submit_mutex, nullptr,
                                                   ContextOptions{.report_device_loss = false});
    auto flight = std::make_shared<InFlight>();
    flight->seq = 1;
    flight->staging.push_back(context->AcquireStaging(Context::Impl::STAGING_CHUNK));
    context->inflight.push_back(flight);
    context->MarkSubmitted(*flight, *context->GetQueue(0).timeline, 1);
    context->stopping = true;

    VkResult terminal{};
    SECTION("the timeline signals") {
        terminal = VK_SUCCESS;
    }
    SECTION("the wait reports device loss") {
        terminal = VK_ERROR_DEVICE_LOST;
    }
    SECTION("another worker reports device loss during the wait") {
        terminal = VK_TIMEOUT;
    }

    auto& dispatch = const_cast<Vulkan::vk::DeviceDispatch&>(context->dld);
    const auto wait = dispatch.vkWaitSemaphores;
    static thread_local std::function<VkResult()> poll;
    SCOPE_EXIT {
        dispatch.vkWaitSemaphores = wait;
        poll = {};
    };
    unsigned waits{};
    const auto retry = GENERATE(VK_TIMEOUT, VK_ERROR_OUT_OF_HOST_MEMORY,
                                VK_ERROR_OUT_OF_DEVICE_MEMORY);
    poll = [&] {
        CHECK_FALSE(flight->staging.empty());
        CHECK(context->completed_seq.load() == 0);
        if (++waits == 1) {
            return VK_TIMEOUT;
        }
        if (waits == 2) {
            return retry;
        }
        if (terminal == VK_TIMEOUT) {
            context->NoteDeviceLost("queue submit");
            return waits == 3 ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
        }
        return terminal;
    };
    dispatch.vkWaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo*, u64) { return poll(); };
    context->CompleteMain();

    CHECK(waits == 3);
    CHECK(context->device_lost.load() == (terminal != VK_SUCCESS));
    CHECK(flight->staging.empty());
    CHECK(static_cast<bool>(context->staging_cache.front()) == (terminal == VK_SUCCESS));
    CHECK(context->completed_seq.load() == flight->seq);
    CHECK(context->inflight.empty());
}

TEST_CASE("VTX failed submits retain earlier segments until the timeline catches up",
          "[nvn][vtx]") {
    using namespace Vulkan::Nvn;
    NvnTest::HeadlessVulkan vulkan;
    Context::Impl context{*vulkan.device, vulkan.submit_mutex, nullptr,
                          ContextOptions{.report_device_loss = false}};
    auto& dispatch = const_cast<Vulkan::vk::DeviceDispatch&>(context.dld);
    const auto wait = dispatch.vkWaitSemaphores;
    const auto counter = dispatch.vkGetSemaphoreCounterValue;
    SCOPE_EXIT {
        dispatch.vkWaitSemaphores = wait;
        dispatch.vkGetSemaphoreCounterValue = counter;
    };
    InFlight flight{};
    flight.seq = 4;
    flight.gpu_submitted_value = 3;
    Context::Impl::SubmitJob job;
    job.marks.push_back({&flight, *context.GetQueue(0).timeline, 4});
    static thread_local unsigned attempts;
    attempts = 0;
    dispatch.vkWaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo* info, u64) {
        CHECK(info->pValues[0] == 3);
        return ++attempts == 1 ? VK_TIMEOUT : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    dispatch.vkGetSemaphoreCounterValue = [](VkDevice, VkSemaphore, u64* value) {
        *value = attempts < 3 ? 2 : 3;
        return VK_SUCCESS;
    };
    context.FailSubmitJob(job);
    CHECK(attempts == 3);
    CHECK(flight.submitted);
    CHECK(flight.semaphore == VK_NULL_HANDLE);
    CHECK_FALSE(context.device_lost.load());
}

TEST_CASE("VTX fence and shutdown waits require completion before releasing resources",
          "[nvn][vtx]") {
    using namespace Vulkan::Nvn;
    NvnTest::HeadlessVulkan vulkan;
    auto context = std::make_unique<Context::Impl>(*vulkan.device, vulkan.submit_mutex, nullptr,
                                                   ContextOptions{.report_device_loss = false});
    auto& dispatch = const_cast<Vulkan::vk::DeviceDispatch&>(context->dld);
    static thread_local PFN_vkWaitForFences wait;
    static thread_local PFN_vkDeviceWaitIdle idle;
    static thread_local PFN_vkQueueSubmit submit;
    static thread_local unsigned idle_calls;
    idle_calls = 0;
    wait = dispatch.vkWaitForFences;
    idle = dispatch.vkDeviceWaitIdle;
    submit = dispatch.vkQueueSubmit;
    const auto bind = dispatch.vkQueueBindSparse;
    SCOPE_EXIT {
        dispatch.vkWaitForFences = wait;
        dispatch.vkDeviceWaitIdle = idle;
        dispatch.vkQueueBindSparse = bind;
    };
    dispatch.vkDeviceWaitIdle = [](VkDevice device) {
        return ++idle_calls == 1 ? VK_ERROR_OUT_OF_HOST_MEMORY : idle(device);
    };
    dispatch.vkWaitForFences = [](VkDevice device, u32 count, const VkFence* fences,
                                  VkBool32 all, u64 timeout) {
        const auto result = wait(device, count, fences, all, timeout);
        return result == VK_SUCCESS ? VK_ERROR_OUT_OF_DEVICE_MEMORY : result;
    };
    SECTION("immediate work") {
        CHECK_NOTHROW(context->ImmediateSubmit([](Vulkan::vk::CommandBuffer) {}));
    }
    SECTION("synchronous sparse bind") {
        dispatch.vkQueueBindSparse = [](VkQueue queue, u32, const VkBindSparseInfo*, VkFence fence) {
            return submit(queue, 0, nullptr, fence);
        };
        bool queued{};
        CHECK(context->SubmitSparseBind({.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO}, nullptr,
                                        {}, 0, queued) == VK_SUCCESS);
        CHECK_FALSE(queued);
    }
    SECTION("shutdown with no timeline to wait on") {
        context.reset();
        CHECK(idle_calls == 2);
    }
}
