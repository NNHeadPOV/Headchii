// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <QBuffer>
#include <QByteArray>
#include <QGraphicsOpacityEffect>
#include <QIODevice>
#include <QImage>
#include <QPainter>
#include <QPixmap>
#include <QPropertyAnimation>
#include <QStyleOption>
#include <QTimer>
#include "common/container/unordered_map.h"
#include "core/frontend/framebuffer_layout.h"
#include "core/loader/loader.h"
#include "ui_loading_screen.h"
#include "video_core/headchi_dlss_warm.h"
#include "video_core/rasterizer_interface.h"
#include "yuzu/loading_screen.h"
#include "yuzu/fritchii/launch_panel.h"
#include "yuzu/fritchii/fritchii_ui.h"

// Mingw seems to not have QMovie at all. If QMovie is missing then use a single frame instead of an
// showing the full animation
#if !YUZU_QT_MOVIE_MISSING
#include <QMovie>
#endif

constexpr char PROGRESSBAR_STYLE_PREPARE[] = R"(
QProgressBar {}
QProgressBar::chunk {})";

constexpr char PROGRESSBAR_STYLE_BUILD[] = R"(
QProgressBar {
  background-color: black;
  border: 2px solid white;
  border-radius: 4px;
  padding: 2px;
}
QProgressBar::chunk {
  background-color: #ff3c28;
  width: 1px;
})";

constexpr char PROGRESSBAR_STYLE_COMPLETE[] = R"(
QProgressBar {
  background-color: #0ab9e6;
  border: 2px solid white;
  border-radius: 4px;
  padding: 2px;
}
QProgressBar::chunk {
  background-color: #ff3c28;
})";

LoadingScreen::LoadingScreen(QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::LoadingScreen>()),
      previous_stage(VideoCore::LoadCallbackStage::Complete) {
    ui->setupUi(this);
    setMinimumSize(Layout::MinimumSize::Width, Layout::MinimumSize::Height);

    // Create a fade out effect to hide this loading screen widget.
    // When fading opacity, it will fade to the parent widgets background color, which is why we
    // create an internal widget named fade_widget that we use the effect on, while keeping the
    // loading screen widget's background color black. This way we can create a fade to black effect
    opacity_effect = new QGraphicsOpacityEffect(this);
    opacity_effect->setOpacity(1);
    ui->fade_parent->setGraphicsEffect(opacity_effect);
    fadeout_animation = std::make_unique<QPropertyAnimation>(opacity_effect, "opacity");
    fadeout_animation->setDuration(500);
    fadeout_animation->setStartValue(1);
    fadeout_animation->setEndValue(0);
    fadeout_animation->setEasingCurve(QEasingCurve::OutBack);

    if (FritchiiUi::Launch::Modern()) {
        fadeout_animation->setDuration(280);
        fadeout_animation->setEasingCurve(QEasingCurve::OutCubic);
        for (auto* widget :
             ui->fade_parent->findChildren<QWidget*>(QString{}, Qt::FindDirectChildrenOnly))
            widget->hide();
        delete ui->fade_parent->layout();
        auto* layout = new QVBoxLayout(ui->fade_parent);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(new FritchiiUi::Launch::Panel(ui->fade_parent));
    }

    // After the fade completes, hide the widget and reset the opacity
    connect(fadeout_animation.get(), &QPropertyAnimation::finished, [this] {
        hide();
        opacity_effect->setOpacity(1);
        emit Hidden();
    });
    connect(this, &LoadingScreen::LoadProgress, this, &LoadingScreen::OnLoadProgress,
            Qt::QueuedConnection);
    qRegisterMetaType<VideoCore::LoadCallbackStage>();

    // HEADCHI_DLSS_WARM=1: the driver compiles the DLSS model for seconds. Say so when it does.
    dlss_note = new QTimer(this);
    dlss_note->setSingleShot(true);
    dlss_note->setInterval(VideoCommon::DlssWarm::LOADING_NOTE_AFTER_MS);
    connect(dlss_note, &QTimer::timeout, this, [this] {
        using FritchiiUi::Launch::Panel;
        const QString text =
            tr("Preparing DLSS. The first time on a PC this takes about 10 seconds.");
        if (auto* panel = Panel::Find(ui->fade_parent)) {
            panel->Progress(Panel::Step::Loading, 0, 0, text);
        } else {
            ui->stage->setText(text);
        }
    });

    stage_translations = {
        {VideoCore::LoadCallbackStage::Prepare, tr("Loading...")},
        {VideoCore::LoadCallbackStage::Build, tr("Loading Shaders %1 / %2")},
        {VideoCore::LoadCallbackStage::Complete, tr("Launching...")},
    };
    progressbar_style = {
        {VideoCore::LoadCallbackStage::Prepare, PROGRESSBAR_STYLE_PREPARE},
        {VideoCore::LoadCallbackStage::Build, PROGRESSBAR_STYLE_BUILD},
        {VideoCore::LoadCallbackStage::Complete, PROGRESSBAR_STYLE_COMPLETE},
    };
    if (FritchiiUi::Enabled()) {
        stage_translations = {
            {VideoCore::LoadCallbackStage::Prepare, tr("Starting...")},
            {VideoCore::LoadCallbackStage::Build, tr("Preparing shaders %1 / %2")},
            {VideoCore::LoadCallbackStage::Complete, tr("Almost ready...")},
        };
        progressbar_style[VideoCore::LoadCallbackStage::Build] = FritchiiUi::LoadingBarStyle();
        progressbar_style[VideoCore::LoadCallbackStage::Complete] = FritchiiUi::LoadingBarStyle();
        ui->progress_bar->setFixedHeight(6);
    }
}

LoadingScreen::~LoadingScreen() = default;

void LoadingScreen::Prepare(Loader::AppLoader& loader) {
    using namespace FritchiiUi::Launch;
    std::vector<u8> buffer;
    if (auto* panel = Panel::Find(ui->fade_parent)) {
        fadeout_animation->stop();
        opacity_effect->setOpacity(1);
        u64 id{};
        std::string title;
        if (loader.ReadProgramId(id) != Loader::ResultStatus::Success)
            id = 0;
        if (loader.ReadTitle(title) != Loader::ResultStatus::Success)
            title.clear();
        GameArt art{title.empty() ? QStringLiteral("Headchii") : QString::fromStdString(title),
                    Artwork(id, false), Artwork(id, true)};
        if (art.cover.isNull() && loader.ReadIcon(buffer) == Loader::ResultStatus::Success)
            art.cover.loadFromData(buffer.data(), static_cast<uint>(buffer.size()));
        if (art.cover.isNull())
            art.cover = windowIcon().pixmap(256);
        panel->SetGame(std::move(art));
        slow_shader_compile_start = false;
        OnLoadProgress(VideoCore::LoadCallbackStage::Prepare, 0, 0);
        return;
    }
    if (loader.ReadBanner(buffer) == Loader::ResultStatus::Success) {
#ifdef YUZU_QT_MOVIE_MISSING
        QPixmap map;
        map.loadFromData(buffer.data(), buffer.size());
        ui->banner->setPixmap(map);
#else
        backing_mem = std::make_unique<QByteArray>(reinterpret_cast<char*>(buffer.data()),
                                                   static_cast<int>(buffer.size()));
        backing_buf = std::make_unique<QBuffer>(backing_mem.get());
        backing_buf->open(QIODevice::ReadOnly);
        animation = std::make_unique<QMovie>(backing_buf.get(), QByteArray());
        animation->start();
        ui->banner->setMovie(animation.get());
#endif
        buffer.clear();
    }
    if (loader.ReadLogo(buffer) == Loader::ResultStatus::Success) {
        QPixmap map;
        map.loadFromData(buffer.data(), static_cast<uint>(buffer.size()));
        ui->logo->setPixmap(map);
    }

    slow_shader_compile_start = false;
    OnLoadProgress(VideoCore::LoadCallbackStage::Prepare, 0, 0);
}

void LoadingScreen::OnLoadComplete() {
    fadeout_animation->start(QPropertyAnimation::KeepWhenStopped);
}

void LoadingScreen::OnLoadProgress(VideoCore::LoadCallbackStage stage, std::size_t value,
                                   std::size_t total) {
    using namespace std::chrono;
    dlss_note->stop();
    if (VideoCommon::DlssWarm::IsLoadingNote(stage == VideoCore::LoadCallbackStage::Prepare, value,
                                             total)) {
        dlss_note->start();
        value = 0;
    }
    const auto now = steady_clock::now();
    using Panel = FritchiiUi::Launch::Panel;
    auto* panel = Panel::Find(ui->fade_parent);
    if (panel && stage != previous_stage) {
        previous_stage = stage;
        slow_shader_compile_start = false;
    }
    if (!panel) {
        // reset the timer if the stage changes
        if (stage != previous_stage) {
            ui->progress_bar->setStyleSheet(QString::fromUtf8(progressbar_style[stage]));
            // Hide the progress bar during the prepare stage
            if (stage == VideoCore::LoadCallbackStage::Prepare) {
                ui->progress_bar->hide();
            } else {
                ui->progress_bar->show();
            }
            previous_stage = stage;
            // reset back to fast shader compiling since the stage changed
            slow_shader_compile_start = false;
        }
        // update the max of the progress bar if the number of shaders change
        if (total != previous_total) {
            ui->progress_bar->setMaximum(static_cast<int>(total));
            previous_total = total;
        }
        // Reset the progress bar ranges if compilation is done
        if (stage == VideoCore::LoadCallbackStage::Complete) {
            ui->progress_bar->setRange(0, 0);
        }
    }
    QString estimate;
    // If there's a drastic slowdown in the rate, then display an estimate
    if (now - previous_time > milliseconds{50} || slow_shader_compile_start) {
        if (!slow_shader_compile_start) {
            slow_shader_start = steady_clock::now();
            slow_shader_compile_start = true;
            slow_shader_first_value = value;
        }
        // only calculate an estimate time after a second has passed since stage change
        const auto diff = duration_cast<milliseconds>(now - slow_shader_start);
        if (diff > seconds{1} && value > slow_shader_first_value && total > value) {
            const auto eta_mseconds =
                static_cast<long>(static_cast<double>(total - slow_shader_first_value) /
                                  (value - slow_shader_first_value) * diff.count());
            estimate =
                tr("Estimated Time %1")
                    .arg(QTime(0, 0, 0, 0)
                             .addMSecs(std::max<long>(eta_mseconds - diff.count() + 1000, 1000))
                             .toString(QStringLiteral("mm:ss")));
        }
    }

    if (panel) {
        using Stage = VideoCore::LoadCallbackStage;
        const auto step = stage == Stage::Prepare    ? Panel::Step::Loading
                          : stage == Stage::Complete ? Panel::Step::Launching
                                                     : Panel::Step::Shaders;
        panel->Progress(step, value, stage == Stage::Build ? total : 0, estimate);
        previous_time = now;
        return;
    }
    // update labels and progress bar
    if (stage == VideoCore::LoadCallbackStage::Build) {
        ui->stage->setText(stage_translations[stage].arg(value).arg(total));
    } else {
        ui->stage->setText(stage_translations[stage]);
    }
    ui->value->setText(estimate);
    ui->progress_bar->setValue(static_cast<int>(value));
    previous_time = now;
}

void LoadingScreen::paintEvent(QPaintEvent* event) {
    QStyleOption opt;
    opt.initFrom(this);
    QPainter p(this);
    style()->drawPrimitive(QStyle::PE_Widget, &opt, &p, this);
    QWidget::paintEvent(event);
}

void LoadingScreen::Clear() {
    dlss_note->stop();
    if (FritchiiUi::Launch::Modern()) {
        fadeout_animation->stop();
        opacity_effect->setOpacity(1);
    }
#ifndef YUZU_QT_MOVIE_MISSING
    animation.reset();
    backing_buf.reset();
    backing_mem.reset();
#endif
}
