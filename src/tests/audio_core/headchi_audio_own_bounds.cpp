// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/renderer/command/data_source/decode.h"
#include "audio_core/renderer/command/sink/circular_buffer.h"
#include "core/core.h"
#include "core/memory.h"

using namespace AudioCore;
using namespace AudioCore::Renderer;

TEST_CASE("A recording sink never writes past the end of the game's buffer", "[audio]") {
    constexpr std::size_t Block = 16;
    constexpr std::byte Untouched{0xCC};
    // Whole blocks, sizes that are none, and buffers smaller than one block.
    for (const u32 size : {0u, 6u, 16u, 32u, 40u, 64u}) {
        CAPTURE(size);
        std::vector<std::byte> game(size + 2 * Block, Untouched);
        std::vector<std::byte> expected(size);
        u32 pos = 0;
        std::size_t total = 0;
        for (int block = 0; block < 9; ++block) {
            std::array<std::byte, Block> samples;
            for (std::size_t i = 0; i < Block; ++i) {
                samples[i] = static_cast<std::byte>((total + i) % 199);
                if (size != 0) {
                    expected[(total + i) % size] = samples[i];
                }
            }
            total += Block;
            WriteCircular(size, pos, samples, [&](u32 at, std::span<const std::byte> part) {
                REQUIRE(at + part.size() <= size);
                std::ranges::copy(part, game.begin() + at);
            });
            CHECK(pos == (size == 0 ? 0 : total % size));
        }
        CHECK(std::ranges::equal(std::span{game}.first(size), expected));
        CHECK(std::ranges::all_of(std::span{game}.subspan(size),
                                  [](std::byte value) { return value == Untouched; }));
    }

    // The game made its buffer smaller: a position outside it is brought back in.
    u32 pos = 100;
    WriteCircular(32, pos, std::array<std::byte, 4>{},
                  [](u32 at, std::span<const std::byte>) { CHECK(at == 4); });
    CHECK(pos == 8);
}

TEST_CASE("A voice with pitch 0 stands still, one below 0 is silent", "[audio]") {
    Core::System system;
    Core::Memory::Memory memory{system};
    for (const auto quality : {SrcQuality::Low, SrcQuality::Medium, SrcQuality::High}) {
        for (const f32 pitch : {0.0f, 0.00001f, -0.001f, -1.0f}) {
            CAPTURE(static_cast<u32>(quality), pitch);
            VoiceState voice{};
            voice.wave_buffer_valid[0] = true;
            voice.sample_history.fill(1000);
            voice.fraction = 0.25f;
            std::array<WaveBufferVersion2, MaxWaveBuffers> wave_buffers{};
            // What the voice before this one left in the mix buffer.
            std::array<s32, TargetSampleCount> output;
            output.fill(123);
            const DecodeFromWaveBuffersArgs args{
                .sample_format{SampleFormat::PcmInt16},
                .output{output},
                .voice_state{&voice},
                .wave_buffers{wave_buffers},
                .channel{0},
                .channel_count{1},
                .src_quality{quality},
                .pitch{pitch},
                .source_sample_rate{TargetSampleRate},
                .target_sample_rate{TargetSampleRate},
                .sample_count{TargetSampleCount},
                .data_address{0},
                .data_size{0},
                .IsVoicePlayedSampleCountResetAtLoopPointSupported{false},
                .IsVoicePitchAndSrcSkippedSupported{false},
            };
            REQUIRE_NOTHROW(DecodeFromWaveBuffers(memory, args));
            if (pitch < 0) {
                CHECK(std::ranges::all_of(output, [](s32 value) { return value == 0; }));
            } else {
                CHECK(output.front() > 900);
                CHECK(output.front() < 1100);
                CHECK(std::ranges::all_of(output,
                                          [&](s32 value) { return value == output.front(); }));
            }
            // Nothing of the game's sound was used up.
            CHECK(voice.wave_buffer_valid[0]);
            CHECK(voice.wave_buffers_consumed == 0);
            CHECK(voice.played_sample_count == 0);
            CHECK(voice.offset == 0);
            CHECK(voice.fraction.to_float() == 0.25f);
            CHECK(std::ranges::all_of(voice.sample_history,
                                      [](s16 value) { return value == 1000; }));
        }
    }
}
