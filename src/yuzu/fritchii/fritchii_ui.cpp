// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/fritchii/fritchii_ui.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <string_view>
#include <system_error>

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QBuffer>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QIcon>
#include <QImage>
#include <QImageReader>
#include <QLocale>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QProcess>
#include <QPainter>
#include <QPalette>
#include <QPixmap>
#include <QProxyStyle>
#include <QPushButton>
#include <QSaveFile>
#include <QUrl>
#include <QScrollArea>
#include <QStyleFactory>
#include <QTemporaryDir>
#include <QThread>

#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "frontend_common/profile_import.h"
#include "yuzu/fritchii/saves_window.h"
#include "yuzu/user_data_migration.h"
#include "yuzu/util/profiling_mode.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "core/core.h"
#include "qt_common/config/shared_translation.h"
#include "qt_common/qt_common.h"
#include "ui_main.h"
#ifdef HAS_RESHADE
#include "video_core/post_processing/fx_preset.h"
#endif

namespace FritchiiUi {
namespace {

// Graphite
const QColor Background{0x11, 0x11, 0x13};
const QColor Raised{0x1b, 0x1b, 0x1f};
const QColor Field{0x18, 0x18, 0x1b};
const QColor Button{0x1f, 0x1f, 0x24};
const QColor Text{0xec, 0xec, 0xf1};
const QColor TextSecondary{0x9a, 0x9a, 0xa8};
const QColor TextDisabled{0x55, 0x55, 0x5f};
const QColor IconIdle{0x6b, 0x6b, 0x78};
const QColor Accent{0x5b, 0x9b, 0xff};
const QColor OnAccent{0x07, 0x18, 0x33};

QPalette GraphitePalette() {
    QPalette p;
    p.setColor(QPalette::Window, Background);
    p.setColor(QPalette::WindowText, Text);
    p.setColor(QPalette::Base, Field);
    p.setColor(QPalette::AlternateBase, Raised);
    p.setColor(QPalette::Text, Text);
    p.setColor(QPalette::Button, Button);
    p.setColor(QPalette::ButtonText, Text);
    p.setColor(QPalette::BrightText, Text);
    p.setColor(QPalette::ToolTipBase, Button);
    p.setColor(QPalette::ToolTipText, Text);
    p.setColor(QPalette::PlaceholderText, IconIdle);
    p.setColor(QPalette::Highlight, Accent);
    p.setColor(QPalette::HighlightedText, OnAccent);
    p.setColor(QPalette::Link, Accent);
    p.setColor(QPalette::LinkVisited, Accent);
    p.setColor(QPalette::Light, QColor(0x2e, 0x2e, 0x35));
    p.setColor(QPalette::Midlight, QColor(0x26, 0x26, 0x2c));
    p.setColor(QPalette::Mid, QColor(0x22, 0x22, 0x27));
    p.setColor(QPalette::Dark, QColor(0x0c, 0x0c, 0x0e));
    p.setColor(QPalette::Shadow, QColor(0x05, 0x05, 0x06));
    for (const auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText}) {
        p.setColor(QPalette::Disabled, role, TextDisabled);
    }
    return p;
}

/// Fusion without the always-on mnemonic underlines.
class GraphiteStyle final : public QProxyStyle {
public:
    GraphiteStyle() : QProxyStyle(QStyleFactory::create(QStringLiteral("Fusion"))) {}
    int styleHint(StyleHint hint, const QStyleOption* option, const QWidget* widget,
                  QStyleHintReturn* data) const override {
        if (hint == SH_UnderlineShortcut) {
            return 0;
        }
        return QProxyStyle::styleHint(hint, option, widget, data);
    }
};

// Headchii builds link the bundled static Qt (CMakeLists.txt, AddQt), which has no Qt Svg module and
// so no "svg" image reader: every icon came out empty. Each icon also ships as a PNG rendered from
// its SVG (white where the SVG says currentColor); PNG is read by Qt Gui itself. The PNG is scaled
// to the size asked for and filled with the colour, keeping its edges. When the SVG can be read (a
// shared Qt with its svg plugin, like the official release) the SVG is used as before.
QPixmap RenderMask(const QString& name, const QColor& color, int px) {
    const QImage mask(QStringLiteral(":/fritchii/icons/%1.png").arg(name));
    if (mask.isNull()) {
        return {};
    }
    const qreal ratio = qApp->devicePixelRatio();
    QImage image = mask.convertToFormat(QImage::Format_ARGB32_Premultiplied)
                       .scaled(QSize(px, px) * ratio, Qt::IgnoreAspectRatio,
                               Qt::SmoothTransformation);
    QPainter painter(&image);
    painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
    painter.fillRect(image.rect(), color);
    painter.end();
    QPixmap pixmap = QPixmap::fromImage(image);
    pixmap.setDevicePixelRatio(ratio);
    return pixmap;
}

QPixmap RenderSvg(QByteArray svg, const QColor& color, int px, const QString& name) {
    svg.replace("currentColor", color.name().toLatin1());
    QBuffer buffer(&svg);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer, "svg");
    const qreal ratio = qApp->devicePixelRatio();
    reader.setScaledSize(QSize(px, px) * ratio);
    const QImage image = reader.read();
    if (image.isNull()) {
        return RenderMask(name, color, px);
    }
    QPixmap pixmap = QPixmap::fromImage(image);
    pixmap.setDevicePixelRatio(ratio);
    return pixmap;
}

void Rename(QAction* action, const QString& text) {
    if (action) {
        action->setText(text);
    }
}

} // namespace

bool Enabled() {
    static const bool enabled = [] {
        if (qEnvironmentVariableIntValue("FRITCHII_CLASSIC_UI") != 0) {
            return false;
        }
        return std::string_view{Common::g_build_name} == "Fritchii";
    }();
    return enabled;
}

bool ApplyTheme() {
    if (!Enabled()) {
        return false;
    }
    static bool once = false;
    if (!once) {
        once = true;
        QFontDatabase::addApplicationFont(QStringLiteral(":/fritchii/fonts/Inter-Regular.ttf"));
        QFontDatabase::addApplicationFont(QStringLiteral(":/fritchii/fonts/Inter-Medium.ttf"));
        QApplication::setStyle(new GraphiteStyle);
    }
    QFont font(QStringLiteral("Inter"));
    font.setPixelSize(14);
    QApplication::setFont(font);
    QApplication::setPalette(GraphitePalette());
    // Folder and refresh icons come from the dark icon set.
    QIcon::setThemeName(QStringLiteral("colorful_dark"));

    QFile qss(QStringLiteral(":/fritchii/style.qss"));
    if (qss.open(QFile::ReadOnly | QFile::Text)) {
        qApp->setStyleSheet(QString::fromUtf8(qss.readAll()));
    }
    return true;
}

QIcon IconTinted(const QString& name, const QColor& color, int px) {
    QFile file(QStringLiteral(":/fritchii/icons/%1.svg").arg(name));
    if (!file.open(QFile::ReadOnly)) {
        return {};
    }
    return QIcon(RenderSvg(file.readAll(), color, px, name));
}

QIcon Icon(const QString& name, int px) {
    QFile file(QStringLiteral(":/fritchii/icons/%1.svg").arg(name));
    if (!file.open(QFile::ReadOnly)) {
        return {};
    }
    const QByteArray svg = file.readAll();
    QIcon icon;
    const QPixmap idle = RenderSvg(svg, IconIdle, px, name);
    const QPixmap hover = RenderSvg(svg, Text, px, name);
    const QPixmap on = RenderSvg(svg, Accent, px, name);
    icon.addPixmap(idle, QIcon::Normal, QIcon::Off);
    icon.addPixmap(hover, QIcon::Active, QIcon::Off);
    icon.addPixmap(on, QIcon::Normal, QIcon::On);
    icon.addPixmap(on, QIcon::Active, QIcon::On);
    return icon;
}

QIcon Glyph(const QString& name, unsigned rgb, int px) {
    QFile file(QStringLiteral(":/fritchii/icons/%1.svg").arg(name));
    if (!file.open(QFile::ReadOnly)) {
        return {};
    }
    return QIcon(RenderSvg(file.readAll(), QColor::fromRgb(rgb), px, name));
}

void RestructureMenus(Ui::MainWindow& ui, QMainWindow& window, const MenuHooks& hooks) {
    const auto tr = [](const char* text) { return QObject::tr(text); };

    // File: open, install, folders, settings, exit.
    ui.menuOpen_Eden_Folders->removeAction(ui.action_Log_Folder);
    QMenu* file = ui.menu_File;
    file->clear();
    file->addAction(ui.action_Load_File);
    file->addAction(ui.action_Load_Folder);
    file->addMenu(ui.menu_recent_files);
    file->addSeparator();
    file->addAction(ui.action_Install_File_NAND);
    file->addSeparator();
    file->addMenu(ui.menuOpen_Eden_Folders);
    file->addSeparator();
    file->addAction(ui.action_Configure);
    file->addSeparator();
    file->addAction(ui.action_Exit);

    // Game (was Emulation): pause, stop, restart, shaders, game settings.
    ui.menu_Emulation->setTitle(tr("&Game"));
    ui.menu_Emulation->removeAction(ui.action_Configure);

    // View: window, bars, game list, window size, effects, debugging.
    QMenu* view = ui.menu_View;
    view->clear();
    view->addAction(ui.action_Fullscreen);
    view->addAction(ui.action_Single_Window_Mode);
    view->addSeparator();
    view->addAction(ui.action_Show_Performance_Overlay);
    view->addAction(ui.action_Show_Frame_Times);
    view->addAction(ui.action_Show_Status_Bar);
    view->addAction(ui.action_Show_Filter_Bar);
    view->addSeparator();
    ui.menu_Game_List_Mode->addSeparator();
    ui.menu_Game_List_Mode->addMenu(ui.menuGame_Icon_Size);
    ui.menu_Game_List_Mode->addAction(ui.action_Show_Game_Name);
    view->addMenu(ui.menu_Game_List_Mode);
    view->addMenu(ui.menu_Reset_Window_Size);
    view->addSeparator();
    view->addAction(ui.action_Post_Processing_Shaders);
    view->addMenu(ui.menu_View_Debugging);

    // Tools: setup tools first; Amiibo; rarely used things under Advanced.
    QMenu* tools = ui.menu_Tools;
    tools->clear();
    tools->addAction(ui.action_Install_Keys);
    tools->addMenu(ui.menuInstall_Firmware);
    tools->addAction(ui.action_Verify_installed_contents);
    tools->addAction(ui.action_Data_Manager);
    tools->addSeparator();
    tools->addAction(ui.action_Capture_Screenshot);
    tools->addMenu(ui.menu_Create_Shortcuts);
    tools->addSeparator();
    QMenu* amiibo = ui.menu_cabinet_applet;
    QAction* first_cabinet = amiibo->actions().value(0);
    amiibo->insertAction(first_cabinet, ui.action_Load_Amiibo);
    amiibo->insertSeparator(first_cabinet);
    tools->addMenu(amiibo);
    QMenu* advanced = new QMenu(tr("Ad&vanced"), tools);
    advanced->addMenu(ui.menu_Applets);
    advanced->addMenu(ui.menuTAS);
    advanced->addMenu(ui.menu_Multiplayer);
    advanced->addSeparator();
    advanced->addAction(ui.action_Enable_Overlay_Applet);
    tools->addMenu(advanced);
    ui.menubar->removeAction(ui.menu_Multiplayer->menuAction());

    // Help: the log first; the original mods page leaves the menu.
    auto* export_log = new QAction(tr("&Export Log..."), &window);
    QObject::connect(export_log, &QAction::triggered, &window, hooks.export_log);
    ui.menu_Help->removeAction(ui.action_Open_Mods_Page);
    QAction* first_help = ui.menu_Help->actions().value(0);
    auto* whats_new = new QAction(tr("What's &New"), &window);
    QObject::connect(whats_new, &QAction::triggered, &window, hooks.whats_new);
    auto* delete_cache = new QAction(tr("&Delete Shader Cache..."), &window);
    QObject::connect(delete_cache, &QAction::triggered, &window, hooks.delete_shader_cache);
    ui.menu_Help->insertAction(first_help, export_log);
    ui.menu_Help->insertAction(first_help, ui.action_Log_Folder);
    ui.menu_Help->insertAction(first_help, delete_cache);
    ui.menu_Help->insertSeparator(first_help);
    ui.menu_Help->insertAction(first_help, whats_new);
    auto* support_headchii =
        new QAction(Icon(QStringLiteral("heart"), 16), tr("Support &Headchii"), &window);
    QObject::connect(support_headchii, &QAction::triggered, &window,
                     [] { OpenHeadchiiDonate(); });
    ui.menu_Help->insertAction(first_help, support_headchii);
    // v5.8.1: copy a profile again after the first launch's automatic import (a player whose
    // newest saves were in Lichii 150+'s folder got the older eden copy).
    auto* copy_data = new QAction(tr("&Copy Data from Eden or Lichii..."), &window);
    QObject::connect(copy_data, &QAction::triggered, &window, [&window] { CopyDataFromOldFolder(window); });
    ui.menu_Help->insertAction(first_help, copy_data);
    // v5.8.3: export, import and copy saves between Fritchii, Eden and Lichii.
    auto* saves = new QAction(tr("Sa&ves..."), &window);
    QObject::connect(saves, &QAction::triggered, &window, [&window] {
        ShowSavesWindow(&window,
                        [] { return QtCommon::system && QtCommon::system->IsPoweredOn(); });
    });
    ui.menu_Help->insertAction(copy_data, saves);

    // Plain names.
    ui.menu_recent_files->setTitle(tr("Open &Recent"));
    ui.menuOpen_Eden_Folders->setTitle(tr("Open &Folder"));
    ui.menu_Game_List_Mode->setTitle(tr("Game &List"));
    ui.menuGame_Icon_Size->setTitle(tr("&Icon Size"));
    ui.menu_Reset_Window_Size->setTitle(tr("&Window Size"));
    ui.menu_Create_Shortcuts->setTitle(tr("Create &Shortcut"));
    Rename(ui.action_Load_File, tr("&Open Game..."));
    Rename(ui.action_Load_Folder, tr("Open &Extracted Game..."));
    Rename(ui.action_Install_File_NAND, tr("&Install Update or DLC..."));
    Rename(ui.action_Configure, tr("&Settings..."));
    Rename(ui.action_Configure_Current_Game, tr("Game &Settings..."));
    Rename(ui.action_Root_Data_Folder, tr("&Data"));
    Rename(ui.action_NAND_Folder, tr("&NAND"));
    Rename(ui.action_SDMC_Folder, tr("&SD Card"));
    Rename(ui.action_Mod_Folder, tr("&Mods"));
    Rename(ui.action_Log_Folder, tr("Open &Log Folder"));
    Rename(ui.action_Reset_Window_Size_720, tr("&720p"));
    Rename(ui.action_Reset_Window_Size_900, tr("&900p"));
    Rename(ui.action_Reset_Window_Size_1080, tr("&1080p"));
    Rename(ui.action_Tree_View, tr("&List"));
    Rename(ui.action_Grid_View, tr("&Grid"));
    Rename(ui.action_Carousel_View, tr("&Carousel"));
    Rename(ui.action_Show_Game_Name, tr("Show Game &Names"));
    Rename(ui.action_Show_Performance_Overlay, tr("&Performance Overlay"));
    Rename(ui.action_Show_Frame_Times, tr("Overlay &Frame Times"));
    Rename(ui.action_Show_Status_Bar, tr("&Status Bar"));
    Rename(ui.action_Show_Filter_Bar, tr("Search &Bar"));
    Rename(ui.action_Single_Window_Mode, tr("Single &Window"));
    Rename(ui.action_Enable_Overlay_Applet, tr("&Overlay Display Applet"));
    Rename(ui.action_Data_Manager, tr("&Data Manager..."));
    Rename(ui.action_Capture_Screenshot, tr("Take &Screenshot"));
    Rename(ui.action_Load_Amiibo, tr("&Load or Remove Amiibo..."));
    Rename(ui.action_Firmware_From_Folder, tr("From &Folder..."));
    Rename(ui.action_Firmware_From_ZIP, tr("From &ZIP..."));
    Rename(ui.action_About, tr("&About Headchii"));
    Rename(ui.action_Eden_Dependencies, tr("&Open-Source Components"));
}

QPushButton* MakeGraphicsButton(QWidget* parent, GraphicsHooks hooks) {
    auto* button = new QPushButton(QObject::tr("GRAPHICS"), parent);
    button->setObjectName(QStringLiteral("TogglableStatusBarButton"));
    button->setFocusPolicy(Qt::NoFocus);

    QObject::connect(button, &QPushButton::clicked, button, [button, hooks] {
        QMenu menu(button);
        const auto add_choices = [&menu, &hooks](const QString& title, const auto& texts,
                                                 auto current, auto apply, bool enabled) {
            QMenu* sub = menu.addMenu(title);
            sub->setEnabled(enabled);
            auto* group = new QActionGroup(sub);
            for (const auto& [value, text] : texts) {
                QAction* action = sub->addAction(text);
                action->setCheckable(true);
                action->setChecked(value == current);
                group->addAction(action);
                QObject::connect(action, &QAction::triggered, sub, [apply, value = value, hooks] {
                    apply(value);
                    hooks.refresh();
                });
            }
        };

        std::map<Settings::RendererBackend, QString> renderers;
        for (const auto& [backend, text] : ConfigurationShared::renderer_backend_texts_map) {
            if (backend != Settings::RendererBackend::Null) {
                renderers.emplace(backend, text);
            }
        }
        add_choices(
            QObject::tr("&Renderer"), renderers, Settings::values.renderer_backend.GetValue(),
            [](Settings::RendererBackend backend) {
                Settings::values.renderer_backend.SetValue(backend);
            },
            !hooks.renderer_locked());
        add_choices(
            QObject::tr("GPU &Accuracy"), ConfigurationShared::gpu_accuracy_texts_map,
            Settings::values.gpu_accuracy.GetValue(),
            [](Settings::GpuAccuracy accuracy) {
                Settings::values.gpu_accuracy.SetValue(accuracy);
                QtCommon::system->ApplySettings();
            },
            true);
        add_choices(
            QObject::tr("Upscaling &Filter"), ConfigurationShared::scaling_filter_texts_map,
            Settings::values.scaling_filter.GetValue(),
            [](Settings::ScalingFilter filter) { Settings::values.scaling_filter.SetValue(filter); },
            true);
        add_choices(
            QObject::tr("Anti-&Aliasing"), ConfigurationShared::anti_aliasing_texts_map,
            Settings::values.anti_aliasing.GetValue(),
            [](Settings::AntiAliasing mode) { Settings::values.anti_aliasing.SetValue(mode); },
            true);
#ifdef HAS_RESHADE
        QMenu* effects = menu.addMenu(QObject::tr("&Effects"));
        auto* effects_group = new QActionGroup(effects);
        const bool fx_on = Settings::values.post_shader_enabled.GetValue();
        const std::string active = VideoCore::GetActiveFxPreset();
        QAction* off = effects->addAction(QObject::tr("Off"));
        off->setCheckable(true);
        off->setChecked(!fx_on);
        effects_group->addAction(off);
        QObject::connect(off, &QAction::triggered, effects, [hooks] {
            Settings::values.post_shader_enabled.SetValue(false);
            hooks.refresh();
        });
        for (const auto& preset : VideoCore::GetFxPresetCatalog()) {
            QAction* action = effects->addAction(QString::fromStdString(preset.name));
            action->setCheckable(true);
            action->setChecked(fx_on && preset.name == active);
            effects_group->addAction(action);
            QObject::connect(action, &QAction::triggered, effects, [name = preset.name, hooks] {
                VideoCore::ApplyFxPreset(name);
                Settings::values.post_shader_enabled.SetValue(true);
                hooks.refresh();
            });
        }
        if (hooks.open_effects) {
            effects->addSeparator();
            effects->addAction(QObject::tr("Configure Effects..."), effects, hooks.open_effects);
        }
#endif
        menu.addSeparator();
        menu.addAction(QObject::tr("More Settings..."), &menu, hooks.open_settings);

        const QSize size = menu.sizeHint();
        menu.exec(button->mapToGlobal(QPoint(0, -size.height())));
    });
    return button;
}

QWidget* SettingsPage(QWidget* page) {
    if (!Enabled() || !page) {
        return page;
    }
    // One scroll area per page, kept on the page (it lives as long as the page's dialog).
    if (auto* area = qobject_cast<QScrollArea*>(page->property("FritchiiScroll").value<QObject*>())) {
        return area;
    }
    auto* area = new QScrollArea;
    area->setFrameShape(QFrame::NoFrame);
    area->setWidgetResizable(true);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    area->setWidget(page);
    area->setAccessibleName(page->accessibleName());
    page->setProperty("FritchiiScroll", QVariant::fromValue<QObject*>(area));
    return area;
}

const char* LoadingBarStyle() {
    return R"(
QProgressBar {
  background-color: rgba(255, 255, 255, 30);
  border: none;
  border-radius: 3px;
  max-height: 6px;
}
QProgressBar::chunk {
  background-color: #5b9bff;
  border-radius: 3px;
})";
}

namespace {
constexpr int KeptSettingsBackups = 10;
constexpr const char* BackupFolderFormat = "yyyy-MM-dd HHmmss";

QString ConfigDirPath() {
    return QString::fromStdString(Common::FS::PathToUTF8String(
        Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir)));
}

/// Only what is known not to be there is missing. What cannot be looked at is not: copying it fails.
bool IsMissing(const QString& path) {
    std::error_code error;
    return std::filesystem::status(Common::FS::ToU8String(path.toStdString()), error).type() ==
           std::filesystem::file_type::not_found;
}

bool CopyDirFiles(const QString& from, const QString& to) {
    if (IsMissing(from)) {
        return true;
    }
    // Not QDir::entryList: a folder that cannot be listed looks empty there.
    std::error_code error;
    std::filesystem::directory_iterator entry(Common::FS::ToU8String(from.toStdString()), error);
    if (error || !QDir().mkpath(to)) {
        return false;
    }
    bool ok = true;
    for (; entry != std::filesystem::directory_iterator{}; entry.increment(error)) {
        const QString name =
            QString::fromStdString(Common::FS::PathToUTF8String(entry->path().filename()));
        if (QFileInfo(QDir(from).filePath(name)).isHidden()) {
            continue; // Left out, as with QDir::Files
        }
        std::error_code status_error;
        const auto type = entry->status(status_error).type();
        if (type == std::filesystem::file_type::regular) {
            QFile::remove(QDir(to).filePath(name));
            ok &= QFile::copy(QDir(from).filePath(name), QDir(to).filePath(name));
        } else if (type == std::filesystem::file_type::none ||
                   type == std::filesystem::file_type::unknown) {
            ok = false; // It may be one of the files
        }
    }
    return ok && !error; // An error ends the listing early
}
} // namespace

QString BackupSettings(const QString& keep) {
    const QDir config(ConfigDirPath());
    const QDir root(config.filePath(QStringLiteral("backups")));
    // Made in a folder of its own that SettingsBackups does not list, and removed again unless
    // every file could be copied.
    QDir().mkpath(root.path());
    QTemporaryDir unfinished(root.filePath(QStringLiteral("unfinished-XXXXXX")));
    if (!unfinished.isValid()) {
        LOG_WARNING(Frontend, "Settings backup: cannot create a folder in {}",
                    root.path().toStdString());
        return {};
    }
    bool ok = true;
    for (const QString& name : {QStringLiteral("qt-config.ini"), QStringLiteral("frizti.ini")}) {
        if (!IsMissing(config.filePath(name))) {
            ok &= QFile::copy(config.filePath(name), unfinished.filePath(name));
        }
    }
    ok &= CopyDirFiles(config.filePath(QStringLiteral("custom")),
                       unfinished.filePath(QStringLiteral("custom")));
    // Its name is the time. Renaming never takes the place of a backup that is there: a second one
    // within a second gets the next free second.
    QString folder;
    QDateTime when = QDateTime::currentDateTime();
    for (int i = 0; ok; ++i) {
        folder = root.filePath(when.toString(QString::fromLatin1(BackupFolderFormat)));
        if (QFileInfo::exists(folder)) {
            when = when.addSecs(1);
        } else if (QDir().rename(unfinished.path(), folder)) {
            unfinished.setAutoRemove(false);
            break;
        } else {
            QThread::msleep(20); // A virus scanner may have one of the new files open
        }
        ok = i < 50;
    }
    if (!ok) {
        LOG_WARNING(Frontend, "Settings backup: not everything could be copied or it could not get "
                              "its name, none is made");
        return {};
    }
    LOG_INFO(Frontend, "Settings backup {}: saved", folder.toStdString());
    // Keep the newest few.
    const auto backups = SettingsBackups();
    for (size_t i = KeptSettingsBackups; i < backups.size(); ++i) {
        if (backups[i].first != keep) {
            QDir(backups[i].first).removeRecursively();
        }
    }
    return folder;
}

std::vector<std::pair<QString, QString>> SettingsBackups() {
    const QDir root(QDir(ConfigDirPath()).filePath(QStringLiteral("backups")));
    std::vector<std::pair<QString, QString>> backups;
    // Folder names sort by time.
    const QStringList names = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed);
    for (const QString& name : names) {
        const QDateTime when =
            QDateTime::fromString(name, QString::fromLatin1(BackupFolderFormat));
        if (!when.isValid() || !QFile::exists(QDir(root.filePath(name)).filePath(QStringLiteral("qt-config.ini")))) {
            continue;
        }
        backups.emplace_back(root.filePath(name),
                             QLocale().toString(when, QStringLiteral("d MMM yyyy, HH:mm")));
    }
    return backups;
}

bool RestoreSettingsFiles(const QString& backup) {
    const QDir config(ConfigDirPath());
    const QDir from(backup);
    if (!from.exists(QStringLiteral("qt-config.ini"))) {
        return false;
    }
    bool ok = true;
    for (const QString& name : {QStringLiteral("qt-config.ini"), QStringLiteral("frizti.ini")}) {
        if (from.exists(name)) {
            QFile::remove(config.filePath(name));
            ok &= QFile::copy(from.filePath(name), config.filePath(name));
        }
    }
    QDir(config.filePath(QStringLiteral("custom"))).removeRecursively();
    ok &= CopyDirFiles(from.filePath(QStringLiteral("custom")),
                       config.filePath(QStringLiteral("custom")));
    LOG_INFO(Frontend, "Settings restored from {}: {}", backup.toStdString(), ok ? "done" : "incomplete");
    return ok;
}

QString& PendingSettingsRestore() {
    static QString pending;
    return pending;
}

void CopyDataFromOldFolder(QMainWindow& window) {
    using namespace Common::FS;
    if (IsPortableMode()) {
        QMessageBox::information(&window, QStringLiteral("Headchii"),
                                 QObject::tr("This Headchii keeps its data in the user folder next to "
                                    "this executable."));
        return;
    }
    if (!FrontendCommon::HasLegacyProfileSource()) {
        QMessageBox::information(&window, QStringLiteral("Headchii"),
                                 QObject::tr("No eden or lichii folder was found in %APPDATA%."));
        return;
    }
    // The same dialog as the first launch (v5.8.2): which folder, and saves / settings / mods.
    const auto choice = UserDataMigrator::AskImport(&window, true);
    if (!choice) {
        return;
    }
    try {
        FrontendCommon::RequestProfileImport(choice->Serialize());
    } catch (const std::exception& error) {
        QMessageBox::warning(&window, QStringLiteral("Headchii"), QString::fromUtf8(error.what()));
        return;
    }
    // The copy runs when Fritchii starts, before anything reads the settings.
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, qApp,
                     [] { ProfilingMode::StartAgain(); });
    window.close();
}

void OpenHeadchiiDonate() {
    QDesktopServices::openUrl(QUrl(QString::fromLatin1(HeadchiiDonateLink)));
}

namespace {
QString OcarinaGameConfigPath() {
    return QDir(ConfigDirPath()).filePath(QStringLiteral("custom/0400486024DEC000.ini"));
}
} // namespace

QStringList OcarinaGameOverrides() {
    QFile file(OcarinaGameConfigPath());
    QStringList names;
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return names;
    }
    const QString suffix = QStringLiteral("\\use_global=false");
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        // The memory layout is Fritchii's own while a Switch 2 game runs (12 GB, core.cpp), and
        // saving Game Settings during play could store it as OoT's: never the player's choice,
        // so it doesn't count (players read the banner as "my settings changed", 2026-11-11).
        if (line.endsWith(suffix) && !line.contains(QStringLiteral("memory_layout_mode"))) {
            names << line.chopped(suffix.size());
        }
    }
    return names;
}

bool ClearOcarinaGameOverrides() {
    QFile file(OcarinaGameConfigPath());
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    QByteArray text = file.readAll();
    if (file.error() != QFileDevice::NoError || text.size() != file.size()) {
        LOG_WARNING(Frontend, "Ocarina of Time's game-specific settings cannot be read: unchanged");
        return false;
    }
    file.close();
    text.replace("\\use_global=false", "\\use_global=true");
    // Takes the old file's place once it is whole.
    QSaveFile out(OcarinaGameConfigPath());
    const bool ok =
        out.open(QIODevice::WriteOnly) && out.write(text) == text.size() && out.commit();
    LOG_INFO(Frontend, "Ocarina of Time's game-specific settings back on the global ones: {}",
             ok ? "done" : "failed");
    return ok;
}

} // namespace FritchiiUi
