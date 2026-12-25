// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bitset>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/common_types.h"
#include "video_core/headchi_bind_plan.h"

namespace {

using namespace Headchii::BindPlan;

constexpr u32 Flag = 8; ///< the flag of stream 0

/// Maps the pages it is told to; anything else is not mapped.
struct FakeMemory {
    struct TranslationMemo {
        u64 unused{};
    };
    struct TranslationMemoStats {};

    std::optional<DAddr> GpuToCpuAddress(GPUVAddr address) const {
        const auto it = pages.find(address >> 12);
        return it == pages.end() ? std::nullopt : std::optional<DAddr>{it->second + address % 4096};
    }
    std::optional<DAddr> GpuToCpuAddressMemo(GPUVAddr address, TranslationMemo&,
                                             TranslationMemoStats&) const {
        ++lookups;
        return GpuToCpuAddress(address);
    }
    u64 MapSerial() const {
        return serial;
    }
    size_t GetID() const {
        return id;
    }
    bool IsWithinGPUAddressRange(GPUVAddr address) const {
        return address < limit;
    }
    size_t MaxContinuousRange(GPUVAddr, size_t size) const {
        return size < continuous ? size : continuous;
    }

    std::map<u64, DAddr> pages;
    u64 serial{1};
    size_t id{1};
    GPUVAddr limit{u64{1} << 40};
    size_t continuous{4096};
    mutable u32 lookups{};
};

struct Stream {
    u32 enable{};
    GPUVAddr address{};
    GPUVAddr Address() const {
        return address;
    }
};
struct ConstBuffer {
    bool enabled{};
    GPUVAddr address{};
    u32 size{};
};
struct IndexBuffer {
    GPUVAddr begin{};
    GPUVAddr end{};
    u32 first{};
    u32 count{};
    GPUVAddr StartAddress() const {
        return begin;
    }
    GPUVAddr EndAddress() const {
        return end;
    }
    size_t FormatSizeInBytes() const {
        return 2;
    }
};
struct DrawManagerState {
    std::vector<u8> inline_index_draw_indexes;
    IndexBuffer index_buffer;
};
struct IndirectParams {
    bool include_count{};
    GPUVAddr count_start_address{};
    GPUVAddr indirect_start_address{};
    size_t buffer_size{};
};

struct FakeInputs {
    const std::bitset<64>& Dirty() const {
        return flags;
    }
    bool NativeTuring() const {
        return native;
    }
    const Stream& VertexStream(u32 index) const {
        return streams[index];
    }
    const Stream& VertexStreamLimit(u32 index) const {
        return limits[index];
    }
    u64 NativeVertexStreamSize(u32 index) const {
        return sizes[index];
    }
    const DrawManagerState& DrawState() const {
        return draw;
    }
    const IndirectParams* DrawIndirect() const {
        return indirect ? &*indirect : nullptr;
    }
    const ConstBuffer& StageConstBuffer(u32 stage, u32 index) const {
        return cbufs[stage][index];
    }

    void SetStream(u32 index, GPUVAddr address, u32 size) {
        streams[index] = {1, address};
        limits[index] = {0, address + size - 1};
        sizes[index] = size;
        flags[Flag + index] = true;
    }

    std::bitset<64> flags;
    bool native{true};
    std::array<Stream, Streams> streams{};
    std::array<Stream, Streams> limits{};
    std::array<u64, Streams> sizes{};
    DrawManagerState draw{};
    std::optional<IndirectParams> indirect;
    std::array<std::array<ConstBuffer, Uniforms>, Stages> cbufs{};
};

struct Fixture {
    Fixture() {
        memory.pages = {{0x10, 0x7000}, {0x11, 0x9000}, {0x20, 0xA000}};
        g_stats = {};
        g_differ_session = 0;
    }
    ~Fixture() {
        g_stats = {};
        g_differ_session = 0;
    }
    void WorkOut(bool is_indexed = false) {
        planner.WorkOutGeometry(inputs, memory, Flag, is_indexed, plan);
    }
    FakeMemory memory;
    FakeInputs inputs;
    Planner<FakeMemory> planner;
    Geometry plan;
};

} // namespace

TEST_CASE("Bind plan: the switch takes 1 and 2 only", "[video_core]") {
    REQUIRE(ParseMode(nullptr) == Off);
    REQUIRE(ParseMode("") == Off);
    REQUIRE(ParseMode("0") == Off);
    REQUIRE(ParseMode("1") == Use);
    REQUIRE(ParseMode("2") == Check);
    REQUIRE(ParseMode("3") == Off);
    REQUIRE(ParseMode("12") == Off);
}

TEST_CASE("Bind plan: vertex streams in both size forms", "[video_core]") {
    Fixture f;
    f.inputs.SetStream(0, 0x10010, 0x100);
    f.inputs.SetStream(3, 0x20000, 0x40);
    f.inputs.SetStream(5, 0x55000, 0x40); // not mapped
    f.inputs.SetStream(6, 0x10000, 0);
    f.inputs.native = GENERATE(true, false);
    f.WorkOut();
    REQUIRE(f.plan.vertex[0] == Range{0x7010, 0x100});
    REQUIRE(f.plan.vertex[1] == Range{});
    REQUIRE(f.plan.vertex[3] == Range{0xA000, 0x40});
    REQUIRE(f.plan.vertex[5] == Range{});
    REQUIRE(f.plan.vertex[6] == Range{});
}

TEST_CASE("Bind plan: large streams stop where the mapping does", "[video_core]") {
    Fixture f;
    f.inputs.SetStream(0, 0x10000, 64 << 20);
    f.inputs.SetStream(1, 0x10000, (64 << 20) - 1);
    f.WorkOut();
    REQUIRE(f.plan.vertex[0] == Range{0x7000, 4096});
    REQUIRE(f.plan.vertex[1] == Range{0x7000, (64 << 20) - 1});
    f.memory.limit = 0x10100;
    f.inputs.SetStream(1, 0x10000, 0x200); // ends past the address space
    f.memory.continuous = 0x100;
    f.WorkOut();
    REQUIRE(f.plan.vertex[1] == Range{0x7000, 0x100});
}

TEST_CASE("Bind plan: only changed streams, all of them when anything else moved", "[video_core]") {
    Fixture f;
    f.inputs.SetStream(0, 0x10000, 0x10);
    f.inputs.SetStream(1, 0x11000, 0x10);
    f.WorkOut();
    REQUIRE(g_stats.whole == 1);
    f.inputs.flags.reset(); // the cache stored them

    f.inputs.SetStream(1, 0x20000, 0x20);
    f.memory.lookups = 0;
    f.WorkOut();
    REQUIRE(f.memory.lookups == 1);
    REQUIRE(f.plan.vertex[0] == Range{0x7000, 0x10});
    REQUIRE(f.plan.vertex[1] == Range{0xA000, 0x20});
    REQUIRE(g_stats.whole == 1);
    f.inputs.flags.reset();

    SECTION("a map change") {
        f.memory.pages[0x10] = 0xC000;
        ++f.memory.serial;
        f.WorkOut();
        REQUIRE(f.plan.vertex[0] == Range{0xC000, 0x10});
    }
    SECTION("a lent draw took flags the planner has not seen") {
        f.inputs.streams[0].enable = 0;
        f.planner.Forget();
        f.WorkOut();
        REQUIRE(f.plan.vertex[0] == Range{});
    }
    SECTION("another address space") {
        f.memory.id = 2;
        f.WorkOut();
    }
    SECTION("another engine") {
        FakeInputs other = f.inputs;
        f.planner.WorkOutGeometry(other, f.memory, Flag, false, f.plan);
    }
    REQUIRE(g_stats.whole == 2);
}

TEST_CASE("Bind plan: the index buffer follows its count without a flag", "[video_core]") {
    Fixture f;
    f.inputs.draw.index_buffer = {0x10000, 0x10100, 2, 10};
    f.WorkOut(true);
    REQUIRE(f.plan.index == Range{0x7000, 24});
    f.inputs.draw.index_buffer.count = 1000;
    f.WorkOut(false);
    REQUIRE(f.plan.index == Range{0x7000, 24});
    f.WorkOut(true);
    REQUIRE(f.plan.index == Range{0x7000, 0x100});
    f.inputs.draw.inline_index_draw_indexes = {1, 2};
    f.WorkOut(true);
    REQUIRE(f.plan.index == Range{});
}

TEST_CASE("Bind plan: indirect words", "[video_core]") {
    Fixture f;
    f.inputs.indirect = IndirectParams{true, 0x10004, 0x20008, 20};
    f.WorkOut();
    REQUIRE(f.plan.count == Range{0x7004, 4});
    REQUIRE(f.plan.indirect == Range{0xA008, 20});
    f.inputs.indirect = IndirectParams{false, 0x10004, 0x55000, 20};
    f.WorkOut();
    REQUIRE(f.plan.count == Range{});
    REQUIRE(f.plan.indirect == Range{});
}

TEST_CASE("Bind plan: uniform buffers of the enabled slots", "[video_core]") {
    Fixture f;
    UniformRanges out{};
    out[2][4] = {1, 1};
    f.inputs.cbufs[2][0] = {true, 0x10100, 0x80};
    f.inputs.cbufs[2][1] = {false, 0x10100, 0x80};
    f.inputs.cbufs[2][3] = {true, 0x55000, 0x80};
    f.planner.WorkOutUniforms(f.inputs, f.memory, 2, 0b1011, out);
    REQUIRE(out[2][0] == Range{0x7100, 0x80});
    REQUIRE(out[2][1] == Range{});
    REQUIRE(out[2][3] == Range{});
    REQUIRE(out[2][4] == Range{1, 1}); // not enabled: left alone
}

TEST_CASE("Bind plan: differences are counted and logged a limited number of times",
          "[video_core]") {
    const Fixture f;
    REQUIRE_FALSE(Compare(Vertex, true));
    u32 logged = 0;
    for (int i = 0; i < 20; ++i) {
        logged += Compare(Uniform, false) ? 1 : 0;
    }
    REQUIRE(logged == 16);
    REQUIRE(g_stats.compared[Vertex] == 1);
    REQUIRE(g_stats.differ[Vertex] == 0);
    REQUIRE(g_stats.differ[Uniform] == 20);
    REQUIRE(Describe(g_stats, Check, 10.0).find("uniform 20/20; this session 20") !=
            std::string::npos);
    REQUIRE(Describe(g_stats, Use, 10.0).find("differ") == std::string::npos);
}
