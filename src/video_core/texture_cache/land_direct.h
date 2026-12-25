// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/unique_function.h"
#include "video_core/textures/decoders.h"

/// HEADCHI_LAND_DIRECT (boot, default 0 = off; needs HEADCHI_LAND_PARALLEL): a large old image
/// that is written back to the game's memory at the frame end is not read out of that memory
/// first, and the workers that convert its pieces also store them.
///
/// Without it, memory that is not one host range is copied out whole, converted over and copied
/// back whole, both copies on the calling thread. The image fills every byte of its whole rows of
/// blocks, so only a last row of blocks it fills in part needs the old bytes.
/// Moment and order stay: the image is in the game's memory when the call returns.
/// 1 = on, 2 = on and every image is compared with what the usual way makes of the same bytes.
namespace VideoCommon::LandDirect {

/// As LandParallel: smaller ones take well under a millisecond.
inline constexpr size_t MinBytes = 2 * 1024 * 1024;
inline constexpr size_t PieceBytes = 1024 * 1024;
inline constexpr size_t PageBytes = 4096;

[[nodiscard]] inline int ParseMode(const char* value) noexcept {
    const long mode = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return mode == 1 || mode == 2 ? static_cast<int>(mode) : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ParseMode(std::getenv("HEADCHI_LAND_DIRECT"));
    return mode;
}

/// Since the last report, under the texture cache's mutex. Every large image is in one of
/// `written`, `in_place`, `shape`, `no_memory`, `twice` and `failed`.
struct Counts {
    u64 written{};     ///< this way
    u64 helped{};      ///< of `written`: a worker stored at least one piece
    u64 left_pages{};  ///< of `written`: pages stored by the caller in the usual way
    u64 in_place{};    ///< usual way: one host range, nothing is copied there
    u64 shape{};       ///< usual way: rows with bytes that are not the image's, or 3D
    u64 no_memory{};   ///< usual way: a page without memory
    u64 twice{};       ///< usual way: two pages are the same memory
    u64 failed{};      ///< usual way: no memory for the lists
    u64 compared{};    ///< HEADCHI_LAND_DIRECT=2
    u64 different{};   ///< must be 0
    u32 named{};       ///< images named in the log this session (not reset)
};
inline Counts g_counts;

/// Work cut into pieces that several threads take one by one. After Finish, or the destructor,
/// no other thread is inside a piece or will begin one.
class Crew {
public:
    Crew() = default;
    ~Crew() {
        if (state) {
            const u32 begun = state->next.exchange(state->pieces, std::memory_order_acq_rel);
            state->WaitFor((std::min)(begun, state->pieces));
        }
    }
    Crew(const Crew&) = delete;
    Crew& operator=(const Crew&) = delete;

    /// `work(piece)` must not throw. `try_queue` hands a task to an idle worker or returns false.
    /// May throw before any worker has the work; afterwards a failure only means fewer workers.
    template <typename TryQueue>
    void Start(u32 pieces, u32 helpers, std::function<void(u32)> work, TryQueue&& try_queue) {
        state = std::make_shared<State>();
        state->pieces = pieces;
        state->work = std::move(work);
        try {
            for (u32 i = 0; i < helpers; ++i) {
                if (!try_queue(Common::UniqueFunction<void>{[task = state] { task->Run(); }})) {
                    break;
                }
            }
        } catch (const std::exception&) {
            // No memory for a task or no pool. Finish does what nobody else does.
        }
    }

    /// Does what nobody has begun and waits for the rest. Returns the pieces done here.
    u32 Finish() noexcept {
        const u32 own = state->Run();
        state->WaitFor(state->pieces);
        state.reset();
        return own;
    }

private:
    struct State {
        u32 pieces{};
        std::function<void(u32)> work;
        std::atomic<u32> next{};
        std::atomic<u32> done{};

        u32 Run() noexcept {
            u32 own = 0;
            for (u32 piece = next.fetch_add(1, std::memory_order_acq_rel); piece < pieces;
                 piece = next.fetch_add(1, std::memory_order_acq_rel)) {
                work(piece);
                ++own;
                done.fetch_add(1, std::memory_order_release);
                done.notify_all();
            }
            return own;
        }

        void WaitFor(u32 count) noexcept {
            for (u32 now = done.load(std::memory_order_acquire); now < count;
                 now = done.load(std::memory_order_acquire)) {
                done.wait(now, std::memory_order_acquire);
            }
        }
    };
    /// Shared with the workers: one that begins late finds no piece and touches nothing else.
    std::shared_ptr<State> state;
};

/// One 2D level in the game's layout, in rows of blocks ("bands").
struct Layout {
    u32 bytes_per_block;
    u32 width;
    u32 height;
    u32 block_height;
    bool native_tiling;
    size_t pitch;      ///< bytes of a row of the image
    u32 band_rows;     ///< rows of the image in a band
    size_t band_bytes; ///< bytes of a band
    u32 full_bands;    ///< bands the image fills to the last byte
    u32 bands_per_piece;

    [[nodiscard]] size_t FullBytes() const noexcept {
        return full_bands * band_bytes;
    }
    [[nodiscard]] u32 TailRows() const noexcept {
        return height - full_bands * band_rows;
    }
    [[nodiscard]] size_t GuestBytes() const noexcept {
        return FullBytes() + (TailRows() != 0 ? band_bytes : 0);
    }
    [[nodiscard]] u32 Pieces() const noexcept {
        return Common::DivCeil(full_bands, bands_per_piece);
    }
    [[nodiscard]] size_t PieceOffset(u32 piece) const noexcept {
        return size_t{piece} * bands_per_piece * band_bytes;
    }
    [[nodiscard]] size_t PieceSize(u32 piece) const noexcept {
        return (std::min)(FullBytes() - PieceOffset(piece), bands_per_piece * band_bytes);
    }

    /// `output`: PieceSize(piece) bytes, all of them written.
    void ConvertPiece(u32 piece, std::span<u8> output, std::span<const u8> input) const {
        const u32 first = piece * bands_per_piece;
        const u32 rows = (std::min)(full_bands - first, bands_per_piece) * band_rows;
        Convert(output, input.subspan(size_t{first} * band_rows * pitch, rows * pitch), rows);
    }
    /// `output`: the last band, holding the game's bytes.
    void ConvertTail(std::span<u8> output, std::span<const u8> input) const {
        Convert(output, input.subspan(size_t{full_bands} * band_rows * pitch, TailRows() * pitch),
                TailRows());
    }
    /// The usual way: `output` holds the game's bytes of all bands.
    void ConvertAll(std::span<u8> output, std::span<const u8> input) const {
        Convert(output, input.first(height * pitch), height);
    }

private:
    void Convert(std::span<u8> output, std::span<const u8> input, u32 rows) const {
        Tegra::Texture::SwizzleTexture(output, input, bytes_per_block, width, rows, 1,
                                       block_height, 0, 1, native_tiling);
    }
};

/// `guest_bytes` / `input_bytes`: what the level has in the game's memory and in the download.
/// Nothing if a whole band would hold bytes that are not the image's.
[[nodiscard]] inline std::optional<Layout> MakeLayout(u32 bytes_per_block, u32 width, u32 height,
                                                      u32 depth, u32 block_height, u32 block_depth,
                                                      bool native_tiling, size_t guest_bytes,
                                                      size_t input_bytes) noexcept {
    using namespace Tegra::Texture;
    const size_t pitch = size_t{width} * bytes_per_block;
    if (depth != 1 || block_depth != 0 || pitch == 0 || pitch % GOB_SIZE_X != 0 ||
        input_bytes < pitch * height) {
        return std::nullopt;
    }
    const u32 band_rows = GOB_SIZE_Y << block_height;
    const size_t band_bytes = pitch * band_rows;
    const Layout layout{
        .bytes_per_block = bytes_per_block,
        .width = width,
        .height = height,
        .block_height = block_height,
        .native_tiling = native_tiling,
        .pitch = pitch,
        .band_rows = band_rows,
        .band_bytes = band_bytes,
        .full_bands = height / band_rows,
        .bands_per_piece = (std::max)(static_cast<u32>(PieceBytes / band_bytes), 1U),
    };
    if (layout.full_bands == 0 || guest_bytes < layout.GuestBytes()) {
        return std::nullopt;
    }
    return layout;
}

/// The host page behind every page of a range of GPU addresses.
class Pages {
public:
    enum class Found {
        Yes,
        NoMemory,
        Twice, ///< the order of the stores would count
    };

    /// `pointer(address)`: the host memory of a GPU address or null.
    template <typename Pointer>
    [[nodiscard]] Found Find(u64 address, size_t size, Pointer&& pointer) {
        first = address / PageBytes;
        const size_t count = (address + size + PageBytes - 1) / PageBytes - first;
        hosts.resize(count);
        for (size_t i = 0; i < count; ++i) {
            hosts[i] = pointer((first + i) * PageBytes);
            if (hosts[i] == nullptr || reinterpret_cast<uintptr_t>(hosts[i]) % PageBytes != 0) {
                return Found::NoMemory;
            }
        }
        sorted = hosts;
        std::ranges::sort(sorted, std::less<u8*>{});
        if (std::ranges::adjacent_find(sorted) != sorted.end()) {
            return Found::Twice;
        }
        left.assign(count, 0);
        return Found::Yes;
    }

    /// Any thread. Stores `bytes` at `address`, page by page, each looked up again right before.
    /// A page that is elsewhere by now, or where `may_land(address, size)` says that bytes the
    /// game asked for may still arrive, is left to StoreLeft.
    template <typename Pointer, typename MayLand>
    void Store(u64 address, std::span<const u8> bytes, Pointer&& pointer, MayLand&& may_land) {
        for (size_t at = 0; at < bytes.size();) {
            const u64 to = address + at;
            const size_t size = (std::min)(PageBytes - to % PageBytes, bytes.size() - at);
            const size_t index = to / PageBytes - first;
            u8* const host = pointer(to - to % PageBytes);
            if (host != hosts[index] || may_land(to, size)) [[unlikely]] {
                // Two pieces can meet in a page.
                std::atomic_ref<u8>{left[index]}.store(1, std::memory_order_relaxed);
            } else {
                std::memcpy(host + to % PageBytes, bytes.data() + at, size);
            }
            at += size;
        }
    }

    /// After every Store has returned: `store(address, data, size)` for each page left over.
    /// `bytes` is all that was to be stored from `address` on. Returns their number.
    template <typename StoreOne>
    u64 StoreLeft(u64 address, std::span<const u8> bytes, StoreOne&& store) const {
        u64 count = 0;
        for (size_t index = 0; index < left.size(); ++index) {
            if (left[index] == 0) {
                continue;
            }
            const u64 begin = (std::max)((first + index) * PageBytes, address);
            const u64 end = (std::min)((first + index + 1) * PageBytes, address + bytes.size());
            store(begin, bytes.data() + (begin - address), static_cast<size_t>(end - begin));
            ++count;
        }
        return count;
    }

private:
    u64 first{};
    std::vector<u8*> hosts;
    std::vector<u8*> sorted;
    std::vector<u8> left;
};

/// Writes the image to [address, address + layout.GuestBytes()) with up to `helpers` workers.
/// `scratch` has GuestBytes() bytes. `pages` found that range. On this thread only:
///   read(address, data, size), store(address, data, size): the usual way for a part of it.
/// Returns whether a worker stored a piece. Throws only before anything is written.
template <typename Pointer, typename MayLand, typename ReadOne, typename StoreOne,
          typename TryQueue>
bool Write(const Layout& layout, u64 address, std::span<const u8> input, std::span<u8> scratch,
           Pages& pages, u32 helpers, Counts& counts, Pointer&& pointer, MayLand&& may_land,
           ReadOne&& read, StoreOne&& store, TryQueue&& try_queue) {
    const std::span<u8> whole = scratch.first(layout.FullBytes());
    const u32 pieces = layout.Pieces();
    Crew crew;
    crew.Start(
        pieces, (std::min)(helpers, pieces - 1),
        [&](u32 piece) {
            const size_t offset = layout.PieceOffset(piece);
            const std::span<u8> bytes = whole.subspan(offset, layout.PieceSize(piece));
            layout.ConvertPiece(piece, bytes, input);
            pages.Store(address + offset, bytes, pointer, may_land);
        },
        try_queue);
    // Meanwhile the band that keeps some of the game's bytes. The workers write none of its bytes.
    if (layout.TailRows() != 0) {
        const std::span<u8> tail = scratch.subspan(whole.size(), layout.band_bytes);
        read(address + whole.size(), tail.data(), tail.size());
        layout.ConvertTail(tail, input);
        store(address + whole.size(), tail.data(), tail.size());
    }
    const bool helped = crew.Finish() < pieces;
    counts.left_pages += pages.StoreLeft(address, whole, store);
    return helped;
}

} // namespace VideoCommon::LandDirect
