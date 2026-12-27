// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/vtx/backend/spirv/emit_spirv.h"
#include "shader_recompiler/vtx/environment.h"
#include "shader_recompiler/vtx/frontend/ampere/translate_program.h"
#include "shader_recompiler/vtx/object_pool.h"
#include "tests/common/test_log.h"
#include "video_core/nvn/shader/nvn_compute_bank.h"
#include "video_core/nvn/shader/nvn_program_map.h"

namespace {

using namespace VideoCommon::Nvn;
using VtxShader::Ampere::Instruction;

constexpr u32 Sched = 0x000fe200;

constexpr Instruction MovCbuf(u32 rd, u32 bank, u32 byte_offset) {
    return {{0x00007a02U | (rd << 16), (bank << 22) | (byte_offset << 6), 0x00000f00U, Sched}};
}
constexpr Instruction Mov32I(u32 rd, u32 imm) {
    return {{0x00007802U | (rd << 16), imm, 0x00000f00U, Sched}};
}
constexpr Instruction Iadd3Cbuf(u32 rd, u32 ra, u32 bank, u32 byte_offset, u32 rc) {
    return {{0x00007a10U | (rd << 16) | (ra << 24), (bank << 22) | (byte_offset << 6),
             0x07ffe000U | rc, Sched}};
}
constexpr Instruction Ldg32(u32 rd, u32 ra, u32 offset) {
    return {{0x00007381U | (rd << 16) | (ra << 24), offset << 8, 0x001e8900U, Sched}};
}
constexpr Instruction Stg32(u32 ra, u32 offset, u32 rs) {
    return {{0x00007386U | (ra << 24), rs | (offset << 8), 0x0010a900U, Sched}};
}
constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0x000fea00}};

class ComputeEnvironment final : public VtxShader::Environment {
public:
    ComputeEnvironment(std::span<const Instruction> program, VtxShader::NvnBufferWindow window_ = {})
        : code{program}, window{window_} {
        stage = VtxShader::Stage::Compute;
        start_address = SphBytes;
        is_proprietary_driver = true;
    }

    u64 ReadInstruction(u32) override {
        FAIL("The native Ampere frontend must not fetch Maxwell instructions");
    }
    bool IsNativeProgram() const override {
        return true;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    VtxShader::TextureType ReadTextureType(u32) override {
        return VtxShader::TextureType::Color2D;
    }
    VtxShader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return VtxShader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 2;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<VtxShader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    VtxShader::NvnBufferWindow NvnComputeBufferWindow() const override {
        return window;
    }
    void Dump(u64, u64) override {}

    std::span<const Instruction> code;

private:
    VtxShader::NvnBufferWindow window;
};

struct Translated {
    NvnShaderPools pools;
    VtxShader::IR::Program program;
};

std::unique_ptr<Translated> Translate(ComputeEnvironment& env) {
    auto result = std::make_unique<Translated>();
    auto& pools = result->pools;
    result->program = VtxShader::Ampere::TranslateProgram(
        pools.inst, pools.block, pools.flow_block, env, env.code, {}, false, nullptr,
        MakeReferenceHostInfo());
    return result;
}

std::vector<u32> Emit(Translated& translated) {
    Tests::InitializeTestLog();
    VtxShader::Profile profile = MakeReferenceProfile();
    profile.support_descriptor_aliasing = true;
    return VtxShader::Backend::SPIRV::EmitSPIRV(profile, translated.program);
}

bool HasStorageDescriptor(const VtxShader::Info& info, u32 bank, u32 offset) {
    return std::ranges::any_of(info.storage_buffers_descriptors, [&](const auto& desc) {
        return desc.cbuf_index == bank && desc.cbuf_offset == offset;
    });
}

std::array<Instruction, 5> UntrackedProgram(u32 entry_offset) {
    return {Mov32I(4, 0x1000), Mov32I(5, 0), MovCbuf(6, 0, entry_offset), Stg32(4, 0, 6), Exit};
}

}

TEST_CASE("NVN compute window replaces the fixed 0x310 base", "[nvn][compute]") {
    const VtxShader::NvnBufferWindow window{0x10, 3, true};

    SECTION("an entry read inside the window is a used buffer") {
        const auto program = UntrackedProgram(0x20);
        ComputeEnvironment env{program, window};
        auto translated = Translate(env);
        const VtxShader::Info& info = translated->program.info;
        CHECK(info.nvn_buffer_window);
        CHECK(info.nvn_buffer_base == 0x10);
        CHECK(info.nvn_buffer_count == 3);
        CHECK(info.nvn_buffer_used.count() == 1);
        CHECK(info.nvn_buffer_used[1]);
        CHECK(info.uses_global_memory);
        CHECK(HasStorageDescriptor(info, 0, 0x20));
        const auto spirv = Emit(*translated);
        REQUIRE(spirv.size() > 5);
        CHECK(spirv[0] == 0x07230203);
    }
    SECTION("the legacy base does not see the same read") {
        const auto program = UntrackedProgram(0x20);
        ComputeEnvironment env{program};
        auto translated = Translate(env);
        const VtxShader::Info& info = translated->program.info;
        CHECK_FALSE(info.nvn_buffer_window);
        CHECK(info.nvn_buffer_base == 0x310);
        CHECK(info.nvn_buffer_count == 16);
        CHECK(info.nvn_buffer_used.none());
        CHECK_FALSE(HasStorageDescriptor(info, 0, 0x20));
    }
    SECTION("a read past the window is not an entry") {
        const auto program = UntrackedProgram(0x40);
        ComputeEnvironment env{program, window};
        auto translated = Translate(env);
        CHECK(translated->program.info.nvn_buffer_used.none());
    }
    SECTION("a program without buffer entries has an empty active window") {
        const auto program = UntrackedProgram(0x320);
        ComputeEnvironment env{program, VtxShader::NvnBufferWindow{0, 0, true}};
        auto translated = Translate(env);
        const VtxShader::Info& info = translated->program.info;
        CHECK(info.nvn_buffer_window);
        CHECK(info.nvn_buffer_used.none());
    }
}
TEST_CASE("NVN driver window preserves colliding storage slots across banks",
          "[nvn][compute][storage]") {
    const std::array program{Mov32I(4, 0x1000), Mov32I(5, 0),
                             MovCbuf(6, 0, 0x20), Stg32(4, 0, 6),
                             MovCbuf(4, 3, 0x20), MovCbuf(5, 3, 0x24),
                             Ldg32(0, 4, 0), Exit};
    ComputeEnvironment env{program, VtxShader::NvnBufferWindow{0x10, 3, true}};
    auto translated = Translate(env);
    const VtxShader::Info& info = translated->program.info;
    CHECK(HasStorageDescriptor(info, 3, 0x20));
    CHECK(HasStorageDescriptor(info, 0, 0x20));
}


TEST_CASE("NVN compute tracks storage buffers inside the window", "[nvn][compute]") {
    const std::array program{MovCbuf(2, 1, 0x8),
                             Iadd3Cbuf(4, 2, 0, 0x20, 255),
                             MovCbuf(5, 0, 0x24),
                             Ldg32(0, 4, 0),
                             Stg32(4, 4, 0),
                             Exit};
    ComputeEnvironment env{program, VtxShader::NvnBufferWindow{0x10, 3, true}};
    auto translated = Translate(env);
    const VtxShader::Info& info = translated->program.info;
    REQUIRE(info.storage_buffers_descriptors.size() >= 1);
    CHECK(HasStorageDescriptor(info, 0, 0x20));
    CHECK_FALSE(std::ranges::any_of(info.storage_buffers_descriptors,
                                    [](const auto& desc) { return desc.cbuf_index != 0; }));
    const auto spirv = Emit(*translated);
    REQUIRE(spirv.size() > 5);
}

TEST_CASE("NVN compute window with the legacy values sees the same buffers", "[nvn][compute]") {
    const auto program = UntrackedProgram(0x320);
    ComputeEnvironment legacy_env{program};
    ComputeEnvironment window_env{program, VtxShader::NvnBufferWindow{0x310, 16, true}};
    auto legacy = Translate(legacy_env);
    auto windowed = Translate(window_env);
    const VtxShader::Info& a = legacy->program.info;
    const VtxShader::Info& b = windowed->program.info;
    CHECK_FALSE(a.nvn_buffer_window);
    CHECK(b.nvn_buffer_window);
    CHECK(a.nvn_buffer_base == 0x310);
    CHECK(a.nvn_buffer_count == 16);
    CHECK(a.nvn_buffer_used[1]);
    CHECK(a.nvn_buffer_used.count() == 1);
    CHECK(HasStorageDescriptor(a, 0, 0x320));
    CHECK(b.nvn_buffer_base == a.nvn_buffer_base);
    CHECK(b.nvn_buffer_count == a.nvn_buffer_count);
    CHECK(b.nvn_buffer_used == a.nvn_buffer_used);
    CHECK(b.storage_buffers_descriptors == a.storage_buffers_descriptors);
    CHECK(Emit(*legacy).size() > 5);
    CHECK(Emit(*windowed).size() > 5);
}

TEST_CASE("NVN compute driver bank holds separate textures and samplers", "[nvn][compute]") {
    ComputeDriverLayout layout;
    layout.separate_texture_offset = 0x10;
    layout.separate_texture_count = 2;
    layout.separate_sampler_offset = 0x20;
    layout.separate_sampler_count = 1;
    layout.image_offset = 0x28;
    layout.image_count = 1;
    layout.end_offset = 0x30;
    const std::array<u64, 1> images{0x44};
    const std::array<u64, 2> textures{0x11, 0x22};
    const std::array<u64, 1> samplers{0x00300000};
    const auto bank = BuildComputeDriverBank(
        layout, ComputeBankInputs{
                    .images = images, .separate_textures = textures, .separate_samplers = samplers});
    const auto u32_at = [&](u32 offset) {
        u32 value;
        std::memcpy(&value, bank.data() + offset, sizeof(value));
        return value;
    };
    REQUIRE(bank.size() == 0x30);
    CHECK(u32_at(0x10) == 0x11);
    CHECK(u32_at(0x18) == 0x22);
    CHECK(u32_at(0x20) == 0x00300000);
    CHECK(u32_at(0x28) == 0x44);
}

TEST_CASE("NVN compute driver bank follows the control-derived layout", "[nvn][compute]") {
    ComputeDriverLayout layout;
    layout.push_constant_words = 3;
    layout.uniform_offset = 0x20;
    layout.uniform_count = 2;
    layout.storage_offset = 0x40;
    layout.storage_count = 2;
    layout.texture_offset = 0x60;
    layout.texture_count = 1;
    layout.image_offset = 0x68;
    layout.image_count = 1;
    layout.end_offset = 0x70;
    REQUIRE(ComputeBankSize(layout) == 0x70);

    const std::array<BufferRange, 2> uniform{{{0x1'0000'1000, 0x40}, {0}}};
    const std::array<BufferRange, 3> storage{{{0x2'0000'0000, 0x100}, {0x3000, 0x8}, {0x4000, 0x4}}};
    const std::array<u8, 16> push{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const std::array<u64, 1> textures{0xffff00300007};
    const std::array<u64, 2> images{0x11, 0x22};
    const auto bank = BuildComputeDriverBank(
        layout, ComputeBankInputs{uniform, storage, push, textures, images, {7, 8, 9}});
    REQUIRE(bank.size() == 0x70);

    const auto u32_at = [&](u32 offset) {
        u32 value;
        std::memcpy(&value, bank.data() + offset, sizeof(value));
        return value;
    };
    const auto u64_at = [&](u32 offset) {
        u64 value;
        std::memcpy(&value, bank.data() + offset, sizeof(value));
        return value;
    };
    CHECK(u32_at(0x00) == 0x70);
    CHECK(u32_at(0x04) == 7);
    CHECK(u32_at(0x08) == 8);
    CHECK(u32_at(0x0c) == 9);
    CHECK(u32_at(0x10) == 0x04030201);
    CHECK(u32_at(0x14) == 0x08070605);
    CHECK(u32_at(0x18) == 0x0c0b0a09);
    CHECK(u32_at(0x1c) == 0);
    CHECK(u64_at(0x20) == 0x1'0000'1000);
    CHECK(u32_at(0x28) == 0x40);
    CHECK(u64_at(0x30) == 0);
    CHECK(u64_at(0x40) == 0x2'0000'0000);
    CHECK(u32_at(0x48) == 0x100);
    CHECK(u64_at(0x50) == 0x3000);
    CHECK(u32_at(0x58) == 0x8);
    CHECK(u32_at(0x60) == 0x00300007);
    CHECK(u32_at(0x68) == 0x11);
}
