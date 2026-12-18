// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "video_core/renderer_vulkan/vk_submit_telemetry.h"
#include "video_core/fence_manager.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_query_cache.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_submit_merge.h"

namespace Core {
class System;
}

namespace VideoCore {
class RasterizerInterface;
}

namespace Vulkan {

class Device;
class Scheduler;

class InnerFence : public VideoCommon::FenceBase {
public:
    explicit InnerFence(Scheduler& scheduler_, bool is_stubbed_);
    ~InnerFence();

    [[nodiscard]] u64 TelemetryTick() const noexcept {
        return wait_tick;
    }

    void Queue();

    bool IsSignaled() const;

    void Wait();

    [[nodiscard]] u64 MergeWaitTick() const noexcept {
        return wait_tick;
    }

private:
    Scheduler& scheduler;
    u64 wait_tick = 0;
    bool merge_is_delay_fence = false;
};
using Fence = std::shared_ptr<InnerFence>;

struct FenceManagerParams {
    using FenceType = Fence;
    using BufferCacheType = BufferCache;
    using TextureCacheType = TextureCache;
    using QueryCacheType = QueryCache;

    static constexpr bool HAS_ASYNC_CHECK = true;
};

using GenericFenceManager = VideoCommon::FenceManager<FenceManagerParams>;

class FenceManager final : public GenericFenceManager {
public:
    explicit FenceManager(VideoCore::RasterizerInterface& rasterizer, Tegra::GPU& gpu,
                          TextureCache& texture_cache, BufferCache& buffer_cache,
                          QueryCache& query_cache, const Device& device, Scheduler& scheduler);
    ~FenceManager() override;

protected:
    void NoteFenceTelemetry(u8 committed_flushes, bool should_flush, bool delay_fence) override;
    Fence CreateFence(bool is_stubbed) override;
    void QueueFence(Fence& fence) override;
    bool IsFenceSignaled(Fence& fence) const override;
    void WaitFence(Fence& fence) override;
    void SubmitDeferredWork() override;
    void SetNextFenceMeta(const FenceMeta& meta) override;
    void VerifyFenceRelease(Fence& fence, u64 fence_id, u64 work_id) override;
    void VerifyFenceWork(const char* check, u64 expected, u64 actual) override;
    void NoteCheckedFenceCallback() override;
    void NoteImmediateFenceCallback() override;

private:
    Scheduler& scheduler;
    std::stop_token fence_stop_token{};
    u64 last_released_seq{};
    u64 last_released_tick{};
};

} // namespace Vulkan
