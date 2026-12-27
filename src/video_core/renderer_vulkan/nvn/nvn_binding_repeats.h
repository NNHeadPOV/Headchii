// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <vector>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw_plan.h"

namespace Vulkan::Nvn {

class BindingRepeats {
public:
    static constexpr u32 SAMPLE_EVERY = 64;

    struct Result {
        u64 checked{};
        u64 repeated{};
    };

    void NextDraw() noexcept {
        draw = (draw + 1) % SAMPLE_EVERY;
    }

    void Keep(const DrawPlan& plan) {
        if (draw != SAMPLE_EVERY - 1) {
            return;
        }
        ranges.clear();
        images.clear();
        for (const DrawPlan::RangeUse& use : plan.ranges) {
            ranges.push_back({use.pool, use.offset, use.size, use.write, use.shadowable});
        }
        for (const DrawPlan::ImageUse& use : plan.images) {
            images.push_back({use.storage, use.layout, use.view_format, use.write});
        }
        kept = true;
    }

    void EndPass() noexcept {
        kept = false;
    }

    [[nodiscard]] Result Compare(const DrawPlan& plan) {
        if (draw != 0 || !kept) {
            return {};
        }
        kept = false;
        Result result;
        for (const DrawPlan::RangeUse& use : plan.ranges) {
            ++result.checked;
            result.repeated += std::ranges::find(
                ranges, Range{use.pool, use.offset, use.size, use.write, use.shadowable}) != ranges.end();
        }
        for (const DrawPlan::ImageUse& use : plan.images) {
            ++result.checked;
            result.repeated += std::ranges::find(
                images, Image{use.storage, use.layout, use.view_format, use.write}) != images.end();
        }
        return result;
    }

private:
    struct Range {
        const Pool* pool;
        u64 offset;
        u64 size;
        bool write;
        bool shadowable;
        bool operator==(const Range&) const = default;
    };
    struct Image {
        const Storage* storage;
        VkImageLayout layout;
        VkFormat format;
        bool write;
        bool operator==(const Image&) const = default;
    };

    std::vector<Range> ranges;
    std::vector<Image> images;
    u32 draw{};
    bool kept{};
};

}
