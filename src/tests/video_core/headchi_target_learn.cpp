// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_target_learn.h"

namespace {

namespace Learn = Vulkan::TargetLearn;

/// The members of ImagePoolKey, which lives in a header too large for a test.
struct Key {
    bool valid{};
    VkImageCreateFlags flags{};
    VkImageType type{};
    VkFormat format{};
    u32 width{};
    u32 height{};
    u32 depth{};
    u32 levels{};
    u32 layers{};
    VkSampleCountFlagBits samples{};
    VkImageTiling tiling{};
    VkImageUsageFlags usage{};
    const VkFormat* view_formats{};
    size_t view_format_count{};

    bool operator==(const Key&) const noexcept = default;
};

constexpr u64 MiB = u64{1} << 20;
constexpr u64 Stamp = 7;

Learn::Shape Shape(u32 width) {
    return Learn::Shape{.format = VK_FORMAT_R8G8B8A8_UNORM, .width = width, .height = 720};
}

VkImage Handle(std::uintptr_t number) {
    return reinterpret_cast<VkImage>(number);
}

/// Counts the pictures alive, as a vk::Image owns one.
using Picture = std::unique_ptr<std::shared_ptr<int>>;
using Stock = Learn::Stock<Picture>;

struct Harness {
    explicit Harness(u64 limit = 64 * MiB, bool real_ = true) : stock{limit}, real{real_} {}

    Stock stock;
    bool real;
    std::shared_ptr<int> alive = std::make_shared<int>();
    std::uintptr_t handles{};

    [[nodiscard]] long Alive() const {
        return alive.use_count() - 1;
    }

    /// The game needs a picture. Whether one was ready.
    bool Need(const Learn::Shape& shape, u64 bytes = MiB,
              const std::vector<Learn::ViewShape>& views = {}) {
        const std::optional<Picture> item = stock.Take(shape, true);
        const VkImage image = Handle(++handles);
        stock.Made(image, bytes, item && *item ? 0 : 1000);
        for (const Learn::ViewShape& view : views) {
            stock.NoteView(image, view, item && *item);
        }
        return item && *item;
    }

    /// The end of a frame as the runtime does it.
    std::optional<Learn::Asked> Frame() {
        const auto asked = stock.Tick();
        if (!stock.LetGoOne()) {
            if (const Learn::Want* const next = stock.Next()) {
                const Learn::Want want = *next;
                stock.Put(want.shape,
                          real ? std::make_unique<std::shared_ptr<int>>(alive) : Picture{},
                          want.Bytes());
            }
        }
        return asked;
    }

    void Frames(u64 frames) {
        for (u64 i = 0; i < frames; ++i) {
            (void)Frame();
        }
    }

    /// 10 pictures of a load, and 11 of a turn, two of them of one shape.
    std::optional<Learn::Asked> Load() {
        for (u32 i = 0; i < 10; ++i) {
            (void)Need(Shape(100 + i));
        }
        return Frame();
    }
    std::optional<Learn::Asked> Turn() {
        for (u32 i = 0; i < 10; ++i) {
            (void)Need(Shape(200 + i));
        }
        (void)Need(Shape(200));
        return Frame();
    }
};

/// A folder for lists, gone at the end of the test.
struct Folder {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("headchii_target_learn_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    Folder() = default;
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    ~Folder() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    [[nodiscard]] std::filesystem::path List() const {
        return path / "game" / "list.bin";
    }

    /// A first run of the game: a load, and later a turn.
    void FirstRun() const {
        Harness h;
        h.stock.Open(List(), Stamp);
        (void)h.Load();
        h.Frames(100);
        REQUIRE(h.stock.Pictures() == 0); // nothing to go by yet
        const auto turn = h.Turn();
        REQUIRE(turn);
        REQUIRE(turn->Unplanned() == 11);
        h.Frames(100);
        REQUIRE(h.stock.Bursts().Size() == 2);
    } // written here
};

Learn::Burst MakeBurst(u32 first, u32 count) {
    Learn::Burst burst;
    for (u32 i = 0; i < count; ++i) {
        burst.wants.push_back(Learn::Want{.shape = Shape(first + i), .count = 1, .kib = 1024});
    }
    return burst;
}

bool Read(Learn::List& list, const std::string& bytes, u64 stamp = Stamp) {
    std::istringstream in{bytes, std::ios::binary};
    return list.Read(in, stamp);
}

/// The runtime's lists of view formats. Two have the same formats: only the address tells them
/// apart.
const std::vector<std::vector<VkFormat>>& Formats() {
    static const std::vector<std::vector<VkFormat>> table{
        {},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB},
    };
    return table;
}

/// A picture of the game.
Key GameKey() {
    return Key{
        .valid = true,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .type = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .width = 1280,
        .height = 720,
        .depth = 1,
        .levels = 1,
        .layers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .view_formats = Formats()[2].data(),
        .view_format_count = Formats()[2].size(),
    };
}

/// Another picture, with nothing of the size, format, usage, flags and list of GameKey.
Key OtherKey(u32 number) {
    Key key = GameKey();
    key.flags = 0;
    key.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    key.width = 64 + number;
    key.height = 64;
    key.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    key.view_formats = Formats()[0].data();
    key.view_format_count = 0;
    return key;
}

/// One field of a key made another.
struct Change {
    const char* field;
    void (*make)(Key&);
};

/// The list holds both pictures, and has to tell them apart.
const std::array Held{
    Change{"width", [](Key& k) { k.width = 1281; }},
    Change{"height", [](Key& k) { k.height = 721; }},
    Change{"format", [](Key& k) { k.format = VK_FORMAT_R8G8B8A8_SRGB; }},
    Change{"usage", [](Key& k) { k.usage |= VK_IMAGE_USAGE_STORAGE_BIT; }},
    Change{"flags", [](Key& k) { k.flags = 0; }},
    Change{"format list", [](Key& k) { k.view_formats = Formats()[1].data(); }},
};

/// The list can't hold the other picture, and must not take it for the first.
const std::array NotHeld{
    Change{"mips", [](Key& k) { k.levels = 2; }},
    Change{"layers", [](Key& k) { k.layers = 6; }},
    Change{"samples", [](Key& k) { k.samples = VK_SAMPLE_COUNT_4_BIT; }},
    Change{"type", [](Key& k) { k.type = VK_IMAGE_TYPE_3D; }},
    Change{"depth", [](Key& k) { k.depth = 2; }},
    Change{"tiling", [](Key& k) { k.tiling = VK_IMAGE_TILING_LINEAR; }},
    Change{"formats in the list", [](Key& k) { k.view_format_count = 1; }},
    Change{"valid", [](Key& k) { k.valid = false; }},
};

/// The runtime's way from a key to a picture. The key a picture was made from stands for it, so a
/// test sees which one came back.
struct KeyHarness {
    explicit KeyHarness(const std::filesystem::path& list) {
        stock.Open(list, Stamp);
    }

    Learn::Stock<Key> stock{64 * MiB};
    std::uintptr_t handles{};

    std::optional<Key> Need(const Key& key) {
        std::optional<Key> made;
        if (const auto shape = Learn::ShapeOf(key, Formats())) {
            made = stock.Take(*shape, true);
        } else {
            stock.Strange(true);
        }
        stock.Made(Handle(++handles), MiB, made ? 0 : 1000);
        return made;
    }

    void Frames(u64 frames) {
        for (u64 i = 0; i < frames; ++i) {
            (void)stock.Tick();
            if (stock.LetGoOne()) {
                continue;
            }
            if (const Learn::Want* const next = stock.Next()) {
                const Learn::Want want = *next;
                const std::optional<Key> key = Learn::KeyOf<Key>(want.shape, Formats());
                REQUIRE(key);
                stock.Put(want.shape, *key, want.Bytes());
            }
        }
    }
};

/// A first run of the game that makes a picture of each key in one frame.
void LearnKeys(const std::filesystem::path& list, const std::vector<Key>& keys) {
    KeyHarness h{list};
    for (const Key& key : keys) {
        CHECK_FALSE(h.Need(key));
    }
    h.Frames(100);
} // written here

} // namespace

TEST_CASE("Target learn: switch values", "[video_core]") {
    CHECK(Learn::Parse(nullptr) == 0);
    CHECK(Learn::Parse("") == 0);
    CHECK(Learn::Parse("0") == 0);
    CHECK(Learn::Parse("on") == 0);
    CHECK(Learn::Parse("256") == 256);
    CHECK(Learn::Parse("99999") == Learn::MaxMiB);
    CHECK(Learn::Parse("-1") == -1);
    CHECK(Learn::Parse("-5") == -1);
    CHECK(Learn::LimitOf(256) == 256 * MiB);
    CHECK(Learn::LimitOf(-1) == 256 * MiB);
}

TEST_CASE("Target learn: a key comes back from the file as it was", "[video_core]") {
    // Two lists of view formats with the same formats: the pool tells them apart by address.
    const std::vector<std::vector<VkFormat>> table{
        {},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB},
    };
    const Key key{
        .valid = true,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .type = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .width = 2560,
        .height = 1440,
        .depth = 1,
        .levels = 1,
        .layers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .view_formats = table[2].data(),
        .view_format_count = table[2].size(),
    };
    const auto shape = Learn::ShapeOf(key, table);
    REQUIRE(shape);
    CHECK(shape->views == 2);
    CHECK(Learn::KeyOf<Key>(*shape, table) == key);
    CHECK_FALSE(Learn::KeyOf<Key>(*shape, Learn::FormatTable{table}.first(2)));

    // Everything a Shape does not say has to be as KeyOf puts it back.
    const auto refused = [&](auto&& change) {
        Key other = key;
        change(other);
        return !Learn::ShapeOf(other, table);
    };
    CHECK(refused([](Key& k) { k.valid = false; }));
    CHECK(refused([](Key& k) { k.type = VK_IMAGE_TYPE_3D; }));
    CHECK(refused([](Key& k) { k.depth = 2; }));
    CHECK(refused([](Key& k) { k.levels = 2; }));
    CHECK(refused([](Key& k) { k.layers = 6; }));
    CHECK(refused([](Key& k) { k.samples = VK_SAMPLE_COUNT_4_BIT; }));
    CHECK(refused([](Key& k) { k.tiling = VK_IMAGE_TILING_LINEAR; }));
    CHECK(refused([](Key& k) { k.view_format_count = 1; }));
    static constexpr std::array Other{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
    CHECK(refused([](Key& k) { k.view_formats = Other.data(); }));
    CHECK_FALSE(refused([](Key& k) { k.usage |= VK_IMAGE_USAGE_STORAGE_BIT; }));
}

TEST_CASE("Target learn: a view's key comes back for another picture", "[video_core]") {
    const Vulkan::ViewOnce::ViewKey key{
        .image = Handle(1),
        .type = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_SRGB,
        .r = VK_COMPONENT_SWIZZLE_B,
        .g = VK_COMPONENT_SWIZZLE_IDENTITY,
        .b = VK_COMPONENT_SWIZZLE_A,
        .a = VK_COMPONENT_SWIZZLE_ONE,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .level = 0,
        .levels = 1,
        .layer = 0,
        .layers = 1,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    const auto shape = Learn::ViewShapeOf(key);
    REQUIRE(shape);
    CHECK(Learn::ViewKeyOf(*shape, Handle(1)) == key);
    auto other = key;
    other.image = Handle(2);
    CHECK(Learn::ViewKeyOf(*shape, Handle(2)) == other);

    other = key;
    other.levels = 2;
    CHECK_FALSE(Learn::ViewShapeOf(other));
    other = key;
    other.layer = 1;
    CHECK_FALSE(Learn::ViewShapeOf(other));
    other = key;
    other.astc_unorm8 = true;
    CHECK_FALSE(Learn::ViewShapeOf(other));
}

TEST_CASE("Target learn: another card, driver or format table is another stamp", "[video_core]") {
    using Table = std::vector<std::vector<VkFormat>>;
    const Table table{{VK_FORMAT_R8G8B8A8_UNORM}, {}};
    const std::array<u32, 4> card{1, 2, 3, 1};
    const u64 stamp = Learn::StampOf(card, table);
    CHECK(Learn::StampOf(card, table) == stamp);
    CHECK(Learn::StampOf(std::array<u32, 4>{1, 2, 4, 1}, table) != stamp);
    CHECK(Learn::StampOf(card, Table{{VK_FORMAT_R8G8B8A8_SRGB}, {}}) != stamp);
    CHECK(Learn::StampOf(card, Table{{}, {VK_FORMAT_R8G8B8A8_UNORM}}) != stamp);
}

TEST_CASE("Target learn: the next run has the pictures ready", "[video_core]") {
    const Folder folder;
    folder.FirstRun();

    Harness h;
    h.stock.Open(folder.List(), Stamp);
    CHECK(h.stock.FromFile() == 2);
    CHECK(h.stock.Planned() == 21);
    // One a frame, those of the load first.
    h.Frames(10);
    CHECK(h.stock.Pictures() == 10);
    CHECK(h.stock.Bytes() == 10 * MiB);
    h.Frames(100);
    CHECK(h.stock.Pictures() == 21);
    CHECK(h.Alive() == 21);

    const auto load = h.Load();
    REQUIRE(load);
    CHECK(load->images == 10);
    CHECK(load->ready == 10);
    CHECK(load->make_ns == 0);
    h.Frames(100);
    CHECK(h.stock.Bursts().Size() == 2);
    CHECK(h.stock.Bursts().Reached() == 1);
    CHECK(h.stock.Planned() == 11);
    CHECK(h.Alive() == 11);

    const auto turn = h.Turn();
    REQUIRE(turn);
    CHECK(turn->targets == 11);
    CHECK(turn->ready == 11);
    CHECK(turn->Unplanned() == 0);
    CHECK(h.Alive() == 0);
    CHECK(h.stock.Bytes() == 0);
    CHECK(h.stock.Given() == 21);
    h.Frames(100);
    CHECK(h.stock.Bursts().Reached() == 2);
    CHECK(h.stock.Planned() == 0);
    CHECK(h.stock.Pictures() == 0);
}

TEST_CASE("Target learn: a picture is given for exactly its own key only", "[video_core]") {
    const Folder folder;
    std::vector<Key> keys{GameKey()};
    for (u32 i = 0; i < 8; ++i) {
        keys.push_back(OtherKey(i));
    }
    LearnKeys(folder.List(), keys);

    KeyHarness h{folder.List()};
    h.Frames(100);
    REQUIRE(h.stock.Pictures() == 9);
    const auto refused = [&h](const Change& change) {
        CAPTURE(change.field);
        Key other = GameKey();
        change.make(other);
        CHECK(other != GameKey());
        CHECK_FALSE(h.Need(other));
        CHECK(h.stock.Pictures() == 9);
    };
    for (const Change& change : Held) {
        refused(change);
    }
    for (const Change& change : NotHeld) {
        refused(change);
    }
    CHECK(h.stock.Given() == 0);
    CHECK(h.Need(GameKey()) == GameKey());
    CHECK(h.stock.Pictures() == 8);
    CHECK_FALSE(h.Need(GameKey())); // there was one
}

TEST_CASE("Target learn: of pictures that differ in one field each comes back for its own key",
          "[video_core]") {
    const Folder folder;
    std::vector<Key> keys{GameKey()};
    for (const Change& change : Held) {
        Key other = GameKey();
        change.make(other);
        keys.push_back(other);
    }
    keys.push_back(OtherKey(0));
    REQUIRE(keys.size() == 8);
    LearnKeys(folder.List(), keys);

    for (const bool backwards : {false, true}) {
        KeyHarness h{folder.List()};
        h.Frames(100);
        REQUIRE(h.stock.Pictures() == 8);
        for (size_t i = 0; i < keys.size(); ++i) {
            const size_t at = backwards ? keys.size() - 1 - i : i;
            CAPTURE(backwards, at);
            CHECK(h.Need(keys[at]) == keys[at]);
            CHECK(h.stock.Pictures() == keys.size() - 1 - i);
        }
    }
}

TEST_CASE("Target learn: never over its limit, and the next burst first", "[video_core]") {
    const Folder folder;
    folder.FirstRun();

    Harness h{8 * MiB};
    h.stock.Open(folder.List(), Stamp);
    CHECK(h.stock.Planned() == 8); // of the load; the turn is not begun
    h.Frames(100);
    CHECK(h.Alive() == 8);
    const auto load = h.Load();
    REQUIRE(load);
    CHECK(load->ready == 8);
    CHECK(load->Unplanned() == 2);
    CHECK(load->make_ns == 2000);
    h.Frames(100);
    CHECK(h.stock.Planned() == 8); // now of the turn
    const auto turn = h.Turn();
    REQUIRE(turn);
    CHECK(turn->ready == 8);
    CHECK(turn->Unplanned() == 3);
    CHECK(h.stock.MostBytes() == 8 * MiB);
}

TEST_CASE("Target learn: small pictures first, as more of them find room", "[video_core]") {
    const Folder folder;
    {
        Harness h;
        h.stock.Open(folder.List(), Stamp);
        (void)h.Need(Shape(1), 8 * MiB);
        for (u32 i = 0; i < 8; ++i) {
            (void)h.Need(Shape(2 + i));
        }
        (void)h.Need(Shape(50), 0); // not in card memory: its size is not known
        h.Frames(100);
    }
    Harness h{12 * MiB};
    h.stock.Open(folder.List(), Stamp);
    CHECK(h.stock.Planned() == 8);
    h.Frames(100);
    CHECK_FALSE(h.Need(Shape(1), 8 * MiB));
    CHECK_FALSE(h.Need(Shape(50), 0));
    CHECK(h.Need(Shape(2)));
    CHECK(h.Need(Shape(9)));
}

TEST_CASE("Target learn: one taken in a calm frame is made again", "[video_core]") {
    const Folder folder;
    folder.FirstRun();
    Harness h;
    h.stock.Open(folder.List(), Stamp);
    h.Frames(100);
    CHECK(h.Need(Shape(100)));
    CHECK(h.stock.Pictures() == 20);
    CHECK_FALSE(h.Frame()); // not a busy one
    CHECK(h.stock.Pictures() == 21);
}

TEST_CASE("Target learn: pictures of a burst that is over go one a frame", "[video_core]") {
    const Folder folder;
    folder.FirstRun();
    Harness h;
    h.stock.Open(folder.List(), Stamp);
    h.Frames(100);
    // A burst the list does not know says nothing about those to come.
    for (u32 i = 0; i < 10; ++i) {
        CHECK_FALSE(h.Need(Shape(900 + i)));
    }
    (void)h.Frame();
    h.Frames(100);
    CHECK(h.stock.Bursts().Size() == 3);
    CHECK(h.stock.Planned() == 21);
    // The turn comes without the load before it.
    const auto turn = h.Turn();
    REQUIRE(turn);
    CHECK(turn->ready == 11);
    h.Frames(Stock::SpellFrames - 1);
    CHECK(h.Alive() == 10); // none goes while the spell lasts
    (void)h.Frame();
    CHECK(h.Alive() == 9);
    h.Frames(8);
    CHECK(h.Alive() == 1);
    h.Frames(1);
    CHECK(h.Alive() == 0);
    CHECK(h.stock.Bytes() == 0);
    CHECK(h.stock.LetGo() == 10);
}

TEST_CASE("Target learn: short card memory", "[video_core]") {
    const Folder folder;
    folder.FirstRun();
    Harness h;
    h.stock.Open(folder.List(), Stamp);
    h.Frames(5);
    // No room for more: what is there stays.
    h.stock.Pause();
    h.Frames(Stock::PauseFrames - 1);
    CHECK(h.Alive() == 5);
    (void)h.Frame();
    CHECK(h.Alive() == 6);
    // Memory ran short: all go.
    h.stock.Drop();
    CHECK(h.Alive() == 0);
    CHECK(h.stock.Bytes() == 0);
    CHECK(h.stock.Pictures() == 0);
    h.Frames(Stock::PauseFrames - 1);
    CHECK(h.Alive() == 0);
    h.Frames(100);
    CHECK(h.Alive() == 21);
    CHECK(h.stock.MostBytes() == 21 * MiB);
}

TEST_CASE("Target learn: calm frames teach nothing", "[video_core]") {
    Harness h;
    for (u32 frame = 0; frame < 200; ++frame) {
        for (u32 i = 0; i + 1 < Stock::BusyImages; ++i) {
            (void)h.Need(Shape(1 + 10 * frame + i));
        }
        CHECK_FALSE(h.Frame());
    }
    CHECK(h.stock.Bursts().Size() == 0);
}

TEST_CASE("Target learn: count only counts what the real one gives", "[video_core]") {
    const Folder folder;
    folder.FirstRun();
    std::array<Learn::Asked, 2> turns;
    for (const bool real : {false, true}) {
        Harness h{8 * MiB, real};
        h.stock.Open(folder.List(), Stamp);
        h.Frames(100);
        CHECK(h.stock.Bytes() == 8 * MiB);
        CHECK(h.Alive() == (real ? 8 : 0));
        (void)h.Load();
        h.Frames(100);
        const auto turn = h.Turn();
        REQUIRE(turn);
        turns[real ? 1 : 0] = *turn;
        // The list stays as it was for the next round.
        h.Frames(100);
        CHECK(h.stock.Bursts().Size() == 2);
    }
    CHECK(turns[0].ready == turns[1].ready);
    CHECK(turns[0].Unplanned() == turns[1].Unplanned());
    CHECK(turns[0].make_ns == 11000); // all are still made there and then
    CHECK(turns[1].make_ns == 3000);
}

TEST_CASE("Target learn: a picture the list can't hold only counts", "[video_core]") {
    Harness h;
    for (u32 i = 0; i < 8; ++i) {
        h.stock.Strange(i % 2 == 0);
        h.stock.Made(Handle(500), MiB, 1000);
        h.stock.NoteView(Handle(500), Learn::ViewShape{}, false);
    }
    const auto asked = h.Frame();
    REQUIRE(asked);
    CHECK(asked->images == 8);
    CHECK(asked->targets == 4);
    CHECK(asked->strange == 8);
    CHECK(asked->Unplanned() == 0);
    CHECK(asked->views == 0);
    CHECK(asked->make_ns == 8000);
    h.Frames(100);
    CHECK(h.stock.Bursts().Size() == 0);
}

TEST_CASE("Target learn: a create info that did not match counts apart", "[video_core]") {
    Harness h;
    for (u32 i = 0; i < 9; ++i) {
        if (i < 2) {
            (void)h.Need(Shape(1 + i));
            continue;
        }
        if (i < 5) {
            h.stock.Mismatch(i == 2);
        } else {
            h.stock.Strange(false);
        }
        h.stock.Made(Handle(500), MiB, 1000);
    }
    const auto asked = h.Frame();
    REQUIRE(asked);
    CHECK(asked->images == 9);
    CHECK(asked->targets == 3);
    CHECK(asked->wrong == 3);
    CHECK(asked->strange == 4);
    CHECK(asked->Unplanned() == 2);
    CHECK(asked->make_ns == 9000);
    CHECK(h.stock.StrangeOnes() == 4);
    // Neither kind is learned.
    h.Frames(100);
    REQUIRE(h.stock.Bursts().Size() == 1);
    Learn::List list;
    REQUIRE(Read(list, h.stock.Bursts().Bytes(Stamp)));
    CHECK(list.Ahead()[0].wants.size() == 2);
}

TEST_CASE("Target learn: the views a picture got come back with its shape", "[video_core]") {
    const Learn::ViewShape a{.format = 1};
    const Learn::ViewShape b{.format = 2};
    const Learn::ViewShape c{.format = 3};
    Harness h;
    (void)h.Need(Shape(1), MiB, {a, b, a}); // a target and a texture with equal views
    (void)h.Need(Shape(1), MiB, {a, c});    // another of the shape: together what each needs
    (void)h.Need(Shape(2), MiB, {a, a, a, a, a, b});
    for (u32 i = 0; i < 6; ++i) {
        (void)h.Need(Shape(10 + i));
    }
    const auto asked = h.Frame();
    REQUIRE(asked);
    CHECK(asked->views == 11);
    CHECK(asked->views_ready == 0);
    h.stock.NoteView(Handle(h.handles), b, false); // a frame later, still the same spell
    h.stock.NoteView(Handle(999), b, false);       // not one of these pictures
    h.Frames(100);

    Learn::List list;
    REQUIRE(Read(list, h.stock.Bursts().Bytes(Stamp)));
    REQUIRE(list.Ahead().size() == 1);
    const std::vector<Learn::Want>& wants = list.Ahead()[0].wants;
    REQUIRE(wants.size() == 8);
    const auto views = [&wants](size_t index) {
        const auto of = wants[index].Views();
        return std::vector<Learn::ViewShape>{of.begin(), of.end()};
    };
    CHECK(wants[0].count == 2);
    CHECK(wants[0].Bytes() == MiB);
    CHECK((views(0) == std::vector{a, b, a, c}));
    CHECK((views(1) == std::vector{a, a, a, a}));
    CHECK(views(2).empty());
    CHECK((views(7) == std::vector{b}));
}

TEST_CASE("Target learn: the list keeps the order of the run", "[video_core]") {
    Learn::List first;
    first.Add(MakeBurst(100, 10));
    first.Add(MakeBurst(200, 10));
    first.Add(MakeBurst(300, 10));
    CHECK(first.Reached() == 3);
    CHECK(first.Ahead().empty());

    Learn::List list;
    REQUIRE(Read(list, first.Bytes(Stamp)));
    CHECK(list.Run() == 2);
    CHECK(list.Reached() == 0);
    REQUIRE(list.Ahead().size() == 3);
    // Half of it is the same: this is the first one, as it is now.
    list.Add(MakeBurst(105, 10));
    CHECK(list.Size() == 3);
    CHECK(list.Reached() == 1);
    // Less than half: a new one, before those still to come.
    list.Add(MakeBurst(206, 10));
    CHECK(list.Size() == 4);
    CHECK(list.Reached() == 2);
    REQUIRE(list.Ahead().size() == 2);
    CHECK(list.Ahead()[0].wants == MakeBurst(200, 10).wants);
    // The run skips one, and later goes back to the beginning.
    list.Add(MakeBurst(300, 10));
    CHECK(list.Reached() == 4);
    list.Add(MakeBurst(105, 10));
    CHECK(list.Reached() == 1);
    CHECK(list.Size() == 4);

    // Of two that are as much like it the one that is due.
    Learn::List alike;
    alike.Add(MakeBurst(100, 10));
    alike.Add(MakeBurst(106, 10));
    REQUIRE(alike.Size() == 2);
    REQUIRE(Read(list, alike.Bytes(Stamp)));
    list.Add(MakeBurst(103, 10));
    CHECK(list.Reached() == 1);
    REQUIRE(Read(list, alike.Bytes(Stamp)));
    list.Add(MakeBurst(100, 10));
    CHECK(list.Reached() == 1);
    list.Add(MakeBurst(103, 10));
    CHECK(list.Reached() == 2);
    CHECK(list.Size() == 2);
}

TEST_CASE("Target learn: in one run a part of a burst does not take its place", "[video_core]") {
    // The bursts of 25 December, 07:19: a load, the turn, and what turning back and forth made.
    Learn::List list;
    list.Add(MakeBurst(1000, 100));
    list.Add(MakeBurst(200, 57));
    list.Add(MakeBurst(200, 37));
    CHECK(list.Size() == 2);
    CHECK(list.Reached() == 2);
    list.Add(MakeBurst(200, 36));
    CHECK(list.Size() == 2);
    // Less than half of the turn: one of its own.
    list.Add(MakeBurst(200, 22));
    CHECK(list.Size() == 3);
    CHECK(list.Reached() == 3);

    Learn::List next;
    REQUIRE(Read(next, list.Bytes(Stamp)));
    REQUIRE(next.Ahead().size() == 3);
    CHECK(next.Ahead()[1].wants == MakeBurst(200, 57).wants);
    CHECK(next.Ahead()[2].wants == MakeBurst(200, 22).wants);

    // Another run counts as it is, also if it is smaller; in the same run a larger one does.
    next.Add(MakeBurst(1000, 100));
    next.Add(MakeBurst(200, 40));
    next.Add(MakeBurst(200, 50));
    next.Add(MakeBurst(200, 45));
    CHECK(next.Size() == 3);
    CHECK(next.Reached() == 2);
    REQUIRE(Read(list, next.Bytes(Stamp)));
    CHECK(list.Ahead()[1].wants == MakeBurst(200, 50).wants);
}

TEST_CASE("Target learn: the list stays small", "[video_core]") {
    Learn::List list;
    for (u32 i = 0; i <= Learn::List::MaxBursts; ++i) {
        list.Add(MakeBurst(100 * (i + 1), 8));
    }
    CHECK(list.Size() == Learn::List::MaxBursts);
    CHECK(list.Reached() == Learn::List::MaxBursts);

    // One that does not come any more is forgotten.
    Learn::List old;
    old.Add(MakeBurst(1, 8));
    for (u32 i = 0; i < Learn::List::KeepRuns; ++i) {
        const std::string bytes = old.Bytes(Stamp);
        REQUIRE(Read(old, bytes));
        CHECK(old.Size() == 1);
    }
    const std::string bytes = old.Bytes(Stamp);
    REQUIRE(Read(old, bytes));
    CHECK(old.Size() == 0);

    // A spell of more shapes than a burst can hold can still be read back.
    Harness h;
    for (u32 i = 0; i < 2 * Stock::MaxAsks; ++i) {
        (void)h.Need(Shape(1 + i), 1);
    }
    h.Frames(100);
    REQUIRE(Read(list, h.stock.Bursts().Bytes(Stamp)));
    REQUIRE(list.Size() == 1);
    CHECK(list.Ahead()[0].wants.size() == Learn::List::MaxWants);
}

TEST_CASE("Target learn: a file that is not whole or not ours is an empty list", "[video_core]") {
    Learn::List good;
    good.Add(MakeBurst(100, 10));
    const std::string bytes = good.Bytes(Stamp);
    Learn::List list;
    REQUIRE(Read(list, bytes));
    CHECK(list.Ahead()[0].wants == MakeBurst(100, 10).wants);

    CHECK_FALSE(Read(list, bytes, Stamp + 1));
    CHECK(list.Size() == 0);
    CHECK(list.Run() == 1);
    CHECK_FALSE(Read(list, ""));
    CHECK_FALSE(Read(list, "not a list at all, and long enough to hold a header"));
    CHECK_FALSE(Read(list, bytes.substr(0, bytes.size() - 1)));
    CHECK_FALSE(Read(list, bytes + '\0'));
    for (const size_t at : {size_t{0}, size_t{5}, size_t{30}, bytes.size() - 1}) {
        std::string changed = bytes;
        changed[at] = static_cast<char>(changed[at] ^ 1);
        CHECK_FALSE(Read(list, changed));
        CHECK(list.Size() == 0);
    }

    // Whole, but its wants are not in order: they could not be compared.
    Learn::Burst wrong = MakeBurst(100, 10);
    std::swap(wrong.wants[2], wrong.wants[3]);
    Learn::List unsorted;
    unsorted.Add(wrong);
    CHECK_FALSE(Read(list, unsorted.Bytes(Stamp)));
}

TEST_CASE("Target learn: the file is written beside the game", "[video_core]") {
    const Folder folder;
    folder.FirstRun();
    {
        Harness h;
        h.stock.Open(folder.List(), Stamp + 1); // another driver
        CHECK(h.stock.FromFile() == 0);
        CHECK(h.stock.Planned() == 0);
    } // nothing learned: the file stays
    Harness h;
    h.stock.Open(folder.List(), Stamp);
    CHECK(h.stock.FromFile() == 2);
    (void)h.Load();
    h.Frames(100);
    h.stock.SaveBeside();
    // Another game: the one before is written first.
    h.stock.Open(folder.path / "other" / "list.bin", Stamp);
    CHECK(h.stock.Bursts().Size() == 0);
    CHECK(h.stock.Planned() == 0);
    h.stock.Open(folder.List(), Stamp);
    CHECK(h.stock.FromFile() == 2);
    CHECK(h.stock.Bursts().Run() == 3);
}
