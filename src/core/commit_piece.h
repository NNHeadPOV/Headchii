// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

namespace Core {

/// One page of Memory::CommitWrites, after the probes have agreed.
///
/// sampled_cached is the type those probes saw. now_cached reads it again.
/// A cached page is marked the way WriteBlock marks one: begin (HandleRasterizerWrite),
/// the copy, then end (NoteStoredWrite and the after-store points). A page that is
/// still plain at the re-read before the copy, and cached at the re-read after it,
/// was marked by the GPU during the copy. The bytes are already stored, and begin
/// then end still run, so the GPU cache cannot keep the bytes from before the write.
/// The fence after that copy publishes the new bytes before the type is read again.
template <typename NowCached, typename Begin, typename Copy, typename End>
void CommitPieceWrite(bool sampled_cached, NowCached&& now_cached, Begin&& begin, Copy&& copy,
                      End&& end) {
    if (sampled_cached || static_cast<bool>(now_cached())) {
        begin();
        copy();
        end();
        return;
    }
    copy();
    // The stores are still in this core's buffer until a fence. The GPU marks the page,
    // fences, then reads (device_memory_manager.inc). Without this fence the re-read can
    // see Memory, make no mark, and leave that read holding the old bytes.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (static_cast<bool>(now_cached())) {
        begin();
        end();
    }
}

} // namespace Core
