#pragma once

#include "nstu/file_distribution.hpp"

#include <chrono>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace nstu::client {

// Never enter this gate from the SCM callback; it only signals the service loop.
class ExamArmLifecycleGate {
public:
    template<class Begin>
    [[nodiscard]] std::uint64_t begin_attempt(Begin begin) {
        std::scoped_lock lock(mutex_);
        attempt_ = begin();
        return *attempt_;
    }

    template<class Publish, class Rollback>
    bool complete(std::uint64_t token, Publish publish, Rollback rollback) {
        std::scoped_lock lock(mutex_);
        if (!attempt_ || *attempt_ != token) {
            rollback();
            return false;
        }
        publish();
        return true;
    }

    template<class Disarm>
    void teardown(Disarm disarm) {
        std::scoped_lock lock(mutex_);
        attempt_.reset();
        disarm();
    }

private:
    std::mutex mutex_;
    std::optional<std::uint64_t> attempt_;
};

template<class Enqueue>
void replay_desired_lock(std::recursive_mutex& mutex,
    const std::atomic_bool& desired, Enqueue enqueue) {
    std::scoped_lock lock(mutex);
    enqueue(desired.load());
}

inline constexpr auto kDefaultTeacherDisconnectLockGrace = std::chrono::seconds(90);

class DisconnectLockGraceTracker {
public:
    using Clock = std::chrono::steady_clock;

    void set_desired_locked(bool locked, Clock::time_point now = Clock::now()) noexcept {
        std::scoped_lock lock(mutex_);
        desired_locked_ = locked;
        if (!locked) {
            unlock_deadline_.reset();
        } else if (!server_online_ && !unlock_deadline_) {
            unlock_deadline_ = now + kDefaultTeacherDisconnectLockGrace;
        }
    }

    void on_server_online(Clock::time_point = Clock::now()) noexcept {
        std::scoped_lock lock(mutex_);
        server_online_ = true;
        unlock_deadline_.reset();
    }

    void on_server_disconnected(Clock::time_point now = Clock::now(),
        Clock::duration grace = kDefaultTeacherDisconnectLockGrace) noexcept {
        std::scoped_lock lock(mutex_);
        server_online_ = false;
        if (desired_locked_ && !unlock_deadline_) {
            unlock_deadline_ = now + grace;
        }
    }

    [[nodiscard]] bool poll_grace_expired(Clock::time_point now = Clock::now()) noexcept {
        std::scoped_lock lock(mutex_);
        if (desired_locked_ && !server_online_ && unlock_deadline_ && now >= *unlock_deadline_) {
            desired_locked_ = false;
            unlock_deadline_.reset();
            return true;
        }
        return false;
    }

    [[nodiscard]] bool desired_locked() const noexcept {
        std::scoped_lock lock(mutex_);
        return desired_locked_;
    }

private:
    mutable std::mutex mutex_;
    bool desired_locked_ = false;
    bool server_online_ = false;
    std::optional<Clock::time_point> unlock_deadline_;
};

[[nodiscard]] constexpr bool compute_observed_lock_state(
    bool agent_connected, bool agent_reported_locked) noexcept {
    return agent_connected && agent_reported_locked;
}

[[nodiscard]] bool has_reparse_point_in_chain(
    const std::filesystem::path& base_anchor,
    const std::filesystem::path& target_dir, std::string* error = nullptr);

// An untrusted owner can restore WRITE_DAC even after a protected DACL is installed.
[[nodiscard]] bool has_trusted_directory_owner(
    const std::filesystem::path& directory, std::string* error = nullptr);

[[nodiscard]] bool ensure_protected_handout_directory(
    const std::filesystem::path& public_base,
    std::filesystem::path& out_received_dir, std::string* error = nullptr);

[[nodiscard]] bool publish_staged_handout_file(
    const std::filesystem::path& staged_part_path,
    const std::filesystem::path& public_base, std::string_view safe_filename,
    std::filesystem::path* published_path = nullptr, std::string* error = nullptr);

} // namespace nstu::client
