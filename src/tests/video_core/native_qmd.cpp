// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/native_qmd.h"
#include "video_core/native_qmd_trace.h"

using Tegra::NativeQmdScheduler;
using Address = NativeQmdScheduler::Address;
using Descriptor = NativeQmdScheduler::Descriptor;
using Word = NativeQmdScheduler::Word;

namespace {

constexpr Word Enable = 1U << 23;
constexpr Word OneWord = 1U << 30;
constexpr Word Reduction = 1U << 26;

struct Released {
    Address address;
    Word payload;
    Word flags;
    bool operator==(const Released&) const = default;
};

struct Launch {
    std::string_view error;
    std::vector<Released> released;
};

Descriptor MakeQmd() {
    Descriptor qmd{};
    qmd[18] = 0x30;
    return qmd;
}

void SetRelease(Descriptor& qmd, Word base, Word address, Word flags, Word payload) {
    qmd[base] = address;
    qmd[base + 1] = flags;
    qmd[base + 2] = payload;
}

Launch Schedule(NativeQmdScheduler& scheduler, Address address, const std::map<Address, Descriptor>& memory) {
    Launch launch;
    launch.error = scheduler.Signal(
        address, 3,
        [&](Address qmd_address, Descriptor& descriptor) {
            const auto it = memory.find(qmd_address);
            if (it == memory.end()) return false;
            descriptor = it->second;
            return true;
        },
        [&](Address destination, Word payload, Word flags) {
            launch.released.push_back({destination, payload, flags});
            return true;
        });
    return launch;
}

} // Anonymous namespace

TEST_CASE("An undecodable QMD release slot keeps the other releases and the dependent QMD",
          "[video_core][native_qmd]") {
    // Orbitals: both channels wait on 0x1b18871010, released by slot 0 of this QMD.
    constexpr Address first = 0x1b19635400;
    constexpr Address second = 0x1b19635500;
    auto qmd = MakeQmd();
    SetRelease(qmd, 24, 0x18871010, 0x4088001b, 6);
    SetRelease(qmd, 52, 0x18871020, Enable | OneWord | (1U << 29) | 0x1b, 7);
    qmd[15] = Word(second >> 8);
    qmd[16] = 1 | (1U << 1);
    auto dependent = MakeQmd();
    SetRelease(dependent, 24, 0x18871030, Enable | OneWord | 0x1b, 8);

    NativeQmdScheduler scheduler;
    const auto launch = Schedule(scheduler, first, {{first, qmd}, {second, dependent}});
    REQUIRE(launch.error == "unsupported QMD release format");
    REQUIRE(launch.released == std::vector<Released>{
                                   {0x1b18871010, 6, 0x4088001b},
                                   {0x1b18871030, 8, Enable | OneWord | 0x1b},
                               });
}

TEST_CASE("Timestamped, reduction, signed and interrupting QMD releases are performed",
          "[video_core][native_qmd]") {
    constexpr Address address = 0x20000;
    constexpr Word four_words = Enable;
    constexpr Word increment = Enable | OneWord | Reduction | (3U << 20);
    constexpr Word signed_max_trap = Enable | OneWord | Reduction | (1U << 24) | (2U << 20) | (1U << 27);
    auto qmd = MakeQmd();
    SetRelease(qmd, 24, 0x1000, four_words, 1);
    SetRelease(qmd, 28, 0x1010, increment, 2);
    SetRelease(qmd, 52, 0x1020, signed_max_trap, 3);

    NativeQmdScheduler scheduler;
    const auto launch = Schedule(scheduler, address, {{address, qmd}});
    REQUIRE(launch.error.empty());
    REQUIRE(launch.released == std::vector<Released>{
                                   {0x1000, 1, four_words},
                                   {0x1010, 2, increment},
                                   {0x1020, 3, signed_max_trap},
                               });
}

TEST_CASE("Skipped QMD release slots are reported with their raw words", "[video_core][native_qmd]") {
    constexpr Address address = 0x30000;
    constexpr Word two_words = Enable | (2U << 30);
    constexpr Word reserved_size = Enable | (3U << 30);
    constexpr Word timestamped_reduction = Enable | Reduction;
    auto qmd = MakeQmd();
    SetRelease(qmd, 24, 0x2000, two_words, 1);
    SetRelease(qmd, 28, 0x2010, reserved_size, 2);
    SetRelease(qmd, 52, 0x2020, timestamped_reduction, 3);

    NativeQmdScheduler scheduler;
    std::vector<std::array<Word, 6>> skipped;
    scheduler.skipped_release = [&](Address qmd_address, std::size_t slot, std::span<const Word, 4> words) {
        skipped.push_back({Word(qmd_address), Word(slot), words[0], words[1], words[2], words[3]});
    };
    const auto launch = Schedule(scheduler, address, {{address, qmd}});
    REQUIRE(launch.error == "unsupported QMD release format");
    REQUIRE(launch.released.empty());
    REQUIRE(skipped == std::vector<std::array<Word, 6>>{
                           {Word(address), 0, 0x2000, two_words, 1, 0},
                           {Word(address), 1, 0x2010, reserved_size, 2, 0},
                           {Word(address), 2, 0x2020, timestamped_reduction, 3, 0},
                       });
}

TEST_CASE("Semaphore reductions follow the documented ops", "[video_core][native_qmd]") {
    using Tegra::ReduceSemaphore;
    REQUIRE(ReduceSemaphore(0, false, 5, 3) == 8);
    REQUIRE(ReduceSemaphore(1, false, 0xffffffff, 1) == 1);
    REQUIRE(ReduceSemaphore(1, true, 0xffffffff, 1) == 0xffffffff);
    REQUIRE(ReduceSemaphore(2, false, 0xffffffff, 1) == 0xffffffff);
    REQUIRE(ReduceSemaphore(2, true, 0xffffffff, 1) == 1);
    REQUIRE(ReduceSemaphore(3, false, 4, 5) == 5);
    REQUIRE(ReduceSemaphore(3, false, 5, 5) == 0);
    REQUIRE(ReduceSemaphore(4, false, 3, 5) == 2);
    REQUIRE(ReduceSemaphore(4, false, 0, 5) == 5);
    REQUIRE(ReduceSemaphore(4, false, 7, 5) == 5);
    REQUIRE(ReduceSemaphore(5, false, 0b1100, 0b1010) == 0b1000);
    REQUIRE(ReduceSemaphore(6, false, 0b1100, 0b1010) == 0b1110);
    REQUIRE(ReduceSemaphore(7, false, 0b1100, 0b1010) == 0b0110);
}

TEST_CASE("QMD trace modes preserve the legacy row and expected translation count",
          "[video_core][native_qmd]") {
    using namespace VideoCommon::QmdTrace;

    // Run in separate processes with EDEN_NATIVE_DRAW_DIAGNOSTICS absent and set.
    const bool enabled = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr;
    std::vector<std::string> expected_rows{"event,asid,gpu,cpu,type,value,flags"};
    for (const int mode : {0, 1, 2}) {
        for (const u32 event : {1U, 7U, 8U, 9U}) {
            for (const u64 device : {u64{0}, u64{0x800003000}}) {
                CAPTURE(mode, event, device, enabled);
                unsigned calls = 0;
                unsigned writes = 0;
                const auto result = TraceAddress(
                    mode, {event, 65537, 0x100002000, 0xa, 0x200003000, 0x80000f},
                    [&](u64 gpu) {
                        REQUIRE(gpu == 0x100002000);
                        ++calls;
                        return device;
                    },
                    [&](const Row& row) {
                        ++writes;
                        WriteRow(row);
                    });
                REQUIRE(calls == (mode == 0 || enabled ? 1U : 0U));
                REQUIRE(writes == calls);
                if (mode == 2) {
                    REQUIRE_FALSE(result.mismatch);
                    REQUIRE(result.lookups == (enabled ? 1U : 0U));
                    REQUIRE(result.rows == (enabled ? 1U : 0U));
                }
                if (enabled) {
                    expected_rows.push_back(std::to_string(event) + ",65537,100002000," +
                                            (device == 0 ? "0" : "800003000") +
                                            ",a,200003000,80000f");
                }
            }
        }
    }
    if (enabled) {
        VideoCommon::TraceNativeQuery(4, 0, 0, 0, 0, 0, 0); // The legacy event flushes the CSV.
        expected_rows.emplace_back("4,0,0,0,0,0,0");
        std::ifstream csv{"native-query-trace.csv"};
        REQUIRE(csv.is_open());
        std::vector<std::string> rows;
        for (std::string row; std::getline(csv, row);) {
            rows.push_back(row);
        }
        REQUIRE(rows == expected_rows);
    }
}

TEST_CASE("QMD trace check rejects lookup and row faults", "[video_core][native_qmd]") {
    using namespace VideoCommon::QmdTrace;

    constexpr Request request{7, 13, 0x2000, 3, 0x700000004, 5};
    constexpr Row expected{request, 0x3000};
    const auto reject = [&](bool legacy_enabled, const auto& candidate, unsigned lookups,
                            unsigned rows) {
        unsigned memory_calls = 0;
        unsigned writes = 0;
        const auto result = CheckTranslated(
            request, legacy_enabled,
            [&](u64) {
                ++memory_calls;
                return expected.cpu;
            },
            [&](const Row&) { ++writes; }, candidate);
        REQUIRE(result.mismatch);
        REQUIRE(result.lookups == lookups);
        REQUIRE(result.rows == rows);
        REQUIRE(memory_calls == (lookups > 0 ? 1U : 0U));
        REQUIRE(writes == 0);
    };

    const auto skip = [](const Request&, const auto&, const auto&) {};
    const auto emit = [](const Request& input, const auto& resolve, const auto& write) {
        write(Row{input, resolve(input.gpu)});
    };
    reject(true, skip, 0, 0);
    reject(false, emit, 1, 1);
    reject(true, [&](const Request&, const auto&, const auto& write) { write(expected); }, 0, 1);
    reject(true, [](const Request& input, const auto& resolve, const auto& write) {
        resolve(input.gpu);
        write(Row{input, resolve(input.gpu)});
    }, 2, 1);
    reject(true, [](const Request& input, const auto& resolve, const auto& write) {
        write(Row{input, resolve(input.gpu + 1)});
    }, 1, 1);
    reject(true, [](const Request& input, const auto& resolve, const auto&) {
        resolve(input.gpu);
    }, 1, 0);
    reject(true, [](const Request& input, const auto& resolve, const auto& write) {
        const Row row{input, resolve(input.gpu)};
        write(row);
        write(row);
    }, 1, 2);

    std::array<Row, 7> bad_rows;
    bad_rows.fill(expected);
    ++bad_rows[0].request.event;
    ++bad_rows[1].request.asid;
    ++bad_rows[2].request.gpu;
    ++bad_rows[3].request.type;
    ++bad_rows[4].request.value;
    ++bad_rows[5].request.flags;
    ++bad_rows[6].cpu;
    for (const auto& row : bad_rows) {
        reject(true, [&](const Request& input, const auto& resolve, const auto& write) {
            resolve(input.gpu);
            write(row);
        }, 1, 1);
    }
}

TEST_CASE("A QMD release uses the descriptor at execution, including an immediate launch",
          "[video_core][native_qmd]") {
    for (const Word dependencies : {0U, 1U}) {
        NativeQmdScheduler scheduler;
        NativeQmdScheduler::StateTable table;
        scheduler.table = &table;
        constexpr Address address = 0x40000;
        unsigned reads = 0;
        std::vector<Released> releases;
        const auto read = [&](Address, Descriptor& qmd) {
            qmd = MakeQmd();
            qmd[4] = dependencies << 14;
            // Model a CPU write between the dependency load and the execution read.
            ++reads;
            SetRelease(qmd, 24, 0x2800, Enable | OneWord, reads == 1 ? 5 : 11);
            return true;
        };
        const auto release = [&](Address destination, Word payload, Word flags) {
            releases.push_back({destination, payload, flags});
            return true;
        };
        REQUIRE(scheduler.Signal(address, 3, read, release).empty());
        if (dependencies != 0) {
            REQUIRE(reads == 1);
            REQUIRE(releases.empty());
            REQUIRE(scheduler.Signal(address, 7, read, release).empty());
        }
        REQUIRE(reads == 2);
        REQUIRE(releases == std::vector<Released>{{0x2800, 11, Enable | OneWord}});
    }
}
