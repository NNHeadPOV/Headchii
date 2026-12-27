// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifndef _WIN32
#include <csignal>
#endif

namespace Common::Net {

/// Makes a write to a connection that the other end has closed fail with EPIPE, instead of ending
/// the process with SIGPIPE. It is for the whole process because OpenSSL writes to the socket by
/// itself, without the flag that a send can have, and Linux has no such option for a socket.
/// Console output through a closed pipe no longer ends the process either, so commands that make no
/// requests shouldn't call it.
inline void IgnoreBrokenPipes() {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
}

} // namespace Common::Net
