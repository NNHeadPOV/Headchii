// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <QDateTime>
#include <QLocale>
#include <QPushButton>
#include <QTimer>
#include "yuzu/fritchii/launch_art.h"

namespace FritchiiUi::Launch {

struct GameArt {
    QString title;
    QPixmap cover;
    QPixmap hero;
};

// Shared by first-frame loading and the optional precompile dialog. Presentation only.
class Panel final : public QWidget {
public:
    enum class Step { Loading, Shaders, Launching };

    explicit Panel(QWidget* parent, bool allow_skip = false) : QWidget(parent) {
        setObjectName(QStringLiteral("HeadchiiLaunchPanel"));
        setAttribute(Qt::WA_OpaquePaintEvent);
        pulse.setInterval(33);
        connect(&pulse, &QTimer::timeout, this, [this] {
            phase = (phase + 1) % 72;
            update(track.adjusted(-1, -1, 1, 1));
        });
        if (allow_skip) {
            play = new QPushButton(tr("Play now"), this);
            play->setCursor(Qt::PointingHandCursor);
            play->setDefault(true);
            play->setStyleSheet(QStringLiteral(
                "QPushButton {color:#08142a;background:#69abff;border:2px solid transparent;"
                "border-radius:10px;font-size:15px;font-weight:600;padding:0;}"
                "QPushButton:hover {background:#93c4ff;} QPushButton:focus {border-color:white;}"
                "QPushButton:pressed {background:#5096ef;}"));
        }
    }

    static Panel* Find(QWidget* parent) {
        return parent ? static_cast<Panel*>(
                            parent->findChild<QWidget*>(QStringLiteral("HeadchiiLaunchPanel")))
                      : nullptr;
    }

    void SetGame(GameArt art) {
        game = std::move(art);
        setAccessibleName(game.title);
        update();
    }

    void Progress(Step next, size_t value, size_t total, const QString& eta) {
        step = next;
        current = value;
        maximum = total;
        estimate = eta;
        SyncTimer();
        update();
    }

    GameArt game;
    QPushButton* play = nullptr;

protected:
    void showEvent(QShowEvent*) override { SyncTimer(); }
    void hideEvent(QHideEvent*) override { pulse.stop(); }

    void resizeEvent(QResizeEvent*) override {
        const int margin = std::clamp(width() / 12, 18, 152);
        const int cover =
            width() >= 660 && height() >= 310 ? std::min({width() / 4, height() * 2 / 5, 324}) : 0;
        left = margin + (cover ? cover + std::clamp(width() / 24, 24, 68) : 0);
        available = std::max(1, width() - left - margin);
        // Reserve the button row in both phases so the title and track stay fixed.
        top = std::max(4, (height() - 326) / 2);
        art_box = QRect(margin, (height() - cover) / 2, cover, cover);
        track = QRect(left, top + 190, std::min(available, 494), 7);
        if (play)
            play->setGeometry(left, top + 246, std::min(available, 138), 40);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        Backdrop(p, rect(), game.hero, true);
        if (!art_box.isEmpty() && !game.cover.isNull()) {
            Cover(p, art_box, game.cover, 20);
            p.setPen(QPen(QColor(255, 255, 255, 48), 1));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(art_box.adjusted(0, 0, -1, -1), 20, 20);
        }
        const QColor soft(183, 200, 224);
        const QColor bright(244, 248, 255);
        auto line = [&](QRect box, const QString& text, const QFont& font, QColor color,
                        Qt::Alignment align = Qt::AlignLeft) {
            p.setPen(color);
            p.setFont(font);
            p.drawText(box, align | Qt::AlignVCenter,
                       p.fontMetrics().elidedText(text, Qt::ElideRight, box.width()));
        };
        line({left, top, available, 22}, QStringLiteral("HEADCHII"), Font(13, QFont::Bold),
             QColor(133, 191, 255));
        line({left, top + 23, available, 49}, game.title,
             Font(std::clamp(width() / 32, 23, 40), QFont::DemiBold), bright);
        const std::array labels{tr("Loading game"),
                                play ? tr("Preparing shaders") : tr("Loading shaders"),
                                tr("Launching")};
        for (int i = 0; i < 3; ++i) {
            const int y = top + 94 + i * 32;
            const QPoint center(left + 11, y);
            const bool active = i == static_cast<int>(step);
            const bool past = i < static_cast<int>(step);
            p.setPen(Qt::NoPen);
            p.setBrush(past ? Accent() : QColor(133, 161, 200, 58));
            p.drawEllipse(center, 10, 10);
            if (active) {
                p.setPen(QPen(Accent(), 2));
                p.setBrush(Qt::NoBrush);
                p.drawEllipse(center, 9, 9);
                p.setBrush(Accent());
                p.drawEllipse(center, 3, 3);
            } else if (past) {
                p.setPen(QPen(Ink(), 2, Qt::SolidLine, Qt::RoundCap));
                p.drawLine(center + QPoint(-4, 0), center + QPoint(-1, 3));
                p.drawLine(center + QPoint(-1, 3), center + QPoint(5, -3));
            }
            line({left + 32, y - 15, available - 32, 30}, labels[i],
                 Font(15, active ? QFont::DemiBold : QFont::Medium), active ? bright : soft);
        }
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(166, 194, 233, 54));
        p.drawRoundedRect(track, 3, 3);
        p.setBrush(Accent());
        if (step == Step::Launching || maximum) {
            const double fraction = step == Step::Launching
                                        ? 1.0
                                        : std::min(1.0, static_cast<double>(current) / maximum);
            const int length = qRound(track.width() * fraction);
            if (length)
                p.drawRoundedRect(QRect(track.topLeft(), QSize(length, track.height())), 3, 3);
            if (step == Step::Shaders && maximum) {
                const auto numbers = tr("%1%    %2 / %3")
                                         .arg(static_cast<int>(fraction * 100))
                                         .arg(locale().toString(static_cast<qulonglong>(current)))
                                         .arg(locale().toString(static_cast<qulonglong>(maximum)));
                const int split =
                    std::min(track.width(), QFontMetrics(Font(13)).horizontalAdvance(numbers) + 12);
                line({left, top + 201, split, 24}, numbers, Font(13), bright);
                line({left + split, top + 201, track.width() - split, 24}, estimate, Font(13), soft,
                     Qt::AlignRight);
            }
        } else {
            const int length = track.width() / 4;
            const int x = (track.width() - length) * std::abs(phase - 36) / 36;
            p.drawRoundedRect(QRect(track.topLeft() + QPoint(x, 0), QSize(length, track.height())),
                              3, 3);
            if (step == Step::Loading) // empty but for a long wait that has a name
                line({left, top + 201, available, 24}, estimate, Font(13), soft);
        }
        if (play)
            line({left, top + 293, available, 24},
                 tr("Play now to continue preparing shaders in the background."), Font(12), soft);
    }

private:
    void SyncTimer() {
        const bool moving = isVisible() && !maximum && step != Step::Launching;
        if (moving && !pulse.isActive())
            pulse.start();
        else if (!moving && pulse.isActive())
            pulse.stop();
    }
    QTimer pulse;
    Step step = Step::Loading;
    size_t current = 0, maximum = 0;
    QString estimate;
    int left = 0, top = 0, available = 0, phase = 0;
    QRect track, art_box;
};
} // namespace FritchiiUi::Launch
