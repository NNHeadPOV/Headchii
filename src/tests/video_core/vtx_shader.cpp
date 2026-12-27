// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/vtx/backend/spirv/emit_spirv.h"
#include "shader_recompiler/vtx/frontend/ampere/control_flow.h"
#include "shader_recompiler/vtx/frontend/ampere/translate_program.h"
#include "shader_recompiler/vtx/host_translate_info.h"
#include "shader_recompiler/vtx/ir_opt/passes.h"

namespace {

class ComputeEnvironment final : public VtxShader::Environment {
public:
    ComputeEnvironment() {
        stage = VtxShader::Stage::Compute;
        is_proprietary_driver = true;
        start_address = sizeof(VtxShader::ProgramHeader);
    }

    bool IsNativeProgram() const override {
        return true;
    }
    bool IsNvnHleProgram() const override {
        return true;
    }
    bool IsCbufStorageBufferPointer(u32 index, u32 offset) override {
        return index == 0 && offset == 0x100;
    }
    u64 ReadInstruction(u32) override {
        FAIL("Native VTX translation must not fetch Maxwell instructions");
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
    void Dump(u64, u64) override {}
};

TEST_CASE("VTX tracks uniform and IMAD pointers to one writable NVN buffer", "[vtx][shader]") {
    constexpr u32 sched = 0x000fe200;
    constexpr std::array<VtxShader::Ampere::Instruction, 9> code{{
        {{0x00067919U, 0U, 0x25U << 8, sched}},
        {{0x00047802U, 0x10U, 0x00000f00U, sched}},
        {{0x00047ab9U, 0x100U << 6, 5U << 9, sched}},
        {{0x06007981U, (0x10U << 8) | 4U, 0x081e8900U, sched}},
        {{0x06007986U, (0x14U << 8) | 0U, 0x0810a904U, sched}},
        {{0x06087625U, 0x100U << 6, 0x07800000U | (7U << 17) | 4U, sched}},
        {{0x08017381U, 0U, 0x001e8100U | (4U << 9), sched}},
        {{0xff007986U, (0x18U << 8) | 1U, 0x0810a904U, sched}},
        {{0x0000794d, 0, 0x03800000, sched}},
    }};
    const auto analysis = VtxShader::Ampere::AnalyzeProgram(code, {});
    INFO(analysis.error);
    REQUIRE(static_cast<bool>(analysis));

    ComputeEnvironment env;
    VtxShader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_int64 = true;
    host.nvn_raw_global_memory = true;
    host.nvn_raw_global_table_ssbo = true;
    VtxShader::ObjectPool<VtxShader::IR::Inst> inst;
    VtxShader::ObjectPool<VtxShader::IR::Block> block;
    VtxShader::ObjectPool<VtxShader::Maxwell::Flow::Block> flow;
    auto program = VtxShader::Ampere::TranslateProgram(inst, block, flow, env, code, {},
                                                       analysis.uses_async_copy,
                                                       &analysis.branch_targets, host);
    VtxShader::Optimization::VerificationPass(program);
    CHECK_FALSE(program.info.uses_raw_global_memory);
    REQUIRE(program.info.storage_buffers_descriptors.size() == 1);
    const auto& desc = program.info.storage_buffers_descriptors.front();
    CHECK(desc.cbuf_index == 0);
    CHECK(desc.cbuf_offset == 0x100);
    CHECK(desc.is_written);

    VtxShader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.unified_descriptor_binding = true;
    profile.support_int64 = true;
    profile.support_raw_global_memory = true;
    VtxShader::Backend::Bindings bindings{};
    std::vector<u32> module;
    auto error = VtxShader::Backend::SPIRV::TryEmitSPIRV(profile, {}, program, bindings, module);
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error);
    REQUIRE(module.size() > 5);
    CHECK(module.front() == 0x07230203);
    CHECK(module[1] == profile.supported_spirv);
}

TEST_CASE("VTX keeps bindless textures out of the ordinary shader array set", "[vtx][shader]") {
    VtxShader::TextureDescriptor desc{};
    desc.count = VtxShader::SEPARATE_TEXTURE_ARRAY_MIN;
    CHECK(VtxShader::IsSeparateTextureArray(desc));
    desc.bindless = true;
    CHECK_FALSE(VtxShader::IsSeparateTextureArray(desc));
    CHECK(VtxShader::SEPARATE_TEXTURE_ARRAY_SET == 2);

    Shader::TextureDescriptor ordinary{};
    ordinary.count = desc.count;
    CHECK(Shader::IsSeparateTextureArray(ordinary));
}

}
