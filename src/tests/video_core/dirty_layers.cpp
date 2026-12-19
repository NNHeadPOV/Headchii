// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <initializer_list>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/dirty_layers.h"

namespace {

std::vector<u64> Bitmap(u32 num_layers, std::initializer_list<u32> layers) {
    std::vector<u64> bitmap((num_layers + 63) / 64);
    for (const u32 layer : layers) {
        bitmap[layer / 64] |= u64{1} << (layer % 64);
    }
    return bitmap;
}

// TextureCache::UploadWrittenLayers' steps over a bitmap and a CPU-modified flag: take the
// bitmap out, list its layers, and upload them through `upload` unless they are none or all.
// `upload` stands for UploadLayers, whose reads of guest memory can reach MarkLayersWritten on the
// same image (see SetLayer below).
template <typename Upload>
bool UploadWritten(std::vector<u64>& bitmap, bool& cpu_modified, u32 num_layers, Upload&& upload) {
    VideoCommon::TakenDirtyLayers written{bitmap, [&] { return cpu_modified && bitmap.empty(); }};
    const std::vector<u32> layers = VideoCommon::DirtyLayerList(written.Words(), num_layers);
    if (layers.empty() || layers.size() == num_layers) {
        return false;
    }
    upload(std::span<const u32>{layers});
    return true;
}

// TextureCache::MarkLayersWritten for one layer.
void SetLayer(std::vector<u64>& bitmap, bool& cpu_modified, u32 num_layers, u32 layer) {
    if (cpu_modified && bitmap.empty()) {
        return;
    }
    if (!cpu_modified) {
        cpu_modified = true;
        bitmap.assign((num_layers + 63) / 64, 0);
    }
    bitmap[layer / 64] |= u64{1} << (layer % 64);
}

} // Anonymous namespace

TEST_CASE("Dirty layers: a subset is uploaded and the bitmap taken", "[texture_cache]") {
    auto bitmap = Bitmap(70, {1, 3, 65});
    bool cpu_modified = false;
    std::vector<u32> uploaded;
    CHECK(UploadWritten(bitmap, cpu_modified, 70, [&](std::span<const u32> layers) {
        uploaded.assign(layers.begin(), layers.end());
    }));
    CHECK(uploaded == std::vector<u32>{1, 3, 65});
    CHECK(bitmap.empty());
}

TEST_CASE("Dirty layers: none or all of them leave the upload to the whole image",
          "[texture_cache]") {
    for (const bool all : {false, true}) {
        auto bitmap = all ? Bitmap(3, {0, 1, 2}) : Bitmap(3, {});
        bool cpu_modified = false;
        bool called = false;
        CHECK_FALSE(
            UploadWritten(bitmap, cpu_modified, 3, [&](std::span<const u32>) { called = true; }));
        CHECK_FALSE(called);
        CHECK(bitmap.empty());
    }
}

TEST_CASE("Dirty layers: a write during a successful upload stays for the next refresh",
          "[texture_cache]") {
    auto bitmap = Bitmap(8, {2, 5});
    bool cpu_modified = false;
    CHECK(UploadWritten(bitmap, cpu_modified, 8,
                        [&](std::span<const u32>) { SetLayer(bitmap, cpu_modified, 8, 6); }));
    // Only the layer written during the upload is left, with the image CPU modified.
    CHECK(cpu_modified);
    CHECK(bitmap == Bitmap(8, {6}));
}

TEST_CASE("Dirty layers: an upload that fails keeps its layers for the retry", "[texture_cache]") {
    SECTION("No write during the upload") {
        auto bitmap = Bitmap(8, {2, 5});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                      [](std::span<const u32>) { throw std::bad_alloc{}; }),
                        std::bad_alloc);
        CHECK(bitmap == Bitmap(8, {2, 5}));
        // RefreshContents marks the image CPU modified again: the retry uploads exactly those.
        cpu_modified = true;
        std::vector<u32> uploaded;
        CHECK(UploadWritten(bitmap, cpu_modified, 8, [&](std::span<const u32> layers) {
            uploaded.assign(layers.begin(), layers.end());
        }));
        CHECK(uploaded == std::vector<u32>{2, 5});
    }
    SECTION("A layer written during the upload is kept too") {
        auto bitmap = Bitmap(8, {2, 5});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                      [&](std::span<const u32>) {
                                          SetLayer(bitmap, cpu_modified, 8, 6);
                                          throw std::bad_alloc{};
                                      }),
                        std::bad_alloc);
        CHECK(bitmap == Bitmap(8, {2, 5, 6}));
    }
    SECTION("The whole image marked dirty during the upload stays whole") {
        auto bitmap = Bitmap(8, {2, 5});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                      [&](std::span<const u32>) {
                                          cpu_modified = true;
                                          bitmap.clear(); // all of it, as a full write marks it
                                          throw std::bad_alloc{};
                                      }),
                        std::bad_alloc);
        CHECK(bitmap.empty());
    }
}

TEST_CASE("Dirty layers: any exception gives the layers back, not only bad_alloc",
          "[texture_cache]") {
    // RefreshContents marks the image CPU modified again for every exception it sees leave
    // UploadWrittenLayers, so the restored bits are never left without the flag.
    auto bitmap = Bitmap(8, {1, 4});
    bool cpu_modified = false;
    CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                  [](std::span<const u32>) { throw std::runtime_error{"lost"}; }),
                    std::runtime_error);
    CHECK(bitmap == Bitmap(8, {1, 4}));
}

TEST_CASE("Dirty layers: a bitmap shorter than the layers", "[texture_cache]") {
    // One word for an image of 70 layers: layers past it read as clean, nothing past it is read.
    std::vector<u64> bitmap{u64{1} << 3};
    bool cpu_modified = false;
    std::vector<u32> uploaded;
    CHECK(UploadWritten(bitmap, cpu_modified, 70, [&](std::span<const u32> layers) {
        uploaded.assign(layers.begin(), layers.end());
    }));
    CHECK(uploaded == std::vector<u32>{3});
    // Merging back a longer bitmap into a shorter one keeps every word.
    std::vector<u64> into{1};
    std::vector<u64> words{2, 4};
    VideoCommon::MergeDirtyLayers(into, words);
    CHECK(into == std::vector<u64>{3, 4});
}

TEST_CASE("Dirty layers: a refused upload restores only outstanding layers", "[texture_cache]") {
    auto bitmap = Bitmap(130, {1, 64});
    bool cpu_modified = false;
    VideoCommon::TakenDirtyLayers written{bitmap, [&] { return cpu_modified && bitmap.empty(); }};
    REQUIRE(VideoCommon::DirtyLayerList(written.Words(), 130) == std::vector<u32>{1, 64});

    SECTION("A newer write at the other end of the array survives") {
        SetLayer(bitmap, cpu_modified, 130, 129);
        written.Restore();
        CHECK(bitmap == Bitmap(130, {1, 64, 129}));
    }
    SECTION("A full write takes precedence over the old subset") {
        cpu_modified = true;
        bitmap.clear();
        written.Restore();
        CHECK(bitmap.empty());
    }
    SECTION("A refusal without a new write retains the old subset") {
        written.Restore();
        CHECK(bitmap == Bitmap(130, {1, 64}));
    }
}
