// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdlib>
#include "common/nx2_timeline.h"
#include "common/thread.h"

// Diagnostic scheduler trace. Diagnostic only; no system event sessions or external process data.
namespace Kernel::SchedTrace {

inline int Mode() {
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_SCHED_TRACE");
        return value && (*value == '1' || *value == '2') && !value[1] ? *value - '0' : 0;
    }();
    return mode;
}

inline bool Enabled() {
    return Common::Nx2Timeline::Guest() && Mode() != 0;
}

// Outermost Unlock only. No fiber change between Begin and Released. The mask is
// accumulated independently at each changed destination, including migration legs.
extern thread_local u64 changes;
extern thread_local bool collecting;

inline u64 Begin() {
    if (Enabled()) [[unlikely]] {
        changes = 0;
        collecting = true;
        return Common::Nx2Timeline::Now();
    }
    return 0;
}

void Released(u64 begin, u64 end, u64 mask);

inline void Edge(const char* name, int core, const char* key, s64 value) {
    if (Enabled()) [[unlikely]] {
        Common::Nx2Timeline::Instant(name, {"core", core}, {key, value},
                                     {"cpu", Common::CurrentProcessorNumber()});
    }
}

inline void Retry(int core) {
    if (Enabled()) [[unlikely]] {
        Common::Nx2Timeline::Instant("sched retry", {"core", core});
    }
}

// Begin on first failure. Record one interval even when a new selection aborts the retry.
inline void Contended(u64& begin) {
    if (!begin && Enabled()) [[unlikely]] {
        begin = Common::Nx2Timeline::Now();
    }
}

inline void GuardEnd(u64& begin, int core, bool retry) {
    if (begin) [[unlikely]] {
        const u64 elapsed = Common::Nx2Timeline::Now() - begin;
        begin = 0;
        if (Enabled()) {
            Common::Nx2Timeline::Instant("sched guard", {"core", core}, {"ns", elapsed},
                                         {"retry", retry});
        }
    }
}

inline void TimerEdge(const char* name) {
    if (Enabled()) [[unlikely]] {
        Common::Nx2Timeline::Instant(name, {"cpu", Common::CurrentProcessorNumber()});
    }
}

} // namespace Kernel::SchedTrace
