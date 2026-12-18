// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdlib>
#include "common/nx2_timeline.h"

namespace Kernel::IpcTrace {

// Diagnostic IPC path trace. Observations only, restricted to the guest timeline.
inline int Mode() {
    if (!Common::Nx2Timeline::Guest()) {
        return 0;
    }
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_IPC_PATH");
        return value && (*value == '1' || *value == '2') && !value[1] ? *value - '0' : 0;
    }();
    return mode;
}

} // namespace Kernel::IpcTrace
