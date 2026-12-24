// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "audio_core/renderer/memory/pool_mapper.h"
#include "audio_core/renderer/sink/circular_buffer_sink_info.h"

using namespace AudioCore::Renderer;

TEST_CASE("A circular buffer sink starts, keeps its channels and stops", "[audio]") {
    const PoolMapper pool_mapper{nullptr, true};
    CircularBufferSinkInfo sink;
    SinkInfoBase::InParameter in{};
    in.type = SinkInfoBase::Type::CircularBufferSink;
    in.in_use = true;
    in.node_id = 7;
    in.circular_buffer.cpu_address = 0x10000;
    in.circular_buffer.size = 0x1000;
    in.circular_buffer.input_count = 2;
    in.circular_buffer.sample_count = 240;
    in.circular_buffer.inputs = {4, 5};

    BehaviorInfo::ErrorInfo error{};
    SinkInfoBase::OutStatus status{};
    sink.Update(error, status, in, pool_mapper);
    CHECK(sink.IsUsed());
    CHECK_FALSE(sink.ShouldSkip());
    CHECK(sink.GetNodeId() == 7);
    const auto& kept =
        *reinterpret_cast<const SinkInfoBase::CircularBufferInParameter*>(sink.GetParameter());
    CHECK(kept.inputs[0] == 4);
    CHECK(kept.inputs[1] == 5);

    // The game reads how far the recording is two updates later.
    for (int i = 0; i < 3; ++i) {
        sink.UpdateForCommandGeneration();
    }
    sink.Update(error, status, in, pool_mapper);
    CHECK(status.writeOffset == 2 * 240 * 2);

    in.in_use = false;
    sink.Update(error, status, in, pool_mapper);
    CHECK_FALSE(sink.IsUsed());
}
