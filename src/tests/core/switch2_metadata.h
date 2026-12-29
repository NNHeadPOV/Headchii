// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"

// ProgramMetadata::GetDefault's values in an NPDM of the Switch 2 layout: its ACID at 0x100, 0x100
// bytes longer than Switch 1's, and its ACI0 at 0x500.
inline FileSys::ProgramMetadata Switch2Metadata() {
    std::vector<u8> bytes(0x580);
    const auto put = [&](size_t offset, u32 value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    std::memcpy(bytes.data(), "META", 4);
    bytes[0xC] = 0x7; // 64-bit, 39-bit address space
    bytes[0xE] = 0x2c;
    put(0x1C, 0x100000);
    put(0x70, 0x500);
    put(0x74, 0x64);
    put(0x78, 0x100);
    put(0x7C, 0x400);
    std::memcpy(bytes.data() + 0x400, "ACID", 4);
    put(0x420, 0x340);
    put(0x424, 0x2C);
    std::memcpy(bytes.data() + 0x500, "ACI0", 4);
    put(0x520, 0x40);
    put(0x524, 0x1C);
    put(0x530, 0x60);
    put(0x534, 4);
    put(0x560, 0x30043F7);
    FileSys::ProgramMetadata metadata;
    REQUIRE(metadata.Load(std::make_shared<FileSys::VectorVfsFile>(std::move(bytes),
                                                                   "main.npdm")) ==
            Loader::ResultStatus::Success);
    REQUIRE(metadata.IsSwitch2());
    return metadata;
}
