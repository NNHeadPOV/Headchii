// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/command/data_source/decode.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/memory/pool_mapper.h"
#include "audio_core/renderer/sink/circular_buffer_sink_info.h"
#include "audio_core/renderer/sink/device_sink_info.h"
#include "audio_core/sink/sink_stream.h"
#include "tests/audio_core/sysmix_test_context.h"

using namespace AudioCore::Renderer;

namespace {
constexpr u32 SampleCount = AudioCore::TargetSampleCount;
constexpr u32 BlockBytes = SampleCount * sizeof(s16);
constexpr u32 MixCount = 2;

/// Two mix buffers, with 100 and 200 in them, and a command list that uses them.
struct CommandList {
    explicit CommandList(SysmixTests::Context& context) : mix(MixCount * SampleCount, 100) {
        std::ranges::fill(std::span{mix}.subspan(SampleCount), 200);
        pool.SetCpuAddress(0x1000, (std::numeric_limits<u64>::max)() / 2);
        pool.SetDspAddress(0x1000);
        buffer.command_list = std::span{reinterpret_cast<u8*>(list.data()), sizeof(list)};
        buffer.memory_pool = &pool;
        buffer.time_estimator = &estimator;
        processor.system = &context.system;
        processor.memory = &context.Memory();
        processor.sample_count = SampleCount;
        processor.target_sample_rate = AudioCore::TargetSampleRate;
        processor.mix_buffers = mix;
        processor.buffer_count = MixCount;
    }

    /// Runs the list the way the audio thread does, then empties it.
    void Run() {
        processor.commands = reinterpret_cast<u8*>(list.data());
        processor.commands_buffer_size = buffer.size;
        processor.command_count = buffer.count;
        processor.processed_command_count = 0;
        processor.Process(0);
        buffer.size = 0;
        buffer.count = 0;
    }

    std::vector<s32> mix;
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    CommandProcessingTimeEstimatorVersion5 estimator{SampleCount, MixCount};
    CommandBuffer buffer{};
    alignas(16) std::array<u64, 256> list{};
    AudioCore::ADSP::AudioRenderer::CommandListProcessor processor{};
};

/// The real stream, which also keeps a copy of the last block it was given.
class RenderStream final : public AudioCore::Sink::SinkStream {
public:
    explicit RenderStream(Core::System& system_)
        : SinkStream{system_, AudioCore::Sink::StreamType::Render} {}

    void AppendBuffer(AudioCore::Sink::SinkBuffer& buffer, std::span<s16> samples) override {
        last_block.assign(samples.begin(), samples.end());
        SinkStream::AppendBuffer(buffer, samples);
    }

    std::vector<s16> last_block;
};
} // namespace

TEST_CASE("An output without channels plays silence and keeps the pace", "[audio]") {
    SysmixTests::Context context;
    RenderStream stream{context.system};
    CommandList commands{context};
    commands.processor.stream = &stream;
    const PoolMapper pool_mapper{nullptr, true};
    BehaviorInfo::ErrorInfo error{};
    SinkInfoBase::OutStatus status{};
    SinkInfoBase::InParameter in{};
    in.type = SinkInfoBase::Type::DeviceSink;
    in.in_use = true;
    in.device.inputs = {0, 1};

    const auto play = [&](u32 channels) {
        in.device.input_count = channels;
        DeviceSinkInfo sink;
        sink.Update(error, status, in, pool_mapper);
        commands.buffer.GenerateDeviceSinkCommand(1, 0, sink, 0, commands.mix);
        commands.Run();
    };

    play(2);
    REQUIRE(stream.last_block.size() == SampleCount * 2);
    CHECK(stream.last_block[0] == 100);
    CHECK(stream.last_block[1] == 200);
    CHECK(stream.GetQueueSize() == 1);

    // The renderer waits for nothing but this queue: without a block it would run too fast.
    play(0);
    REQUIRE(stream.GetQueueSize() == 2);
    CHECK(stream.last_block.size() == SampleCount);
    CHECK(std::ranges::all_of(stream.last_block, [](s16 value) { return value == 0; }));
    CHECK(stream.GetSystemChannels() == 1);
}

TEST_CASE("A voice that is far too fast is silent", "[audio]") {
    using AudioCore::SrcQuality;
    SysmixTests::Context context;
    for (const auto quality : {SrcQuality::Low, SrcQuality::Medium, SrcQuality::High}) {
        // 67 still fits into the decoder's buffer. At 17895698 the samples needed for one block are
        // 224 more than 32 bits can count.
        for (const f32 pitch : {67.0f, 68.0f, 1000.0f, 17895698.0f, 1.0e30f,
                                std::numeric_limits<f32>::quiet_NaN()}) {
            CAPTURE(static_cast<u32>(quality), pitch);
            VoiceState voice{};
            voice.sample_history.fill(1000);
            voice.fraction = 0.25f;
            std::array<AudioCore::WaveBufferVersion2, AudioCore::MaxWaveBuffers> wave_buffers{};
            // What the voice before this one left in the mix buffer.
            std::array<s32, SampleCount> output;
            output.fill(123);
            const DecodeFromWaveBuffersArgs args{
                .sample_format{AudioCore::SampleFormat::PcmInt16},
                .output{output},
                .voice_state{&voice},
                .wave_buffers{wave_buffers},
                .channel{0},
                .channel_count{1},
                .src_quality{quality},
                .pitch{pitch},
                .source_sample_rate{AudioCore::TargetSampleRate},
                .target_sample_rate{AudioCore::TargetSampleRate},
                .sample_count{SampleCount},
                .data_address{0},
                .data_size{0},
                .IsVoicePlayedSampleCountResetAtLoopPointSupported{false},
                .IsVoicePitchAndSrcSkippedSupported{false},
            };
            DecodeFromWaveBuffers(context.Memory(), args);
            if (pitch == 67.0f) {
                // Decoded as always: it starts with the samples kept from the last block.
                CHECK(output.front() != 0);
                CHECK(output.front() != 123);
                continue;
            }
            // REQUIRE, because without the check the decoder would never return at 17895698.
            REQUIRE(std::ranges::all_of(output, [](s32 value) { return value == 0; }));
            CHECK(voice.fraction.to_float() == 0.25f);
            CHECK(voice.sample_history.front() == 1000);
        }
    }
}

TEST_CASE("The commands after a recording run, and the recording runs once", "[audio]") {
    SysmixTests::Context context;
    constexpr u8 Untouched = 0xCC;
    constexpr u32 Size = 4 * BlockBytes;
    constexpr std::array<u64, 2> Offsets{0x1000, 0x3000};
    std::memset(context.backing, Untouched, SysmixTests::Context::Size);

    CommandList commands{context};
    const PoolMapper pool_mapper{nullptr, true};
    BehaviorInfo::ErrorInfo error{};
    SinkInfoBase::OutStatus status{};
    std::array<CircularBufferSinkInfo, 2> sinks;
    for (std::size_t i = 0; i < sinks.size(); ++i) {
        SinkInfoBase::InParameter in{};
        in.type = SinkInfoBase::Type::CircularBufferSink;
        in.in_use = true;
        in.circular_buffer.cpu_address = SysmixTests::Context::Base + Offsets[i];
        in.circular_buffer.size = Size;
        in.circular_buffer.input_count = MixCount;
        in.circular_buffer.sample_count = SampleCount;
        in.circular_buffer.inputs = {0, 1};
        sinks[i].Update(error, status, in, pool_mapper);
        commands.buffer.GenerateCircularBufferSinkCommand(1, sinks[i], 0);
    }
    commands.buffer.GenerateClearMixCommand(1);
    REQUIRE(commands.buffer.count == 3);
    commands.Run();

    CHECK(commands.processor.GetRemainingCommandCount() == 0);
    for (const u64 offset : Offsets) {
        CAPTURE(offset);
        std::array<s16, SampleCount * MixCount> recorded;
        std::memcpy(recorded.data(), context.backing + offset, sizeof(recorded));
        const std::span samples{recorded};
        CHECK(std::ranges::all_of(samples.first(SampleCount), [](s16 v) { return v == 100; }));
        CHECK(std::ranges::all_of(samples.subspan(SampleCount), [](s16 v) { return v == 200; }));
        // One block for each channel, and no more.
        const std::span rest{context.backing + offset + sizeof(recorded), Size - sizeof(recorded)};
        CHECK(std::ranges::all_of(rest, [](u8 value) { return value == Untouched; }));
    }
    // The last command cleared the mix buffers.
    CHECK(std::ranges::all_of(commands.mix, [](s32 value) { return value == 0; }));
}
