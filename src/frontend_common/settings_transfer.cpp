// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <set>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <stdio.h>
#endif
#include <unistd.h>
#endif

#ifndef SI_NO_CONVERSION
#define SI_NO_CONVERSION 1
#endif
#include <SimpleIni.h>
#undef LoadString
#undef CreateFile
#undef DeleteFile
#undef CopyFile
#undef CreateDirectory
#undef MoveFile

#include "common/fs/fs_paths.h"
#include "common/fs/fs_util.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "frontend_common/settings_transfer.h"

namespace FrontendCommon::SettingsTransfer {

namespace {

namespace fs = std::filesystem;

constexpr char GlobalFile[] = "qt-config.ini";
constexpr char SwitchesFile[] = "nx2_switches.txt";
constexpr char ManifestFile[] = "manifest.ini";
// Pre-marker versions treat anything in settings_import_backup as an import, including
// its account-wide switches. Leave their folder intact and keep all new copies separate.
constexpr char BackupDir[] = "settings_undo_backup";
// Written last into a copy. Only an unspent marker identifies a complete, restorable copy.
constexpr char CopyMarker[] = "copy_complete";
constexpr char ImportCopy[] = "import";
constexpr char ResetCopy[] = "reset";
constexpr char PendingReset[] = "reset_in_progress";
constexpr char PendingImport[] = "import_in_progress";
constexpr std::array FileDirs{"custom", "input"};

#ifdef _WIN32
constexpr char ThisOs[] = "Windows";
#elif defined(__ANDROID__)
constexpr char ThisOs[] = "Android";
#elif defined(__APPLE__)
constexpr char ThisOs[] = "macOS";
#elif defined(__linux__)
constexpr char ThisOs[] = "Linux";
#else
constexpr char ThisOs[] = "Other";
#endif

fs::path U8Path(std::string_view utf8) {
    return fs::path{Common::FS::ToU8String(utf8)};
}

fs::path ConfigDir() {
    // Even a short root may contain a long journal or temporary filename.
    return Common::FS::NativePath(Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir),
                                  Common::FS::PathUsage::Tree);
}

std::string Slashes(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    // A root ("/", "C:/") keeps its separator.
    while (path.size() > 1 && path.back() == '/' && !(path.size() == 3 && path[1] == ':')) {
        path.pop_back();
    }
    return path;
}

std::string Lower(std::string_view text) {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower;
}

bool IsIni(std::string_view name) {
    return name.size() > 4 && name.ends_with(".ini");
}

bool IsSettingsFile(std::string_view name) {
    if (name == GlobalFile || name == SwitchesFile) {
        return true;
    }
    for (const std::string_view dir : FileDirs) {
        if (name.size() > dir.size() + 1 && name.starts_with(dir) && name[dir.size()] == '/') {
            const auto file = name.substr(dir.size() + 1);
            return IsIni(file) && file.front() != '.' &&
                   file.find_first_of("/\\:") == std::string_view::npos;
        }
    }
    return false;
}

std::optional<std::string> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return std::nullopt;
    }
    std::string contents{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    if (file.bad()) {
        return std::nullopt;
    }
    return contents;
}

// Owner-only, as Config::WriteToIni writes the config: the files carry this install's tokens.
void MakePrivate([[maybe_unused]] const fs::path& path, [[maybe_unused]] bool directory) {
#ifndef _WIN32
    std::error_code ec;
    fs::permissions(
        path, directory ? fs::perms::owner_all : fs::perms::owner_read | fs::perms::owner_write,
        fs::perm_options::replace, ec);
#endif
}

// A synced file does not make its name durable. On POSIX flush child directories before
// publishing their parent. On Windows use write-through moves for the names themselves.
bool SyncDirectory([[maybe_unused]] const fs::path& path) {
#ifndef _WIN32
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool synced = ::fsync(fd) == 0;
    return ::close(fd) == 0 && synced;
#else
    return true;
#endif
}

bool Rename(const fs::path& from, const fs::path& to, bool replace) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(),
                       MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0)) != 0;
#else
    static_cast<void>(replace);
    std::error_code ec;
    fs::rename(from, to, ec);
    return !ec;
#endif
}

// Replaces the file only after the whole of it is written. Callers sync the directories
// of the whole batch before committing it, including on rollback.
bool WriteFile(const fs::path& path, const std::string& contents, bool replace = true,
               bool* sync_failed = nullptr, std::vector<fs::path>* new_parents = nullptr) {
    std::error_code ec;
    // The account-wide switches can live outside the portable configuration tree.
    // Remember each missing directory's parent, starting with the deepest one.
    std::vector<fs::path> missing;
    if (new_parents) {
        auto folder = path.parent_path();
        while (!folder.empty() && !fs::exists(folder, ec)) {
            if (ec || folder == folder.root_path()) {
                return false;
            }
            folder = folder.parent_path();
            missing.push_back(folder);
        }
    }
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    if (new_parents) {
        new_parents->insert(new_parents->end(), missing.begin(), missing.end());
    }
    fs::path temporary = path;
    temporary += ".import.tmp";
    fs::remove(temporary, ec);
    {
        // Created empty and made private before anything is written into it.
        std::ofstream create{temporary, std::ios::binary};
        if (!create) {
            return false;
        }
    }
    MakePrivate(temporary, false);
    // Flush each file before publishing it, including the completion marker written last.
#ifdef _WIN32
    std::FILE* file = nullptr;
    _wfopen_s(&file, temporary.c_str(), L"wb");
#else
    std::FILE* file = std::fopen(temporary.c_str(), "wb");
#endif
    bool written = false;
    if (file) {
        written = std::fwrite(contents.data(), 1, contents.size(), file) == contents.size() &&
                  std::fflush(file) == 0;
        if (written) {
#ifdef _WIN32
            written = _commit(_fileno(file)) == 0;
#else
            written = ::fsync(::fileno(file)) == 0;
#endif
            if (!written && sync_failed) {
                *sync_failed = true;
            }
        }
        written = std::fclose(file) == 0 && written;
    }
    if (!written) {
        fs::remove(temporary, ec);
        return false;
    }
    if (!replace) {
        // A reset removed this name. Even an editor outside the transfer lock
        // may have recreated it since then. Never overwrite the new entry.
#ifdef _WIN32
        if (MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
#else
        // Prefer a no-replace rename on volumes without hard links, including
        // portable installations on FAT. A conflicting name is never removed.
#if defined(__linux__) && defined(SYS_renameat2)
        constexpr unsigned no_replace = 1; // RENAME_NOREPLACE
        if (::syscall(SYS_renameat2, AT_FDCWD, temporary.c_str(), AT_FDCWD, path.c_str(),
                      no_replace) == 0) {
            return true;
        }
#elif defined(__APPLE__) && defined(RENAME_EXCL)
        if (::renamex_np(temporary.c_str(), path.c_str(), RENAME_EXCL) == 0) {
            return true;
        }
#endif
        if (::link(temporary.c_str(), path.c_str()) == 0) {
            fs::remove(temporary, ec);
            return true;
        }
#endif
        fs::remove(temporary, ec);
        return false;
    }
    if (!Rename(temporary, path, true)) {
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

// Where the settings files live: a config directory (or the import's copy of one), and the
// nx2_switches.txt that goes with it.
struct Location {
    fs::path root;
    fs::path switches;

    fs::path PathOf(const std::string& name) const {
        return name == SwitchesFile ? switches : root / U8Path(name).make_preferred();
    }
};

bool Allowed(std::string_view step);

bool SyncFiles(const Location& location, const Files& files,
               const std::vector<fs::path>& new_parents = {}) {
    std::set<fs::path> folders;
    for (const auto& [name, unused] : files) {
        const auto folder = location.PathOf(name).parent_path();
        if (folder != location.root) {
            folders.insert(folder);
        }
    }
    for (const auto& folder : folders) {
        if (!SyncDirectory(folder)) {
            return false;
        }
    }
    for (const auto& parent : new_parents) {
        if (parent != location.root && (!Allowed("sync-parent") || !SyncDirectory(parent))) {
            return false;
        }
    }
    return SyncDirectory(location.root);
}

// The user's nx2_switches.txt, where LoadNx2Switches (lichii/nx2_switches.h) reads it: beside the
// config on Linux, in %APPDATA%\lichii on Windows, outside a portable install's folder in both.
fs::path SwitchesPath() {
#ifdef _WIN32
    const auto base = Common::FS::GetAppDataRoamingDirectory();
#else
    const auto base = Common::FS::GetDataDirectory("XDG_CONFIG_HOME");
#endif
    return base.is_absolute()
               ? Common::FS::NativePath(base / EDEN_DIR / SwitchesFile, Common::FS::PathUsage::Tree)
               : fs::path{};
}

Location Live() {
    return {ConfigDir(), SwitchesPath()};
}

Location Backup() {
    const auto root = ConfigDir() / BackupDir;
    return {root, root / SwitchesFile};
}

// Whether the path exists; nullopt when that can't be told (fs::exists clears ec on "not found").
std::optional<bool> Exists(const fs::path& path) {
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) {
        LOG_ERROR(Config, "Could not check {}: {}", Common::FS::PathToUTF8String(path),
                  ec.message());
        return std::nullopt;
    }
    return exists;
}

// The settings files at a location; nullopt when one of them, or a folder of them, can't be read
// or can't be told absent.
std::optional<Files> ReadFiles(const Location& location, bool local_reset = false,
                               const std::string* saved = nullptr,
                               std::set<std::string>* protected_edits = nullptr,
                               bool reject_links = false) {
    Files files;
    std::error_code ec;
    for (const char* name : {GlobalFile, SwitchesFile}) {
        if (saved && std::string_view{name} == GlobalFile) {
            files.emplace(name, *saved);
            continue;
        }
        const auto path = location.PathOf(name);
        if (path.empty()) {
            continue;
        }
        if (local_reset || reject_links) {
            const auto status = fs::symlink_status(path, ec);
            if (!ec && fs::exists(status) && !fs::is_regular_file(status)) {
                if (!protected_edits) {
                    return std::nullopt;
                }
                protected_edits->insert(name);
                continue;
            }
        }
        const auto exists = Exists(path);
        if (!exists) {
            return std::nullopt;
        }
        if (!*exists) {
            continue;
        }
        auto contents = ReadFile(path);
        if (!contents) {
            LOG_ERROR(Config, "Could not read {}", Common::FS::PathToUTF8String(path));
            return std::nullopt;
        }
        files.emplace(name, std::move(*contents));
    }
    for (const char* dir : FileDirs) {
        const auto folder = location.root / dir;
        if ((local_reset || reject_links) && fs::is_symlink(fs::symlink_status(folder, ec))) {
            if (!protected_edits) {
                return std::nullopt;
            }
            protected_edits->insert(dir);
            continue;
        }
        const auto exists = Exists(folder);
        if (!exists) {
            return std::nullopt;
        }
        if (!*exists) {
            continue;
        }
        if (local_reset && !fs::is_directory(fs::status(folder, ec))) {
            if (!ec && protected_edits) {
                protected_edits->insert(dir);
                continue;
            }
            return std::nullopt;
        }
        fs::directory_iterator it{folder, ec};
        for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
            const auto relative =
                std::string(dir) + "/" + Common::FS::PathToUTF8String(it->path().filename());
            // A game without a title ID can use a hidden ROM basename. Local snapshots
            // enumerate directory entries directly. Keep the stricter archive filter.
            if (!IsSettingsFile(relative) &&
                !(local_reset && relative.starts_with("custom/") && relative.ends_with(".ini"))) {
                continue;
            }
            const auto status = it->symlink_status(ec);
            if (!ec && protected_edits && !fs::is_regular_file(status)) {
                protected_edits->insert(relative);
                continue;
            }
            if (ec || ((local_reset || reject_links) && fs::is_symlink(status))) {
                LOG_ERROR(Config, "Cannot snapshot linked or unreadable {}", relative);
                return std::nullopt;
            }
            if (local_reset && !fs::is_regular_file(status)) {
                continue;
            }
            auto contents = ReadFile(it->path());
            if (!contents) {
                LOG_ERROR(Config, "Could not read {}", Common::FS::PathToUTF8String(it->path()));
                return std::nullopt;
            }
            files.emplace(relative, std::move(*contents));
        }
        if (ec) {
            LOG_ERROR(Config, "Could not list {}", Common::FS::PathToUTF8String(folder));
            return std::nullopt;
        }
    }
    return files;
}

// Resolve before replacing any files, while both spellings still refer to the same entry.
// A case-sensitive directory may legitimately contain both Game.ini and game.ini.
bool MatchDestinations(const Location& live, const Files& current, Files& files,
                       const std::set<std::string>* protected_edits = nullptr) {
    Files matched;
    for (auto& [name, text] : files) {
        const auto path = live.PathOf(name);
        if (path.empty()) {
            return false;
        }
        const std::string* destination = &name;
        // A later edit can be a directory or a link under another spelling.
        // Inspect the entry itself before any equivalence check follows it.
        bool protected_path = false;
        if (protected_edits) {
            std::error_code ec;
            protected_path = protected_edits->contains(name.substr(0, name.find('/'))) ||
                             !fs::is_regular_file(fs::symlink_status(path, ec));
            if (ec && ec != std::errc::no_such_file_or_directory) {
                return false;
            }
        }
        if (!current.contains(name) && !protected_path) {
            const auto exists = Exists(path);
            if (!exists) {
                return false;
            }
            if (*exists) {
                destination = nullptr;
                for (const auto& [other, unused] : current) {
                    const auto candidate = live.PathOf(other);
                    if (candidate.parent_path() != path.parent_path()) {
                        continue;
                    }
                    std::error_code ec;
                    if (fs::equivalent(path, candidate, ec)) {
                        if (destination) {
                            return false;
                        }
                        destination = &other;
                    } else if (ec) {
                        return false;
                    }
                }
                if (!destination) {
                    return false;
                }
            }
        }
        if (!matched.emplace(*destination, std::move(text)).second) {
            return false;
        }
    }
    files = std::move(matched);
    return true;
}

bool WriteFiles(const Location& location, const Files& files, bool* sync_failed = nullptr) {
    for (const auto& [name, contents] : files) {
        const auto path = location.PathOf(name);
        // Staging is empty. Never collapse two distinct names on the backup volume.
        if (path.empty() || Exists(path) != false ||
            !WriteFile(path, contents, true, sync_failed)) {
            LOG_ERROR(Config, "Could not write {}", name);
            return false;
        }
    }
    return true;
}

bool RemoveSettingsFiles(const Location& location, const Files& files) {
    bool removed = true;
    for (const auto& [name, contents] : files) {
        std::error_code ec;
        fs::remove(location.PathOf(name), ec);
        if (ec) {
            LOG_ERROR(Config, "Could not remove {}: {}", name, ec.message());
            removed = false;
        }
    }
    return removed;
}

std::unique_ptr<CSimpleIniA> LoadIni(const std::string& text) {
    auto ini = std::make_unique<CSimpleIniA>();
    ini->SetUnicode(true);
    ini->SetSpaces(false);
    ini->LoadData(text);
    return ini;
}

std::string SaveIni(const CSimpleIniA& ini) {
    std::string text;
    ini.Save(text);
    return text;
}

std::vector<std::pair<std::string, std::string>> Entries(const CSimpleIniA& ini) {
    std::vector<std::pair<std::string, std::string>> entries;
    CSimpleIniA::TNamesDepend sections;
    ini.GetAllSections(sections);
    sections.sort(CSimpleIniA::Entry::LoadOrder());
    for (const auto& section : sections) {
        CSimpleIniA::TNamesDepend keys;
        ini.GetAllKeys(section.pItem, keys);
        keys.sort(CSimpleIniA::Entry::LoadOrder());
        for (const auto& key : keys) {
            entries.emplace_back(section.pItem, key.pItem);
        }
    }
    return entries;
}

std::vector<std::string> Components(std::string_view key) {
    std::vector<std::string> components;
    std::size_t start = 0;
    for (std::size_t end; (end = key.find('\\', start)) != std::string_view::npos;
         start = end + 1) {
        components.emplace_back(key.substr(start, end - start));
    }
    components.emplace_back(key.substr(start));
    return components;
}

// Tokens, passwords and API keys, with their \default and \use_global flags.
bool IsSecret(std::string_view key) {
    for (const auto& component : Components(key)) {
        const auto lower = Lower(component);
        for (const std::string_view word : {"token", "password", "api_key", "secret"}) {
            if (lower.find(word) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

bool RemoveSecrets(CSimpleIniA& ini) {
    bool removed = false;
    for (const auto& [section, key] : Entries(ini)) {
        if (IsSecret(key)) {
            removed |= ini.Delete(section.c_str(), key.c_str());
        }
    }
    return removed;
}

bool IsFlag(std::string_view key) {
    return key.ends_with("\\default") || key.ends_with("\\use_global");
}

// Values are written with '/' separators and quoted when they hold a special character
// (Config::AdjustOutputString).
std::string Unquote(std::string_view value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    return std::string(value);
}

std::string Quote(std::string value) {
    if (value.find_first_of("!#$%^&*|;'\",<>?`~=") != std::string::npos) {
        return '"' + value + '"';
    }
    return value;
}

bool IsAbsolutePath(std::string_view value) {
    if (value.size() >= 2 && (value[0] == '/' || value[0] == '\\')) {
        return value[1] != ' ';
    }
    return value.size() >= 3 && std::isalpha(static_cast<unsigned char>(value[0])) &&
           value[1] == ':' && (value[2] == '/' || value[2] == '\\');
}

struct Root {
    std::string path;
    bool case_insensitive;

    // What follows the root in the path ("" for the root itself), or nullopt outside it.
    std::optional<std::string> Rest(const std::string& value) const {
        if (path.empty() || value.size() < path.size()) {
            return std::nullopt;
        }
        const auto head = value.substr(0, path.size());
        if (case_insensitive ? Lower(head) != Lower(path) : head != path) {
            return std::nullopt;
        }
        if (value.size() > path.size() && value[path.size()] != '/') {
            return std::nullopt;
        }
        return value.substr(path.size());
    }
};

#ifdef _WIN32
constexpr bool HostCaseInsensitive = true;
#else
constexpr bool HostCaseInsensitive = false;
#endif

struct PathRules {
    // The source install's directories, longest first, each with this install's equivalent.
    std::vector<std::pair<Root, std::string>> moves;
    std::vector<Root> local;

    explicit PathRules(const Manifest& manifest) {
        using Common::FS::EdenPath;
        const bool windows = manifest.os == "Windows";
        const std::array<std::pair<std::string, EdenPath>, 3> dirs{{
            {manifest.data_dir, EdenPath::EdenDir},
            {manifest.config_dir, EdenPath::ConfigDir},
            {manifest.cache_dir, EdenPath::CacheDir},
        }};
        for (const auto& [source, dir] : dirs) {
            const auto here = Slashes(Common::FS::GetEdenPathString(dir));
            local.push_back({here, HostCaseInsensitive});
            if (IsAbsolutePath(source)) {
                moves.push_back({{Slashes(source), windows}, here});
            }
        }
        std::sort(moves.begin(), moves.end(), [](const auto& a, const auto& b) {
            return a.first.path.size() > b.first.path.size();
        });
    }

    std::optional<std::string> Move(const std::string& path) const {
        for (const auto& [source, here] : moves) {
            if (const auto rest = source.Rest(path)) {
                return here + *rest;
            }
        }
        return std::nullopt;
    }

    bool Keeps(const std::string& path) const {
        for (const auto& root : local) {
            if (root.Rest(path)) {
                return true;
            }
        }
        std::error_code ec;
        return fs::exists(U8Path(path), ec);
    }
};

// A config array index: 1-based, and far below anything a real config holds.
std::optional<int> Index(std::string_view text) {
    int index = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), index);
    if (error != std::errc{} || end != text.data() + text.size() || index < 1 || index > 1 << 20) {
        return std::nullopt;
    }
    return index;
}

// The element of a numbered config array (Config::BeginArray) the key belongs to: the array's key
// prefix, such as "gamedirs\\", and the element's 1-based index.
std::optional<std::pair<std::string, int>> ArrayElement(const CSimpleIniA& ini, const char* section,
                                                        std::string_view key) {
    const auto components = Components(key);
    for (std::size_t i = components.size() - 1; i-- > 0;) {
        const auto index = Index(components[i]);
        if (!index) {
            continue;
        }
        std::string prefix;
        for (std::size_t j = 0; j < i; ++j) {
            prefix.append(components[j]).push_back('\\');
        }
        if (ini.GetValue(section, (prefix + "size").c_str(), nullptr) != nullptr) {
            return std::make_pair(prefix, *index);
        }
    }
    return std::nullopt;
}

// Removes an array element and moves the ones after it down, as if it was never written.
void RemoveArrayElement(CSimpleIniA& ini, const char* section, const std::string& prefix,
                        int index) {
    std::vector<std::pair<int, std::pair<std::string, std::string>>> later;
    for (const auto& [entry_section, key] : Entries(ini)) {
        if (entry_section != section || !key.starts_with(prefix)) {
            continue;
        }
        const auto rest = std::string_view(key).substr(prefix.size());
        const auto slash = rest.find('\\');
        const auto element_index =
            slash == std::string_view::npos ? std::nullopt : Index(rest.substr(0, slash));
        if (!element_index) {
            continue;
        }
        const int element = *element_index;
        if (element == index) {
            ini.Delete(section, key.c_str());
        } else if (element > index) {
            later.push_back({element, {key, std::string(rest.substr(slash))}});
        }
    }
    std::sort(later.begin(), later.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [element, names] : later) {
        const std::string value = ini.GetValue(section, names.first.c_str(), "");
        ini.Delete(section, names.first.c_str());
        ini.SetValue(section, (prefix + std::to_string(element - 1) + names.second).c_str(),
                     value.c_str());
    }
    const auto size_key = prefix + "size";
    const long size = ini.GetLongValue(section, size_key.c_str(), 0);
    ini.SetLongValue(section, size_key.c_str(), std::max(0L, size - 1));
}

void RemoveSetting(CSimpleIniA& ini, const char* section, const std::string& key) {
    for (const auto& [entry_section, entry_key] : Entries(ini)) {
        if (entry_section == section && (entry_key == key || entry_key.starts_with(key + "\\"))) {
            ini.Delete(section, entry_key.c_str());
        }
    }
}

// Moves the paths inside the source install's directories to this install's, and drops the paths
// this machine lacks. True when it changed the file.
// The paths of the recent files, which the launcher keeps as one value ("a, b").
std::optional<std::vector<std::string>> PathList(std::string_view key, const std::string& value) {
    if (!key.ends_with("recentFiles")) {
        return std::nullopt;
    }
    std::vector<std::string> paths;
    for (std::size_t start = 0, end; start < value.size(); start = end + 2) {
        end = std::min(value.find(", ", start), value.size());
        paths.push_back(Slashes(value.substr(start, end - start)));
    }
    return paths;
}

// Moves the paths inside the source install's directories to this install's, and drops the paths
// this machine lacks. True when it changed the file.
bool MapPaths(CSimpleIniA& ini, const std::string& file, const PathRules& rules,
              const CSimpleIniA* local, ImportPlan& plan) {
    bool changed = false;
    for (const auto& [section, key] : Entries(ini)) {
        if (IsFlag(key)) {
            continue;
        }
        const auto raw = Unquote(ini.GetValue(section.c_str(), key.c_str(), ""));
        if (const auto paths = PathList(key, raw)) {
            // A history, so missing entries leave quietly.
            std::string kept;
            for (const auto& path : *paths) {
                const auto here = rules.Move(path).value_or(path);
                if (!IsAbsolutePath(here) || rules.Keeps(here)) {
                    kept.append(kept.empty() ? "" : ", ").append(here);
                }
            }
            if (kept != raw) {
                ini.SetValue(section.c_str(), key.c_str(), Quote(kept).c_str());
                changed = true;
            }
            continue;
        }
        const auto value = Slashes(raw);
        if (!IsAbsolutePath(value)) {
            continue;
        }
        if (auto moved = rules.Move(value); moved && *moved != value) {
            ini.SetValue(section.c_str(), key.c_str(), Quote(*moved).c_str());
            plan.moved.push_back({file, section + "/" + key, value, *moved});
            changed = true;
        }
    }
    // This install's own values are taken as they are, even when their folder is gone too.
    std::set<std::pair<std::string, std::string>> local_values;
    // Each removal can renumber an array, so look again from the start after every one.
    for (bool again = true; again;) {
        again = false;
        for (const auto& [section, key] : Entries(ini)) {
            if (IsFlag(key) || local_values.contains({section, key})) {
                continue;
            }
            const auto raw = Unquote(ini.GetValue(section.c_str(), key.c_str(), ""));
            const auto value = Slashes(raw);
            if (PathList(key, raw) || !IsAbsolutePath(value) || rules.Keeps(value)) {
                continue;
            }
            PathChange change{file, section + "/" + key, value, {}};
            if (const auto element = ArrayElement(ini, section.c_str(), key)) {
                RemoveArrayElement(ini, section.c_str(), element->first, element->second);
            } else {
                RemoveSetting(ini, section.c_str(), key);
                // A folder this install already uses, such as its own NAND, stays.
                const char* here =
                    local ? local->GetValue(section.c_str(), key.c_str(), nullptr) : nullptr;
                if (here != nullptr) {
                    change.to = Slashes(Unquote(here));
                    for (const auto& [local_section, local_key] : Entries(*local)) {
                        if (local_section == section &&
                            (local_key == key || local_key.starts_with(key + "\\"))) {
                            ini.SetValue(section.c_str(), local_key.c_str(),
                                         local->GetValue(section.c_str(), local_key.c_str(), ""));
                            local_values.insert({section, local_key});
                        }
                    }
                }
            }
            plan.dropped.push_back(std::move(change));
            changed = again = true;
            break;
        }
    }
    return changed;
}

std::string Now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    std::array<char, 32> text{};
    const auto length = std::strftime(text.data(), text.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(text.data(), length);
}

} // namespace

std::optional<Bundle> Collect() {
    using Common::FS::EdenPath;
    Bundle bundle;
    bundle.manifest.build = Common::g_build_fullname;
    while (!bundle.manifest.build.empty() && bundle.manifest.build.back() == ' ') {
        bundle.manifest.build.pop_back();
    }
    bundle.manifest.revision = Common::g_scm_rev;
    bundle.manifest.os = ThisOs;
    bundle.manifest.created = Now();
    bundle.manifest.data_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::EdenDir));
    bundle.manifest.config_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::ConfigDir));
    bundle.manifest.cache_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::CacheDir));
    auto files = ReadFiles(Live());
    if (!files) {
        return std::nullopt;
    }
    bundle.files = std::move(*files);
    for (auto& [name, contents] : bundle.files) {
        if (IsIni(name)) {
            auto ini = LoadIni(contents);
            if (RemoveSecrets(*ini)) {
                contents = SaveIni(*ini);
            }
        }
    }
    return bundle;
}

Files Pack(const Bundle& bundle) {
    const auto& manifest = bundle.manifest;
    CSimpleIniA ini;
    ini.SetUnicode(true);
    ini.SetSpaces(false);
    ini.SetLongValue("Lichii", "format_version", manifest.format_version);
    ini.SetValue("Lichii", "build", manifest.build.c_str());
    ini.SetValue("Lichii", "revision", manifest.revision.c_str());
    ini.SetValue("Lichii", "os", manifest.os.c_str());
    ini.SetValue("Lichii", "created", manifest.created.c_str());
    ini.SetValue("Paths", "data_dir", manifest.data_dir.c_str());
    ini.SetValue("Paths", "config_dir", manifest.config_dir.c_str());
    ini.SetValue("Paths", "cache_dir", manifest.cache_dir.c_str());
    Files entries = bundle.files;
    entries[ManifestFile] = SaveIni(ini);
    return entries;
}

Opened Unpack(const Files& entries) {
    Opened opened;
    const auto found = entries.find(ManifestFile);
    if (found == entries.end()) {
        opened.error = OpenError::NotSettingsFile;
        return opened;
    }
    const auto ini = LoadIni(found->second);
    auto& manifest = opened.manifest;
    manifest.format_version = static_cast<int>(ini->GetLongValue("Lichii", "format_version", 0));
    manifest.build = ini->GetValue("Lichii", "build", "");
    manifest.revision = ini->GetValue("Lichii", "revision", "");
    manifest.os = ini->GetValue("Lichii", "os", "");
    manifest.created = ini->GetValue("Lichii", "created", "");
    manifest.data_dir = ini->GetValue("Paths", "data_dir", "");
    manifest.config_dir = ini->GetValue("Paths", "config_dir", "");
    manifest.cache_dir = ini->GetValue("Paths", "cache_dir", "");
    if (manifest.format_version <= 0) {
        opened.error = OpenError::NotSettingsFile;
        return opened;
    }
    if (manifest.format_version > FormatVersion) {
        opened.error = OpenError::NewerFormat;
        return opened;
    }
    Bundle bundle{manifest, {}};
    for (const auto& [name, contents] : entries) {
        if (IsSettingsFile(name)) {
            bundle.files.emplace(name, contents);
        }
    }
    opened.bundle = std::move(bundle);
    return opened;
}

ImportPlan Plan(const Bundle& bundle) {
    ImportPlan plan;
    const PathRules rules{bundle.manifest};
    const auto config_dir = ConfigDir();
    const auto here = LoadIni(ReadFile(config_dir / GlobalFile).value_or(std::string{}));
    for (const auto& [name, contents] : bundle.files) {
        std::string written = contents;
        if (IsIni(name)) {
            auto ini = LoadIni(contents);
            const bool global = name == GlobalFile;
            bool changed = MapPaths(*ini, name, rules, global ? here.get() : nullptr, plan);
            if (global) {
                changed |= RemoveSecrets(*ini);
                for (const auto& [section, key] : Entries(*here)) {
                    if (IsSecret(key)) {
                        ini->SetValue(section.c_str(), key.c_str(),
                                      here->GetValue(section.c_str(), key.c_str(), ""));
                        changed = true;
                    }
                }
            }
            if (changed) {
                written = SaveIni(*ini);
            }
        }
        std::error_code ec;
        if (name == GlobalFile) {
            plan.global = true;
        } else if (name == SwitchesFile) {
            plan.switches = true;
        } else if (name.starts_with("custom/")) {
            ++plan.games;
            plan.games_replaced +=
                fs::exists(config_dir / U8Path(name).make_preferred(), ec) ? 1 : 0;
        } else {
            ++plan.input_profiles;
        }
        plan.files.emplace(name, std::move(written));
    }
    return plan;
}

namespace {

std::function<bool(std::string_view)> step_check;

// False when a test makes this step fail.
bool Allowed(std::string_view step) {
    return !step_check || step_check(step);
}

// A sibling of the published copy, including the previous recovery point.
fs::path BackupRoot(const char* suffix) {
    auto root = Backup().root;
    root += suffix;
    return root;
}

// Whether the path is known not to exist.
bool Absent(const fs::path& path) {
    const auto exists = Exists(path);
    return exists && !*exists;
}

// A directory or device in place of a marker must not be opened as a file.
std::optional<std::string> ReadMarker(const fs::path& marker, bool* absent = nullptr) {
    std::error_code ec;
    const auto status = fs::symlink_status(marker, ec);
    if (absent) {
        *absent = status.type() == fs::file_type::not_found &&
                  (!ec || ec == std::errc::no_such_file_or_directory);
    }
    if (ec || !fs::is_regular_file(status)) {
        return std::nullopt;
    }
    try {
        return ReadFile(marker);
    } catch (const std::ios_base::failure&) {
        return std::nullopt;
    }
}

// A crash can leave the durable retirement record in place before unlink.
// Unknown or unreadable markers must still stop recovery and ordinary saves.
bool MarkerAbsent(const fs::path& marker) {
    bool absent = false;
    const auto contents = ReadMarker(marker, &absent);
    return absent || contents == "reset!" || contents == "import!";
}

// What the copy in a folder was made for; nullopt when the folder is not a complete copy.
std::optional<std::string> CopyKind(const fs::path& root) {
    auto kind = ReadMarker(root / CopyMarker);
    if (kind && *kind != ImportCopy && *kind != ResetCopy) {
        kind.reset();
    }
    return kind;
}

// A complete copy that was not put back yet.
struct KeptCopy {
    fs::path root;
    // False for the copy of a reset, which leaves nx2_switches.txt as it is.
    bool switches;
};

// The copy RestoreBackup takes: the published one, or the one a newer copy moved aside, while
// nothing is in the published place. Anything there that is not a complete copy (one that was
// put back, say) is newer than the copy moved aside, so that one stays out of use.
std::optional<KeptCopy> ActiveCopy() {
    auto root = Backup().root;
    auto kind = CopyKind(root);
    if (!MarkerAbsent(root / PendingReset) || !MarkerAbsent(root / PendingImport / CopyMarker) ||
        (!kind && Absent(root))) {
        root = BackupRoot(".prev");
        kind = CopyKind(root);
    }
    if (!kind) {
        return std::nullopt;
    }
    return KeptCopy{std::move(root), *kind == ImportCopy};
}

// An unconfirmed marker must neither trigger reversal nor authorize
// deletion of the recovery tree.
enum class Retirement { Active, ActiveUnconfirmed, Spent, SpentUnconfirmed };

Retirement RetireMarker(const fs::path& marker) {
    if (!Allowed("sync-retirement") || !SyncDirectory(marker.parent_path())) {
        return Retirement::Active;
    }
    std::error_code ec;
#ifdef _WIN32
    auto retired = marker;
    retired += ".retired";
    if (!Rename(marker, retired, true)) {
        return Retirement::Active;
    }
    fs::remove(retired, ec);
    return Retirement::Spent;
#else
    // Commit in the existing file. Unlinking first would require recreating the
    // marker on a failed directory sync, precisely when writes may be failing.
    const int fd = ::open(marker.c_str(),
                          O_WRONLY | O_APPEND | O_SYNC | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return Retirement::Active;
    }
    SCOPE_EXIT { ::close(fd); };
    // Never append to a file that is also reachable through another name.
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1) {
        return Retirement::Active;
    }
    if (::write(fd, "!", 1) != 1 || !Allowed("sync-marker-append")) {
        // O_SYNC can report a writeback error after the byte and new size
        // are visible. Restore this inode before the caller reverses its work.
        const auto repair = [](std::string_view step, auto action) {
            if (!Allowed(step)) {
                return false;
            }
            int result;
            do {
                result = action();
            } while (result != 0 && errno == EINTR);
            return result == 0;
        };
        const bool truncated =
            repair("truncate-marker", [&] { return ::ftruncate(fd, info.st_size); });
        const bool synced = repair("sync-marker-repair", [&] { return ::fsync(fd); });
        if (!truncated || !synced) {
            LOG_ERROR(Config, "Could not confirm recovery of the marker at {}",
                      Common::FS::PathToUTF8String(marker));
        }
        if (truncated || !MarkerAbsent(marker)) {
            return synced ? Retirement::Active : Retirement::ActiveUnconfirmed;
        }
        // If truncation itself failed, follow the visible spent marker.
        if (!synced) {
            return Retirement::SpentUnconfirmed;
        }
    }
    fs::remove(marker, ec);
    return Retirement::Spent;
#endif
}

Retirement Unmark(std::string_view step, const fs::path& root) {
    const bool allowed = Allowed(step);
    if (MarkerAbsent(root / CopyMarker)) {
        return Retirement::Spent;
    }
    return allowed ? RetireMarker(root / CopyMarker) : Retirement::Active;
}

// Retires the copy that was moved aside and removes its folder. The marker goes first, so what
// a failed removal leaves is never taken for a copy. False while that copy is still in use.
bool RetirePrevious() {
    const auto previous = BackupRoot(".prev");
    if (Unmark("unmark-previous", previous) != Retirement::Spent) {
        LOG_ERROR(Config, "Could not retire the settings copy in {}",
                  Common::FS::PathToUTF8String(previous));
        return false;
    }
    std::error_code ec;
    if (Allowed("remove-previous")) {
        fs::remove_all(previous, ec);
    }
    if (!Absent(previous)) {
        // A retired copy may still contain a locked file. Leave it outside the two
        // active names. Never replace another leftover or move a marked copy.
        if (!MarkerAbsent(previous / CopyMarker)) {
            return false;
        }
        for (int i = 0; i < 100; ++i) {
            auto retired = previous;
            retired += ".retired." + std::to_string(i);
            if (Absent(retired)) {
                return Rename(previous, retired, false) && SyncDirectory(previous.parent_path());
            }
        }
        return false;
    }
    return true;
}

bool MoveFolder(std::string_view step, const fs::path& from, const fs::path& to) {
    if (!Allowed(step)) {
        return false;
    }
    if (!Rename(from, to, false)) {
        LOG_ERROR(Config, "Could not move {}", Common::FS::PathToUTF8String(from));
        return false;
    }
    const auto sync_parents = [&] {
        return SyncDirectory(to.parent_path()) &&
               (to.parent_path() == from.parent_path() || SyncDirectory(from.parent_path()));
    };
    if ((step != "publish" || Allowed("sync-publish")) && sync_parents()) {
        return true;
    }
    if (Rename(to, from, false)) {
        sync_parents();
    }
    return false;
}

// Puts a complete copy in the published place. What is there is moved aside first, never
// removed: an earlier copy stays the one RestoreBackup takes until the new one is in its place.
bool Publish(const fs::path& staging, bool keep_previous) {
    const auto published = Backup().root;
    const auto previous = BackupRoot(".prev");
    const auto earlier = Exists(published);
    if (!earlier) {
        return false;
    }
    // With something in the published place, what was moved aside before is older than that and
    // already replaced by it. With nothing there, it may be the copy in use and stays.
    if (*earlier && (!RetirePrevious() || !Absent(previous) ||
                     !MoveFolder("move-aside", published, previous))) {
        return false;
    }
    if (!MoveFolder("publish", staging, published)) {
        if (*earlier) {
            // Should this fail too, the earlier copy is taken from where it is.
            MoveFolder("move-back", previous, published);
        }
        return false;
    }
    if (!keep_previous) {
        RetirePrevious();
    }
    return true;
}

// Keep the intended bytes beside the before-image so recovery can distinguish
// a partial import from unrelated files or later edits after a process exit.
bool StageImport(const fs::path& root, const Files& files) {
    const auto folder = root / PendingImport;
    const Location target{folder, folder / SwitchesFile};
    std::error_code ec;
    if (!fs::create_directory(folder, ec)) {
        return false;
    }
    MakePrivate(folder, true);
    return WriteFiles(target, files) && SyncFiles(target, files) &&
           WriteFile(folder / CopyMarker, ImportCopy) && SyncDirectory(folder);
}

bool KeepCopyOf(const char* kind, const Files& current, bool keep_previous = false,
                bool* publication_failed = nullptr, const Files* importing = nullptr) {
    static std::atomic<unsigned> serial{};
    for (int attempt = 0; attempt < 128; ++attempt) {
        auto root = BackupRoot(".tmp.");
        root += std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
        std::error_code ec;
        if (!fs::create_directory(root, ec)) {
            if (ec && ec != std::errc::file_exists) {
                break;
            }
            continue;
        }
        MakePrivate(root, true);
        const Location staging{root, root / SwitchesFile};
        if (Allowed("write-files") && WriteFiles(staging, current, publication_failed) &&
            (!importing || StageImport(root, *importing)) &&
            (!keep_previous || std::string_view{kind} != ResetCopy ||
             WriteFile(root / PendingReset, ResetCopy, true, publication_failed))) {
            if (Allowed("sync-snapshot") && SyncFiles(staging, current) && Allowed("mark") &&
                WriteFile(root / CopyMarker, kind) && SyncDirectory(root) &&
                Publish(root, keep_previous)) {
                return true;
            }
            if (publication_failed) {
                *publication_failed = true;
            }
        }
        fs::remove_all(root, ec);
        break;
    }
    LOG_ERROR(Config, "Could not keep a copy of the current settings");
    return false;
}

// Reverse only changes made by this operation. In particular, a failed import must
// never take the half-imported live files as its recovery point.
bool Reverse(const Location& live, const Files& before, const Files& changed,
             const std::vector<fs::path>& new_parents = {}) {
    bool complete = true;
    for (const auto& [name, unused] : changed) {
        const auto path = live.PathOf(name);
        std::error_code ec;
        const auto old = before.find(name);
        if (old == before.end()) {
            fs::remove(path, ec);
            if (!ec) {
                continue;
            }
        } else if (ReadFile(path) == old->second || WriteFile(path, old->second)) {
            continue;
        }
        LOG_ERROR(Config, "Could not reverse the change to {}", name);
        complete = false;
    }
    // A later import may reuse directories this attempt created.
    return complete && SyncFiles(live, changed, new_parents);
}

constexpr char Journal[] = "undo_in_progress";

bool ClearJournal(const fs::path& root) {
    const auto result = RetireMarker(root / CopyMarker);
    if (result != Retirement::Spent) {
        return result == Retirement::SpentUnconfirmed;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return true;
}

// After reversing a reset or import, make the earlier Undo point active again.
// Keep the reset before-images separately if an outside writer recreated a file.
bool CancelCopy(std::string_view step, bool preserve) {
    for (int i = 0; i < 100; ++i) {
        auto cancelled = BackupRoot(".cancelled.");
        cancelled += std::to_string(i);
        if (!Absent(cancelled)) {
            continue;
        }
        if (!MoveFolder(step, Backup().root, cancelled)) {
            return false;
        }
        if (!Absent(BackupRoot(".prev"))) {
            // ActiveCopy also finds the previous point if this rename fails.
            MoveFolder("move-back", BackupRoot(".prev"), Backup().root);
        }
        if (preserve) {
            LOG_WARNING(Config, "Kept later edits. The cancelled settings copy is in {}",
                        Common::FS::PathToUTF8String(cancelled));
        } else {
            std::error_code ec;
            fs::remove_all(cancelled, ec);
        }
        return true;
    }
    return false;
}

// A failed append can leave a visible truncation whose sync failed. Confirm
// the marker itself before reversing live changes and discarding the journal.
bool ConfirmMarker(const fs::path& path, std::string_view kind) {
    if (ReadMarker(path) != kind) {
        return false;
    }
#ifndef _WIN32
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return false;
    }
    const bool synced = ::fsync(fd) == 0;
    return ::close(fd) == 0 && synced;
#else
    return true;
#endif
}

bool RecoverReset() {
    const auto root = Backup().root;
    if (MarkerAbsent(root / PendingReset)) {
        return true;
    }
    const auto before = ReadFiles({root, {}}, true);
    if (!before || CopyKind(root) != ResetCopy || !ConfirmMarker(root / PendingReset, ResetCopy) ||
        !before->contains(GlobalFile)) {
        return false;
    }
    bool preserve = false;
    Files restored;
    for (const auto& [name, contents] : *before) {
        if (name != GlobalFile && !name.starts_with("custom/")) {
            continue;
        }
        const auto path = Live().PathOf(name);
        std::error_code ec;
        if (name.starts_with("custom/")) {
            const auto parent = fs::symlink_status(path.parent_path(), ec);
            if (ec && ec != std::errc::no_such_file_or_directory) {
                return false;
            }
            if (fs::exists(parent) && !fs::is_directory(parent)) {
                preserve = true;
                continue;
            }
        }
        // Test the entry itself. Even a dangling link is a newer edit, and a
        // writer can also recreate the name during the no-replace write.
        auto status = fs::symlink_status(path, ec);
        if (status.type() == fs::file_type::not_found &&
            (!ec || ec == std::errc::no_such_file_or_directory)) {
            if (WriteFile(path, contents, false)) {
                restored.emplace(name, std::string{});
                continue;
            }
            status = fs::symlink_status(path, ec);
        }
        if (ec || !fs::exists(status)) {
            return false;
        }
        if (!fs::is_regular_file(status) || ReadFile(path) != contents) {
            LOG_WARNING(Config, "Leaving the newer or unreadable {} in place", name);
            preserve = true;
        } else {
            restored.emplace(name, std::string{});
        }
    }
    return SyncFiles(Live(), restored) && CancelCopy("cancel-reset", preserve);
}

bool RecoverImport() {
    const auto backup = Backup();
    const auto journal = backup.root / PendingImport;
    if (MarkerAbsent(journal / CopyMarker)) {
        return true;
    }
    if (CopyKind(backup.root) != ImportCopy || !ConfirmMarker(journal / CopyMarker, ImportCopy)) {
        return false;
    }
    const auto before = ReadFiles(backup);
    const auto target = ReadFiles({journal, journal / SwitchesFile});
    const auto live = Live();
    std::set<std::string> protected_edits;
    const auto current = ReadFiles(live, true, nullptr, &protected_edits);
    if (!before || !target || !current) {
        return false;
    }
    Files changed;
    bool preserve = !protected_edits.empty();
    for (const auto& [name, text] : *target) {
        const auto old = before->find(name);
        const auto now = current->find(name);
        if (now != current->end() && now->second == text) {
            changed.emplace(name, std::string{});
        } else if (now == current->end() ? old != before->end()
                                         : old == before->end() || old->second != now->second) {
            preserve = true;
        }
    }
    return Reverse(live, *before, changed) && CancelCopy("cancel-import", preserve);
}

// Use the same check during startup and under a shared save lock. A new save,
// even one byte-identical to an Undo target, must not join an interrupted Undo.
bool RecoveryPending() {
    const auto root = Backup().root;
    if (!MarkerAbsent(root / PendingReset) || !MarkerAbsent(root / PendingImport / CopyMarker)) {
        return true;
    }
    const auto active = Absent(root) ? BackupRoot(".prev") : root;
    return !MarkerAbsent(active / CopyMarker) && !MarkerAbsent(active / Journal / CopyMarker);
}

// An interrupted reset Undo retains its before-image inside that exact recovery point.
// Only reverse files that still look like our own changes. Leave later edits alone.
bool RecoverLocked() {
    if (!RecoverReset() || !RecoverImport()) {
        return false;
    }
    const auto copy = ActiveCopy();
    if (!copy || copy->switches) {
        // An unreadable or invalid marker cannot identify the journal's target.
        // Keep both in place and fail startup if a save would still be blocked.
        return !RecoveryPending();
    }
    const auto journal = copy->root / Journal;
    if (MarkerAbsent(journal / CopyMarker)) {
        return true;
    }
    const Location live{ConfigDir(), {}};
    auto before = ReadFiles({journal, {}}, true);
    auto target = ReadFiles({copy->root, {}}, true);
    // A link, directory or other non-file replacing a setting is a later edit.
    // Never follow it or recreate the previous file over it.
    std::set<std::string> protected_edits;
    const auto current = ReadFiles(live, true, nullptr, &protected_edits);
    if (!before || !target || !current || !ConfirmMarker(copy->root / CopyMarker, ResetCopy) ||
        !ConfirmMarker(journal / CopyMarker, ResetCopy) ||
        !MatchDestinations(live, *current, *before, &protected_edits) ||
        !MatchDestinations(live, *current, *target, &protected_edits)) {
        return false;
    }
    Files changed;
    for (const auto& [name, text] : *target) {
        const auto it = current->find(name);
        if (it != current->end() && it->second == text) {
            changed.emplace(name, std::string{});
        }
    }
    for (const auto& [name, text] : *before) {
        if (!target->contains(name) && !current->contains(name) &&
            !protected_edits.contains(name) &&
            !protected_edits.contains(name.substr(0, name.find('/')))) {
            // A later entry, including a dangling link, may use a different case.
            std::error_code ec;
            const auto entry = fs::symlink_status(live.PathOf(name), ec);
            if (ec && ec != std::errc::no_such_file_or_directory) {
                return false;
            }
            if (entry.type() == fs::file_type::not_found) {
                changed.emplace(name, std::string{});
            }
        }
    }
    if (!Reverse(live, *before, changed)) {
        return false;
    }
    for (const auto& [name, text] : *before) {
        const auto now = current->find(name);
        if (!changed.contains(name) && (now == current->end() || now->second != text)) {
            // A later edit won. Keep the before-images outside the active copy so
            // another Undo cannot overwrite them or mistake them for a live journal.
            for (int i = 0; i < 100; ++i) {
                auto saved = BackupRoot(".interrupted.");
                saved += std::to_string(i);
                if (Absent(saved)) {
                    LOG_WARNING(Config, "Keeping later changes to {}. Saving the interrupted "
                                        "Undo files in {}", name, Common::FS::PathToUTF8String(saved));
                    return MoveFolder("preserve-journal", journal, saved);
                }
            }
            return false;
        }
    }
    return ClearJournal(journal);
}

// The desktop preflights recovery and then performs the requested action
// under the same exclusive lock. Count a recovered import as that lock's Undo.
enum class TransferState { Idle, Locked, ImportRecovered };
thread_local TransferState transfer_state = TransferState::Idle;

} // namespace

bool TransferLock::OwnsTransfer() {
    return transfer_state != TransferState::Idle;
}

TransferLock::TransferLock(Purpose purpose) : exclusive{purpose != Purpose::Save} {
    if (OwnsTransfer()) {
        return;
    }
    const auto path = ConfigDir() / "settings_undo.lock";
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return;
    }
    // Ordinary saves may overlap each other, but never a transfer.
    const auto wait = purpose == Purpose::Startup ? 2000 : purpose == Purpose::Save ? 1000 : 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{wait};
    for (int attempt = 0; attempt == 0 || std::chrono::steady_clock::now() < deadline; ++attempt) {
        if (attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
#ifdef _WIN32
        handle = reinterpret_cast<std::intptr_t>(CreateFileW(
            path.c_str(), GENERIC_READ, exclusive ? 0 : FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (*this) {
            if (exclusive) {
                transfer_state = TransferState::Locked;
            } else if (RecoveryPending()) {
                CloseHandle(reinterpret_cast<HANDLE>(handle));
                handle = -1;
            }
            return;
        }
        if (GetLastError() != ERROR_SHARING_VIOLATION) {
            return;
        }
#else
        const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) {
            return;
        }
        if (::flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) {
            handle = fd;
            if (exclusive) {
                transfer_state = TransferState::Locked;
            } else if (RecoveryPending()) {
                ::close(fd);
                handle = -1;
            }
            return;
        }
        const int failure = errno;
        ::close(fd);
        if (failure != EWOULDBLOCK && failure != EAGAIN) {
            return;
        }
#endif
    }
}

TransferLock::~TransferLock() {
    if (*this) {
        if (exclusive) {
            transfer_state = TransferState::Idle;
        }
#ifdef _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(handle));
#else
        ::close(static_cast<int>(handle));
#endif
    }
}

RecoveryResult RecoverInterruptedUndo() {
    const TransferLock lock;
    return RecoverInterruptedUndo(lock);
}

RecoveryResult RecoverInterruptedUndo(const TransferLock& lock) {
    if (!lock.Exclusive()) {
        return RecoveryResult::Busy;
    }
    const bool pending_import = !MarkerAbsent(Backup().root / PendingImport / CopyMarker);
    if (!RecoverLocked()) {
        LOG_ERROR(Config, "Could not recover the interrupted settings Undo");
        return RecoveryResult::Failed;
    }
    if (pending_import) {
        transfer_state = TransferState::ImportRecovered;
    }
    return RecoveryResult::Ready;
}

bool PrepareReplacement(const TransferLock& lock, Replacement action,
                        const std::function<bool()>& save) {
    if (RecoverInterruptedUndo(lock) != RecoveryResult::Ready) {
        return false;
    }
    // Recovery already did this Undo. Saving stale settings now could overwrite
    // the restored files or report a failure that invites undoing the older copy.
    if (action == Replacement::Undo && transfer_state == TransferState::ImportRecovered) {
        return true;
    }
    return save();
}

void SetStepCheck(std::function<bool(std::string_view)> check) {
    step_check = std::move(check);
}

bool KeepCopy() {
    const TransferLock lock;
    if (!lock || !RecoverLocked()) {
        return false;
    }
    const auto files = ReadFiles({ConfigDir(), {}}, true);
    return files && KeepCopyOf(ResetCopy, *files);
}

bool KeepResetCopy(const std::string& saved) {
    const TransferLock lock;
    if (!lock || !RecoverLocked()) {
        return false;
    }
    const auto files = ReadFiles({ConfigDir(), {}}, true, &saved);
    return files && KeepCopyOf(ResetCopy, *files);
}

ResetResult PrepareReset(const TransferLock& lock, const std::string* saved,
                         const std::function<bool()>& confirm_without_copy) {
    const Location live{ConfigDir(), {}};
    if (!lock.Exclusive() || !RecoverLocked()) {
        return ResetResult::Failed;
    }
    transfer_state = TransferState::Locked;
    const auto files = ReadFiles(live, true, saved);
    if (!files) {
        return ResetResult::Failed;
    }
    bool publication_failed = false;
    const bool copied = saved && KeepCopyOf(ResetCopy, *files, true, &publication_failed);
    if (publication_failed) {
        return ResetResult::Failed;
    }
    if (!copied && !confirm_without_copy()) {
        return ResetResult::Cancelled;
    }
    Files removed;
    const auto abort_reset = [&] {
        bool restored = true;
        for (const auto& [name, contents] : removed) {
            const auto path = live.PathOf(name);
            std::error_code ec;
            if (!WriteFile(path, contents, false) &&
                (!fs::is_regular_file(fs::symlink_status(path, ec)) || ReadFile(path) != contents)) {
                LOG_ERROR(Config, "Could not restore the removed game settings at {}", name);
                restored = false;
            }
        }
        if (!restored || !SyncFiles(live, removed)) {
            return ResetResult::RollbackFailed;
        }
        if (copied && !CancelCopy("cancel-reset", false)) {
            return ResetResult::RollbackFailed;
        }
        return ResetResult::Failed;
    };
    // Never remove an override that appeared or changed after the snapshot.
    if (!Allowed("check-games") || ReadFiles(live, true, saved) != files) {
        return abort_reset();
    }
    for (const auto& [name, contents] : *files) {
        if (!name.starts_with("custom/")) {
            continue;
        }
        const auto path = live.PathOf(name);
        std::error_code ec;
        if (!Allowed("remove-game") || !fs::is_regular_file(fs::symlink_status(path, ec)) ||
            ReadFile(path) != contents || !fs::remove(path, ec)) {
            return abort_reset();
        }
        removed.emplace(name, contents);
    }
    const auto global = live.PathOf(GlobalFile);
    std::error_code ec;
    if (!Absent(global)) {
        const auto it = files->find(GlobalFile);
        if (it == files->end() || !Allowed("remove-global") ||
            !fs::is_regular_file(fs::symlink_status(global, ec)) ||
            ReadFile(global) != it->second || !fs::remove(global, ec)) {
            return abort_reset();
        }
        removed.emplace(*it);
    }
    if (copied) {
        if (!SyncFiles(live, removed) || !Allowed("commit-reset")) {
            return abort_reset();
        }
        const auto result = RetireMarker(Backup().root / PendingReset);
        if (result == Retirement::ActiveUnconfirmed) {
            return ResetResult::RollbackFailed;
        }
        if (result == Retirement::Active) {
            return abort_reset();
        }
        if (result == Retirement::Spent) {
            RetirePrevious();
        }
    }
    return ResetResult::Ready;
}

bool Apply(const ImportPlan& plan, bool* rollback_failed) {
    const TransferLock lock;
    return Apply(lock, plan, rollback_failed);
}

bool Apply(const TransferLock& lock, const ImportPlan& plan, bool* rollback_failed) {
    if (rollback_failed) {
        *rollback_failed = false;
    }
    if (!lock.Exclusive() || !RecoverLocked()) {
        return false;
    }
    const auto live = Live();
    transfer_state = TransferState::Locked;
    // Recovery treats linked folders as later edits. Do not start an import
    // through one and then lose the ability to reverse its writes.
    const auto before = ReadFiles(live, false, nullptr, nullptr, true);
    auto files = plan.files;
    if (!before || !MatchDestinations(live, *before, files) ||
        !KeepCopyOf(ImportCopy, *before, true, nullptr, &files)) {
        return false;
    }
    Files written;
    std::vector<fs::path> new_parents;
    const auto abort_import = [&] {
        if ((!Reverse(live, *before, written, new_parents) ||
             !CancelCopy("cancel-import", false)) &&
            rollback_failed) {
            *rollback_failed = true;
        }
        return false;
    };
    for (const auto& [name, contents] : files) {
        const auto path = live.PathOf(name);
        if (path.empty() || !Allowed("import-file") ||
            !WriteFile(path, contents, before->contains(name), nullptr, &new_parents)) {
            LOG_ERROR(Config, "Could not import {}", name);
            return abort_import();
        }
        written.emplace(name, std::string{});
    }
    if (!SyncFiles(live, written, new_parents) || !Allowed("commit-import")) {
        return abort_import();
    }
    const auto journal = Backup().root / PendingImport;
    const auto result = RetireMarker(journal / CopyMarker);
    if (result == Retirement::Active) {
        return abort_import();
    }
    if (result == Retirement::ActiveUnconfirmed) {
        if (rollback_failed) {
            *rollback_failed = true;
        }
        return false;
    }
    if (result == Retirement::Spent) {
        std::error_code ec;
        fs::remove_all(journal, ec);
        RetirePrevious();
    }
    LOG_INFO(Config, "Imported {} settings files; the previous ones are in {}", plan.files.size(),
             Common::FS::PathToUTF8String(Backup().root));
    return true;
}

bool HasBackup() {
    return CopyKind(Backup().root / PendingImport) == ImportCopy || ActiveCopy().has_value();
}

bool RestoreBackup() {
    return RestoreWithDetails() == RestoreResult::Restored;
}

RestoreResult RestoreWithDetails() {
    const TransferLock lock;
    return RestoreWithDetails(lock);
}

RestoreResult RestoreWithDetails(const TransferLock& lock) {
    if (RecoverInterruptedUndo(lock) != RecoveryResult::Ready) {
        return RestoreResult::Failed;
    }
    if (transfer_state == TransferState::ImportRecovered) {
        transfer_state = TransferState::Locked;
        return RestoreResult::Restored;
    }
    const auto copy = ActiveCopy();
    if (!copy) {
        return RestoreResult::Failed;
    }
    // A reset leaves nx2_switches.txt, which other installs read too, as it is: undoing one
    // neither writes nor removes it.
    const Location backup{copy->root, copy->switches ? copy->root / SwitchesFile : fs::path{}};
    const Location live{ConfigDir(), copy->switches ? SwitchesPath() : fs::path{}};
    auto files = ReadFiles(backup, !copy->switches);
    const auto current = ReadFiles(live, !copy->switches, nullptr, nullptr, true);
    if (!files || !current || !MatchDestinations(live, *current, *files)) {
        return RestoreResult::Failed;
    }
    if (!Allowed("put-back")) {
        return RestoreResult::Failed;
    }
    const auto journal = copy->root / Journal;
    if (!copy->switches) {
        std::error_code ec;
        if (!Absent(journal)) {
            fs::remove_all(journal, ec);
        }
        if (ec || !fs::create_directory(journal, ec)) {
            return RestoreResult::Failed;
        }
        MakePrivate(journal, true);
        const Location staging{journal, {}};
        if (!WriteFiles(staging, *current) || !SyncFiles(staging, *current) ||
            !WriteFile(journal / CopyMarker, ResetCopy) || !Allowed("sync-journal") ||
            !SyncDirectory(journal) || !SyncDirectory(copy->root)) {
            return RestoreResult::Failed;
        }
    }
    Files changed;
    std::vector<fs::path> new_parents;
    const auto rollback = [&](RestoreResult failure) {
        if (!Reverse(live, *current, changed, new_parents) ||
            (!copy->switches && !ClearJournal(journal))) {
            return RestoreResult::RollbackFailed;
        }
        return failure;
    };
    for (const auto& [name, text] : *files) {
        if (!Allowed("restore-file") ||
            !WriteFile(live.PathOf(name), text, current->contains(name), nullptr, &new_parents)) {
            LOG_ERROR(Config, "Could not restore {}", name);
            return rollback(RestoreResult::Failed);
        }
        changed.emplace(name, std::string{});
    }
    for (const auto& [name, text] : *current) {
        if (!files->contains(name)) {
            if (!Allowed("remove-added") || !RemoveSettingsFiles(live, {{name, text}})) {
                return rollback(RestoreResult::CleanupFailed);
            }
            changed.emplace(name, std::string{});
        }
    }
    if (!Allowed("sync-restored") || !SyncFiles(live, changed, new_parents)) {
        return rollback(RestoreResult::Failed);
    }
    // Retire the copy while its journal is still live. Before this point an
    // interruption is reversible. After it, neither the journal nor the copy
    // is active, even if deleting the directory is interrupted.
    const auto retirement = Unmark("unmark-copy", copy->root);
    if (retirement == Retirement::ActiveUnconfirmed) {
        return copy->switches ? RestoreResult::RetirementFailed : RestoreResult::RollbackFailed;
    }
    if (retirement == Retirement::Active) {
        if (!copy->switches) {
            return rollback(RestoreResult::Failed);
        }
        LOG_ERROR(Config, "The settings are back, but their copy in {} could not be retired",
                  Common::FS::PathToUTF8String(copy->root));
        return RestoreResult::RetirementFailed;
    }
    // What is left of a published copy keeps an older one that was moved aside out of use, so
    // it stays until that one is retired too.
    if (retirement == Retirement::Spent && RetirePrevious() && Allowed("remove-copy")) {
        std::error_code ec;
        fs::remove_all(Backup().root, ec);
    }
    LOG_INFO(Config, "Restored the {} settings files of the copy", files->size());
    return RestoreResult::Restored;
}

} // namespace FrontendCommon::SettingsTransfer
