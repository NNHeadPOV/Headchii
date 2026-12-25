// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "common/fs/symlink.h"

namespace Common::FS {

enum class RyujinxSaveType : u8 { Account = 1, Device = 3 };

struct RyujinxSave {
    u64 save_id;
    u128 user_id;
    RyujinxSaveType type;
    std::filesystem::path path;
};

enum class IMENReadResult { Nonexistent, NoHeader, InvalidMagic, Misaligned, NoImens, Success };

std::filesystem::path GetKvdbPath(const std::filesystem::path& root);
IMENReadResult ReadRyujinxSaves(const std::filesystem::path& root, u64 program_id, u128 headchii_user,
                                u128 ryujinx_user, std::vector<RyujinxSave>& saves);

enum class RyujinxSaveOperation { FromRyujinx, FromHeadchii, Unlink };

struct RyujinxSaveResult {
    std::string error;
    std::vector<std::filesystem::path> backups;
};

using RyujinxLinkCreator = bool (*)(std::filesystem::path, std::filesystem::path);

/// Links or unlinks a save: everything is copied beside its place first, a failure puts the old
/// saves back, and replaced saves stay as backups (from Lichii #2245, commit 70aea39bd).
RyujinxSaveResult UpdateRyujinxSave(const std::filesystem::path& headchii,
                                    const std::filesystem::path& ryujinx,
                                    RyujinxSaveOperation operation,
                                    RyujinxLinkCreator create_link = CreateSymlink);

} // namespace Common::FS
