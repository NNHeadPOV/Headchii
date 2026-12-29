// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <tuple>

#include <QCheckBox>
#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QFutureWatcher>
#include <QLockFile>
#include <QSaveFile>
#include <QScreen>
#include <QScrollArea>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

#include "common/settings.h"
#include "lichii/configuration/graphics_panel_widgets.h"
#include "lichii/configuration/lsfg4_panel.h"
#include "lichii/configuration/lsfg4_steam.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/spotlight/confirm.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/settings_page.h"
#include "qt_common/abstract/file_picker.h"
#include "video_core/frame_gen/lossless_dll.h"

namespace {

using GraphicsPanel::Tone;
using Settings::FrameGenType;
using VideoCore::FrameGen::LosslessModels;
using VideoCore::FrameGen::LosslessStatus;
using VideoCore::FrameGen::ReadLosslessModels;

// The dialog can run out of vertical space on small or scaled displays.
// Keep its footer outside the scroll area and size to the wrapped notices when possible.
class ModelScrollArea final : public QScrollArea {
public:
    explicit ModelScrollArea(QWidget* panel) {
        setFrameShape(QFrame::NoFrame);
        setWidgetResizable(true);
        setFocusPolicy(Qt::NoFocus);
        setWidget(panel);
        viewport()->setAutoFillBackground(false);
        panel->setAutoFillBackground(false);
    }

    bool hasHeightForWidth() const override {
        return true;
    }

    int heightForWidth(int available) const override {
        return widget()->heightForWidth(available);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == widget() && event->type() == QEvent::LayoutRequest) {
            updateGeometry();
        }
        return QScrollArea::eventFilter(watched, event);
    }
};

class ModelDialog final : public QDialog {
public:
    using QDialog::QDialog;

protected:
    bool event(QEvent* event) override {
        const bool handled = QDialog::event(event);
        if (event->type() == QEvent::LayoutRequest && isVisible()) {
            const int needed =
                std::min(heightForWidth(width()), screen()->availableGeometry().height());
            if (needed > height()) {
                resize(width(), needed);
            }
        }
        return handled;
    }
};

bool Supports(LosslessModels models, FrameGenType type) {
    return type == FrameGenType::Lsfg4 ? models.lsfg4 : models.classic;
}

QString TranslationRequirement(const LosslessModels& models) {
    if (!models.needs_translation_without_fp16) {
        return {};
    }
    return models.native_fp16
               ? Lsfg4Panel::tr("On GPUs without FP16, LSFG 3.1 with this file needs Vulkan 1.2 "
                                "or both shader float controls and SPIR-V 1.4.")
               : Lsfg4Panel::tr("LSFG 3.1 with this file needs Vulkan 1.2 or both shader float "
                                "controls and SPIR-V 1.4.");
}

auto ModelStamp(const QString& path) {
    const QFileInfo file(path);
    return std::tuple{file.exists(), file.size(), file.lastModified(), file.metadataChangeTime()};
}

struct ScanResult {
    LosslessStatus installed;
    LosslessModels models;
    LosslessModels available;
    QString source;
    bool found = false;
    bool too_large = false;
    bool identical = false;
};

ScanResult FindModel(const QString& destination, FrameGenType selected) {
    std::vector<u8> installed;
    ScanResult result{};
    result.installed =
        ReadLosslessModels(QFileInfo(destination).filesystemFilePath(), installed, result.models);
    for (const QString& path : Lsfg4::FindSteamModels(Lsfg4::SteamRoots())) {
        result.found = true;
        std::vector<u8> candidate;
        LosslessModels models;
        const auto status =
            ReadLosslessModels(QFileInfo(path).filesystemFilePath(), candidate, models);
        if (status == LosslessStatus::FileTooLarge) {
            result.too_large = true;
        }
        if (status != LosslessStatus::Ok || !Supports(models, selected)) {
            continue;
        }
        const bool both = models.lsfg4 && models.classic;
        if (result.source.isEmpty() || both) {
            result.available = models;
            result.source = path;
            result.identical = installed == candidate;
        }
        if (both) {
            break;
        }
    }
    return result;
}

} // namespace

Lsfg4Panel::Lsfg4Panel(QWidget* parent)
    : QWidget(parent),
      destination(QFileInfo(VideoCore::FrameGen::GetLosslessDllPath()).filePath()) {
    // Atomic replacements can preserve size and timestamps and invalidate a file watch.
    const auto folder = QFileInfo(destination).absolutePath();
    const auto parent_path = QFileInfo(folder).absolutePath();
    auto* changes = new QFileSystemWatcher({parent_path, folder}, this);
    // Coalesce lock, backup and commit notifications from one import.
    auto* refresh = new QTimer(this);
    refresh->setSingleShot(true);
    refresh->setInterval(250);
    connect(changes, &QFileSystemWatcher::directoryChanged, refresh,
            [changes, refresh, folder, parent_path](const QString& path) {
                // A rename can leave Qt watching the old directory under the same path.
                // Rebind even if the replacement already exists when the event arrives.
                if (path == parent_path) {
                    if (changes->directories().contains(folder)) {
                        changes->removePath(folder);
                    }
                    if (QFileInfo(folder).isDir()) {
                        changes->addPath(folder);
                    }
                }
                refresh->start();
            });
    connect(refresh, &QTimer::timeout, this, [this] {
        if (scanning) {
            rescan = true;
        } else if (isVisible()) {
            Scan();
        }
    });
    using Spotlight::PillButton;
    GraphicsPanel::RuntimeCard card(this, tr("Lossless Scaling"),
                                    tr("Import Lossless.dll once. All games share this file."),
                                    QStringLiteral("lightning"));
    status = card.status;
    // Lock cleanup triggers a scan even on failure. Keep its result separate from the error.
    import_error = new GraphicsPanel::Notice;
    import_error->hide();
    card.body->addWidget(import_error);
    requirements = new GraphicsPanel::Notice;
    requirements->hide();
    card.body->addWidget(requirements);
    steam = new PillButton(tr("Import from Steam"), QStringLiteral("download-simple"),
                           PillButton::Kind::Accent, 34);
    browse =
        new PillButton(tr("Browse…"), QStringLiteral("folder-open"), PillButton::Kind::Control, 34);
    card.actions->addWidget(steam);
    card.actions->addWidget(browse);
    card.actions->addStretch();
    connect(steam, &QAbstractButton::clicked, this, [this] {
        import_error->hide();
        if (steam_path.isEmpty()) {
            Scan();
        } else {
            Import(steam_path);
        }
    });
    connect(browse, &QAbstractButton::clicked, this, [this] {
        const auto path = QtCommon::FilePicker::ChooseOpenFile(
            this, tr("Import Lossless.dll"),
            steam_path.isEmpty() ? QString{} : QFileInfo(steam_path).absolutePath(),
            tr("DLL files (*.dll *.DLL);;All files (*)"));
        if (!path.isEmpty()) {
            Import(path);
        }
    });
}

void Lsfg4Panel::SetRequirements(FrameGenType type, Settings::RendererBackend backend,
                                 Settings::HdrMode hdr, bool locked_) {
    const bool changed = selected != type;
    if (changed) {
        import_error->hide();
    }
    selected = type;
    locked = locked_;
    QString warning;
    if (locked) {
        warning = tr("Stop emulation before changing the model.");
    } else if (backend != Settings::RendererBackend::Vulkan) {
        warning = tr("Select Vulkan to use Lossless Scaling.");
    } else if (selected == FrameGenType::Lsfg4 && hdr == Settings::HdrMode::On) {
        warning = tr("Turn HDR off to use LSFG 4.0.");
    } else if (selected == FrameGenType::Lsfg4 && hdr == Settings::HdrMode::Auto) {
        warning = tr("Auto HDR can enable HDR output. Turn HDR off to ensure SDR.");
    }
    requirements->SetMessage(warning, Tone::Warning);
    requirements->setVisible(!warning.isEmpty());
    steam->setEnabled(!locked && !scanning && !identical);
    browse->setEnabled(!locked && !scanning);
    if (changed && isVisible() && (type == FrameGenType::Lsfg || type == FrameGenType::Lsfg4)) {
        Scan();
    }
}

void Lsfg4Panel::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    import_error->hide();
    Scan();
}

bool Lsfg4Panel::ImportInProgress() const {
    const QString lock_path = destination + QStringLiteral(".lock");
    if (!QFileInfo::exists(lock_path)) {
        return false;
    }
    QLockFile lock(lock_path);
    lock.setStaleLockTime(0); // The replacement dialog may stay open indefinitely.
    return !lock.tryLock(0) && lock.error() == QLockFile::LockFailedError;
}

void Lsfg4Panel::WaitForImport() {
    status->SetMessage(
        tr("Another import is in progress. This panel refreshes automatically. If it stays "
           "locked, remove Lossless.dll.lock from the model folder only after confirming "
           "no import is active on any computer."),
        Tone::Info, QDir::toNativeSeparators(destination + QStringLiteral(".lock")));
    scanning = true;
    steam->setEnabled(false);
    browse->setEnabled(false);
    QTimer::singleShot(500, this, [this] {
        scanning = false;
        if (isVisible()) {
            Scan();
        }
    });
}

void Lsfg4Panel::Scan() {
    if (scanning) {
        return;
    }
    if (ImportInProgress()) {
        WaitForImport();
        return;
    }
    scanning = true;
    rescan = false;
    steam->setEnabled(false);
    browse->setEnabled(false);
    status->SetMessage(tr("Checking the installed model and Steam libraries…"));
    auto* watcher = new QFutureWatcher<ScanResult>(this);
    const auto type = selected;
    const auto stamp = ModelStamp(destination);
    connect(watcher, &QFutureWatcher<ScanResult>::finished, this, [this, watcher, type, stamp] {
        const auto result = watcher->result();
        watcher->deleteLater();
        scanning = false;
        // A different instance may have completed its import and released the lock by now.
        if (rescan || selected != type || ModelStamp(destination) != stamp) {
            if (isVisible()) {
                Scan();
            }
            return;
        }
        if (ImportInProgress()) {
            WaitForImport();
            return;
        }
        steam_path = result.source;
        steam->setToolTip(QDir::toNativeSeparators(steam_path).toHtmlEscaped());
        steam->setText(steam_path.isEmpty() ? tr("Scan Steam again") : tr("Import from Steam"));
        identical = result.identical;
        steam->setEnabled(!locked && !identical);
        browse->setEnabled(!locked);
        if (result.models.fp16_only && selected == FrameGenType::Lsfg) {
            status->SetMessage(tr("LSFG 3.1 detected. This file requires a GPU with FP16 support."),
                               Tone::Warning, destination);
        } else if (selected == FrameGenType::Lsfg &&
                   result.models.needs_translation_without_fp16) {
            const auto summary = result.models.lsfg4 ? tr("LSFG 3.1 and 4.0 detected.")
                                                     : tr("Only LSFG 3.1 detected.");
            status->SetMessage(summary + QLatin1Char(' ') + TranslationRequirement(result.models),
                               Tone::Info, destination);
        } else if (result.models.classic && result.models.lsfg4) {
            status->SetMessage(tr("LSFG 3.1 and 4.0 detected. No further import needed."),
                               Tone::Ready, destination);
        } else if (Supports(result.models, selected)) {
            status->SetMessage(result.models.classic ? tr("Only LSFG 3.1 detected.")
                                                     : tr("Only LSFG 4.0 detected."),
                               Tone::Ready, destination);
        } else if (result.available.fp16_only && selected == FrameGenType::Lsfg) {
            status->SetMessage(tr("The Steam file requires a GPU with FP16 support for LSFG 3.1."),
                               Tone::Warning, steam_path);
        } else if (!steam_path.isEmpty()) {
            QString summary =
                result.available.classic && result.available.lsfg4
                    ? tr("Found LSFG 3.1 and 4.0 in Steam. Import once to use either model.")
                    : tr("Found Lossless.dll in Steam for the selected model.");
            if (selected == FrameGenType::Lsfg && result.available.needs_translation_without_fp16) {
                summary += QLatin1Char(' ') + TranslationRequirement(result.available);
            }
            status->SetMessage(summary, Tone::Info, steam_path);
        } else if (result.installed == LosslessStatus::FileTooLarge || result.too_large) {
            status->SetMessage(tr("File exceeds the import size limit. See the Graphics guide "
                                  "for manual LSFG 3.1 setup."), Tone::Warning);
        } else if (result.installed == LosslessStatus::Ok) {
            status->SetMessage(
                result.models.classic
                    ? tr("Only LSFG 3.1 is installed. Select 3.1 or update Lossless Scaling in "
                         "Steam.")
                    : tr("Only LSFG 4.0 is installed. Select 4.0 or choose a file with 3.1."),
                Tone::Warning);
        } else if (result.installed == LosslessStatus::UnreadableFile) {
            status->SetMessage(tr("Cannot read the installed Lossless.dll. Choose another file."),
                               Tone::Error);
        } else if (result.found || result.installed == LosslessStatus::MissingShaders) {
            status->SetMessage(
                tr("Selected model not found in Lossless.dll. Update Lossless Scaling "
                   "in Steam or choose another file."),
                Tone::Warning);
        } else {
            status->SetMessage(tr("Model missing. Install Lossless Scaling in Steam or browse to "
                                  "your Lossless.dll."),
                               Tone::Warning);
        }
    });
    watcher->setFuture(QtConcurrent::run(FindModel, destination, type));
}

void Lsfg4Panel::Import(const QString& path) {
    import_error->hide();
    const auto report_error = [this](const QString& message, Tone tone = Tone::Error,
                                     const QString& details = {}) {
        import_error->SetMessage(message, tone, details);
        import_error->show();
    };
    // Validate the exact bytes being saved, even if Steam updated the file since the scan.
    std::vector<u8> bytes;
    LosslessModels models;
    const auto result = ReadLosslessModels(QFileInfo(path).filesystemFilePath(), bytes, models);
    if (result == LosslessStatus::FileTooLarge) {
        report_error(tr("File exceeds the import size limit. See the Graphics guide "
                        "for manual LSFG 3.1 setup."), Tone::Warning);
        return;
    }
    if (result != LosslessStatus::Ok) {
        report_error(result == LosslessStatus::MissingShaders
                         ? tr("This file has no supported LSFG model. Choose "
                              "Lossless.dll from the latest Steam release.")
                         : tr("Cannot read this file. Choose a readable Lossless.dll."));
        return;
    }
    if (!Supports(models, selected)) {
        report_error(
            models.classic
                ? tr("This file only supports LSFG 3.1. Select 3.1 or choose another file.")
                : tr("This file only supports LSFG 4.0. Select 4.0 or choose another file."),
            Tone::Warning);
        return;
    }
    // Keep inspection, confirmation, backup and replacement together across instances.
    if (!QDir().mkpath(QFileInfo(destination).absolutePath())) {
        report_error(tr("Could not create the model folder. Check folder permissions."));
        return;
    }
    QLockFile lock(destination + QStringLiteral(".lock"));
    lock.setStaleLockTime(0); // The replacement dialog may stay open indefinitely.
    if (!lock.tryLock(0)) {
        if (lock.error() == QLockFile::LockFailedError) {
            WaitForImport();
        } else {
            report_error(tr("Could not lock the model file. Check folder permissions."));
        }
        return;
    }
    const QFileInfo target(destination);
    if (target.isSymLink()) {
        report_error(
            tr("The installed Lossless.dll is a link. Replace it manually in the user folder."));
        return;
    }
    if (target.exists()) {
        std::vector<u8> existing;
        LosslessModels previous;
        const auto installed = ReadLosslessModels(target.filesystemFilePath(), existing, previous);
        if (installed == LosslessStatus::Ok && existing == bytes) {
            lock.unlock();
            Scan();
            return;
        }
        QString details =
            tr("All games share this file. A backup will be saved in the same folder. "
               "This change takes effect immediately.");
        if (installed != LosslessStatus::Ok) {
            details += tr(" Lichii could not verify the installed models. Keep the backup for "
                          "other games and older builds.");
        } else if (previous.classic && !models.classic) {
            details += tr(" The replacement removes LSFG 3.1 support.");
        } else if (previous.native_fp16 && !models.native_fp16) {
            details += tr(" Restore the backup to use LSFG 3.1 in older builds or builds "
                          "without LSFG 4.0.");
        }
        if (models.fp16_only && !previous.fp16_only) {
            details += tr(" With this file, LSFG 3.1 requires a GPU with FP16 support.");
        }
        const auto requirement = TranslationRequirement(models);
        if (!requirement.isEmpty()) {
            details += QLatin1Char(' ') + requirement;
        }
        if (previous.lsfg4 && !models.lsfg4) {
            details += tr(" The replacement removes LSFG 4.0 support.");
        }
        Spotlight::ConfirmDialog confirm(this, tr("Replace Lossless.dll?"), details, tr("Replace"),
                                         QStringLiteral("download-simple"));
        if (confirm.exec() != QDialog::Accepted) {
            return;
        }
        QString backup = destination + QStringLiteral(".bak");
        for (int i = 1; QFileInfo::exists(backup); ++i) {
            backup = destination + QStringLiteral(".bak.%1").arg(i);
        }
        if (!target.isFile() || !QFile::copy(destination, backup)) {
            report_error(tr("Could not back up Lossless.dll. The existing file was kept."));
            return;
        }
    }
    QSaveFile output(destination);
    const auto size = static_cast<qint64>(bytes.size());
    if (!output.open(QIODevice::WriteOnly) ||
        output.write(reinterpret_cast<const char*>(bytes.data()), size) != size ||
        !output.commit()) {
        report_error(tr("Could not save Lossless.dll. Check the user folder permissions."),
                     Tone::Error, output.errorString());
        return;
    }
    lock.unlock();
    Scan();
}

void Lsfg4Panel::AddToSettings(Spotlight::SettingsPage* page, int category, QWidget* graphics,
                               bool locked) {
    using Spotlight::SettingsPage;
    const auto& values = Settings::values;
    const auto* enabled = SettingsPage::Editor(graphics, values.frame_gen);
    const auto* type = SettingsPage::Editor(graphics, values.frame_gen_type);
    if (!enabled || !enabled->checkbox || !type || !type->combobox) {
        return;
    }
    auto* panel = new Lsfg4Panel(page);
    if (!page->AddAdvancedWidget(category, QStringLiteral("lsfg4_model"), panel,
                                 tr("LSFG 3.1 4.0 models Lossless.dll Steam import"))) {
        return;
    }
    const auto* renderer = SettingsPage::Editor(graphics, values.renderer_backend);
    const auto* hdr = SettingsPage::Editor(graphics, values.hdr_mode);
    const auto update = [=] {
        const auto selected = static_cast<FrameGenType>(type->combobox->currentData().toUInt());
        const bool visible = enabled->checkbox->isChecked() &&
                             (selected == FrameGenType::Lsfg || selected == FrameGenType::Lsfg4);
        panel->SetRequirements(
            selected,
            renderer && renderer->combobox
                ? static_cast<Settings::RendererBackend>(renderer->combobox->currentData().toUInt())
                : Settings::values.renderer_backend.GetValue(),
            hdr && hdr->combobox
                ? static_cast<Settings::HdrMode>(hdr->combobox->currentData().toUInt())
                : Settings::values.hdr_mode.GetValue(),
            locked);
        page->SetAdvancedWidgetVisible(category, panel, visible);
    };
    connect(enabled->checkbox, &QCheckBox::toggled, panel, update);
    for (const auto* editor : {type, renderer, hdr}) {
        if (editor && editor->combobox) {
            connect(editor->combobox, &QComboBox::currentIndexChanged, panel, update);
        }
    }
    update();
}

void Lsfg4Panel::OpenDialog(QWidget* parent) {
    ModelDialog dialog(parent);
    dialog.setProperty(Spotlight::ScrollableBodyProperty, true);
    auto* root = GraphicsPanel::DialogLayout(&dialog, tr("Frame generation"), 520);
    auto* panel = new Lsfg4Panel(&dialog);
    panel->SetRequirements(Settings::values.frame_gen_type.GetValue(),
                           Settings::values.renderer_backend.GetValue(),
                           Settings::values.hdr_mode.GetValue(), false);
    root->addWidget(new ModelScrollArea(panel));
    GraphicsPanel::DialogButtons(root, &dialog, tr("Close"), {});
    dialog.exec();
}
