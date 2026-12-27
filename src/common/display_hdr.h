// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "common/common_types.h"
#include "common/settings_enums.h"

namespace Common {

/// What the host reports for the monitor showing a window.
struct DisplayHdrInfo {
    bool hdr_enabled{};      ///< The desktop runs the monitor in BT.2020 PQ (Windows HDR on).
    float max_luminance{};   ///< Peak luminance in nits from the monitor's EDID (0 if unknown).
    float sdr_white_level{}; ///< Nits the desktop shows SDR white at (0 if unknown).

    bool operator==(const DisplayHdrInfo&) const = default;
};

/// Queries the monitor that shows window (an HWND on Windows). Returns nullopt when the platform
/// has no such query or the window is on no known monitor.
std::optional<DisplayHdrInfo> QueryDisplayHdr(void* window);

/// Follows the HDR state of the monitor that shows a window. Win32 has no change notification for
/// it: Microsoft's guidance is to re-read DXGI_OUTPUT_DESC1 once IDXGIFactory1::IsCurrent turns
/// false, and to re-check when the window moves to another display. Windows HDR toggles and
/// output changes invalidate the factory; the SDR content brightness and a new HDR calibration
/// profile may not, so a background thread re-reads the whole state every 500 ms, each time through
/// a new DXGI factory. Readers only load the cached state.
class DisplayHdrMonitor {
public:
    DisplayHdrMonitor();
    ~DisplayHdrMonitor();

    DisplayHdrMonitor(const DisplayHdrMonitor&) = delete;
    DisplayHdrMonitor& operator=(const DisplayHdrMonitor&) = delete;

    /// The process-wide monitor, shared by the display service and the presenter.
    static DisplayHdrMonitor& Instance();

    /// Follows window from now on (an HWND on Windows); reads its state at once the first time.
    /// Does nothing on hosts without a query.
    void Watch(void* window);

    /// The last reading; nullopt before Watch, on hosts without a query, or off any monitor.
    [[nodiscard]] std::optional<DisplayHdrInfo> Current() const;

    /// Counts the changes of Current(), so callers can compare it each frame for free.
    [[nodiscard]] u64 Generation() const {
        return generation.load(std::memory_order_acquire);
    }

    /// Stores a reading; returns true, and bumps the generation, when it differs from the last.
    bool Update(const std::optional<DisplayHdrInfo>& info);

    /// Whether the host swapchain currently presents HDR (HDR10 or scRGB). Set by the presenter
    /// whenever it creates a swapchain; a change bumps the generation.
    void SetPresentingHdr(bool hdr);
    [[nodiscard]] bool PresentingHdr() const {
        return presenting_hdr.load(std::memory_order_acquire);
    }

    /// The first query supplies the initial mode. Once a session presents, only its
    /// queries (or another presentation) can change the recorded mode.
    void SetToldGuestHdr(std::optional<bool> hdr, const void* session = nullptr,
                         bool presenting = false);
    [[nodiscard]] std::optional<bool> ToldGuestHdr() const;

    /// The front selects a list whenever it starts or resumes. Only transitions need a
    /// packet on the scheduler owner, even if two channels run their lists out of order.
    bool SelectListHdr(std::optional<bool> hdr) {
        if (selected_hdr == hdr) {
            return false;
        }
        selected_hdr = hdr;
        return true;
    }

    void RecordListHdr(std::optional<bool> hdr) {
        recorded_hdr.store(!hdr ? GuestHdr::Unknown : *hdr ? GuestHdr::Hdr : GuestHdr::Sdr,
                           std::memory_order_release);
    }

    [[nodiscard]] std::optional<bool> RecordedHdr() const {
        const auto hdr = recorded_hdr.load(std::memory_order_acquire);
        if (hdr == GuestHdr::Unknown) {
            return std::nullopt;
        }
        return hdr == GuestHdr::Hdr;
    }

private:
    void Run(std::stop_token stop);

    mutable std::mutex mutex;
    std::optional<DisplayHdrInfo> current;
    std::atomic<u64> generation{};
    std::atomic<void*> window{};
    std::atomic<bool> presenting_hdr{};
    enum class GuestHdr : u8 { Unknown, Sdr, Hdr };
    std::mutex guest_hdr_mutex;
    const void* guest_hdr_owner{}; // Identity only, released when the session closes.
    std::atomic<GuestHdr> told_guest_hdr{GuestHdr::Unknown};
    std::optional<bool> selected_hdr; // GPU front only, cleared between guests
    std::atomic<GuestHdr> recorded_hdr{GuestHdr::Unknown};
    std::jthread thread;
};

/// Transfer ownership only when the swapchain accepts a frame. A delayed present
/// must not undo a newer reply. Changes apply to subsequent command list submissions.
class GuestHdrSession {
public:
    explicit GuestHdrSession(DisplayHdrMonitor& monitor_) : monitor{&monitor_} {}
    GuestHdrSession(const GuestHdrSession&) = delete;
    GuestHdrSession& operator=(const GuestHdrSession&) = delete;
    ~GuestHdrSession() {
        Close();
    }

    // VI2 can close while the presenter holds a temporary strong reference.
    void Close() {
        const std::scoped_lock lock{mutex};
        if (monitor) {
            monitor->SetToldGuestHdr(std::nullopt, this);
            monitor = nullptr;
        }
    }

    void ApplyAnswer(bool hdr) {
        const std::scoped_lock lock{mutex};
        if (monitor) {
            answer = hdr;
            monitor->SetToldGuestHdr(hdr, this);
        }
    }

    void Presented(bool layer_hdr) {
        const std::scoped_lock lock{mutex};
        if (monitor) {
            monitor->SetToldGuestHdr(answer.value_or(layer_hdr), this, true);
        }
    }

private:
    DisplayHdrMonitor* monitor;
    std::mutex mutex;
    std::optional<bool> answer;
};

/// A queued frame outlives its layer list and may outlive its VI2 session.
struct GuestHdrPresentation {
    std::weak_ptr<GuestHdrSession> session;
    bool layer_hdr{};

    void Complete(bool accepted) {
        const auto pending = std::move(session);
        if (accepted) {
            if (const auto owner = pending.lock()) {
                owner->Presented(layer_hdr);
            }
        }
    }
};

/// HDR output as reported to a guest that asks for the display's HDR status.
struct HdrOutput {
    bool enabled{};
    u16 peak_luminance{};  ///< nits
    u16 reference_white{}; ///< nits, at most peak_luminance
};

/// Combines the HDR settings with the display state. Off and On decide alone; Auto turns HDR on
/// only while the host reports the monitor in HDR. Luminance settings of 0 follow the monitor.
HdrOutput ResolveHdrOutput(const std::optional<DisplayHdrInfo>& display, Settings::HdrMode mode,
                           u16 peak_setting, u16 reference_white_setting);

/// What the guest is told: ResolveHdrOutput, but HDR only while the host swapchain really
/// presents HDR, so a game never renders PQ into an SDR swapchain.
HdrOutput ResolveGuestHdrOutput(const std::optional<DisplayHdrInfo>& display,
                                Settings::HdrMode mode, u16 peak_setting,
                                u16 reference_white_setting, bool presenting_hdr);

} // namespace Common
