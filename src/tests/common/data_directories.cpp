// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"

using namespace Common::FS;

TEST_CASE("Headchii keeps its data apart from upstream profiles", "[fs]") {
    const auto& data = GetEdenPath(EdenPath::EdenDir);
    if (data.filename() == "user") {
        SKIP("portable user directory in use");
    }
    CHECK(data.filename() == "headchii");
    CHECK(GetEdenPath(EdenPath::ConfigDir).filename() ==
          (GetEdenPath(EdenPath::ConfigDir).parent_path() == data ? "config" : "headchii"));
    CHECK(GetEdenPath(EdenPath::CacheDir).filename() ==
          (GetEdenPath(EdenPath::CacheDir).parent_path() == data ? "cache" : "headchii"));
    CHECK(GetLegacyPath(LegacyEdenDir).filename() == "eden");
    CHECK(GetLegacyPath(LegacyEdenDir).parent_path() == data.parent_path());
}
