// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Moves Lichii's settings to another install through one file: the global settings (controls and
/// hotkeys included), every game's own settings, the input profiles and nx2_switches.txt. Saves,
/// keys, firmware, NAND, shader caches, logs and sign-ins stay behind.
namespace FrontendCommon::SettingsTransfer {

/// The newest settings file format this build reads, and the one it writes.
inline constexpr int FormatVersion = 1;

/// The settings file's extension, without the dot.
inline constexpr char Extension[] = "lichii-settings";

/// Files by their path relative to the config directory, with '/' separators: qt-config.ini,
/// custom/<game>.ini and input/<profile>.ini; and nx2_switches.txt, the user's one that
/// LoadNx2Switches (lichii/nx2_switches.h) reads from %APPDATA%\lichii or ~/.config/lichii. The
/// copies beside the executable or the AppImage belong to that build and stay out.
using Files = std::map<std::string, std::string>;

/// Where a settings file comes from. The directories are the source install's, with '/'
/// separators, so paths inside them can be moved to this install's directories on import.
struct Manifest {
    int format_version = FormatVersion;
    std::string build;
    std::string revision;
    std::string os;
    std::string created;
    std::string data_dir;
    std::string config_dir;
    std::string cache_dir;
};

struct Bundle {
    Manifest manifest;
    Files files;
};

/// The settings of this install, from the config directory, as an export writes them: without
/// tokens, passwords and API keys. Nullopt when one of the files can't be read.
[[nodiscard]] std::optional<Bundle> Collect();

/// The entries of the settings file: Files plus manifest.ini.
[[nodiscard]] Files Pack(const Bundle& bundle);

enum class OpenError {
    None,
    /// No manifest: not a settings file, or a damaged one.
    NotSettingsFile,
    /// Written by a newer Lichii in a format this build does not read.
    NewerFormat,
};

struct Opened {
    std::optional<Bundle> bundle;
    OpenError error = OpenError::None;
    /// The file's format version and build, also when it is refused.
    Manifest manifest;
};

/// Reads the entries of a settings file. Entries other than the settings files are left out.
[[nodiscard]] Opened Unpack(const Files& entries);

/// A host path in an imported setting that this machine does not have.
struct PathChange {
    std::string file;
    /// The section and the key, joined by '/'.
    std::string key;
    std::string from;
    /// The path the setting uses here: this install's equivalent of a moved path, this install's
    /// own value of a dropped setting, or empty when the setting goes back to its default.
    std::string to;
};

struct ImportPlan {
    /// What the import writes, paths already changed.
    Files files;
    /// Paths inside the source install's data, config or cache directory, moved to this install's.
    std::vector<PathChange> moved;
    /// Paths that exist neither here nor in the source install's directories: the global setting
    /// keeps this install's value, or goes back to its default when it has none; a game or
    /// content folder is removed from its list.
    std::vector<PathChange> dropped;
    bool global = false;
    bool switches = false;
    int games = 0;
    /// Games in the file that have their own settings here already; theirs are replaced.
    int games_replaced = 0;
    int input_profiles = 0;
};

/// What importing the bundle would write here, without writing anything. The global settings keep
/// this install's tokens, passwords and API keys.
[[nodiscard]] ImportPlan Plan(const Bundle& bundle);

/// Keeps a copy of the current settings, as they are before a reset, for RestoreBackup. It takes
/// the place of an earlier copy only once it is complete; until then, and when this returns
/// false because a current file can't be copied, the earlier copy is the one RestoreBackup takes.
[[nodiscard]] bool KeepCopy();

/// Use the global INI that this instance saved, even if another writer replaced it on disk.
[[nodiscard]] bool KeepResetCopy(const std::string& saved);

/// Exclusive across processes using this config directory. The OS releases it on exit.
class TransferLock {
public:
    enum class Purpose { Transfer, Startup, Save };
    explicit TransferLock(Purpose purpose = Purpose::Transfer);
    ~TransferLock();
    TransferLock(const TransferLock&) = delete;
    TransferLock& operator=(const TransferLock&) = delete;
    [[nodiscard]] static bool OwnsTransfer();
    [[nodiscard]] bool Exclusive() const {
        return handle != -1 && exclusive;
    }
    explicit operator bool() const {
        return handle != -1;
    }

private:
    std::intptr_t handle = -1;
    bool exclusive = false;
};

enum class ResetResult { Ready, Cancelled, Failed, RollbackFailed };
/// Hold the lock from before saving the global configuration until reset finishes.
[[nodiscard]] ResetResult PrepareReset(const TransferLock& lock, const std::string* saved,
                                       const std::function<bool()>& confirm_without_copy);

/// Recover interrupted imports, resets and reset Undo before loading the configuration.
/// Import Undo has no startup journal. If interrupted, its unspent copy remains
/// available for an explicit retry through RestoreBackup.
enum class RecoveryResult { Ready, Busy, Failed };
[[nodiscard]] RecoveryResult RecoverInterruptedUndo();
[[nodiscard]] RecoveryResult RecoverInterruptedUndo(const TransferLock& lock);

enum class Replacement { Import, Undo };
/// Hold the same lock through the subsequent Apply or RestoreWithDetails call.
[[nodiscard]] bool PrepareReplacement(const TransferLock& lock, Replacement action,
                                      const std::function<bool()>& save);

/// Keeps a copy of the current settings (see RestoreBackup), then writes the plan's files. Games
/// and input profiles the file does not carry keep their settings. On failure, report whether
/// any successful writes could not be reversed.
bool Apply(const ImportPlan& plan, bool* rollback_failed = nullptr);
bool Apply(const TransferLock& lock, const ImportPlan& plan, bool* rollback_failed = nullptr);

/// Whether RestoreBackup has a copy to put back: a complete one that was not put back yet.
[[nodiscard]] bool HasBackup();

/// Puts back the settings from before the last import or reset, exactly as they were (games the
/// import added lose their settings again), and retires the copy, so it is never put back twice.
/// The copy of a reset leaves nx2_switches.txt, which a reset does not change, as it is. Nothing
/// changes when the copy or the current files can't be read. Returns false, with the copy still
/// there to try again, when a file can't be put back or the copy can't be retired.
bool RestoreBackup();

enum class RestoreResult {
    Failed,
    RollbackFailed,
    CleanupFailed,
    RetirementFailed,
    Restored,
};
[[nodiscard]] RestoreResult RestoreWithDetails();
[[nodiscard]] RestoreResult RestoreWithDetails(const TransferLock& lock);

/// For the unit tests: called with the name of each step that writes, moves, retires or removes a
/// copy, before that step; the step fails when the check returns false. Empty by default.
void SetStepCheck(std::function<bool(std::string_view)> check);

} // namespace FrontendCommon::SettingsTransfer
