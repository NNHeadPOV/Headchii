// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>

#include "common/common_types.h"

namespace InputCommon {

/// Whether a HID write of `size` bytes went out, from what SDL_hid_write returned. Windows wants
/// every report as long as the device's longest one, so SDL pads a shorter one and counts the
/// padding too: more than `size` is a success. Less, or a negative number, is not.
///
/// After zortos293/Lichii#1965 (commit c87d157a6).
[[nodiscard]] constexpr bool IsReportWritten(int written, std::size_t size) {
    return written >= 0 && static_cast<std::size_t>(written) >= size;
}

/// Writes the two equally long reports in `reports`, one for each grip, with `write(data, size)`.
/// The second is also sent when the first fails, so that a stop reaches the grip that listens.
template <typename Write>
[[nodiscard]] constexpr bool WriteReportPair(std::span<const u8> reports, Write&& write) {
    const std::size_t size = reports.size() / 2;
    const bool first = IsReportWritten(write(reports.data(), size), size);
    const bool second = IsReportWritten(write(reports.data() + size, size), size);
    return first && second;
}

} // namespace InputCommon
