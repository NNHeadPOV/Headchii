// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <random>
#include <system_error>
#include <utility>
#include <vector>
#include "data_manager.h"
#include "common/assert.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include <fmt/format.h>

namespace FrontendCommon::DataManager {

namespace fs = std::filesystem;

namespace {

bool RemoveDisposableDir(const fs::path& dir) {
    std::error_code ec;
    const auto st = fs::symlink_status(dir, ec);
    if (st.type() == fs::file_type::not_found) {
        return true;
    }

    fs::remove_all(dir, ec);
    if (!ec) {
        return true;
    }

    if (fs::is_directory(st)) {
        std::error_code perm_ec;
        fs::permissions(dir, fs::perms::owner_all,
                        fs::perm_options::add | fs::perm_options::nofollow, perm_ec);

        std::error_code iter_ec;
        fs::recursive_directory_iterator it(
            dir, fs::directory_options::skip_permission_denied, iter_ec);
        const fs::recursive_directory_iterator end;
        while (!iter_ec && it != end) {
            const fs::directory_entry& entry = *it;
            std::error_code type_ec;
            const auto entry_st = entry.symlink_status(type_ec);
            if (!type_ec && !fs::is_symlink(entry_st)) {
                if (fs::is_directory(entry_st)) {
                    fs::permissions(entry.path(), fs::perms::owner_all,
                                    fs::perm_options::add | fs::perm_options::nofollow, perm_ec);
                }
#ifdef _WIN32
                else if (fs::is_regular_file(entry_st)) {
                    std::error_code link_ec;
                    const auto links = fs::hard_link_count(entry.path(), link_ec);
                    if (!link_ec && links == 1) {
                        fs::permissions(entry.path(), fs::perms::owner_write,
                                        fs::perm_options::add | fs::perm_options::nofollow, perm_ec);
                    }
                }
#endif
            }
            it.increment(iter_ec);
        }

        ec.clear();
        fs::remove_all(dir, ec);
        if (!ec) {
            return true;
        }
    }

    LOG_WARNING(Frontend, "Failed to remove temporary import directory '{}': {}",
                Common::FS::PathToUTF8String(dir), ec.message());
    return false;
}

} // namespace

const fs::path GetDataDir(DataDir dir, const std::string &user_id)
{
    const fs::path nand_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir);
    const fs::path save_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);

    switch (dir) {
    case DataDir::Saves:
        return save_dir / "user" / "save" / "0000000000000000" / user_id;
    case DataDir::UserNand:
        return nand_dir / "user" / "Contents" / "registered";
    case DataDir::SysNand:
        // NB: do NOT delete save
        // that contains profile data and other stuff
        return nand_dir / "system" / "Contents" / "registered";
    case DataDir::Mods:
        return Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir);
    case DataDir::Shaders:
        return Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir);
    default:
        UNIMPLEMENTED();
    }

    return "";
}

const std::string GetDataDirString(DataDir dir, const std::string &user_id)
{
    const fs::path data_dir = GetDataDir(dir, user_id);
    // If the folder can't be made, the caller still gets the path, and what it does next says so.
    // (GoatTech-42 in zortos293/Lichii#2708, taken over by #3948, commit fab2df883347)
    std::error_code ec;
    fs::create_directories(data_dir, ec);
    if (ec) {
        LOG_ERROR(Frontend, "Could not make the folder {} (error {})",
                  Common::FS::PathToUTF8String(data_dir), ec.value());
    }
    return Common::FS::PathToUTF8String(data_dir);
}

u64 ClearDir(DataDir dir, const std::string &user_id)
{
    fs::path data_dir = GetDataDir(dir, user_id);
    std::error_code ec;
    u64 result = fs::remove_all(data_dir, ec);
    // mkpath at the end just so it actually exists
    fs::create_directories(data_dir, ec);
    return result;
}

bool AtomicReplaceDataDir(
    DataDir dir, const std::string& user_id,
    const std::function<bool(const std::filesystem::path& staging_dir)>& populate_staging) {
    if (!populate_staging) {
        return false;
    }

    fs::path target_dir = GetDataDir(dir, user_id).lexically_normal();
    if (target_dir.empty() || target_dir == target_dir.root_path() ||
        target_dir == target_dir.parent_path()) {
        return false;
    }
    target_dir = Common::FS::RemoveTrailingSeparators(target_dir);
    if (target_dir.empty() || !target_dir.has_filename() ||
        target_dir == target_dir.parent_path() || target_dir.filename() == "." ||
        target_dir.filename() == "..") {
        return false;
    }

    const fs::path parent_dir = target_dir.parent_path();
    std::error_code ec;
    fs::create_directories(parent_dir, ec);
    if (ec) {
        return false;
    }

    std::random_device rd;
    const u64 suffix = (static_cast<u64>(rd()) << 32) ^ static_cast<u64>(rd());
    const fs::path staging_dir =
        parent_dir / Common::FS::ToU8String(fmt::format(".headchii_import_staging_{:016x}", suffix));
    const fs::path backup_dir =
        parent_dir / Common::FS::ToU8String(fmt::format(".headchii_import_backup_{:016x}", suffix));

    fs::create_directories(staging_dir, ec);
    if (ec) {
        return false;
    }

    bool populated = false;
    try {
        populated = populate_staging(staging_dir);
    } catch (...) {
        populated = false;
    }
    if (!populated) {
        RemoveDisposableDir(staging_dir);
        return false;
    }

    const auto st = fs::symlink_status(target_dir, ec);
    if (ec && st.type() != fs::file_type::not_found) {
        RemoveDisposableDir(staging_dir);
        return false;
    }
    const bool had_target = st.type() != fs::file_type::not_found;

    if (had_target) {
        fs::rename(target_dir, backup_dir, ec);
        if (ec) {
            RemoveDisposableDir(staging_dir);
            return false;
        }
    }

    ec.clear();
    fs::rename(staging_dir, target_dir, ec);
    if (ec) {
        if (had_target) {
            std::error_code restore_ec;
            fs::rename(backup_dir, target_dir, restore_ec);
        }
        RemoveDisposableDir(staging_dir);
        return false;
    }

    if (had_target) {
        RemoveDisposableDir(backup_dir);
    }

    return true;
}

std::string ReadableBytesSize(u64 size) noexcept {
    std::array<std::string_view, 6> const units{"B", "KB", "MB", "GB", "TB", "PB"};
    u64 const base = 1000;
    if (size == 0)
        return "0 B";
    auto const digit_groups = std::min<u64>(u64(std::log10(size) / std::log10(base)), u64(units.size()));
    return fmt::format("{:.1f} {}", size / std::pow(base, digit_groups), units[digit_groups]);
}

u64 DataDirSize(DataDir dir)
{
    fs::path data_dir = GetDataDir(dir);
    u64 size = 0;

    // A file can go away between listing and measuring it (the shader folder while a game runs) and
    // a folder can be closed to us. Only that one is left out then: an exception from here ended
    // the program. Folder by folder, as an error in one ends a recursive iterator for all the rest.
    // (After GoatTech-42, zortos293/Lichii#2700)
    std::vector<fs::path> folders{data_dir};
    while (!folders.empty()) {
        const fs::path folder = std::move(folders.back());
        folders.pop_back();
        std::error_code ec;
        fs::directory_iterator it{folder, ec};
        for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
            std::error_code entry_ec;
            if (it->symlink_status(entry_ec).type() == fs::file_type::directory) {
                folders.push_back(it->path());
            } else if (!it->is_directory(entry_ec)) { // A link to a folder is not followed
                const auto entry_size = it->file_size(entry_ec);
                if (!entry_ec) {
                    size += entry_size;
                }
            }
        }
        if (ec) {
            LOG_WARNING(Frontend, "Could not measure all of {} (error {})",
                        Common::FS::PathToUTF8String(folder), ec.value());
        }
    }

    return size;
}

} // namespace FrontendCommon::DataManager
