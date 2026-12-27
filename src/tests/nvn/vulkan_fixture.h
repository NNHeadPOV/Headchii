// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>

#include "tests/video_core/vulkan_test_device.h"

namespace NvnTest {

struct HeadlessVulkan : VideoCore::Tests::VulkanTestDevice {
    std::mutex submit_mutex;
};

} // namespace NvnTest
