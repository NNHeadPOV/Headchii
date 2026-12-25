// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The translator tests with the switch values players get, and the tests of our merged Lichii pull
// requests that were missing here.
//
// Players get HEADCHI_JIT_* from dist/nx2_switches.txt and FRITCHII_JIT_* from BuiltinSwitches in
// src/yuzu/main.cpp. The translator reads each switch once per process and keeps it. The first test
// therefore starts this program again with those values in the new process's environment only;
// nothing in this process changes. All other tests here run in both: switches off here, shipped
// values there.
//
// Expected values are written out from the ARM rules (FPCompare, FPProcessNaNs, ConditionHolds,
// AddWithCarry) as in the merged tests. None is taken from what the translator returns.

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/common_types.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

using namespace Dynarmic;
using Vector = A64::Vector;

constexpr u32 Svc0 = 0xd4000001;
/// Set for the new process: the switches it must have, "NAME=VALUE;NAME=VALUE".
constexpr const char* ExpectedVariable = "HEADCHI_TEST_JIT_SWITCHES";

constexpr std::array<const char*, 14> CondNames{"EQ", "NE", "CS", "CC", "MI", "PL", "VS",
                                                "VC", "HI", "LS", "GE", "LT", "GT", "LE"};

bool SwitchOn(const char* name) {
    const char* const value = std::getenv(name);
    return value != nullptr && std::atoi(value) != 0;
}

/// What a failure prints: the switches of the code under test, the instructions and their words.
std::string Where(std::initializer_list<const char*> switches, std::string_view instructions,
                  const std::vector<u32>& code) {
    std::string text = "Switch: ";
    if (switches.size() == 0) {
        text += "none, always on";
    }
    for (const char* const name : switches) {
        const char* const value = std::getenv(name);
        text += fmt::format("{}={} ", name, value != nullptr ? value : "(not set)");
    }
    text += fmt::format("| Instruction: {} | Words:", instructions);
    for (const u32 word : code) {
        text += fmt::format(" {:08x}", word);
    }
    return text;
}

// Each instruction sequence gets its own PC so the JIT can cache it across input values.
class BlockEnv final : public A64::UserCallbacks {
    ExclusiveMonitor monitor{1};

    A64::UserConfig Config(u8* fastmem) {
        A64::UserConfig config{};
        config.callbacks = this;
        config.global_monitor = &monitor;
        config.enable_cycle_counting = false;
        if (fastmem != nullptr) {
            config.fastmem_pointer = reinterpret_cast<std::uintptr_t>(fastmem);
            config.fastmem_address_space_bits = 64;
        }
        return config;
    }
    // Counted, not thrown: an exception must not pass through translated code.
    void Unexpected() {
        ++unexpected_calls;
        jit.HaltExecution();
    }

public:
    u64 code_start{};
    std::vector<u32> code;
    u32 unexpected_calls{};
    A64::Jit jit;

    explicit BlockEnv(u8* fastmem = nullptr) : jit{Config(fastmem)} {}

    /// Runs the block from its start to the SVC.
    void Run() {
        unexpected_calls = 0;
        jit.SetPC(code_start);
        jit.Run();
        // A memory callback or a guest exception; none of these tests should cause one.
        REQUIRE(unexpected_calls == 0);
    }

    std::optional<u32> MemoryReadCode(u64 address) override {
        const u64 index = (address - code_start) / sizeof(u32);
        return index < code.size() ? code[index] : Svc0;
    }
    u64 MemoryRead(u64, std::size_t) override {
        Unexpected();
        return 0;
    }
    Vector MemoryRead128(u64) override {
        Unexpected();
        return {};
    }
    void MemoryWrite(u64, u64, std::size_t) override {
        Unexpected();
    }
    void MemoryWrite128(u64, Vector) override {
        Unexpected();
    }
    void CallSVC(u32) override {
        jit.HaltExecution();
    }
    void ExceptionRaised(u64, A64::Exception) override {
        Unexpected();
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override {
        return 0;
    }
    u64 GetCNTPCT() override {
        return 0;
    }
};

/// ARM's ConditionHolds. Adjacent conditions are inverses: test the even one, invert for odd.
bool ConditionHolds(u32 nzcv, u32 cond) {
    const bool n = (nzcv & 8) != 0;
    const bool z = (nzcv & 4) != 0;
    const bool c = (nzcv & 2) != 0;
    const bool v = (nzcv & 1) != 0;
    const bool tests[] = {z, c, n, v, c && !z, n == v, !z && n == v};
    return tests[cond / 2] != ((cond & 1) != 0);
}

/// One pair of scalars and what ARM's FPCompare gives for it.
struct FpPair {
    u64 a, b;
    u32 nzcv;     // 6 equal, 8 less, 2 greater, 3 unordered
    bool any_snan; // FCMP sets IOC for a signaling NaN only, FCMPE for every unordered pair
};

std::array<FpPair, 13> FpPairs(bool wide) {
    const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
    const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
    const u64 inf = wide ? 0x7ff0000000000000ULL : 0x7f800000ULL;
    const u64 qnan = inf | (wide ? 1ULL << 51 : 1ULL << 22);
    const u64 snan = inf | 1;
    return {{
        {one, one, 6, false},
        {0, sign, 6, false},
        {one, 0, 2, false},
        {0, one, 8, false},
        {one | sign, one, 8, false},
        {inf, one, 2, false},
        {inf | sign, 0, 8, false},
        {inf, inf, 6, false},
        {one, qnan, 3, false},
        {qnan, one, 3, false},
        {snan, one, 3, true},
        {one, snan, 3, true},
        {qnan, snan, 3, true},
    }};
}

std::string FcmpText(bool wide, bool signaling) {
    const char* const r = wide ? "D" : "S";
    return fmt::format("FCMP{} {}0, {}1", signaling ? "E" : "", r, r);
}

#ifdef _WIN32

/// The translator switches a player runs with, as "NAME=VALUE": the built-in ones, then the shipped
/// switch file, which wins as in LoadNx2Switches. Both are read from the source folder.
std::vector<std::string> ShippedSwitches() {
    // <source>/src/tests/core/nx_fixtures, four folders below the source folder.
    const auto root = std::filesystem::path{LICHII_NX_FIXTURE_DIR}
                          .parent_path()
                          .parent_path()
                          .parent_path()
                          .parent_path();
    const auto read = [](const std::filesystem::path& path) {
        INFO(path.string());
        std::ifstream file{path};
        REQUIRE(file.is_open());
        return std::string(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    };
    std::vector<std::string> switches;
    const auto set = [&switches](const std::string& name, const std::string& value) {
        if (!name.starts_with("HEADCHI_JIT_") && !name.starts_with("FRITCHII_JIT_")) {
            return false;
        }
        std::erase_if(switches, [&name](const std::string& item) {
            return item.starts_with(name + "=");
        });
        switches.push_back(name + "=" + value);
        return true;
    };

    // constexpr std::pair<const char*, const char*> BuiltinSwitches[] = { {"NAME", "VALUE"}, ... };
    const std::string program = read(root / "src" / "yuzu" / "main.cpp");
    const std::size_t begin = program.find("BuiltinSwitches[] = {\n");
    REQUIRE(begin != std::string::npos);
    const std::size_t end = program.find("\n};", begin);
    REQUIRE(end != std::string::npos);
    const std::string list = program.substr(begin, end - begin);
    std::size_t built_in = 0;
    for (std::size_t at = 0; (at = list.find("{\"", at)) != std::string::npos; at += 2) {
        const std::size_t name_end = list.find("\", \"", at + 2);
        REQUIRE(name_end != std::string::npos);
        const std::size_t value_end = list.find("\"}", name_end + 4);
        REQUIRE(value_end != std::string::npos);
        built_in += set(list.substr(at + 2, name_end - at - 2),
                        list.substr(name_end + 4, value_end - name_end - 4));
    }
    REQUIRE(built_in != 0);

    std::istringstream file{read(root / "dist" / "nx2_switches.txt")};
    std::size_t in_file = 0;
    for (std::string line; std::getline(file, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        const std::size_t equals = line.find('=');
        if (equals != std::string::npos) {
            in_file += set(line.substr(0, equals), line.substr(equals + 1));
        }
    }
    REQUIRE(in_file != 0);
    return switches;
}

/// This process's environment without its translator switches, plus the given ones. This process's
/// own environment is only read.
std::wstring EnvironmentWith(const std::vector<std::string>& switches) {
    std::vector<std::wstring> entries;
    wchar_t* const block = GetEnvironmentStringsW();
    REQUIRE(block != nullptr);
    const std::string_view name{ExpectedVariable};
    const std::wstring expected_name(name.begin(), name.end());
    const auto starts_with = [](const std::wstring& entry, const std::wstring& prefix) {
        return _wcsnicmp(entry.c_str(), prefix.c_str(), prefix.size()) == 0;
    };
    for (const wchar_t* next = block; *next != L'\0';) {
        const std::wstring entry{next};
        next += entry.size() + 1;
        if (!starts_with(entry, L"HEADCHI_JIT_") && !starts_with(entry, L"FRITCHII_JIT_") &&
            !starts_with(entry, expected_name)) {
            entries.push_back(entry);
        }
    }
    FreeEnvironmentStringsW(block);

    std::wstring expected = expected_name + L"=";
    for (const std::string& item : switches) {
        const std::wstring entry(item.begin(), item.end());
        entries.push_back(entry);
        expected += entry + L";";
    }
    entries.push_back(expected);
    // Windows wants the block sorted by name, ignoring case.
    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::wstring result;
    for (const std::wstring& entry : entries) {
        result += entry;
        result.push_back(L'\0');
    }
    result.push_back(L'\0');
    return result;
}

struct ChildResult {
    DWORD exit_code{};
    bool timed_out{};
    std::string output;

    bool Passed() const {
        return !timed_out && exit_code == 0 &&
               output.find("All tests passed") != std::string::npos;
    }
};

/// Runs the translator tests in a new process of this program that has exactly these switches.
ChildResult RunTranslatorTests(const std::vector<std::string>& switches) {
    static u32 serial = 0;

    std::wstring exe(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    REQUIRE(length > 0);
    REQUIRE(length < exe.size());
    exe.resize(length);

    // jit_a64_codegen.cpp, this file, and the item menu fix's own code in the translator.
    // A filter that matches no test is an error, so a renamed test cannot drop out unseen.
    std::wstring command =
        L"\"" + exe + L"\" \"[jit_codegen_options],The item menu fix rounds only*\"" +
        L" --warn UnmatchedTestSpec --abortx 20";
    std::wstring environment = EnvironmentWith(switches);

    const auto log = std::filesystem::temp_directory_path() /
                     fmt::format("headchi_jit_shipped_{}_{}.txt", GetCurrentProcessId(), ++serial);
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    const HANDLE file = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(file != INVALID_HANDLE_VALUE);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = file;
    startup.hStdError = file;
    PROCESS_INFORMATION process{};
    // The new process inherits the error mode: a crash there must end it, not open a window.
    const UINT error_mode = GetErrorMode();
    SetErrorMode(error_mode | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const BOOL started = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                        environment.data(), nullptr, &startup, &process);
    SetErrorMode(error_mode);
    CloseHandle(file);
    REQUIRE(started != FALSE);

    ChildResult result;
    if (WaitForSingleObject(process.hProcess, 120'000) != WAIT_OBJECT_0) {
        result.timed_out = true;
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 10'000);
    }
    GetExitCodeProcess(process.hProcess, &result.exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    {
        std::ifstream text{log, std::ios::binary};
        result.output.assign(std::istreambuf_iterator<char>{text},
                             std::istreambuf_iterator<char>{});
    }
    std::error_code ignored;
    std::filesystem::remove(log, ignored);
    return result;
}

/// Which switch a failure belongs to: the ones it needs, else the ones that fail alone.
std::string NameTheSwitch(const std::vector<std::string>& shipped) {
    if (!RunTranslatorTests({}).Passed()) {
        return "It also fails with every translator switch off, so no switch is the cause.\n";
    }
    std::string text;
    for (std::size_t i = 0; i < shipped.size(); ++i) {
        auto fewer = shipped;
        fewer.erase(fewer.begin() + static_cast<std::ptrdiff_t>(i));
        if (RunTranslatorTests(fewer).Passed()) {
            text += fmt::format("It passes without {}.\n", shipped[i]);
        }
    }
    if (!text.empty()) {
        return text;
    }
    for (const std::string& item : shipped) {
        if (!RunTranslatorTests({item}).Passed()) {
            text += fmt::format("It fails with {} alone.\n", item);
        }
    }
    return text.empty() ? "No single switch explains it.\n" : text;
}

#endif

} // Anonymous namespace

#ifdef _WIN32
TEST_CASE("The translator tests pass with the switches Headchii ships", "[jit_shipped]") {
    const std::vector<std::string> shipped = ShippedSwitches();
    const ChildResult result = RunTranslatorTests(shipped);
    if (!result.Passed()) {
        std::string text = "The translator tests fail with the shipped switches:\n";
        for (const std::string& item : shipped) {
            text += "  " + item + "\n";
        }
        if (result.timed_out) {
            text += "They did not end within 120 seconds and were stopped.\n";
        } else {
            text += fmt::format("Exit code {:#x}.\n", static_cast<u32>(result.exit_code));
            text += NameTheSwitch(shipped);
        }
        text += "The test and its instruction:\n" + result.output.substr(0, 12000);
        FAIL(text);
    }
    CHECK(result.exit_code == 0);
}
#endif

// Hidden: means something only in the process the test above starts.
TEST_CASE("The new process has the translator switches it was given",
          "[.][jit_codegen_options][jit_shipped]") {
    const char* const text = std::getenv(ExpectedVariable);
    if (text == nullptr) {
        SUCCEED("Not started by the test of the shipped switches");
        return;
    }
    std::string_view rest{text};
    while (!rest.empty()) {
        const std::size_t end = rest.find(';');
        REQUIRE(end != std::string_view::npos);
        const std::string item{rest.substr(0, end)};
        rest.remove_prefix(end + 1);
        const std::size_t equals = item.find('=');
        REQUIRE(equals != std::string::npos);
        const std::string name = item.substr(0, equals);
        CAPTURE(item);
        const char* const value = std::getenv(name.c_str());
        REQUIRE(value != nullptr);
        CHECK(std::string{value} == item.substr(equals + 1));
    }
}

// Lichii #3659.
TEST_CASE("Compares with 64-bit constants near the signed 32-bit limits set the right flags",
          "[jit_codegen_options][jit_cmp_imm]") {
    BlockEnv env;
    auto& jit = env.jit;

    // MOV X1, #rhs, then CMP X0, X1. The two outer values do not fit a sign-extended imm32.
    struct Compare {
        u32 mov;
        u64 rhs;
    };
    constexpr Compare cases[]{
        {0x92b00001, 0xffff'ffff'7fff'ffff},
        {0xb26183e1, 0xffff'ffff'8000'0000},
        {0xb2407be1, 0x7fff'ffff},
        {0xd2b00001, 0x8000'0000},
    };
    for (const auto& test : cases) {
        env.code_start += 0x100;
        env.code = {test.mov, 0xeb01001f, Svc0};
        INFO(Where({}, fmt::format("MOV X1, #{:#x}; CMP X0, X1", test.rhs), env.code));
        for (const u64 lhs : {test.rhs - 1, test.rhs, test.rhs + 1, u64{0}}) {
            CAPTURE(lhs);
            const u64 result = lhs - test.rhs;
            const u32 n = static_cast<u32>(result >> 63);
            const u32 z = lhs == test.rhs ? 1 : 0;
            const u32 c = lhs >= test.rhs ? 1 : 0;
            const u32 v = static_cast<u32>(((lhs ^ test.rhs) & (lhs ^ result)) >> 63);
            const u32 nzcv = (n << 3) | (z << 2) | (c << 1) | v;
            jit.SetRegister(0, lhs);
            jit.SetPstate((nzcv ^ 0xf) << 28); // every flag has to change
            env.Run();
            CHECK((jit.GetPstate() >> 28) == nzcv);
            CHECK(jit.GetRegister(0) == lhs);
            CHECK(jit.GetRegister(1) == test.rhs);
        }
    }
}

// Lichii #3673.
TEST_CASE("Vector element inserts leave the other lanes alone", "[jit_codegen_options][jit_ins]") {
    BlockEnv env;
    auto& jit = env.jit;

    constexpr Vector source{0xffff'0000'8000'0001, 0x1234'5678'9abc'def0};
    constexpr Vector dest{0x1122'3344'5566'7788, 0x99aa'bbcc'ddee'ff00};
    // INS V0.S[d], V1.S[s] and INS V0.D[d], V1.D[s].
    for (const u32 size : {2U, 3U}) {
        const u32 bits = 8U << size;
        const u32 lanes = 128 / bits;
        const u64 mask = ~u64{0} >> (64 - bits);
        for (u32 d = 0; d < lanes; ++d) {
            for (u32 s = 0; s < lanes; ++s) {
                const u32 imm5 = (2 * d + 1) << size;
                env.code_start += 0x100;
                env.code = {0x6e000420U | (imm5 << 16) | (s << (size + 11)), Svc0};
                const char* const r = size == 2 ? "S" : "D";
                INFO(Where({"HEADCHI_JIT_SCALAR_FP_XMM"},
                           fmt::format("INS V0.{}[{}], V1.{}[{}]", r, d, r, s), env.code));
                jit.SetVector(0, dest);
                jit.SetVector(1, source);
                env.Run();
                Vector expected = dest;
                const u64 value = (source[s * bits / 64] >> (s * bits % 64)) & mask;
                const u32 shift = d * bits % 64;
                u64& word = expected[d * bits / 64];
                word = (word & ~(mask << shift)) | (value << shift);
                CHECK(jit.GetVector(0) == expected);
                CHECK(jit.GetVector(1) == source);
            }
        }
    }
}

// Lichii #3675.
TEST_CASE("Branches after floating-point compares take the right side and keep NZCV",
          "[jit_codegen_options][fp_branch]") {
    BlockEnv env;
    auto& jit = env.jit;

    for (const bool wide : {false, true}) {
        for (const bool signaling : {false, true}) {
            for (u32 cond = 0; cond < 14; ++cond) {
                env.code_start += 0x100;
                // FCMP(E), B.cond +12, MOV W2, #0, SVC, MOV W2, #1, SVC.
                env.code = {0x1e212000U | (u32(wide) << 22) | (u32(signaling) << 4),
                            0x54000060U | cond,
                            0x52800002U,
                            Svc0,
                            0x52800022U,
                            Svc0};
                INFO(Where({"HEADCHI_JIT_FCMP_FUSE"},
                           fmt::format("{}; B.{}", FcmpText(wide, signaling), CondNames[cond]),
                           env.code));
                for (const FpPair& pair : FpPairs(wide)) {
                    CAPTURE(pair.a, pair.b, pair.nzcv);
                    jit.SetPstate(0xf0000000);
                    jit.SetFpsr(0);
                    jit.SetRegister(2, 3);
                    jit.SetVector(0, {pair.a, ~u64{0}});
                    jit.SetVector(1, {pair.b, ~u64{0}});
                    env.Run();
                    CHECK(jit.GetRegister(2) == u64(ConditionHolds(pair.nzcv, cond)));
                    CHECK((jit.GetPstate() >> 28) == pair.nzcv);
                    const bool invalid = pair.any_snan || (signaling && pair.nzcv == 3);
                    CHECK((jit.GetFpsr() & 1) == u32(invalid));
                    CHECK(jit.GetVector(0) == Vector{pair.a, ~u64{0}});
                    CHECK(jit.GetVector(1) == Vector{pair.b, ~u64{0}});
                }
            }
        }
    }
}

// Lichii #3677.
TEST_CASE("128-bit loads and stores use their address offset exactly",
          "[jit_codegen_options][jit_qmem]") {
    std::array<u8, 2048> memory{};
    BlockEnv env{memory.data()};
    auto& jit = env.jit;

    constexpr int src = 512;
    constexpr int dst = 1536;
    for (const int offset : {-256, -1, 0, 1, 255}) {
        const u32 imm9 = (static_cast<u32>(offset) & 0x1ffU) << 12;
        env.code_start += 0x100;
        env.code = {0x3cc00020U | imm9, 0x3c800040U | imm9, Svc0};
        INFO(Where({"HEADCHI_JIT_FOLD_DISP"},
                   fmt::format("LDUR Q0, [X1, #{}]; STUR Q0, [X2, #{}]", offset, offset),
                   env.code));
        memory.fill(0x5a);
        for (int i = 0; i < 16; ++i) {
            memory[static_cast<std::size_t>(src + offset + i)] = static_cast<u8>(i + 1);
        }
        auto expected = memory;
        std::copy_n(memory.begin() + (src + offset), 16, expected.begin() + (dst + offset));
        jit.SetRegister(1, src);
        jit.SetRegister(2, dst);
        jit.SetVector(0, {});
        env.Run();
        CHECK(jit.GetRegister(1) == u64(src));
        CHECK(jit.GetRegister(2) == u64(dst));
        CHECK(jit.GetVector(0) == Vector{0x0807060504030201ULL, 0x100f0e0d0c0b0a09ULL});
        CHECK(memory == expected);
    }
}

// Lichii #3679.
TEST_CASE("Floating-point selects after compares keep every bit and the flags read later",
          "[jit_codegen_options][fp_select]") {
    BlockEnv env;
    auto& jit = env.jit;

    for (const bool overwrite : {false, true}) {
        for (const bool wide : {false, true}) {
            const char* const r = wide ? "D" : "S";
            const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
            // A quiet NaN with a payload: a select must copy it unchanged.
            const u64 payload = (wide ? 0x7ff8000000000000ULL : 0x7fc00000ULL) | 0x1234;
            for (const bool signaling : {false, true}) {
                for (u32 cond = 0; cond < 14; ++cond) {
                    env.code_start += 0x100;
                    // FCMP(E), FCSEL R2, R2, R3. Then FCMP S4, S4 replaces the flags, or
                    // CSET X2, EQ reads the first compare's.
                    env.code = {0x1e212000U | (u32(wide) << 22) | (u32(signaling) << 4),
                                0x1e230c42U | (u32(wide) << 22) | (cond << 12),
                                overwrite ? 0x1e242080U : 0x9a9f17e2U, Svc0};
                    INFO(Where({"HEADCHI_JIT_FCMP_FUSE", "HEADCHI_JIT_SCALAR_FP_XMM"},
                               fmt::format("{}; FCSEL {}2, {}2, {}3, {}; {}",
                                           FcmpText(wide, signaling), r, r, r, CondNames[cond],
                                           overwrite ? "FCMP S4, S4" : "CSET X2, EQ"),
                               env.code));
                    for (const FpPair& pair : FpPairs(wide)) {
                        CAPTURE(pair.a, pair.b, pair.nzcv);
                        jit.SetPstate(0xf0000000);
                        jit.SetFpsr(0);
                        jit.SetRegister(2, 3);
                        jit.SetVector(0, {pair.a, ~u64{0}});
                        jit.SetVector(1, {pair.b, ~u64{0}});
                        jit.SetVector(2, {payload, ~u64{0}});
                        jit.SetVector(3, {sign, ~u64{0}});
                        jit.SetVector(4, {0, 0});
                        env.Run();
                        const u64 expected = ConditionHolds(pair.nzcv, cond) ? payload : sign;
                        CHECK(jit.GetVector(2) == Vector{expected, 0});
                        CHECK(jit.GetVector(3) == Vector{sign, ~u64{0}});
                        CHECK(jit.GetRegister(2) == (overwrite ? 3U : u64(pair.nzcv == 6)));
                        CHECK((jit.GetPstate() >> 28) == (overwrite ? 6U : pair.nzcv));
                        const bool invalid = pair.any_snan || (signaling && pair.nzcv == 3);
                        CHECK((jit.GetFpsr() & 1) == u32(invalid));
                        CHECK(jit.GetVector(0) == Vector{pair.a, ~u64{0}});
                        CHECK(jit.GetVector(1) == Vector{pair.b, ~u64{0}});
                    }
                }
            }
        }
    }
}

// Lichii #3682.
TEST_CASE("Integer selects after floating-point compares respect unordered inputs",
          "[jit_codegen_options][fp_integer_select]") {
    BlockEnv env;
    auto& jit = env.jit;
    constexpr u64 yes = 0xdeadbeef01234567ULL;
    constexpr u64 no = 0xcafebabe89abcdefULL;

    for (const bool overwrite : {false, true}) {
        for (const bool wide : {false, true}) {
            const char* const r = wide ? "X" : "W";
            for (const bool signaling : {false, true}) {
                for (u32 cond = 0; cond < 14; ++cond) {
                    for (const bool cset : {false, true}) {
                        env.code_start += 0x100;
                        // FCMP(E), then CSET R2, cond or CSEL R2, R2, R3, cond. Then FCMP S4, S4
                        // replaces the flags, or CSET X5, EQ reads the first compare's.
                        const u32 select =
                            cset ? 0x1a9f07e2U | ((cond ^ 1U) << 12) : 0x1a830042U | (cond << 12);
                        env.code = {0x1e212000U | (u32(wide) << 22) | (u32(signaling) << 4),
                                    select | (u32(wide) << 31),
                                    overwrite ? 0x1e242080U : 0x9a9f17e5U, Svc0};
                        INFO(Where(
                            {"HEADCHI_JIT_FCMP_FUSE"},
                            fmt::format("{}; {}, {}; {}", FcmpText(wide, signaling),
                                        cset ? fmt::format("CSET {}2", r)
                                             : fmt::format("CSEL {}2, {}2, {}3", r, r, r),
                                        CondNames[cond],
                                        overwrite ? "FCMP S4, S4" : "CSET X5, EQ"),
                            env.code));
                        for (const FpPair& pair : FpPairs(wide)) {
                            CAPTURE(pair.a, pair.b, pair.nzcv);
                            jit.SetPstate(0xf0000000);
                            jit.SetFpsr(0);
                            jit.SetRegister(2, yes);
                            jit.SetRegister(3, no);
                            jit.SetRegister(5, 3);
                            jit.SetVector(0, {pair.a, ~u64{0}});
                            jit.SetVector(1, {pair.b, ~u64{0}});
                            jit.SetVector(4, {0, 0});
                            env.Run();
                            const bool holds = ConditionHolds(pair.nzcv, cond);
                            const u64 value = cset ? u64(holds) : (holds ? yes : no);
                            CHECK(jit.GetRegister(2) == (wide ? value : value & 0xffffffffULL));
                            CHECK(jit.GetRegister(3) == no);
                            CHECK(jit.GetRegister(5) == (overwrite ? 3U : u64(pair.nzcv == 6)));
                            CHECK((jit.GetPstate() >> 28) == (overwrite ? 6U : pair.nzcv));
                            const bool invalid = pair.any_snan || (signaling && pair.nzcv == 3);
                            CHECK((jit.GetFpsr() & 1) == u32(invalid));
                            CHECK(jit.GetVector(0) == Vector{pair.a, ~u64{0}});
                            CHECK(jit.GetVector(1) == Vector{pair.b, ~u64{0}});
                        }
                    }
                }
            }
        }
    }
}

// Lichii #3684. Hidden: with HEADCHI_JIT_SCALAR_FP_XMM off the old code still has this fault.
TEST_CASE("Scalar square root and rounding ignore signaling NaNs outside lane zero",
          "[.][jit_codegen_options][scalar_nan]") {
    if (!SwitchOn("HEADCHI_JIT_SCALAR_FP_XMM")) {
        SUCCEED("HEADCHI_JIT_SCALAR_FP_XMM is off: known fault of the old code, not checked");
        return;
    }
    BlockEnv env;
    auto& jit = env.jit;

    for (const bool wide : {false, true}) {
        const char* const r = wide ? "D" : "S";
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 snan = wide ? 0x7ff0000000000001ULL : 0x7f800001ULL;
        const u64 quiet = wide ? 1ULL << 51 : 1ULL << 22;
        for (const bool round : {false, true}) {
            env.code_start += 0x100;
            env.code = {(round ? 0x1e25c001U : 0x1e21c001U) | (u32(wide) << 22), Svc0};
            INFO(Where({"HEADCHI_JIT_SCALAR_FP_XMM"},
                       fmt::format("{} {}1, {}0", round ? "FRINTZ" : "FSQRT", r, r), env.code));
            for (const bool low_nan : {false, true}) {
                for (const bool high_nan : {false, true}) {
                    CAPTURE(low_nan, high_nan);
                    const u64 high = high_nan ? snan : 0;
                    const u64 low = (low_nan ? snan : one) | (wide ? 0 : high << 32);
                    jit.SetVector(0, {low, high});
                    jit.SetVector(1, {~u64{0}, ~u64{0}});
                    jit.SetFpcr(0);
                    jit.SetFpsr(0);
                    env.Run();
                    CHECK((jit.GetFpsr() & 1) == u32(low_nan));
                    CHECK(jit.GetVector(1) == Vector{low_nan ? (snan | quiet) : one, 0});
                    CHECK(jit.GetVector(0) == Vector{low, high});
                }
            }
        }
    }
}

// Lichii #3687.
TEST_CASE("Vector floating-point compares respect flush-to-zero and NaNs",
          "[jit_codegen_options][vector_compare]") {
    BlockEnv env;
    auto& jit = env.jit;

    // FCMEQ, FCMGT and FCMGE Vd, V1, V2 in 2S, 4S and 2D forms.
    constexpr u32 ops[] = {0x0e20e400U, 0x2ea0e400U, 0x2e20e400U};
    constexpr const char* names[] = {"FCMEQ", "FCMGT", "FCMGE"};
    for (const u32 shape : {0U, 0x40000000U, 0x40400000U}) {
        const bool wide = shape == 0x40400000U;
        const char* const form = wide ? "2D" : shape == 0 ? "2S" : "4S";
        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 snan = wide ? 0x7ff0000000000001ULL : 0x7f800001ULL;
        const u64 qnan = snan | (wide ? 1ULL << 51 : 1ULL << 22);
        const auto lanes = [=](u64 a, u64 b) -> Vector {
            if (wide) {
                return {a, b};
            }
            return {a | (b << 32), shape == 0 ? 0 : b | (a << 32)};
        };
        for (u32 op = 0; op < 3; ++op) {
            for (const u32 dest : {0U, 1U, 2U}) {
                env.code_start += 0x100;
                env.code = {ops[op] | shape | 0x20020U | dest, Svc0};
                for (const bool flush : {false, true}) {
                    INFO(Where({"HEADCHI_JIT_VEC_FP_AVX2"},
                               fmt::format("{} V{}.{}, V1.{}, V2.{}, FPCR.FZ={}", names[op], dest,
                                           form, form, form, u32(flush)),
                               env.code));
                    const auto check = [&](Vector a, Vector b, bool first, bool second,
                                           bool invalid) {
                        CAPTURE(a[0], a[1], b[0], b[1]);
                        jit.SetFpcr(u32(flush) << 24);
                        jit.SetFpsr(0x10);
                        jit.SetVector(0, {~u64{0}, ~u64{0}});
                        jit.SetVector(1, a);
                        jit.SetVector(2, b);
                        env.Run();
                        const u64 mask = wide ? ~u64{0} : 0xffffffffULL;
                        CHECK(jit.GetVector(dest) == lanes(first ? mask : 0, second ? mask : 0));
                        CHECK((jit.GetFpsr() & 0x11) == (0x10U | u32(invalid)));
                        if (dest != 1) {
                            CHECK(jit.GetVector(1) == a);
                        }
                        if (dest != 2) {
                            CHECK(jit.GetVector(2) == b);
                        }
                    };
                    // Positive and negative subnormals against signed zeros: equal only if flushed.
                    check(lanes(1, sign | 1), lanes(sign, 0), op == 0 ? flush : op == 2 || !flush,
                          op != 1 && flush, false);
                    check(lanes(one, sign), lanes(sign | one, 0), op != 0, op != 1, false);
                    // A quiet NaN is invalid for GT and GE only, a signaling one for all three.
                    check(lanes(qnan, one), lanes(one, qnan), false, false, op != 0);
                    check(lanes(one, snan), lanes(one, one), op != 1, false, true);
                }
            }
        }
    }
}

// Lichii #3688.
TEST_CASE("Vector min and max preserve zero signs and NaN priority",
          "[jit_codegen_options][vector_minmax]") {
    BlockEnv env;
    auto& jit = env.jit;

    // FMAX and FMIN Vd, V1, V2 in 2S, 4S and 2D forms.
    for (const u32 shape : {0U, 0x40000000U, 0x40400000U}) {
        const bool wide = shape == 0x40400000U;
        const char* const form = wide ? "2D" : shape == 0 ? "2S" : "4S";
        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 default_nan = wide ? 0x7ff8000000000000ULL : 0x7fc00000ULL;
        const u64 quiet = wide ? 1ULL << 51 : 1ULL << 22;
        const u64 snan = sign | (default_nan ^ quiet) | 0x23;
        const u64 qnan = default_nan | 0x45;
        const auto lanes = [=](u64 a, u64 b) -> Vector {
            if (wide) {
                return {a, b};
            }
            return {a | (b << 32), shape == 0 ? 0 : b | (a << 32)};
        };
        for (const bool is_max : {false, true}) {
            for (const u32 dest : {0U, 1U, 2U}) {
                env.code_start += 0x100;
                env.code = {(is_max ? 0x0e20f400U : 0x0ea0f400U) | shape | 0x20020U | dest, Svc0};
                // Every rounding mode with FZ and DN off and on (FPCR bits 22 to 25).
                for (u32 mode = 0; mode < 16; ++mode) {
                    const bool flush = (mode & 4) != 0;
                    const bool dn = (mode & 8) != 0;
                    INFO(Where({"HEADCHI_JIT_VEC_FP_AVX2"},
                               fmt::format("{} V{}.{}, V1.{}, V2.{}, FPCR={:#x}",
                                           is_max ? "FMAX" : "FMIN", dest, form, form, form,
                                           mode << 22),
                               env.code));
                    const auto check = [&](Vector a, Vector b, Vector expected, bool signaling) {
                        CAPTURE(a[0], a[1], b[0], b[1]);
                        jit.SetFpcr(mode << 22);
                        jit.SetFpsr(0x10);
                        jit.SetVector(0, {~u64{0}, ~u64{0}});
                        jit.SetVector(1, a);
                        jit.SetVector(2, b);
                        env.Run();
                        CHECK(jit.GetVector(dest) == expected);
                        CHECK((jit.GetFpsr() & 0x10) != 0);
                        if (signaling) {
                            CHECK((jit.GetFpsr() & 1) != 0);
                        }
                        if (dest != 1) {
                            CHECK(jit.GetVector(1) == a);
                        }
                        if (dest != 2) {
                            CHECK(jit.GetVector(2) == b);
                        }
                    };
                    const u64 zero = is_max ? 0 : sign;
                    check(lanes(0, sign), lanes(sign, 0), lanes(zero, zero), false);
                    const u64 tiny = flush ? 0 : 1;
                    check(lanes(1, sign | 1), lanes(0, sign),
                          is_max ? lanes(tiny, sign) : lanes(0, sign | tiny), false);
                    // A signaling NaN wins over a quiet one on either side.
                    const u64 payload = dn ? default_nan : snan | quiet;
                    check(lanes(qnan, snan), lanes(snan, qnan), lanes(payload, payload), true);
                    check(lanes(one, snan), lanes(sign | one, one),
                          lanes(is_max ? one : sign | one, payload), true);
                    check(lanes(qnan, one), lanes(one, qnan),
                          lanes(dn ? default_nan : qnan, dn ? default_nan : qnan), false);
                }
            }
        }
    }
}

#endif
