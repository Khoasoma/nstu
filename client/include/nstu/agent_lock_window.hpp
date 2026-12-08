#pragma once

#include "nstu/agent_protocol.hpp"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>

namespace nstu::client {

// Process-private command handoff queue for lock/unlock overlay transitions so
// external same-desktop WM_APP+2 messages cannot forge an unlock by setting
// wParam alone.
class LockOverlayQueue final {
public:
    static constexpr std::size_t kMaxPendingCommands = 16;

    void enqueue(AgentMessageType type) {
        if (type != AgentMessageType::lock &&
            type != AgentMessageType::unlock) {
            return;
        }
        std::scoped_lock lock(mutex_);
        if (pending_.size() >= kMaxPendingCommands) {
            pending_.pop_front();
        }
        pending_.push_back(type);
    }

    [[nodiscard]] std::optional<AgentMessageType> pop() {
        std::scoped_lock lock(mutex_);
        if (pending_.empty()) {
            return std::nullopt;
        }
        const auto next = pending_.front();
        pending_.pop_front();
        return next;
    }

private:
    std::mutex mutex_;
    std::deque<AgentMessageType> pending_;
};

// Suppresses SC_CLOSE on the classroom lock overlay while locked or while the
// managed exam kiosk is engaged; returns true when the caller should return 0
// instead of forwarding WM_SYSCOMMAND to DefWindowProcW.
[[nodiscard]] inline bool handle_lock_window_syscommand(
    HWND window, WPARAM wparam, bool locked, bool exam_engaged) noexcept {
    if ((wparam & 0xfff0u) != SC_CLOSE) {
        return false;
    }
    if (!locked && !exam_engaged) {
        return false;
    }
    if (window != nullptr && locked && !exam_engaged) {
        ShowWindow(window, SW_SHOW);
    }
    return true;
}

// Handles WM_CLOSE on the classroom lock overlay: never hides the window while
// locked or while an exam is engaged, while preserving hide-on-close when idle.
[[nodiscard]] inline bool handle_lock_window_close(
    HWND window, bool locked, bool exam_engaged) noexcept {
    if (locked || exam_engaged) {
        if (window != nullptr && locked && !exam_engaged) {
            ShowWindow(window, SW_SHOW);
        }
        return true;
    }
    if (window != nullptr) {
        ShowWindow(window, SW_HIDE);
    }
    return true;
}

// Applies an in-process queued lock/unlock command to the lock overlay window
// unless an active exam host owns the desktop foreground.
[[nodiscard]] inline bool apply_lock_window_command(
    HWND window, AgentMessageType type, std::atomic_bool& locked,
    bool exam_engaged) noexcept {
    if (type != AgentMessageType::lock && type != AgentMessageType::unlock) {
        return false;
    }
    if (exam_engaged) {
        return false;
    }
    if (type == AgentMessageType::lock) {
        locked.store(true);
        if (window != nullptr) {
            ShowWindow(window, SW_SHOW);
        }
        return true;
    }
    locked.store(false);
    if (window != nullptr) {
        ShowWindow(window, SW_HIDE);
    }
    return true;
}

struct LockOverlayDispatchResult {
    bool handled = false;
    LRESULT lresult = 0;
    bool restore_order = false;
    bool enforce_exam_foreground = false;
};

// Shared lock-overlay message policy invoked by both the shipped agent window
// procedure and regression tests.
[[nodiscard]] inline LockOverlayDispatchResult dispatch_lock_overlay_message(
    HWND window, UINT message, WPARAM wparam, LPARAM lparam,
    UINT command_message, std::atomic_bool& locked, LockOverlayQueue& queue,
    bool exam_engaged) {
    LockOverlayDispatchResult result{};
    if (message == WM_SYSCOMMAND) {
        if (handle_lock_window_syscommand(window, wparam, locked.load(),
                                          exam_engaged)) {
            result.handled = true;
            result.lresult = 0;
            result.restore_order = (locked.load() && !exam_engaged);
        }
        return result;
    }
    if (message == WM_CLOSE) {
        (void)handle_lock_window_close(window, locked.load(), exam_engaged);
        result.handled = true;
        result.lresult = 0;
        result.restore_order = (locked.load() && !exam_engaged);
        return result;
    }
    if (message == WM_WINDOWPOSCHANGING) {
        if ((locked.load() || exam_engaged) && lparam != 0) {
            auto* pos = reinterpret_cast<WINDOWPOS*>(lparam);
            if ((pos->flags & SWP_HIDEWINDOW) != 0) {
                pos->flags &= ~static_cast<UINT>(SWP_HIDEWINDOW);
                if (locked.load() && !exam_engaged) {
                    pos->flags |= SWP_SHOWWINDOW;
                }
            }
        }
        return result;
    }
    if (message == WM_WINDOWPOSCHANGED) {
        if (locked.load() && !exam_engaged && lparam != 0) {
            const auto* pos = reinterpret_cast<const WINDOWPOS*>(lparam);
            if ((pos->flags & SWP_HIDEWINDOW) != 0 &&
                window != nullptr && !IsWindowVisible(window)) {
                ShowWindow(window, SW_SHOW);
                result.restore_order = true;
            }
        }
        return result;
    }
    if (message == command_message) {
        const auto raw_type = static_cast<AgentMessageType>(wparam);
        if (raw_type != AgentMessageType::lock &&
            raw_type != AgentMessageType::unlock) {
            return result;
        }
        result.handled = true;
        result.lresult = 0;
        while (const auto queued = queue.pop()) {
            if (!apply_lock_window_command(window, *queued, locked,
                                           exam_engaged)) {
                if (exam_engaged) {
                    result.enforce_exam_foreground = true;
                }
            } else {
                result.restore_order = true;
            }
        }
        return result;
    }
    return result;
}

} // namespace nstu::client
