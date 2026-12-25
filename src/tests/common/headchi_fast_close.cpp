// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/audio_renderer.h"
#include "common/headchi_fast_close.h"
#include "core/core.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace std::chrono_literals;
using AudioCore::ADSP::Direction;
using AudioCore::ADSP::AudioRenderer::Message;
using Clock = std::chrono::steady_clock;
using Common::FastClose::ShutdownPause;
using Common::FastClose::WaitSeconds;
using HostRenderer = AudioCore::ADSP::AudioRenderer::AudioRenderer;

/// A thread like nx2:ColdHint. How long its owner waits for it, asked to stop after 100 ms.
Clock::duration StopTime(bool fast, std::atomic_int& passes) {
    std::optional<std::jthread> worker{std::in_place, [&](std::stop_token stop) {
                                           while (WaitSeconds(stop, 30, fast)) {
                                               ++passes;
                                           }
                                       }};
    std::this_thread::sleep_for(100ms);
    const auto start = Clock::now();
    worker.reset();
    return Clock::now() - start;
}

void SetSwitch(const char* value) {
#ifdef _WIN32
    _putenv_s("HEADCHI_FAST_CLOSE", value);
#else
    setenv("HEADCHI_FAST_CLOSE", value, 1);
#endif
}

/// The real audio renderer with its own thread, made with the switch at the given value.
struct RendererTest {
    explicit RendererTest(const char* value) {
        SetSwitch(value);
        renderer = std::make_unique<HostRenderer>(system, sink);
        SetSwitch("");
    }

    /// How long the renderer takes for this many answers, each asked for after the one before.
    Clock::duration Answers(int count) {
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i) {
            renderer->Send(Direction::DSP, Message::Render);
            REQUIRE(renderer->Receive(Direction::Host) == Message::RenderResponse);
        }
        return Clock::now() - start;
    }

    ScopedSystemTestContext environment;
    Core::System system;
    SysmixTests::Sink sink;
    std::unique_ptr<HostRenderer> renderer;
};

} // Anonymous namespace

// Upper limits are wide: the tests may share the processor with a build.

TEST_CASE("Fast close: a background pause ends with the stop", "[common][fast_close]") {
    std::atomic_int passes{};
    REQUIRE(StopTime(true, passes) < 600ms);
    REQUIRE(passes == 0);
}

TEST_CASE("Fast close: without the switch the pause ends on a whole second", "[common][fast_close]") {
    std::atomic_int passes{};
    REQUIRE(StopTime(false, passes) >= 700ms);
    REQUIRE(passes == 0);
}

TEST_CASE("Fast close: a pause that is not stopped runs in full", "[common][fast_close]") {
    for (const bool fast : {false, true}) {
        std::stop_source source;
        const auto start = Clock::now();
        REQUIRE(WaitSeconds(source.get_token(), 1, fast));
        REQUIRE(Clock::now() - start >= 990ms);
    }
}

TEST_CASE("Fast close: a stop before the pause is seen at once", "[common][fast_close]") {
    for (const bool fast : {false, true}) {
        std::stop_source source;
        source.request_stop();
        const auto start = Clock::now();
        REQUIRE_FALSE(WaitSeconds(source.get_token(), 30, fast));
        REQUIRE(Clock::now() - start < 600ms);
    }
}

TEST_CASE("Fast close: the renderer's pause is whole until the teardown", "[common][fast_close]") {
    ShutdownPause pause{true};
    auto start = Clock::now();
    pause.Wait();
    REQUIRE(Clock::now() - start >= 195ms);

    // From the teardown on: one step, never none.
    pause.TeardownStarted();
    start = Clock::now();
    for (int i = 0; i < 8; ++i) {
        pause.Wait();
    }
    const auto eight = Clock::now() - start;
    REQUIRE(eight >= 32ms);
    REQUIRE(eight < 1200ms); // eight whole pauses are 1.6 s
}

TEST_CASE("Fast close: a running renderer pause is cut short", "[common][fast_close]") {
    ShutdownPause pause{true};
    std::jthread renderer{[&] {
        for (int i = 0; i < 10; ++i) {
            pause.Wait();
        }
    }};
    std::this_thread::sleep_for(50ms);
    const auto start = Clock::now();
    pause.TeardownStarted();
    renderer.join();
    REQUIRE(Clock::now() - start < 1500ms); // ten whole pauses are 2 s
}

// The DSP renderer alone, called directly: shutting down, a Stop and a Start of it leave its pauses
// whole; TeardownStarted shortens them. Not covered, both need a loaded game: that the game's own Stop
// (IAudioRenderer::Stop, SystemManager::Stop) does not call TeardownStarted, and that
// System::ShutdownMainProcess does.
TEST_CASE("Fast close: the DSP renderer's pauses are whole until TeardownStarted is called",
          "[common][fast_close]") {
    RendererTest test{"1"};
    test.system.SetShuttingDown(true);
    test.renderer->Start();

    // Shutting down, TeardownStarted not called yet.
    REQUIRE(test.Answers(2) >= 390ms);

    test.renderer->Stop();
    test.renderer->Start();
    REQUIRE(test.Answers(2) >= 390ms);

    test.renderer->TeardownStarted();
    REQUIRE(test.Answers(8) < 1200ms); // eight whole pauses are 1.6 s

    // It holds over a Stop and a Start.
    test.renderer->Stop();
    test.renderer->Start();
    REQUIRE(test.Answers(8) < 1200ms);
    test.renderer->Stop();
}

TEST_CASE("Fast close: without the switch the DSP renderer ignores TeardownStarted",
          "[common][fast_close]") {
    for (const char* const value : {"", "0"}) {
        RendererTest test{value};
        test.system.SetShuttingDown(true);
        test.renderer->Start();
        test.renderer->TeardownStarted();
        REQUIRE(test.Answers(2) >= 390ms);
        test.renderer->Stop();
    }
}
