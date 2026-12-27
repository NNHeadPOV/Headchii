// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/vtx/backend/bindings.h"
#include "shader_recompiler/vtx/backend/spirv/emit_spirv.h"
#include "shader_recompiler/vtx/environment.h"
#include "shader_recompiler/vtx/frontend/ir/program.h"
#include "shader_recompiler/vtx/frontend/ampere/translate_program.h"
#include "shader_recompiler/vtx/runtime_info.h"
#include "video_core/nvn/shader/nvn_program_map.h"

namespace {

using namespace VideoCommon::Nvn;

class MeshEnvironment final : public VtxShader::Environment {
public:
    explicit MeshEnvironment(u32 mesh_topology) {
        stage = VtxShader::Stage::Mesh;
        start_address = 0;
        is_proprietary_driver = true;
        mesh_registers = {0x80800 | mesh_topology, 0x2000000, 0x802020};
        sph.vtg.omap_systemb.raw = 0xf0;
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
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<VtxShader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

std::vector<u32> EmitWords(const VtxShader::Profile& profile, u32 mesh_topology,
                           VtxShader::RuntimeInfo runtime_info = {}) {
    constexpr VtxShader::Ampere::Instruction exit{{0x0000794d, 0, 0x03800000, 0x000fea00}};
    MeshEnvironment env{mesh_topology};
    NvnShaderPools pools;
    VtxShader::IR::Program ir = VtxShader::Ampere::TranslateProgram(
        pools.inst, pools.block, pools.flow_block, env, std::array{exit}, {}, false, nullptr,
        MakeReferenceHostInfo());
    runtime_info.previous_stage_stores.mask.set();
    VtxShader::Backend::Bindings bindings;
    std::vector<u32> words = VtxShader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir, bindings);
    REQUIRE(words.size() > 5);
    return words;
}

struct MeshOutput {
    std::vector<u32> modes;
    std::vector<u32> builtins;
    bool malformed{};
    [[nodiscard]] bool HasMode(u32 mode) const {
        return std::ranges::find(modes, mode) != modes.end();
    }
    [[nodiscard]] bool HasBuiltIn(u32 builtin) const {
        return std::ranges::find(builtins, builtin) != builtins.end();
    }
};

MeshOutput ScanMeshOutput(std::span<const u32> words) {
    constexpr u32 OpExecutionMode = 16;
    constexpr u32 OpDecorate = 71;
    constexpr u32 DecorationBuiltIn = 11;
    MeshOutput result;
    for (size_t i = 5; i < words.size();) {
        const u32 count = words[i] >> 16;
        const u32 opcode = words[i] & 0xffff;
        if (count == 0 || count > words.size() - i) {
            result.malformed = true;
            break;
        }
        if (opcode == OpExecutionMode && count >= 3) {
            result.modes.push_back(words[i + 2]);
        } else if (opcode == OpDecorate && count >= 4 && words[i + 2] == DecorationBuiltIn) {
            result.builtins.push_back(words[i + 3]);
        }
        i += count;
    }
    return result;
}

}

TEST_CASE("Shaders: mesh programs output points, lines or triangles", "[nvn][shaders][mesh]") {
    constexpr u32 ModeOutputPoints = 27;
    constexpr u32 ModeOutputLinesEXT = 5269;
    constexpr u32 ModeOutputTrianglesEXT = 5298;
    constexpr u32 BuiltInPointSize = 1;
    constexpr u32 BuiltInPrimitivePointIndicesEXT = 5294;
    constexpr u32 BuiltInPrimitiveLineIndicesEXT = 5295;
    constexpr u32 BuiltInPrimitiveTriangleIndicesEXT = 5296;
    const VtxShader::Profile profile = MakeReferenceProfile();

    VtxShader::RuntimeInfo fixed_size;
    fixed_size.fixed_state_point_size = 4.0f;
    const MeshOutput points = ScanMeshOutput(EmitWords(profile, 0, fixed_size));
    CHECK_FALSE(points.malformed);
    CHECK(points.HasMode(ModeOutputPoints));
    CHECK(points.HasBuiltIn(BuiltInPrimitivePointIndicesEXT));
    CHECK(points.HasBuiltIn(BuiltInPointSize));
    CHECK_FALSE(points.HasBuiltIn(BuiltInPrimitiveTriangleIndicesEXT));

    const MeshOutput lines = ScanMeshOutput(EmitWords(profile, 1));
    CHECK_FALSE(lines.malformed);
    CHECK(lines.HasMode(ModeOutputLinesEXT));
    CHECK(lines.HasBuiltIn(BuiltInPrimitiveLineIndicesEXT));
    CHECK_FALSE(lines.HasBuiltIn(BuiltInPointSize));

    const MeshOutput triangles = ScanMeshOutput(EmitWords(profile, 4));
    CHECK_FALSE(triangles.malformed);
    CHECK(triangles.HasMode(ModeOutputTrianglesEXT));
    CHECK(triangles.HasBuiltIn(BuiltInPrimitiveTriangleIndicesEXT));
    CHECK_FALSE(triangles.HasMode(ModeOutputPoints));

    CHECK_THROWS(EmitWords(profile, 2));
}
