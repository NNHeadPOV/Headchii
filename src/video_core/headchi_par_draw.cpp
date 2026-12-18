// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_PAR_DRAW (headchi_par_draw.h).
//
// Threads and what each owns:
//   E (GPUBack): the open batch, the slot numbers (next_serial), the flight pages, the E counters.
//     It writes a slot's inputs while the slot is Filling (no one else touches a Filling slot,
//     except E itself in FinishAll).
//   Workers, R and E: claim a Captured slot by one compare-exchange (Captured -> Claimed); only the
//     claimer reads the inputs and writes the outputs, then stores Done (release).
//   R: reads a packet's values after Await saw Done (acquire).
// A slot is reused by E only when it is Done (or never used), so a claimer never sees its inputs
// change.

#include "video_core/headchi_par_draw.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "common/thread.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/engines/const_buffer_info.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_profile.h"
#include "video_core/fritchii_e_split_thread.h"
#include "video_core/one_follower.h"
#include "video_core/texture_handle_values.h"

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace Headchii::ParDraw {
namespace {

using Tegra::Engines::ConstBufferInfo;

constexpr size_t SlotCount = 8192; // a power of 2 (serial & SlotMask; RingHeader holds 32 bits)
constexpr u64 SlotMask = SlotCount - 1;
constexpr u32 MaxValues = 192;
constexpr size_t NumStages = 5;
constexpr size_t NumCbufs = 18; // Maxwell3D::Regs::MaxConstBuffers
constexpr size_t PageBits = 4096;
constexpr u32 MaxPagesPerRange = 16;
constexpr u64 ClaimChunk = 8; // slots a worker claims at once

enum State : u32 { Free = 0, Filling = 1, Captured = 2, Claimed = 3, Done = 4 };

struct alignas(64) Slot {
    std::atomic<u32> state{Free};
    // Written by E while it fills the slot; read by Await and the workers to tell a reused slot
    // (atomics: those reads race with E's reuse by design).
    std::atomic<u32> serial_low{};
    std::atomic<u64> serial{};
    Tegra::MemoryManager* memory{};
    const Shader::Info* infos{};
    u32 num_infos{};
    u32 stage_mask{};
    u32 count{};
    bool null_pointers{};
    bool early{}; ///< E evaluated it before a write it made inside the draw's own fill (E only)
    u64 alignment{};
    u32* dest{};  ///< mode 3: ring B's room for the values
    u32 expected_count{};
    u32 early_count{};
    std::array<std::array<ConstBufferInfo, NumCbufs>, NumStages> cbufs{};
    std::array<u32, MaxValues> expected{}; ///< mode 2: E's values
    std::array<u32, MaxValues> scratch{};  ///< mode 2: the claimer's values; early values
};

struct Pages {
    std::array<u64, PageBits / 64> bits{};
    bool wide{}; ///< a range too large to mark: every write counts as over the pages
    bool any{};
    void Clear() {
        if (any) {
            bits.fill(0);
        }
        wide = false;
        any = false;
    }
    static u32 Bit(u64 page) {
        return static_cast<u32>((page * 0x9E3779B97F4A7C15ULL) >> 52); // 12 bits
    }
    void Add(u64 begin, u64 bytes) {
        if (bytes == 0) {
            return;
        }
        const u64 first = begin >> 12;
        const u64 last = (begin + bytes - 1) >> 12;
        any = true;
        if (last - first >= MaxPagesPerRange) {
            wide = true;
            return;
        }
        for (u64 page = first; page <= last; ++page) {
            const u32 bit = Bit(page);
            bits[bit >> 6] |= u64{1} << (bit & 63);
        }
    }
    bool Hits(u64 begin, u64 bytes) const {
        if (!any || bytes == 0) {
            return false;
        }
        if (wide) {
            return true;
        }
        const u64 first = begin >> 12;
        const u64 last = (begin + bytes - 1) >> 12;
        if (last - first >= 64) {
            return true; // a large write: assume it covers a marked page
        }
        for (u64 page = first; page <= last; ++page) {
            const u32 bit = Bit(page);
            if ((bits[bit >> 6] >> (bit & 63)) & 1) {
                return true;
            }
        }
        return false;
    }
};

void Pause() {
#ifdef _MSC_VER
    _mm_pause();
#else
    __builtin_ia32_pause();
#endif
}

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

constexpr std::array<const char*, 11> op_names{
    "draw", "clear", "dispatch", "query", "fence", "read back", "invalidation", "copy",
    "frame end", "channel", "other",
};
constexpr std::array<const char*, static_cast<size_t>(Kept::Count)> kept_names{
    "handle programs", "too many values", "other path", "no handles",
};
constexpr std::array<const char*, 7> size_names{"1", "2-3", "4-7", "8-15", "16-31", "32-63",
                                                "64+"};

struct Shared {
    // Settings (boot).
    int mode{};
    u32 threads{};
    u32 batch{};
    // Slots.
    std::unique_ptr<Slot[]> slots{new Slot[SlotCount]};
    alignas(64) std::atomic<u64> published{1}; ///< serials below this may be claimed by workers
    alignas(64) std::atomic<u64> claim_cursor{1};
    alignas(64) std::atomic<u64> done_count{};
    std::atomic<u32> sleepers{};
    // Counters written by workers, R or E (atomics).
    alignas(64) std::atomic<u64> ran_worker{};
    std::atomic<u64> ran_r{};
    std::atomic<u64> ran_e{};
    std::atomic<u64> r_waits{};
    std::atomic<u64> r_wait_ns{};
    std::atomic<u64> compared{};
    std::atomic<u64> mismatches{};
    std::atomic<u64> mismatches_session{};
    std::atomic<u64> count_mismatches{};
    std::atomic<u64> other_thread_writes{};
    std::atomic<u32> mismatch_logs{};
    // Worker threads are always joined by Shutdown (never detached).
    std::vector<std::jthread> workers;
    std::atomic<bool> stop{false};
    int cores{}; ///< HEADCHI_PAR_DRAW_CORES: 0 efficiency cores (v1), 1 performance cores
    std::atomic<u64> ops_unchecked{}; ///< HeadchiParOpUnchecked (must be 0)
};
Shared* g_shared{}; // made once, never freed (the workers are joined by Shutdown)

/// E's own state (only E reads or writes it).
struct EState {
    u64 next_serial{1};
    u64 captured_count{};
    u64 retire{1}; ///< oldest serial that may not be Done yet
    u32 batch_draws{};
    u64 batch_first{};
    Pages pages_open;   ///< mode 1: the open batch's pages
    Pages pages_prev;   ///< mode 1: the batch before it (a worker would still be on it)
    Pages pages_flight; ///< modes 2 and 3: every slot not known to be Done
    GPUVAddr color0{};
    GPUVAddr zeta{};
    // Counters (per log window).
    u64 draws{};
    u64 counted{};
    std::array<u64, static_cast<size_t>(Kept::Count)> kept{};
    std::array<u64, static_cast<size_t>(End::Count)> ends{};
    std::array<u64, 7> sizes{};
    u64 batches{};
    u64 wakes{};
    u64 ops_no_batch{};
    u64 writes{};
    u64 writes_over{};
    u64 flush_ns{};
    u64 slot_waits{};
    u64 early_runs{};
    u64 values{};
    u64 sampled{};
    u64 fill_ns{};
    u64 part_ns{};
    u64 part_ns_moved{};
    u64 window_start{};
    u64 log_tick{};
    bool sampling{};
    bool sample_moved{};
    u64 sample_counter{};
    // The atomics' values at the last log.
    u64 last_worker{}, last_r{}, last_e{}, last_r_waits{}, last_r_wait_ns{}, last_compared{},
        last_mismatches{}, last_count_mismatches{}, last_other_writes{};
};
EState g_e;

int ReadSwitch(const char* name, int fallback, int low, int high) {
    const char* const value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        return fallback;
    }
    return std::clamp(std::atoi(value), low, high);
}

void WorkerMain(u32 index);

/// The claimer's evaluation of a slot into `out` (room for slot.count values): the number of
/// values FillGraphicsHandleValues made (more than slot.count are counted and dropped).
u32 Evaluate(const Slot& slot, u32* out) {
    u32 made = 0;
    const std::span<const Shader::Info> infos{slot.infos, slot.num_infos};
    VideoCommon::FillGraphicsHandleValues(
        infos, *slot.memory,
        [&slot](size_t stage) {
            return VideoCommon::GraphicsHandleCbufs<std::array<ConstBufferInfo, NumCbufs>>{
                slot.cbufs[stage]};
        },
        slot.alignment, slot.null_pointers, [&](u32 raw) {
            if (made < slot.count) {
                out[made] = raw;
            }
            ++made;
        });
    return made;
}

void LogMismatch(const Slot& slot, u32 got_count, const u32* got) {
    Shared& s = *g_shared;
    if (s.mismatch_logs.fetch_add(1, std::memory_order_relaxed) >= 8) {
        return;
    }
    u32 first = 0;
    const u32 n = (std::min)(got_count, slot.expected_count);
    while (first < n && got[first] == slot.expected[first]) {
        ++first;
    }
    LOG_WARNING(HW_GPU,
                "Headchii par draw check: slot {} (stages {:#x}) made {} values, E made {}; first "
                "difference at {}: {:#010x} against E's {:#010x}",
                slot.serial.load(std::memory_order_relaxed), slot.stage_mask, got_count, slot.expected_count, first,
                first < got_count ? got[first] : 0U,
                first < slot.expected_count ? slot.expected[first] : 0U);
}

/// Run a slot this thread claimed (Claimed), or E's early run (Filling, E only). Stores Done
/// unless `early`.
void Run(Slot& slot, bool early) {
    Shared& s = *g_shared;
    if (early) {
        slot.early_count = Evaluate(slot, slot.scratch.data());
        slot.early = true;
        return;
    }
    if (s.mode >= 3) {
        if (slot.early) {
            std::memcpy(slot.dest, slot.scratch.data(), sizeof(u32) * slot.count);
            if (slot.early_count != slot.count) {
                s.count_mismatches.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (const u32 made = Evaluate(slot, slot.dest); made != slot.count) {
            s.count_mismatches.fetch_add(1, std::memory_order_relaxed);
            if (made < slot.count) {
                // Never leave old ring bytes as handles (the count line says it happened).
                std::memset(slot.dest + made, 0, sizeof(u32) * (slot.count - made));
            }
        }
    } else {
        const u32 made = slot.early ? slot.early_count : Evaluate(slot, slot.scratch.data());
        s.compared.fetch_add(1, std::memory_order_relaxed);
        const u32 kept = (std::min)(made, slot.count);
        if (made != slot.expected_count ||
            std::memcmp(slot.scratch.data(), slot.expected.data(), sizeof(u32) * kept) != 0) {
            s.mismatches.fetch_add(1, std::memory_order_relaxed);
            s.mismatches_session.fetch_add(1, std::memory_order_relaxed);
            LogMismatch(slot, made, slot.scratch.data());
        }
    }
    slot.state.store(Done, std::memory_order_release);
    s.done_count.fetch_add(1, std::memory_order_release);
}

bool TryClaim(Slot& slot) {
    u32 expected = Captured;
    return slot.state.compare_exchange_strong(expected, Claimed, std::memory_order_acquire,
                                              std::memory_order_relaxed);
}

void WorkerMain(u32 index) {
    const std::string name = fmt::format("GPUParDraw{}", index);
    Common::SetCurrentThreadName(name.c_str());
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    Shared& s = *g_shared;
    // HEADCHI_PAR_DRAW_CORES: 0 (default) not on the performance cores, no core taken from the
    // game's threads (the engine split's lesson, docs\REDESIGN-1-ENGINE.md section 2, cause
    // (a)); 1 on the performance cores (to measure against 0; pin-3 showed a sibling of a busy
    // core costs about 10%).
    if (s.cores == 1) {
        Common::SetCurrentThreadToPerformanceCores();
    } else {
        Common::SetCurrentThreadToEfficiencyCores();
    }
    u32 idle = 0;
    for (;;) {
        // Condition A: Shutdown sets `stop` before it moves `published`, so no slot is claimed
        // after it.
        if (s.stop.load(std::memory_order_acquire)) {
            return;
        }
        u64 cursor = s.claim_cursor.load(std::memory_order_relaxed);
        const u64 published = s.published.load(std::memory_order_acquire);
        if (cursor < published) {
            // Up to ClaimChunk slots a claim (one contended operation for several draws). A slot
            // R or E took meanwhile fails TryClaim and is skipped.
            const u64 end = (std::min)(published, cursor + ClaimChunk);
            if (!s.claim_cursor.compare_exchange_weak(cursor, end, std::memory_order_relaxed)) {
                continue;
            }
            for (u64 serial = cursor; serial < end; ++serial) {
                Slot& slot = s.slots[serial & SlotMask];
                if (slot.serial.load(std::memory_order_relaxed) == serial && TryClaim(slot)) {
                    Run(slot, false);
                    s.ran_worker.fetch_add(1, std::memory_order_relaxed);
                }
            }
            idle = 0;
            continue;
        }
        if (++idle < 4096) {
            Pause();
            continue;
        }
        s.sleepers.fetch_add(1, std::memory_order_seq_cst);
        if (s.published.load(std::memory_order_seq_cst) == published &&
            !s.stop.load(std::memory_order_seq_cst)) {
            s.published.wait(published, std::memory_order_seq_cst);
        }
        s.sleepers.fetch_sub(1, std::memory_order_seq_cst);
        idle = 0;
    }
}

size_t SizeBucket(u32 draws) {
    size_t bucket = 0;
    while (bucket < 6 && draws >= (2U << bucket)) {
        ++bucket;
    }
    return bucket;
}

/// E: the open batch ends; its slots go to the workers (one hand-over).
void EndBatch(End reason) {
    EState& e = g_e;
    ++e.ends[static_cast<size_t>(reason)];
    ++e.sizes[SizeBucket(e.batch_draws)];
    ++e.batches;
    e.batch_draws = 0;
    Shared& s = *g_shared;
    if (s.mode == 1) {
        e.pages_prev = e.pages_open;
        e.pages_open.Clear();
        return;
    }
    s.published.store(e.next_serial, std::memory_order_seq_cst);
    if (s.sleepers.load(std::memory_order_seq_cst) != 0) {
        s.published.notify_all();
        ++e.wakes;
    }
}

/// E: advance `retire` over Done slots; true when every captured slot is Done.
bool AllDone() {
    EState& e = g_e;
    return g_shared->done_count.load(std::memory_order_acquire) == e.captured_count;
}

/// E: finish every slot in flight (run the unclaimed ones here, wait for the claimed ones; E's
/// own Filling slot is evaluated early). Then nothing in flight reads game memory any more.
void FinishAll() {
    EState& e = g_e;
    Shared& s = *g_shared;
    for (u64 serial = e.retire; serial < e.next_serial; ++serial) {
        Slot& slot = s.slots[serial & SlotMask];
        if (slot.serial.load(std::memory_order_relaxed) != serial) {
            continue;
        }
        for (;;) {
            const u32 state = slot.state.load(std::memory_order_acquire);
            if (state == Done || state == Free) {
                break;
            }
            if (state == Filling) {
                if (!slot.early) {
                    Run(slot, true);
                    ++e.early_runs;
                }
                break;
            }
            if (state == Captured && TryClaim(slot)) {
                Run(slot, false);
                s.ran_e.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            Pause();
        }
    }
    // Every slot below the current one is Done now.
    while (e.retire < e.next_serial) {
        Slot& slot = s.slots[e.retire & SlotMask];
        if (slot.serial.load(std::memory_order_relaxed) == e.retire &&
            slot.state.load(std::memory_order_acquire) != Done) {
            break;
        }
        ++e.retire;
    }
}

void MaybeLog() {
    EState& e = g_e;
    Shared& s = *g_shared;
    const u64 now = NowNs();
    if (e.window_start == 0) {
        e.window_start = now;
        return;
    }
    const u64 window = now - e.window_start;
    if (window < VideoCommon::Nx2Profile::WindowNs()) {
        return;
    }
    const double seconds = static_cast<double>(window) / 1e9;
    const auto rate = [seconds](u64 value) { return static_cast<double>(value) / seconds; };
    const auto ms = [seconds](u64 ns) { return static_cast<double>(ns) / 1e6 / seconds; };
    const auto take = [](std::atomic<u64>& counter, u64& last) {
        const u64 value = counter.load(std::memory_order_relaxed);
        const u64 delta = value - last;
        last = value;
        return delta;
    };
    std::string ends;
    for (size_t i = 0; i < e.ends.size(); ++i) {
        if (e.ends[i] == 0) {
            continue;
        }
        std::string name;
        if (i < static_cast<size_t>(End::OpFirst)) {
            static constexpr std::array<const char*, 4> first{"full", "render target",
                                                              "game memory write over its pages",
                                                              "slot ring full"};
            name = first[i];
        } else if (i < static_cast<size_t>(End::PostedFirst)) {
            name = fmt::format("lent {}", op_names[i - static_cast<size_t>(End::OpFirst)]);
        } else {
            name = fmt::format("posted {}", op_names[i - static_cast<size_t>(End::PostedFirst)]);
        }
        ends += fmt::format("{}{} {:.0f}", ends.empty() ? "" : ", ", name, rate(e.ends[i]));
    }
    std::string sizes;
    for (size_t i = 0; i < e.sizes.size(); ++i) {
        sizes += fmt::format("{}{} {:.0f}", i == 0 ? "" : ", ", size_names[i], rate(e.sizes[i]));
    }
    std::string kept;
    for (size_t i = 0; i < e.kept.size(); ++i) {
        kept += fmt::format("{}{} {:.0f}", i == 0 ? "" : ", ", kept_names[i], rate(e.kept[i]));
    }
    const double scale = 16.0; // 1 in 16 unlent draws timed
    const u64 worker = take(s.ran_worker, e.last_worker);
    const u64 by_r = take(s.ran_r, e.last_r);
    const u64 by_e = take(s.ran_e, e.last_e);
    const u64 r_waits = take(s.r_waits, e.last_r_waits);
    const u64 r_wait_ns = take(s.r_wait_ns, e.last_r_wait_ns);
    const u64 compared = take(s.compared, e.last_compared);
    const u64 mismatches = take(s.mismatches, e.last_mismatches);
    const u64 count_mismatches = take(s.count_mismatches, e.last_count_mismatches);
    const u64 other_writes = take(s.other_thread_writes, e.last_other_writes);
    LOG_INFO(HW_GPU,
             "Headchii par draw (HEADCHI_PAR_DRAW={}, {} workers, batch {}) {:.1f} s: draws on E "
             "{:.0f}/s, part counted or captured {:.0f}/s ({:.1f} values each), kept on E by "
             "reason/s: {}; batches (hand-overs) {:.0f}/s, wakes {:.0f}/s; batch sizes/s: {}; "
             "batch ends by reason/s: {}; ops with no open batch {:.0f}/s; E game memory writes "
             "{:.0f}/s, over in-flight pages {:.0f}/s (E finished slots {:.1f} ms/s), slot ring "
             "full {:.0f}/s, early runs {:.0f}/s; E time (1 in 16 timed, x16): fill and push "
             "{:.1f} ms/s, the part on E {:.1f} ms/s, of it on draws the workers take or could "
             "take {:.1f} ms/s; slots run by workers {:.0f}/s, by R {:.0f}/s, by E {:.0f}/s; R "
             "waited for slots {:.0f}/s {:.2f} ms/s; game memory writes on other threads "
             "{:.0f}/s; check (must be 0): compared {:.0f}/s, mismatches {} (session {}), value "
             "counts differ {}",
             s.mode, s.threads, s.batch, seconds, rate(e.draws), rate(e.counted),
             e.counted != 0 ? static_cast<double>(e.values) / static_cast<double>(e.counted) : 0.0,
             kept, rate(e.batches), rate(e.wakes), sizes, ends, rate(e.ops_no_batch),
             rate(e.writes), rate(e.writes_over), ms(e.flush_ns), rate(e.slot_waits),
             rate(e.early_runs), ms(e.fill_ns) * scale, ms(e.part_ns) * scale,
             ms(e.part_ns_moved) * scale, rate(worker), rate(by_r), rate(by_e), rate(r_waits),
             ms(r_wait_ns), rate(other_writes), rate(compared), mismatches,
             s.mismatches_session.load(std::memory_order_relaxed), count_mismatches);
    e.window_start = now;
    e.draws = e.counted = e.batches = e.wakes = e.ops_no_batch = e.writes = e.writes_over = 0;
    e.flush_ns = e.slot_waits = e.early_runs = e.values = e.sampled = 0;
    e.fill_ns = e.part_ns = e.part_ns_moved = 0;
    e.kept.fill(0);
    e.ends.fill(0);
    e.sizes.fill(0);
}

} // Anonymous namespace

int InitSlow() noexcept {
    static std::once_flag once;
    std::call_once(once, [] {
        const int mode = ReadSwitch("HEADCHI_PAR_DRAW", 0, 0, 3);
        if (mode > 0) {
            g_shared = new Shared{};
            g_shared->mode = mode;
            g_shared->threads = static_cast<u32>(ReadSwitch("HEADCHI_PAR_DRAW_THREADS", 3, 1, 8));
            g_shared->batch = static_cast<u32>(ReadSwitch("HEADCHI_PAR_DRAW_BATCH", 32, 4, 256));
            g_shared->cores = ReadSwitch("HEADCHI_PAR_DRAW_CORES", 0, 0, 1);
            if (mode >= 2) {
                g_shared->workers.reserve(g_shared->threads);
                for (u32 i = 0; i < g_shared->threads; ++i) {
                    g_shared->workers.emplace_back(WorkerMain, i);
                }
            }
            static constexpr std::array<const char*, 4> names{"off", "dry count", "check", "on"};
            LOG_INFO(HW_GPU,
                     "HEADCHI_PAR_DRAW={} ({}): {} workers, batch {}; part 1 = the draw's handle "
                     "values",
                     mode, names[mode], mode >= 2 ? g_shared->threads : 0U, g_shared->batch);
        }
        g_mode.store(mode, std::memory_order_relaxed);
    });
    return g_mode.load(std::memory_order_relaxed);
}

bool CaptureDraw(Tegra::MemoryManager& memory, std::span<const Shader::Info> infos,
                 const std::array<const ConstBufferInfo*, 5>& const_buffers,
                 u64 storage_alignment, bool null_pointer_handles, Capture& out) {
    out = {};
    const int mode = Mode();
    if (mode <= 0) {
        return false;
    }
    EState& e = g_e;
    Shared& s = *g_shared;
    // The batch is full: hand it over before this draw (its slots are all published by now).
    if (e.batch_draws >= s.batch) {
        EndBatch(End::Full);
    }
    // Count and pages first (no game memory read).
    u32 count = 0;
    u32 stage_mask = 0;
    bool program = false;
    Pages pages;
    const size_t stages = (std::min)(infos.size(), NumStages);
    for (size_t stage = 0; stage < stages; ++stage) {
        const Shader::Info& info = infos[stage];
        if (!VideoCommon::StageReadsHandles(info)) {
            continue;
        }
        stage_mask |= 1U << stage;
        const ConstBufferInfo* const cbufs = const_buffers[stage];
        const auto words = [&](u32 cbuf, u64 offset, u64 bytes) {
            if (cbuf < NumCbufs) {
                pages.Add(cbufs[cbuf].address + offset, bytes);
            }
        };
        const auto add = [&](const auto& desc) {
            if (desc.handle_program != ~0U) {
                program = true;
                return;
            }
            count += desc.count;
            if (desc.count != 0) {
                words(desc.cbuf_index, desc.cbuf_offset,
                      (u64{desc.count - 1} << desc.size_shift) + sizeof(u32));
            }
            if constexpr (requires { desc.has_secondary; }) {
                if (desc.has_secondary) {
                    words(desc.secondary_cbuf_index, desc.secondary_cbuf_offset, sizeof(u32));
                }
            }
        };
        for (const auto& desc : info.texture_buffer_descriptors) {
            add(desc);
        }
        for (const auto& desc : info.image_buffer_descriptors) {
            add(desc);
        }
        for (const auto& desc : info.texture_descriptors) {
            add(desc);
        }
        for (const auto& desc : info.image_descriptors) {
            add(desc);
        }
    }
    const auto keep = [&](Kept why) {
        ++e.kept[static_cast<size_t>(why)];
        return false;
    };
    if (program) {
        return keep(Kept::HandleProgram);
    }
    if (count == 0) {
        return keep(Kept::NoValues);
    }
    if (count > MaxValues) {
        return keep(Kept::TooMany);
    }
    ++e.counted;
    e.values += count;
    e.sample_moved = true;
    ++e.batch_draws;
    if (mode == 1) {
        if (pages.wide) {
            e.pages_open.wide = true;
            e.pages_open.any = true;
        }
        for (size_t i = 0; i < pages.bits.size(); ++i) {
            e.pages_open.bits[i] |= pages.bits[i];
        }
        e.pages_open.any |= pages.any;
        return false;
    }
    // Modes 2 and 3: the next slot (it must be Done or unused).
    const u64 serial = e.next_serial;
    Slot& slot = s.slots[serial & SlotMask];
    if (const u32 state = slot.state.load(std::memory_order_acquire);
        state != Free && state != Done) {
        ++e.slot_waits;
        const u64 begin = NowNs();
        FinishAll();
        e.flush_ns += NowNs() - begin;
    }
    slot.state.store(Filling, std::memory_order_relaxed);
    slot.serial.store(serial, std::memory_order_relaxed);
    slot.serial_low.store(static_cast<u32>(serial), std::memory_order_relaxed);
    slot.memory = &memory;
    slot.infos = infos.data();
    slot.num_infos = static_cast<u32>(stages);
    slot.stage_mask = stage_mask;
    slot.count = count;
    slot.null_pointers = null_pointer_handles;
    slot.early = false;
    slot.alignment = storage_alignment;
    slot.dest = nullptr;
    slot.expected_count = 0;
    for (size_t stage = 0; stage < stages; ++stage) {
        if ((stage_mask >> stage) & 1) {
            std::memcpy(slot.cbufs[stage].data(), const_buffers[stage],
                        sizeof(ConstBufferInfo) * NumCbufs);
        }
    }
    e.next_serial = serial + 1;
    ++e.captured_count;
    if (pages.wide) {
        e.pages_flight.wide = true;
    }
    for (size_t i = 0; i < pages.bits.size(); ++i) {
        e.pages_flight.bits[i] |= pages.bits[i];
    }
    e.pages_flight.any |= pages.any;
    out.serial = serial;
    out.count = count;
    return true;
}

void NoteKeptOther() {
    if (Mode() > 0) {
        ++g_e.kept[static_cast<size_t>(Kept::OtherPath)];
    }
}

void PublishExpected(const Capture& capture, const std::vector<u32>& values) {
    Slot& slot = g_shared->slots[capture.serial & SlotMask];
    slot.expected_count = static_cast<u32>(values.size());
    std::memcpy(slot.expected.data(), values.data(),
                sizeof(u32) * (std::min)(values.size(), size_t{MaxValues}));
    slot.state.store(Captured, std::memory_order_release);
}

void PublishTo(u64 serial, u32* dest) {
    Slot& slot = g_shared->slots[serial & SlotMask];
    slot.dest = dest;
    if (slot.early) {
        // E evaluated it before a write inside the draw's own fill: finished here.
        slot.state.store(Claimed, std::memory_order_relaxed);
        Run(slot, false);
        g_shared->ran_e.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    slot.state.store(Captured, std::memory_order_release);
}

void Cancel(u64 serial) {
    Shared& s = *g_shared;
    Slot& slot = s.slots[serial & SlotMask];
    if (slot.serial.load(std::memory_order_relaxed) != serial ||
        slot.state.load(std::memory_order_relaxed) != Filling) {
        return;
    }
    slot.state.store(Done, std::memory_order_release);
    s.done_count.fetch_add(1, std::memory_order_release);
}

void Await(u32 serial_low) {
    Shared& s = *g_shared;
    Slot& slot = s.slots[serial_low & SlotMask];
    u64 begin = 0;
    for (;;) {
        // A newer serial in the slot: E reused it, which it does only after this one was Done.
        if (slot.serial_low.load(std::memory_order_acquire) != serial_low) {
            break;
        }
        const u32 state = slot.state.load(std::memory_order_acquire);
        if (state == Done) {
            break;
        }
        if (state == Captured && TryClaim(slot)) {
            Run(slot, false);
            s.ran_r.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (begin == 0) {
            begin = NowNs();
        }
        Pause();
    }
    if (begin != 0) {
        s.r_waits.fetch_add(1, std::memory_order_relaxed);
        s.r_wait_ns.fetch_add(NowNs() - begin, std::memory_order_relaxed);
    }
}

void NoteDraw(GPUVAddr color0, GPUVAddr zeta) {
    if (Mode() <= 0) {
        return;
    }
    // FRITCHII_ESPLIT: E2 fills (and captures), so E's state is E2's; E1 outside a join leaves it
    // alone. The fill calls NoteDraw itself there, with the registers it reads (FillRing).
    if (VideoCommon::ESplit::ShouldHand()) {
        return;
    }
    EState& e = g_e;
    ++e.draws;
    if (color0 != e.color0 || zeta != e.zeta) {
        e.color0 = color0;
        e.zeta = zeta;
        if (e.batch_draws != 0) {
            EndBatch(End::RenderTarget);
        }
    }
    if ((++e.log_tick & 511) == 0) {
        MaybeLog();
    }
}

/// LentOp (one_follower.h:129-141) that may write game memory or change its mappings when R
/// runs it: dispatch (compute writes reach memory through read back), query (reports into game
/// memory), fence (semaphore and sync point releases), read back (FlushRegion*, the downloads),
/// invalidation (UnmapMemory changes the mappings a handle word is read through), copy (DMA,
/// inline uploads), frame end (TickFrame's flushes), other (unknown: assumed to write). Not:
/// draw and clear (GPU-side images and buffers; game memory only changes through a later read
/// back), channel (a rebind).
[[nodiscard]] bool OpMayWrite(u8 op) {
    return op != 0 /* Draw */ && op != 1 /* Clear */ && op != 9 /* Channel */;
}

void NoteOp(u8 op, bool lent) {
    if (Mode() <= 0) {
        return;
    }
    Shared& s = *g_shared;
    // FRITCHII_ESPLIT: E1 outside a join (a posted op it queues for E2, ASYNC_KINDS bit 3): E's
    // state is E2's, nothing is checked here. HeadchiParOpUnchecked (must be 0 with modes 2 and 3):
    // run them with FRITCHII_ESPLIT_ASYNC_KINDS=7 (posted ops join: E2 drained, E1 checks here).
    if (VideoCommon::ESplit::ShouldHand()) {
        if (s.mode >= 2 && OpMayWrite(op)) {
            const u64 total = s.ops_unchecked.fetch_add(1, std::memory_order_relaxed) + 1;
            if (total <= 8) {
                LOG_ERROR(HW_GPU,
                          "HEADCHI_PAR_DRAW: HeadchiParOpUnchecked: a posted {} op queued by E1 "
                          "under FRITCHII_ESPLIT ({} since boot; set FRITCHII_ESPLIT_ASYNC_KINDS=7)",
                          op_names[(std::min<size_t>)(op, op_names.size() - 1)], total);
            }
        }
        return;
    }
    EState& e = g_e;
    if (e.batch_draws == 0) {
        ++e.ops_no_batch;
    } else {
        const size_t first =
            static_cast<size_t>(lent ? End::OpFirst : End::PostedFirst);
        EndBatch(static_cast<End>(first + (std::min<size_t>)(op, op_names.size() - 1)));
    }
    // Before the render thread runs an op that may write game
    // memory, every published slot is done, so no worker still reads a word the op changes. Mode
    // 2 (check: R never awaits a slot) finishes at every op. A draw, clear or channel op makes E
    // wait for nothing. FinishAll leaves a Filling slot (a lend from inside the fill) alone.
    if (s.mode >= 2 && (s.mode == 2 || OpMayWrite(op))) {
        const u64 begin = NowNs();
        FinishAll();
        e.flush_ns += NowNs() - begin;
    }
}

void NoteGuestWriteSlow(GPUVAddr address, u64 size) {
    Shared& s = *g_shared;
    if (!VideoCommon::OneFollower::OnEngineThread()) {
        // R's writes come in packet order, after the slots of the packets before them (Await);
        // counted only, to see how many there are.
        s.other_thread_writes.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // FRITCHII_ESPLIT: E1 writes game memory only in joins (E1Touch, must be 0); one outside a
    // join is not checked here (E2 owns E's state): counted as HeadchiParOpUnchecked.
    if (VideoCommon::ESplit::ShouldHand()) [[unlikely]] {
        s.ops_unchecked.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    EState& e = g_e;
    ++e.writes;
    if (s.mode == 1) {
        if (e.pages_open.Hits(address, size) || e.pages_prev.Hits(address, size)) {
            ++e.writes_over;
        }
        return;
    }
    if (!e.pages_flight.any) {
        return;
    }
    if (AllDone()) {
        e.pages_flight.Clear();
        e.retire = e.next_serial;
        return;
    }
    if (!e.pages_flight.Hits(address, size)) {
        return;
    }
    ++e.writes_over;
    const u64 begin = NowNs();
    if (e.batch_draws != 0) {
        EndBatch(End::GuestWrite);
    }
    FinishAll();
    e.pages_flight.Clear();
    e.flush_ns += NowNs() - begin;
}

FillTimer::FillTimer() noexcept : FillTimer(!VideoCommon::ESplit::ShouldHand()) {}

FillTimer::FillTimer(bool here) noexcept : start{0} {
    if (!here || Mode() <= 0) {
        return;
    }
    EState& e = g_e;
    e.sample_moved = false;
    if ((++e.sample_counter & 15) == 0) {
        e.sampling = true;
        start = NowNs();
    }
}

FillTimer::~FillTimer() {
    if (start == 0) {
        return;
    }
    EState& e = g_e;
    e.fill_ns += NowNs() - start;
    ++e.sampled;
    e.sampling = false;
}

void Shutdown() {
    if (g_shared == nullptr || g_shared->workers.empty()) {
        return;
    }
    Shared& s = *g_shared;
    s.stop.store(true, std::memory_order_seq_cst);
    // A sleeping worker waits for `published` to change: moved once, after `stop` (a worker
    // checks `stop` before it claims anything, so the moved value is never claimed).
    s.published.fetch_add(1, std::memory_order_seq_cst);
    s.published.notify_all();
    s.workers.clear(); // joins each
    LOG_INFO(HW_GPU, "HEADCHI_PAR_DRAW: workers stopped and joined");
}

PartTimer::PartTimer() noexcept : start{0} {
    if (g_mode.load(std::memory_order_relaxed) > 0 && g_e.sampling) {
        start = NowNs();
    }
}

PartTimer::~PartTimer() {
    if (start == 0) {
        return;
    }
    EState& e = g_e;
    const u64 ns = NowNs() - start;
    e.part_ns += ns;
    if (e.sample_moved) {
        e.part_ns_moved += ns;
    }
}

} // namespace Headchii::ParDraw
