// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <optional>

#include "input_common/helpers/dualsense_haptics.h"

struct RenHdcDualSenseDsp;

namespace InputCommon {

/// Every call is made by the driver's vibration thread. Only the USB samples are rendered on a
/// thread of SDL's, in AudioCallback.
class RenHDrumDualSense {
public:
    ~RenHDrumDualSense();

    bool Open(SDL_Gamepad* gamepad);
    bool Play(const Common::Input::VibrationStatus& vibration);
    /// Sends the Bluetooth report whose time has come, if any. False when the output is lost.
    bool Tick();
    /// When the next Bluetooth report is due, in SDL_GetTicksNS time. Nothing while none is.
    std::optional<u64> NextReport() const {
        return next_report;
    }

    bool UsesAudioDevice(SDL_AudioDeviceID device_id) const {
        return audio.UsesDevice(device_id);
    }

private:
    void Close();
    bool OpenBluetooth(SDL_Gamepad* gamepad);
    bool SendDueReport();
    static void SDLCALL AudioCallback(void* userdata, SDL_AudioStream* stream,
                                      int additional_amount, int total_amount);

    RenHdcDualSenseDsp* dsp{};
    DualSenseAudioStream audio;
    SDL_hid_device* hid{};
    std::optional<u64> next_report;
    u64 send_until{};
    std::atomic<bool> active{};
};

} // namespace InputCommon
