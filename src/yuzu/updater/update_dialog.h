// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDialog>
#include <QString>

namespace Ui {
class UpdateDialog;
}

class UpdateDialog : public QDialog {
    Q_OBJECT

public:
    static constexpr int SkipVersion = 2;

    explicit UpdateDialog(const QString& version_text, const QString& release_url,
                          QWidget* parent = nullptr);
    ~UpdateDialog();

private:
    void OpenReleasePage();

    Ui::UpdateDialog* ui;
    QString m_release_url;
};
