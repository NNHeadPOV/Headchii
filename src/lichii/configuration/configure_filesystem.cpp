// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <filesystem>
#include <optional>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QUrl>
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "core/core.h"
#include "frontend_common/config.h"
#include "frontend_common/save_move.h"
#include "qt_common/abstract/file_picker.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/qt_compat.h"
#include "qt_common/util/game.h"
#include "ui_configure_filesystem.h"
#include "lichii/configuration/configure_filesystem.h"

ConfigureFilesystem::ConfigureFilesystem(Config& config_, QWidget* parent)
    : QWidget(parent), config(config_), ui(std::make_unique<Ui::ConfigureFilesystem>()) {
    ui->setupUi(this);
    SetConfiguration();

    connect(ui->nand_directory_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::NAND, ui->nand_directory_edit); });
    connect(ui->sdmc_directory_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::SD, ui->sdmc_directory_edit); });
    connect(ui->save_directory_button, &QToolButton::pressed, this, [this] { SetSaveDirectory(); });
    connect(ui->gamecard_path_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::Gamecard, ui->gamecard_path_edit); });
    connect(ui->dump_path_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::Dump, ui->dump_path_edit); });
    connect(ui->load_path_button, &QToolButton::pressed, this,
            [this] { SetDirectory(DirectoryTarget::Load, ui->load_path_edit); });

    connect(ui->reset_game_list_cache, &QPushButton::pressed, this,
            &ConfigureFilesystem::ResetMetadata);

    connect(ui->gamecard_inserted, &QCheckBox::STATE_CHANGED, this,
            &ConfigureFilesystem::UpdateEnabledControls);
    connect(ui->gamecard_current_game, &QCheckBox::STATE_CHANGED, this,
            &ConfigureFilesystem::UpdateEnabledControls);
}

ConfigureFilesystem::~ConfigureFilesystem() = default;

void ConfigureFilesystem::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigureFilesystem::SetConfiguration() {
    ui->nand_directory_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::NANDDir)));
    ui->sdmc_directory_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::SDMCDir)));
    ui->save_directory_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::SaveDir)));
    ui->gamecard_path_edit->setText(
        QString::fromStdString(Settings::values.gamecard_path.GetValue()));
    ui->dump_path_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::DumpDir)));
    ui->load_path_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::LoadDir)));

    ui->gamecard_inserted->setChecked(Settings::values.gamecard_inserted.GetValue());
    ui->gamecard_current_game->setChecked(Settings::values.gamecard_current_game.GetValue());
    ui->dump_exefs->setChecked(Settings::values.dump_exefs.GetValue());
    ui->dump_nso->setChecked(Settings::values.dump_nso.GetValue());

    ui->cache_game_list->setChecked(UISettings::values.cache_game_list.GetValue());

    UpdateEnabledControls();
}

void ConfigureFilesystem::ApplyConfiguration() {
    Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir,
                            ui->nand_directory_edit->text().toStdString());
    Common::FS::SetEdenPath(Common::FS::EdenPath::SDMCDir,
                            ui->sdmc_directory_edit->text().toStdString());
    ApplySaveDirectory();
    Common::FS::SetEdenPath(Common::FS::EdenPath::DumpDir,
                            ui->dump_path_edit->text().toStdString());
    Common::FS::SetEdenPath(Common::FS::EdenPath::LoadDir,
                            ui->load_path_edit->text().toStdString());

    Settings::values.gamecard_inserted = ui->gamecard_inserted->isChecked();
    Settings::values.gamecard_current_game = ui->gamecard_current_game->isChecked();
    Settings::values.dump_exefs = ui->dump_exefs->isChecked();
    Settings::values.dump_nso = ui->dump_nso->isChecked();

    UISettings::values.cache_game_list = ui->cache_game_list->isChecked();
}

void ConfigureFilesystem::SetDirectory(DirectoryTarget target, QLineEdit* edit) {
    QString caption;

    switch (target) {
    case DirectoryTarget::NAND:
        caption = tr("Select Emulated NAND Directory...");
        break;
    case DirectoryTarget::SD:
        caption = tr("Select Emulated SD Directory...");
        break;
    case DirectoryTarget::Save:
        caption = tr("Select Save Data Directory...");
        break;
    case DirectoryTarget::Gamecard:
        caption = tr("Select Gamecard Path...");
        break;
    case DirectoryTarget::Dump:
        caption = tr("Select Dump Directory...");
        break;
    case DirectoryTarget::Load:
        caption = tr("Select Mod Load Directory...");
        break;
    }

    QString str;
    if (target == DirectoryTarget::Gamecard) {
        str = QtCommon::FilePicker::ChooseOpenFile(this, caption,
                                                    QFileInfo(edit->text()).dir().path(),
                                                    QStringLiteral("NX Gamecard;*.xci"));
    } else {
        str = QtCommon::FilePicker::GetExistingDirectory(this, caption, edit->text());
    }

    if (str.isNull() || str.isEmpty()) {
        return;
    }

    if (str.back() != QChar::fromLatin1('/')) {
        str.append(QChar::fromLatin1('/'));
    }

    edit->setText(str);
}

void ConfigureFilesystem::SetSaveDirectory() {
    const QString current_path = ui->save_directory_edit->text();
    const QString nand_path = ui->nand_directory_edit->text();

    QMessageBox msgBox(this);
    msgBox.setWindowTitle(tr("Save Data Directory"));
    msgBox.setText(tr("Choose an action for the save data directory:"));

    QPushButton* customButton = msgBox.addButton(tr("Set Custom Path"), QMessageBox::ActionRole);
    QPushButton* resetButton = msgBox.addButton(tr("Reset to NAND"), QMessageBox::ActionRole);
    msgBox.addButton(QMessageBox::Cancel);

    msgBox.exec();

    if (msgBox.clickedButton() == customButton) {
        QString new_path = QtCommon::FilePicker::GetExistingDirectory(
            this, tr("Select Save Data Directory..."), current_path);

        if (new_path.isNull() || new_path.isEmpty()) {
            return;
        }

        if (new_path.back() != QChar::fromLatin1('/')) {
            new_path.append(QChar::fromLatin1('/'));
        }

        if (new_path != current_path) {
            ui->save_directory_edit->setText(new_path); // The saves are asked about on closing
        }
    } else if (msgBox.clickedButton() == resetButton) {
        if (current_path != nand_path) {
            ui->save_directory_edit->setText(nand_path); // The saves are asked about on closing
        }
    }
}

namespace {

/// The saves are at the new location, and that is in the settings file. The old ones are only named
/// and shown, never deleted.
void TellSavesMoved(QWidget* parent, const std::filesystem::path& from,
                    const std::filesystem::path& to) {
    if (Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir) != to) {
        return; // Changed again before the settings were closed
    }
    const auto text = [](const std::filesystem::path& directory) {
        return QDir::toNativeSeparators(QString::fromStdString(
            Common::FS::PathToUTF8String(FrontendCommon::SaveFolder(directory))));
    };
    const QString old_folder = text(from);
    const auto old_in_use = [&] {
        FrontendCommon::SaveTreeMark original;
        return FrontendCommon::RunningMark::OfLichii().OtherRuns() || !original.BeginMove(from);
    };
    const QString what_next =
        old_in_use()
            ? ConfigureFilesystem::tr(
                  "The old folder may still be in use. Check other Lichii windows. "
                  "Check this setting again before you delete anything.")
            : ConfigureFilesystem::tr(
                  "Start your games first and check that your saves are there. After that you can "
                  "delete the old folder yourself. Lichii never deletes it.");
    QMessageBox box(QMessageBox::Information, ConfigureFilesystem::tr("Save Data Moved"),
                    ConfigureFilesystem::tr("Your save data was copied and compared. Lichii uses "
                                            "this folder now:\n%1\n\n"
                                            "Your old save data is still in this folder. Lichii "
                                            "no longer uses it:\n%2")
                            .arg(text(to), old_folder) +
                        QStringLiteral("\n\n") + what_next,
                    QMessageBox::Ok, parent);
    const auto* const open =
        box.addButton(ConfigureFilesystem::tr("Open Old Folder"), QMessageBox::ActionRole);
    box.setDefaultButton(QMessageBox::Ok);
    box.exec();
    if (box.clickedButton() == open &&
        !QDesktopServices::openUrl(QUrl::fromLocalFile(old_folder))) {
        QMessageBox::warning(
            parent, ConfigureFilesystem::tr("Save Data Moved"),
            ConfigureFilesystem::tr("The old folder could not be opened. It is here:\n%1")
                .arg(old_folder));
    }
}

} // Anonymous namespace

void ConfigureFilesystem::ApplySaveDirectory() {
    using Common::FS::EdenPath;
    const auto shown = [] {
        return QString::fromStdString(Common::FS::GetEdenPathString(EdenPath::SaveDir));
    };
    const QString wanted = ui->save_directory_edit->text();
    if (wanted == shown()) {
        return;
    }
    // As UTF-16: Windows reads a narrow path in the PC's own code page, and saves below a folder
    // with other letters in its name (a user name, say) were then not found and not offered.
    const std::filesystem::path from = Common::FS::GetEdenPath(EdenPath::SaveDir);
    ChangeSaveDirectory(from, std::filesystem::path{wanted.toStdU16String()});
    ui->save_directory_edit->setText(shown());
}

QWidget* ConfigureFilesystem::MessageParent() const {
    // With OK, the settings are applied when their window is closed already.
    return window()->isVisible() ? window() : window()->parentWidget();
}

void ConfigureFilesystem::ChangeSaveDirectory(const std::filesystem::path& from,
                                              const std::filesystem::path& to) {
    using namespace FrontendCommon;
    namespace fs = std::filesystem;

    QWidget* const parent = MessageParent();
    const auto text = [](const fs::path& path) {
        return QString::fromStdString(Common::FS::PathToUTF8String(path));
    };
    bool rollback_failed = false;
    const auto stay = [parent, &rollback_failed](const QString& title, const QString& why) {
        if (rollback_failed) {
            QMessageBox::warning(parent, title,
                                 tr("The previous save directory is still in use, but its "
                                    "setting could not be restored. Check the save directory "
                                    "before playing after a restart."));
            return;
        }
        QMessageBox::warning(parent, title,
                             why + QStringLiteral("\n\n") +
                                 tr("The save data directory was not changed."));
    };
    const auto set = [this, &rollback_failed](const fs::path& path) {
        SaveTreeMark next;
        if (!next.Acquire(path) || !config.CommitSaveDirectory(path, &rollback_failed)) {
            return false;
        }
        SaveTreeMark::Active().Swap(next);
        return true;
    };
    const auto game_runs = [] { return QtCommon::system->IsPoweredOn(); };
    const auto other_runs = [] { return RunningMark::OfLichii().OtherRuns(); };
    const QString close_game =
        tr("Close the game first. It goes on saving in the old location.");
    const QString close_other = tr("Another Lichii is open. Close it first: it goes on saving in "
                                   "the old location.");

    if (game_runs()) {
        return stay(tr("Migrate Save Data"), close_game);
    }
    if (other_runs()) {
        return stay(tr("Migrate Save Data"), close_other);
    }
    // Publish first, then check for other instances. Startup registers first, then checks
    // for this mark, so it either blocks the change or stops before reading the old path.
    std::unique_ptr<RunningMark> pending;
    const auto begin = [&] {
        // Apply can change the folder twice before this dialog closes.
        if (!migration) {
            pending = std::make_unique<RunningMark>(RunningMark::MigrationName,
                                                    RunningMark::Kind::Migration);
        }
        const auto& mark = migration ? migration : pending;
        return game_runs() ? close_game
                           : (!mark->Registered() || other_runs()) ? close_other : QString{};
    };
    const auto use = [&] {
        const auto busy = begin();
        if (!busy.isEmpty()) {
            stay(tr("Save Data Directory"), busy);
        } else if (!set(to)) {
            stay(tr("Save Data Directory"),
                 tr("Could not save the new directory setting. Check the folder and settings "
                    "file permissions.\n%1").arg(text(to)));
        } else if (pending) {
            migration = std::move(pending);
        }
    };
    std::error_code ec;
    if (!fs::is_directory(to, ec)) {
        return stay(tr("Save Data Directory"),
                    tr("This folder does not exist or cannot be opened:\n%1").arg(text(to)));
    }

    // A reload may have selected a tree that was busy. Register it before
    // inspecting or copying saves, even if the previous registration still exists.
    if (!SaveTreeMark::Active().Acquire(from) && fs::is_directory(from, ec)) {
        return stay(tr("Migrate Save Data"),
                    tr("Could not lock the source. Close other windows using it "
                       "and check folder permissions."));
    }

    std::string error;
    switch (LookForSaves(from, error)) {
    case SavesFound::None:
        return use();
    case SavesFound::CannotCheck:
        if (!fs::is_directory(from, ec)) {
            const auto reply = QMessageBox::warning(
                parent, tr("Save Data Directory"),
                tr("The current save directory is unavailable:\n%1\n\n"
                   "Switch to this directory without copying any saves?\n%2\n\n"
                   "Games will use only the saves at the new location. Reconnecting the "
                   "old drive will not switch back automatically.")
                    .arg(text(from), text(to)),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (reply == QMessageBox::Yes) {
                use();
            }
            return;
        }
        return stay(tr("Migrate Save Data"),
                    tr("It could not be checked whether there is save data in the old location. If "
                       "it is on another drive, connect that drive.") +
                        QStringLiteral("\n\n") + QString::fromStdString(error));
    case SavesFound::Some:
        break;
    }

    const QString places =
        tr("Close all other Lichii windows using either location first, including older "
           "versions and other profiles. They could keep saving to the original folders.") +
        QStringLiteral("\n\n") +
        tr("Old: %1\nNew: %2").arg(text(SaveFolder(from)), text(SaveFolder(to)));
    bool combine = false;
    switch (LookAtSaveTarget(from, to, error)) {
    case SaveTarget::Same:
        return use();
    case SaveTarget::InsideOld:
        return stay(tr("Migration Failed"), tr("The new location is inside the old save data."));
    case SaveTarget::CannotCheck:
        return stay(tr("Migration Failed"),
                    tr("It could not be checked whether there is save data in the new location.") +
                        QStringLiteral("\n\n") + QString::fromStdString(error));
    case SaveTarget::Free: {
        const auto reply = QMessageBox::question(
            parent, tr("Migrate Save Data"),
            tr("Would you like to copy your save data to the new location?\n\n"
               "If not, your games start without it there.") +
                QStringLiteral("\n\n") + places,
            QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel, QMessageBox::Yes);
        if (reply == QMessageBox::No) {
            return use();
        }
        if (reply != QMessageBox::Yes) {
            return;
        }
        break;
    }
    case SaveTarget::Filled: {
        QMessageBox box(QMessageBox::Question, tr("Migrate Save Data"),
                        tr("Save data exists in both the old and new locations. Neither will be "
                           "changed or deleted.\n\n"
                           "Combine: copy both to a new folder in the new location, and use that. "
                           "Where both have a save of the same game, the old location's is taken.\n"
                           "Use New: use the save data that is in the new location.") +
                            QStringLiteral("\n\n") + places,
                        QMessageBox::Cancel, parent);
        const auto* const both = box.addButton(tr("Combine"), QMessageBox::ActionRole);
        const auto* const theirs = box.addButton(tr("Use New"), QMessageBox::ActionRole);
        box.setDefaultButton(QMessageBox::Cancel);
        box.exec();
        if (box.clickedButton() == theirs) {
            return use();
        }
        if (box.clickedButton() != both) {
            return;
        }
        combine = true;
        break;
    }
    }

    std::optional<SaveTreeMark> destination;
    if (combine && !destination.emplace().BeginMove(to)) {
        destination.reset();
        return stay(tr("Migration Failed"),
                    tr("Could not lock the destination. Check for overlapping folders, "
                       "other windows using this location, or missing permissions."));
    }
    QProgressDialog progress(tr("Copying save data..."), tr("Cancel"), 0, 0, parent);
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setMinimumDuration(0);
    progress.show();

    QString in_use;
    const auto hook = [&](SaveStep step) {
        QCoreApplication::processEvents();
        if (step == SaveStep::PutInPlace) { // One can have been started during the copy
            in_use = begin();
            if (in_use.isEmpty() && !SaveTreeMark::Active().BeginMove(from)) {
                in_use = tr("Could not lock the source. Close other windows using it "
                            "and check folder permissions.");
            }
        }
        return in_use.isEmpty() && !progress.wasCanceled();
    };
    fs::path made;
    if (combine) {
        made = CombineSaves(from, to, hook, error);
    } else if (CopySaves(from, to, hook, error, &destination.emplace())) {
        made = to;
    }
    // Right after the last look at the old saves: no event is handled and nothing shown in between.
    const bool changed = !made.empty() &&
                         (combine ? set(made) : config.CommitSaveDirectory(made, &rollback_failed));
    if (changed && !combine) {
        SaveTreeMark::Active().Swap(*destination);
    }
    destination.reset();
    const bool restored = SaveTreeMark::Active().EndMove();
    if (!changed && !restored) {
        in_use = tr("Could not restore the save directory lock. Restart before playing.");
    }
    if (changed && pending) {
        migration = std::move(pending);
    }
    const bool cancelled = progress.wasCanceled();
    progress.close();

    if (!changed) {
        if (!in_use.isEmpty()) {
            stay(tr("Migration Failed"), in_use);
        } else if (!made.empty()) {
            stay(tr("Migration Failed"),
                 tr("The copy was verified, but the directory setting could not be saved. "
                    "The copy remains here:\n%1").arg(text(made)));
        } else if (!cancelled) {
            stay(tr("Migration Failed"),
                 tr("Failed to copy the save data.") + QStringLiteral("\n\n") +
                     QString::fromStdString(error));
        }
        return;
    }

    // The path is already committed. Wait for the settings window to close before
    // showing the notice, in case the user changes the directory again with Apply.
    if (!restored) {
        QMessageBox::warning(parent, tr("Save Data Directory"),
                             tr("The copy was saved, but its directory lock could not be "
                                "restored. Restart before playing."));
        return;
    }
    QWidget* const main_window = window()->parentWidget();
    connect(
        this, &QObject::destroyed, main_window,
        [main_window, from, made] { TellSavesMoved(main_window, from, made); },
        Qt::QueuedConnection);
}

void ConfigureFilesystem::ResetMetadata() {
    QtCommon::Game::ResetMetadata();
}

void ConfigureFilesystem::UpdateEnabledControls() {
    ui->gamecard_current_game->setEnabled(ui->gamecard_inserted->isChecked());
    ui->gamecard_path_edit->setEnabled(ui->gamecard_inserted->isChecked() &&
                                       !ui->gamecard_current_game->isChecked());
    ui->gamecard_path_button->setEnabled(ui->gamecard_inserted->isChecked() &&
                                         !ui->gamecard_current_game->isChecked());
}

void ConfigureFilesystem::RetranslateUI() {
    ui->retranslateUi(this);
}
