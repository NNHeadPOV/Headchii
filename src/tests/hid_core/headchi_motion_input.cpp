// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <numbers>

#include <catch2/catch_test_macros.hpp>

#include "hid_core/frontend/motion_input.h"

namespace {
/// A controller that is held still. For 0.3 s a swing pulls the measured gravity 35 degrees away.
/// Returns how far the orientation went from the true one, in degrees, over five seconds.
float FurthestAfterSwing(u64 samples_per_second) {
    constexpr float Radians = std::numbers::pi_v<float> / 180.0f;
    Core::HID::MotionInput motion;
    float furthest = 0.0f;
    for (u64 sample = 0; sample < samples_per_second * 5; ++sample) {
        const bool swing = sample * 10 < samples_per_second * 3;
        const float tilt = swing ? 35.0f * Radians : 0.0f;
        motion.SetAcceleration(Common::Vec<f32, 3>{std::sin(tilt), 0.0f, -std::cos(tilt)});
        motion.SetGyroscope(Common::Vec<f32, 3>{0.0f, 0.0f, 0.0f});
        motion.UpdateOrientation(1'000'000 / samples_per_second);
        const auto quat = motion.GetQuaternion();
        const float half = std::asin((std::min)(std::hypot(quat[0], quat[1]), 1.0f));
        furthest = (std::max)(furthest, 2.0f * half / Radians);
    }
    return furthest;
}
} // namespace

TEST_CASE("The orientation does not keep swinging after a fast movement", "[hid][motion]") {
    // With the errors summed up per sample it went 9.5 degrees off at 250 samples a second and
    // 20.2 at 1000 (the port in Python that this test was planned with). Without: 2.9 at both.
    const float slow = FurthestAfterSwing(250);
    const float fast = FurthestAfterSwing(1000);
    CHECK(slow < 4.0f);
    CHECK(fast < 4.0f);
    CHECK(std::abs(slow - fast) < 0.5f);
}
