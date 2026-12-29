// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <vector>

#include <QAbstractItemView>
#include <QApplication>
#include <QMenu>
#include <QStandardItemModel>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include "common/fs/path_util.h"
#include "common/fs/profile_migration.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "frontend_common/play_time_manager.h"
#include "frontend_common/profile_import.h"
#include "lichii/game/game_list.h"
#include "lichii/shader_warm_dialog.h"
#include "lichii/spotlight/hero_art.h"
#include "lichii/spotlight/ingame_bar.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"

using Mode = Settings::GameListMode;

// The menu entries and the artwork lookup behind these aren't used here.
bool ShaderWarmFilesExist(u64) {
    return false;
}
bool ShaderWarmRequested(u64) {
    return false;
}
bool SetShaderWarmRequested(u64, bool) {
    return false;
}
Spotlight::HeroArt& Spotlight::HeroArt::Instance() {
    std::abort();
}
void Spotlight::HeroArt::Prefetch(u64, const QString&) {}

class GameListTests final : public QObject {
    Q_OBJECT

private slots:
    void GraphicsPathInStatusBar() {
        QtCommon::system = std::make_unique<Core::System>();
        SCOPE_EXIT { QtCommon::system.reset(); };
        Spotlight::InGameBar bar(nullptr);
        const auto tooltip = QStringLiteral("VTX-HLE only supports Switch 2 games.");
        bar.SetConfiguration(QStringLiteral("Vulkan"), QStringLiteral("Docked"),
                             QStringLiteral("Emulated GPU"), tooltip);
        const auto labels = bar.findChildren<QWidget*>();
        const auto label = std::ranges::find_if(labels, [&](const QWidget* widget) {
            return widget->toolTip().endsWith(tooltip);
        });
        QVERIFY(label != labels.end());
        QCOMPARE((*label)->toolTip(), QStringLiteral("Vulkan · Docked · Emulated GPU\n") + tooltip);
        bar.SetConfiguration(QStringLiteral("Vulkan"), QStringLiteral("Handheld"),
                             QStringLiteral("NVN"), {});
        QCOMPARE((*label)->toolTip(), QStringLiteral("Vulkan · Handheld · NVN"));
    }

    void BigPictureViewRemembered() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const auto old_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto old_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, old_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, old_config);
        };
        for (const char* dir : {"eden", "player", "new player"}) {
            QVERIFY(std::filesystem::create_directories(root / dir));
        }
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root / "eden");
        const auto load_config = [&](const char* dir) {
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, root / dir);
            Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
            return QtConfig{"qt-config", Config::ConfigType::GlobalConfig};
        };
        auto& desktop_mode = UISettings::values.game_list_mode;

        auto config = load_config("player");
        {
            GameList games{vfs, nullptr, play_time, system};
            QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
            games.SetBigPictureViewOverride(true);
            QCOMPARE(games.EffectiveViewMode(), Mode::CarouselView);

            games.SetBigPictureViewMode(Mode::GridView);
            QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
            games.SetBigPictureViewOverride(false);
            desktop_mode = Mode::TreeView;
            games.ResetViewMode();
            QCOMPARE(games.EffectiveViewMode(), Mode::TreeView);

            games.SetBigPictureViewOverride(true);
            QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
            QCOMPARE(desktop_mode.GetValue(), Mode::TreeView);
            games.SetBigPictureViewOverride(false);
            QCOMPARE(games.EffectiveViewMode(), Mode::TreeView);
        }
        config.SaveAllValues();

        const auto fresh = load_config("new player");
        {
            GameList games{vfs, nullptr, play_time, system};
            games.SetBigPictureViewOverride(true);
            QCOMPARE(games.EffectiveViewMode(), Mode::CarouselView);
        }

        const auto restarted = load_config("player");
        GameList games{vfs, nullptr, play_time, system};
        QCOMPARE(games.EffectiveViewMode(), Mode::TreeView);
        games.SetBigPictureViewOverride(true);
        QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
    }

    void ContextMenuOpensSuccessively() {
        GameList games{vfs, nullptr, play_time, system};
        games.resize(1000, 700);
        games.show();
        QApplication::processEvents();
        AddSyntheticGame(games.GetModel(), 0x0100000000000000ULL, QStringLiteral("Game 0"));
        AddSyntheticGame(games.GetModel(), 0x0100000000000001ULL, QStringLiteral("Game 1"));
        QApplication::processEvents();

        bool action_triggered = false;
        QObject::connect(&games, &GameList::OpenPerGameGeneralRequested, &games,
                         [&](u64, const std::string&) { action_triggered = true; });
        for (int i = 0; i < 2; ++i) {
            games.SelectProgram(0x0100000000000000ULL + i);
            QApplication::processEvents();
            QVERIFY(games.SelectedGame().isValid());
            bool opened = false;
            QTimer::singleShot(50, [&] {
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (!menu) {
                    return;
                }
                opened = menu->isVisible() &&
                         menu->title() == QStringLiteral("Game actions");
                if (i == 0) {
                    for (auto* action : menu->actions()) {
                        if (action->text().startsWith(QStringLiteral("Game settings"))) {
                            action->trigger();
                            break;
                        }
                    }
                }
                menu->close();
            });
            games.ShowSelectedGameMenu(QPoint(200, 200));
            QApplication::processEvents();
            QVERIFY(opened);
            QVERIFY(QApplication::activePopupWidget() == nullptr);
        }
        QVERIFY(action_triggered);
    }

    void ContextMenuOpensDuringVerification() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const auto old_cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir,
                                std::filesystem::path{temp_dir.path().toStdU16String()});
        SCOPE_EXIT { Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, old_cache); };
        const auto old_dirs = UISettings::values.game_dirs;
        UISettings::values.game_dirs = {{.path = temp_dir.path().toStdString()}};
        SCOPE_EXIT { UISettings::values.game_dirs = old_dirs; };
        const bool old_cache_enabled = UISettings::values.cache_game_list.GetValue();
        UISettings::values.cache_game_list.SetValue(false);
        SCOPE_EXIT { UISettings::values.cache_game_list.SetValue(old_cache_enabled); };

        Core::System test_system{Service::Account::ProfileStorage::Scratch};
        FileSys::ManualContentProvider provider;
        test_system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
        test_system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                            &provider);
        test_system.GetFileSystemController().CreateFactories(*vfs);
        GameList games{vfs, &provider, play_time, test_system};
        SCOPE_EXIT { games.SetScanEnabled(false, true); };
        games.resize(1000, 700);
        games.show();
        QApplication::processEvents();
        AddSyntheticGame(games.GetModel(), 0x0100000000000000ULL, QStringLiteral("Game 0"));
        QApplication::processEvents();
        games.SelectProgram(0x0100000000000000ULL);
        QApplication::processEvents();
        QVERIFY(games.SelectedGame().isValid());

        games.PopulateAsync(UISettings::values.game_dirs);
        QVERIFY(games.IsVerifyingVisibleRows());
        QObject::connect(&games, &GameList::PopulatingCompleted, &games, [&] {
            AddSyntheticGame(games.GetModel(), 0x0100000000000000ULL, QStringLiteral("Game 0"));
            QApplication::processEvents();
            games.SelectProgram(0x0100000000000000ULL);
        });
        bool opened = false;
        QTimer closer;
        QObject::connect(&closer, &QTimer::timeout, &closer, [&] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            opened = menu->isVisible() && menu->title() == QStringLiteral("Game actions");
            menu->close();
        });
        closer.start(10);
        games.ShowSelectedGameMenu(QPoint(200, 200));
        QVERIFY(!opened);
        QTRY_VERIFY_WITH_TIMEOUT(opened, 2000);
    }

    void ContextMenuDeferredLifecycle() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const auto old_cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir,
                                std::filesystem::path{temp_dir.path().toStdU16String()});
        SCOPE_EXIT { Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, old_cache); };
        const auto old_dirs = UISettings::values.game_dirs;
        UISettings::values.game_dirs = {{.path = temp_dir.path().toStdString()}};
        SCOPE_EXIT { UISettings::values.game_dirs = old_dirs; };
        const bool old_cache_enabled = UISettings::values.cache_game_list.GetValue();
        UISettings::values.cache_game_list.SetValue(false);
        SCOPE_EXIT { UISettings::values.cache_game_list.SetValue(old_cache_enabled); };

        Core::System test_system{Service::Account::ProfileStorage::Scratch};
        FileSys::ManualContentProvider provider;
        test_system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
        test_system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                            &provider);
        test_system.GetFileSystemController().CreateFactories(*vfs);
        GameList games{vfs, &provider, play_time, test_system};
        SCOPE_EXIT { games.SetScanEnabled(false, true); };
        games.resize(1000, 700);
        games.show();
        QApplication::processEvents();
        constexpr u64 Game0 = 0x0100000000000000ULL;
        constexpr u64 Game1 = 0x0100000000000001ULL;
        AddSyntheticGame(games.GetModel(), Game0, QStringLiteral("Game 0"));
        AddSyntheticGame(games.GetModel(), Game1, QStringLiteral("Game 1"));
        QApplication::processEvents();

        int menu_opens = 0;
        QTimer closer;
        QObject::connect(&closer, &QTimer::timeout, &closer, [&] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (menu == nullptr) {
                return;
            }
            ++menu_opens;
            menu->close();
        });
        closer.start(10);

        u64 select_after_scan = Game0;
        QObject::connect(&games, &GameList::PopulatingCompleted, &games, [&] {
            if (games.GetModel()->rowCount() == 0) {
                AddSyntheticGame(games.GetModel(), Game0, QStringLiteral("Game 0"));
                AddSyntheticGame(games.GetModel(), Game1, QStringLiteral("Game 1"));
            }
            games.SelectProgram(select_after_scan);
        });

        for (int cycle = 0; cycle < 3; ++cycle) {
            select_after_scan = Game0;
            games.SelectProgram(Game0);
            QApplication::processEvents();
            QVERIFY(games.SelectedGame().isValid());
            menu_opens = 0;
            games.PopulateAsync(UISettings::values.game_dirs);
            QVERIFY(games.IsVerifyingVisibleRows());
            games.ShowSelectedGameMenu(QPoint(200, 200));
            games.ShowSelectedGameMenu(QPoint(210, 210));
            QCOMPARE(menu_opens, 0);
            QTRY_VERIFY_WITH_TIMEOUT(menu_opens == 1, 2000);
            QTest::qWait(30);
            QCOMPARE(menu_opens, 1);
        }

        select_after_scan = Game1;
        games.SelectProgram(Game0);
        QApplication::processEvents();
        menu_opens = 0;
        games.PopulateAsync(UISettings::values.game_dirs);
        QVERIFY(games.IsVerifyingVisibleRows());
        games.ShowSelectedGameMenu(QPoint(200, 200));
        games.SelectProgram(Game1);
        QTRY_VERIFY_WITH_TIMEOUT(!games.IsVerifyingVisibleRows(), 2000);
        QTest::qWait(30);
        QCOMPARE(menu_opens, 0);
        games.ShowSelectedGameMenu(QPoint(200, 200));
        QTRY_VERIFY_WITH_TIMEOUT(menu_opens == 1, 2000);

        select_after_scan = Game0;
        games.SelectProgram(Game0);
        QApplication::processEvents();
        menu_opens = 0;
        games.PopulateAsync(UISettings::values.game_dirs);
        QVERIFY(games.IsVerifyingVisibleRows());
        games.ShowSelectedGameMenu(QPoint(200, 200));
        games.SetScanEnabled(false, true);
        QMetaObject::invokeMethod(&games, "PopulatingCompleted");
        QApplication::processEvents();
        QTest::qWait(30);
        QCOMPARE(menu_opens, 0);
    }

private:
    static void AddSyntheticGame(QStandardItemModel* model, u64 program_id, const QString& title) {
        auto* path = new GameListItemPath(QStringLiteral("C:/games/%1.nsp").arg(title),
                                          std::vector<u8>{}, title, QStringLiteral("NSP"),
                                          program_id, 0, QString{});
        model->appendRow(QList<QStandardItem*>{path, new GameListItem(QStringLiteral("NSP")),
                                              new GameListItem(QStringLiteral("1 MB")),
                                              new GameListItem(QStringLiteral("0")),
                                              new GameListItem(QString{})});
    }

    Core::System system;
    PlayTime::PlayTimeManager play_time;
    std::shared_ptr<FileSys::VfsFilesystem> vfs = std::make_shared<FileSys::RealVfsFilesystem>();
};

QTEST_MAIN(GameListTests)
#include "game_list.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
