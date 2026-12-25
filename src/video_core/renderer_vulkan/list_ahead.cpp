// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "common/logging.h"
#include "video_core/renderer_vulkan/list_ahead.h"

namespace Vulkan {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::chrono::seconds LogEvery{10};

constexpr std::array<const char*, ListAheadRecorder::Rules> RULE_NAMES{
    "0 today's", "1 query results known", "2 and stored buffers",
    "3 and stored bytes (count only)"};

std::string_view FileName(const char* path) {
    const std::string_view view{path != nullptr ? path : "?"};
    const size_t slash = view.find_last_of("/\\");
    return slash == std::string_view::npos ? view : view.substr(slash + 1);
}

} // Anonymous namespace

int ListAheadRecorder::Mode() {
    static const int mode = [] {
        const char* const value = std::getenv("HEADCHI_LIST_AHEAD");
        const int parsed = value != nullptr ? std::atoi(value) : 0;
        const int result = parsed >= 1 && parsed <= 3 ? parsed : 0;
        if (result != 0) {
            LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD={}: {}{}", result,
                     result == 1 ? "check, list draws recorded as before"
                                 : "a list draw's arguments are copied before the submission's "
                                   "work when nothing in it wrote them",
                     result == 3 ? ", and what the moved draws read is compared" : "");
        }
        return result;
    }();
    return mode;
}

bool ListAheadRecorder::CutsOn() {
    static const bool on = [] {
        const char* const value = std::getenv("HEADCHI_LIST_AHEAD_CUT");
        const bool result = value != nullptr && std::atoi(value) == 1 && Mode() != 0;
        if (result && Mode() == 1) {
            LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD_CUT=1 with the check: submissions end "
                                    "before list draws as in mode 2, and the copies that lets go "
                                    "ahead are compared; HEADCHI_LIST_AHEAD_KNOWN has to be the "
                                    "one mode 2 will have");
        } else if (result) {
            LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD_CUT=1: a submission may end before a list "
                                    "draw so that the following ones go ahead");
        }
        return result;
    }();
    return on;
}

ListAheadRecorder::Rule ListAheadRecorder::Known() {
    static const Rule rule = [] {
        const char* const value = std::getenv("HEADCHI_LIST_AHEAD_KNOWN");
        const int parsed = value != nullptr ? std::atoi(value) : 0;
        if (Mode() == 0 || (Mode() == 1 && !CutsOn()) || (parsed != 1 && parsed != 2)) {
            return Rule::Copies;
        }
        LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD_KNOWN={}: what the query cache writes{} is "
                                "known, and only that blocks a list draw's copy",
                 parsed, parsed == 2 ? " and which buffers a draw can store in" : "");
        return static_cast<Rule>(parsed);
    }();
    return rule;
}

SharedMemoryBuffers& MultiRangeBuffers() noexcept {
    static SharedMemoryBuffers buffers;
    return buffers;
}

ListAheadRecorder::ListAheadRecorder(int mode_, Rule known, bool cuts_)
    : mode{mode_}, first{mode_ == 1 ? 0 : static_cast<size_t>(known)},
      last{mode_ == 1 ? Rules - 1 : static_cast<size_t>(known)}, used{static_cast<size_t>(known)},
      cuts{cuts_} {}

void ListAheadRecorder::WroteUnknown(u64 tick, const std::source_location& where,
                                     Rule known_from) {
    const size_t end = (std::min)(last + 1, static_cast<size_t>(known_from));
    for (size_t rule = first; rule < end; ++rule) {
        states[rule].WroteUnknown(tick);
        if (blockers[rule].tick != tick) {
            blockers[rule] = {{where.file_name(), where.line(), 0}, tick};
        }
    }
    pretend.WroteUnknown(tick);
}

void ListAheadRecorder::WroteByDraw(u64 tick, bool told) {
    const bool wants_stores = told && last >= static_cast<size_t>(Rule::StoredBuffers);
    WroteUnknown(tick, std::source_location::current(),
                 wants_stores ? Rule::StoredBuffers : Rule::None);
    for (size_t rule = first; rule <= last; ++rule) {
        states[rule].DrawStores(tick);
    }
    if (wants_stores) {
        stores_pending = true;
        stores_tick = tick;
    }
}

void ListAheadRecorder::BeginDraw(u64 tick) {
    if (!stores_pending) {
        return;
    }
    stores_pending = false;
    // An earlier submission's stores no longer matter.
    if (stores_tick == tick) {
        ++counts.storing;
        WroteUnknown(tick, std::source_location::current());
    }
}

void ListAheadRecorder::StoresTold(u64 tick, bool all) {
    stores_pending = false;
    ++counts.storing;
    if (all) {
        ++counts.told;
    } else {
        WroteUnknown(tick, std::source_location::current());
    }
}

void ListAheadRecorder::Wrote(u64 tick, VkBuffer buffer, std::span<const VkBufferCopy> copies) {
    for (const VkBufferCopy& copy : copies) {
        Wrote(tick, buffer, copy.dstOffset, copy.size);
    }
}

void ListAheadRecorder::Wrote(u64 tick, VkBuffer buffer, u64 offset, u64 size) {
    for (size_t rule = first; rule <= last; ++rule) {
        states[rule].Wrote(tick, buffer, offset, size);
    }
    if (mode == 1) {
        pretend.Wrote(tick, buffer, offset, size);
    }
}

bool ListAheadRecorder::WantsCut(u64 tick, bool in_pass) {
    // Outside a pass the copy in place ends nothing: no cut is worth it.
    if (!in_pass) {
        return false;
    }
    BeginDraw(tick);
    if (mode == 1 && !cuts) {
        if (pretend.Unknown(tick) && budget.Take()) {
            pretend.PretendCut(tick);
            ++counts.cuts;
        }
        return false;
    }
    if (!cuts || !states[used].Unknown(tick) || !budget.Take()) {
        return false;
    }
    ++counts.cuts;
    ++cuts_made;
    // The caller ends the submission now. A rule that was blocked stays so for what would have
    // been one submission without its cuts.
    u32 blocked = tick == cut_tick ? cut_blocked : 0;
    for (size_t rule = first; rule <= last; ++rule) {
        blocked |= states[rule].Unknown(tick) ? 1U << rule : 0U;
    }
    cut_blocked = blocked;
    cut_tick = tick + 1;
    return true;
}

ListAhead::Verdict ListAheadRecorder::Judge(const ListDraw& draw) {
    using Verdict = ListAhead::Verdict;
    const auto judge = [&draw](ListAhead& state) {
        if (draw.first_fill) {
            return Verdict::FirstFill;
        }
        if (!draw.slots_free) {
            return Verdict::SlotInUse;
        }
        if (draw.shared_source) {
            return Verdict::UnknownWrite;
        }
        return state.Judge(draw.tick, draw.source, draw.offset, draw.size);
    };
    BeginDraw(draw.tick);
    Verdict result = Verdict::UnknownWrite;
    bool earned = false;
    judged_cut_rules = 0;
    for (size_t rule = first; rule <= last; ++rule) {
        const Verdict verdict = judge(states[rule]);
        RuleCounts& rule_counts = counts.rules[rule];
        ++rule_counts.verdicts[static_cast<size_t>(verdict)];
        if (verdict == Verdict::Ahead) {
            rule_counts.ahead_in_pass += draw.in_pass ? 1 : 0;
            if (draw.tick == cut_tick && (cut_blocked >> rule & 1U) != 0) {
                judged_cut_rules |= 1U << rule;
                ++cut_copies[rule].eligible;
            }
            if (result != Verdict::Ahead) {
                check_rule = static_cast<Rule>(rule);
            }
        } else if (verdict == Verdict::UnknownWrite && blockers[rule].tick == draw.tick) {
            CountSite(rule_counts.sites, blockers[rule].site);
        }
        earned = rule == used ? verdict == Verdict::Ahead : earned;
        if (rule == first) {
            result = verdict;
            if (verdict == Verdict::Ahead && submission_tick != draw.tick) {
                submission_tick = draw.tick;
                ++counts.submissions;
            }
        } else if (verdict == Verdict::Ahead) {
            // Mode 1: compared, whichever rule lets it go.
            result = verdict;
        }
    }
    if (mode == 1) {
        if (!cuts) {
            earned = judge(pretend) == Verdict::Ahead;
        }
        counts.cut_ahead += earned ? 1 : 0;
    }
    budget.Drawn(earned);
    counts.in_pass += draw.in_pass ? 1 : 0;
    return result;
}

ListAhead::Before ListAheadRecorder::Place(u64 tick, u64 uploads) {
    // Mode 1 places every rule's copies in one upload command buffer: one state follows them.
    if (mode >= 2 && judged_cut_rules != 0) {
        ++cut_copies[used].taken;
    }
    return states[last].Place(tick, uploads);
}

void ListAheadRecorder::RecordBarrier(vk::CommandBuffer cmdbuf, ListAhead::Before before) {
    using Before = ListAhead::Before;
    static constexpr VkAccessFlags COPY_ACCESS =
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    static constexpr VkMemoryBarrier UPLOADS{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = COPY_ACCESS,
    };
    static constexpr VkMemoryBarrier WORK{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = COPY_ACCESS,
    };
    // The barrier RecordListDrawArgs has in place.
    static constexpr VkMemoryBarrier WORK_AND_DRAWS{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = COPY_ACCESS,
    };
    switch (before) {
    case Before::Nothing:
        break;
    case Before::Uploads:
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               UPLOADS);
        break;
    case Before::Work:
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, WORK);
        break;
    case Before::WorkAndDraws:
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, WORK_AND_DRAWS);
        break;
    }
}

void ListAheadRecorder::NoteMoved(u64 tick, const Moved& draw) {
    Moved& added = moved.emplace_back(draw);
    added.tick = tick;
    added.by_cut = judged_cut_rules != 0;
    ++moved_counts.moved;
    moved_counts.cut += added.by_cut ? 1 : 0;
}

std::vector<ListAheadRecorder::Moved> ListAheadRecorder::TakeMoved(u64 tick) {
    std::vector<Moved> draws;
    draws.reserve(moved.size());
    for (Moved& draw : moved) {
        if (draw.tick != tick || moved_checks.size() == CheckSlots) {
            ++moved_counts.skipped;
            continue;
        }
        draw.slot = moved_cursor;
        moved_cursor = (moved_cursor + 1) % CheckSlots;
        // Written after the draw by something known: the source has other words by right.
        draw.with_source = !stores_pending &&
                           states[used].Judge(tick, draw.source, draw.source_offset,
                                              2 * sizeof(u32)) == ListAhead::Verdict::Ahead;
        moved_checks.push_back(draw);
        draws.push_back(draw);
    }
    moved.clear();
    return draws;
}

void ListAheadRecorder::RecordMoved(vk::CommandBuffer cmdbuf, VkBuffer to,
                                    std::span<const Moved> draws) {
    if (draws.empty()) {
        return;
    }
    // Everything before, the submission's upload commands with it.
    static constexpr VkMemoryBarrier READ_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    static constexpr VkMemoryBarrier HOST_BARRIER{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           READ_BARRIER);
    for (const Moved& draw : draws) {
        const VkDeviceSize at = VkDeviceSize{draw.slot} * MovedBytes;
        cmdbuf.CopyBuffer(draw.args, to,
                          VkBufferCopy{.srcOffset = draw.args_offset, .dstOffset = at, .size = 16});
        if (draw.with_source) {
            cmdbuf.CopyBuffer(
                draw.source, to,
                VkBufferCopy{.srcOffset = draw.source_offset, .dstOffset = at + 16, .size = 8});
        }
        if (draw.kept != VK_NULL_HANDLE) {
            cmdbuf.CopyBuffer(
                draw.kept, to,
                VkBufferCopy{.srcOffset = draw.kept_offset, .dstOffset = at + 24, .size = 8});
        }
    }
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                           HOST_BARRIER);
}

bool ListAheadRecorder::Differs(const Moved& draw, const MovedWords& words) noexcept {
    // {count, 1, first, 0} for a vertex draw, {count, 1, 1} and an unused 0 for a mesh one.
    if (words[1] != 1 || words[3] != 0 || (draw.mesh && words[2] != 1)) {
        return true;
    }
    const auto wrong = [&](size_t at) {
        return words[at] != words[0] || (!draw.mesh && words[at + 1] != words[2]);
    };
    if ((draw.with_source && wrong(4)) || (draw.kept != VK_NULL_HANDLE && wrong(6))) {
        return true;
    }
    // A mesh draw does not read `first`, the reader of the kept words does.
    return draw.with_source && draw.kept != VK_NULL_HANDLE && words[5] != words[7];
}

void ListAheadRecorder::CompareMoved(u64 finished) {
    if (moved_checks.empty() || moved_checks.front().tick > finished) {
        return;
    }
    moved_buffer.Invalidate();
    do {
        const Moved& draw = moved_checks.front();
        MovedWords words{};
        std::memcpy(words.data(), moved_buffer.Mapped().data() + size_t{draw.slot} * MovedBytes,
                    sizeof(words));
        MovedCounts& c = moved_counts;
        ++c.compared;
        c.with_source += draw.with_source ? 1 : 0;
        c.with_kept += draw.kept != VK_NULL_HANDLE ? 1 : 0;
        c.cut_source += draw.by_cut && draw.with_source ? 1 : 0;
        c.neither += !draw.with_source && draw.kept == VK_NULL_HANDLE ? 1 : 0;
        if (Differs(draw, words)) {
            c.cut_differ += draw.by_cut ? 1 : 0;
            if (++c.differ <= 16) {
                LOG_ERROR(Render_Vulkan,
                          "HEADCHI_LIST_AHEAD=3: the moved arguments of a {} draw are ({}, {}, {}, "
                          "{}), source ({}, {}){}, kept ({}, {}){}: {} differ of {} (must be 0){}",
                          draw.mesh ? "mesh" : "vertex", words[0], words[1], words[2], words[3],
                          words[4], words[5], draw.with_source ? "" : " not compared", words[6],
                          words[7], draw.kept != VK_NULL_HANDLE ? "" : " none", c.differ,
                          c.compared, draw.by_cut ? ", after a cut" : "");
            }
        }
        moved_checks.pop_front();
    } while (!moved_checks.empty() && moved_checks.front().tick <= finished);
}

void ListAheadRecorder::LogMoved(const char* when) const {
    const MovedCounts& c = moved_counts;
    LOG_INFO(Render_Vulkan,
             "HEADCHI_LIST_AHEAD=3 moved argument copies, {}: {} moved ({} only because of a cut), "
             "compared {}, with the source {} ({} of them after a cut), with the kept words {}, with "
             "neither {}, differ {} (must be 0), after cuts {}, skipped {}, still waiting {}; of "
             "their draws {} issued, {} left out without a pipeline",
             when, c.moved, c.cut, c.compared, c.with_source, c.cut_source, c.with_kept, c.neither,
             c.differ, c.cut_differ, c.skipped, moved.size() + moved_checks.size(),
             MovedDraws(true), MovedDraws(false));
}

std::optional<u32> ListAheadRecorder::TakeCheck(u64 tick) {
    if (checks.size() == CheckSlots) {
        ++compares[static_cast<size_t>(check_rule)].unchecked;
        return std::nullopt;
    }
    const u32 slot = check_cursor;
    check_cursor = (check_cursor + 1) % CheckSlots;
    checks.push_back({tick, slot, check_rule, judged_cut_rules});
    ++compares[static_cast<size_t>(check_rule)].accepted;
    for (size_t rule = 0; rule < Rules; ++rule) {
        cut_copies[rule].accepted += judged_cut_rules >> rule & 1U;
    }
    return slot;
}

void ListAheadRecorder::Compare(u64 finished) {
    CompareMoved(finished);
    if (checks.empty() || checks.front().tick > finished) {
        return;
    }
    check_buffer.Invalidate();
    do {
        CompareOne(checks.front());
        checks.pop_front();
    } while (!checks.empty() && checks.front().tick <= finished);
}

void ListAheadRecorder::Finish(u64 finished) {
    Compare(finished);
    if (mode == 1) {
        LogChecks("session end");
    } else if (mode == 3) {
        LogMoved("session end");
    }
    if (mode == 1 || cuts) {
        LogCuts("session end");
    }
}

void ListAheadRecorder::CompareOne(const Check& check) {
    std::array<u32, 4> words{};
    std::memcpy(words.data(), check_buffer.Mapped().data() + size_t{check.slot} * CheckBytes,
                sizeof(words));
    Compared& result = compares[static_cast<size_t>(check.rule)];
    ++result.compared;
    ++counts.compared;
    const bool differs = words[0] != words[2] || words[1] != words[3];
    for (size_t rule = 0; rule < Rules; ++rule) {
        if ((check.cut_rules >> rule & 1U) != 0) {
            ++cut_copies[rule].compared;
            cut_copies[rule].differ += differs ? 1 : 0;
        }
    }
    if (words[0] == words[2] && words[1] == words[3]) {
        return;
    }
    if (++result.differ <= 16) {
        LOG_ERROR(Render_Vulkan,
                  "HEADCHI_LIST_AHEAD: ahead ({}, {}), in place ({}, {}): {} differ of {} (must be "
                  "0), let go by rule {}",
                  words[0], words[1], words[2], words[3], result.differ, result.compared,
                  static_cast<u32>(check.rule));
    }
}

void ListAheadRecorder::CountSite(std::array<Site, 24>& sites, const Site& blocker) {
    for (Site& site : sites) {
        if (site.count == 0) {
            site = blocker;
        }
        if (site.file == blocker.file && site.line == blocker.line) {
            ++site.count;
            break;
        }
    }
}

void ListAheadRecorder::LogChecks(const char* when) const {
    std::string text;
    for (size_t rule = 0; rule < Rules; ++rule) {
        const Compared& done = compares[rule];
        text += fmt::format("{}{}: accepted {}, compared {}, differ {} (must be 0), skipped {}, "
                            "still waiting {}",
                            rule == 0 ? "" : "; ", RULE_NAMES[rule], done.accepted, done.compared,
                            done.differ, done.unchecked, done.Waiting());
    }
    LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD checks, {}, by the first rule that lets a copy "
                            "go: {}",
             when, text);
}

void ListAheadRecorder::LogCuts(const char* when) const {
    std::string text;
    for (size_t rule = first; rule <= last; ++rule) {
        const CutCopies& copies = cut_copies[rule];
        text += fmt::format("{}{}: {} became eligible, ", rule == first ? "" : "; ",
                            RULE_NAMES[rule], copies.eligible);
        if (mode == 1) {
            text += fmt::format("{} of these were compared, {} differ (must be 0), {} skipped, {} "
                                "still waiting",
                                copies.compared, copies.differ, copies.eligible - copies.accepted,
                                copies.accepted - copies.compared);
        } else {
            text += fmt::format("{} of these were taken", copies.taken);
        }
    }
    LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD cuts, {}: {} really made by rule {}; copies only "
                            "they let go ahead: {}",
             when, cuts_made, used, text);
}

std::string ListAheadRecorder::SitesText(std::array<Site, 24>& sites) {
    std::ranges::sort(sites, std::ranges::greater{}, &Site::count);
    std::string text;
    for (size_t i = 0; i < 8 && sites[i].count != 0; ++i) {
        text += fmt::format("{}{}:{} {}", i == 0 ? "" : ", ", FileName(sites[i].file),
                            sites[i].line, sites[i].count);
    }
    return text;
}

void ListAheadRecorder::Log() {
    const Clock::time_point now = Clock::now();
    if (logged == Clock::time_point{}) {
        logged = now;
        return;
    }
    if (now - logged < LogEvery) {
        return;
    }
    logged = now;
    if (counts.compared == 0 && std::ranges::all_of(counts.rules[first].verdicts,
                                                    [](u64 value) { return value == 0; })) {
        counts = {};
        return; // no list draws, and nothing new about the earlier ones
    }
    using Verdict = ListAhead::Verdict;
    const auto count = [this](Verdict verdict, size_t rule) {
        return counts.rules[rule].verdicts[static_cast<size_t>(verdict)];
    };
    const Compared& base = compares[first];
    u64 draws = 0;
    for (const u64 value : counts.rules[first].verdicts) {
        draws += value;
    }
    LOG_INFO(Render_Vulkan,
             "HEADCHI_LIST_AHEAD={}, 10 s: {} list draws, {} with a pass open; ahead {} ({} with a "
             "pass open) in {} submissions; not ahead: unknown write {}, copied over {}, slot in "
             "use {}, first fill {}; cuts {}{}",
             mode, draws, counts.in_pass, count(Verdict::Ahead, first),
             counts.rules[first].ahead_in_pass, counts.submissions,
             count(Verdict::UnknownWrite, first), count(Verdict::Overlap, first),
             count(Verdict::SlotInUse, first), count(Verdict::FirstFill, first), counts.cuts,
             mode == 1 ? fmt::format(" ({}), ahead with them {}; since start {} compared, {} "
                                       "differ (must be 0), {} not checked",
                                       cuts ? fmt::format("made by rule {}", used) : "not made",
                                       counts.cut_ahead, base.compared, base.differ, base.unchecked)
                         : std::string{});
    if (const std::string text = SitesText(counts.rules[first].sites); !text.empty()) {
        LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD, first unknown write before them: {}", text);
    }
    if (mode == 1) {
        std::string text;
        for (size_t rule = 1; rule < Rules; ++rule) {
            text += fmt::format("{}{}: ahead {} ({} with a pass open), unknown write {}, written "
                                "over {}",
                                rule == 1 ? "" : "; ", RULE_NAMES[rule],
                                count(Verdict::Ahead, rule), counts.rules[rule].ahead_in_pass,
                                count(Verdict::UnknownWrite, rule), count(Verdict::Overlap, rule));
        }
        LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD_KNOWN, 10 s: {}; {} draws stored memory, {} "
                                "with every buffer known",
                 text, counts.storing, counts.told);
        for (size_t rule = 1; rule < static_cast<size_t>(Rule::StoredBytes); ++rule) {
            LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD_KNOWN={}, first unknown write left: {}",
                     rule, SitesText(counts.rules[rule].sites));
        }
        LogChecks("since start");
    } else if (last >= static_cast<size_t>(Rule::StoredBuffers)) {
        LOG_INFO(Render_Vulkan, "HEADCHI_LIST_AHEAD_KNOWN={}, 10 s: {} draws stored memory, {} "
                                "with every buffer known",
                 last, counts.storing, counts.told);
    }
    if (mode == 3) {
        LogMoved("since start");
    }
    if (mode == 1 || cuts) {
        LogCuts("since start");
    }
    counts = {};
}

} // namespace Vulkan
