// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace ff4 {
class Session;
}

namespace Vulkan {

class Device;
class MemoryAllocator;
class Scheduler;

class Lsfg4FrameGen {
public:
    Lsfg4FrameGen(const Device& device, MemoryAllocator& allocator, VkExtent2D extent,
                  VkFormat format, f32 flow_scale, u32 multiplier);
    ~Lsfg4FrameGen();

    Lsfg4FrameGen(const Lsfg4FrameGen&) = delete;
    Lsfg4FrameGen& operator=(const Lsfg4FrameGen&) = delete;

    /// Consume every real frame, including intervals when the pacer skips interpolation.
    void Process(Scheduler& scheduler, VkImage source, u64 count, bool generate);

    /// Copy a zero-based intermediate frame before the next Process on the same queue.
    void Generate(Scheduler& scheduler, VkImage destination, size_t generation);

private:
    VkExtent2D extent;
    bool swap_channels;
    vk::Image input;
    std::vector<vk::Image> outputs;
    // The session borrows the images and must be destroyed before them.
    std::unique_ptr<ff4::Session> session;
};

} // namespace Vulkan
