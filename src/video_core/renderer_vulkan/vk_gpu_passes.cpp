// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include <fmt/format.h>

#include "common/logging.h"
#include "core/core.h"
#include "video_core/renderer_vulkan/vk_gpu_passes.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/formatter.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {
namespace {

using VideoCore::Surface::PixelFormat;

constexpr u64 Second = 1'000'000'000;
constexpr u32 MaxRows = 512;
constexpr u32 RowsLogged = 48;

/// Recording sites ("file:line"), made once each and kept for the session.
constexpr u32 MaxSiteIds = 4096;
std::mutex g_sites_mutex;
std::deque<std::string> g_site_names;                   // stable addresses
std::unordered_map<u64, u32> g_site_ids;                // (file pointer, line) -> id
std::array<std::atomic<const char*>, MaxSiteIds> g_site_of_id{};
u32 g_site_count{};

u64 SiteKey(const std::source_location& where) noexcept {
    return reinterpret_cast<u64>(where.file_name()) * 31 + where.line();
}

u32 InternSite(const std::source_location& where) {
    const u64 key = SiteKey(where);
    std::scoped_lock lock{g_sites_mutex};
    if (const auto it = g_site_ids.find(key); it != g_site_ids.end()) {
        return it->second;
    }
    if (g_site_count + 1 >= MaxSiteIds) {
        return 0;
    }
    std::string_view file{where.file_name()};
    if (const size_t slash = file.find_last_of("/\\"); slash != std::string_view::npos) {
        file.remove_prefix(slash + 1);
    }
    g_site_names.push_back(fmt::format("{}:{}", file, where.line()));
    const u32 id = ++g_site_count;
    g_site_of_id[id].store(g_site_names.back().c_str(), std::memory_order_release);
    g_site_ids.emplace(key, id);
    return id;
}

u64 NowNs() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

constexpr u32 WideSrc = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |
                        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
constexpr u32 WideDst = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

std::string FormatName(u8 value) {
    return fmt::format("{}", static_cast<PixelFormat>(value));
}

} // Anonymous namespace

bool GpuPasses::Enabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("HEADCHI_GPU_PASSES");
        return value != nullptr && std::atoi(value) == 1;
    }();
    return enabled;
}

GpuPasses::~GpuPasses() {
    // The card may still write stamps of the newest submissions into the pool.
    if (pool && master_semaphore && last_tick != 0) {
        try {
            const u64 tick = (std::min)(last_tick, master_semaphore->QueueSubmittedTick());
            if (tick != 0) {
                master_semaphore->Wait(tick);
            }
        } catch (...) {
            // A lost device writes nothing more.
        }
    }
}

bool GpuPasses::CreatePool(const Device& device_) {
    device = &device_;
    dld = &device_.GetDispatchLoader();
    const auto physical = device_.GetPhysical();
    const u32 bits =
        physical.GetQueueFamilyProperties()[device_.GetGraphicsFamily()].timestampValidBits;
    period_ns = physical.GetProperties().limits.timestampPeriod;
    if (bits == 0 || bits > 64 || period_ns <= 0) {
        LOG_WARNING(Render_Vulkan, "HEADCHI_GPU_PASSES: the graphics queue has no timestamps");
        failed = true;
        return false;
    }
    if (!device_.IsHostQueryResetSupported() || dld->vkResetQueryPool == nullptr ||
        dld->vkCmdWriteTimestamp == nullptr) {
        LOG_WARNING(Render_Vulkan, "HEADCHI_GPU_PASSES: needs host query reset; off");
        failed = true;
        return false;
    }
    mask = bits == 64 ? ~u64{0} : (u64{1} << bits) - 1;
    try {
        pool = device_.GetLogical().CreateQueryPool({
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = Slots,
            .pipelineStatistics = 0,
        });
    } catch (const vk::Exception& error) {
        LOG_WARNING(Render_Vulkan, "HEADCHI_GPU_PASSES: no query pool ({})", error.what());
        failed = true;
        return false;
    }
    device_.GetLogical().ResetQueryPool(*pool, 0, Slots);
    segments = std::make_unique<Segment[]>(Slots);
    pending.resize(MaxPending);
    rows.reserve(MaxRows);
    LOG_INFO(Render_Vulkan,
             "HEADCHI_GPU_PASSES: a card timestamp at every render pass and command group "
             "boundary ({} slots, {} valid bits, {} ns a tick); a \"GPU passes\" block a second",
             Slots, bits, period_ns);
    return true;
}

void GpuPasses::Begin(const Device& device_, vk::CommandBuffer cmdbuf,
                      vk::CommandBuffer upload_cmdbuf, MasterSemaphore& master) {
    active = false;
    if (!Enabled() || failed) {
        return;
    }
    master_semaphore = &master;
    const u64 now = NowNs();
    if (pending_count != 0) {
        Poll(master);
    }
    if (window_start_ns == 0) {
        window_start_ns = now;
    } else if (now - window_start_ns >= Second) {
        Report(now);
    }
    if (!pool && !CreatePool(device_)) {
        return;
    }
    if (stamp_next + MaxPerSubmission - stamp_read > Slots || pending_count == MaxPending) {
        // The card is far behind the stamps: this submission goes untimed.
        ++window_dropped;
        in_present = false;
        return;
    }
    main_cmdbuf = *cmdbuf;
    upload_handle = *upload_cmdbuf;
    current = Submission{.tick = 0, .first = stamp_next, .count = 0};
    open = Segment{};
    uploads = Segment{.kind = Kind::Uploads};
    barriers_waiting = Segment{};
    in_pass = false;
    label_open = nullptr;
    next_program = 0;
    next_program_label = nullptr;
    next_site = nullptr;
    overflowed = false;
    // The submission's start, at the top of the first command buffer that runs (upload_cmdbuf
    // when active, else main_cmdbuf under HEADCHI_SUBMIT_LEAN=1).
    WriteStampAt(upload_handle != VK_NULL_HANDLE ? upload_handle : main_cmdbuf,
                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, Segment{.kind = Kind::Start});
    // The uploads' end: its slot is taken now, so the stamps run in slot order on the card.
    if (upload_handle != VK_NULL_HANDLE) {
        uploads_slot = stamp_next++;
        ++current.count;
    } else {
        uploads_slot = ~u64{0};
    }
    active = true;
}

void GpuPasses::End(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf, u64 tick) {
    vk::t_pass_hook = nullptr;
    if (!active) {
        return;
    }
    active = false;
    if (barriers_waiting.barriers != 0) {
        if (open.kind == Kind::None) {
            open.kind = Kind::Other;
            open.present = in_present;
        }
        Absorb(open, barriers_waiting);
    }
    // The last stamp of the main command buffer (one is always kept free for it): when out of
    // stamps, the rest of the submission is this one segment.
    if (open.kind != Kind::None) {
        if (overflowed) {
            open.kind = Kind::Other;
        }
        segments[stamp_next % Slots] = open;
        dld->vkCmdWriteTimestamp(*cmdbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *pool,
                                 static_cast<u32>(stamp_next % Slots));
        ++stamp_next;
        ++current.count;
    }
    open = Segment{};
    // The uploads' end (bottom of the upload command buffer, after its last barrier).
    if (uploads_slot != ~u64{0} && *upload_cmdbuf != VK_NULL_HANDLE) {
        segments[uploads_slot % Slots] = uploads;
        dld->vkCmdWriteTimestamp(*upload_cmdbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *pool,
                                 static_cast<u32>(uploads_slot % Slots));
    } else if (uploads_slot == ~u64{0} && *upload_cmdbuf != VK_NULL_HANDLE) {
        // HEADCHI_SUBMIT_LEAN: upload_cmdbuf was created on a later chunk after Start went on
        // main_cmdbuf, so its copies ran before Start and are outside this submission's span.
        ++window_late_uploads;
    }
    current.tick = tick;
    last_tick = tick;
    pending[(pending_head + pending_count) % MaxPending] = current;
    ++pending_count;
    if (overflowed) {
        ++window_overflow;
    }
}

bool GpuPasses::WriteStampAt(VkCommandBuffer cmdbuf, VkPipelineStageFlagBits stage,
                             const Segment& segment) {
    // Two stamps stay free for the submission's own end and the uploads' end.
    if (current.count + 2 >= MaxPerSubmission) {
        overflowed = true;
        return false;
    }
    segments[stamp_next % Slots] = segment;
    dld->vkCmdWriteTimestamp(cmdbuf, stage, *pool, static_cast<u32>(stamp_next % Slots));
    ++stamp_next;
    ++current.count;
    return true;
}

void GpuPasses::Absorb(Segment& into, const Segment& from) noexcept {
    into.draws += from.draws;
    into.dispatches += from.dispatches;
    into.groups += from.groups;
    into.barriers += from.barriers;
    into.barrier_items += from.barrier_items;
    into.wide_barriers += from.wide_barriers;
    into.src_stages |= from.src_stages;
    into.dst_stages |= from.dst_stages;
    into.clears += from.clears;
    into.copies += from.copies;
    into.bytes += from.bytes;
    into.texels += from.texels;
}

void GpuPasses::CloseOpen() {
    if (open.kind == Kind::None) {
        return;
    }
    if (!WriteStampAt(main_cmdbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, open)) {
        // Out of stamps: everything up to the submission's end stays in this segment.
        return;
    }
    open = Segment{};
}

void GpuPasses::Open(Kind kind) {
    CloseOpen();
    if (open.kind != Kind::None) {
        return; // out of stamps: keep adding to the segment that is open
    }
    open.kind = kind;
    open.present = in_present;
    if (kind == Kind::Label) {
        open.label = label_open;
    }
    if (kind == Kind::Pass) {
        open.target = next_target;
        next_target = vk::PassTarget{};
    }
    if (kind == Kind::Compute) {
        open.program = next_program;
        open.label = next_program_label;
    }
    if (kind == Kind::Compute || kind == Kind::Transfer) {
        open.site = next_site;
    }
    Absorb(open, barriers_waiting);
    barriers_waiting = Segment{};
}

GpuPasses::Kind GpuPasses::KindOutside(vk::PassEvent event) {
    switch (event) {
    case vk::PassEvent::Dispatch:
        return Kind::Compute;
    case vk::PassEvent::Draw:
        return Kind::Other; // a draw outside a render pass: not expected
    default:
        return Kind::Transfer;
    }
}

void GpuPasses::Count(Segment& segment, vk::PassEvent event, u64 amount, u64 extra) noexcept {
    switch (event) {
    case vk::PassEvent::Draw:
        segment.draws += static_cast<u32>(amount);
        break;
    case vk::PassEvent::Dispatch:
        ++segment.dispatches;
        segment.groups += amount;
        break;
    case vk::PassEvent::Barrier: {
        const u32 src = static_cast<u32>(extra >> 32);
        const u32 dst = static_cast<u32>(extra);
        ++segment.barriers;
        segment.barrier_items += static_cast<u32>(amount);
        segment.wide_barriers += ((src & WideSrc) != 0 || (dst & WideDst) != 0) ? 1 : 0;
        segment.src_stages |= src;
        segment.dst_stages |= dst;
        break;
    }
    case vk::PassEvent::Clear:
        ++segment.clears;
        break;
    case vk::PassEvent::BufferCopy:
    case vk::PassEvent::Fill:
        ++segment.copies;
        segment.bytes += amount;
        break;
    case vk::PassEvent::Upload:
    case vk::PassEvent::Download:
    case vk::PassEvent::ImageCopy:
    case vk::PassEvent::Blit:
        ++segment.copies;
        segment.texels += amount;
        break;
    case vk::PassEvent::BeginRenderPass:
    case vk::PassEvent::EndRenderPass:
        break;
    }
}

void GpuPasses::OnCommand(VkCommandBuffer cmdbuf, vk::PassEvent event, u64 amount,
                          u64 extra) noexcept {
    if (!active) {
        return;
    }
    if (cmdbuf == upload_handle) {
        Count(uploads, event, amount, extra);
        return;
    }
    if (cmdbuf != main_cmdbuf) {
        return; // a command buffer of its own (not part of this submission's order)
    }
    if (event == vk::PassEvent::BeginRenderPass) {
        if (label_open == nullptr) {
            Open(Kind::Pass);
        }
        in_pass = true;
        return;
    }
    if (event == vk::PassEvent::EndRenderPass) {
        in_pass = false;
        if (label_open == nullptr) {
            CloseOpen();
        }
        return;
    }
    if (in_pass || label_open != nullptr) {
        Count(open, event, amount, extra);
        return;
    }
    if (event == vk::PassEvent::Barrier) {
        // The stamp that ends the open segment is written on the next group's first command,
        // after this barrier is in the command buffer: the barrier's time is in the open segment.
        Count(open.kind != Kind::None ? open : barriers_waiting, event, amount, extra);
        return;
    }
    const Kind kind = KindOutside(event);
    const bool same_program =
        (kind != Kind::Compute ||
         (open.program == next_program && open.label == next_program_label)) &&
        ((kind != Kind::Compute && kind != Kind::Transfer) || open.site == next_site);
    if (open.kind != kind || !same_program) {
        Open(kind);
    } else {
        Absorb(open, barriers_waiting);
        barriers_waiting = Segment{};
    }
    Count(open, event, amount, extra);
}

void GpuPasses::OnTarget(const vk::PassTarget& target) noexcept {
    if (active) {
        next_target = target;
    }
}

void GpuPasses::OnProgram(VkPipelineBindPoint point, u64 hash_a, u64 hash_b,
                          const char* label) noexcept {
    if (!active || point != VK_PIPELINE_BIND_POINT_COMPUTE) {
        return;
    }
    (void)hash_b;
    next_program = hash_a;
    next_program_label = label;
}

u32 GpuPasses::SiteId(const std::source_location& where) {
    return InternSite(where);
}

const char* GpuPasses::SiteOfId(u32 id) noexcept {
    return id != 0 && id < MaxSiteIds ? g_site_of_id[id].load(std::memory_order_acquire)
                                      : nullptr;
}

const char* GpuPasses::SiteLabel(const std::source_location& where) {
    // A cache per recording thread: the shared table is locked once per site and thread.
    thread_local std::unordered_map<u64, const char*> cache;
    const u64 key = SiteKey(where);
    if (const auto it = cache.find(key); it != cache.end()) {
        return it->second;
    }
    const char* const name = SiteOfId(InternSite(where));
    cache.emplace(key, name);
    return name;
}

void GpuPasses::OnSite(const char* site) noexcept {
    if (active) {
        next_site = site;
    }
}

void GpuPasses::OnLabel(VkCommandBuffer cmdbuf, const char* label, bool begin) noexcept {
    if (!active) {
        return;
    }
    if (cmdbuf == VK_NULL_HANDLE) {
        // BlitScreen's presentation bracket: its passes are marked, nothing is stamped here.
        if (begin) {
            ++window_frames_recorded;
        }
        in_present = begin;
        return;
    }
    if (cmdbuf != main_cmdbuf || in_pass) {
        return;
    }
    if (begin) {
        label_open = label;
        Open(Kind::Label);
        open.label = label;
    } else if (label_open != nullptr) {
        CloseOpen();
        label_open = nullptr;
    }
}

void GpuPasses::Poll(MasterSemaphore& master) {
    master.Refresh();
    while (pending_count != 0) {
        const Submission& submission = pending[pending_head];
        if (!master.IsFree(submission.tick)) {
            break;
        }
        ReadSubmission(submission);
        // The slots go back to the ring (host reset: no reset command in the submissions).
        const u64 first = submission.first;
        const u32 count = submission.count;
        const u32 first_slot = static_cast<u32>(first % Slots);
        const u32 head = (std::min)(count, Slots - first_slot);
        device->GetLogical().ResetQueryPool(*pool, first_slot, head);
        if (head < count) {
            device->GetLogical().ResetQueryPool(*pool, 0, count - head);
        }
        stamp_read = first + count;
        pending_head = (pending_head + 1) % MaxPending;
        --pending_count;
    }
}

void GpuPasses::ReadSubmission(const Submission& submission) {
    using Result = ReadResult;
    std::vector<Result>& results = read_buffer;
    results.assign(submission.count, Result{});
    const u32 first_slot = static_cast<u32>(submission.first % Slots);
    const u32 head = (std::min)(submission.count, Slots - first_slot);
    const auto read = [&](u32 slot, u32 count, Result* out) {
        if (count == 0) {
            return true;
        }
        const VkResult result = device->GetLogical().GetQueryResults(
            *pool, slot, count, count * sizeof(Result), out, sizeof(Result),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        return result == VK_SUCCESS || result == VK_NOT_READY;
    };
    if (!read(first_slot, head, results.data()) ||
        !read(0, submission.count - head, results.data() + head)) {
        ++window_unread;
        return;
    }
    // Stamps in slot order are the card's order: the start, the uploads' end, then the main
    // command buffer's boundaries.
    if (results[0].available == 0) {
        ++window_unread;
        return;
    }
    const u64 start = results[0].value & mask;
    u64 previous = start;
    u64 last = start;
    const double ms_per_tick = period_ns / 1e6;
    for (u32 i = 1; i < submission.count; ++i) {
        if (results[i].available == 0) {
            continue; // a stamp out of the ring's budget: its time joins the next one's
        }
        const u64 value = results[i].value & mask;
        const u64 delta = (value - previous) & mask;
        if (delta > mask / 2) {
            continue; // before the previous stamp: not expected on one queue
        }
        Account(segments[(submission.first + i) % Slots], static_cast<double>(delta) * ms_per_tick);
        previous = value;
        last = value;
    }
    window_span_ms += static_cast<double>((last - start) & mask) * ms_per_tick;
    if (have_previous) {
        const u64 forward = (start - previous_end) & mask;
        if (forward <= mask / 2) {
            window_gap_ms += static_cast<double>(forward) * ms_per_tick;
        } else {
            window_overlap_ms += static_cast<double>((previous_end - start) & mask) * ms_per_tick;
        }
    }
    previous_end = last;
    have_previous = true;
    ++window_submissions;
}

u64 GpuPasses::RowKey(const Segment& segment) {
    u64 key = static_cast<u64>(segment.kind) | (static_cast<u64>(segment.present) << 8);
    const auto mix = [&key](u64 value) {
        key ^= value + 0x9e3779b97f4a7c15ULL + (key << 6) + (key >> 2);
    };
    switch (segment.kind) {
    case Kind::Pass: {
        const vk::PassTarget& t = segment.target;
        mix((u64{t.width} << 32) | t.height);
        u64 formats = 0;
        for (const u8 format : t.colors) {
            formats = (formats << 8) | format;
        }
        mix(formats);
        mix(u64{t.depth} | (u64{t.samples} << 8) | (u64{t.color_clear_mask} << 16) |
            (u64{t.color_discard_mask} << 24) | (u64{t.depth_clear} << 32) |
            (u64{t.depth_discard} << 33) | (u64{t.valid} << 34));
        break;
    }
    case Kind::Compute:
    case Kind::Label:
        mix(segment.program);
        mix(reinterpret_cast<u64>(segment.label));
        mix(reinterpret_cast<u64>(segment.site));
        break;
    case Kind::Transfer:
        mix(reinterpret_cast<u64>(segment.site));
        break;
    default:
        break;
    }
    return key;
}

void GpuPasses::Account(const Segment& segment, double ms) {
    if (segment.kind == Kind::Start || segment.kind == Kind::None) {
        return;
    }
    const size_t kind_index = static_cast<size_t>(segment.kind);
    if (kind_index < window_kind_ms.size()) {
        window_kind_ms[kind_index] += ms;
        ++window_kind_count[kind_index];
    }
    if (segment.present) {
        window_present_ms += ms;
    }
    window_draws += segment.draws;
    window_barriers += segment.barriers;
    window_wide_barriers += segment.wide_barriers;
    const u64 key = RowKey(segment);
    Row* row = nullptr;
    for (Row& candidate : rows) {
        if (candidate.key == key) {
            row = &candidate;
            break;
        }
    }
    if (row == nullptr) {
        if (rows.size() == MaxRows) {
            ++window_rows_full;
            return;
        }
        row = &rows.emplace_back();
        row->key = key;
        row->sample = segment;
    }
    row->ms += ms;
    row->max_ms = (std::max)(row->max_ms, ms);
    ++row->count;
    row->draws += segment.draws;
    row->dispatches += segment.dispatches;
    row->groups += segment.groups;
    row->barriers += segment.barriers;
    row->wide_barriers += segment.wide_barriers;
    row->src_stages |= segment.src_stages;
    row->dst_stages |= segment.dst_stages;
    row->clears += segment.clears;
    row->copies += segment.copies;
    row->bytes += segment.bytes;
    row->texels += segment.texels;
}

std::string GpuPasses::Describe(const Row& row) {
    const Segment& s = row.sample;
    std::string text = s.present ? "present " : "";
    switch (s.kind) {
    case Kind::Uploads:
        text += "uploads (upload command buffer)";
        break;
    case Kind::Pass: {
        const vk::PassTarget& t = s.target;
        if (!t.valid) {
            text += "pass (targets not named)";
            break;
        }
        text += fmt::format("pass {}x{}", t.width, t.height);
        if (t.samples > 1) {
            text += fmt::format(" x{} samples", t.samples);
        }
        text += " [";
        bool first = true;
        for (u32 i = 0; i < t.colors.size(); ++i) {
            if (t.colors[i] == static_cast<u8>(PixelFormat::Invalid)) {
                continue;
            }
            text += fmt::format("{}c{}:{} {}/{}", first ? "" : ", ", i, FormatName(t.colors[i]),
                                (t.color_clear_mask >> i) & 1 ? "clear" : "load",
                                (t.color_discard_mask >> i) & 1 ? "discard" : "store");
            first = false;
        }
        if (t.depth != static_cast<u8>(PixelFormat::Invalid)) {
            text += fmt::format("{}depth:{} {}/{}", first ? "" : ", ", FormatName(t.depth),
                                t.depth_clear ? "clear" : "load",
                                t.depth_discard ? "discard" : "store");
        }
        text += "]";
        break;
    }
    case Kind::Compute:
        text += s.label != nullptr ? fmt::format("compute {}", s.label)
                                   : fmt::format("compute {:016x}", s.program);
        if (s.site != nullptr) {
            text += fmt::format(" at {}", s.site);
        }
        break;
    case Kind::Transfer:
        text += "copies/clears";
        if (s.site != nullptr) {
            text += fmt::format(" at {}", s.site);
        }
        break;
    case Kind::Label:
        text += s.label != nullptr ? s.label : "label";
        break;
    default:
        text += "other";
        break;
    }
    return text;
}

void GpuPasses::Report(u64 now) {
    const double seconds = static_cast<double>(now - window_start_ns) / 1e9;
    // A frame is a guest present (Core::g_nx2_present_count, the bench's fps counter), not a
    // presentation bracket: BlitScreen draws more than one a guest frame (two at the fountain).
    const u64 guest_presents = Core::g_nx2_present_count.load(std::memory_order_relaxed);
    const u32 frames = window_guest_presents_valid
                           ? static_cast<u32>(guest_presents - window_guest_presents)
                           : 0;
    window_guest_presents = guest_presents;
    window_guest_presents_valid = true;
    const double per = frames != 0 ? 1.0 / frames : 1.0;
    const char* unit = frames != 0 ? "frame" : "second (no frame seen)";
    LOG_INFO(Render_Vulkan,
             "GPU passes {:.2f} s: {} frames ({} presentation brackets), {} submissions read; per "
             "{}: card span {:.3f} ms, "
             "idle between submissions {:.3f} ms, overlap {:.3f} ms, draws {:.0f}, barriers {:.1f} "
             "(wide {:.1f}), presentation {:.3f} ms; untimed {}, out of stamps {}, unread {}, "
             "rows full {}",
             seconds, frames, window_frames_recorded, window_submissions, unit,
             window_span_ms * per, window_gap_ms * per,
             window_overlap_ms * per, static_cast<double>(window_draws) * per,
             static_cast<double>(window_barriers) * per,
             static_cast<double>(window_wide_barriers) * per, window_present_ms * per,
             window_dropped, window_overflow, window_unread, window_rows_full);
    if (window_late_uploads != 0) [[unlikely]] {
        LOG_INFO(Render_Vulkan,
                 "GPU passes: {} submission(s) had a late upload command buffer "
                 "(HEADCHI_SUBMIT_LEAN; ran before the start stamp and not in card span)",
                 window_late_uploads);
    }
    static constexpr std::array<const char*, 9> KindNames{
        "none", "start", "uploads", "passes", "compute", "copies/clears", "barriers", "labelled",
        "other"};
    std::string kinds;
    for (size_t i = 2; i < window_kind_ms.size(); ++i) {
        if (window_kind_count[i] == 0) {
            continue;
        }
        kinds += fmt::format(" {} {:.3f} ms ({:.1f}x)", KindNames[i], window_kind_ms[i] * per,
                             static_cast<double>(window_kind_count[i]) * per);
    }
    LOG_INFO(Render_Vulkan, "GPU passes by kind, per {}:{}", unit, kinds);
    std::ranges::sort(rows, std::greater<>{}, &Row::ms);
    const size_t logged = (std::min)(rows.size(), size_t{RowsLogged});
    for (size_t i = 0; i < logged; ++i) {
        const Row& row = rows[i];
        std::string extra;
        if (row.draws != 0) {
            extra += fmt::format(" draws {:.1f}", static_cast<double>(row.draws) * per);
        }
        if (row.dispatches != 0) {
            extra += fmt::format(" dispatches {:.1f} groups {:.0f}",
                                 static_cast<double>(row.dispatches) * per,
                                 static_cast<double>(row.groups) * per);
        }
        if (row.barriers != 0) {
            extra += fmt::format(" barriers {:.1f} (wide {:.1f}, src {:x} dst {:x})",
                                 static_cast<double>(row.barriers) * per,
                                 static_cast<double>(row.wide_barriers) * per, row.src_stages,
                                 row.dst_stages);
        }
        if (row.clears != 0) {
            extra += fmt::format(" clears {:.1f}", static_cast<double>(row.clears) * per);
        }
        if (row.copies != 0) {
            extra += fmt::format(" copies {:.1f} ({:.2f} MiB, {:.2f} Mtexels)",
                                 static_cast<double>(row.copies) * per,
                                 static_cast<double>(row.bytes) * per / (1024.0 * 1024.0),
                                 static_cast<double>(row.texels) * per / 1e6);
        }
        LOG_INFO(Render_Vulkan, "GPU pass {:2}: {:.3f} ms ({:.2f}x, longest {:.3f}) {}{}", i + 1,
                 row.ms * per, static_cast<double>(row.count) * per, row.max_ms, Describe(row),
                 extra);
    }
    rows.clear();
    window_start_ns = now;
    window_frames_recorded = 0;
    window_submissions = 0;
    window_dropped = 0;
    window_overflow = 0;
    window_unread = 0;
    window_rows_full = 0;
    window_late_uploads = 0;
    window_span_ms = 0;
    window_gap_ms = 0;
    window_overlap_ms = 0;
    window_present_ms = 0;
    window_draws = 0;
    window_barriers = 0;
    window_wide_barriers = 0;
    window_kind_ms = {};
    window_kind_count = {};
}

} // namespace Vulkan
