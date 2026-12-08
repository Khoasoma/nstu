#pragma once

#include "focus_stream_observer.hpp"
#include "nstu/control_messages.hpp"
#include "nstu/screen_snapshot.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nstu::server_app {

struct DecodedSnapshot {
    std::uint64_t generation = 0;
    screen::BgraImage image;
    bool ok = false;
    std::string error;
};

class SnapshotDecodeCoordinator {
public:
    using Queue = ui::LatestGenerationDecodeQueue<
        std::shared_ptr<const std::vector<std::byte>>>;

    ~SnapshotDecodeCoordinator() { stop(); join(); }

    void start() {
        worker_ = std::thread([this] {
            while (auto job = queue_.pop_next()) {
                DecodedSnapshot decoded;
                decoded.generation = job->generation;
                decoded.ok = screen::decode_jpeg(
                    std::span<const std::byte>(job->payload->data(), job->payload->size()),
                    job->width, job->height, decoded.image, &decoded.error);
                std::scoped_lock lock(mutex_);
                const auto found = decoded_.find(job->client_id);
                if (found == decoded_.end() || decoded.generation >= found->second.generation)
                    decoded_.insert_or_assign(job->client_id, std::move(decoded));
            }
        });
    }

    bool submit_if_newer(Queue::Job job) {
        return queue_.submit_if_newer(std::move(job));
    }

    std::optional<DecodedSnapshot> take(std::uint64_t client_id, std::uint64_t generation) {
        std::scoped_lock lock(mutex_);
        const auto found = decoded_.find(client_id);
        if (found == decoded_.end() || found->second.generation != generation) return std::nullopt;
        auto result = std::move(found->second);
        decoded_.erase(found);
        return result;
    }

    std::optional<DecodedSnapshot> take_newer(std::uint64_t client_id,
                                              std::uint64_t after_generation) {
        std::scoped_lock lock(mutex_);
        const auto found = decoded_.find(client_id);
        if (found == decoded_.end()) return std::nullopt;
        std::optional<DecodedSnapshot> result;
        if (found->second.generation > after_generation)
            result = std::move(found->second);
        decoded_.erase(found);
        return result;
    }

    void clear() {
        std::scoped_lock lock(mutex_);
        decoded_.clear();
    }

    void stop() { queue_.stop(); }
    void join() { if (worker_.joinable()) worker_.join(); }

private:
    Queue queue_;
    std::mutex mutex_;
    std::unordered_map<std::uint64_t, DecodedSnapshot> decoded_;
    std::thread worker_;
};

struct BroadcastCaptureResult {
    bool ok = false;
    control::SnapshotFrame frame;
    std::string error;
};

class BroadcastCaptureWorker {
public:
    BroadcastCaptureWorker() : worker_([this] { run(); }) {}
    ~BroadcastCaptureWorker() { stop(); join(); }

    bool submit() {
        {
            std::scoped_lock lock(mutex_);
            if (busy_) return false;
            pending_ = true;
            busy_ = true;
        }
        cv_.notify_one();
        return true;
    }

    std::optional<BroadcastCaptureResult> take_result() {
        std::scoped_lock lock(mutex_);
        std::optional<BroadcastCaptureResult> completed;
        if (result_) {
            completed = std::move(result_);
            result_.reset();
            busy_ = false;
        }
        return completed;
    }

    void stop() {
        {
            std::scoped_lock lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_one();
    }
    void join() { if (worker_.joinable()) worker_.join(); }

private:
    void run() {
        for (;;) {
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return stopping_ || pending_; });
                if (stopping_) return;
                pending_ = false;
            }
            BroadcastCaptureResult result;
            screen::JpegImage jpeg;
            result.ok = screen::capture_primary_screen_jpeg(
                jpeg, 1280, 720, 72,
                control::kMaximumSnapshotTransportJpegBytes, &result.error);
            if (result.ok) {
                result.frame = {
                    .width = jpeg.width,
                    .height = jpeg.height,
                    .captured_at_unix_milliseconds = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count()),
                    .jpeg = std::move(jpeg.bytes),
                };
            }
            {
                std::scoped_lock lock(mutex_);
                if (stopping_) return;
                result_ = std::move(result);
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    bool pending_ = false;
    bool busy_ = false;
    bool stopping_ = false;
    std::optional<BroadcastCaptureResult> result_;
    std::thread worker_;
};

} // namespace nstu::server_app
