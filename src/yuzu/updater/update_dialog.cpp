// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QDesktopServices>
#include <QPushButton>
#include <QUrl>
#include "frontend_common/update_checker.h"
#include "ui_update_dialog.h"
#include "update_dialog.h"

UpdateDialog::UpdateDialog(const QString& version_text, const QString& release_url, QWidget* parent)
    : QDialog(parent), ui(new Ui::UpdateDialog), m_release_url(release_url) {
    ui->setupUi(this);

    ui->message->setText(tr("Headchii %1 is available").arg(version_text));

    auto* open_button = ui->buttonBox->button(QDialogButtonBox::Open);
    open_button->setText(tr("Open Release Page"));
    open_button->setDefault(true);
    connect(open_button, &QPushButton::clicked, this, &UpdateDialog::OpenReleasePage);

    auto* skip_button =
        ui->buttonBox->addButton(tr("Skip This Version"), QDialogButtonBox::ActionRole);
    connect(skip_button, &QPushButton::clicked, this, [this] { done(SkipVersion); });

    adjustSize();
}

UpdateDialog::~UpdateDialog() {
    delete ui;
}

void UpdateDialog::OpenReleasePage() {
    if (UpdateChecker::IsValidReleaseUrl(m_release_url.toStdString())) {
        QDesktopServices::openUrl(QUrl{m_release_url});
    }
    accept();
}
