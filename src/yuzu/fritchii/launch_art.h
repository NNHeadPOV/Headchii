// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QPainter>
#include <QPainterPath>
#include <QPixmapCache>
#include <QWidget>
#include "common/fs/path_util.h"
#include "common/common_types.h"
#include "yuzu/fritchii/fritchii_ui.h"

namespace FritchiiUi::Launch {

inline bool Modern() {
    static const bool enabled = Enabled() && qEnvironmentVariableIntValue("HEADCHII_CLASSIC_HOME") != 1;
    return enabled;
}

inline QColor Accent() { return QColor(0x5b, 0x9b, 0xff); }
inline QColor Ink() { return QColor(0x0b, 0x0e, 0x15); }

inline QFont Font(int pixels, QFont::Weight weight = QFont::Medium) {
    QFont font = QApplication::font();
    font.setPixelSize(pixels);
    font.setWeight(weight);
    return font;
}

// Only local, user-provided images. Bound decoding even for full-resolution landscape art.
inline QPixmap ReadImage(const QString& file, int limit) {
    const QFileInfo info(file);
    if (!info.isFile() || info.size() > 32 * 1024 * 1024)
        return {};
    const QString key = QStringLiteral("Headchii/%1/%2/%3").arg(file).arg(limit)
                            .arg(info.lastModified().toMSecsSinceEpoch());
    QPixmap cached;
    if (QPixmapCache::find(key, &cached))
        return cached;
    QImageReader reader(file);
    reader.setAutoTransform(true);
    const QSize size = reader.size();
    if (!size.isValid() || size.isEmpty() || qint64(size.width()) * size.height() > 64000000)
        return {};
    if (size.width() > limit || size.height() > limit)
        reader.setScaledSize(size.scaled(limit, limit, Qt::KeepAspectRatio));
    auto pixmap = QPixmap::fromImage(reader.read());
    if (!pixmap.isNull())
        QPixmapCache::insert(key, pixmap);
    return pixmap;
}

inline QPixmap Artwork(u64 id, bool banner) {
    if (!id)
        return {};
    const auto root = QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::EdenDir));
    const QString stem = QDir(root).filePath(banner ? QStringLiteral("artwork/hero/") :
                                                    QStringLiteral("artwork/")) +
                         QString::number(id, 16).rightJustified(16, u'0').toUpper();
    for (const auto* suffix : {".custom.jpg", ".custom.png", ".png", ".jpg", ".webp"}) {
        auto picture = ReadImage(stem + QLatin1String(suffix), banner ? 2048 : 512);
        if (!picture.isNull())
            return picture;
    }
    return {};
}

inline void Cover(QPainter& p, const QRectF& area, const QPixmap& image, int radius) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    QPainterPath clip;
    clip.addRoundedRect(area, radius, radius);
    p.setClipPath(clip, Qt::IntersectClip);
    p.fillRect(area, QColor(25, 34, 50));
    if (!image.isNull()) {
        const QSizeF size = QSizeF(image.size()).scaled(area.size(), Qt::KeepAspectRatio);
        p.drawPixmap(QRectF(area.center() - QPointF(size.width()/2, size.height()/2),size),
                     image, image.rect());
    }
    p.restore();
}

// Crop from the center; fade into the library instead of stretching the banner.
inline void Backdrop(QPainter& p, const QRect& bounds, const QPixmap& image, bool loading) {
    p.fillRect(bounds, Ink());
    if (!image.isNull()) {
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        const QSizeF source = QSizeF(bounds.size()).scaled(image.size(), Qt::KeepAspectRatio);
        p.drawPixmap(QRectF(bounds), image,
                     QRectF(QPointF((image.width()-source.width())/2,
                                    (image.height()-source.height())/2), source));
    }
    QLinearGradient shade(bounds.topLeft(), bounds.topRight());
    shade.setColorAt(0, Ink());
    shade.setColorAt(.32, QColor(11,14,21,225));
    shade.setColorAt(.8, QColor(10,15,26,loading ? 160 : 38));
    shade.setColorAt(1, QColor(10,15,26, loading ? 178 : 54));
    p.fillRect(bounds, shade);
    QRadialGradient glow(QPointF(bounds.width()*.77, bounds.height()*.29),bounds.width()*.72);
    glow.setColorAt(0, QColor(82,147,253,image.isNull() ? 96 : 18));
    glow.setColorAt(1, Qt::transparent);
    p.fillRect(bounds,glow);
    QLinearGradient edge(bounds.topLeft(),bounds.bottomLeft());
    edge.setColorAt(0, QColor(7,11,19,156));
    edge.setColorAt(.32, Qt::transparent);
    edge.setColorAt(.57, Qt::transparent);
    edge.setColorAt(1, Ink());
    p.fillRect(bounds,edge);
}
} // namespace FritchiiUi::Launch

