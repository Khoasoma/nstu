#include "nstu/client_control.hpp"
#include "nstu/control_plane.hpp"
#include "nstu/multicast.hpp"
#include "nstu/remote_input_guard.hpp"
#include "nstu/remote_input_tracker.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Command = nstu::protocol::CommandType;
using Packet = nstu::wire::RemoteInputPacket;
using Flags = nstu::wire::RemoteInputFlags;
using Release = nstu::client::HeldRemoteInputTracker::ReleaseState;

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

template <typename Predicate>
void wait_until(Predicate predicate, std::string_view message,
                std::chrono::milliseconds budget = 3s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    do {
        if (predicate()) {
            return;
        }
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    require(predicate(), message);
}

std::vector<std::byte> text_bytes(std::string_view text) {
    const auto* begin = reinterpret_cast<const std::byte*>(text.data());
    return {begin, begin + text.size()};
}

bool has_flag(const Packet& packet, Flags flag) {
    return (packet.flags & static_cast<std::uint8_t>(flag)) != 0;
}

bool empty_release(const Release& release) {
    return release.keys.empty() && !release.release_left && !release.release_right;
}

void require_held_release(const Release& release) {
    require(release.keys == std::vector<std::uint16_t>{0x41} &&
                release.release_left && !release.release_right,
            "fail-open must release exactly the held key and left button");
}

void test_remote_session_records_only_applied_inputs() {
    nstu::client::RemoteInputSessionGuard remote;
    Packet key{};
    key.input_type = static_cast<std::uint8_t>(nstu::wire::RemoteInputType::keyboard);
    key.virtual_key = 0x41;
    Packet mouse{};
    mouse.input_type = static_cast<std::uint8_t>(nstu::wire::RemoteInputType::mouse);
    mouse.flags = static_cast<std::uint8_t>(Flags::mouse_left_down);
    std::size_t calls = 0;
    const auto apply = [&](const Packet&) { ++calls; return true; };
    require(!remote.handle_input(key, false, apply) && calls == 0,
            "inactive session must not apply input");
    require(!remote.start(true) && !remote.active(), "exam must reject session start");
    require(remote.start(false) && remote.active(), "remote session must start outside exam");
    require(!remote.handle_input(key, false, [](const Packet&) { return false; }) &&
                !remote.handle_input(mouse, false, [](const Packet&) { return false; }),
            "failed injection must be reported");
    auto stopped = remote.stop();
    require(stopped.was_active && empty_release(stopped.released) && !remote.active(),
            "failed injection must not create held inputs");
    require(remote.start(false) && remote.handle_input(key, false, apply) &&
                remote.handle_input(mouse, false, apply), "apply held key and mouse");
    key.flags = static_cast<std::uint8_t>(Flags::key_up);
    require(!remote.handle_input(key, false, [](const Packet&) { return false; }),
            "failed key-up must leave the pressed key tracked");
    require(!remote.handle_input(mouse, true, apply) && calls == 2,
            "active-exam guard must reject input before injection");
    stopped = remote.stop();
    require(stopped.was_active, "exam stop must report the previously active session");
    require_held_release(stopped.released);
    stopped = remote.stop();
    require(!stopped.was_active && empty_release(stopped.released),
            "repeated stop must not release inputs twice");
    key.flags = 0;
    require(remote.start(false) && remote.handle_input(key, false, apply),
            "restart must accept input");
    require(!remote.start(true) && !remote.active(), "blocked restart must revoke admission");
    require(remote.stop().released.keys == std::vector<std::uint16_t>{key.virtual_key},
            "blocked restart must retain held inputs for fail-open cleanup");
}

struct TemporaryDirectory {
    const std::filesystem::path path = std::filesystem::current_path() /
        ("nstu-classroom-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    TemporaryDirectory() {
        require(std::filesystem::create_directory(path), "create isolated directory");
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

struct WakeEvent {
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    WakeEvent() { require(handle != nullptr, "create outbound wake event"); }
    ~WakeEvent() { CloseHandle(handle); }
};

struct ClientThread {
    HANDLE wake;
    std::stop_source stop;
    std::thread thread;

    explicit ClientThread(HANDLE event) : wake(event) {}
    ~ClientThread() { stop_and_join(); }

    void stop_and_join() {
        stop.request_stop();
        SetEvent(wake);
        if (thread.joinable()) {
            thread.join();
        }
    }
};

struct Classroom {
    TemporaryDirectory temporary;
    nstu::security::KeyStore keys;
    nstu::server::ClientRegistry registry;
    nstu::server::ServerControlPlane server{registry, keys};
    nstu::client::ClientRuntimeConfig config;
    WakeEvent wake;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<nstu::client::ClientOutboundCommand> outbound;
    std::vector<nstu::control::AuthenticatedCommand> received;
    std::vector<Packet> applied_inputs;
    std::vector<Release> releases;
    nstu::client::RemoteInputSessionGuard remote;
    std::optional<nstu::exam::ExamStartRequest> student_exam;
    std::size_t idle_generation = 0;
    std::size_t connections = 0;
    std::size_t blocked_inputs = 0;
    bool locked = false;
    bool finished = false;
    bool succeeded = false;
    std::string client_error;
    std::exception_ptr client_exception;
    std::uint64_t id = 0;
    ClientThread client{wake.handle};

    Classroom() {
        config.server_address = "127.0.0.1";
        config.client_id.fill(std::byte{0x42});
        config.key_id = 12;
        config.pre_shared_key.assign(nstu::security::kMinimumProtocolKeyBytes,
                                     std::byte{0x63});
        std::string error;
        require(keys.enroll(config.client_id, config.key_id,
                            config.pre_shared_key, &error), "enroll test identity: " + error);
        nstu::server::ServerControlPlaneConfig settings;
        settings.port = 0;
        settings.maximum_clients = 1;
        // The public control-plane API has no listener bind-address option.
        const bool started = server.start(std::move(settings), &error);
        require(started, "start server: " + error);
        config.server_port = server.local_port();
        require(config.server_port != 0, "server must select an ephemeral port");

        client.thread = std::thread([this] {
            try {
                nstu::client::ClientConnectionOptions options;
                options.enable_authenticated_discovery = false;
                options.outbound_wake_event = wake.handle;
                succeeded = nstu::client::run_client_control_session(
                    config, client.stop.get_token(),
                    [this] {
                        std::scoped_lock lock(mutex);
                        nstu::control::ClientStatusReport status;
                        status.hostname = "CLASSROOM-PC-01";
                        status.session_id = 7;
                        status.latency_ms = 11;
                        status.locked = locked;
                        return status;
                    },
                    [this](const nstu::control::AuthenticatedCommand& command) {
                        std::scoped_lock lock(mutex);
                        handle_command(command);
                        received.push_back(command);
                        changed.notify_all();
                    },
                    [this]() -> std::optional<nstu::client::ClientOutboundCommand> {
                        std::scoped_lock lock(mutex);
                        if (outbound.empty()) {
                            ++idle_generation;
                            changed.notify_all();
                            return std::nullopt;
                        }
                        auto next = std::move(outbound.front());
                        outbound.pop_front();
                        return next;
                    }, &client_error,
                    [this](const nstu::discovery::ServerEndpoint& endpoint) {
                        require(endpoint.address == "127.0.0.1" &&
                                    endpoint.port == config.server_port,
                                "authenticated endpoint must be loopback");
                        std::scoped_lock lock(mutex);
                        ++connections;
                    }, options);
            } catch (...) {
                client_exception = std::current_exception();
            }
            std::scoped_lock lock(mutex);
            releases.push_back(remote.stop().released);
            finished = true;
            changed.notify_all();
        });
        wait_until([this] {
            const auto peers = registry.snapshot();
            if (peers.size() != 1 || peers[0].hostname != "CLASSROOM-PC-01" ||
                peers[0].status != nstu::server::ClientStatus::online) {
                return false;
            }
            id = peers[0].id;
            return true;
        }, "student did not authenticate and report online");
    }

    ~Classroom() {
        client.stop_and_join();
        server.stop();
        nstu::client::clear_client_runtime_config(config);
    }

    void handle_command(const nstu::control::AuthenticatedCommand& command) {
        const auto type = command.envelope.type;
        if (type == Command::lock || type == Command::unlock) {
            locked = type == Command::lock;
        } else if (type == Command::exam_start) {
            student_exam = nstu::exam::decode_exam_start_request(command.payload);
            require(student_exam.has_value(), "decode student exam start");
        } else if (type == Command::exam_stop) {
            student_exam.reset();
        } else if (type == Command::remote_start || type == Command::remote_input) {
            const bool exam_blocked =
                nstu::client::is_remote_blocked_by_exam(student_exam.has_value(), false);
            if (type == Command::remote_start) {
                (void)remote.start(exam_blocked);
            } else {
                require((exam_blocked || remote.active()) && command.payload.size() == sizeof(Packet),
                    "remote input requires a started session and a complete packet");
                Packet packet{};
                std::memcpy(&packet, command.payload.data(), sizeof(packet));
                (void)remote.handle_input(packet, exam_blocked, [this](const Packet& input) {
                    applied_inputs.push_back(input);
                    return true;
                });
            }
            if (exam_blocked) {
                ++blocked_inputs;
                const auto stopped = remote.stop();
                if (stopped.was_active || !empty_release(stopped.released))
                    releases.push_back(stopped.released);
            }
        } else if (type == Command::remote_end) {
            releases.push_back(remote.stop().released);
        }
    }

    template <typename Predicate>
    void wait_client(Predicate predicate, std::string_view message,
                     std::chrono::milliseconds budget = 3s) {
        std::unique_lock lock(mutex);
        const bool ready = changed.wait_for(lock, budget, [&] {
            return predicate() || finished;
        });
        if (finished && client_exception) {
            std::rethrow_exception(client_exception);
        }
        require(ready && predicate(), std::string(message) +
                    (finished ? ": " + client_error : std::string{}));
    }

    std::size_t command_count(Command type) const {
        return static_cast<std::size_t>(std::count_if(received.begin(), received.end(),
            [type](const auto& command) { return command.envelope.type == type; }));
    }

    void queue(Command type, std::vector<std::byte> payload) {
        {
            std::scoped_lock lock(mutex);
            outbound.push_back({type, std::move(payload)});
        }
        require(SetEvent(wake.handle) != FALSE, "signal outbound work");
    }

    void require_same_connection() {
        std::scoped_lock lock(mutex);
        require(connections == 1 && !finished && server.authenticated_client_count() == 1,
                "workflow must retain the original authenticated session");
    }
};

void test_authenticated_session_and_outbound_wakeup(Classroom& room) {
    std::string error;
    require(room.server.is_client_aead(room.id), "session must negotiate AEAD");
    require(!room.server.pairing_window_open(), "pre-enrolled test must not open pairing");
    const auto peers = room.registry.snapshot();
    require(peers[0].latency_ms == 11 && peers[0].address == "127.0.0.1",
            "hello must preserve the status report and loopback peer");
    for (const bool locked : {true, false}) {
        const auto started = std::chrono::steady_clock::now();
        require(room.server.set_locked(room.id, locked, &error), "send lock state: " + error);
        room.wait_client([&] {
            return room.command_count(locked ? Command::lock : Command::unlock) == 1 &&
                   room.locked == locked;
        }, "teacher lock/unlock exceeded 150 ms", 150ms);
        require(std::chrono::steady_clock::now() - started < 150ms,
                "teacher lock/unlock latency budget");
        require(room.server.send_command(room.id, Command::status_request, {}, &error),
                "request applied lock status: " + error);
        wait_until([&] {
            return room.registry.snapshot()[0].status ==
                (locked ? nstu::server::ClientStatus::locked : nstu::server::ClientStatus::online);
        }, "student did not report applied lock state");
    }

    std::size_t generation = 0;
    {
        std::scoped_lock lock(room.mutex);
        generation = room.idle_generation;
    }
    room.wait_client([&] { return room.idle_generation > generation; },
                     "client did not enter its idle outbound wait");
    const auto started = std::chrono::steady_clock::now();
    room.queue(Command::client_chat, text_bytes("outbound wake marker"));
    wait_until([&] { return room.server.chat_history(room.id).size() == 1; },
               "outbound wake exceeded 150 ms", 150ms);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    require(elapsed < 150ms, "outbound wake latency budget");
    // An ignored wake event can pass with the current 100 ms fallback poll.
    require(WaitForSingleObject(room.wake.handle, 0) == WAIT_TIMEOUT,
            "wakeable wait must consume the auto-reset notification");
    room.require_same_connection();
    std::cout << "authenticated session, status, lock/unlock and outbound wake: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
              << " ms (<150 ms)\n";
}

void test_snapshot_budget_and_nonfatal_drop(Classroom& room) {
    nstu::control::SnapshotFrame frame;
    frame.width = 1280;
    frame.height = 720;
    frame.captured_at_unix_milliseconds = 42;
    frame.jpeg.assign(nstu::control::kMaximumSnapshotTransportJpegBytes, std::byte{0x5a});
    frame.jpeg[0] = std::byte{0xff};
    frame.jpeg[1] = std::byte{0xd8};
    frame.jpeg[frame.jpeg.size() - 2] = std::byte{0xff};
    frame.jpeg.back() = std::byte{0xd9};
    const auto payload = nstu::control::encode_snapshot_frame(frame);
    require(!payload.empty(), "encode maximum transport snapshot");
    nstu::security::Sha256Digest session_key{};
    session_key.fill(std::byte{0x34});
    const auto keys = nstu::control::derive_aead_session_keys(session_key);
    require(keys.has_value(), "derive snapshot wire keys");
    nstu::protocol::CommandEnvelope envelope{};
    envelope.version = nstu::protocol::kCommandVersion;
    envelope.type = Command::snapshot_frame;
    envelope.payload_bytes = static_cast<std::uint32_t>(payload.size());
    envelope.request_id = 1;
    const auto wire = nstu::control::encode_authenticated_command_aead(
        keys->client_to_server_key, keys->client_to_server_iv, envelope, 0, payload);
    nstu::protocol::TcpFrameParser parser;
    std::vector<nstu::protocol::TcpFrame> frames;
    require(!wire.empty() && parser.feed(wire, frames) && frames.size() == 1,
            "parse serialized authenticated snapshot");
    require(frames[0].payload.size() == nstu::protocol::kMaxCommandPayload,
            "snapshot must fit exactly the 65,536-byte authenticated wire budget");
    room.queue(Command::snapshot_frame, payload);
    wait_until([&] { return room.registry.snapshot()[0].snapshot_generation == 1; },
               "maximum snapshot did not arrive");
    const auto stored = room.registry.snapshot()[0];
    require(stored.snapshot_jpeg && *stored.snapshot_jpeg == frame.jpeg &&
                stored.snapshot_width == frame.width && stored.snapshot_height == frame.height &&
                stored.snapshot_captured_at_unix_milliseconds == frame.captured_at_unix_milliseconds,
            "stored snapshot must preserve dimensions, timestamp and JPEG bytes");

    frame.jpeg.push_back(std::byte{0x5a});
    require(nstu::control::encode_snapshot_frame(frame).empty(),
            "snapshot codec must reject one byte beyond transport capacity");
    // Simulate an older producer bypassing the codec at the outbound boundary.
    auto oversized = payload;
    oversized.push_back(std::byte{0x5a});
    require(oversized.size() + nstu::control::kAuthenticatedCommandOverheadBytes >
                nstu::protocol::kMaxCommandPayload, "oversized fixture must exceed wire budget");
    const auto before = room.server.chat_history(room.id).size();
    room.queue(Command::snapshot_frame, std::move(oversized));
    room.queue(Command::client_chat, text_bytes("same-channel after oversized snapshot"));
    wait_until([&] { return room.server.chat_history(room.id).size() == before + 1; },
               "oversized snapshot disconnected the control channel");
    require(room.registry.snapshot()[0].snapshot_generation == 1,
            "dropped snapshot must not replace the last valid image");
    frame.jpeg = {std::byte{0xff}, std::byte{0xd8}, std::byte{0xff}, std::byte{0xd9}};
    frame.captured_at_unix_milliseconds = 43;
    room.queue(Command::snapshot_frame, nstu::control::encode_snapshot_frame(frame));
    wait_until([&] { return room.registry.snapshot()[0].snapshot_generation == 2; },
               "small snapshot after drop did not arrive");
    require(*room.registry.snapshot()[0].snapshot_jpeg == frame.jpeg,
            "latest snapshot must replace the earlier image");
    room.require_same_connection();
    std::cout << "snapshot: exact 65,536-byte wire budget, nonfatal oversize drop, latest image\n";
}

void test_vietnamese_chat_and_malformed_utf8(Classroom& room) {
    const std::string teacher =
        "Th\xc3\xb4ng b\xc3\xa1o ki\xe1\xbb\x83m tra Ph\xc3\xb2ng m\xc3\xa1y 01 - Xin ch\xc3\xa0o!";
    const std::string student = "Em \xc4\x91\xc3\xa3 s\xe1\xba\xb5n s\xc3\xa0ng, th\xe1\xba\xa7y \xc6\xa1i!";
    const auto before = room.server.chat_history(room.id);
    std::string error;
    require(room.server.send_chat(room.id, teacher, &error), "send Vietnamese chat: " + error);
    room.wait_client([&] { return room.command_count(Command::chat) == 1; },
                     "student did not receive Vietnamese chat");
    {
        std::scoped_lock lock(room.mutex);
        const auto found = std::find_if(room.received.begin(), room.received.end(),
            [](const auto& command) { return command.envelope.type == Command::chat; });
        require(found != room.received.end() && found->payload == text_bytes(teacher),
                "teacher Vietnamese UTF-8 bytes changed");
    }
    room.queue(Command::client_chat, text_bytes(student));
    wait_until([&] { return room.server.chat_history(room.id).size() == before.size() + 2; },
               "teacher did not receive Vietnamese reply");
    const auto valid = room.server.chat_history(room.id);
    require(valid[before.size()].from_teacher && valid[before.size()].text == teacher &&
                !valid.back().from_teacher && valid.back().text == student,
            "chat transcript must preserve both UTF-8 directions");
    const std::vector<std::string> malformed{
        "\xc3\x28", "\xc0\xaf", "\xed\xa0\x80", "\xe1\xbb", "\xf4\x90\x80\x80"};
    for (const auto& text : malformed) {
        error.clear();
        require(!room.server.send_chat(room.id, text, &error) && !error.empty(),
                "teacher malformed UTF-8 must be rejected with an error");
        room.queue(Command::client_chat, text_bytes(text));
    }
    room.queue(Command::client_chat, text_bytes(student));
    wait_until([&] { return room.server.chat_history(room.id).size() >= valid.size() + 1; },
               "valid chat after malformed UTF-8 did not arrive");
    const auto after = room.server.chat_history(room.id);
    require(after.size() == valid.size() + 1 && after.back().text == student &&
                !after.back().from_teacher, "malformed chat must not enter history");
    for (std::size_t index = 0; index < valid.size(); ++index) {
        require(after[index].text == valid[index].text &&
                    after[index].from_teacher == valid[index].from_teacher,
                "malformed chat corrupted valid history");
    }
    {
        std::scoped_lock lock(room.mutex);
        require(room.command_count(Command::chat) == 1,
                "rejected teacher chat must not reach the student callback");
    }
    room.require_same_connection();
    std::cout << "chat: bidirectional Vietnamese UTF-8 and five malformed encodings rejected\n";
}

void test_remote_input_release_and_active_exam_guard(Classroom& room) {
    Packet key{};
    key.input_type = static_cast<std::uint8_t>(nstu::wire::RemoteInputType::keyboard);
    key.virtual_key = 0x41;
    Packet mouse{};
    mouse.input_type = static_cast<std::uint8_t>(nstu::wire::RemoteInputType::mouse);
    mouse.flags = static_cast<std::uint8_t>(Flags::mouse_absolute) |
                  static_cast<std::uint8_t>(Flags::mouse_normalized) |
                  static_cast<std::uint8_t>(Flags::mouse_left_down);
    mouse.x = 1234;
    mouse.y = 2345;
    std::string error;
    std::size_t starts = 0;
    std::size_t applied = 0;
    const auto press = [&] {
        require(room.server.start_remote_control(room.id, &error), "start remote: " + error);
        ++starts;
        room.wait_client([&] { return room.command_count(Command::remote_start) == starts; },
                         "student did not receive remote start");
        require(room.server.send_remote_input(room.id, key, &error), "send key: " + error);
        require(room.server.send_remote_input(room.id, mouse, &error), "send mouse: " + error);
        applied += 2;
        room.wait_client([&] { return room.applied_inputs.size() == applied; },
                         "student did not apply remote press events");
        std::scoped_lock lock(room.mutex);
        require(std::memcmp(&room.applied_inputs[applied - 2], &key, sizeof(key)) == 0 &&
                    std::memcmp(&room.applied_inputs[applied - 1], &mouse, sizeof(mouse)) == 0,
                "remote keyboard and mouse packets must arrive unchanged");
    };

    press();
    nstu::server::RemoteInputTracker tracker;
    tracker.record_key_down(key.virtual_key);
    tracker.record_key_down(key.virtual_key);
    tracker.record_mouse_move(mouse.x, mouse.y);
    tracker.record_left_down();
    const auto released = tracker.flush_releases();
    require(released.size() == 2 && released[0].virtual_key == key.virtual_key &&
                has_flag(released[0], Flags::key_up) &&
                has_flag(released[1], Flags::mouse_left_up) &&
                released[1].x == mouse.x && released[1].y == mouse.y,
            "server tracker must synthesize matching key/button releases");
    require(tracker.flush_releases().empty() && !tracker.any_mouse_down(),
            "server release flush must clear held state");
    for (const auto& packet : released) {
        require(room.server.send_remote_input(room.id, packet, &error),
                "deliver synthesized release: " + error);
    }
    applied += released.size();
    require(room.server.stop_remote_control(room.id, &error), "stop remote: " + error);
    room.wait_client([&] { return room.releases.size() == 1; }, "student did not end remote");
    {
        std::scoped_lock lock(room.mutex);
        require(room.applied_inputs.size() == applied && empty_release(room.releases[0]) &&
                    !room.remote.active(), "wire releases must clear the client held-input tracker");
        for (std::size_t index = 0; index < released.size(); ++index) {
            require(std::memcmp(&room.applied_inputs[applied - released.size() + index],
                                &released[index], sizeof(Packet)) == 0,
                    "synthesized release packet changed in transit");
        }
    }

    press();
    require(room.server.stop_remote_control(room.id, &error), "stop with inputs held: " + error);
    room.wait_client([&] { return room.releases.size() == 2; }, "held-input fail-open stop missing");
    {
        std::scoped_lock lock(room.mutex);
        require_held_release(room.releases[1]);
        require(empty_release(room.remote.stop().released), "stop release must clear held state");
    }

    // Synthetic registry evidence only: never probe or mutate host protection.
    nstu::control::UwfFleetStatusReport proof;
    proof.phase = nstu::control::UwfFleetPhase::verified_protected;
    proof.boot_id.fill(std::byte{0x76});
    proof.probe.probe_succeeded = true;
    proof.probe.filter_current_enabled = true;
    proof.probe.system_volume_current_protected = true;
    require(room.registry.set_uwf_fleet_status(room.id, proof) &&
                room.registry.snapshot()[0].uwf.proves_current_protection(),
            "install synthetic exam admission fixture");
    nstu::server::ExamLaunchRequest exam;
    exam.package_root = (room.temporary.path / "package").generic_string();
    exam.web_root = (room.temporary.path / "package" / "web").generic_string();
    exam.user_data_root = (room.temporary.path / "student-data").generic_string();
    exam.package_id = "classroom-test-exam";
    exam.candidate_id = "student-01";
    exam.package_digest.fill(std::byte{0x35});
    require(room.server.launch_exam(room.id, exam, &error), "launch test exam: " + error);
    room.wait_client([&] { return room.student_exam.has_value(); }, "student did not activate exam");
    require(room.server.exam_active(room.id), "server must record active exam");
    {
        std::scoped_lock lock(room.mutex);
        require(room.student_exam->client_id == room.config.client_id &&
                    room.student_exam->package_id == exam.package_id &&
                    room.student_exam->package_digest == exam.package_digest,
                "student exam must bind the authenticated identity and package");
    }
    error.clear();
    require(!room.server.start_remote_control(room.id, &error) &&
                error.find("exam") != std::string::npos, "S11 must reject remote start");
    error.clear();
    require(!room.server.send_remote_input(room.id, key, &error) &&
                error.find("exam") != std::string::npos, "S11 must reject remote key input");
    error.clear();
    require(!room.server.send_remote_input(room.id, mouse, &error) &&
                error.find("exam") != std::string::npos, "S11 must reject remote mouse input");
    require(room.server.send_command(room.id, Command::status_request, {}, &error),
            "barrier after rejected remote commands");
    room.wait_client([&] { return room.command_count(Command::status_request) == 3; },
                     "post-guard barrier missing");
    {
        std::scoped_lock lock(room.mutex);
        require(room.command_count(Command::remote_start) == starts &&
                    room.applied_inputs.size() == applied,
                "server-rejected input must not reach student");
    }
    // Exercise the student guard even if a sender bypasses the server helpers.
    require(room.server.send_command(room.id, Command::remote_start, {}, &error),
            "send student guard start probe");
    std::vector<std::byte> raw_key(sizeof(key));
    std::memcpy(raw_key.data(), &key, sizeof(key));
    require(room.server.send_command(room.id, Command::remote_input, raw_key, &error),
            "send student guard input probe");
    room.wait_client([&] { return room.blocked_inputs == 2; }, "student active-exam guard failed");
    ++starts;
    {
        std::scoped_lock lock(room.mutex);
        require(!room.remote.active() && room.applied_inputs.size() == applied,
                "student must not apply remote input during an exam");
    }
    require(nstu::client::is_remote_blocked_by_exam(false, true) &&
                !nstu::client::is_remote_blocked_by_exam(false, false),
            "student lockdown guard truth table");
    require(room.server.stop_exam(room.id, &error) && !room.server.exam_active(room.id),
            "stop test exam: " + error);
    room.wait_client([&] { return !room.student_exam.has_value(); }, "student exam stop missing");
    room.require_same_connection();

    press();
    tracker.record_key_down(key.virtual_key);
    tracker.record_mouse_move(mouse.x, mouse.y);
    tracker.record_left_down();
    room.server.stop();
    const auto disconnect_releases = tracker.flush_releases();
    require(disconnect_releases.size() == 2 &&
                disconnect_releases[0].virtual_key == key.virtual_key &&
                has_flag(disconnect_releases[0], Flags::key_up) &&
                has_flag(disconnect_releases[1], Flags::mouse_left_up) &&
                disconnect_releases[1].x == mouse.x && disconnect_releases[1].y == mouse.y &&
                tracker.flush_releases().empty() && !tracker.any_mouse_down(),
            "teacher disconnect cleanup must release and clear held inputs");
    room.wait_client([&] { return room.finished; }, "disconnect must terminate the client session");
    room.client.stop_and_join();
    {
        std::scoped_lock lock(room.mutex);
        require(!room.succeeded && !room.client_error.empty() && room.connections == 1,
                "server disconnect must end the original session without reconnect");
        require(room.releases.size() == 3 && !room.remote.active(),
                "disconnect fail-open cleanup missing");
        require_held_release(room.releases.back());
        require(empty_release(room.remote.stop().released),
                "disconnect release must clear held state");
    }
    std::cout << "remote control: key/mouse delivery, server/client releases, disconnect and S11 guard\n";
}

} // namespace

int main() {
    try {
        test_remote_session_records_only_applied_inputs();
        nstu::net::WinsockRuntime winsock;
        require(winsock.ready(), "Winsock initialization");
        const auto started = std::chrono::steady_clock::now();
        std::filesystem::path temporary;
        {
            Classroom room;
            temporary = room.temporary.path;
            test_authenticated_session_and_outbound_wakeup(room);
            test_snapshot_budget_and_nonfatal_drop(room);
            test_vietnamese_chat_and_malformed_utf8(room);
            test_remote_input_release_and_active_exam_guard(room);
        }
        require(!std::filesystem::exists(temporary), "temporary directory cleanup failed");
        require(std::chrono::steady_clock::now() - started < 5s,
                "classroom workflows must finish in under five seconds");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "classroom workflow failure: " << error.what() << '\n';
        return 1;
    }
}
