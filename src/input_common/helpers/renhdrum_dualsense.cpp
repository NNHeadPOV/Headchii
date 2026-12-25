// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "input_common/helpers/renhdrum_dualsense.h"

#include <algorithm>
#include <array>

#include "input_common/drivers/renhdrum_api.h"

#include "common/logging.h"

namespace InputCommon {

RenHDrumDualSense::~RenHDrumDualSense() {
    Close();
}

void RenHDrumDualSense::Close() {
    active = false;
    next_report.reset();
    if (hid) {
        SDL_hid_close(hid);
        hid = nullptr;
    }
    audio.Close();
    if (dsp) {
        RenHDrum().dualsense_dsp_destroy(dsp);
    }
    dsp = nullptr;
}

bool RenHDrumDualSense::Open(SDL_Gamepad* gamepad) {
    if (dsp || !gamepad || SDL_GetGamepadVendor(gamepad) != 0x054C || !RenHDrum().Available()) {
        return false;
    }
    const auto product = SDL_GetGamepadProduct(gamepad);
    if (product != 0x0CE6 && product != 0x0DF2) {
        return false;
    }
    const auto connection = SDL_GetGamepadConnectionState(gamepad);
    const bool wired = connection == SDL_JOYSTICK_CONNECTION_WIRED;
    if (!wired && connection != SDL_JOYSTICK_CONNECTION_WIRELESS) {
        return false;
    }

    dsp = RenHDrum().dualsense_dsp_create(100, false);
    if (!dsp) {
        return false;
    }
    active = true;
    const bool opened = wired ? audio.Open(AudioCallback, this) : OpenBluetooth(gamepad);
    if (!opened || !SDL_RumbleGamepad(gamepad, 0, 0, 0)) {
        Close();
        return false;
    }
    LOG_INFO(Input, "RenHDrum: DualSense haptics over {}", wired ? "USB" : "Bluetooth");
    return true;
}

bool RenHDrumDualSense::Play(const Common::Input::VibrationStatus& vibration) {
    if (!active) {
        return false;
    }
    using Common::Input::VibrationSide;
    int result;
    if (vibration.side == VibrationSide::Both) {
        result = RenHDrum().dualsense_dsp_set_target(
            dsp, vibration.low_amplitude, vibration.low_frequency, vibration.high_amplitude,
            vibration.high_frequency, vibration.low_amplitude, vibration.low_frequency,
            vibration.high_amplitude, vibration.high_frequency);
    } else {
        result = RenHDrum().dualsense_dsp_set_half_target(
            dsp, vibration.side == VibrationSide::Right, vibration.low_amplitude,
            vibration.low_frequency, vibration.high_amplitude, vibration.high_frequency);
    }
    if (result != RENHDRUM_OK) {
        return false;
    }
    if (hid && !next_report &&
        (vibration.low_amplitude > 0.0f || vibration.high_amplitude > 0.0f)) {
        next_report = SDL_GetTicksNS();
    }
    return true;
}

void SDLCALL RenHDrumDualSense::AudioCallback(void* userdata, SDL_AudioStream* stream,
                                              int additional_amount, int) {
    auto& self = *static_cast<RenHDrumDualSense*>(userdata);
    constexpr int FrameBytes = 4 * static_cast<int>(sizeof(f32));
    constexpr int ChunkFrames = 256;
    std::array<f32, ChunkFrames * 4> chunk;
    int frames = additional_amount / FrameBytes;
    while (frames > 0) {
        const int count = std::min(frames, ChunkFrames);
        if (!self.active ||
            RenHDrum().dualsense_dsp_fill_f32(self.dsp, chunk.data(), count) != RENHDRUM_OK) {
            self.active = false;
            chunk.fill(0.0f);
        }
        if (!SDL_PutAudioStreamData(stream, chunk.data(), count * FrameBytes)) {
            self.active = false;
            return;
        }
        frames -= count;
    }
}

bool RenHDrumDualSense::OpenBluetooth(SDL_Gamepad* gamepad) {
    const char* path = SDL_GetGamepadPath(gamepad);
    if (!path || !*path) {
        return false;
    }
    hid = SDL_hid_open_path(path);
    if (!hid) {
        return false;
    }
    const auto* info = SDL_hid_get_device_info(hid);
    return info && info->vendor_id == SDL_GetGamepadVendor(gamepad) &&
           info->product_id == SDL_GetGamepadProduct(gamepad) &&
           info->bus_type != SDL_HID_API_BUS_USB;
}

bool RenHDrumDualSense::Tick() {
    if (next_report && !SendDueReport()) {
        active = false;
    }
    return active;
}

bool RenHDrumDualSense::SendDueReport() {
    constexpr u64 KeepSendingNs = 2'000'000'000;
    const u64 now = SDL_GetTicksNS();
    if (now < *next_report) {
        return true;
    }
    std::array<u8, RENHDRUM_DS5_BT_REPORT_SIZE> report;
    const int built = RenHDrum().dualsense_dsp_build_bt_report(
        dsp, RENHDRUM_DS5_BT_BUFFER_LENGTH_DEFAULT, report.data());
    if (built < 0) {
        return false;
    }
    if (built == 1) {
        send_until = now + KeepSendingNs;
    }
    if (now >= send_until) {
        // Silent for long enough. Play starts the reports again.
        next_report.reset();
        return true;
    }
    if (SDL_hid_write(hid, report.data(), report.size()) < RENHDRUM_DS5_BT_REPORT_SIZE) {
        LOG_WARNING(Input, "RenHDrum: DualSense Bluetooth write failed: {}", SDL_GetError());
        return false;
    }
    *next_report += RENHDRUM_DS5_BT_PERIOD_NS;
    const u64 after_write = SDL_GetTicksNS();
    if (*next_report <= after_write) {
        next_report = after_write + RENHDRUM_DS5_BT_PERIOD_NS;
    }
    return true;
}

} // namespace InputCommon
