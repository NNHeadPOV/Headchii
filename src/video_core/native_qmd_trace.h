// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>

#include "video_core/native_query_trace.h"

namespace VideoCommon::QmdTrace {

struct Request {
    u32 event;
    u64 asid;
    u64 gpu;
    u32 type;
    u64 value;
    u32 flags;

    bool operator==(const Request&) const = default;
};

struct Row {
    Request request;
    u64 cpu;

    bool operator==(const Row&) const = default;
};

inline void WriteRow(const Row& row) {
    const auto& [event, asid, gpu, type, value, flags] = row.request;
    TraceNativeQuery(event, asid, gpu, row.cpu, type, value, flags);
}

inline constexpr auto TraceTranslated = [](const Request& request, const auto& resolve,
                                          const auto& write) {
    if (NativeQueryDiagnostics::Enabled()) {
        write(Row{request, resolve(request.gpu)});
    }
};

struct CheckResult {
    unsigned lookups{};
    unsigned rows{};
    bool mismatch{};
};

inline bool LegacyDiagnosticsEnabled() {
    // Sample the legacy boot rule separately from the candidate's diagnostics gate.
    static const bool enabled = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr;
    return enabled;
}

template <typename Resolve, typename Write, typename Candidate>
CheckResult CheckTranslated(const Request& request, bool legacy_enabled, const Resolve& resolve,
                            const Write& write, const Candidate& candidate) {
    CheckResult result;
    u64 lookup_gpu{};
    u64 lookup_cpu{};
    Row actual{};
    const auto observe_lookup = [&](u64 gpu) {
        // Count every attempt but sample the mapping once, even if the candidate calls twice.
        if (++result.lookups == 1) {
            lookup_gpu = gpu;
            lookup_cpu = resolve(gpu);
        }
        return lookup_cpu;
    };
    const auto observe_row = [&](const Row& row) {
        ++result.rows;
        actual = row;
    };
    candidate(request, observe_lookup, observe_row);

    // Reconstruct the legacy writer arguments from the original request and the observed lookup.
    // A second translation could see a different map, especially for the fence callback.
    const unsigned expected_count = legacy_enabled ? 1 : 0;
    const Row expected{request, lookup_cpu};
    result.mismatch = result.lookups != expected_count || result.rows != expected_count ||
                      (legacy_enabled && (lookup_gpu != request.gpu || actual != expected));
    if (legacy_enabled && !result.mismatch) {
        write(actual);
    }
    return result;
}

template <typename Resolve, typename Write>
CheckResult TraceAddress(int mode, const Request& request, const Resolve& resolve, const Write& write) {
    if (mode == 0) {
        write(Row{request, resolve(request.gpu)});
    } else if (mode == 2) {
        return CheckTranslated(request, LegacyDiagnosticsEnabled(), resolve, write, TraceTranslated);
    } else {
        TraceTranslated(request, resolve, write);
    }
    return {};
}

} // namespace VideoCommon::QmdTrace
