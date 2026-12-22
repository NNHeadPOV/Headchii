// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <functional>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace {

using Tegra::Engines::Maxwell3D;

class NoDma final : public Tegra::Engines::AccelerateDMAInterface {
public:
    bool BufferCopy(GPUVAddr, GPUVAddr, u64) override { return true; }
    bool BufferClear(GPUVAddr, u64, u32) override { return true; }
    bool ImageToBuffer(const Tegra::DMA::ImageCopy&, const Tegra::DMA::ImageOperand&,
                       const Tegra::DMA::BufferOperand&) override {
        return true;
    }
    bool BufferToImage(const Tegra::DMA::ImageCopy&, const Tegra::DMA::BufferOperand&,
                       const Tegra::DMA::ImageOperand&) override {
        return true;
    }
};

struct RecordedDraw {
    bool indexed{};
    u32 instances{};
    u32 first{};
    u32 count{};
    u32 base_instance{};
};

class DrawRecorder final : public VideoCore::RasterizerInterface {
public:
    Maxwell3D* engine{};
    std::vector<RecordedDraw> draws;

    void Draw(bool is_indexed, u32 instances) override {
        const auto& state = engine->draw_manager.draw_state;
        draws.push_back(RecordedDraw{
            .indexed = is_indexed,
            .instances = instances,
            .first = is_indexed ? state.index_buffer.first : state.vertex_buffer.first,
            .count = is_indexed ? state.index_buffer.count : state.vertex_buffer.count,
            .base_instance = state.base_instance,
        });
    }
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&& func) override { func(); }
    void SyncOperation(std::function<void()>&& func) override { func(); }
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override { return false; }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(PAddr, u64) override {}
    bool OnCPUWrite(PAddr, u64) override { return false; }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override { return dma; }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}

private:
    NoDma dma;
};

struct Fixture {
    Fixture() : memory{system, device_memory, 32, 1ULL << 31}, maxwell3d{memory} {
        rasterizer.engine = &maxwell3d;
        maxwell3d.BindRasterizer(&rasterizer);
    }

    void Write(u32 method, u32 value) {
        maxwell3d.CallMethod(system, method, value, true);
    }

    static constexpr u32 Triangles = 0x4;

    static u32 VertexArray(u32 start, u32 count, u32 topology) {
        return start | (count << 16) | (topology << 28);
    }

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory;
    DrawRecorder rasterizer;
    Maxwell3D maxwell3d;
};

} // namespace

TEST_CASE("An instanced vertex-array draw leaves a deferred draw behind",
          "[video_core][array_instance_draw]") {
    Fixture f;
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.first), 10);
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.count), 6);
    f.Write(MAXWELL3D_REG_INDEX(vertex_array_instance_first), Fixture::VertexArray(0, 3, 4));

    REQUIRE(f.rasterizer.draws.size() == 1);
    CHECK_FALSE(f.rasterizer.draws[0].indexed);
    CHECK(f.rasterizer.draws[0].instances == 1);
    CHECK(f.rasterizer.draws[0].first == 0);
    CHECK(f.rasterizer.draws[0].count == 3);
    CHECK(f.rasterizer.draws[0].base_instance == 0);
    REQUIRE(f.maxwell3d.draw_manager.HasDeferredDraw());

    f.Write(MAXWELL3D_REG_INDEX(draw.begin), Fixture::Triangles);
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.first), 10);
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.count), 6);
    f.Write(MAXWELL3D_REG_INDEX(draw.end), 0);

    REQUIRE(f.rasterizer.draws.size() == 3);
    // The leftover draw uses the vertex-buffer registers and instance_count + 1, not the
    // range and single instance the array method already drew.
    CHECK_FALSE(f.rasterizer.draws[1].indexed);
    CHECK(f.rasterizer.draws[1].instances == 3);
    CHECK(f.rasterizer.draws[1].first == 10);
    CHECK(f.rasterizer.draws[1].count == 6);
    CHECK(f.rasterizer.draws[2].instances == 1);
    CHECK(f.rasterizer.draws[2].first == 10);
    CHECK(f.rasterizer.draws[2].count == 6);
}

TEST_CASE("Later instanced vertex-array draws still leave one deferred draw",
          "[video_core][array_instance_draw]") {
    Fixture f;
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.first), 0);
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.count), 3);
    f.Write(MAXWELL3D_REG_INDEX(vertex_array_instance_first), Fixture::VertexArray(0, 3, 4));
    f.Write(MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent), Fixture::VertexArray(0, 3, 4));
    f.Write(MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent), Fixture::VertexArray(0, 3, 4));

    REQUIRE(f.rasterizer.draws.size() == 3);
    CHECK(f.rasterizer.draws[0].instances == 1);
    CHECK(f.rasterizer.draws[1].base_instance == 1);
    CHECK(f.rasterizer.draws[2].base_instance == 2);
    REQUIRE(f.maxwell3d.draw_manager.HasDeferredDraw());

    constexpr u32 blend = MAXWELL3D_REG_INDEX(blend.enable[0]);
    f.Write(blend, f.maxwell3d.regs.reg_array[blend] ^ 1);

    REQUIRE(f.rasterizer.draws.size() == 4);
    CHECK(f.rasterizer.draws[3].instances == 5);
    CHECK_FALSE(f.maxwell3d.draw_manager.HasDeferredDraw());
}

TEST_CASE("A normal instance loop still draws its deferred instances together",
          "[video_core][array_instance_draw]") {
    Fixture f;
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.first), 0);
    f.Write(MAXWELL3D_REG_INDEX(vertex_buffer.count), 3);
    f.Write(MAXWELL3D_REG_INDEX(draw.begin), Fixture::Triangles);
    f.Write(MAXWELL3D_REG_INDEX(draw.end), 0);
    f.Write(MAXWELL3D_REG_INDEX(draw.begin), Fixture::Triangles | (1U << 26));
    f.Write(MAXWELL3D_REG_INDEX(draw.end), 0);
    REQUIRE(f.rasterizer.draws.size() == 1);
    REQUIRE(f.maxwell3d.draw_manager.HasDeferredDraw());

    constexpr u32 blend = MAXWELL3D_REG_INDEX(blend.enable[0]);
    f.Write(blend, f.maxwell3d.regs.reg_array[blend] ^ 1);

    REQUIRE(f.rasterizer.draws.size() == 2);
    CHECK(f.rasterizer.draws[1].instances == 2);
}
