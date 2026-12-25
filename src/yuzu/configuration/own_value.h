// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/settings.h"

namespace ConfigurationShared {

/// Saves what a settings page shows. A game that uses the global value has none of its own to
/// save, and the page may not even be able to show the global one, for example when the device
/// is unplugged.
template <typename Setting, typename Value>
void SaveOwnValue(Setting& setting, const Value& value) {
    if (Settings::IsConfiguringGlobal() || !setting.UsingGlobal()) {
        setting.SetValue(value);
    }
}

} // namespace ConfigurationShared
