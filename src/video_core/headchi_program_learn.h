// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>

#include "common/common_types.h"

/// HEADCHI_PROGRAM_LEARN (boot, default 0 = off): the first draw with a shader program the shader
/// cache does not know yet reads the program from the game's memory and lowers it to Maxwell code,
/// on the GPU back thread, even when its pipeline was prepared long before. A camera turn towards a
/// new part of the world brings many of them in a few frames. With 1 the programs of earlier runs
/// are kept in a file for each game and lowered on a thread of their own while the game starts; the
/// first draw still reads the program as before, and takes the ready result only when every byte it
/// read is the same.
///   0: as before.
///   1: on. The first run with it only learns.
///   2: check. Learns as 1 does, but every first use is lowered as before and the result compared
///      with the ready one. Its log lines say what each step of a first use costs without the
///      switch.
///
/// Lowering looks at nothing but the program's instructions and its tessellation stage. Geometry
/// programs are the exception (their own address goes into the code): they are left out.
///
/// This part is what the callers need; headchi_program_store.h has the store.
namespace Headchii::ProgramLearn {

[[nodiscard]] constexpr int ParseMode(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return 0;
    }
    return value[0] == '1' ? 1 : value[0] == '2' ? 2 : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ParseMode(std::getenv("HEADCHI_PROGRAM_LEARN"));
    return mode;
}

/// What a first use is made of. Only timed while the switch is on.
enum class Step : u32 {
    First,    ///< all the shader cache does for a program it does not know, refused ones too
    Read,     ///< of First: header and instructions read from the game's memory
    Wait,     ///< of Read: its flushes, on the back thread the waits for the render thread
    Look,     ///< of First: the ready result looked for
    Lower,    ///< of First: lowered on the spot
    Pack,     ///< of First: the lowered code put in the form the shader cache keeps
    Hash,     ///< of First: the program's key and the hash of its lowered code
    Register, ///< of First: entered in the cache, its pages protected
    SaveList, ///< not of First: the list of used pipelines written (SaveUsedPipelines)
    Count,
};
inline constexpr size_t NumSteps = static_cast<size_t>(Step::Count);

struct Row {
    std::atomic<u64> count{};
    std::atomic<u64> ns{};
    std::atomic<u64> longest_ns{}; ///< since the last log line
};

/// Since the store was opened.
struct Stats {
    std::array<Row, NumSteps> steps{};
    std::atomic<u64> taken{};   ///< ready results used
    std::atomic<u64> lowered{}; ///< lowered on the spot
    std::atomic<u64> checked{}; ///< mode 2: compared with a ready result
    std::atomic<u64> differ{};  ///< of these: not the same (must be 0)

    void Reset() noexcept {
        for (Row& row : steps) {
            row.count.store(0, std::memory_order_relaxed);
            row.ns.store(0, std::memory_order_relaxed);
            row.longest_ns.store(0, std::memory_order_relaxed);
        }
        taken.store(0, std::memory_order_relaxed);
        lowered.store(0, std::memory_order_relaxed);
        checked.store(0, std::memory_order_relaxed);
        differ.store(0, std::memory_order_relaxed);
    }
    void Note(Step step, u64 took) noexcept {
        Row& row = steps[static_cast<size_t>(step)];
        row.count.fetch_add(1, std::memory_order_relaxed);
        row.ns.fetch_add(took, std::memory_order_relaxed);
        u64 longest = row.longest_ns.load(std::memory_order_relaxed);
        while (took > longest && !row.longest_ns.compare_exchange_weak(
                                     longest, took, std::memory_order_relaxed)) {
        }
    }
};
inline Stats g_stats;

[[nodiscard]] inline u64 Now() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

/// This thread is reading a program (Step::Read): its flushes are timed as Step::Wait.
inline thread_local bool t_reading = false;

/// Times its scope, or up to End(), as `step`. Nothing with the switch off or `on` false.
class StepScope {
public:
    explicit StepScope(Step step_, bool on = true) noexcept
        : step{step_}, begin{on && Mode() != 0 ? Now() : 0} {
        if (begin != 0 && step == Step::Read) {
            t_reading = true;
        }
    }
    ~StepScope() {
        End();
    }
    StepScope(const StepScope&) = delete;
    StepScope& operator=(const StepScope&) = delete;

    void End() noexcept {
        if (begin == 0) {
            return;
        }
        if (step == Step::Read) {
            t_reading = false;
        }
        g_stats.Note(step, Now() - begin);
        begin = 0;
    }

private:
    Step step;
    u64 begin;
};

/// Follows the file of the game that starts now; the one before is finished first. Does nothing
/// with the switch off.
void Open(const std::filesystem::path& path);
/// Writes what is new, ends the thread and forgets the programs.
void Close();

} // namespace Headchii::ProgramLearn
