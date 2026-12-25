// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <istream>
#include <ostream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "video_core/texture_cache/image_info.h"

/// HEADCHI_TEXTURE_LEARN=<MiB> (boot, default 0 = off, at most 4096, 1024 is suggested; -1 only
/// learns and counts). Textures the draws used for the first time in one burst, as in the first turn
/// towards the houses, are remembered in a small file for each game. The next time such a texture
/// stands in the game's texture table it is made a little at a time before a draw asks for it, by
/// the code of HEADCHI_TEXTURE_AHEAD (texture_ahead.h). That switch makes every texture of the table
/// and holds several GiB for the few a turn uses; this one makes those the turn used before, and
/// holds at most <MiB> of them until their first use. Does nothing while HEADCHI_TEXTURE_AHEAD is
/// set.
///
/// The table may hold more textures of the list than <MiB> has room for. So the list also knows in
/// which turn of the run a texture was used first, and those of the next turn are made first, the
/// small ones before the large, as more of them find room. What a turn that is over did not use
/// goes first when there is no room.
///
/// The list only chooses. What is made is read from the game's memory as for a draw, so a wrong or
/// old entry costs memory for a while and never changes the picture.
namespace VideoCommon::TextureLearned {

/// So many first uses in one frame are a burst. One texture takes about 0.1 ms.
inline constexpr size_t BurstTextures = 8;
/// Bursts at most this many frames apart belong to one turn.
inline constexpr u64 TurnFrames = 120;
/// A texture no burst had in this many runs of the game is forgotten.
inline constexpr u32 KeepRuns = 64;
inline constexpr size_t MaxEntries = 32768;

/// Bytes looked at to know a texture again: four pieces, spread over it.
inline constexpr u32 SampleBytes = 256;
inline constexpr u32 Samples = 4;
using SampleData = std::array<u8, size_t{SampleBytes} * Samples>;

struct Piece {
    u32 offset{};
    u32 size{};
};
/// Piece `index` of a texture of `size` bytes; never past its end.
[[nodiscard]] constexpr Piece PieceOf(u32 size, u32 index) noexcept {
    if (size <= SampleBytes) {
        return {.offset = 0, .size = index == 0 ? size : 0};
    }
    return {.offset = static_cast<u32>(u64{size - SampleBytes} * index / Samples) & ~63U,
            .size = SampleBytes};
}

/// The name a texture has in the list: its shape and some of its bytes, not where it lies, which
/// differs from run to run. Never 0.
[[nodiscard]] inline u64 MarkOf(const ImageInfo& info, const SampleData& bytes) noexcept {
    const std::array<u64, 5> shape{
        static_cast<u64>(info.format) | static_cast<u64>(info.type) << 32,
        static_cast<u64>(info.size.width) | static_cast<u64>(info.size.height) << 32,
        static_cast<u64>(info.resources.levels) | static_cast<u64>(info.resources.layers) << 32,
        static_cast<u64>(info.block.height) | static_cast<u64>(info.tile_width_spacing) << 32,
        Common::CityHash64(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
    };
    const u64 mark =
        Common::CityHash64(reinterpret_cast<const char*>(shape.data()), sizeof(shape));
    return mark != 0 ? mark : 1;
}

/// The list. Everything but the writing of a file happens under the texture cache's mutex.
class List {
public:
    List() = default;
    List(const List&) = delete;
    List& operator=(const List&) = delete;
    ~List() {
        Close();
    }

    /// Follows the file of the game that starts now; the one before is written first.
    void Open(std::filesystem::path path_) {
        Close();
        path = std::move(path_);
        std::ifstream file{path, std::ios::binary};
        if (!file || !Read(file)) {
            entries.clear();
            run = 1;
        }
        from_file = entries.size();
    }

    /// Writes what is new and waits for it.
    void Close() {
        Wait();
        if (dirty && !path.empty()) {
            (void)WriteFile(path, Bytes());
        }
        dirty = false;
        path.clear();
        burst.clear();
        turn = 0;
        reached = 0;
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
            writing = std::async(std::launch::async, [to = path, bytes = Bytes()] {
                return WriteFile(to, bytes);
            });
        } catch (const std::system_error&) {
            dirty = true; // no thread to be had: Close writes it
        }
    }

    /// A draw used this texture for the first time.
    void Note(u64 mark) {
        if (mark != 0) {
            burst.push_back(mark);
        }
    }

    /// Frame `frame` is over. Returns how many of its textures the list did not know.
    size_t EndFrame(u64 frame) {
        size_t added = 0;
        if (burst.size() >= BurstTextures) {
            if (turn == 0 || frame - last_burst > TurnFrames) {
                ++turn;
            }
            last_burst = frame;
            std::unordered_map<u32, u32> turns; // of the last run, and how many of each are here
            u32 most = 0;
            for (const u64 mark : burst) {
                const auto it = entries.find(mark);
                if (it != entries.end()) {
                    if (it->second.run != run) { // only the first use in a run counts
                        if (const u32 same = ++turns[it->second.turn]; same > most) {
                            most = same;
                            reached = it->second.turn;
                        }
                        it->second = Last{.run = run, .turn = turn};
                        dirty = true;
                    }
                } else if (entries.size() < MaxEntries) {
                    entries.emplace(mark, Last{.run = run, .turn = turn});
                    dirty = true;
                    ++added;
                }
            }
        }
        burst.clear();
        return added;
    }

    [[nodiscard]] bool Knows(u64 mark) const {
        return entries.contains(mark);
    }
    /// The turn that used it first in the last run that had it, from 1 on; 0 = not in the list.
    [[nodiscard]] u32 TurnOf(u64 mark) const {
        const auto it = entries.find(mark);
        return it != entries.end() ? it->second.turn : 0;
    }
    /// The turn of the last run that this one is at, going by its last burst; 0 = before the first.
    [[nodiscard]] u32 Reached() const noexcept {
        return reached;
    }
    [[nodiscard]] size_t Size() const noexcept {
        return entries.size();
    }
    [[nodiscard]] size_t FromFile() const noexcept {
        return from_file;
    }
    [[nodiscard]] u32 Run() const noexcept {
        return run;
    }

    /// Everything as the file holds it: a header, the entries, and a hash of all before it.
    [[nodiscard]] std::string Bytes() const {
        std::string out;
        out.reserve(sizeof(Header) + entries.size() * sizeof(Entry) + sizeof(u64));
        Append(out, Header{.run = run, .count = static_cast<u32>(entries.size())});
        for (const auto& [mark, last] : entries) {
            Append(out, Entry{.mark = mark, .run = last.run, .turn = last.turn});
        }
        Append(out, Common::CityHash64(out.data(), out.size()));
        return out;
    }

    /// Reads such a file as the next run of the game. False, and nothing usable left, if it is not
    /// whole or not one of ours.
    [[nodiscard]] bool Read(std::istream& in) {
        entries.clear();
        constexpr size_t Most = sizeof(Header) + MaxEntries * sizeof(Entry) + sizeof(u64);
        std::string bytes(Most + 1, '\0');
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<size_t>(in.gcount()));
        if (bytes.size() < sizeof(Header) + sizeof(u64) || bytes.size() > Most) {
            return false;
        }
        const Header header = At<Header>(bytes, 0);
        const size_t end = sizeof(Header) + size_t{header.count} * sizeof(Entry);
        if (header.magic != Header{}.magic || header.version != Header{}.version ||
            header.count > MaxEntries || bytes.size() != end + sizeof(u64) ||
            At<u64>(bytes, end) != Common::CityHash64(bytes.data(), end)) {
            return false;
        }
        run = header.run + 1;
        for (size_t i = 0; i < header.count; ++i) {
            const Entry entry = At<Entry>(bytes, sizeof(Header) + i * sizeof(Entry));
            if (entry.mark != 0 && entry.turn != 0 && run - entry.run <= KeepRuns) {
                entries.emplace(entry.mark, Last{.run = entry.run, .turn = entry.turn});
            }
        }
        return true;
    }

    /// To a file beside it first, so that a crash never leaves half a list.
    static bool WriteFile(const std::filesystem::path& to, const std::string& bytes) {
        std::error_code ec;
        std::filesystem::create_directories(to.parent_path(), ec);
        std::filesystem::path beside = to;
        beside += ".new";
        {
            std::ofstream file{beside, std::ios::binary | std::ios::trunc};
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            file.close();
            if (!file) {
                return false;
            }
        }
        std::filesystem::rename(beside, to, ec);
        return !ec;
    }

private:
    struct Header {
        u32 magic = 0x4C544348; // "HCTL"
        u32 version = 2; // 1 had no turns
        u32 run{};
        u32 count{};
    };
    struct Entry {
        u64 mark{};
        u32 run{};  ///< the last run a burst had it
        u32 turn{}; ///< and which turn of that run
    };
    struct Last {
        u32 run{};
        u32 turn{};
    };
    static_assert(sizeof(Header) == 16 && sizeof(Entry) == 16);

    template <class T>
    static void Append(std::string& out, const T& value) {
        out.append(reinterpret_cast<const char*>(&value), sizeof(T));
    }
    template <class T>
    [[nodiscard]] static T At(const std::string& bytes, size_t offset) {
        T value;
        std::memcpy(&value, bytes.data() + offset, sizeof(T));
        return value;
    }

    void Wait() {
        if (writing.valid()) {
            (void)writing.get();
        }
    }

    std::unordered_map<u64, Last> entries; ///< by mark
    std::vector<u64> burst;                ///< first uses of this frame
    std::filesystem::path path;
    std::future<bool> writing;
    size_t from_file{};
    u64 last_burst{}; ///< its frame
    u32 turn{};       ///< of this run so far
    u32 reached{};
    u32 run = 1;
    bool dirty{};
};

/// Since the last report.
struct Counts {
    u32 looked{};      ///< table entries compared with the list
    u32 strange{};     ///< of these: not in it
    u32 made_known{};  ///< the list had it, and still a draw made it
    u64 made_known_ns{};
    u32 made_strange{}; ///< a draw made one the list did not have
    u64 made_strange_ns{};
    u32 added{};
    u32 gave_way{}; ///< made, and to be let go for one that is needed sooner
    u64 mark_ns{};  ///< reading and hashing the pieces
};

} // namespace VideoCommon::TextureLearned
