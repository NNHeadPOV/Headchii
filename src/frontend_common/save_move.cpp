// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <map>
#include <random>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "frontend_common/save_move.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace FrontendCommon {

namespace fs = std::filesystem;

namespace {

constexpr int MaxDepth = 64;

struct SaveFile {
    fs::path source;
    std::uintmax_t size{};
    fs::file_time_type time{};

    bool operator==(const SaveFile&) const = default;
};

/// Two lists of a folder differ if anything was added, removed or written in between.
struct SaveList {
    std::map<fs::path, SaveFile> files; ///< By relative path
    std::set<fs::path> folders;         ///< Relative paths

    bool operator==(const SaveList&) const = default;
};

std::string Tell(std::string_view what, const fs::path& path, const std::error_code& ec) {
    // The system's own text is in the PC's code page, so only its number goes into the UTF-8 text.
    return ec ? fmt::format("{}: {} (error {})", what, Common::FS::PathToUTF8String(path),
                            ec.value())
              : fmt::format("{}: {}", what, Common::FS::PathToUTF8String(path));
}

bool Fail(std::string& error, std::string_view what, const fs::path& path,
          const std::error_code& ec = {}) {
    error = Tell(what, path, ec);
    return false;
}

bool Ask(const SaveHook& hook, SaveStep step) {
    return !hook || hook(step);
}

// status follows links. An absent target is different from an absent entry,
// including when "user" is the link and its "save" child cannot be reached.
bool MissingSaveFolder(const fs::path& folder) {
    std::error_code ec;
    const auto missing = [&](const fs::path& path) {
        return fs::symlink_status(path, ec).type() == fs::file_type::not_found &&
               (!ec || ec == std::errc::no_such_file_or_directory);
    };
    const auto user = folder.parent_path();
    return missing(user) || (fs::is_directory(user, ec) && missing(folder));
}

SavesFound LookInto(const fs::path& folder, std::string& error) {
    std::error_code ec;
    const fs::file_type type = fs::status(folder, ec).type();
    if (type == fs::file_type::not_found && MissingSaveFolder(folder)) {
        return SavesFound::None;
    }
    if (type == fs::file_type::directory) {
        const fs::directory_iterator it{folder, ec};
        if (!ec) {
            return it == fs::directory_iterator{} ? SavesFound::None : SavesFound::Some;
        }
    }
    error = Tell("Could not read the folder", folder, ec);
    return SavesFound::CannotCheck;
}

/// Adds all that is in `from`. Fails if anything can't be read, and at a link, which can lead
/// anywhere (`from` itself can be one).
bool ListFolder(const fs::path& from, const fs::path& relative, int depth, SaveList& list,
                std::string& error) {
    if (depth > MaxDepth) {
        return Fail(error, "Too many folders in one another", from);
    }
    std::error_code ec;
    fs::directory_iterator it{from, ec};
    for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
        const fs::path name = relative / it->path().filename();
        std::error_code file_ec;
        const fs::file_type type = it->symlink_status(file_ec).type();
        if (type == fs::file_type::directory) {
            list.folders.insert(name);
            if (!ListFolder(it->path(), name, depth + 1, list, error)) {
                return false;
            }
        } else if (type == fs::file_type::regular) {
            SaveFile file{.source = it->path(), .size = fs::file_size(it->path(), file_ec)};
            if (!file_ec) {
                file.time = fs::last_write_time(it->path(), file_ec);
            }
            if (file_ec) {
                return Fail(error, "Could not read", it->path(), file_ec);
            }
            list.files.insert_or_assign(name, std::move(file));
        } else {
            return Fail(error, "This is a link, or can't be read", it->path(), file_ec);
        }
    }
    return ec ? Fail(error, "Could not read the folder", from, ec) : true;
}

bool SyncCopy(const fs::path& path, bool directory, std::string& error) {
#ifdef _WIN32
    if (directory) {
        return true; // The containing folder is published with MOVEFILE_WRITE_THROUGH.
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    const bool read_only = attributes != INVALID_FILE_ATTRIBUTES &&
                           (attributes & FILE_ATTRIBUTE_READONLY) != 0;
    if (read_only && !SetFileAttributesW(path.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY)) {
        return Fail(error, "Could not prepare the copy for flushing", path,
                    {static_cast<int>(GetLastError()), std::system_category()});
    }
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    const bool flushed = file != INVALID_HANDLE_VALUE && FlushFileBuffers(file) != FALSE;
    const DWORD failure = GetLastError();
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
    }
    if (read_only && !SetFileAttributesW(path.c_str(), attributes)) {
        return Fail(error, "Could not restore the read-only attribute", path,
                    {static_cast<int>(GetLastError()), std::system_category()});
    }
    if (flushed) {
        return true;
    }
    const std::error_code ec{static_cast<int>(failure), std::system_category()};
#else
    // The user-selected destination and its user directory can themselves be links.
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC |
                                           (directory ? O_DIRECTORY : O_NOFOLLOW));
    if (fd >= 0) {
        const int result = ::fsync(fd);
        const int failure = errno;
        const bool unsupported = directory && (failure == EINVAL || failure == ENOTSUP);
        if (::close(fd) == 0 && (result == 0 || unsupported)) {
            return true;
        }
        if (result != 0) {
            errno = failure;
        }
    }
    const std::error_code ec{errno, std::generic_category()};
#endif
    return Fail(error, "Could not flush the copy", path, ec);
}

bool CopyList(const SaveList& list, const fs::path& to, const SaveHook& hook, std::string& error) {
    std::error_code ec;
    // The caller already created the private staging directory. Never recreate
    // its parents if the selected drive disappears during the copy.
    if (!fs::is_directory(to, ec)) {
        return Fail(error, "Could not read the folder", to, ec);
    }
    for (const fs::path& folder : list.folders) { // Sorted: a folder comes before those in it
        fs::create_directory(to / folder, ec);
        if (ec) {
            return Fail(error, "Could not make the folder", to / folder, ec);
        }
    }
    for (const auto& [name, file] : list.files) {
        if (!Ask(hook, SaveStep::Copy)) {
            return Fail(error, "Stopped", file.source);
        }
        if (!fs::copy_file(file.source, to / name, ec)) {
            return Fail(error, "Could not copy", file.source, ec);
        }
        if (!SyncCopy(to / name, false, error)) {
            return false;
        }
    }
    // Children before their parents, including empty folders.
    for (auto it = list.folders.rbegin(); it != list.folders.rend(); ++it) {
        if (!SyncCopy(to / *it, true, error)) {
            return false;
        }
    }
    return SyncCopy(to, true, error);
}

bool SameBytes(const fs::path& a, const fs::path& b, std::vector<char>& a_part,
               std::vector<char>& b_part) {
    std::ifstream a_file{a, std::ios::binary};
    std::ifstream b_file{b, std::ios::binary};
    if (!a_file || !b_file) {
        return false;
    }
    while (true) {
        a_file.read(a_part.data(), static_cast<std::streamsize>(a_part.size()));
        b_file.read(b_part.data(), static_cast<std::streamsize>(b_part.size()));
        const std::streamsize count = a_file.gcount();
        if (a_file.bad() || b_file.bad() || b_file.gcount() != count ||
            !std::equal(a_part.begin(), a_part.begin() + count, b_part.begin())) {
            return false;
        }
        if (count < static_cast<std::streamsize>(a_part.size())) {
            return true;
        }
    }
}

bool CheckList(const SaveList& list, const fs::path& to, const SaveHook& hook,
               std::string& error) {
    SaveList copied;
    if (!ListFolder(to, {}, 0, copied, error)) {
        return false;
    }
    if (copied.folders != list.folders || copied.files.size() != list.files.size()) {
        return Fail(error, "The copy does not hold as many files and folders", to);
    }
    std::vector<char> source_part(1 << 20);
    std::vector<char> copied_part(1 << 20);
    for (const auto& [name, file] : list.files) {
        if (!Ask(hook, SaveStep::Check)) {
            return Fail(error, "Stopped", file.source);
        }
        if (!copied.files.contains(name) ||
            !SameBytes(file.source, to / name, source_part, copied_part)) {
            return Fail(error, "The copy is not the same", file.source);
        }
    }
    return true;
}

/// Copies what `gather` lists into `folder`, which is ours alone, and makes sure that it is the
/// same, and that nothing was added, removed or written while it was copied.
bool CopyUnchanged(const std::function<bool(SaveList&)>& gather, const fs::path& folder,
                   const SaveHook& hook, std::string& error) {
    SaveList list;
    if (!gather(list) || !CopyList(list, folder, hook, error) ||
        !CheckList(list, folder, hook, error)) {
        return false;
    }
    if (!Ask(hook, SaveStep::PutInPlace)) {
        return Fail(error, "Stopped", folder);
    }
    SaveList after;
    if (!gather(after)) {
        return false;
    }
    if (after != list) {
        error = "The save data changed while it was copied. Does a game run in another window?";
        return false;
    }
    // The listing only keeps size and time. A rewrite that keeps both would pass that check, so
    // the bytes are compared again before the copy is used.
    return CheckList(list, folder, {}, error);
}

fs::path MakeCopyFolder(const fs::path& parent, std::string& error) {
    std::random_device random;
    fs::path folder = parent / fmt::format(".lichii-copy-{:08x}{:08x}", random(), random());
    std::error_code ec;
#ifdef _WIN32
    if (!fs::create_directory(folder, ec)) {
#else
    // Restrict traversal from the moment the staging directory exists. Copy and Combine
    // both publish this root by rename, so the restriction survives the move too.
    if (::mkdir(folder.c_str(), 0700) != 0) {
        ec = std::error_code(errno, std::generic_category());
#endif
        Fail(error, "Could not make the folder", folder, ec);
        return {};
    }
    return folder;
}

/// Renames a folder, not onto anything that exists. (Elsewhere than on Windows, the system lets it
/// take the place of an empty folder.) Tries for half a second: a virus scanner can hold one of the
/// fresh files, which keeps their folder from moving.
bool RenameFolder(const fs::path& from, const fs::path& to, std::string& error) {
    std::error_code ec;
    for (int tries = 0; tries < 10; ++tries) {
        if (tries != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
#ifdef _WIN32
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }
        ec = {static_cast<int>(GetLastError()), std::system_category()};
#else
        if (std::rename(from.c_str(), to.c_str()) == 0) {
            return true;
        }
        ec = {errno, std::generic_category()};
#endif
    }
    return Fail(error, "Could not rename the copy to", to, ec);
}

// Match SaveDataFactory's spelling before copying or merging. An empty source
// parent and a destination's numbered save must use the same path in the copy
// and in its verification list, even on case-sensitive volumes.
fs::path CombinedName(const fs::path& name) {
    const auto hex = [](const fs::path& part, size_t length, bool upper) {
        auto text = Common::FS::PathToUTF8String(part);
        if (text.size() != length ||
            text.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
            return part;
        }
        for (auto& c : text) {
            if (upper && c >= 'a' && c <= 'f') {
                c = static_cast<char>(c - 'a' + 'A');
            } else if (!upper && c >= 'A' && c <= 'F') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return fs::path{text};
    };
    auto it = name.begin();
    if (it == name.end()) {
        return name;
    }
    // The save namespace can come from a case-insensitive volume too.
    // Only fold the factory's names, never names inside the save itself.
    auto group = Common::FS::PathToUTF8String(*it++);
    for (auto& c : group) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    if (group != "account" && group != "device" && group != "0000000000000000") {
        return name;
    }
    fs::path result{group};
    if (result != "device" && it != name.end()) {
        result /= hex(*it++, 32, result == "0000000000000000");
    }
    if (it != name.end()) {
        result /= hex(*it++, 16, true);
    }
    for (; it != name.end(); ++it) {
        result /= *it;
    }
    return result;
}

std::pair<std::string, std::string> SaveKeys(const fs::path& relative, bool directory);

bool NormalizeSaveNames(const fs::path& root, SaveList& list, std::set<std::string>& selected,
                        std::string& error) {
    // A renamed future save must not shadow a legacy save. Protect the exact
    // legacy ID too, so a renamed source cannot replace a canonical destination.
    for (const auto& name : list.folders) {
        const auto combined = CombinedName(name);
        const auto [key, alias] = SaveKeys(combined, true);
        if (key.starts_with("legacy/")) {
            selected.insert(alias);
        }
        if (!key.starts_with("future/") && !key.starts_with("legacy/")) {
            continue;
        }
        if (combined != name) {
            // The destination may accept a spelling the source rejects. Protect
            // the save whenever the factory already opens this exact folder.
            std::error_code ec;
            const auto factory = root / combined;
            if (fs::symlink_status(factory, ec).type() == fs::file_type::not_found &&
                (!ec || ec == std::errc::no_such_file_or_directory)) {
                continue;
            }
            if (ec || !fs::equivalent(root / name, factory, ec)) {
                return Fail(error, "Changing the case of this folder could hide another save",
                            name, ec);
            }
        }
        selected.insert(key);
    }
    SaveList normalized;
    for (const auto& name : list.folders) {
        const auto combined = CombinedName(name);
        if (combined != name && selected.contains(SaveKeys(combined, true).first)) {
            // On a case-insensitive tree the factory already opens this exact directory.
            // Probe the actual pair since even sibling directories can have different policies.
            std::error_code ec;
            if (!fs::equivalent(root / name, root / combined, ec) || ec) {
                return Fail(error, "Changing the case of this folder could hide another save", name);
            }
        }
        if (!normalized.folders.insert(combined).second) {
            return Fail(error, "Two save folders differ only in case", name);
        }
    }
    for (const auto& [name, file] : list.files) {
        const auto key = name.has_parent_path() ? CombinedName(name) : name;
        if (normalized.folders.contains(key) || !normalized.files.emplace(key, file).second) {
            return Fail(error, "Two save entries differ only in case", name);
        }
    }
    list = std::move(normalized);
    return true;
}

/// SaveDataFactory prints the legacy user as high/low words, but account paths use the
/// UUID's bytes in memory order. Future paths also clear the program ID's low byte.
/// Keep distinct legacy IDs separate when no future path shadows them.
std::pair<std::string, std::string> SaveKeys(const fs::path& relative, bool directory) {
    std::vector<std::string> parts;
    for (const fs::path& part : relative) {
        parts.push_back(Common::FS::PathToUTF8String(part));
        if (parts.size() == 5) {
            break;
        }
    }
    const auto hex = [](std::string& value, size_t length) {
        if (value.size() != length || value.find_first_not_of("0123456789abcdefABCDEF") !=
                                          std::string::npos) {
            return false;
        }
        for (char& c : value) {
            if (c >= 'A' && c <= 'F') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return true;
    };
    // SaveDataFactory opens the numbered directory. Its parent alone (or a file
    // named "0") cannot supply the save for any of the matching program IDs.
    const auto numbered = [&](size_t index) {
        return parts.size() > index && parts[index] == "0" &&
               (directory || parts.size() > index + 1);
    };
    if (parts.size() >= 3 && (parts[0] == "0000000000000000" || parts[0] == "account") &&
        hex(parts[1], 32) && hex(parts[2], 16)) {
        if (parts[0] == "account" && numbered(3)) {
            const auto id = parts[1] + "/" + parts[2];
            return {"future/" + id, "future/" + id};
        }
        if (parts[0] == "account") {
            const auto key = "path/account/" + parts[1] + "/" + parts[2];
            return {key, key};
        }
        std::string uuid;
        for (size_t i = 32; i != 0; i -= 2) {
            uuid.append(parts[1], i - 2, 2);
        }
        const auto owner = uuid == std::string(32, '0') ? "device" : uuid;
        return {"legacy/" + uuid + "/" + parts[2],
                "future/" + owner + "/" + parts[2].substr(0, 14) + "00"};
    }
    if (parts.size() >= 2 && parts[0] == "device" && hex(parts[1], 16) && numbered(2)) {
        const auto key = "future/device/" + parts[1];
        return {key, key};
    }
    if (parts.size() >= 2 && (parts[0] == "device" || parts[0] == "cache")) {
        parts.resize(2);
    } else if (parts.size() > 3) {
        parts.resize(3);
    }
    std::string key{"path"};
    for (const std::string& part : parts) {
        key += "/" + part;
    }
    return {key, key};
}

#ifndef _WIN32
// Leave the inode in place for late openers. The kernel releases the lock on
// close, including a crash.
int OpenMark(std::string_view name, int mode) {
    // A portable profile may have no writable home. A separate lock on
    // the save tree covers other profiles.
    const auto& config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
    if (config.empty() || name.find('/') != std::string_view::npos) {
        return -1;
    }
    const auto folder = config / ".lichii-locks";
    // Portable volumes can report fixed modes. These marks contain no data.
    // Repair owner access only on private entries belonging to this user.
    struct stat initial {};
    if ((::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST) ||
        ::lstat(folder.c_str(), &initial) != 0 || !S_ISDIR(initial.st_mode)) {
        return -1;
    }
    if (initial.st_uid == ::geteuid() && (initial.st_mode & 0077) == 0 &&
        (initial.st_mode & 0700) != 0700) {
        (void)::chmod(folder.c_str(), 0700);
    }
    const int dir = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) {
        return -1;
    }
    const auto file = fmt::format("{}.lock", name);
    const int fd = ::openat(dir, file.c_str(),
                            O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    ::close(dir);
    if (fd < 0) {
        return -1;
    }
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1 ||
        ::flock(fd, mode | LOCK_NB) != 0) {
        ::close(fd);
        return -1;
    }
    if (info.st_uid == ::geteuid() && (info.st_mode & 0077) == 0 &&
        (info.st_mode & 0600) != 0600) {
        (void)::fchmod(fd, 0600);
    }
    return fd;
}
#endif

} // Anonymous namespace

RunningMark::RunningMark(std::string_view name_, [[maybe_unused]] Kind kind)
#ifdef _WIN32
    : name{fs::path{fmt::format("Local\\{}-running", name_)}.wstring()} {
    // Holding a reference is enough. A lower-integrity process may not have modify access.
    handle = CreateMutexExW(nullptr, name.c_str(), 0, SYNCHRONIZE);
#else
    : name{name_}, handle{OpenMark(name, kind == Kind::Migration ? LOCK_EX : LOCK_SH)} {
#endif
}

RunningMark::~RunningMark() {
#ifdef _WIN32
    if (handle != nullptr) {
        CloseHandle(handle);
    }
#else
    if (handle >= 0) {
        ::close(handle);
    }
#endif
}

RunningMark& RunningMark::OfLichii() {
    static RunningMark mark{"Lichii"};
    return mark;
}

bool RunningMark::Registered() const {
#ifdef _WIN32
    return handle != nullptr;
#else
    return handle >= 0;
#endif
}

bool RunningMark::MigrationPending([[maybe_unused]] std::string_view name_) {
#ifdef _WIN32
    const auto migration = fs::path{fmt::format("Local\\{}-running", name_)}.wstring();
    const HANDLE pending = OpenMutexW(SYNCHRONIZE, FALSE, migration.c_str());
    if (!pending) {
        return GetLastError() != ERROR_FILE_NOT_FOUND;
    }
    CloseHandle(pending);
    return true;
#else
    // Startups can check concurrently. A mover holds this mark exclusively.
    const int probe = OpenMark(name_, LOCK_SH);
    if (probe < 0) {
        return true;
    }
    ::close(probe);
    return false;
#endif
}

bool RunningMark::OtherRuns() {
#ifdef _WIN32
    // A concurrent probe must refuse the move while our handle is absent.
    const std::wstring probe_name = name + L"-probe";
    SetLastError(ERROR_SUCCESS);
    const HANDLE probe = CreateMutexExW(nullptr, probe_name.c_str(), 0, SYNCHRONIZE);
    if (!probe) {
        return true;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(probe);
        return true;
    }
    if (handle) {
        CloseHandle(handle);
    }
    SetLastError(ERROR_SUCCESS);
    handle = CreateMutexExW(nullptr, name.c_str(), 0, SYNCHRONIZE);
    const bool other = GetLastError() == ERROR_ALREADY_EXISTS || handle == nullptr;
    CloseHandle(probe);
    return other;
#else
    // Converting a shared flock to exclusive may first release it. Serialize
    // probes so that two movers cannot both miss the other's running mark.
    const int probe = OpenMark(name + "-probe", LOCK_EX);
    if (probe < 0) {
        return true;
    }
    const bool other = ::flock(handle, LOCK_EX | LOCK_NB) != 0;
    const bool registered = ::flock(handle, LOCK_SH | LOCK_NB) == 0;
    ::close(probe);
    return other || !registered;
#endif
}

bool RemoveEmptyFolder(const fs::path& folder) {
#ifdef _WIN32
    // By its handle, so that what is looked at is also what is removed.
    const HANDLE file = CreateFileW(folder.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                    nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO info{};
    FILE_DISPOSITION_INFO remove{};
    remove.DeleteFile = TRUE; // Fails for a folder with something in it
    const bool removed =
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &info, sizeof(info)) != FALSE &&
        (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
        SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove)) != FALSE;
    CloseHandle(file);
    return removed;
#else
    return ::rmdir(folder.c_str()) == 0; // Fails for all but an empty folder
#endif
}

fs::path SaveFolder(const fs::path& directory) {
    return directory / "user" / "save";
}

SaveTreeMark& SaveTreeMark::Active() {
    static SaveTreeMark active;
    return active;
}

SaveTreeMark::~SaveTreeMark() {
#ifndef _WIN32
    if (user >= 0) {
        ::close(user);
    }
    if (root >= 0) {
        ::close(root);
    }
    if (saves >= 0) {
        ::close(saves);
    }
#endif
}

void SaveTreeMark::Swap([[maybe_unused]] SaveTreeMark& other) {
#ifndef _WIN32
    std::swap(root, other.root);
    std::swap(user, other.user);
    std::swap(saves, other.saves);
    std::swap(upgrading, other.upgrading);
#endif
}

#ifndef _WIN32
static bool ShareDirectory(int fd) {
    // Volumes without directory locking can be used for play. Publishing
    // a move still requires all three exclusive locks to succeed.
    return ::flock(fd, LOCK_SH | LOCK_NB) == 0 || errno == EOPNOTSUPP ||
           errno == ENOTSUP || errno == ENOSYS || errno == EINVAL;
}
#endif

bool SaveTreeMark::Acquire([[maybe_unused]] const fs::path& path, bool* busy) {
    if (busy) {
        *busy = false;
    }
#ifndef _WIN32
    // Lock the root before the first save, and the user directory even if
    // it is linked from a different root and has no save subdirectory yet.
    SaveTreeMark next;
    const auto shared = [busy](int& fd, std::initializer_list<int> earlier) {
        if (fd < 0) {
            return errno == ENOENT;
        }
        // Separate opens conflict even within one process. If a link such
        // as user -> . repeats a directory, share its open file description.
        struct stat current {};
        if (::fstat(fd, &current) != 0) {
            return false;
        }
        for (int prior : earlier) {
            struct stat other {};
            if (::fstat(prior, &other) != 0) {
                return false;
            }
            if (current.st_dev == other.st_dev && current.st_ino == other.st_ino) {
                ::close(fd);
                fd = ::fcntl(prior, F_DUPFD_CLOEXEC, 0);
                return fd >= 0;
            }
        }
        if (ShareDirectory(fd)) {
            return true;
        }
        if (busy) {
            *busy = errno == EWOULDBLOCK || errno == EAGAIN;
        }
        return false;
    };
    next.root = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (!shared(next.root, {})) {
        return false;
    }
    if (next.root >= 0) {
        next.user = ::openat(next.root, "user", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (!shared(next.user, {next.root})) {
            return false;
        }
        // The save directory itself can be a link into another profile.
        if (next.user >= 0) {
            next.saves = ::openat(next.user, "save", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (!shared(next.saves, {next.root, next.user})) {
                return false;
            }
        }
    }
    Swap(next);
#endif
    return true;
}

bool SaveTreeMark::PrepareForWrite(const fs::path& path) {
#ifdef _WIN32
    // The session lock covers other instances, but a drive can go offline.
    std::error_code ec;
    const auto folder = SaveFolder(path);
    return fs::is_directory(path, ec) &&
           (fs::is_directory(folder, ec) || MissingSaveFolder(folder));
#else
    SaveTreeMark next;
    if (!next.Acquire(path) || next.root < 0) {
        return false;
    }
    if (next.saves < 0) {
        if (!MissingSaveFolder(SaveFolder(path))) {
            return false;
        }
        std::error_code ec;
        fs::create_directory(path / "user", ec);
        if (!ec) {
            fs::create_directory(SaveFolder(path), ec);
        }
        if (ec || !next.Acquire(path) || next.saves < 0) {
            return false;
        }
    }
    Swap(next);
    return true;
#endif
}

bool SaveTreeMark::BeginMove(const fs::path& path) {
    if (!Acquire(path)) {
        return false;
    }
#ifndef _WIN32
    if (saves < 0) {
        return false;
    }
    // A conversion may drop a shared lock. Upgrade the actual save folder
    // first, retaining the other two registrations during that conversion.
    // The active source must call EndMove on refusal as well as cancellation.
    upgrading = true;
    return ::flock(saves, LOCK_EX | LOCK_NB) == 0 && ::flock(root, LOCK_EX | LOCK_NB) == 0 &&
           ::flock(user, LOCK_EX | LOCK_NB) == 0;
#else
    return true;
#endif
}

bool SaveTreeMark::BeginCopy([[maybe_unused]] const fs::path& path,
                             [[maybe_unused]] const fs::path& staged,
                             [[maybe_unused]] SaveTreeMark& previous) {
#ifndef _WIN32
    // The parent exists by now, even on a first copy. A peer can have
    // registered only the root, the user folder, or an empty save folder.
    if (!previous.Acquire(path) || previous.user < 0 ||
        ::flock(previous.root, LOCK_EX | LOCK_NB) != 0 ||
        ::flock(previous.user, LOCK_EX | LOCK_NB) != 0 ||
        (previous.saves >= 0 && ::flock(previous.saves, LOCK_EX | LOCK_NB) != 0)) {
        return false;
    }
    // Keep both inodes locked across the rename. The staged descriptor
    // then belongs to the active registration without reopening the path.
    SaveTreeMark next;
    next.saves = ::open(staged.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (next.saves < 0 || ::flock(next.saves, LOCK_EX | LOCK_NB) != 0) {
        return false;
    }
    std::swap(next.root, previous.root);
    std::swap(next.user, previous.user);
    next.upgrading = true;
    Swap(next);
#endif
    return true;
}

bool SaveTreeMark::EndMove() {
#ifndef _WIN32
    if (upgrading) {
        const bool user_ok = ShareDirectory(user);
        const bool root_ok = ShareDirectory(root);
        const bool saves_ok = ShareDirectory(saves);
        upgrading = !(root_ok && user_ok && saves_ok);
        return !upgrading;
    }
#endif
    return true;
}

SavesFound LookForSaves(const fs::path& directory, std::string& error) {
    const SavesFound found = LookInto(SaveFolder(directory), error);
    if (found != SavesFound::None) {
        return found;
    }
    // Without the directory itself, it is not known whether it has saves.
    std::error_code ec;
    if (fs::is_directory(directory, ec)) {
        return SavesFound::None;
    }
    error = Tell("Could not read the folder", directory, ec);
    return SavesFound::CannotCheck;
}

SaveTarget LookAtSaveTarget(const fs::path& from, const fs::path& to, std::string& error) {
    // Where the two really are: a folder of `to` can be a link into the old saves.
    std::error_code ec;
    const fs::path source = fs::canonical(SaveFolder(from), ec);
    if (ec) {
        error = Tell("Could not read the folder", SaveFolder(from), ec);
        return SaveTarget::CannotCheck;
    }
    const fs::path target = fs::weakly_canonical(SaveFolder(to), ec);
    if (ec) {
        error = Tell("Could not read the folder", SaveFolder(to), ec);
        return SaveTarget::CannotCheck;
    }
    for (fs::path folder = target; folder.has_relative_path(); folder = folder.parent_path()) {
        if (fs::equivalent(source, folder, ec)) {
            return folder == target ? SaveTarget::Same : SaveTarget::InsideOld;
        }
    }
#ifndef _WIN32
    // The new registration must not conflict with the exclusive source
    // locks while the setting is committed, even through an alias.
    if (fs::equivalent(from / "user", to, ec) || fs::equivalent(from, to / "user", ec) ||
        fs::equivalent(from, target, ec) || fs::equivalent(from / "user", target, ec)) {
        error = "The new and old save locations overlap. Choose a separate folder.";
        return SaveTarget::CannotCheck;
    }
#endif
    if (!fs::is_directory(to, ec)) {
        error = Tell("Could not read the folder", to, ec);
        return SaveTarget::CannotCheck;
    }
    switch (LookInto(SaveFolder(to), error)) {
    case SavesFound::Some:
        return SaveTarget::Filled;
    case SavesFound::CannotCheck:
        return SaveTarget::CannotCheck;
    case SavesFound::None:
        break;
    }
    // A link to an empty folder: replacing it would take the link away.
    const fs::file_type type = fs::symlink_status(SaveFolder(to), ec).type();
    if (type != fs::file_type::not_found && type != fs::file_type::directory) {
        error = Tell("This is a link, choose the folder itself", SaveFolder(to), {});
        return SaveTarget::CannotCheck;
    }
    return SaveTarget::Free;
}

bool CopySaves(const fs::path& from, const fs::path& to, const SaveHook& hook,
               std::string& error, SaveTreeMark* destination) {
    const fs::path target = SaveFolder(to);
    const SaveTarget found = LookAtSaveTarget(from, to, error);
    if (found != SaveTarget::Free) {
        return found == SaveTarget::CannotCheck
                   ? false
                   : Fail(error, "This is not a free place for a copy", target);
    }
    std::error_code ec;
    fs::create_directory(target.parent_path(), ec);
    if (ec) {
        return Fail(error, "Could not make the folder", target.parent_path(), ec);
    }
    const fs::path copy = MakeCopyFolder(target.parent_path(), error);
    if (copy.empty()) {
        return false;
    }
    const auto gather = [&](SaveList& list) {
        std::set<std::string> selected;
        return ListFolder(SaveFolder(from), {}, 0, list, error) &&
               NormalizeSaveNames(SaveFolder(from), list, selected, error);
    };
    bool done = CopyUnchanged(gather, copy, hook, error);
    SaveTreeMark local;
    SaveTreeMark previous;
    auto& registration = destination ? *destination : local;
    if (done && !registration.BeginCopy(to, copy, previous)) {
        done = Fail(error, "Could not lock the destination. Close other windows using it",
                    target);
    }
    if (done) {
        // If anything else than an empty folder is there by now, it stays and the rename fails.
        const bool was_empty = RemoveEmptyFolder(target);
        done = RenameFolder(copy, target, error);
        if (done) {
            // "user" itself can have been created above. A flush failure leaves the
            // published copy alone and prevents the caller from changing its setting.
            if (SyncCopy(target.parent_path(), true, error) && SyncCopy(to, true, error)) {
                return true;
            }
            error += " " + Tell("The copy remains here", target, {});
            return false;
        }
        if (!done && was_empty) {
            fs::create_directory(target, ec);
        }
    }
    if (!done) {
        std::error_code remove_ec;
        fs::remove_all(copy, remove_ec); // Made above, by us
        if (remove_ec) {
            error += " " + Tell("Could not remove the temporary copy", copy, remove_ec);
        }
    }
    return done;
}

fs::path CombineSaves(const fs::path& from, const fs::path& to, const SaveHook& hook,
                      std::string& error) {
    const SaveTarget found = LookAtSaveTarget(from, to, error);
    if (found != SaveTarget::Filled) {
        if (found != SaveTarget::CannotCheck) {
            Fail(error, "There are no other saves to combine with", SaveFolder(to));
        }
        return {};
    }
    const auto gather = [&](SaveList& list) {
        SaveList there;
        if (!ListFolder(SaveFolder(from), {}, 0, list, error) ||
            !ListFolder(SaveFolder(to), {}, 0, there, error)) {
            return false;
        }
        // A renamed source can displace either side. A renamed destination
        // can only displace another destination save because the source wins.
        std::set<std::string> selected;
        if (!NormalizeSaveNames(SaveFolder(to), there, selected, error)) {
            return false;
        }
        if (!NormalizeSaveNames(SaveFolder(from), list, selected, error)) {
            return false;
        }
        std::set<std::string> taken;
        std::set<std::string> aliases;
        const auto take = [&](const fs::path& name, bool directory) {
            const auto [key, alias] = SaveKeys(name, directory);
            taken.insert(key);
            aliases.insert(alias);
        };
        bool ambiguous = false;
        const auto available = [&](const fs::path& name, bool directory) {
            const auto [key, alias] = SaveKeys(name, directory);
            // A future save may serve several program IDs. Dropping it in favour of
            // one exact legacy ID would leave the others without their shared save.
            if (aliases.contains(key) && !taken.contains(key)) {
                ambiguous = true;
            }
            return !taken.contains(key) && !aliases.contains(key) && !taken.contains(alias);
        };
        for (const auto& [name, file] : list.files) {
            take(name, false);
        }
        for (const fs::path& name : list.folders) {
            take(name, true);
        }
        for (const auto& [name, file] : there.files) {
            if (available(name, false)) {
                list.files.emplace(name, file);
            }
        }
        for (const fs::path& name : there.folders) {
            if (available(name, true)) {
                list.folders.insert(name);
            }
        }
        if (ambiguous) {
            return Fail(error, "Cannot combine a shared save with a legacy save for one "
                               "program. Choose an empty destination to keep both sets", to);
        }
        return true;
    };

    // The whole directory is made under another name, so that no half of one is ever there.
    const fs::path copy = MakeCopyFolder(to, error);
    if (copy.empty()) {
        return {};
    }
    fs::path directory;
    std::error_code ec;
    if (!fs::create_directory(copy / "user", ec) || !fs::create_directory(SaveFolder(copy), ec)) {
        Fail(error, "Could not make the save folders in", copy, ec);
    } else if (CopyUnchanged(gather, SaveFolder(copy), hook, error) &&
        SyncCopy(copy / "user", true, error) && SyncCopy(copy, true, error)) {
        for (int number = 1; number < 100 && directory.empty(); ++number) {
            const fs::path name = to / (number == 1 ? std::string{"Lichii saves"}
                                                    : fmt::format("Lichii saves ({})", number));
            if (fs::symlink_status(name, ec).type() == fs::file_type::not_found) {
                if (!RenameFolder(copy, name, error)) {
                    break;
                }
                if (!SyncCopy(to, true, error)) {
                    error += " " + Tell("The copy remains here", name, {});
                    return {};
                }
                directory = name;
            }
        }
        if (directory.empty() && error.empty()) {
            Fail(error, "Could not find a name for a new folder", to);
        }
    }
    if (directory.empty()) {
        std::error_code remove_ec;
        fs::remove_all(copy, remove_ec); // Made above, by us
        if (remove_ec) {
            error += " " + Tell("Could not remove the temporary copy", copy, remove_ec);
        }
    }
    return directory;
}

} // namespace FrontendCommon
