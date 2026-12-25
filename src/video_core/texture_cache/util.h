// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/common_types.h"
#include "common/scratch_buffer.h"

#include "video_core/surface.h"
#include "video_core/texture_cache/image_base.h"
#include "video_core/texture_cache/types.h"
#include "video_core/textures/texture.h"

namespace Settings {
struct ResolutionScalingInfo;
}

namespace Tegra::Texture {
class UnswizzleWorker;
}

namespace VideoCommon {

using Tegra::Texture::TICEntry;

using LevelArray = std::array<u32, MAX_MIP_LEVELS>;

struct OverlapResult {
    GPUVAddr gpu_addr;
    VAddr cpu_addr;
    SubresourceExtent resources;
};

[[nodiscard]] u32 CalculateGuestSizeInBytes(const ImageInfo& info) noexcept;

[[nodiscard]] u32 CalculateUnswizzledSizeBytes(const ImageInfo& info) noexcept;

[[nodiscard]] u32 CalculateConvertedSizeBytes(const ImageInfo& info) noexcept;

/// True if no 16-byte ASTC block in `data` decodes to alpha below 1.
[[nodiscard]] bool AstcDataLooksOpaque(std::span<const u8> data) noexcept;

/// HEADCHI_BC7: whether `size` bytes of ASTC data at `gpu_addr` hold luminance and alpha only
/// (two numbers a texel, as a normal map stored in ASTC does). Up to
/// HeadchiBc7::TwoChannelSamples blocks spread over the data are read, and the first block with
/// colour ends it. A picture that is grey nearly everywhere can be taken for two-channel data;
/// one with colour in a block that is read never is.
[[nodiscard]] bool AstcLooksTwoChannel(const Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr,
                                       size_t size) noexcept;

/// HEADCHI_TEXTURE_PREFAULT=1 (experiment, boot, default 0, Windows).
[[nodiscard]] bool TexturePrefaultEnabled() noexcept;

/// Reads one byte of every page of a mapped range, shared with one helper thread. False, having
/// read nothing, while the helper is busy. When it returns nobody reads the range any more.
bool PrefaultHostPages(const u8* data, size_t size);

/// Call right before the CPU reads a texture's guest memory. The texture cache reads through a
/// second view of that memory, and Windows takes one page fault per 4 KiB the first time a page
/// is read there. A helper thread takes part of them. Changes no data and may do nothing.
void PrefaultGuestMemory(const Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr,
                         size_t size) noexcept;

[[nodiscard]] u32 CalculateLayerStride(const ImageInfo& info) noexcept;

[[nodiscard]] u32 CalculateLayerSize(const ImageInfo& info) noexcept;

[[nodiscard]] LevelArray CalculateMipLevelOffsets(const ImageInfo& info) noexcept;

[[nodiscard]] LevelArray CalculateMipLevelSizes(const ImageInfo& info) noexcept;

[[nodiscard]] boost::container::small_vector<u32, 16> CalculateSliceOffsets(const ImageInfo& info);

[[nodiscard]] boost::container::small_vector<SubresourceBase, 16> CalculateSliceSubresources(
    const ImageInfo& info);

[[nodiscard]] u32 CalculateLevelStrideAlignment(const ImageInfo& info, u32 level);

[[nodiscard]] VideoCore::Surface::PixelFormat PixelFormatFromTIC(
    const Tegra::Texture::TICEntry& config) noexcept;

[[nodiscard]] ImageViewType RenderTargetImageViewType(const ImageInfo& info) noexcept;

[[nodiscard]] boost::container::small_vector<ImageCopy, 16> MakeShrinkImageCopies(
    const ImageInfo& dst, const ImageInfo& src, SubresourceBase base, u32 up_scale = 1,
    u32 down_shift = 0);

[[nodiscard]] boost::container::small_vector<ImageCopy, 16> MakeReinterpretImageCopies(
    const ImageInfo& src, u32 up_scale = 1, u32 down_shift = 0);

[[nodiscard]] bool IsValidEntry(const Tegra::MemoryManager& gpu_memory, const TICEntry& config);

struct UnswizzleRowRun {
    GPUVAddr src_addr;
    size_t guest_bytes;
    size_t host_offset;
    size_t host_bytes;
    u32 run_tiles;
    u32 tile_rows;
    Extent3D block;
    u32 run_alignment;
};

struct UnswizzlePlan {
    boost::container::small_vector<BufferImageCopy, 16> copies;
    boost::container::small_vector<UnswizzleRowRun, 16> runs;
    size_t total_host_bytes{0};
    u32 bpp_log2{0};
    bool layout_valid{true};
};

/// Plans the unswizzle copies and runs for a 2D block-linear image overlapping `dirty_ranges`.
/// Computes destination offsets and required buffer size without reading guest memory or copying.
[[nodiscard]] UnswizzlePlan PlanUnswizzleImageRows(
    GPUVAddr gpu_addr, const ImageInfo& info,
    std::span<const std::pair<u64, u64>> dirty_ranges);

/// Executes a precalculated unswizzle plan directly into destination memory (e.g. mapped staging span).
void ExecuteUnswizzlePlan(Tegra::MemoryManager& gpu_memory, const UnswizzlePlan& plan,
                         std::span<u8> output);

[[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> UnswizzleImage(
    Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr, const ImageInfo& info,
    std::span<const u8> input, std::span<u8> output,
    Tegra::Texture::UnswizzleWorker* worker = nullptr);

/// For a single-layer 2D block-linear image of 1x1-texel blocks: the host sparse blocks
/// (tile_width x tile_height texels) that the guest byte ranges (offset, size) touch, merged into
/// runs along x. Levels from tail_level on (the host's mip tail) come whole.
[[nodiscard]] std::vector<LevelRect> SparseTileRects(const ImageInfo& info,
                                                     std::span<const std::pair<u64, u64>> ranges,
                                                     u32 tile_width, u32 tile_height,
                                                     s32 tail_level);

/// Bytes UnswizzleImageRects writes for `rects`.
[[nodiscard]] size_t UnswizzledRectsBytes(const ImageInfo& info, std::span<const LevelRect> rects);

/// Unswizzles `rects` (from SparseTileRects: on GOB columns) of a single-layer 2D block-linear
/// image into output, reading only the guest blocks under them.
[[nodiscard]] std::vector<BufferImageCopy> UnswizzleImageRects(Tegra::MemoryManager& gpu_memory,
                                                               GPUVAddr gpu_addr,
                                                               const ImageInfo& info,
                                                               std::span<const LevelRect> rects,
                                                               std::span<u8> output);

/// Rewrites `copies` (from UnswizzleImage) to the layout ConvertImage produces, without converting.
void ConvertedLayout(const ImageInfo& info, std::span<BufferImageCopy> copies);

void ConvertImage(std::span<const u8> input, const ImageInfo& info, std::span<u8> output,
                  std::span<BufferImageCopy> copies);

[[nodiscard]] boost::container::small_vector<BufferImageCopy, 16> FullDownloadCopies(
    const ImageInfo& info);

[[nodiscard]] Extent3D MipSize(Extent3D size, u32 level);

[[nodiscard]] Extent3D MipBlockSize(const ImageInfo& info, u32 level);

/// Sets `written[level * layers + layer]` for each level and layer of `dst` that `copies` from
/// `src` write whole, unscaled and from the origin. Sets none when the images differ in 2D format,
/// the format is compressed, or either image is rescaled or lacks part of its host memory (sparse,
/// unbacked, trimmed levels).
void MarkSubresourcesWrittenWhole(const ImageBase& dst, const ImageBase& src,
                                  std::span<const ImageCopy> copies, std::span<u8> written);

/// Whether `copies` from `src` write every texel of `dst` (MarkSubresourcesWrittenWhole).
[[nodiscard]] bool CopiesWriteWholeImage(const ImageBase& dst, const ImageBase& src,
                                         std::span<const ImageCopy> copies);

[[nodiscard]] boost::container::small_vector<SwizzleParameters, 16> FullUploadSwizzles(
    const ImageInfo& info);

namespace LandParallel {
struct Counts;
}

/// `threads` (with `counts`): convert large 2D levels on up to so many threads (land_parallel.h);
/// all of it is written when this returns.
void SwizzleImage(Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr, const ImageInfo& info,
                  std::span<const BufferImageCopy> copies, std::span<const u8> memory,
                  Common::ScratchBuffer<u8>& tmp_buffer, u32 threads = 0,
                  LandParallel::Counts* counts = nullptr);

[[nodiscard]] bool IsBlockLinearSizeCompatible(const ImageInfo& new_info,
                                               const ImageInfo& overlap_info, u32 new_level,
                                               u32 overlap_level, bool strict_size) noexcept;

/// Whether a block-linear 2D image is wider than tall by padding only: made as wide as it is
/// tall, it takes the same guest memory with the same layout.
[[nodiscard]] bool IsPaddedSquare(const ImageInfo& info) noexcept;

/// Whether an image scaled by the resolution setting is at most max_extent texels wide and tall
/// on the host (MSAA images have their sample grid in info.size). Always true for a scale that
/// does not enlarge images (1x and the downscales).
[[nodiscard]] bool ScaledImageFits(const ImageInfo& info,
                                   const Settings::ResolutionScalingInfo& resolution,
                                   u32 max_extent) noexcept;

[[nodiscard]] bool IsPitchLinearSameSize(const ImageInfo& lhs, const ImageInfo& rhs,
                                         bool strict_size) noexcept;

[[nodiscard]] bool IsBlockLinearSizeCompatibleBPPRelaxed(const ImageInfo& lhs, const ImageInfo& rhs,
                                                         u32 lhs_level, u32 rhs_level) noexcept;

[[nodiscard]] std::optional<OverlapResult> ResolveOverlap(const ImageInfo& new_info,
                                                          GPUVAddr gpu_addr, VAddr cpu_addr,
                                                          const ImageBase& overlap,
                                                          bool strict_size, bool broken_views,
                                                          bool native_bgr);

[[nodiscard]] bool IsLayerStrideCompatible(const ImageInfo& lhs, const ImageInfo& rhs);

/// A single-layer render target can leave its array pitch at zero. `joined` took its layers from
/// `overlap` (ResolveOverlap): take the pitch with them, or its guest size is zero.
void TakeLayerPitch(ImageInfo& joined, const ImageInfo& overlap) noexcept;

[[nodiscard]] std::optional<SubresourceBase> FindSubresource(const ImageInfo& candidate,
                                                             const ImageBase& image,
                                                             GPUVAddr candidate_addr,
                                                             RelaxedOptions options,
                                                             bool broken_views, bool native_bgr);

[[nodiscard]] bool IsSubresource(const ImageInfo& candidate, const ImageBase& image,
                                 GPUVAddr candidate_addr, RelaxedOptions options, bool broken_views,
                                 bool native_bgr);

[[nodiscard]] bool IsSubCopy(const ImageInfo& candidate, const ImageBase& image,
                             GPUVAddr candidate_addr);

void DeduceBlitImages(ImageInfo& dst_info, ImageInfo& src_info, const ImageBase* dst,
                      const ImageBase* src);

[[nodiscard]] u32 MapSizeBytes(const ImageBase& image);

} // namespace VideoCommon
