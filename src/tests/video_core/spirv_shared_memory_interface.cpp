// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {
using namespace Shader;

constexpr u32 OpExtension = 10;
constexpr u32 OpEntryPoint = 15;
constexpr u32 OpCapability = 17;
constexpr u32 OpVariable = 59;
constexpr u32 StorageClassWorkgroup = 4;
constexpr u32 CapabilityWorkgroupMemoryExplicitLayoutKHR = 4428;

/// The storage classes of the variables the module's entry point lists as its interface
std::vector<u32> InterfaceStorageClasses(const std::vector<u32>& code) {
    std::unordered_map<u32, u32> storage_classes;
    std::vector<u32> interface_ids;
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count = code[offset] >> 16;
        REQUIRE(word_count > 0);
        REQUIRE(offset + word_count <= code.size());
        const u32 opcode = code[offset] & 0xffff;
        if (opcode == OpVariable) {
            storage_classes[code[offset + 2]] = code[offset + 3];
        } else if (opcode == OpEntryPoint) {
            // Execution model, function, then the name: words up to one with a zero last byte
            size_t word = offset + 3;
            while ((code[word] >> 24) != 0) {
                ++word;
            }
            interface_ids.assign(code.begin() + static_cast<std::ptrdiff_t>(word + 1),
                                 code.begin() + static_cast<std::ptrdiff_t>(offset + word_count));
        }
        offset += word_count;
    }
    std::vector<u32> result;
    for (const u32 id : interface_ids) {
        result.push_back(storage_classes.at(id));
    }
    return result;
}

/// Whether the module declares `capability`
bool HasCapability(const std::vector<u32>& code, u32 capability) {
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count = code[offset] >> 16;
        REQUIRE(word_count > 0);
        REQUIRE(offset + word_count <= code.size());
        if ((code[offset] & 0xffff) == OpCapability && code[offset + 1] == capability) {
            return true;
        }
        offset += word_count;
    }
    return false;
}

/// Whether the module declares the extension `name`
bool HasExtension(const std::vector<u32>& code, std::string_view name) {
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count = code[offset] >> 16;
        REQUIRE(word_count > 0);
        REQUIRE(offset + word_count <= code.size());
        if ((code[offset] & 0xffff) == OpExtension &&
            std::string_view{reinterpret_cast<const char*>(&code[offset + 1])} == name) {
            return true;
        }
        offset += word_count;
    }
    return false;
}

// EDEN_SHARED_MEMORY_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& code, std::string_view name) {
    const char* const directory{std::getenv("EDEN_SHARED_MEMORY_TEST_OUTPUT")};
    if (!directory) {
        return;
    }
    std::filesystem::create_directories(directory);
    std::ofstream file{std::filesystem::path{directory} / (std::string{name} + ".spv"),
                       std::ios::binary};
    file.write(reinterpret_cast<const char*>(code.data()),
               static_cast<std::streamsize>(code.size() * sizeof(u32)));
    file.close();
    REQUIRE(file.good());
}

std::vector<u32> EmitSharedMemoryProgram(u32 spirv_version, bool explicit_layout) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    ir.WriteShared(32, ir.Imm32(4), ir.LoadShared(32, false, ir.Imm32(0)));

    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {64, 1, 1};
    program.shared_memory_size = 256;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};

    Profile profile{};
    profile.supported_spirv = spirv_version;
    profile.support_explicit_workgroup_layout = explicit_layout;
    return Backend::SPIRV::EmitSPIRV(profile, program);
}
} // Anonymous namespace

TEST_CASE("Shared memory joins the entry point interface only from SPIR-V 1.4",
          "[spirv_emission]") {
    for (const bool explicit_layout : {false, true}) {
        CAPTURE(explicit_layout);
        // Before SPIR-V 1.4 the interface lists only Input and Output variables.
        for (const u32 storage_class :
             InterfaceStorageClasses(EmitSharedMemoryProgram(0x00010300, explicit_layout))) {
            CHECK(storage_class != StorageClassWorkgroup);
        }
        // From 1.4 it lists every global variable the entry point uses.
        bool listed = false;
        for (const u32 storage_class :
             InterfaceStorageClasses(EmitSharedMemoryProgram(0x00010400, explicit_layout))) {
            listed |= storage_class == StorageClassWorkgroup;
        }
        CHECK(listed);
    }
}

// VK_KHR_workgroup_memory_explicit_layout needs only Vulkan 1.1, so a device without
// VK_KHR_spirv_1_4 can advertise it, but SPV_KHR_workgroup_memory_explicit_layout requires
// SPIR-V 1.4. Below 1.4 shared memory stays a plain word array.
TEST_CASE("Shared memory has an explicit layout only from SPIR-V 1.4", "[spirv_emission]") {
    for (const u32 spirv_version : {0x00010300U, 0x00010400U, 0x00010600U}) {
        CAPTURE(spirv_version);
        const std::vector<u32> code = EmitSharedMemoryProgram(spirv_version, true);
        Dump(code, "explicit_layout_" + std::to_string((spirv_version >> 8) & 0xff));
        REQUIRE(code[1] == spirv_version);
        const bool explicit_layout = spirv_version >= 0x00010400;
        CHECK(HasCapability(code, CapabilityWorkgroupMemoryExplicitLayoutKHR) == explicit_layout);
        CHECK(HasExtension(code, "SPV_KHR_workgroup_memory_explicit_layout") == explicit_layout);
    }
}
