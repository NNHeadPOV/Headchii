// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"

namespace FileSys {

// Whether a title's disabled_addons turn off its update of this version ("Update@<version>")
// or all of its updates ("Update"). In a header of its own: nup-shader-export compiles
// nup_container.cpp without the patch manager.
[[nodiscard]] inline bool IsUpdateDisabled(const std::vector<std::string>& disabled, u32 version) {
    const std::string disabled_key = fmt::format("Update@{}", version);
    return std::find(disabled.cbegin(), disabled.cend(), disabled_key) != disabled.cend() ||
           std::find(disabled.cbegin(), disabled.cend(), "Update") != disabled.cend();
}

} // namespace FileSys
