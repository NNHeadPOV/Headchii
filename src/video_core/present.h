// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>

#include "common/settings.h"

/// The picture shown in the window is bigger than the window (a 1440p or 4K picture on a 1080p
/// screen, 8K on a 4K one): set by the display layer each frame, read by the Auto filter.
inline std::atomic<bool> g_present_picture_bigger{false};

/// Auto: Area when the picture is bigger than the window (an exact average of every pixel a screen
/// pixel covers: no shimmer), FSR 1 with its sharpening otherwise (owner 2026-11-21, v6.5: FSR 1 is
/// also the default filter; ScaleForce before). FSR 1 is an upscaler, which skips pixels when
/// shrinking, so Auto keeps Area for a picture bigger than the window.
///
/// HEADCHI_FSR_SHRINK (boot): 1 = the FSR 1 and FSR 1 Soft choices take Area for such a picture too,
/// 0 or unset = as before. The idea is Lichii's (#3985 by Zortos).
static inline bool TakesAreaWhenBigger(Settings::ScalingFilter filter, bool fsr_too) {
    return filter == Settings::ScalingFilter::Auto ||
           (fsr_too && (filter == Settings::ScalingFilter::Fsr ||
                        filter == Settings::ScalingFilter::Fsr3));
}

static inline Settings::ScalingFilter ResolveScalingFilter(Settings::ScalingFilter filter,
                                                           bool bigger, bool fsr_too) {
    if (bigger && TakesAreaWhenBigger(filter, fsr_too)) {
        return Settings::ScalingFilter::Area;
    }
    return filter == Settings::ScalingFilter::Auto ? Settings::ScalingFilter::Fsr : filter;
}

static inline bool FsrShrinkSwitch() {
    static const bool on = [] {
        const char* const value = std::getenv("HEADCHI_FSR_SHRINK");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

static inline Settings::ScalingFilter ResolveScalingFilter(Settings::ScalingFilter filter) {
    return ResolveScalingFilter(filter, g_present_picture_bigger.load(std::memory_order_relaxed),
                                FsrShrinkSwitch());
}

static inline Settings::ScalingFilter GetScalingFilter() {
    return ResolveScalingFilter(Settings::values.scaling_filter.GetValue());
}

static inline Settings::AntiAliasing GetAntiAliasing() {
    return Settings::values.anti_aliasing.GetValue();
}

static inline Settings::ScalingFilter GetScalingFilterForAppletCapture() {
    return Settings::ScalingFilter::Bilinear;
}

static inline Settings::AntiAliasing GetAntiAliasingForAppletCapture() {
    return Settings::AntiAliasing::None;
}

struct PresentFilters {
    Settings::ScalingFilter (*get_scaling_filter)();
    Settings::AntiAliasing (*get_anti_aliasing)();
};

constexpr PresentFilters PresentFiltersForDisplay{
    .get_scaling_filter = &GetScalingFilter,
    .get_anti_aliasing = &GetAntiAliasing,
};

constexpr PresentFilters PresentFiltersForAppletCapture{
    .get_scaling_filter = &GetScalingFilterForAppletCapture,
    .get_anti_aliasing = &GetAntiAliasingForAppletCapture,
};
