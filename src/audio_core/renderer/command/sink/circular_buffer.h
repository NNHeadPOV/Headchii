// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>

#include "audio_core/renderer/command/icommand.h"
#include "common/common_types.h"

namespace AudioCore::ADSP::AudioRenderer {
class CommandListProcessor;
}

namespace AudioCore::Renderer {

/**
 * Writes bytes into a circular buffer, going on at its start when its end is reached.
 *
 * @param size  - Size of the circular buffer. Need not be a multiple of what is written.
 * @param pos   - Where to write. Moved on by the bytes written.
 * @param bytes - The bytes to write.
 * @param write - Called with a position and the bytes that go there, never past the end.
 */
template <typename Write>
void WriteCircular(u32 size, u32& pos, std::span<const std::byte> bytes, Write&& write) {
    if (size == 0) {
        return;
    }
    pos %= size;
    while (!bytes.empty()) {
        const auto part{(std::min)(static_cast<std::size_t>(size - pos), bytes.size())};
        write(pos, bytes.first(part));
        bytes = bytes.subspan(part);
        pos = (pos + static_cast<u32>(part)) % size;
    }
}

/**
 * AudioRenderer command for sinking samples to a circular buffer.
 */
struct CircularBufferSinkCommand : ICommand {
    /**
     * Print this command's information to a string.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @param string    - The string to print into.
     */
    void Dump(const AudioRenderer::CommandListProcessor& processor, std::string& string) override;

    /**
     * Process this command.
     *
     * @param processor - The CommandListProcessor processing this command.
     */
    void Process(const AudioRenderer::CommandListProcessor& processor) override;

    /**
     * Verify this command's data is valid.
     *
     * @param processor - The CommandListProcessor processing this command.
     * @return True if the command is valid, otherwise false.
     */
    bool Verify(const AudioRenderer::CommandListProcessor& processor) override;

    /// Number of input mix buffers
    u32 input_count;
    /// Input mix buffer indexes
    std::array<s16, MaxChannels> inputs;
    /// Circular buffer address
    CpuAddr address;
    /// Circular buffer size. Not "size": that is the command's own length, in ICommand.
    u32 buffer_size;
    /// Current buffer offset
    u32 pos;
};

} // namespace AudioCore::Renderer
