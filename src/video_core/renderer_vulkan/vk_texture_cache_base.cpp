// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/texture_cache/texture_cache.h"

// Last: on Linux it brings in X11, which defines Success and breaks the headers above.
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace VideoCommon {
template class VideoCommon::TextureCache<Vulkan::TextureCacheParams>;
}
