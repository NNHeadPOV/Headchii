// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdexcept>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/view_once.h"

namespace {

using namespace Vulkan::ViewOnce;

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

VkImage FakeImage(u64 value) {
    return (VkImage)value;
}

ViewKey Key(u64 image) {
    return ViewKey{
        .image = FakeImage(image),
        .type = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
        .r = VK_COMPONENT_SWIZZLE_R,
        .g = VK_COMPONENT_SWIZZLE_G,
        .b = VK_COMPONENT_SWIZZLE_B,
        .a = VK_COMPONENT_SWIZZLE_A,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .level = 0,
        .levels = 1,
        .layer = 0,
        .layers = 1,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .astc_unorm8 = false,
    };
}

} // Anonymous namespace

TEST_CASE("View once: only 1 and 2 turn it on", "[video_core][view_once]") {
    CHECK(ParseMode(nullptr) == 0);
    CHECK(ParseMode("") == 0);
    CHECK(ParseMode("0") == 0);
    CHECK(ParseMode("1") == 1);
    CHECK(ParseMode("2") == 2);
    CHECK(ParseMode("3") == 0);
    CHECK(ParseMode("12") == 0);
    CHECK(ParseMode("on") == 0);
}

TEST_CASE("View once: only single-layer single-sample 2D views get one plain view",
          "[video_core][view_once]") {
    const Shape plain{true, true, 1, 1, 1};
    CHECK(OnePlainView(plain));
    Shape shape = plain;
    shape.plain_type = false;
    CHECK_FALSE(OnePlainView(shape));
    shape = plain;
    shape.image_2d = false;
    CHECK_FALSE(OnePlainView(shape));
    shape = plain;
    shape.view_layers = 6;
    CHECK_FALSE(OnePlainView(shape));
    shape = plain;
    shape.image_layers = 6;
    CHECK_FALSE(OnePlainView(shape));
    shape = plain;
    shape.samples = 4;
    CHECK_FALSE(OnePlainView(shape));
}

TEST_CASE("View once: one shape gets a plain view, and its key differs in the view type only",
          "[video_core][view_once]") {
    // Every shape: the 2D kind stands in for the 2D array kind only where both have exactly one
    // layer of a 2D image with one sample. A framebuffer made from either has one layer.
    u32 plain = 0;
    for (const bool plain_type : {false, true}) {
        for (const bool image_2d : {false, true}) {
            for (const s32 view_layers : {1, 2, 6, 12}) {
                for (const s32 image_layers : {1, 2, 6, 12}) {
                    for (const u32 samples : {1U, 2U, 4U, 8U}) {
                        plain += OnePlainView({plain_type, image_2d, view_layers, image_layers,
                                               samples})
                                     ? 1
                                     : 0;
                    }
                }
            }
        }
    }
    CHECK(plain == 1);
    // The two differ in their kind and in nothing else: same memory, format, order and usage.
    const ViewKey two = Key(7);
    ViewKey array = ArrayKey(two);
    CHECK(array.type == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    CHECK(array.layers == 1);
    array.type = two.type;
    CHECK(array == two);
}

TEST_CASE("View once: base views lose only the storage usage", "[video_core][view_once]") {
    constexpr VkImageUsageFlags sampled =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    CHECK(BaseUsage(sampled | VK_IMAGE_USAGE_STORAGE_BIT) == sampled);
    CHECK(BaseUsage(sampled) == sampled);
    // Never an empty usage.
    CHECK(BaseUsage(VK_IMAGE_USAGE_STORAGE_BIT) == VK_IMAGE_USAGE_STORAGE_BIT);
}

TEST_CASE("View once: a view is created with everything its key says",
          "[video_core][view_once]") {
    ViewKey key = Key(7);
    key.g = VK_COMPONENT_SWIZZLE_ONE;
    key.level = 2;
    key.levels = 3;
    key.layer = 4;
    {
        const CreateInfo ci{key};
        CHECK(ci.view.pNext == &ci.usage);
        CHECK(ci.usage.usage == key.usage);
        CHECK(ci.usage.pNext == nullptr);
        CHECK(PlainKey(ci.view, key.usage, false) == key);
    }
    key.astc_unorm8 = true;
    const CreateInfo ci{key};
    CHECK(ci.view.pNext == &ci.astc);
    CHECK(ci.astc.pNext == &ci.usage);
    CHECK(ci.astc.decodeMode == VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(PlainKey(ci.view, key.usage, true) == key);
    const CreateInfo array{ArrayKey(key)};
    CHECK(array.view.viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    CHECK(array.view.subresourceRange.layerCount == 1);
}

TEST_CASE("View once: a kept view comes back only for the same parameters",
          "[video_core][view_once]") {
    std::vector<int> destroyed;
    KeptViews<Fake> kept;
    Fake view{1, destroyed};
    REQUIRE(kept.Add(Key(7), view));
    CHECK_FALSE(view);

    std::vector<ViewKey> others(14, Key(7));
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
    for (const ViewKey& other : others) {
        CHECK_FALSE(kept.Take(other));
    }
    {
        const Fake back = kept.Take(Key(7));
        CHECK(*back == 1);
        CHECK(destroyed.empty());
    }
    CHECK(destroyed == std::vector{1});
    CHECK_FALSE(kept.Take(Key(7)));
}

TEST_CASE("View once: two equal views have two owners", "[video_core][view_once]") {
    std::vector<int> destroyed;
    KeptViews<Fake> kept;
    Fake target{1, destroyed};
    Fake texture{2, destroyed};
    REQUIRE(kept.Add(Key(7), target));
    REQUIRE(kept.Add(Key(7), texture));
    const Fake first = kept.Take(Key(7));
    const Fake second = kept.Take(Key(7));
    CHECK(*first == 1);
    CHECK(*second == 2);
    CHECK_FALSE(kept.Take(Key(7)));
}

TEST_CASE("View once: empty views and views past the cap stay with their owner",
          "[video_core][view_once]") {
    std::vector<int> destroyed;
    KeptViews<Fake> kept;
    Fake empty;
    CHECK_FALSE(kept.Add(Key(7), empty));
    for (size_t i = 0; i < KeptViews<Fake>::Max; ++i) {
        Fake view{static_cast<int>(i) + 1, destroyed};
        REQUIRE(kept.Add(Key(7), view));
    }
    Fake extra{99, destroyed};
    CHECK_FALSE(kept.Add(Key(7), extra));
    CHECK(*extra == 99);
    CHECK(kept.Size() == KeptViews<Fake>::Max);
    CHECK(destroyed.empty());
}

TEST_CASE("View once: views follow their own image into the pool and back",
          "[video_core][view_once]") {
    std::vector<int> destroyed;
    KeptViews<Fake> image_views;
    Fake original{1, destroyed};
    Fake scaled{2, destroyed};
    Fake original_array{3, destroyed};
    REQUIRE(image_views.Add(Key(7), original));
    REQUIRE(image_views.Add(Key(8), scaled));
    REQUIRE(image_views.Add(ArrayKey(Key(7)), original_array));

    KeptViews<Fake> pooled = image_views.TakeImage(FakeImage(7));
    CHECK(pooled.Size() == 2);
    CHECK(image_views.Size() == 1);
    CHECK(image_views.TakeImage(FakeImage(9)).Size() == 0);

    KeptViews<Fake> next_life;
    next_life.Absorb(std::move(pooled));
    CHECK(pooled.Size() == 0);
    CHECK(destroyed.empty());
    CHECK(*next_life.Take(ArrayKey(Key(7))) == 3);
    CHECK(*next_life.Take(Key(7)) == 1);
    CHECK(*image_views.Take(Key(8)) == 2);
}

TEST_CASE("View once: views are destroyed before their image", "[video_core][view_once]") {
    // The member order of TextureCacheRuntime::PooledImage.
    struct Pooled {
        Fake image;
        KeptViews<Fake> views;
    };
    std::vector<int> destroyed;
    const auto make = [&destroyed] {
        Pooled entry{.image = Fake{100, destroyed}, .views = {}};
        Fake view{1, destroyed};
        REQUIRE(entry.views.Add(Key(7), view));
        return entry;
    };
    {
        const Pooled entry = make();
    }
    CHECK(destroyed == std::vector{1, 100});

    // DropPooledImage: the views first, then the image moves on to wherever it is destroyed.
    destroyed.clear();
    {
        Pooled entry = make();
        entry.views.Clear();
        CHECK(destroyed == std::vector{1});
        const Fake waiting = std::move(entry.image);
        CHECK(destroyed == std::vector{1});
    }
    CHECK(destroyed == std::vector{1, 100});
}

TEST_CASE("View once: a constructor that throws destroys the views before the image",
          "[video_core][view_once]") {
    // The member order of Vulkan::Image: the views first, as the image's initializer fills them.
    struct Holder {
        KeptViews<Fake> views;
        Fake image;
        Holder(std::vector<int>& destroyed, bool fail) : image{100, destroyed} {
            const ClearIfThrown clear{views};
            Fake view{1, destroyed};
            REQUIRE(views.Add(Key(7), view));
            if (fail) {
                throw std::runtime_error{"out of memory"};
            }
        }
    };
    std::vector<int> destroyed;
    CHECK_THROWS(Holder{destroyed, true});
    CHECK(destroyed == std::vector{1, 100});

    // Without an exception the views stay.
    destroyed.clear();
    Holder kept{destroyed, false};
    CHECK(kept.views.Size() == 1);
    CHECK(destroyed.empty());
}

TEST_CASE("View once: views join the ones an image already keeps", "[video_core][view_once]") {
    std::vector<int> destroyed;
    KeptViews<Fake> original_views;
    KeptViews<Fake> scaled_views;
    Fake original{1, destroyed};
    Fake scaled{2, destroyed};
    REQUIRE(original_views.Add(Key(7), original));
    REQUIRE(scaled_views.Add(Key(8), scaled));
    original_views.Absorb(std::move(scaled_views));
    CHECK(original_views.Size() == 2);
    CHECK(destroyed.empty());
    CHECK(*original_views.Take(Key(8)) == 2);
}

namespace {

VkImageView FakeView(u64 value) {
    return (VkImageView)value;
}

constexpr auto Done = [](u64) { return true; };

} // Anonymous namespace

TEST_CASE("View check: a kept view that comes back unchanged is right",
          "[video_core][view_once]") {
    ViewLedger ledger;
    ledger.Made(FakeView(1), Key(7));
    ledger.Waits(FakeView(1), 40);
    u64 asked = 0;
    CHECK(ledger.Reused(FakeView(1), Key(7), [&asked](u64 tick) {
        asked = tick;
        return true;
    }) == ViewLedger::Verdict::Right);
    CHECK(asked == 40);
    // Its next life works the same way.
    ledger.Waits(FakeView(1), 50);
    CHECK(ledger.Reused(FakeView(1), Key(7), Done) == ViewLedger::Verdict::Right);
}

TEST_CASE("View check: another image's or another shape's view is caught",
          "[video_core][view_once]") {
    ViewLedger ledger;
    ledger.Made(FakeView(1), Key(7));
    ledger.Waits(FakeView(1), 1);
    CHECK(ledger.Reused(FakeView(1), Key(8), Done) == ViewLedger::Verdict::WrongKey);
    ledger.Waits(FakeView(1), 2);
    CHECK(ledger.Reused(FakeView(1), ArrayKey(Key(7)), Done) == ViewLedger::Verdict::WrongKey);
    CHECK(ledger.Reused(FakeView(2), Key(7), Done) == ViewLedger::Verdict::WrongKey);
    // Taken without having been kept.
    ledger.Made(FakeView(3), Key(7));
    CHECK(ledger.Reused(FakeView(3), Key(7), Done) == ViewLedger::Verdict::WrongKey);
}

TEST_CASE("View check: a view the card still uses is caught", "[video_core][view_once]") {
    ViewLedger ledger;
    ledger.Made(FakeView(1), Key(7));
    ledger.Waits(FakeView(1), 40);
    CHECK(ledger.Reused(FakeView(1), Key(7), [](u64 tick) { return tick < 40; }) ==
          ViewLedger::Verdict::InUse);
}

TEST_CASE("View check: a new image with an old handle does not hide an old view",
          "[video_core][view_once]") {
    ViewLedger ledger;
    ledger.Made(FakeView(1), Key(7));
    ledger.Made(FakeView(2), ArrayKey(Key(7)));
    ledger.Made(FakeView(3), Key(8));
    ledger.Waits(FakeView(1), 1);
    // Only the waiting one had to go before the image; the other is on its way out.
    CHECK(ledger.ImageDestroyed(FakeImage(7)) == 1);
    CHECK(ledger.Reused(FakeView(1), Key(7), Done) == ViewLedger::Verdict::ImageGone);
    // In the right order nothing is left.
    ledger.Waits(FakeView(3), 1);
    ledger.ViewDestroyed(FakeView(3));
    CHECK(ledger.ImageDestroyed(FakeImage(8)) == 0);
    // The driver gives the view's handle out again.
    ledger.Made(FakeView(3), Key(9));
    ledger.Waits(FakeView(3), 2);
    CHECK(ledger.Reused(FakeView(3), Key(9), Done) == ViewLedger::Verdict::Right);
}

TEST_CASE("View check: every result stays in the totals", "[video_core][view_once]") {
    ViewLedger ledger;
    for (u64 view = 1; view <= 4; ++view) {
        ledger.Made(FakeView(view), Key(view));
        ledger.Waits(FakeView(view), view);
    }
    const auto busy = [](u64) { return false; };
    CHECK(ledger.Reused(FakeView(1), Key(1), Done) == ViewLedger::Verdict::Right);
    CHECK(ledger.Reused(FakeView(2), Key(1), Done) == ViewLedger::Verdict::WrongKey);
    CHECK(ledger.Reused(FakeView(3), Key(3), busy) == ViewLedger::Verdict::InUse);
    CHECK(ledger.ImageDestroyed(FakeImage(4)) == 1);
    CHECK(ledger.Reused(FakeView(4), Key(4), Done) == ViewLedger::Verdict::ImageGone);
    for (int reads = 0; reads < 2; ++reads) {
        const ViewLedger::Totals totals = ledger.Read();
        CHECK(totals.reused == 4);
        CHECK(totals.wrong_key == 1);
        CHECK(totals.image_gone == 1);
        CHECK(totals.in_use == 1);
        CHECK(totals.left_waiting == 1);
    }
}

TEST_CASE("View check: a view unused through a life waits for the image's last delete",
          "[video_core][view_once]") {
    const auto known_40 = [](u64 tick) { return tick <= 40; };
    ViewLedger ledger;
    ledger.Made(FakeView(1), Key(7));
    ledger.Made(FakeView(2), Key(8));
    ledger.Made(FakeView(3), Key(9));
    for (u64 view = 1; view <= 3; ++view) {
        ledger.Waits(FakeView(view), 40);
    }
    // The image with these two handles went to a new owner and was deleted again.
    ledger.Queued(FakeImage(7), FakeImage(8), 80);
    CHECK(ledger.Reused(FakeView(1), Key(7), known_40) == ViewLedger::Verdict::InUse);
    CHECK(ledger.Reused(FakeView(2), Key(8), known_40) == ViewLedger::Verdict::InUse);
    CHECK(ledger.Reused(FakeView(3), Key(9), known_40) == ViewLedger::Verdict::Right);
    CHECK(ledger.Read().in_use == 2);
}

TEST_CASE("View check: one fault does not hide another", "[video_core][view_once]") {
    ViewLedger ledger;
    ledger.Made(FakeView(1), Key(7));
    ledger.Waits(FakeView(1), 40);
    CHECK(ledger.ImageDestroyed(FakeImage(7)) == 1);
    CHECK(ledger.ImageDestroyed(FakeImage(7)) == 0);
    CHECK(ledger.Reused(FakeView(1), Key(8), [](u64) { return false; }) ==
          ViewLedger::Verdict::WrongKey);
    ledger.FenceUnconfirmed();
    const ViewLedger::Totals totals = ledger.Read();
    CHECK(totals.reused == 1);
    CHECK(totals.wrong_key == 1);
    CHECK(totals.image_gone == 1);
    CHECK(totals.in_use == 1);
    CHECK(totals.left_waiting == 1);
    CHECK(totals.unconfirmed_fences == 1);
}
