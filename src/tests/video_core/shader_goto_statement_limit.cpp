// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Every target of an indirect branch takes statements of the structurizer. With many cases those
// nest, and moving each goto through them adds more at every level. Past a limit the program is
// refused, as one the recompiler cannot handle, before its tree takes the memory. The programs are
// written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"

namespace {

constexpr u64 PredicateTrue = 7ULL << 16;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 Nop = 0x50B0000000070F00ULL;
constexpr u64 BranchR1 = 0xE20000000007010FULL;

/// The address where case 0 starts; each case takes one group of three instructions.
constexpr u32 Cases = 0x100;
constexpr u32 CaseSize = 32;

/// `cases` cases, the first `branches` of which branch to any of them by a table in a constant
/// buffer. The others exit. The entry looks the case up in the table and jumps to case 0.
class Switches final : public Shader::Environment {
public:
    explicit Switches(u32 branches_, u32 cases_, Shader::Stage stage_ = Shader::Stage::Compute)
        : branches{branches_}, cases{cases_} {
        stage = stage_;
        start_address = 0;
    }

    u64 ReadInstruction(u32 address) override {
        switch (address) {
        case 0x8: // IMNMX R3, R4, cases - 1
            return 0x3820000000000000ULL | PredicateTrue | (u64{cases - 1} << 20) | (4ULL << 8) | 3;
        case 0x10: // SHL R2, R3, 2
            return 0x3848000000000000ULL | PredicateTrue | (2ULL << 20) | (3ULL << 8) | 2;
        case 0x18: // LDC R1, c[0][R2]
            return 0xEF90000000000000ULL | PredicateTrue | (4ULL << 48) | (2ULL << 8) | 1;
        case 0x28: // JMP to case 0
            return 0xE21000000007000FULL | (u64{Cases + 8} << 20);
        default:
            break;
        }
        if (address < Cases) {
            return Nop;
        }
        const bool is_branch{(address - Cases) / CaseSize < branches && address % CaseSize == 8};
        return is_branch ? BranchR1 : Exit;
    }
    u32 ReadCbufValue(u32, u32 offset) override {
        return Cases + offset / 4 * CaseSize;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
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
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    u32 branches;
    u32 cases;
};

/// The pools a caller keeps from one program to the next.
struct Pools {
    Shader::ObjectPool<Shader::IR::Inst> inst{8192};
    Shader::ObjectPool<Shader::IR::Block> block{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow{32};
};

struct Structured {
    std::size_t nodes{}; ///< Of the syntax list, 0 if the program was refused.
    std::string refusal; ///< The message of the NotImplementedException thrown, or "".
};

/// Builds the program's structured control flow, without translating it any further.
Structured Structure(Pools& pools, Switches env, u64 limit = Shader::Maxwell::MaxGotoStatements) {
    try {
        Shader::Maxwell::Flow::CFG cfg{env, pools.flow, 0};
        return {.nodes = Shader::Maxwell::BuildASL(pools.inst, pools.block, env, cfg,
                                                   Shader::HostTranslateInfo{}, limit)
                             .size()};
    } catch (const Shader::NotImplementedException& exception) {
        return {.refusal = exception.what()};
    }
}

constexpr const char* Refusal = "A program whose gotos take more than 131072 statements";

} // Anonymous namespace

TEST_CASE("Switches translate up to the limit of statements", "[shader][goto_limit]") {
    // The gotos of 8 switches of 8 cases take this many: 2 for each of the 64 targets, and 3277 to
    // remove them. A program just under the real limit takes about 1 GB to translate, so the limit
    // is lowered to it instead.
    constexpr u64 Statements{128 + 3277};
    Pools pools;
    const Structured unlimited{Structure(pools, Switches{8, 8})};
    REQUIRE(unlimited.nodes > 0);
    const Structured at_limit{Structure(pools, Switches{8, 8}, Statements)};
    CHECK(at_limit.refusal.empty());
    CHECK(at_limit.nodes == unlimited.nodes);
    CHECK(Structure(pools, Switches{8, 8}, Statements - 1).refusal ==
          fmt::format("A program whose gotos take more than {} statements is not implemented",
                      Statements - 1));
    // One less than the targets take: refused while the tree is first built, at the last of them
    CHECK(Structure(pools, Switches{8, 8}, 127).refusal.find("more than 127") != std::string::npos);
    // The smallest square of switches past the real limit
    CHECK(Structure(pools, Switches{20, 20}).refusal.find(Refusal) != std::string::npos);
}

TEST_CASE("A program refused for its statements doesn't change the next one",
          "[shader][goto_limit]") {
    using Shader::Stage;
    // The structurizer only treats task and mesh shaders apart from the rest.
    const Stage stage{GENERATE(Stage::Compute, Stage::Mesh)};
    CAPTURE(static_cast<u32>(stage));
    Pools fresh;
    // The last case exits, which a mesh shader's tree does in one place and a compute shader's here
    const Structured small{Structure(fresh, Switches{3, 4, stage})};
    REQUIRE(small.refusal.empty());
    REQUIRE(small.nodes > 0);

    // It counts as no program built, and the same thread and pools build the next one as before.
    Pools pools;
    CHECK(Structure(pools, Switches{63, 64, stage}).refusal.find(Refusal) != std::string::npos);
    const auto [checked, built] = Shader::Maxwell::LastStructuredBlocks();
    CHECK(checked == 0);
    CHECK(built == 0);
    const Structured after{Structure(pools, Switches{3, 4, stage})};
    CHECK(after.refusal.empty());
    CHECK(after.nodes == small.nodes);
}
