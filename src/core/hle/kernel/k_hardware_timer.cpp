// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include "common/logging.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_scheduler.h"

namespace Kernel {

void KHardwareTimer::Initialize() {
    // Create the timing callback to register with CoreTiming.
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_TIMER_STATS");
        return value && (value[0] == '1' || value[0] == '2') && value[1] == '\0'
                   ? value[0] - '0'
                   : 0;
    }();
    if (mode) {
        m_event_type = Core::Timing::CreateEvent(
            "KHardwareTimer::Callback", [this](s64 due, std::chrono::nanoseconds late) {
                const s64 entry = mode == 2 ? GetTick() : 0;
                DoTask();
                // Advance supplies its own pre-callback timestamp delta. Check
                // against a separate clock read taken at callback entry.
                const s64 ns = late.count();
                const bool bad = mode == 2 && (ns < 0 || entry < due || entry - due < ns);
                static thread_local u64 calls{}, over_1us{}, over_3us{}, over_10us{}, mismatches{};
                static thread_local u64 sum_ns{};
                static thread_local s64 max_ns{};
                ++calls;
                sum_ns += static_cast<u64>((std::max)(ns, s64{0}));
                max_ns = (std::max)(max_ns, ns);
                over_1us += ns > 1000;
                over_3us += ns > 3000;
                over_10us += ns > 10000;
                mismatches += bad;
                if (calls == 1 || calls % 16384 == 0 || (bad && mismatches == 1)) {
                    LOG_INFO(Core_Timing,
                             "HEADCHI_TIMER_STATS calls={} sum_ns={} max_ns={} over_1us={} "
                             "over_3us={} over_10us={} checked={} mismatches={}",
                             calls, sum_ns, max_ns, over_1us, over_3us, over_10us,
                             mode == 2 ? calls : u64{0}, mismatches);
                }
                return std::nullopt;
            });
    } else {
        m_event_type = Core::Timing::CreateEvent("KHardwareTimer::Callback",
                                                 [this](s64, std::chrono::nanoseconds) {
                                                     this->DoTask();
                                                     return std::nullopt;
                                                 });
    }
    // Guest sleeps and timeouts: on time to the microsecond with EXP75, not on the OS tick.
    m_event_type->precise = true;
}

void KHardwareTimer::Finalize() {
    m_kernel.System().CoreTiming().UnscheduleEvent(m_event_type);
    m_wakeup_time = (std::numeric_limits<s64>::max)();
    m_event_type.reset();
}

void KHardwareTimer::DoTask() {
    // Handle the interrupt.
    {
        KScopedSchedulerLock slk{m_kernel};
        KScopedSpinLock lk(this->GetLock());

        //! Ignore this event if needed.
        if (!this->GetInterruptEnabled()) {
            return;
        }

        // Disable the timer interrupt while we handle this.
        // Not necessary due to core timing already having popped this event to call it.
        // this->DisableInterrupt();
        m_wakeup_time = (std::numeric_limits<s64>::max)();

        if (const s64 next_time = this->DoInterruptTaskImpl(GetTick());
            0 < next_time && next_time <= m_wakeup_time) {
            // We have a next time, so we should set the time to interrupt and turn the interrupt
            // on.
            this->EnableInterrupt(next_time);
        }
    }

    // Clear the timer interrupt.
    // Kernel::GetInterruptManager().ClearInterrupt(KInterruptName_NonSecurePhysicalTimer,
    //                                              GetCurrentCoreId());
}

void KHardwareTimer::EnableInterrupt(s64 wakeup_time) {
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_TIMER_ARM");
        return value && (value[0] == '1' || value[0] == '2') && value[1] == '\0'
                   ? value[0] - '0'
                   : 0;
    }();
    // A callback may be racing a newer registration. The sentinel is only
    // a hint. CoreTiming checks the actual queue before changing anything.
    if (mode && m_wakeup_time == (std::numeric_limits<s64>::max)() &&
        m_kernel.System().CoreTiming().TryArmHardwareTimer(m_event_type, wakeup_time, mode == 2)) {
        m_wakeup_time = wakeup_time;
        return;
    }

    this->DisableInterrupt();

    m_wakeup_time = wakeup_time;
    m_kernel.System().CoreTiming().ScheduleEvent(std::chrono::nanoseconds{m_wakeup_time},
                                                 m_event_type, true);
}

void KHardwareTimer::DisableInterrupt() {
    m_kernel.System().CoreTiming().UnscheduleHardwareTimer(m_event_type);
    m_wakeup_time = (std::numeric_limits<s64>::max)();
}

s64 KHardwareTimer::GetTick() const {
    return m_kernel.System().CoreTiming().GetGlobalTimeNs().count();
}

bool KHardwareTimer::GetInterruptEnabled() {
    return m_wakeup_time != (std::numeric_limits<s64>::max)();
}

} // namespace Kernel
