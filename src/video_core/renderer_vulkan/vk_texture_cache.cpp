// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <limits>
#include <array>
#include <atomic>
#include <cstdlib>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <memory>
#include <new>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <bit>
#include <new>
#include <iterator>
#include <numeric>
#include "common/alignment.h"
#include "common/bit_util.h"
#include "common/div_ceil.h"
#include "common/nx2_timeline.h"
#include "common/literals.h"
#include "common/memory_detect.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "shader_recompiler/byte_addressed_image.h"
#include "shader_recompiler/exception.h"

#include "video_core/fsr.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/memory_stage_link.h"
#include "video_core/nx2.h"
#include "video_core/nx2_debug_control.h"
#include "video_core/nx2_profile.h"
#include "video_core/small_card.h"
#include "video_core/render_trace.h"
#include "video_core/gpu_logging/gpu_logging.h"

#include "video_core/engines/fermi_2d.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/framebuffer_limits.h"
#include "video_core/renderer_vulkan/headchi_astc_batches.h"
#include "video_core/renderer_vulkan/headchi_bc1_storage.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_ocarina_camera_motion.h"
#include "video_core/renderer_vulkan/vk_fsr4_upscaler.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/headchi_reinterpret_size.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/astc_on_card.h"
#include "video_core/texture_cache/formatter.h"
#include "video_core/texture_cache/headchi_bc7.h"
#include "video_core/texture_cache/samples_helper.h"
#include "video_core/texture_cache/util.h"
#include "video_core/dlss_contract.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"
#include "video_core/vulkan_common/vulkan_device.h"
#ifdef EGLANTINE_STREAMLINE
#include "video_core/vulkan_common/streamline.h"
#endif
#include "video_core/vulkan_common/unbacked_fallback.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "video_core/textures/decoders.h"
#include "video_core/textures/workers.h"

namespace Vulkan {

using Tegra::Engines::Fermi2D;
using Tegra::Texture::SwizzleSource;
using Tegra::Texture::TextureMipmapFilter;
using VideoCommon::BufferImageCopy;
using VideoCommon::ImageFlagBits;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCommon::SubresourceRange;
using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::HasAlpha;
using VideoCore::Surface::IsPixelFormatASTC;
using VideoCore::Surface::IsPixelFormatInteger;
using VideoCore::Surface::IsPixelFormatSRGB;
using VideoCore::Surface::SurfaceType;

namespace {
constexpr bool ENABLE_MSAA_TILER_RESOLVE = true;
constexpr bool ENABLE_MSAA_RESOLVE_CONSUME = true;
// EDEN_NX2_MSAA_DISCARD=0: MSAA render passes keep their samples (STORE_OP_STORE) even when they
// begin with a clear. A discarding pass that something ends early (a copy needs the render pass
// closed) loses the samples drawn so far, and its resumed half loads garbage.
bool MsaaDiscardEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_MSAA_DISCARD");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

[[nodiscard]] constexpr bool NeedsExplicitBorderColorFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
        return true;
    default:
        return false;
    }
}

constexpr VkBorderColor ConvertBorderColor(const std::array<float, 4>& color) {
    if (color == std::array<float, 4>{0, 0, 0, 0}) {
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    } else if (color == std::array<float, 4>{0, 0, 0, 1}) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    } else if (color == std::array<float, 4>{1, 1, 1, 1}) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    }
    if (color[0] + color[1] + color[2] > 1.35f) {
        // If color elements are brighter than roughly 0.5 average, use white border
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    } else if (color[3] > 0.5f) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    } else {
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
}

[[nodiscard]] VkImageType ConvertImageType(const ImageType type) {
    switch (type) {
    case ImageType::e1D:
        return VK_IMAGE_TYPE_1D;
    case ImageType::e2D:
    case ImageType::Linear:
        return VK_IMAGE_TYPE_2D;
    case ImageType::e3D:
        return VK_IMAGE_TYPE_3D;
    case ImageType::Buffer:
        break;
    }
    ASSERT_MSG(false, "Invalid image type={}", type);
    return {};
}

[[nodiscard]] VkSampleCountFlagBits ConvertSampleCount(u32 num_samples) {
    switch (num_samples) {
    case 1:
        return VK_SAMPLE_COUNT_1_BIT;
    case 2:
        return VK_SAMPLE_COUNT_2_BIT;
    case 4:
        return VK_SAMPLE_COUNT_4_BIT;
    case 8:
        return VK_SAMPLE_COUNT_8_BIT;
    case 16:
        return VK_SAMPLE_COUNT_16_BIT;
    default:
        ASSERT_MSG(false, "Invalid number of samples={}", num_samples);
        return VK_SAMPLE_COUNT_1_BIT;
    }
}

[[nodiscard]] VkImageUsageFlags ImageUsageFlags(const MaxwellToVK::FormatInfo& info,
                                                PixelFormat format, bool allow_storage = true) {
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT;
    if (info.attachable) {
        switch (VideoCore::Surface::GetFormatType(format)) {
        case VideoCore::Surface::SurfaceType::ColorTexture:
            usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            break;
        case VideoCore::Surface::SurfaceType::Depth:
        case VideoCore::Surface::SurfaceType::Stencil:
        case VideoCore::Surface::SurfaceType::DepthStencil:
            usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            break;
        default:
            ASSERT_MSG(false, "Invalid surface type");
            break;
        }
    }
    if (info.storage && allow_storage) {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    return usage;
}

// An ASTC 2D array whose RGBA8 decode exceeds 1 GiB (title 1's 8192x8192x68 terrain textures).
// These stay on the GPU decoder as RGBA8 with trimmed levels (TrimmedHostInfo) even when other
// ASTC images are re-compressed to BC1/BC3 on the CPU: re-compressing them would not fit either.
[[nodiscard]] bool IsHugeAstcArray(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported() ||
        info.type != ImageType::e2D || info.size.depth != 1) {
        return false;
    }
    u64 bytes = 0;
    for (s32 level = 0; level < info.resources.levels; ++level) {
        bytes += u64{(std::max)(info.size.width >> level, 1U)} *
                 (std::max)(info.size.height >> level, 1U) * 4;
    }
    return bytes * info.resources.layers > (u64{1} << 30);
}

// Whether a block-compressed copy of `info` has a mip level whose size in 4x4 blocks is not its
// level 0 block count shifted down (341 texels: 86 blocks at level 0, 85 texels = 22 blocks at
// level 2, not 86 >> 2 = 21). On AMD (RX 6600 XT, Windows driver) the BC1/BC3 copies of such
// images show dark lines along the seams of distant terrain in title 1; RGBA8 copies don't.
[[nodiscard]] bool HasUnevenBlockMips(const ImageInfo& info) {
    const u32 blocks_x = Common::DivCeil(info.size.width, 4U);
    const u32 blocks_y = Common::DivCeil(info.size.height, 4U);
    for (s32 level = 1; level < info.resources.levels; ++level) {
        const u32 level_x = Common::DivCeil((std::max)(info.size.width >> level, 1U), 4U);
        const u32 level_y = Common::DivCeil((std::max)(info.size.height >> level, 1U), 4U);
        if (level_x != (std::max)(blocks_x >> level, 1U) ||
            level_y != (std::max)(blocks_y >> level, 1U)) {
            return true;
        }
    }
    return false;
}

// ASTC that would be re-compressed to BC1/BC3 but has uneven block mips (HasUnevenBlockMips) on
// an AMD driver, which samples those wrong: kept as the GPU decoder's RGBA8 instead, like huge
// arrays.
[[nodiscard]] bool IsUnevenMipRgba8Astc(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported() ||
        info.type != ImageType::e2D || info.size.depth != 1 || info.resources.levels <= 1 ||
        Settings::values.accelerate_astc.GetValue() != Settings::AstcDecodeMode::Gpu ||
        Settings::GetAstcRecompression() == Settings::AstcRecompression::Uncompressed) {
        return false;
    }
    const VkDriverIdKHR id = device.GetDriverID();
    if (id != VK_DRIVER_ID_AMD_PROPRIETARY && id != VK_DRIVER_ID_AMD_OPEN_SOURCE &&
        id != VK_DRIVER_ID_MESA_RADV) {
        return false;
    }
    return HasUnevenBlockMips(info) && !IsHugeAstcArray(device, info);
}

// HEADCHI_BC7: the list's BC7 entry is in effect (Settings::AllowAstcBc7 at boot).
[[nodiscard]] bool Bc7On() {
    return Settings::GetAstcRecompression() == Settings::AstcRecompression::Bc7;
}

// HEADCHI_BC7: an ASTC picture that stays RGBA8 with BC7 on (HeadchiBc7::Keep: small, two-channel
// data, not a plain 2D picture). It takes the route it takes with Uncompressed: the same host
// format, views, usage and decode. Huge arrays and uneven mips keep their own rules above.
[[nodiscard]] bool IsBc7KeptRgba8Astc(const Device& device, const ImageInfo& info) {
    return Bc7On() && IsPixelFormatASTC(info.format) && !device.IsOptimalAstcSupported() &&
           !IsHugeAstcArray(device, info) && !IsUnevenMipRgba8Astc(device, info) &&
           VideoCommon::HeadchiBc7::KeepOf(info) != VideoCommon::HeadchiBc7::Keep::No;
}

// HEADCHI_BC7: why an ASTC picture is not BC7 with BC7 on, for the counts.
[[nodiscard]] VideoCommon::HeadchiBc7::Keep Bc7KeepReason(const Device& device,
                                                          const ImageInfo& info) {
    using VideoCommon::HeadchiBc7::Keep;
    if (IsHugeAstcArray(device, info)) {
        return Keep::Huge;
    }
    if (IsUnevenMipRgba8Astc(device, info)) {
        return Keep::Uneven;
    }
    return VideoCommon::HeadchiBc7::KeepOf(info);
}

// A large image over Switch 2 sparse blocks nobody has written (title 1's terrain layer pools, 2.9
// GB of R8/RG16/R16 that stay empty in the attract demo) is all zeros: it gets no device memory
// until a write makes the texture cache replace it.
[[nodiscard]] bool IsUnwrittenSparse(const Device& device, const ImageInfo& info, GPUVAddr gpu_addr) {
    if (!device.CanUseUnbackedSparseImages()) {
        return false;
    }
    constexpr u32 MinSize = 32U << 20;
    const u32 size = VideoCommon::CalculateGuestSizeInBytes(info);
    return size >= MinSize && info.type != ImageType::e1D && info.type != ImageType::Buffer &&
           info.type != ImageType::Linear && Tegra::Nx2SparseUnwritten(gpu_addr, size);
}

// A large color array in a Switch 2 sparse region (title 1's terrain arrays: 13-26% of their
// blocks written) gets memory by layer, as its layers are written: unbacked at first, then
// Image::BindLayers. Only formats uploaded layer by layer: huge ASTC arrays (GPU decode) and
// formats the host samples as they are.
[[nodiscard]] bool UsesSparseLayers(const Device& device, const ImageInfo& info, GPUVAddr gpu_addr) {
    if (!device.CanUseUnbackedSparseImages() || !device.IsSparseResidencyImage2DSupported() ||
        info.type != ImageType::e2D ||
        info.resources.layers <= 1 || info.num_samples != 1 ||
        VideoCore::Surface::GetFormatType(info.format) != VideoCore::Surface::SurfaceType::ColorTexture) {
        return false;
    }
    const bool layer_uploads =
        IsHugeAstcArray(device, info) ||
        (!IsPixelFormatASTC(info.format) &&
         (!IsPixelFormatBCn(info.format) || device.IsOptimalBcnSupported()));
    const u32 size = VideoCommon::CalculateGuestSizeInBytes(info);
    return layer_uploads && size >= (32U << 20) && Tegra::Nx2InSparseRegion(gpu_addr, size);
}

// How SparseTiles images leave the blocks without data: unbound (reads give zero), or all bound to
// one zeroed block where the driver can't sample unbound memory (AMD) but lets blocks share
// memory. EDEN_NX2_SPARSE_ALIASED=1 takes the shared block wherever it is supported, =0 never.
enum class SparseTilesMode {
    None,
    Unbound,
    Aliased,
};

[[nodiscard]] SparseTilesMode SparseTilesModeOf(const Device& device) {
    static const char force_aliased = [] {
        const char* value = std::getenv("EDEN_NX2_SPARSE_ALIASED");
        return value == nullptr ? '\0' : value[0];
    }();
    if (!device.IsSparseResidencyImage2DSupported()) {
        return SparseTilesMode::None;
    }
    const bool aliased = device.IsSparseResidencyAliasedSupported() && force_aliased != '0';
    if (aliased && force_aliased == '1') {
        return SparseTilesMode::Aliased;
    }
    if (device.CanUseUnbackedSparseImages()) {
        return SparseTilesMode::Unbound;
    }
    return aliased ? SparseTilesMode::Aliased : SparseTilesMode::None;
}

// A large single 2D image in a Switch 2 sparse region (title 1's world-sized R8/RG16/R16 masks,
// 170-341 MB, of which the game maps a few MiB) gets memory by sparse block where the guest memory
// under it can hold data: unbacked at first, then Image::BindTiles. Formats of one texel per
// block that the host samples as they are.
[[nodiscard]] bool UsesSparseTiles(const Device& device, const ImageInfo& info, GPUVAddr gpu_addr) {
    if (SparseTilesModeOf(device) == SparseTilesMode::None || info.type != ImageType::e2D || info.resources.layers != 1 || info.num_samples != 1 ||
        info.size.depth != 1 || info.block.width != 0 ||
        VideoCore::Surface::DefaultBlockWidth(info.format) != 1 ||
        VideoCore::Surface::DefaultBlockHeight(info.format) != 1 ||
        VideoCore::Surface::GetFormatType(info.format) != VideoCore::Surface::SurfaceType::ColorTexture) {
        return false;
    }
    const u32 size = VideoCommon::CalculateGuestSizeInBytes(info);
    return size >= (32U << 20) && Tegra::Nx2InSparseRegion(gpu_addr, size);
}

// Vulkan's standard sparse block shape for single-sampled 2D images (64 KiB blocks), in texel
// blocks, for a texel block of `block_bytes`. Only valid when the device reports
// residencyStandard2DBlockShape.
[[nodiscard]] bool StandardSparseBlockShape(const Device& device, u64 block_bytes,
                                            VkExtent3D& shape) {
    if (!device.GetPhysical().GetProperties().sparseProperties.residencyStandard2DBlockShape) {
        return false;
    }
    switch (block_bytes) {
    case 1:
        shape = {256, 256, 1};
        return true;
    case 2:
        shape = {256, 128, 1};
        return true;
    case 4:
        shape = {128, 128, 1};
        return true;
    case 8:
        shape = {128, 64, 1};
        return true;
    case 16:
        shape = {64, 64, 1};
        return true;
    default:
        return false;
    }
}

// The most device memory one SparseLayers image binds: 768 MiB, 384 MiB on GPUs with less than
// 7 GiB (title 1's BC6H arrays are 85 MB a layer).
[[nodiscard]] VkDeviceSize SparseLayersCap(const Device& device) {
    return device.GetDeviceLocalMemory() < (u64{7} << 30) ? (VkDeviceSize{384} << 20)
                                                           : (VkDeviceSize{768} << 20);
}

// The host format of a huge ASTC array or of ASTC with uneven block mips: the GPU decoder's RGBA8
// (sRGB kept for sampling).
[[nodiscard]] std::optional<VkFormat> HugeAstcHostFormat(const Device& device, const ImageInfo& info) {
    if (!IsHugeAstcArray(device, info) && !IsUnevenMipRgba8Astc(device, info)) {
        return std::nullopt;
    }
    return VideoCore::Surface::IsPixelFormatSRGB(info.format) ? VK_FORMAT_A8B8G8R8_SRGB_PACK32
                                                              : VK_FORMAT_A8B8G8R8_UNORM_PACK32;
}

constexpr std::array<VkFormat, 2> HugeAstcViewFormats{VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                                       VK_FORMAT_A8B8G8R8_SRGB_PACK32};

// Opaque ASTC (ImageInfo::astc_opaque) re-compressed to BC1 instead of BC3.
[[nodiscard]] bool IsOpaqueBc1Astc(const Device& device, const ImageInfo& info) {
    return info.astc_opaque && IsPixelFormatASTC(info.format) && !IsHugeAstcArray(device, info) &&
           !IsUnevenMipRgba8Astc(device, info);
}

constexpr std::array<VkFormat, 2> OpaqueAstcViewFormats{VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                                         VK_FORMAT_BC1_RGBA_SRGB_BLOCK};

[[nodiscard]] std::optional<VkFormat> AstcHostFormat(const Device& device, const ImageInfo& info) {
    if (IsBc7KeptRgba8Astc(device, info)) {
        // What MakeImageCreateInfo gets for it with Uncompressed: UNORM, sRGB through the views.
        return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    }
    if (IsOpaqueBc1Astc(device, info)) {
        return VideoCore::Surface::IsPixelFormatSRGB(info.format) ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK
                                                                  : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    }
    return HugeAstcHostFormat(device, info);
}

// HEADCHI_BC7: the RGBA8 format of a picture that stays RGBA8; nothing for any other picture
// (and so nothing changes for it).
[[nodiscard]] std::optional<VkFormat> AstcHostFormatIfBc7Kept(const Device& device,
                                                              const ImageInfo& info) {
    if (!IsBc7KeptRgba8Astc(device, info)) {
        return std::nullopt;
    }
    return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
}

// ASTC that the GPU decodes and re-compresses to BC1/BC3 itself (TranscodeAstcToBcn): no CPU
// decode, so streamed textures are ready the frame they are first used instead of seconds later.
[[nodiscard]] bool WillUseGpuBcnTranscode(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported() ||
        IsHugeAstcArray(device, info) || IsUnevenMipRgba8Astc(device, info) ||
        IsBc7KeptRgba8Astc(device, info) || info.type != ImageType::e2D ||
        info.size.depth != 1) {
        return false;
    }
    return Settings::values.accelerate_astc.GetValue() == Settings::AstcDecodeMode::Gpu &&
           Settings::GetAstcRecompression() != Settings::AstcRecompression::Uncompressed;
}

[[nodiscard]] bool WillUseAcceleratedAstcDecode(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported()) {
        return false;
    }
    if (IsHugeAstcArray(device, info) || IsUnevenMipRgba8Astc(device, info)) {
        return true;
    }
    if (Settings::values.accelerate_astc.GetValue() != Settings::AstcDecodeMode::Gpu) {
        return false;
    }
    if (IsBc7KeptRgba8Astc(device, info)) {
        return info.size.depth == 1; // as with Uncompressed, below
    }
    return Settings::GetAstcRecompression() == Settings::AstcRecompression::Uncompressed &&
           info.size.depth == 1;
}

// The most a trimmed ASTC array keeps on the host: 512 MiB, 256 MiB on GPUs with less than 7 GiB
// (title 1's two terrain arrays took 724 MiB of a 6 GB card next to ~1.2 GB of other sparse terrain
// textures). EDEN_NX2_ASTC_ARRAY_MIB=<MiB> sets it.
[[nodiscard]] u64 TrimmedAstcArrayLimit(const Device& device) {
    static const u64 forced = [] {
        const char* value = std::getenv("EDEN_NX2_ASTC_ARRAY_MIB");
        return value != nullptr ? std::strtoull(value, nullptr, 10) << 20 : 0ULL;
    }();
    if (forced != 0) {
        return forced;
    }
    return device.GetDeviceLocalMemory() < (u64{7} << 30) ? (u64{256} << 20) : (u64{512} << 20);
}

// The host shape of an image whose decoded copy would not fit in VRAM: a GPU-decoded ASTC array
// over 1 GiB as RGBA8 (title 1's 8192x8192x68 ASTC 8x8 virtual textures are 24 GB each) keeps only
// its mip levels from `level_offset` on, so host mip 0 is guest mip `level_offset`. Normalized
// coordinates and derivative LOD still address it correctly; explicit LODs sample one level lower.
[[nodiscard]] ImageInfo TrimmedHostInfo(const Device& device, const ImageInfo& info, u32& level_offset) {
    level_offset = 0;
    if (!WillUseAcceleratedAstcDecode(device, info) || info.type != ImageType::e2D) {
        return info;
    }
    const auto decoded_bytes = [&](u32 skip) {
        u64 bytes = 0;
        for (s32 level = static_cast<s32>(skip); level < info.resources.levels; ++level) {
            bytes += u64{(std::max)(info.size.width >> level, 1U)} *
                     (std::max)(info.size.height >> level, 1U) * 4;
        }
        return bytes * info.resources.layers;
    };
    if (decoded_bytes(0) <= (u64{1} << 30)) {
        return info;
    }
    const u64 limit = TrimmedAstcArrayLimit(device);
    while (level_offset + 1 < static_cast<u32>(info.resources.levels) &&
           decoded_bytes(level_offset) > limit) {
        ++level_offset;
    }
    ImageInfo host = info;
    host.size.width = (std::max)(info.size.width >> level_offset, 1U);
    host.size.height = (std::max)(info.size.height >> level_offset, 1U);
    host.resources.levels -= static_cast<s32>(level_offset);
    LOG_WARNING(Render_Vulkan, "{}x{}x{} ASTC image would be {} MiB decoded; keeping mip levels {}+ ({}x{})",
                info.size.width, info.size.height, info.resources.layers, decoded_bytes(0) >> 20,
                level_offset, host.size.width, host.size.height);
    return host;
}

[[nodiscard]] bool IsCubeCompatible(const Device& device, const ImageInfo& info) {
    return info.type == ImageType::e2D && info.resources.layers >= 6 &&
           info.size.width == info.size.height && !device.HasBrokenCubeImageCompatibility();
}

[[nodiscard]] VkImageCreateInfo MakeImageCreateInfo(const Device& device, const ImageInfo& info,
                                                    std::optional<VkFormat> format_override = {}) {
    auto format_info =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, info.format);
    if (format_override) {
        format_info.format = *format_override;
        format_info.attachable = false;
        format_info.storage =
            HeadchiBc1Storage::Needed(*format_override, HeadchiBc1Storage::LeaveOut());
    }
    VkImageCreateFlags flags{};
    if (IsCubeCompatible(device, info)) {
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    if (info.type == ImageType::e3D) {
        flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    }
    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
    const bool allow_storage =
        info.num_samples == 1 || device.IsStorageImageMultisampleSupported();
    return VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = flags,
        .imageType = ConvertImageType(info.type),
        .format = format_info.format,
        .extent{
            .width = info.size.width >> samples_x,
            .height = info.size.height >> samples_y,
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<u32>(info.resources.levels),
        .arrayLayers = static_cast<u32>(info.resources.layers),
        .samples = ConvertSampleCount(info.num_samples),
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = ImageUsageFlags(format_info, info.format, allow_storage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
}

[[nodiscard]] VkImageCreateInfo MakeMsaaScratchImageCreateInfo(const Device& device,
                                                               const ImageInfo& info,
                                                               VkImageUsageFlags usage) {
    ImageInfo temp_info = info;
    temp_info.num_samples = 1;
    VkImageCreateInfo image_ci = MakeImageCreateInfo(device, temp_info);
    image_ci.format =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, info.format).format;
    image_ci.usage = usage;
    return image_ci;
}

[[nodiscard]] vk::Image MakeImage(const Device& device, const MemoryAllocator& allocator,
                                  const ImageInfo& info, std::span<const VkFormat> view_formats,
                                  std::optional<VkFormat> format_override = {},
                                  bool unbacked = false, bool aliased = false,
                                  bool may_fail = false, TextureCacheRuntime* pool = nullptr,
                                  ImagePoolKey* pool_key = nullptr, bool* pooled = nullptr,
                                  ViewOnce::KeptViews<vk::ImageView>* kept_views = nullptr) {
    if (info.type == ImageType::Buffer) {
        return vk::Image{};
    }
    VkImageCreateInfo image_ci = MakeImageCreateInfo(device, info, format_override);
    const VkImageFormatListCreateInfo image_format_list = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .pNext = nullptr,
        .viewFormatCount = static_cast<u32>(view_formats.size()),
        .pViewFormats = view_formats.data(),
    };
    if (view_formats.size() > 1) {
        image_ci.flags |=
            VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

        const bool has_storage_compatible_view =
            std::any_of(view_formats.begin(), view_formats.end(), [&device](VkFormat view_format) {
                return device.IsFormatSupported(view_format, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                                                FormatType::Optimal);
            });
        if (has_storage_compatible_view) {
            image_ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }

        if (device.IsKhrImageFormatListSupported()) {
            image_ci.pNext = &image_format_list;
        }
    }
    /// HEADCHI_TARGET_STOCK or HEADCHI_TARGET_LEARN had no picture ready.
    TextureCacheRuntime* stock = nullptr;
    // EXP42: single-level, single-layer render targets can come from (and go back to) the pool.
    constexpr VkImageUsageFlags attachment_usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (pool_key != nullptr && !unbacked && image_ci.imageType == VK_IMAGE_TYPE_2D &&
        image_ci.mipLevels == 1 && image_ci.arrayLayers == 1 &&
        image_ci.samples == VK_SAMPLE_COUNT_1_BIT && (image_ci.usage & attachment_usage) != 0) {
        *pool_key = ImagePoolKey{
            .valid = true,
            .flags = image_ci.flags,
            .type = image_ci.imageType,
            .format = image_ci.format,
            .width = image_ci.extent.width,
            .height = image_ci.extent.height,
            .depth = image_ci.extent.depth,
            .levels = image_ci.mipLevels,
            .layers = image_ci.arrayLayers,
            .samples = image_ci.samples,
            .tiling = image_ci.tiling,
            .usage = image_ci.usage,
            .view_formats = view_formats.data(),
            .view_format_count = view_formats.size(),
        };
        if (pool != nullptr) {
            if (vk::Image image = pool->TakePooledImage(*pool_key, kept_views)) {
                if (pooled != nullptr) {
                    *pooled = true;
                }
                return image;
            }
            if (TargetStock::Mode() != 0 || TargetLearn::Value() != 0) [[unlikely]] {
                // As new as one made below: `pooled` stays false.
                if (vk::Image image = pool->TakeStockedImage(*pool_key, image_ci, kept_views)) {
                    return image;
                }
                stock = pool;
            }
        }
    }
    // EDEN_NX2_GPU_PROFILE: the create (vkCreateImage, VMA allocate and bind) as its own zone.
    VideoCommon::Nx2Profile::Scope create_scope{VideoCommon::Nx2Profile::Zone::ImageCreate};
    if (unbacked) {
        if (vk::Image image = allocator.CreateUnbackedImage(image_ci, aliased)) {
            return image;
        }
    }
    if (stock != nullptr) [[unlikely]] {
        const auto start = std::chrono::steady_clock::now();
        vk::Image image =
            may_fail ? allocator.TryCreateImage(image_ci) : allocator.CreateImage(image_ci);
        stock->NoteStockMiss(*pool_key, image, SpentViews::NsSince(start));
        return image;
    }
    return may_fail ? allocator.TryCreateImage(image_ci) : allocator.CreateImage(image_ci);
}

[[nodiscard]] vk::ImageView MakeStorageView(const vk::Device& device, u32 level, VkImage image,
                                            VkFormat format, u32 base_layer = 0,
                                            u32 layer_count = VK_REMAINING_ARRAY_LAYERS) {
    static constexpr VkImageViewUsageCreateInfo storage_image_view_usage_create_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = nullptr,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
    };
    return device.CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &storage_image_view_usage_create_info,
        .flags = 0,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
        .format = format,
        .components{
            .r = VK_COMPONENT_SWIZZLE_IDENTITY,
            .g = VK_COMPONENT_SWIZZLE_IDENTITY,
            .b = VK_COMPONENT_SWIZZLE_IDENTITY,
            .a = VK_COMPONENT_SWIZZLE_IDENTITY,
        },
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = level,
            .levelCount = 1,
            .baseArrayLayer = base_layer,
            .layerCount = layer_count,
        },
    });
}

[[nodiscard]] VkImageAspectFlags ImageAspectMask(PixelFormat format) {
    switch (VideoCore::Surface::GetFormatType(format)) {
    case VideoCore::Surface::SurfaceType::ColorTexture:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    case VideoCore::Surface::SurfaceType::Depth:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VideoCore::Surface::SurfaceType::Stencil:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VideoCore::Surface::SurfaceType::DepthStencil:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        ASSERT_MSG(false, "Invalid surface type");
        return VkImageAspectFlags{};
    }
}

[[nodiscard]] bool IsLdrAstcFormat(VkFormat format) {
    return format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}

[[nodiscard]] VkImageAspectFlags ImageViewAspectMask(const VideoCommon::ImageViewInfo& info) {
    if (info.IsRenderTarget()) {
        return ImageAspectMask(info.format);
    }
    bool any_r =
        std::ranges::any_of(info.Swizzle(), [](SwizzleSource s) { return s == SwizzleSource::R; });
    switch (info.format) {
    case PixelFormat::D24_UNORM_S8_UINT:
    case PixelFormat::D32_FLOAT_S8_UINT:
        // R = depth, G = stencil
        return any_r ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    case PixelFormat::S8_UINT_D24_UNORM:
        // R = stencil, G = depth
        return any_r ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    case PixelFormat::D16_UNORM:
    case PixelFormat::D32_FLOAT:
    case PixelFormat::X8_D24_UNORM:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case PixelFormat::S8_UINT:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

[[nodiscard]] VkComponentSwizzle ComponentSwizzle(SwizzleSource swizzle) {
    switch (swizzle) {
    case SwizzleSource::Zero:
        return VK_COMPONENT_SWIZZLE_ZERO;
    case SwizzleSource::R:
        return VK_COMPONENT_SWIZZLE_R;
    case SwizzleSource::G:
        return VK_COMPONENT_SWIZZLE_G;
    case SwizzleSource::B:
        return VK_COMPONENT_SWIZZLE_B;
    case SwizzleSource::A:
        return VK_COMPONENT_SWIZZLE_A;
    case SwizzleSource::OneFloat:
    case SwizzleSource::OneInt:
        return VK_COMPONENT_SWIZZLE_ONE;
    }
    ASSERT_MSG(false, "Invalid swizzle={}", swizzle);
    return VK_COMPONENT_SWIZZLE_ZERO;
}

void SanitizeDepthStencilSwizzle(std::array<SwizzleSource, 4>& swizzle,
                                 bool supports_depth_stencil_swizzle_one) {
    if (supports_depth_stencil_swizzle_one) {
        return;
    }
    std::replace_if(swizzle.begin(), swizzle.end(),
                    [](SwizzleSource value) {
                        return value == SwizzleSource::OneFloat ||
                               value == SwizzleSource::OneInt;
                    },
                    SwizzleSource::Zero);
}

[[nodiscard]] VkImageViewType ImageViewType(Shader::TextureType type) {
    switch (type) {
    case Shader::TextureType::Color1D:
        return VK_IMAGE_VIEW_TYPE_1D;
    case Shader::TextureType::Color2D:
    case Shader::TextureType::Color2DRect:
        return VK_IMAGE_VIEW_TYPE_2D;
    case Shader::TextureType::ColorCube:
        return VK_IMAGE_VIEW_TYPE_CUBE;
    case Shader::TextureType::Color3D:
        return VK_IMAGE_VIEW_TYPE_3D;
    case Shader::TextureType::ColorArray1D:
        return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case Shader::TextureType::ColorArray2D:
        return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case Shader::TextureType::ColorArrayCube:
        return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case Shader::TextureType::Buffer:
        ASSERT_MSG(false, "Texture buffers can't be image views");
        return VK_IMAGE_VIEW_TYPE_1D;
    }
    ASSERT_MSG(false, "Invalid image view type={}", type);
    return VK_IMAGE_VIEW_TYPE_2D;
}

[[nodiscard]] VkImageViewType ImageViewType(VideoCommon::ImageViewType type) {
    switch (type) {
    case VideoCommon::ImageViewType::e1D:
        return VK_IMAGE_VIEW_TYPE_1D;
    case VideoCommon::ImageViewType::e2D:
    case VideoCommon::ImageViewType::Rect:
        return VK_IMAGE_VIEW_TYPE_2D;
    case VideoCommon::ImageViewType::Cube:
        return VK_IMAGE_VIEW_TYPE_CUBE;
    case VideoCommon::ImageViewType::e3D:
        return VK_IMAGE_VIEW_TYPE_3D;
    case VideoCommon::ImageViewType::e1DArray:
        return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case VideoCommon::ImageViewType::e2DArray:
        return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case VideoCommon::ImageViewType::CubeArray:
        return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case VideoCommon::ImageViewType::Buffer:
        ASSERT_MSG(false, "Texture buffers can't be image views");
        return VK_IMAGE_VIEW_TYPE_1D;
    }
    ASSERT_MSG(false, "Invalid image view type={}", type);
    return VK_IMAGE_VIEW_TYPE_2D;
}

[[nodiscard]] VkImageSubresourceLayers MakeImageSubresourceLayers(
    VideoCommon::SubresourceLayers subresource, VkImageAspectFlags aspect_mask) {
    return VkImageSubresourceLayers{
        .aspectMask = aspect_mask,
        .mipLevel = static_cast<u32>(subresource.base_level),
        .baseArrayLayer = static_cast<u32>(subresource.base_layer),
        .layerCount = static_cast<u32>(subresource.num_layers),
    };
}

[[nodiscard]] VkOffset3D MakeOffset3D(VideoCommon::Offset3D offset3d) {
    return VkOffset3D{
        .x = offset3d.x,
        .y = offset3d.y,
        .z = offset3d.z,
    };
}

[[nodiscard]] VkExtent3D MakeExtent3D(VideoCommon::Extent3D extent3d) {
    return VkExtent3D{
        .width = static_cast<u32>(extent3d.width),
        .height = static_cast<u32>(extent3d.height),
        .depth = static_cast<u32>(extent3d.depth),
    };
}

[[nodiscard]] VkImageCopy MakeImageCopy(const VideoCommon::ImageCopy& copy,
                                        VkImageAspectFlags aspect_mask) noexcept {
    return VkImageCopy{
        .srcSubresource = MakeImageSubresourceLayers(copy.src_subresource, aspect_mask),
        .srcOffset = MakeOffset3D(copy.src_offset),
        .dstSubresource = MakeImageSubresourceLayers(copy.dst_subresource, aspect_mask),
        .dstOffset = MakeOffset3D(copy.dst_offset),
        .extent = MakeExtent3D(copy.extent),
    };
}

[[nodiscard]] VkBufferImageCopy MakeBufferImageCopy(const VideoCommon::ImageCopy& copy, bool is_src,
                                                    VkImageAspectFlags aspect_mask) noexcept {
    return VkBufferImageCopy{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = MakeImageSubresourceLayers(
            is_src ? copy.src_subresource : copy.dst_subresource, aspect_mask),
        .imageOffset = MakeOffset3D(is_src ? copy.src_offset : copy.dst_offset),
        .imageExtent = MakeExtent3D(copy.extent),
    };
}

[[maybe_unused]] [[nodiscard]] boost::container::small_vector<VkBufferCopy, 16>
TransformBufferCopies(std::span<const VideoCommon::BufferCopy> copies, size_t buffer_offset) {
    boost::container::small_vector<VkBufferCopy, 16> result(copies.size());
    std::ranges::transform(
        copies, result.begin(), [buffer_offset](const VideoCommon::BufferCopy& copy) {
            return VkBufferCopy{
                .srcOffset = static_cast<VkDeviceSize>(copy.src_offset + buffer_offset),
                .dstOffset = static_cast<VkDeviceSize>(copy.dst_offset),
                .size = static_cast<VkDeviceSize>(copy.size),
            };
        });
    return result;
}

[[nodiscard]] boost::container::small_vector<VkBufferImageCopy, 16> TransformBufferImageCopies(
    std::span<const BufferImageCopy> copies, size_t buffer_offset, VkImageAspectFlags aspect_mask) {
    struct Maker {
        VkBufferImageCopy operator()(const BufferImageCopy& copy) const {
            return VkBufferImageCopy{
                .bufferOffset = copy.buffer_offset + buffer_offset,
                .bufferRowLength = copy.buffer_row_length,
                .bufferImageHeight = copy.buffer_image_height,
                .imageSubresource =
                    {
                        .aspectMask = aspect_mask,
                        .mipLevel = static_cast<u32>(copy.image_subresource.base_level),
                        .baseArrayLayer = static_cast<u32>(copy.image_subresource.base_layer),
                        .layerCount = static_cast<u32>(copy.image_subresource.num_layers),
                    },
                .imageOffset =
                    {
                        .x = copy.image_offset.x,
                        .y = copy.image_offset.y,
                        .z = copy.image_offset.z,
                    },
                .imageExtent =
                    {
                        .width = copy.image_extent.width,
                        .height = copy.image_extent.height,
                        .depth = copy.image_extent.depth,
                    },
            };
        }
        size_t buffer_offset;
        VkImageAspectFlags aspect_mask;
    };
    if (aspect_mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        boost::container::small_vector<VkBufferImageCopy, 16> result(copies.size() * 2);
        std::ranges::transform(copies, result.begin(),
                               Maker{buffer_offset, VK_IMAGE_ASPECT_DEPTH_BIT});
        std::ranges::transform(copies, result.begin() + copies.size(),
                               Maker{buffer_offset, VK_IMAGE_ASPECT_STENCIL_BIT});
        return result;
    } else {
        boost::container::small_vector<VkBufferImageCopy, 16> result(copies.size());
        std::ranges::transform(copies, result.begin(), Maker{buffer_offset, aspect_mask});
        return result;
    }
}

[[nodiscard]] VkImageSubresourceRange MakeSubresourceRange(VkImageAspectFlags aspect_mask,
                                                           const SubresourceRange& range) {
    return VkImageSubresourceRange{
        .aspectMask = aspect_mask,
        .baseMipLevel = static_cast<u32>(range.base.level),
        .levelCount = static_cast<u32>(range.extent.levels),
        .baseArrayLayer = static_cast<u32>(range.base.layer),
        .layerCount = static_cast<u32>(range.extent.layers),
    };
}

// A guest view's levels on a host image that keeps only levels >= host_level_offset.
[[nodiscard]] SubresourceRange HostRange(const Image& image, SubresourceRange range) {
    const s32 skip = static_cast<s32>(image.host_level_offset);
    if (skip == 0) {
        return range;
    }
    const s32 host_levels = image.info.resources.levels - skip;
    const s32 base = std::clamp(range.base.level - skip, 0, host_levels - 1);
    const s32 end = std::clamp(range.base.level + range.extent.levels - skip, base + 1, host_levels);
    range.base.level = base;
    range.extent.levels = end - base;
    return range;
}

[[nodiscard]] VkImageSubresourceRange MakeSubresourceRange(const ImageView* image_view) {
    SubresourceRange range = image_view->range;
    if (True(image_view->flags & VideoCommon::ImageViewFlagBits::Slice)) {
        // Slice image views always affect a single layer, but their subresource range corresponds
        // to the slice. Override the value to affect a single layer.
        range.base.layer = 0;
        range.extent.layers = 1;
    }
    return MakeSubresourceRange(ImageAspectMask(image_view->format), range);
}

[[nodiscard]] VkImageSubresourceLayers MakeSubresourceLayers(const ImageView* image_view) {
    return VkImageSubresourceLayers{
        .aspectMask = ImageAspectMask(image_view->format),
        .mipLevel = static_cast<u32>(image_view->range.base.level),
        .baseArrayLayer = static_cast<u32>(image_view->range.base.layer),
        .layerCount = static_cast<u32>(image_view->range.extent.layers),
    };
}

[[nodiscard]] SwizzleSource ConvertGreenRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::G:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapBlueRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::R:
        return SwizzleSource::B;
    case SwizzleSource::B:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapGreenRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::R:
        return SwizzleSource::G;
    case SwizzleSource::G:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapSpecial(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::A:
        return SwizzleSource::R;
    case SwizzleSource::R:
        return SwizzleSource::A;
    case SwizzleSource::G:
        return SwizzleSource::B;
    case SwizzleSource::B:
        return SwizzleSource::G;
    default:
        return value;
    }
}
struct RangedBarrierRange {
    u32 min_mip = (std::numeric_limits<u32>::max)();
    u32 max_mip = (std::numeric_limits<u32>::min)();
    u32 min_layer = (std::numeric_limits<u32>::max)();
    u32 max_layer = (std::numeric_limits<u32>::min)();

    void AddLayers(const VkImageSubresourceLayers& layers) {
        min_mip = (std::min)(min_mip, layers.mipLevel);
        max_mip = (std::max)(max_mip, layers.mipLevel + 1);
        min_layer = (std::min)(min_layer, layers.baseArrayLayer);
        max_layer = (std::max)(max_layer, layers.baseArrayLayer + layers.layerCount);
    }

    VkImageSubresourceRange SubresourceRange(VkImageAspectFlags aspect_mask) const noexcept {
        return VkImageSubresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = min_mip,
            .levelCount = max_mip - min_mip,
            .baseArrayLayer = min_layer,
            .layerCount = max_layer - min_layer,
        };
    }
};
void CopyBufferToImage(vk::CommandBuffer cmdbuf, VkBuffer src_buffer, VkImage image,
                       VkImageAspectFlags aspect_mask, bool is_initialized,
                       std::span<const VkBufferImageCopy> copies) {
    static constexpr VkAccessFlags WRITE_ACCESS_FLAGS =
        VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    static constexpr VkAccessFlags READ_ACCESS_FLAGS =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

    // A new image is UNDEFINED on every mip and layer. The first copy therefore transitions the
    // whole image: a later partial copy would otherwise name GENERAL on subresources this copy
    // never touched. After that, only the written range needs a barrier.
    VkImageSubresourceRange subresource_range;
    if (is_initialized) {
        RangedBarrierRange range;
        for (const auto& region : copies) {
            range.AddLayers(region.imageSubresource);
        }
        subresource_range = range.SubresourceRange(aspect_mask);
    } else {
        subresource_range = VkImageSubresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
    }

    const VkImageMemoryBarrier read_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = WRITE_ACCESS_FLAGS,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = is_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = subresource_range,
    };

    const VkImageMemoryBarrier write_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = WRITE_ACCESS_FLAGS | READ_ACCESS_FLAGS,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = subresource_range,
    };

    cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, read_barrier);
    cmdbuf.CopyBufferToImage(src_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copies);
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                           vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, write_barrier);
}

[[nodiscard]] VkImageBlit MakeImageBlit(const Region2D& dst_region, const Region2D& src_region,
                                        const VkImageSubresourceLayers& dst_layers,
                                        const VkImageSubresourceLayers& src_layers) {
    return VkImageBlit{
        .srcSubresource = src_layers,
        .srcOffsets =
            {
                {
                    .x = src_region.start.x,
                    .y = src_region.start.y,
                    .z = 0,
                },
                {
                    .x = src_region.end.x,
                    .y = src_region.end.y,
                    .z = 1,
                },
            },
        .dstSubresource = dst_layers,
        .dstOffsets =
            {
                {
                    .x = dst_region.start.x,
                    .y = dst_region.start.y,
                    .z = 0,
                },
                {
                    .x = dst_region.end.x,
                    .y = dst_region.end.y,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] bool HaveSameExtent(const Region2D& dst_region, const Region2D& src_region) {
    return dst_region.end.x - dst_region.start.x == src_region.end.x - src_region.start.x &&
           dst_region.end.y - dst_region.start.y == src_region.end.y - src_region.start.y;
}

[[nodiscard]] VkImageResolve MakeImageResolve(const Region2D& dst_region,
                                              const Region2D& src_region,
                                              const VkImageSubresourceLayers& dst_layers,
                                              const VkImageSubresourceLayers& src_layers) {
    return VkImageResolve{
        .srcSubresource = src_layers,
        .srcOffset =
            {
                .x = src_region.start.x,
                .y = src_region.start.y,
                .z = 0,
            },
        .dstSubresource = dst_layers,
        .dstOffset =
            {
                .x = dst_region.start.x,
                .y = dst_region.start.y,
                .z = 0,
            },
        .extent =
            {
                .width = static_cast<u32>(dst_region.end.x - dst_region.start.x),
                .height = static_cast<u32>(dst_region.end.y - dst_region.start.y),
                .depth = 1,
            },
    };
}

void TryTransformSwizzleIfNeeded(PixelFormat format, std::array<SwizzleSource, 4>& swizzle,
                                 bool emulate_bgr565, bool emulate_a4b4g4r4) {
    switch (format) {
    case PixelFormat::A1B5G5R5_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapBlueRed);
        break;
    case PixelFormat::B5G6R5_UNORM:
        if (emulate_bgr565) {
            std::ranges::transform(swizzle, swizzle.begin(), SwapBlueRed);
        }
        break;
    case PixelFormat::A5B5G5R1_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapSpecial);
        break;
    case PixelFormat::G4R4_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapGreenRed);
        break;
    case PixelFormat::A4B4G4R4_UNORM:
        if (emulate_a4b4g4r4) {
            std::ranges::reverse(swizzle);
        }
        break;
    default:
        break;
    }
}



[[nodiscard]] VkFormat Format(Shader::ImageFormat format) {
    switch (format) {
    case Shader::ImageFormat::Typeless:
        break;
    case Shader::ImageFormat::R8_SINT:
        return VK_FORMAT_R8_SINT;
    case Shader::ImageFormat::R8_UINT:
        return VK_FORMAT_R8_UINT;
    case Shader::ImageFormat::R16_UINT:
        return VK_FORMAT_R16_UINT;
    case Shader::ImageFormat::R16_SINT:
        return VK_FORMAT_R16_SINT;
    case Shader::ImageFormat::R32_UINT:
        return VK_FORMAT_R32_UINT;
    case Shader::ImageFormat::R32G32_UINT:
        return VK_FORMAT_R32G32_UINT;
    case Shader::ImageFormat::R32G32B32A32_UINT:
        return VK_FORMAT_R32G32B32A32_UINT;
    }
    ASSERT_MSG(false, "Invalid image format={}", format);
    return VK_FORMAT_R32_UINT;
}

void BlitScale(Scheduler& scheduler, VkImage src_image, VkImage dst_image, const ImageInfo& info,
               VkImageAspectFlags aspect_mask, const Settings::ResolutionScalingInfo& resolution,
               bool up_scaling = true) {
    const bool is_2d = info.type == ImageType::e2D;
    const auto resources = info.resources;
    const VkExtent2D extent{
        .width = info.size.width,
        .height = info.size.height,
    };
    // Depth and integer formats must use NEAREST filter for blits.
    const bool is_color{aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT};
    const bool is_bilinear{is_color && !IsPixelFormatInteger(info.format)};
    const VkFilter vk_filter = is_bilinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, extent, resources, aspect_mask, resolution, is_2d,
                      vk_filter, up_scaling](vk::CommandBuffer cmdbuf) {
        const u32 scaled_width = resolution.ScaleUp(extent.width);
        const u32 scaled_height = is_2d ? resolution.ScaleUp(extent.height) : extent.height;
        const VkOffset2D src_size{
            .x = static_cast<s32>(up_scaling ? extent.width : scaled_width),
            .y = static_cast<s32>(up_scaling ? extent.height : scaled_height),
        };
        const VkOffset2D dst_size{
            .x = static_cast<s32>(up_scaling ? scaled_width : extent.width),
            .y = static_cast<s32>(up_scaling ? scaled_height : extent.height),
        };
        boost::container::small_vector<VkImageBlit, 4> regions;
        regions.reserve(resources.levels);
        for (s32 level = 0; level < resources.levels; level++) {
            regions.push_back({
                .srcSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<u32>(level),
                    .baseArrayLayer = 0,
                    .layerCount = static_cast<u32>(resources.layers),
                },
                .srcOffsets{
                    {
                        .x = 0,
                        .y = 0,
                        .z = 0,
                    },
                    {
                        .x = (std::max)(1, src_size.x >> level),
                        .y = (std::max)(1, src_size.y >> level),
                        .z = 1,
                    },
                },
                .dstSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<u32>(level),
                    .baseArrayLayer = 0,
                    .layerCount = static_cast<u32>(resources.layers),
                },
                .dstOffsets{
                    {
                        .x = 0,
                        .y = 0,
                        .z = 0,
                    },
                    {
                        .x = (std::max)(1, dst_size.x >> level),
                        .y = (std::max)(1, dst_size.y >> level),
                        .z = 1,
                    },
                },
            });
        }
        const VkImageSubresourceRange subresource_range{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const std::array read_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = subresource_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, // Discard contents
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = subresource_range,
            },
        };
        const std::array write_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = subresource_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = subresource_range,
            },
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, nullptr, nullptr, read_barriers);
        cmdbuf.BlitImage(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, regions, vk_filter);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                       0, nullptr, nullptr, write_barriers);
    });
}

// Uncompressed ASTC needs more video memory than a Switch 2 title leaves under a 12 GiB budget
// (Mario Kart World filled a 16 GB card's 13.5 GB budget; a 12 GB card has ~11.2 GB): there the
// textures went unbacked (garbage) and the game crashed. Use BC3 for this session.
// HEADCHI_ASTC_ON_16GB (boot, default 0; 1 on): Ocarina of Time takes less and keeps them on a
// 16 GB card (AstcOnCard).
void UseBc3ForSwitch2OnSmallCards(const Device& device) {
    using VideoCommon::AstcOnCard::Way;
    if (!Settings::CurrentProgramIsSwitch2() || device.IsOptimalAstcSupported() ||
        Settings::GetAstcRecompression() != Settings::AstcRecompression::Uncompressed) {
        return;
    }
    const u64 budget = device.GetDeviceMemoryBudget();
    const u64 memory = budget != 0 ? budget : device.GetDeviceLocalMemory();
    const u64 card = device.IsIntegrated()
                         ? 0
                         : VideoCore::SmallCard::g_main_heap.load(std::memory_order_relaxed);
    u64 heap{};
    u64 usage{};
    u64 room{};
    device.MainHeapNumbers(heap, usage, room);
    const Way way = VideoCommon::AstcOnCard::Choose(Settings::GetCurrentProgramID(), memory, card,
                                                    room);
    const char* on_16gb = std::getenv("HEADCHI_ASTC_ON_16GB");
    const char* keep = std::getenv("EDEN_NX2_KEEP_ASTC");
    if (way == Way::Keep || (keep != nullptr && keep[0] == '1')) {
        return;
    }
    if (way == Way::KeepOcarina && on_16gb != nullptr && on_16gb[0] == '1') {
        LOG_INFO(Render_Vulkan,
                 "Switch 2 program with a {} MiB video memory budget: ASTC textures stay "
                 "uncompressed for this session (Ocarina of Time on a card with {} MiB)",
                 room >> 20, card >> 20);
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "Switch 2 program with a {} MiB video memory budget: ASTC textures are "
                "re-compressed to BC3 for this session (uncompressed ASTC needs a 20 GiB budget). "
                "Set EDEN_NX2_KEEP_ASTC=1 to keep them uncompressed",
                memory >> 20);
    Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Bc3);
}

// FRITCHII_BC1_KEEPS_ALPHA (boot, default 0; 1 on): BC1 for every ASTC image turns alpha into a
// 1-bit cutout (punch-through, black texels where the alpha holds mask data: dark faces and
// banding in OoT). The BC3 path already sends the images its opaque scan clears to BC1 and keeps
// the others in BC3, so with the switch on the BC1 setting runs that path for this session.
void UseOpaqueScanForBc1(const Device& device) {
    const char* value = std::getenv("FRITCHII_BC1_KEEPS_ALPHA");
    if (value == nullptr || value[0] != '1' || device.IsOptimalAstcSupported() ||
        Settings::GetAstcRecompression() != Settings::AstcRecompression::Bc1) {
        return;
    }
    LOG_INFO(Render_Vulkan, "FRITCHII_BC1_KEEPS_ALPHA: ASTC recompression BC1 runs the BC3 path "
                            "(opaque textures BC1, textures with alpha BC3) for this session");
    Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Bc3);
}

// HEADCHI_BC7 (boot): the list's BC7 entry acts as BC3 (Settings::GetAstcRecompression) unless
// this allows it for the session: the switch is on, ASTC is decoded on the card, and the card
// samples BC formats. Called before anything reads the setting.
void AllowBc7ForSession(const Device& device) {
    Settings::AllowAstcBc7(false);
    if (!Settings::AstcBc7Chosen()) {
        return;
    }
    const int mode = VideoCommon::HeadchiBc7::Mode();
    const char* why = nullptr;
    if (mode == 0) {
        why = "HEADCHI_BC7 is 0";
    } else if (device.IsOptimalAstcSupported()) {
        why = "the card samples ASTC itself";
    } else if (Settings::values.accelerate_astc.GetValue() != Settings::AstcDecodeMode::Gpu) {
        why = "ASTC decoding is not set to GPU";
    } else if (!device.IsOptimalBcnSupported()) {
        why = "the card has no BC formats";
    }
    if (why != nullptr) {
        LOG_WARNING(Render_Vulkan,
                    "ASTC recompression BC7 is not used in this session ({}): ASTC textures are "
                    "handled as with BC3",
                    why);
        return;
    }
    Settings::AllowAstcBc7(true);
    using VideoCommon::HeadchiBc7::AheadNs;
    LOG_INFO(Render_Vulkan,
             "HEADCHI_BC7={}: ASTC textures are decoded and encoded to BC7 on the card, quality {} "
             "for every texture{}; small (a side under {}), {}3D, huge and uneven-mip pictures "
             "stay RGBA8; textures made ahead may encode for {:.2f} ms of card time a frame "
             "(HEADCHI_BC7_AHEAD_MS{})",
             mode, VideoCommon::HeadchiBc7::Quality,
             mode == 2 ? " (the check of value 2 is not in this build: it acts as 1)" : "",
             VideoCommon::HeadchiBc7::SmallSide,
             VideoCommon::HeadchiBc7::TwoChannelThrough() ? "" : "two-channel, ",
             static_cast<double>(AheadNs()) / 1e6, AheadNs() == 0 ? ", no limit" : "");
    if (const u64 cap = VideoCommon::HeadchiBc7::FrameNs(); cap != 0) {
        LOG_INFO(Render_Vulkan,
                 "HEADCHI_BC7_FRAME_MS={:.2f}: a picture whose encode would take the frame over so "
                 "much card time is made RGBA8 and stays so; no cap once a frame has lasted {} ms "
                 "(loading)",
                 static_cast<double>(cap) / 1e6, VideoCommon::HeadchiBc7::LoadingAfterMs);
        LOG_INFO(Render_Vulkan, "BC7 giants (HEADCHI_BC7_GIANTS={}): {}",
                 VideoCommon::HeadchiBc7::Giants() ? 1 : 0,
                 VideoCommon::HeadchiBc7::Giants()
                     ? "BC7 during a loading screen, RGBA8 in play"
                     : "the cap decides, as for every picture");
    }
}

// HEADCHI_IMAGE_WAITS (boot, default 0): 0 = CopyImage keeps its older barrier masks,
// 1 = CopyImage uses the Lichii PR #3783 port (copy-source return visibility, FRAGMENT_SHADER,
// depth EARLY_FRAGMENT_TESTS, split by aspect). The other 10 places in the port stay on.
bool ImageWaitsEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("HEADCHI_IMAGE_WAITS");
        const bool result = value != nullptr && std::atoi(value) != 0;
        LOG_INFO(Render_Vulkan, "HEADCHI_IMAGE_WAITS={}: CopyImage barriers {}", result ? 1 : 0,
                 result ? "cover copy-source return, FRAGMENT_SHADER and depth EARLY_FRAGMENT_TESTS"
                        : "use the older masks (default)");
        return result;
    }();
    return enabled;
}
} // Anonymous namespace

TextureCacheRuntime::TextureCacheRuntime(const Device& device_, Scheduler& scheduler_,
                                         MemoryAllocator& memory_allocator_,
                                         StagingBufferPool& staging_buffer_pool_,
                                         BlitImageHelper& blit_image_helper_,
                                         RenderPassCache& render_pass_cache_,
                                         DescriptorPool& descriptor_pool_,
                                         ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : device{device_}, scheduler{scheduler_}, memory_allocator{memory_allocator_},
      staging_buffer_pool{staging_buffer_pool_}, blit_image_helper{blit_image_helper_},
      render_pass_cache{render_pass_cache_}, descriptor_pool{descriptor_pool_},
      compute_pass_descriptor_queue{compute_pass_descriptor_queue_},
      resolution{Settings::values.resolution_info},
      image_free_queue{device_.IsAllocatorThreadSafe()} {
    max_scaled_extent = (std::min)({device.GetMaxImageDimension2D(),
                                    device.GetMaxFramebufferWidth(),
                                    device.GetMaxFramebufferHeight()});
    // Before anything below reads astc_recompression (passes, view formats).
    AllowBc7ForSession(device);
    UseBc3ForSwitch2OnSmallCards(device);
    UseOpaqueScanForBc1(device);
    static_cast<void>(ImageWaitsEnabled());
    // Huge ASTC arrays always decode on the GPU (IsHugeAstcArray), whatever the decode setting.
    if (Settings::values.accelerate_astc.GetValue() == Settings::AstcDecodeMode::Gpu ||
        !device.IsOptimalAstcSupported()) {
        astc_decoder_pass.emplace(device, scheduler, descriptor_pool, staging_buffer_pool,
                                  compute_pass_descriptor_queue, memory_allocator);
        if (Bc7On()) {
            // HEADCHI_BC7: its own encoder; the BC1/BC3 one is not made.
            bc7_encoder_pass.emplace(device, scheduler, descriptor_pool,
                                     compute_pass_descriptor_queue);
        } else if (Settings::GetAstcRecompression() !=
                   Settings::AstcRecompression::Uncompressed) {
            bc_encoder_pass.emplace(device, scheduler, descriptor_pool,
                                    compute_pass_descriptor_queue);
        }
    }
    if (!device.IsKhrImageFormatListSupported()) {
        return;
    }
    for (size_t index_a = 0; index_a < VideoCore::Surface::MaxPixelFormat; index_a++) {
        const auto image_format = static_cast<PixelFormat>(index_a);
        if (IsPixelFormatASTC(image_format) && !device.IsOptimalAstcSupported() &&
            Settings::GetAstcRecompression() == Settings::AstcRecompression::Uncompressed) {
            view_formats[index_a].push_back(VK_FORMAT_A8B8G8R8_UNORM_PACK32);
        }
        for (size_t index_b = 0; index_b < VideoCore::Surface::MaxPixelFormat; index_b++) {
            const auto view_format = static_cast<PixelFormat>(index_b);
            if (VideoCore::Surface::IsViewCompatible(image_format, view_format, false, true)) {
                const auto view_info =
                    MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, view_format);
                view_formats[index_a].push_back(view_info.format);
            }
        }
        // A transcoded or recompressed image is created without sRGB (MakeImageCreateInfo asks
        // SurfaceFormat with is_srgb=false), while its views keep sRGB. Where the view class has
        // no linear twin (e.g. ASTC 8x6 sRGB recompressed to BC3 on small cards, or ETC2/BC1-3
        // decoded to RGBA8), the list held only the sRGB host format: MakeImage skipped
        // VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT and the image's own sRGB view violated
        // VUID-VkImageViewCreateInfo-image-12397 (formerly 01762). Include the create format too.
        const VkFormat image_vk_format =
            MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, image_format).format;
        if (std::ranges::find(view_formats[index_a], image_vk_format) ==
            view_formats[index_a].end()) {
            view_formats[index_a].push_back(image_vk_format);
        }
    }

    if (Settings::values.gpu_unswizzle_enabled.GetValue()) {
        bl3d_unswizzle_pass.emplace(device, scheduler, descriptor_pool,
                                   staging_buffer_pool, compute_pass_descriptor_queue);
    }
}

void TextureCacheRuntime::Finish() {
    scheduler.Finish();
}

StagingBufferRef TextureCacheRuntime::UploadStagingBuffer(size_t size, bool deferred) {
    return staging_buffer_pool.Request(size, MemoryUsage::Upload, deferred,
                                       VideoCommon::BufferChurnStats::StagingCaller::TextureUpload);
}

StagingBufferRef TextureCacheRuntime::DownloadStagingBuffer(size_t size, bool deferred) {
    return staging_buffer_pool.Request(size, MemoryUsage::Download, deferred,
                                       VideoCommon::BufferChurnStats::StagingCaller::TextureDownload);
}

std::optional<StagingBufferRef> TextureCacheRuntime::CollectorStagingBuffer(size_t size,
                                                                            bool deferred) {
    namespace Card = VideoCore::SmallAmdCard;
    static const Card::Mode mode = Card::ParseMode(std::getenv("HEADCHI_COLLECT_NO_MEMORY"));
    if (!Card::Applies(mode, Card::IsAmdDriver(device.GetDriverID()),
                       VideoCore::SmallCard::g_main_heap.load(std::memory_order_relaxed))) {
        return DownloadStagingBuffer(size, deferred);
    }
    static VideoCommon::CollectorMemory::FailEvery fail{[] {
        const char* const value = std::getenv("HEADCHI_FAIL_COLLECT");
        return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
    }()};
    const char* why = "HEADCHI_FAIL_COLLECT";
    if (!fail.Next()) {
        try {
            return DownloadStagingBuffer(size, deferred);
        } catch (const vk::Exception& exception) {
            if (exception.GetResult() != VK_ERROR_OUT_OF_DEVICE_MEMORY &&
                exception.GetResult() != VK_ERROR_OUT_OF_HOST_MEMORY) {
                throw;
            }
            why = "out of memory";
        }
    }
    // The 1st, 2nd, 4th, 8th...: it can go on for as long as memory is short.
    static std::atomic<u64> count{};
    const u64 n = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) {
        LOG_WARNING(Render_Vulkan,
                    "No {} byte buffer to copy a collected image back ({}); it stays for a later "
                    "pass, {} so far",
                    size, why, n);
    }
    return std::nullopt;
}

void TextureCacheRuntime::FreeDeferredStagingBuffer(StagingBufferRef& ref) {
    staging_buffer_pool.FreeDeferred(ref);
}

bool TextureCacheRuntime::ShouldReinterpret(Image& dst, Image& src) {
    if (VideoCore::Surface::GetFormatType(dst.info.format) ==
            VideoCore::Surface::SurfaceType::DepthStencil &&
        !device.IsExtShaderStencilExportSupported()) {
        return true;
    }

    if (VideoCore::Surface::GetFormatType(src.info.format) ==
            VideoCore::Surface::SurfaceType::DepthStencil &&
        !device.IsExtShaderStencilExportSupported()) {
        return true;
    }

    if (dst.info.format == PixelFormat::D32_FLOAT_S8_UINT ||
        src.info.format == PixelFormat::D32_FLOAT_S8_UINT) {
        return true;
    }
    return false;
}

VkBuffer TextureCacheRuntime::GetTemporaryBuffer(size_t needed_size) {
    const auto level = (8 * sizeof(size_t)) - std::countl_zero(needed_size - 1ULL);
    if (buffers[level]) {
        return *buffers[level];
    }
    const auto new_size = Common::NextPow2(needed_size);
    static constexpr VkBufferUsageFlags flags =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    const VkBufferCreateInfo temp_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = new_size,
        .usage = flags,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    buffers[level] = memory_allocator.CreateBuffer(temp_ci, MemoryUsage::DeviceLocal);
    return *buffers[level];
}

VkImageView TextureCacheRuntime::GetOrCreateResolveShadow(VkImage msaa_image, VkFormat format,
                                                          VkExtent2D extent, u32 layers,
                                                          VkImageAspectFlags aspect_mask) {
    ResolveShadow& shadow = resolve_shadows[msaa_image];
    if (shadow.image && shadow.format == format && shadow.extent.width == extent.width &&
        shadow.extent.height == extent.height && shadow.layers == layers &&
        shadow.aspect_mask == aspect_mask) {
        return *shadow.view;
    }
    VkImageUsageFlags shadow_usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if ((aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
        shadow_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    } else {
        shadow_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if (shadow.image) {
        pending_resolve_shadows.emplace_back(scheduler.CurrentTick(), std::move(shadow));
    }
    shadow.image = memory_allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {extent.width, extent.height, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = shadow_usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    shadow.view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *shadow.image,
        .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .components{},
        .subresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = layers,
        },
    });
    shadow.format = format;
    shadow.extent = extent;
    shadow.layers = layers;
    shadow.aspect_mask = aspect_mask;
    shadow.up_to_date = false;
    return *shadow.view;
}

const TextureCacheRuntime::ResolveShadow* TextureCacheRuntime::GetValidResolveShadow(
    VkImage msaa_image) const {
    const auto it = resolve_shadows.find(msaa_image);
    if (it == resolve_shadows.end() || !it->second.up_to_date || !it->second.image) {
        return nullptr;
    }
    return &it->second;
}

void TextureCacheRuntime::MarkResolveShadowUpToDate(VkImage msaa_image) {
    const auto it = resolve_shadows.find(msaa_image);
    if (it != resolve_shadows.end()) {
        it->second.up_to_date = true;
    }
}

void TextureCacheRuntime::InvalidateResolveShadow(VkImage msaa_image) {
    const auto it = resolve_shadows.find(msaa_image);
    if (it != resolve_shadows.end()) {
        it->second.up_to_date = false;
    }
}

void TextureCacheRuntime::EraseResolveShadow(VkImage msaa_image) {
    const auto it = resolve_shadows.find(msaa_image);
    if (it == resolve_shadows.end()) {
        return;
    }
    if (it->second.image) {
        pending_resolve_shadows.emplace_back(scheduler.CurrentTick(), std::move(it->second));
    }
    resolve_shadows.erase(it);
}

void TextureCacheRuntime::BarrierFeedbackLoop() {
    scheduler.RequestOutsideRenderPassNoWrites();
}

ByteAddressedShadow TextureCacheRuntime::CreateByteAddressedShadow(const ImageView& view) {
    const auto* image{view.BackingImage()};
    const auto extent{PackedByteAddressedExtent(view.size.width, view.size.height)};
    if (!image || !extent || view.format != PixelFormat::R16_FLOAT ||
        (view.type != VideoCommon::ImageViewType::e2D &&
         view.type != VideoCommon::ImageViewType::Rect) ||
        view.Samples() != VK_SAMPLE_COUNT_1_BIT || view.range.base.level != 0 ||
        view.range.base.layer != 0 || view.range.extent.layers != 1 ||
        view.range.extent.levels != 1 || view.size.depth != 1 || view.IsRescaled() ||
        image->info.is_sparse || image->info.type != ImageType::e2D ||
        True(image->flags & (ImageFlagBits::SparseLayers | ImageFlagBits::SparseTiles)) ||
        image->info.resources.levels != 1 ||
        image->info.resources.layers != 1 || image->info.size != view.size ||
        image->info.format != PixelFormat::R16_FLOAT ||
        view.ImageHandle() != image->Handle() ||
        (image->UsageFlags() & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) !=
            (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !device.IsFormatSupported(VK_FORMAT_R16_SFLOAT,
                                  VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
                                  FormatType::Optimal) ||
        !device.IsFormatSupported(VK_FORMAT_R32_UINT,
                                  VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
                                  FormatType::Optimal)) {
        throw Shader::RuntimeError("Unsupported packed R16 byte-addressed image binding");
    }
    PendingByteAddressedShadow pending{
        .tick = (std::numeric_limits<u64>::max)(),
        .image = memory_allocator.CreateImage(VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R32_UINT,
            .extent = {extent->width, extent->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        }),
        .view = {},
        .bridge = memory_allocator.CreateBuffer(VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = u64{view.size.width} * view.size.height * 2,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        }, MemoryUsage::DeviceLocal),
    };
    pending.view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = *pending.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R32_UINT,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    });
    const ByteAddressedShadow result{
        .original = image->Handle(),
        .packed = *pending.image,
        .view = *pending.view,
        .bridge = *pending.bridge,
        .extent = *extent,
    };
    pending_byte_addressed_shadows.push_back(std::move(pending));
    return result;
}

void TextureCacheRuntime::RetireByteAddressedShadow(const ByteAddressedShadow& shadow) {
    for (auto& pending : pending_byte_addressed_shadows) {
        if (*pending.image == shadow.packed) {
            pending.tick = scheduler.CurrentTick();
            return;
        }
    }
}

void TextureCacheRuntime::CopyByteAddressedShadow(vk::CommandBuffer cmdbuf,
                                                 const ByteAddressedShadow& shadow, bool unpack) {
    const VkImage src{unpack ? shadow.packed : shadow.original};
    const VkImage dst{unpack ? shadow.original : shadow.packed};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const std::array pre{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src,
            .subresourceRange = range,
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = unpack ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : 0U,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = unpack ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst,
            .subresourceRange = range,
        },
    };
    const VkBufferMemoryBarrier bridge_reuse{
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = unpack ? VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT : 0U,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = shadow.bridge,
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, {}, bridge_reuse, pre);
    const VkBufferImageCopy src_copy{
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {shadow.extent.width * (unpack ? 1U : 2U), shadow.extent.height, 1},
    };
    const VkBufferImageCopy dst_copy{
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {shadow.extent.width * (unpack ? 2U : 1U), shadow.extent.height, 1},
    };
    cmdbuf.CopyImageToBuffer(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shadow.bridge, src_copy);
    const VkMemoryBarrier bridge_barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, bridge_barrier);
    cmdbuf.CopyBufferToImage(shadow.bridge, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_copy);
    const std::array post{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src,
            .subresourceRange = range,
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst,
            .subresourceRange = range,
        },
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           0, {}, {}, post);
}

void TextureCacheRuntime::ReinterpretImage(Image& dst, Image& src,
                                           std::span<const VideoCommon::ImageCopy> copies) {
    if (ENABLE_MSAA_RESOLVE_CONSUME) {
        InvalidateResolveShadow(dst.Handle());
    }
    boost::container::small_vector<VkBufferImageCopy, 16> vk_in_copies(copies.size());
    boost::container::small_vector<VkBufferImageCopy, 16> vk_out_copies(copies.size());
    const VkImageAspectFlags src_aspect_mask = src.AspectMask();
    const VkImageAspectFlags dst_aspect_mask = dst.AspectMask();
    // A VkBufferImageCopy region may name only one aspect (VUID-VkBufferImageCopy-aspectMask-09103).
    // Combined depth-stencil images were copied with DEPTH|STENCIL in a single region, which is
    // undefined behaviour and loses the device on NVIDIA (no VK_EXT_shader_stencil_export, so every
    // colour <-> depth-stencil alias lands here). Reinterpret through the depth aspect only.
    const auto copy_aspect = [](VkImageAspectFlags mask) {
        return mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                   ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT}
                   : mask;
    };
    const VkImageAspectFlags src_copy_aspect = copy_aspect(src_aspect_mask);
    const VkImageAspectFlags dst_copy_aspect = copy_aspect(dst_aspect_mask);

    const auto bpp_in = BytesPerBlock(src.info.format) / DefaultBlockWidth(src.info.format);
    const auto bpp_out = BytesPerBlock(dst.info.format) / DefaultBlockWidth(dst.info.format);
    std::ranges::transform(copies, vk_in_copies.begin(),
                           [src_copy_aspect, bpp_in, bpp_out](const auto& copy) {
                               auto copy2 = copy;
                               copy2.src_offset.x = (bpp_out * copy.src_offset.x) / bpp_in;
                               copy2.extent.width = (bpp_out * copy.extent.width) / bpp_in;
                               return MakeBufferImageCopy(copy2, true, src_copy_aspect);
                           });
    std::ranges::transform(copies, vk_out_copies.begin(), [dst_copy_aspect](const auto& copy) {
        return MakeBufferImageCopy(copy, false, dst_copy_aspect);
    });
    const size_t total_size = ReinterpretBufferSize(copies, BytesPerBlock(dst.info.format));
    const VkBuffer copy_buffer = GetTemporaryBuffer(total_size);
    const VkImage dst_image = dst.Handle();
    const VkImage src_image = src.Handle();
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, copy_buffer, src_aspect_mask, dst_aspect_mask,
                      vk_in_copies, vk_out_copies](vk::CommandBuffer cmdbuf) {
        RangedBarrierRange dst_range;
        RangedBarrierRange src_range;
        for (const VkBufferImageCopy& copy : vk_in_copies) {
            src_range.AddLayers(copy.imageSubresource);
        }
        for (const VkBufferImageCopy& copy : vk_out_copies) {
            dst_range.AddLayers(copy.imageSubresource);
        }
        static constexpr VkMemoryBarrier READ_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        };
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        const std::array pre_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(src_aspect_mask),
            },
        };
        // Port of Lichii PR #3783 (danieljesus, commits e22f4d3d, f0d0ea76): make src's return to
        // GENERAL visible to its next use (matching dst's post_barriers).
        const std::array middle_in_barrier{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(src_aspect_mask),
            },
        };
        const std::array middle_out_barrier{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(dst_aspect_mask),
            },
        };
        const std::array post_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(dst_aspect_mask),
            },
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, {}, {}, pre_barriers);

        cmdbuf.CopyImageToBuffer(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy_buffer,
                                 vk_in_copies);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, WRITE_BARRIER,
                               nullptr, middle_in_barrier);

        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, READ_BARRIER, {}, middle_out_barrier);
        // middle_out_barrier moved dst to TRANSFER_DST_OPTIMAL; naming GENERAL here mismatched the
        // actual layout (VUID-vkCmdCopyBufferToImage-dstImageLayout-00180).
        cmdbuf.CopyBufferToImage(copy_buffer, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 vk_out_copies);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, {}, {},
                               post_barriers);
    });
}

bool TextureCacheRuntime::WantsTemporalUpscaleDepth() const {
    // FSR 3.1 replaces DLSS; the temporal stand-in only runs when FSR cannot (no depth, a device
    // without the formats, a failed start). EDEN_NX2_DLSS_REPLACEMENT=standin forces
    // the stand-in for A/B runs.
    static const bool force_standin = [] {
        const char* const value = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
        return value && std::string_view{value} == "standin";
    }();
    if (force_standin) {
        return false;
    }
#ifdef EGLANTINE_STREAMLINE
    if (Streamline::IsDlssAvailable() && !dlss_unsupported) {
        return true;
    }
#endif
    return !fsr3_unsupported;
}

bool TextureCacheRuntime::UsesNvidiaDlss() const {
#ifdef EGLANTINE_STREAMLINE
    static const bool force_fsr = [] {
        const char* const value = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
        return value && std::string_view{value} == "fsr";
    }();
    return !force_fsr && !dlss_unsupported && Streamline::IsDlssAvailable();
#else
    return false;
#endif
}

std::optional<VideoCore::GameDlssProbe> TextureCacheRuntime::ProbeGameDlssOutput(
    ImageView& input, ImageView& output) {
    if (!dlss_network_probe) {
        dlss_network_probe = std::make_unique<DlssNetworkProbe>(
            device, scheduler, descriptor_pool, compute_pass_descriptor_queue, memory_allocator);
    }
    return dlss_network_probe->Probe(input.Handle(Shader::TextureType::Color2D),
                                     output.Handle(Shader::TextureType::Color2D));
}

bool TextureCacheRuntime::UpscaleWithFsr3(Framebuffer* dst_framebuffer, ImageView& input_color,
                                          ImageView& motion_vectors, ImageView& depth,
                                          std::array<u32, 2> render_size,
                                          std::array<f32, 2> jitter,
                                          std::array<f32, 2> motion_scale) {
    if (!WantsTemporalUpscaleDepth()) {
        return false;
    }
    const VkExtent2D extent = dst_framebuffer->RenderArea();
    // A gap in the evaluations (a menu, a movie, a load) starts the history again.
    const auto now = std::chrono::steady_clock::now();
    const f32 frame_time_ms =
        fsr3_last_evaluation
            ? std::chrono::duration<f32, std::milli>(now - *fsr3_last_evaluation).count()
            : 1000.0f / 30.0f;
    const bool reset = !fsr3_last_evaluation || frame_time_ms > 250.0f;
    fsr3_last_evaluation = now;
#ifdef EGLANTINE_STREAMLINE
    if (UpscaleWithDlss(dst_framebuffer, input_color, motion_vectors, depth, render_size, jitter,
                        motion_scale, reset)) {
        return true;
    }
#endif
    if (fsr3_unsupported) {
        return false;
    }
    if (!fsr3_upscaler) {
        if (!Fsr3Upscaler::IsSupported(device)) {
            LOG_WARNING(Render_Vulkan, "FSR 3.1 needs formats or features this device lacks; "
                                       "using the temporal stand-in");
            fsr3_unsupported = true;
            return false;
        }
        try {
            fsr3_upscaler = std::make_unique<Fsr3Upscaler>(device, scheduler, memory_allocator,
                                                           staging_buffer_pool, descriptor_pool,
                                                           compute_pass_descriptor_queue);
        } catch (const vk::Exception& exception) {
            LOG_ERROR(Render_Vulkan, "FSR 3.1 failed to start ({}); using the temporal stand-in",
                      exception.what());
            fsr3_unsupported = true;
            return false;
        }
    }
    // FSR's own RCAS, set by the sharpness slider: FSR takes 0-1 for 2 to 0 stops, and the slider
    // stores stops x 100, so this is the percentage the slider shows; 0% (stored 200) is off.
    // EDEN_NX2_TEMPORAL_SHARPEN=<stops>|off overrides the slider.
    static const char* const sharpen_override = std::getenv("EDEN_NX2_TEMPORAL_SHARPEN");
    const int slider = Settings::values.fsr_sharpening_slider.GetValue();
    bool sharpen = slider < 200;
    f32 stops = static_cast<f32>(slider) / 100.0f;
    if (sharpen_override) {
        sharpen = std::string_view{sharpen_override} != "off";
        stops = static_cast<f32>(std::strtod(sharpen_override, nullptr));
    }
    try {
        fsr3_upscaler->Upscale({
            .color = input_color.Handle(Shader::TextureType::Color2D),
            .depth = depth.DepthView(),
            .motion_vectors = motion_vectors.Handle(Shader::TextureType::Color2D),
            .render_size = {render_size[0], render_size[1]},
            .upscale_size = extent,
            .jitter = jitter,
            .motion_vector_scale = {motion_scale[0] * static_cast<f32>(render_size[0]),
                                    motion_scale[1] * static_cast<f32>(render_size[1])},
            .frame_time_ms = frame_time_ms,
            .reset = reset,
            .sharpen = sharpen,
            .sharpness = FSR::RcasSharpnessFromStops(stops),
        });
    } catch (const vk::Exception& exception) {
        LOG_ERROR(Render_Vulkan, "FSR 3.1 evaluation unavailable ({}); using the temporal stand-in",
                  exception.what());
        fsr3_unsupported = true;
        return false;
    }
    DrawUpscaledOutput(dst_framebuffer, fsr3_upscaler->OutputView(), fsr3_upscaler->OutputImage(),
                       fsr3_upscaler->PointSampler());
    static bool logged{};
    if (!logged) {
        logged = true;
        LOG_INFO(Render_Vulkan, "DLSS replaced by FSR 3.1: {}x{} -> {}x{}", render_size[0],
                 render_size[1], extent.width, extent.height);
    }
    return true;
}

void TextureCacheRuntime::DrawUpscaledOutput(Framebuffer* dst_framebuffer, VkImageView view,
                                             VkImage output, VkSampler sampler) {
    // Draw the result into the DLSS output, which keeps its own format; the blit leaves the
    // upscaler's output image in SHADER_READ_ONLY_OPTIMAL, so return it to GENERAL for the next
    // frame.
    const VkExtent2D extent = dst_framebuffer->RenderArea();
    const Region2D region{
        .start = {0, 0},
        .end = {static_cast<s32>(extent.width), static_cast<s32>(extent.height)},
    };
    blit_image_helper.BlitColor(dst_framebuffer, view, output, sampler, region, region,
                                {extent.width, extent.height, 1});
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([output](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = output,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
    });
}

#ifdef EGLANTINE_STREAMLINE
bool TextureCacheRuntime::UpscaleWithDlss(Framebuffer* dst_framebuffer, ImageView& input_color,
                                          ImageView& motion_vectors, ImageView& depth,
                                          std::array<u32, 2> render_size,
                                          std::array<f32, 2> jitter,
                                          std::array<f32, 2> motion_scale, bool reset) {
    // EDEN_NX2_DLSS_REPLACEMENT=fsr keeps FSR 3.1 for A/B runs.
    static const bool force_fsr = [] {
        const char* const value = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
        return value && std::string_view{value} == "fsr";
    }();
    if (force_fsr || dlss_unsupported) {
        return false;
    }
    if (!dlss_upscaler) {
        // Off in the settings, or Streamline didn't start: it has said why.
        if (!Streamline::IsDlssAvailable()) {
            dlss_unsupported = true;
            return false;
        }
        try {
            dlss_upscaler =
                std::make_unique<StreamlineDlssUpscaler>(device, scheduler, memory_allocator);
        } catch (const vk::Exception& exception) {
            LOG_WARNING(Render_Vulkan, "NVIDIA DLSS unavailable ({}); using FSR 3.1",
                        exception.what());
            dlss_unsupported = true;
            return false;
        }
    }
    const auto image = [&](ImageView& view, VkImageView handle, VkImageAspectFlags aspect) {
        return StreamlineDlssUpscaler::Image{
            .view = handle,
            .image = view.ImageHandle(),
            .format = MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, view.format)
                          .format,
            .range{
                .aspectMask = aspect,
                .baseMipLevel = static_cast<u32>(view.range.base.level),
                .levelCount = 1,
                .baseArrayLayer = static_cast<u32>(view.range.base.layer),
                .layerCount = 1,
            },
            .barrier_aspect = ImageAspectMask(view.format),
        };
    };
    const bool native_resolution =
        Settings::GetNvidiaDlssRuntimeSettings().quality == Settings::NvidiaDlssQuality::Native;
    const VkExtent2D extent = native_resolution ? VkExtent2D{render_size[0], render_size[1]}
                                                : dst_framebuffer->RenderArea();
    bool upscaled{};
    try {
        upscaled = dlss_upscaler->Upscale({
            .color = image(input_color, input_color.Handle(Shader::TextureType::Color2D),
                           VK_IMAGE_ASPECT_COLOR_BIT),
            .depth = image(depth, depth.DepthView(), VK_IMAGE_ASPECT_DEPTH_BIT),
            .motion_vectors = image(motion_vectors,
                                    motion_vectors.Handle(Shader::TextureType::Color2D),
                                    VK_IMAGE_ASPECT_COLOR_BIT),
            .render_size = {render_size[0], render_size[1]},
            .upscale_size = extent,
            .jitter = jitter,
            .motion_vector_scale = {motion_scale[0] * static_cast<f32>(render_size[0]),
                                    motion_scale[1] * static_cast<f32>(render_size[1])},
            .reset = reset,
        });
    } catch (const vk::Exception& exception) {
        LOG_WARNING(Render_Vulkan, "NVIDIA DLSS evaluation unavailable ({}); using FSR 3.1",
                    exception.what());
    }
    if (!upscaled) {
        dlss_unsupported = true;
        return false;
    }
    DrawUpscaledOutput(dst_framebuffer, dlss_upscaler->OutputView(), dlss_upscaler->OutputImage(),
                       native_resolution ? dlss_upscaler->LinearSampler()
                                         : dlss_upscaler->PointSampler());
    static bool logged{};
    if (!logged) {
        logged = true;
        LOG_INFO(Render_Vulkan, "DLSS replaced by NVIDIA DLSS: {}x{} -> {}x{}", render_size[0],
                 render_size[1], extent.width, extent.height);
    }
    return true;
}
#endif

bool TextureCacheRuntime::TemporalUpscale(Framebuffer* dst_framebuffer, ImageView& dst,
                                          ImageView& input_color, ImageView& motion_vectors,
                                          ImageView* depth, std::array<u32, 2> render_size,
                                          std::array<f32, 2> jitter,
                                          std::array<f32, 2> motion_scale, bool use_history) {
    if (dst.Samples() != VK_SAMPLE_COUNT_1_BIT || ImageAspectMask(dst.format) != VK_IMAGE_ASPECT_COLOR_BIT) {
        return false;
    }
    const auto plain = [](const ImageView& view) {
        return view.Samples() == VK_SAMPLE_COUNT_1_BIT && view.range.base.level == 0 &&
               view.range.base.layer == 0;
    };
    const auto fits = [&](const ImageView& view, std::array<u32, 2> requested) {
        const Image* image = view.BackingImage();
        if (!image) {
            return false;
        }
        const std::array<u32, 2> extent = image->IsRescaled()
            ? std::array{resolution.ScaleUp(view.size.width), resolution.ScaleUp(view.size.height)}
            : std::array{view.size.width, view.size.height};
        return VideoCommon::DlssContract::FitsExtent(requested, extent);
    };
    const VkExtent2D output_extent = dst_framebuffer->RenderArea();
    if (!plain(dst) || !plain(input_color) || !fits(input_color, render_size) ||
        !fits(dst, {output_extent.width, output_extent.height}) ||
        !VideoCommon::DlssContract::ValidColorFormats(input_color.format, dst.format, use_history) ||
        input_color.ImageHandle() == dst.ImageHandle() ||
        !VideoCommon::DlssContract::ValidGeometry(render_size,
                                                 {output_extent.width, output_extent.height},
                                                 jitter, motion_scale)) {
        return false;
    }
    if (use_history && (!plain(motion_vectors) || !fits(motion_vectors, render_size) ||
                        motion_vectors.format != PixelFormat::R16G16_FLOAT ||
                        input_color.size.width != motion_vectors.size.width ||
                        input_color.size.height != motion_vectors.size.height)) {
        return false;
    }
    if (use_history && depth && (!plain(*depth) || !fits(*depth, render_size) ||
                                depth->format != PixelFormat::D32_FLOAT ||
                                input_color.size.width != depth->size.width ||
                                input_color.size.height != depth->size.height)) {
        return false;
    }
    if (use_history && depth && UpscaleWithFsr3(dst_framebuffer, input_color, motion_vectors, *depth, render_size,
                                 jitter, motion_scale)) {
        return true;
    }
    const VkFormat format =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, dst.format).format;
    // The framebuffer's area is the output's size on the host (scaled with resolution scaling).
    const VkExtent2D extent = dst_framebuffer->RenderArea();
    // The history is kept at half-float precision: in the output's format (B10G11R11 here, 5-6
    // mantissa bits) a frame's small share of the blend rounded away, so the history never
    // converged on the detail the jittered frames add.
    constexpr VkFormat history_format = VK_FORMAT_R16G16B16A16_SFLOAT;
    bool reset = false;
    if (!temporal_history.images[0] || temporal_history.format != format ||
        temporal_history.extent.width != extent.width ||
        temporal_history.extent.height != extent.height) {
        if (temporal_history.images[0]) {
            scheduler.Finish(); // the old history may still be in use
        }
        for (size_t i = 0; i < temporal_history.images.size(); ++i) {
            temporal_history.images[i] = memory_allocator.CreateImage(VkImageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = history_format,
                .extent = {extent.width, extent.height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            });
            temporal_history.views[i] = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = *temporal_history.images[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = history_format,
                .components{},
                .subresourceRange{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            });
        }
        temporal_history.current = 0;
        temporal_history.format = format;
        temporal_history.extent = extent;
        reset = true;
        LOG_INFO(Render_Vulkan, "Temporal upscale into {}x{} (format {})", extent.width, extent.height,
                 static_cast<u32>(format));
    }

    // The shader reads the previous result from one history image and stores this one to the
    // other: the game may draw into its DLSS output afterwards (post-processing), which must not
    // feed back. Both stay in the GENERAL layout, which the blit helper's descriptors use.
    const size_t read_index = temporal_history.current;
    const size_t write_index = read_index ^ 1;
    const VkImage history = *temporal_history.images[read_index];
    const VkImage next_history = *temporal_history.images[write_index];
    const auto barrier = [](VkImage image, VkAccessFlags src_access, VkAccessFlags dst_access,
                            VkImageLayout old_layout) {
        return VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = src_access,
            .dstAccessMask = dst_access,
            .oldLayout = old_layout,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
    };
    if (reset) {
        // New history images have no contents yet; the first frame does not use what it reads.
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([history, next_history, barrier](vk::CommandBuffer cmdbuf) {
            constexpr VkAccessFlags access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            const std::array barriers{
                barrier(history, 0, access, VK_IMAGE_LAYOUT_UNDEFINED),
                barrier(next_history, 0, access, VK_IMAGE_LAYOUT_UNDEFINED),
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, {}, {}, barriers);
        });
    }
    const Region2D dst_region{
        .start = {0, 0},
        .end = {static_cast<s32>(extent.width), static_cast<s32>(extent.height)},
    };
    // Each frame weighs at most 0.1 against the history (scaled by how close its samples land to
    // the pixel; the neighbourhood clip limits what older samples contribute). Still pixels use a
    // sample kernel a third as wide as for moving ones (the jittered frames fill in the detail) and
    // a clip of 1.5 deviations instead of 1.
    // EDEN_NX2_TEMPORAL_WEIGHT / _KERNEL / _CLIP / _CLIP_MOTION / _KERNEL_MOTION
    // override them (all 1 = the previous stand-in's filter).
    const auto tuned = [](const char* name, f32 fallback) {
        const char* value = std::getenv(name);
        return value ? static_cast<f32>(std::strtod(value, nullptr)) : fallback;
    };
    static const f32 current_weight = tuned("EDEN_NX2_TEMPORAL_WEIGHT", 0.1f);
    static const f32 kernel_scale = tuned("EDEN_NX2_TEMPORAL_KERNEL", 3.0f);
    static const f32 clip_width = tuned("EDEN_NX2_TEMPORAL_CLIP", 1.5f);
    static const f32 clip_motion = tuned("EDEN_NX2_TEMPORAL_CLIP_MOTION", 1.0f);
    static const f32 kernel_motion = tuned("EDEN_NX2_TEMPORAL_KERNEL_MOTION", 1.0f);
    blit_image_helper.TemporalUpscale(dst_framebuffer, input_color, motion_vectors,
                                      *temporal_history.views[read_index],
                                      *temporal_history.views[write_index], dst_region, jitter,
                                      motion_scale, !use_history ? -1.0f : reset ? 1.0f : current_weight, kernel_scale,
                                      clip_width, clip_motion, kernel_motion);
    // RCAS on the output, set by the FSR sharpness slider (stops as FSR takes them, 0% = stored 200
    // turns it off). It reads the unsharpened result just stored, which stays the history.
    // EDEN_NX2_TEMPORAL_SHARPEN=<stops>|off overrides the slider.
    static const char* const sharpen_override = std::getenv("EDEN_NX2_TEMPORAL_SHARPEN");
    const int slider = Settings::values.fsr_sharpening_slider.GetValue();
    bool sharpen = slider < 200;
    f32 sharpness = static_cast<f32>(slider) / 100.0f;
    if (sharpen_override) {
        sharpen = std::string_view{sharpen_override} != "off";
        sharpness = static_cast<f32>(std::strtod(sharpen_override, nullptr));
    }
    const VkImage output = dst.ImageHandle();
    const u32 output_level = static_cast<u32>(dst.range.base.level);
    const u32 output_layer = static_cast<u32>(dst.range.base.layer);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([history, next_history, barrier, output, output_level, output_layer,
                      sharpen](vk::CommandBuffer cmdbuf) {
        // The next frame reads what was stored now and stores over what was read now; the
        // sharpening pass reads what was stored now and draws over the output again.
        const std::array barriers{
            barrier(next_history, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_GENERAL),
            barrier(history, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_IMAGE_LAYOUT_GENERAL),
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = output,
                .subresourceRange{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = output_level,
                    .levelCount = 1,
                    .baseArrayLayer = output_layer,
                    .layerCount = 1,
                },
            },
        };
        constexpr VkPipelineStageFlags stages =
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        cmdbuf.PipelineBarrier(stages, stages, 0, {}, {},
                               vk::Span<VkImageMemoryBarrier>(barriers.data(),
                                                              sharpen ? barriers.size() : 2));
    });
    if (sharpen) {
        blit_image_helper.TemporalSharpen(dst_framebuffer, *temporal_history.views[write_index],
                                          dst_region, sharpness);
    }
    temporal_history.current = write_index;
    return true;
}

void TextureCacheRuntime::BlitImage(Framebuffer* dst_framebuffer, ImageView& dst, ImageView& src,
                                    const Region2D& dst_region, const Region2D& src_region,
                                    Tegra::Engines::Fermi2D::Filter filter,
                                    Tegra::Engines::Fermi2D::Operation operation) {
    const VkImageAspectFlags aspect_mask = ImageAspectMask(src.format);
    const bool is_dst_msaa = dst.Samples() != VK_SAMPLE_COUNT_1_BIT;
    const bool is_src_msaa = src.Samples() != VK_SAMPLE_COUNT_1_BIT;
    if (aspect_mask != ImageAspectMask(dst.format)) {
        UNIMPLEMENTED_MSG("Incompatible blit from format {} to {}", src.format, dst.format);
        return;
    }
    if (aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT && !is_src_msaa && !is_dst_msaa) {
        blit_image_helper.BlitColor(dst_framebuffer, src, dst_region, src_region, filter,
                                    operation);
        return;
    }
    ASSERT(src.format == dst.format);
    if (is_src_msaa && !is_dst_msaa &&
        (aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
        if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0) {
            UNIMPLEMENTED_MSG("Stencil-only MSAA resolve is not supported");
            return;
        }
        blit_image_helper.ResolveDepthStencil(dst_framebuffer, src, dst_region, src_region);
        return;
    }
    if (aspect_mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        const auto format = src.format;
        const auto can_blit_depth_stencil = [this, format] {
            switch (format) {
            case VideoCore::Surface::PixelFormat::D24_UNORM_S8_UINT:
            case VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM:
                return device.IsBlitDepth24Stencil8Supported();
            case VideoCore::Surface::PixelFormat::D32_FLOAT_S8_UINT:
                return device.IsBlitDepth32Stencil8Supported();
            default:
                UNREACHABLE();
            }
        }();
        // Use shader-based depth/stencil blits if hardware doesn't support the format
        // Note: MSAA resolves (MSAA->single) use vkCmdResolveImage which works fine
        if (!can_blit_depth_stencil) {
            UNIMPLEMENTED_IF(is_src_msaa || is_dst_msaa);
            blit_image_helper.BlitDepthStencil(dst_framebuffer, src, dst_region, src_region,
                                               filter, operation);
            return;
        }
    }
    ASSERT(!(is_dst_msaa && !is_src_msaa));
    ASSERT(operation == Fermi2D::Operation::SrcCopy);

    const bool is_msaa_to_msaa = is_src_msaa && is_dst_msaa;
    if (is_msaa_to_msaa && aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT) {
        blit_image_helper.BlitColorMSAA(dst_framebuffer, src, dst_region, src_region);
        return;
    }
    if (is_msaa_to_msaa) {
        blit_image_helper.BlitDepthStencilMSAA(dst_framebuffer, src, dst_region, src_region);
        return;
    }

    const bool is_resolve = is_src_msaa && !is_dst_msaa;
    if (is_resolve && !HaveSameExtent(dst_region, src_region)) {
        blit_image_helper.BlitColorMSAA(dst_framebuffer, src, dst_region, src_region);
        return;
    }

    const VkImage dst_image = dst.ImageHandle();
    const VkImage src_image = src.ImageHandle();
    const VkImageSubresourceLayers dst_layers = MakeSubresourceLayers(&dst);
    const VkImageSubresourceLayers src_layers = MakeSubresourceLayers(&src);
    // Ported fix: a blit inside one image (a mip chain, say) keeps it
    // in GENERAL: moving the whole image to TRANSFER_DST_OPTIMAL would leave the source levels in
    // another layout than the blit reads. AMD drivers only: other vendors keep the old layouts.
    const VkImageLayout dst_layout = src_image == dst_image && device.IsAmdDriver()
                                         ? VK_IMAGE_LAYOUT_GENERAL
                                         : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([filter, dst_region, src_region, dst_image, src_image, dst_layers, src_layers,
                      aspect_mask, is_resolve, dst_layout](vk::CommandBuffer cmdbuf) {
        const std::array read_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange{
                    .aspectMask = aspect_mask,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = dst_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange{
                    .aspectMask = aspect_mask,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
        };
        // Port of Lichii PR #3783 (danieljesus, commits f0d0ea76, 83e4ea9a): cover color
        // attachment uses (including vkCmdResolveImage targets) and match TRANSFER accesses.
        VkImageMemoryBarrier write_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = dst_layout,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst_image,
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, nullptr, nullptr, read_barriers);
        if (is_resolve) {
            cmdbuf.ResolveImage(src_image, VK_IMAGE_LAYOUT_GENERAL, dst_image, dst_layout,
                                MakeImageResolve(dst_region, src_region, dst_layers, src_layers));
        } else {
            const bool is_linear = filter == Fermi2D::Filter::Bilinear;
            const VkFilter vk_filter = is_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            cmdbuf.BlitImage(
                src_image, VK_IMAGE_LAYOUT_GENERAL, dst_image, dst_layout,
                MakeImageBlit(dst_region, src_region, dst_layers, src_layers), vk_filter);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, write_barrier);
    });
}

void TextureCacheRuntime::ConvertImage(Framebuffer* dst, ImageView& dst_view, ImageView& src_view) {
    if (!dst->RenderPass()) {
        return;
    }

    switch (dst_view.format) {
    case PixelFormat::R16_UNORM:
        if (src_view.format == PixelFormat::D16_UNORM) {
            return blit_image_helper.ConvertD16ToR16(dst, src_view);
        }
        break;
    case PixelFormat::A8B8G8R8_SRGB:
    case PixelFormat::B8G8R8A8_SRGB:
    case PixelFormat::B8G8R8A8_UNORM:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::A8B8G8R8_UNORM:
        if (src_view.format == PixelFormat::X8_D24_UNORM) {
            return blit_image_helper.ConvertX8D24ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::S8_UINT_D24_UNORM) {
            return blit_image_helper.ConvertD24S8ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::D24_UNORM_S8_UINT) {
            return blit_image_helper.ConvertS8D24ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::R32_FLOAT:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32ToR32(dst, src_view);
        }
        break;
    case PixelFormat::D16_UNORM:
        if (src_view.format == PixelFormat::R16_UNORM) {
            return blit_image_helper.ConvertR16ToD16(dst, src_view);
        }
        break;
    case PixelFormat::X8_D24_UNORM:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM) {
            return blit_image_helper.ConvertABGR8ToX8D24(dst, src_view);
        }
        break;
    case PixelFormat::S8_UINT_D24_UNORM:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM ||
            src_view.format == PixelFormat::B8G8R8A8_UNORM) {
            return blit_image_helper.ConvertABGR8ToD24S8(dst, src_view);
        }
        break;
    case PixelFormat::D32_FLOAT:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM ||
            src_view.format == PixelFormat::B8G8R8A8_UNORM ||
            src_view.format == PixelFormat::A8B8G8R8_SRGB ||
            src_view.format == PixelFormat::B8G8R8A8_SRGB) {
            return blit_image_helper.ConvertABGR8ToD32F(dst, src_view);
        }
        if (src_view.format == PixelFormat::R32_FLOAT) {
            return blit_image_helper.ConvertR32ToD32(dst, src_view);
        }
        break;
    case PixelFormat::D24_UNORM_S8_UINT:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM ||
            src_view.format == PixelFormat::B8G8R8A8_UNORM ||
            src_view.format == PixelFormat::A8B8G8R8_SRGB ||
            src_view.format == PixelFormat::B8G8R8A8_SRGB) {
            return blit_image_helper.ConvertABGR8ToD24S8(dst, src_view);
        }
        break;
    default:
        break;
    }

    if (src_view.format == PixelFormat::D32_FLOAT &&
        VideoCore::Surface::GetFormatType(dst_view.format) == SurfaceType::ColorTexture &&
        (dst_view.format == PixelFormat::B5G6R5_UNORM ||
         Settings::values.fix_bloom_effects.GetValue())) {
        const Region2D region{
            .start = {0, 0},
            .end = {static_cast<s32>(dst->RenderArea().width),
                    static_cast<s32>(dst->RenderArea().height)},
        };
        return blit_image_helper.BlitColor(dst, src_view, region, region,
                                        Tegra::Engines::Fermi2D::Filter::Point,
                                        Tegra::Engines::Fermi2D::Operation::SrcCopy);
    }

    LOG_DEBUG(Render_Vulkan, "Unimplemented texture conversion from {} to {} format type", src_view.format, dst_view.format);
}

VkFormat TextureCacheRuntime::GetSupportedFormat(VkFormat requested_format,
                                                VkFormatFeatureFlags required_features) const {
    if (requested_format == VK_FORMAT_A8B8G8R8_SRGB_PACK32 &&
        (required_features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        // Force valid depth format when sRGB requested in depth context
        return VK_FORMAT_D24_UNORM_S8_UINT;
    }
    return requested_format;
}

// Helper functions for format compatibility checks
bool TextureCacheRuntime::IsFormatDitherable(PixelFormat format) {
    switch (format) {
    case PixelFormat::B8G8R8A8_UNORM:
    case PixelFormat::A8B8G8R8_UNORM:
    case PixelFormat::B8G8R8A8_SRGB:
    case PixelFormat::A8B8G8R8_SRGB:
        return true;
    default:
        return false;
    }
}

bool TextureCacheRuntime::IsFormatScalable(PixelFormat format) {
    switch (format) {
    case PixelFormat::B8G8R8A8_UNORM:
    case PixelFormat::A8B8G8R8_UNORM:
    case PixelFormat::R16G16B16A16_FLOAT:
    case PixelFormat::R32G32B32A32_FLOAT:
        return true;
    default:
        return false;
    }
}

void TextureCacheRuntime::CopyImage(Image& dst, Image& src,
                                    std::span<const VideoCommon::ImageCopy> copies) {
    // HEADCHI_BC7: the last guard. The texture cache asks before it comes here.
    if (Bc7RefusesCopy(dst.info, src.info, false, True(src.flags & ImageFlagBits::GpuModified))) {
        return;
    }
    if (ENABLE_MSAA_RESOLVE_CONSUME) {
        InvalidateResolveShadow(dst.Handle());
    }
    // As per the size-compatible formats section of vulkan, copy manually via ReinterpretImage
    // these images that aren't size-compatible
    if (BytesPerBlock(src.info.format) != BytesPerBlock(dst.info.format)) {
#ifdef _WIN32
        // On Windows, linear images cause device loss when used in image copies.
        // Tested with TitleID: 0x010067300059A00 (Mario + Rabbids Kingdom Battle)
        if (src.info.type == ImageType::Linear || dst.info.type == ImageType::Linear) {
            return;
        }
#endif
        auto oneCopy = VideoCommon::ImageCopy{
            .src_offset = VideoCommon::Offset3D(0, 0, 0),
            .dst_offset = VideoCommon::Offset3D(0, 0, 0),
            .extent = dst.info.size
        };
        return ReinterpretImage(dst, src, std::span{&oneCopy, 1});
    }
    boost::container::small_vector<VkImageCopy, 16> vk_copies(copies.size());
    const VkImageAspectFlags aspect_mask = dst.AspectMask();
    ASSERT(aspect_mask == src.AspectMask());

    std::ranges::transform(copies, vk_copies.begin(), [aspect_mask](const auto& copy) {
        return MakeImageCopy(copy, aspect_mask);
    });
    const VkImage dst_image = dst.Handle();
    const VkImage src_image = src.Handle();
    const bool image_waits = ImageWaitsEnabled();
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, aspect_mask, vk_copies,
                      image_waits](vk::CommandBuffer cmdbuf) {
        RangedBarrierRange dst_range;
        RangedBarrierRange src_range;
        for (const VkImageCopy& copy : vk_copies) {
            dst_range.AddLayers(copy.dstSubresource);
            src_range.AddLayers(copy.srcSubresource);
        }
        // Port of Lichii PR #3783 (danieljesus, commits e22f4d3d, 83e4ea9a): make src's return to
        // GENERAL visible, cover FRAGMENT_SHADER and EARLY_FRAGMENT_TESTS (omitting VERTEX_SHADER),
        // and split attachment stages/accesses by aspect so color copies do not stall depth tests.
        // HEADCHI_IMAGE_WAITS=1 enables the ported masks for single-binary A/B runs (default 0).
        VkPipelineStageFlags copy_stages = 0;
        VkAccessFlags pre_src_access = 0;
        VkAccessFlags post_src_dst_access = 0;
        VkAccessFlags post_dst_dst_access = 0;
        if (image_waits) {
            const bool has_color = (aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
            const bool has_depth_stencil =
                (aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
            VkPipelineStageFlags attachment_stage = 0;
            VkAccessFlags attachment_write = 0;
            VkAccessFlags attachment_read_write = 0;
            if (has_color) {
                attachment_stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                attachment_write |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                attachment_read_write |=
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            }
            if (has_depth_stencil) {
                attachment_stage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                attachment_write |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                attachment_read_write |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            }
            copy_stages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | attachment_stage |
                          VK_PIPELINE_STAGE_TRANSFER_BIT;
            pre_src_access =
                VK_ACCESS_SHADER_WRITE_BIT | attachment_write | VK_ACCESS_TRANSFER_WRITE_BIT;
            post_dst_dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                  attachment_read_write | VK_ACCESS_TRANSFER_READ_BIT |
                                  VK_ACCESS_TRANSFER_WRITE_BIT;
            post_src_dst_access = post_dst_dst_access;
        } else {
            copy_stages = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                          VK_PIPELINE_STAGE_TRANSFER_BIT;
            pre_src_access = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT;
            post_src_dst_access = 0;
            post_dst_dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                  VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        const std::array pre_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = pre_src_access,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(aspect_mask),
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = pre_src_access,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(aspect_mask),
            },
        };
        const std::array post_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = post_src_dst_access,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(aspect_mask),
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = post_dst_dst_access,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(aspect_mask),
            },
        };
        cmdbuf.PipelineBarrier(copy_stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, nullptr, nullptr,
                               pre_barriers);
        cmdbuf.CopyImage(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, vk_copies);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, copy_stages, 0, nullptr, nullptr,
                               post_barriers);
    });
}

void TextureCacheRuntime::CopyImageMSAA(Image& dst, Image& src,
                                        std::span<const VideoCommon::ImageCopy> copies) {
    const bool msaa_to_non_msaa = src.info.num_samples > 1 && dst.info.num_samples == 1;
    const u32 num_samples = msaa_to_non_msaa ? src.info.num_samples : dst.info.num_samples;
    if (ENABLE_MSAA_RESOLVE_CONSUME && msaa_to_non_msaa && copies.size() == 1 &&
        src.info.format == dst.info.format) {
        const VideoCommon::ImageCopy& copy = copies.front();
        const ResolveShadow* const shadow = GetValidResolveShadow(src.Handle());
        if (shadow != nullptr && shadow->aspect_mask == dst.AspectMask() &&
            copy.src_offset.x == 0 && copy.src_offset.y == 0 &&
            copy.src_subresource.base_level == 0 &&
            static_cast<u32>(copy.extent.width) <= shadow->extent.width &&
            static_cast<u32>(copy.extent.height) <= shadow->extent.height &&
            static_cast<u32>(copy.src_subresource.base_layer + copy.src_subresource.num_layers) <=
                shadow->layers) {
            const VkImageAspectFlags aspect_mask = shadow->aspect_mask;
            VkPipelineStageFlags attachment_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkAccessFlags attachment_write = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            VkAccessFlags attachment_read_write =
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            if ((aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
                attachment_stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                attachment_write = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                attachment_read_write = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            }
            const VkImage shadow_image = *shadow->image;
            const VkImage dst_image = dst.Handle();
            const VkImageCopy region{
                .srcSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = 0,
                    .baseArrayLayer = static_cast<u32>(copy.src_subresource.base_layer),
                    .layerCount = static_cast<u32>(copy.src_subresource.num_layers),
                },
                .srcOffset = {0, 0, 0},
                .dstSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<u32>(copy.dst_subresource.base_level),
                    .baseArrayLayer = static_cast<u32>(copy.dst_subresource.base_layer),
                    .layerCount = static_cast<u32>(copy.dst_subresource.num_layers),
                },
                .dstOffset = {copy.dst_offset.x, copy.dst_offset.y, copy.dst_offset.z},
                .extent = {copy.extent.width, copy.extent.height, 1},
            };
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.Record([shadow_image, dst_image, region, aspect_mask, attachment_stage,
                              attachment_write, attachment_read_write](vk::CommandBuffer cmdbuf) {
                // Port of Lichii PR #3783 (danieljesus, commits e22f4d3d, f0d0ea76, 83e4ea9a):
                // render-pass resolve writes shadow at COLOR_ATTACHMENT_OUTPUT /
                // COLOR_ATTACHMENT_WRITE for depth/stencil too; shadow's return to GENERAL must be
                // visible; dst's SHADER_WRITE requires shader stages.
                const std::array pre_barriers{
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = shadow_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | attachment_write |
                                         VK_ACCESS_TRANSFER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = dst_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                };
                const std::array post_barriers{
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = 0,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = shadow_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | attachment_read_write |
                                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = dst_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                };
                cmdbuf.PipelineBarrier(
                    attachment_stage | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, nullptr, nullptr, pre_barriers);
                cmdbuf.CopyImage(shadow_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region);
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, nullptr,
                                       post_barriers);
            });
            return;
        }
    }
    const VkImageAspectFlags dst_aspect_mask = dst.AspectMask();
    if ((dst_aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0) {
        const bool copies_stencil = (dst_aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 &&
                                    device.IsExtShaderStencilExportSupported();
        blit_image_helper.CopyMSAADepth(render_pass_cache, dst.Handle(), dst.info.format,
                                        src.Handle(), src.info.format, num_samples, copies,
                                        copies_stencil, msaa_to_non_msaa);
        return;
    }
    if ((dst_aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) == 0) {
        UNIMPLEMENTED_MSG("Copying images with different samples is not supported.");
        return;
    }
    blit_image_helper.CopyMSAA(render_pass_cache, dst.Handle(), dst.info.format, src.Handle(),
                               src.info.format, num_samples, copies, msaa_to_non_msaa);
}

u64 TextureCacheRuntime::GetDeviceLocalMemory() const {
    return device.GetDeviceLocalMemory();
}

u64 TextureCacheRuntime::GetDeviceMemoryUsage() const {
    return device.GetDeviceMemoryUsage();
}

u64 TextureCacheRuntime::CurrentTick() const noexcept {
    return scheduler.CurrentTick();
}

bool TextureCacheRuntime::IsFree(u64 tick) const noexcept {
    return scheduler.IsFree(tick);
}

u64 TextureCacheRuntime::GetDeviceMemoryBudget() const {
    return device.GetDeviceMemoryBudget();
}

u64 TextureCacheRuntime::GetDeviceMemorySlack() const {
    return device.GetDeviceMemorySlack();
}

u32 TextureCacheRuntime::GetMaxScaledExtent() const noexcept {
    return max_scaled_extent;
}

void TextureCacheRuntime::LimitKeptBlocks(u64 budget, u64 critical) const {
    device.LimitKeptBlocks(budget, critical);
}

bool TextureCacheRuntime::MainHeapNumbers(u64& size, u64& usage, u64& budget) const {
    return device.MainHeapNumbers(size, usage, budget);
}

std::optional<u64> TextureCacheRuntime::OtherProcessesVideoMemory() const {
    if (luid_state == 0) {
        luid_state = device.GetDeviceLuid(luid_low, luid_high) ? 1 : 2;
    }
    if (luid_state != 1) {
        return std::nullopt;
    }
    const auto sample = Common::GetAdapterVideoMemory(luid_low, luid_high);
    if (!sample) {
        return std::nullopt;
    }
    return sample->adapter_dedicated -
           (std::min)(sample->adapter_dedicated, sample->process_dedicated);
}

std::string TextureCacheRuntime::VramOwnersText(u64 texture_image_bytes, u64 deleted_bytes) {
    // FRITCHII_VRAM_OWNERS: who holds the main device-local heap. Images are made by the main
    // allocator; buffers by the buffer allocator when it is split off (else by the main one too).
    u64 size{};
    u64 usage{};
    u64 budget{};
    device.MainHeapNumbers(size, usage, budget);
    const size_t heap = device.GetMainHeap();
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> main_budgets{};
    vmaGetHeapBudgets(device.GetAllocator(), main_budgets.data());
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> buffer_budgets{};
    if (device.HasSplitAllocators()) {
        device.BufferHeapBudgets(buffer_budgets.data());
    }
    const VmaStatistics& images = main_budgets[heap].statistics;
    const VmaStatistics& buffers = buffer_budgets[heap].statistics;
    const u64 blocks = images.blockBytes + buffers.blockBytes;
    const u64 allocated = images.allocationBytes + buffers.allocationBytes;
    const u64 pool = image_pool_bytes;
    const u64 frees = PendingImageFreeBytes();
    // The image allocations the texture cache does not name are mostly in the main allocator;
    // what is left of both allocators' allocations is the buffers (buffer cache, stream and
    // device-local staging buffers) and the rest.
    const u64 named = texture_image_bytes + deleted_bytes + pool + frees;
    const u64 rest = allocated - (std::min)(allocated, named);
    const u64 staging = staging_buffer_pool.CachedBytes(MemoryUsage::Upload) +
                        staging_buffer_pool.CachedBytes(MemoryUsage::Download) +
                        staging_buffer_pool.CachedBytes(MemoryUsage::DeviceLocal) +
                        staging_buffer_pool.StreamBufferBytes();
    // Kept blocks (FRITCHII_KEEP_BLOCKS) are memory VMA gave back that is kept from the driver.
    const u64 kept = device.KeptBlockBytes();
    const u64 held = blocks + kept;
    // Where the unused space in the blocks lies, per allocator and pool (a walk of every block,
    // every 10 s). The buffer allocator only on its user's thread (memory stage spec 5.3).
    std::string slack = "main allocator " + VramSlackText(device, device.GetAllocator(),
                                                          static_cast<u32>(heap));
    if (device.HasSplitAllocators()) {
        slack += VideoCommon::MemoryStageLink::IsCacheUser()
                     ? "; buffer allocator " +
                           VramSlackText(device, device.GetBufferAllocator(),
                                         static_cast<u32>(heap))
                     : std::string{"; buffer allocator not walked (the memory stage holds it)"};
    }
    // FRITCHII_DEPTH_POOL_FIT: its padding is allocated to VMA but holds nothing.
    if (const std::string fit = DepthFitText(); !fit.empty()) {
        slack += "; " + fit;
    }
    // FRITCHII_VRAM_HOLES (live, default 0): what the holes are and what holds the half-empty
    // blocks, for the main allocator (images, depth pools). Builds VMA's detailed map: ms of
    // work every owners line, so a diagnostic only.
    if (VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_vram_holes,
                                         "FRITCHII_VRAM_HOLES") != 0) {
        slack += "; holes (FRITCHII_VRAM_HOLES) main allocator: " +
                 VramHolesText(device.GetAllocator(), static_cast<u32>(heap));
    }
    return fmt::format(
        "main heap {} of {} MiB budget ({} MiB heap): texture cache images {} MiB, deleted images "
        "still allocated {} MiB, image pool {} MiB, frees in flight {} MiB, buffers and the rest "
        "{} MiB (buffer allocator {} MiB in {} allocations), unused space in allocator blocks {} "
        "MiB, kept blocks {} MiB, outside the allocators {} MiB (the driver's: pipelines, "
        "descriptors, swapchain, its own); staging pool {} MiB (any heap); block slack by pool: "
        "{}",
        usage >> 20, budget >> 20, size >> 20, texture_image_bytes >> 20, deleted_bytes >> 20,
        pool >> 20, frees >> 20, rest >> 20, buffers.allocationBytes >> 20,
        buffers.allocationCount, (blocks - (std::min)(blocks, allocated)) >> 20, kept >> 20,
        (usage - (std::min)(usage, held)) >> 20, staging >> 20, slack);
}

bool TextureCacheRuntime::CanDownloadMsaa(const VideoCommon::ImageInfo& info) const {
    const VkImageAspectFlags aspect_mask = ImageAspectMask(info.format);
    if ((aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0) {
        return true;
    }
    if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0) {
        return false;
    }
    if ((aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0) {
        return device.IsExtShaderStencilExportSupported();
    }
    return true;
}

bool TextureCacheRuntime::CanReportMemoryUsage() const {
    return device.CanReportMemoryUsage();
}

void TextureCacheRuntime::LogMemoryStatistics() const {
    Vulkan::LogMemoryStatistics(device);
}

void TextureCacheRuntime::LogMemoryTrace() {
    LOG_INFO(Render_Vulkan, "Memory trace: staging upload {} MiB, download {} MiB, device {} MiB",
             staging_buffer_pool.CachedBytes(MemoryUsage::Upload) >> 20,
             staging_buffer_pool.CachedBytes(MemoryUsage::Download) >> 20,
             staging_buffer_pool.CachedBytes(MemoryUsage::DeviceLocal) >> 20);
    Vulkan::LogMemoryTrace(device);
}

bool TextureCacheRuntime::UseOpaqueAstcFormat() const {
    // EDEN_NX2_ASTC_BC1=0 keeps every re-compressed ASTC image in BC3.
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_ASTC_BC1");
        return value == nullptr || value[0] != '0';
    }();
    return enabled && !device.IsOptimalAstcSupported() &&
           Settings::GetAstcRecompression() == Settings::AstcRecompression::Bc3;
}

bool TextureCacheRuntime::HostImageIsBlockCompressed(const VideoCommon::ImageInfo& info) const {
    if (IsHugeAstcArray(device, info) || IsUnevenMipRgba8Astc(device, info) ||
        IsBc7KeptRgba8Astc(device, info)) {
        return false;
    }
    if (IsPixelFormatASTC(info.format)) {
        if (device.IsOptimalAstcSupported()) {
            return true;
        }
        return Settings::GetAstcRecompression() != Settings::AstcRecompression::Uncompressed;
    }
    if (IsPixelFormatBCn(info.format)) {
        return device.IsOptimalBcnSupported();
    }
    return false;
}

bool TextureCacheRuntime::Bc7KeepsRgba8(const VideoCommon::ImageInfo& info) const {
    // By every reason the 10-second line knows, huge arrays and uneven mips included: they are
    // RGBA8 by their own rules, and the size asked for here is a BC7 picture's otherwise.
    return Bc7On() && IsPixelFormatASTC(info.format) && !device.IsOptimalAstcSupported() &&
           Bc7KeepReason(device, info) != VideoCommon::HeadchiBc7::Keep::No;
}

bool TextureCacheRuntime::Bc7WantsScan(const VideoCommon::ImageInfo& info) const {
    // Only pictures the shape would send to BC7, and only while two-channel data stays RGBA8.
    return bc7_encoder_pass && !VideoCommon::HeadchiBc7::TwoChannelThrough() &&
           WillUseGpuBcnTranscode(device, info);
}

bool TextureCacheRuntime::Bc7HoldAhead(const VideoCommon::ImageInfo& info) {
    // By its shape: two-channel data is only known once the image is made, and such a picture
    // waits with the others.
    return bc7_encoder_pass && WillUseGpuBcnTranscode(device, info) &&
           (bc7_budget.HoldBack() ||
            (bc7_cap.Limited() && bc7_cap.HoldAhead(VideoCommon::HeadchiBc7::Blocks(info),
                                                    bc7_budget.PsPerBlock(), Bc7Loading())));
}

bool TextureCacheRuntime::Bc7Encodes(const VideoCommon::ImageInfo& info) const {
    return bc7_encoder_pass && WillUseGpuBcnTranscode(device, info);
}

bool TextureCacheRuntime::Bc7RefusesCopy(const VideoCommon::ImageInfo& dst,
                                         const VideoCommon::ImageInfo& src, bool by_flag,
                                         bool written) {
    // Without the encoder no picture is BC7 and none has the flag.
    if (!bc7_encoder_pass || !VideoCommon::HeadchiBc7::RefusesCopy(
                                 dst, Bc7Encodes(dst), src, Bc7Encodes(src), by_flag)) {
        return false;
    }
    bc7_written.refused += written ? 1 : 0;
    return true;
}

bool TextureCacheRuntime::Bc7MakeRaw(const VideoCommon::ImageInfo& info,
                                     VideoCommon::HeadchiBc7::Beside beside, bool room) {
    using namespace VideoCommon::HeadchiBc7;
    bc7_written.raw += beside == Beside::Written ? 1 : 0;
    const u64 blocks = Blocks(info);
    if (blocks < GiantBlocks) {
        return bc7_cap.MakeRaw(blocks, bc7_budget.PsPerBlock(), beside, Bc7Loading(), room);
    }
    const bool screen = bc7_screen.On();
    const bool raw = bc7_cap.MakeRaw(blocks, bc7_budget.PsPerBlock(), beside,
                                     Giants() ? screen : Bc7Loading(), room);
    bc7_giants.Made(raw, screen, Rgba8Bytes(info));
    const char* const note = beside != Beside::Free ? " (joined with others)"
                             : room                 ? ""
                                                    : " (little card memory)";
    LOG_INFO(Render_Vulkan,
             "BC7 giants: {:.2f} million blocks ({}x{}, {} layers), {:.1f} MiB as RGBA8, {:.1f} "
             "MiB as BC7, made {}{}; {}, {:.1f} ms after its frame began",
             static_cast<double>(blocks) / 1e6, info.size.width, info.size.height,
             info.resources.layers, static_cast<double>(Rgba8Bytes(info)) / (1024.0 * 1024.0),
             static_cast<double>(Bc7Bytes(info)) / (1024.0 * 1024.0), raw ? "RGBA8" : "BC7",
             note, screen ? "loading screen" : "in play",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                       bc7_ticked)
                 .count());
    return raw;
}

bool TextureCacheRuntime::Bc7Loading() const {
    // Before the first frame as well: that is the start of the game.
    return std::chrono::steady_clock::now() - bc7_ticked >=
           std::chrono::milliseconds{VideoCommon::HeadchiBc7::LoadingAfterMs};
}

bool TextureCacheRuntime::Bc7TimedAsLoading() const {
    return Bc7Loading() || (VideoCommon::HeadchiBc7::Giants() && bc7_screen.On());
}

void TextureCacheRuntime::NoteBc7Picture(const VideoCommon::ImageInfo& info) {
    if (!bc7_encoder_pass || !IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported()) {
        return;
    }
    bc7_window.Made(info, Bc7KeepReason(device, info));
}

void TextureCacheRuntime::NoteBc7Encode(Image& image, u64 blocks, bool timed) {
    bc7_window.Encoded(blocks, !image.NoteBc7Encoded());
    bc7_card_time.untimed += timed ? 0 : 1;
    // Every encode is charged, so a frame of textures draws waited for leaves none for the ones
    // made ahead. Only those wait (Bc7HoldAhead).
    bc7_budget.Charge(blocks);
    bc7_cap.Charge(blocks, bc7_budget.PsPerBlock());
}

void TextureCacheRuntime::NoteBc7Batch(u64 blocks, bool timed) {
    bc7_window.EncodedMore(blocks);
    bc7_card_time.untimed += timed ? 0 : 1;
    bc7_budget.Charge(blocks);
    bc7_cap.Charge(blocks, bc7_budget.PsPerBlock());
}

void TextureCacheRuntime::PollBc7() {
    // The card's times of the encodes it has finished, in the order they were recorded.
    Bc7EncoderPass::Timed timed{};
    while (bc7_encoder_pass->PollTimed(timed)) {
        bc7_card_time.Add(timed.frame, timed.ns, timed.blocks, timed.loading);
        bc7_budget.Price().Add(timed.frame, timed.ns, timed.blocks);
    }
    // Those whose timestamps never arrived were counted as timed when they were recorded.
    bc7_card_time.untimed += bc7_encoder_pass->TakeLostTimed();
}

void TextureCacheRuntime::TickBc7() {
    if (!bc7_encoder_pass) {
        return;
    }
    PollBc7();
    ++bc7_frame;
    bc7_budget.NextFrame();
    bc7_cap.NextFrame();
    if (!bc7_encoder_pass->HasTimedOutstanding()) {
        // Every encode recorded so far has come back: the frames up to the last one are whole.
        bc7_card_time.FramesDoneBefore(bc7_frame);
        bc7_budget.Price().FramesDoneBefore(bc7_frame);
    }

    const auto now = std::chrono::steady_clock::now();
    bc7_screen.NextFrame(
        bc7_draws.exchange(0, std::memory_order_relaxed),
        static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - bc7_ticked).count()));
    bc7_ticked = now;
    if (bc7_logged == std::chrono::steady_clock::time_point{}) {
        bc7_logged = now;
    }
    if (now - bc7_logged < std::chrono::seconds{10}) {
        return;
    }
    bc7_logged = now;
    LogBc7(std::nullopt);
    LogBc7Price(false);
}

void TextureCacheRuntime::CloseBc7() {
    if (!bc7_encoder_pass) {
        return;
    }
    // The card has finished: every pair of stamps is there. One that is not is given up after a
    // few looks (TimedQueue::MaxMisses).
    for (int look = 0; look < 16 && bc7_encoder_pass->HasTimedOutstanding(); ++look) {
        PollBc7();
    }
    bc7_card_time.FramesDoneBefore(bc7_frame + 1);
    bc7_budget.Price().FramesDoneBefore(bc7_frame + 1);
    const bool ticked = bc7_logged != std::chrono::steady_clock::time_point{};
    LogBc7(ticked ? std::chrono::duration<double>(std::chrono::steady_clock::now() - bc7_logged)
                        .count()
                  : 0.0);
    LogBc7Price(true);
    LOG_INFO(Render_Vulkan,
             "BC7 giants at the end: {} BC7 ({} of them in play), {} RGBA8 ({} of them during a "
             "loading screen)",
             bc7_giants.bc7, bc7_giants.bc7_play, bc7_giants.raw, bc7_giants.raw_loading);
}

void TextureCacheRuntime::LogBc7Price(bool end) {
    using namespace VideoCommon::HeadchiBc7;
    BlockPrice& price = bc7_budget.Price();
    const PriceCounts counts = price.Take();
    if (!end && !counts.Any()) {
        return;
    }
    const auto ns = [](u64 ps) { return static_cast<double>(ps) / 1000.0; };
    const auto mib = [](u64 bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
    const Counts::Kept& capped = bc7_total.kept[static_cast<size_t>(Keep::Capped)];
    LOG_INFO(Render_Vulkan,
             "{}{:.2f} ns a block in use, never under {:.2f}; the last {} frames {:.2f} to {:.2f}, "
             "their middle {:.2f}; {} frames counted, the dearest {:.2f}; left out {} under {} "
             "blocks and {} under {:.2f} ns; RGBA8 for the cap since the start: {} pictures / "
             "{:.1f} MiB, of them {} giants / {:.1f} MiB, while loading {} / {:.1f} MiB",
             end ? "BC7 price at the end: " : "BC7 price 10 s: ", ns(price.PsPerBlock()),
             ns(BlockPrice::StartPs), BlockPrice::Votes, ns(price.LowestPs()),
             ns(price.HighestPs()), ns(price.MiddlePs()), counts.frames, ns(counts.dearest_ps),
             counts.few, BlockPrice::FewBlocks, counts.flat, ns(BlockPrice::FlatPs),
             capped.pictures, mib(capped.bytes), bc7_giants.raw, mib(bc7_giants.raw_bytes),
             bc7_giants.raw_loading, mib(bc7_giants.raw_loading_bytes));
}

void TextureCacheRuntime::LogBc7(std::optional<double> end_seconds) {
    using namespace VideoCommon::HeadchiBc7;
    const u64 held_back = bc7_budget.TakeHeldBackFrames();
    const CapCounts cap = bc7_cap.Take();
    const bool end = end_seconds.has_value();
    if (end) {
        // Always, so that a log without it was cut short.
        LOG_INFO(Render_Vulkan,
                 "HEADCHI_BC7 at the end: the next lines count the {:.1f} s since the last ones",
                 *end_seconds);
    } else if (!bc7_window.Any() && bc7_card_time.frames == 0 && bc7_card_time.open_encodes == 0 &&
               bc7_card_time.untimed == 0 && held_back == 0 && !cap.Any() && !bc7_written.Any()) {
        return;
    }
    const Counts window = std::exchange(bc7_window, Counts{});
    bc7_total.Add(window);
    const auto mib = [](u64 bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
    const auto kept = [&window](Keep keep) -> const Counts::Kept& {
        return window.kept[static_cast<size_t>(keep)];
    };
    LOG_INFO(Render_Vulkan,
             "{}{} pictures made as BC7, {:.1f} MiB instead of {:.1f} MiB as "
             "RGBA8; {} encodes ({} of pictures encoded before), {:.2f} million blocks; kept "
             "RGBA8: small {} / {:.1f} MiB, two-channel {} / {:.1f} MiB, not plain 2D {} / {:.1f} "
             "MiB, uneven mips {} / {:.1f} MiB, huge {} / {:.1f} MiB; since the start: {} pictures "
             "as BC7, {:.1f} MiB instead of {:.1f} MiB, {:.1f} MiB kept RGBA8, {} encodes ({} "
             "again)",
             end ? "HEADCHI_BC7 at the end, counts: " : "HEADCHI_BC7 10 s: ", window.pictures,
             mib(window.bc7_bytes), mib(window.rgba8_bytes), window.encodes,
             window.again, static_cast<double>(window.encoded_blocks) / 1e6,
             kept(Keep::Small).pictures, mib(kept(Keep::Small).bytes),
             kept(Keep::TwoChannel).pictures, mib(kept(Keep::TwoChannel).bytes),
             kept(Keep::NotPlain2D).pictures, mib(kept(Keep::NotPlain2D).bytes),
             kept(Keep::Uneven).pictures, mib(kept(Keep::Uneven).bytes), kept(Keep::Huge).pictures,
             mib(kept(Keep::Huge).bytes), bc7_total.pictures, mib(bc7_total.bc7_bytes),
             mib(bc7_total.rgba8_bytes), mib(bc7_total.KeptBytes()), bc7_total.encodes,
             bc7_total.again);
    const CardTime time = bc7_card_time.Take();
    bc7_longest_ns = (std::max)(bc7_longest_ns, time.longest_ns);
    LOG_INFO(Render_Vulkan,
             "{}{:.3f} ms a frame over {} frames with encodes, longest "
             "frame {:.3f} ms (since the start {:.3f} ms), {:.3f} ms per million blocks ({} "
             "encodes timed, {} not timed{}); made ahead: {:.2f} ms a frame allowed = {} blocks "
             "at {:.3f} ms per million, held back in {} frames",
             end ? "HEADCHI_BC7 at the end, card time: " : "HEADCHI_BC7 card time 10 s: ",
             time.MsAFrame(), time.frames, static_cast<double>(time.longest_ns) / 1e6,
             static_cast<double>(bc7_longest_ns) / 1e6, time.MsPerMillionBlocks(), time.encodes,
             time.untimed, bc7_encoder_pass->HasTimestamps() ? "" : ": no timestamps",
             static_cast<double>(bc7_budget.LimitNs()) / 1e6, bc7_budget.BlocksAFrame(),
             static_cast<double>(bc7_budget.PsPerBlock()) / 1000.0, held_back);
    const auto ms = [](u64 ns) { return static_cast<double>(ns) / 1e6; };
    const auto million = [](u64 blocks) { return static_cast<double>(blocks) / 1e6; };
    bc7_longest_play_ns = (std::max)(bc7_longest_play_ns, time.longest_play.ns);
    LOG_INFO(Render_Vulkan,
             "{}{} encodes, {:.2f} million blocks, {:.3f} ms; longest in play: {} encodes, {:.2f} "
             "million blocks, {:.3f} ms (since the start {:.3f} ms); {} of {} frames with encodes "
             "were loading (lasted {} ms before an encode)",
             end ? "HEADCHI_BC7 at the end, longest frame: " : "HEADCHI_BC7 longest frame 10 s: ",
             time.longest.encodes, million(time.longest.blocks), ms(time.longest.ns),
             time.longest_play.encodes, million(time.longest_play.blocks), ms(time.longest_play.ns),
             ms(bc7_longest_play_ns), time.load_frames, time.frames, LoadingAfterMs);
    const WrittenCounts written = std::exchange(bc7_written, WrittenCounts{});
    bc7_written_total.Add(written);
    LOG_INFO(Render_Vulkan,
             "{}{} pictures made RGBA8 to take over an RGBA8 one the card wrote; {} pictures the "
             "card wrote not copied into one they share memory with (0 expected); since the start "
             "{} / {}",
             end ? "HEADCHI_BC7 at the end, joins: " : "HEADCHI_BC7 joins 10 s: ", written.raw,
             written.refused, bc7_written_total.raw, bc7_written_total.refused);
    if (!bc7_cap.Limited()) {
        return;
    }
    bc7_cap_total.Add(cap);
    const Counts::Kept& since = bc7_total.kept[static_cast<size_t>(Keep::Capped)];
    LOG_INFO(Render_Vulkan,
             "{}{} pictures / {:.1f} MiB made RGBA8 for the cap of {:.2f} ms ({} over it alone, {} "
             "as the picture they join); over it and BC7 all the same: {} loading, {} for a "
             "picture they join, {} for lack of card memory; made ahead waited in {} frames; since "
             "the start: {} pictures / {:.1f} MiB RGBA8, BC7 all the same {} / {} / {}",
             end ? "HEADCHI_BC7 at the end, cap: " : "HEADCHI_BC7 frame cap 10 s: ",
             kept(Keep::Capped).pictures, mib(kept(Keep::Capped).bytes), ms(bc7_cap.LimitNs()),
             cap.raw_alone, cap.raw_beside, cap.through_load, cap.through_join, cap.through_room,
             cap.ahead_frames, since.pictures, mib(since.bytes), bc7_cap_total.through_load,
             bc7_cap_total.through_join, bc7_cap_total.through_room);
}

bool TextureCacheRuntime::RefuseCompressedHostScale() const {
    static const bool enabled = [] {
        const char* value = std::getenv("HEADCHI_NO_BC_SCALE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

void TextureCacheRuntime::NoteCompressedHostScale(const VideoCommon::ImageInfo& info) const {
    static const bool enabled = [] {
        const char* value = std::getenv("HEADCHI_BC_SCALE_LOG");
        return value != nullptr && value[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::atomic<u32> compressed_host_scales{0};
    const u32 n = ++compressed_host_scales;
    if (n <= 16 || (n & (n - 1)) == 0) {
        LOG_INFO(Render_Vulkan,
                 "Block-compressed host image {}x{} guest format {} reached scale (HEADCHI_BC_SCALE_LOG, {} so far)",
                 info.size.width, info.size.height, static_cast<u32>(info.format), n);
    }
}

void TextureCacheRuntime::FlushDeferredClear() {
    scheduler.FlushDeferredClear();
}

VkImage TextureCacheRuntime::AcquireMsaaScratchImage(const VkImageCreateInfo& image_ci) {
    const MsaaScratchKey key{
        .format = image_ci.format,
        .type = image_ci.imageType,
        .width = image_ci.extent.width,
        .height = image_ci.extent.height,
        .depth = image_ci.extent.depth,
        .levels = image_ci.mipLevels,
        .layers = image_ci.arrayLayers,
        .usage = image_ci.usage,
        .flags = image_ci.flags,
    };
    for (MsaaScratchImage& scratch : msaa_scratch_images) {
        if (scratch.key != key || !scheduler.IsFree(scratch.tick)) {
            continue;
        }
        scratch.tick = (std::numeric_limits<u64>::max)();
        scratch.unused_frames = 0;
        return *scratch.image;
    }
    MsaaScratchImage scratch{
        .key = key,
        .image = memory_allocator.CreateImage(image_ci),
        .tick = (std::numeric_limits<u64>::max)(),
        .unused_frames = 0,
    };
    const VkImage handle = *scratch.image;
    msaa_scratch_images.push_back(std::move(scratch));
    return handle;
}

void TextureCacheRuntime::ReleaseMsaaScratchImage(VkImage image) {
    for (MsaaScratchImage& scratch : msaa_scratch_images) {
        if (*scratch.image == image) {
            scratch.tick = scheduler.CurrentTick();
            return;
        }
    }
}

vk::Image TextureCacheRuntime::TakePooledImage(const ImagePoolKey& key,
                                               ViewOnce::KeptViews<vk::ImageView>* views) {
    if (!key.valid || VideoCore::Nx2Debug::Experiment(42) == 0) {
        return vk::Image{};
    }
    if (ghost_pools) [[unlikely]] {
        ghost_pools->Take(ImagePoolKeyHash(key), image_pool_frame);
    }
    // Newest first: its memory is the most likely to be resident still.
    for (auto it = image_pool.rbegin(); it != image_pool.rend(); ++it) {
        if (it->key != key) {
            continue;
        }
        // What can throw comes first: image and views leave the pool together or not at all.
        image_pool_proven.insert(it->hash);
        NoteImagePoolTake(it->hash);
        if (views != nullptr) {
            views->Absorb(std::move(it->views));
        } else {
            it->views.Clear();
        }
        vk::Image image = std::move(it->image);
        image_pool_bytes -= it->bytes;
        image_pool.erase(std::next(it).base());
        ++image_pool_taken;
        return image;
    }
    ++image_pool_missed;
    return vk::Image{};
}

void TextureCacheRuntime::PoolImage(const ImagePoolKey& key, vk::Image image, u64 bytes,
                                    ViewOnce::KeptViews<vk::ImageView>&& given_views) {
    ViewOnce::KeptViews<vk::ImageView> views = std::move(given_views); // destroyed before `image`
    if (!key.valid || !image || bytes > ImagePoolMaxBytes) {
        views.Clear(); // before `image` goes, at the return
        return;
    }
    const u64 hash = ImagePoolKeyHash(key);
    if (ghost_pools) [[unlikely]] {
        ghost_pools->Give(hash, bytes, image_pool_frame);
    }
    const u64 rule_cap = ImagePoolRuleCap();
    if (rule_cap != 0 && image_pool_bytes > rule_cap) {
        // EXP110 just turned on or lowered: the bulk goes by the plain loop, not the rule's walk.
        TrimImagePool(rule_cap);
    }
    image_pool.push_back(PooledImage{
        .key = key,
        .image = std::move(image),
        .bytes = bytes,
        .frame = image_pool_frame,
        .proven = image_pool_proven.contains(hash),
        .hash = hash,
        .views = std::move(views),
    });
    image_pool_bytes += bytes;
    ++image_pool_given;
    if (rule_cap != 0) {
        TrimImagePoolByRule(rule_cap);
    } else {
        TrimImagePool(FittedPoolCap());
    }
}

vk::Image TextureCacheRuntime::TakeStockedImage(const ImagePoolKey& key,
                                                const VkImageCreateInfo& ci,
                                                ViewOnce::KeptViews<vk::ImageView>* views) {
    const TargetStock::CreateInfo<ImagePoolKey> own{key, device.IsKhrImageFormatListSupported()};
    if (!TargetStock::Same(own.image, ci)) [[unlikely]] {
        ++target_stock_faults; // never learned and never given
        if (TargetLearn::Value() != 0) {
            target_learn.Mismatch(making_target);
        }
        return vk::Image{};
    }
    if (TargetLearn::Value() != 0) {
        return TakeLearnedImage(TargetLearn::ShapeOf(key, view_formats), views);
    }
    std::optional<vk::Image> image = target_stock.Take(key, making_target);
    return image ? std::move(*image) : vk::Image{};
}

vk::Image TextureCacheRuntime::TakeLearnedImage(const std::optional<TargetLearn::Shape>& shape,
                                                ViewOnce::KeptViews<vk::ImageView>* views) {
    if (!shape) {
        target_learn.Strange(making_target);
        return vk::Image{};
    }
    std::optional<LearnedImage> made = target_learn.Take(*shape, making_target);
    if (!made || !made->image) { // none, or an empty one that only counts
        return vk::Image{};
    }
    if (views != nullptr) {
        views->Absorb(std::move(made->views));
    } else {
        made->views.Clear(); // before `image` goes to the caller
    }
    vk::Image image = std::move(made->image);
    target_learn.Made(*image, image.GetMemoryBlock().size, 0);
    return image;
}

void TextureCacheRuntime::NoteStockMiss(const ImagePoolKey& key, const vk::Image& image, u64 ns) {
    const bool on_card = image && !image.IsUnbacked() && image.IsDeviceLocal();
    const u64 bytes = on_card ? image.GetMemoryBlock().size : 0;
    if (TargetLearn::Value() != 0) {
        target_learn.Made(*image, bytes, ns);
    } else if (on_card) {
        target_stock.Made(key, bytes);
    }
}

bool TextureCacheRuntime::RoomForStock(u64 more) {
    const u64 budget = device.GetDeviceMemoryBudget();
    const u64 usage =
        device.GetDeviceMemoryUsage() + device.KeptBlockBytes() + device.GetDeviceMemorySlack();
    return usage + more + budget / 4 <= budget;
}

void TextureCacheRuntime::OpenLearnedPictures(const std::filesystem::path& file) {
    const std::array<u32, 4> card{device.GetVendorID(), device.GetDeviceID(),
                                  device.GetDriverVersion(),
                                  device.IsKhrImageFormatListSupported() ? 1U : 0U};
    target_learn.Open(file, TargetLearn::StampOf(card, view_formats));
    LOG_INFO(Render_Vulkan,
             "Pictures learned (HEADCHI_TARGET_LEARN={}): run {} of the list, {} bursts from "
             "earlier runs, {} pictures to be ready before the next one",
             TargetLearn::Value(), target_learn.Bursts().Run(), target_learn.FromFile(),
             target_learn.Planned());
}

TextureCacheRuntime::LearnedImage TextureCacheRuntime::MakeLearnedImage(
    const TargetLearn::Want& want) {
    LearnedImage made;
    const std::optional<ImagePoolKey> key =
        TargetLearn::KeyOf<ImagePoolKey>(want.shape, view_formats);
    if (!key) {
        return made;
    }
    const TargetStock::CreateInfo<ImagePoolKey> ci{*key, device.IsKhrImageFormatListSupported()};
    made.image = memory_allocator.TryCreateImage(ci.image);
    if (!made.image || made.image.IsUnbacked() || !made.image.IsDeviceLocal()) {
        return LearnedImage{};
    }
    if (ViewOnce::Mode() == 0) {
        return made; // nothing would take the views
    }
    for (const TargetLearn::ViewShape& shape : want.Views()) {
        const ViewOnce::ViewKey view_key = TargetLearn::ViewKeyOf(shape, *made.image);
        const ViewOnce::CreateInfo view_ci{view_key};
        vk::ImageView view = SpentViews::Timed(
            [&] { return device.GetLogical().CreateImageView(view_ci.view); });
        if (ViewOnce::CheckOn()) [[unlikely]] {
            ViewOnce::g_ledger.Made(*view, view_key);
            ViewOnce::g_ledger.Waits(*view, 0); // the card never used it
        }
        target_learn_views += made.views.Add(view_key, view) ? 1 : 0;
    }
    return made;
}

void TextureCacheRuntime::MakeLearnedAhead() {
    const TargetLearn::Want* const next = target_learn.Next();
    if (next == nullptr) {
        return;
    }
    // The driver is asked for the room once in 16 pictures, as in TickTargetStock.
    if (target_stock_made % 16 == 0 || !target_stock_room) {
        const u64 limit = target_learn.Limit();
        target_stock_room = RoomForStock(limit - (std::min)(limit, target_learn.Bytes()));
    }
    if (!target_stock_room) {
        target_learn.Pause(); // asks again after it
        return;
    }
    const TargetLearn::Want want = *next;
    if (TargetLearn::Value() < 0) {
        target_learn.Put(want.shape, LearnedImage{}, want.Bytes());
        ++target_stock_made;
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    LearnedImage made;
    try {
        made = MakeLearnedImage(want);
    } catch (const vk::Exception& error) {
        LOG_WARNING(Render_Vulkan, "Pictures learned: a view failed: {}", error.what());
    }
    if (made.image) {
        const u64 bytes = made.image.GetMemoryBlock().size;
        target_learn.Put(want.shape, std::move(made), bytes);
        ++target_stock_made;
    } else {
        target_learn.Drop();
    }
    const u64 ns = SpentViews::NsSince(start);
    target_stock_ns += ns;
    target_stock_longest_ns = (std::max)(target_stock_longest_ns, ns);
}

void TextureCacheRuntime::TickTargetLearn(bool drop) {
    const long value = TargetLearn::Value();
    const auto memory = [this, value] {
        return fmt::format("{} {} of {} planned pictures, {} MiB of card memory (at most {}, most "
                           "so far {})",
                           value < 0 ? "would hold at most" : "holds", target_learn.Pictures(),
                           target_learn.Planned(), target_learn.Bytes() >> 20,
                           target_learn.Limit() >> 20, target_learn.MostBytes() >> 20);
    };
    if (drop) {
        target_learn.Drop();
    }
    if (const auto asked = target_learn.Tick(); asked && target_stock_busy_frames++ < 256) {
        LOG_INFO(Render_Vulkan,
                 "Pictures learned (HEADCHI_TARGET_LEARN={}) busy frame {}: {} pictures the pool "
                 "did not have, {} for render targets; {}{} ready, {} planned but none ready, {} "
                 "not planned, {} the list can't hold, {} whose create info did not match (must be "
                 "0); {:.2f} ms making those not ready; {} plain views, {} ready; after it the "
                 "stock {}",
                 value, image_pool_frame, asked->images, asked->targets,
                 value < 0 ? "at most " : "", asked->ready, asked->out, asked->Unplanned(),
                 asked->strange, asked->wrong, static_cast<f64>(asked->make_ns) / 1e6,
                 asked->views, asked->views_ready, memory());
    }
    if (!target_learn.LetGoOne()) {
        MakeLearnedAhead();
    }
    if (image_pool_frame % 1800 == 0) {
        target_learn.SaveBeside();
    }
    if (image_pool_frame % 600 == 0) {
        LOG_INFO(Render_Vulkan,
                 "Pictures learned (HEADCHI_TARGET_LEARN={}): {}; run {} of the list, {} bursts in "
                 "it, {} of them from earlier runs, {} reached; since the start {} {} ahead in "
                 "{:.1f} ms (longest {:.2f}) with {} views, {} given out, {} let go unused, {} "
                 "asked for that the list can't hold, create infos that did not match {} (must be "
                 "0)",
                 value, memory(), target_learn.Bursts().Run(), target_learn.Bursts().Size(),
                 target_learn.FromFile(), target_learn.Bursts().Reached(), target_stock_made,
                 value < 0 ? "counted as made" : "made", static_cast<f64>(target_stock_ns) / 1e6,
                 static_cast<f64>(target_stock_longest_ns) / 1e6, target_learn_views,
                 target_learn.Given(), target_learn.LetGo(), target_learn.StrangeOnes(),
                 target_stock_faults);
    }
}

void TextureCacheRuntime::TickTargetStock(bool drop) {
    const bool real = TargetStock::Mode() == 1;
    const auto memory = [this] {
        return TargetStock::MemoryText(TargetStock::Mode(), target_stock.Pictures(),
                                       target_stock.Bytes(), target_stock.MostBytes());
    };
    if (drop) {
        target_stock.Drop();
    }
    if (const auto asked = target_stock.Tick(); asked && target_stock_busy_frames++ < 256) {
        LOG_INFO(Render_Vulkan,
                 "Target stock (HEADCHI_TARGET_STOCK={}) busy frame {}: {} pictures the pool did "
                 "not have, {} for render targets; {}, {} of a known shape but none ready, {} of an "
                 "unknown shape; after it the stock {}",
                 TargetStock::Mode(), image_pool_frame, asked->images, asked->targets,
                 TargetStock::ReadyText(TargetStock::Mode(), asked->ready), asked->out,
                 asked->unknown, memory());
    }
    if (const ImagePoolKey* const next = target_stock.Next(); next != nullptr) {
        // Only with plenty of card memory left: a quarter of the budget besides a full stock. The
        // driver is asked for it once in 16 pictures.
        if (target_stock_made % 16 == 0 || !target_stock_room) {
            target_stock_room = RoomForStock(decltype(target_stock)::MaxBytes);
        }
        if (!target_stock_room) {
            target_stock.Drop(); // asks again after its pause
        } else if (!real) {
            target_stock.Put(*next, vk::Image{});
            ++target_stock_made;
        } else {
            const auto start = std::chrono::steady_clock::now();
            const ImagePoolKey key = *next;
            const TargetStock::CreateInfo<ImagePoolKey> ci{key,
                                                           device.IsKhrImageFormatListSupported()};
            vk::Image image = memory_allocator.TryCreateImage(ci.image);
            if (image && !image.IsUnbacked() && image.IsDeviceLocal()) {
                target_stock.Put(key, std::move(image));
                ++target_stock_made;
            } else {
                target_stock.Drop();
            }
            const u64 ns = SpentViews::NsSince(start);
            target_stock_ns += ns;
            target_stock_longest_ns = (std::max)(target_stock_longest_ns, ns);
        }
    }
    if (image_pool_frame % 600 == 0) {
        LOG_INFO(Render_Vulkan,
                 "Target stock (HEADCHI_TARGET_STOCK={}): {}; knows {} shapes; since the start {} "
                 "{} ahead in {:.1f} ms (longest {:.2f}), create infos that did not match {} (must "
                 "be 0)",
                 TargetStock::Mode(), memory(), target_stock.Shapes(), target_stock_made,
                 real ? "made" : "counted as made",
                 static_cast<f64>(target_stock_ns) / 1e6,
                 static_cast<f64>(target_stock_longest_ns) / 1e6, target_stock_faults);
    }
}

void TextureCacheRuntime::NoteImagePoolTake(u64 hash) {
    const auto [it, added] = image_pool_shapes.try_emplace(hash);
    it->second.takes += 1;
    it->second.last_take = image_pool_frame;
    if (!added || image_pool_shapes.size() < ImagePoolShapesMax) {
        return;
    }
    // Bound (~64 bytes a shape): at ImagePoolShapesMax keep the ImagePoolShapesKeep most recently
    // taken, so one pass per ~1,000 new shapes. A dropped shape's pooled entries count as never
    // taken again (first to go); it was among the least recently taken of all shapes.
    std::vector<u64> last_takes;
    last_takes.reserve(image_pool_shapes.size());
    for (const auto& [shape_hash, shape] : image_pool_shapes) {
        last_takes.push_back(shape.last_take);
    }
    const size_t drop = image_pool_shapes.size() - ImagePoolShapesKeep;
    std::nth_element(last_takes.begin(), last_takes.begin() + drop, last_takes.end());
    const u64 keep_from = last_takes[drop];
    std::erase_if(image_pool_shapes,
                  [keep_from](const auto& entry) { return entry.second.last_take < keep_from; });
}

u64 TextureCacheRuntime::ImagePoolRuleCap() {
    const int rule = VideoCore::Nx2Debug::Experiment(110);
    if (rule <= 0) {
        return 0;
    }
    return rule == 1 ? u64{512} << 20 : u64{static_cast<u32>(rule)} << 20;
}

u64 TextureCacheRuntime::IdleDestroyBytes() {
    std::scoped_lock lock{idle_destroy_mutex};
    return idle_destroy_bytes;
}

void TextureCacheRuntime::TrimImagePoolByRule(u64 max_bytes) {
    // EXP110 (fable52_answer_stall3 3, the ghost's "unproven first + takes"): the pool and EXP99's
    // idle backlog share the cap, so the pool may hold the cap less what waits to be destroyed.
    const u64 backlog = IdleDestroyBytes();
    const u64 target = max_bytes - std::min(max_bytes, backlog);
    while (!image_pool.empty() && image_pool_bytes > target) {
        // Oldest first, the first entry whose shape was never taken goes; failing that the one
        // with the fewest takes, then the least recent take, then the oldest (strict compares
        // keep the earlier). Proof is looked up now, per shape, not stored at PoolImage time.
        auto victim = image_pool.end();
        const PoolShape* victim_shape = nullptr;
        for (auto it = image_pool.begin(); it != image_pool.end(); ++it) {
            const auto found = image_pool_shapes.find(it->hash);
            if (found == image_pool_shapes.end()) {
                victim = it;
                break;
            }
            const PoolShape& shape = found->second;
            if (victim == image_pool.end() || shape.takes < victim_shape->takes ||
                (shape.takes == victim_shape->takes &&
                 shape.last_take < victim_shape->last_take)) {
                victim = it;
                victim_shape = &shape;
            }
        }
        image_pool_bytes -= victim->bytes;
        DropPooledImage(*victim);
        image_pool.erase(victim);
        ++image_pool_evicted;
    }
}

u64 TextureCacheRuntime::ImagePoolKeyHash(const ImagePoolKey& key) noexcept {
    u64 hash = 0xcbf29ce484222325ULL;
    const auto mix = [&hash](u64 value) {
        hash ^= value;
        hash *= 0x100000001b3ULL;
    };
    mix(key.flags);
    mix(key.type);
    mix(key.format);
    mix(key.width);
    mix(key.height);
    mix(key.depth);
    mix(key.levels);
    mix(key.layers);
    mix(key.samples);
    mix(key.tiling);
    mix(key.usage);
    mix(reinterpret_cast<uintptr_t>(key.view_formats));
    mix(key.view_format_count);
    return hash;
}

u64 TextureCacheRuntime::ImagePoolCap() {
    // EXP110 sets its own cap (a lowered one applies at TickFrame by the plain oldest-first loop).
    if (const u64 rule_cap = ImagePoolRuleCap(); rule_cap != 0) {
        return rule_cap;
    }
    // EXP66 (live, MiB, 0 = the built-in cap): the owner sees device memory jump ~0.8 GB while an
    // NPC passes, ~500 MiB of it this pool at its cap (fable_answer_npcdips).
    if (const int mib = VideoCore::Nx2Debug::Experiment(66); mib > 0) {
        return u64{static_cast<u32>(mib)} << 20;
    }
    return VideoCore::Nx2Debug::Experiment(42) >= 2 ? ImagePoolMaxBytesDedicated : ImagePoolMaxBytes;
}

void TextureCacheRuntime::UpdatePoolFitCap() {
    // The texture cache counts pooled images as free memory, so its thresholds (set from the
    // budget) leave the pool out: at its built-in cap (EXP66, 1 GiB) next to a full cache the
    // process passed the budget of a small card (6 GB: budget ~5 GiB, critical ~4.2 GiB + the
    // pool), and Windows moved memory to system RAM or an image failed and the whole pool was
    // dropped at once. With FRITCHII_VRAM_POOL_FIT the pool holds at most what the rest of the
    // process leaves under the budget less the cache's margin (1/8 of it, at most 1 GiB). Large
    // cards keep the built-in cap: 16 GB card at the market, ~7.7 GiB of room for a 1 GiB cap.
    const u64 budget = device.GetDeviceMemoryBudget();
    if (budget == 0) {
        pool_fit_cap = ~u64{0};
        pool_floor_bytes = 0;
        return;
    }
    // What the driver counts: the live usage (pool included) plus the kept blocks and the unused
    // space in the allocators' blocks, which GetDeviceMemoryUsage leaves out.
    const u64 usage = device.GetDeviceMemoryUsage() + device.KeptBlockBytes() +
                      device.GetDeviceMemorySlack();
    const u64 others = usage - (std::min)(usage, image_pool_bytes);
    const u64 margin = (std::min)(budget / 8, u64{1} << 30);
    const u64 ceiling = budget - (std::min)(budget, margin);
    pool_fit_cap = ceiling > others ? ceiling - others : 0;
    // FRITCHII_VRAM_POOL_FLOOR (live, default 1, 0 off): past the budget the fit gave 0, for as
    // long as the card stayed over. Castle Town on a simulated 4 GB card: every render target
    // given to the pool was destroyed on the spot and none taken (0 taken, 2,800-5,400 missed,
    // 640-2,400 given and evicted per 600 frames; 16 GB card: ~640 taken, 20-50 missed). The
    // targets of a frame come back within a few frames, so a small pool of them costs little more
    // than the images in flight would. 1/24 of the budget, 64 to 192 MiB, each waiting 16 frames.
    pool_floor_bytes = VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_vram_pool_floor,
                                                        "FRITCHII_VRAM_POOL_FLOOR", 1) > 0
                           ? std::clamp(budget / 24, u64{64} << 20, u64{192} << 20)
                           : 0;
    pool_fit_budget = budget;
    pool_fit_others = others;
    pool_fit_lowest = (std::min)(pool_fit_lowest, pool_fit_cap);
}

void TextureCacheRuntime::SampleVramReport() {
    // FRITCHII_VRAM_REPORT (live, default 0): every 30 frames the main device-local heap's usage
    // against its budget as the driver reports them (what decides whether Windows moves memory
    // to system RAM, the fps cliff of a full card), one line every 600 frames.
    if (VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_vram_report,
                                         "FRITCHII_VRAM_REPORT") == 0) {
        vram_report_frames = vram_report_samples = vram_report_over = 0;
        vram_report_peak_usage = vram_report_peak_over = 0;
        vram_report_seen_pressure = memory_allocator.MemoryPressureEvents();
        vram_report_seen_failed = memory_allocator.FailedImages();
        return;
    }
    const u32 frame = vram_report_frames++;
    if (frame % 30 == 0) {
        u64 usage{};
        u64 budget{};
        if (device.MainHeapUsage(usage, budget)) {
            ++vram_report_samples;
            vram_report_last_budget = budget;
            vram_report_peak_usage = (std::max)(vram_report_peak_usage, usage);
            if (usage > budget) {
                ++vram_report_over;
                vram_report_peak_over = (std::max)(vram_report_peak_over, usage - budget);
            }
        }
    }
    if (frame % 600 != 599) {
        return;
    }
    u64 usage{};
    u64 budget{};
    device.MainHeapUsage(usage, budget);
    const u32 pressure = memory_allocator.MemoryPressureEvents();
    const u32 failed = memory_allocator.FailedImages();
    LOG_INFO(Render_Vulkan,
             "VRAM fit (FRITCHII_VRAM_REPORT) last 600 frames: main heap {} of {} MiB budget now, "
             "peak {} MiB; over the budget in {} of {} samples (most {} MiB over); image pool {} "
             "MiB (cap {} MiB), kept blocks {} MiB, block slack {} MiB; staging upload {} download "
             "{} device {} MiB, stream {} MiB; {} memory pressure events, {} failed images",
             usage >> 20, budget >> 20, vram_report_peak_usage >> 20, vram_report_over,
             vram_report_samples, vram_report_peak_over >> 20, image_pool_bytes >> 20,
             FittedPoolCap() >> 20, device.KeptBlockBytes() >> 20,
             device.GetDeviceMemorySlack() >> 20,
             staging_buffer_pool.CachedBytes(MemoryUsage::Upload) >> 20,
             staging_buffer_pool.CachedBytes(MemoryUsage::Download) >> 20,
             staging_buffer_pool.CachedBytes(MemoryUsage::DeviceLocal) >> 20,
             staging_buffer_pool.StreamBufferBytes() >> 20, pressure - vram_report_seen_pressure,
             failed - vram_report_seen_failed);
    // Where the main heap's usage sits: each allocator's blocks against what is allocated in
    // them (their difference is the block slack), and what the driver holds outside both
    // (pipelines, descriptor and command memory, the swapchain, its own reservations).
    {
        const size_t heap = device.GetMainHeap();
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> main_budgets{};
        vmaGetHeapBudgets(device.GetAllocator(), main_budgets.data());
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> buffer_budgets{};
        if (device.HasSplitAllocators()) {
            device.BufferHeapBudgets(buffer_budgets.data());
        }
        const VmaStatistics& images = main_budgets[heap].statistics;
        const VmaStatistics& buffers = buffer_budgets[heap].statistics;
        const u64 blocks = images.blockBytes + buffers.blockBytes;
        LOG_INFO(Render_Vulkan,
                 "VRAM split (FRITCHII_VRAM_REPORT): main allocator blocks {} MiB ({} MiB "
                 "allocated, {} allocations), buffer allocator blocks {} MiB ({} MiB allocated, "
                 "{} allocations), outside the allocators {} MiB; small card profile {} "
                 "(FRITCHII_SMALL_CARD={}, parts {:#x})",
                 images.blockBytes >> 20, images.allocationBytes >> 20, images.allocationCount,
                 buffers.blockBytes >> 20, buffers.allocationBytes >> 20,
                 buffers.allocationCount, (usage - (std::min)(usage, blocks)) >> 20,
                 VideoCore::SmallCard::Active() ? "on" : "off", VideoCore::SmallCard::Mode(),
                 VideoCore::SmallCard::Parts());
    }
    vram_report_samples = vram_report_over = 0;
    vram_report_peak_usage = vram_report_peak_over = 0;
    vram_report_seen_pressure = pressure;
    vram_report_seen_failed = failed;
}

void TextureCacheRuntime::TickVramTrim() {
    // FRITCHII_VRAM_TRIM (live, default 1 = auto: 90 with the small card profile on, else off;
    // 0 off; 2-100 = percent of the budget, on any card): every 60 frames, while the main heap's
    // usage is at or above that share of its budget, each allocator gives back the empty block
    // VMA keeps in each block vector (each memory type's default blocks and the depth, colour,
    // sparse and buffer pools: up to 32-64 MiB each). VMA frees them by itself only once the
    // usage passed the budget, when Windows may already be moving memory to system RAM. The
    // memory held nothing; the cost is a driver allocation if that vector needs a block again.
    if (vram_trim_frames++ % 60 != 0) {
        return;
    }
    const int value = VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_vram_trim,
                                                       "FRITCHII_VRAM_TRIM", 1);
    u64 percent = 0;
    if (value == 1) {
        percent = VideoCore::SmallCard::Active() ? 90 : 0;
    } else if (value >= 2) {
        percent = (std::min)(static_cast<u64>(value), u64{100});
    }
    if (percent == 0) {
        return;
    }
    u64 usage{};
    u64 budget{};
    if (!device.MainHeapUsage(usage, budget) || budget == 0 || usage * 100 < budget * percent) {
        return;
    }
    const u32 heap = static_cast<u32>(device.GetMainHeap());
    const u64 main = TrimEmptyBlocks(device, device.GetAllocator(), heap);
    u64 buffers = 0;
    // The buffer allocator only on its user's thread (memory stage spec 5.3); at
    // FRITCHII_MEMSTAGE_THREAD=1 it is trimmed when the back holds it at this point.
    if (device.HasSplitAllocators() && VideoCommon::MemoryStageLink::IsCacheUser()) {
        buffers = TrimEmptyBlocks(device, device.GetBufferAllocator(), heap);
    }
    if (main + buffers == 0) {
        return;
    }
    ++vram_trim_events;
    vram_trim_bytes += main + buffers;
    const auto now = std::chrono::steady_clock::now();
    if (vram_trim_events > 8 && now - vram_trim_logged < std::chrono::seconds{10}) {
        return;
    }
    vram_trim_logged = now;
    LOG_INFO(Render_Vulkan,
             "VRAM trim (FRITCHII_VRAM_TRIM at {}% of the budget): main heap {} of {} MiB, gave "
             "back {} MiB of empty blocks (main allocator {} MiB, buffer allocator {} MiB); "
             "session {} MiB in {} trims",
             percent, usage >> 20, budget >> 20, (main + buffers) >> 20, main >> 20,
             buffers >> 20, vram_trim_bytes >> 20, vram_trim_events);
}

void TextureCacheRuntime::DropPooledImage(PooledImage& entry) {
    entry.views.Clear(); // HEADCHI_VIEW_ONCE=2: before the image, wherever that is destroyed
    vk::Image image = std::move(entry.image);
    const u64 bytes = entry.bytes;
    // EDEN_NX2_EXP99 (live, 0 = off; fable52_answer_chicken 1): an evicted pool image is
    // destroyed on the image free thread instead of here, on the GPU back thread at the frame's
    // end (OoT's per-NPC depth targets: ~3 a frame while a chicken passes, 1-4.7 ms stalls).
    // The GPU finished with pooled images before they were pooled (IsFree), so no ordering.
    // EXP99 = 1: the back destroys it when it next has nothing to do (RasterizerVulkan's split
    // idle hook), on its own thread, so VMA stays externally synchronized; the free thread
    // (2, needs EDEN_NX2_ASYNC_IMAGE_FREE=1) fought the back for VMA's and the driver's locks.
    const int exp99 = VideoCore::Nx2Debug::Experiment(99);
    if (exp99 == 1) {
        std::scoped_lock lock{idle_destroy_mutex};
        // Bounded by device memory, not count (Fable after: 64 filled in ~23 frames of a pass).
        // EXP110: 128 MiB, inside the cap it shares with the pool (fable52_answer_stall3 3).
        const u64 bound = ImagePoolRuleCap() != 0 ? u64{128} << 20 : u64{512} << 20;
        if (idle_destroy_bytes + bytes <= bound) {
            idle_destroy_bytes += bytes;
            idle_destroys.emplace_back(std::move(image), bytes);
            ++image_pool_dropped_async;
            return;
        }
    }
    if (exp99 == 2 && image_free_queue.Enabled() &&
        image_free_queue.PendingBytes() <= ImageFreeQueue::MaxPendingBytes) {
        image_free_queue.AddBare(std::move(image), bytes);
        ++image_pool_dropped_async;
        return;
    }
    ++image_pool_dropped_here;
    VideoCommon::Nx2Profile::Scope destroy_scope{VideoCommon::Nx2Profile::Zone::PoolDestroyHere};
    DestroyPoolImage(image, pool_destroy_here_timing);
}

void TextureCacheRuntime::DestroyPoolImage(vk::Image& image, PoolDestroyTiming& timing) {
    if (!Vulkan::MemoryAllocator::ImageTimingEnabled()) [[likely]] {
        image = vk::Image{};
        return;
    }
    const vk::Image::DestroyTiming split = image.DestroyTimed();
    ++timing.images;
    timing.destroy_ns += split.destroy_ns;
    timing.free_ns += split.free_ns;
    timing.blocks_freed += split.block_freed ? 1 : 0;
}

void TextureCacheRuntime::DestroyIdlePooledImages(u32 max) {
    VideoCommon::Nx2Profile::Scope destroy_scope{VideoCommon::Nx2Profile::Zone::PoolDestroyIdle};
    image_pool_dropped_idle += DestroyPooledBacklog(max, "back: idle pool destroy", false);
}

u32 TextureCacheRuntime::DestroyPooledBacklog(u32 max, const char* span_name, bool frame_end) {
    u32 destroyed = 0;
    for (; destroyed < max; ++destroyed) {
        vk::Image image;
        {
            std::scoped_lock lock{idle_destroy_mutex};
            if (idle_destroys.empty()) {
                break;
            }
            image = std::move(idle_destroys.front().first);
            idle_destroy_bytes -= idle_destroys.front().second;
            idle_destroys.pop_front();
        }
        Common::Nx2Timeline::Span span{span_name};
        DestroyPoolImage(image, frame_end ? pool_destroy_frame_end_timing
                                          : pool_destroy_idle_timing);
    }
    return destroyed;
}

void TextureCacheRuntime::TrimImagePool(u64 max_bytes) {
    while (!image_pool.empty() && image_pool_bytes > max_bytes) {
        image_pool_bytes -= image_pool.front().bytes;
        DropPooledImage(image_pool.front());
        image_pool.pop_front();
        ++image_pool_evicted;
    }
}

ImageFreeQueue::ImageFreeQueue(bool enabled_) : enabled{enabled_} {
    if (!enabled) {
        return;
    }
    LOG_INFO(Render_Vulkan, "Deleted images are destroyed on their own thread "
                            "(EDEN_NX2_ASYNC_IMAGE_FREE, 0 turns it off)");
    thread = std::jthread([this](std::stop_token stop_token) { Run(stop_token); });
}

ImageFreeQueue::~ImageFreeQueue() {
    Submit();
    if (thread.joinable()) {
        // Run destroys everything submitted before it sees the stop.
        thread.request_stop();
        thread.join();
    }
    // Without a thread (never started), the queue's images are destroyed here, with the members.
}

void ImageFreeQueue::Add(std::unique_ptr<Image> image, u64 bytes) {
    pending_bytes.fetch_add(bytes, std::memory_order_relaxed);
    batch.emplace_back(std::move(image), bytes);
}

void ImageFreeQueue::AddBare(vk::Image image, u64 bytes) {
    pending_bytes.fetch_add(bytes, std::memory_order_relaxed);
    bare_batch.emplace_back(std::move(image), bytes);
}

void ImageFreeQueue::Submit() {
    if (batch.empty() && bare_batch.empty()) {
        return;
    }
    {
        std::scoped_lock lock{mutex};
        std::move(bare_batch.begin(), bare_batch.end(), std::back_inserter(bare_queue));
        bare_batch.clear();
        if (queue.empty()) {
            queue.swap(batch);
        } else {
            std::move(batch.begin(), batch.end(), std::back_inserter(queue));
            batch.clear();
        }
    }
    cv.notify_one();
}

void ImageFreeQueue::Run(std::stop_token stop_token) {
    Common::SetCurrentThreadName("ImageFree");
    // Off the GPU threads' cores and below them: falling behind only holds memory a little
    // longer (MaxPendingBytes bounds it).
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    Common::SetCurrentThreadToBackgroundWork();
    std::vector<Entry> work;
    std::vector<BareEntry> bare_work;
    while (true) {
        {
            std::unique_lock lock{mutex};
            cv.wait(lock, stop_token, [this] { return !queue.empty() || !bare_queue.empty(); });
            if (queue.empty() && bare_queue.empty()) {
                return; // stop requested, nothing left
            }
            work.swap(queue);
            bare_work.swap(bare_queue);
        }
        for (BareEntry& entry : bare_work) {
            entry.first = vk::Image{};
            pending_bytes.fetch_sub(entry.second, std::memory_order_release);
        }
        bare_work.clear();
        // Oldest first, in the order the GPU finished with them.
        for (Entry& entry : work) {
            entry.first.reset();
            pending_bytes.fetch_sub(entry.second, std::memory_order_release);
        }
        work.clear();
    }
}

void TextureCacheRuntime::FreeImageLater(Image& image) {
    if (!image_free_queue.Enabled() ||
        image_free_queue.PendingBytes() > ImageFreeQueue::MaxPendingBytes) {
        return;
    }
    const std::optional<u64> bytes = image.PrepareForAsyncFree();
    if (!bytes) {
        return;
    }
    image_free_queue.Add(std::make_unique<Image>(std::move(image)), *bytes);
}

void TextureCacheRuntime::SubmitImageFrees() {
    image_free_queue.Submit();
}

void TextureCacheRuntime::TickSpentViews() {
    if (SpentViews::Enabled()) [[unlikely]] {
        spent_views.Tick([this](u64 tick) { return scheduler.IsFree(tick); }, spent_view_counts);
    }
    if (!SpentViews::Log() || ++spent_view_log_frames < 600) [[likely]] {
        return;
    }
    spent_view_log_frames = 0;
    const auto c = std::exchange(spent_view_counts, SpentViews::Counts{});
    const u64 calls = SpentViews::g_price.calls.exchange(0, std::memory_order_relaxed);
    const u64 ns = SpentViews::g_price.ns.exchange(0, std::memory_order_relaxed);
    // Counted at vkDestroyImage, by a record that knows nothing of the queue.
    const std::string outlived =
        ViewOnce::CheckOn() ? fmt::format("{}", ViewOnce::g_ledger.Read().left_waiting)
                            : std::string{"not checked (HEADCHI_VIEW_CHECK=0)"};
    LOG_INFO(Render_Vulkan,
             "Spent views (HEADCHI_SPENT_VIEWS={}, HEADCHI_VIEW_ONCE={}) last 600 frames: {} views "
             "of pictures made in {:.2f} ms, {:.1f} us each; decode views let go {} of {} pictures, "
             "destroyed {} in {:.2f} ms, gone with their picture {}, waiting {}, made again {}, "
             "pictures without room {}; must be 0: used after they were let go {}, views waiting "
             "when their image was destroyed (since the start) {}",
             SpentViews::Enabled() ? 1 : 0, ViewOnce::Mode(), calls, static_cast<f64>(ns) / 1e6,
             calls != 0 ? static_cast<f64>(ns) / 1e3 / static_cast<f64>(calls) : 0.0, c.let_go,
             c.pictures, c.destroyed, static_cast<f64>(c.destroy_ns) / 1e6, c.with_picture,
             spent_views.Waiting(), c.again, c.kept, c.faults, outlived);
}

void TextureCacheRuntime::TickFrame() {
    TickBc7();
    ++image_pool_frame;
    ViewOnce::TickCheck();
    if (AstcViews::Stats() && astc_view_counts.Active()) [[unlikely]] {
        const auto c = std::exchange(astc_view_counts, AstcViews::Counts{});
        LOG_INFO(Render_Vulkan,
                 "ASTC mip views frame {} (HEADCHI_ASTC_VIEW_OVERLAP={}): eager {} deferred {} "
                 "worker {} local {} avoided {} off Render {} deleted unused {} requested {} "
                 "batches {} accepted {} failed {} ns eager {} queue {} worker {} overlap {} "
                 "join {} local {}",
                 image_pool_frame, AstcViews::Enabled() ? 1 : 0, c.eager, c.deferred, c.worker,
                 c.local, c.Avoided(), c.OffRender(), c.unused, c.requested, c.batches, c.accepted,
                 c.failed, c.eager_ns, c.queue_ns, c.worker_ns, c.overlap_ns, c.join_ns, c.local_ns);
    }
    TickSpentViews();
    {
        // On the timeline (fable52_answer_chicken): the pool's evictions at the frame's end.
        Common::Nx2Timeline::Span pool_span{"back: image pool tick"};
        // EXP42's pool: images older than ImagePoolMaxFrames go, and all of them when the
        // switch is off or device memory ran short (an image did not fit or could not be made).
        const u32 pressure = memory_allocator.MemoryPressureEvents();
        const u32 failed = memory_allocator.FailedImages();
        const bool image_failed = failed != image_pool_seen_failed;
        const bool short_of_memory = pressure != image_pool_seen_pressure || image_failed;
        image_pool_seen_pressure = pressure;
        image_pool_seen_failed = failed;
        // FRITCHII_KEEP_BLOCKS: kept blocks go before any pooled image, then one is trimmed a
        // frame while they hold more than the cap and the budget's limit allow.
        // FRITCHII_VRAM_BUDGET_MODE: while the texture cache's live budget cap binds, kept blocks
        // are memory the driver counts against a budget that is already short.
        if (short_of_memory || budget_pressure) {
            device.ReleaseKeptBlocks();
        }
        device.TickKeptBlocks();
        // FRITCHII_VRAM_POOL_FIT (live, default 0): the pool's cap follows the room under the
        // budget, re-read every 30 frames. Also while the budget cap binds (budget_pressure):
        // deleted images went to the pool, so its memory stayed counted, and the cap went on down.
        if (!budget_pressure &&
            VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_vram_pool_fit,
                                             "FRITCHII_VRAM_POOL_FIT") == 0) {
            pool_fit_cap = ~u64{0};
            pool_floor_bytes = 0;
            pool_fit_frames = 0;
        } else if (pool_fit_frames++ % 30 == 0) {
            UpdatePoolFitCap();
        }
        // FRITCHII_SMALL_CARD (part Pool): the pool held 850-1000 MiB of deleted render targets at
        // the market (EXP66 = 1024), a seventh of an 8 GB card's budget and a fifth of a 6 GB
        // one's. On a small card it gets 1/16 of the budget (~450 MiB on 8 GB, ~340 on 6 GB, at
        // least 256), trimmed oldest first as before; the cache's part Fit counts what it holds.
        if (!VideoCore::SmallCard::On(VideoCore::SmallCard::Pool)) {
            small_pool_cap = ~u64{0};
            small_pool_frames = 0;
        } else if (small_pool_frames++ % 30 == 0) {
            const u64 budget = device.GetDeviceMemoryBudget();
            small_pool_cap = budget != 0 ? (std::max)(budget / 16, u64{256} << 20) : ~u64{0};
        }
        SampleVramReport();
        TickVramTrim();
        const int pool_switch = VideoCore::Nx2Debug::Experiment(42);
        // FRITCHII_VRAM_POOL_FLOOR: an image refused by the budget halves the pool, one that could
        // not be made at all empties it. On a card that stays over budget refusals keep coming,
        // and emptying the pool at each one is the flush the floor is there to stop.
        if (pool_switch == 0 || image_failed || (short_of_memory && pool_floor_bytes == 0)) {
            TrimImagePool(0);
            if (ghost_pools) [[unlikely]] {
                ghost_pools->Clear();
            }
        } else if (short_of_memory) {
            TrimImagePool(FittedPoolCap() / 2);
        } else {
            TrimImagePool(FittedPoolCap()); // a lowered EXP66 applies at once
        }
        // Only the floor keeps these: what is not taken back soon goes.
        if (pool_floor_bytes != 0 && pool_fit_cap < pool_floor_bytes) {
            while (!image_pool.empty() &&
                   image_pool_frame - image_pool.front().frame > ImagePoolFloorFrames) {
                image_pool_bytes -= image_pool.front().bytes;
                DropPooledImage(image_pool.front());
                image_pool.pop_front();
                ++image_pool_evicted;
            }
        }
        // EDEN_NX2_EXP82 (live, frames, 0 = off; fable52_answer_after7778 1): proven entries (a
        // shape taken from the pool before) stay this many frames instead of ImagePoolMaxFrames.
        // OoT's per-NPC depth targets are sized by screen bounds, so a size comes back later
        // than 180 frames; the daytime market made one ~8 times a second at 0.2-2.3 ms each.
        // Unproven entries still leave at ImagePoolMaxFrames; the byte cap still applies.
        const int proven_switch = VideoCore::Nx2Debug::Experiment(82);
        const u64 proven_frames = proven_switch > 0 ? static_cast<u64>(proven_switch)
                                                    : ImagePoolMaxFrames;
        // EXP110: proof is the shape's, looked up now (an entry pooled before its shape's first
        // take counts as proven once it is taken), and EXP65 is not applied (the ghost ran so).
        const bool rule = ImagePoolRuleCap() != 0;
        for (auto it = image_pool.begin(); it != image_pool.end();) {
            const u64 age = image_pool_frame - it->frame;
            if (age <= ImagePoolMaxFrames) {
                break; // oldest first: the rest are younger
            }
            const bool proven = rule ? image_pool_shapes.contains(it->hash) : it->proven;
            if (proven && age <= proven_frames) {
                ++it;
                continue;
            }
            image_pool_bytes -= it->bytes;
            DropPooledImage(*it);
            it = image_pool.erase(it);
            ++image_pool_evicted;
        }
        if (const int unproven_frames = VideoCore::Nx2Debug::Experiment(65);
            unproven_frames > 0 && !rule) {
            // Oldest first; proven entries stay for ImagePoolMaxFrames as before.
            for (auto it = image_pool.begin(); it != image_pool.end();) {
                if (image_pool_frame - it->frame <= static_cast<u64>(unproven_frames)) {
                    break;
                }
                if (it->proven) {
                    ++it;
                    continue;
                }
                image_pool_bytes -= it->bytes;
                DropPooledImage(*it);
                it = image_pool.erase(it);
                ++image_pool_evicted;
                ++image_pool_unproven_evicted;
            }
        }
        if (ghost_pools) [[unlikely]] {
            const int unproven_switch = VideoCore::Nx2Debug::Experiment(65);
            ghost_pools->Age(image_pool_frame, ImagePoolMaxFrames, proven_frames,
                             unproven_switch > 0 ? static_cast<u64>(unproven_switch) : 0);
        }
        // EXP110: past 64 MiB waiting, the idle backlog also loses two a frame end, so it stays
        // well inside its 128 MiB and the cap it shares with the pool.
        if (rule && IdleDestroyBytes() > (u64{64} << 20)) {
            VideoCommon::Nx2Profile::Scope destroy_scope{
                VideoCommon::Nx2Profile::Zone::PoolDestroyBacklog};
            image_pool_dropped_frame_end +=
                DestroyPooledBacklog(2, "back: pool backlog destroy", true);
        }
        if (image_pool_frame % 600 == 0 && Vulkan::MemoryAllocator::ImageTimingEnabled()) {
            // EDEN_NX2_IMAGE_ALLOC_TIMING (fable52_answer_potroom 4): what the pool's destroys
            // cost in vmaDestroyImage's two steps, and whether creates took new VMA memory.
            const auto part = [](const PoolDestroyTiming& t) {
                return fmt::format("{} ({} us destroy, {} us VMA free, {} blocks freed)", t.images,
                                   t.destroy_ns / 1000, t.free_ns / 1000, t.blocks_freed);
            };
            const auto now = Vulkan::MemoryAllocator::ReadImageTiming();
            const auto& seen = pool_create_timing_seen;
            const u64 created = now.images - seen.images;
            const u64 new_block = now.new_block_images - seen.new_block_images;
            const u64 all_ns = (now.create_ns - seen.create_ns) + (now.alloc_ns - seen.alloc_ns) +
                               (now.bind_ns - seen.bind_ns);
            const u64 new_block_ns = now.new_block_ns - seen.new_block_ns;
            LOG_INFO(Render_Vulkan,
                     "Image pool destroys (IMAGE_ALLOC_TIMING) last 600 frames: here {}; idle {}; "
                     "backlog at frame end {}; creates {} ({} us), {} on a new VMA memory object "
                     "({} us, {} dedicated), {} in an old block ({} us)",
                     part(pool_destroy_here_timing), part(pool_destroy_idle_timing),
                     part(pool_destroy_frame_end_timing), created, all_ns / 1000, new_block,
                     new_block_ns / 1000, now.dedicated_images - seen.dedicated_images,
                     created - new_block, (all_ns - std::min(all_ns, new_block_ns)) / 1000);
            pool_destroy_here_timing = {};
            pool_destroy_idle_timing = {};
            pool_destroy_frame_end_timing = {};
            pool_create_timing_seen = now;
        }
        if (image_pool_frame % 600 == 0 &&
            (pool_switch != 0 || image_pool_taken + image_pool_given != 0)) {
            if (ghost_pools) {
                // EDEN_NX2_GHOST_POOLS: the same 600 frames under other rules and caps.
                LOG_INFO(Render_Vulkan,
                         "Ghost pools (EXP42) last 600 frames, taken/missed hit% held: {}",
                         ghost_pools->Report());
            }
            const std::string rule_text =
                rule ? fmt::format("unproven first + takes, {} MiB with the backlog, {} shapes",
                                   ImagePoolRuleCap() >> 20, image_pool_shapes.size())
                     : std::string{"oldest first"};
            LOG_INFO(Render_Vulkan,
                     "Image pool (EXP42) last 600 frames: {} taken, {} missed, {} pooled, {} "
                     "evicted ({} never-taken shapes aged out, EXP65={}); holds {} images, {} MiB; "
                     "evictions deferred {} (EXP99={}; destroyed while idle {}), here {}; "
                     "rule {} (EXP110={}); backlog {} MiB, destroyed at frame end {}",
                     image_pool_taken, image_pool_missed, image_pool_given, image_pool_evicted,
                     image_pool_unproven_evicted, VideoCore::Nx2Debug::Experiment(65),
                     image_pool.size(), image_pool_bytes >> 20, image_pool_dropped_async,
                     VideoCore::Nx2Debug::Experiment(99), image_pool_dropped_idle,
                     image_pool_dropped_here, rule_text, VideoCore::Nx2Debug::Experiment(110),
                     IdleDestroyBytes() >> 20, image_pool_dropped_frame_end);
            if (pool_fit_cap != ~u64{0}) {
                LOG_INFO(Render_Vulkan,
                         "Image pool fit (FRITCHII_VRAM_POOL_FIT) last 600 frames: cap {} MiB now "
                         "(lowest {} MiB, built-in {} MiB); budget {} MiB, the rest of the "
                         "process {} MiB",
                         pool_fit_cap >> 20, pool_fit_lowest >> 20, ImagePoolCap() >> 20,
                         pool_fit_budget >> 20, pool_fit_others >> 20);
                pool_fit_lowest = pool_fit_cap;
            }
            image_pool_taken = image_pool_missed = image_pool_given = image_pool_evicted = 0;
            image_pool_unproven_evicted = 0;
            image_pool_dropped_async = image_pool_dropped_here = image_pool_dropped_idle = 0;
            image_pool_dropped_frame_end = 0;
        }
        if (TargetLearn::Value() != 0) [[unlikely]] {
            TickTargetLearn(pool_switch == 0 || short_of_memory || budget_pressure);
        } else if (TargetStock::Mode() != 0) [[unlikely]] {
            TickTargetStock(pool_switch == 0 || short_of_memory || budget_pressure);
        }
        // EXP99: hand what the trims above dropped to the free thread now, not next frame.
        image_free_queue.Submit();
    }
    while (!pending_byte_addressed_shadows.empty() &&
           scheduler.IsFree(pending_byte_addressed_shadows.front().tick)) {
        pending_byte_addressed_shadows.pop_front();
    }
    static constexpr u32 MAX_UNUSED_SCRATCH_FRAMES = 60;
    // Finished decode images wait for the next texture of their shape, up to this much memory.
    static constexpr u64 MaxFreeTranscodeBytes = u64{256} << 20;
    const auto decode_bytes = [](const PendingTranscode& t) {
        u64 bytes{};
        for (u32 level = 0; level < t.levels; ++level) {
            bytes += u64{(std::max)(t.width >> level, 1U)} * (std::max)(t.height >> level, 1U) * 4;
        }
        return bytes * t.layers + t.blocks_size;
    };
    u64 free_bytes{};
    for (const PendingTranscode& t : free_transcodes) {
        free_bytes += decode_bytes(t);
    }
    while (!pending_transcodes.empty() && scheduler.IsFree(pending_transcodes.front().tick)) {
        PendingTranscode& done = pending_transcodes.front();
        const u64 bytes = decode_bytes(done);
        if (free_bytes + bytes <= MaxFreeTranscodeBytes) {
            done.unused_frames = 0;
            free_bytes += bytes;
            free_transcodes.push_back(std::move(done));
        }
        pending_transcodes.pop_front();
    }
    std::erase_if(free_transcodes, [](PendingTranscode& t) {
        return ++t.unused_frames > MAX_UNUSED_SCRATCH_FRAMES;
    });
    std::erase_if(msaa_scratch_images, [this](MsaaScratchImage& scratch) {
        if (!scheduler.IsFree(scratch.tick)) {
            scratch.unused_frames = 0;
            return false;
        }
        return ++scratch.unused_frames > MAX_UNUSED_SCRATCH_FRAMES;
    });
    std::erase_if(pending_resolve_shadows, [this](const auto& pending) {
        return scheduler.IsFree(pending.first);
    });
}

// EXP67: the host extent JoinImages asked for (TextureCacheRuntime::SetNextHostPad), if any.
[[nodiscard]] ImageInfo PaddedHostInfo(TextureCacheRuntime& runtime, ImageInfo host,
                                       VideoCommon::ImageFlagBits& flags) {
    const u32 width = std::exchange(runtime.next_host_pad_width, 0U);
    const u32 height = std::exchange(runtime.next_host_pad_height, 0U);
    if (width >= host.size.width && height >= host.size.height &&
        (width != host.size.width || height != host.size.height)) {
        host.size.width = width;
        host.size.height = height;
        flags |= VideoCommon::ImageFlagBits::HostPadded;
    }
    return host;
}

Image::Image(TextureCacheRuntime& runtime_, const ImageInfo& info_, GPUVAddr gpu_addr_,
             VAddr cpu_addr_)
    : VideoCommon::ImageBase(info_, gpu_addr_, cpu_addr_), scheduler{&runtime_.scheduler},
      runtime{&runtime_},
      original_image(MakeImage(runtime_.device, runtime_.memory_allocator,
                               PaddedHostInfo(runtime_,
                                              TrimmedHostInfo(runtime_.device, info,
                                                              host_level_offset),
                                              flags),
                               IsHugeAstcArray(runtime_.device, info) ||
                                       IsUnevenMipRgba8Astc(runtime_.device, info) ||
                                       IsBc7KeptRgba8Astc(runtime_.device, info)
                                   ? std::span<const VkFormat>{HugeAstcViewFormats}
                               : IsOpaqueBc1Astc(runtime_.device, info)
                                   ? std::span<const VkFormat>{OpaqueAstcViewFormats}
                                   : runtime->ViewFormats(info.format),
                               AstcHostFormat(runtime_.device, info),
                               UsesSparseLayers(runtime_.device, info, gpu_addr_) ||
                                   UsesSparseTiles(runtime_.device, info, gpu_addr_) ||
                                   IsUnwrittenSparse(runtime_.device, info, gpu_addr_),
                               UsesSparseTiles(runtime_.device, info, gpu_addr_) &&
                                   SparseTilesModeOf(runtime_.device) == SparseTilesMode::Aliased,
                               true, &runtime_, &original_pool_key, &from_pool, &kept_views)),
      aspect_mask(ImageAspectMask(info.format)) {
    const ViewOnce::ClearIfThrown clear_views{kept_views};
    if (OutOfMemory()) {
        return;
    }
    if (original_image.IsUnbacked()) {
        flags |= VideoCommon::ImageFlagBits::Unbacked;
        const ImageInfo host_info = TrimmedHostInfo(runtime_.device, info, host_level_offset);
        const u64 texels = u64{host_info.size.width} * host_info.size.height *
                           host_info.size.depth * static_cast<u64>(host_info.resources.layers);
        const u64 bytes =
            runtime_.device.GetLogical().GetImageMemoryRequirements(*original_image).size;
        if (UsesSparseLayers(runtime_.device, info, gpu_addr_) && InitSparseLayers()) {
            flags |= VideoCommon::ImageFlagBits::SparseLayers;
        } else if (UsesSparseTiles(runtime_.device, info, gpu_addr_) && InitSparseTiles()) {
            flags |= VideoCommon::ImageFlagBits::SparseTiles;
        } else if (!IsTooLargeToBack(texels, bytes)) {
            // Not too big to back (see MemoryAllocator::CreateImage): unbacked because nothing
            // was written there yet, so the first write gets it replaced.
            flags |= VideoCommon::ImageFlagBits::UnwrittenSparse;
        }
    }
    if (host_level_offset != 0) {
        flags |= VideoCommon::ImageFlagBits::TrimmedLevels;
    }
    if (IsHugeAstcArray(runtime->device, info)) {
        flags |= VideoCommon::ImageFlagBits::AcceleratedUpload;
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    } else if (IsPixelFormatASTC(info.format) && !runtime->device.IsOptimalAstcSupported()) {
        switch (Settings::values.accelerate_astc.GetValue()) {
        case Settings::AstcDecodeMode::Gpu:
            if (WillUseAcceleratedAstcDecode(runtime->device, info) ||
                WillUseGpuBcnTranscode(runtime->device, info)) {
                flags |= VideoCommon::ImageFlagBits::AcceleratedUpload;
            }
            if (IsUnevenMipRgba8Astc(runtime->device, info)) {
                static std::atomic<u32> uneven_images{0};
                const u32 count = ++uneven_images;
                if (count <= 4 || (count & (count - 1)) == 0) {
                    LOG_INFO(Render_Vulkan,
                             "ASTC {}x{}x{} with {} levels kept as RGBA8 (uneven BC block mips), "
                             "{} images so far",
                             info.size.width, info.size.height, info.resources.layers,
                             info.resources.levels, count);
                }
            }
            break;
        case Settings::AstcDecodeMode::CpuAsynchronous:
        case Settings::AstcDecodeMode::CpuAsynchronousV2:
            flags |= VideoCommon::ImageFlagBits::AsynchronousDecode;
            break;
        default:
            break;
        }
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    }
    if (IsPixelFormatBCn(info.format) && !runtime->device.IsOptimalBcnSupported()) {
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    }
    runtime->NoteBc7Picture(info);
    if (runtime->device.HasDebuggingToolAttached()) {
        original_image.SetObjectNameEXT(VideoCommon::Name(*this).c_str());
    }
    current_image = &Image::original_image;
    const s32 host_levels = info.resources.levels - static_cast<s32>(host_level_offset);
    storage_image_views.resize(host_levels);
    if (WillUseAcceleratedAstcDecode(runtime->device, info)) {
        const bool eligible = AstcViews::Eligible(
            info.type == ImageType::e2D && info.size.depth == 1, info.resources.layers,
            host_levels, info.num_samples, host_level_offset,
            info.is_sparse || original_image.IsUnbacked());
        const bool stats = eligible && AstcViews::Stats();
        if (eligible && AstcViews::Enabled()) [[unlikely]] {
            // Only a full decode needs these views. A clear, copy or zero upload may never need them.
            deferred_astc_views = true;
            if (stats) {
                runtime->astc_view_counts.deferred += storage_image_views.size();
            }
            return;
        }
        const auto start = stats ? AstcViews::Clock::now() : AstcViews::Clock::time_point{};
        const auto& device = runtime->device.GetLogical();
        const VkFormat storage_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        for (s32 level = 0; level < host_levels; ++level) {
            storage_image_views[level] =
                MakeStorageView(device, level, *original_image, storage_format);
        }
        if (stats) {
            runtime->astc_view_counts.eager += storage_image_views.size();
            runtime->astc_view_counts.eager_ns += AstcViews::Elapsed(start, AstcViews::Clock::now());
        }
    }
}

Image::Image(const VideoCommon::NullImageParams& params) : VideoCommon::ImageBase{params} {}

void Image::ReleaseToPool() {
    using VideoCommon::ImageFlagBits;
    if (runtime == nullptr || VideoCore::Nx2Debug::Experiment(42) == 0) {
        return;
    }
    constexpr ImageFlagBits unusual = ImageFlagBits::Sparse | ImageFlagBits::SparseLayers |
                                      ImageFlagBits::SparseTiles | ImageFlagBits::UnwrittenSparse |
                                      ImageFlagBits::Unbacked | ImageFlagBits::NoPool;
    if (True(flags & unusual)) {
        return;
    }
    constexpr u64 MinPooledBytes = u64{256} << 10;
    const auto give = [this](vk::Image& image, const ImagePoolKey& key) {
        if (!key.valid || !image || image.IsUnbacked()) {
            return;
        }
        // Memory placed in host memory over budget is freed as before. Dedicated allocations
        // (block 0) too with EXP42=1; EXP42=2 pools them as well (2026-11-10: in the Stalchild
        // fight 2,295 images a 600 frames asked the pool and only 309 were ever given back, the
        // big render targets such as a 1280x720 one remade up to 282 times being dedicated).
        // The image keeps its own allocation either way.
        const vk::Image::MemoryBlock block = image.GetMemoryBlock();
        const bool dedicated = block.block == 0;
        if ((dedicated && VideoCore::Nx2Debug::Experiment(42) < 2) || block.size < MinPooledBytes ||
            !image.IsDeviceLocal()) {
            return;
        }
        if (ENABLE_MSAA_RESOLVE_CONSUME) {
            runtime->EraseResolveShadow(*image);
        }
        // The pool may destroy the image before this object goes: this object's views go first.
        parked_decode_views.Drop();
        storage_image_views.clear();
        storage_layer_views.clear();
        scale_framebuffer.reset();
        normal_framebuffer.reset();
        scale_view.reset();
        normal_view.reset();
        auto views = kept_views.TakeImage(*image);
        runtime->PoolImage(key, std::move(image), block.size, std::move(views));
    };
    give(original_image, original_pool_key);
    give(scaled_image, scaled_pool_key);
}

void Image::KeepView(ImageView& view) {
    const VkImage image = view.plain_key.image;
    if (ViewOnce::Mode() != 2 || image == VK_NULL_HANDLE) {
        return;
    }
    // The pool never takes other images: their views go to the deletion ring as before.
    const bool poolable = (original_pool_key.valid && image == *original_image) ||
                          (scaled_pool_key.valid && image == *scaled_image);
    if (!poolable) {
        return;
    }
    using Shader::TextureType;
    vk::ImageView& plain = view.image_views[static_cast<size_t>(TextureType::Color2D)];
    vk::ImageView& array = view.image_views[static_cast<size_t>(TextureType::ColorArray2D)];
    const auto keep = [this](const ViewOnce::ViewKey& key, vk::ImageView& kept) {
        const VkImageView handle = *kept;
        if (kept_views.Add(key, kept) && ViewOnce::CheckOn()) [[unlikely]] {
            ViewOnce::g_ledger.Waits(handle, runtime->CurrentTick());
        }
    };
    keep(view.plain_key, plain);
    keep(ViewOnce::ArrayKey(view.plain_key), array);
}

void Image::CheckKeptView(VkImageView view, const ViewOnce::ViewKey& key) const {
    ViewOnce::ReportVerdict(ViewOnce::g_ledger.Reused(
        view, key, [this](u64 tick) { return runtime->IsFree(tick); }));
}

std::optional<u64> Image::PrepareForAsyncFree() {
    using VideoCommon::ImageFlagBits;
    constexpr ImageFlagBits sparse = ImageFlagBits::Sparse | ImageFlagBits::SparseLayers |
                                     ImageFlagBits::SparseTiles | ImageFlagBits::UnwrittenSparse |
                                     ImageFlagBits::Unbacked;
    if (True(flags & sparse) || sparse_layers.allocator != nullptr) {
        return std::nullopt;
    }
    u64 bytes = 0;
    for (const vk::Image* const image : {&original_image, &scaled_image}) {
        if (*image) {
            bytes += image->GetMemoryBlock().size;
        }
    }
    if (bytes == 0) {
        return std::nullopt;
    }
    // ~Image's runtime part, done here. With runtime null the destructor does nothing else
    // besides destroying the members (Vulkan objects, VMA allocations, plain memory).
    if (ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
        if (original_image) {
            runtime->EraseResolveShadow(*original_image);
        }
        if (scaled_image) {
            runtime->EraseResolveShadow(*scaled_image);
        }
    }
    runtime = nullptr;
    return bytes;
}

Image::~Image() {
    kept_views.Clear(); // before the images, which are destroyed with the members
    parked_decode_views.Drop();
    if (ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
        if (original_image) {
            runtime->EraseResolveShadow(*original_image);
        }
        if (scaled_image) {
            runtime->EraseResolveShadow(*scaled_image);
        }
    }
}

void Image::AllocateComputeUnswizzleBuffer(u32 max_slices) {
    using VideoCore::Surface::BytesPerBlock;

    const u32 block_bytes  = BytesPerBlock(info.format); // 8 for BC1, 16 for BC6H
    const u32 block_width  = 4;
    const u32 block_height = 4;

    // BCn is 4x4x1 blocks
    const u32 blocks_x = (info.size.width  + block_width  - 1) / block_width;
    const u32 blocks_y = (info.size.height + block_height - 1) / block_height;
    const u32 blocks_z = (std::min)(max_slices, info.size.depth);

    const u64 block_count =
        static_cast<u64>(blocks_x) *
        static_cast<u64>(blocks_y) *
        static_cast<u64>(blocks_z);

    const VkDeviceSize required_size = block_count * block_bytes;
    if (has_compute_unswizzle_buffer && required_size <= compute_unswizzle_buffer_size) {
        return;
    }

    compute_unswizzle_buffer_size = required_size;

    VkBufferCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = compute_unswizzle_buffer_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };

    compute_unswizzle_buffer =
        runtime->memory_allocator.CreateBuffer(ci, MemoryUsage::DeviceLocal);

    has_compute_unswizzle_buffer = true;
}

void Image::UploadMemory(VkBuffer buffer, VkDeviceSize offset,
                         std::span<const VideoCommon::BufferImageCopy> copies) {
    // TODO: Move this to another API
    if (ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
        runtime->InvalidateResolveShadow(Handle());
    }
    const bool is_rescaled = True(flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ScaleDown(true);
    }

    const bool msaa_upload_is_depth = (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
    const bool wants_msaa_upload = info.num_samples > 1
        && ((aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0 || msaa_upload_is_depth);

    if (wants_msaa_upload) {
        const bool msaa_upload_copies_stencil =
            msaa_upload_is_depth && (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 &&
            runtime->device.IsExtShaderStencilExportSupported();
        VkImageAspectFlags upload_aspect_mask = aspect_mask;
        if (msaa_upload_is_depth) {
            upload_aspect_mask = VK_IMAGE_ASPECT_DEPTH_BIT;
            if (msaa_upload_copies_stencil) {
                upload_aspect_mask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            }
        }
        const VkImageCreateInfo image_ci = MakeMsaaScratchImageCreateInfo(
            runtime->device, info, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        const VkImage temp_vk_image = runtime->AcquireMsaaScratchImage(image_ci);

        scheduler->RequestOutsideRenderPassOperationContext();
        auto vk_copies = TransformBufferImageCopies(copies, offset, upload_aspect_mask);
        const VkBuffer src_buffer = buffer;
        const VkImageAspectFlags vk_aspect_mask = upload_aspect_mask;

        scheduler->Record([src_buffer, temp_vk_image, vk_aspect_mask,
                           vk_copies](vk::CommandBuffer cmdbuf) {
            CopyBufferToImage(cmdbuf, src_buffer, temp_vk_image, vk_aspect_mask, false, vk_copies);
        });

        const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
        boost::container::small_vector<VideoCommon::ImageCopy, 16> image_copies;
        image_copies.reserve(copies.size());
        for (const auto& copy : copies) {
            VideoCommon::ImageCopy image_copy{};
            image_copy.src_offset = {0, 0, 0};
            image_copy.dst_offset = {copy.image_offset.x >> samples_x,
                                     copy.image_offset.y >> samples_y, copy.image_offset.z};
            image_copy.src_subresource = copy.image_subresource;
            image_copy.dst_subresource = copy.image_subresource;
            image_copy.extent = {copy.image_extent.width >> samples_x,
                                 copy.image_extent.height >> samples_y, copy.image_extent.depth};
            image_copies.push_back(image_copy);
        }

        if (msaa_upload_is_depth) {
            runtime->blit_image_helper.CopyMSAADepth(runtime->render_pass_cache, Handle(),
                                                     info.format, temp_vk_image, info.format,
                                                     info.num_samples,
                                                     {image_copies.data(), image_copies.size()},
                                                     msaa_upload_copies_stencil, false);
        } else {
            runtime->blit_image_helper.CopyMSAA(runtime->render_pass_cache, Handle(), info.format,
                                                temp_vk_image, info.format, info.num_samples,
                                                {image_copies.data(), image_copies.size()}, false);
        }
        initialized = true;
        runtime->ReleaseMsaaScratchImage(temp_vk_image);

        if (is_rescaled) {
            ScaleUp();
        }
        return;
    }

    if (info.num_samples > 1) {
        if (is_rescaled) {
            ScaleUp();
        }
        return;
    }

    scheduler->RequestOutsideRenderPassOperationContext();
    auto vk_copies = TransformBufferImageCopies(copies, offset, aspect_mask);
    const VkBuffer src_buffer = buffer;
    const VkImage vk_image = *original_image;
    const VkImageAspectFlags vk_aspect_mask = aspect_mask;
    // Mark initialized only after Record succeeds. TransformBufferImageCopies can spill past 16
    // copies, and Record can fail to allocate a command chunk; a mark made first would leave the
    // image UNDEFINED while later copies take GENERAL as the old layout.
    const bool was_initialized = initialized;

    scheduler->Record([src_buffer, vk_image, vk_aspect_mask, was_initialized,
                       vk_copies](vk::CommandBuffer cmdbuf) {
        CopyBufferToImage(cmdbuf, src_buffer, vk_image, vk_aspect_mask, was_initialized, vk_copies);
    });
    initialized = true;

    if (is_rescaled) {
        ScaleUp();
    }
}

void Image::UploadMemory(const StagingBufferRef& map, std::span<const BufferImageCopy> copies) {
    UploadMemory(map.buffer, map.offset, copies);
}

void Image::ClearToZero(bool current) {
    // As UploadMemory: the upload it stands in for leaves no resolve shadow behind.
    if (ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
        runtime->InvalidateResolveShadow(Handle());
    }
    scheduler->RequestOutsideRenderPassOperationContext();
    // current: the image in use (the scaled one when rescaled), for FRITCHII_STALE_ZERO.
    const VkImage vk_image = current ? Handle() : *original_image;
    const VkImageAspectFlags vk_aspect_mask = aspect_mask;
    const bool was_initialized = initialized;
    scheduler->Record([vk_image, vk_aspect_mask, was_initialized](vk::CommandBuffer cmdbuf) {
        // CopyBufferToImage's barriers, over every level and layer (the upload's copies cover
        // all of them).
        static constexpr VkAccessFlags WRITE_ACCESS_FLAGS =
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        static constexpr VkAccessFlags READ_ACCESS_FLAGS =
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        const VkImageSubresourceRange range{
            .aspectMask = vk_aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const VkImageMemoryBarrier to_transfer{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = WRITE_ACCESS_FLAGS,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = was_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        const VkImageMemoryBarrier to_general{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = WRITE_ACCESS_FLAGS | READ_ACCESS_FLAGS,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, to_transfer);
        if ((vk_aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0) {
            // All bytes zero: 0 in every numeric format (float, norm, int, sRGB, packed).
            cmdbuf.ClearColorImage(vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VkClearColorValue{}, range);
        } else {
            // Depth 0.0 and stencil 0: all bytes zero in every depth and stencil format.
            cmdbuf.ClearDepthStencilImage(vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VkClearDepthStencilValue{.depth = 0.0f, .stencil = 0},
                                          range);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, to_general);
    });
    initialized = true;
}

void Image::DownloadMemory(VkBuffer buffer, size_t offset,
                           std::span<const VideoCommon::BufferImageCopy> copies) {
    std::array buffer_handles{
        buffer,
    };
    std::array buffer_offsets{
        offset,
    };
    DownloadMemory(buffer_handles, buffer_offsets, copies);
}

void Image::DownloadMemory(std::span<VkBuffer> buffers_span, std::span<size_t> offsets_span,
                            std::span<const VideoCommon::BufferImageCopy> copies) {
    if (!original_image) {
        LOG_CRITICAL(Render_Vulkan, "Missing image at download: gpu={:#x}, cpu={:#x}, type={}, format={}, flags={:#x}, size={}, dimensions={}x{}",
                     gpu_addr, cpu_addr, static_cast<u32>(info.type), static_cast<u32>(info.format),
                     static_cast<u32>(flags), unswizzled_size_bytes, info.size.width, info.size.height);
    }
    const bool is_rescaled = True(flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ScaleDown();
    }

    if (info.num_samples > 1) {
        if (runtime->CanDownloadMsaa(info)) {
            const bool msaa_download_is_depth =
                (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
            const bool msaa_download_copies_stencil =
                msaa_download_is_depth && (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 &&
                runtime->device.IsExtShaderStencilExportSupported();
            VkImageUsageFlags scratch_usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            if (msaa_download_is_depth) {
                scratch_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            } else {
                scratch_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            }
            const VkImageCreateInfo image_ci =
                MakeMsaaScratchImageCreateInfo(runtime->device, info, scratch_usage);
            const VkImage temp_vk_image = runtime->AcquireMsaaScratchImage(image_ci);

            const VkImageAspectFlags temp_aspect_mask = aspect_mask;
            const VkAccessFlags attachment_access =
                msaa_download_is_depth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                                       : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            const VkPipelineStageFlags attachment_stage =
                msaa_download_is_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                          VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                                       : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

            scheduler->RequestOutsideRenderPassOperationContext();
            scheduler->Record([temp_vk_image, temp_aspect_mask, attachment_access,
                               attachment_stage](vk::CommandBuffer cmdbuf) {
                const VkImageMemoryBarrier init_barrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = 0,
                    .dstAccessMask = attachment_access,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = temp_vk_image,
                    .subresourceRange{
                        .aspectMask = temp_aspect_mask,
                        .baseMipLevel = 0,
                        .levelCount = VK_REMAINING_MIP_LEVELS,
                        .baseArrayLayer = 0,
                        .layerCount = VK_REMAINING_ARRAY_LAYERS,
                    },
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, attachment_stage, 0,
                                       init_barrier);
            });

            boost::container::small_vector<VideoCommon::ImageCopy, 16> image_copies;
            image_copies.reserve(copies.size());
            for (const auto& copy : copies) {
                VideoCommon::ImageCopy image_copy;
                image_copy.src_offset = copy.image_offset;
                image_copy.dst_offset = copy.image_offset;
                image_copy.src_subresource = copy.image_subresource;
                image_copy.dst_subresource = copy.image_subresource;
                image_copy.extent = copy.image_extent;
                image_copies.push_back(image_copy);
            }

            if (msaa_download_is_depth) {
                runtime->blit_image_helper.CopyMSAADepth(
                    runtime->render_pass_cache, temp_vk_image, info.format, Handle(), info.format,
                    info.num_samples, {image_copies.data(), image_copies.size()},
                    msaa_download_copies_stencil, true);
            } else {
                runtime->blit_image_helper.CopyMSAA(runtime->render_pass_cache, temp_vk_image,
                                                    info.format, Handle(), info.format,
                                                    info.num_samples,
                                                    {image_copies.data(), image_copies.size()},
                                                    true);
            }

            boost::container::small_vector<VkBuffer, 8> buffers_vector{};
            boost::container::small_vector<boost::container::small_vector<VkBufferImageCopy, 16>, 8>
                vk_copies;
            for (size_t index = 0; index < buffers_span.size(); index++) {
                buffers_vector.emplace_back(buffers_span[index]);
                vk_copies.emplace_back(
                    TransformBufferImageCopies(copies, offsets_span[index], aspect_mask));
            }

            scheduler->RequestOutsideRenderPassOperationContext();
            scheduler->Record([buffers = std::move(buffers_vector), image = temp_vk_image,
                               aspect_mask_ = aspect_mask, vk_copies](vk::CommandBuffer cmdbuf) {
                const VkImageMemoryBarrier read_barrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = image,
                    .subresourceRange{
                        .aspectMask = aspect_mask_,
                        .baseMipLevel = 0,
                        .levelCount = VK_REMAINING_MIP_LEVELS,
                        .baseArrayLayer = 0,
                        .layerCount = VK_REMAINING_ARRAY_LAYERS,
                    },
                };
                cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       0, read_barrier);

                for (size_t index = 0; index < buffers.size(); index++) {
                    cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[index],
                                             vk_copies[index]);
                }

                const VkMemoryBarrier memory_write_barrier{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                };
                // Port of Lichii PR #3783 (danieljesus, commit 83e4ea9a): make return to GENERAL
                // visible to later reads and transfers too.
                const VkImageMemoryBarrier image_write_barrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = image,
                    .subresourceRange{
                        .aspectMask = aspect_mask_,
                        .baseMipLevel = 0,
                        .levelCount = VK_REMAINING_MIP_LEVELS,
                        .baseArrayLayer = 0,
                        .layerCount = VK_REMAINING_ARRAY_LAYERS,
                    },
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0,
                                       memory_write_barrier, nullptr, image_write_barrier);
            });
            runtime->ReleaseMsaaScratchImage(temp_vk_image);
        }
        if (is_rescaled) {
            ScaleUp(true);
        }
        return;
    } else {
        boost::container::small_vector<VkBuffer, 8> buffers_vector{};
        boost::container::small_vector<boost::container::small_vector<VkBufferImageCopy, 16>, 8>
            vk_copies;
        for (size_t index = 0; index < buffers_span.size(); index++) {
            buffers_vector.emplace_back(buffers_span[index]);
            vk_copies.emplace_back(
                TransformBufferImageCopies(copies, offsets_span[index], aspect_mask));
        }
        scheduler->RequestOutsideRenderPassOperationContext();
        scheduler->Record([buffers = std::move(buffers_vector), image = *original_image,
                           aspect_mask_ = aspect_mask, vk_copies](vk::CommandBuffer cmdbuf) {
            const VkImageMemoryBarrier read_barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange{
                    .aspectMask = aspect_mask_,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
            cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   0, read_barrier);

            for (size_t index = 0; index < buffers.size(); index++) {
                cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[index],
                                         vk_copies[index]);
            }

            const VkMemoryBarrier memory_write_barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            // Port of Lichii PR #3783 (danieljesus, commit 83e4ea9a): make return to GENERAL
            // visible to later reads and transfers too.
            const VkImageMemoryBarrier image_write_barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange{
                    .aspectMask = aspect_mask_,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0,
                                   memory_write_barrier, nullptr, image_write_barrier);
        });
    }

    if (is_rescaled) {
        ScaleUp(true);
    }
}

void Image::DownloadMemory(const StagingBufferRef& map, std::span<const BufferImageCopy> copies) {
    std::array buffers{
        map.buffer,
    };
    std::array offsets{
        static_cast<size_t>(map.offset),
    };
    DownloadMemory(buffers, offsets, copies);
}

void Image::CountUnusedDecodeViews() const noexcept {
    if (deferred_astc_views && AstcViews::Stats()) {
        runtime->astc_view_counts.unused += storage_image_views.size();
    }
}

void Image::PrepareDecodeViews(const std::function<void()>& read) {
    // Keep the constructor's original handle even if a later upload finds a scaled image.
    // The worker never sees guest memory, Image, the scheduler or the descriptor queue.
    const auto make = [device = &runtime->device.GetLogical(), image = *original_image,
                       views = std::span{storage_image_views}](u32 level) {
        views[level] = MakeStorageView(*device, level, image, VK_FORMAT_A8B8G8R8_UNORM_PACK32);
    };
    auto* const counts = AstcViews::Stats() ? &runtime->astc_view_counts : nullptr;
    try {
        AstcViews::DuringRead(
            static_cast<u32>(storage_image_views.size()), make, read,
            [](Common::UniqueFunction<void> work) {
                return Tegra::Texture::GetThreadWorkers().TryQueueWork(std::move(work));
            },
            counts);
        deferred_astc_views = false;
    } catch (...) {
        // No decode has been recorded and the helper has stopped. Keep the upload retryable.
        for (auto& view : storage_image_views) {
            view.reset();
        }
        flags |= ImageFlagBits::CpuModified;
        if (counts) {
            ++counts->failed;
        }
        throw;
    }
}

VkImageView Image::StorageImageView(s32 level) {
    if (deferred_astc_views) [[unlikely]] {
        // Defensive fallback for a full-level consumer outside UploadImageContents.
        PrepareDecodeViews([] {});
    }
    if (AstcViews::Stats()) [[unlikely]] {
        ++runtime->astc_view_counts.requested;
    }
    if (SpentViews::Enabled()) [[unlikely]] {
        decode_views_used = runtime->CurrentTick();
    }
    auto& view = storage_image_views[level];
    if (!view) {
        auto format_info =
            MaxwellToVK::SurfaceFormat(runtime->device, FormatType::Optimal, true, info.format);
        if (WillUseAcceleratedAstcDecode(runtime->device, info)) {
            format_info.format = VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        }
        // The views let go were the original image's, whatever the picture is scaled to by now.
        const VkImage handle = decode_views_let_go ? *original_image : *(this->*current_image);
        view = MakeStorageView(runtime->device.GetLogical(), level, handle, format_info.format);
        runtime->spent_view_counts.again += decode_views_let_go ? 1 : 0;
    }
    return *view;
}

void Image::LetDecodeViewsGo() {
    // Once in a picture's life: one the game keeps writing would make them again each time.
    if (decode_views_let_go) {
        return;
    }
    const u64 tick = runtime->CurrentTick();
    if (ViewOnce::CheckOn()) [[unlikely]] {
        // The record then sees the original image destroyed with one of them still there.
        for (const vk::ImageView& view : storage_image_views) {
            if (view) {
                ViewOnce::g_ledger.Made(*view, ViewOnce::ViewKey{.image = *original_image});
                ViewOnce::g_ledger.Waits(*view, tick);
            }
        }
    }
    decode_views_let_go = runtime->spent_views.Add(decode_views_used, tick, storage_image_views,
                                                   parked_decode_views, runtime->spent_view_counts);
}

bool Image::InitSparseLayers() {
    const Device& device = runtime->device;
    const VkImage handle = *original_image;
    const auto requirements = device.GetLogical().GetImageSparseMemoryRequirements(handle);
    const auto it = std::ranges::find_if(requirements, [](const auto& r) {
        return (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
    });
    if (it == requirements.end()) {
        return false;
    }
    SparseLayerMemory& s = sparse_layers;
    s.allocator = &runtime->memory_allocator;
    s.requirements = device.GetLogical().GetImageMemoryRequirements(handle);
    s.sparse = *it;
    u32 offset = host_level_offset;
    const ImageInfo host = TrimmedHostInfo(device, info, offset);
    s.width = host.size.width;
    s.height = host.size.height;
    s.levels = static_cast<u32>(host.resources.levels);
    // Sparse block size in texels (drivers give it in texels or in compressed blocks).
    const bool huge_astc = IsHugeAstcArray(device, info);
    const u32 block_width = huge_astc ? 1 : VideoCore::Surface::DefaultBlockWidth(info.format);
    const u32 block_height = huge_astc ? 1 : VideoCore::Surface::DefaultBlockHeight(info.format);
    const u64 block_bytes = huge_astc ? 4 : VideoCore::Surface::BytesPerBlock(info.format);
    VkExtent3D granularity = it->formatProperties.imageGranularity;
    if (granularity.width == 0 || granularity.height == 0) {
        // Seen with AMD's driver: the sparse block size comes back as 0, and the size computation
        // below divided by it. Use the standard 2D block shape when the device promises it.
        if (!StandardSparseBlockShape(device, block_bytes, granularity)) {
            LOG_WARNING(Render_Vulkan,
                        "Sparse layered image {:#x}: the driver reports no sparse block size and "
                        "no standard block shape; not using sparse layers",
                        gpu_addr);
            return false;
        }
        granularity.width *= block_width;
        granularity.height *= block_height;
        LOG_INFO(Render_Vulkan,
                 "Sparse layered image {:#x}: no block size from the driver, using the standard "
                 "{}x{} texel block",
                 gpu_addr, granularity.width, granularity.height);
    }
    s.tile_width = granularity.width;
    s.tile_height = granularity.height;
    const u64 tile = s.requirements.alignment;
    if (u64{granularity.width / block_width} * (granularity.height / block_height) * block_bytes !=
            tile &&
        u64{granularity.width} * granularity.height * block_bytes == tile) {
        s.tile_width *= block_width;
        s.tile_height *= block_height;
    }
    // Ported fix: a block that is not one sparse
    // page of the image can't be bound by (AMD reported 65549 x 339860304 for Mario Kart World's
    // RGBA8 terrain arrays on an RX 9070 XT). The image then takes the sparse tiles or
    // UnwrittenSparse path. Checked on AMD drivers only: other vendors keep their path.
    if (device.IsAmdDriver() &&
        (s.tile_width < block_width || s.tile_height < block_height ||
         u64{s.tile_width / block_width} * (s.tile_height / block_height) * block_bytes != tile)) {
        LOG_WARNING(Render_Vulkan,
                    "Sparse layered image {:#x}: driver block {}x{} is not a {} byte page; not "
                    "using sparse layers",
                    gpu_addr, granularity.width, granularity.height, tile);
        return false;
    }
    const u32 tail_lod = (std::min)(it->imageMipTailFirstLod, s.levels);
    VkDeviceSize bytes = 0;
    for (u32 level = 0; level < tail_lod; ++level) {
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        bytes += u64{Common::DivCeil(width, s.tile_width)} * Common::DivCeil(height, s.tile_height) *
                 tile;
    }
    if (tail_lod < s.levels &&
        (it->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) == 0) {
        bytes += it->imageMipTailSize;
    }
    s.layer_bytes = Common::AlignUp(bytes, tile);
    s.layer_memory.assign(static_cast<size_t>(info.resources.layers), VK_NULL_HANDLE);
    LOG_INFO(Render_Vulkan,
             "Sparse layered image {:#x}: {}x{} {} levels {} layers, {} KiB a layer, block {}x{}",
             gpu_addr, s.width, s.height, s.levels, info.resources.layers, s.layer_bytes >> 10,
             s.tile_width, s.tile_height);
    return true;
}

bool Image::InitSparseTiles() {
    const Device& device = runtime->device;
    const VkImage handle = *original_image;
    const auto requirements = device.GetLogical().GetImageSparseMemoryRequirements(handle);
    const auto it = std::ranges::find_if(requirements, [](const auto& r) {
        return (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
    });
    if (it == requirements.end()) {
        return false;
    }
    SparseLayerMemory& s = sparse_layers;
    s.requirements = device.GetLogical().GetImageMemoryRequirements(handle);
    const VkExtent3D granularity = it->formatProperties.imageGranularity;
    const u32 bytes = VideoCore::Surface::BytesPerBlock(info.format);
    // Rectangles are uploaded by whole GOB columns (64 bytes across).
    if (granularity.width == 0 || granularity.height == 0 || (granularity.width * bytes) % 64 != 0 ||
        u64{granularity.width} * granularity.height * bytes != s.requirements.alignment) {
        return false;
    }
    s.allocator = &runtime->memory_allocator;
    s.sparse = *it;
    s.width = info.size.width;
    s.height = info.size.height;
    s.levels = static_cast<u32>(info.resources.levels);
    s.tile_width = granularity.width;
    s.tile_height = granularity.height;
    s.tail_level = (std::min)(it->imageMipTailFirstLod, s.levels);
    s.level_tiles.resize(s.tail_level);
    for (u32 level = 0; level < s.tail_level; ++level) {
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        s.level_tiles[level].assign(
            size_t{Common::DivCeil(width, s.tile_width)} * Common::DivCeil(height, s.tile_height),
            VK_NULL_HANDLE);
    }
    if (SparseTilesModeOf(device) == SparseTilesMode::Aliased && !BindZeroBlock()) {
        LOG_WARNING(Render_Vulkan, "Sparse tiled image {:#x}: no zeroed block to share", gpu_addr);
        s.Release();
        s.allocator = nullptr;
        s.bound_bytes = 0;
        return false;
    }
    LOG_INFO(Render_Vulkan, "Sparse tiled image {:#x}: {}x{} {} levels, block {}x{}, mip tail from {}{}",
             gpu_addr, s.width, s.height, s.levels, s.tile_width, s.tile_height, s.tail_level,
             s.zero_block != VK_NULL_HANDLE ? ", empty blocks share a zeroed one" : "");
    return true;
}

bool Image::BindZeroBlock() {
    SparseLayerMemory& s = sparse_layers;
    const Device& device = runtime->device;
    const u64 tile = s.requirements.alignment;
    VkDeviceMemory memory{};
    VkDeviceSize offset{};
    s.zero_block = s.allocator->AllocateSparseMemory(
        VkMemoryRequirements{
            .size = tile,
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        },
        memory, offset);
    if (s.zero_block == VK_NULL_HANDLE) {
        return false;
    }
    s.bound_bytes += tile;
    std::vector<VkSparseImageMemoryBind> image_binds;
    for (u32 level = 0; level < s.tail_level; ++level) {
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        for (u32 y = 0; y < height; y += s.tile_height) {
            for (u32 x = 0; x < width; x += s.tile_width) {
                image_binds.push_back(VkSparseImageMemoryBind{
                    .subresource{
                        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                        .mipLevel = level,
                        .arrayLayer = 0,
                    },
                    .offset{static_cast<s32>(x), static_cast<s32>(y), 0},
                    .extent{(std::min)(s.tile_width, width - x), (std::min)(s.tile_height, height - y),
                            1},
                    .memory = memory,
                    .memoryOffset = offset,
                    .flags = 0,
                });
            }
        }
    }
    // The mip tail gets memory of its own: it is small, and the clear below zeroes it too.
    std::vector<VkSparseMemoryBind> opaque_binds;
    if (s.tail_level < s.levels) {
        const VkMemoryRequirements requirements{
            .size = Common::AlignUp(s.sparse.imageMipTailSize, tile),
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory tail_memory{};
        VkDeviceSize tail_offset{};
        s.tail_memory = s.allocator->AllocateSparseMemory(requirements, tail_memory, tail_offset);
        if (s.tail_memory == VK_NULL_HANDLE) {
            return false;
        }
        s.bound_bytes += requirements.size;
        opaque_binds.push_back(VkSparseMemoryBind{
            .resourceOffset = s.sparse.imageMipTailOffset,
            .size = s.sparse.imageMipTailSize,
            .memory = tail_memory,
            .memoryOffset = tail_offset,
            .flags = 0,
        });
    }
    const VkSparseImageMemoryBindInfo image_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(image_binds.size()),
        .pBinds = image_binds.data(),
    };
    const VkSparseImageOpaqueMemoryBindInfo opaque_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(opaque_binds.size()),
        .pBinds = opaque_binds.data(),
    };
    const VkBindSparseInfo bind_info{
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .bufferBindCount = 0,
        .pBufferBinds = nullptr,
        .imageOpaqueBindCount = opaque_binds.empty() ? 0U : 1U,
        .pImageOpaqueBinds = opaque_binds.empty() ? nullptr : &opaque_bind_info,
        .imageBindCount = image_binds.empty() ? 0U : 1U,
        .pImageBinds = image_binds.empty() ? nullptr : &image_bind_info,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    vk::Fence fence = device.GetLogical().CreateFence(VkFenceCreateInfo{
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    });
    VkResult result;
    {
        std::scoped_lock lock{scheduler->submit_mutex};
        result = device.GetGraphicsQueue().BindSparse(bind_info, *fence);
    }
    if (result != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Sparse tiled image {:#x}: binding the zeroed block failed ({})",
                  gpu_addr, static_cast<int>(result));
        return false;
    }
    fence.Wait();
    // Every block now reads the shared block (and the tail its own memory): zero them all.
    ClearTiles();
    return true;
}

void Image::ClearTiles() {
    scheduler->RequestOutsideRenderPassOperationContext();
    const VkImage vk_image = *original_image;
    const bool was_initialized = initialized;
    scheduler->Record([vk_image, was_initialized](vk::CommandBuffer cmdbuf) {
        static constexpr VkImageSubresourceRange range{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const VkImageMemoryBarrier to_transfer{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = was_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        const VkImageMemoryBarrier to_general{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               to_transfer);
        cmdbuf.ClearColorImage(vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VkClearColorValue{},
                               range);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                               to_general);
    });
    initialized = true;
}

bool Image::BackTilesWhole() {
    SparseLayerMemory& s = sparse_layers;
    if (s.zero_block == VK_NULL_HANDLE) {
        return true;
    }
    std::vector<VideoCommon::LevelRect> rects;
    for (u32 level = 0; level < s.levels; ++level) {
        rects.push_back({static_cast<s32>(level), 0, 0, (std::max)(s.width >> level, 1U),
                         (std::max)(s.height >> level, 1U)});
    }
    if (!BindTiles(rects)) {
        return false;
    }
    // No block reads the shared one any more.
    s.allocator->FreeSparseMemory(s.zero_block);
    s.zero_block = VK_NULL_HANDLE;
    s.bound_bytes -= s.requirements.alignment;
    ClearTiles();
    return true;
}

// Sparse retries can fail every frame under pressure. Count each failure site separately.
static bool ShouldLogSparseFailure(std::atomic<u64>& failures) noexcept {
    const u64 count = failures.fetch_add(1, std::memory_order_relaxed) + 1;
    return count <= 4 || std::has_single_bit(count);
}

bool Image::BindTiles(std::span<const VideoCommon::LevelRect> rects) {
    SparseLayerMemory& s = sparse_layers;
    if (s.allocator == nullptr) {
        return false;
    }
    const Device& device = runtime->device;
    const u64 tile = s.requirements.alignment;
    const VkMemoryRequirements tile_requirements{
        .size = tile,
        .alignment = tile,
        .memoryTypeBits = s.requirements.memoryTypeBits,
    };
    std::vector<VkSparseImageMemoryBind> image_binds;
    std::vector<VkSparseMemoryBind> opaque_binds;
    std::vector<VmaAllocation*> fresh; // Blocks given memory by this call
    bool fresh_tail = false;
    // A failed bind leaves the blocks as they were, so the next call tries them again.
    const auto roll_back = [&] {
        for (VmaAllocation* const allocation : fresh) {
            s.allocator->FreeSparseMemory(*allocation);
            *allocation = VK_NULL_HANDLE;
            s.bound_bytes -= tile;
        }
        if (fresh_tail) {
            s.allocator->FreeSparseMemory(s.tail_memory);
            s.tail_memory = VK_NULL_HANDLE;
            s.bound_bytes -= Common::AlignUp(s.sparse.imageMipTailSize, tile);
        }
    };
    bool needs_tail = false;
    for (const VideoCommon::LevelRect& rect : rects) {
        const u32 level = static_cast<u32>(rect.level);
        if (level >= s.tail_level) {
            needs_tail = true;
            continue;
        }
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        const u32 tiles_x = Common::DivCeil(width, s.tile_width);
        for (u32 ty = rect.y / s.tile_height; ty <= (rect.y + rect.height - 1) / s.tile_height;
             ++ty) {
            for (u32 tx = rect.x / s.tile_width; tx <= (rect.x + rect.width - 1) / s.tile_width;
                 ++tx) {
                VmaAllocation& allocation = s.level_tiles[level][size_t{ty} * tiles_x + tx];
                if (allocation != VK_NULL_HANDLE) {
                    continue;
                }
                VkDeviceMemory memory{};
                VkDeviceSize offset{};
                allocation = s.allocator->AllocateSparseMemory(tile_requirements, memory, offset);
                if (allocation == VK_NULL_HANDLE) {
                    static std::atomic<u64> failures{};
                    if (ShouldLogSparseFailure(failures)) {
                        LOG_WARNING(Render_Vulkan, "Sparse tiled image {:#x}: out of device memory",
                                    gpu_addr);
                    }
                    roll_back();
                    return false;
                }
                fresh.push_back(&allocation);
                s.bound_bytes += tile;
                const u32 x = tx * s.tile_width;
                const u32 y = ty * s.tile_height;
                image_binds.push_back(VkSparseImageMemoryBind{
                    .subresource{
                        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                        .mipLevel = level,
                        .arrayLayer = 0,
                    },
                    .offset{static_cast<s32>(x), static_cast<s32>(y), 0},
                    .extent{(std::min)(s.tile_width, width - x), (std::min)(s.tile_height, height - y),
                            1},
                    .memory = memory,
                    .memoryOffset = offset,
                    .flags = 0,
                });
            }
        }
    }
    if (needs_tail && s.tail_level < s.levels && s.tail_memory == VK_NULL_HANDLE) {
        const VkMemoryRequirements requirements{
            .size = Common::AlignUp(s.sparse.imageMipTailSize, tile),
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory memory{};
        VkDeviceSize offset{};
        s.tail_memory = s.allocator->AllocateSparseMemory(requirements, memory, offset);
        if (s.tail_memory == VK_NULL_HANDLE) {
            static std::atomic<u64> failures{};
            if (ShouldLogSparseFailure(failures)) {
                LOG_WARNING(Render_Vulkan, "Sparse tiled image {:#x}: out of device memory for the mip "
                                           "tail",
                            gpu_addr);
            }
            roll_back();
            return false;
        }
        fresh_tail = true;
        s.bound_bytes += requirements.size;
        opaque_binds.push_back(VkSparseMemoryBind{
            .resourceOffset = s.sparse.imageMipTailOffset,
            .size = s.sparse.imageMipTailSize,
            .memory = memory,
            .memoryOffset = offset,
            .flags = 0,
        });
    }
    if (image_binds.empty() && opaque_binds.empty()) {
        return true;
    }
    const VkSparseImageMemoryBindInfo image_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(image_binds.size()),
        .pBinds = image_binds.data(),
    };
    const VkSparseImageOpaqueMemoryBindInfo opaque_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(opaque_binds.size()),
        .pBinds = opaque_binds.data(),
    };
    const VkBindSparseInfo bind_info{
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .bufferBindCount = 0,
        .pBufferBinds = nullptr,
        .imageOpaqueBindCount = opaque_binds.empty() ? 0U : 1U,
        .pImageOpaqueBinds = opaque_binds.empty() ? nullptr : &opaque_bind_info,
        .imageBindCount = image_binds.empty() ? 0U : 1U,
        .pImageBinds = image_binds.empty() ? nullptr : &image_bind_info,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    // Bound before the command buffer that uploads the blocks is submitted (as BindLayers).
    vk::Fence fence;
    try {
        fence = device.GetLogical().CreateFence(VkFenceCreateInfo{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
    } catch (const vk::Exception& error) {
        roll_back();
        if (error.GetResult() != VK_ERROR_OUT_OF_DEVICE_MEMORY &&
            error.GetResult() != VK_ERROR_OUT_OF_HOST_MEMORY) {
            throw;
        }
        return false;
    }
    VkResult result;
    {
        std::scoped_lock lock{scheduler->submit_mutex};
        result = device.GetGraphicsQueue().BindSparse(bind_info, *fence);
    }
    if (result != VK_SUCCESS) {
        static std::atomic<u64> failures{};
        if (result == VK_ERROR_DEVICE_LOST || ShouldLogSparseFailure(failures)) {
            LOG_ERROR(Render_Vulkan, "Sparse tiled image {:#x}: binding failed ({})", gpu_addr,
                      static_cast<int>(result));
        }
        roll_back();
        if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY) {
            throw vk::Exception(result);
        }
        return false;
    }
    fence.Wait();
    return true;
}

std::vector<u32> Image::BindLayers(std::span<const u32> layers, bool* transient_failure) {
    SparseLayerMemory& s = sparse_layers;
    std::vector<u32> bound;
    if (transient_failure != nullptr) {
        *transient_failure = false;
    }
    if (s.layer_memory.empty()) {
        return bound;
    }
    const Device& device = runtime->device;
    const u64 tile = s.requirements.alignment;
    const u32 tail_lod = (std::min)(s.sparse.imageMipTailFirstLod, s.levels);
    const bool has_tail = tail_lod < s.levels;
    const bool single_tail =
        (s.sparse.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0;
    const VkDeviceSize cap = SparseLayersCap(device);
    std::vector<VkSparseImageMemoryBind> image_binds;
    std::vector<VkSparseMemoryBind> opaque_binds;
    const bool tail_was_bound = s.tail_memory != VK_NULL_HANDLE;
    std::vector<u32> fresh; // Layers given memory by this call
    // A failed bind leaves the layers as they were, so the next call tries them again.
    const auto roll_back = [&] {
        for (const u32 layer : fresh) {
            s.allocator->FreeSparseMemory(s.layer_memory[layer]);
            s.layer_memory[layer] = VK_NULL_HANDLE;
            s.bound_bytes -= s.layer_bytes;
        }
        if (s.tail_memory != VK_NULL_HANDLE && !tail_was_bound) {
            s.allocator->FreeSparseMemory(s.tail_memory);
            s.tail_memory = VK_NULL_HANDLE;
        }
    };
    for (const u32 layer : layers) {
        if (s.layer_memory[layer] != VK_NULL_HANDLE) {
            bound.push_back(layer);
            continue;
        }
        if (s.bound_bytes + s.layer_bytes > cap) {
            if (!std::exchange(s.warned, true)) {
                LOG_WARNING(Render_Vulkan, "Sparse layered image {:#x}: {} MiB bound, more layers "
                                           "stay without memory",
                            gpu_addr, s.bound_bytes >> 20);
            }
            continue;
        }
        const VkMemoryRequirements requirements{
            .size = s.layer_bytes,
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory memory{};
        VkDeviceSize offset{};
        const VmaAllocation allocation = s.allocator->AllocateSparseMemory(requirements, memory, offset);
        if (allocation == VK_NULL_HANDLE) {
            static std::atomic<u64> failures{};
            if (ShouldLogSparseFailure(failures)) {
                LOG_WARNING(Render_Vulkan, "Sparse layered image {:#x}: out of device memory", gpu_addr);
            }
            if (transient_failure != nullptr) {
                *transient_failure = true;
            }
            break;
        }
        s.layer_memory[layer] = allocation;
        s.bound_bytes += s.layer_bytes;
        fresh.push_back(layer);
        for (u32 level = 0; level < tail_lod; ++level) {
            const u32 width = (std::max)(s.width >> level, 1U);
            const u32 height = (std::max)(s.height >> level, 1U);
            image_binds.push_back(VkSparseImageMemoryBind{
                .subresource{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .mipLevel = level,
                    .arrayLayer = layer,
                },
                .offset{0, 0, 0},
                .extent{width, height, 1},
                .memory = memory,
                .memoryOffset = offset,
                .flags = 0,
            });
            offset += u64{Common::DivCeil(width, s.tile_width)} *
                      Common::DivCeil(height, s.tile_height) * tile;
        }
        if (has_tail && !single_tail) {
            opaque_binds.push_back(VkSparseMemoryBind{
                .resourceOffset = s.sparse.imageMipTailOffset + layer * s.sparse.imageMipTailStride,
                .size = s.sparse.imageMipTailSize,
                .memory = memory,
                .memoryOffset = offset,
                .flags = 0,
            });
        }
        bound.push_back(layer);
    }
    if (has_tail && single_tail && s.tail_memory == VK_NULL_HANDLE && !bound.empty()) {
        const VkMemoryRequirements requirements{
            .size = Common::AlignUp(s.sparse.imageMipTailSize, tile),
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory memory{};
        VkDeviceSize offset{};
        s.tail_memory = s.allocator->AllocateSparseMemory(requirements, memory, offset);
        if (s.tail_memory != VK_NULL_HANDLE) {
            opaque_binds.push_back(VkSparseMemoryBind{
                .resourceOffset = s.sparse.imageMipTailOffset,
                .size = s.sparse.imageMipTailSize,
                .memory = memory,
                .memoryOffset = offset,
                .flags = 0,
            });
        } else {
            static std::atomic<u64> failures{};
            if (ShouldLogSparseFailure(failures)) {
                LOG_WARNING(Render_Vulkan, "Sparse layered image {:#x}: out of device memory for the "
                                           "mip tail",
                            gpu_addr);
            }
            if (transient_failure != nullptr) {
                *transient_failure = true;
            }
            roll_back();
            return {};
        }
    }
    if (image_binds.empty() && opaque_binds.empty()) {
        return bound;
    }
    const VkSparseImageMemoryBindInfo image_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(image_binds.size()),
        .pBinds = image_binds.data(),
    };
    const VkSparseImageOpaqueMemoryBindInfo opaque_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(opaque_binds.size()),
        .pBinds = opaque_binds.data(),
    };
    const VkBindSparseInfo bind_info{
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .bufferBindCount = 0,
        .pBufferBinds = nullptr,
        .imageOpaqueBindCount = opaque_binds.empty() ? 0U : 1U,
        .pImageOpaqueBinds = opaque_binds.empty() ? nullptr : &opaque_bind_info,
        .imageBindCount = image_binds.empty() ? 0U : 1U,
        .pImageBinds = image_binds.empty() ? nullptr : &image_bind_info,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    // Bound before the command buffer that uploads the layers is submitted (as the multi-range
    // buffer cache does).
    vk::Fence fence;
    try {
        fence = device.GetLogical().CreateFence(VkFenceCreateInfo{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
    } catch (const vk::Exception& error) {
        roll_back();
        if (error.GetResult() != VK_ERROR_OUT_OF_DEVICE_MEMORY &&
            error.GetResult() != VK_ERROR_OUT_OF_HOST_MEMORY) {
            throw;
        }
        if (transient_failure != nullptr) {
            *transient_failure = true;
        }
        return {};
    }
    VkResult result;
    {
        std::scoped_lock lock{scheduler->submit_mutex};
        result = device.GetGraphicsQueue().BindSparse(bind_info, *fence);
    }
    if (result != VK_SUCCESS) {
        static std::atomic<u64> failures{};
        if (result == VK_ERROR_DEVICE_LOST || ShouldLogSparseFailure(failures)) {
            LOG_ERROR(Render_Vulkan, "Sparse layered image {:#x}: binding failed ({})", gpu_addr,
                      static_cast<int>(result));
        }
        roll_back();
        if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY) {
            throw vk::Exception(result);
        }
        if (transient_failure != nullptr) {
            *transient_failure = true;
        }
        return {};
    }
    fence.Wait();
    return bound;
}

VkImageView Image::StorageImageLayerView(s32 level, u32 layer) {
    const u32 layers = static_cast<u32>(info.resources.layers);
    if (storage_layer_views.empty()) {
        storage_layer_views.resize(storage_image_views.size() * layers);
    }
    auto& view = storage_layer_views[static_cast<size_t>(level) * layers + layer];
    if (!view) {
        view = MakeStorageView(runtime->device.GetLogical(), level, *(this->*current_image),
                               VK_FORMAT_A8B8G8R8_UNORM_PACK32, layer, 1);
    }
    return *view;
}

bool Image::IsRescaled() const noexcept {
    return True(flags & ImageFlagBits::Rescaled);
}

bool Image::ScaleUp(bool ignore) {
    const auto& resolution = runtime->resolution;
    if (!resolution.active) {
        return false;
    }
    if (True(flags & ImageFlagBits::Rescaled)) {
        return false;
    }
    if (runtime->HostImageIsBlockCompressed(info)) {
        runtime->NoteCompressedHostScale(info);
    }
    ASSERT(info.type != ImageType::Linear);
    flags |= ImageFlagBits::Rescaled;
    has_scaled = true;
    if (!scaled_image) {
        const bool is_2d = info.type == ImageType::e2D;
        const u32 scaled_width = resolution.ScaleUp(info.size.width);
        const u32 scaled_height = is_2d ? resolution.ScaleUp(info.size.height) : info.size.height;
        auto scaled_info = info;
        scaled_info.size.width = scaled_width;
        scaled_info.size.height = scaled_height;
        // HEADCHI_BC7: a picture that stays RGBA8 is scaled as RGBA8, as with Uncompressed.
        const bool bc7_kept = IsBc7KeptRgba8Astc(runtime->device, info);
        scaled_image = MakeImage(runtime->device, runtime->memory_allocator, scaled_info,
                                 bc7_kept ? std::span<const VkFormat>{HugeAstcViewFormats}
                                          : runtime->ViewFormats(info.format),
                                 AstcHostFormatIfBc7Kept(runtime->device, info), false, false,
                                 false, runtime, &scaled_pool_key, nullptr, &kept_views);
        ignore = false;
    }
    current_image = &Image::scaled_image;
    if (ignore) {
        return true;
    }
    if (aspect_mask == 0) {
        aspect_mask = ImageAspectMask(info.format);
    }
    if (NeedsScaleHelper()) {
        if (!BlitScaleHelper(true)) {
            current_image = &Image::original_image;
            return false;
        }
    } else {
        BlitScale(*scheduler, *original_image, *scaled_image, info, aspect_mask, resolution);
    }
    return true;
}

bool Image::ScaleDown(bool ignore) {
    const auto& resolution = runtime->resolution;
    if (!resolution.active) {
        return false;
    }
    if (False(flags & ImageFlagBits::Rescaled)) {
        return false;
    }
    ASSERT(info.type != ImageType::Linear);
    flags &= ~ImageFlagBits::Rescaled;
    current_image = &Image::original_image;
    if (ignore) {
        return true;
    }
    if (aspect_mask == 0) {
        aspect_mask = ImageAspectMask(info.format);
    }
    if (NeedsScaleHelper()) {
        if (!BlitScaleHelper(false)) {
            current_image = &Image::scaled_image;
            flags |= ImageFlagBits::Rescaled;
            return false;
        }
    } else {
        BlitScale(*scheduler, *scaled_image, *original_image, info, aspect_mask, resolution, false);
    }
    return true;
}

bool Image::BlitScaleHelper(bool scale_up) {
    using namespace VideoCommon;
    static constexpr auto BLIT_OPERATION = Tegra::Engines::Fermi2D::Operation::SrcCopy;
    const bool is_color{aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT};
    const bool is_bilinear{is_color && !IsPixelFormatInteger(info.format)};
    const auto operation = is_bilinear ? Tegra::Engines::Fermi2D::Filter::Bilinear
                                       : Tegra::Engines::Fermi2D::Filter::Point;

    const bool is_2d = info.type == ImageType::e2D;
    const auto& resolution = runtime->resolution;
    const u32 scaled_width = resolution.ScaleUp(info.size.width);
    const u32 scaled_height = is_2d ? resolution.ScaleUp(info.size.height) : info.size.height;
    std::unique_ptr<ImageView>& blit_view = scale_up ? scale_view : normal_view;
    std::optional<Framebuffer>& blit_framebuffer = scale_up ? scale_framebuffer : normal_framebuffer;
    if (!blit_view) {
        const auto view_info = ImageViewInfo(ImageViewType::e2D, info.format);
        blit_view = std::make_unique<ImageView>(*runtime, view_info, NULL_IMAGE_ID, *this);
    }

    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
    const u32 src_width = (scale_up ? info.size.width : scaled_width) >> samples_x;
    const u32 src_height = (scale_up ? info.size.height : scaled_height) >> samples_y;
    const u32 dst_width = (scale_up ? scaled_width : info.size.width) >> samples_x;
    const u32 dst_height = (scale_up ? scaled_height : info.size.height) >> samples_y;
    const Region2D src_region{
        .start = {0, 0},
        .end = {s32(src_width), s32(src_height)},
    };
    const Region2D dst_region{
        .start = {0, 0},
        .end = {s32(dst_width), s32(dst_height)},
    };
    const VkExtent2D extent{
        .width = (std::max)(scaled_width, info.size.width) >> samples_x,
        .height = (std::max)(scaled_height, info.size.height) >> samples_y,
    };

    auto* view_ptr = blit_view.get();
    if (aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (!blit_framebuffer)
            blit_framebuffer.emplace(*runtime, view_ptr, nullptr, extent, scale_up);
        if (info.num_samples > 1) {
            runtime->blit_image_helper.BlitColorMSAA(&*blit_framebuffer, *blit_view,
                dst_region, src_region);
        } else {
            runtime->blit_image_helper.BlitColor(&*blit_framebuffer, *blit_view,
                dst_region, src_region, operation, BLIT_OPERATION);
        }
    } else if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0) {
        if (!blit_framebuffer)
            blit_framebuffer.emplace(*runtime, nullptr, view_ptr, extent, scale_up);
        const bool has_stencil = (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        const bool can_blit_stencil =
            has_stencil && runtime->device.IsExtShaderStencilExportSupported();
        if (info.num_samples > 1) {
            runtime->blit_image_helper.BlitDepthStencilMSAA(&*blit_framebuffer, *blit_view,
                dst_region, src_region);
        } else if (can_blit_stencil) {
            runtime->blit_image_helper.BlitDepthStencil(&*blit_framebuffer, *blit_view,
                dst_region, src_region, operation, BLIT_OPERATION);
        } else {
            runtime->blit_image_helper.BlitDepth(&*blit_framebuffer, *blit_view, dst_region,
                                                 src_region);
        }
    } else {
        // TODO: Use helper blits where applicable
        flags &= ~ImageFlagBits::Rescaled;
        LOG_ERROR(Render_Vulkan, "Device does not support scaling format {}", info.format);
        return false;
    }
    return true;
}

bool Image::NeedsScaleHelper() const {
    const auto& device = runtime->device;
    if (info.num_samples > 1) {
        return true;
    }
    static constexpr auto OPTIMAL_FORMAT = FormatType::Optimal;
    const auto bc7_kept_format = AstcHostFormatIfBc7Kept(device, info);
    const auto vk_format =
        bc7_kept_format
            ? *bc7_kept_format
            : MaxwellToVK::SurfaceFormat(device, OPTIMAL_FORMAT, false, info.format).format;
    const auto blit_usage = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const bool needs_blit_helper = !device.IsFormatSupported(vk_format, blit_usage, OPTIMAL_FORMAT);
    return needs_blit_helper;
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info,
                     ImageId image_id_, Image& image)
    : VideoCommon::ImageViewBase{info, image.info, image_id_, image.gpu_addr},
      device{&runtime.device}, image_handle{image.Handle()},
      samples(ConvertSampleCount(image.info.num_samples)) {
    using Shader::TextureType;

    const VkImageAspectFlags aspect_mask = ImageViewAspectMask(info);
    std::array<SwizzleSource, 4> swizzle{
        SwizzleSource::R,
        SwizzleSource::G,
        SwizzleSource::B,
        SwizzleSource::A,
    };
    if (!info.IsRenderTarget()) {
        swizzle = info.Swizzle();
        TryTransformSwizzleIfNeeded(format, swizzle,
                        device->MustEmulateBGR565(),
                        !device->IsExt4444FormatsSupported());
        if ((aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
            std::ranges::transform(swizzle, swizzle.begin(), ConvertGreenRed);
            SanitizeDepthStencilSwizzle(swizzle, device->SupportsDepthStencilSwizzleOne());
        }
    }
    auto format_info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    if (IsHugeAstcArray(*device, image.info) || IsUnevenMipRgba8Astc(*device, image.info) ||
        IsBc7KeptRgba8Astc(*device, image.info)) {
        format_info.format = VideoCore::Surface::IsPixelFormatSRGB(format)
                                 ? VK_FORMAT_A8B8G8R8_SRGB_PACK32
                                 : VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    } else if (IsOpaqueBc1Astc(*device, image.info) && IsPixelFormatASTC(format)) {
        format_info.format = VideoCore::Surface::IsPixelFormatSRGB(format)
                                 ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK
                                 : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    }
    if (device->ApiVersion() >= VK_API_VERSION_1_3) {
        const VkFormatProperties3 properties3 =
            device->GetPhysical().GetFormatProperties3(format_info.format);
        supports_depth_comparison =
            (properties3.optimalTilingFeatures &
             VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0;
        supports_minmax_filter = (properties3.optimalTilingFeatures &
                                  VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_MINMAX_BIT) != 0;
    } else {
        supports_depth_comparison = true;
        supports_minmax_filter =
            (device->GetPhysical().GetFormatProperties(format_info.format).optimalTilingFeatures &
             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT) != 0;
    }
    if (VideoCommon::RenderTrace::Enabled() &&
        (aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
        LOG_DEBUG(Render_Vulkan,
                  "Render trace depth view: docked={} address={:#x} guest_format={} vk_format={} "
                  "image={}x{} layers={} view={}x{} base_level={} base_layer={} layers={} "
                  "aspects={:#x} compare_supported={} render_target={}",
                  Settings::IsDockedMode(), image.gpu_addr, info.format,
                  static_cast<u32>(format_info.format), image.info.size.width, image.info.size.height,
                  image.info.resources.layers, size.width, size.height, range.base.level,
                  range.base.layer, range.extent.layers, aspect_mask, supports_depth_comparison,
                  info.IsRenderTarget());
    }
    requires_border_color_format = NeedsExplicitBorderColorFormat(format_info.format);
    swizzle_mapping = VkComponentMapping{
        .r = ComponentSwizzle(swizzle[0]),
        .g = ComponentSwizzle(swizzle[1]),
        .b = ComponentSwizzle(swizzle[2]),
        .a = ComponentSwizzle(swizzle[3]),
    };
    has_identity_swizzle = swizzle[0] == SwizzleSource::R && swizzle[1] == SwizzleSource::G &&
                           swizzle[2] == SwizzleSource::B && swizzle[3] == SwizzleSource::A;
    const VkImageUsageFlags requested_view_usage = ImageUsageFlags(format_info, format);
    const VkImageUsageFlags image_usage = image.UsageFlags();
    const VkImageUsageFlags clamped_view_usage = requested_view_usage & image_usage;
    const VkImageViewUsageCreateInfo image_view_usage{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = nullptr,
        .usage = clamped_view_usage,
    };
    const VkImageViewASTCDecodeModeEXT astc_decode_mode{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT,
        .pNext = &image_view_usage,
        .decodeMode = VK_FORMAT_R8G8B8A8_UNORM,
    };
    const void* view_next = &image_view_usage;
    if (device->IsExtAstcDecodeModeSupported() && IsLdrAstcFormat(format_info.format)) {
        view_next = &astc_decode_mode;
    }
    const VkImageViewCreateInfo create_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = view_next,
        .flags = 0,
        .image = image.Handle(),
        .viewType = VkImageViewType{},
        .format = format_info.format,
        .components = swizzle_mapping,
        .subresourceRange = MakeSubresourceRange(aspect_mask, HostRange(image, info.range)),
    };
    const auto create = [&](TextureType tex_type, std::optional<u32> num_layers) {
        VkImageViewCreateInfo ci{create_info};
        ci.viewType = ImageViewType(tex_type);
        if (num_layers) {
            ci.subresourceRange.layerCount = *num_layers;
        }
        vk::ImageView handle =
            SpentViews::Timed([&] { return device->GetLogical().CreateImageView(ci); });
        if (device->HasDebuggingToolAttached()) {
            handle.SetObjectNameEXT(VideoCommon::Name(*this, gpu_addr).c_str());
        }
        image_views[static_cast<size_t>(tex_type)] = std::move(handle);
    };
    switch (info.type) {
    case VideoCommon::ImageViewType::e1D:
    case VideoCommon::ImageViewType::e1DArray:
        create(TextureType::Color1D, 1);
        create(TextureType::ColorArray1D, std::nullopt);
        render_target = Handle(TextureType::ColorArray1D);
        break;
    case VideoCommon::ImageViewType::e2D:
    case VideoCommon::ImageViewType::e2DArray:
    case VideoCommon::ImageViewType::Rect:
        if (ViewOnce::Mode() != 0 &&
            ViewOnce::OnePlainView({
                .plain_type = info.type != VideoCommon::ImageViewType::e2DArray,
                .image_2d = image.info.type == ImageType::e2D,
                .view_layers = info.range.extent.layers,
                .image_layers = image.info.resources.layers,
                .samples = image.info.num_samples,
            })) {
            MakePlainView(image, ViewOnce::PlainKey(create_info,
                                                    ViewOnce::BaseUsage(clamped_view_usage),
                                                    view_next == &astc_decode_mode));
            break;
        }
        create(TextureType::Color2D, 1);
        create(TextureType::ColorArray2D, std::nullopt);
        render_target = Handle(Shader::TextureType::ColorArray2D);
        // Native shaders can sample six layers of a 2D array as a cube (point-light shadows).
        // Adapted from a ported change.
        if (info.type == VideoCommon::ImageViewType::e2DArray && info.range.extent.layers >= 6 &&
            image.info.num_samples == 1 && IsCubeCompatible(*device, image.info)) {
            create(TextureType::ColorCube, 6);
            if (info.range.extent.layers % 6 == 0) {
                create(TextureType::ColorArrayCube, std::nullopt);
            }
        }
        break;
    case VideoCommon::ImageViewType::e3D:
        create(TextureType::Color3D, std::nullopt);
        render_target = Handle(Shader::TextureType::Color3D);
        break;
    case VideoCommon::ImageViewType::Cube:
    case VideoCommon::ImageViewType::CubeArray:
        create(TextureType::ColorCube, 6);
        create(TextureType::ColorArrayCube, std::nullopt);
        break;
    case VideoCommon::ImageViewType::Buffer:
        ASSERT(false);
        break;
    }
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info, ImageId image_id_, Image& image, const SlotVector<Image>& slot_imgs)
    : ImageView{runtime, info, image_id_, image}
{
    slot_images = &slot_imgs;
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageInfo& info,
                     const VideoCommon::ImageViewInfo& view_info, GPUVAddr gpu_addr_)
    : VideoCommon::ImageViewBase{info, view_info, gpu_addr_},
      buffer_size{VideoCommon::CalculateGuestSizeInBytes(info)} {}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::NullImageViewParams& params)
    : VideoCommon::ImageViewBase{params}, device{&runtime.device} {
    if (device->HasNullDescriptor()) {
        return;
    }

    // Handle fallback for devices without nullDescriptor
    ImageInfo info{};
    info.format = PixelFormat::A8B8G8R8_UNORM;

    null_image = MakeImage(*device, runtime.memory_allocator, info, {});
    image_handle = *null_image;
    for (u32 i = 0; i < Shader::NUM_TEXTURE_TYPES; i++) {
        image_views[i] = MakeView(VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_IMAGE_ASPECT_COLOR_BIT);
    }
}

ImageView::~ImageView() = default;

void ImageView::MakePlainView(Image& image, const ViewOnce::ViewKey& key) {
    using Shader::TextureType;
    plain_key = key;
    vk::ImageView& plain = image_views[static_cast<size_t>(TextureType::Color2D)];
    vk::ImageView& array = image_views[static_cast<size_t>(TextureType::ColorArray2D)];
    // Views a pooled image brought along (HEADCHI_VIEW_ONCE=2), or one made ahead
    // (HEADCHI_TARGET_LEARN); none otherwise.
    plain = image.TakeKeptView(key);
    image.NoteLearnedView(key, static_cast<bool>(plain));
    array = image.TakeKeptView(ViewOnce::ArrayKey(key));
    if (device->HasDebuggingToolAttached()) {
        // The views kept their last owner's name.
        for (const vk::ImageView* const view : {&plain, &array}) {
            if (*view) {
                view->SetObjectNameEXT(VideoCommon::Name(*this, gpu_addr).c_str());
            }
        }
    }
    if (!plain) {
        plain = MakeKeyedView(key);
    }
    array_pending = !array;
    render_target = *plain;
}

vk::ImageView ImageView::MakeKeyedView(const ViewOnce::ViewKey& key) const {
    const ViewOnce::CreateInfo ci{key};
    vk::ImageView handle =
        SpentViews::Timed([&] { return device->GetLogical().CreateImageView(ci.view); });
    if (ViewOnce::CheckOn()) [[unlikely]] {
        ViewOnce::g_ledger.Made(*handle, key);
    }
    if (device->HasDebuggingToolAttached()) {
        handle.SetObjectNameEXT(VideoCommon::Name(*this, gpu_addr).c_str());
    }
    return handle;
}

VkImageView ImageView::MakePendingArrayView() const {
    vk::ImageView& array = image_views[static_cast<size_t>(Shader::TextureType::ColorArray2D)];
    array = MakeKeyedView(ViewOnce::ArrayKey(plain_key));
    array_pending = false;
    return *array;
}

VkImageView ImageView::DepthView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (depth_view) {
        return *depth_view;
    }
    const auto& info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    depth_view = MakeView(info.format, VK_IMAGE_ASPECT_DEPTH_BIT);
    return *depth_view;
}

VkImageView ImageView::StencilView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (stencil_view) {
        return *stencil_view;
    }
    const auto& info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    stencil_view = MakeView(info.format, VK_IMAGE_ASPECT_STENCIL_BIT);
    return *stencil_view;
}

VkImageView ImageView::ColorView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (color_view) {
        return *color_view;
    }
    color_view = MakeView(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    return *color_view;
}

VkImageView ImageView::StorageView(Shader::TextureType texture_type,
                                   Shader::ImageFormat image_format, bool is_byte_addressed) {
    if (is_byte_addressed &&
        (texture_type != Shader::TextureType::Color2D ||
         image_format != Shader::ImageFormat::R32_UINT ||
         !Shader::IsByteAddressed32BitColorFormat(static_cast<Shader::TexturePixelFormat>(format)) ||
         (type != VideoCommon::ImageViewType::e2D && type != VideoCommon::ImageViewType::Rect) ||
         samples != VK_SAMPLE_COUNT_1_BIT || range.extent.layers != 1 || range.extent.levels != 1 ||
         size.depth != 1 || size.width == 0 || size.height == 0 || !image_handle)) {
        throw Shader::RuntimeError("Unsupported byte-addressed B32 image binding: format {} type {} "
                                   "samples {} layers {} levels {} size {}x{}x{}",
                                   format, type, samples, range.extent.layers,
                                   range.extent.levels, size.width, size.height, size.depth);
    }
    if (image_handle) {
        if (image_format == Shader::ImageFormat::Typeless) {
            if (!typeless_storage_view) {
                auto info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
                typeless_storage_view = MakeView(info.format, VK_IMAGE_ASPECT_COLOR_BIT, texture_type);
            }
            return *typeless_storage_view;
        }
        if (!storage_views)
            storage_views.emplace();
        auto& views{storage_views->formats[static_cast<size_t>(image_format)]};
        auto& view{views[size_t(texture_type)]};
        if (!view)
            view = MakeView(Format(image_format), VK_IMAGE_ASPECT_COLOR_BIT, texture_type);
        return *view;
    }
    return VK_NULL_HANDLE;
}

bool ImageView::IsRescaled() const noexcept {
    return (*slot_images)[image_id].IsRescaled();
}

vk::ImageView ImageView::MakeView(VkFormat vk_format, VkImageAspectFlags aspect_mask,
                                  std::optional<Shader::TextureType> texture_type) {
    VkImageViewType view_type = ImageViewType(type);
    VkImageSubresourceRange subresource_range = MakeSubresourceRange(aspect_mask, range);
    const auto is_3d = [](VkImageViewType t) { return t == VK_IMAGE_VIEW_TYPE_3D; };
    if (texture_type && is_3d(ImageViewType(*texture_type)) != is_3d(view_type)) {
        // A 3D view of a 2D image (or the reverse) is invalid in Vulkan and aborts on Metal; keep
        // the image's own type when the shader's declared dimension disagrees with it.
        LOG_WARNING(Render_Vulkan,
                    "Shader image type {} does not match view type {} at 0x{:x} (format={} "
                    "size={}x{}x{}), using the view type",
                    *texture_type, type, gpu_addr, format, size.width, size.height, size.depth);
        texture_type.reset();
    }
    if (texture_type) {
        view_type = ImageViewType(*texture_type);
        switch (view_type) {
        case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
        case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            break;
        default:
            subresource_range.layerCount = 1;
            break;
        }
    }
    return device->GetLogical().CreateImageView({
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = image_handle,
        .viewType = view_type,
        .format = vk_format,
        .components{
            .r = VK_COMPONENT_SWIZZLE_IDENTITY,
            .g = VK_COMPONENT_SWIZZLE_IDENTITY,
            .b = VK_COMPONENT_SWIZZLE_IDENTITY,
            .a = VK_COMPONENT_SWIZZLE_IDENTITY,
        },
        .subresourceRange = subresource_range,
    });
}

CustomBorderColorBudget::~CustomBorderColorBudget() {
    Release();
}

CustomBorderColorBudget::CustomBorderColorBudget(CustomBorderColorBudget&& rhs) noexcept
    : device_ptr{std::exchange(rhs.device_ptr, nullptr)}, held{std::exchange(rhs.held, 0)} {}

CustomBorderColorBudget& CustomBorderColorBudget::operator=(
    CustomBorderColorBudget&& rhs) noexcept {
    if (this != &rhs) {
        Release();
        device_ptr = std::exchange(rhs.device_ptr, nullptr);
        held = std::exchange(rhs.held, 0);
    }
    return *this;
}

bool CustomBorderColorBudget::TryAcquire(const Device& device, size_t count) {
    if (!device.TryReserveCustomBorderColorSamplers(count)) {
        return false;
    }
    device_ptr = &device;
    held += count;
    return true;
}

void CustomBorderColorBudget::Release() noexcept {
    if (device_ptr != nullptr) {
        device_ptr->ReleaseCustomBorderColorSamplers(held);
    }
    device_ptr = nullptr;
    held = 0;
}

f32 TextureCacheRuntime::OcarinaFsrLodBias() {
    if (!ocarina_fsr_lod_bias) {
        const bool ocarina = Settings::GetCurrentProgramID() == 0x0400486024DEC000ULL;
        const auto backend = ResolveOcarinaUpscaler(device);
        if (!ocarina) {
            ocarina_fsr_lod_bias = 0.0f;
        } else if (backend == VideoCommon::OcarinaUpscaleBackend::Fsr &&
                   Fsr4Upscaler::RunsUnjittered(device)) {
            // FSR 4 takes the scene without camera jitter: a sharper mip would only shimmer.
            ocarina_fsr_lod_bias = 0.0f;
            LOG_INFO(Render_Vulkan, "Ocarina texture LOD bias 0 (FSR 4 without camera jitter)");
        } else {
            // From the sizes, docked (handheld drops the bias). Max Resolution: the scene is
            // 1440p tall, or what oot_render_height made it, and the output 4K (or the picked
            // output; one below 1440p from a lowered scene is made at its own size). Without it
            // the game's dynamic scene (1080p at most) goes to 1440p. DLAA (the quality when the
            // game started) keeps the scene's size. FRITCHII_DLSS_SCALED: the scaled scene, and
            // a scene above the output is upscaled to its own size (supersampling).
            const bool max_resolution = Settings::OcarinaMaxResolutionOn();
            u32 render_height =
                max_resolution
                    ? Settings::OcarinaRenderHeightFor(Settings::AppliedOcarinaRenderHeight())
                    : 1080;
            const auto& resolution = Settings::values.resolution_info;
            if (VideoCommon::OcarinaScaledUpscale() && resolution.active) {
                render_height = static_cast<u32>(
                    static_cast<f32>(render_height) * resolution.up_factor + 0.5f);
            }
            const bool dlaa = backend == VideoCommon::OcarinaUpscaleBackend::Dlss &&
                              Settings::GetNvidiaDlssRuntimeSettings().quality ==
                                  Settings::NvidiaDlssQuality::Native;
            // The output: oot_upscale_output (Auto: 4K, or the game's own 1440p picture with
            // FRITCHII_FSR_OUTPUT; 1440p without Max Resolution), the scene's size for 1x AA.
            const auto plan = VideoCommon::PlanOcarinaPassOutput(
                OcarinaUpscaleOutput(device).height, max_resolution,
                Settings::OcarinaRenderHeightFor(Settings::AppliedOcarinaRenderHeight()), dlaa,
                OcarinaFsrOutputsGameSize(backend));
            const u32 output_height =
                plan.native_aa ? render_height
                : plan.small_height != 0
                    ? plan.small_height
                    : std::max(render_height, plan.big_height != 0 ? plan.big_height : 1440U);
            const bool dlss_jitter =
                VideoCommon::OcarinaDlssJitterOn(Settings::values.oot_dlss_jitter.GetValue());
            const int mode = VideoCommon::OcarinaLodRatioMode();
            const auto choice = Settings::values.oot_texture_sharpness.GetValue();
            ocarina_fsr_lod_bias = VideoCommon::OcarinaTextureLodBias(
                backend, render_height, output_height, dlss_jitter, mode, choice,
                Settings::values.oot_lod_bias_custom.GetValue());
            LOG_INFO(Render_Vulkan,
                     "Ocarina texture LOD bias {:.2f} ({} {}p -> {}p, texture sharpness {}, "
                     "DLSS jitter {}, FRITCHII_OOT_LOD_RATIO={})",
                     *ocarina_fsr_lod_bias, VideoCommon::OcarinaBackendName(backend),
                     render_height, output_height, Settings::CanonicalizeEnum(choice),
                     dlss_jitter ? "on" : "off", mode);
        }
    }
    return *ocarina_fsr_lod_bias;
}

Sampler::Sampler(TextureCacheRuntime& runtime, const Tegra::Texture::TSCEntry& tsc) {
    const auto& device = runtime.device;
    device_ptr = &device;
    descriptor = tsc;
    border_color = tsc.BorderColor();
    srgb_border_color = tsc.SrgbBorderColor();

    const f32 max_anisotropy = std::clamp(tsc.MaxAnisotropy(), 1.0f, 16.0f);
    default_anisotropy = static_cast<f32>(1U << tsc.max_anisotropy);

    const VkFilter mag_filter{MaxwellToVK::Sampler::Filter(tsc.mag_filter)};
    const VkFilter min_filter{MaxwellToVK::Sampler::Filter(tsc.min_filter)};
    const VkSamplerMipmapMode mipmap_mode{MaxwellToVK::Sampler::MipmapMode(tsc.mipmap_filter)};

    const VkSamplerAddressMode wrap_u{
        MaxwellToVK::Sampler::WrapMode(device, tsc.wrap_u, tsc.mag_filter)};
    const VkSamplerAddressMode wrap_v{
        MaxwellToVK::Sampler::WrapMode(device, tsc.wrap_v, tsc.mag_filter)};
    const VkSamplerAddressMode wrap_p{
        MaxwellToVK::Sampler::WrapMode(device, tsc.wrap_p, tsc.mag_filter)};
    const bool samples_border = wrap_u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                                wrap_v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                                wrap_p == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;

    reduction_mode = MaxwellToVK::SamplerReduction(tsc.reduction_filter);

    has_added_anisotropy = max_anisotropy > default_anisotropy;
    has_linear_filtering = mag_filter == VK_FILTER_LINEAR || min_filter == VK_FILTER_LINEAR ||
                           mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR;
    has_depth_comparison = tsc.depth_compare_enabled != 0;
    has_minmax_reduction = reduction_mode != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE_EXT;
    has_srgb_border_color = tsc.srgb_conversion != 0 && srgb_border_color != border_color;
    if (has_minmax_reduction && !device.IsExtSamplerFilterMinmaxSupported()) {
        LOG_WARNING(Render_Vulkan, "VK_EXT_sampler_filter_minmax is required");
        has_minmax_reduction = false;
    }
    has_custom_border_colors = samples_border && device.IsCustomBorderColorUsable();
    needs_swizzle_mapping = has_custom_border_colors && device.NeedsBorderColorSwizzleMapping();

    if (has_custom_border_colors && GPU::Logging::IsActive()) {
        GPU::Logging::GPULogger::GetInstance().LogExtensionUsage(
            "VK_EXT_custom_border_color", "Sampler::Sampler");
    }
    if (device.IsExtBorderColorSwizzleSupported() && GPU::Logging::IsActive()) {
        GPU::Logging::GPULogger::GetInstance().LogExtensionUsage(
            "VK_EXT_border_color_swizzle", "Sampler::Sampler");
    }

    f32 min_lod = 0.0f;
    f32 max_lod = 0.25f;
    if (tsc.mipmap_filter != TextureMipmapFilter::None) {
        min_lod = tsc.MinLod();
        max_lod = tsc.MaxLod();
        // EDEN_NX2_FORCE_LOD0: sample only the top mip level (debug aid for mip layout problems).
        if (static const bool force_lod0 = std::getenv("EDEN_NX2_FORCE_LOD0") != nullptr; force_lod0) {
            min_lod = 0.0f;
            max_lod = 0.25f;
        }
    }
    // Ocarina with FSR: FSR renders below the output size, so textures would pick the render
    // size's mips; the bias keeps the output's detail (VideoCommon::OcarinaFsrLodBias).
    f32 lod_bias = tsc.LodBias();
    ocarina_fsr_failed = &runtime.ocarina_fsr_failed;
    spare_sampler = &runtime.spare_sampler;
    if (const f32 fsr_lod_bias = runtime.OcarinaFsrLodBias();
        fsr_lod_bias != 0.0f && tsc.mipmap_filter != TextureMipmapFilter::None) {
        const f32 biased = std::clamp(lod_bias + fsr_lod_bias, -15.0f, 15.0f);
        added_lod_bias = biased - lod_bias;
        lod_bias = biased;
    }
    base_ci = VkSamplerCreateInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .magFilter = mag_filter,
        .minFilter = min_filter,
        .mipmapMode = mipmap_mode,
        .addressModeU = wrap_u,
        .addressModeV = wrap_v,
        .addressModeW = wrap_p,
        .mipLodBias = lod_bias,
        .anisotropyEnable = static_cast<VkBool32>(max_anisotropy > 1.0f),
        .maxAnisotropy = max_anisotropy,
        .compareEnable = static_cast<VkBool32>(tsc.depth_compare_enabled),
        .compareOp = MaxwellToVK::Sampler::DepthCompareFunction(tsc.depth_compare_func),
        .minLod = min_lod,
        .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT,
        .unnormalizedCoordinates = VK_FALSE,
    };
    variants.reserve(1);
    Emplace(VariantKey{});
}

Sampler::VariantKey Sampler::MakeKey(const ImageView& image_view, bool is_depth) const noexcept {
    VariantKey key{};
    key.reduce_anisotropy = has_added_anisotropy && !image_view.SupportsAnisotropy();
    key.force_nearest = has_linear_filtering && IsPixelFormatInteger(image_view.format);
    key.drop_reduction = has_minmax_reduction && !image_view.SupportsMinmaxFilter();
    key.drop_custom_border = has_custom_border_colors && image_view.RequiresBorderColorFormat();
    key.srgb_border = has_srgb_border_color && IsPixelFormatSRGB(image_view.format);
    // A compare-enabled TSC read by a plain (non-Dref) sample: Maxwell ignores the comparison,
    // Vulkan leaves it undefined and AMD returns the 0/1 compare result (Ocarina forest fog
    // composite read alpha 0 -> black screen). Use a variant without comparison.
    key.drop_compare = has_depth_comparison && !is_depth;
    // The FSR bias is for the game's textures. Images the GPU wrote (render targets: bloom and
    // blur chains, reflections, fog) keep the game's own bias, or they'd read a mip too sharp.
    // So does every image in handheld mode (the console mode can change in-session), and after
    // the upscaler failed this session (the game's pass runs again).
    if (added_lod_bias != 0.0f) {
        const Image* const image = image_view.BackingImage();
        key.drop_lod_bias = !VideoCommon::KeepOcarinaFsrLodBias(
            Settings::IsDockedMode(), *ocarina_fsr_failed,
            image != nullptr && True(image->flags & ImageFlagBits::GpuModified));
    }
    if (needs_swizzle_mapping && !key.drop_custom_border && !image_view.HasIdentitySwizzle()) {
        const VkComponentMapping& mapping = image_view.Swizzle();
        key.swizzle = {mapping.r, mapping.g, mapping.b, mapping.a};
    }
    return key;
}

VkSampler Sampler::Find(const VariantKey& key) const noexcept {
    const auto it = std::ranges::find(variants, key, &Variant::key);
    if (it == variants.end()) {
        return VK_NULL_HANDLE;
    }
    return it->Get();
}

VkSampler Sampler::Emplace(VariantKey key) {
    bool custom_border = has_custom_border_colors && !key.drop_custom_border;
    if (custom_border && !custom_border_color_budget.TryAcquire(*device_ptr, 1)) {
        static bool warned_budget = false;
        if (!warned_budget) {
            warned_budget = true;
        }
        custom_border = false;
        key.drop_custom_border = true;
        key.swizzle = {};
        if (const VkSampler existing = Find(key); existing != VK_NULL_HANDLE) {
            return existing;
        }
    }

    std::array<float, 4> color = border_color;
    if (key.srgb_border) {
        color = srgb_border_color;
    }
    const VkSamplerCustomBorderColorCreateInfoEXT border_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
        .pNext = nullptr,
        .customBorderColor = std::bit_cast<VkClearColorValue>(color),
        .format = VK_FORMAT_UNDEFINED,
    };
    const VkSamplerBorderColorComponentMappingCreateInfoEXT mapping_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT,
        .pNext = &border_ci,
        .components{key.swizzle[0], key.swizzle[1], key.swizzle[2], key.swizzle[3]},
        .srgb = VK_FALSE,
    };
    const void* chain = nullptr;
    if (custom_border) {
        chain = &border_ci;
        if (key.HasSwizzle()) {
            chain = &mapping_ci;
        }
    }
    const VkSamplerReductionModeCreateInfoEXT reduction_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO_EXT,
        .pNext = chain,
        .reductionMode = reduction_mode,
    };
    if (has_minmax_reduction && !key.drop_reduction) {
        chain = &reduction_ci;
    }

    VkSamplerCreateInfo create_info = base_ci;
    if (key.drop_lod_bias) {
        create_info.mipLodBias -= added_lod_bias;
    }
    if (key.drop_compare) {
        create_info.compareEnable = VK_FALSE;
    }
    create_info.pNext = chain;
    if (key.force_nearest) {
        create_info.magFilter = VK_FILTER_NEAREST;
        create_info.minFilter = VK_FILTER_NEAREST;
        create_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        create_info.anisotropyEnable = VK_FALSE;
        create_info.maxAnisotropy = 1.0f;
    } else if (key.reduce_anisotropy) {
        create_info.anisotropyEnable = static_cast<VkBool32>(default_anisotropy > 1.0f);
        create_info.maxAnisotropy = default_anisotropy;
    }
    if (!custom_border) {
        create_info.borderColor = ConvertBorderColor(color);
    }
    // Drivers limit how many samplers exist (maxSamplerAllocationCount: about 4,000 on NVIDIA) and
    // the cache keeps every one. Past that a sampler that is close enough beats ending the game:
    // this sampler's first variant, or else the first sampler made (linear filtering).
    Variant variant{.key = key};
    try {
        // FRITCHII_TEST_SAMPLER_LIMIT=<n> (boot, TEST): the driver refuses samplers after n.
        static const u32 test_limit = [] {
            const char* const value = std::getenv("FRITCHII_TEST_SAMPLER_LIMIT");
            return value != nullptr ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
        }();
        static std::atomic<u32> made{0};
        if (test_limit != 0 && made.fetch_add(1, std::memory_order_relaxed) >= test_limit) {
            throw vk::Exception(VK_ERROR_TOO_MANY_OBJECTS);
        }
        variant.sampler = device_ptr->GetLogical().CreateSampler(create_info);
        VkSampler none = VK_NULL_HANDLE;
        spare_sampler->compare_exchange_strong(none, *variant.sampler, std::memory_order_relaxed);
    } catch (const vk::Exception& exception) {
        const VkResult result = exception.GetResult();
        variant.borrowed =
            !variants.empty() ? variants.front().Get() : spare_sampler->load(std::memory_order_relaxed);
        if ((result != VK_ERROR_TOO_MANY_OBJECTS && result != VK_ERROR_OUT_OF_HOST_MEMORY &&
             result != VK_ERROR_OUT_OF_DEVICE_MEMORY) ||
            variant.borrowed == VK_NULL_HANDLE) {
            throw;
        }
        static std::atomic<u32> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_ERROR(Render_Vulkan,
                      "The driver refused a sampler ({}, its limit is {}): using another one",
                      string_VkResult(result),
                      device_ptr->GetMaxSamplerAllocationCount());
        }
    }
    variants.push_back(std::move(variant));
    return variants.back().Get();
}

VkSampler Sampler::HandleFor(const ImageView& image_view, bool is_depth) {
    VariantKey key = MakeKey(image_view, is_depth);
    if (variants.size() >= MAX_VARIANTS) {
        key.srgb_border = false;
        key.swizzle = {};
    }
    VkSampler handle = Find(key);
    if (handle == VK_NULL_HANDLE) {
        handle = Emplace(key);
    }
    if (VideoCommon::RenderTrace::Enabled() && (is_depth || has_depth_comparison)) {
        static thread_local std::set<std::tuple<VkSampler, VkImage, s32, s32, s32, bool, bool>> seen;
        if (seen.size() < 4096 &&
            seen.emplace(handle, image_view.ImageHandle(), image_view.range.base.level,
                         image_view.range.base.layer, image_view.range.extent.layers,
                         is_depth, Settings::IsDockedMode()).second) {
            LOG_DEBUG(Render_Vulkan,
                      "Render trace depth sampler: docked={} address={:#x} format={} {}x{} "
                      "base_level={} base_layer={} layers={} shader_depth={} compare_enable={} compare_op={} "
                      "compare_supported={} min_filter={} mag_filter={} border={} address_modes={}/{}/{}",
                      Settings::IsDockedMode(), image_view.GpuAddr(), image_view.format,
                      image_view.size.width, image_view.size.height, image_view.range.base.level,
                      image_view.range.base.layer,
                      image_view.range.extent.layers, is_depth, base_ci.compareEnable,
                      static_cast<u32>(base_ci.compareOp), image_view.SupportsDepthComparison(),
                      static_cast<u32>(key.force_nearest ? VK_FILTER_NEAREST : base_ci.minFilter),
                      static_cast<u32>(key.force_nearest ? VK_FILTER_NEAREST : base_ci.magFilter),
                      static_cast<u32>(base_ci.borderColor), static_cast<u32>(base_ci.addressModeU),
                      static_cast<u32>(base_ci.addressModeV), static_cast<u32>(base_ci.addressModeW));
        }
    }
    return handle;
}

Framebuffer::Framebuffer(TextureCacheRuntime& runtime, std::span<ImageView*, NUM_RT> color_buffers,
                         ImageView* depth_buffer, const VideoCommon::RenderTargets& key)
    : render_area{VkExtent2D{
          .width = key.size.width,
          .height = key.size.height,
      }} {
    CreateFramebuffer(runtime, color_buffers, depth_buffer, key.is_rescaled);
    if (runtime.device.HasDebuggingToolAttached()) {
        framebuffer.SetObjectNameEXT(VideoCommon::Name(key).c_str());
    }
}

Framebuffer::Framebuffer(TextureCacheRuntime& runtime, ImageView* color_buffer,
                         ImageView* depth_buffer, VkExtent2D extent, bool is_rescaled_)
    : render_area{extent} {
    std::array<ImageView*, NUM_RT> color_buffers{color_buffer};
    CreateFramebuffer(runtime, color_buffers, depth_buffer, is_rescaled_);
}

Framebuffer::~Framebuffer() = default;

void Framebuffer::CreateFramebuffer(TextureCacheRuntime& runtime,
                                    std::span<ImageView*, NUM_RT> color_buffers,
                                    ImageView* depth_buffer, bool is_rescaled_) {
    boost::container::small_vector<VkImageView, NUM_RT * 2 + 2> attachments;
    RenderPassKey renderpass_key{};
    // A framebuffer can't have more layers than any of its attachments: one with more layers
    // than a color target makes the driver write the extra layers past that image's memory.
    s32 num_layers = (std::numeric_limits<s32>::max)();

    is_rescaled = is_rescaled_;
    const auto& resolution = runtime.resolution;

    u32 width = (std::numeric_limits<u32>::max)();
    u32 height = (std::numeric_limits<u32>::max)();
    for (size_t index = 0; index < NUM_RT; ++index) {
        const ImageView* const color_buffer = color_buffers[index];
        if (!color_buffer) {
            renderpass_key.color_formats[index] = PixelFormat::Invalid;
            continue;
        }
        width = (std::min)(width, is_rescaled ? resolution.ScaleUp(color_buffer->size.width)
                                            : color_buffer->size.width);
        height = (std::min)(height, is_rescaled ? resolution.ScaleUp(color_buffer->size.height)
                                              : color_buffer->size.height);
        attachments.push_back(color_buffer->RenderTarget());
        renderpass_key.color_formats[index] = color_buffer->format;
        num_layers = (std::min)(num_layers, color_buffer->range.extent.layers);
        images[num_images] = color_buffer->ImageHandle();
        image_ranges[num_images] = MakeSubresourceRange(color_buffer);
        rt_map[index] = num_images;
        samples = color_buffer->Samples();
        ++num_images;
    }
    const size_t num_colors = attachments.size();
    VkImage depth_image = VK_NULL_HANDLE;
    VkImageAspectFlags depth_aspect_mask = 0;
    if (depth_buffer) {
        width = (std::min)(width, is_rescaled ? resolution.ScaleUp(depth_buffer->size.width)
                                            : depth_buffer->size.width);
        height = (std::min)(height, is_rescaled ? resolution.ScaleUp(depth_buffer->size.height)
                                              : depth_buffer->size.height);
        attachments.push_back(depth_buffer->RenderTarget());
        renderpass_key.depth_format = depth_buffer->format;
        num_layers = (std::min)(num_layers, depth_buffer->range.extent.layers);
        images[num_images] = depth_buffer->ImageHandle();
        const VkImageSubresourceRange subresource_range = MakeSubresourceRange(depth_buffer);
        image_ranges[num_images] = subresource_range;
        samples = depth_buffer->Samples();
        ++num_images;
        has_depth = (subresource_range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        has_stencil = (subresource_range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        depth_image = depth_buffer->ImageHandle();
        depth_aspect_mask = subresource_range.aspectMask;
    } else {
        renderpass_key.depth_format = PixelFormat::Invalid;
    }
    if (num_layers == (std::numeric_limits<s32>::max)()) {
        num_layers = 1;
    }
    layers = static_cast<u32>((std::max)(num_layers, 1));
    LOG_DEBUG(Render_Vulkan,
              "Framebuffer layers: layers={}, color0_layers={}, depth_layers={}, attachments={}",
              layers, color_buffers[0] ? color_buffers[0]->range.extent.layers : 0,
              depth_buffer ? depth_buffer->range.extent.layers : 0, attachments.size());
    renderpass_key.samples = samples;
    const bool do_resolve_color = ENABLE_MSAA_TILER_RESOLVE &&
        samples != VK_SAMPLE_COUNT_1_BIT && num_colors > 0 && runtime.device.IsTiler();
    renderpass_key.resolve_color = do_resolve_color;

    const bool do_resolve_depth_stencil = ENABLE_MSAA_TILER_RESOLVE &&
        samples != VK_SAMPLE_COUNT_1_BIT && depth_image != VK_NULL_HANDLE &&
        runtime.device.IsTiler() &&
        SupportsDepthStencilResolve(runtime.device, renderpass_key.depth_format);
    renderpass_key.resolve_depth_stencil = do_resolve_depth_stencil;

    discard_msaa_color = ENABLE_MSAA_RESOLVE_CONSUME && MsaaDiscardEnabled() && do_resolve_color;
    discard_msaa_depth_stencil =
        ENABLE_MSAA_RESOLVE_CONSUME && MsaaDiscardEnabled() && do_resolve_depth_stencil;

    renderpass = runtime.render_pass_cache.Get(renderpass_key);
    render_pass_key = renderpass_key;
    render_pass_cache = &runtime.render_pass_cache;
    runtime_ptr = &runtime;
    render_area.width = (std::min)(render_area.width, width);
    render_area.height = (std::min)(render_area.height, height);
    const FramebufferSize size = ClampFramebufferSize(
        {render_area.width, render_area.height, layers},
        {runtime.device.GetMaxFramebufferWidth(), runtime.device.GetMaxFramebufferHeight(),
         runtime.device.GetMaxFramebufferLayers()});
    render_area = VkExtent2D{.width = size.width, .height = size.height};
    layers = size.layers;

    if (do_resolve_color) {
        for (size_t index = 0; index < NUM_RT; ++index) {
            const PixelFormat format = renderpass_key.color_formats[index];
            if (format == PixelFormat::Invalid) {
                continue;
            }
            const VkFormat vk_format =
                MaxwellToVK::SurfaceFormat(runtime.device, FormatType::Optimal, true, format).format;
            const VkImage msaa_image = images[rt_map[index]];
            attachments.push_back(runtime.GetOrCreateResolveShadow(
                msaa_image, vk_format, render_area, layers, VK_IMAGE_ASPECT_COLOR_BIT));
            resolve_shadow_images[num_resolve_shadows++] = msaa_image;
        }
    }

    if (do_resolve_depth_stencil) {
        const VkFormat vk_format =
            MaxwellToVK::SurfaceFormat(runtime.device, FormatType::Optimal, true,
                                       renderpass_key.depth_format)
                .format;
        attachments.push_back(runtime.GetOrCreateResolveShadow(depth_image, vk_format, render_area,
                                                               layers, depth_aspect_mask));
        resolve_shadow_images[num_resolve_shadows++] = depth_image;
    }

    num_color_buffers = static_cast<u32>(num_colors);
    framebuffer = runtime.device.GetLogical().CreateFramebuffer({
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = renderpass,
        .attachmentCount = static_cast<u32>(attachments.size()),
        .pAttachments = attachments.data(),
        .width = render_area.width,
        .height = render_area.height,
        .layers = layers,
    });
}

void Framebuffer::MarkResolveShadowsUpToDate() const {
    if (runtime_ptr == nullptr) {
        return;
    }
    for (u32 index = 0; index < num_resolve_shadows; ++index) {
        runtime_ptr->MarkResolveShadowUpToDate(resolve_shadow_images[index]);
    }
}

VkRenderPass Framebuffer::RenderPassVariant(u32 color_clear_mask, bool depth_stencil_clear,
                                            u32 color_discard_mask,
                                            bool depth_stencil_discard) const {
    if (color_clear_mask == 0 && !depth_stencil_clear && color_discard_mask == 0 &&
        !depth_stencil_discard) {
        return renderpass;
    }
    static_assert(NUM_RT <= 8);
    const u32 variant_key = color_clear_mask | (color_discard_mask << 8) |
                            (static_cast<u32>(depth_stencil_clear) << 16) |
                            (static_cast<u32>(depth_stencil_discard) << 17);
    for (u32 index = 0; index < num_memoized_variants; ++index) {
        if (variant_keys[index] == variant_key) {
            return variant_render_passes[index];
        }
    }
    RenderPassKey key = render_pass_key;
    key.color_clear_mask = color_clear_mask;
    key.depth_stencil_clear = depth_stencil_clear;
    key.color_discard_mask = color_discard_mask;
    key.depth_stencil_discard = depth_stencil_discard;
    const VkRenderPass variant = render_pass_cache->Get(key);
    if (num_memoized_variants < variant_keys.size()) {
        variant_keys[num_memoized_variants] = variant_key;
        variant_render_passes[num_memoized_variants] = variant;
        ++num_memoized_variants;
    }
    return variant;
}

void TextureCacheRuntime::AccelerateImageUpload(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles,
    u32 z_start, u32 z_count) {

    if (IsPixelFormatASTC(image.info.format)) {
        // HEADCHI_BC7: its encoder takes the same route. HEADCHI_SPENT_VIEWS below is for the
        // RGBA8 decode alone: a BC7 picture has no decode views of its own (they are the
        // scratch picture's).
        if ((bc_encoder_pass || bc7_encoder_pass) && WillUseGpuBcnTranscode(device, image.info)) {
            if (AstcBatches::Enabled()) [[unlikely]] {
                const ImageInfo& info = image.info;
                const u32 layers = static_cast<u32>(info.resources.layers);
                const u32 batch = AstcBatches::BatchLayers(
                    info.size.width, info.size.height, static_cast<u32>(info.resources.levels),
                    layers);
                if (batch < layers) {
                    return TranscodeAstcToBcnBatches(image, map, swizzles, batch);
                }
            }
            return TranscodeAstcToBcn(image, map, swizzles);
        }
        astc_decoder_pass->Assemble(image, map, swizzles);
        if (SpentViews::Enabled()) [[unlikely]] {
            image.LetDecodeViewsGo();
        }
        return;
    }

    if (!Settings::values.gpu_unswizzle_enabled.GetValue() || !bl3d_unswizzle_pass) {
        if (IsPixelFormatBCn(image.info.format) && image.info.type == ImageType::e3D) {
            ASSERT(false && "GPU unswizzle is disabled for BCn 3D texture");
        }
        ASSERT(false);
        return;
    }

    if (bl3d_unswizzle_pass && IsPixelFormatBCn(image.info.format) && image.info.type == ImageType::e3D && image.info.resources.levels == 1 && image.info.resources.layers == 1) {
        return bl3d_unswizzle_pass->Unswizzle(image, map, swizzles, z_start, z_count);
    }

    ASSERT(false);
}

bool TextureCacheRuntime::AccelerateImageUploadLayers(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles, std::span<const u32> layers) {
    // BCn-hosted ASTC arrays cannot take an RGBA8 STORAGE view. Decode and encode only the
    // written layers, then copy those layers into the existing BC1/BC3 image.
    if (WillUseGpuBcnTranscode(device, image.info)) {
        if (!bc_encoder_pass && !bc7_encoder_pass) {
            // The caller restores the exact layer bitmap before setting CpuModified.
            TransitionImageLayout(image);
            return false;
        }
        return TranscodeAstcToBcnLayers(image, map, swizzles, layers);
    }
    astc_decoder_pass->AssembleLayers(image, map, swizzles, layers);
    return true;
}

void TextureCacheRuntime::TranscodeAstcToBcn(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles) {
    const ImageInfo& info = image.info;
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    const u32 levels = static_cast<u32>(info.resources.levels);
    const u32 layers = static_cast<u32>(info.resources.layers);
    // The BC encoder declares layout(rgba8). Identical byte layout is not enough:
    // its storage image view must have the matching R8G8B8A8_UNORM format.
    constexpr VkFormat DecodeFormat = VK_FORMAT_R8G8B8A8_UNORM;
    const auto recoverable_oom = [](const vk::Exception& exception) noexcept {
        const VkResult result = exception.GetResult();
        return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    const auto refuse = [&] {
        // RefreshContents already cleared CpuModified. Restore it so the next use uploads again.
        image.flags |= VideoCommon::ImageFlagBits::CpuModified;
        TransitionImageLayout(image);
    };
    // A decode image of the same shape the GPU is done with: title 1's title screen decodes
    // dozens of textures a frame, mostly of a few shapes. Making one took 263 us; from VMA's
    // shared blocks 90 us, but freeing them there left ~1 GB of those blocks unused.
    const auto reusable = std::ranges::find_if(free_transcodes, [&](const PendingTranscode& t) {
        return t.width == width && t.height == height && t.levels == levels && t.layers == layers;
    });
    PendingTranscode pending;
    if (reusable != free_transcodes.end()) {
        pending = std::move(*reusable);
        free_transcodes.erase(reusable);
    } else {
        const VkImageCreateInfo decode_ci{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = DecodeFormat,
            .extent = {width, height, 1},
            .mipLevels = levels,
            .arrayLayers = layers,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        vk::Image decode = memory_allocator.TryCreateImage(decode_ci, true);
        if (!decode && !free_transcodes.empty()) {
            // The GPU is done with these: their memory goes back to the driver now.
            free_transcodes.clear();
            decode = memory_allocator.TryCreateImage(decode_ci, true);
        }
        if (!decode) {
            static u32 logged{};
            if (logged++ < 32) {
                LOG_ERROR(Render_Vulkan,
                          "No memory to decode ASTC image {:#x} ({}x{}, {} levels); uploading it "
                          "again when it is next used",
                          image.gpu_addr, width, height, levels);
            }
            refuse();
            return;
        }
        pending = PendingTranscode{
            .tick = 0,
            .image = std::move(decode),
            .views = {},
            .width = width,
            .height = height,
            .levels = levels,
            .layers = layers,
            .unused_frames = 0,
        };
        try {
            pending.views.reserve(levels);
            for (u32 level = 0; level < levels; ++level) {
                pending.views.push_back(
                    MakeStorageView(device.GetLogical(), level, *pending.image, DecodeFormat));
            }
        } catch (const vk::Exception& exception) {
            if (!recoverable_oom(exception)) {
                throw;
            }
            refuse();
            return;
        } catch (const std::bad_alloc&) {
            refuse();
            return;
        }
    }

    // Build the copy list before AssembleInto records commands that name pending.image.
    const bool bc3 = !IsOpaqueBc1Astc(device, info) &&
                     Settings::GetAstcRecompression() != Settings::AstcRecompression::Bc1;
    const u64 block_bytes = bc3 ? 16 : 8;
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies;
    u64 total = 0;
    try {
        copies.reserve(levels);
        for (u32 level = 0; level < levels; ++level) {
            const u32 level_width = (std::max)(width >> level, 1U);
            const u32 level_height = (std::max)(height >> level, 1U);
            const u32 blocks_x = Common::DivCeil(level_width, 4U);
            const u32 blocks_y = Common::DivCeil(level_height, 4U);
            const u64 size = u64{blocks_x} * blocks_y * layers * block_bytes;
            copies.push_back({
                .buffer_offset = total,
                .buffer_size = size,
                .buffer_row_length = blocks_x * 4,
                .buffer_image_height = blocks_y * 4,
                .image_subresource{
                    .base_level = static_cast<s32>(level),
                    .base_layer = 0,
                    .num_layers = static_cast<s32>(layers),
                },
                .image_offset{0, 0, 0},
                .image_extent{level_width, level_height, 1},
            });
            total += size;
        }
    } catch (const std::bad_alloc&) {
        refuse();
        return;
    }

    struct QueueSlot {
        std::deque<PendingTranscode>& queue;
        bool held{false};
        ~QueueSlot() {
            if (held) {
                queue.pop_back();
            }
        }
        void Keep() noexcept {
            held = false;
        }
    } slot{pending_transcodes};
    try {
        pending_transcodes.emplace_back(PendingTranscode{
            .tick = ~u64{0},
            .image = {},
            .views = {},
            .width = 0,
            .height = 0,
            .levels = 0,
            .layers = 0,
            .unused_frames = 0,
        });
        slot.held = true;
    } catch (const std::bad_alloc&) {
        refuse();
        return;
    }

    const auto retire = [&]() noexcept {
        if (!pending.image) {
            return;
        }
        pending.tick = scheduler.CurrentTick();
        pending_transcodes.back() = std::move(pending);
        slot.Keep();
    };

    bool recorded = false;
    try {
        recorded = true;
        astc_decoder_pass->AssembleInto(
            info, 0, image.guest_size_bytes,
            ASTCDecoderPass::Target{
                .image = *pending.image,
                .aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT,
                .initialized = false,
                .level_view = [&pending](s32 level) { return *pending.views[level]; },
                .wait = true,
            },
            map, swizzles);

        // Request stays after the decode submit, matching the pin success path. A non-deferred
        // stamp taken now is the post-submit tick; encode and copy record into that tick.
        StagingBufferRef output{};
        try {
            output = staging_buffer_pool.Request(total, MemoryUsage::DeviceLocal);
        } catch (const vk::Exception& exception) {
            retire();
            if (!recoverable_oom(exception)) {
                throw;
            }
            static u32 logged{};
            if (logged++ < 32) {
                LOG_ERROR(Render_Vulkan,
                          "No memory for ASTC transcode output {:#x} ({} bytes); uploading it "
                          "again when it is next used",
                          image.gpu_addr, total);
            }
            refuse();
            return;
        } catch (const std::bad_alloc&) {
            retire();
            refuse();
            return;
        }

        if (bc7_encoder_pass) {
            // HEADCHI_BC7: 16 bytes a block as BC3, so the copy list above holds. The card
            // stamps the time before the first level's dispatch and after the last one's.
            const u64 blocks = total / 16;
            const bool timed =
                bc7_encoder_pass->BeginTimed(bc7_frame, blocks, Bc7TimedAsLoading());
            for (u32 level = 0; level < levels; ++level) {
                bc7_encoder_pass->Encode(*pending.views[level],
                                         copies[level].image_extent.width,
                                         copies[level].image_extent.height, layers,
                                         VideoCommon::HeadchiBc7::Quality, output.buffer,
                                         output.offset, total, copies[level].buffer_offset);
            }
            if (timed) {
                bc7_encoder_pass->EndTimed();
            }
            NoteBc7Encode(image, blocks, timed);
        } else {
            for (u32 level = 0; level < levels; ++level) {
                bc_encoder_pass->Encode(*pending.views[level], copies[level].image_extent.width,
                                        copies[level].image_extent.height, layers, bc3,
                                        output.buffer, output.offset, total,
                                        copies[level].buffer_offset);
            }
        }
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
        });
        image.UploadMemory(output.buffer, output.offset, copies);
        retire();
    } catch (const vk::Exception& exception) {
        if (recorded) {
            retire();
        }
        if (!recoverable_oom(exception)) {
            throw;
        }
        refuse();
    } catch (const std::bad_alloc&) {
        if (recorded) {
            retire();
        }
        refuse();
    } catch (...) {
        if (recorded) {
            retire();
        }
        throw;
    }
}

// The batches are Lichii's (zortos293/Lichii#3412 and #3881, danieljesus), without its fused pass.
void TextureCacheRuntime::TranscodeAstcToBcnBatches(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles, u32 batch) {
    const ImageInfo& info = image.info;
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    const u32 levels = static_cast<u32>(info.resources.levels);
    const u32 layers = static_cast<u32>(info.resources.layers);
    constexpr VkFormat DecodeFormat = VK_FORMAT_R8G8B8A8_UNORM;
    const auto recoverable_oom = [](const vk::Exception& exception) noexcept {
        const VkResult result = exception.GetResult();
        return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    const auto refuse = [&] {
        // As TranscodeAstcToBcn: the next use uploads again. The flag first, nothing after it may
        // stop it.
        image.flags |= VideoCommon::ImageFlagBits::CpuModified;
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
            LOG_ERROR(Render_Vulkan,
                      "No memory to transcode ASTC image {:#x} ({}x{}, {} levels, {} of {} layers "
                      "at a time); uploading it again when it is next used",
                      image.gpu_addr, width, height, levels, batch, layers);
        }
        TransitionImageLayout(image);
    };

    const bool bc3 = !IsOpaqueBc1Astc(device, info) &&
                     Settings::GetAstcRecompression() != Settings::AstcRecompression::Bc1;
    const u64 block_bytes = bc3 ? 16 : 8;
    {
        static std::atomic<u32> told{};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_INFO(Render_Vulkan,
                     "ASTC image {:#x} ({}x{}, {} levels): {} of {} layers at a time "
                     "(HEADCHI_ASTC_BATCHES=1)",
                     image.gpu_addr, width, height, levels, batch, layers);
        }
    }

    PendingTranscode pending;
    std::vector<u64> level_offset;
    std::vector<u64> layer_bytes;
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies;
    u64 total = 0;
    bool queued = false;
    const auto leave_queue = [&]() noexcept {
        if (queued) {
            pending_transcodes.pop_back();
        }
    };
    // The memory, before the first command is recorded.
    try {
        for (;;) {
            const auto reusable =
                std::ranges::find_if(free_transcodes, [&](const PendingTranscode& t) {
                    return t.width == width && t.height == height && t.levels == levels &&
                           t.layers == batch;
                });
            if (reusable != free_transcodes.end()) {
                pending = std::move(*reusable);
                free_transcodes.erase(reusable);
                break;
            }
            const VkImageCreateInfo decode_ci{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = DecodeFormat,
                .extent = {width, height, 1},
                .mipLevels = levels,
                .arrayLayers = batch,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_STORAGE_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            };
            vk::Image decode = memory_allocator.TryCreateImage(decode_ci, true);
            if (!decode) {
                if (!free_transcodes.empty()) {
                    // The GPU is done with these: their memory goes back to the driver now.
                    free_transcodes.clear();
                } else if (batch > 1) {
                    batch = (batch + 1) / 2;
                } else {
                    refuse();
                    return;
                }
                continue;
            }
            pending = PendingTranscode{
                .tick = 0,
                .image = std::move(decode),
                .views = {},
                .width = width,
                .height = height,
                .levels = levels,
                .layers = batch,
                .unused_frames = 0,
            };
            pending.views.reserve(levels);
            for (u32 level = 0; level < levels; ++level) {
                pending.views.push_back(
                    MakeStorageView(device.GetLogical(), level, *pending.image, DecodeFormat));
            }
            break;
        }
        level_offset.reserve(levels);
        layer_bytes.reserve(levels);
        copies.reserve(levels);
        for (u32 level = 0; level < levels; ++level) {
            const u32 blocks_x = Common::DivCeil((std::max)(width >> level, 1U), 4U);
            const u32 blocks_y = Common::DivCeil((std::max)(height >> level, 1U), 4U);
            level_offset.push_back(total);
            layer_bytes.push_back(u64{blocks_x} * blocks_y * block_bytes);
            total += layer_bytes.back() * batch;
        }
        if (!pending.blocks || pending.blocks_size < total) {
            const VkBufferCreateInfo blocks_ci{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = total,
                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            };
            pending.blocks_size = 0;
            try {
                pending.blocks = memory_allocator.CreateBuffer(blocks_ci, MemoryUsage::DeviceLocal);
            } catch (const vk::Exception& exception) {
                if (!recoverable_oom(exception)) {
                    throw;
                }
                // What waits for reuse goes first; then over the budget rather than never.
                free_transcodes.clear();
                staging_buffer_pool.ReleaseIdleBuffers();
                pending.blocks =
                    memory_allocator.CreateBufferOverBudget(blocks_ci, MemoryUsage::DeviceLocal, 1);
            }
            pending.blocks_size = total;
        }
        // Its place in the queue now, so that handing the memory back later cannot fail.
        pending_transcodes.push_back(PendingTranscode{
            .tick = ~u64{0},
            .image = {},
            .views = {},
            .width = 0,
            .height = 0,
            .levels = 0,
            .layers = 0,
            .unused_frames = 0,
        });
        queued = true;
    } catch (const vk::Exception& exception) {
        leave_queue();
        if (!recoverable_oom(exception)) {
            throw;
        }
        refuse();
        return;
    } catch (const std::bad_alloc&) {
        leave_queue();
        refuse();
        return;
    }
    // Whatever happens from here on, commands may name the decode image and the block buffer: both
    // are kept until the GPU is past the tick this function ends in. Moves only.
    SCOPE_EXIT {
        pending.tick = scheduler.CurrentTick();
        pending_transcodes.back() = std::move(pending);
    };

    // Recording allocates too. When it fails at a later batch, the layers before it are already on
    // their way, but the image is not whole: it is marked again and the next use uploads all of it.
    try {
        for (u32 first = 0; first < layers; first += batch) {
            const AstcBatches::Batch group = AstcBatches::BatchAt(
                first, batch, layers, info.layer_stride, image.guest_size_bytes);
            if (first != 0) {
                // The previous batch's encode reads the decode image and its copy reads the blocks;
                // this batch overwrites both.
                scheduler.RequestOutsideRenderPassOperationContext();
                scheduler.Record([](vk::CommandBuffer cmdbuf) {
                    AstcBatches::RecordBetweenBatches(cmdbuf);
                });
            }
            // The swizzles describe one layer's levels and the decoder steps layer_stride from the
            // start of its input, so a batch is the same image with fewer layers.
            ImageInfo group_info = info;
            group_info.resources.layers = static_cast<s32>(group.count);
            StagingBufferRef group_map = map;
            group_map.offset += group.guest_offset;
            astc_decoder_pass->AssembleInto(
                group_info, 0, static_cast<size_t>(group.guest_size),
                ASTCDecoderPass::Target{
                    .image = *pending.image,
                    .aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT,
                    // Its own barrier names only writes: RecordBetweenBatches has the reads.
                    .initialized = first != 0,
                    .level_view = [&pending](s32 level) { return *pending.views[level]; },
                    // Submits only with the last batch: `map` is free once the GPU is past this tick.
                    .wait = group.last,
                },
                group_map, swizzles);
            copies.clear();
            // HEADCHI_BC7: as in TranscodeAstcToBcn, a batch at a time. `bc3` is true for BC7
            // (astc_opaque is only set for BC3), so the sizes above are 16 bytes a block.
            u64 bc7_blocks = 0;
            bool timed = false;
            if (bc7_encoder_pass) {
                for (const u64 bytes : layer_bytes) {
                    bc7_blocks += bytes / 16 * group.count;
                }
                timed = bc7_encoder_pass->BeginTimed(bc7_frame, bc7_blocks, Bc7TimedAsLoading());
            }
            for (u32 level = 0; level < levels; ++level) {
                const u32 level_width = (std::max)(width >> level, 1U);
                const u32 level_height = (std::max)(height >> level, 1U);
                if (bc7_encoder_pass) {
                    bc7_encoder_pass->Encode(*pending.views[level], level_width, level_height,
                                             group.count, VideoCommon::HeadchiBc7::Quality,
                                             *pending.blocks, 0, total, level_offset[level]);
                } else {
                    bc_encoder_pass->Encode(*pending.views[level], level_width, level_height,
                                            group.count, bc3, *pending.blocks, 0, total,
                                            level_offset[level]);
                }
                copies.push_back({
                    .buffer_offset = level_offset[level],
                    .buffer_size = layer_bytes[level] * group.count,
                    .buffer_row_length = Common::DivCeil(level_width, 4U) * 4,
                    .buffer_image_height = Common::DivCeil(level_height, 4U) * 4,
                    .image_subresource{
                        .base_level = static_cast<s32>(level),
                        .base_layer = static_cast<s32>(group.first),
                        .num_layers = static_cast<s32>(group.count),
                    },
                    .image_offset{0, 0, 0},
                    .image_extent{level_width, level_height, 1},
                });
            }
            if (bc7_encoder_pass) {
                if (timed) {
                    bc7_encoder_pass->EndTimed();
                }
                if (first == 0) {
                    NoteBc7Encode(image, bc7_blocks, timed);
                } else {
                    NoteBc7Batch(bc7_blocks, timed);
                }
            }
            scheduler.Record([](vk::CommandBuffer cmdbuf) {
                const VkMemoryBarrier barrier{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
            });
            // The first copy into a new image takes all of it out of the undefined layout.
            image.UploadMemory(*pending.blocks, 0, copies);
        }
    } catch (const vk::Exception& exception) {
        image.flags |= VideoCommon::ImageFlagBits::CpuModified;
        if (!recoverable_oom(exception)) {
            throw;
        }
        refuse();
    } catch (const std::bad_alloc&) {
        refuse();
    } catch (...) {
        image.flags |= VideoCommon::ImageFlagBits::CpuModified;
        throw;
    }
}

bool TextureCacheRuntime::TranscodeAstcToBcnLayers(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles, std::span<const u32> layers) {
    const ImageInfo& info = image.info;
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    const u32 levels = static_cast<u32>(info.resources.levels);
    const u32 count = static_cast<u32>(layers.size());
    constexpr VkFormat DecodeFormat = VK_FORMAT_R8G8B8A8_UNORM;
    const auto recoverable_oom = [](const vk::Exception& exception) noexcept {
        const VkResult result = exception.GetResult();
        return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    const auto refuse = [&] {
        // The caller restores the exact layer bitmap before setting CpuModified.
        TransitionImageLayout(image);
        return false;
    };
    const auto reusable = std::ranges::find_if(free_transcodes, [&](const PendingTranscode& t) {
        return t.width == width && t.height == height && t.levels == levels && t.layers == count;
    });
    PendingTranscode pending;
    if (reusable != free_transcodes.end()) {
        pending = std::move(*reusable);
        free_transcodes.erase(reusable);
    } else {
        const VkImageCreateInfo decode_ci{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = DecodeFormat,
            .extent = {width, height, 1},
            .mipLevels = levels,
            .arrayLayers = count,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        vk::Image decode = memory_allocator.TryCreateImage(decode_ci, true);
        if (!decode && !free_transcodes.empty()) {
            free_transcodes.clear();
            decode = memory_allocator.TryCreateImage(decode_ci, true);
        }
        if (!decode) {
            static u32 logged{};
            if (logged++ < 32) {
                LOG_ERROR(Render_Vulkan,
                          "No memory to decode ASTC layers {:#x} ({}x{}, {} levels, {} layers); "
                          "uploading those layers again when the image is next used",
                          image.gpu_addr, width, height, levels, count);
            }
            return refuse();
        }
        pending = PendingTranscode{
            .tick = 0,
            .image = std::move(decode),
            .views = {},
            .width = width,
            .height = height,
            .levels = levels,
            .layers = count,
            .unused_frames = 0,
        };
        try {
            pending.views.reserve(levels);
            for (u32 level = 0; level < levels; ++level) {
                pending.views.push_back(
                    MakeStorageView(device.GetLogical(), level, *pending.image, DecodeFormat));
            }
        } catch (const vk::Exception& exception) {
            if (!recoverable_oom(exception)) {
                throw;
            }
            return refuse();
        } catch (const std::bad_alloc&) {
            return refuse();
        }
    }

    // Allocate every host object the later GPU work needs before AssembleInto records commands
    // that name pending.image. A throw after that point would otherwise destroy the image while
    // those commands are still in flight.
    const bool bc3 = !IsOpaqueBc1Astc(device, info) &&
                     Settings::GetAstcRecompression() != Settings::AstcRecompression::Bc1;
    const u64 block_bytes = bc3 ? 16 : 8;
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies;
    u64 total = 0;
    std::vector<u64> level_offset;
    std::vector<u64> layer_bytes;
    try {
        level_offset.resize(levels);
        layer_bytes.resize(levels);
        copies.reserve(static_cast<size_t>(levels) * count);
        for (u32 level = 0; level < levels; ++level) {
            const u32 level_width = (std::max)(width >> level, 1U);
            const u32 level_height = (std::max)(height >> level, 1U);
            const u32 blocks_x = Common::DivCeil(level_width, 4U);
            const u32 blocks_y = Common::DivCeil(level_height, 4U);
            layer_bytes[level] = u64{blocks_x} * blocks_y * block_bytes;
            level_offset[level] = total;
            total += layer_bytes[level] * count;
            for (u32 i = 0; i < count; ++i) {
                copies.push_back({
                    .buffer_offset = level_offset[level] + layer_bytes[level] * i,
                    .buffer_size = layer_bytes[level],
                    .buffer_row_length = blocks_x * 4,
                    .buffer_image_height = blocks_y * 4,
                    .image_subresource{
                        .base_level = static_cast<s32>(level),
                        .base_layer = static_cast<s32>(layers[i]),
                        .num_layers = 1,
                    },
                    .image_offset{0, 0, 0},
                    .image_extent{level_width, level_height, 1},
                });
            }
        }
    } catch (const std::bad_alloc&) {
        return refuse();
    }

    StagingBufferRef output{};
    try {
        // Deferred: AssembleInto submits, so a stamp taken now would expire before encode/copy.
        output = staging_buffer_pool.Request(total, MemoryUsage::DeviceLocal, true);
    } catch (const vk::Exception& exception) {
        if (!recoverable_oom(exception)) {
            throw;
        }
        static u32 logged{};
        if (logged++ < 32) {
            LOG_ERROR(Render_Vulkan,
                      "No memory for ASTC layer transcode output {:#x} ({} bytes); uploading "
                      "those layers again when the image is next used",
                      image.gpu_addr, total);
        }
        return refuse();
    } catch (const std::bad_alloc&) {
        return refuse();
    }
    struct DeferredOutputGuard {
        StagingBufferPool& pool;
        StagingBufferRef& ref;
        ~DeferredOutputGuard() {
            pool.FreeDeferred(ref);
        }
    } output_guard{staging_buffer_pool, output};

    struct QueueSlot {
        std::deque<PendingTranscode>& queue;
        bool held{false};
        ~QueueSlot() {
            if (held) {
                queue.pop_back();
            }
        }
        void Keep() noexcept {
            held = false;
        }
    } slot{pending_transcodes};
    try {
        pending_transcodes.emplace_back(PendingTranscode{
            .tick = ~u64{0},
            .image = {},
            .views = {},
            .width = 0,
            .height = 0,
            .levels = 0,
            .layers = 0,
            .unused_frames = 0,
        });
        slot.held = true;
    } catch (const std::bad_alloc&) {
        return refuse();
    }

    const auto retire = [&]() noexcept {
        if (!pending.image) {
            return;
        }
        pending.tick = scheduler.CurrentTick();
        pending_transcodes.back() = std::move(pending);
        slot.Keep();
    };

    bool recorded = false;
    try {
        // Packed staging holds `count` layers in order. Decode them as a compact array so the
        // temporary image never needs a view of an unwritten neighbor.
        ImageInfo packed_info = info;
        packed_info.resources.layers = static_cast<s32>(count);
        const size_t packed_guest = static_cast<size_t>(info.layer_stride) * count;
        recorded = true;
        astc_decoder_pass->AssembleInto(
            packed_info, 0, packed_guest,
            ASTCDecoderPass::Target{
                .image = *pending.image,
                .aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT,
                .initialized = false,
                .level_view = [&pending](s32 level) { return *pending.views[level]; },
                .wait = true,
            },
            map, swizzles);

        // HEADCHI_BC7: as in TranscodeAstcToBcn.
        const u64 bc7_blocks = total / 16;
        const bool timed = bc7_encoder_pass && bc7_encoder_pass->BeginTimed(bc7_frame, bc7_blocks,
                                                                            Bc7TimedAsLoading());
        for (u32 level = 0; level < levels; ++level) {
            const u32 level_width = (std::max)(width >> level, 1U);
            const u32 level_height = (std::max)(height >> level, 1U);
            if (bc7_encoder_pass) {
                bc7_encoder_pass->Encode(*pending.views[level], level_width, level_height, count,
                                         VideoCommon::HeadchiBc7::Quality, output.buffer,
                                         output.offset, total, level_offset[level]);
            } else {
                bc_encoder_pass->Encode(*pending.views[level], level_width, level_height, count,
                                        bc3, output.buffer, output.offset, total,
                                        level_offset[level]);
            }
        }
        if (bc7_encoder_pass) {
            if (timed) {
                bc7_encoder_pass->EndTimed();
            }
            NoteBc7Encode(image, bc7_blocks, timed);
        }
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
        });
        image.UploadMemory(output.buffer, output.offset, copies);
        retire();
        return true;
    } catch (const vk::Exception& exception) {
        if (recorded) {
            retire();
        }
        if (!recoverable_oom(exception)) {
            throw;
        }
        return refuse();
    } catch (const std::bad_alloc&) {
        if (recorded) {
            retire();
        }
        return refuse();
    } catch (...) {
        if (recorded) {
            retire();
        }
        throw;
    }
}

void TextureCacheRuntime::TransitionImageLayout(Image& image) {
    if (!image.IsInitialized()) {
        VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_NONE,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image.Handle(),
            .subresourceRange{
                .aspectMask = image.AspectMask(),
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([barrier](vk::CommandBuffer cmdbuf) {
            cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                                   vk::PIPELINE_STAGE_GRAPHICS_COMPUTE, 0, barrier);
        });
        // Only once the barrier is recorded: Record can fail to allocate, and a mark made first
        // would leave the image UNDEFINED while later copies take GENERAL as the old layout.
        void(image.ExchangeInitialization());
    }
}

} // namespace Vulkan
