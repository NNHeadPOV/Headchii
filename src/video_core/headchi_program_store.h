// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <istream>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "video_core/headchi_program_learn.h"

/// The programs of HEADCHI_PROGRAM_LEARN (headchi_program_learn.h) and their file.
///
/// Only native programs are in the file, never lowered code: each start lowers them with the code
/// of the build that runs, so a new Headchii never takes the result of an old one. A new version of
/// the game has other bytes, which are other programs here: they are learned beside the old ones,
/// and those go when the file is full.
namespace Headchii::ProgramLearn {

using Shader::Ampere::Instruction;
using Shader::Ampere::LoweredProgram;
using Shader::Ampere::TessellationStage;

struct Limits {
    size_t file_programs = 8192;
    u64 file_bytes = 64ULL << 20;
    /// Native and lowered code held. The programs of the file get half of it, so that there is
    /// always room for new ones.
    u64 memory_bytes = 256ULL << 20;
    /// Between two looks at what is new.
    std::chrono::milliseconds write_every{10'000};
};

/// As ProgramCaptureState::MaximumInstructions.
inline constexpr u32 MaxInstructions = 65536;

struct Program {
    TessellationStage stage = TessellationStage::None;
    std::vector<Instruction> native;

    [[nodiscard]] bool Is(std::span<const Instruction> other, TessellationStage other_stage) const {
        return stage == other_stage && native.size() == other.size() &&
               std::memcmp(native.data(), other.data(), other.size_bytes()) == 0;
    }
};

[[nodiscard]] inline u64 HashOf(std::span<const Instruction> native, TessellationStage stage) {
    return Common::CityHash64(reinterpret_cast<const char*>(native.data()), native.size_bytes()) +
           static_cast<u64>(stage) * 0x9e3779b97f4a7c15ULL;
}
using HashFunction = u64 (*)(std::span<const Instruction>, TessellationStage);

/// Where the traps are, as GenericEnvironment::LowerNativeCode lists them. It has checked their
/// guards against the live constants before it asks for a lowered program.
[[nodiscard]] inline std::vector<u32> TrapOffsets(std::span<const Instruction> native) {
    std::vector<u32> traps;
    for (u32 i = 0; i < native.size(); ++i) {
        if (native[i].Bits(0, 12) == 0x95c) {
            traps.push_back(i * static_cast<u32>(sizeof(Instruction)));
        }
    }
    return traps;
}

/// As GenericEnvironment::LowerNativeCode lowers everything but a geometry program. The address is
/// left out: only a geometry program's code depends on it.
[[nodiscard]] inline LoweredProgram LowerAhead(std::span<const Instruction> native,
                                               TessellationStage stage) {
    const std::vector<u32> traps = TrapOffsets(native);
    return Shader::Ampere::LowerToMaxwell(native, {.geometry = false,
                                                   .tensor = true,
                                                   .native_code_address = 0,
                                                   .verified_traps = traps,
                                                   .tessellation_stage = stage});
}

[[nodiscard]] inline bool Same(const LoweredProgram& a, const LoweredProgram& b) {
    return a.instructions == b.instructions &&
           a.source_instruction_offsets == b.source_instruction_offsets &&
           a.source_size == b.source_size &&
           a.required_texture_buffer == b.required_texture_buffer &&
           a.high_uniform_registers == b.high_uniform_registers && a.error == b.error;
}

// The file: one record after the other, each with a hash of its own, so that new programs are only
// added at its end. A game that is closed hard leaves at most half a record there.
struct RecordHeader {
    u32 magic = 0x50504348; // "HCPP", also the version
    u32 stage{};
    u32 count{}; ///< instructions
    u32 unused{};
    u64 hash{}; ///< HashOf
};
static_assert(sizeof(RecordHeader) == 24);

[[nodiscard]] inline u64 RecordBytes(size_t instructions) noexcept {
    return sizeof(RecordHeader) + u64{instructions} * sizeof(Instruction);
}

[[nodiscard]] inline std::string RecordOf(const Program& program) {
    RecordHeader header{};
    header.stage = static_cast<u32>(program.stage);
    header.count = static_cast<u32>(program.native.size());
    header.hash = HashOf(program.native, program.stage);
    std::string bytes(RecordBytes(program.native.size()), '\0');
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(header), program.native.data(),
                program.native.size() * sizeof(Instruction));
    return bytes;
}

struct FileContents {
    std::vector<Program> programs;
    u64 good_bytes{}; ///< up to the first record that is not whole
};

/// Reads up to the end, the limits, or the first record that is not one of ours, whole and
/// undamaged.
[[nodiscard]] inline FileContents ReadRecords(std::istream& in, const Limits& limits = {}) {
    FileContents contents;
    while (contents.programs.size() < limits.file_programs) {
        RecordHeader header{};
        in.read(reinterpret_cast<char*>(&header), sizeof(header));
        if (in.gcount() != sizeof(header) || header.magic != RecordHeader{}.magic ||
            header.stage > static_cast<u32>(TessellationStage::Evaluation) || header.count == 0 ||
            header.count > MaxInstructions ||
            contents.good_bytes + RecordBytes(header.count) > limits.file_bytes) {
            break;
        }
        Program program;
        program.stage = static_cast<TessellationStage>(header.stage);
        program.native.resize(header.count);
        const auto bytes = static_cast<std::streamsize>(header.count * sizeof(Instruction));
        in.read(reinterpret_cast<char*>(program.native.data()), bytes);
        if (in.gcount() != bytes || HashOf(program.native, program.stage) != header.hash) {
            break;
        }
        contents.good_bytes += RecordBytes(header.count);
        contents.programs.push_back(std::move(program));
    }
    return contents;
}

/// The programs with their lowered code. Find and Add from any thread, Open and Close from one.
class Store {
public:
    /// The tests bring small limits, and a hash that is the same for all: nothing may rest on it.
    explicit Store(const Limits& limits_ = {}, HashFunction hash_ = &HashOf)
        : limits{limits_}, hash_of{hash_} {}
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    ~Store() {
        Close();
    }

    void Open(std::filesystem::path path_) {
        Close();
        path = std::move(path_);
        g_stats.Reset();
        loaded.store(false, std::memory_order_release);
        in_file.clear();
        file_bytes = 0;
        may_write = true;
        rewritten = false;
        before = {};
        {
            std::scoped_lock lock{mutex};
            open = true;
        }
        try {
            worker = std::jthread([this](std::stop_token stop) { Run(stop); });
        } catch (const std::system_error& error) {
            LOG_WARNING(HW_GPU, "Programs learned: no thread to be had ({}), left off",
                        error.what());
            std::scoped_lock lock{mutex};
            open = false;
        }
    }

    /// Ends the thread: after the program it lowers at the moment, and after writing what is new.
    void Close() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
        std::scoped_lock lock{mutex};
        open = false;
        entries.clear();
        waiting.clear();
        held_bytes = 0;
    }

    /// The lowered code of this very program, null when there is none (yet).
    [[nodiscard]] std::shared_ptr<const LoweredProgram> Find(std::span<const Instruction> native,
                                                             TessellationStage stage) {
        const u64 hash = hash_of(native, stage);
        std::scoped_lock lock{mutex};
        const auto it = entries.find(hash);
        // The hash only finds a candidate. What decides is every byte.
        if (it == entries.end() || !it->second.program->Is(native, stage)) {
            return nullptr;
        }
        if (!it->second.used) {
            it->second.used = true;
            waiting.push_back(hash); // the file may have been made anew without it
        }
        return it->second.lowered;
    }

    /// A program that was lowered just now; it is written to the file later.
    void Add(std::span<const Instruction> native, TessellationStage stage,
             const LoweredProgram& lowered) {
        if (native.empty() || !lowered) {
            return;
        }
        Program program;
        program.stage = stage;
        program.native.assign(native.begin(), native.end());
        const u64 hash = hash_of(native, stage);
        auto code = std::make_shared<const LoweredProgram>(lowered);
        std::scoped_lock lock{mutex};
        if (open && Insert(hash, std::move(program), std::move(code), true, limits.memory_bytes)) {
            waiting.push_back(hash);
        }
    }

    [[nodiscard]] size_t Size() const {
        std::scoped_lock lock{mutex};
        return entries.size();
    }
    [[nodiscard]] u64 HeldBytes() const {
        std::scoped_lock lock{mutex};
        return held_bytes;
    }
    /// For the tests: the file's programs are all lowered.
    [[nodiscard]] bool Loaded() const {
        return loaded.load(std::memory_order_acquire);
    }
    /// Size of the file after the last write.
    [[nodiscard]] u64 FileBytes() const {
        return file_bytes.load();
    }

private:
    struct Entry {
        std::shared_ptr<const Program> program;
        std::shared_ptr<const LoweredProgram> lowered;
        bool used{}; ///< by a draw or dispatch of this run
    };
    struct Snapshot {
        std::array<u64, NumSteps> count{};
        std::array<u64, NumSteps> ns{};
        u64 taken{};
        u64 lowered{};
    };

    // mutex held. False when it (or another with its hash) is there already, or has no room.
    bool Insert(u64 hash, Program&& program, std::shared_ptr<const LoweredProgram> lowered,
                bool used, u64 limit) {
        const u64 bytes = sizeof(Entry) + sizeof(Program) + sizeof(LoweredProgram) +
                          program.native.size() * sizeof(Instruction) +
                          lowered->instructions.size() * sizeof(u64) +
                          lowered->source_instruction_offsets.size() * sizeof(u32);
        if (held_bytes + bytes > limit || entries.contains(hash)) {
            return false;
        }
        entries.emplace(hash, Entry{.program = std::make_shared<const Program>(std::move(program)),
                                    .lowered = std::move(lowered),
                                    .used = used});
        held_bytes += bytes;
        return true;
    }

    void Run(const std::stop_token& stop) {
        Common::SetCurrentThreadName("Program learn");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        try {
            Load(stop);
        } catch (const std::exception& error) {
            LOG_WARNING(HW_GPU, "Programs learned: the file could not be taken in ({})",
                        error.what());
            may_write = false;
        }
        loaded.store(true, std::memory_order_release);
        std::condition_variable_any sleep;
        std::mutex sleep_mutex;
        // Once more after the stop, also when that came while the file was taken in.
        for (bool last = false; !last;) {
            {
                std::unique_lock lock{sleep_mutex};
                sleep.wait_for(lock, stop, limits.write_every, [] { return false; });
            }
            last = stop.stop_requested();
            try {
                Write();
                Report(last);
            } catch (const std::exception& error) {
                LOG_WARNING(HW_GPU, "Programs learned: {}", error.what());
                may_write = false;
            }
        }
    }

    void Load(const std::stop_token& stop) {
        const u64 begin = Now();
        FileContents contents;
        std::error_code ec;
        const u64 size = std::filesystem::file_size(path, ec);
        if (!ec) {
            {
                std::ifstream file{path, std::ios::binary};
                may_write = file.is_open(); // else it is somebody else's now: left as it is
                contents = ReadRecords(file, limits);
            }
            if (!may_write) {
                LOG_WARNING(HW_GPU, "Programs learned: {} can't be read", path.string());
            } else if (contents.good_bytes != size) {
                LOG_WARNING(HW_GPU,
                            "Programs learned: the file is good up to byte {} of {}, the rest is "
                            "cut off",
                            contents.good_bytes, size);
                std::filesystem::resize_file(path, contents.good_bytes, ec);
                may_write = !ec;
            }
        }
        file_bytes = contents.good_bytes;
        for (const Program& program : contents.programs) {
            in_file.insert(hash_of(program.native, program.stage));
        }
        const u64 begin_lowering = Now();
        size_t ready = 0;
        size_t refused = 0;
        size_t left_out = 0;
        for (Program& program : contents.programs) {
            if (stop.stop_requested()) {
                break;
            }
            const u64 hash = hash_of(program.native, program.stage);
            auto lowered =
                std::make_shared<const LoweredProgram>(LowerAhead(program.native, program.stage));
            if (!*lowered) {
                ++refused; // by this build; a draw finds out for itself
                continue;
            }
            std::scoped_lock lock{mutex};
            ++(Insert(hash, std::move(program), std::move(lowered), false, limits.memory_bytes / 2)
                   ? ready
                   : left_out);
        }
        const u64 end = Now();
        LOG_INFO(HW_GPU,
                 "Programs learned (HEADCHI_PROGRAM_LEARN={}): {} from earlier runs, {} KiB, read "
                 "in {:.1f} ms, {} lowered in {:.1f} ms on a thread of their own{}; {} left out "
                 "(no room or there already), {} this build does not lower",
                 Mode(), contents.programs.size(), contents.good_bytes >> 10,
                 static_cast<double>(begin_lowering - begin) / 1e6, ready,
                 static_cast<double>(end - begin_lowering) / 1e6,
                 stop.stop_requested() ? ", stopped by the exit" : "", left_out, refused);
    }

    /// Adds the new programs to the file. When they do not fit, the file is made anew, once a run,
    /// from the programs this run has used: those of older versions of the game go.
    void Write() {
        std::vector<std::pair<u64, std::shared_ptr<const Program>>> programs;
        {
            std::scoped_lock lock{mutex};
            for (const u64 hash : waiting) {
                if (const auto it = entries.find(hash);
                    it != entries.end() && !in_file.contains(hash)) {
                    programs.emplace_back(hash, it->second.program);
                }
            }
            waiting.clear();
        }
        if (programs.empty() || !may_write) {
            return;
        }
        u64 bytes = FileBytes();
        for (const auto& [hash, program] : programs) {
            bytes += RecordBytes(program->native.size());
        }
        if (bytes > limits.file_bytes || in_file.size() + programs.size() > limits.file_programs) {
            if (rewritten) {
                LOG_INFO(HW_GPU, "Programs learned: the file is full with this run's programs");
                may_write = false;
                return;
            }
            rewritten = true;
            programs.clear();
            {
                std::scoped_lock lock{mutex};
                for (const auto& [hash, entry] : entries) {
                    if (entry.used) {
                        programs.emplace_back(hash, entry.program);
                    }
                }
            }
            Rewrite(programs);
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (!Append(path, std::ios::app, programs)) {
            LOG_WARNING(HW_GPU, "Programs learned: {} can't be written", path.string());
            std::filesystem::resize_file(path, FileBytes(), ec); // no half record, if possible
            may_write = false;
            return;
        }
        file_bytes = bytes;
        for (const auto& [hash, program] : programs) {
            in_file.insert(hash);
        }
    }

    /// To a file beside it first: a crash leaves the old one.
    void Rewrite(std::vector<std::pair<u64, std::shared_ptr<const Program>>>& programs) {
        u64 bytes = 0;
        size_t fit = 0;
        while (fit < programs.size() && fit < limits.file_programs &&
               bytes + RecordBytes(programs[fit].second->native.size()) <= limits.file_bytes) {
            bytes += RecordBytes(programs[fit].second->native.size());
            ++fit;
        }
        programs.resize(fit);
        std::filesystem::path beside = path;
        beside += ".new";
        std::error_code ec;
        if (Append(beside, std::ios::trunc, programs)) {
            std::filesystem::rename(beside, path, ec);
        } else {
            ec = std::make_error_code(std::errc::io_error);
        }
        if (ec) {
            LOG_WARNING(HW_GPU, "Programs learned: the full file can't be made anew ({})",
                        ec.message());
            std::filesystem::remove(beside, ec);
            may_write = false;
            return;
        }
        LOG_INFO(HW_GPU,
                 "Programs learned: the file was full ({} programs, {} KiB); it now holds the {} "
                 "this run has used, {} KiB",
                 in_file.size(), FileBytes() >> 10, programs.size(), bytes >> 10);
        in_file.clear();
        for (const auto& [hash, program] : programs) {
            in_file.insert(hash);
        }
        file_bytes = bytes;
    }

    [[nodiscard]] static bool Append(
        const std::filesystem::path& to, std::ios::openmode how,
        const std::vector<std::pair<u64, std::shared_ptr<const Program>>>& programs) {
        std::ofstream file{to, std::ios::binary | how};
        for (const auto& [hash, program] : programs) {
            const std::string bytes = RecordOf(*program);
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        file.close();
        return static_cast<bool>(file);
    }

    /// What happened since the last line, if something did; at the end everything since the start.
    void Report(bool last) {
        Snapshot now;
        std::array<double, NumSteps> longest{};
        for (size_t i = 0; i < NumSteps; ++i) {
            Row& row = g_stats.steps[i];
            now.count[i] = row.count.load(std::memory_order_relaxed);
            now.ns[i] = row.ns.load(std::memory_order_relaxed);
            longest[i] =
                static_cast<double>(row.longest_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
        }
        now.taken = g_stats.taken.load(std::memory_order_relaxed);
        now.lowered = g_stats.lowered.load(std::memory_order_relaxed);
        size_t held = 0;
        u64 bytes = 0;
        {
            std::scoped_lock lock{mutex};
            held = entries.size();
            bytes = held_bytes;
        }
        const auto line = [&](const char* when, const Snapshot& from) {
            const auto count = [&](Step step) {
                const auto i = static_cast<size_t>(step);
                return now.count[i] - from.count[i];
            };
            const auto ms = [&](Step step) {
                const auto i = static_cast<size_t>(step);
                return static_cast<double>(now.ns[i] - from.ns[i]) / 1e6;
            };
            const double named = ms(Step::Read) + ms(Step::Look) + ms(Step::Lower) +
                                 ms(Step::Pack) + ms(Step::Hash) + ms(Step::Register);
            LOG_INFO(HW_GPU,
                     "Programs learned {} (HEADCHI_PROGRAM_LEARN={}): {} met for the first time in "
                     "{:.2f} ms = reading {:.2f} (of it {} flushes that waited {:.2f}), looking "
                     "for ready ones {:.2f}, lowering {:.2f}, packing {:.2f}, hashing {:.2f}, "
                     "registering {:.2f}, the rest {:.2f}; {} taken ready, {} lowered there; list "
                     "of used pipelines written {} times in {:.2f} ms; {} held, {} KiB, file {} "
                     "KiB; checked {}, {} differ (must be 0)",
                     when, Mode(), count(Step::First), ms(Step::First), ms(Step::Read),
                     count(Step::Wait), ms(Step::Wait), ms(Step::Look), ms(Step::Lower),
                     ms(Step::Pack), ms(Step::Hash), ms(Step::Register), ms(Step::First) - named,
                     now.taken - from.taken, now.lowered - from.lowered, count(Step::SaveList),
                     ms(Step::SaveList), held, bytes >> 10, FileBytes() >> 10,
                     g_stats.checked.load(std::memory_order_relaxed),
                     g_stats.differ.load(std::memory_order_relaxed));
        };
        if (now.count != before.count) {
            const auto peak = [&](Step step) { return longest[static_cast<size_t>(step)]; };
            line("since the last line", before);
            LOG_INFO(HW_GPU,
                     "Programs learned, the longest single one of each in ms: first use {:.2f}, "
                     "reading {:.2f}, waiting {:.2f}, looking {:.2f}, lowering {:.2f}, packing "
                     "{:.2f}, hashing {:.2f}, registering {:.2f}, list {:.2f}",
                     peak(Step::First), peak(Step::Read), peak(Step::Wait), peak(Step::Look),
                     peak(Step::Lower), peak(Step::Pack), peak(Step::Hash), peak(Step::Register),
                     peak(Step::SaveList));
            before = now;
        }
        if (last) {
            line("FINAL, since the start", Snapshot{});
        }
    }

    const Limits limits;
    const HashFunction hash_of;

    mutable std::mutex mutex;               ///< of the next four
    std::unordered_map<u64, Entry> entries; ///< by hash_of
    std::vector<u64> waiting;               ///< used since the last Write, in the file or not
    u64 held_bytes{};
    bool open{};

    std::filesystem::path path;
    std::atomic<bool> loaded{};
    std::atomic<u64> file_bytes{};
    // The worker's own while it runs.
    std::unordered_set<u64> in_file;
    bool may_write = true;
    bool rewritten{};
    Snapshot before;

    std::jthread worker; ///< last: it uses all of the above
};

[[nodiscard]] Store& Instance();

/// `lower_here` lowers this program as without the switch. Not for geometry programs.
template <typename LowerHere>
[[nodiscard]] LoweredProgram Lower(Store& store, int mode, std::span<const Instruction> native,
                                   TessellationStage stage, LowerHere&& lower_here) {
    StepScope looking{Step::Look};
    const std::shared_ptr<const LoweredProgram> ready = store.Find(native, stage);
    if (ready && mode != 2) {
        g_stats.taken.fetch_add(1, std::memory_order_relaxed);
        return *ready;
    }
    looking.End();
    StepScope lowering{Step::Lower};
    LoweredProgram made = lower_here();
    lowering.End();
    g_stats.lowered.fetch_add(1, std::memory_order_relaxed);
    if (!ready) {
        store.Add(native, stage, made);
        return made;
    }
    g_stats.checked.fetch_add(1, std::memory_order_relaxed);
    if (!Same(*ready, made) && g_stats.differ.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_ERROR(HW_GPU,
                  "HEADCHI_PROGRAM_LEARN=2: a program of {} instructions was lowered to {} words "
                  "ahead and to {} now",
                  native.size(), ready->instructions.size(), made.instructions.size());
    }
    return made;
}

} // namespace Headchii::ProgramLearn
