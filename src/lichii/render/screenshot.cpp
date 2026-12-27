// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/render/screenshot.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QImageWriter>
#include <QSaveFile>
#include <QStorageInfo>

namespace Screenshot {

QString Save(const QString& path, const QImage& image) {
    const QDir folder = QFileInfo(path).dir();
    if (!folder.exists() && !folder.mkpath(QStringLiteral("."))) {
        return QCoreApplication::translate("Screenshot", "Could not create the screenshot folder.");
    }
    QSaveFile file(path);
    QImageWriter writer(&file, "png");
    if (file.open(QIODevice::WriteOnly) && writer.write(image) && file.commit()) {
        return {};
    }
    const QStorageInfo storage(folder);
    if (storage.isReady() && storage.bytesAvailable() == 0) {
        return QCoreApplication::translate("Screenshot", "The disk is full.");
    }
    if (file.error() != QFileDevice::NoError) {
        return file.errorString();
    }
    return QCoreApplication::translate("Screenshot", "Could not write the PNG file.");
}

} // namespace Screenshot
