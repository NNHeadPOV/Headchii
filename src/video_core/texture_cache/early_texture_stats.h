// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <span>

#include "common/common_types.h"

namespace VideoCommon::Early {

// Stream and upload rings hand out monotonically increasing slices within a lap. Publish the
// high-water mark BEFORE a caller can overwrite a slice. No reader can hold up an allocation.
// Windows copies through the OS, never a concurrent C++ load from a recycled slice.
struct Cursor {
    std::atomic<u64> end{};
    void Publish(u64 offset, u64 bytes) {
        const u64 old = end.load(std::memory_order_relaxed);
        const u64 lap = (old >> 32) + (offset < static_cast<u32>(old));
        end.store((lap << 32) | (offset + bytes), std::memory_order_seq_cst);
    }
};

struct Lease {
    std::span<const u8> data{};
    const Cursor* cursor{};
    u64 expires{};
    std::shared_ptr<std::atomic<u64>> dedicated{};

    static Lease Slice(std::span<const u8> data, const Cursor& cursor, u64 offset) {
        const u64 lap = cursor.end.load(std::memory_order_acquire) >> 32;
        return {data, &cursor, ((lap + 1) << 32) | offset, {}};
    }

    bool Valid() const {
        return !data.empty() && (cursor ? cursor->end.load(std::memory_order_seq_cst) <= expires
                                       : dedicated && dedicated->load() == expires);
    }
};

struct Range {
    u64 start{};
    u64 size{};

    bool Overlaps(Range other) const {
        if (!size || !other.size) {
            return false;
        }
        return start <= other.start ? other.start - start < size : start - other.start < other.size;
    }
};

struct Life {
    Range device;
    Range gpu;
    u64 space;
    u64 born;
    u64 gone{};

    // Half-open lifetimes. An image registered by this use (or any later occupant of the
    // same slot) must never be returned as a predecessor.
    bool Conflicts(Range addr, Range va, u64 as, u64 from, u64 before) const {
        return born < before && (!gone || gone > from) &&
               (device.Overlaps(addr) || (space == as && gpu.Overlaps(va)));
    }
};

enum class ScanAction { Replace, Sample, Skip };

// Save the digest, never a staging pointer, across an out-of-order scan.
struct UploadDigest {
    u128 hash;
    u64 gpu;
    u64 device;
    u64 bytes;
    u64 staging_bytes;
    bool guest;
};

struct Observation {
    u64 serial{};
    u64 seen{};
    u64 table_backing{};
    u64 ready{};
    u64 used{};
    u64 bytes{};
    u64 device{};
    u128 raw{};
    u128 linear{};
    u64 linear_bytes{};
    bool dirty{};
    bool unsupported{};
    bool gap{};

    // A descriptor visit and a stable scan can arrive in either order. Allocate one
    // identity at whichever comes first. Only a scan can establish the table backing.
    bool FirstUse(u64 when, u64& next_version) {
        if (used) {
            return false;
        }
        if (!serial) serial = ++next_version;
        used = when;
        return true;
    }

    ScanAction Scan(bool same_header, u64 backing) const {
        if (!same_header || (seen && table_backing != backing)) {
            return ScanAction::Replace;
        }
        // An unsupported layout cannot be retried. A failed copy can. Never replace
        // a successful hash, including one whose subsequent continuity was lost.
        return ready || unsupported ? ScanAction::Skip : ScanAction::Sample;
    }

    bool StartScan(u64 when, u64 backing, u64 length, u64& next_version) {
        if (seen) return false;
        if (!serial) serial = ++next_version;
        seen = when;
        table_backing = backing;
        bytes = length;
        return true;
    }

    void MissedRead() {
        // A later successful retry is diagnostic only. Preserve any first hash and
        // the original use even if the page is busy or the header is torn.
        if (seen) gap = true;
    }

    // Content equality alone says nothing about chronology. The caller keeps
    // post-use comparisons separate from the evidence available at first use.
    int Match(u64 gpu, const UploadDigest& upload) const {
        if (!ready || gpu != upload.gpu || device != upload.device || bytes != upload.bytes ||
            !upload.staging_bytes || upload.staging_bytes != (upload.guest ? bytes : linear_bytes)) {
            return 0;
        }
        return upload.hash == (upload.guest ? raw : linear) ? 1 : -1;
    }

    bool Comparable(u64 address, u64 length, u64 at) const {
        return ready && ready <= at && bytes == length && device == address &&
               (!used || used == at);
    }
};

} // namespace VideoCommon::Early
