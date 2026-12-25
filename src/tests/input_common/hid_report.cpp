// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "input_common/helpers/hid_report.h"

using InputCommon::IsReportWritten;
using InputCommon::WriteReportPair;

namespace {

// Two 4-byte mode commands, as for the grips of a Steam Controller (2026)
constexpr std::array<u8, 8> Modes{0x86, 2, 0, 1, 0x86, 2, 1, 1};

/// Sends Modes to a device that answers the two writes with `left` and `right`.
bool Send(int left, int right) {
    std::vector<std::vector<u8>> sent;
    const bool written = WriteReportPair(Modes, [&](const u8* data, std::size_t size) {
        sent.emplace_back(data, data + size);
        return sent.size() == 1 ? left : right;
    });
    // Both commands go out whatever the first one returned.
    REQUIRE(sent.size() == 2);
    CHECK(sent[0] == std::vector<u8>(Modes.begin(), Modes.begin() + 4));
    CHECK(sent[1] == std::vector<u8>(Modes.begin() + 4, Modes.end()));
    return written;
}

} // namespace

TEST_CASE("A HID report counts as written with and without padding", "[input_common][hid]") {
    CHECK(IsReportWritten(4, 4));
    CHECK(IsReportWritten(64, 4)); // Windows: padded to the device's longest report
    CHECK(IsReportWritten(64, 64));
    CHECK_FALSE(IsReportWritten(3, 4));
    CHECK_FALSE(IsReportWritten(63, 64));
    CHECK_FALSE(IsReportWritten(0, 4));
    CHECK_FALSE(IsReportWritten(-1, 4));
}

TEST_CASE("Both grips have to take their mode command", "[input_common][hid]") {
    CHECK(Send(4, 4));
    CHECK(Send(64, 64));
    CHECK_FALSE(Send(3, 64));
    CHECK_FALSE(Send(64, 3));
    CHECK_FALSE(Send(-1, 64));
    CHECK_FALSE(Send(64, -1));
}
