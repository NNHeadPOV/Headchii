// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

namespace Common::FS {

enum class PathUsage { Single, Tree };

#ifdef _WIN32
[[nodiscard]] inline std::filesystem::path NativePath(const std::filesystem::path& path,
                                                       PathUsage usage = PathUsage::Single) {
    constexpr size_t DirectoryLimit = 260 - 12;
    const auto& name = path.native();
    if (name.starts_with(LR"(\\?\)") || name.starts_with(LR"(\\.\)") ||
        name.starts_with(L"//?/") || name.starts_with(L"//./")) {
        return std::filesystem::path{path}.make_preferred();
    }
    if (path.empty() || (usage == PathUsage::Single && path.is_absolute() &&
                         name.size() < DirectoryLimit)) {
        return path;
    }

    std::error_code ec;
    auto absolute = std::filesystem::absolute(path, ec);
    if (ec || (usage == PathUsage::Single && absolute.native().size() < DirectoryLimit &&
               name.size() < DirectoryLimit)) {
        return path;
    }
    const auto& full = absolute.make_preferred().native();
    if (full.starts_with(LR"(\\)")) {
        return LR"(\\?\UNC\)" + full.substr(2);
    }
    if (full.size() >= 3 && full[1] == L':' && full[2] == L'\\') {
        return LR"(\\?\)" + full;
    }
    return path;
}
#else
[[nodiscard]] inline const std::filesystem::path& NativePath(const std::filesystem::path& path,
                                                              PathUsage = PathUsage::Single) {
    return path;
}
#endif

} // namespace Common::FS
