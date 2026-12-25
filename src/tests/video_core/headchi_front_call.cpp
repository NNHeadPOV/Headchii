// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/headchi_front_call.h"
#include "video_core/macro_hle_oot.h"

namespace {

using namespace Headchii::FrontCall;
namespace OotMacros = Tegra::OotMacros;

// ---- The pusher -------------------------------------------------------------------------------

/// DmaPusher::DmaState.
struct PusherState {
    u32 method{};
    u32 subchannel{};
    u32 method_count{};
    u32 length_pending{};
    u64 dma_get{0x4000};
    u64 dma_word_offset{};
    bool non_incrementing{};
    bool is_last_call{true};
    bool operator==(const PusherState&) const = default;
};

/// A macro call as the front runs it: its method and words.
struct Call {
    u32 method;
    std::vector<u32> words;
    bool operator==(const Call&) const = default;
};

/// FrontCallMethod and FrontCallMultiMethod for macro methods.
struct Front {
    u32 executing{};
    std::vector<u32> parameters;
    std::vector<Call> calls;
    Expected* expected{};

    constexpr void Method(u32 method, u32 argument, bool last) {
        if (executing == 0) {
            executing = method;
        }
        parameters.push_back(argument);
        if (last) {
            Run(parameters);
        }
    }
    constexpr void MultiMethod(u32 method, const u32* words, u32 amount, u32 pending) {
        if (executing == 0) {
            executing = method;
        }
        if (amount == pending && amount != 0 && parameters.empty()) {
            Run({words, words + amount});
            return;
        }
        parameters.insert(parameters.end(), words, words + amount);
        if (amount == pending) {
            Run(parameters);
        }
    }
    constexpr void Run(std::vector<u32> words) {
        if (expected != nullptr && expected->open) {
            expected->Runs(executing, words);
        }
        calls.push_back({executing, std::move(words)});
        executing = 0;
        parameters.clear();
    }
};

struct Header {
    u32 method;
    u32 subchannel;
    u32 count;
    bool inlined;
};

struct Outcome {
    PusherState state;
    bool increment_once{};
    Front front;
    size_t whole{};
};

/// ProcessCommands for IncreaseOnce and Inline macro calls: with `mode` On a whole call takes the
/// new way, with Check the loop's branches run and are compared (`expected`, `stats`).
constexpr Outcome Parse(const std::vector<Header>& headers, const std::vector<u32>& words,
                        size_t offset, int mode, Front held = {}, Expected* expected = nullptr,
                        Stats* stats = nullptr, u64* since_boot = nullptr) {
    Outcome out;
    out.front = std::move(held);
    out.front.expected = expected;
    auto& s = out.state;
    size_t next_header = 0;
    size_t check_end = 0;
    PusherState check_state;
    const auto check = [&](size_t index) {
        expected->Close(*stats, *since_boot, index == check_end && s == check_state && out.increment_once);
        check_end = 0;
    };
    for (size_t index = 0; index < words.size();) {
        if (s.method_count != 0 && s.non_incrementing) {
            s.dma_word_offset = (offset + index) * sizeof(u32);
            const u32 amount =
                static_cast<u32>(std::min<size_t>(s.method_count, words.size() - index));
            out.front.MultiMethod(s.method, &words[index], amount, s.method_count);
            s.method_count -= amount;
            s.is_last_call = true;
            index += amount;
        } else if (s.method_count != 0) {
            s.dma_word_offset = (offset + index) * sizeof(u32);
            s.is_last_call = s.method_count <= 1;
            out.front.Method(s.method, words[index], s.is_last_call);
            s.method += s.non_incrementing ? 0 : 1;
            s.non_incrementing |= out.increment_once;
            --s.method_count;
            ++index;
        } else {
            if (check_end != 0) {
                check(index);
            }
            const Header& header = headers[next_header++];
            s.method = header.method;
            s.subchannel = header.subchannel;
            if (header.inlined) {
                s.dma_word_offset = u64(-s64(s.dma_get));
                out.front.Method(s.method, header.count, s.is_last_call);
                s.non_incrementing = true;
                out.increment_once = false;
            } else {
                s.method_count = header.count;
                s.non_incrementing = false;
                out.increment_once = true;
                if (mode != Off && IsWhole(s.method, header.count, words.size() - index - 1)) {
                    ++out.whole;
                    if (mode == On) {
                        out.front.MultiMethod(s.method, &words[index + 1], header.count,
                                              header.count);
                        FinishWhole(s, offset + index, header.count);
                        index += header.count;
                    } else {
                        check_end = index + 1 + header.count;
                        check_state = s;
                        FinishWhole(check_state, offset + index, header.count);
                        expected->Open(s.method);
                        expected->Holds(out.front.executing, out.front.parameters);
                        expected->Add({&words[index + 1], header.count});
                    }
                }
            }
            ++index;
        }
    }
    if (check_end != 0) {
        check(words.size());
    }
    return out;
}

// ---- The handlers -----------------------------------------------------------------------------

constexpr u32 NumRegs = 0xe00;
constexpr u32 CbData = 0x8e4;
constexpr std::array<u32, SideRegisters> SideMethods{0x8e3, 0xd00, 0x47};

/// The front's registers and what FrontWrite does to them, with the lane in front of it.
struct Engine {
    std::array<u32, NumRegs> regs{};
    std::array<u32, NumRegs> shadow{};
    std::array<bool, NumRegs> executable{};
    std::array<u8, NumRegs> lane{};
    std::array<u32, OotMacros::DataRamWords> dram{};
    std::vector<std::array<u32, 2>> sent;
    bool draw_pending{};
    u32 finished{};

    [[nodiscard]] bool Drops(u32 method, u32 value) const {
        return method < NumRegs && lane[method] != 0 && shadow[method] == value &&
               regs[method] == value;
    }
    bool Write(u32 method, u32 value) {
        if (method >= NumRegs) {
            return false;
        }
        const bool same = shadow[method] == value && regs[method] == value;
        shadow[method] = value;
        regs[method] = value;
        if (executable[method]) {
            if (method >= CbData && method < CbData + 16) {
                regs[SideMethods[0]] += 4;
            } else {
                draw_pending = true;
            }
        }
        if (executable[method] || !same) {
            sent.push_back({method, value});
        }
        return true;
    }
    void End() {
        if (draw_pending) {
            draw_pending = false;
            ++finished;
        }
    }
};

/// The context of the old body (OotFrontContext, its lane on), its writes noted in `record`.
struct OldContext {
    std::span<const u32> parameters;
    Engine& engine;
    Record& record;
    const char* error{};

    u32 Count() const {
        return static_cast<u32>(parameters.size());
    }
    u32 Param(u32 index) const {
        return parameters[index];
    }
    u32* Dram() {
        return engine.dram.data();
    }
    u32 Read(u32 method) const {
        return method < NumRegs ? engine.regs[method] : 0U;
    }
    bool OcclusionHle() const {
        return false;
    }
    void FoldFirstInstance() {}
    void Emit(u32 method, u32 value) {
        if (engine.Drops(method, value)) {
            ++record.dropped;
            return;
        }
        const bool known = engine.Write(method, value);
        auto& write = record.writes.emplace_back();
        write.method = method;
        write.value = value;
        write.known = known;
        write.draw_pending = engine.draw_pending;
        if (known) {
            write.reg = engine.regs[method];
            write.shadow = engine.shadow[method];
            for (size_t i = 0; i < SideMethods.size(); ++i) {
                write.side[i] = engine.regs[SideMethods[i]];
            }
        } else {
            Fail("method past the macro range");
        }
    }
    void EmitRepeated(const std::array<u32, 2>* writes, u32 count, u32 times) {
        for (u32 i = 0; i < count * times; ++i) {
            Emit(writes[i % count][0], writes[i % count][1]);
        }
    }
    void Fail(const char* text) {
        if (error == nullptr) {
            error = text;
        }
    }
};

/// The live front of the short body (LiveCall in maxwell_3d.cpp) on the test's engine.
struct LiveFront {
    Engine& engine;
    const char* error{};
    u32 dropped{};
    u32 done{};

    std::span<const u32> Regs() const {
        return engine.regs;
    }
    u32* Dram() {
        return engine.dram.data();
    }
    bool Drops(u32 method, u32 value) const {
        return engine.Drops(method, value);
    }
    bool Write(u32 method, u32 value) {
        return engine.Write(method, value);
    }
    void Done(const char* text, u32 count) {
        error = text;
        dropped = count;
        ++done;
    }
    bool TakeDrawPending() {
        return std::exchange(engine.draw_pending, false);
    }
    void Finish() {
        ++engine.finished;
    }
};

using TestTrial = Trial<NumRegs, OotMacros::DataRamWords>;

/// Runs the old body on `engine` and leaves `trial` ready with the state from before it.
bool RunOld(Engine& engine, TestTrial& trial, Record& record, OotMacros::Id id,
            std::span<const u32> words) {
    trial.Begin(engine.regs, engine.shadow, engine.dram, words, 0, engine.draw_pending);
    trial.lane_methods = engine.lane;
    trial.side_methods = SideMethods;
    trial.record = &record;
    record.Begin(0);
    const u32 before = engine.finished;
    OldContext context{words, engine, record};
    record.handler = true;
    record.ran = OotMacros::Run(id, context);
    if (record.ran) {
        engine.End();
    }
    return engine.finished != before;
}

template <typename Front, typename Id>
u32 CompareWith(Front& trial, Id id, const Engine& engine, bool finished) {
    return TestTrial::Compare(trial, id, std::span<const u32, NumRegs>{engine.regs},
                              std::span<const u32, NumRegs>{engine.shadow},
                              std::span<const u32, OotMacros::DataRamWords>{engine.dram}, finished);
}

/// A short body with one mistake.
enum class Mistake { None, Omit, Value, Twice, DropDraw, DataRam, NoFinish, NoDone };
struct Mistaken : TestTrial {
    Mistake mistake{};
    u32 last_method{~0U};

    bool Drops(u32 method, u32 value) const {
        return (mistake == Mistake::DropDraw && method == 0x585) || TestTrial::Drops(method, value);
    }
    bool Write(u32 method, u32 value) {
        if (mistake == Mistake::Omit && method == 0x585) {
            return true;
        }
        if (mistake == Mistake::Twice && method == 0x585) {
            TestTrial::Write(method, value);
        }
        return TestTrial::Write(method, value + (mistake == Mistake::Value ? 1 : 0));
    }
    void Done(const char* error, u32 count) {
        if (mistake == Mistake::DataRam) {
            dram[0x123] ^= 1;
        }
        if (mistake != Mistake::NoDone) {
            TestTrial::Done(error, count);
        }
    }
    void Finish() {
        if (mistake != Mistake::NoFinish) {
            TestTrial::Finish();
        }
    }
};

/// A handler that takes nothing, and one that stores before it declines.
struct Declines {};
template <typename C>
bool Run(Declines, C&) {
    return false;
}
struct StoresAndDeclines {};
template <typename C>
bool Run(StoresAndDeclines, C& c) {
    c.Dram()[7] ^= 1;
    return false;
}

/// FrontCallSwitches with every tool off, as shipped.
struct Switches {
    int exp53{};
    int oot_mode{1};
    int fold_instance{};
    int draw_packet{};
    int same_dry{};
    int seq_dry{};
    int front_ops{};
    int dead_stores{};
    int list_lane{3};
    u32 traced{};
};

} // Anonymous namespace

TEST_CASE("Front call: only 1 and 2 turn it on", "[video_core]") {
    REQUIRE(ParseMode("1") == On);
    REQUIRE(ParseMode("2") == Check);
    for (const char* const value : {"", "0", "3", "1junk", " 1", "01", "2 ", "-1", "on"}) {
        REQUIRE(ParseMode(value) == Off);
    }
}

TEST_CASE("Front call: a whole macro call leaves the pusher as its loop does", "[video_core]") {
    std::mt19937 rng{20261224};
    const auto pick = [&rng](u32 below) { return static_cast<u32>(rng() % below); };
    size_t whole = 0;
    size_t cut = 0;
    Stats stats;
    u64 since_boot = 0;
    Expected expected;
    for (u32 round = 0; round < 20000; ++round) {
        std::vector<Header> headers;
        std::vector<u32> words;
        for (u32 n = 1 + pick(6); n != 0; --n) {
            Header header{0xe00 + pick(0x100), pick(4) == 0 ? 1U : 0U, 0, pick(4) == 0};
            header.count = pick(16) == 0 ? 200 + pick(100) : pick(9);
            headers.push_back(header);
            words.push_back(0xdead0000 + n);
            for (u32 i = 0; !header.inlined && i < header.count; ++i) {
                words.push_back(static_cast<u32>(rng()));
            }
        }
        // Half of the lists end somewhere inside the last call.
        if (pick(2) == 0 && words.size() > 1) {
            words.resize(words.size() - pick(static_cast<u32>(std::min<size_t>(words.size(), 8))));
        }
        // A quarter starts with a call the front still holds open.
        Front held;
        if (pick(4) == 0) {
            held.executing = 0xe40;
            held.parameters.assign(1 + pick(3), 0xabc);
        }
        const size_t offset = pick(2) * pick(5000);
        const Outcome old_way = Parse(headers, words, offset, Off, held);
        const Outcome new_way = Parse(headers, words, offset, On, held);
        REQUIRE(old_way.state == new_way.state);
        REQUIRE(old_way.increment_once == new_way.increment_once);
        REQUIRE(old_way.front.calls == new_way.front.calls);
        REQUIRE(old_way.front.executing == new_way.front.executing);
        REQUIRE(old_way.front.parameters == new_way.front.parameters);
        // The check mode's own comparison says the same and changes nothing.
        const Outcome checked = Parse(headers, words, offset, Check, held, &expected, &stats, &since_boot);
        REQUIRE(checked.state == old_way.state);
        REQUIRE(checked.front.calls == old_way.front.calls);
        REQUIRE(checked.whole == new_way.whole);
        REQUIRE_FALSE(expected.open);
        whole += new_way.whole;
        cut += old_way.state.method_count != 0 ? 1 : 0;
    }
    REQUIRE(whole > 15000); // 70,000 calls, about 28% of them can be taken whole
    REQUIRE(cut > 1000);
    REQUIRE(stats.words_seen == whole);
    REQUIRE(stats.words_compared == whole);
    REQUIRE(stats.words_differ == 0);
    REQUIRE(stats.state_differ == 0);
    REQUIRE(since_boot == 0);
}

TEST_CASE("Front call: the words check sees a wrong call", "[video_core]") {
    const std::vector<u32> held{1, 2};
    const std::vector<u32> call{3, 4, 5};
    const std::vector<u32> all{1, 2, 3, 4, 5};
    const std::vector<u32> longer{9, 1, 2, 3, 4, 5};
    // What the front ran for a call to 0xe10 behind an unfinished one of 0xe40.
    const auto differs = [&](auto run) {
        Stats stats;
        u64 since_boot = 0;
        Expected expected;
        expected.Open(0xe10);
        expected.Holds(0xe40, held);
        expected.Add(call);
        run(expected);
        expected.Close(stats, since_boot, true);
        REQUIRE(stats.words_compared == 1);
        REQUIRE(stats.words_differ == since_boot);
        return stats.words_differ != 0;
    };
    REQUIRE_FALSE(differs([&](Expected& e) { e.Runs(0xe40, all); }));
    REQUIRE(differs([&](Expected& e) { e.Runs(0xe10, all); }));    // the method of the header
    REQUIRE(differs([&](Expected& e) { e.Runs(0xe40, call); }));   // the held words lost
    REQUIRE(differs([&](Expected& e) { e.Runs(0xe40, longer); })); // one more in front
    REQUIRE(differs([](Expected&) {}));                            // never ran
    REQUIRE(differs([&](Expected& e) {                             // ran twice
        e.Runs(0xe40, all);
        e.Runs(0xe40, all);
    }));
    // Nothing known of what the front held: not checked, and never a silent 0.
    Stats stats;
    u64 since_boot = 0;
    Expected expected;
    expected.Open(0xe10);
    expected.Add(call);
    expected.Runs(0xe10, call);
    expected.Close(stats, since_boot, false);
    REQUIRE(stats.words_seen == 1);
    REQUIRE(stats.words_compared == 0);
    REQUIRE(Line(Check, 10.0, stats, 0).find("whole calls: 0 compared, 1 not checked, differences "
                                             "NOT CHECKED") != std::string::npos);
}

TEST_CASE("Front call: only a complete call at its first method goes whole", "[video_core]") {
    REQUIRE(IsWhole(0xe00, 1, 1));
    REQUIRE(IsWhole(0x1ffe, 5, 9));
    REQUIRE_FALSE(IsWhole(0xe00, 0, 9));
    REQUIRE_FALSE(IsWhole(0xe00, 5, 4));
    REQUIRE_FALSE(IsWhole(0xe01, 1, 9));
    REQUIRE_FALSE(IsWhole(0xdfe, 1, 9));
}

TEST_CASE("Front call: any tool or experiment keeps the old body", "[video_core]") {
    REQUIRE(ShortBody(Switches{}));
    const auto with = [](auto member, auto value) {
        Switches switches;
        switches.*member = value;
        return ShortBody(switches);
    };
    REQUIRE_FALSE(with(&Switches::exp53, 1));
    REQUIRE_FALSE(with(&Switches::oot_mode, 0));
    REQUIRE_FALSE(with(&Switches::oot_mode, 2));
    REQUIRE_FALSE(with(&Switches::fold_instance, 1));
    REQUIRE_FALSE(with(&Switches::draw_packet, 1));
    REQUIRE_FALSE(with(&Switches::same_dry, 1));
    REQUIRE_FALSE(with(&Switches::seq_dry, 1));
    REQUIRE_FALSE(with(&Switches::front_ops, 1));
    REQUIRE_FALSE(with(&Switches::dead_stores, 1));
    REQUIRE_FALSE(with(&Switches::traced, 0xe52U));
    REQUIRE_FALSE(with(&Switches::list_lane, 0));
    REQUIRE_FALSE(with(&Switches::list_lane, 1));
    REQUIRE_FALSE(with(&Switches::list_lane, 7));
}

TEST_CASE("Front call: the short body does what the old one does, and the check agrees",
          "[video_core]") {
    std::mt19937 rng{1224};
    const auto pick = [&rng](u32 below) { return static_cast<u32>(rng() % below); };
    const auto old_engine = std::make_unique<Engine>();
    for (u32 method = 0; method < NumRegs; ++method) {
        old_engine->executable[method] =
            pick(8) == 0 || method == 0x585 || (method >= CbData && method < CbData + 16);
        old_engine->lane[method] = !old_engine->executable[method] && pick(8) != 0 ? 1 : 0;
        old_engine->regs[method] = old_engine->shadow[method] = pick(4);
    }
    std::ranges::generate(old_engine->dram,
                          [&] { return pick(3) == 0 ? static_cast<u32>(rng()) : pick(8); });
    const auto new_engine = std::make_unique<Engine>(*old_engine);
    const auto trial = std::make_unique<TestTrial>();
    Record record;

    size_t ran = 0;
    size_t dropped = 0;
    size_t sent = 0;
    size_t finished = 0;
    constexpr u32 Last = static_cast<u32>(OotMacros::Id::ED6);
    for (u32 round = 0; round < 60000; ++round) {
        const auto id = static_cast<OotMacros::Id>(1 + round % Last);
        if (id == OotMacros::Id::E2C) {
            continue; // stays in the old body
        }
        std::vector<u32> parameters(pick(12));
        std::ranges::generate(parameters, [&] {
            return pick(5) == 0 ? static_cast<u32>(rng()) & 0xfff : pick(6);
        });
        const bool pending = pick(4) == 0;
        old_engine->draw_pending = new_engine->draw_pending = pending;
        const bool old_finished = RunOld(*old_engine, *trial, record, id, parameters);
        LiveFront live{*new_engine};
        const bool new_ran = RunShort(live, id, std::span<const u32>{parameters});
        INFO("macro " << OotMacros::Name(id) << " round " << round);
        REQUIRE(record.ran == new_ran);
        REQUIRE(old_engine->sent == new_engine->sent);
        REQUIRE(old_engine->draw_pending == new_engine->draw_pending);
        REQUIRE(old_engine->finished == new_engine->finished);
        REQUIRE(live.done == (new_ran ? 1U : 0U));
        REQUIRE(live.dropped == record.dropped);
        if (!new_ran) {
            REQUIRE(new_engine->sent.empty());
        }
        REQUIRE(CompareWith(*trial, id, *old_engine, old_finished) == 0);
        ran += new_ran ? 1 : 0;
        dropped += live.dropped;
        sent += new_engine->sent.size();
        finished += old_finished ? 1 : 0;
        old_engine->sent.clear();
        new_engine->sent.clear();
        if (round % 512 == 0) {
            REQUIRE(old_engine->regs == new_engine->regs);
            REQUIRE(old_engine->shadow == new_engine->shadow);
            REQUIRE(old_engine->dram == new_engine->dram);
        }
    }
    REQUIRE(old_engine->regs == new_engine->regs);
    REQUIRE(old_engine->shadow == new_engine->shadow);
    REQUIRE(old_engine->dram == new_engine->dram);
    REQUIRE(ran > 20000);
    REQUIRE(dropped > 1000);
    REQUIRE(sent > 1000);
    REQUIRE(finished > 1000);
}

TEST_CASE("Front call: the body check sees each kind of mistake", "[video_core]") {
    // 0xe04: 586 = p0, 5f2 = p1, 5f3 = p2, 5f6 = p3, 5f7 = 0, 5f8 = p4, 585 = 0 (draw.end).
    const std::vector<u32> draw{4, 6, 0, 2, 0};
    const auto start = std::make_unique<Engine>();
    start->executable[0x585] = start->executable[0x586] = true;
    std::ranges::fill(start->regs, 77U);
    start->shadow = start->regs;
    Record record;
    const auto run = [&](Mistake mistake, OotMacros::Id id, const std::vector<u32>& words) {
        const auto engine = std::make_unique<Engine>(*start);
        const auto trial = std::make_unique<Mistaken>();
        trial->mistake = mistake;
        const bool finished = RunOld(*engine, *trial, record, id, words);
        return CompareWith(*trial, id, *engine, finished);
    };
    using OotMacros::Id;
    REQUIRE(run(Mistake::None, Id::E04, draw) == 0);
    REQUIRE((run(Mistake::Omit, Id::E04, draw) & DiffWrites) != 0);
    REQUIRE((run(Mistake::Value, Id::E04, draw) & DiffWrites) != 0);
    REQUIRE((run(Mistake::Twice, Id::E04, draw) & DiffWrites) != 0);
    REQUIRE((run(Mistake::DropDraw, Id::E04, draw) & DiffWrites) != 0);
    REQUIRE(run(Mistake::DataRam, Id::E04, draw) == DiffDataRam);
    REQUIRE(run(Mistake::NoFinish, Id::E04, draw) == DiffEnd);
    REQUIRE((run(Mistake::NoDone, Id::E04, draw) & DiffEnd) != 0);

    // 0xe10 stores its words in the data RAM; a register left different; the wrong decision.
    const std::vector<u32> three{5, 6, 7};
    REQUIRE(run(Mistake::None, Id::E10, three) == 0);
    REQUIRE(run(Mistake::DataRam, Id::E10, three) == DiffDataRam);
    const auto engine = std::make_unique<Engine>(*start);
    const auto trial = std::make_unique<TestTrial>();
    bool finished = RunOld(*engine, *trial, record, Id::E10, three);
    engine->regs[0x222] ^= 1;
    REQUIRE(CompareWith(*trial, Id::E10, *engine, finished) == DiffRegisters);

    *engine = *start;
    finished = RunOld(*engine, *trial, record, Id::E10, three);
    REQUIRE((CompareWith(*trial, Declines{}, *engine, finished) & DiffAccept) != 0);

    // The old handler declines (too few words): the short one has to, without a trace.
    const std::vector<u32> few{5};
    REQUIRE(run(Mistake::None, Id::E10, few) == 0);
    *engine = *start;
    finished = RunOld(*engine, *trial, record, Id::E10, few);
    REQUIRE_FALSE(record.ran);
    REQUIRE(CompareWith(*trial, StoresAndDeclines{}, *engine, finished) == DiffDataRam);
}

TEST_CASE("Front call: the line never shows an unmeasured 0", "[video_core]") {
    const auto has = [](const std::string& text, const char* part) {
        return text.find(part) != std::string::npos;
    };
    Stats stats;
    stats.calls = 10;
    stats.short_body = 6;
    stats.old_body[static_cast<size_t>(Old::E2c)] = 3;
    stats.borrowed = 5;
    const std::string on = Line(On, 10.0, stats, 0);
    REQUIRE(has(on, "10 macro calls, 6 through the short body, 4 through the old one (0xe2c 3,"));
    REQUIRE(has(on, "a switch 1)"));
    REQUIRE(has(on, "differences: NOT CHECKED"));
    REQUIRE_FALSE(has(on, "must be 0"));

    stats = {};
    stats.body_seen = 4;
    stats.body_unknown = 4;
    const std::string none = Line(Check, 10.0, stats, 0);
    REQUIRE(has(none, "bodies: 0 compared, 4 not checked (guest memory read 0, register unknown "
                      "4), differences NOT CHECKED"));
    REQUIRE_FALSE(has(none, "must be 0"));

    stats.body_compared = 1;
    stats.body_unknown = 3;
    CountDifferences(stats, DiffWrites | DiffEnd);
    const std::string some = Line(Check, 10.0, stats, 2);
    REQUIRE(has(some, "taken 0, writes 1, registers 0, data RAM 0, end 1, switches 0"));
    REQUIRE(has(some, "since boot 2"));
}
