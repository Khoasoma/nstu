#pragma once

#include "nstu/protocol_headers.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace nstu::client {

struct PrimaryMonitorRect {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
};

struct VirtualDesktopRect {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
};

struct NormalizedPoint {
    std::int32_t x = 0;
    std::int32_t y = 0;
};

[[nodiscard]] inline std::optional<NormalizedPoint>
map_primary_normalized_to_virtual_desktop(
    std::int32_t norm_x, std::int32_t norm_y,
    const PrimaryMonitorRect& primary, const VirtualDesktopRect& virt) noexcept {
    if (norm_x < 0 || norm_x > 65535 || norm_y < 0 || norm_y > 65535 ||
        primary.width <= 1 || primary.height <= 1 || virt.width <= 1 ||
        virt.height <= 1) {
        return std::nullopt;
    }

    const auto px = static_cast<std::int64_t>(primary.left) +
                    (static_cast<std::int64_t>(norm_x) *
                     (primary.width - 1)) /
                        65535;
    const auto py = static_cast<std::int64_t>(primary.top) +
                    (static_cast<std::int64_t>(norm_y) *
                     (primary.height - 1)) /
                        65535;
    const auto raw_vx =
        ((px - static_cast<std::int64_t>(virt.left)) * 65535) /
        (virt.width - 1);
    const auto raw_vy =
        ((py - static_cast<std::int64_t>(virt.top)) * 65535) /
        (virt.height - 1);
    const auto vx = std::clamp<std::int64_t>(raw_vx, 0, 65535);
    const auto vy = std::clamp<std::int64_t>(raw_vy, 0, 65535);
    return NormalizedPoint{static_cast<std::int32_t>(vx),
                           static_cast<std::int32_t>(vy)};
}

[[nodiscard]] inline bool is_extended_virtual_key(std::uint16_t vk) noexcept {
    switch (vk) {
    case 0xA5: // VK_RMENU
    case 0xA3: // VK_RCONTROL
    case 0x2D: // VK_INSERT
    case 0x2E: // VK_DELETE
    case 0x24: // VK_HOME
    case 0x23: // VK_END
    case 0x21: // VK_PRIOR
    case 0x22: // VK_NEXT
    case 0x25: // VK_LEFT
    case 0x26: // VK_UP
    case 0x27: // VK_RIGHT
    case 0x28: // VK_DOWN
    case 0x90: // VK_NUMLOCK
    case 0x03: // VK_CANCEL
    case 0x2C: // VK_SNAPSHOT
    case 0x6F: // VK_DIVIDE
    case 0x5B: // VK_LWIN
    case 0x5C: // VK_RWIN
    case 0x5D: // VK_APPS
        return true;
    default:
        return false;
    }
}

class HeldRemoteInputTracker {
public:
    void record_key_event(std::uint16_t vk, bool key_up) {
        const auto found = std::find(held_keys_.begin(), held_keys_.end(), vk);
        if (key_up) {
            if (found != held_keys_.end()) {
                held_keys_.erase(found);
            }
        } else if (found == held_keys_.end()) {
            held_keys_.push_back(vk);
        }
    }

    void record_mouse_flags(std::uint8_t wire_flags) noexcept {
        record_mouse_flags((wire_flags & (1u << 1)) != 0,
                           (wire_flags & (1u << 2)) != 0,
                           (wire_flags & (1u << 3)) != 0,
                           (wire_flags & (1u << 4)) != 0);
    }

    void record_mouse_flags(bool left_down, bool left_up, bool right_down,
                            bool right_up) noexcept {
        if (left_down) {
            left_button_down_ = true;
        }
        if (left_up) {
            left_button_down_ = false;
        }
        if (right_down) {
            right_button_down_ = true;
        }
        if (right_up) {
            right_button_down_ = false;
        }
    }

    struct ReleaseState {
        std::vector<std::uint16_t> keys;
        bool release_left = false;
        bool release_right = false;
    };

    [[nodiscard]] ReleaseState take_held_and_clear() noexcept {
        ReleaseState result;
        result.keys = std::move(held_keys_);
        result.release_left = left_button_down_;
        result.release_right = right_button_down_;
        held_keys_.clear();
        left_button_down_ = false;
        right_button_down_ = false;
        return result;
    }

private:
    std::vector<std::uint16_t> held_keys_;
    bool left_button_down_ = false;
    bool right_button_down_ = false;
};

class RemoteInputSessionGuard {
public:
    bool start(bool exam_blocked) noexcept {
        std::scoped_lock lock(mutex_);
        active_ = !exam_blocked;
        // The caller drains held inputs through stop() when admission is blocked.
        return active_;
    }

    template <typename ApplyFn>
    bool handle_input(const wire::RemoteInputPacket& packet, bool exam_blocked,
                      ApplyFn&& apply_fn) {
        // Serialize injection and tracking with stop so no held press escapes cleanup.
        std::scoped_lock lock(mutex_);
        if (exam_blocked || !active_ || !apply_fn(packet)) return false;
        if (packet.input_type == static_cast<std::uint8_t>(wire::RemoteInputType::keyboard)) {
            tracker_.record_key_event(packet.virtual_key,
                (packet.flags & static_cast<std::uint8_t>(wire::RemoteInputFlags::key_up)) != 0);
        } else if (packet.input_type == static_cast<std::uint8_t>(wire::RemoteInputType::mouse)) {
            tracker_.record_mouse_flags(
                (packet.flags & static_cast<std::uint8_t>(wire::RemoteInputFlags::mouse_left_down)) != 0,
                (packet.flags & static_cast<std::uint8_t>(wire::RemoteInputFlags::mouse_left_up)) != 0,
                (packet.flags & static_cast<std::uint8_t>(wire::RemoteInputFlags::mouse_right_down)) != 0,
                (packet.flags & static_cast<std::uint8_t>(wire::RemoteInputFlags::mouse_right_up)) != 0);
        }
        return true;
    }

    struct StopResult {
        bool was_active = false;
        HeldRemoteInputTracker::ReleaseState released;
    };

    StopResult stop() noexcept {
        std::scoped_lock lock(mutex_);
        const bool was_active = std::exchange(active_, false);
        return {was_active, tracker_.take_held_and_clear()};
    }

    [[nodiscard]] bool active() const noexcept {
        std::scoped_lock lock(mutex_);
        return active_;
    }

private:
    mutable std::mutex mutex_;
    bool active_ = false;
    HeldRemoteInputTracker tracker_;
};

[[nodiscard]] constexpr bool is_remote_blocked_by_exam(
    bool exam_arming_or_active, bool lockdown_armed) noexcept {
    return exam_arming_or_active || lockdown_armed;
}

} // namespace nstu::client
