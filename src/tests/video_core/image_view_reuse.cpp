// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/depth_image_reuse.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/vulkan_common/image_view_reuse.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {

struct ImageViewReuseTestAccess {
    static bool ViewsFollowImages(const Image& image) {
        const auto* views = std::addressof(image.kept_views);
        const std::less<const void*> before;
        return before(std::addressof(image.original_image), views) &&
               before(std::addressof(image.scaled_image), views);
    }
};

} // namespace Vulkan

namespace {

using Vulkan::ImageViewCreateInfo;
using Vulkan::ImageViewKey;

/// Stands in for vk::ImageView and vk::Image: owns a number and notes when it is destroyed.
class Fake {
public:
    Fake() = default;
    Fake(int id_, std::vector<int>& destroyed_) : id{id_}, destroyed{&destroyed_} {}
    Fake(Fake&& other) noexcept : id{std::exchange(other.id, 0)}, destroyed{other.destroyed} {}
    Fake& operator=(Fake&& other) noexcept {
        Release();
        id = std::exchange(other.id, 0);
        destroyed = other.destroyed;
        return *this;
    }
    ~Fake() {
        Release();
    }
    explicit operator bool() const noexcept {
        return id != 0;
    }
    int operator*() const noexcept {
        return id;
    }

private:
    void Release() noexcept {
        if (id != 0) {
            destroyed->push_back(id);
        }
        id = 0;
    }

    int id{};
    std::vector<int>* destroyed{};
};

using KeptViews = Vulkan::KeptImageViews<Fake>;
using Destroyed = std::vector<int>;

static_assert(std::is_nothrow_move_constructible_v<KeptViews>);
static_assert(std::is_nothrow_move_assignable_v<KeptViews>);

/// The members of Vulkan::RecycledImage, in their order.
struct Recycled {
    Fake image;
    KeptViews views;
};

VkImage FakeImage(u64 value) {
    return (VkImage)value;
}

ImageViewKey Key(u64 image, u32 level = 0) {
    return ImageViewKey{
        .image = FakeImage(image),
        .type = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
        .r = VK_COMPONENT_SWIZZLE_R,
        .g = VK_COMPONENT_SWIZZLE_G,
        .b = VK_COMPONENT_SWIZZLE_B,
        .a = VK_COMPONENT_SWIZZLE_A,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .level = level,
        .levels = 1,
        .layer = 0,
        .layers = 1,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .astc_unorm8 = false,
    };
}

/// The view of a texture header with the plain swizzle. ImageViewInfo's own constructor makes a
/// render target's, which is attached, and so made, at once.
VideoCommon::ImageViewInfo TextureViewInfo(VideoCore::Surface::PixelFormat format) {
    VideoCommon::ImageViewInfo info;
    info.type = VideoCommon::ImageViewType::e2D;
    info.format = format;
    info.range = {{0, 0}, {1, 1}};
    return info;
}

void Add(KeptViews& kept, const ImageViewKey& key, int id, Destroyed& destroyed) {
    Fake view{id, destroyed};
    REQUIRE(kept.Add(key, view));
    REQUIRE_FALSE(view);
}

/// A texture cache runtime on the machine's own Vulkan device.
struct TestRuntime {
    /// False where the transient image pool, and with it the kept views, does not exist.
    [[nodiscard]] bool KeepsViews() {
        runtime.TickFrame(); // makes the pool
        return runtime.TransientImageReuseEnabled();
    }

    /// False where the pool exists but never takes colour images (a device that turns colour
    /// compression off): there a colour image keeps no views and is not handed on.
    [[nodiscard]] bool PoolsColorImages() const {
        return !device.DisablesColorCompression();
    }

    /// The same life of a colour image where the pool leaves colour images out: its views stay
    /// with their owners, the image is destroyed with its object, and the next one is new.
    void CheckColorImageIsLeftOut(const VideoCommon::ImageInfo& info,
                                  const VideoCommon::ImageViewInfo& view_info) {
        constexpr auto Texture = Shader::TextureType::Color2D;
        Vulkan::Image first(runtime, info, 0x100000, 0);
        REQUIRE_FALSE(first.OutOfMemory());
        {
            Vulkan::ImageView view(runtime, view_info, VideoCommon::ImageId{}, first);
            const VkImageView made = view.Handle(Texture);
            REQUIRE(made != VK_NULL_HANDLE);
            first.KeepViews(view);
            // Still the view's own: asking again makes no new one.
            CHECK(view.Handle(Texture) == made);
        }
        CHECK(first.NumKeptViews() == 0);
        runtime.RetireTransientImages(first);
        // Not taken: it is still here, so the next image cannot be the same one.
        REQUIRE(first.Handle() != VK_NULL_HANDLE);
        Vulkan::Image second(runtime, info, 0x200000, 0);
        REQUIRE_FALSE(second.OutOfMemory());
        CHECK(second.Handle() != first.Handle());
        CHECK(second.NumKeptViews() == 0);
    }

    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::Device& device{*test.device};
    Vulkan::MemoryAllocator allocator{device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{device, tracker};
    Vulkan::StagingBufferPool staging{device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{device, scheduler};
    Vulkan::BlitImageHelper blit{device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{device};
    Vulkan::UpdateDescriptorQueue queue{device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{device, scheduler, allocator, staging, blit, render_passes,
                                        descriptors, queue};
};

// Only the replay uses this device. All of its views are made and retired synchronously.
class ViewCounter {
public:
    explicit ViewCounter(Vulkan::Device& device)
        : dispatch{const_cast<Vulkan::vk::DeviceDispatch&>(device.GetDispatchLoader())},
          create{dispatch.vkCreateImageView}, destroy{dispatch.vkDestroyImageView} {
        active = this;
        dispatch.vkCreateImageView = Create;
        dispatch.vkDestroyImageView = Destroy;
    }
    ~ViewCounter() {
        dispatch.vkCreateImageView = create;
        dispatch.vkDestroyImageView = destroy;
        active = nullptr;
    }

    u32 created{};
    u32 destroyed{};

private:
    static VKAPI_ATTR VkResult VKAPI_CALL Create(VkDevice device, const VkImageViewCreateInfo* info,
                                                  const VkAllocationCallbacks* callbacks,
                                                  VkImageView* view) {
        ++active->created;
        return active->create(device, info, callbacks, view);
    }
    static VKAPI_ATTR void VKAPI_CALL Destroy(VkDevice device, VkImageView view,
                                              const VkAllocationCallbacks* callbacks) {
        ++active->destroyed;
        active->destroy(device, view, callbacks);
    }

    inline static ViewCounter* active{};
    Vulkan::vk::DeviceDispatch& dispatch;
    PFN_vkCreateImageView create;
    PFN_vkDestroyImageView destroy;
};

struct ViewCounts {
    u32 calls{};
    u32 peak_retained{};
};

constexpr u32 Visits = 16;

ViewCounts ReplayTargets(TestRuntime& context, bool keep) {
    auto& runtime = context.runtime;
    REQUIRE(runtime.TransientImagePoolBytes() == 0);
    ViewCounter counter{context.device};
    u32 peak{};
    // Alternate two sets of render targets. Two sizes are common, the third changes on
    // each transition. Both runs reuse the underlying images at changing guest addresses.
    std::array<VkImage, 4> images{};
    constexpr std::array widths{1280U, 640U, 320U, 480U};
    for (u32 visit = 0; visit < Visits; ++visit) {
        runtime.TickFrame();
        for (const u32 index : {0U, 1U, 2U + visit % 2}) {
            CAPTURE(keep, visit, index);
            VideoCommon::ImageInfo info;
            info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
            info.type = VideoCommon::ImageType::e2D;
            info.size = {widths[index], widths[index] * 9 / 16, 1};
            info.resources = {1, 1};
            const GPUVAddr address = 0x400000ULL * (1 + 4 * visit + index);
            Vulkan::Image image(context.runtime, info, address, 0);
            REQUIRE_FALSE(image.OutOfMemory());
            REQUIRE(image.Handle() != VK_NULL_HANDLE);
            if (images[index]) {
                REQUIRE(image.Handle() == images[index]);
                REQUIRE(image.NumKeptViews() == (keep ? 2U : 0U));
            }
            images[index] = image.Handle();
            {
                const VideoCommon::ImageViewInfo target_info(VideoCommon::ImageViewType::e2D,
                                                             info.format, {{0, 0}, {1, 1}});
                Vulkan::ImageView target(runtime, target_info, VideoCommon::ImageId{}, image);
                Vulkan::ImageView texture(runtime, TextureViewInfo(info.format),
                                          VideoCommon::ImageId{}, image);
                REQUIRE(target.RenderTarget() != VK_NULL_HANDLE);
                REQUIRE(texture.Handle(Shader::TextureType::Color2D) != VK_NULL_HANDLE);
                REQUIRE(image.NumKeptViews() == 0);
                if (keep) {
                    image.KeepViews(target);
                    image.KeepViews(texture);
                }
            }
            runtime.RetireTransientImages(image);
            REQUIRE(image.Handle() == VK_NULL_HANDLE);
            // No view owners remain outside the pool at this point.
            REQUIRE(counter.destroyed <= counter.created);
            peak = (std::max)(peak, counter.created - counter.destroyed);
        }
    }
    REQUIRE(runtime.ReclaimTransientImages());
    REQUIRE(counter.destroyed == counter.created);
    return {counter.created, peak};
}

} // Anonymous namespace

TEST_CASE("Count Vulkan view creations and retained views across repeated target changes",
          "[video_core][vulkan][texture_cache][image_view_reuse][view_counts]") {
    TestRuntime context;
    if (!context.KeepsViews() || !context.PoolsColorImages()) {
        SKIP("Transient colour images are not pooled on this device");
    }
    const auto before = ReplayTargets(context, false);
    const auto after = ReplayTargets(context, true);
    REQUIRE(before.calls == Visits * 3 * 2);
    REQUIRE(before.peak_retained == 0);
    REQUIRE(after.calls == 4 * 2);
    REQUIRE(after.peak_retained == 4 * 2);
    std::cout << "Transient target replay: " << context.device.GetModelName() << " driver "
              << context.device.GetDriverVersion() << ", visits=" << Visits
              << ", vkCreateImageView before=" << before.calls << " after=" << after.calls
              << " avoided=" << before.calls - after.calls
              << ", peak retained before=" << before.peak_retained
              << " after=" << after.peak_retained << '\n';
}

TEST_CASE("A sampled view loses only its storage usage", "[video_core][image_view_reuse]") {
    constexpr VkImageUsageFlags sampled =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    CHECK(Vulkan::UsageWithoutStorage(sampled | VK_IMAGE_USAGE_STORAGE_BIT) == sampled);
    CHECK(Vulkan::UsageWithoutStorage(sampled) == sampled);
    // A view must keep a usage it can be made for.
    CHECK(Vulkan::UsageWithoutStorage(VK_IMAGE_USAGE_STORAGE_BIT) == VK_IMAGE_USAGE_STORAGE_BIT);
}

TEST_CASE("The next image made from a pooled one uses its views again",
          "[video_core][vulkan][texture_cache][image_view_reuse]") {
    TestRuntime context;
    if (!context.KeepsViews()) {
        SKIP("No transient image pool on this device");
    }
    auto& runtime = context.runtime;

    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {64, 64, 1};
    info.resources = {1, 1};
    const VideoCommon::ImageViewInfo view_info = TextureViewInfo(info.format);
    REQUIRE_FALSE(view_info.IsRenderTarget());
    constexpr auto Texture = Shader::TextureType::Color2D;
    if (!context.PoolsColorImages()) {
        context.CheckColorImageIsLeftOut(info, view_info);
        return;
    }

    Vulkan::Image first(runtime, info, 0x100000, 0);
    REQUIRE_FALSE(first.OutOfMemory());
    const VkImage host_image = first.Handle();
    VkImageView host_view{};
    {
        Vulkan::ImageView view(runtime, view_info, VideoCommon::ImageId{}, first);
        host_view = view.Handle(Texture);
        REQUIRE(host_view != VK_NULL_HANDLE);
        REQUIRE(view.StorageView(Texture, Shader::ImageFormat::Typeless, false) != VK_NULL_HANDLE);
        first.KeepViews(view);
    }
    // Not the storage view: it went with its owner.
    CHECK(first.NumKeptViews() == 1);
    runtime.RetireTransientImages(first);
    CHECK(first.NumKeptViews() == 0);

    Vulkan::Image second(runtime, info, 0x200000, 0);
    REQUIRE(second.Handle() == host_image);
    CHECK(second.NumKeptViews() == 1);
    // Another format of the same image needs a view of its own. Without a format list images are
    // not mutable, and Vulkan allows no such view (VUID-VkImageViewCreateInfo-image-12397).
    if (context.device.IsKhrImageFormatListSupported()) {
        Vulkan::ImageView other(runtime,
                                TextureViewInfo(VideoCore::Surface::PixelFormat::A8B8G8R8_SRGB),
                                VideoCommon::ImageId{}, second);
        CHECK(second.NumKeptViews() == 1);
        const VkImageView other_view = other.Handle(Texture);
        REQUIRE(other_view != VK_NULL_HANDLE);
        CHECK(other_view != host_view);
    }
    Vulkan::ImageView again(runtime, view_info, VideoCommon::ImageId{}, second);
    CHECK(second.NumKeptViews() == 0);
    CHECK(again.Handle(Texture) == host_view);
}

TEST_CASE("A render target's views go to the next render target and to a texture",
          "[video_core][vulkan][texture_cache][image_view_reuse]") {
    TestRuntime context;
    if (!context.KeepsViews()) {
        SKIP("No transient image pool on this device");
    }
    auto& runtime = context.runtime;

    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {64, 64, 1};
    info.resources = {1, 1};
    const VideoCommon::ImageViewInfo target_info(VideoCommon::ImageViewType::e2D, info.format,
                                                 {{0, 0}, {1, 1}});
    REQUIRE(target_info.IsRenderTarget());
    if (!context.PoolsColorImages()) {
        context.CheckColorImageIsLeftOut(info, target_info);
        return;
    }

    Vulkan::Image first(runtime, info, 0x100000, 0);
    REQUIRE_FALSE(first.OutOfMemory());
    const VkImage host_image = first.Handle();
    VkImageView attached{};
    VkImageView sampled{};
    {
        Vulkan::ImageView target(runtime, target_info, VideoCommon::ImageId{}, first);
        attached = target.RenderTarget();
        REQUIRE(attached != VK_NULL_HANDLE);
        // As a blit reads it. This one is made when it is asked for.
        sampled = target.Handle(Shader::TextureType::Color2D);
        REQUIRE(sampled != VK_NULL_HANDLE);
        REQUIRE(sampled != attached);
        first.KeepViews(target);
    }
    CHECK(first.NumKeptViews() == 2);
    runtime.RetireTransientImages(first);
    CHECK(first.NumKeptViews() == 0);

    Vulkan::Image second(runtime, info, 0x200000, 0);
    REQUIRE(second.Handle() == host_image);
    CHECK(second.NumKeptViews() == 2);
    // A render target takes only the view it is attached with.
    Vulkan::ImageView target(runtime, target_info, VideoCommon::ImageId{}, second);
    CHECK(second.NumKeptViews() == 1);
    CHECK(target.RenderTarget() == attached);
    // The other one serves a texture of the same format.
    Vulkan::ImageView texture(runtime, TextureViewInfo(info.format), VideoCommon::ImageId{},
                              second);
    CHECK(second.NumKeptViews() == 0);
    CHECK(texture.Handle(Shader::TextureType::Color2D) == sampled);
}

TEST_CASE("An image leaves its views behind when the depth image pool takes it",
          "[video_core][vulkan][texture_cache][image_view_reuse]") {
    TestRuntime context;
    if (!context.KeepsViews()) {
        SKIP("No transient image pool on this device");
    }
    auto& runtime = context.runtime;

    // What the depth image pool takes: a layered shadow map.
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::D32_FLOAT;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {64, 64, 1};
    info.resources = {1, 2};
    info.native_tiling = true;
    const VideoCommon::ImageViewInfo view_info(VideoCommon::ImageViewType::e2DArray, info.format,
                                               {{0, 0}, {1, 2}});

    Vulkan::Image image(runtime, info, 0x100000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    {
        Vulkan::ImageView view(runtime, view_info, VideoCommon::ImageId{}, image);
        REQUIRE(view.Handle(Shader::TextureType::ColorArray2D) != VK_NULL_HANDLE);
        image.KeepViews(view);
    }
    REQUIRE(image.NumKeptViews() == 1);
    VideoCommon::DepthImageReusePool<Vulkan::vk::Image> pool;
    image.RecycleDepthImage(pool);
    CHECK(image.NumKeptViews() == 0);
}

TEST_CASE("A view is created with everything its key says", "[video_core][image_view_reuse]") {
    ImageViewKey key = Key(7);
    key.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    key.g = VK_COMPONENT_SWIZZLE_ONE;
    key.level = 2;
    key.levels = 3;
    key.layer = 4;
    key.layers = 5;
    const ImageViewCreateInfo plain{key};
    CHECK(plain.view.pNext == &plain.usage);
    CHECK(plain.usage.pNext == nullptr);
    CHECK(plain.usage.usage == key.usage);
    CHECK(plain.view.flags == 0);
    CHECK(plain.view.image == key.image);
    CHECK(plain.view.viewType == key.type);
    CHECK(plain.view.format == key.format);
    CHECK(plain.view.components.r == key.r);
    CHECK(plain.view.components.g == key.g);
    CHECK(plain.view.components.b == key.b);
    CHECK(plain.view.components.a == key.a);
    CHECK(plain.view.subresourceRange.aspectMask == key.aspect);
    CHECK(plain.view.subresourceRange.baseMipLevel == 2);
    CHECK(plain.view.subresourceRange.levelCount == 3);
    CHECK(plain.view.subresourceRange.baseArrayLayer == 4);
    CHECK(plain.view.subresourceRange.layerCount == 5);

    key.astc_unorm8 = true;
    const ImageViewCreateInfo astc{key};
    CHECK(astc.view.pNext == &astc.astc_decode_mode);
    CHECK(astc.astc_decode_mode.pNext == &astc.usage);
    CHECK(astc.astc_decode_mode.decodeMode == VK_FORMAT_R8G8B8A8_UNORM);
}

TEST_CASE("A kept view comes back only for the same key", "[video_core][image_view_reuse]") {
    Destroyed destroyed;
    KeptViews kept;
    Add(kept, Key(7), 1, destroyed);

    std::array<ImageViewKey, 14> others;
    others.fill(Key(7));
    others[0].image = FakeImage(8);
    others[1].type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    others[2].format = VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    others[3].r = VK_COMPONENT_SWIZZLE_G;
    others[4].g = VK_COMPONENT_SWIZZLE_ZERO;
    others[5].b = VK_COMPONENT_SWIZZLE_ZERO;
    others[6].a = VK_COMPONENT_SWIZZLE_ONE;
    others[7].aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    others[8].level = 1;
    others[9].levels = 2;
    others[10].layer = 1;
    others[11].layers = 2;
    others[12].usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    others[13].astc_unorm8 = true;
    for (const ImageViewKey& other : others) {
        CHECK_FALSE(kept.Take(other));
    }
    {
        const Fake back = kept.Take(Key(7));
        CHECK(*back == 1);
        CHECK(destroyed.empty());
    }
    CHECK(destroyed == Destroyed{1});
    CHECK_FALSE(kept.Take(Key(7)));
}

TEST_CASE("Two equal views have two owners", "[video_core][image_view_reuse]") {
    Destroyed destroyed;
    KeptViews kept;
    Add(kept, Key(7), 1, destroyed);
    Add(kept, Key(7), 2, destroyed);
    const Fake first = kept.Take(Key(7));
    const Fake second = kept.Take(Key(7));
    CHECK(*first == 1);
    CHECK(*second == 2);
    CHECK_FALSE(kept.Take(Key(7)));
}

TEST_CASE("Views the GPU may use are never dropped for room", "[video_core][image_view_reuse]") {
    Destroyed destroyed;
    KeptViews kept;
    Fake empty;
    CHECK_FALSE(kept.Add(Key(7), empty));
    for (u32 i = 0; i < KeptViews::MaxViews; ++i) {
        Add(kept, Key(7, i), static_cast<int>(i) + 1, destroyed);
    }
    Fake extra{99, destroyed};
    CHECK_FALSE(kept.Add(Key(7), extra));
    CHECK(*extra == 99);
    CHECK(kept.Size() == KeptViews::MaxViews);
    CHECK(destroyed.empty());
}

TEST_CASE("Views nobody took in a life make room for its own", "[video_core][image_view_reuse]") {
    Destroyed destroyed;
    KeptViews pooled;
    for (u32 i = 0; i < KeptViews::MaxViews; ++i) {
        Add(pooled, Key(7, i), static_cast<int>(i) + 1, destroyed);
    }
    KeptViews kept;
    kept.Absorb(std::move(pooled));
    // One is used in this life and comes back: it is no longer idle.
    Fake used = kept.Take(Key(7, 0));
    REQUIRE(kept.Add(Key(7, 0), used));
    for (u32 i = 0; i < KeptViews::MaxViews - 1; ++i) {
        Add(kept, Key(7, 100 + i), 100 + static_cast<int>(i), destroyed);
    }
    CHECK(destroyed == Destroyed{2, 3, 4, 5, 6, 7, 8});
    CHECK(kept.Size() == KeptViews::MaxViews);

    // Now all of them may be in use.
    Fake extra{99, destroyed};
    CHECK_FALSE(kept.Add(Key(7), extra));
    CHECK(*kept.Take(Key(7, 0)) == 1);
}

TEST_CASE("Two images bring at most eight views each", "[video_core][image_view_reuse]") {
    constexpr u32 Max = KeptViews::MaxViews;
    Destroyed destroyed;
    KeptViews lists[2];
    for (u32 list = 0; list < 2; ++list) {
        for (u32 level = 0; level < Max; ++level) {
            Add(lists[list], Key(list + 1, level), static_cast<int>(list * Max + level + 1),
                destroyed);
        }
    }
    KeptViews joined;
    joined.Absorb(lists[0].TakeImage(FakeImage(1)));
    joined.Absorb(lists[1].TakeImage(FakeImage(2)));
    CHECK(joined.Size() == 2 * Max);
    CHECK(destroyed.empty());

    SECTION("Unused, they part again with their images") {
        CHECK(joined.TakeImage(FakeImage(1)).Size() == Max);
        CHECK(joined.TakeImage(FakeImage(2)).Size() == Max);
        CHECK(joined.Empty());
    }
    SECTION("The first view added brings the list down to eight") {
        Add(joined, Key(2, Max), 100, destroyed);
        CHECK(joined.Size() == Max);
        CHECK(destroyed.size() == Max + 1);
    }
}

TEST_CASE("Views follow their own image into the pool and back",
          "[video_core][image_view_reuse]") {
    Destroyed destroyed;
    ImageViewKey array = Key(7);
    array.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    KeptViews image_views;
    Add(image_views, Key(7), 1, destroyed);
    Add(image_views, Key(8), 2, destroyed); // The scaled image's
    Add(image_views, array, 3, destroyed);

    KeptViews original = image_views.TakeImage(FakeImage(7));
    CHECK(original.Size() == 2);
    CHECK(image_views.Size() == 1);
    CHECK(image_views.TakeImage(FakeImage(9)).Empty());
    KeptViews scaled = image_views.TakeImage(FakeImage(8));
    CHECK(scaled.Size() == 1);
    CHECK(image_views.Empty());

    KeptViews next_life;
    next_life.Absorb(std::move(original));
    next_life.Absorb(std::move(scaled));
    CHECK(next_life.Size() == 3);
    CHECK(destroyed.empty());
    CHECK(*next_life.Take(array) == 3);
    CHECK(*next_life.Take(Key(7)) == 1);
    CHECK(*next_life.Take(Key(8)) == 2);
}

TEST_CASE("The transient pool hands an image's views on and destroys them before it",
          "[video_core][image_view_reuse]") {
    using Pool = VideoCommon::TransientImageReusePool<Recycled>;
    constexpr VideoCommon::TransientImageReuseKey key{
        .format = 16, .width = 1280, .height = 720, .layers = 1, .levels = 1, .samples = 1};
    VideoCommon::TransientImageReuseKey other = key;
    other.height = 721;
    Destroyed destroyed;
    Pool pool;
    pool.Configure(100, 3, 2);
    const auto recycle = [&](const VideoCommon::TransientImageReuseKey& image_key, int image,
                             u64 bytes) {
        Recycled entry{.image = Fake{image, destroyed}, .views = {}};
        Add(entry.views, Key(static_cast<u64>(image)), image + 1, destroyed);
        const bool taken = pool.Recycle(image_key, entry, bytes);
        CHECK(static_cast<bool>(entry.image) == !taken);
        CHECK(entry.views.Empty() == taken);
        return taken;
    };
    REQUIRE(recycle(key, 10, 30));
    REQUIRE(recycle(other, 20, 30));
    REQUIRE(recycle(key, 30, 30));

    // One from the middle: the others stay whole.
    {
        Recycled taken = pool.Acquire(other);
        CHECK(*taken.image == 20);
        CHECK(destroyed.empty());
        CHECK(*taken.views.Take(Key(20)) == 21);
    }
    CHECK(destroyed == Destroyed{21, 20});
    {
        Recycled taken = pool.Acquire(key);
        CHECK(*taken.image == 30);
        CHECK(taken.views.Size() == 1);
    }
    CHECK(destroyed == Destroyed{21, 20, 31, 30});
    destroyed.clear();

    // Over the limit: the oldest goes, its view first.
    REQUIRE(recycle(key, 40, 30));
    REQUIRE(recycle(key, 50, 30));
    REQUIRE(recycle(key, 60, 30));
    CHECK(destroyed == Destroyed{11, 10});
    destroyed.clear();

    // Refused: it stays with the caller.
    CHECK_FALSE(recycle(key, 70, 101));
    CHECK(destroyed == Destroyed{71, 70});
    destroyed.clear();

    // Memory pressure takes them all.
    pool.TakeEntries().clear();
    CHECK(destroyed.size() == 6);
    CHECK(pool.Size() == 0);
}

TEST_CASE("An image whose constructor throws destroys the views it was given first",
          "[video_core][image_view_reuse]") {
    // Constructor unwinding destroys members in reverse declaration order.
    const Vulkan::Image null_image{VideoCommon::NullImageParams{}};
    REQUIRE(Vulkan::ImageViewReuseTestAccess::ViewsFollowImages(null_image));

    struct Holder {
        Fake image;
        KeptViews views;
        explicit Holder(Recycled&& recycled) {
            image = std::move(recycled.image);
            views.Absorb(std::move(recycled.views));
            throw std::runtime_error{"out of memory"};
        }
    };
    Destroyed destroyed;
    Recycled recycled{.image = Fake{10, destroyed}, .views = {}};
    Add(recycled.views, Key(10), 1, destroyed);
    CHECK_THROWS_AS(Holder{std::move(recycled)}, std::runtime_error);
    CHECK(destroyed == Destroyed{1, 10});
}
