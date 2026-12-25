// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <span>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/renderer/command/resample/downmix_6ch_to_2ch.h"

namespace AudioCore::Renderer {

void DownMix6chTo2chCommand::Dump(
    [[maybe_unused]] const AudioRenderer::CommandListProcessor& processor, std::string& string) {
    string += fmt::format("DownMix6chTo2chCommand\n\tinputs:  ");
    for (u32 i = 0; i < MaxChannels; i++) {
        string += fmt::format("{:02X}, ", inputs[i]);
    }
    string += "\n\toutputs: ";
    for (u32 i = 0; i < MaxChannels; i++) {
        string += fmt::format("{:02X}, ", outputs[i]);
    }
    string += "\n";
}

void DownMix6chTo2chCommand::Process(const AudioRenderer::CommandListProcessor& processor) {
    // The game chooses the mix buffers. One that does not exist is read as silence and is not
    // written.
    const auto mix_buffer = [&processor](s16 index) -> std::span<s32> {
        if (index < 0 || static_cast<u32>(index) >= processor.buffer_count) {
            return {};
        }
        const auto offset{static_cast<std::size_t>(index) * processor.sample_count};
        if (offset + processor.sample_count > processor.mix_buffers.size()) {
            return {};
        }
        return processor.mix_buffers.subspan(offset, processor.sample_count);
    };
    const auto sample = [](std::span<const s32> buffer, u32 i) {
        return buffer.empty() ? 0 : buffer[i];
    };

    const auto in_front_left{mix_buffer(inputs[0])};
    const auto in_front_right{mix_buffer(inputs[1])};
    const auto in_center{mix_buffer(inputs[2])};
    const auto in_lfe{mix_buffer(inputs[3])};
    const auto in_back_left{mix_buffer(inputs[4])};
    const auto in_back_right{mix_buffer(inputs[5])};

    const auto out_front_left{mix_buffer(outputs[0])};
    const auto out_front_right{mix_buffer(outputs[1])};
    const auto out_center{mix_buffer(outputs[2])};
    const auto out_lfe{mix_buffer(outputs[3])};
    const auto out_back_left{mix_buffer(outputs[4])};
    const auto out_back_right{mix_buffer(outputs[5])};

    for (u32 i = 0; i < processor.sample_count; i++) {
        const auto left_sample{(sample(in_front_left, i) * down_mix_coeff[0] +
                                sample(in_center, i) * down_mix_coeff[1] +
                                sample(in_lfe, i) * down_mix_coeff[2] +
                                sample(in_back_left, i) * down_mix_coeff[3])
                                   .to_int()};

        const auto right_sample{(sample(in_front_right, i) * down_mix_coeff[0] +
                                 sample(in_center, i) * down_mix_coeff[1] +
                                 sample(in_lfe, i) * down_mix_coeff[2] +
                                 sample(in_back_right, i) * down_mix_coeff[3])
                                    .to_int()};

        if (!out_front_left.empty()) {
            out_front_left[i] = left_sample;
        }
        if (!out_front_right.empty()) {
            out_front_right[i] = right_sample;
        }
    }

    std::ranges::fill(out_center, 0);
    std::ranges::fill(out_lfe, 0);
    std::ranges::fill(out_back_left, 0);
    std::ranges::fill(out_back_right, 0);
}

bool DownMix6chTo2chCommand::Verify(const AudioRenderer::CommandListProcessor& processor) {
    return true;
}

} // namespace AudioCore::Renderer
