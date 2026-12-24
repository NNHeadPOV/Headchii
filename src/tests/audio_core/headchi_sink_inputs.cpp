// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/memory/pool_mapper.h"
#include "audio_core/renderer/sink/circular_buffer_sink_info.h"
#include "audio_core/renderer/sink/device_sink_info.h"
#include "audio_core/renderer/upsampler/upsampler_info.h"
#include "audio_core/sink/sink_stream.h"
#include "tests/audio_core/sysmix_test_context.h"

using namespace AudioCore;
using namespace AudioCore::Renderer;

namespace {
constexpr u32 MixCount = 8;
constexpr s32 Outside = 7000;
constexpr u32 BlockBytes = TargetSampleCount * sizeof(s16);

/// Inside, one past the end, below 0, far past the end, the first and the last.
constexpr std::array<s8, MaxChannels> Inputs{3, 8, -1, 127, 0, 7};
constexpr std::array<s16, MaxChannels> Expected{400, 0, 0, 0, 100, 800};

/// Eight mix buffers with 100, 200, ... 800 in them, inside memory that holds 7000 everywhere an
/// s8 index can reach.
class MixBuffers {
public:
    MixBuffers() : memory((Margin * 2 + MixCount) * TargetSampleCount, Outside) {
        for (u32 buffer = 0; buffer < MixCount; ++buffer) {
            std::ranges::fill(Get().subspan(buffer * TargetSampleCount, TargetSampleCount),
                              static_cast<s32>(100 * (buffer + 1)));
        }
    }
    std::span<s32> Get() {
        return std::span{memory}.subspan(Margin * TargetSampleCount,
                                         MixCount * TargetSampleCount);
    }

private:
    static constexpr std::size_t Margin = 128;
    std::vector<s32> memory;
};

/// Keeps the samples it is given.
class Capture final : public ::AudioCore::Sink::SinkStream {
public:
    explicit Capture(Core::System& system_)
        : SinkStream{system_, ::AudioCore::Sink::StreamType::Render} {}
    void AppendBuffer(::AudioCore::Sink::SinkBuffer&, std::span<s16> samples) override {
        captured.assign(samples.begin(), samples.end());
    }
    std::vector<s16> captured;
};

struct Commands {
    Commands() {
        pool.SetCpuAddress(0x1000, (std::numeric_limits<u64>::max)() / 2);
        pool.SetDspAddress(0x1000);
        buffer.command_list = std::span{reinterpret_cast<u8*>(list.data()), sizeof(list)};
        buffer.memory_pool = &pool;
        buffer.time_estimator = &estimator;
    }
    /// The first command in the list. The next one made replaces it.
    template <typename T>
    T& Take() {
        buffer.size = 0;
        return *reinterpret_cast<T*>(list.data());
    }
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    CommandProcessingTimeEstimatorVersion5 estimator{TargetSampleCount, MixCount};
    CommandBuffer buffer{};
    alignas(16) std::array<u64, 256> list{};
};

ADSP::AudioRenderer::CommandListProcessor MakeProcessor(MixBuffers& mix) {
    ADSP::AudioRenderer::CommandListProcessor processor{};
    processor.sample_count = TargetSampleCount;
    processor.target_sample_rate = TargetSampleRate;
    processor.mix_buffers = mix.Get();
    processor.buffer_count = MixCount;
    return processor;
}

SinkInfoBase::InParameter Recording(u64 address, u32 size, u32 channels) {
    SinkInfoBase::InParameter in{};
    in.type = SinkInfoBase::Type::CircularBufferSink;
    in.in_use = true;
    in.circular_buffer.cpu_address = address;
    in.circular_buffer.size = size;
    in.circular_buffer.input_count = channels;
    in.circular_buffer.sample_count = TargetSampleCount;
    in.circular_buffer.inputs = Inputs;
    return in;
}
} // namespace

TEST_CASE("The recording sink records a missing mix buffer as silence", "[audio]") {
    SysmixTests::Context context;
    constexpr u64 Offset = 0x1000;
    constexpr u32 Size = MaxChannels * BlockBytes;
    std::memset(context.backing, 0xCC, SysmixTests::Context::Size);

    MixBuffers mix;
    Commands commands;
    auto processor = MakeProcessor(mix);
    processor.memory = &context.Memory();

    const PoolMapper pool_mapper{nullptr, true};
    CircularBufferSinkInfo sink;
    BehaviorInfo::ErrorInfo error{};
    SinkInfoBase::OutStatus status{};
    // More channels than there can be: six are written.
    sink.Update(error, status, Recording(SysmixTests::Context::Base + Offset, Size, 100),
                pool_mapper);
    commands.buffer.GenerateCircularBufferSinkCommand(1, sink, 0);
    auto& command = commands.Take<CircularBufferSinkCommand>();
    REQUIRE(command.input_count == MaxChannels);
    command.Process(processor);

    for (u32 channel = 0; channel < MaxChannels; ++channel) {
        CAPTURE(channel);
        std::array<s16, TargetSampleCount> block;
        std::memcpy(block.data(), context.backing + Offset + channel * BlockBytes, BlockBytes);
        CHECK(std::ranges::all_of(block, [&](s16 value) { return value == Expected[channel]; }));
    }
    const auto untouched = [](u8 value) { return value == 0xCC; };
    const std::span all{context.backing, static_cast<std::size_t>(SysmixTests::Context::Size)};
    CHECK(std::ranges::all_of(all.first(Offset), untouched));
    CHECK(std::ranges::all_of(all.subspan(Offset + Size), untouched));
}

TEST_CASE("A recording sink that starts again with a smaller buffer stays inside it", "[audio]") {
    SysmixTests::Context context;
    constexpr u64 Offset = 0x1000;
    const u64 address = SysmixTests::Context::Base + Offset;
    // Whole rounds of two channels, no whole number of blocks, and less than one block.
    for (const u32 size : {1920u, 1000u, 300u}) {
        CAPTURE(size);
        std::memset(context.backing, 0xCC, SysmixTests::Context::Size);
        MixBuffers mix;
        Commands commands;
        auto processor = MakeProcessor(mix);
        processor.memory = &context.Memory();

        const PoolMapper pool_mapper{nullptr, true};
        CircularBufferSinkInfo sink;
        BehaviorInfo::ErrorInfo error{};
        SinkInfoBase::OutStatus status{};
        // 19 rounds into a large buffer: the position is 18240. Then the game stops the sink.
        auto in = Recording(address, 20'480, 2);
        sink.Update(error, status, in, pool_mapper);
        for (int round = 0; round < 19; ++round) {
            sink.UpdateForCommandGeneration();
        }
        const auto& state =
            *reinterpret_cast<const SinkInfoBase::CircularBufferState*>(sink.GetState());
        REQUIRE(state.current_pos == 18'240);
        in.in_use = false;
        sink.Update(error, status, in, pool_mapper);

        in = Recording(address, size, 2);
        for (int round = 0; round < 6; ++round) {
            CAPTURE(round);
            sink.Update(error, status, in, pool_mapper);
            // What the game is told, too: it reads its buffer there.
            CHECK(status.writeOffset < size);
            commands.buffer.GenerateCircularBufferSinkCommand(1, sink, 0);
            auto& command = commands.Take<CircularBufferSinkCommand>();
            CHECK(command.pos < size);
            command.Process(processor);
            sink.UpdateForCommandGeneration();
            CHECK(command.pos == static_cast<u32>(state.current_pos));
        }
        const auto untouched = [](u8 value) { return value == 0xCC; };
        const std::span all{context.backing, static_cast<std::size_t>(SysmixTests::Context::Size)};
        CHECK(std::ranges::all_of(all.first(Offset), untouched));
        CHECK(std::ranges::none_of(all.subspan(Offset, size), untouched));
        CHECK(std::ranges::all_of(all.subspan(Offset + size), untouched));
    }
}

TEST_CASE("The device sink plays a missing mix buffer as silence", "[audio]") {
    Core::System system;
    const auto stream = std::make_unique<Capture>(system);
    MixBuffers mix;
    Commands commands;
    auto processor = MakeProcessor(mix);
    processor.stream = stream.get();

    SinkInfoBase::InParameter in{};
    in.type = SinkInfoBase::Type::DeviceSink;
    in.in_use = true;
    in.device.input_count = MaxChannels;
    in.device.inputs = Inputs;
    const PoolMapper pool_mapper{nullptr, true};
    BehaviorInfo::ErrorInfo error{};
    SinkInfoBase::OutStatus status{};

    const auto check_played = [&] {
        REQUIRE(stream->captured.size() == TargetSampleCount * MaxChannels);
        for (u32 channel = 0; channel < MaxChannels; ++channel) {
            CAPTURE(channel);
            bool same = true;
            for (u32 i = 0; i < TargetSampleCount; ++i) {
                same &= stream->captured[i * MaxChannels + channel] == Expected[channel];
            }
            CHECK(same);
        }
    };

    SECTION("straight from the mix buffers") {
        DeviceSinkInfo sink;
        sink.Update(error, status, in, pool_mapper);
        commands.buffer.GenerateDeviceSinkCommand(1, 0, sink, 0, mix.Get());
        commands.Take<DeviceSinkCommand>().Process(processor);
        check_played();
    }
    SECTION("from the upsampler, whose buffer is only known by its start") {
        DeviceSinkInfo sink;
        sink.Update(error, status, in, pool_mapper);
        UpsamplerInfo upsampler{};
        upsampler.sample_count = TargetSampleCount;
        upsampler.samples_pos = CpuAddr(mix.Get().data());
        sink.GetDeviceState()->upsampler_info = &upsampler;
        commands.buffer.GenerateDeviceSinkCommand(1, 0, sink, 0, mix.Get());
        commands.Take<DeviceSinkCommand>().Process(processor);
        check_played();
        sink.GetDeviceState()->upsampler_info = nullptr;
    }
    SECTION("more channels than there can be") {
        in.device.input_count = 100;
        DeviceSinkInfo sink;
        sink.Update(error, status, in, pool_mapper);
        commands.buffer.GenerateDeviceSinkCommand(1, 0, sink, 0, mix.Get());
        auto& command = commands.Take<DeviceSinkCommand>();
        REQUIRE(command.input_count == MaxChannels);
        command.Process(processor);
        check_played();

        UpsamplerInfo upsampler{};
        commands.buffer.GenerateUpsampleCommand(1, 0, upsampler, 100, Inputs, MixCount,
                                                TargetSampleCount, TargetSampleRate);
        CHECK(upsampler.input_count == MaxChannels);
        CHECK(upsampler.inputs[5] == 7);
    }
    SECTION("no channel at all") {
        in.device.input_count = 0;
        DeviceSinkInfo sink;
        sink.Update(error, status, in, pool_mapper);
        commands.buffer.GenerateDeviceSinkCommand(1, 0, sink, 0, mix.Get());
        commands.Take<DeviceSinkCommand>().Process(processor);
        CHECK(stream->captured.empty());
        CHECK(stream->GetSystemChannels() == 2);
    }
}
