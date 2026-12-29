// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QCoreApplication>
#include <QWidget>
#include "common/settings_enums.h"

class QAbstractButton;
namespace Spotlight {
class SettingsPage;
}
namespace GraphicsPanel {
class Notice;
}

class Lsfg4Panel final : public QWidget {
    Q_DECLARE_TR_FUNCTIONS(Lsfg4Panel)

public:
    explicit Lsfg4Panel(QWidget* parent);
    void SetRequirements(Settings::FrameGenType type, Settings::RendererBackend backend,
                         Settings::HdrMode hdr, bool locked);
    static void OpenDialog(QWidget* parent);
    static void AddToSettings(Spotlight::SettingsPage* page, int category, QWidget* graphics,
                              bool locked);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void Scan();
    bool ImportInProgress() const;
    void WaitForImport();
    void Import(const QString& path);

    GraphicsPanel::Notice* status;
    GraphicsPanel::Notice* import_error;
    GraphicsPanel::Notice* requirements;
    QAbstractButton* steam;
    QAbstractButton* browse;
    QString destination;
    QString steam_path;
    Settings::FrameGenType selected = Settings::FrameGenType::Lsfg4;
    bool scanning = false;
    bool rescan = false;
    bool locked = false;
    bool identical = false;
};
