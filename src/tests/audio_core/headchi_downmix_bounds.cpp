// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/command/icommand.h"
#include "audio_core/renderer/memory/memory_pool_info.h"

using namespace AudioCore;
using namespace AudioCore::Renderer;

namespace {
constexpr u32 MixCount = 8;
constexpr s32 Outside = 7000;
constexpr std::size_t Margin = 128 * TargetSampleCount;
constexpr std::array<f32, 4> Coefficients{1.0f, 0.5f, 0.25f, 0.5f};

/// Runs one 6 to 2 channel mix over eight mix buffers that hold 100, 200, ... 800, inside memory
/// that holds 7000, and returns all of that memory.
std::vector<s32> Downmix(const std::array<s8, MaxChannels>& inputs, u32 sample_count) {
    std::vector<s32> memory(Margin * 2 + MixCount * TargetSampleCount, Outside);
    const auto mix = std::span{memory}.subspan(Margin, MixCount * TargetSampleCount);
    for (u32 buffer = 0; buffer < MixCount; ++buffer) {
        std::ranges::fill(mix.subspan(buffer * TargetSampleCount, TargetSampleCount),
                          static_cast<s32>(100 * (buffer + 1)));
    }

    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    pool.SetCpuAddress(0x1000, (std::numeric_limits<u64>::max)() / 2);
    pool.SetDspAddress(0x1000);
    CommandProcessingTimeEstimatorVersion5 estimator{TargetSampleCount, MixCount};
    alignas(16) std::array<u64, 256> list{};
    CommandBuffer buffer{};
    buffer.command_list = std::span{reinterpret_cast<u8*>(list.data()), sizeof(list)};
    buffer.memory_pool = &pool;
    buffer.time_estimator = &estimator;
    buffer.GenerateDownMix6chTo2chCommand(0, inputs, 0, Coefficients);

    ADSP::AudioRenderer::CommandListProcessor processor{};
    processor.sample_count = sample_count;
    processor.target_sample_rate = TargetSampleRate;
    processor.mix_buffers = mix;
    processor.buffer_count = MixCount;
    reinterpret_cast<ICommand*>(list.data())->Process(processor);
    return memory;
}

/// Every sample of mix buffer `index` is `value`.
bool Holds(const std::vector<s32>& memory, u32 index, s32 value) {
    const auto block =
        std::span{memory}.subspan(Margin + index * TargetSampleCount, TargetSampleCount);
    return std::ranges::all_of(block, [value](s32 sample) { return sample == value; });
}

bool OutsideUntouched(const std::vector<s32>& memory) {
    const auto untouched = [](s32 sample) { return sample == Outside; };
    const std::span all{memory};
    return std::ranges::all_of(all.first(Margin), untouched) &&
           std::ranges::all_of(all.last(Margin), untouched);
}
} // namespace

TEST_CASE("The 6 to 2 channel mix leaves mix buffers that do not exist alone", "[audio]") {
    // One past the end and far past the end. Below 0 comes last: without the check it reads far
    // outside this test's memory and ends the program.
    for (const s8 missing : {s8{8}, s8{127}, s8{-1}}) {
        CAPTURE(static_cast<int>(missing));
        // Front left, front right, center, low, back left, back right.
        const auto memory = Downmix({3, missing, missing, missing, 0, 7}, TargetSampleCount);
        CHECK(Holds(memory, 3, 400 + 100 / 2)); // left: front and back, no center and no low
        CHECK(Holds(memory, 0, 0));
        CHECK(Holds(memory, 7, 0));
        for (const u32 other : {1u, 2u, 4u, 5u, 6u}) {
            CHECK(Holds(memory, other, static_cast<s32>(100 * (other + 1))));
        }
        CHECK(OutsideUntouched(memory));
    }
}

TEST_CASE("The 6 to 2 channel mix stays inside the mix buffers at any sample count", "[audio]") {
    // Blocks of twice the size: only the first four of the eight numbers are inside the memory.
    const auto memory = Downmix({0, 1, 2, 3, 4, 7}, 2 * TargetSampleCount);
    CHECK(OutsideUntouched(memory));
}

TEST_CASE("The 6 to 2 channel mix of six real channels is unchanged", "[audio]") {
    const auto memory = Downmix({0, 1, 2, 3, 4, 5}, TargetSampleCount);
    CHECK(Holds(memory, 0, 100 + 300 / 2 + 400 / 4 + 500 / 2));
    CHECK(Holds(memory, 1, 200 + 300 / 2 + 400 / 4 + 600 / 2));
    for (const u32 cleared : {2u, 3u, 4u, 5u}) {
        CHECK(Holds(memory, cleared, 0));
    }
    CHECK(Holds(memory, 6, 700));
    CHECK(Holds(memory, 7, 800));
    CHECK(OutsideUntouched(memory));
}
