// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

class QImage;
class QString;
class QWidget;

namespace Screenshot {

[[nodiscard]] QString Save(const QString& path, const QImage& image);
void Flash(QWidget* area);
void PlayShutter();

} // namespace Screenshot
