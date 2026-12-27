// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <exception>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "video_core/nvn_draw_probe.h"
#include "video_core/nx2_debug_control.h"
#include "video_core/renderer_vulkan/nvn/nvn_debug_read.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"
#include "video_core/renderer_vulkan/nvn/nvn_screenshot.h"

namespace Vulkan::Nvn {

namespace {

namespace Probe = VideoCommon::NvnDrawProbe;
namespace Nx2Debug = VideoCore::Nx2Debug;

constexpr std::array<const char*, Probe::StageCount> STAGE_NAMES{
    "vertex", "fragment", "geometry", "tess_control", "tess_eval", "compute", "task", "mesh"};

std::string StageHashes(const Probe::DrawInfo& info) {
    std::string out = "{";
    for (size_t stage = 0; stage < Probe::StageCount; ++stage) {
        if (info.hashes[stage] != 0) {
            out += fmt::format("{}\"{}\":\"{:016x}\"", out.size() > 1 ? "," : "",
                               STAGE_NAMES[stage], info.hashes[stage]);
        }
    }
    return out + "}";
}

std::string Streams(const Probe::DrawInfo& info) {
    std::string out = "[";
    for (u32 i = 0; i < info.stream_count; ++i) {
        const Probe::Stream& stream = info.streams[i];
        out += fmt::format(R"({}{{"slot":{},"gpu_addr":"{:#x}","size":{},"staged":{}}})",
                           i != 0 ? "," : "", stream.slot, stream.address, stream.size,
                           stream.staged);
    }
    return out + "]";
}

std::string CensusManifest(const Probe::Census& census) {
    std::string out;
    for (size_t index = 0; index < census.rows.size(); ++index) {
        const Probe::Row& row = census.rows[index];
        const Probe::DrawInfo& first = row.first;
        out += fmt::format(
            R"({{"kind":"pipeline","index":{},"hashes":{},"draws":{},"elements":{},"mode":{},)"
            R"("indexed":{},"indirect":{},"mesh":{},"skipped":{},"first_count":{},)"
            R"("first_streams":{})",
            index, StageHashes(first), row.draws, row.elements,
            first.mode == 0xFFFFFFFFu ? std::string{"\"mesh\""} : std::to_string(first.mode),
            first.indexed, first.indirect, first.mesh, row.skipped, first.count, Streams(first));
        if (first.indexed) {
            out += fmt::format(R"(,"first_index":{{"gpu_addr":"{:#x}","bytes":{},"type":{}}})",
                               first.index_address, first.index_bytes, first.index_type);
        }
        out += "}\n";
    }
    for (const Probe::DispatchRow& row : census.dispatch_rows) {
        out += fmt::format(
            R"({{"kind":"dispatch","hash":"{:016x}","count":{},"groups":{},"indirect":{},)"
            R"("skipped":{}}})"
            "\n",
            row.hash, row.count, row.groups, row.indirect, row.skipped);
    }
    return out;
}

std::string CensusSummary(const Probe::Census& census) {
    return fmt::format(
        R"("census_present":{},"draws":{},"skipped_draws":{},"pipelines":{},"dispatches":{},)"
        R"("skipped_dispatches":{},"dispatch_programs":{})",
        census.present, census.draws, census.skipped, census.rows.size(), census.dispatches,
        census.skipped_dispatches, census.dispatch_rows.size());
}

}

Nx2Debug::GpuReadResult Context::Impl::ReadDebugGpuMemory(u64 address, u64 size) {
    Nx2Debug::GpuReadResult result{};
    result.address_space = 0;
    VC::GuestMemory* const memory = guest.load(std::memory_order_acquire);
    if (memory == nullptr) {
        result.error = "VTX-HLE has no guest memory attached yet";
        return result;
    }
    const DebugReadPlan plan = PlanDebugRead(
        pools_by_address, pools,
        [](const Pool& pool) { return (pool.flags & PoolFlag::Virtual) != 0; }, address, size);
    if (!plan.error.empty()) {
        result.error = plan.error;
        return result;
    }
    std::vector<u8> bytes(size);
    for (const DebugReadSegment& segment : plan.segments) {
        const auto found = pools.find(segment.pool_serial);
        if (found == pools.end() || found->second == nullptr) {
            result.error = fmt::format("NVN pool {} behind GPU address {:#x} is not registered",
                                       segment.pool_serial, segment.gpu_address);
            return result;
        }
        const Pool& pool = *found->second;
        const u64 guest_address = pool.address + segment.pool_offset;
        if (!memory->Read(guest_address, bytes.data() + (segment.gpu_address - address),
                          segment.size)) {
            result.error = fmt::format("guest memory {:#x} behind NVN pool {} (GPU address {:#x}) "
                                       "is not readable",
                                       guest_address, pool.serial, segment.gpu_address);
            return result;
        }
    }
    result.bytes = std::move(bytes);
    return result;
}

void Context::Impl::DropDebugCapture() {
    if (debug_capture) {
        Probe::CancelFrameCensus(debug_capture->census);
        Nx2Debug::FinishCapture(debug_capture->ticket, {.error = "VTX-HLE capture canceled"});
        debug_capture.reset();
    }
}

void Context::Impl::ServiceDebugRequests() {
    if (!Nx2Debug::HasRequests()) {
        return;
    }
    while (const auto read = Nx2Debug::TakeGpuRead()) {
        Nx2Debug::FinishGpuRead(read->id, ReadDebugGpuMemory(read->gpu_address, read->size));
    }
    while (const auto request = Nx2Debug::TakeCapture()) {
        Nx2Debug::FinishCapture(request->id,
                                {.error = "VTX-HLE supports screenshots but not frame dumps"});
    }
}

void Context::Impl::NoteDebugCapturePresent() {
    if (debug_capture && !debug_capture->collecting) {
        debug_capture->collecting = Probe::FrameCensusCollecting(debug_capture->census);
    }
}

bool Context::Impl::TakeDueDebugCapture(InFlight::Capture& capture) {
    if (!debug_capture) {
        return false;
    }
    Probe::Census census;
    switch (Probe::TakeFrameCensus(debug_capture->census, census)) {
    case Probe::FrameCensus::Pending:
        return false;
    case Probe::FrameCensus::Gone:
        Nx2Debug::FinishCapture(debug_capture->ticket,
                                {.error = "the NVN draw census was reset before the captured "
                                          "frame ended"});
        debug_capture.reset();
        return false;
    case Probe::FrameCensus::Ready:
        break;
    }
    const u64 ticket = debug_capture->ticket;
    std::filesystem::path directory = std::move(debug_capture->directory);
    std::shared_ptr<DebugCaptureFrame> frame = std::move(debug_capture->frame);
    debug_capture.reset();
    capture.debug_frame = std::move(frame);
    capture.debug_id = ticket;
    capture.debug_directory = std::move(directory);
    capture.debug_manifest = CensusManifest(census);
    capture.debug_summary = CensusSummary(census);
    capture.debug_after_draws = census.draws;
    capture.debug_seconds = debug_writer->Seconds();
    return true;
}

void Context::Impl::QueueDebugCapture(const InFlight::Capture& capture) const try {
    const Picture& picture = capture.picture;
    const std::span<const u8> mapped = capture.buffer.Mapped();
    const size_t picture_bytes =
        static_cast<size_t>(picture.width) * picture.height * BytesPerPixel(picture.format);
    if (mapped.size() < picture_bytes) {
        Nx2Debug::FinishCapture(capture.debug_id,
                                {.error = "the VTX-HLE present picture could not be read back"});
        return;
    }
    DebugCaptureJob job{
        .ticket = capture.debug_id,
        .directory = capture.debug_directory,
        .frame = capture.index,
        .seconds = capture.debug_seconds,
        .after_draws = capture.debug_after_draws,
        .picture = picture,
        .picture_pixels = {mapped.begin(), mapped.begin() + picture_bytes},
        .raw = capture.debug_raw,
        .census = capture.debug_manifest,
        .census_summary = capture.debug_summary,
    };
    if (const auto& frame = capture.debug_frame) {
        job.images = frame->TakeImages();
        job.passes = frame->passes;
        job.draws = frame->draws;
        job.dispatches = frame->dispatches;
        job.buffers = frame->Options().buffers;
        job.previews_only = frame->Options().previews_only;
        job.preview_max = frame->Options().preview_max;
        job.present_sequence = frame->Sequence();
        job.collect_truncated = frame->Truncated();
    }
    if (capture.debug_raw_buffer && job.raw.skipped.empty()) {
        const size_t raw_bytes =
            job.raw.format ? static_cast<size_t>(job.raw.width) * job.raw.height *
                                 VideoCore::Surface::BytesPerBlock(*job.raw.format)
                           : 0;
        const std::span<const u8> raw = capture.debug_raw_buffer.Mapped();
        if (raw_bytes != 0 && raw.size() >= raw_bytes) {
            job.raw.data.assign(raw.begin(), raw.begin() + raw_bytes);
        } else {
            job.raw.skipped = "readback";
        }
    }
    if (!debug_writer->Enqueue(std::move(job))) {
        Nx2Debug::FinishCapture(capture.debug_id,
                                {.error = "the VTX-HLE capture writer is still busy with "
                                          "earlier captures"});
    }
} catch (const std::exception& exception) {
    Nx2Debug::FinishCapture(capture.debug_id,
                            {.error = fmt::format("queuing the VTX-HLE capture failed: {}",
                                                  exception.what())});
}

}
