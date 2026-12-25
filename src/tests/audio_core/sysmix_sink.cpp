// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "audio_core/sink/null_sink.h"
#include "common/settings.h"
#include "tests/audio_core/sysmix_test_context.h"

TEST_CASE("sysmix sink admission is bounded and preserves samples on rejection", "[sysmix_sink]") {
    SysmixTests::Context context;
    auto owned_stream = std::make_unique<SysmixTests::Stream>(
        context.system, AudioCore::Sink::StreamType::Sysmix, 2, true);
    auto& stream = *owned_stream;
    stream.SetSystemVolume(1.0f / Settings::Volume());
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    std::array<s16, 480> samples{};
    for (s16 value = 1; value <= 3; ++value) {
        samples.fill(value);
        REQUIRE(stream.TryAppendOutputBlock(block, samples));
    }
    REQUIRE(stream.GetQueueSize() == 3);
    samples.fill(99);
    REQUIRE_FALSE(stream.TryAppendOutputBlock(block, samples));
    REQUIRE(samples.front() == 99);
    std::array<s16, 480> output{};
    for (s16 value = 1; value <= 3; ++value) {
        stream.ProcessAudioOutAndRender(output, 240);
        REQUIRE(std::ranges::all_of(output, [value](s16 sample) { return sample == value; }));
    }
    REQUIRE(stream.GetQueueSize() == 0);
    stream.ProcessAudioOutAndRender(output, 240);
    REQUIRE(std::ranges::all_of(output, [](s16 sample) { return sample == 0; }));
    REQUIRE(stream.TryAppendOutputBlock(block, samples));
    stream.MarkFaulted();
    stream.ProcessAudioOutAndRender(output, 240);
    REQUIRE(std::ranges::all_of(output, [](s16 sample) { return sample == 0; }));
    REQUIRE_FALSE(stream.TryAppendOutputBlock(block, samples));
}

TEST_CASE("sysmix sink rejects invalid blocks and unavailable backends", "[sysmix_sink]") {
    SysmixTests::Context context;
    auto owned_stream = std::make_unique<SysmixTests::Stream>(
        context.system, AudioCore::Sink::StreamType::Sysmix, 2, false);
    auto& stream = *owned_stream;
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    std::array<s16, 480> samples{};
    REQUIRE_FALSE(stream.TryAppendOutputBlock(block, samples));
    stream.ready = true;
    block.frames = 241;
    REQUIRE_FALSE(stream.TryAppendOutputBlock(block, samples));
    block.frames = 240;
    REQUIRE_FALSE(stream.TryAppendOutputBlock(block, std::span{samples}.first(479)));
    REQUIRE(stream.GetQueueSize() == 0);
    AudioCore::Sink::NullSink null{"auto"};
    auto* discard = null.AcquireSinkStream(context.system, 2, "discard", AudioCore::Sink::StreamType::Out);
    REQUIRE(discard->IsReady());
    for (u32 i = 0; i < 20; ++i) {
        REQUIRE(discard->TryAppendOutputBlock(block, samples));
    }
    REQUIRE(discard->GetQueueSize() == 0);
}

TEST_CASE("sysmix sink converts stereo to host channels without losing block alignment", "[sysmix_sink]") {
    SysmixTests::Context context;
    auto owned_stream = std::make_unique<SysmixTests::Stream>(
        context.system, AudioCore::Sink::StreamType::Sysmix, 6, true);
    auto& stream = *owned_stream;
    stream.SetSystemVolume(1.0f / Settings::Volume());
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    std::array<s16, 480> samples{};
    for (std::size_t i = 0; i < 240; ++i) {
        samples[i * 2] = 100;
        samples[i * 2 + 1] = -100;
    }
    REQUIRE(stream.TryAppendOutputBlock(block, samples));
    std::array<s16, 1440> output{};
    stream.ProcessAudioOutAndRender(output, 240);
    for (std::size_t i = 0; i < 240; ++i) {
        REQUIRE(output[i * 6] == 100);
        REQUIRE(output[i * 6 + 1] == -100);
        for (std::size_t channel = 2; channel < 6; ++channel) {
            REQUIRE(output[i * 6 + channel] == 0);
        }
    }
}

TEST_CASE("sysmix sink publishes samples before concurrently consumed metadata", "[sysmix_sink]") {
    SysmixTests::Context context;
    auto owned_stream = std::make_unique<SysmixTests::Stream>(
        context.system, AudioCore::Sink::StreamType::Sysmix, 2, true);
    auto& stream = *owned_stream;
    stream.SetSystemVolume(1.0f / Settings::Volume());
    constexpr u32 Blocks = 1000;
    std::atomic<bool> done{}, mismatch{};
    std::atomic<u32> consumed{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    std::jthread consumer{[&] {
        std::array<s16, 480> output{};
        u32 expected = 1;
        while ((!done || stream.GetQueueSize() != 0) &&
               std::chrono::steady_clock::now() < deadline) {
            stream.ProcessAudioOutAndRender(output, 240);
            if (output.front() == 0) {
                if (!std::ranges::all_of(output, [](s16 value) { return value == 0; })) {
                    mismatch = true;
                }
                continue;
            }
            if (!std::ranges::all_of(output, [expected](s16 value) {
                    return static_cast<u32>(value) == expected;
                })) {
                mismatch = true;
            }
            ++expected;
            ++consumed;
        }
    }};
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    for (u32 index = 1; index <= Blocks; ++index) {
        std::array<s16, 480> samples{};
        samples.fill(static_cast<s16>(index));
        bool accepted{};
        while (!(accepted = stream.TryAppendOutputBlock(block, samples)) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        if (!accepted) {
            mismatch = true;
            break;
        }
    }
    done = true;
    consumer.join();
    REQUIRE_FALSE(mismatch.load());
    REQUIRE(consumed.load() == Blocks);
    REQUIRE(stream.GetQueueSize() == 0);
}

TEST_CASE("legacy output and renderer sinks preserve FIFO volume and repeated-frame underrun", "[sysmix_sink]") {
    SysmixTests::Context context;
    for (const auto type : {AudioCore::Sink::StreamType::Out, AudioCore::Sink::StreamType::Render}) {
        auto owned_stream = std::make_unique<SysmixTests::Stream>(context.system, type, 2, true);
        auto& stream = *owned_stream;
        stream.SetSystemVolume(0.5f);
        AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
        std::array<s16, 480> samples{};
        samples.fill(2000);
        stream.AppendBuffer(block, samples);
        samples.fill(-4000);
        stream.AppendBuffer(block, samples);
        REQUIRE(stream.GetQueueSize() == 2);
        std::array<s16, 480> output{};
        stream.ProcessAudioOutAndRender(output, 240);
        REQUIRE(std::ranges::all_of(output, [](s16 value) { return value == 1000; }));
        stream.ProcessAudioOutAndRender(output, 240);
        REQUIRE(std::ranges::all_of(output, [](s16 value) { return value == -2000; }));
        REQUIRE(stream.GetQueueSize() == 0);
        stream.ProcessAudioOutAndRender(output, 240);
        REQUIRE(std::ranges::all_of(output, [](s16 value) { return value == -2000; }));
    }
}

namespace {
/// What a sound device does: ask for `frames` at once, `times` times in a row.
void Ask(AudioCore::Sink::SinkStream& stream, u32 frames, u32 times) {
    std::vector<s16> output(std::size_t{frames} * stream.GetDeviceChannels());
    for (u32 i = 0; i < times; ++i) {
        stream.ProcessAudioOutAndRender(output, frames);
    }
}

std::unique_ptr<SysmixTests::Stream> MakeStream(SysmixTests::Context& context,
                                                AudioCore::Sink::StreamType type, u32 channels) {
    auto stream = std::make_unique<SysmixTests::Stream>(context.system, type, channels, true);
    if (type == AudioCore::Sink::StreamType::Render) {
        stream->SetRingSize(4);
    }
    stream->Start();
    return stream;
}
} // namespace

TEST_CASE("playback queue follows the blocks the device asks for", "[sysmix_sink]") {
    struct Case {
        u32 request;
        u32 sysmix;
        u32 render;
    };
    // Up to 10 ms (480 frames, or a few more after a rate conversion) nothing changes.
    for (const Case& expected :
         {Case{128, 3, 4}, Case{240, 3, 4}, Case{480, 3, 4}, Case{481, 3, 4}, Case{496, 3, 4},
          Case{512, 4, 4}, Case{960, 5, 5}, Case{1024, 6, 6}, Case{2048, 10, 10}}) {
        CAPTURE(expected.request);
        SysmixTests::Context context;
        const auto sysmix = MakeStream(context, AudioCore::Sink::StreamType::Sysmix, 2);
        const auto render = MakeStream(context, AudioCore::Sink::StreamType::Render, 2);
        REQUIRE(sysmix->PlaybackQueueLimit() == 3);
        REQUIRE(render->PlaybackQueueLimit() == 4);
        Ask(*sysmix, expected.request, 3);
        Ask(*render, expected.request, 3);
        REQUIRE(sysmix->PlaybackQueueLimit() == expected.sysmix);
        REQUIRE(render->PlaybackQueueLimit() == expected.render);
        REQUIRE(sysmix->RefillBlocks() == (expected.request <= 496 ? 1U : expected.sysmix));
    }
}

TEST_CASE("playback queue ignores a single large request of a normal device", "[sysmix_sink]") {
    SysmixTests::Context context;
    for (const auto type :
         {AudioCore::Sink::StreamType::Sysmix, AudioCore::Sink::StreamType::Render}) {
        const auto stream = MakeStream(context, type, 2);
        const u32 normal = stream->PlaybackQueueLimit();
        // Windows asks for the whole buffer when a stream starts, and for two blocks at once after
        // a late callback.
        Ask(*stream, 1056, 1);
        REQUIRE(stream->PlaybackQueueLimit() == normal);
        for (u32 late = 0; late < 40; ++late) {
            Ask(*stream, 480, 15);
            Ask(*stream, 960, 1);
            REQUIRE(stream->PlaybackQueueLimit() == normal);
            REQUIRE(stream->RefillBlocks() == 1);
        }
    }
}

TEST_CASE("playback queue returns to normal after a change of device", "[sysmix_sink]") {
    SysmixTests::Context context;
    for (const auto type :
         {AudioCore::Sink::StreamType::Sysmix, AudioCore::Sink::StreamType::Render}) {
        const auto stream = MakeStream(context, type, 2);
        const u32 normal = stream->PlaybackQueueLimit();
        Ask(*stream, 1024, 2);
        REQUIRE(stream->PlaybackQueueLimit() == normal);
        Ask(*stream, 1024, 1);
        REQUIRE(stream->PlaybackQueueLimit() == 6);
        // Two windows of 512 callbacks: the large requests were in the first.
        Ask(*stream, 480, 1020);
        REQUIRE(stream->PlaybackQueueLimit() == 6);
        Ask(*stream, 480, 1);
        REQUIRE(stream->PlaybackQueueLimit() == normal);
    }
}

TEST_CASE("playback queue never outgrows the sample ring", "[sysmix_sink]") {
    SysmixTests::Context context;
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    for (const u32 channels : {2U, 6U}) {
        CAPTURE(channels);
        const auto sysmix = MakeStream(context, AudioCore::Sink::StreamType::Sysmix, channels);
        const auto render = MakeStream(context, AudioCore::Sink::StreamType::Render, channels);
        Ask(*sysmix, 48000, 3);
        Ask(*render, 48000, 3);
        // The ring holds 45 blocks of 6 channels: one is playing, the renderer may add 4.
        REQUIRE(sysmix->PlaybackQueueLimit() == (channels == 2 ? 64U : 44U));
        REQUIRE(render->PlaybackQueueLimit() == (channels == 2 ? 64U : 40U));
        std::array<s16, 480> samples{};
        for (u32 i = 0; i < sysmix->PlaybackQueueLimit(); ++i) {
            REQUIRE(sysmix->TryAppendOutputBlock(block, samples));
        }
        REQUIRE_FALSE(sysmix->TryAppendOutputBlock(block, samples));
    }
}

TEST_CASE("renderer stops at the extra blocks and goes on when there is room", "[sysmix_sink]") {
    for (const u32 request : {480U, 1024U}) {
        CAPTURE(request);
        SysmixTests::Context context;
        const auto stream = MakeStream(context, AudioCore::Sink::StreamType::Render, 2);
        Ask(*stream, request, 3);
        const u32 limit = stream->PlaybackQueueLimit();
        REQUIRE(limit == (request == 480 ? 4U : 6U));
        AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
        std::array<s16, 480> samples{};
        // Up to 3 blocks over the limit the wait ends by itself after 7 ms.
        while (stream->GetQueueSize() < limit + 3) {
            stream->AppendBuffer(block, samples);
            stream->WaitFreeSpace({});
        }
        stream->AppendBuffer(block, samples);
        std::atomic<bool> released{};
        std::jthread renderer{[&](std::stop_token token) {
            stream->WaitFreeSpace(token);
            released = true;
        }};
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        REQUIRE_FALSE(released.load());
        while (stream->GetQueueSize() >= limit) {
            Ask(*stream, 240, 1);
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (!released && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        REQUIRE(released.load());
    }
}
