// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"

TEST_CASE("GPU buffer remaps stay inside the logical mapping", "[nvdrv][gpu]") {
    using Service::Nvidia::Devices::Nx2RangeInside;
    constexpr u64 logical_size = 0x1001;
    constexpr u64 page_size = 0x1000;

    // The initial map reserves two pages, followed immediately by a neighboring mapping.
    // Mapping both pages again from page two would replace the neighbor.
    CHECK_FALSE(Nx2RangeInside(page_size, 2 * page_size, 0, logical_size));
    CHECK_FALSE(Nx2RangeInside(page_size, page_size, 0, logical_size));
    CHECK(Nx2RangeInside(page_size, 1, 0, logical_size));
    CHECK(Nx2RangeInside(0, logical_size, 0, logical_size));
    CHECK(Nx2RangeInside(logical_size, 0, 0, logical_size));
    CHECK_FALSE(Nx2RangeInside(logical_size, 1, 0, logical_size));
    CHECK_FALSE(Nx2RangeInside(logical_size + 1, 0, 0, logical_size));
    CHECK_FALSE(Nx2RangeInside(page_size, (std::numeric_limits<u64>::max)(), 0, logical_size));
    CHECK_FALSE(Nx2RangeInside((std::numeric_limits<u64>::max)(), 1, 0, logical_size));
}
