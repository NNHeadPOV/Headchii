// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include "common/container/unordered_map.h"

#include <SDL3/SDL.h>

#include "common/common_types.h"
#include "common/threadsafe_queue.h"
#include "input_common/helpers/missed_joysticks.h"
#include "input_common/input_engine.h"

union SDL_Event;

namespace InputCommon {

class SDLJoystick;

using ButtonBindings =
    std::array<std::pair<Settings::NativeButton::Values, SDL_GamepadButton>, 20>;
using ZButtonBindings =
    std::array<std::pair<Settings::NativeButton::Values, SDL_GamepadAxis>, 2>;

class SDLDriver : public InputEngine {
public:
    /// Initializes and registers SDL device factories
    explicit SDLDriver(std::string input_engine_);

    /// Unregisters SDL device factories and shut them down.
    ~SDLDriver() override;

    void PumpEvents();

    /// Handle SDL_Events for joysticks from SDL_PollEvent
    void HandleGameControllerEvent(const SDL_Event& event);

    /// Get the nth joystick with the corresponding GUID
    std::shared_ptr<SDLJoystick> GetSDLJoystickBySDLID(SDL_JoystickID sdl_id);
    std::shared_ptr<SDLJoystick> GetSDLJoystickByGamepadID(SDL_JoystickID sdl_id);

    /**
     * Check how many identical joysticks (by guid) were connected before the one with sdl_id and so
     * tie it to a SDLJoystick with the same guid and that port
     */
    std::shared_ptr<SDLJoystick> GetSDLJoystickByGUID(const Common::UUID& guid, int port);
    std::shared_ptr<SDLJoystick> GetSDLJoystickByGUID(const std::string& guid, int port);

    std::vector<Common::ParamPackage> GetInputDevices() const override;

    ButtonMapping GetButtonMappingForDevice(const Common::ParamPackage& params) override;
    AnalogMapping GetAnalogMappingForDevice(const Common::ParamPackage& params) override;
    MotionMapping GetMotionMappingForDevice(const Common::ParamPackage& params) override;
    Common::Input::ButtonNames GetUIName(const Common::ParamPackage& params) const override;

    std::string GetHatButtonName(u8 direction_value) const override;
    u8 GetHatButtonId(const std::string& direction_name) const override;

    bool IsStickInverted(const Common::ParamPackage& params) override;

    Common::Input::DriverResult SetVibration(
        const PadIdentifier& identifier, const Common::Input::VibrationStatus& vibration) override;

    bool IsVibrationEnabled(const PadIdentifier& identifier) override;
    bool IsVibrationStreamed(const PadIdentifier& identifier) override;

private:
    void InitJoystick(SDL_JoystickID joystick_id);
    /// Opens the pads that SDL lists and the driver does not have (missed_joysticks.h). Once a
    /// second, on the thread that pumps the events.
    void OpenMissedJoysticks();
    void CloseJoystick(SDL_Joystick* sdl_joystick);

    /// Every place in joystick_map, copied, to call them without its lock
    std::vector<std::shared_ptr<SDLJoystick>> AllJoysticks() const;

    /// Copies the settings that SetVibration and the vibration thread use. Called on the thread
    /// that pumps the events, which is also the one that changes them.
    void ReadSettings();

    Common::ParamPackage BuildAnalogParamPackageForButton(int port, const Common::UUID& guid,
                                                          s32 axis, float value = 0.1f) const;
    Common::ParamPackage BuildButtonParamPackageForButton(int port, const Common::UUID& guid,
                                                          s32 button) const;

    Common::ParamPackage BuildHatParamPackageForButton(int port, const Common::UUID& guid, s32 hat,
                                                       u8 value) const;

    Common::ParamPackage BuildMotionParam(int port, const Common::UUID& guid) const;

    Common::ParamPackage BuildParamPackageForBinding(
        int port, const Common::UUID& guid, const SDL_GamepadBinding& binding) const;

    Common::ParamPackage BuildParamPackageForAnalog(PadIdentifier identifier, int axis_x,
                                                    int axis_y, float offset_x,
                                                    float offset_y) const;

    /// Returns the default button bindings list
    ButtonBindings GetDefaultButtonBinding(const std::shared_ptr<SDLJoystick>& joystick) const;

    /// Returns the button mappings from a single controller
    ButtonMapping GetSingleControllerMapping(const std::shared_ptr<SDLJoystick>& joystick,
                                             const ButtonBindings& switch_to_sdl_button,
                                             const ZButtonBindings& switch_to_sdl_axis) const;

    /// Returns the button mappings from two different controllers
    ButtonMapping GetDualControllerMapping(const std::shared_ptr<SDLJoystick>& joystick,
                                           const std::shared_ptr<SDLJoystick>& joystick2,
                                           const ButtonBindings& switch_to_sdl_button,
                                           const ZButtonBindings& switch_to_sdl_axis) const;

    /// Returns true if the button is on the left joycon
    bool IsButtonOnLeftSide(Settings::NativeButton::Values button) const;

    /// Map of GUID of a list of corresponding virtual Joysticks
    ::Common::unordered_map<Common::UUID, std::vector<std::shared_ptr<SDLJoystick>>> joystick_map;
    /// Unplugged pads that wait for ReleaseRetired (under joystick_map_mutex)
    std::vector<std::shared_ptr<SDLJoystick>> retired_joysticks;
    /// SDL, the devices and the input callbacks are not called while it is held.
    mutable std::mutex joystick_map_mutex;

    // The settings, from ReadSettings
    std::atomic<bool> dualsense_haptics_enabled{};
    std::atomic<bool> rumble_by_frequency{};
    std::atomic<u8> trigger_rumble_percent{};

    // The vibration thread. It alone opens, drives, stops and closes what the pads vibrate with,
    // and it closes the pads that were unplugged. SetVibration leaves the newest value of each side
    // on the joystick and wakes it. A newer value replaces one that was not sent yet.
    static constexpr u64 NoWake = ~u64{0};
    void RumbleLoop();
    /// Waits for a value or a request, or until `wake`, a time of SDL_GetTicksNS
    void WaitForWork(std::unique_lock<std::mutex>& lock, u64 wake);
    /// Does what is due on the haptics and closes what was unplugged. Returns when to come back.
    u64 DriveHaptics(const std::vector<SDL_AudioDeviceID>& removed_devices);
    /// Closes the unplugged pads that no other thread is using any more. False if some are left.
    bool ReleaseRetired();
    /// Needs to be called before SDL_QuitSubSystem.
    void CloseJoysticks();
    /// The pads whose DualSense haptics are open (only used by this thread)
    std::vector<std::shared_ptr<SDLJoystick>> haptics_devices;
#ifdef HAVE_RENHDRUM
    /// Drives the pads that RenHDrum plays. Returns when their next report is due.
    u64 PumpRenHDrum(bool enabled);
    std::atomic_bool renhdrum_enabled{};
    std::atomic_bool rumble_devices_changed{true};
    // (only used by this thread)
    std::vector<std::shared_ptr<SDLJoystick>> rumble_devices;
    bool single_dualsense{};
    bool steam_input{};
#endif

    void WakeRumbleThread();
    std::thread rumble_thread;
    /// Guards the queue below and the rumble_ fields of every SDLJoystick. No device is called and
    /// no lock but RenHDrumPad's own is taken while it is held.
    std::mutex rumble_queue_mutex;
    std::condition_variable rumble_cv;
    std::vector<std::shared_ptr<SDLJoystick>> rumble_waiting; ///< Joysticks with a value to send
    std::vector<SDL_AudioDeviceID> removed_audio_devices;     ///< Not yet seen by the thread
    bool rumble_kick{};
    bool rumble_stop{};

    /// (under SDL's joystick lock)
    MissedJoysticks missed_joysticks;
    u64 next_missed_check{}; ///< In SDL_GetTicks's time (only used by the pumping thread)

    std::atomic<bool> initialized = false;
    bool start_thread;
};
} // namespace InputCommon
