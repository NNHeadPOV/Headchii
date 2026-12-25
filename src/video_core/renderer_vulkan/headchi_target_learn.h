// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <istream>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "video_core/texture_cache/texture_learned.h"
#include "video_core/vulkan_common/view_once.h"
#include "video_core/vulkan_common/vulkan.h"

/// HEADCHI_TARGET_LEARN=<MiB> (boot, default 0 = off, at most 1024, 256 is suggested; -1 = only
/// learn and count, as if with 256). The frame in which a far view first comes into sight makes
/// about 60 new pictures to render to, and their views. This remembers in a small file for each
/// game which pictures each such burst made, in the order of the run. In the next run the pictures
/// of the burst that comes next are made in the quiet before it, one a frame, and wait for it in at
/// most <MiB> of card memory.
///
/// HEADCHI_TARGET_STOCK (headchi_target_stock.h) keeps such a stock too, of what the last load
/// made, and knows nothing at the start of a run. It does nothing while this is set.
///
/// The list only chooses. A picture is given out only for exactly its own create info, unused, so
/// it is what the driver would have made at that moment. A wrong or old list costs card memory and
/// never changes what is drawn. The views need HEADCHI_VIEW_ONCE.
namespace Vulkan::TargetLearn {

inline constexpr long MaxMiB = 1024;
inline constexpr long CountMiB = 256; ///< the limit -1 counts with

[[nodiscard]] inline long Parse(const char* value) noexcept {
    const long number = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return (std::clamp)(number, -1L, MaxMiB);
}

[[nodiscard]] inline long Value() noexcept {
    static const long value = Parse(std::getenv("HEADCHI_TARGET_LEARN"));
    return value;
}

[[nodiscard]] constexpr u64 LimitOf(long value) noexcept {
    return static_cast<u64>(value < 0 ? CountMiB : value) << 20;
}

using FormatTable = std::span<const std::vector<VkFormat>>;

/// A picture's create info as the file can hold it: a 2D picture with one level, one layer and one
/// sample. ImagePoolKey has an address in it, that of one of the runtime's lists of view formats.
struct Shape {
    u32 flags{};
    u32 format{};
    u32 width{};
    u32 height{};
    u32 usage{};
    u32 views{}; ///< which of these lists

    auto operator<=>(const Shape&) const noexcept = default;
};

/// Nothing for a picture that is not of this kind.
template <typename Key>
[[nodiscard]] std::optional<Shape> ShapeOf(const Key& key, FormatTable table) noexcept {
    if (!key.valid || key.type != VK_IMAGE_TYPE_2D || key.depth != 1 || key.levels != 1 ||
        key.layers != 1 || key.samples != VK_SAMPLE_COUNT_1_BIT ||
        key.tiling != VK_IMAGE_TILING_OPTIMAL) {
        return std::nullopt;
    }
    const auto list = std::ranges::find_if(table, [&key](const std::vector<VkFormat>& formats) {
        return formats.data() == key.view_formats && formats.size() == key.view_format_count;
    });
    if (list == table.end()) {
        return std::nullopt;
    }
    return Shape{
        .flags = key.flags,
        .format = static_cast<u32>(key.format),
        .width = key.width,
        .height = key.height,
        .usage = key.usage,
        .views = static_cast<u32>(list - table.begin()),
    };
}

/// The key `shape` was made from.
template <typename Key>
[[nodiscard]] std::optional<Key> KeyOf(const Shape& shape, FormatTable table) noexcept {
    if (shape.views >= table.size()) {
        return std::nullopt;
    }
    Key key{};
    key.valid = true;
    key.flags = shape.flags;
    key.type = VK_IMAGE_TYPE_2D;
    key.format = static_cast<VkFormat>(shape.format);
    key.width = shape.width;
    key.height = shape.height;
    key.depth = 1;
    key.levels = 1;
    key.layers = 1;
    key.samples = VK_SAMPLE_COUNT_1_BIT;
    key.tiling = VK_IMAGE_TILING_OPTIMAL;
    key.usage = shape.usage;
    key.view_formats = table[shape.views].data();
    key.view_format_count = table[shape.views].size();
    return key;
}

/// A view of such a picture: ViewOnce::ViewKey without the picture.
struct ViewShape {
    u32 format{};
    u32 usage{};
    u32 aspect{};
    u32 rest{}; ///< four bits each, from the lowest: view type, then the swizzle r, g, b, a

    auto operator<=>(const ViewShape&) const noexcept = default;
};

[[nodiscard]] inline std::optional<ViewShape> ViewShapeOf(const ViewOnce::ViewKey& key) noexcept {
    if (key.level != 0 || key.levels != 1 || key.layer != 0 || key.layers != 1 ||
        key.astc_unorm8) {
        return std::nullopt;
    }
    u32 rest = 0;
    u32 shift = 0;
    for (const u32 part : {static_cast<u32>(key.type), static_cast<u32>(key.r),
                           static_cast<u32>(key.g), static_cast<u32>(key.b),
                           static_cast<u32>(key.a)}) {
        if (part > 15) {
            return std::nullopt;
        }
        rest |= part << shift;
        shift += 4;
    }
    return ViewShape{.format = static_cast<u32>(key.format),
                     .usage = key.usage,
                     .aspect = key.aspect,
                     .rest = rest};
}

[[nodiscard]] inline ViewOnce::ViewKey ViewKeyOf(const ViewShape& shape, VkImage image) noexcept {
    const auto part = [&shape](u32 index) { return (shape.rest >> (4 * index)) & 15; };
    return ViewOnce::ViewKey{
        .image = image,
        .type = static_cast<VkImageViewType>(part(0)),
        .format = static_cast<VkFormat>(shape.format),
        .r = static_cast<VkComponentSwizzle>(part(1)),
        .g = static_cast<VkComponentSwizzle>(part(2)),
        .b = static_cast<VkComponentSwizzle>(part(3)),
        .a = static_cast<VkComponentSwizzle>(part(4)),
        .aspect = shape.aspect,
        .level = 0,
        .levels = 1,
        .layer = 0,
        .layers = 1,
        .usage = shape.usage,
        .astc_unorm8 = false,
    };
}

/// What a list is good for: another card, driver or table of view formats starts a new one.
[[nodiscard]] inline u64 StampOf(std::span<const u32> card, FormatTable table) {
    std::vector<u32> all{card.begin(), card.end()};
    for (const std::vector<VkFormat>& formats : table) {
        all.push_back(static_cast<u32>(formats.size()));
        for (const VkFormat format : formats) {
            all.push_back(static_cast<u32>(format));
        }
    }
    return Common::CityHash64(reinterpret_cast<const char*>(all.data()),
                              all.size() * sizeof(u32));
}

inline constexpr size_t MaxViews = 4;

/// Pictures of one shape in a burst.
struct Want {
    Shape shape;
    u32 count{};
    u32 kib{}; ///< card memory of one, rounded up; 0 = not known, none is made
    u32 view_count{};
    std::array<ViewShape, MaxViews> views{}; ///< made with each of them

    bool operator==(const Want&) const noexcept = default;

    [[nodiscard]] u64 Bytes() const noexcept {
        return u64{kib} << 10;
    }
    [[nodiscard]] std::span<const ViewShape> Views() const noexcept {
        return {views.data(), view_count};
    }
};
static_assert(std::is_trivially_copyable_v<Want> && sizeof(Want) == 100);

/// The pictures of one burst, sorted by shape, each shape once.
struct Burst {
    u32 run{}; ///< the last run of the game that had it
    std::vector<Want> wants;

    bool operator==(const Burst&) const noexcept = default;
};

/// How many pictures two bursts have in common.
[[nodiscard]] inline u64 Overlap(const Burst& a, const Burst& b) noexcept {
    u64 same = 0;
    auto x = a.wants.begin();
    auto y = b.wants.begin();
    while (x != a.wants.end() && y != b.wants.end()) {
        if (x->shape < y->shape) {
            ++x;
        } else if (y->shape < x->shape) {
            ++y;
        } else {
            same += (std::min)(x->count, y->count);
            ++x;
            ++y;
        }
    }
    return same;
}

[[nodiscard]] inline u64 PicturesOf(const Burst& burst) noexcept {
    u64 pictures = 0;
    for (const Want& want : burst.wants) {
        pictures += want.count;
    }
    return pictures;
}

/// The bursts of a run in their order, and how far this run is.
class List {
public:
    static constexpr size_t MaxBursts = 64;
    static constexpr size_t MaxWants = 256; ///< of one burst
    static constexpr u32 MaxCount = 1024;   ///< pictures of one shape
    /// A burst that did not come in this many runs of the game is forgotten.
    static constexpr u32 KeepRuns = 16;

    /// A burst of this run is over. It takes the place of the one it is, if at least half of the
    /// pictures are the same, and else comes in behind the one before it. Of two of one run the
    /// larger one stays: turning back a moment later makes a part of the turn's pictures again
    /// (the image pool keeps them for 180 frames only), and that part must not be all that is
    /// remembered of the turn.
    void Add(Burst burst) {
        burst.run = run;
        const u64 pictures = PicturesOf(burst);
        size_t best = bursts.size();
        u64 best_same = 0;
        u64 best_of = 1;
        for (size_t i = 0; i < bursts.size(); ++i) {
            const size_t at = (next + i) % bursts.size(); // of two as good the one that is due
            const u64 same = Overlap(bursts[at], burst);
            const u64 of = (std::max)(PicturesOf(bursts[at]), pictures);
            if (same != 0 && 2 * same >= of && same * best_of > best_same * of) {
                best = at;
                best_same = same;
                best_of = of;
            }
        }
        if (best != bursts.size()) {
            if (bursts[best].run != run || pictures > PicturesOf(bursts[best])) {
                bursts[best] = std::move(burst);
            }
        } else {
            if (bursts.size() >= MaxBursts) {
                const auto oldest = std::ranges::min_element(bursts, {}, &Burst::run);
                next -= static_cast<size_t>(oldest - bursts.begin()) < next ? 1 : 0;
                bursts.erase(oldest);
            }
            best = next;
            bursts.insert(bursts.begin() + static_cast<std::ptrdiff_t>(best), std::move(burst));
        }
        next = best + 1;
    }

    /// Those that are still to come, the next one first.
    [[nodiscard]] std::span<const Burst> Ahead() const noexcept {
        return std::span{bursts}.subspan(next);
    }
    [[nodiscard]] size_t Size() const noexcept {
        return bursts.size();
    }
    /// How many are over.
    [[nodiscard]] size_t Reached() const noexcept {
        return next;
    }
    [[nodiscard]] u32 Run() const noexcept {
        return run;
    }

    void Clear() noexcept {
        bursts.clear();
        next = 0;
        run = 1;
    }

    /// Everything as the file holds it: a header, the bursts, and a hash of all before it.
    [[nodiscard]] std::string Bytes(u64 stamp) const {
        std::string out;
        Append(out, Header{.run = run, .bursts = static_cast<u32>(bursts.size()), .stamp = stamp});
        for (const Burst& burst : bursts) {
            Append(out, burst.run);
            Append(out, static_cast<u32>(burst.wants.size()));
            for (const Want& want : burst.wants) {
                Append(out, want);
            }
        }
        Append(out, Common::CityHash64(out.data(), out.size()));
        return out;
    }

    /// Reads such a file as the next run of the game. False, and an empty list, if it is not whole,
    /// not one of ours or of another stamp.
    [[nodiscard]] bool Read(std::istream& in, u64 stamp) {
        Clear();
        constexpr size_t Most = sizeof(Header) + sizeof(u64) +
                                MaxBursts * (2 * sizeof(u32) + MaxWants * sizeof(Want));
        std::string bytes(Most + 1, '\0');
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<size_t>(in.gcount()));
        if (bytes.size() < sizeof(Header) + sizeof(u64) || bytes.size() > Most) {
            return false;
        }
        const size_t end = bytes.size() - sizeof(u64);
        size_t at = end;
        u64 hash{};
        (void)Next(bytes, at, bytes.size(), hash);
        at = 0;
        Header header;
        (void)Next(bytes, at, end, header);
        if (hash != Common::CityHash64(bytes.data(), end) || header.magic != Header{}.magic ||
            header.version != Header{}.version || header.stamp != stamp ||
            header.bursts > MaxBursts) {
            return false;
        }
        std::vector<Burst> read;
        for (u32 i = 0; i < header.bursts; ++i) {
            Burst burst;
            u32 wants{};
            if (!Next(bytes, at, end, burst.run) || !Next(bytes, at, end, wants) ||
                wants > MaxWants) {
                return false;
            }
            for (u32 j = 0; j < wants; ++j) {
                Want want;
                if (!Next(bytes, at, end, want) || want.count == 0 || want.count > MaxCount ||
                    want.view_count > MaxViews ||
                    (j != 0 && !(burst.wants.back().shape < want.shape))) {
                    return false;
                }
                burst.wants.push_back(want);
            }
            if (header.run + 1 - burst.run <= KeepRuns) {
                read.push_back(std::move(burst));
            }
        }
        if (at != end) {
            return false;
        }
        bursts = std::move(read);
        run = header.run + 1;
        return true;
    }

private:
    struct Header {
        u32 magic = 0x50544348; // "HCTP"
        u32 version = 1;
        u32 run{};
        u32 bursts{};
        u64 stamp{};
    };
    static_assert(sizeof(Header) == 24);

    template <class T>
    static void Append(std::string& out, const T& value) {
        out.append(reinterpret_cast<const char*>(&value), sizeof(T));
    }
    template <class T>
    [[nodiscard]] static bool Next(const std::string& bytes, size_t& at, size_t end, T& value) {
        if (end - at < sizeof(T)) {
            return false;
        }
        std::memcpy(&value, bytes.data() + at, sizeof(T));
        at += sizeof(T);
        return true;
    }

    std::vector<Burst> bursts;
    size_t next{}; ///< the burst that is due
    u32 run = 1;
};

/// What was asked for in one frame, of pictures the image pool did not have.
struct Asked {
    u32 images{};      ///< all of them
    u32 targets{};     ///< of them, for a render target
    u32 ready{};       ///< made ahead (count only: at most so many would have been)
    u32 out{};         ///< planned, none ready
    u32 strange{};     ///< of a kind the list does not hold
    u32 wrong{};       ///< asked for with another create info than their key gives: must be 0
    u32 views{};       ///< plain views of these pictures and of those just before them
    u32 views_ready{}; ///< of them, made ahead
    u64 make_ns{};     ///< making those that were not ready

    /// Of a shape that was not planned: not in the list, or no room.
    [[nodiscard]] u32 Unplanned() const noexcept {
        return images - ready - out - strange - wrong;
    }
};

/// The pictures made ahead. Used under the texture cache's mutex; only the file is written on a
/// thread of its own. `Item` owns a picture and its views; with count only, empty ones stand for
/// the pictures that would have been made.
template <typename Item>
class Stock {
public:
    /// This many pictures asked for in one frame open a busy spell...
    static constexpr u32 BusyImages = 8;
    /// ...which is over after this many frames without another such frame.
    static constexpr u64 SpellFrames = 60;
    /// Of one spell; a long load makes more than there is room for.
    static constexpr size_t MaxAsks = 1024;
    static constexpr u32 MaxPictures = 512;
    /// After card memory ran short nothing is made for this many frames.
    static constexpr u64 PauseFrames = 600;

    explicit Stock(u64 limit_) : limit{limit_} {}
    Stock(const Stock&) = delete;
    Stock& operator=(const Stock&) = delete;
    ~Stock() {
        Close();
    }

    /// Follows the file of the game that starts now; the one before is written first.
    void Open(std::filesystem::path path_, u64 stamp_) {
        Close();
        path = std::move(path_);
        stamp = stamp_;
        std::ifstream file{path, std::ios::binary};
        if (!file || !list.Read(file, stamp)) {
            list.Clear();
        }
        from_file = list.Size();
        Plan();
    }

    /// Writes what is new and waits for it.
    void Close() {
        Wait();
        if (dirty && !path.empty()) {
            (void)VideoCommon::TextureLearned::List::WriteFile(path, list.Bytes(stamp));
        }
        dirty = false;
        path.clear();
        asks.clear();
        spell_asks.clear();
        in_spell = false;
    }

    /// Writes what is new on another thread, unless one is still at it.
    void SaveBeside() {
        if (!dirty || path.empty() ||
            (writing.valid() &&
             writing.wait_for(std::chrono::seconds{0}) != std::future_status::ready)) {
            return;
        }
        Wait();
        dirty = false;
        try {
            writing = std::async(std::launch::async, [to = path, bytes = list.Bytes(stamp)] {
                return VideoCommon::TextureLearned::List::WriteFile(to, bytes);
            });
        } catch (const std::system_error&) {
            dirty = true; // no thread to be had: Close writes it
        }
    }

    /// A picture of `shape` is needed. The one ready for it, or nothing. Made has to follow.
    [[nodiscard]] std::optional<Item> Take(const Shape& shape, bool target) {
        asks.push_back(Ask{.shape = shape}); // first: it can throw
        known = true;
        ++asked.images;
        asked.targets += target ? 1 : 0;
        const auto it = shelves.find(shape);
        if (it == shelves.end() || it->second.ready.empty()) {
            asked.out += it != shelves.end() && it->second.keep != 0 ? 1 : 0;
            return std::nullopt;
        }
        std::vector<Ready>& ready = it->second.ready;
        std::optional<Item> item{std::move(ready.back().item)};
        held -= ready.back().bytes;
        ready.pop_back();
        --pictures;
        cursor = 0;
        ++asked.ready;
        ++given;
        return item;
    }

    /// As Take, for a picture the list can't hold.
    void Strange(bool target) noexcept {
        known = false;
        ++asked.images;
        ++asked.strange;
        asked.targets += target ? 1 : 0;
        ++strange;
    }

    /// As Take, for a picture whose create info is not the one its key gives.
    void Mismatch(bool target) noexcept {
        known = false;
        ++asked.images;
        ++asked.wrong;
        asked.targets += target ? 1 : 0;
    }

    /// The picture the last Take was for: its handle, its card memory (0 = not known), and the time
    /// it took to make if it was not ready.
    void Made(VkImage image, u64 bytes, u64 ns) noexcept {
        asked.make_ns += ns;
        if (known) {
            asks.back().image = image;
            asks.back().kib = static_cast<u32>((bytes + 1023) >> 10);
            known = false;
        }
    }

    /// `image` got a plain view. Those of the pictures of this spell are remembered with them.
    void NoteView(VkImage image, const ViewShape& view, bool ready) noexcept {
        Ask* const ask = Find(image);
        if (ask == nullptr) {
            return;
        }
        ++asked.views;
        asked.views_ready += ready ? 1 : 0;
        if (ask->view_count < MaxViews) {
            ask->views[ask->view_count++] = view;
        }
    }

    /// The end of a frame. What was asked for in it, if it was a busy one.
    std::optional<Asked> Tick() {
        ++frame;
        const Asked last = std::exchange(asked, Asked{});
        const bool busy = last.images >= BusyImages;
        if (busy) {
            in_spell = true;
            last_busy = frame;
        }
        if (in_spell) {
            const size_t room = MaxAsks - (std::min)(MaxAsks, spell_asks.size());
            const size_t count = (std::min)(room, asks.size());
            spell_asks.insert(spell_asks.end(), asks.begin(),
                              asks.begin() + static_cast<std::ptrdiff_t>(count));
            if (frame - last_busy >= SpellFrames) {
                EndSpell();
            }
        }
        asks.clear();
        return busy ? std::optional{last} : std::nullopt;
    }

    /// Lets go of one picture that is not planned any more. One a frame, so that no frame destroys
    /// many. False if there was none.
    bool LetGoOne() noexcept {
        if (!surplus || in_spell) {
            return false;
        }
        for (auto it = shelves.begin(); it != shelves.end();) {
            Shelf& shelf = it->second;
            if (shelf.ready.size() > shelf.keep) {
                held -= shelf.ready.back().bytes;
                shelf.ready.pop_back();
                --pictures;
                ++let_go;
                return true;
            }
            it = shelf.keep == 0 ? shelves.erase(it) : std::next(it);
        }
        surplus = false;
        return false;
    }

    /// What to make one picture of now, or nothing. Valid until the next call that changes it.
    [[nodiscard]] const Want* Next() noexcept {
        if (in_spell || frame < paused_until) {
            return nullptr;
        }
        for (; cursor < steps.size(); ++cursor) {
            const Step& step = steps[cursor];
            const auto it = shelves.find(step.want.shape);
            if (it != shelves.end() && it->second.ready.size() >= step.upto) {
                continue;
            }
            return held + step.want.Bytes() <= limit ? &step.want : nullptr;
        }
        return nullptr;
    }

    /// Adds the picture made for what Next gave.
    void Put(const Shape& shape, Item item, u64 bytes) {
        shelves[shape].ready.push_back(Ready{std::move(item), bytes});
        held += bytes;
        most = (std::max)(most, held);
        ++pictures;
    }

    /// No room to make more: what is there stays, and nothing is made for a while.
    void Pause() noexcept {
        paused_until = frame + PauseFrames;
    }

    /// Card memory ran short: every picture goes too.
    void Drop() noexcept {
        for (auto& [shape, shelf] : shelves) {
            shelf.ready.clear();
        }
        held = 0;
        pictures = 0;
        cursor = 0;
        Pause();
    }

    [[nodiscard]] const List& Bursts() const noexcept {
        return list;
    }
    /// Of these, how many the file had.
    [[nodiscard]] size_t FromFile() const noexcept {
        return from_file;
    }
    [[nodiscard]] u64 Limit() const noexcept {
        return limit;
    }
    [[nodiscard]] u64 Bytes() const noexcept {
        return held;
    }
    /// The most Bytes has been.
    [[nodiscard]] u64 MostBytes() const noexcept {
        return most;
    }
    [[nodiscard]] size_t Pictures() const noexcept {
        return pictures;
    }
    /// Pictures there are to be before the next burst.
    [[nodiscard]] u32 Planned() const noexcept {
        return planned;
    }
    [[nodiscard]] u64 Given() const noexcept {
        return given;
    }
    [[nodiscard]] u64 LetGo() const noexcept {
        return let_go;
    }
    /// Pictures the list can't hold.
    [[nodiscard]] u64 StrangeOnes() const noexcept {
        return strange;
    }

private:
    struct Ask {
        Shape shape;
        VkImage image{};
        u32 kib{};
        u32 view_count{};
        std::array<ViewShape, MaxViews> views{};
    };
    struct Ready {
        Item item;
        u64 bytes;
    };
    struct Shelf {
        std::vector<Ready> ready; ///< only ever shortened from the end: no Item is assigned to
        u32 keep{};               ///< how many are planned
    };
    struct Step {
        Want want;
        u32 upto; ///< so many of its shape are ready when it is done
    };

    /// The newest picture with this handle: the driver gives out those of destroyed ones again.
    [[nodiscard]] Ask* Find(VkImage image) noexcept {
        for (std::vector<Ask>* const of : {&asks, &spell_asks}) {
            const auto it = std::find_if(of->rbegin(), of->rend(),
                                         [image](const Ask& ask) { return ask.image == image; });
            if (it != of->rend()) {
                return &*it;
            }
        }
        return nullptr;
    }

    void EndSpell() {
        in_spell = false;
        std::map<Shape, Want> wants;
        for (const Ask& ask : spell_asks) {
            if (wants.size() >= List::MaxWants && !wants.contains(ask.shape)) {
                continue;
            }
            Want& want = wants[ask.shape];
            want.shape = ask.shape;
            want.count = (std::min)(want.count + 1, List::MaxCount);
            want.kib = (std::max)(want.kib, ask.kib);
            // Two equal views are both needed: a target and a texture each have their own.
            const std::span<const ViewShape> views{ask.views.data(), ask.view_count};
            for (size_t i = 0; i < views.size(); ++i) {
                // Not ranges::count: MSVC's library has none for a type of this size.
                const auto same = [&views, i](const ViewShape& view) { return view == views[i]; };
                const auto needed = std::ranges::count_if(views.first(i + 1), same);
                if (want.view_count < MaxViews &&
                    std::ranges::count_if(want.Views(), same) < needed) {
                    want.views[want.view_count++] = views[i];
                }
            }
        }
        spell_asks.clear();
        if (wants.empty()) {
            return;
        }
        Burst burst;
        for (const auto& [shape, want] : wants) {
            burst.wants.push_back(want);
        }
        list.Add(std::move(burst));
        dirty = true;
        Plan();
    }

    /// What is to be ready: the pictures of the next burst, the small ones first, as more of them
    /// find room, then those of the one after it, until the limit.
    void Plan() {
        for (auto& [shape, shelf] : shelves) {
            shelf.keep = 0;
        }
        steps.clear();
        cursor = 0;
        planned = 0;
        surplus = true;
        u64 bytes = 0;
        bool whole = true;
        for (const Burst& burst : list.Ahead()) {
            std::vector<Want> wants = burst.wants;
            std::ranges::stable_sort(wants, {}, &Want::kib);
            for (const Want& want : wants) {
                if (want.kib == 0) {
                    continue;
                }
                const u32 fits = static_cast<u32>((std::min)(
                    {u64{want.count}, (limit - bytes) / want.Bytes(), u64{MaxPictures - planned}}));
                whole = whole && fits == want.count;
                if (fits == 0) {
                    continue;
                }
                Shelf& shelf = shelves[want.shape];
                shelf.keep += fits;
                planned += fits;
                bytes += fits * want.Bytes();
                steps.push_back(Step{.want = want, .upto = shelf.keep});
            }
            if (!whole) {
                break;
            }
        }
    }

    void Wait() {
        if (writing.valid()) {
            (void)writing.get();
        }
    }

    u64 limit;
    List list;
    std::map<Shape, Shelf> shelves;
    std::vector<Step> steps; ///< in the order they are made
    size_t cursor{};         ///< those before it are done
    std::vector<Ask> asks;   ///< of this frame
    std::vector<Ask> spell_asks;
    Asked asked{};
    std::filesystem::path path;
    std::future<bool> writing;
    u64 stamp{};
    size_t from_file{};
    u64 frame{};
    u64 last_busy{};
    u64 paused_until{};
    u64 held{};
    u64 most{};
    size_t pictures{};
    u32 planned{};
    u64 given{};
    u64 let_go{};
    u64 strange{};
    bool known{}; ///< the last picture asked for is asks.back()
    bool in_spell{};
    bool surplus{};
    bool dirty{};
};

} // namespace Vulkan::TargetLearn
