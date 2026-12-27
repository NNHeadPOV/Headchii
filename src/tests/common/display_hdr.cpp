// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/display_hdr.h"
#include "video_core/dma_pusher.h"
#include "video_core/framebuffer_config.h"

using Common::DisplayHdrInfo;
using Common::ResolveHdrOutput;
using Settings::HdrMode;

TEST_CASE("Only the presenting session's HDR queries change the recorder", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    const int first = 1;
    const int second = 2;
    monitor.SetToldGuestHdr(false, &first);
    monitor.SetToldGuestHdr(true, &second);
    CHECK(monitor.ToldGuestHdr() == false);
    monitor.SetToldGuestHdr(false, &first, true);
    monitor.SetPresentingHdr(true);
    monitor.SetToldGuestHdr(true, &second);
    CHECK(monitor.ToldGuestHdr() == false);
    monitor.SetToldGuestHdr(true, &first);
    CHECK(monitor.ToldGuestHdr() == true);
    monitor.SetToldGuestHdr(false, &second, true);
    monitor.SetToldGuestHdr(std::nullopt, &first);
    CHECK(monitor.ToldGuestHdr() == false);
    monitor.SetToldGuestHdr(std::nullopt, &second);
    CHECK_FALSE(monitor.ToldGuestHdr().has_value());
    monitor.SetToldGuestHdr(true, &second);
    monitor.SetToldGuestHdr(std::nullopt);
    monitor.SetToldGuestHdr(false, &first);
    CHECK(monitor.ToldGuestHdr() == false);
}

TEST_CASE("An SDR replacement can use its first 4K scene before handoff", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    Common::GuestHdrSession first{monitor};
    first.ApplyAnswer(true);
    first.Presented(true);
    auto next = std::make_shared<Common::GuestHdrSession>(monitor);
    next->ApplyAnswer(false);
    Tegra::FramebufferConfig layer{};
    layer.hdr_session = next;
    layer.layer_hdr = false;
    REQUIRE(monitor.ToldGuestHdr() == true);
    CHECK(layer.UseSdrComposite(*monitor.ToldGuestHdr(), true));
    CHECK(monitor.ToldGuestHdr() == true);
    layer.layer_hdr = true;
    CHECK_FALSE(layer.UseSdrComposite(false, true));
    CHECK(layer.UseSdrComposite(false, false));
    layer.color_space = Tegra::ColorSpace::RGB709_Linear;
    layer.layer_hdr = false;
    CHECK_FALSE(layer.UseSdrComposite(false, true));
    CHECK_FALSE(layer.UseSdrComposite(false, false));
    next.reset();
    CHECK(layer.hdr_session.expired());
    CHECK(monitor.ToldGuestHdr() == true);
}

TEST_CASE("A delayed HDR handoff uses the latest answer of a live session", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    Common::GuestHdrSession first{monitor};
    first.ApplyAnswer(false);
    first.Presented(false);
    auto second = std::make_shared<Common::GuestHdrSession>(monitor);
    second->ApplyAnswer(true);
    Common::GuestHdrPresentation pending{second, true};
    REQUIRE(monitor.ToldGuestHdr() == false);

    SECTION("a later answer wins over the queued layer") {
        second->ApplyAnswer(false);
        pending.Complete(true);
        CHECK(monitor.ToldGuestHdr() == false);
        second->ApplyAnswer(true);
        CHECK(monitor.ToldGuestHdr() == true);
        first.Close();
        CHECK(monitor.ToldGuestHdr() == true);
        second.reset();
        CHECK_FALSE(monitor.ToldGuestHdr().has_value());
    }
    SECTION("the queued frame cannot keep a session alive") {
        second.reset();
        REQUIRE(pending.session.expired());
        pending.Complete(true);
        CHECK(monitor.ToldGuestHdr() == false);
    }
    SECTION("close wins even if the presenter already locked the weak reference") {
        const auto held = pending.session.lock();
        REQUIRE(held);
        second->Close();
        second.reset();
        pending.Complete(true);
        CHECK(monitor.ToldGuestHdr() == false);
    }
    SECTION("a refused handoff cannot leak into a later untagged present") {
        pending.Complete(false);
        pending.Complete(true);
        CHECK(monitor.ToldGuestHdr() == false);
    }
}

TEST_CASE("Presentation uses the layer mode before the session's first query", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    auto session = std::make_shared<Common::GuestHdrSession>(monitor);
    Common::GuestHdrPresentation pending{session, true};
    REQUIRE_FALSE(monitor.ToldGuestHdr().has_value());
    pending.Complete(true);
    CHECK(monitor.ToldGuestHdr() == true);
}

TEST_CASE("A suspended command list retains its HDR answer across another channel",
          "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    Common::GuestHdrSession session{monitor};
    session.ApplyAnswer(false);
    Tegra::CommandList suspended;
    suspended.guest_hdr = monitor.ToldGuestHdr();
    REQUIRE(monitor.SelectListHdr(suspended.guest_hdr));
    monitor.RecordListHdr(suspended.guest_hdr);
    session.ApplyAnswer(true);
    REQUIRE(monitor.RecordedHdr() == false);
    Tegra::CommandList other;
    other.guest_hdr = monitor.ToldGuestHdr();
    REQUIRE(monitor.SelectListHdr(other.guest_hdr));
    monitor.RecordListHdr(other.guest_hdr);
    REQUIRE(monitor.RecordedHdr() == true);
    REQUIRE(monitor.SelectListHdr(suspended.guest_hdr));
    monitor.RecordListHdr(suspended.guest_hdr);
    CHECK(monitor.RecordedHdr() == false);
    CHECK_FALSE(monitor.SelectListHdr(suspended.guest_hdr));
    CHECK(monitor.ToldGuestHdr() == true);
    monitor.SetToldGuestHdr(std::nullopt);
    CHECK_FALSE(monitor.RecordedHdr().has_value());
}

TEST_CASE("Guest HDR status changes only on a new answer or guest", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    REQUIRE_FALSE(monitor.ToldGuestHdr().has_value());
    monitor.SetToldGuestHdr(false);
    monitor.SetPresentingHdr(true);
    REQUIRE(monitor.ToldGuestHdr() == false);
    monitor.SetToldGuestHdr(true);
    monitor.SetPresentingHdr(false);
    REQUIRE(monitor.ToldGuestHdr() == true);
    monitor.SetToldGuestHdr(std::nullopt);
    REQUIRE_FALSE(monitor.ToldGuestHdr().has_value());
}

TEST_CASE("HDR Auto follows the monitor's HDR state", "[display_hdr]") {
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const DisplayHdrInfo sdr{
        .hdr_enabled = false, .max_luminance = 270.0f, .sdr_white_level = 80.0f};
    REQUIRE(ResolveHdrOutput(hdr, HdrMode::Auto, 0, 0).enabled);
    REQUIRE_FALSE(ResolveHdrOutput(sdr, HdrMode::Auto, 0, 0).enabled);
    // A host that cannot tell gets SDR.
    REQUIRE_FALSE(ResolveHdrOutput(std::nullopt, HdrMode::Auto, 0, 0).enabled);
}

TEST_CASE("HDR On and Off ignore the monitor", "[display_hdr]") {
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const DisplayHdrInfo sdr{
        .hdr_enabled = false, .max_luminance = 270.0f, .sdr_white_level = 80.0f};
    REQUIRE(ResolveHdrOutput(sdr, HdrMode::On, 0, 0).enabled);
    REQUIRE(ResolveHdrOutput(std::nullopt, HdrMode::On, 0, 0).enabled);
    REQUIRE_FALSE(ResolveHdrOutput(hdr, HdrMode::Off, 0, 0).enabled);
    REQUIRE_FALSE(ResolveHdrOutput(std::nullopt, HdrMode::Off, 0, 0).enabled);
}

TEST_CASE("HDR luminance of 0 follows the monitor", "[display_hdr]") {
    const DisplayHdrInfo display{
        .hdr_enabled = true, .max_luminance = 1000.4f, .sdr_white_level = 240.0f};
    const auto output = ResolveHdrOutput(display, HdrMode::Auto, 0, 0);
    REQUIRE(output.peak_luminance == 1000);
    REQUIRE(output.reference_white == 240);
}

TEST_CASE("HDR luminance settings override the monitor", "[display_hdr]") {
    const DisplayHdrInfo display{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const auto output = ResolveHdrOutput(display, HdrMode::Auto, 600, 900);
    REQUIRE(output.peak_luminance == 600);
    REQUIRE(output.reference_white == 600); // capped at peak
}

TEST_CASE("HDR luminance without a monitor uses the Switch 2 calibration", "[display_hdr]") {
    const auto output = ResolveHdrOutput(std::nullopt, HdrMode::Auto, 0, 0);
    REQUIRE(output.peak_luminance == 300);
    REQUIRE(output.reference_white == 200);
    REQUIRE(ResolveHdrOutput(std::nullopt, HdrMode::Auto, 30, 0).peak_luminance == 80);
    REQUIRE(ResolveHdrOutput(std::nullopt, HdrMode::Auto, 1000, 0).reference_white == 300);
}

TEST_CASE("The HDR monitor counts only real changes", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    REQUIRE_FALSE(monitor.Current().has_value());
    REQUIRE(monitor.Generation() == 0);
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    REQUIRE(monitor.Update(hdr));
    REQUIRE(monitor.Generation() == 1);
    REQUIRE_FALSE(monitor.Update(hdr)); // the same reading every 500 ms
    REQUIRE(monitor.Generation() == 1);
    // Windows HDR off, then a new calibration peak, then the window off every monitor.
    REQUIRE(monitor.Update(
        DisplayHdrInfo{.hdr_enabled = false, .max_luminance = 1000.0f, .sdr_white_level = 240.0f}));
    REQUIRE(monitor.Update(
        DisplayHdrInfo{.hdr_enabled = false, .max_luminance = 800.0f, .sdr_white_level = 240.0f}));
    REQUIRE(monitor.Update(std::nullopt));
    REQUIRE(monitor.Generation() == 4);
    REQUIRE_FALSE(monitor.Current().has_value());
}

TEST_CASE("HDR Auto switches with the monitor's reading", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    monitor.Update(
        DisplayHdrInfo{.hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f});
    REQUIRE(ResolveHdrOutput(monitor.Current(), HdrMode::Auto, 0, 0).enabled);
    monitor.Update(
        DisplayHdrInfo{.hdr_enabled = false, .max_luminance = 1000.0f, .sdr_white_level = 240.0f});
    REQUIRE_FALSE(ResolveHdrOutput(monitor.Current(), HdrMode::Auto, 0, 0).enabled);
}

TEST_CASE("The guest is told HDR only while the swapchain presents HDR", "[display_hdr]") {
    using Common::ResolveGuestHdrOutput;
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const DisplayHdrInfo sdr{
        .hdr_enabled = false, .max_luminance = 270.0f, .sdr_white_level = 80.0f};
    REQUIRE(ResolveGuestHdrOutput(hdr, HdrMode::Auto, 0, 0, true).enabled);
    // Windows HDR on, but the surface had no HDR pair: the swapchain stayed SDR.
    REQUIRE_FALSE(ResolveGuestHdrOutput(hdr, HdrMode::Auto, 0, 0, false).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(sdr, HdrMode::Auto, 0, 0, true).enabled);
    REQUIRE(ResolveGuestHdrOutput(sdr, HdrMode::On, 0, 0, true).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(sdr, HdrMode::On, 0, 0, false).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(hdr, HdrMode::Off, 0, 0, true).enabled);
    // The luminance answer does not depend on the swapchain.
    const auto sdr_answer = ResolveGuestHdrOutput(hdr, HdrMode::Auto, 0, 0, false);
    REQUIRE(sdr_answer.peak_luminance == 1000);
    REQUIRE(sdr_answer.reference_white == 240);
}

TEST_CASE("A swapchain HDR change counts as a display change", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    REQUIRE_FALSE(monitor.PresentingHdr());
    monitor.SetPresentingHdr(false);
    REQUIRE(monitor.Generation() == 0);
    monitor.SetPresentingHdr(true);
    REQUIRE(monitor.PresentingHdr());
    REQUIRE(monitor.Generation() == 1);
    monitor.SetPresentingHdr(true); // every swapchain recreation reports again
    REQUIRE(monitor.Generation() == 1);
    monitor.SetPresentingHdr(false);
    REQUIRE(monitor.Generation() == 2);
}
