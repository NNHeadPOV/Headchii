// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_spent_views.h"
#include "video_core/vulkan_common/view_once.h"

namespace {

namespace Spent = Vulkan::SpentViews;
using Ledger = Vulkan::ViewOnce::ViewLedger;

template <typename Handle>
Handle Fake(u64 id) {
    return reinterpret_cast<Handle>(id);
}

/// The driver's side: what was destroyed, and HEADCHI_VIEW_CHECK's record, told as
/// vulkan_wrapper.cpp tells it.
struct Driver {
    Ledger ledger;
    std::atomic<u64> views{};
    std::atomic<u64> images{};
    std::vector<u64> order; ///< views; single-threaded tests only
    bool keep_order{true};
};

/// Owns a number like vk::ImageView owns a handle.
class View {
public:
    View() = default;
    View(u64 id_, Driver& driver_) : id{id_}, driver{&driver_} {}
    ~View() {
        Destroy();
    }
    View(View&& rhs) noexcept : id{std::exchange(rhs.id, 0)}, driver{rhs.driver} {}
    View& operator=(View&& rhs) noexcept {
        Destroy();
        id = std::exchange(rhs.id, 0);
        driver = rhs.driver;
        return *this;
    }
    explicit operator bool() const noexcept {
        return id != 0;
    }
    [[nodiscard]] u64 Id() const noexcept {
        return id;
    }

private:
    void Destroy() {
        if (id != 0) {
            driver->ledger.ViewDestroyed(Fake<VkImageView>(id));
            ++driver->views;
            if (driver->keep_order) {
                driver->order.push_back(id);
            }
            id = 0;
        }
    }
    u64 id{};
    Driver* driver{};
};

using Queue = Spent::Queue<View>;
using Parked = Spent::Parked<View>;

/// The parts of Vulkan::Image that matter here, in its order: the parked views before the image,
/// dropped in the destructor's body, the image destroyed with the members after it.
class Picture {
public:
    Picture(u64 id, int levels, Driver& driver) : image{id, driver} {
        for (int i = 0; i < levels; ++i) {
            decode_views.emplace_back(id * 100 + static_cast<u64>(i) + 1, driver);
        }
    }
    ~Picture() {
        parked.Drop();
    }
    Picture(Picture&&) noexcept = default;
    Picture& operator=(Picture&&) noexcept = default;

    bool LetGo(Queue& queue, u64 used, u64 tick, Spent::Counts& counts) {
        for (const View& view : decode_views) {
            if (view) {
                image.driver->ledger.Made(
                    Fake<VkImageView>(view.Id()),
                    Vulkan::ViewOnce::ViewKey{.image = Fake<VkImage>(image.id)});
                image.driver->ledger.Waits(Fake<VkImageView>(view.Id()), tick);
            }
        }
        return queue.Add(used, tick, decode_views, parked, counts);
    }

private:
    struct Handle {
        Handle(u64 id_, Driver& driver_) : id{id_}, driver{&driver_} {}
        ~Handle() {
            Destroy();
        }
        Handle(Handle&& rhs) noexcept : id{std::exchange(rhs.id, 0)}, driver{rhs.driver} {}
        Handle& operator=(Handle&& rhs) noexcept {
            Destroy();
            id = std::exchange(rhs.id, 0);
            driver = rhs.driver;
            return *this;
        }
        void Destroy() {
            if (id != 0) {
                driver->ledger.ImageDestroyed(Fake<VkImage>(id));
                ++driver->images;
                id = 0;
            }
        }
        u64 id;
        Driver* driver;
    };

public:
    Parked parked;

private:
    Handle image;

public:
    std::vector<View> decode_views;
};

constexpr auto Never = [](u64) { return false; };
constexpr auto Always = [](u64) { return true; };

void TickFrames(Queue& queue, u64 frames, Spent::Counts& counts) {
    for (u64 i = 0; i < frames; ++i) {
        queue.Tick(Always, counts);
    }
}

TEST_CASE("Spent views need an explicit switch", "[video_core]") {
    for (const char* text : {"", "0", "2", "01", "1 ", "on"}) {
        REQUIRE_FALSE(Spent::Parse(text));
    }
    REQUIRE_FALSE(Spent::Parse(nullptr));
    REQUIRE(Spent::Parse("1"));
}

TEST_CASE("Spent views wait for the card and for the frames", "[video_core]") {
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    Picture picture{1, 3, driver};
    REQUIRE(picture.LetGo(queue, 10, 11, counts));
    // The picture keeps its three places, now empty, and nothing is destroyed yet.
    REQUIRE(picture.decode_views.size() == 3);
    REQUIRE_FALSE(picture.decode_views[0]);
    REQUIRE_FALSE(picture.decode_views[2]);
    REQUIRE(driver.views == 0);
    REQUIRE(queue.Waiting() == 3);

    u64 finished = 10; // the work it was used in is done, the work recorded with it is not
    const auto is_free = [&](u64 tick) { return tick <= finished; };
    for (int i = 0; i < 20; ++i) {
        queue.Tick(is_free, counts);
    }
    REQUIRE(driver.views == 0);
    finished = 11;
    queue.Tick(is_free, counts);
    REQUIRE(driver.views == 3);
    REQUIRE(driver.images == 0);
    REQUIRE(queue.Waiting() == 0);
    REQUIRE(counts.pictures == 1);
    REQUIRE(counts.let_go == 3);
    REQUIRE(counts.destroyed == 3);
    REQUIRE(counts.with_picture == 0);
    REQUIRE(counts.faults == 0);

    // The card is done at once, but frames have to pass.
    Picture next{2, 2, driver};
    REQUIRE(next.LetGo(queue, 11, 11, counts));
    for (u64 i = 1; i < Queue::MinFrames; ++i) {
        queue.Tick(is_free, counts);
        REQUIRE(driver.views == 3);
    }
    queue.Tick(is_free, counts);
    REQUIRE(driver.views == 5);
    REQUIRE(driver.ledger.Read().left_waiting == 0);
}

TEST_CASE("Spent views go with a picture that dies first", "[video_core]") {
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    {
        // As the texture cache does it: moved out of its slot into the deletion list, then gone
        // as soon as the card is past the tick, before the eight frames are over.
        std::optional<Picture> slot{std::in_place, 1, 4, driver};
        REQUIRE(slot->LetGo(queue, 5, 5, counts));
        queue.Tick(Always, counts);
        Picture sentenced{std::move(*slot)};
        slot.reset();
        REQUIRE(driver.views == 0);
        REQUIRE(driver.images == 0);
    }
    REQUIRE(driver.views == 4);
    REQUIRE(driver.images == 1);
    REQUIRE(driver.ledger.Read().left_waiting == 0);
    // The queue finds nothing left to destroy.
    TickFrames(queue, 20, counts);
    REQUIRE(driver.views == 4);
    REQUIRE(counts.destroyed == 0);
    REQUIRE(counts.with_picture == 4);
    REQUIRE(queue.Waiting() == 0);
}

TEST_CASE("Spent views go at once with an immediately deleted picture", "[video_core]") {
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    std::optional<Picture> picture{std::in_place, 1, 4, driver};
    REQUIRE(picture->LetGo(queue, 5, 5, counts));
    picture.reset(); // no frame, and the card not done: as without the switch
    REQUIRE(driver.views == 4);
    REQUIRE(driver.ledger.Read().left_waiting == 0);
    for (int i = 0; i < 20; ++i) {
        queue.Tick(Never, counts);
    }
    REQUIRE(counts.destroyed == 0);
    TickFrames(queue, 1, counts);
    REQUIRE(counts.with_picture == 4);
    REQUIRE(driver.views == 4);
}

TEST_CASE("Spent views at shutdown, whichever goes first", "[video_core]") {
    for (const bool queue_first : {false, true}) {
        Driver driver;
        Spent::Counts counts;
        std::optional<Queue> queue{std::in_place};
        std::vector<Picture> pictures;
        for (u64 id = 1; id <= 3; ++id) {
            pictures.emplace_back(id, 5, driver);
            REQUIRE(pictures.back().LetGo(*queue, 1, 1, counts));
        }
        if (queue_first) {
            queue.reset();
            REQUIRE(driver.views == 0); // the pictures still own them
            pictures.clear();
        } else {
            pictures.clear();
            REQUIRE(driver.views == 15);
            queue.reset();
        }
        REQUIRE(driver.views == 15);
        REQUIRE(driver.images == 3);
        REQUIRE(driver.ledger.Read().left_waiting == 0);
    }
}

TEST_CASE("Spent views go before the image when another picture takes the place", "[video_core]") {
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    Picture picture{1, 2, driver};
    REQUIRE(picture.LetGo(queue, 1, 1, counts));
    Picture other{2, 3, driver};
    REQUIRE(other.LetGo(queue, 1, 1, counts));
    picture = std::move(other);
    REQUIRE(driver.views == 2);
    REQUIRE(driver.images == 1);
    REQUIRE(driver.ledger.Read().left_waiting == 0);
    TickFrames(queue, Queue::MinFrames, counts);
    REQUIRE(driver.views == 5);
    REQUIRE(counts.destroyed == 3);
    REQUIRE(counts.with_picture == 2);
}

TEST_CASE("The view record sees a view that outlives its image", "[video_core]") {
    // The mistake the first version made: views held by something that is not the picture.
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    Parked elsewhere;
    {
        Picture picture{1, 4, driver};
        REQUIRE(picture.LetGo(queue, 1, 1, counts));
        elsewhere = std::move(picture.parked);
    }
    REQUIRE(driver.images == 1);
    REQUIRE(driver.views == 0);
    REQUIRE(driver.ledger.Read().left_waiting == 4);
}

TEST_CASE("Spent views: pictures destroyed on another thread", "[video_core]") {
    // EDEN_NX2_ASYNC_IMAGE_FREE's thread against the queue.
    Driver driver;
    driver.keep_order = false;
    Spent::Counts counts;
    Queue queue;
    constexpr u64 Pictures = 2000;
    std::vector<Picture> pictures;
    pictures.reserve(Pictures);
    for (u64 id = 1; id <= Pictures; ++id) {
        pictures.emplace_back(id, 6, driver);
        REQUIRE(pictures.back().LetGo(queue, 1, 1, counts));
    }
    for (u64 i = 1; i < Queue::MinFrames; ++i) {
        queue.Tick(Always, counts);
    }
    std::atomic<bool> go{false};
    std::thread free_thread{[&] {
        go.wait(false);
        for (Picture& picture : pictures) {
            const Picture dying{std::move(picture)};
        }
    }};
    go = true;
    go.notify_one();
    while (queue.Waiting() != 0) {
        queue.Tick(Always, counts);
    }
    free_thread.join();
    REQUIRE(driver.views == 6 * Pictures); // each once
    REQUIRE(driver.images == Pictures);
    REQUIRE(driver.ledger.Read().left_waiting == 0);
    REQUIRE(counts.destroyed + counts.with_picture == counts.let_go);
}

TEST_CASE("Spent views used after they were let go are a fault and still wait", "[video_core]") {
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    Picture picture{1, 2, driver};
    REQUIRE(picture.LetGo(queue, 12, 11, counts));
    REQUIRE(counts.faults == 2);
    for (int i = 0; i < 20; ++i) {
        queue.Tick([](u64 tick) { return tick <= 11; }, counts);
    }
    REQUIRE(driver.views == 0);
    queue.Tick([](u64 tick) { return tick <= 12; }, counts);
    REQUIRE(driver.views == 2);
}

TEST_CASE("Spent views: nothing to let go leaves everything as it was", "[video_core]") {
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    Parked parked;
    std::vector<View> none;
    std::vector<View> empty(4);
    REQUIRE_FALSE(queue.Add(1, 1, none, parked, counts));
    REQUIRE_FALSE(queue.Add(1, 1, empty, parked, counts));
    REQUIRE(empty.size() == 4);
    REQUIRE(counts.pictures == 0);
    REQUIRE(queue.Waiting() == 0);
    // Some levels of a chain only.
    std::vector<View> views;
    views.emplace_back(u64{1}, driver);
    views.emplace_back();
    REQUIRE(queue.Add(1, 1, views, parked, counts));
    REQUIRE(counts.let_go == 1);
    // The place is taken: the second set stays where it is.
    std::vector<View> more;
    more.emplace_back(u64{2}, driver);
    REQUIRE_FALSE(queue.Add(1, 1, more, parked, counts));
    REQUIRE(more[0]);
    REQUIRE(queue.Waiting() == 1);
    REQUIRE(driver.views == 0);
}

TEST_CASE("Spent views of a load screen go in steps, oldest first", "[video_core]") {
    Driver driver;
    Spent::Counts counts;
    Queue queue;
    constexpr u64 Pictures = 1000;
    std::vector<Picture> pictures;
    pictures.reserve(Pictures);
    for (u64 id = 1; id <= Pictures; ++id) {
        pictures.emplace_back(id, 8, driver);
        REQUIRE(pictures.back().LetGo(queue, 1, 1, counts));
    }
    TickFrames(queue, Queue::MinFrames - 1, counts);
    REQUIRE(driver.views == 0);
    TickFrames(queue, 1, counts);
    REQUIRE(driver.views == 504); // a sixteenth of 8,000, up to a whole picture
    REQUIRE(driver.order.front() == 101);
    REQUIRE(driver.order.back() == 6308);
    int frames = 1;
    while (queue.Waiting() != 0) {
        const u64 before = driver.views;
        queue.Tick(Always, counts);
        REQUIRE(driver.views > before);
        ++frames;
    }
    REQUIRE(frames < 40);
    REQUIRE(driver.views == 8 * Pictures);
    REQUIRE(counts.destroyed == counts.let_go);
    REQUIRE(driver.images == 0);
}

} // namespace
