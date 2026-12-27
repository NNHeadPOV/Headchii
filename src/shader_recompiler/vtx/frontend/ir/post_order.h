// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "shader_recompiler/vtx/frontend/ir/abstract_syntax_list.h"
#include "shader_recompiler/vtx/frontend/ir/basic_block.h"

namespace VtxShader::IR {

BlockList PostOrder(const AbstractSyntaxNode& root);

}
