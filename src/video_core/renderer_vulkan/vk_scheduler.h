// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <unordered_map>
#include <queue>
#include <source_location>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"
#include "video_core/headchi_r_lean.h"
#include "common/dkb_frame_trace.h"
#include "common/frame_budget.h"
#include "common/logging.h"
#include "common/polyfill_thread.h"
#include "common/nx2_timeline.h"
#include "common/settings.h"
#include "video_core/fritchii_price.h"
#include "video_core/gpu_split.h"
#include "video_core/gpu_wait_site.h"
#include "video_core/renderer_vulkan/fragment_barrier_state.h"
#include "video_core/renderer_vulkan/vk_submit_lean.h"
#include "video_core/renderer_vulkan/vk_gpu_passes.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_mem_stage_hook.h"
#include "video_core/renderer_vulkan/vk_sim_gpu_slow.h"
#include "video_core/renderer_vulkan/vk_submit_times.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "video_core/renderer_vulkan/vk_submit_merge.h"

namespace VideoCommon {
template <typename Trait>
class QueryCacheBase;
}

namespace Vulkan {

class CommandPool;
class Device;
class Framebuffer;
class GraphicsPipeline;
class ListAheadRecorder;
class StateTracker;
class UploadBatch;

namespace CopyReplace {
class Recorder;
}

struct QueryCacheParams;

/// The scheduler abstracts command buffer and fence management with an interface that's able to do
/// OpenGL-like operations on Vulkan command buffers.
class Scheduler {
public:
    explicit Scheduler(const Device& device, StateTracker& state_tracker);
    ~Scheduler();

    /// Sends the current execution context to the GPU.
    u64 Flush(VkSemaphore signal_semaphore = {}, VkSemaphore wait_semaphore = {},
              std::source_location location = std::source_location::current());

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish(VkSemaphore signal_semaphore = {}, VkSemaphore wait_semaphore = {},
                std::source_location location = std::source_location::current());

    /// On the split GPU thread, a fence or a command list copy submits only if the last
    /// submission is older than a window (EDEN_NX2_FENCE_FLUSH_US, default 500 us, 0 submits at
    /// once); otherwise it goes with the next one. The back submits deferred work before it
    /// sleeps and when another thread asks (WaitSubmitted). True when the flush was deferred.
    bool DeferFlush();
    /// HEADCHI_SUBMITS=2: merge deferrable fence submits until waiter, read-back boundary,
    /// card-dry guard, or batch ceiling.
    bool DeferFenceFlush(SubmitMerge::MergeClass cls, bool is_readback_producer, bool delay_fence);
    /// HEADCHI_SUBMITS=2: defer heuristic FlushCommands() unless card-dry or read-back pending.
    bool DeferCommandListFlush();
    /// HEADCHI_SUBMITS=2: the back's idle hook services the request under normal ownership.
    void RequestUrgentSubmit();
    /// HEADCHI_SUBMITS=2: passive wait used by GPUFencingThread when no external waiter is active.
    bool WaitTickSubmittedPassive(u64 tick, const std::stop_token& stop_token);
    [[nodiscard]] bool HasActiveWaiters() const noexcept {
        return active_waiters.load(std::memory_order_acquire) != 0;
    }
    void SetFenceStopToken(const std::stop_token* token) noexcept {
        fence_stop_token_ptr.store(token, std::memory_order_release);
    }
    [[nodiscard]] const std::stop_token* FenceStopToken() const noexcept {
        return fence_stop_token_ptr.load(std::memory_order_acquire);
    }
    /// Vetoes concurrent deferrals. An exact nonzero tick also waits for recording hand-off;
    /// callers with a deadline or a queued download use the registration alone.
    struct UrgentWaitScope {
        explicit UrgentWaitScope(Scheduler& scheduler_, const char* site = nullptr, u64 exact_tick = 0);
        ~UrgentWaitScope();
        UrgentWaitScope(const UrgentWaitScope&) = delete;
        UrgentWaitScope& operator=(const UrgentWaitScope&) = delete;

    private:
        Scheduler& scheduler;
        bool counted{false};
    };
    using DownloadClock = std::chrono::steady_clock;
    void RegisterFenceDownload(u64 sequence);
    void AttachFenceDownloadToCurrentTick(u64 sequence);
    void RetireFenceDownload(u64 sequence);
    void WaitFenceDownloadProducer(u64 sequence, DownloadClock::time_point start,
                                   DownloadClock::time_point deadline);

    /// Submits deferred work (the split's back, from its idle hook).
    void FlushDeferred();
    /// The split's back (EDEN_NX2_EXP27 & 8, the original's DISPATCH_BATCH): the work so
    /// far goes with the next submission, when the back goes idle or when another thread waits
    /// for it (WaitSubmitted), with no time window. False on other threads (the caller submits).
    bool DeferFlushUntilWanted();
    /// Threads other than the split's back: waits until tick is submitted, asking the back to
    /// submit deferred work (logged every 2 s while it waits). False only when the back thread
    /// is not running, so nothing will submit it: the caller then submits it itself.
    bool WaitSubmitted(u64 tick);
    /// Whether everything up to tick has been handed to the worker for submission.
    [[nodiscard]] bool IsSubmitted(u64 tick) const noexcept {
        return tick < master_semaphore->CurrentTick();
    }

    /// Waits for the worker thread to finish executing everything. After this function returns it's
    /// safe to touch worker resources.
    void WaitWorker();

    void MarkFrameEnd(u64 frame);
    void TraceGraphicsPipeline(const std::array<u64, 6>& hashes);
    void TraceComputePipeline(u64 hash);
    /// Worker thread, inside a recorded command: timestamps one draw or dispatch of a sampled
    /// submission. A draw passes its vertex and fragment hashes, a dispatch its compute hash.
    template <typename Func>
    void TraceGpuWork(vk::CommandBuffer cmdbuf, u64 hash, u64 fragment_hash,
                      std::array<u32, 3> size, Func&& work) {
        if (!trace_gpu_recording || !trace_work_pool || trace_work_count == TraceMaxWork) {
            work();
            return;
        }
        const u32 query = trace_work_count * 2;
        trace_work_items[trace_work_count++] = {hash, fragment_hash, size};
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *trace_work_pool, query);
        work();
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *trace_work_pool, query + 1);
    }

    /// Sends currently recorded work to the worker thread.
    void DispatchWork();

    /// Requests to begin a renderpass.
    void RequestRenderpass(const Framebuffer* framebuffer,
                           std::source_location location = std::source_location::current());

    /// Defers a full-attachment color clear so it becomes the next render pass.
    bool DeferColorClear(const Framebuffer* framebuffer, u32 rt_slot, const VkClearValue& value);

    /// Defers a full depth/stencil clear so it becomes the next render pass.
    bool DeferDepthStencilClear(const Framebuffer* framebuffer, const VkClearValue& value);

    /// Realizes any pending deferred clear before its framebuffer can be moved or freed.
    void FlushDeferredClear();

    /// Requests the current execution context to be able to execute operations only allowed outside
    /// of a renderpass.
    void RequestOutsideRenderPassOperationContext(
        std::source_location location = std::source_location::current());

    /// The same, for a caller that then writes no buffer the game can use, or tells where it
    /// writes (NoteBufferWrites). Every other caller counts as a write to anywhere for
    /// HEADCHI_LIST_AHEAD; with it off the two do the same.
    void RequestOutsideRenderPassNoWrites(
        std::source_location location = std::source_location::current());

    /// The same, for the query cache: it tells every byte it then writes (NoteBufferWrite). Still
    /// a write to anywhere for HEADCHI_LIST_AHEAD_KNOWN=0.
    void RequestOutsideRenderPassQueryWrites(
        std::source_location location = std::source_location::current());

    /// HEADCHI_LIST_AHEAD (list_ahead.h): null while it is off.
    [[nodiscard]] ListAheadRecorder* ListAhead() const noexcept {
        return list_ahead.get();
    }
    /// An in-order copy or fill into `buffer` is recorded in this submission.
    void NoteBufferWrites(VkBuffer buffer, std::span<const VkBufferCopy> copies);
    void NoteBufferWrite(VkBuffer buffer, u64 offset, u64 size);
    /// Work that may write any buffer was recorded in this submission. The request before it says
    /// so too, but a dispatch's own preparation can end the submission in between.
    void NoteUnknownWrites(std::source_location location = std::source_location::current());
    /// Commands recorded into upload command buffers so far.
    [[nodiscard]] u64 UploadSerial() const noexcept {
        return upload_serial;
    }

    void DeferFragmentBarrier() {
        fragment_barrier.Defer(state.renderpass != VK_NULL_HANDLE);
    }

    bool HasFragmentBarrier() const {
        return fragment_barrier.Pending();
    }

    void NoteRenderPassStores() {
        render_pass_has_stores = true;
        if (list_ahead) [[unlikely]] {
            NoteDrawWrites(true);
        }
    }

    bool RenderPassHasStores() const {
        return render_pass_has_stores;
    }

    /// A dispatch was recorded: the next render pass must see what it wrote.
    void NoteComputeWrites() {
        compute_writes_pending = true;
    }

    /// Returns true when a render pass is currently active in the scheduler state.
    bool IsRenderPassActive() const {
        return state.renderpass != VK_NULL_HANDLE;
    }

    /// Render passes begun (delta draws: a draw in another render pass is resolved in full).
    [[nodiscard]] u64 RenderPassSerial() const noexcept {
        return render_pass_serial;
    }

    /// The graphics pipeline UpdateGraphicsPipeline bound last in this command buffer.
    [[nodiscard]] const GraphicsPipeline* BoundGraphicsPipeline() const noexcept {
        return state.graphics_pipeline;
    }

    /// Update the pipeline to the current execution context.
    bool UpdateGraphicsPipeline(GraphicsPipeline* pipeline);

    /// Worker thread only: whether the bound graphics pipeline failed to build, so the draws
    /// recorded after it must be dropped instead of reaching the driver without a pipeline.
    void SetGraphicsPipelineMissing(bool missing) {
        graphics_pipeline_missing = missing;
    }
    [[nodiscard]] bool GraphicsPipelineMissing() const {
        return graphics_pipeline_missing;
    }

    /// Update the rescaling state. Returns true if the state has to be updated.
    bool UpdateRescaling(bool is_rescaling, bool mesh_layout);

    /// Returns true when the descriptor buffer chunk has to be bound into the command buffer.
    bool UpdateDescriptorBufferChunk(u32 descriptor_chunk);

    /// FRITCHII_SPLIT_BIND_FIX: a bind recorded with a dispatch (a deferred compute bind) bound a
    /// descriptor buffer without this tracker: the next user binds its own chunk again.
    void ForgetDescriptorBuffer() noexcept {
        state.descriptor_buffer_bound = false;
    }

    /// Invalidates current command buffer state except for render passes
    void InvalidateState();

    /// Assigns the query cache.
    void SetQueryCache(VideoCommon::QueryCacheBase<QueryCacheParams>& query_cache_) {
        query_cache = &query_cache_;
    }

    // Registers a callback to perform on queue submission.
    void RegisterOnSubmit(std::function<void()>&& func) {
        on_submit = std::move(func);
    }

    /// Consecutive in-order staging uploads share barriers until their destinations overlap,
    /// a source depends on a pending copy, or the batch is full. Call outside a render pass.
    void RecordUpload(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies);

    /// HEADCHI_CARD_COPIES (boot, default 0): in-order buffer copies
    /// that each bring a barrier before and after them (any source, not only EXP62's stream
    /// uploads) go through RecordUpload's batch. 1 dry: recorded as today, the batches they
    /// would make are counted. 2 on: one barrier before and one after each batch. 3 check:
    /// batched as 2, but each copy keeps its own two barriers. 2 and 3 check every batch byte by
    /// byte (UploadBatch::CountHazards, must be 0). Read once.
    [[nodiscard]] static int CardCopies();
    /// HEADCHI_CARD_COPIES=1: an in-order copy with its own barriers was just recorded;
    /// `serial_before` is RecordSerial() before its Record. Recording thread.
    void CardCopiesDryNote(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies,
                           u64 serial_before);
    [[nodiscard]] u64 RecordSerial() const noexcept {
        return record_serial;
    }

    /// Send work to a separate thread.
    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer, vk::CommandBuffer>
    void RecordWithUploadBuffer(T&& command,
                                std::source_location where = std::source_location::current()) {
        SeamHook::Watch(SeamHook::Use::Record);
        if (GpuPasses::Enabled()) [[unlikely]] {
            RecordSited(std::forward<T>(command), where, true);
            return;
        }
        RecordCommand(std::forward<T>(command), true);
    }

    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer>
    void Record(T&& c, std::source_location where = std::source_location::current()) {
        SeamHook::Watch(SeamHook::Use::Record);
        if (GpuPasses::Enabled()) [[unlikely]] {
            RecordSited([command = std::move(c)](vk::CommandBuffer cmdbuf,
                                                 vk::CommandBuffer) { command(cmdbuf); },
                        where, false);
            return;
        }
        RecordCommand([command = std::move(c)](vk::CommandBuffer cmdbuf, vk::CommandBuffer) {
            command(cmdbuf);
        }, false);
    }

    /// HEADCHI_GPU_PASSES: the site the next Record reports instead of its own (a mem-stage
    /// copy's buffer cache caller). Recording thread.
    void SetNextRecordSite(const char* site) noexcept {
        site_override = site;
    }

    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer, vk::CommandBuffer>
    void RecordCommand(T&& command, bool uses_upload = false) {
        // fable_stage_levelpoints 19.4 (GPU profile on, the back): this call's time (the lambda's
        // capture, the chunk append, a full chunk's hand-off), sampled ("Price Vulkan worker").
        // Off: the profile's test and a branch.
        const VideoCommon::FritchiiPrice::RecordScope price_scope;
        if (VideoCommon::GpuSplit::check_owner) [[unlikely]] {
            VideoCommon::GpuSplit::CheckOwner("Scheduler::Record");
        }
        if (uploads_pending) {
            // Pending uploads precede every other recorded command, including upload-buffer work.
            FlushUploads();
        }
        ++record_serial;
        upload_serial += uses_upload ? 1 : 0;
        if (AppendCommand(command, uses_upload)) {
            return;
        }
        DispatchWork();
        (void)AppendCommand(command, uses_upload);
    }

    /// HEADCHI_GPU_PASSES=1: the command, after it tells the timer where it was recorded, so the
    /// timer's copy and compute rows are split by site.
    template <typename T>
    void RecordSited(T&& command, const std::source_location& where, bool uses_upload = false) {
        const char* site = std::exchange(site_override, nullptr);
        if (site == nullptr) {
            site = GpuPasses::SiteLabel(where);
        }
        RecordCommand([site, command = std::move(command)](vk::CommandBuffer cmdbuf,
                                                           vk::CommandBuffer upload_cmdbuf) {
            vk::NoteRecordSite(site);
            command(cmdbuf, upload_cmdbuf);
        }, uses_upload);
    }

    /// Whether a command was recorded since the last Flush or Finish (EXP61: a flush with nothing
    /// to submit is skipped).
    [[nodiscard]] bool RecordedSinceSubmit() const noexcept {
        // Pending batched uploads are recorded work too: EXP61 must not
        // skip a flush that would send them.
        return uploads_pending || record_serial != submitted_serial;
    }

    /// Whether the recording thread submitted `tick` within 20 ms.
    [[nodiscard]] bool WaitForSubmission(u64 tick) const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{20};
        while (tick >= master_semaphore->CurrentTick()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds{100});
        }
        return true;
    }

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return master_semaphore->CurrentTick();
    }

    /// Changes whenever recorded command buffer state may have been reset (InvalidateState, the
    /// end of a render pass), so a binding recorded at the same epoch is still bound.
    [[nodiscard]] u64 RecordingEpoch() const noexcept {
        return recording_epoch;
    }

    /// Changes only when the vertex buffer bindings may be gone or replaced: a new command buffer
    /// (SubmitExecution) or a pass that binds its own (DisturbVertexBindings). Not at a blit's
    /// InvalidateState: blits bind no vertex buffers. Vulkan keeps them
    /// across render passes, so a binding recorded at the same epoch is still bound.
    [[nodiscard]] u64 VertexEpoch() const noexcept {
        return vertex_epoch;
    }
    void DisturbVertexBindings() noexcept {
        ++vertex_epoch;
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return master_semaphore->IsFree(tick);
    }

    /// Waits for the given GPU tick, optionally pacing frames. Threads other than the one that
    /// records (the async present thread) pass may_flush = false: flushing from there records
    /// into the current chunk while that thread does (corrupt command buffers, crashes). They
    /// wait for the recording thread to submit the tick instead, and give up after 20 ms (it may
    /// be waiting for them).
    void Wait(u64 tick, double target_fps = 0.0, bool may_flush = true) {
        const bool trace = Common::DkbFrameTrace::Enabled() && target_fps > 0.0;
        const auto trace_start = trace ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
        if (tick > 0 && !may_flush && tick >= master_semaphore->CurrentTick() &&
            SubmitMerge::Enabled()) [[unlikely]] {
            RequestUrgentSubmit();
        }
        if (tick > 0 && (may_flush || WaitForSubmission(tick))) {
            if (tick >= master_semaphore->CurrentTick()) {
                Flush();
            }
            VideoCommon::BackWaitScope wait_scope{"Scheduler::Wait (host GPU execution)"};
            Common::Nx2Timeline::ArgSpan timeline_span{"wait for host GPU", {"tick", tick}};
            master_semaphore->Wait(tick);
        }
        const auto trace_waited = trace ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
        double trace_requested_ms{};
        double trace_sleep_ms{};
        double trace_slept_ms{};
        if (Settings::SpeedLimitEnabled() && target_fps > 0.0) {
            auto now = std::chrono::steady_clock::now();
            if (last_target_fps != target_fps) {
                frame_interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / target_fps));
                max_frame_count = static_cast<int>(0.1 * target_fps);
                last_target_fps = target_fps;
                frame_counter = 0;
                start_time = now;
            }
            frame_counter++;
            auto target_time = start_time + frame_interval * frame_counter;
            if (target_time >= now) {
                // The overlay's frame budget: the cap's hold (its last millisecond spins).
                const Common::FrameBudget::WaitScope budget_wait{
                    Common::FrameBudget::Stage::Other};
                constexpr auto spin_tail = std::chrono::milliseconds(1);
                auto sleep_time = target_time - now;
                if (trace) {
                    trace_requested_ms =
                        std::chrono::duration<double, std::milli>(sleep_time).count();
                }
                if (sleep_time > spin_tail * 2) {
                    if (trace) {
                        trace_sleep_ms =
                            std::chrono::duration<double, std::milli>(sleep_time - spin_tail).count();
                    }
                    const auto sleep_start = trace ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
                    {
                        const Common::FrameBudget::SleepScope budget_sleep;
                        std::this_thread::sleep_for(sleep_time - spin_tail);
                    }
                    if (trace) {
                        trace_slept_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - sleep_start).count();
                    }
                }
                while (std::chrono::steady_clock::now() < target_time) {
                    std::this_thread::yield();
                }
            } else if (frame_counter > max_frame_count) {
                frame_counter = 0;
                start_time = now;
            }
        }
        if (trace) {
            static thread_local Common::DkbFrameTrace::RateLimit rate;
            const auto end = std::chrono::steady_clock::now();
            if (rate.Ready(end)) {
                LOG_INFO(Render_Vulkan,
                         "DKB host_pace target_fps={} enabled={} may_flush={} "
                         "cpu_wait_wall_ms={:.3f} pace_requested_ms={:.3f} "
                         "sleep_requested_ms={:.3f} sleep_actual_wall_ms={:.3f} "
                         "pace_actual_wall_ms={:.3f}",
                         target_fps, Settings::SpeedLimitEnabled(), may_flush,
                         std::chrono::duration<double, std::milli>(trace_waited - trace_start).count(),
                         trace_requested_ms, trace_sleep_ms, trace_slept_ms,
                         std::chrono::duration<double, std::milli>(end - trace_waited).count());
            }
        }
    }

    /// Returns the master timeline semaphore.
    [[nodiscard]] MasterSemaphore& GetMasterSemaphore() const noexcept {
        return *master_semaphore;
    }

    /// FRITCHII_SUBMIT_TIMES: per-submission GPU timestamps (Measure is safe on any thread).
    [[nodiscard]] const SubmitTimes& GetSubmitTimes() const noexcept {
        return submit_times;
    }

    std::mutex submit_mutex;

private:
    std::chrono::steady_clock::time_point last_flush{};
    bool flush_pending{};
    /// HEADCHI_SUBMITS=2 merge state.
    SubmitMerge::MergeClass deferred_merge_class{SubmitMerge::MergeClass::Other};
    u32 deferred_fences_in_tick{};
    bool readback_pending{};
    u64 readback_first_ns{};
    u64 last_submit_ns{};
    std::atomic<u32> active_waiters{0};
    std::atomic<bool> urgent_submit_flag{false};
    std::atomic<u32> passive_waiters{0};
    std::atomic<const std::stop_token*> fence_stop_token_ptr{nullptr};
    std::mutex submit_notify_mutex;
    std::condition_variable_any submit_notify_cv;

    struct FenceDownloadProducer {
        u64 tick{};
        u64 submitted_ns{};
    };
    // The cache registers and retires sequences. Ordered replay assigns ticks, and only the
    // Vulkan worker stamps driver submission. A read can retain an entry across retirement.
    std::mutex download_mutex;
    std::condition_variable download_submit_cv;
    std::unordered_map<u64, std::shared_ptr<FenceDownloadProducer>> fence_downloads;
    std::deque<std::shared_ptr<FenceDownloadProducer>> downloads_awaiting_submit;
    void MarkFenceDownloadsSubmitted(u64 last_tick);
    u64 record_serial{};    ///< Commands recorded (RecordWithUploadBuffer)
    u64 submitted_serial{}; ///< record_serial at the last Flush or Finish

    class Command {
    public:
        virtual ~Command() = default;

        virtual void Execute(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) const = 0;

        Command* GetNext() const {
            return reinterpret_cast<Command*>(next_tagged & ~uintptr_t{1});
        }

        void SetNext(Command* next_) {
            next_tagged = reinterpret_cast<uintptr_t>(next_) | (next_tagged & uintptr_t{1});
        }

        /// HEADCHI_R_LEAN_CMD: bit 0 of next_tagged marks commands needing virtual ~Command().
        [[nodiscard]] bool NeedsDestroy() const noexcept {
            return (next_tagged & uintptr_t{1}) != 0;
        }

        void SetNeedsDestroy(bool needs) noexcept {
            if (needs) {
                next_tagged |= uintptr_t{1};
            } else {
                next_tagged &= ~uintptr_t{1};
            }
        }

    private:
        uintptr_t next_tagged = 1; // default: needs destroy unless cleared by Record()
    };
    static_assert(alignof(Command) >= 2, "Command pointer bit zero is reserved");
    static_assert(sizeof(Command) == sizeof(void*) + sizeof(uintptr_t),
                  "Command must contain only vptr and next_tagged for trivial-dtor skip");

    template <typename T>
    class TypedCommand final : public Command {
    public:
        explicit TypedCommand(T&& command_) : command{std::move(command_)} {}
        ~TypedCommand() override = default;

        TypedCommand(TypedCommand&&) = delete;
        TypedCommand& operator=(TypedCommand&&) = delete;

        void Execute(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) const override {

            command(cmdbuf, upload_cmdbuf);
        }

    private:
        T command;
    };

    class CommandChunk final {
        // MSVC x64 max_align_t is 8, but some recorded commands require 16.
        static constexpr size_t DataAlignment =
            alignof(std::max_align_t) < 16 ? 16 : alignof(std::max_align_t);

    public:
        void ExecuteAll(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf);

        template <typename T>
        bool Record(T& command) {
            using FuncType = TypedCommand<T>;
            static_assert(alignof(FuncType) <= DataAlignment);
            static_assert(sizeof(FuncType) < sizeof(data), "Lambda is too large");

            command_offset = Common::AlignUp(command_offset, alignof(FuncType));
            if (command_offset > sizeof(data) - sizeof(FuncType)) {
                return false;
            }
            Command* const current_last = last;
            last = new (data.data() + command_offset) FuncType(std::move(command));
            // FuncType (TypedCommand<T>) has a virtual destructor so is_trivially_destructible_v
            // on FuncType is always false; test the wrapped callable T instead. Command owns only
            // next_tagged (checked above) and TypedCommand<T> owns only T.
            if constexpr (std::is_trivially_destructible_v<std::remove_cvref_t<T>>) {
                if (VideoCommon::HeadchiR::LeanCmdOn()) {
                    last->SetNeedsDestroy(false);
                }
            }

            if (current_last) {
                current_last->SetNext(last);
            } else {
                first = last;
            }
            command_offset += sizeof(FuncType);
            return true;
        }

        void MarkSubmit() {
            submit = true;
        }

        void MarkUpload() noexcept {
            has_upload = true;
        }

        bool Empty() const {
            return command_offset == 0;
        }

        bool HasSubmit() const {
            return submit;
        }

        bool HasUpload() const noexcept {
            return has_upload;
        }

    private:
        Command* first = nullptr;
        Command* last = nullptr;

        size_t command_offset = 0;
        bool submit = false;
        bool has_upload = false;
        alignas(DataAlignment) std::array<u8, 0x8000> data{};
    };

    struct State {
        VkRenderPass renderpass{};
        VkFramebuffer framebuffer{};
        VkExtent2D render_area = {0, 0};
        /// The pass is a deferred clear's variant of the framebuffer's render pass that differs
        /// from it only in load ops, so later draws on that framebuffer can stay in it.
        bool clear_variant = false;
        GraphicsPipeline* graphics_pipeline = nullptr;
        bool is_rescaling = false;
        bool rescaling_defined = false;
        bool mesh_layout = false;
        bool needs_state_enable_refresh = false;
        u32 descriptor_buffer_chunk = 0;
        bool descriptor_buffer_bound = false;
    };

    struct DeferredClear {
        const Framebuffer* framebuffer = nullptr;
        u32 color_clear_mask = 0;
        std::array<VkClearValue, 8> color_values{};
        bool depth_stencil = false;
        VkClearValue depth_stencil_value{};
    };

    /// Begins a render pass for the given framebuffer, optionally with clear values.
    void BeginRenderPassImpl(const Framebuffer* framebuffer, VkRenderPass renderpass,
                             const VkClearValue* clear_values, u32 clear_value_count);

    /// If a deferred clear is pending.
    void RealizeDeferredClear();

    void WorkerThread(std::stop_token stop_token);

    void AllocateWorkerCommandBuffer();
    void EnsureUploadCommandBuffer();
    void BeginSubmissionTimers(vk::CommandBuffer start_cmdbuf, vk::CommandBuffer upload_cmdbuf);
    void FlushPendingBatch();

    void TraceGpuSubmission(vk::CommandBuffer start_cmdbuf);
    void ReportWorkTimes();
    void TraceShader(u64 hash, u32 stage);

    u64 SubmitExecution(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore);

    void AllocateNewContext();

    void EndPendingOperations();

    void EndRenderPass();

    // Append under chunk_mutex. DispatchWork on GPUBack moves chunk out while GPURender
    // is in here; the mutex is held across the replacement so chunk is never observed null.
    template <typename T>
    bool AppendCommand(T& command, bool uses_upload = false) {
        std::scoped_lock lock{chunk_mutex};
        if (!chunk) {
            AcquireNewChunk();
        }
        if (!chunk->Record(command)) {
            return false;
        }
        if (uses_upload) {
            chunk->MarkUpload();
        }
        return true;
    }

    void AcquireNewChunk();

    const Device& device;
    StateTracker& state_tracker;

    std::unique_ptr<MasterSemaphore> master_semaphore;
    FragmentBarrierState fragment_barrier;
    bool render_pass_has_stores{};
    bool compute_writes_pending{};
    bool graphics_pipeline_missing{};
    std::unique_ptr<CommandPool> command_pool;

    std::unique_ptr<UploadBatch> upload_batch;
    bool uploads_pending{};
    /// HEADCHI_COPY_REPLACE (1, 2 and 3): copies written over inside the open batch, null while off.
    std::unique_ptr<CopyReplace::Recorder> copy_replace;
    /// HEADCHI_LIST_AHEAD: what this submission wrote so far, null while off. The last request
    /// that may be followed by a write to anywhere: its submission, RecordSerial() and caller.
    std::unique_ptr<ListAheadRecorder> list_ahead;
    /// `told`: DrawStored may follow with the buffers (ListAheadRecorder::WroteByDraw).
    void NoteDrawWrites(bool told);
    void NoteUnknownRequest(u32 known_from, const std::source_location& location);
    u64 upload_serial{};
    u64 unknown_request_tick{~u64{0}};
    u64 unknown_request_serial{};
    std::source_location unknown_request_site{};
    u32 unknown_request_from{}; ///< ListAheadRecorder::Rule: the first that knows its writes
    /// HEADCHI_CARD_COPIES: the dry batch (mode 1), the record serial after the last dry copy,
    /// and the counts for the 10 s line.
    std::unique_ptr<UploadBatch> card_dry_batch;
    u64 card_dry_serial{~u64{0}};
    u64 card_copy_calls{};     ///< copies that had their own barrier pair today (calls)
    u64 card_copy_batches{};   ///< batches they made (recorded, or counted while dry)
    u64 card_copy_hazards{};   ///< CountHazards over every batch (must be 0)
    u64 card_copy_regions{};   ///< copy regions in those batches
    std::chrono::steady_clock::time_point card_copy_logged{};
    void CardCopiesLog();
    /// Records pending uploads before another command, worker handoff, or submission tick.
    /// `refused`: because the batch cannot take the next copy (RecordUpload only).
    void FlushUploads(bool refused = false);

    vk::QueryPool trace_query_pool;
    static constexpr u32 TraceMaxSubmissions = 512;
    struct SubmissionTrace {
        struct ShaderUse {
            u64 hash{};
            u32 stage{};
        };
        u64 tick{};
        u32 draw_attempts{};
        u32 dispatch_attempts{};
        u32 num_shaders{};
        u32 untracked_uses{};
        std::array<ShaderUse, 32> shaders{};
    };
    SubmissionTrace trace_work;
    std::vector<SubmissionTrace> trace_submissions;
    static constexpr u32 TraceMaxWork = 4096;
    struct WorkTrace {
        u64 hash{};
        u64 fragment_hash{};
        /// Dispatch grid, or vertex and instance counts of a draw; zero when indirect.
        std::array<u32, 3> size{};
    };
    vk::QueryPool trace_work_pool;
    std::vector<WorkTrace> trace_work_items;
    u32 trace_work_count{};
    Common::DkbFrameTrace::RateLimit trace_gpu_rate;
    u64 trace_gpu_tick{};
    u64 trace_frame_end{};
    u64 trace_sample_frame{};
    u32 trace_gpu_count{};
    u64 trace_gpu_skipped{};
    u32 trace_timestamp_bits{};
    float trace_timestamp_period{};
    bool trace_gpu_recording{};
    bool trace_gpu_sampling{};
    bool trace_gpu_pending{};
    bool trace_gpu_failed{};

    /// The performance overlay's GPU time (common/frame_budget.h), while it shows its time rows:
    /// one timestamp pair per submission in a ring, read back once the tick is done, never waited
    /// for. Worker thread only.
    void BudgetGpuSubmission(vk::CommandBuffer start_cmdbuf);
    void ReadBudgetResults();
    /// FRITCHII_SUBMIT_TIMES: the worker's per-submission GPU timestamps (GetSubmitTimes).
    SubmitTimes submit_times;
    /// FRITCHII_SLOW_GPU: slow submission lines and the hang breadcrumbs (worker side).
    SlowGpu slow_gpu;
    /// FRITCHII_SIM_GPU_SLOW: the low-end PC simulation's added GPU load (worker side).
    SimGpuSlow sim_gpu_slow;
    /// HEADCHI_GPU_PASSES: the per-pass card timer (worker side). Declared before worker_thread,
    /// so the worker has joined when its destructor waits for the card.
    GpuPasses gpu_passes;
    /// HEADCHI_GPU_PASSES: the load and store ops of the deferred clear's variant that
    /// RealizeDeferredClear hands to BeginRenderPassImpl (recording thread).
    struct PassOps {
        u32 color_clear_mask{};
        u32 color_discard_mask{};
        bool depth_clear{};
        bool depth_discard{};
        bool set{}; ///< false: the framebuffer's own pass (its key's ops)
    };
    PassOps pass_ops_next{};
    const char* site_override{}; ///< SetNextRecordSite (HEADCHI_GPU_PASSES)

    /// HEADCHI_CARD_PASS_END=1 (boot, default 0): a render pass's end
    /// barrier waits for its attachment writes only before the fragment and compute stages of
    /// later work, not before every graphics stage, so the next pass's vertex work can run while
    /// this pass's last pixels finish. A later draw whose pipeline reads images before the
    /// fragment stage (vertex, tessellation, geometry, task or mesh textures or images) first
    /// gets the full barrier (CardPassEndCheck), as today. A pass with a draw that writes memory
    /// besides its attachments (stores in any stage, an occlusion flag, transform feedback) keeps
    /// today's full end barrier. Recording thread only.
    void CardPassEndCheck(const GraphicsPipeline* pipeline);
    const Framebuffer* card_framebuffer{}; ///< the active pass's framebuffer (BeginRenderPassImpl)
    bool card_pass_discards{};             ///< the active pass stores with DONT_CARE somewhere
    bool card_pass_writes{};               ///< a draw in the active pass writes memory
    bool card_narrowed_pending{};          ///< a narrowed end since the last catch-up barrier
    const GraphicsPipeline* card_checked_pipeline{};
    bool card_checked_reads{};             ///< card_checked_pipeline reads images before raster
    u32 card_checked_writes{};             ///< its CardPipelineWrites bits (0: attachments only)
    std::array<const GraphicsPipeline*, 8> card_logged_writers{}; ///< writing pipelines logged
    size_t card_writing_hashes{};          ///< entries used in card_logged_writers
    u64 card_full_writes{};                ///< pass ends kept full because a draw wrote memory
    u64 card_narrowed{};                   ///< narrowed pass ends
    u64 card_catchups{};                   ///< full barriers a draw needed after them
    u64 card_unsafe{};                     ///< catch-ups that could not restart the pass (must be 0)
    /// The Flush or Finish that calls SubmitExecution (recording thread), for SlowGpu::Origin.
    std::source_location submit_site{};
    bool submit_is_finish{};
    /// Common::Nx2Hitch::LogGpuBreadcrumbs's hook (any thread).
    static void LogGpuBreadcrumbs(const void* self, const char* prefix);
    static constexpr u32 BudgetSlots = 256;
    vk::QueryPool budget_pool;
    std::array<u64, BudgetSlots> budget_ticks{}; ///< each pending slot's tick
    std::array<bool, BudgetSlots> budget_after_skip{}; ///< untimed submissions came before it
    u32 budget_next_slot{};    ///< slot of the next submission (counts up, modulo BudgetSlots)
    u32 budget_pending{};      ///< submitted, not read back: the slots before budget_next_slot
    u64 budget_last_end{};     ///< end of the latest read submission, GPU clock
    u64 budget_last_tick{};    ///< latest tick that wrote to budget_pool
    u32 budget_timestamp_bits{};
    float budget_timestamp_period{};
    bool budget_recording{};   ///< the current command buffers carry a start stamp
    bool budget_has_end{};
    bool budget_skipped{};     ///< the last submission found every slot pending and went untimed
    bool budget_failed{};

    VideoCommon::QueryCacheBase<QueryCacheParams>* query_cache = nullptr;

    vk::CommandBuffer current_cmdbuf;
    vk::CommandBuffer current_upload_cmdbuf;
    bool upload_cmdbuf_active{};
    bool submission_timers_begun{};
    u32 queued_submit_chunks{};    ///< Submit chunks currently in work_queue (guarded by queue_mutex)
    bool worker_has_more_submits{}; ///< Worker-owned snapshot of queued_submit_chunks > 0 at pop
    std::vector<MasterSemaphore::BatchSubmit> pending_batch;
    std::vector<u64> pending_batch_hold_ns; ///< NowNs() when held (0 if flushed immediately)

    DeferredClear deferred_clear;

    std::unique_ptr<CommandChunk> chunk;
    std::function<void()> on_submit;

    State state;
    u64 recording_epoch = 0;
    u64 vertex_epoch = 0;
    u64 render_pass_serial = 0; ///< BeginRenderPassImpl calls (delta draws)

    u32 num_renderpass_images = 0;
    std::array<VkImage, 9> renderpass_images{};
    std::array<VkImageSubresourceRange, 9> renderpass_image_ranges{};

    std::queue<std::unique_ptr<CommandChunk>> work_queue;
    std::vector<std::unique_ptr<CommandChunk>> chunk_reserve;
    std::mutex execution_mutex;
    std::mutex reserve_mutex;
    std::mutex chunk_mutex;
    std::mutex queue_mutex;
    std::condition_variable_any event_cv;
    bool worker_waiting{}; ///< The worker is waiting for work (guarded by queue_mutex)
    /// FRITCHII_WORKER_SPIN: the worker is spinning for work outside the lock and looks at the
    /// queue under the lock before it sleeps (guarded by queue_mutex).
    bool worker_spinning{};
    /// FRITCHII_WORKER_SPIN: chunks queued since start, raised under queue_mutex with each push;
    /// the spinning worker watches it without the lock.
    std::atomic<u64> dispatch_serial{};
    /// Spins the worker for up to `spin_us` microseconds (without a lock) until dispatch_serial
    /// moves from `seen`. Returns whether it moved.
    bool SpinForWork(u64 seen, int spin_us, const std::stop_token& stop_token);
    /// FRITCHII_WORKER_SPIN's counts: dispatches by the recording thread, the worker's spins.
    struct WakeStats {
        u64 dispatches{};
        u64 notified{};
        u64 skipped_busy{};
        u64 skipped_spinning{};
        std::chrono::steady_clock::time_point since{};
    };
    WakeStats wake_stats;
    std::atomic<u64> worker_spins{};
    std::atomic<u64> worker_spin_hits{};
    std::atomic<u64> worker_spin_ns{};
    void NoteDispatchWake(bool notified, bool spinning);
    std::jthread worker_thread;

    std::chrono::steady_clock::duration frame_interval{};
    std::chrono::steady_clock::time_point start_time{};
    double last_target_fps{};
    u64 max_frame_count{};
    u64 frame_counter{};
};

} // namespace Vulkan
