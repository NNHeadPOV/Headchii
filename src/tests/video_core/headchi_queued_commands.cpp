// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"

namespace {

struct Seen {
    int destroyed{};
    int with_channel{};
    int run{};
};

/// Owned by a queued command, as a Switch 2 memory release owns its heap mapping. GPU's channels are
/// destroyed after ~Impl's body and before the command queue: a channel that still lives says that
/// the command went in the body, where the renderer goes too.
struct Owned {
    Owned(Seen& seen_, std::weak_ptr<Tegra::Control::ChannelState> channel_)
        : seen{seen_}, channel{std::move(channel_)} {}
    ~Owned() {
        ++seen.destroyed;
        seen.with_channel += channel.expired() ? 0 : 1;
    }

    Seen& seen;
    std::weak_ptr<Tegra::Control::ChannelState> channel;
};

} // Anonymous namespace

TEST_CASE("GPU commands nobody ran are destroyed while the GPU is still whole",
          "[video_core][headchi_queued_commands]") {
    ScopedSystemTestContext context;
    Core::System system;
    Seen seen;
    auto gpu = std::make_unique<Tegra::GPU>(system, true, false);
    // No Start: the commands stay queued, as they do once the GPU thread has stopped.
    for (int i = 0; i < 3; ++i) {
        auto owned = std::make_shared<Owned>(seen, gpu->AllocateChannel());
        gpu->RunInOrder([&seen, owned = std::move(owned)] { ++seen.run; });
    }

    // A close stops the GPU first and queues more until the services are gone: nothing is dropped yet.
    gpu->NotifyShutdown();
    gpu->RunInOrder([&seen, owned = std::make_shared<Owned>(seen, gpu->AllocateChannel())] {
        ++seen.run;
    });
    CHECK(seen.destroyed == 0);

    gpu.reset();
    CHECK(seen.destroyed == 4);
    CHECK(seen.with_channel == 4);
    CHECK(seen.run == 0);
}
