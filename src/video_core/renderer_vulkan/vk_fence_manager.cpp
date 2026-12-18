// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>

#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_submit_telemetry.h"
#include "video_core/gpu_split.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_fence_manager.h"
#include "video_core/renderer_vulkan/vk_query_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

InnerFence::InnerFence(Scheduler& scheduler_, bool is_stubbed_)
    : FenceBase{is_stubbed_}, scheduler{scheduler_} {}

InnerFence::~InnerFence() = default;

void InnerFence::Queue() {
    if (is_stubbed) {
        return;
    }
    // Get the current tick so we can wait for it
    wait_tick = scheduler.CurrentTick();
    if (!scheduler.DeferFlush()) {
        scheduler.Flush();
    }
}

bool InnerFence::IsSignaled() const {
    if (is_stubbed) {
        return true;
    }
    return scheduler.IsFree(wait_tick);
}

void InnerFence::Wait() {
    if (is_stubbed) {
        return;
    }
    // A deferred fence flush (Scheduler::DeferFlush) may not be submitted yet. Only the
    // split's back may submit; other threads (the fencing thread) ask it to and wait. If the back
    // has stopped, nothing else uses the scheduler and Wait below submits it.
    if (!scheduler.IsSubmitted(wait_tick) && VideoCommon::GpuSplit::Get().Active() &&
        !VideoCommon::GpuSplit::OnBackThread() && scheduler.WaitSubmitted(wait_tick)) {
        scheduler.GetMasterSemaphore().Wait(wait_tick);
        return;
    }
    scheduler.Wait(wait_tick);
}

FenceManager::FenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_,
                           TextureCache& texture_cache_, BufferCache& buffer_cache_,
                           QueryCache& query_cache_, const Device& device_, Scheduler& scheduler_)
    : GenericFenceManager{rasterizer_, gpu_, texture_cache_, buffer_cache_, query_cache_},
      scheduler{scheduler_} {}

FenceManager::~FenceManager() {
    StopFenceThread();
}

Fence FenceManager::CreateFence(bool is_stubbed) {
    return std::make_shared<InnerFence>(scheduler, is_stubbed);
}

void FenceManager::NoteFenceTelemetry(u8 committed_flushes, bool should_flush, bool delay_fence) {
    if (!SubmitTelemetry::Enabled()) {
        return;
    }
    using SC = SubmitTelemetry::SubmitClass;
    SC cls = SC::Other;
    if (delay_fence) {
        cls = SC::DelayedFence;
    } else if ((committed_flushes & 2U) != 0) { // FenceManager::BufferFlushes
        cls = SC::BufDl;
    } else if ((committed_flushes & 1U) != 0) { // FenceManager::TextureFlushes
        cls = SC::TexDl;
    } else if (should_flush) {
        cls = SC::QueryUnsynced;
    }
    SubmitTelemetry::SetPendingFenceClass(cls);
}

void FenceManager::QueueFence(Fence& fence) {
    fence->Queue();
}

bool FenceManager::IsFenceSignaled(Fence& fence) const {
    return fence->IsSignaled();
}

void FenceManager::WaitFence(Fence& fence) {
    const bool telemetry = SubmitTelemetry::Enabled() && !fence->IsStubbed();
    if (telemetry) [[unlikely]] {
        SubmitTelemetry::Get().OnFenceWaiter(fence->TelemetryTick(), SubmitTelemetry::NowNs());
    }
    fence->Wait();
    if (telemetry) [[unlikely]] {
        SubmitTelemetry::Get().OnFenceReleased(fence->TelemetryTick());
    }
}

void FenceManager::SubmitDeferredWork() {
    // Only the split's back defers (Scheduler::DeferFlush) and submits.
    if (VideoCommon::GpuSplit::OnBackThread()) {
        scheduler.FlushDeferred();
    }
}

} // namespace Vulkan
