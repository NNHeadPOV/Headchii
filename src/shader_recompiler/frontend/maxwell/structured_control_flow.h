// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/abstract_syntax_list.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/object_pool.h"

namespace Shader {
struct HostTranslateInfo;
namespace Maxwell {

/// The most statements a program's gotos may take in its tree: two for each target of an indirect
/// branch, and those that removing any goto adds. A goto moved through nested statements leaves
/// some at every level, so switches with many cases multiply: a short program can make tens of
/// millions, before and besides the blocks translated from them. A plain if takes two, so without
/// nesting only a program of 2^16 ifs reaches it. A lone switch of n cases that go on to the same
/// place takes 6n^2 - 2n, so one of 147 cases is built and one of 148 is refused. Measured on a
/// release build on macOS, on eight shapes of switches, the largest programs it allows take up to
/// 0.6 GB in BuildASL and 1.1 GB in the whole of TranslateProgram. It is a size chosen for memory,
/// not taken from real programs.
inline constexpr u64 MaxGotoStatements{u64{1} << 17};

/// Throws NotImplementedException for a program it can't build, as one past max_goto_statements.
[[nodiscard]] IR::AbstractSyntaxList BuildASL(ObjectPool<IR::Inst>& inst_pool,
                                              ObjectPool<IR::Block>& block_pool, Environment& env,
                                              Flow::CFG& cfg, const HostTranslateInfo& host_info,
                                              u64 max_goto_statements = MaxGotoStatements);

/// The blocks the last BuildASL on this thread put into its tree, with every call inlined: as
/// counted before inlining and as inlined, both 0 if BuildASL refused it (for tests).
struct StructuredBlocks {
    u64 checked{};
    u64 built{};
};
[[nodiscard]] StructuredBlocks LastStructuredBlocks();

} // namespace Maxwell
} // namespace Shader
