// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "shader_recompiler/vtx/environment.h"
#include "shader_recompiler/vtx/frontend/ir/basic_block.h"
#include "shader_recompiler/vtx/frontend/ir/program.h"
#include "shader_recompiler/vtx/frontend/maxwell/control_flow.h"
#include "shader_recompiler/vtx/object_pool.h"
#include "shader_recompiler/vtx/runtime_info.h"

namespace VtxShader {
struct HostTranslateInfo;
}

namespace VtxShader::Maxwell {

[[nodiscard]] IR::Program FinalizeProgram(IR::AbstractSyntaxList&& syntax_list, Environment& env,
                                          const HostTranslateInfo& host_info);

void ConvertLegacyToGeneric(IR::Program& program, const RuntimeInfo& runtime_info);

void DropUnreadGeometryOutputs(IR::Program& geometry, const IR::Program* fragment);

}
