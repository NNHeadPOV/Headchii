// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

/// Bringing the saves along to another save data directory. The old saves are only read, never
/// changed or deleted, and so are saves that are already at the new place.
///
/// A copy is made in a new folder beside its place (".lichii-copy-<random>"), compared, and
/// renamed. If the program ends before that, this folder is left behind; it is never read again and
/// nothing looks for it to delete it.
///
/// `error` receives English text in UTF-8.
namespace FrontendCommon {

/// Shows other processes that this one runs, for as long as it lives. On POSIX the
/// marks are shared by instances using the same config directory.
class RunningMark {
public:
    enum class Kind { Instance, Migration };
    explicit RunningMark(std::string_view name, Kind kind = Kind::Instance);
    ~RunningMark();

    RunningMark(const RunningMark&) = delete;
    RunningMark& operator=(const RunningMark&) = delete;

    /// The program's own, taken at the first call
    static RunningMark& OfLichii();

    static constexpr std::string_view MigrationName = "Lichii-save-move";
    [[nodiscard]] static bool MigrationPending(std::string_view name_ = MigrationName);
    [[nodiscard]] bool Registered() const;

    /// Whether another process has the mark of this name, or may have it
    [[nodiscard]] bool OtherRuns();

private:
#ifdef _WIN32
    std::wstring name;
    void* handle{};
#else
    std::string name;
    int handle{-1};
#endif
};

/// POSIX profiles and accounts can share a save location. Hold the directory
/// open while selected. Exclude peers on both sides during a move.
/// Windows already checks all windows in the session.
class SaveTreeMark {
public:
    SaveTreeMark() = default;
    ~SaveTreeMark();
    SaveTreeMark(const SaveTreeMark&) = delete;
    SaveTreeMark& operator=(const SaveTreeMark&) = delete;

    static SaveTreeMark& Active();
    [[nodiscard]] bool Acquire(const std::filesystem::path& path, bool* busy = nullptr);
    /// Include the first save folder in the registration before using it.
    [[nodiscard]] bool PrepareForWrite(const std::filesystem::path& path);
    [[nodiscard]] bool BeginMove(const std::filesystem::path& path);
    /// Hold the new tree through commit and the old empty folder through rename.
    [[nodiscard]] bool BeginCopy(const std::filesystem::path& path,
                                 const std::filesystem::path& staged, SaveTreeMark& previous);
    [[nodiscard]] bool EndMove();
    void Swap(SaveTreeMark& other);

private:
#ifndef _WIN32
    int root{-1};
    int user{-1};
    int saves{-1};
    bool upgrading{};
#endif
};

enum class SaveStep {
    Copy,       ///< Before each file is copied
    Check,      ///< Before each copied file is compared
    PutInPlace, ///< Before the old saves are looked at for the last time and the copy gets its name
};

/// Asked before each step. If it returns false, the step fails: Cancel, or a test's disk error. A
/// test throws from it to see what the end of the program would leave. After PutInPlace it is not
/// asked any more, so that nothing can happen between that last look and the caller's next line.
using SaveHook = std::function<bool(SaveStep)>;

/// The folder with the saves, below a save data directory
[[nodiscard]] std::filesystem::path SaveFolder(const std::filesystem::path& directory);

enum class SavesFound {
    None,
    Some,
    CannotCheck, ///< Not the same as None: a drive that is unplugged, a folder closed to us
};

[[nodiscard]] SavesFound LookForSaves(const std::filesystem::path& directory, std::string& error);

enum class SaveTarget {
    Same,        ///< The same folder written in another way
    InsideOld,   ///< Below the old saves, also by way of a link
    Free,        ///< No saves there
    Filled,      ///< There are saves
    CannotCheck,
};

/// What a move from the save data directory `from`, which has saves, to `to` would find there
[[nodiscard]] SaveTarget LookAtSaveTarget(const std::filesystem::path& from,
                                          const std::filesystem::path& to, std::string& error);

/// Copies the saves of `from` to `to`, which has to be Free, and compares them. They are there as a
/// whole or not at all. Fails if a save changed meanwhile, or at a link among the saves.
/// To keep the destination locked, pass a fresh mark, then call EndMove after committing.
[[nodiscard]] bool CopySaves(const std::filesystem::path& from, const std::filesystem::path& to,
                             const SaveHook& hook, std::string& error,
                             SaveTreeMark* destination = nullptr);

/// Makes a new save data directory in `to`, which has to be Filled, with a copy of both. Where both
/// have a save of the same game and profile, the one of `from` is taken as a whole. A shared
/// destination save that would be hidden by one legacy program stops the move. The directory
/// is there as a whole or not at all. Returns it, or an empty path if that failed.
[[nodiscard]] std::filesystem::path CombineSaves(const std::filesystem::path& from,
                                                 const std::filesystem::path& to,
                                                 const SaveHook& hook, std::string& error);

/// Removes a folder if it is empty. The system refuses one that is not, at that moment. A file or
/// a link is never removed.
bool RemoveEmptyFolder(const std::filesystem::path& folder);

} // namespace FrontendCommon
