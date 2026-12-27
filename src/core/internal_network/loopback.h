// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>

namespace Network {

class SocketBase;

class LoopbackNetwork {
public:
    LoopbackNetwork();
    std::shared_ptr<SocketBase> Open(std::function<void()> notify);

private:
    struct State;
    class Socket;
    std::shared_ptr<State> state;
};

} // namespace Network
