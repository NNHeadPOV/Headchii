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
#include "video_core/renderer_vulkan/vk_submit_merge.h"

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
    if (SubmitMerge::Enabled()) [[unlikely]] {
        const auto meta = SubmitMerge::TakePendingFenceMeta();
        merge_is_delay_fence = meta.is_delay_fence;
        SubmitMerge::Get().OnFenceQueued(meta.cls);
        if (!scheduler.DeferFenceFlush(meta.cls, meta.is_readback, meta.is_delay_fence)) {
            scheduler.Flush();
        }
        return;
    }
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
    if (SubmitMerge::Enabled() && !VideoCommon::GpuSplit::OnBackThread()) {
        if (!scheduler.IsSubmitted(wait_tick)) {
            const auto* const stop_token = scheduler.FenceStopToken();
            if (merge_is_delay_fence || stop_token == nullptr || scheduler.HasActiveWaiters() ||
                !scheduler.WaitTickSubmittedPassive(wait_tick, *stop_token)) {
                if (!scheduler.WaitSubmitted(wait_tick)) [[unlikely]] {
                    // The final recording owner flushes before it hands off ownership. Even if
                    // that invariant fails, this worker must neither record nor release early.
                    SubmitMerge::Get().OnOrderViolation("unsubmitted fence after split stop",
                                                        wait_tick, scheduler.CurrentTick());
                }
            }
        }
        scheduler.GetMasterSemaphore().Wait(wait_tick);
        return;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    if (!scheduler.IsSubmitted(wait_tick) && !VideoCommon::GpuSplit::OnBackThread() &&
        split.Active() && scheduler.WaitSubmitted(wait_tick)) {
        scheduler.GetMasterSemaphore().Wait(wait_tick);
        return;
    }
    scheduler.Wait(wait_tick);
}

FenceManager::FenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_,
                           TextureCache& texture_cache_, BufferCache& buffer_cache_,
                           QueryCache& query_cache_, const Device& device_, Scheduler& scheduler_)
    : GenericFenceManager{rasterizer_, gpu_, texture_cache_, buffer_cache_, query_cache_,
                          SubmitMerge::Enabled()},
      scheduler{scheduler_} {
    if (SubmitMerge::Enabled()) {
        fence_stop_token = FenceThreadStopToken();
        scheduler.SetFenceStopToken(&fence_stop_token);
    }
}

FenceManager::~FenceManager() {
    StopFenceThread();
    if (SubmitMerge::Enabled()) {
        scheduler.SetFenceStopToken(nullptr);
    }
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

void FenceManager::SetNextFenceMeta(const FenceMeta& meta) {
    using MC = SubmitMerge::MergeClass;
    MC cls = MC::Other;
    if (meta.delay_fence) {
        cls = MC::DelayedFence;
    } else if ((meta.committed_flushes & 2U) != 0) { // FenceManager::BufferFlushes
        cls = meta.is_readback ? MC::BufDlReadBack : MC::BufDlOther;
    } else if ((meta.committed_flushes & 1U) != 0) { // FenceManager::TextureFlushes
        cls = MC::TexDl;
    } else if (meta.has_query_flush) {
        cls = MC::QueryUnsynced;
    }
    SubmitMerge::SetPendingFenceMeta(cls, meta.is_readback, meta.delay_fence);
}

void FenceManager::VerifyFenceWork(const char* check, u64 expected, u64 actual) {
    if (expected != actual) [[unlikely]] {
        SubmitMerge::Get().OnOrderViolation(check, expected, actual);
    }
}

void FenceManager::NoteImmediateFenceCallback() {
    SubmitMerge::Get().OnImmediateCallback();
}

void FenceManager::NoteCheckedFenceCallback() {
    SubmitMerge::Get().OnCheckedCallback();
}

void FenceManager::VerifyFenceRelease(Fence& fence, u64 fence_id, u64 work_id) {
    SubmitMerge::Get().OnFenceVerified(fence->IsStubbed());
    VerifyFenceWork("fence release order", ++last_released_seq, fence_id);
    VerifyFenceWork("cache and query work fence", fence_id, work_id);
    if (!fence->IsStubbed()) {
        const u64 wt = fence->MergeWaitTick();
        if (!scheduler.IsSubmitted(wt)) [[unlikely]] {
            SubmitMerge::Get().OnOrderViolation("fence released before tick submitted", wt,
                                                scheduler.CurrentTick());
        }
        if (!scheduler.IsFree(wt)) [[unlikely]] {
            SubmitMerge::Get().OnOrderViolation("fence released before GPU completed tick", wt,
                                                scheduler.GetMasterSemaphore().KnownGpuTick());
        }
        if (wt < last_released_tick) [[unlikely]] {
            SubmitMerge::Get().OnOrderViolation("fence wait_tick went backwards",
                                                last_released_tick, wt);
        }
        last_released_tick = wt;
    }
}

} // namespace Vulkan
