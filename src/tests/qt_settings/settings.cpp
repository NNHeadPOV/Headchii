// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFontDatabase>
#include <QGlyphRun>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QRawFont>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QThreadPool>
#include <QTimer>
#include <QToolTip>
#include <QVBoxLayout>
#include <SDL3/SDL.h>
#include "common/fs/path_util.h"
#include "common/fs/profile_migration.h"
#include "common/net/net.h"
#include "common/scope_exit.h"
#include <QTextLayout>
#include "common/settings.h"
#include "core/core.h"
#include "core/internal_network/network_interface.h"
#include "frontend_common/profile_import.h"
#include "frontend_common/settings_transfer.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/main.h"
#include "lichii/automatic_reports_dialog.h"
#include "lichii/bootmanager.h"
#include "lichii/bug_report_dialog.h"
#include "lichii/bug_report_privacy_dialog.h"
#include "lichii/hotkeys.h"
#include "lichii/multiplayer/host_room.h"
#include "lichii/multiplayer/state.h"
#include "lichii/util/controller_navigation.h"
#include "lichii/configuration/configure_audio.h"
#include "lichii/configuration/configure_input_player.h"
#include "lichii/configuration/configure_touch_from_button.h"
#include "lichii/configuration/input_profiles.h"
#include "lichii/configuration/shared_widget.h"
#ifdef HAS_LSFG4
#include "lichii/configuration/lsfg4_panel.h"
#include "lichii/configuration/lsfg4_steam.h"
#include "video_core/frame_gen/lossless_dll.h"
#endif
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/fullscreen_hint.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/widgets.h"
#include "network/network.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/shared_translation.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/game_list/game_list_p.h"
#include "tests/qt_text_contrast.h"
#include "lichii/spotlight/theme.h"
#include "lichii/updater/update_dialog.h"

bool MultiplayerState::OnCloseRoom() {
    return true;
}

InputCommon::MouseButton GRenderWindow::QtButtonToMouseButton(Qt::MouseButton) {
    return {};
}

namespace {

QAbstractButton* FindButton(QWidget& parent, const QString& text) {
    for (auto* button : parent.findChildren<QAbstractButton*>()) {
        if (button->isVisible() && (button->text() == text || button->accessibleName() == text)) {
            return button;
        }
    }
    return nullptr;
}

class SettingsTests final : public QObject {
    Q_OBJECT

private slots:
    void GamepadNavigation() {
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto nand = GetEdenPath(EdenPath::NANDDir);
        const auto sdmc = GetEdenPath(EdenPath::SDMCDir);
        std::filesystem::create_directories(nand);
        std::filesystem::create_directories(sdmc);
        SetEdenPath(EdenPath::NANDDir, root);
        SetEdenPath(EdenPath::SDMCDir, root);
        SCOPE_EXIT {
            SetEdenPath(EdenPath::NANDDir, nand);
            SetEdenPath(EdenPath::SDMCDir, sdmc);
        };
        const bool old = Settings::values.controller_navigation.GetValue();
        Settings::values.controller_navigation = false;
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
            Settings::values.controller_navigation = old;
        };
        Core::System system;
        QTimer pump;
        connect(&pump, &QTimer::timeout, &pump, [&] { input.PumpEvents(); });
        pump.start(16);
        ControllerNavigation nav(system.HIDCore());
        QList<ControllerNavAction> actions;
        connect(&nav, &ControllerNavigation::TriggerAction, &nav,
                [&](ControllerNavAction action) { actions.append(action); });
        nav.SetBigPictureEnabled(true, input);
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.vendor_id = 0x054c;
        desc.product_id = 0x0ce6;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        const auto id = SDL_AttachVirtualJoystick(&desc);
        QVERIFY(id);
        auto* joystick = SDL_OpenJoystick(id);
        SCOPE_EXIT {
            SDL_CloseJoystick(joystick);
            SDL_DetachVirtualJoystick(id);
        };
        QVERIFY(joystick);
        input.PumpEvents();
        const auto tap = [&](SDL_GamepadButton button) {
            QVERIFY(SDL_SetJoystickVirtualButton(joystick, button, true));
            input.PumpEvents();
            QVERIFY(SDL_SetJoystickVirtualButton(joystick, button, false));
            input.PumpEvents();
        };
        tap(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        QVERIFY(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, -26000));
        input.PumpEvents();
        QVERIFY(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, 0));
        input.PumpEvents();
        tap(SDL_GAMEPAD_BUTTON_START);
        tap(SDL_GAMEPAD_BUTTON_EAST);
        tap(SDL_GAMEPAD_BUTTON_SOUTH);
        tap(SDL_GAMEPAD_BUTTON_GUIDE);
        using A = ControllerNavAction;
        const QList<A> expected{A::Right, A::Up, A::Settings, A::Confirm, A::Back, A::Guide};
        QTRY_COMPARE(actions, expected);
        auto* p1 = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        p1->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
        const auto device = input.GetGamepadDevice(id);
        const auto mapping = input.GetButtonMappingForDevice(device);
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::A));
        actions.clear();
        tap(SDL_GAMEPAD_BUTTON_EAST);
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::Y));
        actions.clear();
        tap(SDL_GAMEPAD_BUTTON_WEST);
        tap(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        tap(SDL_GAMEPAD_BUTTON_SOUTH);
        tap(SDL_GAMEPAD_BUTTON_EAST);
        QTRY_COMPARE(actions, (QList<A>{A::Search, A::Down, A::Back, A::Confirm}));
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::A));
        using Core::HID::ControllerInputMode;
        system.HIDCore().SetControllerInputMode(ControllerInputMode::Overlay);
        actions.clear();
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true));
        input.PumpEvents();
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        QVERIFY(!p1->GetNpadButtons().a.Value());
        system.HIDCore().SetControllerInputMode(ControllerInputMode::BigPictureGameplay);
        QVERIFY(!p1->GetNpadButtons().a.Value());
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false));
        input.PumpEvents();
        QVERIFY(!p1->GetNpadButtons().a.Value());
        actions.clear();
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true));
        input.PumpEvents();
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        QVERIFY(p1->GetNpadButtons().a.Value());
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false));
        input.PumpEvents();
        system.HIDCore().SetControllerInputMode(ControllerInputMode::Normal);
        nav.SetBigPictureEnabled(false, input);
        tap(SDL_GAMEPAD_BUTTON_START);
        QCoreApplication::processEvents();
        QCOMPARE(actions, QList<A>{A::Confirm});
    }

    void HeldControllerHotkeyFiresOnce() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
        const auto bind = [&](Settings::NativeButton::Values button, Qt::Key key) {
            controller.SetButtonParam(
                button, Common::ParamPackage{InputCommon::GenerateKeyboardParam(key)});
        };
        bind(Settings::NativeButton::Screenshot, Qt::Key_P);
        bind(Settings::NativeButton::A, Qt::Key_C);
        ControllerShortcut shortcut(&controller);
        shortcut.SetKey(std::string("Screenshot"));
        QSignalSpy activated(&shortcut, &ControllerShortcut::Activated);
        auto* const keyboard = input.GetKeyboard();

        keyboard->PressKey(Qt::Key_P);
        QCOMPARE(activated.size(), 1);
        for (int i = 0; i < 10; ++i) {
            keyboard->PressKey(Qt::Key_C);
            keyboard->ReleaseKey(Qt::Key_C);
        }
        QCOMPARE(activated.size(), 1);

        keyboard->ReleaseKey(Qt::Key_P);
        keyboard->PressKey(Qt::Key_P);
        QCOMPARE(activated.size(), 2);

        // A hotkey can open the settings, so its button may be released while they are open.
        controller.EnableConfiguration();
        keyboard->ReleaseKey(Qt::Key_P);
        controller.DisableConfiguration();
        keyboard->PressKey(Qt::Key_P);
        QCOMPARE(activated.size(), 3);
        keyboard->ReleaseKey(Qt::Key_P);
    }

    void ControllerHotkeyCombinationRepeatsPerPress() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
        const auto bind = [&](Settings::NativeButton::Values button, Qt::Key key) {
            controller.SetButtonParam(
                button, Common::ParamPackage{InputCommon::GenerateKeyboardParam(key)});
        };
        bind(Settings::NativeButton::Home, Qt::Key_H);
        bind(Settings::NativeButton::DUp, Qt::Key_Up);
        bind(Settings::NativeButton::A, Qt::Key_C);
        ControllerShortcut shortcut(&controller);
        shortcut.SetKey(std::string("Home+Dpad_Up"));
        QSignalSpy activated(&shortcut, &ControllerShortcut::Activated);
        auto* const keyboard = input.GetKeyboard();

        // Volume Up: Home stays held and every press of Up counts.
        keyboard->PressKey(Qt::Key_H);
        QCOMPARE(activated.size(), 0);
        for (int i = 1; i <= 3; ++i) {
            keyboard->PressKey(Qt::Key_Up);
            QCOMPARE(activated.size(), i);
            keyboard->PressKey(Qt::Key_C);
            keyboard->ReleaseKey(Qt::Key_C);
            QCOMPARE(activated.size(), i);
            keyboard->ReleaseKey(Qt::Key_Up);
        }
    }

    void UnnamedKeyPressesNoButton() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
        // Settings files store the default keyboard binding of Home and Screenshot like this.
        const Common::ParamPackage no_key{"engine:keyboard,code:0,toggle:0"};
        controller.SetButtonParam(Settings::NativeButton::Home, no_key);
        controller.SetButtonParam(Settings::NativeButton::Screenshot, no_key);
        ControllerShortcut shortcut(&controller);
        shortcut.SetKey(std::string("Screenshot"));
        QSignalSpy activated(&shortcut, &ControllerShortcut::Activated);

        // Qt reports a key it has no name for as 0.
        input.GetKeyboard()->PressKey(0);
        QCOMPARE(activated.size(), 0);
        QVERIFY(!controller.GetHomeButtons().home.Value());
    }

    void TouchMappingRefusesUnnamedKey() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        const std::vector maps{Settings::TouchFromButtonMap{"default", {}}};
        QWidget parent;
        ConfigureTouchFromButton dialog(&parent, maps, &input);
        dialog.NewBinding({10, 20});
        for (const int key : {0, int{Qt::Key_C}}) {
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
            QCoreApplication::sendEvent(&dialog, &press);
        }
        dialog.ApplyConfiguration();
        const auto buttons = dialog.GetMaps().front().buttons;
        QCOMPARE(buttons.size(), std::size_t{1});
        QCOMPARE(Common::ParamPackage{buttons.front()}.Get("code", 0), int{Qt::Key_C});
    }

    void ControlsShowsNoKeyAsNotSet() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        auto& players = Settings::values.players.GetValue();
        const auto old_players = players;
        SCOPE_EXIT {
            players = old_players;
        };
        Core::System system;
        auto* const controller =
            system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        const auto bind = [&](Settings::NativeButton::Values button, int key) {
            controller->SetButtonParam(
                button, Common::ParamPackage{InputCommon::GenerateKeyboardParam(key)});
        };
        bind(Settings::NativeButton::A, Qt::Key_C);
        bind(Settings::NativeButton::Home, 0);
        bind(Settings::NativeButton::Screenshot, 0);

        InputProfiles profiles;
        QWidget parent;
        ConfigureInputPlayer page(&parent, 0, nullptr, &input, &profiles, system.HIDCore(), false);
        const auto label = [&](const char* name) {
            return page.findChild<QPushButton*>(QLatin1String(name))->text();
        };
        QCOMPARE(label("buttonA"), QStringLiteral("C"));
        QCOMPARE(label("buttonHome"), QStringLiteral("[not set]"));
        QCOMPARE(label("buttonScreenshot"), QStringLiteral("[not set]"));
    }

    void BigPictureDefaults() {
        QVERIFY(!UISettings::values.big_picture_mode.GetDefault());
        const auto& hotkeys = UISettings::default_hotkeys;
        const auto menu = std::ranges::find(hotkeys, "In-game Menu", &UISettings::Shortcut::name);
        QVERIFY(menu != hotkeys.end());
        QCOMPARE(menu->shortcut.keyseq, std::string("Ctrl+G"));
        QVERIFY(menu->shortcut.controller_keyseq.empty());
        const auto toggle =
            std::ranges::find(hotkeys, "Toggle Big Picture Mode", &UISettings::Shortcut::name);
        QVERIFY(toggle != hotkeys.end());
        QVERIFY(toggle->shortcut.keyseq.empty());
        QVERIFY(toggle->shortcut.controller_keyseq.empty());
    }

    void FrameGeneratorProfileRoundTrip() {
        using Type = Settings::FrameGenType;
        auto& setting = Settings::values.frame_gen_type;
        const auto original = setting.GetValue(true);
        const bool global = setting.UsingGlobal();
        const bool configuring = Settings::IsConfiguringGlobal();
        Settings::SetConfiguringGlobal(true);
        setting.SetGlobal(true);
        SCOPE_EXIT {
            setting.SetValue(original);
            setting.SetGlobal(global);
            Settings::SetConfiguringGlobal(configuring);
        };
        setting.SetValue(Type::Lsfg4);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* widget = builder.BuildWidget(&setting, apply);
        QVERIFY(widget && widget->combobox);
        auto* combo = widget->combobox;
        const int legacy = combo->findData(static_cast<u32>(Type::Lsfg));
        QVERIFY(legacy >= 0);
        const int lsfg4 = combo->findData(static_cast<u32>(Type::Lsfg4));
#ifdef HAS_LSFG4
        QVERIFY(lsfg4 >= 0);
        QCOMPARE(combo->currentIndex(), lsfg4);
#else
        QCOMPARE(lsfg4, -1);
        QCOMPARE(combo->currentData().toUInt(), static_cast<u32>(setting.GetDefault()));
#endif
        QCOMPARE(apply.size(), 1U);
        apply.front()(false);
        QCOMPARE(setting.GetValue(), Type::Lsfg4);
        combo->setCurrentIndex(legacy);
        combo->activated(legacy);
        apply.front()(false);
        QCOMPARE(setting.GetValue(), Type::Lsfg);
    }

#ifdef HAS_LSFG4
    void Lsfg4SteamLibraries() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString path = QDir(temp.path()).canonicalPath();
        QVERIFY(!path.isEmpty());
        const QDir base(path);
        const QString client = base.filePath(QStringLiteral("Steam"));
        const QString modern = base.filePath(QStringLiteral("游戏 Library"));
        const QString legacy = base.filePath(QStringLiteral("Legacy"));
        const QString ignored = base.filePath(QStringLiteral("Ignored"));
        const QString folder = QStringLiteral("/steamapps/common/Lossless Scaling");
        const QString model = folder + QStringLiteral("/Lossless.dll");
        for (const QString& root : {client, modern, legacy, ignored}) {
            QVERIFY(QDir().mkpath(root + folder));
            QFile dll(root + model);
            QVERIFY(dll.open(QIODevice::WriteOnly));
        }

        const auto escape = [](const QString& root) {
            QString native = QDir::toNativeSeparators(root);
            return native.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
        };
        const QByteArray data = QStringLiteral(R"vdf("LibraryFolders"
        {
            "0" { "path" "%1" "apps" { "123" "%3" } }
            "1" "%2"
            "2" { "path" "%1" }
            // "3" "%3"
            "4" { "path" "%3/../Ignored" }
        })vdf")
                                    .arg(escape(modern), escape(legacy), escape(ignored))
                                    .toUtf8();
        QFile vdf(client + QStringLiteral("/steamapps/libraryfolders.vdf"));
        QVERIFY(vdf.open(QIODevice::WriteOnly));
        QCOMPARE(vdf.write(data), data.size());
        vdf.close();

        const QStringList expected{client + model, modern + model, legacy + model};
        QCOMPARE(Lsfg4::FindSteamModels({client, client}), expected);
    }

    void Lsfg4ModelFiles() {
        using namespace VideoCore::FrameGen;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QFile file(temp.filePath(QStringLiteral("Lossless.dll")));
        const auto path = QFileInfo(file).filesystemFilePath();
        std::vector<u8> bytes;
        LosslessModels models{true, true, true, true, true};
        QCOMPARE(ReadLosslessModels(path, bytes, models), LosslessStatus::NotInstalled);
        QVERIFY(!models.needs_translation_without_fp16);
        QVERIFY(!models.classic && !models.lsfg4 && !models.native_fp16 && !models.fp16_only);
        QCOMPARE(ReadLsfg4Model(path, bytes), LosslessStatus::NotInstalled);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("MZ not a model"), 14);
        file.close();
        QCOMPARE(ReadLsfg4Model(path, bytes), LosslessStatus::MissingShaders);
        QCOMPARE(ReadLosslessModels(path, bytes, models), LosslessStatus::MissingShaders);
        QVERIFY(!models.needs_translation_without_fp16);
        QVERIFY(!models.classic && !models.lsfg4 && !models.native_fp16 && !models.fp16_only);
        QVERIFY(file.resize(129 * 1024 * 1024));
        QCOMPARE(ReadLsfg4Model(path, bytes), LosslessStatus::FileTooLarge);
        QCOMPARE(ReadLosslessModels(path, bytes, models), LosslessStatus::FileTooLarge);
    }

    void Lsfg4DialogStatus_data() {
        QTest::addColumn<bool>("big_picture");
        QTest::newRow("desktop") << false;
        QTest::newRow("controller") << true;
    }

    void Lsfg4DialogStatus() {
        QFETCH(bool, big_picture);
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto original = GetEdenPath(EdenPath::LosslessDir);
        const bool old_big_picture = Spotlight::IsBigPictureActive();
        SCOPE_EXIT {
            SetEdenPath(EdenPath::LosslessDir, original);
            Spotlight::SetBigPictureActive(old_big_picture);
        };
        SetEdenPath(EdenPath::LosslessDir, QDir(temp.path()).filesystemPath());
        Spotlight::SetBigPictureActive(big_picture);
        const auto path = QFileInfo(VideoCore::FrameGen::GetLosslessDllPath()).filePath();
        QLockFile other_import(path + QStringLiteral(".lock"));
        QVERIFY(other_import.tryLock());
        QWidget parent;
        QTimer::singleShot(0, &parent, [&] {
            auto* dialog = parent.findChild<QDialog*>();
            QVERIFY(dialog);
            SCOPE_EXIT {
                dialog->reject();
            };
            auto* notice = dialog->findChild<QWidget*>(QStringLiteral("graphicsPanelNotice"));
            QVERIFY(notice && notice->isVisible());
            for (auto* label : notice->findChildren<QLabel*>()) {
                if (label->wordWrap()) {
                    label->setText(
                        QStringLiteral("An import failed. Please try again. ").repeated(12));
                    const int needed = label->heightForWidth(label->width());
                    QTRY_VERIFY_WITH_TIMEOUT(label->height() >= needed, 250);
                    dialog->setMaximumHeight(350);
                    auto* scroll = dialog->findChild<QScrollArea*>();
                    QVERIFY(scroll);
                    QTRY_VERIFY(scroll->verticalScrollBar()->maximum() > 0);
                    QTRY_VERIFY(label->height() >= label->heightForWidth(label->width()));
                    auto* close = FindButton(*dialog, QStringLiteral("Close"));
                    QVERIFY(close && close->isVisible() && !scroll->isAncestorOf(close));
                    const auto center = close->mapTo(dialog, close->rect().center());
                    QVERIFY(dialog->rect().contains(center));
                    return;
                }
            }
            QFAIL("Missing status text");
        });
        Lsfg4Panel::OpenDialog(&parent);
    }

    void Lsfg4Import_data() {
        QTest::addColumn<bool>("per_game");
        QTest::newRow("global") << false;
        QTest::newRow("per-game") << true;
    }

    // Opt in locally with a licensed Steam installation. Never write to the real user directory.
    void Lsfg4Import() {
        QFETCH(bool, per_game);
        if (!qEnvironmentVariableIsSet("LICHII_TEST_LSFG4_STEAM")) {
            QSKIP("Requires a local Steam copy of Lossless Scaling with both models");
        }
        using namespace Common::FS;
        using namespace VideoCore::FrameGen;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto original = GetEdenPath(EdenPath::LosslessDir);
        // Keep the files used by Browse outside the watched model directory.
        QDir root(temp.filePath(QStringLiteral("user")));
        QVERIFY(root.mkpath(QStringLiteral("lossless")));
        const auto dir = QDir(root.filePath(QStringLiteral("lossless"))).filesystemPath();
        const bool native_disabled = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
        const bool global = Settings::IsConfiguringGlobal();
        SCOPE_EXIT {
            SetEdenPath(EdenPath::LosslessDir, original);
            QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, native_disabled);
            Settings::SetConfiguringGlobal(global);
        };
        SetEdenPath(EdenPath::LosslessDir, dir);
        QCOMPARE(GetLosslessDllPath().parent_path(), dir);
        QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
        Settings::SetConfiguringGlobal(!per_game);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* enabled = builder.BuildWidget(&Settings::values.frame_gen, apply);
        auto* type = builder.BuildWidget(&Settings::values.frame_gen_type, apply);
        auto* hdr = builder.BuildWidget(&Settings::values.hdr_mode, apply);
        QVERIFY(enabled && enabled->checkbox && type && type->combobox && hdr && hdr->combobox);
        enabled->checkbox->setChecked(true);
        const auto initial =
            per_game ? Settings::FrameGenType::Lsfg : Settings::FrameGenType::Lsfg4;
        type->combobox->setCurrentIndex(type->combobox->findData(static_cast<u32>(initial)));
        hdr->combobox->setCurrentIndex(
            hdr->combobox->findData(static_cast<u32>(Settings::HdrMode::Off)));
        Spotlight::SettingsPage page(nullptr, per_game);
        const int category =
            page.AddCategory(QStringLiteral("Graphics"), {}, QStringLiteral("gear"), Qt::magenta);
        page.SetAdvancedSections(category,
                                 {{ QStringLiteral("Frame generation"),
                                    {},
                                    {QStringLiteral("lsfg4_model")},
                                    QStringLiteral("Graphics") }});
        page.SetAdvancedBuilder(
            category, [&] { Lsfg4Panel::AddToSettings(&page, category, &source, false); });
        page.resize(1000, 700);
        page.show();
        page.SetCategory(category);
        auto* steam = FindButton(page, QStringLiteral("Import from Steam"));
        auto* browse = FindButton(page, QStringLiteral("Browse…"));
        QVERIFY(steam && browse);
        QTRY_VERIFY(steam->isEnabled());
        const QString destination = QFileInfo(GetLosslessDllPath()).filePath();
        QVERIFY(!QFile::exists(destination));
        const auto message = [&](const QString& text) {
            return std::ranges::any_of(page.findChildren<QLabel*>(), [&](const auto* label) {
                return label->isVisible() && label->text().contains(text);
            });
        };
        QVERIFY(message(QStringLiteral("Import once to use either model")));
        QCOMPARE(message(QStringLiteral("SPIR-V 1.4")), per_game);
        QLockFile other_import(destination + QStringLiteral(".lock"));
        QVERIFY(other_import.tryLock(0));
        steam->click();
        QVERIFY(!QFile::exists(destination));
        QVERIFY(message(QStringLiteral("Another import is in progress")));
        QVERIFY(message(QStringLiteral("Lossless.dll.lock")));
        QVERIFY(message(QStringLiteral("any computer")));
        QVERIFY(!steam->isEnabled() && !browse->isEnabled());
        other_import.unlock();
        QTRY_VERIFY(steam->isEnabled() && browse->isEnabled());
        QVERIFY(message(QStringLiteral("Import once to use either model")));
        steam->click();
        QTRY_VERIFY(browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        std::vector<u8> bytes;
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), bytes), LosslessStatus::Ok);
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        QCOMPARE(message(QStringLiteral("SPIR-V 1.4")), per_game);
        LosslessModels models;
        std::vector<u8> inspected;
        QCOMPARE(ReadLosslessModels(GetLosslessDllPath(), inspected, models), LosslessStatus::Ok);
        QVERIFY(models.classic && models.lsfg4 && inspected == bytes);
        QCOMPARE(GetInstalledLosslessStatus(), LosslessStatus::Ok);
        ShaderModules modules;
        auto variant = ShaderVariant::NativeFp16;
        QCOMPARE(LoadShaderModules(variant, modules), LosslessStatus::Ok);
        QCOMPARE(variant, ShaderVariant::ClassicDxbc);
        QVERIFY(!models.native_fp16 && !models.fp16_only);
        QVERIFY(models.needs_translation_without_fp16);
        QCOMPARE(modules.size(), 25U);
        ShaderModules cached;
        variant = ShaderVariant::NativeFp32;
        QCOMPARE(LoadShaderModules(variant, cached), LosslessStatus::Ok);
        QCOMPARE(variant, ShaderVariant::ClassicDxbc);
        QVERIFY(modules == cached);
        const QString copy = temp.filePath(QStringLiteral("Manual copy.dll"));
        QVERIFY(QFile::rename(destination, copy));
        QTRY_VERIFY(steam->isEnabled());
        // Extra data outside the resources must not apply the 4.0 limit to classic shaders.
        QFile large(temp.filePath(QStringLiteral("Large.dll")));
        QVERIFY(QFile::copy(copy, large.fileName()));
        QVERIFY(large.resize(65 * 1024 * 1024));
        const auto large_path = QFileInfo(large).filesystemFilePath();
        QCOMPARE(ReadLsfg4Model(large_path, inspected), LosslessStatus::FileTooLarge);
        QCOMPARE(ReadLosslessModels(large_path, inspected, models), LosslessStatus::Ok);
        QVERIFY(models.classic && !models.lsfg4);
        const auto choose = [&](const QString& file, std::function<void()> on_confirm = {}) {
            QTimer::singleShot(0, &page, [file, on_confirm, &page] {
                auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
                QVERIFY(dialog);
                dialog->selectFile(file);
                static_cast<QDialog*>(dialog)->accept();
                if (on_confirm) {
                    QTimer::singleShot(0, &page, on_confirm);
                }
            });
            browse->click();
        };
        QFile bad(temp.filePath(QStringLiteral("Wrong.dll")));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("bad");
        bad.close();
        choose(bad.fileName());
        QVERIFY(!QFile::exists(destination));
        QVERIFY(message(QStringLiteral("no supported LSFG model")));
        choose(copy);
        QTRY_VERIFY(browse->isEnabled());
        std::vector<u8> imported;
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        choose(bad.fileName());
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        choose(copy);
        QTRY_VERIFY(browse->isEnabled());
        const auto backup = destination + QStringLiteral(".bak");
        QVERIFY(!QFile::exists(backup));
        // Another instance can replace the DLL after the scan has already finished.
        // Leave the panel open without changing any settings.
        QVERIFY(QFile::remove(destination));
        QTRY_VERIFY_WITH_TIMEOUT(steam->isEnabled(), 3000);
        QVERIFY(message(QStringLiteral("Found LSFG 3.1 and 4.0")));
        if (per_game) {
            // A directory at the target forces a backup failure after taking the import lock.
            QVERIFY(QDir().mkdir(destination));
            QTimer::singleShot(0, &page, [] {
                QTest::keyClick(QApplication::activeModalWidget(), Qt::Key_Return);
            });
            steam->click();
            QVERIFY(message(QStringLiteral("Could not back up")));
            QVERIFY(other_import.tryLock(0));
            QTRY_VERIFY(message(QStringLiteral("Another import is in progress")));
            other_import.unlock();
            QTRY_VERIFY(steam->isEnabled());
            QVERIFY(message(QStringLiteral("Could not back up")));
            QVERIFY(QDir().rmdir(destination));
        } else {
            // Recreate the folder while the panel stays open, then replace the DLL again.
            QVERIFY(root.rename(QStringLiteral("lossless"), QStringLiteral("previous")));
            QVERIFY(root.mkdir(QStringLiteral("lossless")));
            QVERIFY(QFile::copy(copy, destination));
            QTRY_VERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
            QVERIFY(QFile::remove(destination));
            QTRY_VERIFY(steam->isEnabled());
        }
        QVERIFY(other_import.tryLock(0));
        steam->click();
        QVERIFY(!message(QStringLiteral("Could not back up")));
        QVERIFY(QFile::copy(copy, destination));
        QTest::qWait(600); // Keep the lock across a retry, even with a valid model on disk.
        QVERIFY(message(QStringLiteral("Another import is in progress")));
        QVERIFY(!steam->isEnabled() && !browse->isEnabled());
        other_import.unlock();
        QTRY_VERIFY(browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        QVERIFY(!QFile::exists(backup));
        QVERIFY(QFile::remove(destination));
        // Finish the scan of the empty folder without processing its queued GUI callback.
        // A competing import commits and releases its lock before that callback runs.
        enabled->checkbox->setChecked(false);
        enabled->checkbox->setChecked(true);
        QVERIFY(message(QStringLiteral("Checking the installed model")));
        QVERIFY(QThreadPool::globalInstance()->waitForDone(5000));
        QVERIFY(other_import.tryLock(0));
        QVERIFY(QFile::copy(copy, destination));
        other_import.unlock();
        QTRY_VERIFY(browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        QVERIFY(QFile::remove(destination));
        QVERIFY(QFile::copy(bad.fileName(), destination));
        enabled->checkbox->setChecked(false);
        enabled->checkbox->setChecked(true);
        QTRY_VERIFY(steam->isEnabled());
        bool locked_during_confirmation = false;
        bool warned_unknown = false;
        bool warned_translation = false;
        QTimer::singleShot(0, &page, [&] {
            locked_during_confirmation = !other_import.tryLock(0) &&
                                         other_import.error() == QLockFile::LockFailedError;
            auto* dialog = QApplication::activeModalWidget();
            QVERIFY(dialog);
            warned_unknown = std::ranges::any_of(dialog->findChildren<QLabel*>(), [](auto* label) {
                return label->text().contains(QStringLiteral("could not verify"));
            });
            warned_translation =
                std::ranges::any_of(dialog->findChildren<QLabel*>(), [](auto* label) {
                    return label->text().contains(QStringLiteral("SPIR-V 1.4"));
                });
            QTest::keyClick(dialog, Qt::Key_Escape);
        });
        steam->click();
        QVERIFY(locked_during_confirmation);
        QVERIFY(warned_unknown);
        QVERIFY(warned_translation);
        QCOMPARE(QFileInfo(destination).size(), 3);
        QVERIFY(!QFile::exists(backup));
        QVERIFY(other_import.tryLock(0));
        steam->click();
        QVERIFY(message(QStringLiteral("Another import is in progress")));
        QCOMPARE(QFileInfo(destination).size(), 3);
        QVERIFY(!QFile::exists(backup));
        other_import.unlock();
        QTRY_VERIFY(steam->isEnabled());
        QTimer::singleShot(
            0, &page, [] { QTest::keyClick(QApplication::activeModalWidget(), Qt::Key_Return); });
        steam->click();
        QTRY_VERIFY(browse->isEnabled());
        QCOMPARE(QFileInfo(backup).size(), 3);
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        type->combobox->setCurrentIndex(
            type->combobox->findData(static_cast<u32>(Settings::FrameGenType::Lsfg4)));
        QTRY_VERIFY(browse->isEnabled());
        hdr->combobox->setCurrentIndex(
            hdr->combobox->findData(static_cast<u32>(Settings::HdrMode::On)));
        QVERIFY(message(QStringLiteral("Turn HDR off")));
        enabled->checkbox->setChecked(false);
        QVERIFY(!browse->isVisible());
        enabled->checkbox->setChecked(true);
        QTRY_VERIFY(browse->isEnabled() && browse->isVisible());
        // Switching models starts a scan synchronously. Take the lock before the event
        // loop can deliver the watcher's completion, even if the worker already finished.
        type->combobox->setCurrentIndex(
            type->combobox->findData(static_cast<u32>(Settings::FrameGenType::Lsfg)));
        QVERIFY(message(QStringLiteral("Checking the installed model")));
        QVERIFY(other_import.tryLock(0));
        QTRY_VERIFY(message(QStringLiteral("Another import is in progress")));
        QVERIFY(!steam->isEnabled() && !browse->isEnabled());
        other_import.unlock();
        QTRY_VERIFY(browse->isVisible() && browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        QVERIFY(!message(QStringLiteral("Turn HDR off")));
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        // Damage one model in a disposable copy. The other must remain detectable, and
        // choosing the wrong file must never overwrite the shared installation.
        ShaderResources resources;
        QCOMPARE(ReadShaderResources(GetLosslessDllPath(), resources), LosslessStatus::Ok);
        const u32 damaged_id = per_game ? 401 : PerformanceShader::MIPMAPS;
        QVERIFY(resources.contains(damaged_id));
        const auto resource = std::ranges::search(imported, resources.at(damaged_id));
        QVERIFY(!resource.empty());
        *resource.begin() ^= 1;
        QFile partial(temp.filePath(QStringLiteral("Partial.dll")));
        QVERIFY(partial.open(QIODevice::WriteOnly));
        const auto size = static_cast<qint64>(imported.size());
        QCOMPARE(partial.write(reinterpret_cast<const char*>(imported.data()), size), size);
        partial.close();
        QCOMPARE(ReadLosslessModels(QFileInfo(partial).filesystemFilePath(), inspected, models),
                 LosslessStatus::Ok);
        QCOMPARE(models.classic, per_game);
        QCOMPARE(models.lsfg4, !per_game);
        if (per_game) {
            choose(partial.fileName(), [] {
                auto* dialog = QApplication::activeModalWidget();
                QVERIFY(dialog);
                const bool warned =
                    std::ranges::any_of(dialog->findChildren<QLabel*>(), [](const auto* label) {
                        return label->text().contains(QStringLiteral("removes LSFG 4.0"));
                    });
                QTest::keyClick(dialog, Qt::Key_Escape);
                QVERIFY(warned);
            });
        } else {
            choose(partial.fileName());
            QVERIFY(message(QStringLiteral("only supports LSFG 4.0")));
        }
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        QVERIFY(!QFile::exists(backup + QStringLiteral(".1")));
        type->combobox->setCurrentIndex(
            type->combobox->findData(static_cast<u32>(Settings::FrameGenType::OpticalFlow)));
        QVERIFY(!browse->isVisible());
    }
#endif

#ifdef LICHII_ENABLE_VTX_HLE
    void GraphicsPathRows_data() {
        QTest::addColumn<bool>("per_game");
        QTest::newRow("global") << false;
        QTest::newRow("per game") << true;
    }

    void GraphicsPathRows() {
        QFETCH(bool, per_game);
        using Settings::GraphicsPath;
        using Spotlight::SettingsPage;
        auto& path = Settings::values.graphics_path;
        const auto original = path.GetValue(true);
        SCOPE_EXIT {
            path.SetGlobal(true);
            path.SetValue(original);
            Settings::SetConfiguringGlobal(true);
        };
        path.SetGlobal(true);
        path.SetValue(GraphicsPath::Emulated);
        Settings::SetConfiguringGlobal(!per_game);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* editor = builder.BuildWidget(&path, apply);
        QVERIFY(editor && editor->combobox);
        (new QVBoxLayout(&source))->addWidget(editor);
        SettingsPage page(nullptr, per_game);
        const int quick = page.AddQuickCategory();
        const int graphics = page.AddCategory(QStringLiteral("Graphics"), {}, {}, {});
        Spotlight::AddQuickSettings(&page, quick, &source, &source, &source, false, [] {}, [] {});
        page.SetAdvancedSections(graphics, {{{}, {}, {QStringLiteral("graphics_path")},
                                             QStringLiteral("Picture")}});
        page.AddPage(graphics, &source, QStringLiteral("Picture"));
        page.SetCategory(quick);
        page.show();
        auto* buttons = page.CurrentPanel()->findChild<Spotlight::SegmentedControl*>();
        QVERIFY(buttons);
        const int nvn = editor->combobox->findData(static_cast<u32>(GraphicsPath::Hle));
        const int gpu = editor->combobox->findData(static_cast<u32>(GraphicsPath::Emulated));
        QCOMPARE(buttons->CurrentIndex(), gpu);
        buttons->SetCurrentIndex(nvn);
        page.SetCategory(graphics);
        auto* combo = page.CurrentPanel()->findChild<QComboBox*>();
        QVERIFY(combo && combo != editor->combobox);
        QCOMPARE(combo->currentIndex(), nvn);
        SettingsPage::SetComboIndex(combo, gpu);
        QCOMPARE(buttons->CurrentIndex(), gpu);
        QCOMPARE(path.GetValue(), GraphicsPath::Emulated);
        SettingsPage::SetComboIndex(combo, nvn);
        QCOMPARE(buttons->CurrentIndex(), nvn);
        QCOMPARE(path.GetValue(), GraphicsPath::Emulated);
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search);
        search->setText(QStringLiteral("nvn"));
        QVERIFY(combo->isVisible());
        QVERIFY(!buttons->isVisible());
        search->clear();
        for (const auto& save : apply) {
            save(false);
        }
        QCOMPARE(path.GetValue(), GraphicsPath::Hle);
        if (per_game) {
            QCOMPARE(path.GetValue(true), GraphicsPath::Emulated);
            page.SetCategory(quick);
            auto* reset =
                page.CurrentPanel()->findChild<QAbstractButton*>(QStringLiteral("overrideReset"));
            QVERIFY(reset);
            reset->click();
            QCOMPARE(combo->currentIndex(), gpu);
            QCOMPARE(buttons->CurrentIndex(), gpu);
            for (const auto& save : apply) {
                save(false);
            }
            QVERIFY(path.UsingGlobal());
        }
    }

    void GraphicsPathStatus() {
        using ConfigurationShared::GetGraphicsPathStatus;
        using Settings::GraphicsPath;
        auto& path = Settings::values.graphics_path;
        const auto original = path.GetValue(true);
        const bool switch2 = Settings::CurrentProgramIsSwitch2();
        const auto fallback = Settings::GetNvnFallbackReason();
        const auto environment = qgetenv("EDEN_NX2_NVN_HLE");
        SCOPE_EXIT {
            path.SetGlobal(true);
            path.SetValue(original);
            Settings::SetCurrentProgramIsSwitch2(switch2);
            Settings::SetNvnFallbackReason(fallback);
            if (environment.isNull()) {
                qunsetenv("EDEN_NX2_NVN_HLE");
            } else {
                qputenv("EDEN_NX2_NVN_HLE", environment);
            }
        };
        qunsetenv("EDEN_NX2_NVN_HLE");
        Settings::SetNvnFallbackReason({});
        Settings::SetCurrentProgramIsSwitch2(true);
        path.SetGlobal(true);
        path.SetValue(GraphicsPath::Emulated);
        QCOMPARE(GetGraphicsPathStatus(std::nullopt).name, QStringLiteral("Emulated GPU"));
        QCOMPARE(GetGraphicsPathStatus(false).name, QStringLiteral("Emulated GPU"));
        qputenv("EDEN_NX2_NVN_HLE", "1");
        const auto forced = GetGraphicsPathStatus(true);
        QCOMPARE(forced.name, QStringLiteral("NVN"));
        QVERIFY(forced.tooltip.contains(QStringLiteral("EDEN_NX2_NVN_HLE=1")));
        qunsetenv("EDEN_NX2_NVN_HLE");
        path.SetGlobal(false);
        path.SetValue(GraphicsPath::Hle);
        QCOMPARE(GetGraphicsPathStatus(std::nullopt).name, QStringLiteral("Emulated GPU"));
        QCOMPARE(GetGraphicsPathStatus(true).name, QStringLiteral("NVN"));
        Settings::SetCurrentProgramIsSwitch2(false);
        const auto unsupported = GetGraphicsPathStatus(false);
        QCOMPARE(unsupported.name, QStringLiteral("Emulated GPU"));
        QVERIFY(unsupported.tooltip.contains(QStringLiteral("Switch 2")));
        Settings::SetCurrentProgramIsSwitch2(true);
        Settings::SetNvnFallbackReason("This game has no supported NVN graphics entry point.");
        QVERIFY(GetGraphicsPathStatus(false).tooltip.contains(QStringLiteral("entry point")));
        qputenv("EDEN_NX2_NVN_HLE", "0");
        QVERIFY(GetGraphicsPathStatus(false).tooltip.contains(QStringLiteral("EDEN_NX2_NVN_HLE=0")));
        path.SetGlobal(true);
        path.SetValue(GraphicsPath::Hle);
        QCOMPARE(GetGraphicsPathStatus(std::nullopt).name, QStringLiteral("NVN"));
    }
#endif

    void PresetsAndInheritance() {
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto& values = Settings::values;
        auto* fps = builder.BuildWidget(&values.fps_limit, apply);
        auto* scale = builder.BuildWidget(&values.resolution_setup, apply);
        QVERIFY(fps && scale);
        Spotlight::SettingsPage page(nullptr, true);
        const int quick = page.AddQuickCategory();
        Spotlight::AddQuickSettings(&page, quick, &source, &source, &source, false, [] {}, [] {});
        page.SetCategory(quick);
        page.show();
        auto* twice = FindButton(page, QStringLiteral("2×"));
        auto* sixty = FindButton(page, QStringLiteral("60"));
        auto* custom = FindButton(page, QStringLiteral("Custom"));
        QVERIFY(twice && sixty && custom);
        twice->click();
        sixty->click();
        QCOMPARE(scale->combobox->currentData().toUInt(),
                 static_cast<u32>(Settings::ResolutionSetup::Res2X));
        QCOMPARE(fps->spinbox->value(), 60);
        custom->click();
        auto* dialog = page.findChild<QDialog*>();
        QVERIFY(dialog);
        auto* edit = dialog->findChild<QLineEdit*>();
        auto* accept = FindButton(*dialog, QStringLiteral("Apply"));
        QVERIFY(edit && accept);
        edit->setText(QStringLiteral("481"));
        accept->click();
        QVERIFY(dialog->isVisible());
        QCOMPARE(fps->spinbox->value(), 60);
        edit->setText(QStringLiteral("90"));
        accept->click();
        QCOMPARE(fps->spinbox->value(), 90);
        for (const auto& save : apply) {
            save(false);
        }
        QCOMPARE(values.fps_limit.GetValue(), 90U);
        QCOMPARE(values.resolution_setup.GetValue(), Settings::ResolutionSetup::Res2X);
        QCOMPARE(values.fps_limit.GetValue(true), 0U);
        for (auto* reset : page.findChildren<QAbstractButton*>(QStringLiteral("overrideReset"))) {
            reset->click();
        }
        for (const auto& save : apply) {
            save(false);
        }
        QVERIFY(values.fps_limit.UsingGlobal());
        QVERIFY(values.resolution_setup.UsingGlobal());
        Settings::SetConfiguringGlobal(true);
    }

    void RestoreGlobalAudioEngine() {
        auto& values = Settings::values;
        const auto original = values.sink_id.GetValue(true);
        const auto original_device = values.audio_output_device_id.GetValue(true);
        SCOPE_EXIT {
            values.sink_id.SetGlobal(true);
            values.audio_output_device_id.SetGlobal(true);
            values.audio_input_device_id.SetGlobal(true);
            values.sink_id.SetValue(original);
            values.audio_output_device_id.SetValue(original_device);
            Settings::SetConfiguringGlobal(true);
        };
        // Cubeb and auto open the PC's sound system, which a build machine doesn't have.
        const auto global = QStringLiteral("sdl3");
        const std::string unplugged = "Unplugged headset";
        values.sink_id.SetValue(Settings::AudioEngine::Sdl3);
        values.audio_output_device_id.SetValue(unplugged);
        Settings::SetConfiguringGlobal(false);

        Core::System system;
        QWidget parent;
        ConfigurationShared::Builder builder(&parent, true);
        auto group = std::make_shared<std::vector<ConfigurationShared::Tab*>>();
        ConfigureAudio audio(system, group, builder, &parent);
        QComboBox* engines = nullptr;
        for (auto* combo : audio.findChildren<QComboBox*>()) {
            if (combo->findText(global) >= 0) {
                engines = combo;
            }
        }
        QVERIFY(engines);
        QCOMPARE(engines->currentText(), global);
        engines->setCurrentText(QStringLiteral("null"));
        QVERIFY(!values.sink_id.UsingGlobal());

        auto* restore = engines->parentWidget()->findChild<QPushButton*>();
        QVERIFY(restore);
        restore->click();
        QCOMPARE(engines->currentText(), global);
        QVERIFY(values.sink_id.UsingGlobal());
        QVERIFY(values.audio_output_device_id.UsingGlobal());
        QVERIFY(values.audio_input_device_id.UsingGlobal());

        audio.ApplyConfiguration();
        QCOMPARE(values.sink_id.GetValue(true), Settings::AudioEngine::Sdl3);
        QCOMPARE(values.audio_output_device_id.GetValue(true), unplugged);

        engines->setCurrentText(QStringLiteral("null"));
        audio.ApplyConfiguration();
        QCOMPARE(values.sink_id.GetValue(), Settings::AudioEngine::Null);
        QCOMPARE(values.sink_id.GetValue(true), Settings::AudioEngine::Sdl3);
    }

    void UnlimitedSpeedInheritance() {
        auto& values = Settings::values;
        const auto limited = values.use_speed_limit.GetValue(true);
        values.use_speed_limit.SetValue(false);
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* speed = builder.BuildWidget(&values.speed_limit, apply);
        QVERIFY(speed && speed->checkbox && speed->spinbox);
        auto* control = Spotlight::SettingsPage::BindSetting(speed);
        control->setParent(&source);
        const auto* status = control->findChild<QLabel*>(QStringLiteral("overrideStatus"));
        QVERIFY(status);
        QCOMPARE(status->text(), QStringLiteral("Global · Unlimited"));
        speed->checkbox->click();
        QCOMPARE(status->text(), QStringLiteral("Changed · Global: Unlimited"));
        Settings::SetConfiguringGlobal(true);
        values.use_speed_limit.SetValue(limited);
    }

    void HostRoomUsesShownPort_data() {
        QTest::addColumn<int>("saved");
        QTest::addColumn<QString>("typed");
        QTest::addColumn<int>("hosted");
        QTest::newRow("restored custom") << 26001 << QString{} << 26001;
        QTest::newRow("restored default") << 24872 << QString{} << 24872;
        QTest::newRow("restored zero") << 0 << QString{} << 24872;
        QTest::newRow("typed custom") << 24872 << QStringLiteral("26002") << 26002;
        QTest::newRow("typed zero") << 26001 << QStringLiteral("0") << 24872;
    }

    void HostRoomUsesShownPort() {
        QFETCH(int, saved);
        QFETCH(QString, typed);
        QFETCH(int, hosted);
        if (!Network::GetSelectedNetworkInterface()) {
            QSKIP("Hosting needs a network interface");
        }

        QVERIFY(Network::Init());
        SCOPE_EXIT {
            Network::Shutdown();
        };
        auto& values = UISettings::values;
        values.multiplayer_room_port = static_cast<u16>(saved);
        values.multiplayer_room_nickname = std::string{"Player"};
        values.multiplayer_room_name = std::string{"Port test"};
        values.multiplayer_host_type = u8{1};

        QStandardItemModel library;
        auto* game = new QStandardItem;
        game->setData(QVariant::fromValue(GameListItemType::Game), GameListItem::TypeRole);
        game->setData(QStringLiteral("Game"), GameListItemPath::TitleRole);
        game->setData(QVariant::fromValue(qulonglong{1}), GameListItemPath::ProgramIdRole);
        library.appendRow(game);

        Core::System system;
        QWidget parent;
        HostRoomWindow window(&parent, &library, nullptr, system);
        auto* port = window.findChild<QLineEdit*>(QStringLiteral("port"));
        auto* host = window.findChild<QPushButton*>(QStringLiteral("host"));
        QVERIFY(port && host);
        QCOMPARE(port->text(), QString::number(saved));
        if (!typed.isEmpty()) {
            port->clear();
            QTest::keyClicks(port, typed);
        }
        QString error;
        QTimer::singleShot(0, &window, [&error] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                error = box->text();
                box->close();
            }
        });
        host->click();
        QCOMPARE(error, QString{});

        const auto member = Network::GetRoomMember().lock();
        QVERIFY(member);
        QTRY_VERIFY(member->IsConnected());
        QCOMPARE(int{Network::GetRoom().lock()->GetRoomInformation().port}, hosted);
        QCOMPARE(int{values.multiplayer_room_port.GetValue()}, hosted);
    }

    void AliasDestinations() {
        Spotlight::SettingsPage page(nullptr, false);
        const int quick = page.AddQuickCategory();
        const int graphics =
            page.AddCategory(QStringLiteral("Graphics"), {}, QStringLiteral("monitor"), Qt::yellow);
        const auto shader_key = QStringLiteral("use_asynchronous_shaders");
        const auto skip_key = QStringLiteral("skip_cpu_inner_invalidation");
        const auto present_key = QStringLiteral("async_presentation");
        page.SetAdvancedSections(
            graphics, {{{}, {}, {shader_key, skip_key}, QStringLiteral("Advanced graphics")},
                       {{}, {}, {present_key}, QStringLiteral("Vulkan")}});
        auto* shader = new QCheckBox;
        auto* invalidation = new QCheckBox;
        auto* presentation = new QCheckBox;
        page.AddAdvancedRow(graphics, shader_key, QStringLiteral("Shader"), {}, shader);
        page.AddAdvancedRow(graphics, skip_key, QStringLiteral("Invalidation"), {}, invalidation);
        page.AddAdvancedRow(graphics, present_key, QStringLiteral("Presentation"), {},
                            presentation);
        page.SetCategory(quick);
        page.show();
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search);
        search->setText(QStringLiteral("async"));
        QVERIFY(shader->isVisible() && presentation->isVisible());
        QVERIFY(!invalidation->isVisible());
        search->setText(QStringLiteral("skip CPU inner validation"));
        QVERIFY(!shader->isVisible() && !presentation->isVisible());
        QVERIFY(invalidation->isVisible());
        auto* link =
            FindButton(page, QStringLiteral("Show Invalidation in Graphics › Advanced graphics"));
        QVERIFY(link);
        link->click();
        QVERIFY(search->text().isEmpty());
        QVERIFY(invalidation->isVisible() && shader->isVisible());
        QVERIFY(!presentation->isVisible());
    }

    void SettingsTransferSavesAndProfileReload() {
        using Common::FS::EdenPath;
        using FrontendCommon::SettingsTransfer::TransferLock;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto eden = Common::FS::GetEdenPath(EdenPath::EdenDir);
        const auto config_dir = Common::FS::GetEdenPath(EdenPath::ConfigDir);
        QVERIFY(std::filesystem::create_directories(root / "eden"));
        QVERIFY(std::filesystem::create_directories(root / "config" / "input"));
        SCOPE_EXIT {
            std::filesystem::create_directories(eden);
            std::filesystem::create_directories(config_dir);
            Common::FS::SetEdenPath(EdenPath::EdenDir, eden);
            Common::FS::SetEdenPath(EdenPath::ConfigDir, config_dir);
        };
        Common::FS::SetEdenPath(EdenPath::EdenDir, root / "eden");
        Common::FS::SetEdenPath(EdenPath::ConfigDir, root / "config");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        for (const auto purpose : {TransferLock::Purpose::Startup, TransferLock::Purpose::Transfer}) {
            const TransferLock owner{purpose};
            QVERIFY(owner.Exclusive());
            QtConfig config;
            QVERIFY(config.TrySaveAllValues());
            QVERIFY(std::filesystem::is_regular_file(root / "config" / "qt-config.ini"));
        }

        auto& player = Settings::values.players.GetValue()[0];
        const auto previous = player;
        SCOPE_EXIT {
            player = previous;
        };
        const auto path = root / "config" / "input" / "pad.ini";
        QFile file{QString::fromStdU16String(path.u16string())};
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write("[Extra]\nkeep=1\n") > 0);
        file.close();
        InputProfiles profiles;
        QVERIFY(file.remove());
        QVERIFY(std::filesystem::create_directory(path));
        player.buttons[0] = "unchanged";
        QVERIFY(!profiles.LoadProfile("pad", 0));
        QCOMPARE(player.buttons[0], std::string{"unchanged"});

        // The original cached profile, including unrelated keys, must still be usable.
        QVERIFY(std::filesystem::remove(path));
        QVERIFY(profiles.SaveProfile("pad", 0));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll().contains("keep=1"));
    }

    void BlockGameNetworkPersistence() {
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto eden = GetEdenPath(EdenPath::EdenDir);
        const auto config = GetEdenPath(EdenPath::ConfigDir);
        auto& setting = Settings::values.block_game_network;
        const bool previous = setting.GetValue(true);
        SCOPE_EXIT {
            Settings::SetConfiguringGlobal(true);
            Settings::RestoreGlobalState(false);
            setting.SetValue(previous);
            SetEdenPath(EdenPath::EdenDir, eden);
            SetEdenPath(EdenPath::ConfigDir, config);
        };
        QVERIFY(std::filesystem::create_directories(root / "config"));
        SetEdenPath(EdenPath::EdenDir, root);
        SetEdenPath(EdenPath::ConfigDir, root / "config");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        QVERIFY(!setting.RuntimeModifiable());
        {
            QtConfig global;
            QVERIFY(!setting.GetValue());
            setting.SetValue(true);
        }
        setting.SetValue(false);
        QtConfig global;
        QVERIFY(setting.GetValue());
        Settings::SetConfiguringGlobal(false);
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            QVERIFY(setting.UsingGlobal());
            QWidget source;
            ConfigurationShared::Builder builder(&source, true);
            std::vector<std::function<void(bool)>> apply;
            auto* editor = builder.BuildWidget(&setting, apply);
            QVERIFY(editor && editor->checkbox && editor->checkbox->isChecked());
            QCOMPARE(editor->checkbox->text(), QStringLiteral("Block game network access"));
            editor->checkbox->click();
            for (const auto& save : apply) {
                save(false);
            }
            game.SaveAllValues();
        }
        Settings::RestoreGlobalState(false);
        QVERIFY(setting.GetValue());
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            QVERIFY(!setting.UsingGlobal());
            QVERIFY(!setting.GetValue());
            QVERIFY(setting.GetValue(true));
            setting.SetGlobal(true);
            game.SaveAllValues();
        }
        QtConfig restored{"game", Config::ConfigType::PerGameConfig};
        QVERIFY(setting.UsingGlobal());
        QVERIFY(setting.GetValue());
    }

    void ShowLibraryBannerPersistence() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const std::filesystem::path eden_dir = root / "eden";
        const std::filesystem::path config_dir = root / "config";
        QVERIFY(std::filesystem::create_directories(eden_dir));
        QVERIFY(std::filesystem::create_directories(config_dir));

        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        const bool orig_banner = UISettings::values.show_library_banner.GetValue();
        const bool orig_global = UISettings::values.show_library_banner.UsingGlobal();
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
            UISettings::values.show_library_banner.SetGlobal(orig_global);
            UISettings::values.show_library_banner.SetValue(orig_banner);
        };

        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, eden_dir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, config_dir);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        UISettings::values.show_library_banner.SetGlobal(true);
        QVERIFY(UISettings::values.show_library_banner.GetValue());

        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QVERIFY(UISettings::values.show_library_banner.GetValue());
            UISettings::values.show_library_banner.SetValue(false);
            config.SaveAllValues();
        }

        UISettings::values.show_library_banner.SetValue(true);
        {
            QtConfig reloaded{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(UISettings::values.show_library_banner.GetValue(), false);
            UISettings::values.show_library_banner.SetValue(true);
            reloaded.SaveAllValues();
        }

        UISettings::values.show_library_banner.SetValue(false);
        {
            QtConfig reloaded_true{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(UISettings::values.show_library_banner.GetValue(), true);
        }
    }

    void ShowConsoleBadgesPersistence() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        auto& setting = UISettings::values.show_console_badges;
        const bool orig_badges = setting.GetValue();
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
            setting.SetValue(orig_badges);
        };
        QVERIFY(std::filesystem::create_directories(root / "eden"));
        QVERIFY(std::filesystem::create_directories(root / "config"));
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root / "eden");
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, root / "config");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        QVERIFY(setting.GetDefault());
        setting.SetValue(false);
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QVERIFY(setting.GetValue());
            setting.SetValue(false);
            config.SaveAllValues();
        }
        setting.SetValue(true);
        QtConfig reloaded{"qt-config", Config::ConfigType::GlobalConfig};
        QVERIFY(!setting.GetValue());
    }

    void UpdateDialogReadable_data() {
        QTest::addColumn<bool>("light");
        QTest::addColumn<bool>("big_picture");
        QTest::newRow("dark") << false << false;
        QTest::newRow("light") << true << false;
        QTest::newRow("dark, Big Picture") << false << true;
        QTest::newRow("light, Big Picture") << true << true;
    }

    void UpdateDialogReadable() {
        QFETCH(bool, light);
        QFETCH(bool, big_picture);
        const bool old_light = Spotlight::IsLight();
        const bool old_big_picture = Spotlight::IsBigPictureActive();
        SCOPE_EXIT {
            Spotlight::SetLight(old_light);
            Spotlight::SetBigPictureActive(old_big_picture);
        };
        Spotlight::SetLight(light);
        Spotlight::SetBigPictureActive(big_picture);

        Common::Net::Release release{};
        release.title = "Build 900";
        release.tag = "nx2-build-900";
        release.html_url = "https://example.invalid/release";
        release.body = "Plain text of the release notes.\n\n- One fix\n";
        UpdateDialog dialog(release, false, QStringLiteral("Build 899"));
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        for (const char* name : {"body", "url", "notesTitle"}) {
            const auto* const widget = dialog.findChild<QWidget*>(QLatin1String(name));
            QVERIFY(widget && widget->isVisible());
            const double contrast = TextContrast(dialog, *widget);
            QVERIFY2(contrast >= 4.5,
                     qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(name)).arg(contrast)));
        }
    }

    void WindowsChineseFallbackFont() {
#ifndef _WIN32
        QSKIP("Windows Chinese fallback test");
#else
        const QString yahei = QStringLiteral("Microsoft YaHei");
        if (!QFontDatabase::hasFamily(yahei)) {
            const QString msyh_path = QStringLiteral("C:/Windows/Fonts/msyh.ttc");
            if (!QFile::exists(msyh_path)) {
                QSKIP("Microsoft YaHei font not available on this host");
            }
            const int id = QFontDatabase::addApplicationFont(msyh_path);
            QVERIFY2(id != -1, "Failed to load C:/Windows/Fonts/msyh.ttc");
        }
        QVERIFY(QFontDatabase::hasFamily(yahei));

        Spotlight::LoadFonts();

        const QString sample = QStringLiteral("Lichii \u4e2d\u6587");
        const auto verify_fallback = [&](const QFont& font, const QString& expected_latin) {
            QTextLayout layout(sample, font);
            layout.beginLayout();
            layout.createLine();
            layout.endLayout();

            bool saw_latin = false;
            bool saw_cjk = false;
            for (const QGlyphRun& run :
                 layout.glyphRuns(-1, -1, QTextLayout::RetrieveStringIndexes)) {
                const QString family = run.rawFont().familyName();
                for (const int index : run.stringIndexes()) {
                    const QChar ch = sample.at(index);
                    if (ch.isLetter() && ch.unicode() < 0x80) {
                        saw_latin = true;
                        QCOMPARE(family, expected_latin);
                    } else if (ch.unicode() >= 0x4e00 && ch.unicode() <= 0x9fff) {
                        saw_cjk = true;
                        QVERIFY2(family.startsWith(yahei),
                                 qPrintable(QStringLiteral("Expected Microsoft YaHei, got %1")
                                                .arg(family)));
                        QVERIFY(family != QStringLiteral("SimSun"));
                    }
                }
            }
            QVERIFY(saw_latin);
            QVERIFY(saw_cjk);
        };

        verify_fallback(Spotlight::Font(13), QStringLiteral("Lexend"));
        verify_fallback(Spotlight::DisplayFont(24), QStringLiteral("Cal Sans"));

        QLabel label(sample);
        label.setStyleSheet(QStringLiteral("font: 600 13px \"Lexend\";"));
        label.ensurePolished();
        verify_fallback(label.font(), QStringLiteral("Lexend"));
#endif
    }

    void FullscreenHintDismissalAndPersistence() {
        QWidget anchor;
        anchor.resize(800, 600);
        anchor.show();

        Spotlight::FullscreenHint controls(Spotlight::FullscreenHint::Kind::Controls, &anchor);
        QSignalSpy dismissed(&controls, &Spotlight::FullscreenHint::Dismissed);

        controls.ShowControls(&anchor, QStringLiteral("F10"), QStringLiteral("Home"),
                              QStringLiteral("F11"));
        QVERIFY(controls.isVisible());

        // Auto-fade hides directly without emitting Dismissed so ignored hints reappear.
        controls.hide();
        QVERIFY(!controls.isVisible());
        QCOMPARE(dismissed.count(), 0);

        controls.ShowControls(&anchor, QStringLiteral("F10"), QStringLiteral("Home"),
                              QStringLiteral("F11"));
        QVERIFY(controls.isVisible());
        QTest::mouseClick(&controls, Qt::LeftButton, Qt::NoModifier,
                          controls.DismissRect().center());
        QVERIFY(!controls.isVisible());
        QCOMPARE(dismissed.count(), 1);

        const QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto temp_root = std::filesystem::path{dir.path().toStdU16String()};
        const auto temp_eden = temp_root / "eden";
        const auto temp_config = temp_root / "config";
        std::error_code create_error;
        std::filesystem::create_directories(temp_eden, create_error);
        QVERIFY(!create_error && std::filesystem::is_directory(temp_eden));
        std::filesystem::create_directories(temp_config, create_error);
        QVERIFY(!create_error && std::filesystem::is_directory(temp_config));

        const auto previous_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto previous_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        const auto previous_show = UISettings::values.show_fullscreen_hint.GetValue();
        SCOPE_EXIT {
            std::error_code error;
            std::filesystem::create_directories(previous_eden, error);
            std::filesystem::create_directories(previous_config, error);
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, previous_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, previous_config);
            UISettings::values.show_fullscreen_hint = previous_show;
        };

        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, temp_eden);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, temp_config);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        {
            QtConfig config;
            config.SaveShowFullscreenHint(false);
        }
        UISettings::values.show_fullscreen_hint = true;
        {
            QtConfig reloaded;
            QCOMPARE(UISettings::values.show_fullscreen_hint.GetValue(), false);
        }
    }

    void BugReportPrivacyFromPanelAndSettings() {
        const auto shown = [](QWidget& parent) {
            const auto open = parent.findChildren<BugReportPrivacyDialog*>();
            return open.size() == 1 && open.first()->isVisible() ? open.first() : nullptr;
        };
        const auto text = [](QWidget& dialog) {
            QString all;
            for (const auto* const label : dialog.findChildren<QLabel*>()) {
                all += label->text() + QLatin1Char('\n');
            }
            return all;
        };
        QWidget window;
        window.resize(900, 700);
        window.show();
        for (const bool can_send : {true, false}) {
            QPointer<BugReportDialog> panel =
                new BugReportDialog({.can_send = can_send}, &window, &window);
            panel->show();
            auto* const description = panel->findChild<QLineEdit*>();
            QVERIFY(description);
            description->setText(QStringLiteral("The water is pink"));
            QSignalSpy submitted(panel, &BugReportDialog::Submitted);
            auto* const link = panel->findChild<QLabel*>(QStringLiteral("BugReportPrivacyLink"));
            QVERIFY(link && link->isVisible());
            QTest::mouseClick(link, Qt::LeftButton, {}, QPoint{8, link->height() / 2});
            QPointer<BugReportPrivacyDialog> privacy = shown(*panel);
            QVERIFY(privacy);
            const QString page = text(*privacy);
            for (const char* const part : {"not anonymous", "Cloudflare", "Capy", "90 days",
                                           "github.com/zortos293"}) {
                QVERIFY2(page.contains(QLatin1String(part)), part);
            }
            privacy->resize(privacy->width(), 320);
            QTRY_VERIFY(privacy->findChild<QScrollArea*>()->verticalScrollBar()->maximum() > 0);
            privacy->reject();
            QTRY_VERIFY(!privacy);
            QVERIFY(panel && panel->isVisible());
            QCOMPARE(description->text(), QStringLiteral("The water is pink"));
            QCOMPARE(submitted.count(), 0);
            description->setFocus();
            QTest::keyClick(description, Qt::Key_Return);
            QCOMPARE(submitted.count(), 1);
            QCOMPARE(submitted.first().first().toString(), QStringLiteral("The water is pink"));
            QTRY_VERIFY(!panel);
        }

        Spotlight::SettingsPage page(nullptr, true);
        const int category = page.AddCategory(QStringLiteral("Diagnostics"), {},
                                              QStringLiteral("bug"), Qt::magenta);
        page.SetAdvancedSections(
            category, {{QStringLiteral("Sent bug reports"),
                        {},
                        {QString::fromLatin1(BugReportPrivacyDialog::SettingsKey)},
                        QStringLiteral("Logging")}});
        page.SetAdvancedBuilder(
            category, [&] { BugReportPrivacyDialog::AddSettingsRow(page, category); });
        page.resize(900, 700);
        page.show();
        page.SetCategory(category);
        QAbstractButton* read{};
        QTRY_VERIFY((read = FindButton(page, QStringLiteral("Read"))));
        read->click();
        QVERIFY(shown(page));
    }

    // A player who said yes earlier is told what reports have now, on the card or in Big Picture.
    void AutomaticReportsNotice() {
        QWidget window;
        window.resize(1280, 720);
        window.show();
        BugReportCard card(&window, &window);
        QSignalSpy read(&card, &BugReportCard::NoticeRead);
        QSignalSpy settings(&card, &BugReportCard::SettingsRequested);
        for (const auto& [label, opened] : {std::pair{"OK", 0}, std::pair{"Change in Settings", 1},
                                            std::pair{"Close", 1}}) {
            read.clear();
            card.ShowNotice();
            QVERIFY(card.isVisible() && card.IsNotice());
            QVERIFY(!FindButton(card, QStringLiteral("See report")));
            auto* const button = FindButton(card, QString::fromLatin1(label));
            QVERIFY2(button, label);
            button->click();
            QVERIFY(!card.isVisible());
            QCOMPARE(read.count(), 1);
            QCOMPARE(settings.count(), opened);
        }

        for (const char* const label : {"OK", "Change in Settings", ""}) {
            QPointer<::AutomaticReportsNotice> dialog = new ::AutomaticReportsNotice(&window);
            QSignalSpy told(dialog, &::AutomaticReportsNotice::Read);
            QSignalSpy change(dialog, &::AutomaticReportsNotice::SettingsRequested);
            dialog->show();
            if (*label) {
                auto* const button = FindButton(*dialog, QString::fromLatin1(label));
                QVERIFY2(button, label);
                button->click();
            } else {
                dialog->reject();
            }
            QCOMPARE(told.count(), 1);
            QCOMPARE(change.count(), QLatin1String(label) == QLatin1String("Change in Settings"));
            QTRY_VERIFY(!dialog);
        }
    }

    // The first search builds the pages, and a list that it builds has to hear the search too.
    void SearchReachesListsItBuilds() {
        Spotlight::SettingsPage page(nullptr, false);
        page.AddCategory(QStringLiteral("General"), {}, QStringLiteral("gear"), Qt::magenta);
        const int category =
            page.AddCategory(QStringLiteral("Diagnostics"), {}, QStringLiteral("bug"), Qt::magenta);
        page.SetAdvancedSections(
            category,
            {{{}, {}, {QStringLiteral("automatic_reports")}, QStringLiteral("Bug reports")}});
        QString heard;
        page.SetAdvancedBuilder(category, [&] {
            auto* const list = new QWidget;
            list->setProperty("searchText", QStringLiteral("LR-7K2M-4QHX"));
            connect(&page, &Spotlight::SettingsPage::Searched, list,
                    [&heard](const QString& text) { heard = text; });
            page.AddToTab(category, QStringLiteral("Bug reports"), list);
        });
        page.resize(900, 700);
        page.show();
        page.SetCategory(0);
        page.findChild<QLineEdit*>()->setText(QStringLiteral("7K2M"));
        QTRY_COMPARE(heard, QStringLiteral("7K2M"));
    }

    void AddonsLongMetadataStaysWithinViewport() {
        using Spotlight::SettingsPage;

        SettingsPage page(nullptr, true);
        const int addons = page.AddCategory(QStringLiteral("Add-ons"), {},
                                            QStringLiteral("puzzle-piece"), Qt::magenta);

        auto* add_folder = new QPushButton(QStringLiteral("Add folder"));
        add_folder->setFixedSize(128, 36);
        auto* add_zip = new QPushButton(QStringLiteral("Add ZIP"));
        add_zip->setFixedSize(110, 36);
        auto* browse = new QPushButton(QStringLiteral("Browse the Mod Store"));
        browse->setFixedSize(202, 36);
        auto* mod_actions = SettingsPage::ActionBar({add_folder, add_zip, browse});

        const QString mods_chip = QStringLiteral("Mods and cheats");
        page.SetAdvancedSections(
            addons,
            {{QStringLiteral("Your own files"), QStringLiteral("Cheats included"),
              {QStringLiteral("addon_own")}, mods_chip, mod_actions},
             {QStringLiteral("From the Mod Store"), {}, {QStringLiteral("addon_store")}, mods_chip}});

        const QString long_version =
            QStringLiteral("a1b2c3d4e5f60718293a4b5c6d7e8f9000000000000000000000000000000000-"
                           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        const QString long_detail =
            QStringLiteral("Mod Store · %1 · by <b>SurrogateAuthor</b> &amp; Co").arg(long_version);
        const QString short_detail = QStringLiteral("Mod Store · 1.0");

        QLabel* long_title_label = nullptr;
        QLabel* long_detail_label = nullptr;
        QLabel* short_detail_label = nullptr;
        QPushButton* update_button = nullptr;
        QPushButton* more_button = nullptr;

        page.SetAdvancedBuilder(addons, [&] {
            auto* own_holder = new QWidget;
            own_holder->setProperty("spotlightTransparent", true);
            auto* own_rows = new QVBoxLayout(own_holder);
            own_rows->setContentsMargins(0, 0, 0, 0);
            own_rows->addWidget(SettingsPage::Text(QStringLiteral("No mods yet"), 14, 600));
            page.AddAdvancedWidget(addons, QStringLiteral("addon_own"), own_holder,
                                   QStringLiteral("Your own files"));

            auto* store_holder = new QWidget;
            store_holder->setObjectName(QStringLiteral("addonRows"));
            store_holder->setProperty("spotlightTransparent", true);
            auto* store_rows = new QVBoxLayout(store_holder);
            store_rows->setContentsMargins(0, 0, 0, 0);
            store_rows->setSpacing(0);

            auto make_row = [&](const QString& title, const QString& detail,
                                QWidget* trailing) -> std::pair<QLabel*, QLabel*> {
                auto* row = new QWidget;
                row->setObjectName(QStringLiteral("settingsRow"));
                row->setProperty("spotlightTransparent", true);
                row->setProperty("searchText", QString(title + QLatin1Char('\n') + detail));
                row->setMinimumHeight(56);
                auto* layout = new QHBoxLayout(row);
                layout->setContentsMargins(14, 8, 16, 8);
                layout->setSpacing(12);
                auto* copy = new QVBoxLayout;
                copy->setSpacing(2);
                auto* title_label = SettingsPage::ElidingText(title, 14, 600);
                auto* detail_label =
                    SettingsPage::ElidingText(detail, 12, 400, true, Qt::ElideMiddle);
                copy->addWidget(title_label);
                copy->addWidget(detail_label);
                layout->addLayout(copy, 1);
                layout->addWidget(trailing, 0, Qt::AlignVCenter);
                store_rows->addWidget(row);
                return {title_label, detail_label};
            };

            auto* long_trailing = new QWidget;
            auto* trailing_layout = new QHBoxLayout(long_trailing);
            trailing_layout->setContentsMargins(0, 0, 0, 0);
            trailing_layout->setSpacing(10);
            update_button = new QPushButton(QStringLiteral("Update"));
            update_button->setFixedSize(80, 30);
            more_button = new QPushButton(QStringLiteral("More"));
            more_button->setFixedSize(32, 32);
            trailing_layout->addWidget(update_button);
            trailing_layout->addWidget(more_button);
            std::tie(long_title_label, long_detail_label) =
                make_row(QStringLiteral("Static 60 FPS"), long_detail, long_trailing);

            auto* short_more = new QPushButton(QStringLiteral("ShortMore"));
            short_more->setFixedSize(32, 32);
            short_detail_label = make_row(QStringLiteral("Fast UI"), short_detail, short_more).second;

            page.AddAdvancedWidget(addons, QStringLiteral("addon_store"), store_holder,
                                   QStringLiteral("From the Mod Store"));
        });

        page.SetCategory(addons);
        page.resize(1287, 724);
        page.show();
        QVERIFY(QTest::qWaitForWindowExposed(&page));

        auto find_main_scroll = [&]() -> QScrollArea* {
            QScrollArea* widest = nullptr;
            for (auto* sa : page.findChildren<QScrollArea*>()) {
                if (sa->isVisible() && (widest == nullptr || sa->width() > widest->width())) {
                    widest = sa;
                }
            }
            return widest;
        };

        QScrollArea* scroll = find_main_scroll();
        QVERIFY(scroll != nullptr && scroll->widget() != nullptr);

        auto verify_bounds = [&](const QSize& size) {
            page.resize(size);
            QCoreApplication::processEvents();
            QTest::qWait(20);
            QCoreApplication::processEvents();

            const QWidget* vp = scroll->viewport();
            const QWidget* body = scroll->widget();
            QVERIFY2(body->width() <= vp->width(),
                     qPrintable(QStringLiteral("Horizontal overflow at %1x%2: body=%3 vp=%4")
                                    .arg(size.width())
                                    .arg(size.height())
                                    .arg(body->width())
                                    .arg(vp->width())));
            QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);

            const QList<QAbstractButton*> buttons{add_folder, add_zip, browse, update_button,
                                                  more_button};
            for (auto* button : buttons) {
                QVERIFY(button != nullptr && button->isVisible());
                const QRect in_vp(button->mapTo(vp, QPoint(0, 0)), button->size());
                QVERIFY2(in_vp.left() >= 0 && in_vp.right() < vp->width(),
                         qPrintable(QStringLiteral("Button %1 clipped horizontally at %2x%3: %4 vs %5")
                                        .arg(button->text())
                                        .arg(size.width())
                                        .arg(size.height())
                                        .arg(in_vp.right())
                                        .arg(vp->width())));
                QVERIFY(in_vp.height() == button->height());
            }

            // Verify toolbar pills do not overlap each other and stay inside their header.
            QWidget* header = mod_actions->parentWidget();
            QVERIFY(header != nullptr);
            QCOMPARE(header->height(), header->heightForWidth(header->width()));
            const QList<QWidget*> pills{add_folder, add_zip, browse};
            for (int i = 0; i < pills.size(); ++i) {
                const QRect a(pills[i]->mapTo(header, QPoint(0, 0)), pills[i]->size());
                QVERIFY(header->rect().contains(a));
                for (int j = i + 1; j < pills.size(); ++j) {
                    const QRect b(pills[j]->mapTo(header, QPoint(0, 0)), pills[j]->size());
                    QVERIFY(!a.intersects(b));
                }
            }
        };

        verify_bounds({1287, 724});
        // Wide viewport: toolbar stays on a single horizontal row next to the section title.
        QCOMPARE(add_folder->mapTo(mod_actions, QPoint(0, 0)).y(),
                 browse->mapTo(mod_actions, QPoint(0, 0)).y());
        QCOMPARE(long_detail_label->text(), long_detail);
        QCOMPARE(long_detail_label->toolTip(),
                 QStringLiteral("<qt>%1</qt>").arg(long_detail.toHtmlEscaped()));
        // Exercise the real Qt tooltip path to verify literal markup is preserved.
        const QPoint tip_local = long_detail_label->rect().center();
        QHelpEvent tip_event(QEvent::ToolTip, tip_local,
                             long_detail_label->mapToGlobal(tip_local));
        QCoreApplication::sendEvent(long_detail_label, &tip_event);
        QCoreApplication::processEvents();
        QLabel* tip_label = nullptr;
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (widget->inherits("QTipLabel")) {
                tip_label = qobject_cast<QLabel*>(widget);
                break;
            }
        }
        QVERIFY(tip_label != nullptr);
        QTextDocument rendered_tip;
        rendered_tip.setHtml(tip_label->text());
        QCOMPARE(rendered_tip.toPlainText(), long_detail);
        QToolTip::hideText();
        QCOMPARE(short_detail_label->text(), short_detail);
        QVERIFY(short_detail_label->toolTip().isEmpty());

        verify_bounds({1600, 900});
        verify_bounds({800, 640});
        // Narrow viewport: toolbar stacks beneath the title instead of overflowing.
        QVERIFY(mod_actions->y() > 0);

        verify_bounds({760, 640});
        verify_bounds({620, 640});
        // Ultra-narrow viewport: ActionBar wraps its third pill onto a second row.
        QVERIFY(browse->mapTo(mod_actions, QPoint(0, 0)).y() >
                add_folder->mapTo(mod_actions, QPoint(0, 0)).y());

        // Resizing back to desktop width restores the single-row header layout.
        verify_bounds({1287, 724});
        QCOMPARE(mod_actions->y(), 0);
        QCOMPARE(add_folder->mapTo(mod_actions, QPoint(0, 0)).y(),
                 browse->mapTo(mod_actions, QPoint(0, 0)).y());

        // Toolbar and trailing row actions remain clickable without scrolling.
        QSignalSpy browse_clicks(browse, &QAbstractButton::clicked);
        QSignalSpy more_clicks(more_button, &QAbstractButton::clicked);
        QTest::mouseClick(browse, Qt::LeftButton);
        QTest::mouseClick(more_button, Qt::LeftButton);
        QCOMPARE(browse_clicks.count(), 1);
        QCOMPARE(more_clicks.count(), 1);

        // Settings search still finds rows by untruncated version ID and literal author text.
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search != nullptr);
        search->setText(QStringLiteral("6d7e8f90000000"));
        QCoreApplication::processEvents();
        QVERIFY(long_title_label->isVisible());
        QVERIFY(!short_detail_label->isVisible());
        search->setText(QStringLiteral("<b>SurrogateAuthor</b>"));
        QCoreApplication::processEvents();
        QVERIFY(long_title_label->isVisible());
        QVERIFY(!short_detail_label->isVisible());
    }
};

} // namespace

QTEST_MAIN(SettingsTests)
#include "settings.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
