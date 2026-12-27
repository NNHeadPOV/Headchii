// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/slim_mutex.h"

#ifdef _WIN32

#include <windows.h>

namespace Common {

static_assert(sizeof(SRWLOCK) == sizeof(void*) && alignof(SRWLOCK) == alignof(void*));

namespace {

PSRWLOCK Native(void** state) {
    return reinterpret_cast<PSRWLOCK>(state);
}

}

void SlimSharedMutex::lock() {
    AcquireSRWLockExclusive(Native(&state));
}

bool SlimSharedMutex::try_lock() {
    return TryAcquireSRWLockExclusive(Native(&state)) != 0;
}

void SlimSharedMutex::unlock() {
    ReleaseSRWLockExclusive(Native(&state));
}

void SlimSharedMutex::lock_shared() {
    AcquireSRWLockShared(Native(&state));
}

bool SlimSharedMutex::try_lock_shared() {
    return TryAcquireSRWLockShared(Native(&state)) != 0;
}

void SlimSharedMutex::unlock_shared() {
    ReleaseSRWLockShared(Native(&state));
}

}

#endif
