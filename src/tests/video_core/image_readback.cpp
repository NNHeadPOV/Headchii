// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/texture_cache/pending_download.h"

using VideoCommon::GuestHasLastWrite;
using VideoCommon::IsOlderReadback;
using VideoCommon::NoteReadback;

namespace {

/// The ticks of ImageBase the rules read.
struct Image {
    u64 modification_tick = 0;
    u64 readback_tick = 0;
    u64 load_tick = 0;
};

} // namespace

TEST_CASE("Image read-back: the last write's copy makes guest memory current",
          "[video_core][image_readback]") {
    Image image{};
    CHECK_FALSE(GuestHasLastWrite(image)); // never written, never copied
    image.modification_tick = 5;
    CHECK_FALSE(GuestHasLastWrite(image));
    NoteReadback(image, 5, false);
    CHECK(GuestHasLastWrite(image));
    image.modification_tick = 6; // the GPU writes it again
    CHECK_FALSE(GuestHasLastWrite(image));
}

TEST_CASE("Image read-back: a copy older than the last write does not count",
          "[video_core][image_readback]") {
    Image image{.modification_tick = 7};
    NoteReadback(image, 5, false);
    CHECK_FALSE(GuestHasLastWrite(image));
    CHECK(image.readback_tick == 0);
}

TEST_CASE("Image read-back: a copy that lands after a CPU write does not count",
          "[video_core][image_readback]") {
    Image dirty{.modification_tick = 5};
    NoteReadback(dirty, 5, true);
    CHECK_FALSE(GuestHasLastWrite(dirty));
    // Written by the CPU after the copy was recorded and uploaded before it landed.
    Image uploaded{.modification_tick = 5, .load_tick = 5};
    NoteReadback(uploaded, 5, false);
    CHECK_FALSE(GuestHasLastWrite(uploaded));
}

TEST_CASE("Image read-back: a queued copy does not land over a newer one",
          "[video_core][image_readback]") {
    Image image{.modification_tick = 5};
    CHECK_FALSE(IsOlderReadback(image, 5)); // queued at 5, nothing copied yet: it lands
    image.modification_tick = 6;
    image.readback_tick = 6; // a read copied 6 back first (DownloadMemory)
    CHECK(IsOlderReadback(image, 5));
    CHECK(IsOlderReadback(image, 6));
    CHECK_FALSE(IsOlderReadback(image, 7));
    CHECK_FALSE(IsOlderReadback(image, 0)); // an image without a recorded write always lands
}
