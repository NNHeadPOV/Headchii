// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/applets/cabinet.h"
#include "core/frontend/applets/controller.h"
#include "core/frontend/applets/error.h"
#include "core/frontend/applets/profile_select.h"
#include "core/frontend/applets/software_keyboard.h"
#include "core/frontend/applets/web_browser.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_data_broker.h"
#include "core/hle/service/am/frontend/applet_cabinet.h"
#include "core/hle/service/am/frontend/applet_controller.h"
#include "core/hle/service/am/frontend/applet_error.h"
#include "core/hle/service/am/frontend/applet_profile_select.h"
#include "core/hle/service/am/frontend/applet_software_keyboard.h"
#include "core/hle/service/am/frontend/applet_web_browser.h"
#include "core/hle/service/am/service/storage.h"
#include "core/internal_network/local_redirect.h"
#include "hid_core/hid_types.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/test_log.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Service::AM;
using namespace Service::AM::Frontend;

struct ControllerWindow final : Core::Frontend::ControllerApplet {
    void Close() const override {}
    void ReconfigureControllers(ReconfigureCallback callback,
                                const Core::Frontend::ControllerParameters&) const override {
        reply = std::move(callback);
    }
    mutable ReconfigureCallback reply;
};

struct ErrorWindow final : Core::Frontend::ErrorApplet {
    void Close() const override {}
    void ShowError(Core::Frontend::ErrorCode, FinishedCallback callback) const override {
        reply = std::move(callback);
    }
    void ShowErrorWithTimestamp(Core::Frontend::ErrorCode, std::chrono::seconds,
                                FinishedCallback) const override {}
    void ShowCustomErrorText(Core::Frontend::ErrorCode, std::string, std::string,
                             FinishedCallback) const override {}
    mutable std::function<void()> reply;
};

struct ProfileWindow final : Core::Frontend::ProfileSelectApplet {
    void Close() const override {}
    void SelectProfile(SelectProfileCallback callback,
                       const Core::Frontend::ProfileSelectParameters&) const override {
        reply = [callback] { callback(std::nullopt); };
    }
    mutable std::function<void()> reply;
};

struct CabinetWindow final : Core::Frontend::CabinetApplet {
    void Close() const override {}
    void ShowCabinetApplet(const Core::Frontend::CabinetCallback& callback,
                           const Core::Frontend::CabinetParameters&,
                           std::shared_ptr<Service::NFC::NfcDevice>) const override {
        finish = callback;
        reply = [callback] { callback(false, {}); };
    }
    mutable Core::Frontend::CabinetCallback finish;
    mutable std::function<void()> reply;
};

struct WebWindow final : Core::Frontend::WebBrowserApplet {
    void Close() const override {}
    void OpenLocalWebPage(const std::string&, ExtractROMFSCallback,
                          OpenWebPageCallback callback) const override {
        reply = [callback] { callback(WebExitReason::WindowClosed, {}); };
    }
    void OpenExternalWebPage(const std::string&, OpenWebPageCallback callback) const override {
        reply = [callback] { callback(WebExitReason::WindowClosed, {}); };
    }
    mutable std::function<void()> reply;
};

void PrepareWebFonts(const std::filesystem::path& directory) {
    // The applet decrypts the shared fonts it does not find, which needs a content provider.
    std::filesystem::create_directory(directory / "fonts");
    for (const auto* font :
         {"FontStandard.ttf", "FontChineseSimplified.ttf", "FontExtendedChineseSimplified.ttf",
          "FontChineseTraditional.ttf", "FontKorean.ttf", "FontNintendoExtended.ttf",
          "FontNintendoExtended2.ttf"}) {
        std::ofstream{directory / "fonts" / font};
    }
}

struct KeyboardWindow final : Core::Frontend::SoftwareKeyboardApplet {
    void Close() const override {}
    void InitializeKeyboard(bool, Core::Frontend::KeyboardInitializeParameters,
                            SubmitNormalCallback callback, SubmitInlineCallback) override {
        reply = [callback] { callback(SwkbdResult::Cancel, {}, true); };
    }
    void ShowNormalKeyboard() const override {}
    void ShowTextCheckDialog(SwkbdTextCheckResult, std::u16string) const override {}
    void ShowInlineKeyboard(Core::Frontend::InlineAppearParameters) const override {}
    void HideInlineKeyboard() const override {}
    void InlineTextChanged(Core::Frontend::InlineTextParameters) const override {}
    void ExitKeyboard() const override {}
    std::function<void()> reply;
};

template <typename T>
std::vector<u8> Bytes(const T& value) {
    std::vector<u8> data(sizeof(T));
    std::memcpy(data.data(), &value, sizeof(T));
    return data;
}

class AppletRunner {
public:
    AppletRunner() {
        REQUIRE(system.Initialize());
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
        system.Kernel().SetCurrentEmuThread(&bootstrap);
        system.Kernel().Initialize();
    }

    ~AppletRunner() {
        system.CoreTiming().ClearPendingEvents();
        system.Kernel().Shutdown();
        system.Kernel().SetCurrentEmuThread(nullptr);
        system.Kernel().UnregisterKernelObject(&bootstrap);
    }

    /// Starts an applet that only its caller holds, as a game's library applet accessor does.
    template <typename T, typename Window>
    std::shared_ptr<Applet> Start(Window& window, u32 library_version,
                                  std::vector<std::vector<u8>> arguments) {
        auto applet =
            std::make_shared<Applet>(system, std::make_unique<Service::Process>(system), false);
        applet->caller_applet_broker = std::make_shared<AppletDataBroker>(system);
        applet->frontend =
            std::make_shared<T>(system, applet, LibraryAppletMode::AllForeground, window);
        CommonArguments common{};
        common.size = CommonArgumentSize{sizeof(common)};
        common.library_version = library_version;
        arguments.insert(arguments.begin(), Bytes(common));
        for (auto& argument : arguments) {
            applet->caller_applet_broker->GetInData().Push(
                system.Kernel(), std::make_shared<IStorage>(system, std::move(argument)));
        }
        applet->frontend->Initialize();
        applet->frontend->Execute();
        return applet;
    }

    std::shared_ptr<Applet> StartController(ControllerWindow& window) {
        ControllerSupportArgPrivate args{};
        args.arg_private_size = sizeof(args);
        args.arg_size = sizeof(ControllerSupportArgNew);
        args.style_set = Core::HID::NpadStyleSet::Fullkey;
        return Start<Controller>(window, static_cast<u32>(ControllerAppletVersion::Version8),
                                 {Bytes(args), Bytes(ControllerSupportArgNew{})});
    }

    std::vector<std::shared_ptr<IStorage>> TakeOutput(AppletDataBroker& broker) {
        std::vector<std::shared_ptr<IStorage>> output;
        std::shared_ptr<IStorage> storage;
        while (broker.GetOutData().Pop(system.Kernel(), &storage).IsSuccess()) {
            output.push_back(std::move(storage));
        }
        return output;
    }

    const std::filesystem::path& Directory() const {
        return environment.Directory();
    }

private:
    ScopedSystemTestContext environment;
    Core::System system;
    Kernel::KThread bootstrap{system.Kernel()};
};

} // namespace

TEST_CASE("The controller applet logs the requested styles before filtering them",
          "[core][am][applets]") {
    const auto version = GENERATE(ControllerAppletVersion::Version5, ControllerAppletVersion::Version9);
    Tests::InitializeTestLog();
    AppletRunner runner;
    ControllerWindow window;
    const ControllerSupportArgHeader header{
        .player_count_min = 1, .player_count_max = 4, .enable_single_mode = true};
    const bool legacy = version == ControllerAppletVersion::Version5;
    const auto user = legacy ? Bytes(ControllerSupportArgOld{.header = header})
                             : Bytes(ControllerSupportArgNew{.header = header});
    ControllerSupportArgPrivate args{};
    args.arg_private_size = sizeof(args);
    args.arg_size = static_cast<u32>(user.size());
    args.style_set = static_cast<Core::HID::NpadStyleSet>(legacy ? 0x18 : 0x6000);
    args.joy_hold_type = 1;

    Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Info});
    Common::Log::SetRingCapacity(0);
    Common::Log::SetRingCapacity(32);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
        Common::Log::Filter filter;
        filter.ParseFilterString(Settings::values.log_filter.GetValue());
        Common::Log::SetGlobalFilter(filter);
    };
    const auto applet =
        runner.Start<Controller>(window, static_cast<u32>(version), {Bytes(args), user});
    const auto mask = legacy ? "requested_styles=0x00000018" : "requested_styles=0x00006000";
    int requests = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("Initializing Controller Applet") != std::string::npos) {
            ++requests;
            INFO(line.text);
            CHECK(line.text.find(mask) != std::string::npos);
            CHECK(line.text.find("joy_hold_type=1") != std::string::npos);
            CHECK(line.text.find("players=1-4") != std::string::npos);
            CHECK(line.text.find("single_mode=true") != std::string::npos);
        }
    }
    CHECK(requests == 1);
}

TEST_CASE("A controller applet takes one reply, from its own window", "[core][am][applets]") {
    AppletRunner runner;
    ControllerWindow window;
    auto applet = runner.StartController(window);
    const auto broker = applet->caller_applet_broker;
    const auto reply = window.reply;

    SECTION("a repeated reply does nothing") {
        reply(true);
        reply(false);
        CHECK(applet->is_completed);
        CHECK(runner.TakeOutput(*broker).size() == 1);
    }
    SECTION("a reply after the game asked it to exit does nothing") {
        REQUIRE(applet->frontend->RequestExit().IsSuccess());
        reply(true);
        CHECK_FALSE(applet->is_completed);
        CHECK(runner.TakeOutput(*broker).empty());
    }
    SECTION("a reply after it was replaced reaches neither applet") {
        const std::weak_ptr<Applet> old = applet;
        applet.reset();
        REQUIRE(old.expired());
        const auto next = runner.StartController(window);
        reply(false);
        reply(false);
        CHECK_FALSE(next->is_completed);
        CHECK(runner.TakeOutput(*broker).empty());

        window.reply(true);
        window.reply(false);
        CHECK(next->is_completed);
        const auto output = runner.TakeOutput(*next->caller_applet_broker);
        REQUIRE(output.size() == 1);
        ControllerSupportResultInfo info{};
        ReadArgument(info, output.front()->GetData());
        CHECK(info.result == ControllerSupportResult::Success);
    }
}

TEST_CASE("An amiibo window that changes nothing gives one cancelled result",
          "[core][am][applets]") {
    AppletRunner runner;
    CabinetWindow window;
    const auto applet =
        runner.Start<Cabinet>(window, static_cast<u32>(CabinetAppletVersion::Version1),
                              {Bytes(StartParamForAmiiboSettings{})});
    // Confirmed without an amiibo on the reader, or cancelled.
    window.finish(GENERATE(true, false), "name");
    CHECK(applet->is_completed);
    const auto output = runner.TakeOutput(*applet->caller_applet_broker);
    REQUIRE(output.size() == 1);
    ReturnValueForAmiiboSettings value{};
    ReadArgument(value, output.front()->GetData());
    CHECK(value.result == CabinetResult::Cancel);
}

TEST_CASE("An isolated game opens neither external nor local HTML", "[core][am][applets]") {
    AppletRunner runner;
    const auto cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
    const bool blocked = Settings::values.block_game_network.GetValue();
    const bool disabled = Settings::values.disable_web_applet.GetValue();
    SCOPE_EXIT {
        Tests::RestoreEdenPath(Common::FS::EdenPath::CacheDir, cache);
        Settings::values.disable_web_applet.SetValue(disabled);
        Settings::values.block_game_network.SetValue(blocked);
        Network::LocalRedirect::Configure();
    };
    Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, runner.Directory());
    PrepareWebFonts(runner.Directory());
    Settings::values.disable_web_applet.SetValue(false);

    const auto kind = GENERATE(ShimKind::Web, ShimKind::Offline);
    WebArgHeader header{};
    header.shim_kind = kind;
    header.total_tlv_entries = kind == ShimKind::Web ? 1 : 2;
    std::vector<u8> arguments = Bytes(header);
    const auto append = [&](WebArgInputTLVType type, const auto& value) {
        WebArgInputTLV tlv{};
        tlv.input_tlv_type = type;
        tlv.arg_data_size = sizeof(value);
        std::ranges::copy(Bytes(tlv), std::back_inserter(arguments));
        std::ranges::copy(Bytes(value), std::back_inserter(arguments));
    };
    if (kind == ShimKind::Web) {
        append(WebArgInputTLVType::InitialURL, "https://example.org/");
    } else {
        const auto manual = runner.Directory() / "offline_web_applet_manual" /
                            "0000000000000000" / "html-document";
        std::filesystem::create_directories(manual);
        std::ofstream{manual / "index.html"} << "<img src='https://example.org/image'>";
        append(WebArgInputTLVType::DocumentPath, "index.html");
        append(WebArgInputTLVType::DocumentKind, DocumentKind::OfflineHtmlPage);
    }

    for (const bool isolated : {true, false}) {
        CAPTURE(kind, isolated);
        Settings::values.block_game_network.SetValue(isolated);
        Network::LocalRedirect::Configure();
        Settings::values.block_game_network.SetValue(!isolated);
        WebWindow window;
        const auto applet = runner.Start<WebBrowser>(
            window, static_cast<u32>(WebAppletVersion::Version131072), {arguments});
        REQUIRE(static_cast<bool>(window.reply) == !isolated);
        if (window.reply) {
            window.reply();
        }
        CHECK(applet->is_completed);
        const auto output = runner.TakeOutput(*applet->caller_applet_broker);
        REQUIRE(output.size() == 1);
        WebCommonReturnValue result{};
        ReadArgument(result, output.front()->GetData());
        CHECK(result.exit_reason == WebExitReason::WindowClosed);
    }
}

TEST_CASE("Late and repeated window replies reach no applet", "[core][am][applets]") {
    AppletRunner runner;
    const auto check = [&](std::shared_ptr<Applet> applet, const std::function<void()>& reply) {
        const auto broker = applet->caller_applet_broker;
        REQUIRE(reply);
        if (GENERATE(false, true)) {
            reply();
            CHECK(applet->is_completed);
            CHECK_FALSE(runner.TakeOutput(*broker).empty());
            reply();
            CHECK(runner.TakeOutput(*broker).empty());
        }
        applet.reset();
        reply();
        CHECK(runner.TakeOutput(*broker).empty());
    };

    SECTION("error") {
        ErrorWindow window;
        auto applet = runner.Start<Error>(
            window, 1, {std::vector<u8>{static_cast<u8>(ErrorAppletMode::ShowError)}});
        check(std::move(applet), window.reply);
    }
    SECTION("profile") {
        ProfileWindow window;
        auto applet =
            runner.Start<ProfileSelect>(window, static_cast<u32>(ProfileSelectAppletVersion::Version2),
                                        {Bytes(UiSettings{})});
        check(std::move(applet), window.reply);
    }
    SECTION("cabinet") {
        CabinetWindow window;
        auto applet = runner.Start<Cabinet>(window, static_cast<u32>(CabinetAppletVersion::Version1),
                                            {Bytes(StartParamForAmiiboSettings{})});
        check(std::move(applet), window.reply);
    }
    SECTION("web") {
        const auto cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, runner.Directory());
        SCOPE_EXIT {
            Tests::RestoreEdenPath(Common::FS::EdenPath::CacheDir, cache);
        };
        PrepareWebFonts(runner.Directory());
        WebWindow window;
        WebArgHeader header{};
        header.total_tlv_entries = 1;
        header.shim_kind = ShimKind::Web;
        WebArgInputTLV url{};
        url.input_tlv_type = WebArgInputTLVType::InitialURL;
        std::vector<u8> arguments = Bytes(header);
        std::ranges::copy(Bytes(url), std::back_inserter(arguments));
        auto applet = runner.Start<WebBrowser>(
            window, static_cast<u32>(WebAppletVersion::Version524288), {arguments});
        check(std::move(applet), window.reply);
    }
    SECTION("keyboard") {
        KeyboardWindow window;
        std::vector<u8> config(sizeof(SwkbdConfigCommon) + sizeof(SwkbdConfigOld));
        auto applet = runner.Start<SoftwareKeyboard>(
            window, static_cast<u32>(SwkbdAppletVersion::Version5), {config, std::vector<u8>(8)});
        check(std::move(applet), window.reply);
    }
}
