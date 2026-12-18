// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/interface/exclusive_monitor.h"

#include <algorithm>
#include <cstdlib>

#include "common/assert.h"

namespace Dynarmic {

namespace {

/// Headchii (HEADCHI_JIT_LOCKFREE_CLREX, boot, default 0): lock-free ExclusiveMonitor::ClearProcessor
/// (port of Lichii #3166 8ff6f22848 + #3514 d6b380ff1b by Zortos).
bool LockFreeClearProcessorEnabled() noexcept {
    static const bool enabled = [] {
        const char* const text = std::getenv("HEADCHI_JIT_LOCKFREE_CLREX");
        return text != nullptr && std::atoi(text) != 0;
    }();
    return enabled;
}

}  // namespace

ExclusiveMonitor::ExclusiveMonitor(std::size_t processor_count)
        : reservations(processor_count) {}

size_t ExclusiveMonitor::GetProcessorCount() const {
    return reservations.size();
}

void ExclusiveMonitor::Lock() {
    lock.Lock();
}

void ExclusiveMonitor::Unlock() {
    lock.Unlock();
}

bool ExclusiveMonitor::CheckAndClear(std::size_t processor_id, VAddr address) {
    const VAddr masked_address = address & RESERVATION_GRANULE_MASK;
    Lock();
    if (Detail::LoadReservationAddress(reservations[processor_id].address, std::memory_order_acquire) != masked_address) {
        Unlock();
        return false;
    }
    for (Reservation& other : reservations) {
        if (Detail::LoadReservationAddress(other.address, std::memory_order_relaxed) == masked_address) {
            Detail::StoreReservationAddress(other.address, INVALID_EXCLUSIVE_ADDRESS, std::memory_order_relaxed);
        }
    }
    return true;
}

void ExclusiveMonitor::Clear() {
    Lock();
    for (Reservation& other : reservations) {
        Detail::StoreReservationAddress(other.address, INVALID_EXCLUSIVE_ADDRESS, std::memory_order_relaxed);
    }
    Unlock();
}

void ExclusiveMonitor::ClearProcessor(size_t processor_id) {
    if (LockFreeClearProcessorEnabled()) {
        if (Detail::LoadReservationAddress(reservations[processor_id].address, std::memory_order_relaxed) != INVALID_EXCLUSIVE_ADDRESS) {
            Detail::StoreReservationAddress(reservations[processor_id].address, INVALID_EXCLUSIVE_ADDRESS, std::memory_order_release);
        }
        return;
    }
    Lock();
    reservations[processor_id].address = INVALID_EXCLUSIVE_ADDRESS;
    Unlock();
}

}  // namespace Dynarmic
