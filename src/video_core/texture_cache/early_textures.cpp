// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HEADCHI_EARLY_TEXTURES
#include "common/headchi_early_capture.h"
#endif
#include "video_core/texture_cache/early_textures.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/cityhash.h"
#include "common/logging.h"
#include "common/thread.h"
#include "core/core.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/texture_cache/format_lookup_table.h"
#include "video_core/texture_cache/util.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace Core {
extern std::atomic<u64> g_early_present_ready;
}

namespace {

// Neither a texture-cache lock nor the page-table lock stops stores by the guest CPU.
// Copy through the OS from our own mapped memory. Never follow an unstable descriptor,
// never dereference concurrently-written guest data in C++, and never flush on a probe.
bool Snapshot(const void* p, std::span<u8> output) {
    SIZE_T done{};
    return p && ReadProcessMemory(GetCurrentProcess(), p, output.data(), output.size(), &done) &&
           done == output.size();
}

constexpr size_t Page = 4096;
constexpr size_t Chunk = 16 * Page;
constexpr size_t MaxSample = 16 * 1024 * 1024;

} // namespace

bool Tegra::MemoryManager::Reader::Copy(GPUVAddr address, std::span<u8> destination,
                                        DAddr& first, u64& serial) {
    std::unique_lock lifetime{gate, std::try_to_lock};
    if (!lifetime || !owner || destination.empty() || destination.size() > Chunk ||
        address >= owner->address_space_size ||
        destination.size() > owner->address_space_size - address ||
        owner->OverlapsNativeSyncpointShim(address, destination.size())) {
        return false;
    }
    std::shared_lock map{owner->page_table_lock, std::try_to_lock};
    if (!map) {
        return false;
    }
    auto device = owner->memory.TryObserveMappings();
    if (!device) {
        return false;
    }
    serial = owner->HostPointerSerial();
    size_t offset{};
    while (offset < destination.size()) {
        const auto translated = owner->GpuToCpuAddress(address + offset);
        if (!translated || (offset && *translated != first + offset)) {
            return false;
        }
        first = *translated - offset;
        const auto remaining = Page - static_cast<size_t>(*translated % Page);
        const auto count = (std::min)(destination.size() - offset, remaining);
        if (!Snapshot(owner->memory.GetPointer<u8>(*translated), destination.subspan(offset, count))) {
            return false;
        }
        offset += count;
    }
    return true;
}

namespace VideoCommon::Early {
namespace {

using Reader = Tegra::MemoryManager::Reader;
using Key = std::pair<u64, GPUVAddr>; // address space + actual 32-byte slot, shared by both engines
constexpr u32 PerPage = Page / sizeof(TICEntry);

struct TableState {
    std::shared_ptr<Reader> reader;
    Key key{};
    u32 limit{};
    u32 next{};
    bool native{};
    u64 passes{};
};

struct Slot {
    TICEntry tic{};
    Observation observation;
    GPUVAddr gpu{};
};

struct Event {
    char kind{};
    u64 when{};
    u64 a{};
    u64 b{};
    u64 c{};
    u64 d{};
    u64 e{};
    TICEntry tic{};
    std::shared_ptr<Reader> reader{};
    Lease lease{};
};

u128 Digest(std::span<const u8> bytes) {
    return Common::CityHash128(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

// Table capacity includes unused space and unrelated bytes. Do not pass arbitrary headers
// to ImageInfo (asserts, logs and a mutable 3D debug list). Construct only its layout fields,
// with bounded shifts, valid formats, 1x sampling and overflow checks before sizing layers.
std::optional<ImageInfo> Layout(const TICEntry& raw, bool native) {
    using Type = Tegra::Texture::TextureType;
    const auto t = TextureViewHeader(raw, native);
    if (!t.Address() || t.Address() >= (1ULL << 40) ||
        (!t.IsBlockLinear() && !t.IsPitchLinear()) ||
        t.msaa_mode.Value() != Tegra::Texture::MsaaMode::Msaa1x1 ||
        t.Width() > 16384 || t.Height() > 16384 ||
        (t.IsBlockLinear() && (t.block_width.Value() || t.block_height.Value() > 5 ||
                                t.block_depth.Value() > 5 || t.tile_width_spacing.Value() > 3))) {
        return std::nullopt;
    }
    ImageInfo info;
    info.format = TryEarlyFormat(t);
    if (info.format == PixelFormat::Invalid ||
        !std::has_single_bit(VideoCore::Surface::BytesPerBlock(info.format))) {
        return std::nullopt;
    }
    info.native_tiling = native;
    info.size = {t.Width(), t.Height(), 1};
    info.resources.levels = static_cast<s32>(t.max_mip_level.Value() + 1);
    u32 layers = t.BaseLayer() + t.Depth();
    info.type = ImageType::e2D;
    switch (t.texture_type.Value()) {
    case Type::Texture1D:
    case Type::Texture1DArray:
        info.type = ImageType::e1D;
        info.size.height = 1;
        break;
    case Type::Texture2D:
    case Type::Texture2DArray:
        break;
    case Type::Texture2DNoMipmap:
        if (t.Depth() != 1) return std::nullopt;
        break;
    case Type::TextureCubemap:
    case Type::TextureCubeArray:
        layers = t.BaseLayer() + 6 * t.Depth();
        break;
    case Type::Texture3D:
        if (t.BaseLayer()) return std::nullopt;
        info.type = ImageType::e3D;
        info.size.depth = t.Depth();
        layers = 1;
        break;
    default:
        return std::nullopt;
    }
    info.resources.layers = static_cast<s32>(layers);
    if (t.IsPitchLinear()) {
        if (info.type != ImageType::e2D || layers != 1 || !t.Pitch() ||
            u64{t.Pitch()} * t.Height() > UINT32_MAX) {
            return std::nullopt;
        }
        info.type = ImageType::Linear;
        info.pitch = t.Pitch();
    } else {
        info.block = {0, t.block_height.Value(), t.block_depth.Value()};
        info.tile_width_spacing = t.tile_width_spacing.Value();
        // Reject implausible layouts before using the production 32-bit size calculator.
        const u64 width = u64{info.size.width} * VideoCore::Surface::BytesPerBlock(info.format);
        const u64 padded = (width + (64ULL << info.tile_width_spacing)) *
                           (info.size.height + (8ULL << info.block.height)) *
                           (info.size.depth + (1ULL << info.block.depth) - 1);
        if (padded > (1ULL << 30)) {
            return std::nullopt;
        }
        info.layer_stride = CalculateLayerStride(info);
        if (!info.layer_stride || u64{info.layer_stride} * layers > UINT32_MAX) {
            return std::nullopt;
        }
    }
    return info;
}

} // namespace

struct Probe::Impl {
    // All producers run under the texture cache mutex. No scanner takes that mutex.
    // Its private ring is allocated before starting the thread. On loss the entire verdict
    // is invalid. In particular we cannot drop a removal and then claim an overlap.
    static constexpr size_t Capacity = 65536;
    std::vector<Event> events = std::vector<Event>(Capacity);
    alignas(64) std::atomic<u64> write{};
    alignas(64) std::atomic<u64> read{};
    std::atomic<u64> lost{};
    std::array<std::tuple<u64, u64, u64, u32>, 2> last_table{};
    std::map<u64, TableState> tables;
    std::map<Key, Slot> entries;
    std::unordered_map<u64, UploadDigest> pending_uploads;
    std::vector<Life> history;
    std::unordered_map<u64, std::vector<size_t>> live;
    std::vector<u8> raw;
    std::vector<u8> linear;
    std::array<u8, Chunk> check{};
    u64 sequence{};
    u64 next_version{};
    u64 last_present = Core::g_early_present_ready.load(std::memory_order_acquire);
    u64 sampled{};
    u64 rejected{};
    u64 failed{};
    u64 unstable{};
    u64 compared{};
    u64 borrowed{};
    u64 expired{};
    u64 unreadable{};
    u64 table_pages{};
    u64 table_misses{};
    u64 bytes_read{};
    u64 last_report{};
    u64 next_table{};
    size_t pages_left{};
    size_t bytes_left{};
    Slot last_visit{};
    Key last_key{};
    u64 at{};
    bool first{};
    u64 make{};
    u64 made_gpu{};
    u64 made_device{};
    u64 made_bytes{};
    u64 conflicts{};
    u64 interval{};
    u64 unsafe{};
    int equal{};
    int layout{};
    std::jthread worker;

    Impl() : worker{[this](std::stop_token stop) {
        try {
            Run(stop);
        } catch (...) {
            LOG_ERROR(HW_GPU, "ET1 FAILED worker");
        }
    }} {}

    void Push(Event event) {
        const u64 i = write.load(std::memory_order_relaxed);
        if (i - read.load(std::memory_order_acquire) >= Capacity) {
            ++lost;
            return;
        }
        events[i % Capacity] = std::move(event);
        write.store(i + 1, std::memory_order_release);
    }

    template <class... Args>
    void Log(fmt::format_string<Args...> pattern, Args&&... args) {
        LOG_INFO(HW_GPU, "ET1 {} {}", ++sequence,
                 fmt::format(pattern, std::forward<Args>(args)...));
    }

    void Presents() {
        const auto& times = Core::g_nx2_present_times_ns;
        const u64 end = Core::g_early_present_ready.load(std::memory_order_acquire);
        if (end < last_present || end - last_present >= times.size() - 1) {
            ++lost;
            last_present = end;
            return;
        }
        while (last_present < end) {
            const auto n = ++last_present;
            Log("P {} {}", n, times[n % times.size()].load(std::memory_order_relaxed));
        }
    }

    void Quality(u64 through) {
        Presents();
        Log("Q {} {} {} {} {} {} {} {} {} {} {} {} {} {}", through, lost.load(), table_pages,
            table_misses, sampled, rejected, failed, unstable, compared, borrowed, bytes_read,
            entries.size(), expired, unreadable);
        for (const auto& [binding, table] : tables) {
            Log("T {} {} {} {} {} {} {}", through, binding, table.key.first, table.key.second,
                table.limit, table.next, table.passes);
        }
    }

    // Both guest mappings are pinned for at most one chunk. Reject a remap even between
    // chunks, a short read, different bytes on the two reads, or a changed slot at the end.
    bool Capture(const TableState& table, Key key, Slot& slot, const ImageInfo& info,
                 u64 serial) {
        auto& o = slot.observation;
        auto& reader = *table.reader;
        raw.resize(o.bytes);
        for (size_t offset = 0; offset < raw.size(); offset += Chunk) {
            const auto n = (std::min)(Chunk, raw.size() - offset);
            auto piece = std::span{raw}.subspan(offset, n);
            DAddr d{}, again{};
            u64 gen{};
            if (!reader.Copy(slot.gpu + offset, piece, d, gen) || gen != serial ||
                (offset && d != o.device + offset) ||
                !reader.Copy(slot.gpu + offset, std::span{check}.first(n), again, gen) ||
                gen != serial || d != again || std::memcmp(piece.data(), check.data(), n)) {
                return false;
            }
            if (!offset) o.device = d;
            bytes_read += n;
        }
        DAddr d{};
        u64 gen{};
        if (!reader.Copy(key.second, std::span{check}.first(sizeof(TICEntry)), d, gen) ||
            gen != serial || d != o.table_backing ||
            std::memcmp(check.data(), &slot.tic, sizeof(TICEntry))) {
            return false;
        }
        o.dirty = Tegra::Nx2MayBeGpuWritten(o.device, o.bytes) ||
                  Tegra::Nx2MayBeGpuWritten(o.table_backing, sizeof(TICEntry));
        o.raw = Digest(raw);
        if (info.type == ImageType::Linear) {
            o.linear = o.raw;
            o.linear_bytes = o.bytes;
        } else if (!VideoCore::Surface::IsPixelFormatASTC(info.format) &&
                   info.type == ImageType::e2D && info.block.depth == 0) {
            // For CPU untile compare exactly the bytes written to staging. The block-linear
            // path reads ONLY the private snapshot. A null worker disables all dispatch.
            const auto n = CalculateUnswizzledSizeBytes(info);
            if (n && n <= o.bytes) {
                linear.resize(n);
                std::unique_lock lifetime{reader.gate, std::try_to_lock};
                if (lifetime && reader.owner && reader.owner->UsesNativeTiling() == table.native) {
                    (void)UnswizzleImage(*reader.owner, slot.gpu, info, raw, linear, nullptr);
                    o.linear = Digest(linear);
                    o.linear_bytes = n;
                }
            }
        }
        o.ready = Probe::Now();
        return true;
    }

    void Retire(const Slot& slot, u64 when) {
        const auto& o = slot.observation;
        pending_uploads.erase(o.serial);
        if (o.seen && !o.used) {
            Log("X {} {}", o.serial, when);
        }
    }

    void CompareLate(const Slot& slot, const UploadDigest& upload) {
        const auto& o = slot.observation;
        const int outcome = o.Match(slot.gpu, upload);
        if (outcome) {
            // Separate record only. A match after use can never change M or earn lead time.
            Log("L {} {} {}", o.serial, o.ready, outcome);
        }
    }

    void ScanPage() {
        auto it = tables.upper_bound(next_table);
        if (it == tables.end()) it = tables.begin();
        next_table = it->first;
        auto& table = it->second;
        const u64 address = table.key.second + table.next * sizeof(TICEntry);
        const u32 count = (std::min)(PerPage, table.limit + 1 - table.next);
        const size_t bytes = count * sizeof(TICEntry);
        std::array<TICEntry, PerPage> batch{};
        auto dest = std::span{reinterpret_cast<u8*>(batch.data()), bytes};
        DAddr d{}, again{};
        u64 gen{}, verify{};
        ++table_pages;
        const bool stable = table.reader->Copy(address, dest, d, gen) &&
                            table.reader->Copy(address, std::span{check}.first(bytes), again, verify) &&
                            d == again && gen == verify;
        const u64 observed = Probe::Now();
        // A visit or rebind queued during the two reads can name the old header.
        // Drain it first, then reread this page. No version has been retired yet.
        if (read.load(std::memory_order_relaxed) != write.load(std::memory_order_acquire)) return;
        if (!stable) {
            ++table_misses;
            for (u32 i = 0; i < count; ++i) {
                const Key key{table.key.first, address + i * sizeof(TICEntry)};
                if (const auto pos = entries.find(key); pos != entries.end()) {
                    pos->second.observation.MissedRead();
                }
            }
            table.next += count;
        } else {
            for (u32 i = 0; i < count; ++i) {
                const size_t offset = i * sizeof(TICEntry);
                const Key key{table.key.first, address + offset};
                const auto& tic = batch[i];
                const auto pos = entries.find(key);
                ++table.next;
                if (std::memcmp(&tic, check.data() + offset, sizeof(tic))) {
                    ++unstable;
                    // Neither read establishes a replacement. Do not forget an earlier
                    // use, or make a new unused entry if the next stable read agrees.
                    if (pos != entries.end()) pos->second.observation.MissedRead();
                    continue;
                }
                if (pos != entries.end()) {
                    const auto action =
                        pos->second.observation.Scan(pos->second.tic == tic, d + offset);
                    if (action == ScanAction::Skip) continue;
                    if (action == ScanAction::Replace) {
                        Retire(pos->second, observed);
                        entries.erase(pos);
                    }
                }
                if (!tic.Address() || tic.IsBuffer()) continue;
                const auto info = Layout(tic, table.native);
                if (!info) {
                    ++rejected;
                    continue;
                }
                const u64 n = CalculateGuestSizeInBytes(*info);
                const u64 prefix = u64{TextureViewHeader(tic, table.native).BaseLayer()} *
                                   info->layer_stride;
                if (!n || prefix >= tic.Address()) {
                    ++rejected;
                    continue;
                }
                auto& slot = entries[key];
                slot.tic = tic;
                slot.gpu = tic.Address() - prefix;
                auto& o = slot.observation;
                const bool initial = o.StartScan(observed, d + offset, n, next_version);
                o.unsupported = n > MaxSample || tic.is_sparse.Value();
                if (o.unsupported || !Capture(table, key, slot, *info, gen)) {
                    ++failed;
                    o.MissedRead();
                }
                if (initial) {
                    ++sampled;
                    Log("S {} {} {} {}", o.serial, o.seen, o.bytes, o.ready && !o.dirty ? 1 : 0);
                }
                // Record the real completion time, never a backdated sample. A use
                // logged before S already owns this version and must not be replayed.
                if (o.ready && (o.used || !initial)) {
                    Log("H {} {}", o.serial, o.ready);
                    if (auto upload = pending_uploads.find(o.serial); upload != pending_uploads.end()) {
                        CompareLate(slot, upload->second);
                        pending_uploads.erase(upload);
                    }
                } else if (o.unsupported) {
                    pending_uploads.erase(o.serial);
                }
                bytes_left -= (std::min<u64>)(bytes_left, n);
                // One sample attempt per step. Read the tail afresh after processing use
                // events. Otherwise a busy table can starve staging observations.
                break;
            }
        }
        if (table.next > table.limit) {
            table.next = 0;
            ++table.passes;
        }
    }

    void Used(const Event& event) {
        at = event.when;
        last_key = {event.a, event.b};
        auto& slot = entries[last_key];
        if (slot.tic != event.tic) {
            // If publication itself was delayed across a scan of a different
            // descriptor, the old lifetime cannot be reconstructed reliably.
            // Reject the trace instead of retiring the newer version before birth.
            if (slot.observation.seen > at) {
                ++lost;
                return;
            }
            Retire(slot, at);
            slot = {};
            slot.tic = event.tic;
        }
        auto& o = slot.observation;
        first = o.FirstUse(at, next_version);
        if (first) {
            Log("U {} {}", o.serial, at);
        }
        last_visit = slot;
    }

    void Made(const Event& event) {
        make = event.a;
        made_gpu = event.b;
        made_device = event.c;
        made_bytes = event.d;
        conflicts = event.e & 15;
        unsafe = event.e >> 4;
        interval = 0;
        equal = 0;
        layout = 0;
        const auto& o = last_visit.observation;
        const u64 start = o.seen ? (std::min)(o.seen, at) : at;
        const Range address{event.c, made_bytes};
        const Range va{event.b, made_bytes};
        // All earlier registrations have arrived in FIFO order. Keep also an owner that
        // disappeared between observation and first use. This check precedes registration.
        for (const auto& life : history) {
            if (life.Conflicts(address, va, last_key.first, start, at)) {
                if (o.seen && o.seen <= at) interval |= life.born <= start ? 1 : 2;
                if (!life.gone || life.gone >= at) interval |= 4;
            }
        }
        if (Tegra::Nx2MayBeGpuWritten(event.c, made_bytes) ||
            (o.ready && o.ready <= at && o.dirty)) {
            unsafe |= 2;
        }
        // Missing evidence is not proof of a different range. A scan which ran while
        // a visit was queued may also have completed after its actual timestamp.
        if (first && o.ready && o.ready <= at &&
            (last_visit.gpu != event.b || !o.Comparable(event.c, made_bytes, at))) {
            unsafe |= 4;
        }
        if (o.gap) unsafe |= 16;
    }

    void Compare(const Event& event) {
        const auto& o = last_visit.observation;
        const auto& lease = event.lease;
        if (event.a != make || layout) return;
        layout = event.b ? 1 : 2;
        if (lease.dedicated) ++borrowed;
        if (!first || (unsafe & 4) || made_bytes > MaxSample) return;
        const auto n = event.c;
        if (!n || n > MaxSample || n > lease.data.size()) return;
        raw.resize(n);
        if (!lease.Valid()) {
            ++expired;
            return;
        }
        const bool copied = Snapshot(lease.data.data(), raw);
        if (!lease.Valid()) {
            ++expired;
            return;
        }
        if (!copied) {
            ++unreadable;
            return;
        }
        const UploadDigest upload{Digest(raw), made_gpu, made_device, made_bytes, n, event.b != 0};
        if (o.ready && o.ready <= at) {
            equal = o.Match(last_visit.gpu, upload);
            if (equal) ++compared;
            return;
        }
        // A scan can finish while the visit or the upload event is queued. Look up
        // only this version. Never attach a delayed comparison to a replacement.
        const auto it = entries.find(last_key);
        if (it == entries.end() || it->second.observation.serial != o.serial) return;
        const auto& actual = it->second;
        if (actual.observation.ready) {
            CompareLate(actual, upload);
        } else if (!actual.observation.unsupported) {
            pending_uploads.insert_or_assign(o.serial, upload);
        }
    }

    void Handle(const Event& event) {
        switch (event.kind) {
        case 'T': {
            auto& table = tables[event.d];
            const auto previous = table.key;
            const u32 old_limit = table.limit;
            if (table.key != Key{event.a, event.b} || table.limit != event.c ||
                table.native != bool(event.e)) {
                table = {event.reader, {event.a, event.b}, static_cast<u32>(event.c), 0,
                         bool(event.e), 0};
            }
            if (!event.b || event.c > 0xfffff || event.b >= (1ULL << 40)) {
                tables.erase(event.d);
            }
            // A slot removed from the last bound range cannot keep earning lead time
            // while it is outside the table. Graphics and compute may name the same pool.
            if (previous.second && (previous != Key{event.a, event.b} || old_limit > event.c)) {
                auto it = entries.lower_bound(previous);
                const auto end = previous.second + (u64{old_limit} + 1) * sizeof(TICEntry);
                while (it != entries.end() && it->first.first == previous.first &&
                       it->first.second < end) {
                    const auto address = it->first.second;
                    const bool bound = std::any_of(tables.begin(), tables.end(), [&](const auto& pair) {
                        const auto& active = pair.second;
                        return active.key.first == previous.first && address >= active.key.second &&
                               address - active.key.second <= u64{active.limit} * sizeof(TICEntry);
                    });
                    if (bound) {
                        ++it;
                    } else {
                        Retire(it->second, event.when);
                        it = entries.erase(it);
                    }
                }
            }
            break;
        }
        case 'U':
            Used(event);
            break;
        case '+':
            live[event.a].push_back(history.size());
            history.push_back({{event.d, event.e}, {event.c, event.e}, event.b, event.when, 0});
            break;
        case '-':
            if (auto it = live.find(event.a); it != live.end()) {
                for (const auto i : it->second) history[i].gone = event.when;
                live.erase(it);
            }
            break;
        case 'M':
            Made(event);
            break;
        case 'H':
            Compare(event);
            break;
        case 'E': {
            const auto& o = last_visit.observation;
            const bool valid = make == event.a;
            Log("M {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {}", event.a, at, last_key.first,
                last_key.second, o.serial, o.seen, o.ready, first ? 1 : 0,
                valid ? made_bytes : 0, valid ? equal : 0, valid ? interval : 0,
                valid ? conflicts : 0, valid ? unsafe : 8, event.b, event.when, o.used,
                valid ? layout : 0);
            make = 0;
            break;
        }
        case 'I':
        case 'R':
        case 'V':
            Log("C {} {} {} {}", event.a, event.kind, event.b, event.when);
            break;
        case 'F':
            pages_left = 32;
            bytes_left = 2 * 1024 * 1024;
            if (event.when - last_report >= 250'000'000) {
                Quality(event.when);
                last_report = event.when;
            }
            break;
        default:
            ++lost;
        }
    }

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("Texture observer");
        Common::SetCurrentThreadToEfficiencyCores();
        Common::SetCurrentThreadIdlePriority();
        Log("B {}", Probe::Now());
        for (;;) {
            const auto i = read.load(std::memory_order_relaxed);
            if (i != write.load(std::memory_order_acquire)) {
                auto event = std::move(events[i % Capacity]);
                read.store(i + 1, std::memory_order_release);
                Handle(event);
            } else if (stop.stop_requested()) {
                Quality(Probe::Now());
                break;
            } else if (entries.size() > (1U << 20) || history.size() > (1U << 20)) {
                LOG_ERROR(HW_GPU, "ET1 FAILED observation capacity");
                break;
            } else if (pages_left && bytes_left && !tables.empty()) {
                --pages_left;
                ScanPage();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds{250});
            }
        }
    }
};

Probe::Probe() : impl{Common::EarlyTextureCapture() ? std::make_unique<Impl>() : nullptr} {}
Probe::~Probe() = default;

u64 Probe::Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void Probe::Table(Tegra::MemoryManager& mm, u64 pool, u32 limit, u64 channel, bool compute) {
    auto& last = impl->last_table[compute ? 1 : 0];
    const auto next = std::tuple{channel, u64{mm.GetID()}, pool, limit};
    if (last == next) return;
    last = next;
    Event event{'T', Now(), mm.GetID(), pool, limit, channel * 2 + compute, mm.UsesNativeTiling()};
    event.reader = mm.early_reader;
    impl->Push(std::move(event));
}

void Probe::Visit(Tegra::MemoryManager& mm, u64 pool, u32 index, const TICEntry& tic) {
    impl->Push({'U', Now(), mm.GetID(), pool + index * sizeof(TICEntry), 0, 0, 0, tic});
}

void Probe::Begin() {
    current = ++serial;
    target = nullptr;
    making = true;
}

bool Probe::Measuring(const ImageBase& image) const {
    return making && (!target || target == &image) && image.guest_size_bytes != 0;
}

void Probe::BeforeInsert(const ImageBase& image, u32 risks, bool stale) {
    target = &image;
    impl->Push({'M', Now(), current, image.gpu_addr, image.cpu_addr, image.guest_size_bytes,
                risks | (stale ? 16U : 0U)});
}

void Probe::End(bool success) {
    if (!making) return;
    impl->Push({'E', Now(), current, success});
    target = nullptr;
    current = 0;
    making = false;
}

void Probe::Register(u32 id, u64 space, u64 gpu, u64 device, u64 bytes) {
    impl->Push({'+', Now(), id, space, gpu, device, bytes});
}

void Probe::Remove(u32 id) {
    impl->Push({'-', Now(), id});
}

void Probe::Tick() {
    impl->Push({'F', Now()});
}

void Probe::Time(char kind, u64 start, u64 finish) {
    impl->Push({kind, finish, current, start});
}

void Probe::Uploaded(const ImageBase& image, Lease lease) {
    if (target != &image) return;
    const bool guest = True(image.flags & ImageFlagBits::AcceleratedUpload) ||
                       image.info.type == ImageType::Linear;
    Event event{'H', Now(), current, guest,
                guest ? image.guest_size_bytes : image.unswizzled_size_bytes};
    event.lease = std::move(lease);
    impl->Push(std::move(event));
}

} // namespace VideoCommon::Early
