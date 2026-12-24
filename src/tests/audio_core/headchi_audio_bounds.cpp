// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/command/mix/depop_prepare.h"
#include "audio_core/renderer/command/resample/resample.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/performance/performance_manager.h"
#include "audio_core/renderer/voice/voice_state.h"

using namespace AudioCore;
using namespace AudioCore::Renderer;

namespace {
/// A pool whose addresses are the same on both sides.
MemoryPoolInfo WholeMemory() {
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    pool.SetCpuAddress(0x1000, (std::numeric_limits<u64>::max)() / 2);
    pool.SetDspAddress(0x1000);
    return pool;
}

/// Makes one DepopPrepare command, the way the renderer does, and runs it.
class Depop {
public:
    static constexpr s32 Guard = 0x5A5A5A5A;

    /// `entries` is the size of the depop buffer. Guards lie on both sides of it.
    explicit Depop(std::size_t entries)
        : memory(entries + 2 * Margin, Guard), buffer{std::span{memory}.subspan(Margin, entries)} {
        std::ranges::fill(buffer, 0);
        voice->previous_samples.fill(100);
    }

    DepopPrepareCommand& Generate(s16 count, s16 offset) {
        commands.command_list = std::span{reinterpret_cast<u8*>(list.data()), sizeof(list)};
        commands.memory_pool = &pool;
        commands.time_estimator = &estimator;
        commands.GenerateDepopPrepareCommand(1, *voice, buffer, count, offset, true);
        return *reinterpret_cast<DepopPrepareCommand*>(list.data());
    }

    bool GuardsUntouched() const {
        const auto is_guard = [](s32 value) { return value == Guard; };
        return std::ranges::all_of(std::span{memory}.first(Margin), is_guard) &&
               std::ranges::all_of(std::span{memory}.last(Margin), is_guard);
    }

    static constexpr std::size_t Margin = 64;
    std::vector<s32> memory;
    std::span<s32> buffer;
    std::unique_ptr<VoiceState> voice = std::make_unique<VoiceState>();
    MemoryPoolInfo pool = WholeMemory();
    CommandProcessingTimeEstimatorVersion5 estimator{TargetSampleCount, MaxMixBuffers};
    CommandBuffer commands{};
    alignas(16) std::array<u64, 256> list{};
    ADSP::AudioRenderer::CommandListProcessor processor{};
};
} // namespace

TEST_CASE("A voice with a negative resample ratio plays nothing", "[audio]") {
    const std::array<s16, 16> input{1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000,
                                    1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000};
    for (const auto quality : {SrcQuality::Low, SrcQuality::Medium, SrcQuality::High}) {
        CAPTURE(static_cast<u32>(quality));
        std::array<s32, 8> output;
        output.fill(123);
        Common::FixedPoint<49, 15> fraction{0.25f};
        Resample(output, input, -0.5f, fraction, static_cast<u32>(output.size()), quality);
        CHECK(std::ranges::all_of(output, [](s32 value) { return value == 123; }));
        CHECK(fraction.to_float() == 0.25f);

        Resample(output, input, 1.0f, fraction, static_cast<u32>(output.size()), quality);
        CHECK(std::ranges::all_of(output, [](s32 value) { return value > 900 && value < 1100; }));
    }
}

TEST_CASE("DepopPrepare stays inside the depop buffer", "[audio]") {
    SECTION("inside") {
        Depop depop{64};
        auto& command = depop.Generate(6, 10);
        CHECK(command.buffer_count == 6);
        CHECK(command.inputs[0] == 10);
        CHECK(command.inputs[5] == 15);
        command.Process(depop.processor);
        for (std::size_t i = 0; i < depop.buffer.size(); ++i) {
            CAPTURE(i);
            CHECK(depop.buffer[i] == (i >= 10 && i < 16 ? 100 : 0));
        }
        CHECK(depop.voice->previous_samples[5] == 0);
        CHECK(depop.voice->previous_samples[6] == 100);
    }
    SECTION("past the end") {
        Depop depop{64};
        auto& command = depop.Generate(8, 60);
        CHECK(command.inputs[3] == 63);
        CHECK(command.inputs[4] == -1);
        command.Process(depop.processor);
        CHECK(depop.buffer[63] == 100);
        CHECK(depop.voice->previous_samples[3] == 0);
        // Its sample stays with the voice: there is no place for it.
        CHECK(depop.voice->previous_samples[4] == 100);
        CHECK(depop.GuardsUntouched());
    }
    SECTION("before the start") {
        Depop depop{64};
        auto& command = depop.Generate(4, -2);
        CHECK(command.inputs[1] == -1);
        CHECK(command.inputs[2] == 0);
        command.Process(depop.processor);
        CHECK(depop.buffer[0] == 100);
        CHECK(depop.buffer[1] == 100);
        CHECK(depop.buffer[2] == 0);
        CHECK(depop.GuardsUntouched());
    }
    SECTION("an index over the 16 bits it is kept in") {
        Depop depop{33'000};
        auto& command = depop.Generate(8, 32'764);
        CHECK(command.inputs[3] == 32'767);
        CHECK(command.inputs[4] == -1);
        command.Process(depop.processor);
        CHECK(depop.buffer[32'767] == 100);
        CHECK(depop.buffer[32'768] == 0);
        CHECK(depop.GuardsUntouched());
    }
    SECTION("counts the command has no room for") {
        Depop depop{64};
        CHECK(depop.Generate(-1, 0).buffer_count == 0);
        depop.commands.size = 0;
        CHECK(depop.Generate(100, 0).buffer_count == MaxMixBuffers);
        depop.commands.size = 0;
        auto& command = depop.Generate(24, 0);
        command.buffer_count = 1000;
        command.Process(depop.processor);
        CHECK(static_cast<u32>(std::ranges::count(depop.buffer, 100)) == MaxMixBuffers);
        CHECK(depop.GuardsUntouched());
    }
}

TEST_CASE("Performance entries and details stop at the end of their buffers", "[audio]") {
    AudioRendererParameterInternal params{};
    params.voices = 2;
    params.sinks = 1;
    params.sub_mixes = 1;
    constexpr u32 entries = 5; // the four above and the final mix
    constexpr u8 guard = 0xCC;

    for (const char revision : {'4', '5'}) {
        CAPTURE(revision);
        BehaviorInfo behavior;
        behavior.SetUserLibRevision(Common::MakeMagic('R', 'E', 'V', revision));
        const bool second_version = revision == '5';
        REQUIRE(behavior.GetPerformanceMetricsDataFormat() == (second_version ? 2u : 1u));

        // One frame that is being written, two of history behind it.
        const u64 frame =
            PerformanceManager::GetRequiredBufferSizeForPerformanceMetricsPerFrame(behavior, params);
        std::vector<u64> memory((frame * 3 + 7) / 8);
        const std::span workbuffer{reinterpret_cast<u8*>(memory.data()),
                                   static_cast<std::size_t>(frame * 3)};
        const auto pool = WholeMemory();
        PerformanceManager manager;
        manager.Initialize(workbuffer, workbuffer.size(), params, behavior, pool);
        REQUIRE(manager.IsInitialized());
        const auto history = workbuffer.subspan(static_cast<std::size_t>(frame));

        PerformanceEntryAddresses addresses{};
        const auto entry = [&] {
            return manager.GetNextEntry(addresses, PerformanceEntryType::Voice, 1);
        };
        const auto detail = [&] {
            return manager.GetNextEntry(addresses, PerformanceDetailType::Unk1,
                                        PerformanceEntryType::Voice, 1);
        };
        for (int round = 0; round < 2; ++round) {
            std::ranges::fill(history, guard);
            for (u32 i = 0; i < entries; ++i) {
                CHECK(entry());
            }
            CHECK_FALSE(entry());
            CHECK_FALSE(entry());

            u32 details = 0;
            while (details < 2 * PerformanceManager::MaxDetailEntries && detail()) {
                ++details;
            }
            CHECK(details == PerformanceManager::MaxDetailEntries);
            CHECK_FALSE(detail());
            u32 unknown{};
            u32* unknown_pointer{&unknown};
            CHECK_FALSE(manager.GetNextEntry(addresses, &unknown_pointer,
                                             PerformanceSysDetailType::PcmInt16, 1));
            CHECK(std::ranges::all_of(history, [](u8 value) { return value == guard; }));

            // The next frame starts empty.
            manager.TapFrame(false, 0, 0);
        }
    }
}
