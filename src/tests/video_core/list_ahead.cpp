// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <random>
#include <source_location>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/shader_info.h"
#include "video_core/renderer_vulkan/list_ahead.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"

using Vulkan::CutBudget;
using Vulkan::ListAhead;
using Vulkan::ListAheadRecorder;
using Vulkan::SharedMemoryBuffers;
using Before = Vulkan::ListAhead::Before;
using Verdict = Vulkan::ListAhead::Verdict;
using Rule = Vulkan::ListAheadRecorder::Rule;

namespace {
const VkBuffer A = reinterpret_cast<VkBuffer>(u64{0x10});
const VkBuffer B = reinterpret_cast<VkBuffer>(u64{0x20});

/// A list draw of the eight bytes at `offset` in `buffer`.
Verdict Draw(ListAheadRecorder& recorder, u64 tick, VkBuffer buffer, u64 offset) {
    return recorder.Judge({.source = buffer,
                           .offset = offset,
                           .size = 8,
                           .tick = tick,
                           .in_pass = true,
                           .slots_free = true,
                           .first_fill = false});
}

void NoteUnknown(ListAheadRecorder& recorder, u64 tick, Rule known_from = Rule::None) {
    recorder.WroteUnknown(tick, std::source_location::current(), known_from);
}

/// A draw that stores through one binding, as PrepareDraw tells it.
void Store(ListAheadRecorder& recorder, u64 tick, VkBuffer buffer, u64 offset, u64 size,
           const SharedMemoryBuffers& shared, bool all = true) {
    recorder.BeginDraw(tick);
    recorder.WroteByDraw(tick, true);
    if (recorder.WantsStores()) {
        recorder.DrawStored(tick, shared, [&](auto&& sink) {
            sink(buffer, offset, size);
            return all;
        });
    }
}
} // Anonymous namespace

TEST_CASE("List ahead: a source whose memory has other names stays in place",
          "[video_core][list_ahead]") {
    for (const int mode : {1, 2, 3}) {
        ListAheadRecorder recorder{mode, Rule::Copies};
        ListAheadRecorder::ListDraw draw{.source = A,
                                         .offset = 0,
                                         .size = 8,
                                         .tick = 1,
                                         .in_pass = true,
                                         .slots_free = true,
                                         .first_fill = false,
                                         .shared_source = true};
        REQUIRE(recorder.Judge(draw) == Verdict::UnknownWrite);
        REQUIRE(recorder.AheadBy(Rule::Copies) == 0);
        draw.shared_source = false;
        REQUIRE(recorder.Judge(draw) == Verdict::Ahead);
    }
}

TEST_CASE("List ahead: mode 3 finds every way moved arguments can be wrong",
          "[video_core][list_ahead]") {
    using Words = ListAheadRecorder::MovedWords;
    ListAheadRecorder::Moved draw{.args = A,
                                  .args_offset = 0,
                                  .source = B,
                                  .source_offset = 0,
                                  .kept = A,
                                  .kept_offset = 0,
                                  .mesh = false};
    draw.with_source = true;
    const auto broken = [&draw](const Words& right) {
        u32 caught = 0;
        REQUIRE(!ListAheadRecorder::Differs(draw, right));
        for (size_t i = 0; i < right.size(); ++i) {
            Words wrong = right;
            wrong[i] += 7;
            caught |= ListAheadRecorder::Differs(draw, wrong) ? 1U << i : 0U;
        }
        return caught;
    };
    REQUIRE(broken({300, 1, 12, 0, 300, 12, 300, 12}) == 0xFFU);
    draw.mesh = true;
    REQUIRE(broken({5, 1, 1, 0, 5, 12, 5, 12}) == 0xFFU);
    draw.mesh = false;
    // The source was written after the draw: only the arguments and the kept words count.
    draw.with_source = false;
    REQUIRE(broken({300, 1, 12, 0, 9, 9, 300, 12}) == 0xCFU);
    // Nothing kept.
    draw.kept = VK_NULL_HANDLE;
    REQUIRE(broken({300, 1, 12, 0, 9, 9, 9, 9}) == 0x0AU);
}

TEST_CASE("List ahead: mode 3 counts copies and issued draws apart", "[video_core][list_ahead]") {
    ListAheadRecorder recorder{3, Rule::Copies};
    REQUIRE(Draw(recorder, 1, B, 64) == Verdict::Ahead);
    recorder.NoteMoved(1, {.args = A,
                           .args_offset = 0,
                           .source = B,
                           .source_offset = 64,
                           .kept = VK_NULL_HANDLE,
                           .kept_offset = 0,
                           .mesh = false});
    // The copy alone is no draw.
    REQUIRE(recorder.MovedTotals().moved == 1);
    REQUIRE(recorder.MovedDraws(true) == 0);
    REQUIRE(recorder.MovedDraws(false) == 0);
    recorder.NoteMovedDraw(false);
    REQUIRE(recorder.MovedDraws(true) == 0);
    REQUIRE(recorder.MovedDraws(false) == 1);
    recorder.NoteMovedDraw(true);
    REQUIRE(recorder.MovedDraws(true) == 1);
    REQUIRE(recorder.MovedTotals().moved == 1);
}

TEST_CASE("List ahead: mode 3 takes the copies of a pass once", "[video_core][list_ahead]") {
    const ListAheadRecorder::Moved draw{.args = A,
                                        .args_offset = 32,
                                        .source = B,
                                        .source_offset = 64,
                                        .kept = VK_NULL_HANDLE,
                                        .kept_offset = 0,
                                        .mesh = false};
    REQUIRE(!ListAheadRecorder(2, Rule::Copies).ChecksMoved());
    ListAheadRecorder recorder{3, Rule::Copies};
    REQUIRE(recorder.ChecksMoved());
    REQUIRE(Draw(recorder, 1, B, 64) == Verdict::Ahead);
    recorder.NoteMoved(1, draw);
    REQUIRE(recorder.HasMoved());
    const auto first = recorder.TakeMoved(1);
    REQUIRE(first.size() == 1);
    REQUIRE(first[0].slot == 0);
    REQUIRE(first[0].with_source);
    REQUIRE(!first[0].by_cut);
    REQUIRE(!recorder.HasMoved());
    // Known copy over the source after the draw: compared without it.
    recorder.NoteMoved(1, draw);
    recorder.Wrote(1, B, 64, 4);
    const auto second = recorder.TakeMoved(1);
    REQUIRE(second.size() == 1);
    REQUIRE(second[0].slot == 1);
    REQUIRE(!second[0].with_source);
    // The submission went without the end of a pass: counted, never compared with a later one.
    recorder.NoteMoved(1, draw);
    REQUIRE(recorder.TakeMoved(2).empty());
    REQUIRE(recorder.MovedTotals().moved == 3);
    REQUIRE(recorder.MovedTotals().skipped == 1);
}

TEST_CASE("List ahead: mode 3 knows the draws a cut let go", "[video_core][list_ahead]") {
    ListAheadRecorder recorder{3, Rule::Copies, true};
    NoteUnknown(recorder, 1);
    REQUIRE(recorder.WantsCut(1, true));
    REQUIRE(Draw(recorder, 2, A, 0) == Verdict::Ahead);
    recorder.NoteMoved(2, {.args = A,
                           .args_offset = 0,
                           .source = A,
                           .source_offset = 0,
                           .kept = VK_NULL_HANDLE,
                           .kept_offset = 0,
                           .mesh = false});
    REQUIRE(recorder.TakeMoved(2).at(0).by_cut);
    REQUIRE(recorder.MovedTotals().cut == 1);
}

TEST_CASE("List ahead: an untouched submission lets the copy go", "[video_core][list_ahead]") {
    ListAhead state;
    REQUIRE(state.Judge(1, A, 64, 8) == Verdict::Ahead);
    REQUIRE(!state.Unknown(1));
}

TEST_CASE("List ahead: an unknown write blocks its own submission only",
          "[video_core][list_ahead]") {
    ListAhead state;
    state.WroteUnknown(1);
    REQUIRE(state.Unknown(1));
    REQUIRE(state.Judge(1, A, 64, 8) == Verdict::UnknownWrite);
    REQUIRE(!state.Unknown(2));
    REQUIRE(state.Judge(2, A, 64, 8) == Verdict::Ahead);
}

TEST_CASE("List ahead: known copies block the bytes they wrote", "[video_core][list_ahead]") {
    ListAhead state;
    state.Wrote(1, A, 100, 20); // 100..119
    REQUIRE(state.Judge(1, A, 92, 8) == Verdict::Ahead);
    REQUIRE(state.Judge(1, A, 93, 8) == Verdict::Overlap);
    REQUIRE(state.Judge(1, A, 104, 8) == Verdict::Overlap);
    REQUIRE(state.Judge(1, A, 119, 8) == Verdict::Overlap);
    REQUIRE(state.Judge(1, A, 120, 8) == Verdict::Ahead);
    REQUIRE(state.Judge(1, B, 104, 8) == Verdict::Ahead);
    // A copy of nothing writes nothing; the next submission starts clean.
    state.Wrote(1, B, 104, 0);
    REQUIRE(state.Judge(1, B, 104, 8) == Verdict::Ahead);
    REQUIRE(state.Judge(2, A, 104, 8) == Verdict::Ahead);
}

TEST_CASE("List ahead: a fill of the whole buffer reaches its end", "[video_core][list_ahead]") {
    ListAhead state;
    state.Wrote(1, A, 256, VK_WHOLE_SIZE);
    REQUIRE(state.Judge(1, A, 248, 8) == Verdict::Ahead);
    REQUIRE(state.Judge(1, A, 1ULL << 40, 8) == Verdict::Overlap);
}

TEST_CASE("List ahead: too many ranges count as an unknown write", "[video_core][list_ahead]") {
    ListAhead state;
    for (u64 i = 0; i < ListAhead::MaxRanges; ++i) {
        state.Wrote(1, A, i * 16, 8);
    }
    REQUIRE(state.Judge(1, B, 0, 8) == Verdict::Ahead);
    state.Wrote(1, A, 1ULL << 30, 8);
    REQUIRE(state.Judge(1, B, 0, 8) == Verdict::UnknownWrite);
}

TEST_CASE("List ahead: the answer matches a byte map", "[video_core][list_ahead]") {
    std::mt19937 random{1234};
    ListAhead state;
    std::array<std::array<bool, 512>, 2> written{};
    u64 tick = 1;
    for (int step = 0; step < 50'000; ++step) {
        const u32 which = random() % 2;
        const u64 offset = random() % 480;
        const VkBuffer buffer = which == 0 ? A : B;
        if (random() % 40 == 0) {
            ++tick;
            written = {};
        } else if (random() % 2 == 0) {
            const u64 size = random() % 32;
            state.Wrote(tick, buffer, offset, size);
            std::fill_n(written[which].begin() + offset, size, true);
        } else {
            const bool any = std::any_of(written[which].begin() + offset,
                                         written[which].begin() + offset + 8,
                                         [](bool value) { return value; });
            REQUIRE((state.Judge(tick, buffer, offset, 8) == Verdict::Overlap) == any);
        }
    }
}

TEST_CASE("List ahead: which barrier a copy ahead needs", "[video_core][list_ahead]") {
    ListAhead state;
    // The session's first one waits for everything.
    REQUIRE(state.Place(1, 0) == Before::WorkAndDraws);
    // The next upload command is the next list draw's: covered.
    REQUIRE(state.Place(1, 1) == Before::Nothing);
    REQUIRE(state.Place(1, 2) == Before::Nothing);
    // An upload in between may have written the words.
    REQUIRE(state.Place(1, 5) == Before::Uploads);
    REQUIRE(state.Place(1, 6) == Before::Nothing);
    // A new submission: the earlier ones' compute and copies.
    REQUIRE(state.Place(2, 7) == Before::Work);
    REQUIRE(state.Place(2, 8) == Before::Nothing);
}

TEST_CASE("List ahead: a storing draw widens the next submission's barrier",
          "[video_core][list_ahead]") {
    ListAhead state;
    REQUIRE(state.Place(1, 0) == Before::WorkAndDraws);
    state.WroteByDraw(1);
    REQUIRE(state.Judge(1, A, 0, 8) == Verdict::UnknownWrite);
    // Submissions without a copy ahead keep it pending.
    REQUIRE(state.Judge(5, A, 0, 8) == Verdict::Ahead);
    REQUIRE(state.Place(5, 1) == Before::WorkAndDraws);
    REQUIRE(state.Place(6, 2) == Before::Work);
}

TEST_CASE("List ahead: a pretended cut forgets this submission", "[video_core][list_ahead]") {
    ListAhead state;
    state.Wrote(1, A, 0, 8);
    state.WroteUnknown(1);
    state.PretendCut(1);
    REQUIRE(state.Judge(1, A, 0, 8) == Verdict::Ahead);
    state.WroteUnknown(1);
    REQUIRE(state.Judge(1, A, 0, 8) == Verdict::UnknownWrite);
}

TEST_CASE("List ahead: cuts stop when they do not pay and come back", "[video_core][list_ahead]") {
    CutBudget budget;
    u32 cuts = 0;
    for (u32 i = 0; i < 640; ++i) {
        cuts += budget.Take() ? 1 : 0;
        budget.Drawn(false);
    }
    // The first four, then one per 64 draws.
    REQUIRE(cuts >= 4);
    REQUIRE(cuts <= 14);

    // Every cut followed by four copies ahead pays for all of them.
    CutBudget paying;
    for (u32 i = 0; i < 100; ++i) {
        REQUIRE(paying.Take());
        for (u32 draw = 0; draw < 4; ++draw) {
            paying.Drawn(true);
        }
    }
}

TEST_CASE("List ahead: query results block the bytes they wrote", "[video_core][list_ahead]") {
    ListAheadRecorder copies{2, Rule::Copies};
    ListAheadRecorder queries{2, Rule::QueryResults};
    for (ListAheadRecorder* const recorder : {&copies, &queries}) {
        NoteUnknown(*recorder, 1, Rule::QueryResults);
        recorder->Wrote(1, A, 100, 8);
    }
    REQUIRE(Draw(copies, 1, A, 200) == Verdict::UnknownWrite);
    REQUIRE(Draw(queries, 1, A, 200) == Verdict::Ahead);
    REQUIRE(Draw(queries, 1, A, 104) == Verdict::Overlap);
    REQUIRE(Draw(queries, 1, B, 104) == Verdict::Ahead);
    // Anything else is as unknown as before, and only in its own submission.
    NoteUnknown(queries, 1);
    REQUIRE(Draw(queries, 1, A, 200) == Verdict::UnknownWrite);
    REQUIRE(Draw(queries, 2, A, 104) == Verdict::Ahead);
}

TEST_CASE("List ahead: a draw's stores block the whole buffer", "[video_core][list_ahead]") {
    const SharedMemoryBuffers shared;
    ListAheadRecorder queries{2, Rule::QueryResults};
    ListAheadRecorder stored{2, Rule::StoredBuffers};
    Store(queries, 1, A, 0, 16, shared);
    Store(stored, 1, A, 0, 16, shared);
    REQUIRE(Draw(queries, 1, B, 0) == Verdict::UnknownWrite);
    REQUIRE(Draw(stored, 1, B, 0) == Verdict::Ahead);
    // Past the binding's range, still in its buffer: not proven, so not ahead.
    REQUIRE(Draw(stored, 1, A, 4096) == Verdict::Overlap);
    REQUIRE(Draw(stored, 2, A, 0) == Verdict::Ahead);
    // A null descriptor stores nowhere.
    Store(stored, 2, VK_NULL_HANDLE, 0, VK_WHOLE_SIZE, shared);
    REQUIRE(Draw(stored, 2, A, 0) == Verdict::Ahead);
}

TEST_CASE("List ahead: stores nobody told are unknown", "[video_core][list_ahead]") {
    SharedMemoryBuffers shared;
    ListAheadRecorder recorder{2, Rule::StoredBuffers};
    // Not every buffer was found.
    Store(recorder, 1, A, 0, 16, shared, false);
    REQUIRE(Draw(recorder, 1, B, 0) == Verdict::UnknownWrite);
    // A list draw comes before the buffers are told.
    recorder.WroteByDraw(2, true);
    REQUIRE(Draw(recorder, 2, B, 0) == Verdict::UnknownWrite);
    // The next draw's buffers do not stand for them.
    recorder.WroteByDraw(3, true);
    Store(recorder, 3, A, 0, 16, shared);
    REQUIRE(Draw(recorder, 3, B, 0) == Verdict::UnknownWrite);
    // Transform feedback.
    recorder.WroteByDraw(4, false);
    REQUIRE(!recorder.WantsStores());
    REQUIRE(Draw(recorder, 4, B, 0) == Verdict::UnknownWrite);
    // The submission ended in between.
    recorder.WroteByDraw(5, true);
    recorder.DrawStored(6, shared, [](auto&&) { return true; });
    REQUIRE(Draw(recorder, 6, B, 0) == Verdict::UnknownWrite);
    // A buffer whose memory others share.
    shared.Add(A);
    Store(recorder, 7, A, 0, 16, shared);
    REQUIRE(Draw(recorder, 7, B, 0) == Verdict::UnknownWrite);
}

TEST_CASE("List ahead: buffers with shared memory", "[video_core][list_ahead]") {
    SharedMemoryBuffers shared;
    REQUIRE(!shared.Has(A));
    shared.Add(VK_NULL_HANDLE);
    for (int i = 0; i < 100; ++i) {
        shared.Add(A);
    }
    REQUIRE(shared.Has(A));
    REQUIRE(!shared.Has(B));
    // More than fit: every buffer.
    for (u64 i = 0; i < SharedMemoryBuffers::Most; ++i) {
        shared.Add(reinterpret_cast<VkBuffer>(0x1000 + i * 16));
    }
    REQUIRE(shared.Has(B));
}

TEST_CASE("List ahead: known stores still widen the next submission's barrier",
          "[video_core][list_ahead]") {
    const SharedMemoryBuffers shared;
    ListAheadRecorder recorder{2, Rule::StoredBuffers};
    REQUIRE(recorder.Place(1, 0) == Before::WorkAndDraws);
    // The draw comes before this submission's first copy ahead, which does not wait for it: the
    // copy runs before the draw. The next submission's has to.
    REQUIRE(Draw(recorder, 2, B, 0) == Verdict::Ahead);
    Store(recorder, 2, A, 0, 16, shared);
    REQUIRE(Draw(recorder, 2, B, 0) == Verdict::Ahead);
    REQUIRE(recorder.Place(2, 1) == Before::Work);
    REQUIRE(recorder.Place(3, 2) == Before::WorkAndDraws);
    REQUIRE(recorder.Place(4, 3) == Before::Work);
}

TEST_CASE("List ahead: mode 1 runs every rule and keeps today's counts",
          "[video_core][list_ahead]") {
    std::mt19937 random{4321};
    const SharedMemoryBuffers shared;
    ListAheadRecorder check{1, Rule::Copies};
    ListAheadRecorder copies{2, Rule::Copies};
    ListAheadRecorder queries{2, Rule::QueryResults};
    ListAheadRecorder stored{2, Rule::StoredBuffers};
    const std::array<ListAheadRecorder*, 4> all{&check, &copies, &queries, &stored};
    // What was really written, by any of it, in this submission.
    std::array<std::array<bool, 512>, 2> written{};
    u64 tick = 1;
    std::array<u64, 3> ahead{};
    u64 stored_bytes_ahead = 0;
    for (int step = 0; step < 20'000; ++step) {
        const u32 which = random() % 2;
        const VkBuffer buffer = which == 0 ? A : B;
        const u64 offset = random() % 480;
        const u64 size = random() % 16;
        const u32 what = random() % 32;
        if (what < 3) {
            ++tick;
            written = {};
        } else if (what < 10) {
            for (ListAheadRecorder* const recorder : all) {
                if (what < 7) {
                    NoteUnknown(*recorder, tick, Rule::QueryResults);
                }
                recorder->Wrote(tick, buffer, offset, size);
            }
            std::fill_n(written[which].begin() + offset, size, true);
        } else if (what < 12) {
            for (ListAheadRecorder* const recorder : all) {
                Store(*recorder, tick, buffer, offset, size, shared);
            }
            std::fill_n(written[which].begin() + offset, size, true);
        } else {
            const bool touched = std::any_of(written[which].begin() + offset,
                                             written[which].begin() + offset + 8,
                                             [](bool value) { return value; });
            const u64 before = check.AheadBy(Rule::StoredBytes);
            const bool any = Draw(check, tick, buffer, offset) == Verdict::Ahead;
            REQUIRE(any == !touched);
            stored_bytes_ahead += check.AheadBy(Rule::StoredBytes) - before;
            for (size_t rule = 0; rule < 3; ++rule) {
                const bool goes = Draw(*all[rule + 1], tick, buffer, offset) == Verdict::Ahead;
                REQUIRE((!goes || !touched));
                ahead[rule] += goes ? 1 : 0;
            }
        }
    }
    // Each rule on its own lets the same draws go as next to the others, and more than the last.
    REQUIRE(check.AheadBy(Rule::Copies) == ahead[0]);
    REQUIRE(check.AheadBy(Rule::QueryResults) == ahead[1]);
    REQUIRE(check.AheadBy(Rule::StoredBuffers) == ahead[2]);
    REQUIRE(ahead[0] < ahead[1]);
    REQUIRE(ahead[1] < ahead[2]);
    REQUIRE(ahead[2] < stored_bytes_ahead);
}

TEST_CASE("List ahead: a check is accepted, then compared or still waiting",
          "[video_core][list_ahead]") {
    ListAheadRecorder recorder{1, Rule::Copies};
    REQUIRE(Draw(recorder, 1, A, 0) == Verdict::Ahead);
    REQUIRE(recorder.TakeCheck(1).has_value());
    NoteUnknown(recorder, 1, Rule::QueryResults);
    REQUIRE(Draw(recorder, 1, A, 0) == Verdict::Ahead);
    // The first rule that lets it go has it.
    for (u32 i = 1; i < ListAheadRecorder::CheckSlots; ++i) {
        REQUIRE(recorder.TakeCheck(1).has_value());
    }
    REQUIRE(!recorder.TakeCheck(1).has_value());
    // The card has not finished it: a frame without a list draw and the session's end leave it
    // waiting, and say so.
    recorder.TickFrame(0);
    recorder.Finish(0);
    const auto& today = recorder.ComparedBy(Rule::Copies);
    REQUIRE(today.accepted == 1);
    REQUIRE(today.compared == 0);
    REQUIRE(today.Waiting() == 1);
    const auto& queries = recorder.ComparedBy(Rule::QueryResults);
    REQUIRE(queries.accepted == ListAheadRecorder::CheckSlots - 1);
    REQUIRE(queries.Waiting() == ListAheadRecorder::CheckSlots - 1);
    REQUIRE(queries.unchecked == 1);
}

TEST_CASE("List ahead: only submissions finished before the read are compared",
          "[video_core][list_ahead]") {
    std::vector<u8> memory(size_t{ListAheadRecorder::CheckSlots} * ListAheadRecorder::CheckBytes);
    const Vulkan::vk::DeviceDispatch dispatch{};
    ListAheadRecorder recorder{1, Rule::Copies, true};
    recorder.check_buffer = Vulkan::vk::Buffer{
        VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, memory, true, {}, dispatch};
    const auto check = [&](u64 tick, std::array<u32, 4> words) {
        const auto slot = recorder.TakeCheck(tick);
        REQUIRE(slot.has_value());
        std::memcpy(memory.data() + size_t{*slot} * ListAheadRecorder::CheckBytes, words.data(),
                    sizeof(words));
    };
    REQUIRE(Draw(recorder, 1, A, 0) == Verdict::Ahead);
    check(1, {3, 5, 3, 5});
    // A cut: the copy after it goes ahead because of it, for the rules that were blocked.
    NoteUnknown(recorder, 1, Rule::QueryResults);
    REQUIRE(recorder.WantsCut(1, true));
    REQUIRE(Draw(recorder, 2, A, 0) == Verdict::Ahead);
    check(2, {3, 5, 3, 6});
    REQUIRE(recorder.AfterCuts(Rule::Copies).eligible == 1);
    REQUIRE(recorder.AfterCuts(Rule::Copies).accepted == 1);
    REQUIRE(recorder.AfterCuts(Rule::QueryResults).eligible == 0);
    recorder.Compare(1);
    REQUIRE(recorder.ComparedBy(Rule::Copies).compared == 1);
    REQUIRE(recorder.ComparedBy(Rule::Copies).differ == 0);
    REQUIRE(recorder.ComparedBy(Rule::Copies).Waiting() == 1);
    REQUIRE(recorder.AfterCuts(Rule::Copies).compared == 0);
    recorder.Finish(2);
    REQUIRE(recorder.ComparedBy(Rule::Copies).differ == 1);
    REQUIRE(recorder.ComparedBy(Rule::Copies).Waiting() == 0);
    REQUIRE(recorder.AfterCuts(Rule::Copies).compared == 1);
    REQUIRE(recorder.AfterCuts(Rule::Copies).differ == 1);
    // The next submission would have been a new one without the cut too.
    REQUIRE(Draw(recorder, 3, A, 0) == Verdict::Ahead);
    REQUIRE(recorder.AfterCuts(Rule::Copies).eligible == 1);
}

TEST_CASE("List ahead: the check makes the cuts mode 2 makes", "[video_core][list_ahead]") {
    for (const Rule rule : {Rule::Copies, Rule::QueryResults, Rule::StoredBuffers}) {
        std::mt19937 random{99};
        const SharedMemoryBuffers shared;
        ListAheadRecorder on{2, rule, true};
        ListAheadRecorder check{1, rule, true};
        u64 tick = 1;
        u32 cuts = 0;
        u64 taken = 0;
        for (int step = 0; step < 5'000; ++step) {
            const u32 what = random() % 8;
            const u64 offset = random() % 480;
            if (what == 0) {
                ++tick;
            } else if (what < 3) {
                const Rule known_from = what == 1 ? Rule::None : Rule::QueryResults;
                NoteUnknown(on, tick, known_from);
                NoteUnknown(check, tick, known_from);
            } else if (what == 3) {
                Store(on, tick, B, offset, 8, shared);
                Store(check, tick, B, offset, 8, shared);
            } else {
                const bool cut = on.WantsCut(tick, true);
                REQUIRE(check.WantsCut(tick, true) == cut);
                if (cut) {
                    ++tick;
                    ++cuts;
                }
                // What mode 2 sends ahead, the check compares: after a cut always.
                const bool ahead = Draw(on, tick, A, offset) == Verdict::Ahead;
                const bool compared = Draw(check, tick, A, offset) == Verdict::Ahead;
                REQUIRE((!ahead || compared));
                REQUIRE((!cut || ahead));
                const u64 eligible = on.AfterCuts(rule).eligible;
                REQUIRE(check.AfterCuts(rule).eligible == eligible);
                if (ahead) {
                    static_cast<void>(on.Place(tick, 0));
                }
                REQUIRE(on.AfterCuts(rule).taken == eligible);
                REQUIRE(eligible >= taken + (cut ? 1 : 0));
                taken = eligible;
            }
        }
        REQUIRE(cuts > 0);
        REQUIRE(check.AheadBy(rule) == on.AheadBy(rule));
    }
    // Without the switch the check ends no submission.
    ListAheadRecorder counts{1, Rule::Copies};
    NoteUnknown(counts, 1);
    REQUIRE(!counts.WantsCut(1, true));
}

TEST_CASE("List ahead: the buffers a draw can store in", "[video_core][list_ahead]") {
    const auto entry = [](VkBuffer buffer, u64 offset, u64 range) {
        return Vulkan::DescriptorUpdateEntry{VkDescriptorBufferInfo{buffer, offset, range}};
    };
    const VkBuffer other = reinterpret_cast<VkBuffer>(u64{0x30});
    // Vertex: two constant buffers and a storage buffer it reads. Fragment: a constant buffer,
    // one storage buffer it reads and one it writes, a texture.
    std::array<Shader::Info, 2> stages;
    stages[0].constant_buffer_descriptors.push_back({.index = 0, .count = 2});
    stages[0].storage_buffers_descriptors.push_back(
        {.cbuf_index = 0, .cbuf_offset = 0, .count = 1, .is_written = false});
    stages[1].constant_buffer_descriptors.push_back({.index = 0, .count = 1});
    stages[1].storage_buffers_descriptors.push_back(
        {.cbuf_index = 0, .cbuf_offset = 0, .count = 1, .is_written = false});
    stages[1].storage_buffers_descriptors.push_back(
        {.cbuf_index = 0, .cbuf_offset = 16, .count = 1, .is_written = true});
    stages[1].texture_descriptors.emplace_back().count = 1;
    const std::array entries{entry(other, 0, 1), entry(other, 0, 1), entry(other, 0, 1),
                             entry(other, 0, 1), entry(other, 0, 1), entry(A, 256, 64),
                             entry(other, 0, 1)};
    using Entries = std::span<const Vulkan::DescriptorUpdateEntry>;
    std::vector<VkDescriptorBufferInfo> found;
    const auto sink = [&found](VkBuffer buffer, VkDeviceSize offset, VkDeviceSize range) {
        found.push_back({buffer, offset, range});
    };
    REQUIRE(Vulkan::ForEachStoredBuffer(stages, Entries{entries}, sink));
    REQUIRE(found.size() == 1);
    REQUIRE(found[0].buffer == A);
    REQUIRE(found[0].offset == 256);
    REQUIRE(found[0].range == 64);
    // Another draw's descriptors: one too few, one too many, none.
    REQUIRE(!Vulkan::ForEachStoredBuffer(stages, Entries{entries}.first(6), sink));
    REQUIRE(!Vulkan::ForEachStoredBuffer(std::span{stages}.first(1), Entries{entries}, sink));
    REQUIRE(!Vulkan::ForEachStoredBuffer(stages, Entries{}, sink));
    // Stores through an address of the program's own, or through a texel buffer.
    stages[0].stores_global_memory = true;
    REQUIRE(!Vulkan::ForEachStoredBuffer(stages, Entries{entries}, sink));
    stages[0].stores_global_memory = false;
    stages[1].image_buffer_descriptors.emplace_back().is_written = true;
    REQUIRE(!Vulkan::ForEachStoredBuffer(stages, Entries{entries}, sink));
}
