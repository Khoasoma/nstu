#pragma once

#include "nstu/protocol_headers.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace nstu::server {

class RemoteInputTracker {
public:
    void record_key_down(std::uint16_t vk) {
        if (std::find(held_keys_.begin(), held_keys_.end(), vk) ==
            held_keys_.end()) {
            held_keys_.push_back(vk);
        }
    }

    void record_key_up(std::uint16_t vk) {
        std::erase(held_keys_, vk);
    }

    void record_mouse_move(std::int32_t norm_x, std::int32_t norm_y) {
        last_x_ = norm_x;
        last_y_ = norm_y;
    }

    void record_left_down() { left_down_ = true; }
    void record_left_up() { left_down_ = false; }
    void record_right_down() { right_down_ = true; }
    void record_right_up() { right_down_ = false; }

    [[nodiscard]] bool any_mouse_down() const noexcept {
        return left_down_ || right_down_;
    }

    [[nodiscard]] std::vector<nstu::wire::RemoteInputPacket>
    flush_releases() noexcept {
        std::vector<nstu::wire::RemoteInputPacket> releases;
        for (const auto vk : held_keys_) {
            nstu::wire::RemoteInputPacket packet{};
            packet.input_type = static_cast<std::uint8_t>(
                nstu::wire::RemoteInputType::keyboard);
            packet.flags = static_cast<std::uint8_t>(
                nstu::wire::RemoteInputFlags::key_up);
            packet.virtual_key = vk;
            releases.push_back(packet);
        }
        nstu::wire::RemoteInputPacket packet{};
        packet.input_type =
            static_cast<std::uint8_t>(nstu::wire::RemoteInputType::mouse);
        packet.flags =
            static_cast<std::uint8_t>(nstu::wire::RemoteInputFlags::mouse_absolute) |
            static_cast<std::uint8_t>(nstu::wire::RemoteInputFlags::mouse_normalized);
        packet.x = last_x_;
        packet.y = last_y_;
        if (left_down_) {
            packet.flags |= static_cast<std::uint8_t>(
                nstu::wire::RemoteInputFlags::mouse_left_up);
            releases.push_back(packet);
        }
        if (right_down_) {
            packet.flags =
                static_cast<std::uint8_t>(nstu::wire::RemoteInputFlags::mouse_absolute) |
                static_cast<std::uint8_t>(nstu::wire::RemoteInputFlags::mouse_normalized) |
                static_cast<std::uint8_t>(nstu::wire::RemoteInputFlags::mouse_right_up);
            releases.push_back(packet);
        }
        held_keys_.clear();
        left_down_ = false;
        right_down_ = false;
        return releases;
    }

private:
    std::vector<std::uint16_t> held_keys_;
    bool left_down_ = false;
    bool right_down_ = false;
    std::int32_t last_x_ = 32767;
    std::int32_t last_y_ = 32767;
};

} // namespace nstu::server
