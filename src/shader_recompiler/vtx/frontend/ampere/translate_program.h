// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <vector>

#include "shader_recompiler/vtx/environment.h"
#include "shader_recompiler/vtx/frontend/ampere/instruction.h"
#include "shader_recompiler/vtx/frontend/ir/basic_block.h"
#include "shader_recompiler/vtx/frontend/ir/program.h"
#include "shader_recompiler/vtx/frontend/maxwell/control_flow.h"
#include "shader_recompiler/vtx/host_translate_info.h"
#include "shader_recompiler/vtx/object_pool.h"

namespace VtxShader::Ampere {

[[nodiscard]] IR::Program TranslateProgram(
    ObjectPool<IR::Inst>& inst_pool, ObjectPool<IR::Block>& block_pool,
    ObjectPool<Maxwell::Flow::Block>& flow_block_pool, Environment& env,
    std::span<const Instruction> code, const LoweringOptions& options, bool uses_async_copy,
    const std::vector<u8>* branch_targets, const HostTranslateInfo& host_info);

}
