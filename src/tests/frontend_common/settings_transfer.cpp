// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "frontend_common/settings_transfer.h"
#include "tests/common/restore_eden_path.h"

namespace ST = FrontendCommon::SettingsTransfer;
namespace fs = std::filesystem;
using Common::FS::EdenPath;

namespace {

// Where LoadNx2Switches reads the user's nx2_switches.txt from, under lichii/.
#ifdef _WIN32
constexpr char SwitchesBase[] = "EDEN_APPDATA_ROAMING";
#else
constexpr char SwitchesBase[] = "XDG_CONFIG_HOME";
#endif

void SetEnv(const char* name, const std::optional<std::string>& value) {
#ifdef _WIN32
    _putenv_s(name, value ? value->c_str() : "");
#else
    if (value) {
        setenv(name, value->c_str(), 1);
    } else {
        unsetenv(name);
    }
#endif
}

// A scratch install: its own data, config and cache directories.
class Install {
public:
    Install()
        : root{fs::temp_directory_path() /
               fmt::format("lichii-settings-transfer-{}", std::random_device{}())} {
        for (const auto& [dir, name] : Dirs) {
            previous.push_back(Common::FS::GetEdenPath(dir));
            fs::create_directories(root / name);
            Common::FS::SetEdenPath(dir, root / name);
        }
        if (const char* base = std::getenv(SwitchesBase)) {
            previous_switches_base = base;
        }
        SetEnv(SwitchesBase, (root / "switches").string());
    }

    ~Install() {
        for (std::size_t i = 0; i < Dirs.size(); ++i) {
            Tests::RestoreEdenPath(Dirs[i].first, previous[i]);
        }
        SetEnv(SwitchesBase, previous_switches_base);
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void Write(const std::string& name, const std::string& contents) const {
        fs::create_directories((Config() / name).parent_path());
        std::ofstream file{Config() / name, std::ios::binary};
        file << contents;
        REQUIRE(file.good());
    }

    std::string Read(const std::string& name) const {
        std::ifstream file{Config() / name, std::ios::binary};
        return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }

    bool Has(const std::string& name) const {
        return fs::exists(Config() / name);
    }

    fs::path Config() const {
        return root / "config";
    }

    fs::path Switches() const {
        return root / "switches" / "lichii" / "nx2_switches.txt";
    }

    std::string Data() const {
        return (root / "data").generic_string();
    }

    const fs::path root;

private:
    static constexpr std::array<std::pair<EdenPath, const char*>, 3> Dirs{{
        {EdenPath::EdenDir, "data"},
        {EdenPath::ConfigDir, "config"},
        {EdenPath::CacheDir, "cache"},
    }};
    std::vector<fs::path> previous;
    std::optional<std::string> previous_switches_base;
};

// A value as Config::AdjustOutputString writes it.
std::string Quoted(const std::string& value) {
    return value.find_first_of("!#$%^&*|;'\",<>?`~=") == std::string::npos ? value
                                                                           : '"' + value + '"';
}

// SimpleIni ends lines with \r\n on Windows.
bool Contains(std::string text, const std::string& part) {
    std::erase(text, '\r');
    return text.find(part) != std::string::npos;
}

ST::Bundle Import(const ST::Files& entries) {
    auto opened = ST::Unpack(entries);
    REQUIRE(opened.error == ST::OpenError::None);
    REQUIRE(opened.bundle);
    return std::move(*opened.bundle);
}

constexpr char One[] = "[Renderer]\nvalue=1\n";
constexpr char Two[] = "[Renderer]\nvalue=2\n";
constexpr char Three[] = "[Renderer]\nvalue=3\n";
constexpr char Marker[] = "copy_complete";
// The POSIX path also checks the append after the byte becomes visible.
#ifdef _WIN32
constexpr std::size_t RetirementSteps = 1;
#else
constexpr std::size_t RetirementSteps = 2;
#endif

fs::path Published(const Install& install) {
    return install.Config() / "settings_undo_backup";
}

fs::path Previous(const Install& install) {
    return install.Config() / "settings_undo_backup.prev";
}

// Thrown by a step check where a test takes the process to end.
struct Ended {};

// Decides which steps of keeping or putting back a copy run, for as long as it lives.
class StepCheck {
public:
    explicit StepCheck(std::function<bool(std::string_view)> check) {
        ST::SetStepCheck(std::move(check));
    }
    ~StepCheck() {
        ST::SetStepCheck({});
    }
};

enum class Fault {
    // The step does not happen and reports that.
    Fails,
    // The process ends before the step.
    Ends,
};

struct Outcome {
    // Whether the action has that many steps.
    bool reached = false;
    std::string step;
    // The steps that did run, in order.
    std::vector<std::string> ran;
    // What the action returned; nullopt when the process ended in it.
    std::optional<bool> result;

    bool Ran(std::string_view name) const {
        return std::find(ran.begin(), ran.end(), name) != ran.end();
    }
};

// Runs the action with its n-th step failing, or with the process ending before that step.
Outcome RunWithFault(std::size_t n, Fault fault, const std::function<bool()>& action) {
    Outcome outcome;
    std::size_t count = 0;
    const StepCheck check{[&](std::string_view step) {
        if (++count != n) {
            outcome.ran.emplace_back(step);
            return true;
        }
        outcome.reached = true;
        outcome.step = step;
        if (fault == Fault::Ends) {
            throw Ended{};
        }
        return false;
    }};
    try {
        outcome.result = action();
    } catch (const Ended&) {
    }
    return outcome;
}

} // namespace

TEST_CASE("Settings export and import reproduce the settings on another install",
          "[settings_transfer]") {
    ST::Files entries;
    std::string game;
    std::string profile;
    {
        const Install source;
        source.Write("qt-config.ini",
                     "[Renderer]\nresolution_setup\\default=false\n"
                     "resolution_setup=3\n[WebService]\neden_token\\default=false\n"
                     "eden_token=source-token\n[UI]\n"
                     "steamgriddb_api_key=source-key\n");
        game = "[Cpu]\ncpu_accuracy\\use_global=false\ncpu_accuracy=1\n";
        profile = "[Controls]\nbutton_a=\"engine:keyboard,code:65\"\n";
        source.Write("custom/0100152000022000.ini", game);
        source.Write("input/Pro.ini", profile);
        source.Write("window_state.ini", "geometry=1\n");
        fs::create_directories(source.Switches().parent_path());
        std::ofstream{source.Switches()} << "EDEN_NX2_STUTTER_TRACE=1\n";
        source.Write("nx2_switches.txt", "EDEN_NX2_IGNORED=1\n");
        const auto bundle = ST::Collect();
        REQUIRE(bundle);
        entries = ST::Pack(*bundle);
    }
    REQUIRE(entries.contains("manifest.ini"));
    CHECK_FALSE(entries.contains("window_state.ini"));
    CHECK_FALSE(Contains(entries.at("qt-config.ini"), "source-token"));
    CHECK_FALSE(Contains(entries.at("qt-config.ini"), "source-key"));

    const Install target;
    target.Write("qt-config.ini", "[WebService]\neden_token\\default=false\neden_token=mine\n");
    const auto plan = ST::Plan(Import(entries));
    CHECK(plan.global);
    CHECK(plan.switches);
    CHECK(plan.games == 1);
    CHECK(plan.games_replaced == 0);
    CHECK(plan.input_profiles == 1);
    REQUIRE(ST::Apply(plan));

    CHECK(target.Read("custom/0100152000022000.ini") == game);
    CHECK(target.Read("input/Pro.ini") == profile);
    std::ifstream switches{target.Switches()};
    CHECK(std::string{std::istreambuf_iterator<char>{switches}, {}} ==
          "EDEN_NX2_STUTTER_TRACE=1\n");
    CHECK_FALSE(target.Has("nx2_switches.txt"));
    const auto global = target.Read("qt-config.ini");
    CHECK(Contains(global, "resolution_setup=3"));
    CHECK(Contains(global, "eden_token=mine"));
    CHECK_FALSE(Contains(global, "source-token"));
}

TEST_CASE("Settings import merges game settings and undo puts the previous ones back",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[Renderer]\nvalue=1\n");
    install.Write("custom/A.ini", "[Cpu]\nvalue=1\n");
    install.Write("custom/B.ini", "[Cpu]\nvalue=2\n");

    ST::Bundle bundle;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"},
                    {"custom/A.ini", "[Cpu]\nvalue=9\n"},
                    {"custom/C.ini", "[Cpu]\nvalue=3\n"}};
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));
    CHECK(plan.games == 2);
    CHECK(plan.games_replaced == 1);
    CHECK_FALSE(ST::HasBackup());
    REQUIRE(ST::Apply(plan));

    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=2\n");
    CHECK(install.Read("custom/A.ini") == "[Cpu]\nvalue=9\n");
    CHECK(install.Read("custom/B.ini") == "[Cpu]\nvalue=2\n");
    CHECK(install.Read("custom/C.ini") == "[Cpu]\nvalue=3\n");
    REQUIRE(ST::HasBackup());

    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
    CHECK(install.Read("custom/A.ini") == "[Cpu]\nvalue=1\n");
    CHECK(install.Read("custom/B.ini") == "[Cpu]\nvalue=2\n");
    CHECK_FALSE(install.Has("custom/C.ini"));
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Settings come back after a reset", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[Renderer]\nvalue=1\n");
    install.Write("custom/A.ini", "[Cpu]\nvalue=1\n");
    REQUIRE(ST::KeepCopy());
    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");

    // What a reset does: the files go, and the defaults are written.
    fs::remove(install.Config() / "custom/A.ini");
    install.Write("qt-config.ini", "[Renderer]\nvalue=0\n");
    REQUIRE(ST::HasBackup());
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
    CHECK(install.Read("custom/A.ini") == "[Cpu]\nvalue=1\n");
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("A settings copy that can't be made leaves the earlier one", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[Renderer]\nvalue=1\n");
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", "[Renderer]\nvalue=2\n");
    // A file in the place of the folder with the games' settings: it can't be listed.
    install.Write("custom", "a file");
    CHECK_FALSE(ST::KeepCopy());
    fs::remove(install.Config() / "custom");
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
}

TEST_CASE("A new settings copy takes over only once it is complete and in its place",
          "[settings_transfer]") {
    // Every step of the second copy fails once, and the process ends once before every step.
    for (const Fault fault : {Fault::Fails, Fault::Ends}) {
        for (const bool keeps_again : {false, true}) {
            for (std::size_t n = 1;; ++n) {
                const Install install;
                install.Write("qt-config.ini", One);
                REQUIRE(ST::KeepCopy());
                install.Write("qt-config.ini", Two);
                const auto outcome = RunWithFault(n, fault, ST::KeepCopy);
                if (!outcome.reached) {
                    REQUIRE(outcome.result.value_or(false));
                    // Includes syncing the snapshot, publication and retirement.
                    CHECK(n == 11 + RetirementSteps);
                    break;
                }
                CAPTURE(n, outcome.step, fault == Fault::Ends, keeps_again);
                CHECK(install.Read("qt-config.ini") == Two);
                // The new copy is the one in use from the moment it is in its place, and the
                // earlier one until then: there is one at every step.
                const bool published = outcome.Ran("publish") &&
                                       !(outcome.step == "sync-publish" && fault == Fault::Fails);
                if (outcome.result) {
                    CHECK(*outcome.result == published);
                }
                REQUIRE(ST::HasBackup());
                std::string expected = published ? Two : One;
                if (keeps_again) {
                    // What the next copy finds is whatever the failed one left.
                    install.Write("qt-config.ini", Three);
                    REQUIRE(ST::KeepCopy());
                    expected = Three;
                }
                install.Write("qt-config.ini", "[Renderer]\nvalue=0\n");
                REQUIRE(ST::RestoreBackup());
                CHECK(install.Read("qt-config.ini") == expected);
                // No older copy turns up behind the one that was put back.
                CHECK_FALSE(ST::HasBackup());
                CHECK_FALSE(ST::RestoreBackup());
                CHECK_FALSE(fs::exists(Published(install) / Marker));
                CHECK_FALSE(fs::exists(Previous(install) / Marker));
            }
        }
    }
}

TEST_CASE("An earlier settings copy that can't be moved back is still the one put back",
          "[settings_transfer]") {
    for (const bool keeps_again : {false, true}) {
        const Install install;
        install.Write("qt-config.ini", One);
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        {
            const StepCheck check{
                [](std::string_view step) { return step != "publish" && step != "move-back"; }};
            CHECK_FALSE(ST::KeepCopy());
        }
        // Nothing in the published place, the earlier copy beside it, no staging left.
        CHECK_FALSE(fs::exists(Published(install)));
        REQUIRE(fs::exists(Previous(install) / Marker));
        for (const auto& entry : fs::directory_iterator(install.Config())) {
            CHECK_FALSE(entry.path().filename().string().starts_with("settings_undo_backup.tmp."));
        }
        REQUIRE(ST::HasBackup());
        if (keeps_again) {
            // A failed copy leaves it alone; the next complete one replaces it.
            install.Write("custom", "a file");
            CHECK_FALSE(ST::KeepCopy());
            fs::remove(install.Config() / "custom");
            REQUIRE(fs::exists(Previous(install) / Marker));
            REQUIRE(ST::KeepCopy());
            CHECK_FALSE(fs::exists(Previous(install)));
        }
        install.Write("qt-config.ini", Three);
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == (keeps_again ? Two : One));
        CHECK_FALSE(ST::HasBackup());
        CHECK_FALSE(fs::exists(Previous(install)));
    }
}

TEST_CASE("Reset keeps the saving instance's generation and leaves old backups alone",
          "[settings_transfer]") {
    const Install install;
    install.Write("settings_import_backup/qt-config.ini", Three);
    install.Write("qt-config.ini", Two);
    REQUIRE(ST::KeepResetCopy(One));
    CHECK(install.Read("settings_import_backup/qt-config.ini") == Three);
    CHECK_FALSE(install.Has("settings_import_backup/copy_complete"));
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
    CHECK(install.Read("settings_import_backup/qt-config.ini") == Three);
}

TEST_CASE("Reset covers hidden games without deleting unrelated files", "[settings_transfer]") {
    const Install install;
    install.Write("custom/.hidden.ini", One);
    install.Write("custom/other.bin", Two);
    install.Write("custom/subdir/user.ini", Three);
    {
        const ST::TransferLock lock;
        const std::string saved = One;
        REQUIRE(ST::PrepareReset(lock, &saved, [] { return false; }) == ST::ResetResult::Ready);
    }
    CHECK_FALSE(install.Has("custom/.hidden.ini"));
    CHECK(install.Read("custom/other.bin") == Two);
    CHECK(install.Read("custom/subdir/user.ini") == Three);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("custom/.hidden.ini") == One);
    CHECK(install.Read("custom/subdir/user.ini") == Three);
}

TEST_CASE("A second transfer cannot replace or consume the active recovery point",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    install.Write("settings_undo_backup.tmp.0/other", Three);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    {
        const ST::TransferLock lock;
        REQUIRE(static_cast<bool>(lock));
        CHECK(ST::TransferLock::OwnsTransfer());
        CHECK(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Busy);
        CHECK(ST::RecoverInterruptedUndo(lock) == ST::RecoveryResult::Ready);
        CHECK_FALSE(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
        CHECK_FALSE(ST::KeepCopy());
        CHECK_FALSE(ST::Apply(ST::ImportPlan{}));
        CHECK_FALSE(ST::RestoreBackup());
    }
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
    CHECK(install.Read("settings_undo_backup.tmp.0/other") == Three);
}

TEST_CASE("A reset refuses a changed or newly saved game override", "[settings_transfer]") {
    for (const bool added : {false, true}) {
        const Install install;
        install.Write("custom/A.ini", One);
        const StepCheck check{[&](std::string_view step) {
            if (step == "check-games") {
                install.Write(added ? "custom/B.ini" : "custom/A.ini", Two);
            }
            return true;
        }};
        const ST::TransferLock lock;
        const std::string saved = One;
        CHECK(ST::PrepareReset(lock, &saved, [] { return true; }) == ST::ResetResult::Failed);
        CHECK(install.Read("custom/A.ini") == (added ? One : Two));
        if (added) {
            CHECK(install.Read("custom/B.ini") == Two);
        }
    }
}

TEST_CASE("Withdrawing confirmation after a failed save cancels reset before removal",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    install.Write("custom/A.ini", Two);
    const ST::TransferLock lock;
    CHECK(ST::PrepareReset(lock, nullptr, [] { return false; }) == ST::ResetResult::Cancelled);
    CHECK(install.Read("qt-config.ini") == One);
    CHECK(install.Read("custom/A.ini") == Two);
}

TEST_CASE("A failed reset copy still reports the earlier backup under the owner's lock",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    {
        const ST::TransferLock lock;
        const StepCheck check{[](std::string_view step) { return step != "write-files"; }};
        const std::string saved = Two;
        const auto cancel = [] {
            CHECK(ST::TransferLock::OwnsTransfer());
            CHECK(ST::HasBackup());
            return false;
        };
        REQUIRE(ST::PrepareReset(lock, &saved, cancel) == ST::ResetResult::Cancelled);
    }
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
}

TEST_CASE("Reset refuses an unsynced copy before deleting live settings", "[settings_transfer]") {
    for (const std::string_view failure : {"sync-snapshot", "sync-publish"}) {
        CAPTURE(failure);
        const Install install;
        install.Write("qt-config.ini", One);
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        install.Write("custom/A.ini", Three);
        {
            bool reached = false;
            const StepCheck check{[&](std::string_view step) {
                if (step == failure) {
                    reached = true;
                    return false;
                }
                CHECK(step != "remove-game");
                CHECK(step != "remove-global");
                return true;
            }};
            const ST::TransferLock lock;
            const std::string saved = Two;
            CHECK(ST::PrepareReset(lock, &saved, [] { return true; }) == ST::ResetResult::Failed);
            CHECK(reached);
        }
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Read("custom/A.ini") == Three);
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == One);
    }
}

TEST_CASE("Reset commits the new Undo point only after the global file and games",
          "[settings_transfer]") {
    for (const std::string_view fail :
         {"check-games", "remove-game", "remove-global", "commit-reset"}) {
        for (const bool interrupt : {false, true}) {
            const Install install;
            install.Write("qt-config.ini", One);
            REQUIRE(ST::KeepCopy());
            install.Write("qt-config.ini", Two);
            install.Write("custom/A.ini", Three);
            {
                const StepCheck check{[&](std::string_view step) {
                    if (step == fail && interrupt) {
                        throw Ended{};
                    }
                    return step != fail;
                }};
                const ST::TransferLock lock;
                const std::string saved = Two;
                const auto reset = [&] {
                    return ST::PrepareReset(lock, &saved, [] { return false; });
                };
                if (interrupt) {
                    REQUIRE_THROWS_AS(reset(), Ended);
                } else {
                    REQUIRE(reset() == ST::ResetResult::Failed);
                }
            }
            if (interrupt) {
                CHECK_FALSE(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
            }
            REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
            CHECK(install.Read("qt-config.ini") == Two);
            CHECK(install.Read("custom/A.ini") == Three);
            REQUIRE(ST::RestoreBackup());
            CHECK(install.Read("qt-config.ini") == One);
        }
    }
}

TEST_CASE("Import and Undo leave the caller's transfer lock held",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    ST::ImportPlan plan;
    plan.files["qt-config.ini"] = Two;
    const ST::TransferLock lock;
    REQUIRE(ST::Apply(lock, plan));
    CHECK(install.Read("qt-config.ini") == Two);
    CHECK_FALSE(ST::KeepCopy());
    REQUIRE(ST::RestoreWithDetails(lock) == ST::RestoreResult::Restored);
    CHECK(install.Read("qt-config.ini") == One);
    CHECK_FALSE(ST::KeepCopy());
}

TEST_CASE("A stopped reset restores the earlier Undo point", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    install.Write("custom/A.ini", Two);
    install.Write("custom/B.ini", Three);
    {
        int removals = 0;
        const StepCheck check{[&](std::string_view step) {
            return step != "remove-game" || ++removals != 2;
        }};
        const ST::TransferLock lock;
        const std::string saved = Two;
        CHECK(ST::PrepareReset(lock, &saved, [] { return false; }) == ST::ResetResult::Failed);
        CHECK(removals == 2);
    }
    REQUIRE_FALSE(ST::TransferLock::OwnsTransfer());
    CHECK(install.Read("custom/A.ini") == Two);
    CHECK(install.Read("custom/B.ini") == Three);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
}

TEST_CASE("A stopped reset keeps a recreated game override and its recovery copy",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", Two);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", One);
    install.Write("custom/A.ini", One);
    install.Write("custom/B.ini", Two);
    {
        int removals = 0;
        const StepCheck check{[&](std::string_view step) {
            if (step == "remove-game" && ++removals == 2) {
                install.Write("custom/A.ini", Three);
                return false;
            }
            return true;
        }};
        const ST::TransferLock lock;
        const std::string saved = One;
        CHECK(ST::PrepareReset(lock, &saved, [] { return false; }) ==
              ST::ResetResult::RollbackFailed);
    }
    CHECK(install.Read("custom/A.ini") == Three);
    CHECK(install.Read("custom/B.ini") == Two);
    CHECK(ST::HasBackup());
    CHECK(install.Read("settings_undo_backup/custom/A.ini") == One);
    CHECK(install.Read("settings_undo_backup.prev/qt-config.ini") == Two);
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(install.Read("custom/A.ini") == Three);
    CHECK(install.Read("settings_undo_backup.cancelled.0/custom/A.ini") == One);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == Two);
}

TEST_CASE("A dangling link cannot trap startup in an interrupted reset", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", Two);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", One);
    install.Write("custom/A.ini", One);
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "remove-global") {
                throw Ended{};
            }
            return true;
        }};
        const ST::TransferLock lock;
        const std::string saved = One;
        REQUIRE_THROWS_AS(ST::PrepareReset(lock, &saved, [] { return false; }), Ended);
    }
    const auto path = install.Config() / "custom/A.ini";
    const auto missing = install.Config() / "missing.ini";
    REQUIRE_FALSE(install.Has("custom/A.ini"));
    std::error_code ec;
    fs::create_symlink(missing, path, ec);
#ifdef _WIN32
    if (ec.value() == ERROR_PRIVILEGE_NOT_HELD || ec == std::errc::permission_denied) {
        SKIP("Creating a symbolic link requires permission");
    }
#endif
    REQUIRE_FALSE(ec);
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(fs::is_symlink(fs::symlink_status(path)));
    CHECK_FALSE(install.Has("missing.ini"));
    CHECK(install.Read("settings_undo_backup.cancelled.0/custom/A.ini") == One);
    CHECK(install.Read("settings_undo_backup/qt-config.ini") == Two);
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
}

TEST_CASE("Recovery preserves a file that replaced the game settings directory",
          "[settings_transfer]") {
    for (const bool undo : {false, true}) {
        CAPTURE(undo);
        const Install install;
        install.Write("qt-config.ini", One);
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        install.Write("custom/A.ini", Three);
        {
            const StepCheck check{[undo](std::string_view step) {
                if (step == (undo ? "sync-restored" : "commit-reset")) {
                    throw Ended{};
                }
                return true;
            }};
            if (undo) {
                REQUIRE_THROWS_AS(ST::RestoreBackup(), Ended);
            } else {
                const ST::TransferLock lock;
                const std::string saved = Two;
                REQUIRE_THROWS_AS(ST::PrepareReset(lock, &saved, [] { return false; }), Ended);
            }
        }
        REQUIRE(fs::remove(install.Config() / "custom"));
        install.Write("custom", "later edit");
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
        CHECK(install.Read("custom") == "later edit");
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Read(undo ? "settings_undo_backup.interrupted.0/custom/A.ini"
                                : "settings_undo_backup.cancelled.0/custom/A.ini") == Three);
        CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
        CHECK_FALSE(ST::KeepCopy());
        REQUIRE(fs::remove(install.Config() / "custom"));
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == One);
    }
}

TEST_CASE("A linked game override stops reset before any removal", "[settings_transfer]") {
    const Install install;
    install.Write("custom/A.ini", One);
    install.Write("real.ini", Two);
    std::error_code ec;
    fs::create_symlink(install.Config() / "real.ini", install.Config() / "custom/B.ini", ec);
    if (ec) {
        SKIP("Creating a symbolic link requires permission");
    }
    const ST::TransferLock lock;
    const std::string saved = One;
    CHECK(ST::PrepareReset(lock, &saved, [] { return true; }) == ST::ResetResult::Failed);
    CHECK(install.Read("custom/A.ini") == One);
    CHECK(install.Read("custom/B.ini") == Two);
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Import reverses only writes which succeeded before a failure", "[settings_transfer]") {
    const Install install;
    const std::string saved = "[Audio]\nvolume=37\n";
    install.Write("qt-config.ini", saved);
    install.Write("custom/Before.ini", Three);
    {
        const ST::TransferLock lock;
        REQUIRE(ST::PrepareReset(lock, &saved, [] { return false; }) == ST::ResetResult::Ready);
    }
    install.Write("qt-config.ini", One);
    ST::ImportPlan plan;
    plan.files = {{"custom/A.ini", Two}, {"custom/B.ini", Three}, {"qt-config.ini", Two}};
    int fail_at = 1;
    SECTION("The first game cannot be written") {
        REQUIRE_FALSE(install.Has("custom/Before.ini"));
    }
    SECTION("An overwritten game and a new game must both be reversed") {
        install.Write("custom/A.ini", One);
        fail_at = 3;
    }
    int writes = 0;
    const StepCheck check{[&](std::string_view step) {
        return step != "import-file" || ++writes != fail_at;
    }};
    bool failed = true;
    CHECK_FALSE(ST::Apply(plan, &failed));
    CHECK_FALSE(failed);
    CHECK(writes == fail_at);
    if (fail_at == 1) {
        CHECK_FALSE(install.Has("custom/A.ini"));
    } else {
        CHECK(install.Read("custom/A.ini") == One);
    }
    CHECK_FALSE(install.Has("custom/B.ini"));
    CHECK(install.Read("qt-config.ini") == One);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == saved);
    CHECK(install.Read("custom/Before.ini") == Three);
    CHECK_FALSE(install.Has("custom/A.ini"));
    CHECK_FALSE(ST::HasBackup());
}

#ifdef _WIN32
TEST_CASE("A deep configuration folder supports locks, recovery and Undo", "[settings_transfer]") {
    const Install install;
    const auto deep = install.Config() / std::string(140, 'a') / std::string(140, 'b');
    const auto native = Common::FS::NativePath(deep);
    REQUIRE(fs::create_directories(native));
    Common::FS::SetEdenPath(EdenPath::ConfigDir, deep);
    REQUIRE(Common::FS::GetEdenPath(EdenPath::ConfigDir) == deep);
    std::ofstream{native / "qt-config.ini", std::ios::binary} << One;
    REQUIRE(ST::KeepCopy());
    ST::ImportPlan plan;
    plan.files = {{"custom/Game.ini", Two}, {"qt-config.ini", Two}};
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "commit-import") {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::Apply(plan), Ended);
    }
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK_FALSE(fs::exists(native / "custom" / "Game.ini"));
    REQUIRE(ST::RestoreBackup());
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    Common::FS::SetEdenPath(EdenPath::ConfigDir, install.Config());
    fs::remove_all(native);
}
#endif

TEST_CASE("An interrupted import leaves the preceding reset available for Undo",
          "[settings_transfer]") {
    const Install install;
    const std::string saved = "[Audio]\nvolume=37\n";
    const std::string defaults = "[Audio]\nvolume=100\n";
    install.Write("qt-config.ini", saved);
    install.Write("custom/Before.ini", Three);
    {
        const ST::TransferLock lock;
        REQUIRE(ST::PrepareReset(lock, &saved, [] { return false; }) == ST::ResetResult::Ready);
    }
    install.Write("qt-config.ini", defaults);
    ST::ImportPlan plan;
    plan.files = {{"custom/New.ini", One}, {"qt-config.ini", Two}};
    int stop_at = 1;
    SECTION("Before the first live write") {}
    SECTION("Before the second live write") {
        stop_at = 2;
    }
    SECTION("After all writes but before commit") {
        stop_at = 3;
    }
    {
        int step_count = 0;
        const StepCheck check{[&](std::string_view step) {
            if ((step == "import-file" || step == "commit-import") && ++step_count == stop_at) {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::Apply(plan), Ended);
    }
    CHECK_FALSE(ST::TransferLock{ST::TransferLock::Purpose::Save});
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK_FALSE(install.Has("custom/New.ini"));
    CHECK(install.Read("qt-config.ini") == defaults);
    REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::Restored);
    CHECK(install.Read("qt-config.ini") == saved);
    CHECK(install.Read("custom/Before.ini") == Three);
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Import rollback uses the destination's spelling of a game override",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    install.Write("custom/Game.ini", Two);
    REQUIRE(ST::KeepCopy());
    ST::ImportPlan plan;
    plan.files = {{"custom/game.ini", Three}, {"input/Pad.ini", One}};
    const bool alias = install.Has("custom/game.ini");
    int writes = 0;
    bool failed = true;
    {
        const StepCheck check{[&](std::string_view step) {
            if (step == "import-file" && ++writes == 2) {
                CHECK(install.Read("custom/Game.ini") == (alias ? Three : Two));
                CHECK(install.Read("custom/game.ini") == Three);
                return false;
            }
            return true;
        }};
        REQUIRE_FALSE(ST::Apply(plan, &failed));
    }
    CHECK(writes == 2);
    CHECK_FALSE(failed);
    CHECK(install.Read("custom/Game.ini") == Two);
    CHECK(install.Has("custom/game.ini") == alias);
    CHECK_FALSE(install.Has("input/Pad.ini"));
    REQUIRE(ST::HasBackup());
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("custom/Game.ini") == Two);
}

TEST_CASE("Undo keeps restored games and profiles with differently cased live names",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    install.Write("custom/Game.ini", Two);
    install.Write("input/Pad.ini", Three);
    const bool alias = install.Has("custom/game.ini");
    REQUIRE(ST::KeepCopy());
    REQUIRE(fs::remove(install.Config() / "custom/Game.ini"));
    REQUIRE(fs::remove(install.Config() / "input/Pad.ini"));
    install.Write("custom/game.ini", One);
    install.Write("input/pad.ini", One);
    SECTION("Undo completes") {}
    SECTION("An interrupted Undo restores the live spellings before retry") {
        {
            const StepCheck check{[](std::string_view step) {
                if (step == "sync-restored") {
                    throw Ended{};
                }
                return true;
            }};
            REQUIRE_THROWS_AS(ST::RestoreBackup(), Ended);
        }
        if (alias) {
            // A case-only rename between interruption and recovery must not
            // turn the journal's before-image into an apparently new file.
            const auto folder = install.Config() / "custom";
            fs::rename(folder / "game.ini", folder / "rename.tmp");
            fs::rename(folder / "rename.tmp", folder / "GAME.ini");
        }
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
        CHECK(install.Read("custom/game.ini") == One);
        CHECK(install.Read("input/pad.ini") == One);
    }
    REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::Restored);
    CHECK(install.Read("custom/Game.ini") == Two);
    CHECK(install.Read("input/Pad.ini") == Three);
    CHECK(install.Has("custom/game.ini") == alias);
    CHECK(install.Has("input/pad.ini") == alias);
}

TEST_CASE("A later directory under the live spelling cannot block Undo recovery",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    install.Write("custom/Game.ini", Two);
    REQUIRE(ST::KeepCopy());
    REQUIRE(fs::remove(install.Config() / "custom/Game.ini"));
    install.Write("custom/game.ini", Three);
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "sync-restored") {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::RestoreBackup(), Ended);
    }
    REQUIRE(fs::remove(install.Config() / "custom/Game.ini"));
    install.Write("custom/game.ini/later", One);
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(install.Read("custom/game.ini/later") == One);
    CHECK(ST::HasBackup());
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
}

TEST_CASE("An import cannot start through a linked game settings folder", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("other/Game.ini", One);
    std::error_code ec;
    fs::create_directory_symlink(install.Config() / "other", install.Config() / "custom", ec);
#ifdef _WIN32
    if (ec.value() == ERROR_PRIVILEGE_NOT_HELD || ec == std::errc::permission_denied) {
        SKIP("Creating a symbolic link requires permission");
    }
#endif
    REQUIRE_FALSE(ec);
    ST::ImportPlan plan;
    plan.files = {{"custom/Game.ini", Two}, {"qt-config.ini", Two}};
    CHECK_FALSE(ST::Apply(plan));
    CHECK(install.Read("other/Game.ini") == One);
    CHECK(install.Read("qt-config.ini") == One);
    CHECK(install.Read("settings_undo_backup/copy_complete") == "reset");
}

TEST_CASE("An import must not collapse distinct names into one destination",
          "[settings_transfer]") {
    const Install install;
    install.Write("custom/Game.ini", One);
    ST::ImportPlan plan;
    plan.files = {{"custom/Game.ini", Two}, {"custom/game.ini", Three}};
    if (install.Has("custom/game.ini")) {
        CHECK_FALSE(ST::Apply(plan));
        CHECK(install.Read("custom/Game.ini") == One);
        CHECK_FALSE(ST::HasBackup());
    } else {
        REQUIRE(ST::Apply(plan));
        CHECK(install.Read("custom/Game.ini") == Two);
        CHECK(install.Read("custom/game.ini") == Three);
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("custom/Game.ini") == One);
        CHECK_FALSE(install.Has("custom/game.ini"));
    }
}

TEST_CASE("Recovery only reverses the interrupted import's own changes", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    install.Write("custom/Game.ini", One);
    ST::ImportPlan plan;
    plan.files = {{"custom/Game.ini", Two}, {"nx2_switches.txt", Two}, {"qt-config.ini", Two}};
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "commit-import") {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::Apply(plan), Ended);
    }
    install.Write("custom/Game.ini", Three);
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(install.Read("custom/Game.ini") == Three);
    CHECK(install.Read("settings_undo_backup.cancelled.0/custom/Game.ini") == One);
    CHECK(install.Read("qt-config.ini") == One);
    CHECK_FALSE(fs::exists(install.Switches()));
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Desktop Undo cannot report a recovered import as a failed save", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    bool earlier = true;
    SECTION("An older reset remains for a separate Undo") {}
    SECTION("No older copy exists") {
        earlier = false;
    }
    if (earlier) {
        REQUIRE(ST::KeepCopy());
    }
    install.Write("qt-config.ini", Two);
    ST::ImportPlan plan;
    plan.files = {{"custom/New.ini", Three}, {"qt-config.ini", Three}};
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "commit-import") {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::Apply(plan), Ended);
    }
    int saves = 0;
    const auto fail_save = [&] {
        ++saves;
        return false;
    };
    {
        const ST::TransferLock lock;
        const bool ready = ST::PrepareReplacement(lock, ST::Replacement::Undo, fail_save);
        CHECK(saves == 0);
        REQUIRE(ready);
        REQUIRE(ST::RestoreWithDetails(lock) == ST::RestoreResult::Restored);
    }
    CHECK(install.Read("qt-config.ini") == Two);
    CHECK_FALSE(install.Has("custom/New.ini"));
    CHECK(ST::HasBackup() == earlier);
    {
        const ST::TransferLock lock;
        CHECK_FALSE(ST::PrepareReplacement(lock, ST::Replacement::Undo, fail_save));
        CHECK(saves == 1);
    }
    CHECK(install.Read("qt-config.ini") == Two);
    CHECK(ST::HasBackup() == earlier);
    if (earlier) {
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == One);
    }
}

TEST_CASE("Starting a new import still requires saving after recovery", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    ST::ImportPlan plan;
    plan.files.emplace("qt-config.ini", Two);
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "commit-import") {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::Apply(plan), Ended);
    }
    const ST::TransferLock lock;
    bool attempted = false;
    CHECK_FALSE(ST::PrepareReplacement(lock, ST::Replacement::Import, [&] {
        attempted = true;
        return false;
    }));
    CHECK(attempted);
    CHECK(install.Read("qt-config.ini") == One);
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("An incomplete import rollback keeps both recovery copies", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    install.Write("custom/A.ini", One);
    ST::ImportPlan plan;
    plan.files = {{"custom/A.ini", Two}, {"qt-config.ini", Three}};
    int writes = 0;
    const StepCheck check{[&](std::string_view step) {
        if (step == "import-file" && ++writes == 2) {
            // Block the temporary file used to reverse the first write.
            install.Write("custom/A.ini.import.tmp/block", Three);
            return false;
        }
        return true;
    }};
    bool failed = false;
    CHECK_FALSE(ST::Apply(plan, &failed));
    REQUIRE(failed);
    CHECK(install.Read("custom/A.ini") == Two);
    CHECK(install.Read("settings_undo_backup.prev/qt-config.ini") == One);
    CHECK(fs::exists(Previous(install) / Marker));
    CHECK(install.Read("settings_undo_backup/qt-config.ini") == Two);
    fs::remove_all(install.Config() / "custom/A.ini.import.tmp");
    REQUIRE(ST::HasBackup());
    SECTION("Startup retries rollback") {
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    }
    SECTION("Undo in the same session retries only the failed rollback") {
        REQUIRE(ST::RestoreBackup());
    }
    SECTION("Desktop preflight and Undo share one lock") {
        const ST::TransferLock lock;
        REQUIRE(ST::PrepareReplacement(lock, ST::Replacement::Undo, [] { return false; }));
        REQUIRE(ST::RestoreWithDetails(lock) == ST::RestoreResult::Restored);
        CHECK(ST::HasBackup());
    }
    CHECK(install.Read("custom/A.ini") == One);
    CHECK(install.Read("qt-config.ini") == Two);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
    CHECK_FALSE(install.Has("custom/A.ini"));
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("An unresolved Undo blocks saves and another reset", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    install.Write("custom/A.ini", Three);
    install.Write("settings_undo_backup/undo_in_progress/copy_complete", "invalid");
    {
        const ST::TransferLock lock;
        REQUIRE(ST::RecoverInterruptedUndo(lock) == ST::RecoveryResult::Failed);
        bool asked = false;
        const auto confirm = [&] {
            asked = true;
            return true;
        };
        CHECK(ST::PrepareReset(lock, nullptr, confirm) == ST::ResetResult::Failed);
        CHECK_FALSE(asked);
    }
    CHECK_FALSE(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    CHECK(install.Read("qt-config.ini") == Two);
    CHECK(install.Read("custom/A.ini") == Three);
    CHECK(install.Read("settings_undo_backup/qt-config.ini") == One);
}

TEST_CASE("Startup and save locks agree when the copy behind a journal cannot be identified",
          "[settings_transfer]") {
    const Install install;
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    install.Write("qt-config.ini", Two);
    install.Write("settings_undo_backup/qt-config.ini", Two);
    install.Write("settings_undo_backup/undo_in_progress/qt-config.ini", One);
    install.Write("settings_undo_backup/undo_in_progress/copy_complete", "reset");
    const auto marker = Published(install) / Marker;
    bool pending = true;
    SECTION("Invalid marker") {
        install.Write("settings_undo_backup/copy_complete", "invalid");
    }
    SECTION("Unreadable as a marker file") {
        REQUIRE(fs::create_directory(marker));
    }
    SECTION("Absent marker") {
        pending = false;
    }
    SECTION("Spent marker") {
        install.Write("settings_undo_backup/copy_complete", "reset!");
        pending = false;
    }
    CHECK(ST::RecoverInterruptedUndo() ==
          (pending ? ST::RecoveryResult::Failed : ST::RecoveryResult::Ready));
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}) == !pending);
    CHECK(install.Read("qt-config.ini") == Two);
    CHECK(install.Read("settings_undo_backup/undo_in_progress/qt-config.ini") == One);
    if (pending) {
        REQUIRE(fs::remove(marker));
        install.Write("settings_undo_backup/copy_complete", "reset");
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
        CHECK(install.Read("qt-config.ini") == One);
        CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    }
}

TEST_CASE("An interrupted import Undo can be retried from its original copy",
          "[settings_transfer]") {
    const Install install;
    install.Write("custom/A.ini", One);
    install.Write("qt-config.ini", One);
    ST::ImportPlan plan;
    plan.files = {{"custom/A.ini", Two}, {"qt-config.ini", Two}};
    REQUIRE(ST::Apply(plan));
    {
        int writes = 0;
        const StepCheck check{[&](std::string_view step) {
            if (step == "restore-file" && ++writes == 2) {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(static_cast<void>(ST::RestoreWithDetails()), Ended);
    }
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(install.Read("custom/A.ini") == One);
    CHECK(install.Read("qt-config.ini") == Two);
    REQUIRE(ST::HasBackup());
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("custom/A.ini") == One);
    CHECK(install.Read("qt-config.ini") == One);
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Recovery keeps later live links and protects their destinations", "[settings_transfer]") {
    for (const bool dangling : {false, true}) {
        CAPTURE(dangling);
        const Install install;
        install.Write("qt-config.ini", One);
        install.Write("custom/A.ini", One);
        REQUIRE(ST::KeepCopy());
        install.Write("custom/A.ini", Two);
        install.Write("custom/B.ini", Three);
        install.Write("qt-config.ini", Two);
        {
            const StepCheck check{[](std::string_view step) {
                if (step == "sync-restored") {
                    throw Ended{};
                }
                return true;
            }};
            REQUIRE_THROWS_AS(ST::RestoreBackup(), Ended);
        }
        REQUIRE(install.Read("custom/A.ini") == One);
        REQUIRE_FALSE(install.Has("custom/B.ini"));
        // A points at exactly the restored bytes. B is a deleted before-image. Neither
        // may be overwritten, including when the links have no target yet.
        if (!dangling) {
            install.Write("editor.ini", One);
        }
        const auto target = install.Config() / "editor.ini";
        fs::remove(install.Config() / "custom/A.ini");
        for (const auto name : {"custom/A.ini", "custom/B.ini"}) {
            std::error_code ec;
            fs::create_symlink(target, install.Config() / name, ec);
#ifdef _WIN32
            if (ec.value() == ERROR_PRIVILEGE_NOT_HELD || ec == std::errc::permission_denied) {
                SKIP("Creating a symbolic link requires permission");
            }
#endif
            REQUIRE_FALSE(ec);
        }
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
        CHECK(fs::read_symlink(install.Config() / "custom/A.ini") == target);
        CHECK(fs::read_symlink(install.Config() / "custom/B.ini") == target);
        CHECK(install.Has("editor.ini") == !dangling);
        if (!dangling) {
            CHECK(install.Read("editor.ini") == One);
        }
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Read("settings_undo_backup.interrupted.0/custom/A.ini") == Two);
        CHECK(install.Read("settings_undo_backup.interrupted.0/custom/B.ini") == Three);
        CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    }
}

TEST_CASE("Recovery preserves directories created in place of settings files",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    install.Write("custom/X.ini", Three);
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "sync-restored") {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::RestoreBackup(), Ended);
    }
    REQUIRE_FALSE(install.Has("custom/X.ini"));
    install.Write("custom/X.ini/keep", One);
    REQUIRE(fs::remove(install.Config() / "qt-config.ini"));
    install.Write("qt-config.ini/keep", Three);
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(install.Read("custom/X.ini/keep") == One);
    CHECK(install.Read("qt-config.ini/keep") == Three);
    CHECK(install.Read("settings_undo_backup.interrupted.0/qt-config.ini") == Two);
    CHECK(install.Read("settings_undo_backup.interrupted.0/custom/X.ini") == Three);
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
}

TEST_CASE("Startup reverses an interrupted reset Undo before loading settings",
          "[settings_transfer]") {
    const Install install;
    install.Write("custom/A.ini", One);
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("custom/A.ini", Two);
    install.Write("custom/C.ini", Two);
    install.Write("custom/D.ini", Three);
    install.Write("qt-config.ini", Three);
    {
        int removals = 0;
        const StepCheck check{[&](std::string_view step) {
            if (step == "remove-added" && ++removals == 2) {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::RestoreBackup(), Ended);
    }
    CHECK_FALSE(install.Has("custom/C.ini"));
    CHECK_FALSE(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    install.Write("custom/D.ini", One);
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    CHECK(install.Read("custom/C.ini") == Two);
    CHECK(install.Read("custom/D.ini") == One);
    CHECK(install.Read("settings_undo_backup.interrupted.0/custom/D.ini") == Three);
    CHECK(install.Read("custom/A.ini") == Two);
    CHECK(install.Read("qt-config.ini") == Three);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
}

TEST_CASE("A failed later restore write reverses earlier writes", "[settings_transfer]") {
    const Install install;
    install.Write("custom/A.ini", One);
    install.Write("custom/B.ini", Two);
    install.Write("qt-config.ini", Three);
    REQUIRE(ST::KeepCopy());
    install.Write("custom/A.ini", Two);
    fs::remove(install.Config() / "custom/B.ini");
    install.Write("qt-config.ini", One);
    int writes = 0;
    const StepCheck check{[&](std::string_view step) {
        return step != "restore-file" || ++writes != 3;
    }};
    CHECK(ST::RestoreWithDetails() == ST::RestoreResult::Failed);
    CHECK(writes == 3);
    CHECK(install.Read("custom/A.ini") == Two);
    CHECK_FALSE(install.Has("custom/B.ini"));
    CHECK(install.Read("qt-config.ini") == One);
    CHECK(ST::HasBackup());
}

TEST_CASE("Reset Undo rolls back when cleanup or retirement fails", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    install.Write("custom/new.ini", Three);
    install.Write("custom/second.ini", Two);
    {
        int removals = 0;
        const StepCheck check{[&](std::string_view step) {
            return step != "remove-added" || ++removals != 2;
        }};
        CHECK(ST::RestoreWithDetails() == ST::RestoreResult::CleanupFailed);
        CHECK(removals == 2);
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Read("custom/new.ini") == Three);
        CHECK(install.Has("custom/new.ini"));
        CHECK(ST::HasBackup());
    }
    {
        const StepCheck check{[](std::string_view step) { return step != "unmark-copy"; }};
        CHECK(ST::RestoreWithDetails() == ST::RestoreResult::Failed);
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Read("custom/new.ini") == Three);
        CHECK(ST::HasBackup());
    }
    REQUIRE(ST::RestoreBackup());
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("A committed Undo stays spent if journal cleanup is interrupted", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    {
        const StepCheck check{[](std::string_view step) {
            if (step == "unmark-previous") {
                throw Ended{};
            }
            return true;
        }};
        REQUIRE_THROWS_AS(ST::RestoreBackup(), Ended);
    }
    CHECK(install.Read("qt-config.ini") == One);
    install.Write("qt-config.ini", Three);
    CHECK(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK_FALSE(ST::HasBackup());
    CHECK(install.Read("qt-config.ini") == Three);
}

TEST_CASE("Import Undo remains available when retirement cannot sync or rewrite a marker",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    ST::ImportPlan plan;
    plan.files.emplace("qt-config.ini", Two);
    REQUIRE(ST::Apply(plan));
    // Block the temporary path a marker rewrite would need.
    install.Write("settings_undo_backup/copy_complete.import.tmp/blocked", Three);
    {
        const StepCheck check{[](std::string_view step) { return step != "sync-retirement"; }};
        REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::RetirementFailed);
    }
    CHECK(install.Read("qt-config.ini") == One);
    REQUIRE(ST::HasBackup());
    CHECK(install.Read("settings_undo_backup/copy_complete") == "import");
    REQUIRE(ST::RestoreBackup());
    CHECK_FALSE(ST::HasBackup());
}

#ifndef _WIN32
TEST_CASE("A synchronous marker write can fail after exposing its byte", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    bool injected = false;
    const auto fail_append = [&](const std::string& name, const std::string& kind) {
        if (injected) {
            return true;
        }
        CHECK(install.Read("settings_undo_backup/" + name) == kind + "!");
        injected = true;
        return false;
    };
    SECTION("An import copy remains available for retry") {
        ST::ImportPlan plan;
        plan.files.emplace("qt-config.ini", Two);
        REQUIRE(ST::Apply(plan));
        {
            const StepCheck check{[&](std::string_view step) {
                return step != "sync-marker-append" || fail_append(Marker, "import");
            }};
            REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::RetirementFailed);
        }
        CHECK(install.Read("settings_undo_backup/copy_complete") == "import");
        CHECK(install.Read("qt-config.ini") == One);
    }
    SECTION("A reset copy rolls live changes back and remains available") {
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        {
            const StepCheck check{[&](std::string_view step) {
                return step != "sync-marker-append" || fail_append(Marker, "reset");
            }};
            REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::Failed);
        }
        CHECK(install.Read("settings_undo_backup/copy_complete") == "reset");
        CHECK(install.Read("qt-config.ini") == Two);
    }
    SECTION("A failed journal retirement still blocks saves until recovery") {
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        {
            const StepCheck check{[&](std::string_view step) {
                return step != "unmark-copy" &&
                       (step != "sync-marker-append" ||
                        fail_append("undo_in_progress/copy_complete", "reset"));
            }};
            REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::RollbackFailed);
        }
        CHECK(install.Read("settings_undo_backup/undo_in_progress/copy_complete") == "reset");
        CHECK_FALSE(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
        CHECK(install.Read("qt-config.ini") == Two);
    }
    SECTION("A failed reset commit still recovers the earlier Undo") {
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        {
            const StepCheck check{[&](std::string_view step) {
                return step != "cancel-reset" &&
                       (step != "sync-marker-append" || fail_append("reset_in_progress", "reset"));
            }};
            const ST::TransferLock lock;
            const std::string saved = Two;
            REQUIRE(ST::PrepareReset(lock, &saved, [] { return false; }) ==
                    ST::ResetResult::RollbackFailed);
        }
        CHECK(install.Read("settings_undo_backup/reset_in_progress") == "reset");
        CHECK_FALSE(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Read("settings_undo_backup/qt-config.ini") == One);
    }
    REQUIRE(injected);
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    REQUIRE(ST::HasBackup());
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Failed sync after truncating a marker defers rollback until recovery",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    const auto fail_sync = [](std::string_view step) {
        return step != "sync-marker-append" && step != "sync-marker-repair";
    };
    SECTION("Reset Undo keeps its before-image and does not reverse live files yet") {
        const StepCheck check{fail_sync};
        REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::RollbackFailed);
        CHECK(install.Read("qt-config.ini") == One);
        CHECK(install.Read("settings_undo_backup/copy_complete") == "reset");
        CHECK(install.Read("settings_undo_backup/undo_in_progress/qt-config.ini") == Two);
    }
    SECTION("Reset keeps both copies and leaves the pending marker in place") {
        const StepCheck check{fail_sync};
        const ST::TransferLock lock;
        const std::string saved = Two;
        REQUIRE(ST::PrepareReset(lock, &saved, [] { return false; }) ==
                ST::ResetResult::RollbackFailed);
        CHECK_FALSE(install.Has("qt-config.ini"));
        CHECK(install.Read("settings_undo_backup/reset_in_progress") == "reset");
        CHECK(install.Read("settings_undo_backup.prev/qt-config.ini") == One);
    }
    CHECK_FALSE(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(install.Read("qt-config.ini") == Two);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == One);
}

TEST_CASE("A still-spent marker never causes reversal after truncation fails",
          "[settings_transfer]") {
    for (const bool synced : {false, true}) {
        CAPTURE(synced);
        const Install install;
        install.Write("qt-config.ini", One);
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        {
            const StepCheck check{[&](std::string_view step) {
                return step != "sync-marker-append" && step != "truncate-marker" &&
                       (step != "sync-marker-repair" || synced);
            }};
            REQUIRE(ST::RestoreWithDetails() == ST::RestoreResult::Restored);
        }
        CHECK(install.Read("qt-config.ini") == One);
        CHECK_FALSE(ST::HasBackup());
        CHECK(fs::exists(Published(install)) == !synced);
        if (!synced) {
            CHECK(install.Read("settings_undo_backup/copy_complete") == "reset!");
            CHECK(install.Read("settings_undo_backup/undo_in_progress/qt-config.ini") == Two);
        }
        REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
        CHECK(install.Read("qt-config.ini") == One);
    }
}
#endif

TEST_CASE("Spent markers left before cleanup do not reactivate recovery or block saves",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    install.Write("settings_undo_backup/reset_in_progress", "reset!");
    install.Write("settings_undo_backup/undo_in_progress/copy_complete", "reset!");
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK(ST::HasBackup());
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    install.Write("settings_undo_backup/copy_complete", "reset!");
    install.Write("settings_undo_backup/undo_in_progress/copy_complete", "reset");
    REQUIRE(ST::RecoverInterruptedUndo() == ST::RecoveryResult::Ready);
    CHECK_FALSE(ST::HasBackup());
    CHECK(static_cast<bool>(ST::TransferLock{ST::TransferLock::Purpose::Save}));
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Three);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == Two);
}

TEST_CASE("An unmarked previous folder can be moved out of the way", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("settings_undo_backup.prev/locked", Two);
    install.Write("qt-config.ini", Three);
    {
        const StepCheck check{[](std::string_view step) { return step != "remove-previous"; }};
        REQUIRE(ST::KeepCopy());
    }
    CHECK(install.Read("settings_undo_backup.prev.retired.0/locked") == Two);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == Three);
}

TEST_CASE("A settings copy is put back whole and only once", "[settings_transfer]") {
    const std::string game = "[Cpu]\nvalue=1\n";
    // Every step of putting it back fails once, and the process ends once before every step.
    for (const Fault fault : {Fault::Fails, Fault::Ends}) {
        for (std::size_t n = 1;; ++n) {
            const Install install;
            install.Write("qt-config.ini", One);
            install.Write("custom/A.ini", game);
            REQUIRE(ST::KeepCopy());
            fs::remove(install.Config() / "custom/A.ini");
            install.Write("qt-config.ini", Two);
            install.Write("custom/B.ini", "[Cpu]\nvalue=2\n");
            const auto restored = [&] {
                return install.Read("qt-config.ini") == One &&
                       install.Read("custom/A.ini") == game && !install.Has("custom/B.ini");
            };

            const auto outcome = RunWithFault(n, fault, ST::RestoreBackup);
            if (!outcome.reached) {
                REQUIRE(outcome.result.value_or(false));
                // Includes syncing the journal, live changes and retirement.
                CHECK(n == 11 + RetirementSteps);
                break;
            }
            CAPTURE(n, outcome.step, fault == Fault::Ends);
            if (outcome.result.value_or(false)) {
                // Told that the settings are back: they are, and the copy is spent.
                CHECK(restored());
                CHECK_FALSE(ST::HasBackup());
            } else if (ST::HasBackup()) {
                // Not finished, or not retired: the same copy is there to put back again.
                REQUIRE(ST::RestoreBackup());
                CHECK(restored());
            } else {
                // Only a process that ended after the copy was retired leaves none, and every
                // file was back before that.
                CHECK_FALSE(outcome.result.has_value());
                CHECK(outcome.Ran("unmark-copy"));
                CHECK(restored());
            }
            CHECK_FALSE(ST::HasBackup());
            if (fault == Fault::Ends && outcome.step == "sync-marker-append") {
                CHECK(install.Read("settings_undo_backup/copy_complete") == "reset!");
            } else {
                CHECK_FALSE(fs::exists(Published(install) / Marker));
            }
            // Changes made after that stay.
            install.Write("qt-config.ini", Three);
            CHECK_FALSE(ST::RestoreBackup());
            CHECK(install.Read("qt-config.ini") == Three);
        }
    }
}

TEST_CASE("An older settings copy never comes back after a newer one", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    REQUIRE(ST::KeepCopy());
    install.Write("qt-config.ini", Two);
    {
        // The older copy can't be retired: not after the new one is in place, not after that
        // one is put back.
        const StepCheck check{[](std::string_view step) { return step != "unmark-previous"; }};
        REQUIRE(ST::KeepCopy());
        REQUIRE(fs::exists(Published(install) / Marker));
        REQUIRE(fs::exists(Previous(install) / Marker));

        install.Write("qt-config.ini", Three);
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == Two);
        // What is left of the newer copy stays in its place and keeps the older one out.
        CHECK(fs::exists(Published(install)));
        CHECK_FALSE(fs::exists(Published(install) / Marker));
        REQUIRE(fs::exists(Previous(install) / Marker));
        CHECK_FALSE(ST::HasBackup());
        install.Write("qt-config.ini", Three);
        CHECK_FALSE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == Three);
    }
    // The next copy clears both away.
    REQUIRE(ST::KeepCopy());
    CHECK_FALSE(fs::exists(Previous(install)));
    install.Write("qt-config.ini", One);
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == Three);
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("A folder without the marker of a complete copy is not put back",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", Two);
    install.Write("custom/A.ini", "[Cpu]\nvalue=1\n");
    // A folder some files went from, an empty one, or one an older build left: without the
    // marker nothing says it is whole, and putting it back would remove the files it lacks.
    for (const bool empty : {false, true}) {
        fs::create_directories(Published(install));
        if (!empty) {
            std::ofstream{Published(install) / "qt-config.ini", std::ios::binary} << One;
        }
        CHECK_FALSE(ST::HasBackup());
        CHECK_FALSE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Has("custom/A.ini"));

        // The next complete copy takes its place.
        REQUIRE(ST::KeepCopy());
        CHECK_FALSE(fs::exists(Previous(install)));
        install.Write("qt-config.ini", Three);
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == Two);
        CHECK(install.Has("custom/A.ini"));
        CHECK_FALSE(fs::exists(Published(install)));
    }
}

TEST_CASE("Import syncs both parents of a newly created switches directory",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", One);
    ST::ImportPlan plan;
    plan.files.emplace("nx2_switches.txt", "after\n");
    REQUIRE_FALSE(fs::exists(install.Switches().parent_path().parent_path()));
    int parents = 0;
    const StepCheck check{[&](std::string_view step) {
        return step != "sync-parent" || ++parents != 2;
    }};
    REQUIRE_FALSE(ST::Apply(plan));
    // Rollback flushes both parents again before making these folders reusable.
    CHECK(parents == 4);
    CHECK_FALSE(fs::exists(install.Switches()));
    CHECK_FALSE(ST::HasBackup());
    REQUIRE(ST::Apply(plan));
    CHECK(fs::exists(install.Switches()));
    CHECK(parents == 4);
}

TEST_CASE("Undoing a reset leaves nx2_switches.txt alone, undoing an import puts it back",
          "[settings_transfer]") {
    const auto switches = [](const Install& install) {
        std::ifstream file{install.Switches(), std::ios::binary};
        return std::string{std::istreambuf_iterator<char>{file}, {}};
    };
    const auto write_switches = [](const Install& install, const char* text) {
        fs::create_directories(install.Switches().parent_path());
        std::ofstream{install.Switches(), std::ios::binary} << text;
    };
    {
        // A reset does not change the file, so the changes made to it since are not undone.
        const Install install;
        install.Write("qt-config.ini", One);
        write_switches(install, "before\n");
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        write_switches(install, "after\n");
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == One);
        CHECK(switches(install) == "after\n");
    }
    {
        // Nor is a file removed that was made since.
        const Install install;
        install.Write("qt-config.ini", One);
        REQUIRE(ST::KeepCopy());
        install.Write("qt-config.ini", Two);
        write_switches(install, "after\n");
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == One);
        CHECK(switches(install) == "after\n");
    }
    {
        // An import can replace the file, so its undo puts the earlier one back, as before.
        const Install install;
        install.Write("qt-config.ini", One);
        write_switches(install, "mine\n");
        ST::Bundle bundle;
        bundle.files = {{"qt-config.ini", Two}, {"nx2_switches.txt", "theirs\n"}};
        REQUIRE(ST::Apply(ST::Plan(Import(ST::Pack(bundle)))));
        CHECK(switches(install) == "theirs\n");
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == One);
        CHECK(switches(install) == "mine\n");
        CHECK_FALSE(ST::HasBackup());
        CHECK_FALSE(fs::exists(Published(install)));
    }
}

TEST_CASE("Settings import moves the source install's folders and drops missing ones",
          "[settings_transfer]") {
    const Install install;
    const auto games = (install.root / "games").generic_string();
    const auto sd = (install.root / "sd").generic_string();
    fs::create_directories(games);
    fs::create_directories(sd);
    install.Write("qt-config.ini", fmt::format("[Data%20Storage]\nsdmc_directory\\default=false\n"
                                               "sdmc_directory={}\n",
                                               sd));

    ST::Bundle bundle;
    bundle.manifest.os = "Windows";
    bundle.manifest.data_dir = "C:/Users/Old/AppData/Roaming/lichii";
    bundle.manifest.config_dir = "C:/Users/Old/AppData/Roaming/lichii/config";
    bundle.manifest.cache_dir = "C:/Users/Old/AppData/Roaming/lichii/cache";
    bundle.files = {
        {"qt-config.ini",
         fmt::format("[Data%20Storage]\nnand_directory\\default=false\nnand_directory=E:/nand\n"
                     "sdmc_directory\\default=false\nsdmc_directory=E:/sd\n"
                     "[UI]\nPaths\\gamedirs\\1\\path=SDMC\n"
                     "Paths\\gamedirs\\2\\path=D:/Missing/Games\n"
                     "Paths\\gamedirs\\2\\deep_scan=true\nPaths\\gamedirs\\3\\path={}\n"
                     "Paths\\gamedirs\\3\\deep_scan=false\nPaths\\gamedirs\\size=3\n"
                     "Screenshots\\screenshot_path=c:/users/old/appdata/roaming/lichii/"
                     "screenshots\n",
                     games)},
    };
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));

    REQUIRE(plan.moved.size() == 1);
    CHECK(plan.moved[0].to == install.Data() + "/screenshots");
    REQUIRE(plan.dropped.size() == 3);
    CHECK(plan.dropped[0].from == "E:/nand");
    CHECK(plan.dropped[0].to.empty());
    CHECK(plan.dropped[1].from == "E:/sd");
    CHECK(plan.dropped[1].to == sd);
    CHECK(plan.dropped[2].from == "D:/Missing/Games");
    CHECK(plan.dropped[2].to.empty());

    REQUIRE(ST::Apply(plan));
    const auto global = install.Read("qt-config.ini");
    CHECK(Contains(global, "Paths\\gamedirs\\1\\path=SDMC\n"));
    CHECK(Contains(global, fmt::format("Paths\\gamedirs\\2\\path={}\n", games)));
    CHECK(Contains(global, "Paths\\gamedirs\\2\\deep_scan=false\n"));
    CHECK(Contains(global, "Paths\\gamedirs\\size=2\n"));
    CHECK_FALSE(Contains(global, "Paths\\gamedirs\\3"));
    CHECK_FALSE(Contains(global, "Missing"));
    CHECK_FALSE(Contains(global, "nand_directory"));
    CHECK(Contains(global, fmt::format("sdmc_directory={}\n", sd)));
    // Quoted where the path holds a special character, such as the ~ of a short Windows name.
    CHECK(Contains(global, fmt::format("Screenshots\\screenshot_path={}\n",
                                       Quoted(install.Data() + "/screenshots"))));
}

TEST_CASE("Settings files from a newer format or without a manifest are refused",
          "[settings_transfer]") {
    ST::Bundle bundle;
    bundle.manifest.build = "Lichii | build-9999";
    bundle.manifest.format_version = ST::FormatVersion + 1;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"}};
    const auto newer = ST::Unpack(ST::Pack(bundle));
    CHECK(newer.error == ST::OpenError::NewerFormat);
    CHECK_FALSE(newer.bundle);
    CHECK(newer.manifest.build == "Lichii | build-9999");
    CHECK(newer.manifest.format_version == ST::FormatVersion + 1);

    const auto plain = ST::Unpack({{"qt-config.ini", "[Renderer]\nvalue=2\n"}});
    CHECK(plain.error == ST::OpenError::NotSettingsFile);
    CHECK_FALSE(plain.bundle);

    bundle.manifest.format_version = ST::FormatVersion;
    auto entries = ST::Pack(bundle);
    entries.emplace("custom/../../escape.ini", "x");
    entries.emplace("input/sub/profile.ini", "x");
    entries.emplace("keys/prod.keys", "x");
    const auto opened = ST::Unpack(entries);
    REQUIRE(opened.bundle);
    CHECK(opened.bundle->files.size() == 1);
}

TEST_CASE("Settings import filters path lists and keeps this install's missing folders",
          "[settings_transfer]") {
    const Install install;
    const auto rom = (install.root / "game.nsp").generic_string();
    std::ofstream{install.root / "game.nsp"} << "x";
    install.Write("qt-config.ini", "[Data%20Storage]\nnand_directory\\default=false\n"
                                   "nand_directory=/missing/here/nand\n");

    ST::Bundle bundle;
    bundle.files = {
        {"qt-config.ini",
         fmt::format("[Data%20Storage]\nnand_directory\\default=false\n"
                     "nand_directory=/missing/there/nand\n"
                     "[UI]\nPaths\\recentFiles=\"/missing/a.nsp, {}, /missing/b.xci\"\n",
                     rom)},
    };
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));
    REQUIRE(plan.dropped.size() == 1);
    CHECK(plan.dropped[0].from == "/missing/there/nand");
    CHECK(plan.dropped[0].to == "/missing/here/nand");
    const auto& global = plan.files.at("qt-config.ini");
    CHECK(Contains(global, "nand_directory=/missing/here/nand\n"));
    CHECK(Contains(global, fmt::format("Paths\\recentFiles={}\n", Quoted(rom))));
}

TEST_CASE("Settings import checks drive roots, odd folder names and odd array indices",
          "[settings_transfer]") {
    const Install install;
    const auto odd = (install.root / "Roms, Switch").generic_string();
    fs::create_directories(install.root / "Roms, Switch");

    // A drive root that does not exist here: the import must drop it rather than keep a root
    // that resolves nowhere (some machines do have a Z: drive).
    std::string missing_root{"Z:/"};
#ifdef _WIN32
    // Probing an empty removable drive (a card-reader slot, say) must not pop
    // the system "no disk in drive" dialog; the error code alone is enough.
    DWORD previous_error_mode{};
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &previous_error_mode);
#endif
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        const std::string candidate{letter, ':', '/'};
        std::error_code ec;
        if (!fs::exists(candidate, ec) && !ec) {
            missing_root = candidate;
            break;
        }
    }
#ifdef _WIN32
    SetThreadErrorMode(previous_error_mode, nullptr);
#endif

    ST::Bundle bundle;
    bundle.files = {
        {"qt-config.ini",
         fmt::format("[UI]\nPaths\\gamedirs\\1\\path={}\nPaths\\gamedirs\\2\\path={}\n"
                     "Paths\\gamedirs\\size=2\n"
                     "Paths\\external\\99999999999999999999\\path=/definitely/missing\n"
                     "Paths\\external\\size=1\n",
                     missing_root, Quoted(odd))},
    };
    ST::ImportPlan plan;
    REQUIRE_NOTHROW(plan = ST::Plan(Import(ST::Pack(bundle))));
    REQUIRE(plan.dropped.size() == 2);
    CHECK(plan.dropped[0].from == missing_root);
    CHECK(plan.dropped[1].from == "/definitely/missing");
    const auto& global = plan.files.at("qt-config.ini");
    CHECK(Contains(global, fmt::format("Paths\\gamedirs\\1\\path={}\n", Quoted(odd))));
    CHECK(Contains(global, "Paths\\gamedirs\\size=1\n"));
}

#ifndef _WIN32
TEST_CASE("Settings import keeps written settings private and refuses an incomplete copy",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[WebService]\neden_token=mine\n");
    install.Write("custom/A.ini", "[Cpu]\nvalue=1\n");

    ST::Bundle bundle;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"},
                    {"custom/A.ini", "[Cpu]\nvalue=9\n"}};
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));

    const auto others = fs::perms::group_all | fs::perms::others_all;
    fs::permissions(install.Config() / "custom/A.ini", fs::perms::none);
    if (!std::ifstream{install.Config() / "custom/A.ini"}) {
        CHECK_FALSE(ST::Apply(plan));
        CHECK_FALSE(ST::HasBackup());
        CHECK(install.Read("qt-config.ini") == "[WebService]\neden_token=mine\n");
    }
    fs::permissions(install.Config() / "custom/A.ini",
                    fs::perms::owner_read | fs::perms::owner_write);

    REQUIRE(ST::Apply(plan));
    CHECK((fs::status(install.Config() / "qt-config.ini").permissions() & others) ==
          fs::perms::none);
    CHECK((fs::status(install.Config() / "settings_undo_backup").permissions() & others) ==
          fs::perms::none);
    CHECK((fs::status(install.Config() / "settings_undo_backup/qt-config.ini").permissions() &
           others) == fs::perms::none);
}

TEST_CASE("Settings import and undo refuse files they can't tell are absent",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[Renderer]\nvalue=1\n");
    fs::create_directories(install.Switches().parent_path());
    std::ofstream{install.Switches(), std::ios::binary} << "mine\n";

    ST::Bundle bundle;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"}};
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));

    // Unsearchable folders: fs::exists fails with EACCES (not as root, which these checks skip).
    const auto unknown = [](const fs::path& path) {
        std::error_code ec;
        return !fs::exists(path, ec) && ec;
    };
    const auto switches_dir = install.Switches().parent_path();
    fs::permissions(switches_dir, fs::perms::none);
    if (unknown(install.Switches())) {
        CHECK_FALSE(ST::Apply(plan));
        CHECK_FALSE(ST::HasBackup());
        CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
    }
    fs::permissions(switches_dir, fs::perms::owner_all);

    REQUIRE(ST::Apply(plan));
    const auto backup = install.Config() / "settings_undo_backup";
    fs::permissions(backup, fs::perms::none);
    if (unknown(backup / "qt-config.ini")) {
        CHECK_FALSE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=2\n");
        CHECK(fs::exists(install.Switches()));
    }
    fs::permissions(backup, fs::perms::owner_all);

    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
    std::ifstream switches{install.Switches(), std::ios::binary};
    CHECK(std::string{std::istreambuf_iterator<char>{switches}, {}} == "mine\n");
}
#endif
