// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QStringList>

namespace Lsfg4 {

QStringList SteamRoots();
QStringList FindSteamModels(const QStringList& roots);

} // namespace Lsfg4
