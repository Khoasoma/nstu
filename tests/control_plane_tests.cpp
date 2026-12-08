// Keep authentication rendezvous hooks local to this test executable.
#define NSTU_CONTROL_PLANE_AUTH_TESTING
#include "../server/src/control_plane.cpp"

#include "nstu/control_channel.hpp"
#include "nstu/control_messages.hpp"
#include "nstu/control_plane.hpp"
#include "nstu/exam_control.hpp"
#include "nstu/multicast.hpp"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

nstu::security::ClientId client_id() {
    nstu::security::ClientId id{};
    for (std::size_t index = 0; index < id.size(); ++index) {
        id[index] = static_cast<std::byte>(index + 7);
    }
    return id;
}

std::vector<std::byte> client_key() {
    std::vector<std::byte> key(nstu::security::kMinimumProtocolKeyBytes);
    for (std::size_t index = 0; index < key.size(); ++index) {
        key[index] = static_cast<std::byte>(0x50 + index);
    }
    return key;
}

template <typename Predicate>
bool wait_until(Predicate predicate) {
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool receive_exact(nstu::net::TcpSocket& socket, std::span<std::byte> bytes) {
    while (!bytes.empty()) {
        const int received = socket.receive(bytes, nullptr);
        if (received <= 0) return false;
        bytes = bytes.subspan(static_cast<std::size_t>(received));
    }
    return true;
}

void send_frame(nstu::net::TcpSocket& socket, nstu::protocol::CommandType type,
                std::span<const std::byte> payload) {
    const nstu::protocol::CommandEnvelope envelope{
        .version = nstu::protocol::kCommandVersion,
        .type = type,
        .payload_bytes = static_cast<std::uint32_t>(payload.size()),
        .request_id = 91,
    };
    const auto wire = nstu::protocol::encode_tcp_frame(envelope, payload);
    assert(socket.send_all(wire, nullptr) == static_cast<int>(wire.size()));
}

std::optional<nstu::protocol::TcpFrame> receive_frame(
    nstu::net::TcpSocket& socket) {
    std::array<std::byte, 4> prefix{};
    assert(socket.wait_readable(5000));
    if (!receive_exact(socket, prefix)) return std::nullopt;
    std::uint32_t size = 0;
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        size |= std::to_integer<std::uint32_t>(prefix[index]) << (index * 8u);
    }
    assert(size >= nstu::protocol::kCommandHeaderBytes);
    assert(size <= nstu::protocol::kCommandHeaderBytes +
                       nstu::protocol::kMaxCommandPayload);
    std::vector<std::byte> wire(prefix.begin(), prefix.end());
    wire.resize(prefix.size() + size);
    assert(receive_exact(socket, std::span(wire).subspan(prefix.size())));
    nstu::protocol::TcpFrameParser parser;
    std::vector<nstu::protocol::TcpFrame> frames;
    assert(parser.feed(wire, frames));
    assert(frames.size() == 1);
    return std::move(frames.front());
}

std::uint64_t unix_now() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

nstu::net::TcpSocket connect_socket(
    const nstu::server::ServerControlPlane& plane) {
    nstu::net::TcpSocket socket;
    assert(socket.connect("127.0.0.1", plane.local_port(), nullptr));
    assert(socket.set_io_timeouts(5000, 5000, nullptr));
    return socket;
}

std::optional<nstu::control::AuthenticatedControlChannel> authenticate(
    const nstu::server::ServerControlPlane& plane,
    const nstu::security::ClientId& id, std::uint32_t key_id,
    std::span<const std::byte> key) {
    auto socket = connect_socket(plane);
    auto session = nstu::control::client_handshake(
        socket, id, key_id, key, unix_now());
    if (!session) return std::nullopt;
    return nstu::control::AuthenticatedControlChannel(
        std::move(socket), std::move(*session));
}

struct ManualHandshake {
    nstu::net::TcpSocket socket;
    nstu::security::AuthHello hello;
    nstu::security::AuthChallenge challenge;

    ManualHandshake(const nstu::server::ServerControlPlane& plane,
                    const nstu::security::ClientId& id)
        : socket(connect_socket(plane)) {
        hello.client_id = id;
        hello.key_id = 1;
        hello.unix_time_seconds = unix_now();
        assert(nstu::security::generate_random(hello.client_nonce));
        nstu::protocol::ConnectionPreamble preamble;
        preamble.role = nstu::protocol::ConnectionRole::client;
        preamble.identity = id;
        preamble.key_id = 1;
        const auto wire = nstu::protocol::encode_connection_preamble(preamble);
        assert(socket.send_all(wire, nullptr) == static_cast<int>(wire.size()));
        send_frame(socket, nstu::protocol::CommandType::auth_hello,
                   nstu::security::encode_auth_hello(hello));
        std::array<std::byte, nstu::protocol::kConnectionPreambleBytes> reply{};
        assert(receive_exact(socket, reply));
        assert(nstu::protocol::decode_connection_preamble(reply));
        const auto frame = receive_frame(socket);
        assert(frame && frame->envelope.type ==
                            nstu::protocol::CommandType::auth_challenge);
        const auto decoded = nstu::security::decode_auth_challenge(frame->payload);
        assert(decoded);
        challenge = *decoded;
    }

    void prove(std::span<const std::byte> key) {
        auto proof = nstu::security::compute_client_proof(key, hello, challenge);
        assert(proof);
        send_frame(socket, nstu::protocol::CommandType::auth_proof, *proof);
        nstu::security::secure_zero(*proof);
    }
};

enum class KeyChange { revoke, rotate, replace };

void change_key(nstu::security::KeyStore& store, KeyChange change,
                const nstu::security::ClientId& id,
                std::span<const std::byte> replacement) {
    if (change == KeyChange::revoke) {
        assert(store.revoke(id, 1));
    } else if (change == KeyChange::rotate) {
        assert(store.rotate(id, replacement) == 2u);
    } else {
        const nstu::security::KeyRecord record{
            .client_id = id, .key_id = 1,
            .key = {replacement.begin(), replacement.end()},
        };
        assert(store.replace(std::span(&record, 1)));
    }
}

void test_key_change_before_proof() {
    for (const auto change : {KeyChange::revoke, KeyChange::rotate,
                              KeyChange::replace}) {
        const auto id = client_id();
        auto key = client_key();
        auto replacement = key;
        replacement[0] ^= std::byte{1};
        nstu::security::KeyStore store;
        assert(store.enroll(id, 1, key));
        nstu::server::ClientRegistry registry;
        nstu::server::ServerControlPlane plane(registry, store);
        nstu::server::ServerControlPlaneConfig config;
        config.port = 0;
        assert(plane.start(std::move(config)));
        ManualHandshake client(plane, id);
        change_key(store, change, id, replacement);
        client.prove(key);
        // EOF/reset is required: neither auth_accept nor a timeout is success.
        std::array<std::byte, 1> response{};
        assert(client.socket.wait_readable(5000));
        assert(client.socket.receive(response, nullptr) <= 0);
        assert(plane.authenticated_client_count() == 0);
        assert(registry.snapshot().empty());
        plane.stop();
        nstu::security::secure_zero(key);
        nstu::security::secure_zero(replacement);
    }
}

void test_stop_exam_disconnect_during_send_completes() {
    const auto id = client_id();
    auto key = client_key();
    nstu::security::KeyStore store;
    assert(store.enroll(id, 1, key));
    nstu::server::ClientRegistry registry;
    nstu::server::ServerControlPlane plane(registry, store);
    nstu::server::ServerControlPlaneConfig config;
    config.port = 0;
    assert(plane.start(std::move(config)));
    auto channel = authenticate(plane, id, 1, key);
    assert(channel);
    assert(wait_until([&] { return plane.authenticated_client_count() == 1; }));
    const auto records = registry.snapshot();
    assert(records.size() == 1);
    const auto registry_id = records[0].id;
    // Force the same synchronous disconnect callback as a failed WSASend post.
    bool send_entered = false;
    nstu::server::set_authenticated_send_hook_for_testing([&](auto type, auto disconnect) {
        assert(type == nstu::protocol::CommandType::exam_stop);
        send_entered = true;
        disconnect();
        channel->close();
    });
    std::atomic_bool completed{false};
    bool stopped = true;
    std::string error;
    std::thread stopper([&] {
        stopped = plane.stop_exam(registry_id, &error);
        completed.store(true);
    });
    assert(wait_until([&] { return completed.load(); }));
    stopper.join();
    nstu::server::set_authenticated_send_hook_for_testing({});
    assert(send_entered);
    assert(!stopped && !error.empty());
    assert(plane.authenticated_client_count() == 0);
    plane.stop();
    nstu::security::secure_zero(key);
}

void test_key_change_before_publication() {
    for (const auto change : {KeyChange::revoke, KeyChange::rotate,
                              KeyChange::replace}) {
        const auto id = client_id();
        auto key = client_key();
        auto replacement = key;
        replacement[0] ^= std::byte{1};
        nstu::security::KeyStore store;
        assert(store.enroll(id, 1, key));
        nstu::server::ClientRegistry registry;
        nstu::server::ServerControlPlane plane(registry, store);
        nstu::server::ServerControlPlaneConfig config;
        config.port = 0;
        assert(plane.start(std::move(config)));
        ManualHandshake stale(plane, id);
        std::mutex mutex;
        std::condition_variable condition;
        bool entered = false;
        bool released = false;
        bool completed = false;
        nstu::server::set_auth_publication_hook_for_testing(
            [&](bool before, nstu::net::ConnectionId, std::function<void()>) {
                std::unique_lock lock(mutex);
                if (before) {
                    entered = true;
                    condition.notify_all();
                    assert(condition.wait_for(lock, std::chrono::seconds(5),
                                              [&] { return released; }));
                } else {
                    completed = true;
                    condition.notify_all();
                }
            });
        stale.prove(key);
        {
            std::unique_lock lock(mutex);
            assert(condition.wait_for(lock, std::chrono::seconds(5),
                                      [&] { return entered; }));
        }
        nstu::server::set_auth_publication_hook_for_testing({});
        const auto accepted = receive_frame(stale.socket);
        assert(accepted && accepted->envelope.type ==
                               nstu::protocol::CommandType::auth_accept);
        change_key(store, change, id, replacement);
        const std::uint32_t next_id = change == KeyChange::replace ? 1u : 2u;
        if (change == KeyChange::revoke) {
            assert(store.enroll(id, next_id, replacement));
        }
        auto current = authenticate(plane, id, next_id, replacement);
        assert(current);
        nstu::control::ClientStatusReport status;
        status.hostname = "CURRENT-KEY-OWNER";
        assert(current->send(nstu::protocol::CommandType::status_report, 1,
                             nstu::control::encode_status_report(status)));
        assert(wait_until([&] {
            const auto records = registry.snapshot();
            return records.size() == 1 && records[0].hostname == status.hostname;
        }));
        {
            std::unique_lock lock(mutex);
            released = true;
            condition.notify_all();
            assert(condition.wait_for(lock, std::chrono::seconds(5),
                                      [&] { return completed; }));
        }
        assert(!receive_frame(stale.socket));
        assert(plane.authenticated_client_count() == 1);
        const auto records = registry.snapshot();
        assert(records.size() == 1 && records[0].hostname == status.hostname);
        assert(plane.set_locked(records[0].id, true));
        const auto command = current->receive();
        assert(command && command->envelope.type == nstu::protocol::CommandType::lock);
        plane.stop();
        nstu::security::secure_zero(key);
        nstu::security::secure_zero(replacement);
    }
}

void test_repairing_disconnects_old_key() {
    constexpr auto uuid = "6F2C41A8-1B7D-4E55-9C03-8A1F27D0B4E6";
    const auto id = nstu::pairing::client_id_from_uuid(uuid);
    assert(id);
    auto key = client_key();
    nstu::security::KeyStore store;
    assert(store.enroll(*id, 1, key));
    nstu::server::ClientRegistry registry;
    nstu::server::ServerControlPlane plane(registry, store);
    nstu::server::ServerControlPlaneConfig config;
    config.port = 0;
    assert(plane.start(std::move(config)));
    auto old = authenticate(plane, *id, 1, key);
    assert(old);
    assert(wait_until([&] { return plane.authenticated_client_count() == 1; }));
    ManualHandshake pending(plane, *id);
    plane.set_pairing_window(true);
    auto ephemeral = nstu::pairing::EphemeralKeyPair::generate();
    assert(ephemeral);
    nstu::pairing::PairingHello hello;
    hello.agreement = ephemeral->agreement();
    hello.client_uuid = uuid;
    hello.client_hostname = "REIMAGED-PC";
    const auto public_key = ephemeral->public_key();
    hello.client_public_key.assign(public_key.begin(), public_key.end());
    assert(nstu::security::generate_random(hello.client_nonce));
    auto pairing_socket = connect_socket(plane);
    send_frame(pairing_socket, nstu::protocol::CommandType::pairing_hello,
               nstu::pairing::encode_pairing_hello(hello));
    const auto offered = receive_frame(pairing_socket);
    assert(offered && offered->envelope.type == nstu::protocol::CommandType::pairing_offer);
    const auto offer = nstu::pairing::decode_pairing_offer(offered->payload);
    assert(offer);
    const auto transcript = nstu::pairing::make_transcript(hello, *offer);
    auto shared = ephemeral->agree(offer->server_public_key);
    assert(transcript && shared);
    auto secrets = nstu::pairing::derive_pairing_secrets(*shared, *transcript);
    nstu::security::secure_zero(*shared);
    assert(secrets);
    auto tag = nstu::pairing::confirmation_tag(
        *secrets, *transcript, nstu::pairing::ConfirmationRole::client);
    assert(tag);
    send_frame(pairing_socket, nstu::protocol::CommandType::pairing_confirm,
               nstu::pairing::encode_pairing_confirm({*tag}));
    nstu::security::secure_zero(*tag);
    assert(wait_until([&] { return plane.pending_pairings().size() == 1; }));
    const auto request = plane.pending_pairings()[0];
    assert(request.short_authentication_string == secrets->short_authentication_string);
    assert(plane.approve_pairing(request.pairing_id));
    const auto accepted = receive_frame(pairing_socket);
    assert(accepted && accepted->envelope.type == nstu::protocol::CommandType::pairing_accept);
    const auto accept = nstu::pairing::decode_pairing_accept(accepted->payload);
    assert(accept && accept->key_id == 2u);
    assert(nstu::pairing::verify_confirmation_tag(
        *secrets, *transcript, nstu::pairing::ConfirmationRole::server, accept->server_tag));
    assert(wait_until([&] { return plane.authenticated_client_count() == 0; }));
    assert(!old->receive());
    assert(!receive_frame(pending.socket));
    assert(!store.resolve(*id, 1));
    assert(!authenticate(plane, *id, 1, key));
    auto current = authenticate(plane, *id, 2, secrets->enrolled_key);
    assert(current);
    assert(wait_until([&] { return plane.authenticated_client_count() == 1; }));
    plane.stop();
    nstu::pairing::secure_zero(*secrets);
    nstu::security::secure_zero(key);
}

} // namespace

int main() {
    nstu::server::set_exam_admission_hook_for_testing({});
    nstu::net::WinsockRuntime winsock;
    assert(winsock.ready());
    test_key_change_before_proof();
    test_stop_exam_disconnect_during_send_completes();
    test_key_change_before_publication();
    test_repairing_disconnects_old_key();
    const auto id = client_id();
    auto key = client_key();
    constexpr std::uint32_t key_id = 4;
    nstu::security::KeyStore key_store;
    std::string error;
    assert(key_store.enroll(id, key_id, key, &error));
    nstu::server::ClientRegistry registry;
    nstu::server::ServerControlPlane control_plane(registry, key_store);
    nstu::server::ServerControlPlaneConfig config;
    config.port = 0;
    config.maximum_clients = 64;
    assert(control_plane.start(std::move(config), &error));

    nstu::net::TcpSocket socket;
    assert(socket.connect("127.0.0.1", control_plane.local_port(), &error));
    assert(socket.set_io_timeouts(5000, 5000, &error));
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    auto session = nstu::control::client_handshake(
        socket, id, key_id, key, now, std::chrono::seconds(120), &error);
    assert(session.has_value());
    nstu::control::AuthenticatedControlChannel channel(
        std::move(socket), std::move(*session));
    assert(nstu::control::decode_uwf_configure_request(
               nstu::control::encode_uwf_configure_request(true)) == true);
    assert(nstu::control::decode_uwf_configure_request(
               nstu::control::encode_uwf_configure_request(false)) == false);
    nstu::control::UwfConfigureReport uwf_report{
        .outcome = nstu::control::UwfConfigureOutcome::armed,
        .reboot_required = true,
        .data_exclusion_ready = true,
        .registry_exclusion_ready = true,
        .detail = "UWF is armed",
    };
    const auto uwf_report_payload =
        nstu::control::encode_uwf_configure_report(uwf_report);
    const auto decoded_uwf_report =
        nstu::control::decode_uwf_configure_report(uwf_report_payload);
    assert(decoded_uwf_report.has_value());
    assert(decoded_uwf_report->outcome == uwf_report.outcome);
    assert(decoded_uwf_report->reboot_required);
    assert(decoded_uwf_report->data_exclusion_ready);
    assert(decoded_uwf_report->registry_exclusion_ready);
    assert(decoded_uwf_report->detail == uwf_report.detail);
    auto malformed_uwf_report = uwf_report_payload;
    malformed_uwf_report[1] |= std::byte{0x80};
    assert(!nstu::control::decode_uwf_configure_report(
                malformed_uwf_report).has_value());

    nstu::control::ClientStatusReport status;
    status.hostname = "LAB-PC-01";
    status.session_id = 3;
    status.latency_ms = 8;
    status.packet_loss_per_mille = 5;
    status.packet_loss_sample_size = 500;
    const auto status_payload = nstu::control::encode_status_report(status);
    assert(channel.send(nstu::protocol::CommandType::hello, 1,
                        status_payload, &error));
    assert(wait_until([&] {
        const auto snapshot = registry.snapshot();
        return snapshot.size() == 1 && snapshot[0].hostname == "LAB-PC-01";
    }));
    const auto clients = registry.snapshot();
    assert(clients.size() == 1);
    assert(clients[0].hostname == "LAB-PC-01");
    const auto registry_id = clients[0].id;

    assert(control_plane.set_locked(registry_id, true, &error));
    const auto lock = channel.receive(&error);
    assert(lock.has_value());
    assert(lock->envelope.type == nstu::protocol::CommandType::lock);

    assert(control_plane.set_frozen(registry_id, true, &error));
    const auto freeze = channel.receive(&error);
    assert(freeze.has_value());
    assert(freeze->envelope.type ==
           nstu::protocol::CommandType::freeze_set);
    assert(nstu::control::decode_freeze_state(freeze->payload) == true);
    assert(channel.send(
        nstu::protocol::CommandType::freeze_report, 2,
        nstu::control::encode_freeze_state(true), &error));
    assert(wait_until([&] {
        const auto snapshot = registry.snapshot();
        return !snapshot.empty() && snapshot[0].frozen;
    }));

    assert(control_plane.set_frozen(registry_id, false, &error));
    const auto thaw = channel.receive(&error);
    assert(thaw.has_value());
    assert(thaw->envelope.type ==
           nstu::protocol::CommandType::freeze_set);
    assert(nstu::control::decode_freeze_state(thaw->payload) == false);
    assert(channel.send(
        nstu::protocol::CommandType::freeze_report, 3,
        nstu::control::encode_freeze_state(false), &error));
    assert(wait_until([&] {
        const auto snapshot = registry.snapshot();
        return !snapshot.empty() && !snapshot[0].frozen;
    }));

    assert(control_plane.configure_uwf(registry_id, true, &error));
    const auto uwf_command = channel.receive(&error);
    assert(uwf_command.has_value());
    assert(uwf_command->envelope.type ==
           nstu::protocol::CommandType::uwf_configure);
    assert(nstu::control::decode_uwf_configure_request(
               uwf_command->payload) == true);
    assert(channel.send(nstu::protocol::CommandType::uwf_report, 4,
                        uwf_report_payload, &error));
    assert(wait_until([&] {
        const auto snapshot = registry.snapshot();
        return !snapshot.empty() && snapshot[0].uwf.reported &&
               snapshot[0].uwf.phase ==
                   nstu::control::UwfFleetPhase::awaiting_restart;
    }));
    // The single-client report describes an attempt, never a proof, so it must
    // not open the exam gate.
    assert(!registry.snapshot()[0].uwf.proves_current_protection());

    assert(control_plane.set_snapshots(registry_id, true, 7, &error));
    const auto snapshots = channel.receive(&error);
    assert(snapshots.has_value());
    assert(snapshots->envelope.type ==
           nstu::protocol::CommandType::start_snapshots);
    assert(nstu::control::decode_snapshot_schedule(snapshots->payload) == 7);

    const nstu::control::OverlayStroke stroke{
        .x0 = 10,
        .y0 = 20,
        .x1 = 30,
        .y1 = 40,
        .thickness = 3,
        .rgba = 0xe5484dffu,
    };
    assert(control_plane.send_overlay_stroke(registry_id, stroke, &error));
    const auto overlay = channel.receive(&error);
    assert(overlay.has_value());
    assert(overlay->envelope.type ==
           nstu::protocol::CommandType::overlay_stroke);
    assert(nstu::control::decode_overlay_stroke(overlay->payload).has_value());

    assert(control_plane.start_remote_control(registry_id, &error));
    const auto remote_start = channel.receive(&error);
    assert(remote_start.has_value());
    assert(remote_start->envelope.type ==
           nstu::protocol::CommandType::remote_start);
    const nstu::wire::RemoteInputPacket remote_input{
        .input_type = static_cast<std::uint8_t>(nstu::wire::RemoteInputType::keyboard),
        .flags = 0,
        .x = 0,
        .y = 0,
        .virtual_key = 0x74,
        .reserved = 0,
        .mouse_data = 0,
    };
    assert(control_plane.send_remote_input(registry_id, remote_input, &error));
    const auto remote_event = channel.receive(&error);
    assert(remote_event.has_value());
    assert(remote_event->envelope.type ==
           nstu::protocol::CommandType::remote_input);
    assert(remote_event->payload.size() == sizeof(remote_input));
    assert(control_plane.stop_remote_control(registry_id, &error));
    const auto remote_end = channel.receive(&error);
    assert(remote_end.has_value());
    assert(remote_end->envelope.type ==
           nstu::protocol::CommandType::remote_end);

    nstu::exam::ExamStartRequest exam_start;
    exam_start.package_root = "C:/ProgramData/NSTU/exams/sample";
    exam_start.web_root = "C:/ProgramData/NSTU/exams/sample/exam/web";
    exam_start.user_data_root = "C:/ProgramData/NSTU/exam-user-data";
    exam_start.package_id = "sample-package";
    exam_start.candidate_id = "candidate-01";
    exam_start.client_id = id;
    for (std::size_t index = 0; index < exam_start.package_digest.size(); ++index) {
        exam_start.package_digest[index] = static_cast<std::byte>(index + 1);
    }
    for (std::size_t index = 0; index < exam_start.session_id.size(); ++index) {
        exam_start.session_id[index] = static_cast<std::byte>(index + 0x10);
    }
    auto wrong_identity = exam_start;
    wrong_identity.client_id[0] = std::byte{0xff};
    // Identity is checked in every channel, so a mismatched request is refused
    // even by the DEV build.
    assert(!control_plane.start_exam(registry_id, wrong_identity, &error));
#if NSTU_DEV_UNPROTECTED_EXAM
    // The DEV (UNPROTECTED) build bypasses only the readiness gate: a correctly
    // formed request starts even with no proven current-session protection.
    assert(control_plane.start_exam(registry_id, exam_start, &error));
#else
    // Release fails closed: without proven current-session UWF protection a
    // correctly formed request is refused, then permitted once a verified
    // report with a completed probe on a known boot proves protection.
    assert(!control_plane.start_exam(registry_id, exam_start, &error));
    nstu::control::UwfFleetStatusReport verified;
    verified.phase = nstu::control::UwfFleetPhase::verified_protected;
    verified.probe.probe_succeeded = true;
    verified.probe.filter_current_enabled = true;
    verified.probe.system_volume_current_protected = true;
    for (std::size_t index = 0; index < verified.boot_id.size(); ++index) {
        verified.boot_id[index] = static_cast<std::byte>(0xa0 + index);
    }
    verified.detail = "UWF protects this session";
    assert(registry.set_uwf_fleet_status(registry_id, verified));
    assert(registry.snapshot()[0].uwf.proves_current_protection());
    assert(control_plane.start_exam(registry_id, exam_start, &error));
#endif
    const auto exam_start_command = channel.receive(&error);
    assert(exam_start_command.has_value());
    assert(exam_start_command->envelope.type ==
           nstu::protocol::CommandType::exam_start);
    const auto decoded_exam_start =
        nstu::exam::decode_exam_start_request(exam_start_command->payload);
    assert(decoded_exam_start.has_value());
    assert(decoded_exam_start->client_id == id);
    assert(decoded_exam_start->package_id == exam_start.package_id);

    assert(control_plane.stop_exam(registry_id, &error));
    const auto exam_stop_command = channel.receive(&error);
    assert(exam_stop_command.has_value());
    assert(exam_stop_command->envelope.type ==
           nstu::protocol::CommandType::exam_stop);
    assert(exam_stop_command->payload.empty());

    nstu::control::SnapshotFrame host_frame;
    host_frame.width = 320;
    host_frame.height = 180;
    host_frame.captured_at_unix_milliseconds = 100;
    host_frame.jpeg = {std::byte{0xff}, std::byte{0xd8}, std::byte{0xff},
                       std::byte{0xd9}};
    assert(control_plane.broadcast_host_snapshot(host_frame, &error));
    const auto host_snapshot = channel.receive(&error);
    assert(host_snapshot.has_value());
    assert(host_snapshot->envelope.type ==
           nstu::protocol::CommandType::host_snapshot);
    assert(nstu::control::decode_snapshot_frame(host_snapshot->payload)
               .has_value());

    // Demonstration mode state query, bounds validation, broadcast, and cleanup
    assert(control_plane.broadcast_mode().mode ==
           nstu::control::DemonstrationMode::focus);
    assert(!control_plane.broadcast_mode().lock_input);

    // Invalid demonstration mode is rejected
    assert(!control_plane.set_broadcast_mode(
        static_cast<nstu::control::DemonstrationMode>(99), false, &error));

    // Valid follow_along demonstration mode with student input lock
    assert(control_plane.set_broadcast_mode(
        nstu::control::DemonstrationMode::follow_along, true, &error));
    assert(control_plane.broadcast_mode().mode ==
           nstu::control::DemonstrationMode::follow_along);
    assert(control_plane.broadcast_mode().lock_input);

    const auto mode_command = channel.receive(&error);
    assert(mode_command.has_value());
    assert(mode_command->envelope.type ==
           nstu::protocol::CommandType::host_broadcast_mode);
    const auto decoded_mode =
        nstu::control::decode_broadcast_mode(mode_command->payload);
    assert(decoded_mode.has_value());
    assert(decoded_mode->mode == nstu::control::DemonstrationMode::follow_along);
    assert(decoded_mode->lock_input);

    // Stopping broadcast dispatches host_broadcast_stop and clears lock_input
    assert(control_plane.stop_host_broadcast(&error));
    assert(!control_plane.broadcast_mode().lock_input);
    const auto stop_command = channel.receive(&error);
    assert(stop_command.has_value());
    assert(stop_command->envelope.type ==
           nstu::protocol::CommandType::host_broadcast_stop);
    assert(stop_command->payload.empty());

    status.locked = true;
    const auto locked_payload = nstu::control::encode_status_report(status);
    assert(channel.send(nstu::protocol::CommandType::status_report, 5,
                        locked_payload, &error));
    assert(wait_until([&] {
        const auto snapshot = registry.snapshot();
        return !snapshot.empty() &&
               snapshot[0].status == nstu::server::ClientStatus::locked;
    }));

    // Invalid student chat must be ignored without dropping the connection.
    {
        std::uint64_t request_id = 6;
        for (const std::string_view text : {
                 "\xff\xfe", "\xed\xa0\x80", "bad\nline",
                 "Xin ch\xc3\xa0o Vi\xe1\xbb\x87t Nam"}) {
            const auto payload = std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(text.data()), text.size());
            assert(channel.send(nstu::protocol::CommandType::client_chat,
                                request_id++, payload, &error));
        }
        assert(wait_until([&] {
            return control_plane.chat_history(registry_id).size() == 1;
        }));
        const auto history = control_plane.chat_history(registry_id);
        assert(!history[0].from_teacher);
        assert(history[0].text == "Xin ch\xc3\xa0o Vi\xe1\xbb\x87t Nam");
    }

    channel.close();
    assert(wait_until([&] {
        const auto snapshot = registry.snapshot();
        return !snapshot.empty() &&
               snapshot[0].status == nstu::server::ClientStatus::offline;
    }));
    control_plane.stop();

    // Server-name plumbing (the room label carried on the pairing beacon). It
    // is a display/routing hint, so it is sanitized to the discovery name bound
    // but never trimmed, and it clears when the plane stops. No sockets are
    // exercised here: server_name() reflects exactly what start() and
    // set_server_name() stored.
    {
        nstu::server::ClientRegistry naming_registry;
        nstu::security::KeyStore naming_key_store;
        nstu::server::ServerControlPlane naming_plane(naming_registry,
                                                      naming_key_store);
        nstu::server::ServerControlPlaneConfig naming_config;
        naming_config.port = 0;
        // A control character in the configured name is replaced; printable
        // ASCII, interior spaces included, is preserved.
        naming_config.server_name = "Lab 7\tRoom";
        assert(naming_plane.start(std::move(naming_config), &error));
        assert(naming_plane.server_name() == "Lab 7?Room");

        // set_server_name re-sanitizes but does not trim: surrounding spaces
        // are kept, because a room label is not a credential to normalize.
        naming_plane.set_server_name("  Room 12  ");
        assert(naming_plane.server_name() == "  Room 12  ");

        // Over-long names are clamped to the discovery name bound (64 bytes).
        naming_plane.set_server_name(std::string(200, 'R'));
        assert(naming_plane.server_name().size() == 64);

        // Stopping clears the advertised name so a restart re-derives it.
        naming_plane.stop();
        assert(naming_plane.server_name().empty());
    }

    // An empty configured name leaves server_name() empty; the beacon then
    // falls back to the computer name at the call site.
    {
        nstu::server::ClientRegistry unnamed_registry;
        nstu::security::KeyStore unnamed_key_store;
        nstu::server::ServerControlPlane unnamed_plane(unnamed_registry,
                                                       unnamed_key_store);
        nstu::server::ServerControlPlaneConfig unnamed_config;
        unnamed_config.port = 0;
        assert(unnamed_plane.start(std::move(unnamed_config), &error));
        assert(unnamed_plane.server_name().empty());
        unnamed_plane.stop();
    }

    nstu::security::secure_zero(key);

    // Chat UTF-8 validation runs before looking up an authenticated client.
    {
        for (const std::string_view text : {
                 "\xff\xfe", "\xed\xa0\x80", "\xc0\xaf", "\xe0\x80\xaf",
                 "\xf0\x80\x80\xaf", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80",
                 "\xe1\x80", "\xe1x\x80", "\x80", "bad\tline", "bad\nline",
                 "bad\rline", "bad\x7f"}) {
            error.clear();
            assert(!control_plane.send_chat(registry_id, text, &error));
            assert(!error.empty());
            assert(error == "chat message is not valid UTF-8");
        }
        error.clear();
        assert(!control_plane.send_chat(
            registry_id, std::string_view("bad\0line", 8), &error));
        assert(error == "chat message is not valid UTF-8");

        for (const std::string& text : {
                 std::string("Xin ch\xc3\xa0o Vi\xe1\xbb\x87t Nam"),
                 std::string(4096, 'a'),
                 std::string(4093, 'a') + "\xe1\xbb\x87",
                 std::string(4092, 'a') + "\xf0\x9f\x98\x80"}) {
            error.clear();
            assert(!control_plane.send_chat(registry_id, text, &error));
            assert(error == "client is not authenticated");
        }
        assert(!control_plane.send_chat(registry_id, {}, &error));
        assert(error == "chat message is empty or too long");
        assert(!control_plane.send_chat(registry_id, std::string(4097, 'a'), &error));
        assert(error == "chat message is empty or too long");
    }
    return 0;
}
