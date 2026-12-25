// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_types.h"
#include "ui_configure_vibration.h"
#include "yuzu/configuration/configure_vibration.h"

ConfigureVibration::ConfigureVibration(QWidget* parent, Core::HID::HIDCore& hid_core_)
    : QDialog(parent), ui(std::make_unique<Ui::ConfigureVibration>()), hid_core{hid_core_} {
    ui->setupUi(this);

    // In the order of the titles on screen: the .ui file titles the boxes named 7, 8, 5 and 6
    // "Player 5" to "Player 8".
    vibration_groupboxes = {
        ui->vibrationGroupPlayer1, ui->vibrationGroupPlayer2, ui->vibrationGroupPlayer3,
        ui->vibrationGroupPlayer4, ui->vibrationGroupPlayer7, ui->vibrationGroupPlayer8,
        ui->vibrationGroupPlayer5, ui->vibrationGroupPlayer6,
    };

    vibration_spinboxes = {
        ui->vibrationSpinPlayer1, ui->vibrationSpinPlayer2, ui->vibrationSpinPlayer3,
        ui->vibrationSpinPlayer4, ui->vibrationSpinPlayer7, ui->vibrationSpinPlayer8,
        ui->vibrationSpinPlayer5, ui->vibrationSpinPlayer6,
    };

    const auto& players = Settings::values.players.GetValue();

    for (std::size_t i = 0; i < NUM_PLAYERS; ++i) {
        auto controller = hid_core.GetEmulatedControllerByIndex(i);
        Core::HID::ControllerUpdateCallback engine_callback{
            // Called on the thread that read the button. The fields of this dialog are read on its
            // own thread, and the calls below into the controllers are made there too.
            .on_change =
                [this, i](Core::HID::ControllerTriggerType type) {
                    if (type == Core::HID::ControllerTriggerType::Button) {
                        QMetaObject::invokeMethod(
                            this, [this, type, i] { VibrateController(type, i); },
                            Qt::QueuedConnection);
                    }
                },
            .is_npad_service = false,
        };
        controller_callback_key[i] = controller->SetCallback(engine_callback);
        vibration_groupboxes[i]->setChecked(players[i].vibration_enabled);
        vibration_spinboxes[i]->setValue(players[i].vibration_strength);
    }
    shown_vibration = CurrentVibration();

    ui->checkBoxAccurateVibration->setChecked(
        Settings::values.enable_accurate_vibrations.GetValue());
#ifdef HAVE_RENHDRUM
    ui->comboRumbleMode->setCurrentIndex(Settings::values.enable_renhdrum.GetValue() ? 1 : 0);
#else
    // Built without RenHDrum: the row is not shown and the setting is left as it is.
    ui->labelRumbleMode->hide();
    ui->comboRumbleMode->hide();
#endif
    ui->checkBoxDualSenseHaptics->setChecked(Settings::values.enable_dualsense_haptics.GetValue());
    ui->checkBoxFrequencyRumble->setChecked(Settings::values.rumble_frequency_mapping.GetValue());
    // (0 in the setting is off: the box unticked, the field keeps its own default)
    const u8 trigger_rumble = Settings::values.trigger_rumble_strength.GetValue();
    ui->checkBoxTriggerRumble->setChecked(trigger_rumble > 0);
    if (trigger_rumble > 0) {
        ui->spinTriggerRumble->setValue(trigger_rumble);
    }
    ui->spinTriggerRumble->setEnabled(trigger_rumble > 0);
    connect(ui->checkBoxTriggerRumble, &QCheckBox::toggled, ui->spinTriggerRumble,
            &QSpinBox::setEnabled);

    if (!Settings::IsConfiguringGlobal()) {
        ui->checkBoxAccurateVibration->setDisabled(true);
        ui->comboRumbleMode->setDisabled(true);
        ui->checkBoxDualSenseHaptics->setDisabled(true);
        ui->checkBoxFrequencyRumble->setDisabled(true);
        ui->checkBoxTriggerRumble->setDisabled(true);
        ui->spinTriggerRumble->setDisabled(true);
    }

    RetranslateUI();
}

ConfigureVibration::~ConfigureVibration() {
    StopVibrations();

    for (std::size_t i = 0; i < NUM_PLAYERS; ++i) {
        auto controller = hid_core.GetEmulatedControllerByIndex(i);
        controller->DeleteCallback(controller_callback_key[i]);
    }
};

ConfigureVibration::VibrationRows ConfigureVibration::CurrentVibration() const {
    VibrationRows rows{};
    for (std::size_t i = 0; i < NUM_PLAYERS; ++i) {
        rows[i].enabled = vibration_groupboxes[i]->isChecked();
        rows[i].strength = vibration_spinboxes[i]->value();
    }
    return rows;
}

void ConfigureVibration::ApplyConfiguration() {
    const VibrationRows chosen = CurrentVibration();
    ConfigurationShared::ApplyVibration(Settings::values.players, shown_vibration, chosen);

    Settings::values.enable_accurate_vibrations.SetValue(
        ui->checkBoxAccurateVibration->isChecked());
#ifdef HAVE_RENHDRUM
    Settings::values.enable_renhdrum.SetValue(ui->comboRumbleMode->currentIndex() == 1);
#endif
    Settings::values.enable_dualsense_haptics.SetValue(ui->checkBoxDualSenseHaptics->isChecked());
    Settings::values.rumble_frequency_mapping.SetValue(ui->checkBoxFrequencyRumble->isChecked());
    Settings::values.trigger_rumble_strength.SetValue(
        ui->checkBoxTriggerRumble->isChecked() ? static_cast<u8>(ui->spinTriggerRumble->value())
                                               : u8{0});
}

void ConfigureVibration::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QDialog::changeEvent(event);
}

void ConfigureVibration::RetranslateUI() {
    ui->retranslateUi(this);
}

void ConfigureVibration::VibrateController(Core::HID::ControllerTriggerType type,
                                           std::size_t player_index) {
    if (type != Core::HID::ControllerTriggerType::Button) {
        return;
    }

    auto controller = hid_core.GetEmulatedControllerByIndex(player_index);
    const int vibration_strength = vibration_spinboxes[player_index]->value();
    const auto& buttons = controller->GetButtonsValues();

    bool button_is_pressed = false;
    for (std::size_t i = 0; i < buttons.size(); ++i) {
        if (buttons[i].value) {
            button_is_pressed = true;
            break;
        }
    }

    if (!button_is_pressed) {
        StopVibrations();
        return;
    }

    // The strengths shown in the dialog, not yet applied, go along with the request: the settings
    // stay as they are for the threads that read them.
    const u8 trigger_rumble = ui->checkBoxTriggerRumble->isChecked()
                                  ? static_cast<u8>(ui->spinTriggerRumble->value())
                                  : u8{0};
    const Core::HID::VibrationValue vibration{
        .low_amplitude = 1.0f,
        .low_frequency = 160.0f,
        .high_amplitude = 1.0f,
        .high_frequency = 320.0f,
    };
    controller->TestVibration(Core::HID::DeviceIndex::Left, vibration, vibration_strength,
                              trigger_rumble);
    controller->TestVibration(Core::HID::DeviceIndex::Right, vibration, vibration_strength,
                              trigger_rumble);
}

void ConfigureVibration::StopVibrations() {
    for (std::size_t i = 0; i < NUM_PLAYERS; ++i) {
        // (not a vibration of 0, which a player with vibration switched off would refuse)
        hid_core.GetEmulatedControllerByIndex(i)->StopVibration();
    }
}
