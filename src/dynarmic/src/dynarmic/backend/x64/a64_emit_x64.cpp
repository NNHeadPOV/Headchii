// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_emit_x64.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <exception>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include "common/assert.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "common/nx2_hitch.h"
#include "dynarmic/ir/terminal.h"
#include "dynarmic/mcl/integer_of_size.hpp"
#include <boost/container/static_vector.hpp>

#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/shared_code.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

A64EmitContext::A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels)
    : EmitContext(reg_alloc, block, shared_labels)
    , conf(conf)
{}

A64::LocationDescriptor A64EmitContext::Location() const {
    return A64::LocationDescriptor{block.Location()};
}

bool A64EmitContext::IsSingleStep() const {
    return Location().SingleStepping();
}

FP::FPCR A64EmitContext::FPCR(bool fpcr_controlled) const {
    return fpcr_controlled ? Location().FPCR() : Location().FPCR().ASIMDStandardValue();
}

namespace {

// Fritchii: FRITCHII_JIT_DISPATCH_BITS, the A64 fast dispatch table holds 2^bits entries
// (12..20, default 20, or 16 when HEADCHI_JIT_DISPATCH_4WAY=1). The table only caches block
// lookups (a miss takes the full lookup and refills the slot), so its size changes nothing the
// guest sees. Read once per process; logged once.
unsigned FastDispatchTableBits(unsigned default_bits, unsigned min_bits, unsigned max_bits, size_t ways) {
    static const unsigned bits = [default_bits, min_bits, max_bits, ways] {
        unsigned value = default_bits;
        const char* text = std::getenv("FRITCHII_JIT_DISPATCH_BITS");
        if (text != nullptr && *text != '\0') {
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(text, &end, 10);
            if (end != text && parsed >= min_bits && parsed <= max_bits) {
                value = unsigned(parsed);
            } else {
                LOG_WARNING(Core_ARM, "FRITCHII_JIT_DISPATCH_BITS={} is outside {}..{}, using {}",
                            text, min_bits, max_bits, default_bits);
            }
        }
        LOG_INFO(Core_ARM, "JIT fast dispatch table: 2^{} entries ({} KiB per core, {}-way)", value,
                 (size_t{1} << value) * 16 / 1024, ways);
        return value;
    }();
    return bits;
}

// Fritchii: a whole-number boot switch, read once per process.
int EnvSwitch(const char* name) {
    const char* text = std::getenv(name);
    return text == nullptr ? 0 : std::atoi(text);
}

}  // namespace

unsigned A64EmitX64::Dispatch4WayBits() {
    static const unsigned bits = [] {
        const int value = EnvSwitch("HEADCHI_JIT_DISPATCH_4WAY");
        if (value <= 0) {
            return 0u;
        }
        unsigned result = fast_dispatch_table_4way_default_bits;
        if (value >= int(fast_dispatch_table_min_bits) && value <= int(fast_dispatch_table_default_bits)) {
            result = unsigned(value);
        }
        LOG_INFO(Core_ARM, "HEADCHI_JIT_DISPATCH_4WAY={}: 4-way set-associative fast dispatch table "
                           "(2^{} entries, {} KiB per core)",
                 value, result, (size_t{1} << result) * sizeof(FastDispatchEntry) / 1024);
        return result;
    }();
    return bits;
}

int A64EmitX64::HostCallReturnMode() {
    static const int mode = [] {
        int value = EnvSwitch("HEADCHI_JIT_HOST_CALL_RETURN");
        if (value < 0 || value > 2) {
            LOG_WARNING(Core_ARM, "HEADCHI_JIT_HOST_CALL_RETURN={} is outside 0..2, using 0", value);
            value = 0;
        }
        if (value != 0) {
            const char* desc = value == 2 ? "32-entry software RSB only"
                             : OmitFramePointer()
                                   ? "host call/ret for BL/BLR/RET (when !cycle_counting) + 32-entry RSB"
                                   : "32-entry software RSB only (host call/ret needs FRITCHII_JIT_NO_FRAME_POINTER=1)";
            LOG_INFO(Core_ARM, "HEADCHI_JIT_HOST_CALL_RETURN={}: {}", value, desc);
        }
        return value;
    }();
    return mode;
}

bool A64EmitX64::HostCallReturnActive(const A64::UserConfig& conf) {
    return HostCallReturnMode() == 1 && OmitFramePointer() && !conf.enable_cycle_counting;
}

size_t A64EmitX64::RsbPtrMask() {
    return HostCallReturnMode() != 0 ? (A64JitState::RSB_SIZE - 1) : (A64JitState::RSB_DEFAULT_SIZE - 1);
}

A64EmitX64::FastDispatchTablePtr A64EmitX64::AllocateFastDispatchTable(size_t count) {
    FastDispatchEntry* const mem = static_cast<FastDispatchEntry*>(
        ::operator new[](count * sizeof(FastDispatchEntry), std::align_val_t{64}));
    for (size_t i = 0; i < count; ++i) {
        new (&mem[i]) FastDispatchEntry{};
    }
    return FastDispatchTablePtr{mem};
}

int A64EmitX64::IndirectCacheMode() {
    static const int mode = [] {
        const int value = EnvSwitch("FRITCHII_JIT_INDIRECT_CACHE");
        if (value < 0 || value > 3) {
            LOG_WARNING(Core_ARM, "FRITCHII_JIT_INDIRECT_CACHE={} is outside 0..3, using 0", value);
            return 0;
        }
        if (value != 0) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_INDIRECT_CACHE={}: {}", value,
                     value == 1   ? "dry, per-site last-target counters"
                     : value == 2 ? "per-site caches at indirect branches"
                                  : "per-site caches at indirect branches, returns pop inline");
        }
        return value;
    }();
    return mode;
}

namespace {
bool SharedFastmemMarksEnabled() {
    static const bool enabled = [] {
        const bool value = EnvSwitch("FRITCHII_JIT_SHARED_FASTMEM_MARKS") != 0;
        if (value) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_SHARED_FASTMEM_MARKS=1: fastmem fault marks shared by every core's JIT");
        }
        return value;
    }();
    return enabled;
}
}  // namespace

std::shared_ptr<SharedFastmemMarks> SharedFastmemMarksFor(const void* fastmem_arena) {
    if (fastmem_arena == nullptr || !SharedFastmemMarksEnabled()) {
        return nullptr;
    }
    // One set per arena while any JIT on it lives; a later process on the same arena (a game
    // started again) gets a new one.
    static std::mutex registry_mutex;
    static std::unordered_map<const void*, std::weak_ptr<SharedFastmemMarks>> registry;
    std::scoped_lock lock{registry_mutex};
    std::weak_ptr<SharedFastmemMarks>& entry = registry[fastmem_arena];
    if (auto shared = entry.lock()) {
        return shared;
    }
    auto shared = std::make_shared<SharedFastmemMarks>();
    entry = shared;
    return shared;
}

void NoteSharedFastmemMarkUsed(SharedFastmemMarks& shared, unsigned core) {
    const std::uint64_t used = shared.used_from_other.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((used & (used - 1)) == 0) {
        LOG_INFO(Core_ARM,
                 "JIT shared fastmem marks (FRITCHII_JIT_SHARED_FASTMEM_MARKS): {} accesses compiled "
                 "without fastmem from another core's fault ({} marks; this one on core {})",
                 used, shared.faults.load(std::memory_order_relaxed), core);
    }
}

int A64EmitX64::StateRefsMode() {
    static const int mode = [] {
        const int value = EnvSwitch("FRITCHII_JIT_STATE_REFS");
        if (value < 0 || value > 2) {
            LOG_WARNING(Core_ARM, "FRITCHII_JIT_STATE_REFS={} is outside 0..2, using 0", value);
            return 0;
        }
        if (value != 0) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_STATE_REFS={}: per-core addresses read through the state register{}", value,
                     value == 2 ? ", blocks scanned for any left (must be 0)" : "");
        }
        return value;
    }();
    return mode;
}

int A64EmitX64::SharedMode() {
    static const int mode = [] {
        const int value = EnvSwitch("FRITCHII_JIT_SHARED");
        if (value < 0 || value > 2) {
            LOG_WARNING(Core_ARM, "FRITCHII_JIT_SHARED={} is outside 0..2, using 0", value);
            return 0;
        }
        if (value != 0) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_SHARED={}: one code cache for every guest core of a process{}", value,
                     value == 2 ? ", with checks (must-be-0 counters)" : "");
        }
        return value;
    }();
    return mode;
}

StateRefConfig A64EmitX64::StateRefSetup(const A64::UserConfig& conf, const void* jit) {
    StateRefConfig refs;
    refs.mode = StateRefsMode();
    if (refs.mode == 0) {
        return refs;
    }
    refs.base_offset = u32(offsetof(A64JitState, core_refs));
    const auto set = [&refs](CoreRef which, u64 value) { refs.values[size_t(which)] = value; };
    set(CoreRef::Callbacks, u64(reinterpret_cast<uintptr_t>(conf.callbacks)));
    set(CoreRef::Jit, u64(reinterpret_cast<uintptr_t>(jit)));
    set(CoreRef::Tpidr, u64(reinterpret_cast<uintptr_t>(conf.tpidr_el0)));
    set(CoreRef::Tpidrro, u64(reinterpret_cast<uintptr_t>(conf.tpidrro_el0)));
    if (conf.global_monitor != nullptr && conf.processor_id < GetExclusiveMonitorProcessorCount(conf.global_monitor)) {
        set(CoreRef::MonitorAddress, std::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id)));
        set(CoreRef::MonitorValue, std::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id)));
    }
    set(CoreRef::CntpctLast, u64(reinterpret_cast<uintptr_t>(conf.inline_cntpct_last)));
    // Conf, FastDispatchTable, IndirectSlots and IndirectCounters: the emitter's constructor.
    return refs;
}

void A64EmitX64::AddStateRefScanRange(const void* begin, size_t size, const char* name) {
    if (state_refs == 2 && begin != nullptr && size != 0) {
        state_ref_ranges.push_back(StateRefScanRange{u64(reinterpret_cast<uintptr_t>(begin)), u64(size), name});
    }
}

size_t A64EmitX64::ScanStateRefs(const u8* begin, size_t size, u64 pc, const char* what) {
    size_t hits = 0;
    for (size_t i = 0; i + sizeof(u64) <= size; ++i) {
        u64 value;
        std::memcpy(&value, begin + i, sizeof(value));
        for (const StateRefScanRange& range : state_ref_ranges) {
            if (value - range.begin >= range.size) {
                continue;
            }
            ++hits;
            if (state_ref_hits_logged < 8) {
                ++state_ref_hits_logged;
                LOG_WARNING(Core_ARM,
                            "JIT state refs (FRITCHII_JIT_STATE_REFS=2) core {}: {} {:#x} +{:#x} holds {:#x} = {} +{:#x} "
                            "(bytes before: {:02x} {:02x})",
                            conf.processor_id, what, pc, i, value, range.name, value - range.begin,
                            i >= 2 ? begin[i - 2] : 0, i >= 1 ? begin[i - 1] : 0);
            }
            break;
        }
    }
    return hits;
}

void A64EmitX64::LogStateRefs(const char* when) {
    LOG_INFO(Core_ARM,
             "JIT state refs (FRITCHII_JIT_STATE_REFS=2) core {} {}: {} per-core constants left in {} blocks "
             "of {} scanned (must be 0); prelude {}",
             conf.processor_id, when, state_ref_hits, state_ref_hit_blocks, state_ref_blocks, state_ref_prelude_hits);
}

bool A64EmitX64::OmitFramePointer() {
    static const bool omit = [] {
        const bool value = EnvSwitch("FRITCHII_JIT_NO_FRAME_POINTER") != 0;
        if (value) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_NO_FRAME_POINTER=1: blocks do not set up rbp");
        }
        return value;
    }();
    return omit;
}

bool A64EmitX64::FarCodeEnabled() {
    static const bool enabled = [] {
        const bool value = EnvSwitch("FRITCHII_JIT_FAR_CODE") != 0;
        if (value) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_FAR_CODE=1: slow paths in a far region");
        }
        return value;
    }();
    return enabled;
}

int A64EmitX64::ChainBits() {
    static const int bits = [] {
        const int value = EnvSwitch("FRITCHII_JIT_CHAIN");
        if (value < 0 || value > 7) {
            LOG_WARNING(Core_ARM, "FRITCHII_JIT_CHAIN={} is outside 0..7, using 0", value);
            return 0;
        }
        if (value != 0) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_CHAIN={}: chain successors {}, halt checks only backward {}, compact links {}",
                     value, (value & 1) != 0 ? "on" : "off", (value & 2) != 0 ? "on" : "off",
                     (value & 5) != 0 ? "on" : "off");
        }
        return value;
    }();
    return bits;
}

int A64EmitX64::ChainDepth() {
    static const int depth = [] {
        const char* text = std::getenv("FRITCHII_JIT_CHAIN_DEPTH");
        const int value = text == nullptr ? 4 : std::atoi(text);
        return std::clamp(value, 0, 64);
    }();
    return depth;
}

int A64EmitX64::FlagBranchMode() {
    static const int mode = [] {
        const int value = EnvSwitch("FRITCHII_JIT_FLAG_BRANCH");
        if (value < 0 || value > 2) {
            LOG_WARNING(Core_ARM, "FRITCHII_JIT_FLAG_BRANCH={} is outside 0..2, using 0", value);
            return 0;
        }
        if (value != 0) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_FLAG_BRANCH={}: {}", value,
                     value == 1 ? "conditional branches on host flags"
                                : "conditional branches and cbz/tbz on host flags");
        }
        return value;
    }();
    return mode;
}

PinConfig A64EmitX64::PinSetup(const A64::UserConfig& conf) {
    PinConfig pins;
    if (EnvSwitch("FRITCHII_JIT_PIN") != 1) {
        return pins;
    }
#ifdef _WIN32
    if (conf.very_verbose_debugging_output) {
        return pins;  // its register dump reads the state block between instructions
    }
    // rsi: callee-saved on Windows and named by no emitter. rbp: never allocated, but blocks
    // write it unless FRITCHII_JIT_NO_FRAME_POINTER=1. r15/r14/r13 and rsp are taken, the other
    // registers are used by name by the shared handlers between blocks.
    std::vector<Xbyak::Reg64> hosts{Xbyak::util::rsi};
    if (OmitFramePointer()) {
        hosts.push_back(Xbyak::util::rbp);
    }
    const char* text = std::getenv("FRITCHII_JIT_PIN_REGS");
    const std::string list = text != nullptr && *text != '\0' ? text : "sp,x0";
    std::string names;
    size_t start = 0;
    while (start <= list.size() && pins.regs.size() < hosts.size()) {
        size_t end = list.find(',', start);
        if (end == std::string::npos) {
            end = list.size();
        }
        std::string item;
        for (size_t i = start; i < end; ++i) {
            if (list[i] != ' ') {
                item += char(std::tolower(static_cast<unsigned char>(list[i])));
            }
        }
        start = end + 1;
        if (item.empty()) {
            continue;
        }
        u32 offset = 0;
        if (item == "sp") {
            offset = u32(offsetof(A64JitState, sp));
        } else {
            const char* digits = item.c_str() + (item[0] == 'x' ? 1 : 0);
            char* digits_end = nullptr;
            const unsigned long index = std::strtoul(digits, &digits_end, 10);
            if (*digits == '\0' || *digits_end != '\0' || index > 30) {
                LOG_WARNING(Core_ARM, "FRITCHII_JIT_PIN_REGS: '{}' is not sp or x0..x30, skipped", item);
                continue;
            }
            offset = u32(offsetof(A64JitState, reg) + sizeof(u64) * index);
        }
        const bool duplicate = std::any_of(pins.regs.begin(), pins.regs.end(),
                                           [offset](const PinnedRegister& pin) { return pin.state_offset == offset; });
        if (duplicate) {
            continue;
        }
        const Xbyak::Reg64 host = hosts[pins.regs.size()];
        pins.regs.push_back(PinnedRegister{host, offset});
        names += (names.empty() ? "" : ", ") + item + (host == Xbyak::util::rsi ? " in rsi" : " in rbp");
    }
    if (pins.regs.empty()) {
        LOG_WARNING(Core_ARM, "FRITCHII_JIT_PIN=1: no usable register in FRITCHII_JIT_PIN_REGS, off");
        return pins;
    }
    const int verify = EnvSwitch("FRITCHII_JIT_VERIFY");
    pins.verify = verify == 1 || verify == 2;
    pins.mismatch_offset = u32(offsetof(A64JitState, pin_mismatches));
    // FRITCHII_JIT_VERIFY=2: a shadow per pin and a poison per own slot (PinConfig::shadow).
    if (verify == 2) {
        static_assert(A64JitState::max_pins >= 2);
        pins.shadow = true;
        pins.slot_written_offset = u32(offsetof(A64JitState, pin_slot_written));
        pins.store_missed_offset = u32(offsetof(A64JitState, pin_store_missed));
        for (size_t k = 0; k < pins.regs.size(); ++k) {
            PinnedRegister& pin = pins.regs[k];
            const size_t index = pin.state_offset == offsetof(A64JitState, sp)
                                     ? 31
                                     : (pin.state_offset - offsetof(A64JitState, reg)) / sizeof(u64);
            pin.shadow_offset = u32(offsetof(A64JitState, pin_shadow) + sizeof(u64) * k);
            pin.poison = A64JitState::PinPoison(index);
        }
    }
    static const bool logged = [&] {
        LOG_INFO(Core_ARM, "FRITCHII_JIT_PIN=1: {}{}{}", names,
                 OmitFramePointer() ? "" : " (rbp needs FRITCHII_JIT_NO_FRAME_POINTER=1)",
                 pins.shadow   ? "; FRITCHII_JIT_VERIFY=2: writes go to a shadow, the own slots hold a poison, "
                                 "every pinned read and every call out and exit checked"
                 : pins.verify ? "; FRITCHII_JIT_VERIFY=1: writes also go to the state block, checked at calls and exits"
                               : "");
        return true;
    }();
    (void)logged;
#else
    (void)conf;
    static const bool logged = [] {
        LOG_WARNING(Core_ARM, "FRITCHII_JIT_PIN=1 is Windows only (rsi is a parameter register here), off");
        return true;
    }();
    (void)logged;
#endif
    return pins;
}

bool A64EmitX64::PinStatsMode() {
    static const bool on = [] {
        const bool value = EnvSwitch("FRITCHII_JIT_PIN_STATS") == 1;
        if (value) {
            LOG_INFO(Core_ARM, "FRITCHII_JIT_PIN_STATS=1: guest register reads and writes counted, "
                               "FRITCHII_JIT_FLAG_BRANCH off");
        }
        return value;
    }();
    return on;
}

void A64EmitX64::LogPinStats(const std::array<u64, 64>& counts) {
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (pin_stats_log_ns == 0) {
        pin_stats_log_ns = now;
        pin_stats_logged = counts;
        return;
    }
    if (now - pin_stats_log_ns < 10'000'000'000LL) {
        return;
    }
    const double seconds = double(now - pin_stats_log_ns) / 1e9;
    std::array<size_t, 32> order;
    std::array<u64, 32> total;
    u64 all = 0;
    for (size_t i = 0; i < 32; ++i) {
        order[i] = i;
        total[i] = (counts[i] - pin_stats_logged[i]) + (counts[i + 32] - pin_stats_logged[i + 32]);
        all += total[i];
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return total[a] > total[b]; });
    std::string line;
    for (size_t k = 0; k < 8; ++k) {
        const size_t i = order[k];
        line += fmt::format("{}{} {:.1f}M/s ({:.0f}% reads)", k == 0 ? "" : ", ",
                            i == 31 ? std::string("sp") : fmt::format("x{}", i), double(total[i]) / seconds / 1e6,
                            total[i] == 0 ? 0.0 : 100.0 * double(counts[i] - pin_stats_logged[i]) / double(total[i]));
    }
    LOG_INFO(Core_ARM, "JIT register use (FRITCHII_JIT_PIN_STATS=1) core {} {:.1f} s: all {:.1f}M/s; {}",
             conf.processor_id, seconds, double(all) / seconds / 1e6, line);
    pin_stats_log_ns = now;
    pin_stats_logged = counts;
}

void A64EmitX64::LogPinChecks(const A64JitState& state, u64 poison_reads, u64 exit_poison) {
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (pin_log_ns != 0 && now - pin_log_ns < 1'000'000'000LL) {
        return;
    }
    const u64 bad = state.pin_mismatches + state.pin_read_mismatches + state.pin_slot_written +
                    state.pin_store_missed + poison_reads + exit_poison;
    LOG_INFO(Core_ARM, "JIT pin check (FRITCHII_JIT_VERIFY=2) core {}: {} new, {} total (must be 0); "
                       "read mismatches {}, checkpoint mismatches {}, slot written {}, store missed {}, "
                       "C++ poison reads {}, exit poison {}; reads checked {}",
             conf.processor_id, bad - pin_checks_logged, bad, state.pin_read_mismatches, state.pin_mismatches,
             state.pin_slot_written, state.pin_store_missed, poison_reads, exit_poison, state.pin_reads_checked);
    pin_log_ns = now;
    pin_checks_logged = bad;
}

void A64EmitX64::LogPinMismatches(u64 total) {
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (pin_log_ns != 0 && now - pin_log_ns < 1'000'000'000LL) {
        return;
    }
    LOG_INFO(Core_ARM, "JIT pin check (FRITCHII_JIT_VERIFY=1) core {}: mismatches {} new, {} total (must be 0)",
             conf.processor_id, total - pin_mismatches_logged, total);
    pin_log_ns = now;
    pin_mismatches_logged = total;
}

namespace {

// Fritchii (FRITCHII_JIT_FLAG_BRANCH): IR instructions whose code (with reg_alloc's moves, spills
// and fills: mov, movd/movq, movaps/movss/movsd, xchg) never writes the host flags and which do
// not change the guest NZCV or check bit, so what the flags were recorded to hold stays true
// across them. Anything else may (an immediate 0 is loaded with xor, host calls, memory accesses,
// arithmetic), and drops the record.
bool PreservesHostFlags(const IR::Inst& inst, bool flags_opt, bool fcmp_fuse = false) {
    // An immediate a store takes as mov m, imm32; an immediate that does not fit is nonzero,
    // loaded with mov r, imm (LoadImmediate's xor is for 0 only). Checked anyway.
    const auto plain_store_arg = [&](size_t i) {
        const IR::Value arg = inst.GetArg(i);
        if (!arg.IsImmediate()) {
            return true;
        }
        const s64 imm = s64(arg.GetImmediateAsU64());
        return imm >= -s64(0x80000000) && imm <= s64(0x7FFFFFFF);
    };
    switch (inst.GetOpcode()) {
    case IR::Opcode::Void:
    case IR::Opcode::Identity:          // no code for a non-immediate (EmitIdentity)
    case IR::Opcode::GetCarryFromOp:    // pseudo operations, no code
    case IR::Opcode::GetOverflowFromOp:
    case IR::Opcode::A64GetW:           // loads from the state block
    case IR::Opcode::A64GetX:
    case IR::Opcode::A64GetSP:
        return true;
    case IR::Opcode::GetNZCVFromOp:     // no code when its op made it; its own code sets the record
        return true;
    case IR::Opcode::A64SetNZCV:        // a store; it updates the record itself
        return !inst.GetArg(0).IsImmediate();
    case IR::Opcode::A64SetW:           // stores to the state block
    case IR::Opcode::A64SetX:
        return plain_store_arg(1);
    case IR::Opcode::A64SetSP:
        return plain_store_arg(0);
    case IR::Opcode::Add32:
    case IR::Opcode::Add64:
        // Headchii (HEADCHI_JIT_FLAGS): EmitAdd uses LEA when carry_in == 0 and no flag pseudo-ops.
        return flags_opt && !inst.HasAssociatedPseudoOperation() &&
               inst.GetArg(2).IsImmediate() && !inst.GetArg(2).GetU1() &&
               !inst.GetArg(0).IsImmediate() && plain_store_arg(1);
    case IR::Opcode::ZeroExtendByteToWord:
    case IR::Opcode::ZeroExtendHalfToWord:
    case IR::Opcode::ZeroExtendByteToLong:
    case IR::Opcode::ZeroExtendHalfToLong:
    case IR::Opcode::SignExtendByteToWord:
    case IR::Opcode::SignExtendHalfToWord:
    case IR::Opcode::SignExtendByteToLong:
    case IR::Opcode::SignExtendHalfToLong:
    case IR::Opcode::SignExtendWordToLong:
    case IR::Opcode::LeastSignificantWord:
    case IR::Opcode::LeastSignificantHalf:
    case IR::Opcode::LeastSignificantByte:
    case IR::Opcode::ByteReverseWord:
    case IR::Opcode::ByteReverseDual:
        return flags_opt && !inst.GetArg(0).IsImmediate();
    case IR::Opcode::ZeroExtendWordToLong:
        return (flags_opt || fcmp_fuse) && !inst.GetArg(0).IsImmediate();
    case IR::Opcode::ZeroExtendLongToQuad:
    case IR::Opcode::VectorGetElement32:
    case IR::Opcode::VectorGetElement64:
        return fcmp_fuse && !inst.GetArg(0).IsImmediate();
    case IR::Opcode::ZeroVector:
        return fcmp_fuse;
    case IR::Opcode::A64GetS:
    case IR::Opcode::A64GetD:
    case IR::Opcode::A64GetQ:
    case IR::Opcode::A64SetS:
    case IR::Opcode::A64SetD:
    case IR::Opcode::A64SetQ:
        return flags_opt || fcmp_fuse;
    default:
        return false;
    }
}

bool FcmpFuseEnabled() {
    static const bool enabled = [] {
        const bool on = EnvSwitch("HEADCHI_JIT_FCMP_FUSE") != 0;
        if (on) {
            LOG_INFO(Core_ARM, "HEADCHI_JIT_FCMP_FUSE=1: native XMM FCMP+FCSEL and live-EFLAGS FCMP+B.cond/CSET/CSEL fusion");
        }
        return on;
    }();
    return enabled;
}

bool ScalarFpXmmEnabledForFcmp() {
    static const bool enabled = [] {
        return EnvSwitch("HEADCHI_JIT_SCALAR_FP_XMM") != 0;
    }();
    return enabled;
}

constexpr bool FpCondNeedsDirect(IR::Cond cond) noexcept {
    switch (cond) {
    case IR::Cond::GE:
    case IR::Cond::LT:
    case IR::Cond::GT:
    case IR::Cond::LE:
        return true;
    default:
        return false;
    }
}

constexpr bool FpCondNeedsSwapped(IR::Cond cond) noexcept {
    switch (cond) {
    case IR::Cond::CS:
    case IR::Cond::CC:
    case IR::Cond::MI:
    case IR::Cond::PL:
    case IR::Cond::HI:
    case IR::Cond::LS:
        return true;
    default:
        return false;
    }
}

constexpr u8 FpCondToVcmpImm(IR::Cond cond, bool exc_on_qnan) noexcept {
    // Exact AVX VCMPSS / VCMPSD imm8 predicates for all 14 AArch64 condition codes:
    // exc_on_qnan == false (FCMP):  quiet predicate (raises MXCSR.IE only on SNaN)
    // exc_on_qnan == true  (FCMPE): signaling predicate (raises MXCSR.IE on both QNaN and SNaN)
    switch (cond) {
    case IR::Cond::EQ: return exc_on_qnan ? 0x10 : 0x00;  // EQ_OS   / EQ_OQ
    case IR::Cond::NE: return exc_on_qnan ? 0x14 : 0x04;  // NEQ_US  / NEQ_UQ
    case IR::Cond::CS: return exc_on_qnan ? 0x05 : 0x15;  // NLT_US  / NLT_UQ
    case IR::Cond::CC: return exc_on_qnan ? 0x01 : 0x11;  // LT_OS   / LT_OQ
    case IR::Cond::MI: return exc_on_qnan ? 0x01 : 0x11;  // LT_OS   / LT_OQ
    case IR::Cond::PL: return exc_on_qnan ? 0x05 : 0x15;  // NLT_US  / NLT_UQ
    case IR::Cond::VS: return exc_on_qnan ? 0x13 : 0x03;  // UNORD_S / UNORD_Q
    case IR::Cond::VC: return exc_on_qnan ? 0x17 : 0x07;  // ORD_S   / ORD_Q
    case IR::Cond::HI: return exc_on_qnan ? 0x06 : 0x16;  // NLE_US  / NLE_UQ
    case IR::Cond::LS: return exc_on_qnan ? 0x02 : 0x12;  // LE_OS   / LE_OQ
    case IR::Cond::GE: return exc_on_qnan ? 0x0D : 0x1D;  // GE_OS   / GE_OQ
    case IR::Cond::LT: return exc_on_qnan ? 0x09 : 0x19;  // NGE_US  / NGE_UQ
    case IR::Cond::GT: return exc_on_qnan ? 0x0E : 0x1E;  // GT_OS   / GT_OQ
    case IR::Cond::LE: return exc_on_qnan ? 0x0A : 0x1A;  // NGT_US  / NGT_UQ
    default:
        UNREACHABLE();
    }
}

bool IsXmmScalarFpValue(const IR::Value& value) noexcept {
    if (value.IsEmpty() || value.IsImmediate()) {
        return false;
    }
    const IR::Inst* const def = value.GetInst();
    switch (def->GetOpcode()) {
    case IR::Opcode::VectorGetElement32:
    case IR::Opcode::VectorGetElement64:
        return def->GetArg(1).IsImmediate() && def->GetArg(1).GetU8() == 0;
    case IR::Opcode::FPAdd32:
    case IR::Opcode::FPAdd64:
    case IR::Opcode::FPSub32:
    case IR::Opcode::FPSub64:
    case IR::Opcode::FPMul32:
    case IR::Opcode::FPMul64:
    case IR::Opcode::FPDiv32:
    case IR::Opcode::FPDiv64:
    case IR::Opcode::FPMulAdd32:
    case IR::Opcode::FPMulAdd64:
    case IR::Opcode::FPMulSub32:
    case IR::Opcode::FPMulSub64:
    case IR::Opcode::FPAbs32:
    case IR::Opcode::FPAbs64:
    case IR::Opcode::FPNeg32:
    case IR::Opcode::FPNeg64:
    case IR::Opcode::FPSqrt32:
    case IR::Opcode::FPSqrt64:
    case IR::Opcode::FPMax32:
    case IR::Opcode::FPMax64:
    case IR::Opcode::FPMin32:
    case IR::Opcode::FPMin64:
    case IR::Opcode::FPMaxNumeric32:
    case IR::Opcode::FPMaxNumeric64:
    case IR::Opcode::FPMinNumeric32:
    case IR::Opcode::FPMinNumeric64:
    case IR::Opcode::FPRoundInt32:
    case IR::Opcode::FPRoundInt64:
    case IR::Opcode::FPSingleToDouble:
    case IR::Opcode::FPDoubleToSingle:
    case IR::Opcode::FPHalfToSingle:
    case IR::Opcode::FPHalfToDouble:
    case IR::Opcode::FPFixedU16ToSingle:
    case IR::Opcode::FPFixedS16ToSingle:
    case IR::Opcode::FPFixedU16ToDouble:
    case IR::Opcode::FPFixedS16ToDouble:
    case IR::Opcode::FPFixedU32ToSingle:
    case IR::Opcode::FPFixedS32ToSingle:
    case IR::Opcode::FPFixedU32ToDouble:
    case IR::Opcode::FPFixedS32ToDouble:
    case IR::Opcode::FPFixedU64ToSingle:
    case IR::Opcode::FPFixedS64ToSingle:
    case IR::Opcode::FPFixedU64ToDouble:
    case IR::Opcode::FPFixedS64ToDouble:
    case IR::Opcode::FPRecipEstimate32:
    case IR::Opcode::FPRecipEstimate64:
    case IR::Opcode::FPRecipStepFused32:
    case IR::Opcode::FPRecipStepFused64:
    case IR::Opcode::FPRSqrtEstimate32:
    case IR::Opcode::FPRSqrtEstimate64:
    case IR::Opcode::FPRSqrtStepFused32:
    case IR::Opcode::FPRSqrtStepFused64:
    case IR::Opcode::ConditionalSelect32:
    case IR::Opcode::ConditionalSelect64:
        return true;
    default:
        return false;
    }
}

bool IsScalarFpSelect(const IR::Inst& csel) noexcept {
    const IR::Value a1 = csel.GetArg(1);
    const IR::Value a2 = csel.GetArg(2);
    return (IsXmmScalarFpValue(a1) && (IsXmmScalarFpValue(a2) || a2.IsImmediate())) ||
           (IsXmmScalarFpValue(a2) && a1.IsImmediate());
}

bool CannotExitBlockEarly(IR::Opcode op, const A64::UserConfig& conf) noexcept {
    if (IR::IsExclusiveMemoryRead(op) || IR::IsExclusiveMemoryWrite(op) || IR::AltersExclusiveState(op)) {
        return false;
    }
    if (IR::IsMemoryRead(op) || IR::IsMemoryWrite(op)) {
        return !conf.check_halt_on_memory_access;
    }
    if (!IR::MayHaveSideEffects(op)) {
        return true;
    }
    return IR::WritesToCoreRegister(op) || IR::WritesToFPSR(op) || IR::IsSetCheckBitOperation(op) ||
           op == IR::Opcode::PushRSB || IR::IsBarrier(op);
}

void AnalyzeFcmpFusion(IR::Block& block, A64EmitContext& ctx, const A64::UserConfig& conf,
                       bool flags_opt, bool has_avx) {
    const bool scalar_fp_xmm = has_avx && ScalarFpXmmEnabledForFcmp();

    for (auto it = block.instructions.begin(); it != block.instructions.end(); ++it) {
        const auto op = it->GetOpcode();
        if (op != IR::Opcode::FPCompare32 && op != IR::Opcode::FPCompare64) {
            continue;
        }
        const bool is_64bit = (op == IR::Opcode::FPCompare64);

        if (it->UseCount() == 0) {
            EmitContext::FcmpPlan plan{};
            plan.cmp_inst = &*it;
            plan.kind = EmitContext::FcmpActionKind::DeadOnly;
            plan.is_64bit = is_64bit;
            ctx.fcmp_plans.push_back(plan);
            continue;
        }

        if (it->UseCount() != 1) {
            continue;
        }

        auto set_it = std::next(it);
        while (set_it != block.instructions.end() && set_it->GetOpcode() == IR::Opcode::Void) {
            ++set_it;
        }
        if (set_it == block.instructions.end() ||
            set_it->GetOpcode() != IR::Opcode::A64SetNZCV ||
            set_it->GetArg(0).IsImmediate() ||
            set_it->GetArg(0).GetInst() != &*it) {
            continue;
        }

        bool nzcv_overwritten = false;
        bool early_exit_or_unknown = false;
        bool non_csel_cpsr_read = false;
        bool flags_still_live = true;
        bool all_consumers_live_flags = true;
        bool any_consumer_live_flags = false;
        bool need_direct = false;
        bool need_swapped = false;
        boost::container::small_vector<IR::Inst*, 4> csel_consumers;

        for (auto scan = std::next(set_it); scan != block.instructions.end(); ++scan) {
            const auto sop = scan->GetOpcode();
            if (sop == IR::Opcode::Void) {
                continue;
            }
            if (sop == IR::Opcode::A64SetNZCV || sop == IR::Opcode::A64SetNZCVRaw) {
                nzcv_overwritten = true;
                break;
            }
            if (IR::ReadsFromCPSR(sop)) {
                if (sop == IR::Opcode::ConditionalSelect32 || sop == IR::Opcode::ConditionalSelect64) {
                    const IR::Cond cond = scan->GetArg(0).GetCond();
                    csel_consumers.push_back(&*scan);
                    if (flags_still_live) {
                        any_consumer_live_flags = true;
                        if (FpCondNeedsDirect(cond)) {
                            need_direct = true;
                        }
                        if (FpCondNeedsSwapped(cond)) {
                            need_swapped = true;
                        }
                    } else {
                        all_consumers_live_flags = false;
                    }
                    // Live FP-flag ConditionalSelect preserves host EFLAGS for subsequent consumers.
                } else {
                    non_csel_cpsr_read = true;
                    all_consumers_live_flags = false;
                    flags_still_live = false;
                }
            } else {
                if (!CannotExitBlockEarly(sop, conf)) {
                    early_exit_or_unknown = true;
                }
                if (flags_still_live && !PreservesHostFlags(*scan, flags_opt, true)) {
                    flags_still_live = false;
                }
            }
        }

        if (!nzcv_overwritten && !conf.enable_cycle_counting && flags_still_live) {
            if (const auto* term_if = std::get_if<IR::Term::If>(&block.terminal)) {
                if (term_if->if_ != IR::Cond::AL && term_if->if_ != IR::Cond::NV) {
                    any_consumer_live_flags = true;
                    if (FpCondNeedsDirect(term_if->if_)) {
                        need_direct = true;
                    }
                    if (FpCondNeedsSwapped(term_if->if_)) {
                        need_swapped = true;
                    }
                }
            }
        }

        const bool nzcv_is_dead = nzcv_overwritten && !early_exit_or_unknown && !non_csel_cpsr_read;

        // Mode 1: dead cpsr_nzcv + single XMM FCSEL => AVX vcmpss/vcmpsd + vblendvps/vblendvpd.
        // Works even across intervening fmul/fdiv/ldr that clobber host EFLAGS!
        if (nzcv_is_dead && scalar_fp_xmm && csel_consumers.size() == 1) {
            IR::Inst* const csel = csel_consumers[0];
            const IR::Cond cond = csel->GetArg(0).GetCond();
            if (cond != IR::Cond::AL && cond != IR::Cond::NV && IsScalarFpSelect(*csel)) {
                EmitContext::FcmpPlan plan{};
                plan.cmp_inst = &*it;
                plan.set_inst = &*set_it;
                plan.csel_inst = csel;
                plan.kind = EmitContext::FcmpActionKind::XmmMask;
                plan.vcmp_imm = FpCondToVcmpImm(cond, it->GetArg(2).GetU1());
                plan.is_64bit = is_64bit;
                ctx.fcmp_plans.push_back(plan);
                continue;
            }
        }

        // Mode 2a: dead cpsr_nzcv + all consumers served by live ucomis*/comis* EFLAGS (0 NZCV pack!).
        if (nzcv_is_dead && all_consumers_live_flags && !(need_direct && need_swapped)) {
            EmitContext::FcmpPlan plan{};
            plan.cmp_inst = &*it;
            plan.set_inst = &*set_it;
            plan.kind = EmitContext::FcmpActionKind::LiveFlagsDead;
            plan.flags_mode = need_swapped ? EmitContext::FpFlagsMode::Swapped : EmitContext::FpFlagsMode::Direct;
            plan.is_64bit = is_64bit;
            ctx.fcmp_plans.push_back(plan);
            continue;
        }

        // Mode 2b: cpsr_nzcv live (or non-fused reader) + live-EFLAGS consumer => EFLAGS-preserving pack.
        if (any_consumer_live_flags) {
            EmitContext::FcmpPlan plan{};
            plan.cmp_inst = &*it;
            plan.set_inst = &*set_it;
            plan.kind = EmitContext::FcmpActionKind::LiveFlagsStore;
            plan.flags_mode = (need_swapped && !need_direct) ? EmitContext::FpFlagsMode::Swapped
                                                             : EmitContext::FpFlagsMode::Direct;
            plan.is_64bit = is_64bit;
            ctx.fcmp_plans.push_back(plan);
            continue;
        }
    }
}

bool FlagsOptEnabled() {
    static const bool enabled = [] {
        const bool on = EnvSwitch("HEADCHI_JIT_FLAGS") != 0;
        if (on) {
            LOG_INFO(Core_ARM, "HEADCHI_JIT_FLAGS=1: fused CBZ/TBZ CheckBit, live host flags in CSEL, extended flag preservation");
        }
        return on;
    }();
    return enabled;
}

// Compact links put their stubs in far code. Shared Field runs used about four
// bytes there per byte of near code. Leave room for the shared clear reserve in
// both regions. Keep the original split for smaller caches and other link modes.
constexpr size_t FarRegionSize(size_t total, bool shared_compact) {
    return shared_compact && total >= (size_t{512} << 20) ? total / 4 * 3 : total / 8 * 3;
}

static_assert(FarRegionSize(512ull << 20, true) == (384ull << 20));
static_assert(FarRegionSize(512ull << 20, false) == (192ull << 20));
static_assert(FarRegionSize(128ull << 20, true) == (48ull << 20));

}  // namespace

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface, SharedCode* shared)
        : EmitX64(code), conf(conf)
        , fast_dispatch_set_size{Dispatch4WayBits() != 0 ? fast_dispatch_ways : 1}
        , fast_dispatch_table_size{size_t{1} << (Dispatch4WayBits() != 0
              ? Dispatch4WayBits()
              : FastDispatchTableBits(fast_dispatch_table_default_bits, fast_dispatch_table_min_bits,
                                      fast_dispatch_table_default_bits, 1))}
        , fast_dispatch_table_mask{u32((fast_dispatch_table_size - 1) * sizeof(FastDispatchEntry)) &
                                   ~u32(fast_dispatch_set_size * sizeof(FastDispatchEntry) - 1)}
        , fast_dispatch_table{AllocateFastDispatchTable(fast_dispatch_table_size)}
        , jit_interface{jit_interface} {
    // Fritchii: the per-site caches fall back on the fast dispatch table.
    indirect_cache_mode = conf.HasOptimization(OptimizationFlag::FastDispatch) ? IndirectCacheMode() : 0;
    // Fritchii (FRITCHII_JIT_SHARED_FASTMEM_MARKS): one marker set per process (fastmem arena).
    if (conf.fastmem_pointer) {
        shared_fastmem_marks = SharedFastmemMarksFor(reinterpret_cast<const void*>(*conf.fastmem_pointer));
    }
    omit_frame_pointer = OmitFramePointer();
    host_call_return = HostCallReturnActive(conf);
    // Fritchii: the debug output between instructions calls out and clobbers the flags.
    flag_branch_mode = conf.very_verbose_debugging_output ? 0 : FlagBranchMode();
    // Fritchii (FRITCHII_JIT_PIN_STATS): its counts are incs, which write the flags.
    pin_stats = PinStatsMode();
    if (pin_stats) {
        flag_branch_mode = 0;
    }
    flags_opt = (conf.very_verbose_debugging_output || pin_stats) ? false : FlagsOptEnabled();
    fcmp_fuse = (conf.very_verbose_debugging_output || pin_stats) ? false : FcmpFuseEnabled();
    if (indirect_cache_mode != 0) {
        indirect_slots.reset(new FastDispatchEntry[indirect_slot_capacity]);
    }
    // Fritchii (FRITCHII_JIT_STATE_REFS): the per-core addresses this emitter owns, before any
    // code that uses them; Jit::Impl copies them all into the state block.
    state_refs = code.StateRefsMode();
    if (state_refs != 0) {
        code.SetCoreRef(CoreRef::Conf, u64(reinterpret_cast<uintptr_t>(&this->conf)));
        code.SetCoreRef(CoreRef::FastDispatchTable, u64(reinterpret_cast<uintptr_t>(fast_dispatch_table.get())));
        code.SetCoreRef(CoreRef::IndirectSlots, u64(reinterpret_cast<uintptr_t>(indirect_slots.get())));
        code.SetCoreRef(CoreRef::IndirectCounters, u64(reinterpret_cast<uintptr_t>(indirect_counters.data())));
    }
    if (state_refs == 2) {
        // The scan's targets: this core's objects (Jit::Impl adds the JIT object, which holds
        // the state block, the code object and this emitter).
        AddStateRefScanRange(conf.callbacks, sizeof(void*), "callbacks");
        AddStateRefScanRange(conf.tpidr_el0, sizeof(u64), "tpidr_el0");
        AddStateRefScanRange(conf.tpidrro_el0, sizeof(u64), "tpidrro_el0");
        const StateRefConfig& refs = code.StateRefs();
        AddStateRefScanRange(reinterpret_cast<const void*>(refs.values[size_t(CoreRef::MonitorAddress)]), sizeof(u64), "own monitor address");
        AddStateRefScanRange(reinterpret_cast<const void*>(refs.values[size_t(CoreRef::MonitorValue)]), 16, "own monitor value");
        AddStateRefScanRange(conf.inline_cntpct_last, conf.inline_cntpct_last ? sizeof(u64) : 0, "inline cntpct last read");
        AddStateRefScanRange(this, sizeof(*this), "emitter");
        AddStateRefScanRange(fast_dispatch_table.get(), fast_dispatch_table_size * sizeof(FastDispatchEntry), "fast dispatch table");
        AddStateRefScanRange(indirect_slots.get(), indirect_slots ? indirect_slot_capacity * sizeof(FastDispatchEntry) : 0, "indirect slots");
    }
    // Fritchii (FRITCHII_JIT_PIN): BlockOfCode holds the pins; everything emitted from here runs
    // with them loaded (the exception handler's code, emitted by the base, does not).
    pin_host_index.fill(-1);
    for (const PinnedRegister& pin : code.Pins().regs) {
        const size_t index = pin.state_offset == offsetof(A64JitState, sp)
                                 ? 31
                                 : (pin.state_offset - offsetof(A64JitState, reg)) / sizeof(u64);
        pin_host_index[index] = pin.host.getIdx();
    }
    pin_verify = code.Pins().verify;
    pin_shadow = code.Pins().shadow;  // FRITCHII_JIT_VERIFY=2
    if (pin_shadow) {
        for (const PinnedRegister& pin : code.Pins().regs) {
            pin_shadow_offset[size_t(pin.poison & 31)] = pin.shadow_offset;  // low half = register
        }
    }
    code.SetPinCallHook(true);
    GenMemory128Accessors();
    GenFastmemFallbacks();
    GenSdkFaultRetStub();
    GenCntpctFallback();
    GenTerminalHandlers();
    shared_code = shared;
    if (FarCodeEnabled() && code.GetTotalCodeSize() >= (size_t{64} << 20)) {
        // SharedCodeRefusal requires compact links when block linking is enabled.
        const bool shared_compact = shared_code && conf.HasOptimization(OptimizationFlag::BlockLinking);
        code.EnableFarCode(FarRegionSize(code.GetTotalCodeSize(), shared_compact));
        far_code = true;
    }
    // Fritchii (FRITCHII_JIT_CHAIN): the halt checks it moves stand in for cycle counting's
    // checks too, so not with cycle counting; compact links need the far region for their stubs.
    if (const int chain = ChainBits(); chain != 0 && conf.HasOptimization(OptimizationFlag::BlockLinking)) {
        if (conf.enable_cycle_counting) {
            LOG_WARNING(Core_ARM, "FRITCHII_JIT_CHAIN={} is off with cycle counting", chain);
        } else {
            backward_halt_checks = (chain & 2) != 0;
            if ((chain & 5) != 0) {
                if (far_code) {
                    compact_links = true;
                    chain_successors = (chain & 1) != 0;
                } else if (conf.processor_id == 0) {
                    LOG_WARNING(Core_ARM, "FRITCHII_JIT_CHAIN={}: compact links and chaining need FRITCHII_JIT_FAR_CODE=1, off", chain);
                }
            }
        }
    }
    code.PreludeComplete();
    ClearFastDispatchTable();

    if (conf.fastmem_pointer.has_value()) {
        exception_handler.SetFastmemCallback([this](u64 rip_) {
            return FastmemCallback(rip_);
        });
    }
}

A64EmitX64::~A64EmitX64() {
    if (state_refs == 2 && state_ref_blocks != 0) {
        LogStateRefs("at the end");
    }
}

// Fritchii: a throw here (an Xbyak error) used to end the process without a word: it is called
// from generated code (the dispatcher's block lookup), whose frames the unwinder cannot cross.
A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block, bool chained) noexcept try {
    if (conf.very_verbose_debugging_output) [[unlikely]] {
        std::puts(IR::DumpBlock(block).c_str());
    }

    code.EnableWriting();
    this->reg_alloc.Reset([this] {
        std::bitset<32> gprs = any_gpr;
        if (conf.fastmem_pointer)
            gprs.reset(size_t(HostLoc::R13));
        if (conf.page_table)
            gprs.reset(size_t(HostLoc::R14));
        for (const PinnedRegister& pin : code.Pins().regs)  // Fritchii (FRITCHII_JIT_PIN)
            gprs.reset(size_t(pin.host.getIdx()));
        return gprs;
    }(), any_xmm, host_call_return ? std::optional<s32>{s32(offsetof(A64JitState, spill))} : std::nullopt);
    call_return_target.reset();

    A64EmitContext ctx{conf, reg_alloc, block, shared_labels};
    // Fritchii: FRITCHII_JIT_FLAG_BRANCH. The block entry's flags are the dispatcher's or the
    // previous block's, never recorded.
    const bool track_host_flags = flag_branch_mode != 0 || flags_opt || fcmp_fuse;
    ctx.track_host_flags = track_host_flags;
    ctx.flags_opt = flags_opt;
    ctx.fcmp_fuse = fcmp_fuse;
    if (fcmp_fuse) {
        AnalyzeFcmpFusion(block, ctx, conf, flags_opt, code.HasHostFeature(HostFeature::AVX));
    }
    // Headchii (HEADCHI_JIT_FLAGS): fuse a trailing single-use IsZero32/IsZero64/TestBit ->
    // A64SetCheckBit -> Term::CheckBit directly onto host ZF/CF without materializing the byte.
    if (flags_opt && !conf.enable_cycle_counting && std::holds_alternative<IR::Term::CheckBit>(block.terminal)) {
        for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
            if (it->GetOpcode() == IR::Opcode::A64SetCheckBit) {
                const IR::Value arg = it->GetArg(0);
                if (!arg.IsImmediate()) {
                    IR::Inst* const src = arg.GetInst();
                    const auto sop = src->GetOpcode();
                    if (src->UseCount() == 1 &&
                        (sop == IR::Opcode::IsZero32 || sop == IR::Opcode::IsZero64 || sop == IR::Opcode::TestBit) &&
                        !src->GetArg(0).IsImmediate()) {
                        bool ok = false;
                        for (auto it2 = std::next(it); it2 != block.instructions.rend(); ++it2) {
                            if (&*it2 == src) {
                                ok = true;
                                break;
                            }
                            if (it2->GetOpcode() == IR::Opcode::A64SetCheckBit || !PreservesHostFlags(*it2, true)) {
                                break;
                            }
                        }
                        if (ok) {
                            ctx.fused_check_bit_src = src;
                            ctx.fused_check_bit_set = &*it;
                        }
                    }
                }
                break;
            }
            if (!PreservesHostFlags(*it, true)) {
                break;
            }
        }
    }
    // Headchii (HEADCHI_JIT_ZEXT, boot, default 0): skip redundant zero-extensions.
    static const bool zext_opt = [] {
        const bool on = EnvSwitch("HEADCHI_JIT_ZEXT") != 0;
        if (on) {
            LOG_INFO(Core_ARM, "HEADCHI_JIT_ZEXT=1: eliminating redundant zero-extensions and bitfield masks");
        }
        return on;
    }();
    ctx.zext_opt = zext_opt;

    // Start emitting.
    if (!chained) {
        code.align();
    }
    const auto* const entrypoint = code.getCurr();
    // Fritchii: FRITCHII_JIT_NO_FRAME_POINTER leaves rbp as the dispatcher set it (no block
    // allocates rbp either way, reg_alloc.cpp): only stack walkers that follow rbp see a change.
    if (!omit_frame_pointer) {
        code.mov(code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)], rbp);
        code.lea(rbp, code.ptr[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer) - 8]);
    }
    const SdkNativeKind sdk_native = pending_sdk_native;
    pending_sdk_native = SdkNativeKind::None;
    const u32 sdk_native_bytes = sdk_native != SdkNativeKind::None ? EmitSdkNativeFastPath(ctx, sdk_native) : 0u;

    DEBUG_ASSERT(block.GetCondition() == IR::Cond::AL);
    typedef void (EmitX64::*EmitHandlerFn)(EmitContext& context, IR::Inst* inst);
    constexpr EmitHandlerFn opcode_handlers[] = {
#define OPCODE(name, type, ...) &EmitX64::Emit##name,
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };
    typedef void (A64EmitX64::*A64EmitHandlerFn)(A64EmitContext& context, IR::Inst* inst);
    constexpr A64EmitHandlerFn a64_handlers[] = {
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) &A64EmitX64::EmitA64##name,
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    };

    for (auto& inst : block.instructions) {
        auto const opcode = inst.GetOpcode();
        ctx.host_flags_set_here = false;
        // Call the relevant Emit* member function.
        switch (opcode) {
#define OPCODE(name, type, ...) case IR::Opcode::name: goto opcode_branch;
#define A32OPC(name, type, ...)
#define A64OPC(name, type, ...) case IR::Opcode::A64##name: goto a64_branch;
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
        default:
            UNREACHABLE();
        }
opcode_branch:
        // PushRSB has an A64 version (the opcode table holds EmitX64's non-virtual pointer).
        if (opcode == IR::Opcode::PushRSB) {
            EmitPushRSB(ctx, &inst);
        } else {
            (this->*opcode_handlers[size_t(opcode)])(ctx, &inst);
        }
        goto finish_this_inst;
a64_branch:
        (this->*a64_handlers[size_t(opcode) - std::size(opcode_handlers)])(ctx, &inst);
finish_this_inst:
        ctx.reg_alloc.EndOfAllocScope();
        // Fritchii (FRITCHII_JIT_FLAG_BRANCH): an instruction that neither recorded the flags it
        // left nor is known to leave them alone ends what the record says.
        if (track_host_flags && !ctx.host_flags_set_here && !PreservesHostFlags(inst, flags_opt, fcmp_fuse)) {
            ctx.HostFlagsUnknown();
        }
#ifndef NDEBUG
        if (conf.very_verbose_debugging_output)
            EmitVerboseDebuggingOutput(reg_alloc);
#endif
    }

    reg_alloc.AssertNoMoreUses();
    if (conf.enable_cycle_counting)
        EmitAddCycles(block.CycleCount());
    if (!omit_frame_pointer) {
        code.mov(rbp, code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)]);
    }
    // Fritchii (FRITCHII_JIT_FLAG_BRANCH): between the last instruction and the terminal only the
    // rbp mov above runs, unless cycle counting's sub (which writes the flags) does.
    terminal_nzcv_in_host_flags = track_host_flags && !conf.enable_cycle_counting && ctx.guest_nzcv_in_host_flags;
    terminal_check_bit_in_host_zf = flag_branch_mode >= 2 && !conf.enable_cycle_counting && ctx.check_bit_in_host_zf;
    terminal_check_bit_host_flag = (flag_branch_mode >= 2 || flags_opt) && !conf.enable_cycle_counting
                                       ? ctx.check_bit_host_flag
                                       : EmitContext::CheckBitHostFlag::None;
    terminal_fp_flags = (fcmp_fuse && !conf.enable_cycle_counting && ctx.guest_fp_in_host_flags)
                            ? ctx.host_flags_fp_mode
                            : EmitContext::FpFlagsMode::None;
    current_end_location = block.EndLocation();
    chain_target.reset();
    const auto should_emit_host_call = [](const IR::Term::Terminal& terminal) {
        // Emit a host call frame only for actual guest call terminals (BL -> LinkBlockFast,
        // BLR/BLRA -> FastDispatchHint). Skip SVC blocks (CheckHalt{PopRSBHint{}}), which push
        // RSB solely for the legacy software RSB and would otherwise discard or leak a frame.
        const auto* const leaf = std::get_if<IR::Term::LeafTerminal>(&terminal);
        if (leaf == nullptr) {
            return false;
        }
        return std::holds_alternative<IR::Term::LinkBlockFast>(*leaf) ||
               std::holds_alternative<IR::Term::LinkBlock>(*leaf) ||
               std::holds_alternative<IR::Term::FastDispatchHint>(*leaf);
    };
    if (call_return_target && !ctx.IsSingleStep() && should_emit_host_call(block.terminal)) {
        // EmitHostCall runs cmp rsp, [host_stack_limit], which writes host flags.
        terminal_nzcv_in_host_flags = false;
        terminal_check_bit_in_host_zf = false;
        terminal_check_bit_host_flag = EmitContext::CheckBitHostFlag::None;
        terminal_fp_flags = EmitContext::FpFlagsMode::None;
        EmitHostCall(*call_return_target);
    }
    call_return_target.reset();
    EmitTerminal(block.terminal, ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());
    terminal_nzcv_in_host_flags = false;
    terminal_check_bit_in_host_zf = false;
    terminal_check_bit_host_flag = EmitContext::CheckBitHostFlag::None;
    terminal_fp_flags = EmitContext::FpFlagsMode::None;
    if (chain_target && code.getCurr() != chain_slot_end) {
        chain_target.reset(); // something follows the last slot
    }
    last_far_entry = nullptr;
    last_far_size = 0;
    if (far_code) {
        // Fritchii (FRITCHII_JIT_FAR_CODE): the terminal ends in a jump; the slow paths go to the
        // far region (their jumps from the block are near jumps, their jumps back go to labels
        // already defined), so the next block follows this one's terminal.
        if (!ctx.deferred_emits.empty()) {
            code.SwitchToFarCode();
            last_far_entry = code.getCurr();
            for (auto& deferred_emit : ctx.deferred_emits)
                deferred_emit();
            code.int3();
            last_far_size = size_t(code.getCurr() - static_cast<const u8*>(last_far_entry));
            code.SwitchToNearCode();
        }
    } else {
        code.int3();
        for (auto& deferred_emit : ctx.deferred_emits)
            deferred_emit();
        code.int3();
    }

    const size_t size = size_t(code.getCurr() - entrypoint);

    const A64::LocationDescriptor descriptor{block.Location()};
    const A64::LocationDescriptor end_location{block.EndLocation()};

    u64 range_end = end_location.PC() - 1;
    if (sdk_native_bytes != 0) {
        const u64 sdk_end = descriptor.PC() + u64(sdk_native_bytes) - 1;
        if (sdk_end >= descriptor.PC() && (end_location.PC() <= descriptor.PC() || sdk_end > range_end)) {
            range_end = sdk_end;
        }
    }
    const auto range = boost::icl::discrete_interval<u64>::closed(descriptor.PC(), range_end);
    block_ranges.AddRange(range, descriptor);

    auto bdesc = RegisterBlock(descriptor, entrypoint, size);
    if (state_refs == 2) [[unlikely]] {
        // Fritchii (FRITCHII_JIT_STATE_REFS=2): what of this core the block's bytes still hold.
        if (!state_ref_prelude_scanned) {
            state_ref_prelude_scanned = true;
            const u8* const prelude = code.getCode();
            state_ref_prelude_hits = ScanStateRefs(prelude, size_t(static_cast<const u8*>(code.GetCodeBegin()) - prelude), 0, "prelude");
        }
        size_t hits = ScanStateRefs(static_cast<const u8*>(entrypoint), size, descriptor.PC(), "block");
        if (last_far_size != 0) {
            hits += ScanStateRefs(static_cast<const u8*>(last_far_entry), last_far_size, descriptor.PC(), "far part of block");
        }
        ++state_ref_blocks;
        if (hits != 0) {
            ++state_ref_hit_blocks;
            state_ref_hits += hits;
        }
        if (state_ref_blocks >= state_ref_next_log || (hits != 0 && state_ref_hit_blocks == 1)) {
            LogStateRefs("so far");
            while (state_ref_next_log <= state_ref_blocks) {
                state_ref_next_log *= 2;
            }
        }
    }
    code.DisableWriting();
    shared_labels.clear();
    return bdesc;
} catch (const std::exception& error) {
    ::Common::Log::FmtCrashMessage(__FILE__, __LINE__, __func__,
                                   "JIT emit of block {:#x} (core {}) threw: {}; indirect sites {}",
                                   A64::LocationDescriptor{block.Location()}.PC(), conf.processor_id,
                                   error.what(), indirect_slots_used.load(std::memory_order_relaxed));
    std::abort();
}

void A64EmitX64::ClearCache() {
    EmitX64::ClearCache();
    block_ranges.ClearCache();
    if (shared_code) {
        // Fritchii (FRITCHII_JIT_SHARED): the tables and slots are per core (and this emitter's
        // are one core's); each core empties its own when it sees the clear.
        indirect_slots_used.store(0, std::memory_order_relaxed);
    } else {
        ClearFastDispatchTable();
        ClearIndirectSlots(true);
    }
    fastmem_patch_info.clear();
    link_stubs.clear();
    halt_stubs.clear();
    chain_target.reset();
    call_return_target.reset();
}

std::optional<IR::LocationDescriptor> A64EmitX64::ChainCandidate() const {
    if (!chain_successors || !chain_target || code.getCurr() != chain_slot_end) {
        return std::nullopt;
    }
    return chain_target;
}

CodePtr A64EmitX64::UnlinkedJumpTarget(const IR::LocationDescriptor& target_desc) {
    const auto stub = link_stubs.find(target_desc.Value());
    return stub != link_stubs.end() ? stub->second : nullptr;
}

CodePtr A64EmitX64::LinkStub(const IR::LocationDescriptor& target) {
    if (const auto it = link_stubs.find(target.Value()); it != link_stubs.end()) {
        return it->second;
    }
    code.SwitchToFarCode();
    const CodePtr stub = code.getCurr();
    code.mov(rax, A64::LocationDescriptor{target}.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.jmp(code.GetReturnFromRunCodeAddress(), code.T_NEAR);
    code.SwitchToNearCode();
    link_stubs.emplace(target.Value(), stub);
    return stub;
}

CodePtr A64EmitX64::HaltStub(const IR::LocationDescriptor& target) {
    if (const auto it = halt_stubs.find(target.Value()); it != halt_stubs.end()) {
        return it->second;
    }
    code.SwitchToFarCode();
    const CodePtr stub = code.getCurr();
    code.mov(rax, A64::LocationDescriptor{target}.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
    code.SwitchToNearCode();
    halt_stubs.emplace(target.Value(), stub);
    return stub;
}

void A64EmitX64::EmitFritchiiLink(const IR::LocationDescriptor& target, IR::LocationDescriptor initial_location, bool checked_by_default) {
    // FRITCHII_JIT_CHAIN=2: only a link that can close a loop checks for a halt.
    const bool checked = backward_halt_checks
                           ? A64::LocationDescriptor{target}.PC() <= A64::LocationDescriptor{initial_location}.PC()
                           : checked_by_default;
    const auto next_bb = GetBasicBlock(target);
    if (compact_links) {
        // Both stubs exist before the slot is recorded: Unpatch rewrites it to the link stub.
        static_cast<void>(LinkStub(target));
        if (checked) {
            const CodePtr halt_stub = HaltStub(target);
            code.cmp(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
            code.jne(halt_stub);
        }
        if (shared_code) {
            AlignPatchField(1, 4);  // Fritchii (FRITCHII_JIT_SHARED): the jump's rel32
        }
        AddPatchLocation(target, EmitX64::PatchKind::Jmp);
        EmitPatchJmp(target, next_bb ? next_bb->entrypoint : nullptr);
        chain_target = target;
        chain_slot_end = code.getCurr();
        return;
    }
    if (checked) {
        // LinkBlock's shape.
        code.cmp(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
        AddPatchLocation(target, EmitX64::PatchKind::Jz);
        if (next_bb) {
            EmitPatchJz(target, next_bb->entrypoint);
        } else {
            EmitPatchJz(target);
        }
        code.mov(rax, A64::LocationDescriptor{target}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.ForceReturnFromRunCode();
    } else {
        // LinkBlockFast's shape.
        AddPatchLocation(target, EmitX64::PatchKind::Jmp);
        if (next_bb) {
            EmitPatchJmp(target, next_bb->entrypoint);
        } else {
            EmitPatchJmp(target);
        }
    }
}

void A64EmitX64::InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges) {
    // Fritchii: a slot may hold a block just removed; the table entries go one by one (Unpatch),
    // the slots all go once after (code removal is rare, they refill from the table).
    indirect_bulk_invalidation = true;
    if (::Common::Nx2Hitch::SplitEnabled()) {
        // Fritchii (FRITCHII_HITCH_SPLIT): how much game code the invalidation drops, and when.
        const u64 begin = ::Common::Nx2Hitch::NowNs();
        const auto dropped = block_ranges.InvalidateRanges(ranges);
        const u64 blocks = dropped.size();
        InvalidateBasicBlocks(dropped);
        if (blocks != 0) {
            ::Common::Nx2Hitch::AddCount(::Common::Nx2Hitch::Cause::CodeDropRange,
                                         ::Common::Nx2Hitch::NowNs() - begin, blocks);
        }
    } else {
        InvalidateBasicBlocks(block_ranges.InvalidateRanges(ranges));
    }
    indirect_bulk_invalidation = false;
    if (!shared_code) {
        ClearIndirectSlots(false);  // FRITCHII_JIT_SHARED: each core empties its own
    }
}

A64EmitX64::FastDispatchEntry* A64EmitX64::AllocateIndirectSlot() {
    const size_t used = indirect_slots_used.load(std::memory_order_relaxed);
    if (!indirect_slots || used >= indirect_slot_capacity) {
        return nullptr;
    }
    indirect_slots_used.store(used + 1, std::memory_order_relaxed);
    return &indirect_slots[used];
}

void A64EmitX64::ClearIndirectSlots(bool release) {
    if (!indirect_slots) {
        return;
    }
    std::fill_n(indirect_slots.get(), indirect_slots_used.load(std::memory_order_relaxed), FastDispatchEntry{});
    if (release) {
        indirect_slots_used.store(0, std::memory_order_relaxed);
    }
}

void A64EmitX64::EmitCalculateLocationDescriptor() {
    // This calculation has to match up with A64::LocationDescriptor::UniqueHash
    code.mov(rdi, qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
    code.mov(rcx, A64::LocationDescriptor::pc_mask);
    code.and_(rcx, rdi);
    code.mov(ebx, dword[code.ABI_JIT_PTR + offsetof(A64JitState, fpcr)]);
    code.and_(ebx, A64::LocationDescriptor::fpcr_mask);
    code.shl(rbx, A64::LocationDescriptor::fpcr_shift);
    code.or_(rbx, rcx);
}

void A64EmitX64::LogIndirectCounters() {
    LogIndirectCounters(indirect_counters.data(), indirect_log, conf.processor_id);
}

void A64EmitX64::LogIndirectCounters(const u64* counters, IndirectLog& log, unsigned core) {
    std::array<u64, IndirectCounterCount> now_counters;
    std::copy_n(counters, size_t(IndirectCounterCount), now_counters.begin());
    const size_t sites = indirect_slots_used.load(std::memory_order_relaxed);
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (log.log_ns == 0) {
        log.log_ns = now;
        log.logged = now_counters;
        return;
    }
    if (now - log.log_ns < 10'000'000'000LL) {
        return;
    }
    const double seconds = double(now - log.log_ns) / 1e9;
    std::array<u64, IndirectCounterCount> d{};
    for (size_t i = 0; i < IndirectCounterCount; ++i) {
        d[i] = now_counters[i] - log.logged[i];
    }
    const auto share = [](u64 part, u64 whole) {
        return whole == 0 ? 0.0 : 100.0 * double(part) / double(whole);
    };
    if (indirect_cache_mode == 1) {
        LOG_INFO(Core_ARM,
                 "JIT indirect sites (FRITCHII_JIT_INDIRECT_CACHE=1) core {} {:.1f} s: indirect "
                 "branches {:.0f}/s, same target as the site's last {:.1f}%; returns {:.0f}/s, same "
                 "target as the site's last {:.1f}%, return buffer hits {:.1f}%; sites {}",
                 core, seconds, double(d[IndirectRuns]) / seconds,
                 share(d[IndirectSameTarget], d[IndirectRuns]), double(d[ReturnRuns]) / seconds,
                 share(d[ReturnSameTarget], d[ReturnRuns]), share(d[ReturnRsbHits], d[ReturnRuns]),
                 sites);
    } else {
        LOG_INFO(Core_ARM,
                 "JIT indirect sites (FRITCHII_JIT_INDIRECT_CACHE={}) core {} {:.1f} s: slot misses "
                 "{:.0f}/s; sites {}",
                 indirect_cache_mode, core, seconds, double(d[SlotMisses]) / seconds,
                 sites);
    }
    log.log_ns = now;
    log.logged = now_counters;
}

void A64EmitX64::ClearFastDispatchTable() {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        std::fill_n(fast_dispatch_table.get(), fast_dispatch_table_size, FastDispatchEntry{});
    }
}

void A64EmitX64::GenTerminalHandlers() {
    // PC ends up in rcx, location_descriptor ends up in rbx
    //static_assert(ABI_ALL_CALLEE_SAVE.test(size_t(HostLoc::R12)));
    const auto calculate_location_descriptor = [this] {
        // TODO: Optimization is available here based on known state of fpcr.
        EmitCalculateLocationDescriptor();
    };

    Xbyak::Label fast_dispatch_cache_miss;
    Xbyak::Label rsb_cache_miss;

    code.align();
    terminal_handler_pop_rsb_hint = code.getCurr<const void*>();
    calculate_location_descriptor();
    code.mov(eax, dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)]);
    code.sub(eax, 1);
    code.and_(eax, u32(code.GetJitStateInfo().rsb_ptr_mask));
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)], eax);
    code.cmp(rbx, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_location_descriptors) + rax * sizeof(u64)]);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.jne(rsb_cache_miss, code.T_NEAR);
    } else {
        code.jne(code.GetReturnFromRunCodeAddress());
    }
    code.mov(rax, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_codeptrs) + rax * sizeof(u64)]);
    code.jmp(rax);
    PerfMapRegister(terminal_handler_pop_rsb_hint, code.getCurr(), "a64_terminal_handler_pop_rsb_hint");

    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.align();
        terminal_handler_fast_dispatch_hint = code.getCurr<const void*>();
        calculate_location_descriptor();
        code.L(rsb_cache_miss);
        terminal_handler_fast_dispatch_after_calc = code.getCurr<const void*>();
        code.MovCoreRef(r8, CoreRef::FastDispatchTable, u64(fast_dispatch_table.get()));
        //code.mov(r12, qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        code.mov(r12, rbx);
        if (code.HasHostFeature(HostFeature::SSE42)) {
            code.crc32(r12, r8);
        }
        code.and_(r12d, fast_dispatch_table_mask);
        code.lea(r12, ptr[r8 + r12]);
        if (fast_dispatch_set_size > 1) {
            for (size_t way = 0; way < fast_dispatch_set_size; ++way) {
                const size_t entry = way * sizeof(FastDispatchEntry);
                Xbyak::Label next_way;
                code.cmp(rbx, qword[r12 + entry + offsetof(FastDispatchEntry, location_descriptor)]);
                code.jne(way + 1 < fast_dispatch_set_size ? next_way : fast_dispatch_cache_miss, code.T_NEAR);
                code.jmp(ptr[r12 + entry + offsetof(FastDispatchEntry, code_ptr)]);
                code.L(next_way);
            }
        } else {
            code.cmp(rbx, qword[r12 + offsetof(FastDispatchEntry, location_descriptor)]);
            code.jne(fast_dispatch_cache_miss, code.T_NEAR);
            code.jmp(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)]);
        }
        code.L(fast_dispatch_cache_miss);
        if (fast_dispatch_set_size > 1) {
            // Insert at way 0: older ways move down one and the oldest is dropped.
            for (size_t way = fast_dispatch_set_size - 1; way > 0; --way) {
                const size_t to = way * sizeof(FastDispatchEntry);
                const size_t from = to - sizeof(FastDispatchEntry);
                code.mov(rax, qword[r12 + from + offsetof(FastDispatchEntry, location_descriptor)]);
                code.mov(rcx, qword[r12 + from + offsetof(FastDispatchEntry, code_ptr)]);
                code.mov(qword[r12 + to + offsetof(FastDispatchEntry, location_descriptor)], rax);
                code.mov(qword[r12 + to + offsetof(FastDispatchEntry, code_ptr)], rcx);
            }
        }
        code.mov(qword[r12 + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        if (host_call_return) {
            // Compiling can clear the whole code cache, and guest call frames hold host return
            // addresses into it: drop them before LookupBlock (as the dispatcher does).
            code.mov(rsp, qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_base)]);
        }
        code.LookupBlock();
        code.mov(ptr[r12 + offsetof(FastDispatchEntry, code_ptr)], rax);
        code.jmp(rax);
        PerfMapRegister(terminal_handler_fast_dispatch_hint, code.getCurr(), "a64_terminal_handler_fast_dispatch_hint");

        code.align();
        // Fritchii (FRITCHII_JIT_STATE_REFS): called from C++ (no state register): the table
        // comes as the second argument instead of an immediate.
        if (state_refs != 0) {
            fast_dispatch_table_lookup_in = code.getCurr<FastDispatchEntry& (*)(u64, FastDispatchEntry*)>();
        } else {
            fast_dispatch_table_lookup = code.getCurr<FastDispatchEntry& (*)(u64)>();
            code.mov(code.ABI_PARAM2, u64(fast_dispatch_table.get()));
        }
        const void* const lookup_begin = code.getCurr<const void*>();
        if (code.HasHostFeature(HostFeature::SSE42)) {
            code.crc32(code.ABI_PARAM1, code.ABI_PARAM2);
        }
        code.and_(code.ABI_PARAM1.cvt32(), fast_dispatch_table_mask);
        code.lea(code.ABI_RETURN, code.ptr[code.ABI_PARAM2 + code.ABI_PARAM1]);
        code.ret();
        if (state_refs != 0) {
            PerfMapRegister(lookup_begin, code.getCurr(), "a64_fast_dispatch_table_lookup");
        } else {
            PerfMapRegister(fast_dispatch_table_lookup, code.getCurr(), "a64_fast_dispatch_table_lookup");
        }
    }

    // Fritchii: FRITCHII_JIT_INDIRECT_CACHE's shared parts (the sites are in EmitTerminalImpl).
    // Each ends in the fast dispatch handler right after its descriptor calculation, so what a
    // site's guest code reaches is decided by the same table and lookup as before.
    if (indirect_cache_mode == 1) {
        // Dry, rax = the site's slot: count a target equal to the site's last, then remember it.
        const auto count_same_target = [this](IndirectCounter runs, IndirectCounter same) {
            Xbyak::Label differs;
            code.MovCoreRef(r8, CoreRef::IndirectCounters, u64(indirect_counters.data()));
            code.inc(qword[r8 + runs * sizeof(u64)]);
            code.cmp(rbx, qword[rax + offsetof(FastDispatchEntry, location_descriptor)]);
            code.jne(differs);
            code.inc(qword[r8 + same * sizeof(u64)]);
            code.L(differs);
            code.mov(qword[rax + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        };

        code.align();
        terminal_handler_indirect_dry = code.getCurr<const void*>();
        calculate_location_descriptor();
        count_same_target(IndirectRuns, IndirectSameTarget);
        code.jmp(terminal_handler_fast_dispatch_after_calc);
        PerfMapRegister(terminal_handler_indirect_dry, code.getCurr(), "a64_terminal_handler_indirect_dry");

        if (conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
            // As terminal_handler_pop_rsb_hint, counting its hits (r8 still holds the counters).
            code.align();
            terminal_handler_pop_rsb_dry = code.getCurr<const void*>();
            calculate_location_descriptor();
            count_same_target(ReturnRuns, ReturnSameTarget);
            code.mov(eax, dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)]);
            code.sub(eax, 1);
            code.and_(eax, u32(code.GetJitStateInfo().rsb_ptr_mask));
            code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)], eax);
            code.cmp(rbx, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_location_descriptors) + rax * sizeof(u64)]);
            code.jne(terminal_handler_fast_dispatch_after_calc);
            code.inc(qword[r8 + ReturnRsbHits * sizeof(u64)]);
            code.mov(rax, qword[code.ABI_JIT_PTR + offsetof(A64JitState, rsb_codeptrs) + rax * sizeof(u64)]);
            code.jmp(rax);
            PerfMapRegister(terminal_handler_pop_rsb_dry, code.getCurr(), "a64_terminal_handler_pop_rsb_dry");
        }
    } else if (indirect_cache_mode >= 2) {
        // A site's slot did not match (rbx = descriptor, rax = slot): the table entry as the fast
        // dispatch handler finds it; on a table hit the slot takes it, else the handler's own
        // miss path (lookup, table refill) runs and the slot is filled at the next miss.
        code.align();
        terminal_handler_indirect_slot_miss = code.getCurr<const void*>();
        code.MovCoreRef(r8, CoreRef::IndirectCounters, u64(indirect_counters.data()));
        code.inc(qword[r8 + SlotMisses * sizeof(u64)]);
        code.MovCoreRef(r8, CoreRef::FastDispatchTable, u64(fast_dispatch_table.get()));
        code.mov(r12, rbx);
        if (code.HasHostFeature(HostFeature::SSE42)) {
            code.crc32(r12, r8);
        }
        code.and_(r12d, fast_dispatch_table_mask);
        code.lea(r12, ptr[r8 + r12]);
        if (fast_dispatch_set_size > 1) {
            Xbyak::Label hit;
            for (size_t way = 0; way < fast_dispatch_set_size; ++way) {
                const size_t entry = way * sizeof(FastDispatchEntry);
                Xbyak::Label next_way;
                code.cmp(rbx, qword[r12 + entry + offsetof(FastDispatchEntry, location_descriptor)]);
                code.jne(way + 1 < fast_dispatch_set_size ? next_way : fast_dispatch_cache_miss, code.T_NEAR);
                code.mov(rcx, qword[r12 + entry + offsetof(FastDispatchEntry, code_ptr)]);
                if (way + 1 < fast_dispatch_set_size) {
                    code.jmp(hit, code.T_SHORT);
                }
                code.L(next_way);
            }
            code.L(hit);
        } else {
            code.cmp(rbx, qword[r12 + offsetof(FastDispatchEntry, location_descriptor)]);
            code.jne(terminal_handler_fast_dispatch_after_calc);
            code.mov(rcx, qword[r12 + offsetof(FastDispatchEntry, code_ptr)]);
        }
        code.mov(qword[rax + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        code.mov(qword[rax + offsetof(FastDispatchEntry, code_ptr)], rcx);
        code.jmp(rcx);
        PerfMapRegister(terminal_handler_indirect_slot_miss, code.getCurr(), "a64_terminal_handler_indirect_slot_miss");
    }
}

void A64EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        return;
    }
    if (host_call_return) {
        call_return_target = IR::LocationDescriptor{inst->GetArg(0).GetU64()};
        return;
    }

    EmitX64::EmitPushRSB(ctx, inst);
}

Xbyak::Address A64EmitX64::CheckBitAddress() const {
    if (host_call_return) {
        return code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, check_bit)];
    }
    return code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)];
}

// Guest call frame (HEADCHI_JIT_HOST_CALL_RETURN=1), from the caller's rsp R down:
//   [R - 8]                   host return address: the landing jump right after `call`
//   [R - 16]                  location descriptor of the guest return address
//   [R - 16 - shadow, R - 16) Win64 shadow space for host calls the callee makes
// so the callee runs with rsp = R - HostCallFrameSize (48 B), 16-byte aligned like R.
void A64EmitX64::EmitHostCall(const IR::LocationDescriptor& return_target) {
    static_assert(HostCallFrameSize == 16 + ABI_SHADOW_SPACE);
    // Too deep (> HostCallMaxDepth) or frames left by mismatched returns: reset cleanly.
    code.cmp(rsp, qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_limit)]);
    code.cmovb(rsp, qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_base)]);
    Xbyak::Label frame;
    code.mov(rax, return_target.Value());
    code.call(frame);
    // Landing: a RET matching return_target popped the frame; rsp is R again.
    if (!conf.HasOptimization(OptimizationFlag::BlockLinking)) {
        code.mov(rax, A64::LocationDescriptor{return_target}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
    } else if (compact_links) {
        static_cast<void>(LinkStub(return_target));
        if (shared_code) {
            AlignPatchField(1, 4);
        }
        AddPatchLocation(return_target, PatchKind::Jmp);
        const auto next_bb = GetBasicBlock(return_target);
        EmitPatchJmp(return_target, next_bb ? next_bb->entrypoint : nullptr);
    } else if (shared_code) {
        // Shared code without compact_links: emit unpatched dispatch jump so EmitX64::Patch
        // never sees a non-atomic 22-byte PatchKind::Jmp site.
        EmitPatchJmp(return_target);
    } else {
        AddPatchLocation(return_target, PatchKind::Jmp);
        if (const auto next_bb = GetBasicBlock(return_target)) {
            EmitPatchJmp(return_target, next_bb->entrypoint);
        } else {
            EmitPatchJmp(return_target);
        }
    }
    code.L(frame);
    code.lea(rsp, ptr[rsp - (HostCallFrameSize - 8)]);
    code.mov(qword[rsp + ABI_SHADOW_SPACE], rax);
    // The terminal (the link or indirect jump to the callee) follows.
}

void A64EmitX64::EmitA64SetCheckBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    if (ctx.flags_opt && inst == ctx.fused_check_bit_set) {
        ASSERT(ctx.check_bit_host_flag == EmitContext::CheckBitHostFlag::ZF_Zero ||
               ctx.check_bit_host_flag == EmitContext::CheckBitHostFlag::CF_Set);
        ctx.host_flags_set_here = true;
        return;
    }
    const Xbyak::Reg8 to_store = ctx.reg_alloc.UseGpr(code, args[0]).cvt8();
    code.mov(CheckBitAddress(), to_store);
    if (flag_branch_mode >= 2 || flags_opt) {
        // Fritchii (FRITCHII_JIT_FLAG_BRANCH=2): ZF = (stored byte == 0), as the CheckBit
        // terminal's cmp byte, 0 would find it.
        code.test(to_store, to_store);
        ctx.HostFlagsHoldCheckBit(EmitContext::CheckBitHostFlag::ZF_NonZero);
    }
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr(code).cvt32();

    code.mov(nzcv_raw, dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)]);

    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pext(nzcv_raw, nzcv_raw, tmp);
        code.shl(nzcv_raw, 28);
    } else {
        code.and_(nzcv_raw, NZCV::x64_mask);
        code.imul(nzcv_raw, nzcv_raw, NZCV::from_x64_multiplier);
        code.and_(nzcv_raw, NZCV::arm_mask);
    }

    ctx.reg_alloc.DefineValue(code, inst, nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();

    code.shr(nzcv_raw, 28);
    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr(code).cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv_raw, nzcv_raw, tmp);
    } else {
        code.imul(nzcv_raw, nzcv_raw, NZCV::to_x64_multiplier);
        code.and_(nzcv_raw, NZCV::x64_mask);
    }
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    if (ctx.fcmp_fuse) {
        if (const auto* plan = ctx.FindFcmpPlanBySet(inst)) {
            if (plan->kind == EmitContext::FcmpActionKind::XmmMask) {
                // Dead cpsr_nzcv: skip GetArgumentInfo so cmp_inst's XMM mask stays live in RegAlloc
                // until the fused ConditionalSelect consumes it via UseDeferredValue.
                ctx.HostFlagsUnknown();
                return;
            }
            if (plan->kind == EmitContext::FcmpActionKind::LiveFlagsDead) {
                // Dead cpsr_nzcv: cmp_inst left ucomis*/comis* EFLAGS live and did not define a value.
                ASSERT(ctx.host_flags_fp == plan->cmp_inst && ctx.host_flags_fp_mode == plan->flags_mode);
                ctx.guest_nzcv_in_host_flags = false;
                ctx.guest_fp_in_host_flags = true;
                ctx.host_flags_set_here = true;
                return;
            }
        }
    }
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    // Fritchii (FRITCHII_JIT_FLAG_BRANCH): the guest NZCV becomes this value; it is in the host
    // flags when they hold this very value's snapshot.
    if (ctx.track_host_flags) {
        const IR::Value value = inst->GetArg(0);
        ctx.guest_nzcv_in_host_flags = !value.IsImmediate() && ctx.host_flags_nzcv != nullptr &&
                                       value.GetInst() == ctx.host_flags_nzcv;
        if (ctx.fcmp_fuse) {
            ctx.guest_fp_in_host_flags = !value.IsImmediate() && ctx.host_flags_fp != nullptr &&
                                         value.GetInst() == ctx.host_flags_fp;
        }
    }
    const Xbyak::Reg32 to_store = ctx.reg_alloc.UseScratchGpr(code, args[0]).cvt32();
    code.mov(dword[code.ABI_JIT_PTR + offsetof(A64JitState, cpsr_nzcv)], to_store);
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    EmitPinStat(size_t(reg), false);  // Fritchii (FRITCHII_JIT_PIN_STATS)
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();

    // Fritchii (FRITCHII_JIT_PIN): a pinned register's value is its host register's.
    if (const auto host = PinnedHost(size_t(reg))) {
        EmitPinnedReadCheck(ctx, size_t(reg), *host);
        code.mov(result, host->cvt32());
        ctx.reg_alloc.DefineValue(code, inst, result);
        return;
    }
    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    EmitPinStat(size_t(reg), false);  // Fritchii (FRITCHII_JIT_PIN_STATS)
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);

    if (const auto host = PinnedHost(size_t(reg))) {  // Fritchii (FRITCHII_JIT_PIN)
        EmitPinnedReadCheck(ctx, size_t(reg), *host);
        code.mov(result, *host);
        ctx.reg_alloc.DefineValue(code, inst, result);
        return;
    }
    code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm(code);
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    EmitPinStat(31, false);  // Fritchii (FRITCHII_JIT_PIN_STATS)
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (const auto host = PinnedHost(31)) {  // Fritchii (FRITCHII_JIT_PIN)
        EmitPinnedReadCheck(ctx, 31, *host);
        code.mov(result, *host);
        ctx.reg_alloc.DefineValue(code, inst, result);
        return;
    }
    code.mov(result, qword[code.ABI_JIT_PTR + offsetof(A64JitState, sp)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, dword[code.ABI_JIT_PTR + offsetof(A64JitState, fpcr)]);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, inst);
    code.mov(code.ABI_PARAM1, code.ABI_JIT_PTR);
    code.stmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    EmitPinStat(size_t(reg), true);  // Fritchii (FRITCHII_JIT_PIN_STATS)
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    // Fritchii (FRITCHII_JIT_PIN): the host register takes the value the qword store would
    // have (an imm32 sign extends in both, a register's low half zero extends); with
    // FRITCHII_JIT_VERIFY its copy gets it too (=1 the state block, =2 the shadow).
    if (const auto host = PinnedHost(size_t(reg))) {
        if (args[1].FitsInImmediateS32()) {
            code.mov(*host, u64(s64(args[1].GetImmediateS32())));
            if (pin_verify) {
                code.mov(PinnedCopy(size_t(reg), addr), args[1].GetImmediateS32());
            }
        } else {
            const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
            code.mov(host->cvt32(), to_store.cvt32());
            if (pin_verify) {
                code.mov(PinnedCopy(size_t(reg), addr), *host);
            }
        }
        return;
    }
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (ctx.zext_opt && !args[1].IsImmediate() && args[1].IsInGpr(ctx.reg_alloc) && IsZeroExtended32(inst->GetArg(1).GetInst())) {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
        code.mov(addr, to_store);
    } else {
        // TODO: zext tracking, xmm variant
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(code, args[1]);
        code.mov(to_store.cvt32(), to_store.cvt32());
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    EmitPinStat(size_t(reg), true);  // Fritchii (FRITCHII_JIT_PIN_STATS)
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (const auto host = PinnedHost(size_t(reg))) {  // Fritchii (FRITCHII_JIT_PIN)
        EmitPinnedSet(ctx, size_t(reg), *host, addr, args[1]);
        return;
    }
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[1]);
        code.mov(addr, to_store);
    }
}

// Fritchii (FRITCHII_JIT_PIN): SetX/SetSP of a pinned register. The host register takes the
// value the qword store would have (an imm32 sign extends in both); with FRITCHII_JIT_VERIFY its
// copy gets it too (=1 the state block, =2 the shadow).
void A64EmitX64::EmitPinnedSet(A64EmitContext& ctx, size_t index, Xbyak::Reg64 host, const Xbyak::Address& addr, Argument& arg) {
    if (arg.FitsInImmediateS32()) {
        code.mov(host, u64(s64(arg.GetImmediateS32())));
    } else if (arg.IsInXmm(ctx.reg_alloc)) {
        code.movq(host, ctx.reg_alloc.UseXmm(code, arg));
    } else {
        code.mov(host, ctx.reg_alloc.UseGpr(code, arg));
    }
    if (pin_verify) {
        code.mov(PinnedCopy(index, addr), host);
    }
}

// Fritchii (FRITCHII_JIT_VERIFY=2): every pinned read compares the host register with the
// shadow, so a host register changed behind the JIT's back is caught where it is used, also when
// a pinned write follows before the next checkpoint. GetW/GetX/GetSP keep the host flags
// (PreservesHostFlags), so while FRITCHII_JIT_FLAG_BRANCH tracks them the check saves them.
void A64EmitX64::EmitPinnedReadCheck(A64EmitContext& ctx, size_t index, Xbyak::Reg64 host) {
    if (!pin_shadow) {
        return;
    }
    const auto shadow = code.qword[code.ABI_JIT_PTR + pin_shadow_offset[index]];
    if (ctx.track_host_flags) {
        code.pushfq();
    }
    Xbyak::Label same;
    code.cmp(host, shadow);
    code.je(same);
    code.inc(code.qword[code.ABI_JIT_PTR + offsetof(A64JitState, pin_read_mismatches)]);
    code.mov(host, shadow);
    code.L(same);
    code.inc(code.qword[code.ABI_JIT_PTR + offsetof(A64JitState, pin_reads_checked)]);
    if (ctx.track_host_flags) {
        code.popfq();
    }
}

static bool VecGetSetEnabled() noexcept {
    static const bool enabled = [] {
        return EnvSwitch("HEADCHI_JIT_VEC_GETSET") != 0;
    }();
    return enabled;
}

static bool IsVecUpper96Zero(const IR::Value& value) noexcept {
    if (value.IsEmpty() || value.IsImmediate()) {
        return false;
    }
    const IR::Inst* const producer = value.GetInstRecursive();
    switch (producer->GetOpcode()) {
    case IR::Opcode::ZeroVector:
    case IR::Opcode::A64GetS:
        return true;
    case IR::Opcode::ZeroExtendLongToQuad: {
        const IR::Value arg0 = producer->GetArg(0);
        if (arg0.IsEmpty()) {
            return false;
        }
        if (arg0.IsImmediate()) {
            return arg0.GetU64() <= 0xFFFF'FFFFull;
        }
        switch (arg0.GetInstRecursive()->GetOpcode()) {
        case IR::Opcode::ZeroExtendByteToLong:
        case IR::Opcode::ZeroExtendHalfToLong:
        case IR::Opcode::ZeroExtendWordToLong:
            return true;
        default:
            return false;
        }
    }
    default:
        return false;
    }
}

static bool IsVecUpper64Zero(const IR::Value& value) noexcept {
    if (IsVecUpper96Zero(value)) {
        return true;
    }
    if (value.IsEmpty() || value.IsImmediate()) {
        return false;
    }
    const IR::Inst* const producer = value.GetInstRecursive();
    switch (producer->GetOpcode()) {
    case IR::Opcode::VectorZeroUpper:
    case IR::Opcode::ZeroExtendLongToQuad:
    case IR::Opcode::A64GetD:
        return true;
    default:
        return false;
    }
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    if (VecGetSetEnabled()) {
        if (IsVecUpper96Zero(inst->GetArg(1))) {
            const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
            code.movaps(addr, to_store);
            return;
        }
        if (code.HasHostFeature(HostFeature::AVX)) {
            const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
            const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm(code);
            code.vinsertps(tmp, to_store, to_store, 0x0E);
            code.movaps(addr, tmp);
            return;
        }
    }

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm(code);
    // TODO: Optimize
    code.pxor(tmp, tmp);
    code.movss(tmp, to_store);
    code.movaps(addr, tmp);
}

void A64EmitX64::EmitA64SetD(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    if (VecGetSetEnabled() && IsVecUpper64Zero(inst->GetArg(1))) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
        code.movaps(addr, to_store);
        return;
    }

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(code, args[1]);
    code.movq(to_store, to_store);  // TODO: Remove when able
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.ABI_JIT_PTR + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    EmitPinStat(31, true);  // Fritchii (FRITCHII_JIT_PIN_STATS)
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, sp)];
    if (const auto host = PinnedHost(31)) {  // Fritchii (FRITCHII_JIT_PIN)
        EmitPinnedSet(ctx, 31, *host, addr, args[0]);
        return;
    }
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

static void SetFPCRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpcr(value);
}

void A64EmitX64::EmitA64SetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.ABI_JIT_PTR);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.ABI_JIT_PTR);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.ABI_JIT_PTR + offsetof(A64JitState, guest_MXCSR)]);
}

void A64EmitX64::EmitA64SetPC(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm(ctx.reg_alloc)) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(code, args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(code, args[0]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64CallSupervisor(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u32 imm = args[0].GetImmediateU32();
    Devirtualize<&A64::UserCallbacks::CallSVC>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], imm);
    });
    // The kernel would have to execute ERET to get here, which would clear exclusive state.
    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExceptionRaised(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(code, nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate() && args[1].IsImmediate());
    const u64 pc = args[0].GetImmediateU64();
    const u64 exception = args[1].GetImmediateU64();
    Devirtualize<&A64::UserCallbacks::ExceptionRaised>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], pc);
        code.mov(param[1], exception);
    });
}

void A64EmitX64::EmitA64DataCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
    Devirtualize<&A64::UserCallbacks::DataCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64InstructionCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(code, nullptr, {}, args[0], args[1]);
    Devirtualize<&A64::UserCallbacks::InstructionCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64DataSynchronizationBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
    code.lfence();
}

void A64EmitX64::EmitA64DataMemoryBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
}

void A64EmitX64::EmitA64InstructionSynchronizationBarrier(A64EmitContext& ctx, IR::Inst*) {
    if (!conf.hook_isb) {
        return;
    }

    ctx.reg_alloc.HostCall(code, nullptr);
    Devirtualize<&A64::UserCallbacks::InstructionSynchronizationBarrierRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCNTFRQ(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.cntfrq_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::GenCntpctFallback() {
    if (!conf.wall_clock_cntpct || conf.inline_cntpct_factor == nullptr) {
        return;
    }
    code.align();
    cntpct_fallback = code.getCurr();
    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RDX);
    Devirtualize<&A64::UserCallbacks::GetCNTPCT>(conf.callbacks).EmitCall(code);
    code.mov(rdx, rax);
    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RDX);
    code.ret();
    PerfMapRegister(cntpct_fallback, code.getCurr(), "a64_cntpct_fallback");
}

void A64EmitX64::EmitA64GetCNTPCT(A64EmitContext& ctx, IR::Inst* inst) {
    if (cntpct_fallback != nullptr) {
        // FRITCHII_JIT_INLINE_CNTPCT: WallClock::GetCNTPCT inline, bit for bit:
        // MultiplyHigh(FencedRDTSC(), factor). The factor is read here at run time, so a
        // changed CPU clock or core speed sync (factor 0) takes the host call again.
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
        const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code, HostLoc::RDX);
        const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr(code);
        Xbyak::Label fallback;
        Xbyak::Label done;
        code.lfence();
        code.rdtsc();
        code.lfence();
        code.shl(rdx, 32);
        code.or_(rax, rdx);
        code.mov(tmp, reinterpret_cast<u64>(conf.inline_cntpct_factor));
        code.mov(tmp, qword[tmp]);
        code.test(tmp, tmp);
        code.jz(fallback, code.T_NEAR);
        code.mul(tmp);  // rdx:rax = tsc * factor; the counter is rdx
        if (conf.inline_cntpct_last != nullptr) {
            // The host callback's polling pause: two reads within spin_ticks pause twice.
            Xbyak::Label no_pause;
            // Fritchii (FRITCHII_JIT_STATE_REFS): per core (the callbacks object's field).
            code.MovCoreRef(tmp, CoreRef::CntpctLast, reinterpret_cast<u64>(conf.inline_cntpct_last));
            code.mov(rax, rdx);
            code.sub(rax, qword[tmp]);
            code.cmp(rax, static_cast<u32>(conf.inline_cntpct_spin_ticks & 0x7fffffff));
            code.jae(no_pause);
            code.pause();
            code.pause();
            code.L(no_pause);
            code.mov(qword[tmp], rdx);
        }
        code.jmp(done, code.T_NEAR);
        code.L(fallback);
        code.call(cntpct_fallback);
        code.L(done);
        ctx.reg_alloc.DefineValue(code, inst, result);
        return;
    }
    ctx.reg_alloc.HostCall(code, inst);
    if (!conf.wall_clock_cntpct) {
        code.UpdateTicks();
    }
    Devirtualize<&A64::UserCallbacks::GetCNTPCT>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCTR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.ctr_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetDCZID(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr(code).cvt32();
    code.mov(result, conf.dczid_el0);
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        code.MovCoreRef(result, CoreRef::Tpidr, u64(conf.tpidr_el0));
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64GetTPIDRRO(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidrro_el0) {
        code.MovCoreRef(result, CoreRef::Tpidrro, u64(conf.tpidrro_el0));
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, result);
}

void A64EmitX64::EmitA64SetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(code, args[0]);
    const Xbyak::Reg64 addr = ctx.reg_alloc.ScratchGpr(code);
    if (conf.tpidr_el0) {
        code.MovCoreRef(addr, CoreRef::Tpidr, u64(conf.tpidr_el0));
        code.mov(qword[addr], value);
    }
}

std::string A64EmitX64::LocationDescriptorToFriendlyName(const IR::LocationDescriptor& ir_descriptor) const {
    const A64::LocationDescriptor descriptor{ir_descriptor};
    return fmt::format("a64_{:016X}_fpcr{:08X}",
                       descriptor.PC(),
                       descriptor.FPCR().Value());
}

namespace {
/// Fritchii (FRITCHII_JIT_CHAIN): the leaf is a direct link to `location`.
bool LeafLinksTo(const IR::Term::LeafTerminal& leaf, const IR::LocationDescriptor& location) {
    if (const auto x = std::get_if<IR::Term::LinkBlock>(&leaf)) {
        return x->next == location;
    }
    if (const auto x = std::get_if<IR::Term::LinkBlockFast>(&leaf)) {
        return x->next == location;
    }
    return false;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    e.code.ReturnFromRunCode();
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    // Used for patches and linking
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        if (e.compact_links || e.backward_halt_checks) {
            // Fritchii (FRITCHII_JIT_CHAIN; never with cycle counting).
            e.EmitFritchiiLink(terminal.next, initial_location, true);
            return true;
        }
        if (e.conf.enable_cycle_counting) {
            e.code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);
            e.AddPatchLocation(terminal.next, EmitX64::PatchKind::Jg);
            if (const auto next_bb = e.GetBasicBlock(terminal.next)) {
                e.EmitPatchJg(terminal.next, next_bb->entrypoint);
            } else {
                e.EmitPatchJg(terminal.next);
            }
        } else {
            e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
            e.AddPatchLocation(terminal.next, EmitX64::PatchKind::Jz);
            if (const auto next_bb = e.GetBasicBlock(terminal.next)) {
                e.EmitPatchJz(terminal.next, next_bb->entrypoint);
            } else {
                e.EmitPatchJz(terminal.next);
            }
        }
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ForceReturnFromRunCode();
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step && (e.compact_links || e.backward_halt_checks)) {
        // Fritchii (FRITCHII_JIT_CHAIN).
        e.EmitFritchiiLink(terminal.next, initial_location, false);
    } else if (e.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        e.AddPatchLocation(terminal.next, EmitX64::PatchKind::Jmp);
        if (auto next_bb = e.GetBasicBlock(terminal.next)) {
            e.EmitPatchJmp(terminal.next, next_bb->entrypoint);
        } else {
            e.EmitPatchJmp(terminal.next);
        }
    } else {
        e.code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        e.code.mov(qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::PopRSBHint, IR::LocationDescriptor, bool is_single_step) {
    if (e.host_call_return && e.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) && !is_single_step) {
        // Host `ret` when the guest returns to the descriptor the innermost frame's call pushed.
        // Read runtime jit_state.fpcr (host callbacks like CallSVC/MemoryRead in the same block
        // may call SetFpcr without halting). Computing into rbx matches
        // terminal_handler_fast_dispatch_after_calc, avoiding recomputation on miss.
        e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
        e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
        e.code.mov(rbx, qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)]);
        static_assert(A64::LocationDescriptor::pc_mask == (u64(1) << 56) - 1);
        e.code.shl(rbx, 8);
        e.code.shr(rbx, 8);
        e.code.mov(ecx, dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, fpcr)]);
        e.code.and_(ecx, A64::LocationDescriptor::fpcr_mask);
        e.code.shl(rcx, A64::LocationDescriptor::fpcr_shift);
        e.code.or_(rbx, rcx);
        e.code.cmp(rbx, qword[rsp + ABI_SHADOW_SPACE]);
        if (e.conf.HasOptimization(OptimizationFlag::FastDispatch)) {
            e.code.jne(e.terminal_handler_fast_dispatch_after_calc);
        } else {
            e.code.jne(e.code.GetReturnFromRunCodeAddress());
        }
        e.code.lea(rsp, ptr[rsp + (HostCallFrameSize - 8)]);
        e.code.ret();
        return true;
    }
    if (e.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) && !is_single_step) {
        if (e.backward_halt_checks) {
            // FRITCHII_JIT_CHAIN=2: a return may go back (the pc is already stored).
            e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
            e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
        }
        if (e.indirect_cache_mode == 1 && e.terminal_handler_pop_rsb_dry != nullptr) {
            // FRITCHII_JIT_INDIRECT_CACHE=1: the dry handler counts this site's targets.
            if (auto* const slot = e.AllocateIndirectSlot()) {
                e.EmitIndirectSlotAddress(rax, slot);
                e.code.jmp(e.terminal_handler_pop_rsb_dry);
                return true;
            }
        } else if (e.indirect_cache_mode == 3) {
            // FRITCHII_JIT_INDIRECT_CACHE=3: terminal_handler_pop_rsb_hint's instructions here, so
            // this site's jump has its own prediction; a miss continues in the fast dispatch
            // handler as the shared one's does.
            e.EmitCalculateLocationDescriptor();
            e.code.mov(eax, dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)]);
            e.code.sub(eax, 1);
            e.code.and_(eax, u32(e.code.GetJitStateInfo().rsb_ptr_mask));
            e.code.mov(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_ptr)], eax);
            e.code.cmp(rbx, qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_location_descriptors) + rax * sizeof(u64)]);
            e.code.jne(e.terminal_handler_fast_dispatch_after_calc);
            e.code.jmp(ptr[e.code.ABI_JIT_PTR + offsetof(A64JitState, rsb_codeptrs) + rax * sizeof(u64)]);
            return true;
        }
        e.code.jmp(e.terminal_handler_pop_rsb_hint);
    } else {
        e.code.ReturnFromRunCode();
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::FastDispatchHint, IR::LocationDescriptor, bool is_single_step) {
    if (!e.conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        e.code.ReturnFromRunCode();
        return true;
    }
    if (e.backward_halt_checks) {
        // FRITCHII_JIT_CHAIN=2: an indirect branch may go back (the pc is already stored).
        e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
        e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
    }
    if (e.indirect_cache_mode != 0) {
        if (auto* const slot = e.AllocateIndirectSlot()) {
            if (e.indirect_cache_mode == 1) {
                // FRITCHII_JIT_INDIRECT_CACHE=1: the dry handler counts this site's targets.
                e.EmitIndirectSlotAddress(rax, slot);
                e.code.jmp(e.terminal_handler_indirect_dry);
                return true;
            }
            // FRITCHII_JIT_INDIRECT_CACHE>=2: the slot holds a descriptor and the entrypoint the
            // fast dispatch table had for it (copied on a table hit; every slot is emptied when
            // any block is removed), so a match jumps where the table would have.
            Xbyak::Label miss;
            e.EmitCalculateLocationDescriptor();
            if (e.state_refs != 0) {
                // Fritchii (FRITCHII_JIT_STATE_REFS): the slot array from the state block, the
                // slot's offset in the instructions (one load more than the immediate's mov).
                const u32 disp = e.IndirectSlotOffset(slot);
                e.code.mov(rax, qword[e.code.ABI_JIT_PTR + e.code.CoreRefOffset(CoreRef::IndirectSlots)]);
                e.code.cmp(rbx, qword[rax + disp + offsetof(A64EmitX64::FastDispatchEntry, location_descriptor)]);
                e.code.jne(miss);
                e.code.jmp(ptr[rax + disp + offsetof(A64EmitX64::FastDispatchEntry, code_ptr)]);
                e.code.L(miss);
                e.code.lea(rax, ptr[rax + disp]);
                e.code.jmp(e.terminal_handler_indirect_slot_miss);
                return true;
            }
            e.code.mov(rax, u64(slot));
            e.code.cmp(rbx, qword[rax + offsetof(A64EmitX64::FastDispatchEntry, location_descriptor)]);
            e.code.jne(miss);
            e.code.jmp(ptr[rax + offsetof(A64EmitX64::FastDispatchEntry, code_ptr)]); // unsized: jmp m64 takes no REX.W (qword fails Xbyak's size check)
            e.code.L(miss);
            e.code.jmp(e.terminal_handler_indirect_slot_miss);
            return true;
        }
    }
    e.code.jmp(e.terminal_handler_fast_dispatch_hint);
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    switch (terminal.if_) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    default:
        // Fritchii (FRITCHII_JIT_FLAG_BRANCH) / Headchii (HEADCHI_JIT_FCMP_FUSE): no reload when host flags hold NZCV or ucomis* flags.
        const auto emit_if_cond = [&](IR::Cond cond) -> Xbyak::Label {
            if (CanUseLiveFpFlags(cond, e.terminal_fp_flags)) {
                return e.EmitCondFromFpHostFlags(cond, e.terminal_fp_flags);
            }
            return e.terminal_nzcv_in_host_flags ? e.EmitCondFromHostFlags(cond) : e.EmitCond(cond);
        };
        if (e.chain_successors && !is_single_step && LeafLinksTo(terminal.else_, e.current_end_location) &&
            !LeafLinksTo(terminal.then_, e.current_end_location)) {
            // FRITCHII_JIT_CHAIN=1: the fall-through leaf last, so it can be chained (the
            // inverted condition; the halt checks are inside the leaves, after the jump).
            const IR::Cond inverted = IR::Cond(u32(terminal.if_) ^ 1);
            Xbyak::Label fail = emit_if_cond(inverted);
            e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
            e.code.L(fail);
            e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
            break;
        }
        Xbyak::Label pass = emit_if_cond(terminal.if_);
        e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
        e.code.L(pass);
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        break;
    }
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Xbyak::Label fail;
    const auto flag_kind = e.terminal_check_bit_host_flag;
    // Fritchii (FRITCHII_JIT_FLAG_BRANCH=2) / Headchii (HEADCHI_JIT_FLAGS): host ZF or CF already
    // holds the check-bit predicate.
    if (flag_kind == EmitContext::CheckBitHostFlag::None) {
        e.code.cmp(e.CheckBitAddress(), u8(0));
    }
    if (e.chain_successors && !is_single_step && LeafLinksTo(terminal.then_, e.current_end_location) &&
        !LeafLinksTo(terminal.else_, e.current_end_location)) {
        // FRITCHII_JIT_CHAIN=1: the fall-through leaf last, so it can be chained.
        Xbyak::Label pass;
        if (flag_kind == EmitContext::CheckBitHostFlag::ZF_Zero) {
            e.code.jz(pass);
        } else if (flag_kind == EmitContext::CheckBitHostFlag::CF_Set) {
            e.code.jc(pass);
        } else {
            e.code.jnz(pass);
        }
        e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
        e.code.L(pass);
        e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
        return true;
    }
    if (flag_kind == EmitContext::CheckBitHostFlag::ZF_Zero) {
        e.code.jnz(fail);
    } else if (flag_kind == EmitContext::CheckBitHostFlag::CF_Set) {
        e.code.jnc(fail);
    } else {
        e.code.jz(fail);
    }
    e.EmitLeafTerminal(terminal.then_, initial_location, is_single_step);
    e.code.L(fail);
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

bool EmitTerminalImpl(A64EmitX64& e, IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    e.code.cmp(dword[e.code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], 0);
    e.code.jne(e.code.GetForceReturnFromRunCodeAddress());
    e.EmitLeafTerminal(terminal.else_, initial_location, is_single_step);
    return true;
}

}

bool A64EmitX64::EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept {
    if (auto const x = std::get_if<IR::Term::ReturnToDispatch>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlock>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::LinkBlockFast>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::PopRSBHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::FastDispatchHint>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

bool A64EmitX64::EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept {
    if (auto const x = std::get_if<IR::Term::LeafTerminal>(&terminal))
        return EmitLeafTerminal(*x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::If>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckBit>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    if (auto const x = std::get_if<IR::Term::CheckHalt>(&terminal))
        return EmitTerminalImpl(*this, *x, initial_location, is_single_step);
    UNREACHABLE();
}

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jg(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jg(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jz(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jz(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (compact_links) {
        // Fritchii (FRITCHII_JIT_CHAIN): one 5-byte slot; falls through when the block follows.
        // FRITCHII_JIT_SHARED: always a jump (jmp +0 for the block behind), as a nop cannot be
        // turned into a jump by one atomic store while another core runs it.
        if (target_code_ptr == static_cast<const u8*>(patch_location) + 5 && !shared_code) {
            code.nop(5);
        } else if (target_code_ptr) {
            code.jmp(target_code_ptr, code.T_NEAR);
        } else {
            const auto stub = link_stubs.find(target_desc.Value());
            ASSERT(stub != link_stubs.end());
            code.jmp(stub->second, code.T_NEAR);
        }
        code.EnsurePatchLocationSize(patch_location, 5);
        return;
    }
    if (target_code_ptr) {
        code.jmp(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
        code.jmp(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 22);
}

void A64EmitX64::EmitPatchMovRcx(CodePtr target_code_ptr) {
    if (!target_code_ptr) {
        target_code_ptr = code.GetReturnFromRunCodeAddress();
    }
    const CodePtr patch_location = code.getCurr();
    if (shared_code) {
        // Fritchii (FRITCHII_JIT_SHARED): always the 10-byte form (Xbyak picks a shorter one for
        // small values), so the immediate is the one field a patch rewrites.
        code.db(0x48);
        code.db(0xB9);
        code.dq(u64(target_code_ptr));
        return;
    }
    code.mov(code.rcx, u64(target_code_ptr));
    code.EnsurePatchLocationSize(patch_location, 10);
}

void A64EmitX64::Unpatch(const IR::LocationDescriptor& location) {
    EmitX64::Unpatch(location);
    if (shared_code) {
        // Fritchii (FRITCHII_JIT_SHARED): the dispatch tables and slots belong to the cores, which
        // drop the block at their next entry (SharedCode's removal log).
        return;
    }
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.DisableWriting();
        FastDispatchEntry* const set = fast_dispatch_table_lookup_in != nullptr
                                           ? &(*fast_dispatch_table_lookup_in)(location.Value(), fast_dispatch_table.get())
                                           : &(*fast_dispatch_table_lookup)(location.Value());
        if (fast_dispatch_set_size > 1) {
            for (size_t way = 0; way < fast_dispatch_set_size; ++way) {
                if (set[way].location_descriptor == location.Value()) {
                    set[way] = {};
                }
            }
        } else {
            *set = {};
        }
        code.EnableWriting();
    }
    // Fritchii (FRITCHII_JIT_INDIRECT_CACHE): a block removed outside a range invalidation (the
    // fastmem fault handler's recompile, emit_x64_memory.cpp.inc) may sit in a slot; the slots all
    // go, as the table entry did.
    if (!indirect_bulk_invalidation) {
        ClearIndirectSlots(false);
    }
}

}  // namespace Dynarmic::Backend::X64
