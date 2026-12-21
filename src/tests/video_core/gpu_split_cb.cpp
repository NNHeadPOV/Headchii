// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "video_core/gpu_split_cb.h"

namespace {
using VideoCommon::CbWordBatch;

constexpr u64 Method = 2;
constexpr u64 HasSegment = 1 << 5;
constexpr u64 Sink = 1 << 7;
constexpr u32 Data = 0x8e4;

TEST_CASE("GPUBack preserves the order and payload of constant buffer writes", "[gpu_split_cb]") {
    CbWordBatch batch;
    std::array<u64, 64> words;
    for (u32 i = 0; i < words.size(); ++i) {
        const u32 method = Data + (i * 7 % 16);
        const u32 value = 0xffffffffU - i * 0x1020304U;
        // IsLast and Direct are both permitted, independently of each other.
        const u64 flags = ((i & 1) << 4) | ((i & 2) << 5);
        words[i] = (u64{value} << 32) | (u64{method} << 8) | Method | flags;
    }
    for (u32 count = 1; count <= words.size(); ++count) {
        REQUIRE(batch.Decode(words.data(), count, Data, Method, HasSegment | Sink));
        for (u32 i = 0; i < count; ++i) {
            CHECK(batch.methods[i] == Data + (i * 7 % 16));
            CHECK(batch.arguments[i] == 0xffffffffU - i * 0x1020304U);
        }
    }
}

TEST_CASE("GPUBack rejects a malformed word anywhere in a constant buffer block", "[gpu_split_cb]") {
    CbWordBatch batch;
    CHECK_FALSE(batch.Decode(nullptr, 0, Data, Method, HasSegment | Sink));
    CHECK_FALSE(batch.Decode(nullptr, 65, Data, Method, HasSegment | Sink));
    std::array<u64, 64> words;
    constexpr u64 valid = Method | (u64{Data} << 8);
    words.fill(valid);
    for (auto& word : words) {
        for (u64 bad : {valid | Sink, valid | HasSegment, valid ^ 1, valid - 0x100, valid + 0x1000}) {
            word = bad;
            CHECK_FALSE(batch.Decode(words.data(), 64, Data, Method, HasSegment | Sink));
        }
        word = valid;
    }
}
} // Anonymous namespace
