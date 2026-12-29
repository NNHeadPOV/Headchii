// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/video_core.h"

namespace Tegra {

namespace {

using Clock = std::chrono::steady_clock;

/// The channel whose command list this thread parses.
thread_local DmaPusher* t_parsing{};

std::string Ago(Clock::time_point time, Clock::time_point now) {
    if (time == Clock::time_point{}) {
        return "never";
    }
    return fmt::format("{:.3f} ms ago",
                       std::chrono::duration<double, std::milli>(now - time).count());
}

std::string Words(std::span<const CommandHeader> words, size_t first, size_t count) {
    std::string text;
    for (size_t i = first; i < std::min(words.size(), first + count); ++i) {
        text += fmt::format(" {:08x}", words[i].argument);
    }
    return text;
}

/// How many words differ and the first that does.
std::string Difference(std::span<const CommandHeader> a, std::span<const CommandHeader> b) {
    size_t differing = 0;
    size_t first = 0;
    for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        if (a[i].argument != b[i].argument && differing++ == 0) {
            first = i;
        }
    }
    return differing == 0 ? std::string{"none differ"}
                          : fmt::format("{} differ, first word {:#x}", differing, first);
}

} // Anonymous namespace

DmaPusher::ParseScope::ParseScope(DmaPusher& pusher, std::span<const CommandHeader> words,
                                  size_t word_offset, const size_t& index, std::string_view source)
    : previous{std::exchange(t_parsing, &pusher)} {
    const DmaState& state = pusher.dma_state;
    pusher.recent_parses[pusher.parse_count++ % pusher.recent_parses.size()] = {
        .address = state.dma_get,
        .words = words,
        .word_offset = word_offset,
        .index = &index,
        .source = source,
        .method = state.method,
        .subchannel = state.subchannel,
        .method_count = state.method_count,
    };
}

DmaPusher::ParseScope::~ParseScope() {
    t_parsing = previous;
}

void DmaPusher::NoteAcquire(const Engines::Puller::PendingAcquire& acquire) {
    if (!VideoCore::g_reports_bad_commands.load(std::memory_order_relaxed)) {
        return;
    }
    recent_acquires[acquire_count++ % recent_acquires.size()] = {
        .address = acquire.address, .value = acquire.value, .reached = acquire.since};
}

void DmaPusher::NoteAcquireResumed() {
    if (acquire_count != 0 && VideoCore::g_reports_bad_commands.load(std::memory_order_relaxed)) {
        recent_acquires[(acquire_count - 1) % recent_acquires.size()].resumed = Clock::now();
    }
}

void DmaPusher::ResetBadCommandsReport() {
    bad_commands_report.clear();
}

void DmaPusher::ReportBadCommands(std::string_view what) {
    if (t_parsing == nullptr || !bad_commands_report.empty() ||
        !g_nx2_ampere.load(std::memory_order_relaxed)) {
        return;
    }
    t_parsing->LogBadCommands(what);
}

void DmaPusher::NoteSemaphoreAddress(const Engines::Puller::MethodCall& call) {
    if (t_parsing != this) {
        return;
    }
    const RecentParse& parse = recent_parses[(parse_count - 1) % recent_parses.size()];
    const size_t batch_offset = dma_state.method_count - call.method_count;
    auto& writer = static_cast<BufferMethods>(call.method) == BufferMethods::SemaphoreAddressHigh
                       ? semaphore_high
                       : semaphore_low;
    writer = {parse.address, parse.word_offset + *parse.index + batch_offset, parse.source};
}

void DmaPusher::ReportUnmappedAcquire(GPUVAddr address, u32 expected, u32 word, u32 methods_pending) {
    if (t_parsing != this || !bad_commands_report.empty() ||
        memory_manager.GpuToCpuAddress(address)) {
        return;
    }
    const auto origin = [](const AddressWriter& writer) {
        if (writer.source.empty()) {
            return std::string{"not observed"};
        }
        if (writer.source == "prefetch") {
            return fmt::format("prefetch word {:#x}", writer.word);
        }
        return fmt::format("list {:#x} word {:#x} ({})", writer.list, writer.word, writer.source);
    };
    LogBadCommands(fmt::format("unmapped semaphore acquire at {:#x}, expected {:#x}, read {:#x}; "
                               "high from {}, low from {}",
                               address, expected, word, origin(semaphore_high), origin(semaphore_low)),
                   dma_state.method_count - methods_pending);
}

void DmaPusher::LogBadCommands(std::string_view what, size_t batch_offset) {
    const auto now = Clock::now();
    const RecentParse& parse = recent_parses[(parse_count - 1) % recent_parses.size()];
    const size_t index = std::min(*parse.index + batch_offset, parse.words.size() - 1);
    const size_t size = parse.word_offset + parse.words.size();
    std::vector<std::string> lines;
    lines.push_back(fmt::format(
        "Bad commands on channel {}: {}, method {:#x} subchannel {} with {} words left, at word "
        "{:#x} of list {:#x}+{:#x} ({}, parsed from word {:#x})",
        channel_state.bind_id, what, dma_state.method, dma_state.subchannel,
        dma_state.method_count - batch_offset, parse.word_offset + index, parse.address, size,
        parse.source, parse.word_offset));

    // The headers that led there, from the state the parser had when it started on these words.
    std::string headers;
    std::vector<size_t> positions;
    for (size_t i = parse.method_count; i <= index;) {
        const CommandHeader word = parse.words[i];
        positions.push_back(i++);
        if (word.mode == SubmissionMode::Increasing || word.mode == SubmissionMode::NonIncreasing ||
            word.mode == SubmissionMode::IncreaseOnce) {
            i += word.method_count;
        }
    }
    constexpr size_t MaxHeaders = 8;
    for (size_t i = positions.size() - std::min(positions.size(), MaxHeaders);
         i < positions.size(); ++i) {
        headers += fmt::format(" {:#x}:{:08x}", parse.word_offset + positions[i],
                               parse.words[positions[i]].argument);
    }
    lines.push_back(fmt::format("  Started with method {:#x} subchannel {}, {} words left; last "
                                "headers (word:value){}",
                                parse.method, parse.subchannel, parse.method_count, headers));

    if (parse.source != "prefetch" && !dma_pushbuffer.empty()) {
        const CommandList& list = dma_pushbuffer.front();
        const u32 entry = static_cast<u32>(dma_pushbuffer_subindex);
        std::string copied = entry < list.copied_from ? "before the channel's last wait"
                                                      : Ago(list.copied_at, now);
        if (std::ranges::binary_search(list.mapped_entries, entry) &&
            list.mapped_copied_at > list.copied_at) {
            copied = Ago(list.mapped_copied_at, now) + ", after its GPU map";
        }
        lines.push_back(fmt::format(
            "  List {} of {} in its submission: submitted {}, copied {}; {} waits and resumes "
            "since the channel started, {} at the copy; {} parked methods",
            entry + 1, list.command_lists.size(), Ago(list.submitted_at, now), copied,
            suspensions.load(), list.snapshot_suspensions, parked_methods.size()));

        std::vector<CommandHeader> memory(size);
        memory_manager.ReadBlockUnsafe(parse.address, memory.data(), size * sizeof(CommandHeader));
        const std::span<const CommandHeader> in_memory{memory};
        lines.push_back(fmt::format(
            "  Words that ran against memory now: {}; device address {:#x}, GPU-written page: {}",
            Difference(parse.words, in_memory.subspan(parse.word_offset)),
            memory_manager.GpuToCpuAddress(parse.address).value_or(0),
            g_nx2_ampere
                ? fmt::to_string(IsGpuWrittenCommands(parse.address, size * sizeof(CommandHeader)))
                : "unknown"));
        const size_t copy = entry < list.submitted_offsets.size() ? list.submitted_offsets[entry]
                                                                  : list.submitted_words.size();
        if (copy + size <= list.submitted_words.size()) {
            const std::span<const CommandHeader> copy_words{list.submitted_words.data() + copy,
                                                            size};
            lines.push_back(fmt::format("  Copy against memory now: {}; copy against what ran: {}",
                                        Difference(copy_words, in_memory),
                                        Difference(copy_words.subspan(parse.word_offset),
                                                   parse.words)));
        }
        size_t shown = 16;
        if (parse.source == "snapshot" && parse.method_count != 0 && entry != 0 &&
            parse_count >= 2 && !resumed_list_read) {
            const auto& previous = recent_parses[(parse_count - 2) % recent_parses.size()];
            const auto& header = list.command_lists[entry - 1];
            const size_t count = header.size;
            constexpr size_t MaxPrevious = 4;
            if (previous.source == "GPU copy" && previous.word_offset == 0 &&
                previous.address == header.addr && previous.words.size() == count &&
                count <= MaxPrevious && command_headers.size() == count) {
                const std::span<const CommandHeader> ran{command_headers};
                std::array<CommandHeader, MaxPrevious> current{};
                memory_manager.ReadBlockUnsafe(previous.address, current.data(), ran.size_bytes());
                lines.push_back(fmt::format(
                    "  Previous GPU copy:{} (entry {:#x}, started with method {:#x} subchannel {}, "
                    "{} words left)",
                    Words(ran, 0, count), header.raw, previous.method, previous.subchannel,
                    previous.method_count));
                const size_t offset = list.submitted_offsets[entry - 1];
                if (offset + count <= list.submitted_words.size()) {
                    lines.push_back(fmt::format("  Previous snapshot:{}",
                                                Words(list.submitted_words, offset, count)));
                }
                lines.push_back(fmt::format("  Previous memory now:{}", Words(current, 0, count)));
                shown -= 3 * MaxPrevious / 2;
            }
        }
        const size_t first = index - std::min(index, shown / 2);
        lines.push_back(fmt::format("  Ran from word {:#x}:{}", parse.word_offset + first,
                                    Words(parse.words, first, shown)));
        lines.push_back(fmt::format("  Memory now:{}",
                                    Words(in_memory, parse.word_offset + first, shown)));
    }

    for (size_t i = 0; i < std::min(acquire_count, recent_acquires.size()); ++i) {
        const RecentAcquire& acquire =
            recent_acquires[(acquire_count - 1 - i) % recent_acquires.size()];
        lines.push_back(fmt::format("  Semaphore {:#x} for {:#x} (now {:#x}): reached {}, {}",
                                    acquire.address, acquire.value,
                                    memory_manager.Read<u32>(acquire.address),
                                    Ago(acquire.reached, now),
                                    acquire.resumed == Clock::time_point{}
                                        ? std::string{"no wait"}
                                        : "waited until " + Ago(acquire.resumed, now)));
    }
    for (size_t i = 1; i < std::min(parse_count, recent_parses.size()); ++i) {
        const RecentParse& earlier = recent_parses[(parse_count - 1 - i) % recent_parses.size()];
        lines.push_back(fmt::format(
            "  Before it: list {:#x}+{:#x} ({}, from word {:#x}, {} words of method {:#x} left)",
            earlier.address, earlier.word_offset + earlier.words.size(), earlier.source,
            earlier.word_offset, earlier.method_count, earlier.method));
    }
    bad_commands_report = std::move(lines);
    for (const std::string& line : bad_commands_report) {
        LOG_WARNING(HW_GPU, "{}", line);
    }
}

} // namespace Tegra
