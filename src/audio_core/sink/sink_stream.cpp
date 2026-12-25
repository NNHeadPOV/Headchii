// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "audio_core/audio_core.h"
#include "audio_core/common/common.h"
#include "audio_core/sink/input_processing.h"
#include "audio_core/sink/sink_stream.h"
#include "common/common_types.h"
#include "common/fixed_point.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"

namespace AudioCore::Sink {

void SinkStream::AppendBuffer(SinkBuffer& buffer, std::span<s16> samples) {
    if (type == StreamType::In)
        return;

    constexpr s32 min = (std::numeric_limits<s16>::min)();
    constexpr s32 max = (std::numeric_limits<s16>::max)();

    auto yuzu_volume = Settings::Volume();
    if (yuzu_volume > 1.0f)
        yuzu_volume = 0.6f + 20.0f * std::log10(yuzu_volume);
    auto const volume = system_volume * device_volume * yuzu_volume;
    std::size_t pushed{};
    const auto device_samples = samples.size() / system_channels * device_channels;

    if (system_channels > device_channels) {
        static constexpr std::array<f32, 4> tcoeff{1.0f, 0.596f, 0.354f, 0.707f};
        for (u32 r_offs = 0, w_offs = 0; r_offs < samples.size(); r_offs += system_channels, w_offs += device_channels) {
            std::array<f32, 6> ccoeff{0.f};
            for (u32 i = 0; i < system_channels; ++i)
                ccoeff[i] = f32(samples[r_offs + i]);

            std::array<f32, 6> rcoeff{
                ccoeff[u32(Channels::FrontLeft)],
                ccoeff[u32(Channels::BackLeft)],
                ccoeff[u32(Channels::Center)],
                ccoeff[u32(Channels::LFE)],
                ccoeff[u32(Channels::BackRight)],
                ccoeff[u32(Channels::FrontRight)],
            };

            const f32 left  = rcoeff[0] * tcoeff[0] + rcoeff[2] * tcoeff[1] + rcoeff[3] * tcoeff[2] + rcoeff[1] * tcoeff[3];
            const f32 right = rcoeff[5] * tcoeff[0] + rcoeff[2] * tcoeff[1] + rcoeff[3] * tcoeff[2] + rcoeff[4] * tcoeff[3];

            samples[w_offs + 0] = s16(std::clamp(s32(left * volume),  min, max));
            samples[w_offs + 1] = s16(std::clamp(s32(right * volume), min, max));
        }

        pushed = samples_buffer.Push(samples.subspan(0, device_samples));
    } else if (system_channels < device_channels) {
        std::vector<s16> new_samples(samples.size() / system_channels * device_channels);
        for (u32 r_offs = 0, w_offs = 0; r_offs < samples.size(); r_offs += system_channels, w_offs += device_channels)
            for (u32 channel = 0; channel < system_channels; ++channel)
                new_samples[w_offs + channel] = s16(std::clamp(s32(f32(samples[r_offs + channel]) * volume), min, max));

        pushed = samples_buffer.Push(new_samples);
    } else {
        if (volume != 1.0f) {
            for (u32 i = 0; i < samples.size(); ++i)
                samples[i] = s16(std::clamp(s32(f32(samples[i]) * volume), min, max));
        }

        pushed = samples_buffer.Push(samples);
    }

    if (type == StreamType::Sysmix) {
        ASSERT(pushed == device_samples);
    }
    ++queued_buffers;
    if (type == StreamType::Sysmix) {
        const bool queued = queue.TryEmplace(buffer);
        ASSERT(queued);
    } else {
        queue.EmplaceWait(buffer);
    }
}

/// A queue shorter than one request of the device leaves a gap in every one of them.
u32 SinkStream::PlaybackQueueLimit() const {
    const bool render = type == StreamType::Render;
    const u32 normal_blocks = render ? max_queue_size : 3;
    const u64 request = large_request_frames.load(std::memory_order_relaxed);
    if (request == 0) {
        return normal_blocks;
    }
    // The sample ring also holds the block that is playing and the renderer's extra ones.
    const u64 ring_blocks = SampleRingCapacity / (u64{TargetSampleCount} * device_channels) - 1 -
                            (render ? RenderExtraBlocks : 0);
    const u64 blocks = (request + TargetSampleCount - 1) / TargetSampleCount + 1;
    return static_cast<u32>(
        (std::min)({(std::max<u64>)(blocks, normal_blocks), ring_blocks, u64{64}}));
}

u32 SinkStream::RefillBlocks() const {
    if (large_request_frames.load(std::memory_order_relaxed) == 0) {
        return 1;
    }
    const u32 limit = PlaybackQueueLimit();
    const u32 queued = queued_buffers.load();
    return queued < limit ? limit - queued : 1;
}

/// Find out whether the device asks for more than 10 ms at once. Runs in its callback.
void SinkStream::RecordRequest(std::size_t num_frames) {
    // A normal device does so now and then: for its whole buffer at the start, and for two blocks
    // after a late callback. So a size counts once 3 of the last 16 requests were that large.
    recent_requests[recent_request_index++ % recent_requests.size()] = static_cast<u32>(num_frames);
    auto sorted = recent_requests;
    std::ranges::nth_element(sorted, sorted.begin() + 2, std::ranges::greater{});
    // It then holds for one to two windows, so that the queue does not go up and down.
    constexpr u32 WindowCallbacks = 512;
    request_window_max = (std::max)(request_window_max, sorted[2]);
    if (++request_window_callbacks == WindowCallbacks) {
        request_previous_max = request_window_max;
        request_window_max = 0;
        request_window_callbacks = 0;
    }
    // 10 ms, and a few frames more for a device with another sample rate.
    constexpr u32 NormalRequestFrames = TargetSampleCount * 2 + 16;
    const u32 repeated = (std::max)(request_window_max, request_previous_max);
    const u32 request = repeated > NormalRequestFrames ? repeated : 0;
    if (request == large_request_frames.load(std::memory_order_relaxed)) {
        return;
    }
    const u32 before = PlaybackQueueLimit();
    large_request_frames.store(request, std::memory_order_relaxed);
    if (const u32 limit = PlaybackQueueLimit(); limit != before) {
        LOG_INFO(Audio, "{}: the device asks for {} frames at once, queue limit {} blocks (was {})",
                 name, repeated, limit, before);
    }
}

bool SinkStream::TryAppendOutputBlock(SinkBuffer& buffer, std::span<s16> samples) {
    if (type != StreamType::Sysmix || !IsReady() || buffer.frames != TargetSampleCount ||
        buffer.frames_played != 0 || buffer.consumed || system_channels != 2 ||
        (device_channels != 2 && device_channels != 6) ||
        samples.size() != TargetSampleCount * system_channels ||
        queued_buffers.load() >= PlaybackQueueLimit()) {
        return false;
    }
    AppendBuffer(buffer, samples);
    return true;
}

/// Return a guest-sized capture buffer with gain, channel conversion, and underrun padding.
std::vector<s16> SinkStream::ReleaseBuffer(u64 num_samples) {
    const auto frames = num_samples / system_channels;
    const auto captured = samples_buffer.Pop(frames * device_channels);
    const auto volume{system_volume * device_volume};
    return ConvertInputSamples(captured, num_samples, device_channels, system_channels, volume);
}

/// Consume fresh input without inventing frames during capture underruns.
std::vector<s16> SinkStream::DrainInputSamples(u64 max_frames) {
    const auto captured = samples_buffer.Pop(max_frames * device_channels);
    const auto frames = captured.size() / device_channels;
    const auto volume = system_volume * device_volume;
    return ConvertInputSamples(captured, frames * system_channels, device_channels, system_channels,
                               volume);
}

void SinkStream::ClearQueue() {
    std::scoped_lock lk{release_mutex};

    samples_buffer.Pop();
    SinkBuffer tmp;
    while (queue.TryPop(tmp));

    queued_buffers = 0;
    playing_buffer = {};
    playing_buffer.consumed = true;
}

/// Update a preview peak or queue guest capture; previews also run while emulation is paused.
void SinkStream::ProcessAudioIn(std::span<const s16> input_buffer, std::size_t num_frames) {
    if (input_preview) {
        const auto peak = InputPeak(input_buffer, input_preview_gain.load());
        auto previous = input_peak.load();
        while (previous < peak && !input_peak.compare_exchange_weak(previous, peak)) {
        }
        return;
    }
    const std::size_t num_channels = GetDeviceChannels();
    const std::size_t frame_size = num_channels;
    const std::size_t frame_size_bytes = frame_size * sizeof(s16);
    size_t frames_written{0};

    // If we're paused or going to shut down, we don't want to consume buffers as coretiming is
    // paused and we'll desync, so just return.
    if (system.IsPaused() || system.IsShuttingDown())
        return;

    while (frames_written < num_frames) {
        // If the playing buffer has been consumed or has no frames, we need a new one
        if (playing_buffer.consumed || playing_buffer.frames == 0) {
            if (!queue.TryPop(playing_buffer)) {
                // If no buffer was available we've underrun, just push the samples and
                // continue.
                samples_buffer.Push(&input_buffer[frames_written * frame_size], (num_frames - frames_written) * frame_size);
                frames_written = num_frames;
                continue;
            }
            // Successfully dequeued a new buffer.
            queued_buffers--;
        }

        // Get the minimum frames available between the currently playing buffer, and the
        // amount we have left to fill
        size_t frames_available{std::min<u64>(playing_buffer.frames - playing_buffer.frames_played, num_frames - frames_written)};

        samples_buffer.Push(&input_buffer[frames_written * frame_size], frames_available * frame_size);

        frames_written += frames_available;
        playing_buffer.frames_played += frames_available;

        // If that's all the frames in the current buffer, add its samples and mark it as
        // consumed
        if (playing_buffer.frames_played >= playing_buffer.frames)
            playing_buffer.consumed = true;
    }

    if (frames_written > 0) {
        std::memcpy(&last_frame[0], &input_buffer[(frames_written - 1) * frame_size], frame_size_bytes);
    }

    // update sample counts fuer audio-ins
    {
        std::scoped_lock lk{sample_count_lock};
        last_sample_count_update_time = system.CoreTiming().GetGlobalTimeNs();
        min_played_sample_count = max_played_sample_count;
        max_played_sample_count += frames_written;
    }
}

RenderOutputClock& GetRenderOutputClock() {
    static RenderOutputClock clock;
    return clock;
}

bool RenderOutputClockEnabled() {
    static const bool enabled = [] {
        const char* trace = std::getenv("EDEN_NX2_VIDEO_TRACE");
        const char* sync = std::getenv("EDEN_NX2_VIDEO_PTS_SYNC");
        return (trace != nullptr && trace[0] != '0') || sync == nullptr || sync[0] != '0';
    }();
    return enabled;
}

void SinkStream::ProcessAudioOutAndRender(std::span<s16> output_buffer, std::size_t num_frames) {
    if (num_frames == 0) {
        return;
    }
    const std::size_t num_channels = GetDeviceChannels();
    const std::size_t frame_size = num_channels;
    const std::size_t frame_size_bytes = frame_size * sizeof(s16);
    size_t frames_written{0};
    size_t actual_frames_written{0};

    if (system.IsPaused() || system.IsShuttingDown() ||
        (type == StreamType::Sysmix && !IsReady())) {
        if (system.IsShuttingDown()) {
            std::scoped_lock lk{release_mutex};
            queued_buffers.store(0);
            release_cv.notify_one();
        }
        for (size_t i = 0; i < num_frames; i++)
            std::memset(&output_buffer[i * frame_size], 0, frame_size_bytes);
        return;
    }

    if (type == StreamType::Render || type == StreamType::Sysmix) {
        RecordRequest(num_frames);
    }

    while (frames_written < num_frames) {
        if (playing_buffer.consumed || playing_buffer.frames == 0) {
            std::unique_lock lk{release_mutex};

            if (!queue.TryPop(playing_buffer)) {
                lk.unlock();
                for (size_t i = frames_written; i < num_frames; i++) {
                    if (type == StreamType::Sysmix) {
                        std::memset(&output_buffer[i * frame_size], 0, frame_size_bytes);
                    } else {
                        std::memcpy(&output_buffer[i * frame_size], last_frame.data(), frame_size_bytes);
                    }
                }
                frames_written = num_frames;
                continue;
            }

            --queued_buffers;
            lk.unlock();
            release_cv.notify_one();
        }

        const size_t frames_available = std::min<u64>(playing_buffer.frames - playing_buffer.frames_played, num_frames - frames_written);

        samples_buffer.Pop(&output_buffer[frames_written * frame_size], frames_available * frame_size);

        frames_written += frames_available;
        actual_frames_written += frames_available;
        playing_buffer.frames_played += frames_available;

        if (playing_buffer.frames_played >= playing_buffer.frames)
            playing_buffer.consumed = true;
    }

    std::memcpy(last_frame.data(), &output_buffer[(frames_written - 1) * frame_size], frame_size_bytes);

    // EDEN_NX2_AUDIO_LEVEL: log the output peak about every two seconds (is a game audible?).
    if (static const bool meter = std::getenv("EDEN_NX2_AUDIO_LEVEL") != nullptr;
        meter || type == StreamType::Sysmix) {
        for (size_t i = 0; i < num_frames * frame_size; ++i) {
            level_peak = std::max<s32>(level_peak, std::abs(static_cast<s32>(output_buffer[i])));
        }
        level_frames += num_frames;
        const u64 missing = num_frames - actual_frames_written;
        level_missing_frames += missing;
        level_short_callbacks += missing != 0;
        ++level_callbacks;
        if (level_frames >= TargetSampleRate * 2) {
            LOG_INFO(Audio, "Audio output peak over {} frames: {} of 32767", level_frames, level_peak);
            if (meter) {
                LOG_INFO(Audio, "Audio output {}: {} callbacks, {} short, {} frames missing", name,
                         level_callbacks, level_short_callbacks, level_missing_frames);
            }
            level_frames = 0;
            level_peak = 0;
            level_missing_frames = 0;
            level_short_callbacks = 0;
            level_callbacks = 0;
        }
    }

    {
        std::scoped_lock lk{sample_count_lock};
        last_sample_count_update_time = system.CoreTiming().GetGlobalTimeNs();
        min_played_sample_count = max_played_sample_count;
        max_played_sample_count += actual_frames_written;
    }

    if (RenderOutputClockEnabled() && type == StreamType::Render &&
        name == "ADSP_RenderStream-0") {
        auto& clock = GetRenderOutputClock();
        clock.played.fetch_add(actual_frames_written, std::memory_order_relaxed);
        clock.starved.fetch_add(num_frames - actual_frames_written, std::memory_order_relaxed);
    }
}

u64 SinkStream::GetExpectedPlayedSampleCount() {
    std::scoped_lock lk{sample_count_lock};
    auto cur_time{system.CoreTiming().GetGlobalTimeNs()};
    auto time_delta{cur_time - last_sample_count_update_time};
    auto exp_played_sample_count{min_played_sample_count + (TargetSampleRate * time_delta) / std::chrono::seconds{1}};

    // Add 25ms of latency in sample reporting to allow for some leeway in scheduler timings
    return std::min<u64>(exp_played_sample_count, max_played_sample_count) + TargetSampleCount * 5;
}

void SinkStream::WaitFreeSpace(std::stop_token stop_token) {
    const u32 limit = PlaybackQueueLimit();
    std::unique_lock lk{release_mutex};

    auto can_continue = [this, limit]() {
        return paused || queued_buffers < limit;
    };

    release_cv.wait_for(lk, std::chrono::milliseconds(7), can_continue);

    if (queued_buffers >= limit + RenderExtraBlocks) {
        if (!can_continue()) {
            WaitingForSpace();
        }
        release_cv.wait(lk, stop_token, can_continue);
    }
}

void SinkStream::SignalPause() {
    {
        std::scoped_lock lk{release_mutex};
        paused = true;
    }
    release_cv.notify_one();
}

} // namespace AudioCore::Sink
