// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <numbers>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "common/logging.h"
#include "common/math_util.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/shutdown_watch.h"
#include "common/thread.h"
#include "common/vector_math.h"
#include "input_common/drivers/sdl_driver.h"
#include "input_common/helpers/dualsense_haptics.h"
#include "input_common/helpers/rumble_mapping.h"
#ifdef HAVE_RENHDRUM
#include "input_common/drivers/renhdrum_api.h"
#include "input_common/drivers/renhdrum_pad.h"
#endif

namespace InputCommon {

namespace {
Common::UUID GetGUID(SDL_Joystick* joystick) {
    const SDL_GUID guid = SDL_GetJoystickGUID(joystick);
    std::array<u8, 16> data{};
    std::memcpy(data.data(), guid.data, sizeof(data));
    // Clear controller name crc
    std::memset(data.data() + 2, 0, sizeof(u16));
    return Common::UUID{data};
}

using GamepadBindings = std::vector<SDL_GamepadBinding>;

SDL_GamepadBinding EmptyBinding() {
    SDL_GamepadBinding binding{};
    binding.input_type = SDL_GAMEPAD_BINDTYPE_NONE;
    return binding;
}

GamepadBindings GetBindings(SDL_Gamepad* controller) {
    if (controller == nullptr) {
        return {};
    }

    int binding_count = 0;
    SDL_GamepadBinding** bindings = SDL_GetGamepadBindings(controller, &binding_count);
    if (bindings == nullptr) {
        return {};
    }

    GamepadBindings cached_bindings{};
    cached_bindings.reserve(static_cast<std::size_t>(binding_count));
    for (int i = 0; i < binding_count; ++i) {
        if (const auto* current = bindings[i]) {
            cached_bindings.emplace_back(*current);
        }
    }
    SDL_free(bindings);
    return cached_bindings;
}

template <typename Predicate>
SDL_GamepadBinding FindBinding(const GamepadBindings& bindings, Predicate matches) {
    const auto it = std::find_if(bindings.begin(), bindings.end(), matches);
    return it != bindings.end() ? *it : EmptyBinding();
}

SDL_GamepadBinding GetBindingForButton(const GamepadBindings& bindings, SDL_GamepadButton button) {
    return FindBinding(bindings, [button](const SDL_GamepadBinding& current) {
        return current.output_type == SDL_GAMEPAD_BINDTYPE_BUTTON &&
               current.output.button == static_cast<SDL_GamepadButton>(button);
    });
}

SDL_GamepadBinding GetBindingForAxis(const GamepadBindings& bindings, SDL_GamepadAxis axis) {
    return FindBinding(bindings, [axis](const SDL_GamepadBinding& current) {
        return current.output_type == SDL_GAMEPAD_BINDTYPE_AXIS &&
               current.output.axis.axis == static_cast<SDL_GamepadAxis>(axis);
    });
}

bool IsWiredDualSense(SDL_Gamepad* gamepad) {
    return SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_PS5 &&
           SDL_GetGamepadConnectionState(gamepad) == SDL_JOYSTICK_CONNECTION_WIRED;
}

int CountWiredDualSenses() {
    int gamepad_count = 0;
    SDL_JoystickID* gamepads = SDL_GetGamepads(&gamepad_count);
    int count = 0;
    for (int i = 0; gamepads != nullptr && i < gamepad_count; ++i) {
        SDL_Gamepad* gamepad = SDL_GetGamepadFromID(gamepads[i]);
        if (gamepad != nullptr && IsWiredDualSense(gamepad)) {
            ++count;
        }
    }
    SDL_free(gamepads);
    return count;
}

/// The newest value of each side of the emulated controller, left first, where there is one.
using RumbleSides = std::array<std::optional<Common::Input::VibrationStatus>, 2>;

RumbleSides SplitSides(const Common::Input::VibrationStatus& vibration) {
    using Common::Input::VibrationSide;
    RumbleSides sides;
    if (vibration.side != VibrationSide::Right) {
        sides[0] = vibration;
        sides[0]->side = VibrationSide::Left;
    }
    if (vibration.side != VibrationSide::Left) {
        sides[1] = vibration;
        sides[1]->side = VibrationSide::Right;
    }
    return sides;
}
} // Anonymous namespace

static bool SDLEventWatcher(void* user_data, SDL_Event* event) {
    auto* const sdl_state = static_cast<SDLDriver*>(user_data);

    sdl_state->HandleGameControllerEvent(*event);

    return true;
}

/// One connection of a controller, or the place kept for one that is not connected (no handles).
/// The handles stay the same for the life of the object: a controller that comes back gets a new
/// object. A thread that still uses the old one keeps its handles open and never reaches the new.
class SDLJoystick {
public:
    SDLJoystick(Common::UUID guid_, int port_, SDL_Joystick* joystick,
                                SDL_Gamepad* game_controller)
                : guid{guid_}, port{port_}, sdl_joystick{joystick, &SDL_CloseJoystick},
                    sdl_controller{game_controller, &SDL_CloseGamepad} {
#ifdef HAVE_RENHDRUM
        renhdrum.Connect(game_controller);
#endif
        // Asked once, on the thread that connects the pad: the game's thread then reads the answers
        // without SDL's joystick lock.
        is_dualsense = game_controller != nullptr &&
                       SDL_GetGamepadType(game_controller) == SDL_GAMEPAD_TYPE_PS5;
        can_rumble = joystick != nullptr &&
                     SDL_GetBooleanProperty(SDL_GetJoystickProperties(joystick),
                                            SDL_PROP_JOYSTICK_CAP_RUMBLE_BOOLEAN, false);
        EnableMotion();
    }

    void EnableMotion() {
        if (!sdl_controller) {
            return;
        }
        SDL_Gamepad* controller = sdl_controller.get();
        if (HasMotion()) {
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_ACCEL, false);
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_GYRO, false);
        }
        has_accel = SDL_GamepadHasSensor(controller, SDL_SENSOR_ACCEL);
        has_gyro = SDL_GamepadHasSensor(controller, SDL_SENSOR_GYRO);
        if (has_accel) {
            if (!SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_ACCEL, true)) {
                LOG_WARNING(Input, "Failed to enable accelerometer sensor: {}", SDL_GetError());
            }
        }
        if (has_gyro) {
            if (!SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_GYRO, true)) {
                LOG_WARNING(Input, "Failed to enable gyroscope sensor: {}", SDL_GetError());
            }
        }

        // EnableMotion is also called to recover a stalled sensor, so only log when the reported
        // capabilities actually change instead of on every restart.
        if (!motion_capabilities_logged || logged_accel != has_accel || logged_gyro != has_gyro) {
            LOG_INFO(Input, "Controller motion capabilities: accel={} gyro={}", has_accel,
                     has_gyro);
            motion_capabilities_logged = true;
            logged_accel = has_accel;
            logged_gyro = has_gyro;
        }
    }

    bool HasMotion() const {
        return has_gyro || has_accel;
    }

    bool UpdateMotion(SDL_GamepadSensorEvent event) {
        constexpr float gravity_constant = 9.80665f;
        std::scoped_lock lock{mutex};
        const u64 sensor_timestamp = event.sensor_timestamp != 0 ? event.sensor_timestamp
                                                                 : event.timestamp;

        if (last_motion_update == 0) {
            last_motion_update = sensor_timestamp;
            return false;
        }
        if (sensor_timestamp < last_motion_update) {
            // The sensor clock went back (a reconnected controller starts it again from zero).
            // Follow it instead of dropping every report until it passes the old value.
            last_motion_update = sensor_timestamp;
            return false;
        }

        // SDL3 reports sensor timestamps in nanoseconds, while the input stack expects
        // delta timestamps in microseconds.
        const u64 time_difference = (sensor_timestamp - last_motion_update) / 1000;
        last_motion_update = sensor_timestamp;
        switch (event.sensor) {
        case SDL_SENSOR_ACCEL: {
            motion.accel_x = -event.data[0] / gravity_constant;
            motion.accel_y = event.data[2] / gravity_constant;
            motion.accel_z = -event.data[1] / gravity_constant;
            break;
        }
        case SDL_SENSOR_GYRO: {
            motion.gyro_x = event.data[0] / (f32(std::numbers::pi_v<float>) * 2);
            motion.gyro_y = -event.data[2] / (f32(std::numbers::pi_v<float>) * 2);
            motion.gyro_z = event.data[1] / (f32(std::numbers::pi_v<float>) * 2);
            break;
        }
        }

        // Ignore duplicated timestamps
        if (time_difference == 0) {
            return false;
        }

        // Motion data is invalid
        if (motion.accel_x == 0 && motion.gyro_x == 0 && motion.accel_y == 0 &&
            motion.gyro_y == 0 && motion.accel_z == 0 && motion.gyro_z == 0) {
            if (motion_error_count++ < motion_restart_threshold) {
                return false;
            }
            // Try restarting the sensor. Back off exponentially so a sensor that keeps reporting
            // zeros (observed on the Steam Deck) isn't toggled several times a
            // second for the whole session.
            motion_error_count = 0;
            motion_restart_threshold =
                std::min(motion_restart_threshold * 2, MaxMotionRestartThreshold);
            EnableMotion();
            return false;
        }

        motion_error_count = 0;
        motion_restart_threshold = InitialMotionRestartThreshold;
        motion.delta_timestamp = time_difference;
        return true;
    }

    const BasicMotion& GetMotion() const {
        return motion;
    }

    // What the vibration thread has not sent yet: the newest value of each side, and the earliest
    // time of the next send (SDL_GetTicksNS). All under SDLDriver::rumble_queue_mutex.
    RumbleSides rumble_pending{};
    u64 rumble_next_send{};
    bool rumble_listed{};

    /// Shortest time between two sends to this pad, in nanoseconds. A wireless pad shares its radio
    /// link with the input reports, so it gets fewer output reports than a wired one.
    u64 RumbleInterval() const {
        constexpr u64 wired = 8'000'000;
        constexpr u64 wireless = 20'000'000;
        return SDL_GetJoystickConnectionState(sdl_joystick.get()) ==
                       SDL_JOYSTICK_CONNECTION_WIRELESS
                   ? wireless
                   : wired;
    }

    bool CanRumble() const {
        return can_rumble;
    }

    /// Marks an unplugged pad: from here on nothing more is sent to it.
    void Retire() {
        retired = true;
#ifdef HAVE_RENHDRUM
        renhdrum.Connect(nullptr);
#endif
    }

    bool IsConnected() const {
        return sdl_joystick != nullptr && !retired;
    }

    /// Plays the new values of one side or of both with one update of the motors.
    void PlayStandard(const RumbleSides& sides, bool map_by_frequency) {
        const auto& newest = sides[0] ? sides[0] : sides[1];
        if (!newest) {
            return;
        }
        const bool linear = newest->type == Common::Input::VibrationAmplificationType::Linear;
        RumblePlay(sides, HasHDRumble() ? 1.0f : linear ? 0.5f : 0.35f, map_by_frequency);
    }

    /// Stops the motors, those in the triggers too, and forgets both sides.
    void StopStandard() {
        std::scoped_lock lock{rumble_mutex};
        side_vibrations = {};
        if (sdl_controller) {
            SDL_RumbleGamepad(sdl_controller.get(), 0, 0, 0);
            if (triggers_rumbling) {
                SDL_RumbleGamepadTriggers(sdl_controller.get(), 0, 0, 0);
                triggers_rumbling = false;
            }
        } else if (sdl_joystick) {
            SDL_RumbleJoystick(sdl_joystick.get(), 0, 0, 0);
        }
    }

    /// Stops whatever this pad plays and closes the haptics. Only the vibration thread calls this.
    void Silence() {
#ifdef HAVE_RENHDRUM
        renhdrum.Pump(false, false, false);
#endif
        CloseHaptics();
        StopStandard();
    }

    /// Plays the triggers with the strength that came with the values.
    bool RumblePlay(const RumbleSides& sides, f32 curve_factor, bool map_by_frequency) {
        constexpr u32 rumble_max_duration_ms = 2000;
        const auto& newest = sides[0] ? sides[0] : sides[1];
        if (!newest) {
            return true;
        }
        std::scoped_lock lock{rumble_mutex};
#ifdef HAVE_RENHDRUM
        // RenHDrum took the pad over since this value was asked for (see PumpRumble).
        if (renhdrum.IsActive()) {
            return true;
        }
#endif
        // Both sides of the emulated controller can land on this pad. Keep each side's latest
        // vibration and play the stronger of the two on each motor, so one side doesn't
        // overwrite the other.
        for (std::size_t i = 0; i < sides.size(); ++i) {
            if (sides[i]) {
                side_vibrations[i] = *sides[i];
            }
        }
        const auto map = map_by_frequency ? MapRumbleByFrequency : MapRumbleByBand;
        const MotorStrengths left = map(side_vibrations[0], curve_factor);
        const MotorStrengths right = map(side_vibrations[1], curve_factor);
        const auto low_amplitude = static_cast<u16>((std::max)(left.low, right.low) * 0xFFFF);
        const auto high_amplitude = static_cast<u16>((std::max)(left.high, right.high) * 0xFFFF);

        if (sdl_controller) {
            const bool rumbled = SDL_RumbleGamepad(sdl_controller.get(), low_amplitude,
                                                   high_amplitude, rumble_max_duration_ms);
            // After the body motors: on Windows with raw input, SDL plays trigger rumble through
            // Windows.Gaming.Input, which sets all four motors at once from the values SDL kept
            // from the last SDL_RumbleGamepad. Sent first, it played the previous update's body
            // rumble over the one XInput had just set.
            TriggerRumblePlay(left.high, right.high, newest->trigger_percent.value_or(0),
                              rumble_max_duration_ms);
            return rumbled;
        } else if (sdl_joystick) {
            return SDL_RumbleJoystick(sdl_joystick.get(), low_amplitude, high_amplitude,
                                      rumble_max_duration_ms);
        }

        return false;
    }

    /// On controllers with motors in their triggers, plays each side's light (high band) rumble
    /// on its trigger too, the left side on the left trigger and the right side on the right one,
    /// at `percent` strength: Settings::values.trigger_rumble_strength when the vibration was asked
    /// for. Under rumble_mutex.
    void TriggerRumblePlay(f32 left_high, f32 right_high, int percent, u32 duration_ms) {
        if (percent == 0 && !triggers_rumbling) {
            return;
        }
        SDL_Gamepad* const gamepad = sdl_controller.get();
        const bool has_trigger_rumble = SDL_GetBooleanProperty(
            SDL_GetGamepadProperties(gamepad), SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false);
        if (!trigger_rumble_logged) {
            trigger_rumble_logged = true;
            LOG_INFO(Input, "{}: trigger rumble {}", GetControllerName(),
                     has_trigger_rumble ? "available" : "not available");
        }
        if (!has_trigger_rumble) {
            triggers_rumbling = false;
            return;
        }
        const f32 scale = static_cast<f32>(percent) / 100.0f;
        const auto to_motor = [scale](f32 high) {
            return static_cast<u16>(std::clamp(high * scale, 0.0f, 1.0f) * 0xFFFF);
        };
        const u16 left_trigger = to_motor(left_high);
        const u16 right_trigger = to_motor(right_high);
        SDL_RumbleGamepadTriggers(gamepad, left_trigger, right_trigger, duration_ms);
        // (switched off in the menu while rumbling: one more call stops the triggers)
        triggers_rumbling = left_trigger != 0 || right_trigger != 0;
    }

    // The DualSense haptics. Only the vibration thread calls these four functions, which open,
    // drive and close the audio or HID device.

    /// Plays the vibration on the DualSense haptics. Returns false when the controller uses
    /// standard rumble instead. `allowed`: the setting is on and RenHDrum doesn't drive the pads.
    bool DualSensePlay(const Common::Input::VibrationStatus& vibration, bool allowed) {
        if (!allowed) {
            CloseHaptics();
            last_haptics_open_attempt.reset();
            return false;
        }
        if (!haptics.IsOpen()) {
            // A stop opens nothing.
            if ((vibration.low_amplitude == 0.0f && vibration.high_amplitude == 0.0f) ||
                !OpenHaptics()) {
                return false;
            }
        }
        haptics.SetVibration(vibration);
        return true;
    }

    /// Sends the Bluetooth haptics report whose time has come, if any. Returns when the next one is
    /// due, in SDL_GetTicksNS time, or nothing while none is.
    std::optional<u64> SendDueHaptics() {
        const auto next = haptics.SendDueReport();
        haptics_open = haptics.IsOpen();
        return next;
    }

    void CloseHaptics() {
        haptics.Close();
        haptics_open = false;
    }

    /// Closes the haptics when their audio device is removed: SDL keeps feeding the stream to a
    /// silent zombie device, so standard rumble takes over until the device can be opened again.
    void CloseHapticsOnDevice(SDL_AudioDeviceID device_id) {
#ifdef HAVE_RENHDRUM
        renhdrum.AudioRemoved(device_id);
#endif
        if (haptics.UsesDevice(device_id)) {
            LOG_INFO(Input, "DualSense haptics audio device removed, using standard rumble");
            CloseHaptics();
        }
    }

    /// Whether the haptics that DualSensePlay opened are open. Any thread can ask.
    bool IsDualSenseOpen() const {
        return haptics_open;
    }

    /// Whether the pad plays every vibration as a signal, not with motors. Any thread can ask.
    bool IsHapticsOpen() const {
#ifdef HAVE_RENHDRUM
        if (renhdrum.IsActive()) {
            return true;
        }
#endif
        return haptics_open;
    }

    bool HasHDRumble() const {
        constexpr Uint16 valve_vendor_id = 0x28DE;
        const auto is_known_hd_type = [](SDL_GamepadType type) {
            return type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO ||
                   type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
                   type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT ||
                   type == SDL_GAMEPAD_TYPE_PS5;
        };

        // Valve hardware doesn't have any enums in SDL, so we have to support it manually.
        // Since they have HD rumble, we can assume that all their hardware supports it, even if we can't detect the exact type.
        if (sdl_controller) {
            if (is_known_hd_type(SDL_GetGamepadType(sdl_controller.get())) ||
                SDL_GetGamepadVendor(sdl_controller.get()) == valve_vendor_id) {
                return true;
            }
        }

        if (sdl_joystick) {
            if (SDL_GetJoystickVendor(sdl_joystick.get()) == valve_vendor_id) {
                return true;
            }
        }

        return false;
    }

    /**
     * The Pad identifier of the joystick
     */
    const PadIdentifier GetPadIdentifier() const {
        return {
            .guid = guid,
            .port = static_cast<std::size_t>(port),
            .pad = 0,
        };
    }

    /**
     * The guid of the joystick
     */
    const Common::UUID& GetGUID() const {
        return guid;
    }

    /**
     * The number of joystick from the same type that were connected before this joystick
     */
    int GetPort() const {
        return port;
    }

    SDL_Joystick* GetSDLJoystick() const {
        return sdl_joystick.get();
    }

    SDL_Gamepad* GetSDLGameController() const {
        return sdl_controller.get();
    }

#ifdef HAVE_RENHDRUM
    RenHDrumPad renhdrum;

    void PumpRumble(bool enabled, bool single_dualsense, bool steam_input, bool map_by_frequency) {
        const bool was_active = renhdrum.IsActive();
        if (enabled && !was_active && haptics.IsOpen()) {
            CloseHaptics();
            last_haptics_open_attempt.reset();
        }
        const auto fallback = renhdrum.Pump(enabled, single_dualsense, steam_input);
        if (!was_active && renhdrum.IsActive()) {
            // A standard value that is on its way either plays before this stop or sees RenHDrum
            // active and doesn't play.
            StopStandard();
        }
        PlayStandard(fallback, map_by_frequency);
    }
#endif

    bool IsJoyconLeft() const {
        const std::string controller_name = GetControllerName();
        if (std::strstr(controller_name.c_str(), "Joy-Con Left") != nullptr) {
            return true;
        }
        if (std::strstr(controller_name.c_str(), "Joy-Con (L)") != nullptr) {
            return true;
        }
        return false;
    }

    bool IsJoyconRight() const {
        const std::string controller_name = GetControllerName();
        if (std::strstr(controller_name.c_str(), "Joy-Con Right") != nullptr) {
            return true;
        }
        if (std::strstr(controller_name.c_str(), "Joy-Con (R)") != nullptr) {
            return true;
        }
        return false;
    }

    Common::Input::BatteryLevel GetBatteryLevel(SDL_PowerState battery_level, int percent) {
        if (battery_level == SDL_POWERSTATE_CHARGING) {
            return Common::Input::BatteryLevel::Charging;
        }

        if (percent >= 0 && percent <= 100) {
            if (percent <= 5) {
                return Common::Input::BatteryLevel::Empty;
            }
            if (percent <= 20) {
                return Common::Input::BatteryLevel::Critical;
            }
            if (percent <= 40) {
                return Common::Input::BatteryLevel::Low;
            }
            if (percent <= 70) {
                return Common::Input::BatteryLevel::Medium;
            }
            return Common::Input::BatteryLevel::Full;
        }

        switch (battery_level) {
        case SDL_POWERSTATE_ON_BATTERY:
            return Common::Input::BatteryLevel::Medium;
        case SDL_POWERSTATE_NO_BATTERY:
            return Common::Input::BatteryLevel::None;
        case SDL_POWERSTATE_CHARGED:
            return Common::Input::BatteryLevel::Full;
        case SDL_POWERSTATE_ERROR:
        case SDL_POWERSTATE_UNKNOWN:
        default:
            return Common::Input::BatteryLevel::None;
        }
    }

    std::string GetControllerName() const {
        if (sdl_controller) {
            switch (SDL_GetGamepadType(sdl_controller.get())) {
            case SDL_GAMEPAD_TYPE_XBOX360:
                return "Xbox 360 Controller";
            case SDL_GAMEPAD_TYPE_XBOXONE:
                return "Xbox One Controller";
            case SDL_GAMEPAD_TYPE_PS3:
                return "DualShock 3 Controller";
            case SDL_GAMEPAD_TYPE_PS4:
                return "DualShock 4 Controller";
            case SDL_GAMEPAD_TYPE_PS5:
                return "DualSense Controller";
            default:
                break;
            }
            const auto name = SDL_GetGamepadName(sdl_controller.get());
            if (name) {
                return name;
            }
        }

        if (sdl_joystick) {
            const auto name = SDL_GetJoystickName(sdl_joystick.get());
            if (name) {
                return name;
            }
        }

        return "Unknown";
    }

private:
    /// Opens the haptics of a DualSense. Returns false when it uses standard rumble.
    bool OpenHaptics() {
        if (!is_dualsense) {
            return false;
        }
        // The audio device can show up after the gamepad, so retry occasionally instead of
        // enumerating audio devices on every rumble call
        constexpr u64 retry_interval_ms = 5000;
        const u64 now = SDL_GetTicks();
        if (last_haptics_open_attempt && now - *last_haptics_open_attempt < retry_interval_ms) {
            return false;
        }
        last_haptics_open_attempt = now;

        // USB haptics use the controller's 4-channel audio device (limited to one wired
        // DualSense because SDL does not associate audio endpoints with gamepads). Bluetooth
        // DualSense controllers use HID output report 0x32 on their own HID path.
        const SDL_JoystickConnectionState connection =
            SDL_GetGamepadConnectionState(sdl_controller.get());
        if (connection == SDL_JOYSTICK_CONNECTION_WIRED) {
            if (CountWiredDualSenses() != 1 || !haptics.Open()) {
                return false;
            }
        } else if (connection == SDL_JOYSTICK_CONNECTION_WIRELESS) {
            const char* const path = SDL_GetGamepadPath(sdl_controller.get());
            if (path == nullptr || *path == '\0' || !haptics.OpenBluetooth(path)) {
                return false;
            }
        } else {
            return false;
        }
        haptics_open = true;

        // Stop any rumble emulation so it doesn't play on top of the haptics stream
        StopStandard();
        return true;
    }

    Common::UUID guid;
    int port;
    std::unique_ptr<SDL_Joystick, decltype(&SDL_CloseJoystick)> sdl_joystick;
    std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)> sdl_controller;
    mutable std::mutex mutex;

    u64 last_motion_update{};
    static constexpr std::size_t InitialMotionRestartThreshold = 200;
    static constexpr std::size_t MaxMotionRestartThreshold = 200 * 64;
    std::size_t motion_error_count{};
    std::size_t motion_restart_threshold{InitialMotionRestartThreshold};
    bool motion_capabilities_logged{false};
    bool logged_accel{false};
    bool logged_gyro{false};
    bool has_gyro{false};
    bool has_accel{false};
    std::atomic<bool> retired{false};
    bool can_rumble{false};
    bool is_dualsense{false};
    BasicMotion motion;

    // (the first two are only used by the vibration thread)
    DualSenseHaptics haptics;
    std::optional<u64> last_haptics_open_attempt;
    std::atomic<bool> haptics_open{false};

    std::mutex rumble_mutex;
    std::array<Common::Input::VibrationStatus, 2> side_vibrations{};
    bool triggers_rumbling{};      // (under rumble_mutex)
    bool trigger_rumble_logged{};  // (under rumble_mutex)
};

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGUID(const Common::UUID& guid, int port) {
    std::scoped_lock lock{joystick_map_mutex};
    auto& joysticks = joystick_map[guid];
    const auto index = static_cast<std::size_t>((std::max)(port, 0));
    while (joysticks.size() <= index) {
        joysticks.emplace_back(std::make_shared<SDLJoystick>(
            guid, static_cast<int>(joysticks.size()), nullptr, nullptr));
    }
    return joysticks[index];
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGUID(const std::string& guid, int port) {
    return GetSDLJoystickByGUID(Common::UUID{guid}, port);
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickBySDLID(SDL_JoystickID sdl_id) {
    auto sdl_joystick = SDL_GetJoystickFromID(sdl_id);
    if (sdl_joystick == nullptr) {
        return nullptr;
    }
    const auto guid = GetGUID(sdl_joystick);

    std::scoped_lock lock{joystick_map_mutex};
    const auto map_it = joystick_map.find(guid);

    if (map_it == joystick_map.end()) {
        return nullptr;
    }

    const auto vec_it = std::find_if(map_it->second.begin(), map_it->second.end(),
                                     [&sdl_joystick](const auto& joystick) {
                                         return joystick->GetSDLJoystick() == sdl_joystick;
                                     });

    if (vec_it == map_it->second.end()) {
        return nullptr;
    }

    return *vec_it;
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGamepadID(SDL_JoystickID sdl_id) {
    auto* const sdl_gamepad = SDL_GetGamepadFromID(sdl_id);
    if (sdl_gamepad == nullptr) {
        return nullptr;
    }

    auto* const sdl_joystick = SDL_GetGamepadJoystick(sdl_gamepad);
    if (sdl_joystick == nullptr) {
        return nullptr;
    }

    const auto guid = GetGUID(sdl_joystick);

    std::scoped_lock lock{joystick_map_mutex};
    const auto map_it = joystick_map.find(guid);
    if (map_it == joystick_map.end()) {
        return nullptr;
    }

    const auto vec_it = std::find_if(map_it->second.begin(), map_it->second.end(),
                                     [sdl_joystick, sdl_gamepad](const auto& joystick) {
                                         return joystick->GetSDLJoystick() == sdl_joystick ||
                                                joystick->GetSDLGameController() == sdl_gamepad;
                                     });

    if (vec_it == map_it->second.end()) {
        return nullptr;
    }

    return *vec_it;
}

void SDLDriver::InitJoystick(SDL_JoystickID joystick_id) {
#ifdef HAVE_RENHDRUM
    // (after the joystick is in the map, on every way out)
    SCOPE_EXIT {
        rumble_devices_changed = true;
    };
#endif
    // SDL's events come with this lock held. The driver's constructor opens the pads that are there
    // already, while the event of one of them can arrive on another thread: one after the other,
    // and each pad once.
    SDL_LockJoysticks();
    SCOPE_EXIT {
        SDL_UnlockJoysticks();
    };
    if (GetSDLJoystickBySDLID(joystick_id)) {
        return;
    }
    SDL_Joystick* sdl_joystick = SDL_OpenJoystick(joystick_id);
    SDL_Gamepad* sdl_gamecontroller = nullptr;
    int battery_percent = -1;
    SDL_PowerState battery_state = SDL_POWERSTATE_UNKNOWN;

    if (SDL_IsGamepad(joystick_id)) {
        sdl_gamecontroller = SDL_OpenGamepad(joystick_id);
    }
    // (for the ways out below on which no SDLJoystick takes it)
    auto gamepad_guard = SCOPE_GUARD {
        if (sdl_gamecontroller) {
            SDL_CloseGamepad(sdl_gamecontroller);
        }
    };

    if (!sdl_joystick) {
        LOG_ERROR(Input, "Failed to open joystick {}", joystick_id);
        return;
    }

    battery_state = SDL_GetJoystickPowerInfo(sdl_joystick, &battery_percent);

    const auto guid = GetGUID(sdl_joystick);

    if (Settings::values.enable_joycon_driver) {
        if (guid.uuid[5] == 0x05 && guid.uuid[4] == 0x7e &&
            (guid.uuid[8] == 0x06 || guid.uuid[8] == 0x07)) {
            LOG_WARNING(Input, "Preferring joycon driver for device index {}", joystick_id);
            SDL_CloseJoystick(sdl_joystick);
            missed_joysticks.LeaveAlone(joystick_id);
            return;
        }
    }

    if (Settings::values.enable_procon_driver) {
        if (guid.uuid[5] == 0x05 && guid.uuid[4] == 0x7e && guid.uuid[8] == 0x09) {
            LOG_WARNING(Input, "Preferring joycon driver for device index {}", joystick_id);
            SDL_CloseJoystick(sdl_joystick);
            missed_joysticks.LeaveAlone(joystick_id);
            return;
        }
    }

    // The first place without a controller is this one's. Only this function and CloseJoystick
    // change a place that exists, both under SDL's joystick lock, so it is still free when the
    // controller goes in below. SDL and the callbacks are called without the map's lock, which the
    // game's thread takes for every vibration.
    std::size_t port = 0;
    {
        std::scoped_lock lock{joystick_map_mutex};
        auto& joysticks = joystick_map[guid];
        while (port < joysticks.size() && joysticks[port]->GetSDLJoystick() != nullptr) {
            ++port;
        }
        if (port == joysticks.size()) {
            joysticks.emplace_back(
                std::make_shared<SDLJoystick>(guid, static_cast<int>(port), nullptr, nullptr));
        }
    }
    const auto joystick = std::make_shared<SDLJoystick>(guid, static_cast<int>(port), sdl_joystick,
                                                        sdl_gamecontroller);
    gamepad_guard.Cancel();
    PreSetController(joystick->GetPadIdentifier());
    joystick->EnableMotion();
    {
        std::scoped_lock lock{joystick_map_mutex};
        joystick_map[guid][port] = joystick;
    }
    SetBattery(joystick->GetPadIdentifier(),
               joystick->GetBatteryLevel(battery_state, battery_percent));
}

void SDLDriver::CloseJoystick(SDL_Joystick* sdl_joystick) {
    if (sdl_joystick == nullptr) {
        return;
    }
    const auto guid = GetGUID(sdl_joystick);

    {
        std::scoped_lock lock{joystick_map_mutex};
        const auto map_it = joystick_map.find(guid);
        if (map_it == joystick_map.end()) {
            return;
        }
        const auto place = std::ranges::find_if(map_it->second, [&](const auto& joystick) {
            return joystick->GetSDLJoystick() == sdl_joystick;
        });
        if (place == map_it->second.end()) {
            return;
        }
        // Another thread may be using it. Leave an empty place here. The vibration thread closes
        // the pad in ReleaseRetired, once nobody uses it.
        auto empty = std::make_shared<SDLJoystick>(guid, (*place)->GetPort(), nullptr, nullptr);
        (*place)->Retire();
        retired_joysticks.push_back(std::exchange(*place, std::move(empty)));
    }
#ifdef HAVE_RENHDRUM
    rumble_devices_changed = true;
#endif
    WakeRumbleThread();
}

bool SDLDriver::ReleaseRetired() {
    std::vector<std::shared_ptr<SDLJoystick>> unused;
    bool all_released;
    {
        std::scoped_lock lock{joystick_map_mutex};
        std::erase_if(retired_joysticks, [&unused](const auto& joystick) {
            // It is in no place of the map any more, so nobody can start using it.
            if (joystick.use_count() != 1) {
                return false;
            }
            unused.push_back(joystick);
            return true;
        });
        all_released = retired_joysticks.empty();
    }
    // Outside every lock. They close when this function returns.
    for (const auto& joystick : unused) {
        joystick->Silence();
    }
    return all_released;
}

void SDLDriver::WakeRumbleThread() {
    {
        std::scoped_lock lock{rumble_queue_mutex};
        rumble_kick = true;
    }
    rumble_cv.notify_one();
}

void SDLDriver::ReadSettings() {
    dualsense_haptics_enabled = Settings::values.enable_dualsense_haptics.GetValue();
    rumble_by_frequency = Settings::values.rumble_frequency_mapping.GetValue();
    trigger_rumble_percent = Settings::values.trigger_rumble_strength.GetValue();
}

void SDLDriver::OpenMissedJoysticks() {
    const u64 now = SDL_GetTicks();
    if (now < next_missed_check) {
        return;
    }
    next_missed_check = now + 1000;

    SDL_LockJoysticks();
    SCOPE_EXIT {
        SDL_UnlockJoysticks();
    };
    int count = 0;
    SDL_JoystickID* const ids = SDL_GetJoysticks(&count);
    if (ids == nullptr) {
        return;
    }
    const auto missed = missed_joysticks.Next(
        std::span<const u32>{ids, static_cast<std::size_t>(count)},
        [this](SDL_JoystickID id) { return GetSDLJoystickBySDLID(id) != nullptr; });
    SDL_free(ids);
    for (const SDL_JoystickID id : missed) {
        LOG_INFO(Input, "Controller {} is connected but was not opened yet, opening it", id);
        InitJoystick(id);
    }
}

void SDLDriver::PumpEvents() {
    if (!initialized) {
        return;
    }
    ReadSettings();
    SDL_PumpEvents();
    OpenMissedJoysticks();
#ifdef HAVE_RENHDRUM
    const bool enabled = Settings::values.enable_renhdrum.GetValue() &&
                         Settings::values.vibration_enabled.GetValue() && RenHDrum().Available();
    if (renhdrum_enabled.exchange(enabled) != enabled) {
        WakeRumbleThread();
    }
#endif
}

#ifdef HAVE_RENHDRUM
u64 SDLDriver::PumpRenHDrum(bool enabled) {
    if (enabled && rumble_devices_changed.exchange(false)) {
        rumble_devices.clear();
        {
            std::scoped_lock lock{joystick_map_mutex};
            for (const auto& [guid, joysticks] : joystick_map) {
                rumble_devices.insert(rumble_devices.end(), joysticks.begin(), joysticks.end());
            }
        }
        single_dualsense = CountWiredDualSenses() == 1;
        steam_input = false;
        int count = 0;
        auto* ids = SDL_GetGamepads(&count);
        for (int i = 0; ids && i < count; ++i) {
            if (auto* pad = SDL_GetGamepadFromID(ids[i]); pad && SDL_GetGamepadSteamHandle(pad)) {
                steam_input = true;
            }
        }
        SDL_free(ids);
    }
    u64 wake = NoWake;
    for (const auto& joystick : rumble_devices) {
        joystick->PumpRumble(enabled, single_dualsense, steam_input, rumble_by_frequency);
        if (const auto next = joystick->renhdrum.NextReport()) {
            wake = (std::min)(wake, *next);
        }
    }
    if (!enabled && !rumble_devices.empty()) {
        rumble_devices.clear();
        rumble_devices_changed = true;
    }
    return wake;
}
#endif

void SDLDriver::HandleGameControllerEvent(const SDL_Event& event) {
    switch (event.type) {
    case SDL_EVENT_JOYSTICK_BUTTON_UP: {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jbutton.which)) {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetButton(identifier, event.jbutton.button, false);
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN: {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jbutton.which)) {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetButton(identifier, event.jbutton.button, true);
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_HAT_MOTION: {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jhat.which)) {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetHatButton(identifier, event.jhat.hat, event.jhat.value);
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_AXIS_MOTION: {
        if (const auto joystick = GetSDLJoystickBySDLID(event.jaxis.which)) {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetAxis(identifier, event.jaxis.axis, event.jaxis.value / 32767.0f);
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE: {
        auto joystick = GetSDLJoystickByGamepadID(event.gsensor.which);
        if (!joystick) {
            joystick = GetSDLJoystickBySDLID(event.gsensor.which);
        }
        if (joystick) {
            if (joystick->UpdateMotion(event.gsensor)) {
                const PadIdentifier identifier = joystick->GetPadIdentifier();
                SetMotion(identifier, 0, joystick->GetMotion());
            }
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_BATTERY_UPDATED: {
        if (auto joystick = GetSDLJoystickBySDLID(event.jbattery.which)) {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetBattery(identifier,
                       joystick->GetBatteryLevel(event.jbattery.state, event.jbattery.percent));
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_REMOVED:
        LOG_DEBUG(Input, "Controller removed with Instance_ID {}", event.jdevice.which);
        CloseJoystick(SDL_GetJoystickFromID(event.jdevice.which));
        break;
    case SDL_EVENT_JOYSTICK_ADDED:
        LOG_DEBUG(Input, "Controller connected with device index {}", event.jdevice.which);
        InitJoystick(event.jdevice.which);
        break;
#ifdef HAVE_RENHDRUM
    case SDL_EVENT_GAMEPAD_STEAM_HANDLE_UPDATED:
        rumble_devices_changed = true;
        break;
#endif
    case SDL_EVENT_AUDIO_DEVICE_REMOVED: {
        if (event.adevice.recording) {
            break;
        }
        // The vibration thread closes what plays on it: that can wait for SDL's audio thread.
        {
            std::scoped_lock lock{rumble_queue_mutex};
            removed_audio_devices.push_back(event.adevice.which);
            rumble_kick = true;
        }
        rumble_cv.notify_one();
        break;
    }
    }
}

std::vector<std::shared_ptr<SDLJoystick>> SDLDriver::AllJoysticks() const {
    std::vector<std::shared_ptr<SDLJoystick>> all;
    std::scoped_lock lock{joystick_map_mutex};
    for (const auto& [guid, joysticks] : joystick_map) {
        all.insert(all.end(), joysticks.begin(), joysticks.end());
    }
    return all;
}

void SDLDriver::CloseJoysticks() {
    decltype(joystick_map) closing;
    decltype(retired_joysticks) closing_retired;
    std::scoped_lock lock{joystick_map_mutex};
    closing.swap(joystick_map);
    closing_retired.swap(retired_joysticks);
}

SDLDriver::SDLDriver(std::string input_engine_)
    : InputEngine(std::move(input_engine_)) {
    ReadSettings();

    // Set our application name. Currently passed to DBus by SDL and visible to the user through
    // their desktop environment.
    SDL_SetHint(SDL_HINT_APP_NAME, "Headchii");

    // Disable raw input. When enabled this setting causes SDL to die when a web applet opens
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, Settings::values.enable_raw_input ? "1" : "0");

#ifdef _WIN32
    if (Settings::values.disable_wgi_xinput) {
        SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_RAWINPUT_CORRELATE_XINPUT, "0", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_WGI, "0", SDL_HINT_OVERRIDE);
    }
#endif

    // SDL3 defaults Steam Controller Bluetooth HIDAPI support to off, which can disable gyro.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_SENSOR_FUSION, "1");
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_SENSORS, "1");

    // Enable HIDAPI rumble. This prevents SDL from disabling motion on PS4 and PS5 controllers
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    // Disable hidapi drivers for joycon controllers when the custom joycon driver is enabled
    if (Settings::values.enable_joycon_driver) {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "0");
    } else {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOYCON_HOME_LED, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_COMBINE_JOY_CONS, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_VERTICAL_JOY_CONS, "1");
    }

    // Disable hidapi drivers for pro controllers when the custom joycon driver is enabled
    if (Settings::values.enable_procon_driver) {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "0");
    } else {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH_HOME_LED, "0");
    }

    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH_PLAYER_LED, "1");
    // Disable hidapi driver for xbox. Already default on Windows, this causes conflict with native
    // driver on Linux.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");

    // If the frontend is going to manage the event loop, then we don't start one here
    start_thread = SDL_WasInit(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD) == 0;
    if (start_thread && !SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) {
        LOG_CRITICAL(Input, "SDL_Init failed with: {}", SDL_GetError());
        return;
    }

    SDL_AddEventWatch(&SDLEventWatcher, this);

    initialized = true;
    // Because the events for joystick connection happens before we have our event watcher added, we
    // can just open all the joysticks right here
    int joystick_count = 0;
    SDL_JoystickID* joysticks = SDL_GetJoysticks(&joystick_count);
    if (joysticks != nullptr) {
        for (int i = 0; i < joystick_count; ++i) {
            InitJoystick(joysticks[i]);
        }
        SDL_free(joysticks);
    }

    rumble_thread = std::thread([this] { RumbleLoop(); });
}

SDLDriver::~SDLDriver() {
    {
        const Common::ShutdownWatch::WaitScope wait{"SDL: closing the controllers, event watch"};
        SDL_RemoveEventWatch(&SDLEventWatcher, this);
        {
            std::scoped_lock lock{rumble_queue_mutex};
            rumble_stop = true;
        }
        rumble_cv.notify_all();
        // The vibration thread stops and closes every pad before it ends.
        if (rumble_thread.joinable()) {
            rumble_thread.join();
        }
    }

    initialized = false;
    if (start_thread) {
        const Common::ShutdownWatch::WaitScope wait{
            "SDL: SDL_QuitSubSystem (SDL_joystick and DeviceHotplugThread threads to end)"};
        SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    }
}

std::vector<Common::ParamPackage> SDLDriver::GetInputDevices() const {
    std::vector<Common::ParamPackage> devices;
    ::Common::unordered_map<int, std::shared_ptr<SDLJoystick>> joycon_pairs;
    const auto joysticks = AllJoysticks();
    for (const auto& joystick : joysticks) {
        if (!joystick->GetSDLJoystick()) {
            continue;
        }
        const std::string name =
            fmt::format("{} {}", joystick->GetControllerName(), joystick->GetPort());
        devices.emplace_back(Common::ParamPackage{
            {"engine", GetEngineName()},
            {"display", std::move(name)},
            {"guid", joystick->GetGUID().RawString()},
            {"port", std::to_string(joystick->GetPort())},
        });
        if (joystick->IsJoyconLeft()) {
            joycon_pairs.insert_or_assign(joystick->GetPort(), joystick);
        }
    }

    // Add dual controllers
    for (const auto& joystick : joysticks) {
        if (joystick->IsJoyconRight()) {
            if (!joycon_pairs.contains(joystick->GetPort())) {
                continue;
            }
            const auto joystick2 = joycon_pairs.at(joystick->GetPort());

            const std::string name =
                fmt::format("{} {}", "Nintendo Dual Joy-Con", joystick->GetPort());
            devices.emplace_back(Common::ParamPackage{
                {"engine", GetEngineName()},
                {"display", std::move(name)},
                {"guid", joystick->GetGUID().RawString()},
                {"guid2", joystick2->GetGUID().RawString()},
                {"port", std::to_string(joystick->GetPort())},
            });
        }
    }
    return devices;
}

Common::Input::DriverResult SDLDriver::SetVibration(
    const PadIdentifier& identifier, const Common::Input::VibrationStatus& vibration) {
    const auto joystick =
        GetSDLJoystickByGUID(identifier.guid.RawString(), static_cast<int>(identifier.port));
    if (!joystick->IsConnected()) {
        return Common::Input::DriverResult::InvalidHandle;
    }
    auto status = vibration;
    if (!status.trigger_percent) {
        status.trigger_percent = trigger_rumble_percent.load();
    }
    const RumbleSides sides = SplitSides(status);

    // Leave the newest value of each side for the vibration thread: no call into SDL or the device
    // on this thread, which is the game's.
    {
        std::scoped_lock lock{rumble_queue_mutex};
        if (rumble_stop) {
            return Common::Input::DriverResult::InvalidHandle;
        }
        bool submitted = false;
#ifdef HAVE_RENHDRUM
        // RenHDrum keeps every sample and sends them from PumpRenHDrum. It gets them under the
        // queue's lock, here and in RumbleLoop, so that an older value can't follow a newer one.
        submitted = joystick->renhdrum.Submit(status);
#endif
        for (std::size_t i = 0; i < sides.size(); ++i) {
            if (sides[i]) {
                joystick->rumble_pending[i] = submitted ? std::nullopt : sides[i];
            }
        }
        if (submitted) {
            return Common::Input::DriverResult::Success;
        }
        if (!joystick->rumble_listed) {
            joystick->rumble_listed = true;
            rumble_waiting.push_back(joystick);
        }
        rumble_kick = true;
    }
    rumble_cv.notify_one();
    return Common::Input::DriverResult::Success;
}

u64 SDLDriver::DriveHaptics(const std::vector<SDL_AudioDeviceID>& removed_devices) {
    if (!removed_devices.empty()) {
        for (const auto& joystick : AllJoysticks()) {
            for (const SDL_AudioDeviceID device : removed_devices) {
                joystick->CloseHapticsOnDevice(device);
            }
        }
    }
    u64 wake = NoWake;
#ifdef HAVE_RENHDRUM
    const bool pumping = renhdrum_enabled;
    wake = PumpRenHDrum(pumping);
    if (pumping) {
        constexpr u64 pump_interval_ns = 1'000'000;
        wake = (std::min)(wake, SDL_GetTicksNS() + pump_interval_ns);
    }
#endif
    std::erase_if(haptics_devices, [&wake](const std::shared_ptr<SDLJoystick>& joystick) {
        if (!joystick->IsConnected()) {
            joystick->CloseHaptics();
        }
        if (const auto next = joystick->SendDueHaptics()) {
            wake = (std::min)(wake, *next);
        }
        return !joystick->IsDualSenseOpen();
    });
    if (!ReleaseRetired()) {
        // Another thread is still using one, for the length of a call.
        constexpr u64 retry_interval_ns = 8'000'000;
        wake = (std::min)(wake, SDL_GetTicksNS() + retry_interval_ns);
    }
    return wake;
}

void SDLDriver::WaitForWork(std::unique_lock<std::mutex>& lock, u64 wake) {
    // The condition variable's timeout can come late by a tick of the system timer. The haptics'
    // reports have to leave on time, so the last part of a wait is SDL's precise one.
    constexpr u64 precise_part_ns = 2'000'000;
    const auto ready = [this] { return rumble_kick || rumble_stop; };
    if (wake == NoWake) {
        rumble_cv.wait(lock, ready);
        return;
    }
    const u64 now = SDL_GetTicksNS();
    if (ready() || wake <= now) {
        return;
    }
    const u64 left = wake - now;
    if (left > precise_part_ns) {
        rumble_cv.wait_for(lock, std::chrono::nanoseconds{left - precise_part_ns}, ready);
        return;
    }
    lock.unlock();
    SDL_DelayNS(left);
    lock.lock();
}

void SDLDriver::RumbleLoop() {
    Common::SetCurrentThreadName("SDLRumble");
    struct Job {
        std::shared_ptr<SDLJoystick> joystick;
        RumbleSides sides;
    };
    std::vector<Job> jobs;
    std::unique_lock lock{rumble_queue_mutex};
    while (!rumble_stop) {
        rumble_kick = false;
        const auto removed_devices = std::exchange(removed_audio_devices, {});
        lock.unlock();
        // Devices are only used outside the queue's lock: a slow or just unplugged pad delays
        // nothing but this thread.
        u64 wake = DriveHaptics(removed_devices);
        lock.lock();

        const u64 now = SDL_GetTicksNS();
        std::erase_if(rumble_waiting, [&](const std::shared_ptr<SDLJoystick>& joystick) {
            if (joystick->IsConnected() && now < joystick->rumble_next_send) {
                wake = (std::min)(wake, joystick->rumble_next_send);
                return false;
            }
            Job job{joystick, std::exchange(joystick->rumble_pending, {})};
            joystick->rumble_listed = false;
#ifdef HAVE_RENHDRUM
            // (RenHDrum may have taken the pad over since the value was queued)
            for (auto& side : job.sides) {
                if (side && joystick->renhdrum.Submit(*side)) {
                    side.reset();
                }
            }
#endif
            jobs.push_back(std::move(job));
            return true;
        });
        if (jobs.empty()) {
            WaitForWork(lock, wake);
            continue;
        }
        lock.unlock();
        bool haptics_allowed = dualsense_haptics_enabled;
#ifdef HAVE_RENHDRUM
        haptics_allowed = haptics_allowed && !renhdrum_enabled;
#endif
        for (auto& job : jobs) {
            if (!job.joystick->IsConnected()) {
                continue;
            }
            for (auto& side : job.sides) {
                if (side && job.joystick->DualSensePlay(*side, haptics_allowed)) {
                    side.reset();
                }
            }
            if (!job.joystick->IsDualSenseOpen()) {
                job.joystick->PlayStandard(job.sides, rumble_by_frequency);
            } else if (std::ranges::find(haptics_devices, job.joystick) == haptics_devices.end()) {
                haptics_devices.push_back(job.joystick);
            }
            const u64 next_send = SDL_GetTicksNS() + job.joystick->RumbleInterval();
            const std::scoped_lock queue_lock{rumble_queue_mutex};
            job.joystick->rumble_next_send = next_send;
        }
        jobs.clear();
        lock.lock();
    }

    // The driver is closing and SetVibration refuses new values. Whatever still plays stops here,
    // before the pads close.
    rumble_waiting.clear();
    lock.unlock();
    haptics_devices.clear();
#ifdef HAVE_RENHDRUM
    rumble_devices.clear();
#endif
    for (const auto& joystick : AllJoysticks()) {
        joystick->Silence();
    }
    ReleaseRetired();
    CloseJoysticks();
}

bool SDLDriver::IsVibrationEnabled(const PadIdentifier& identifier) {
    const auto joystick =
        GetSDLJoystickByGUID(identifier.guid.RawString(), static_cast<int>(identifier.port));
    if (!joystick->IsConnected()) {
        return false;
    }
#ifdef HAVE_RENHDRUM
    if (joystick->renhdrum.IsActive()) {
        return true;
    }
#endif
    // Not a test vibration, which would hold up the thread that asks, the game's.
    return joystick->CanRumble();
}

bool SDLDriver::IsVibrationStreamed(const PadIdentifier& identifier) {
    const auto joystick = GetSDLJoystickByGUID(identifier.guid, static_cast<int>(identifier.port));
    return joystick->IsHapticsOpen();
}

Common::ParamPackage SDLDriver::BuildAnalogParamPackageForButton(int port, const Common::UUID& guid,
                                                                 s32 axis, float value) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("axis", axis);
    params.Set("threshold", "0.5");
    params.Set("invert", value < 0 ? "-" : "+");
    return params;
}

Common::ParamPackage SDLDriver::BuildButtonParamPackageForButton(int port, const Common::UUID& guid,
                                                                 s32 button) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("button", button);
    return params;
}

Common::ParamPackage SDLDriver::BuildHatParamPackageForButton(int port, const Common::UUID& guid,
                                                              s32 hat, u8 value) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("hat", hat);
    params.Set("direction", GetHatButtonName(value));
    return params;
}

Common::ParamPackage SDLDriver::BuildMotionParam(int port, const Common::UUID& guid) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("motion", 0);
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    return params;
}

Common::ParamPackage SDLDriver::BuildParamPackageForBinding(
    int port, const Common::UUID& guid, const SDL_GamepadBinding& binding) const {
    switch (binding.input_type) {
    case SDL_GAMEPAD_BINDTYPE_NONE:
        break;
    case SDL_GAMEPAD_BINDTYPE_AXIS:
        return BuildAnalogParamPackageForButton(port, guid, binding.input.axis.axis);
    case SDL_GAMEPAD_BINDTYPE_BUTTON:
        return BuildButtonParamPackageForButton(port, guid, binding.input.button);
    case SDL_GAMEPAD_BINDTYPE_HAT:
        return BuildHatParamPackageForButton(port, guid, binding.input.hat.hat,
                                             static_cast<u8>(binding.input.hat.hat_mask));
    }
    return {};
}

Common::ParamPackage SDLDriver::BuildParamPackageForAnalog(PadIdentifier identifier, int axis_x,
                                                           int axis_y, float offset_x,
                                                           float offset_y) const {
    Common::ParamPackage params;
    params.Set("engine", GetEngineName());
    params.Set("port", static_cast<int>(identifier.port));
    params.Set("guid", identifier.guid.RawString());
    params.Set("axis_x", axis_x);
    params.Set("axis_y", axis_y);
    params.Set("offset_x", offset_x);
    params.Set("offset_y", offset_y);
    params.Set("invert_x", "+");
    params.Set("invert_y", "+");
    return params;
}

ButtonMapping SDLDriver::GetButtonMappingForDevice(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));

    // This list is missing ZL/ZR since those are not considered buttons in SDL GameController.
    // We will add those afterwards
    ButtonBindings switch_to_sdl_button = GetDefaultButtonBinding(joystick);
    // Add the missing bindings for ZL/ZR
    static constexpr ZButtonBindings switch_to_sdl_axis{{
        {Settings::NativeButton::ZL, SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
        {Settings::NativeButton::ZR, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    }};
    if (auto* controller = joystick->GetSDLGameController(); controller) {
        // Parameters contain two joysticks return dual
        if (params.Has("guid2")) {
            const auto joystick2 = GetSDLJoystickByGUID(params.Get("guid2", ""), params.Get("port", 0));
            if (joystick2->GetSDLGameController())
                return GetDualControllerMapping(joystick, joystick2, switch_to_sdl_button, switch_to_sdl_axis);
        }
        return GetSingleControllerMapping(joystick, switch_to_sdl_button, switch_to_sdl_axis);
    }
    // Default mappings for when the controller doesn't have an associated gamepad
    // This fixes issues where SDL uses a backend which doesn't support gamepad remappings
    ButtonMapping mapping;
    for (const auto& pair : switch_to_sdl_button) {
        SDL_GamepadBinding binding{};
        binding.input_type = SDL_GAMEPAD_BINDTYPE_BUTTON;
        binding.input.button = pair.second;
        mapping.insert_or_assign(pair.first, BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto& pair : switch_to_sdl_axis) {
        SDL_GamepadBinding binding{};
        binding.input_type = SDL_GAMEPAD_BINDTYPE_AXIS;
        binding.input.axis.axis = pair.second;
        mapping.insert_or_assign(pair.first, BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    return mapping;
}

ButtonBindings SDLDriver::GetDefaultButtonBinding(
    const std::shared_ptr<SDLJoystick>& joystick) const {
    // Default SL/SR mapping for other controllers
    auto sll_button = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    auto srl_button = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
    auto slr_button = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    auto srr_button = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;

    if (joystick->IsJoyconLeft()) {
        sll_button = SDL_GAMEPAD_BUTTON_LEFT_PADDLE1;
        srl_button = SDL_GAMEPAD_BUTTON_LEFT_PADDLE2;
    }
    if (joystick->IsJoyconRight()) {
        slr_button = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2;
        srr_button = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1;
    }

    return {
        std::pair{Settings::NativeButton::A, SDL_GAMEPAD_BUTTON_EAST},
        {Settings::NativeButton::B, SDL_GAMEPAD_BUTTON_SOUTH},
        {Settings::NativeButton::X, SDL_GAMEPAD_BUTTON_NORTH},
        {Settings::NativeButton::Y, SDL_GAMEPAD_BUTTON_WEST},
        {Settings::NativeButton::LStick, SDL_GAMEPAD_BUTTON_LEFT_STICK},
        {Settings::NativeButton::RStick, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
        {Settings::NativeButton::L, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
        {Settings::NativeButton::R, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {Settings::NativeButton::Plus, SDL_GAMEPAD_BUTTON_START},
        {Settings::NativeButton::Minus, SDL_GAMEPAD_BUTTON_BACK},
        {Settings::NativeButton::DLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
        {Settings::NativeButton::DUp, SDL_GAMEPAD_BUTTON_DPAD_UP},
        {Settings::NativeButton::DRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {Settings::NativeButton::DDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {Settings::NativeButton::SLLeft, sll_button},
        {Settings::NativeButton::SRLeft, srl_button},
        {Settings::NativeButton::SLRight, slr_button},
        {Settings::NativeButton::SRRight, srr_button},
        {Settings::NativeButton::Home, SDL_GAMEPAD_BUTTON_GUIDE},
        {Settings::NativeButton::Screenshot, SDL_GAMEPAD_BUTTON_MISC1},
    };
}

ButtonMapping SDLDriver::GetSingleControllerMapping(
    const std::shared_ptr<SDLJoystick>& joystick, const ButtonBindings& switch_to_sdl_button,
    const ZButtonBindings& switch_to_sdl_axis) const {
    ButtonMapping mapping;
    mapping.reserve(switch_to_sdl_button.size() + switch_to_sdl_axis.size());
    auto* controller = joystick->GetSDLGameController();
    const auto bindings = GetBindings(controller);

    for (const auto& [switch_button, sdl_button] : switch_to_sdl_button) {
        const auto binding = GetBindingForButton(bindings, sdl_button);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto& [switch_button, sdl_axis] : switch_to_sdl_axis) {
        const auto binding = GetBindingForAxis(bindings, sdl_axis);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }

    return mapping;
}

ButtonMapping SDLDriver::GetDualControllerMapping(const std::shared_ptr<SDLJoystick>& joystick,
                                                  const std::shared_ptr<SDLJoystick>& joystick2,
                                                  const ButtonBindings& switch_to_sdl_button,
                                                  const ZButtonBindings& switch_to_sdl_axis) const {
    ButtonMapping mapping;
    mapping.reserve(switch_to_sdl_button.size() + switch_to_sdl_axis.size());
    auto* controller = joystick->GetSDLGameController();
    auto* controller2 = joystick2->GetSDLGameController();
    const auto bindings = GetBindings(controller);
    const auto bindings2 = GetBindings(controller2);

    for (const auto& [switch_button, sdl_button] : switch_to_sdl_button) {
        if (IsButtonOnLeftSide(switch_button)) {
            const auto binding = GetBindingForButton(bindings2, sdl_button);
            mapping.insert_or_assign(
                switch_button,
                BuildParamPackageForBinding(joystick2->GetPort(), joystick2->GetGUID(), binding));
            continue;
        }
        const auto binding = GetBindingForButton(bindings, sdl_button);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto& [switch_button, sdl_axis] : switch_to_sdl_axis) {
        if (IsButtonOnLeftSide(switch_button)) {
            const auto binding = GetBindingForAxis(bindings2, sdl_axis);
            mapping.insert_or_assign(
                switch_button,
                BuildParamPackageForBinding(joystick2->GetPort(), joystick2->GetGUID(), binding));
            continue;
        }
        const auto binding = GetBindingForAxis(bindings, sdl_axis);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }

    return mapping;
}

bool SDLDriver::IsButtonOnLeftSide(Settings::NativeButton::Values button) const {
    switch (button) {
    case Settings::NativeButton::DDown:
    case Settings::NativeButton::DLeft:
    case Settings::NativeButton::DRight:
    case Settings::NativeButton::DUp:
    case Settings::NativeButton::L:
    case Settings::NativeButton::LStick:
    case Settings::NativeButton::Minus:
    case Settings::NativeButton::Screenshot:
    case Settings::NativeButton::ZL:
        return true;
    default:
        return false;
    }
}

AnalogMapping SDLDriver::GetAnalogMappingForDevice(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));
    const auto joystick2 = GetSDLJoystickByGUID(params.Get("guid2", ""), params.Get("port", 0));
    auto* controller = joystick->GetSDLGameController();
    if (controller == nullptr) {
        return {};
    }

    AnalogMapping mapping = {};
    const auto bindings = GetBindings(controller);
    const auto binding_left_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTX);
    const auto binding_left_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTY);
    if (params.Has("guid2")) {
        const auto identifier = joystick2->GetPadIdentifier();
        PreSetController(identifier);
        PreSetAxis(identifier, binding_left_x.input.axis.axis);
        PreSetAxis(identifier, binding_left_y.input.axis.axis);
        const auto left_offset_x = -GetAxis(identifier, binding_left_x.input.axis.axis);
        const auto left_offset_y = GetAxis(identifier, binding_left_y.input.axis.axis);
        mapping.insert_or_assign(Settings::NativeAnalog::LStick,
                     BuildParamPackageForAnalog(identifier, binding_left_x.input.axis.axis,
                                    binding_left_y.input.axis.axis,
                                                            left_offset_x, left_offset_y));
    } else {
        const auto identifier = joystick->GetPadIdentifier();
        PreSetController(identifier);
        PreSetAxis(identifier, binding_left_x.input.axis.axis);
        PreSetAxis(identifier, binding_left_y.input.axis.axis);
        const auto left_offset_x = -GetAxis(identifier, binding_left_x.input.axis.axis);
        const auto left_offset_y = GetAxis(identifier, binding_left_y.input.axis.axis);
        mapping.insert_or_assign(Settings::NativeAnalog::LStick,
                     BuildParamPackageForAnalog(identifier, binding_left_x.input.axis.axis,
                                    binding_left_y.input.axis.axis,
                                                            left_offset_x, left_offset_y));
    }
    const auto binding_right_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTX);
    const auto binding_right_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTY);
    const auto identifier = joystick->GetPadIdentifier();
    PreSetController(identifier);
    PreSetAxis(identifier, binding_right_x.input.axis.axis);
    PreSetAxis(identifier, binding_right_y.input.axis.axis);
    const auto right_offset_x = -GetAxis(identifier, binding_right_x.input.axis.axis);
    const auto right_offset_y = GetAxis(identifier, binding_right_y.input.axis.axis);
    mapping.insert_or_assign(Settings::NativeAnalog::RStick,
                             BuildParamPackageForAnalog(identifier, binding_right_x.input.axis.axis,
                                                        binding_right_y.input.axis.axis, right_offset_x,
                                                        right_offset_y));
    return mapping;
}

MotionMapping SDLDriver::GetMotionMappingForDevice(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));
    const auto joystick2 = GetSDLJoystickByGUID(params.Get("guid2", ""), params.Get("port", 0));
    auto* controller = joystick->GetSDLGameController();
    if (controller == nullptr) {
        return {};
    }

    MotionMapping mapping = {};
    joystick->EnableMotion();

    if (joystick->HasMotion()) {
        mapping.insert_or_assign(Settings::NativeMotion::MotionRight,
                                 BuildMotionParam(joystick->GetPort(), joystick->GetGUID()));
    }
    if (params.Has("guid2")) {
        joystick2->EnableMotion();
        if (joystick2->HasMotion()) {
            mapping.insert_or_assign(Settings::NativeMotion::MotionLeft,
                                     BuildMotionParam(joystick2->GetPort(), joystick2->GetGUID()));
        }
    } else {
        if (joystick->HasMotion()) {
            mapping.insert_or_assign(Settings::NativeMotion::MotionLeft,
                                     BuildMotionParam(joystick->GetPort(), joystick->GetGUID()));
        }
    }

    return mapping;
}

Common::Input::ButtonNames SDLDriver::GetUIName(const Common::ParamPackage& params) const {
    if (params.Has("button")) {
        // TODO(German77): Find how to substitute the values for real button names
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("hat")) {
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("axis")) {
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("axis_x") && params.Has("axis_y") && params.Has("axis_z")) {
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("motion")) {
        return Common::Input::ButtonNames::Engine;
    }

    return Common::Input::ButtonNames::Invalid;
}

std::string SDLDriver::GetHatButtonName(u8 direction_value) const {
    switch (direction_value) {
    case SDL_HAT_UP:
        return "up";
    case SDL_HAT_DOWN:
        return "down";
    case SDL_HAT_LEFT:
        return "left";
    case SDL_HAT_RIGHT:
        return "right";
    default:
        return {};
    }
}

u8 SDLDriver::GetHatButtonId(const std::string& direction_name) const {
    Uint8 direction;
    if (direction_name == "up") {
        direction = SDL_HAT_UP;
    } else if (direction_name == "down") {
        direction = SDL_HAT_DOWN;
    } else if (direction_name == "left") {
        direction = SDL_HAT_LEFT;
    } else if (direction_name == "right") {
        direction = SDL_HAT_RIGHT;
    } else {
        direction = 0;
    }
    return direction;
}

bool SDLDriver::IsStickInverted(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return false;
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));
    if (joystick == nullptr) {
        return false;
    }
    auto* controller = joystick->GetSDLGameController();
    if (controller == nullptr) {
        return false;
    }

    const auto& axis_x = params.Get("axis_x", 0);
    const auto& axis_y = params.Get("axis_y", 0);
    const auto bindings = GetBindings(controller);
    const auto binding_left_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTX);
    const auto binding_right_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTX);
    const auto binding_left_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTY);
    const auto binding_right_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTY);

    if (axis_x != binding_left_y.input.axis.axis && axis_x != binding_right_y.input.axis.axis) {
        return false;
    }
    if (axis_y != binding_left_x.input.axis.axis && axis_y != binding_right_x.input.axis.axis) {
        return false;
    }
    return true;
}

} // namespace InputCommon
