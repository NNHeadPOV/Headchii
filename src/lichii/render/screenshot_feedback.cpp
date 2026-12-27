// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/render/screenshot.h"

#include <cmath>
#include <memory>
#include <numbers>
#include <vector>
#include <QApplication>
#include <QPropertyAnimation>
#include <QThreadPool>
#include <QTimer>
#include <QWidget>
#include <SDL3/SDL.h>

#include "audio_core/sink/sdl3_sink.h"
#include "common/logging.h"
#include "common/settings.h"
#include "lichii/spotlight/big_picture.h"

namespace Screenshot {
namespace {

constexpr int SampleRate = 48000;

/// A camera shutter: two short clicks, the mirror going up and coming back down, each a burst of
/// noise over a low thump. Generated, so no sound file is shipped.
std::vector<float> MakeShutterSound() {
    std::vector<float> samples(SampleRate * 12 / 100);
    u32 seed = 0x2468ACE1;
    const auto click = [&](float start, float strength) {
        const auto first = static_cast<size_t>(start * SampleRate);
        for (size_t i = first; i < samples.size(); ++i) {
            const float t = static_cast<float>(i - first) / SampleRate;
            seed = seed * 1664525 + 1013904223;
            const float noise = static_cast<float>(seed >> 8) / static_cast<float>(1 << 23) - 1.0f;
            const float thump = std::sin(2.0f * std::numbers::pi_v<float> * 180.0f * t);
            samples[i] +=
                strength * (noise * std::exp(-t / 0.006f) + 0.5f * thump * std::exp(-t / 0.015f));
        }
    };
    click(0.0f, 1.0f);
    click(0.055f, 0.6f);
    for (float& sample : samples) {
        sample *= 0.35f;
    }
    return samples;
}

} // Anonymous namespace

void PlayShutter() {
    const float gain = Settings::Volume();
    if (gain <= 0.0f) {
        return;
    }

    const auto device = Settings::values.audio_output_device_id.GetValue();
    QThreadPool::globalInstance()->start([gain, device] {
        const auto playback = AudioCore::Sink::GetSDLPlaybackDevice(device);
        if (!playback) {
            return;
        }
        const SDL_AudioSpec spec{SDL_AUDIO_F32, 1, SampleRate};
        std::shared_ptr<SDL_AudioStream> stream{
            SDL_OpenAudioDeviceStream(playback, &spec, nullptr, nullptr), SDL_DestroyAudioStream};
        static const auto samples = MakeShutterSound();
        if (!stream || !SDL_SetAudioStreamGain(stream.get(), gain) ||
            !SDL_PutAudioStreamData(stream.get(), samples.data(),
                                    static_cast<int>(samples.size() * sizeof(float))) ||
            !SDL_FlushAudioStream(stream.get()) || !SDL_ResumeAudioStreamDevice(stream.get())) {
            LOG_WARNING(Frontend, "Screenshot sound: {}", SDL_GetError());
            return;
        }
        QTimer::singleShot(1000, qApp, [stream = std::move(stream)]() mutable { stream.reset(); });
    });
}

void Flash(QWidget* area) {
    const auto type = Spotlight::IsBigPictureActive() ? Qt::ToolTip : Qt::Tool;
    auto* flash = new QWidget(area->window(),
                              type | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint |
                                  Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput);
    flash->setAttribute(Qt::WA_TransparentForMouseEvents);
    flash->setAttribute(Qt::WA_ShowWithoutActivating);
    flash->setStyleSheet(QStringLiteral("background-color: white;"));
    flash->setGeometry(QRect{area->mapToGlobal(QPoint{}), area->size()});
    auto* fade = new QPropertyAnimation(flash, "windowOpacity", flash);
    fade->setDuration(250);
    fade->setStartValue(0.7);
    fade->setEndValue(0.0);
    fade->setEasingCurve(QEasingCurve::OutQuad);
    QObject::connect(fade, &QPropertyAnimation::finished, flash, &QWidget::deleteLater);
    fade->start();
    flash->show();
}

} // namespace Screenshot
