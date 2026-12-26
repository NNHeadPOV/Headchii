// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <QWidget>

class QLineEdit;
class Config;

namespace FrontendCommon {
class RunningMark;
}

namespace Ui {
class ConfigureFilesystem;
}

class ConfigureFilesystem : public QWidget {
    Q_OBJECT

public:
    explicit ConfigureFilesystem(Config& config, QWidget* parent = nullptr);
    ~ConfigureFilesystem() override;

    void ApplyConfiguration();

private:
    void changeEvent(QEvent* event) override;

    void RetranslateUI();
    void SetConfiguration();

    enum class DirectoryTarget {
        NAND,
        SD,
        Save,
        Gamecard,
        Dump,
        Load,
    };

    void SetDirectory(DirectoryTarget target, QLineEdit* edit);
    void SetSaveDirectory();
    /// Uses the save data directory that the page shows, however it was entered.
    void ApplySaveDirectory();
    /// Uses the save data directory `to`, and offers to bring the saves along before that.
    void ChangeSaveDirectory(const std::filesystem::path& from, const std::filesystem::path& to);
    [[nodiscard]] QWidget* MessageParent() const;
    void ResetMetadata();
    void UpdateEnabledControls();

    Config& config;
    std::unique_ptr<Ui::ConfigureFilesystem> ui;
    // The settings dialog outlives MainWindow's SaveAllValues, including Apply then Cancel.
    std::unique_ptr<FrontendCommon::RunningMark> migration;
};
