#include "nstu/control_plane.hpp"

#include "nstu/audit.hpp"
#include "nstu/control_channel.hpp"
#include "nstu/control_messages.hpp"
#include "nstu/discovery.hpp"
#include "nstu/enrollment.hpp"
#include "nstu/exam_auth.hpp"
#include "nstu/exam_control.hpp"
#include "nstu/exam_sync.hpp"
#include "nstu/exam_telemetry.hpp"
#include "nstu/exam_telemetry_journal.hpp"
#include "nstu/keyring.hpp"
#include "nstu/pairing.hpp"
#include "nstu/url_validation.hpp"
#include "nstu/wake_on_lan.hpp"
#include "nstu/file_distribution.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nstu::server {
namespace telemetry_detail {
struct ClockSnapshot {
    std::uint64_t wall_ms = 0;
    std::chrono::steady_clock::time_point steady{};
};
struct Authorization {
    std::uint64_t created_wall_ms = 0;
    std::chrono::steady_clock::time_point deadline{};
    bool expired = false;
};
} // namespace telemetry_detail
namespace {
using TelemetryClockSnapshot = telemetry_detail::ClockSnapshot;
using TelemetryAuthorization = telemetry_detail::Authorization;

// A pairing request occupies a socket and a slot until the teacher answers it,
// so both are bounded. The window is long enough to walk to the machine and
// read the code off its screen, short enough that a forgotten request clears
// itself.
inline constexpr std::size_t kMaximumPendingPairings = 16;
inline constexpr std::chrono::seconds kPairingApprovalWindow{180};

void set_error(std::string* error, const char* message) {
    if (error != nullptr) {
        *error = message;
    }
}

void set_error(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

bool valid_utf8_chat(std::string_view text) noexcept {
    if (text.empty() || text.size() > 4096 ||
        std::any_of(text.begin(), text.end(), [](char character) {
            const auto value = static_cast<unsigned char>(character);
            return value < 0x20u || value == 0x7fu;
        })) {
        return false;
    }
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), nullptr, 0) > 0;
}

std::uint64_t unix_seconds_now() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

std::uint64_t unix_milliseconds_now() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::system_clock::now()
                                       .time_since_epoch())
                                          .count());
}

#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
std::atomic<std::int64_t> g_telemetry_clock_offset_ms{0};
std::mutex g_telemetry_clock_mutex;
std::optional<TelemetryClockSnapshot> g_frozen_telemetry_clock;
std::atomic<bool> g_telemetry_worker_stall{false};
std::atomic<std::uint64_t> g_telemetry_worker_processed_count{0};
std::mutex g_active_telemetry_journal_mutex;
ExamTelemetryJournal* g_active_telemetry_journal = nullptr;
std::atomic<bool> g_telemetry_journal_disk_failure{false};

// Test-only disconnect ordering hooks. While the hold is set, disconnect
// callbacks are queued instead of run, so a test can force a superseded
// connection's disconnect to land after the replacement recorded fresh proof.
std::mutex g_disconnect_hold_mutex;
bool g_disconnect_hold = false;
std::vector<std::function<void()>> g_held_disconnects;
std::atomic<std::uint64_t> g_completed_disconnects{0};

// One-shot test rendezvous around registry writers and auth publication. The
// callbacks run without the ownership mutex; production has no such seams.
std::mutex g_ownership_hook_mutex;
using RegistryMutationHook = std::function<void(
    bool, net::ConnectionId, protocol::CommandType, std::uint64_t)>;
using AuthPublicationHook = std::function<void(
    bool, net::ConnectionId, std::function<void()>)>;
RegistryMutationHook g_registry_mutation_hook;
AuthPublicationHook g_auth_publication_hook;
std::function<void(protocol::CommandType, std::function<void()>)> g_authenticated_send_hook;

enum class ExamAdmissionTestPoint { selected, before_send };
using ExamAdmissionHook = std::function<void(
    ExamAdmissionTestPoint, net::ConnectionId, std::uint64_t,
    std::function<void()>)>;
ExamAdmissionHook g_exam_admission_hook;
std::function<void(net::ConnectionId)> g_auth_published_hook;

void rendezvous_exam_admission(ExamAdmissionTestPoint point,
                               net::ConnectionId connection,
                               std::uint64_t registry_id,
                               std::function<void()> close) {
    ExamAdmissionHook hook;
    {
        std::scoped_lock lock(g_ownership_hook_mutex);
        hook = g_exam_admission_hook;
    }
    if (hook) hook(point, connection, registry_id, std::move(close));
}

void rendezvous_auth_published(net::ConnectionId connection) {
    std::function<void(net::ConnectionId)> hook;
    {
        std::scoped_lock lock(g_ownership_hook_mutex);
        hook = g_auth_published_hook;
    }
    if (hook) hook(connection);
}

struct RegistryMutationRendezvous {
    RegistryMutationHook hook;
    net::ConnectionId connection;
    protocol::CommandType type;
    std::uint64_t request;

    RegistryMutationRendezvous(net::ConnectionId id,
                               const control::AuthenticatedCommand& command)
        : connection(id), type(command.envelope.type),
          request(command.envelope.request_id) {
        switch (type) {
        case protocol::CommandType::heartbeat:
        case protocol::CommandType::uwf_report:
        case protocol::CommandType::uwf_fleet_status:
        case protocol::CommandType::freeze_report:
        case protocol::CommandType::help_request:
        case protocol::CommandType::wol_report:
        case protocol::CommandType::fleet_metadata:
        case protocol::CommandType::status_report:
        case protocol::CommandType::hello:
        case protocol::CommandType::snapshot_frame:
            {
                std::scoped_lock lock(g_ownership_hook_mutex);
                hook = g_registry_mutation_hook;
            }
            if (hook) hook(true, connection, type, request);
            break;
        default:
            break;
        }
    }
    ~RegistryMutationRendezvous() {
        if (hook) hook(false, connection, type, request);
    }
};

struct AuthPublicationRendezvous {
    AuthPublicationHook hook;
    net::ConnectionId connection;
    AuthPublicationRendezvous(net::ConnectionId id, std::function<void()> close)
        : connection(id) {
        {
            std::scoped_lock lock(g_ownership_hook_mutex);
            hook = g_auth_publication_hook;
        }
        if (hook) hook(true, connection, std::move(close));
    }
    ~AuthPublicationRendezvous() {
        if (hook) hook(false, connection, {});
    }
};
#endif

inline std::uint64_t current_server_time_ms() {
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
    const auto real_now = unix_milliseconds_now();
    const auto offset = g_telemetry_clock_offset_ms.load();
    // Unsigned arithmetic only: negating INT64_MIN, or adding a huge offset in
    // int64, is undefined. The magnitude is taken modulo 2^64 and the result
    // saturates at both ends.
    const auto magnitude = offset < 0
                               ? std::uint64_t{0} - static_cast<std::uint64_t>(offset)
                               : static_cast<std::uint64_t>(offset);
    if (offset < 0) {
        return magnitude >= real_now ? std::uint64_t{0} : real_now - magnitude;
    }
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    return magnitude > kMax - real_now ? kMax : real_now + magnitude;
#else
    return unix_milliseconds_now();
#endif
}

inline constexpr std::uint64_t kTelemetryMaxActiveContextHours = 25;
inline constexpr std::uint64_t kTelemetryMaxActiveContextMs =
    kTelemetryMaxActiveContextHours * 60ULL * 60ULL * 1000ULL;

TelemetryClockSnapshot telemetry_clock_now() {
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
    std::scoped_lock lock(g_telemetry_clock_mutex);
    if (g_frozen_telemetry_clock) return *g_frozen_telemetry_clock;
#endif
    return {current_server_time_ms(), std::chrono::steady_clock::now()};
}

bool telemetry_is_eligible(TelemetryAuthorization& authorization,
                           const TelemetryClockSnapshot& now) noexcept {
    if (authorization.expired || authorization.created_wall_ms == 0) return false;
    if (now.steady >= authorization.deadline ||
        (now.wall_ms >= authorization.created_wall_ms &&
         now.wall_ms - authorization.created_wall_ms >= kTelemetryMaxActiveContextMs)) {
        authorization.expired = true;
        return false;
    }
    return now.wall_ms >= authorization.created_wall_ms;
}

std::uint32_t read_u32_le(std::span<const std::byte> bytes) {
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < sizeof(value); ++index) {
        value |= std::to_integer<std::uint32_t>(bytes[index]) << (index * 8u);
    }
    return value;
}

std::vector<std::byte> encode_u32(std::uint32_t value) {
    std::vector<std::byte> bytes(sizeof(value));
    for (std::size_t index = 0; index < sizeof(value); ++index) {
        bytes[index] = static_cast<std::byte>(value & 0xffu);
        value >>= 8u;
    }
    return bytes;
}

std::vector<std::byte> plain_frame(protocol::CommandType type,
                                   std::uint64_t request_id,
                                   std::span<const std::byte> payload) {
    const protocol::CommandEnvelope envelope{
        .version = protocol::kCommandVersion,
        .type = type,
        .payload_bytes = static_cast<std::uint32_t>(payload.size()),
        .request_id = request_id,
    };
    return protocol::encode_tcp_frame(envelope, payload);
}

std::uint64_t registry_id_for(const security::ClientId& identity) noexcept {
    constexpr std::uint64_t offset_basis = 14695981039346656037ull;
    constexpr std::uint64_t prime = 1099511628211ull;
    std::uint64_t hash = offset_basis;
    for (const auto value : identity) {
        hash ^= std::to_integer<std::uint8_t>(value);
        hash *= prime;
    }
    return hash == 0 ? 1 : hash;
}

std::string fallback_hostname(std::uint64_t registry_id) {
    char text[32]{};
    sprintf_s(text, "Client-%08llx",
              static_cast<unsigned long long>(registry_id & 0xffffffffull));
    return text;
}

bool keyring_file_exists(std::wstring_view path) {
    if (path.empty()) {
        return false;
    }
    const std::wstring owned(path);
    const DWORD attributes = GetFileAttributesW(owned.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace

struct TelemetryWorkItem {
    std::uint64_t registry_id = 0;
    net::ConnectionId connection_id = 0;
    std::uint64_t request_id = 0;
    exam::TelemetryBatch batch;
};

class TelemetryRateLimiter {
public:
    bool allow(std::uint64_t client_id, std::uint64_t now_unix_ms) {
        constexpr double refill_per_ms = 2.0 / 1000.0;
        constexpr double burst = 4.0;
        std::scoped_lock lock(mutex_);
        auto& b = buckets_[client_id];
        if (b.last_refill_ms == 0) {
            b.tokens = burst;
            b.last_refill_ms = now_unix_ms;
        } else if (now_unix_ms > b.last_refill_ms) {
            const auto elapsed = now_unix_ms - b.last_refill_ms;
            b.tokens = std::min(burst, b.tokens + static_cast<double>(elapsed) * refill_per_ms);
            b.last_refill_ms = now_unix_ms;
        }
        if (b.tokens >= 1.0) {
            b.tokens -= 1.0;
            return true;
        }
        return false;
    }
private:
    struct Bucket {
        double tokens = 0.0;
        std::uint64_t last_refill_ms = 0;
    };
    std::mutex mutex_;
    std::unordered_map<std::uint64_t, Bucket> buckets_;
};

class ServerControlPlane::Impl {
public:
    Impl(ClientRegistry& registry, security::KeyStore& key_store)
        : registry_(registry), key_store_(key_store) {}

    ~Impl() { stop(); }

    enum class Stage : std::uint8_t {
        initial,
        enrollment,
        enrollment_complete,
        probe_complete,
        // Verified pairing runs on the same pre-authentication path as legacy
        // enrollment, but it takes two extra round trips and a human in the
        // middle of them.
        pairing_offered,
        pairing_pending,
        auth_hello,
        auth_proof,
        authenticated,
    };

    struct ConnectionState {
        ~ConnectionState() {
            security::secure_zero(pre_shared_key);
            security::secure_zero(session_key);
            security::secure_zero(send_key);
            security::secure_zero(receive_key);
            security::secure_zero(send_iv_base);
            security::secure_zero(receive_iv_base);
        }

        net::ConnectionId connection_id = 0;
        std::string source;
        Stage stage = Stage::initial;
        std::vector<std::byte> initial_buffer;
        protocol::TcpFrameParser parser;
        protocol::ConnectionPreamble preamble;
        security::AuthHello hello;
        // Mirrored only under states_mutex_ for pairing rotation sweeps.
        security::ClientId auth_client_id{};
        std::uint32_t auth_key_id = 0;
        security::AuthChallenge challenge;
        std::vector<std::byte> pre_shared_key;
        security::Sha256Digest session_key{};
        bool aead_enabled = false;
        security::Sha256Digest send_key{};
        std::array<std::byte, control::kAeadNonceBytes> send_iv_base{};
        security::Sha256Digest receive_key{};
        std::array<std::byte, control::kAeadNonceBytes> receive_iv_base{};
        security::ControlSequenceGuard receive_sequence;
        std::uint64_t send_sequence = 0;
        std::uint64_t handshake_request_id = 0;
        std::uint64_t pairing_id = 0;
        // Written by whichever thread answers the operator, read by the I/O
        // thread, so it deliberately does not live under `mutex`.
        std::atomic_bool pairing_settled = false;
        std::atomic<std::uint64_t> registry_id = 0;
        std::mutex mutex;
    };

    // Held between the client's confirmation tag and the operator's answer.
    // The secrets are the only copy of the key that approval would install, so
    // dropping the record is the same thing as refusing the request.
    struct PendingPairingRecord {
        ~PendingPairingRecord() { pairing::secure_zero(secrets); }
        PendingPairingRecord() = default;
        PendingPairingRecord(PendingPairingRecord&&) = default;
        PendingPairingRecord& operator=(PendingPairingRecord&&) = default;
        PendingPairingRecord(const PendingPairingRecord&) = delete;
        PendingPairingRecord& operator=(const PendingPairingRecord&) = delete;

        std::uint64_t pairing_id = 0;
        net::ConnectionId connection_id = 0;
        std::uint64_t request_id = 0;
        std::string address;
        pairing::PairingTranscript transcript;
        pairing::PairingSecrets secrets;
        std::chrono::steady_clock::time_point expires_at{};
        bool client_confirmed = false;
    };

    // The server is the authority for which exam session a client may
    // participate in.  This record intentionally outlives a TCP connection:
    // a client can reconnect after a transient network failure and continue
    // recovering its answer state.  It is cleared on an explicit stop or
    // server shutdown, never merely because a socket went away.
    struct ActiveExamContext {
        security::ClientId client_id{};
        security::Sha256Digest package_digest{};
        exam::SessionId session_id{};
        std::string package_id;
        std::string candidate_id;
        std::string instructor_id;
        bool instructor_authorized = false;
        // Set when the client reports exam_ready (package staged and verified,
        // kiosk locked, loading screen up). The cohort coordinator reads this
        // to decide when to release the synchronized start. `begun` makes the
        // release single-use: repeated operator/UI actions cannot restart the
        // timer with a later timestamp.
        bool ready = false;
        bool begun = false;
        std::uint64_t server_start_unix_milliseconds = 0;
        std::string programming_mode;
        std::uint32_t programming_duration_seconds = 0;
        bool programming_stopped = false;
        bool programming_policy_ready = false;
        net::ConnectionId programming_policy_connection = 0;
        std::chrono::steady_clock::time_point programming_policy_checked{};
        TelemetryAuthorization telemetry;
    };

    static exam::StateRequest programming_context(const ActiveExamContext& context) {
        return {context.package_id, context.package_digest, context.client_id, context.session_id, context.candidate_id};
    }

    static bool programming_policy_current(const ActiveExamContext& context, net::ConnectionId connection) {
        return context.programming_mode == "practice" || (context.programming_policy_ready &&
            context.programming_policy_connection == connection &&
            std::chrono::steady_clock::now() - context.programming_policy_checked < std::chrono::seconds(30));
    }

    static std::string programming_lifecycle_id(std::string_view operation, const exam::SessionId& session) {
        constexpr char digits[] = "0123456789abcdef";
        std::string result(operation);
        result += '-';
        for (const auto value : session) {
            const auto byte = std::to_integer<unsigned>(value);
            result.push_back(digits[byte >> 4u]);
            result.push_back(digits[byte & 15u]);
        }
        return result;
    }

    void send_telemetry_enable_locked(ConnectionState& state, ActiveExamContext& context) {
        if (config_.exam_journal_path.empty()) return;
        const auto now = telemetry_clock_now();
        if (!telemetry_is_eligible(context.telemetry, now)) return;
        const exam::TelemetryEnable enable{context.package_id, context.package_digest,
            context.client_id, context.session_id, context.candidate_id, now.wall_ms};
        const auto payload = exam::encode_telemetry_enable(enable);
        std::string error;
        if (payload.empty() || !send_authenticated_locked(state,
                protocol::CommandType::exam_telemetry_enable, next_request_id_.fetch_add(1),
                payload, &error)) {
            audit::Event event;
            event.category = audit::Category::exam;
            event.severity = audit::Severity::warning;
            event.component = "exam_telemetry";
            event.action = "enable";
            event.result = "failed";
            event.client_id = state.registry_id.load();
            event.detail = "telemetry enable unavailable; answer authorization retained";
            audit_emit(std::move(event));
        }
    }

    void telemetry_worker_loop() {
        while (true) {
            TelemetryWorkItem item;
            {
                std::unique_lock lock(telemetry_queue_mutex_);
                telemetry_queue_cv_.wait(lock, [this] {
                    return !telemetry_worker_running_ || !telemetry_queue_.empty();
                });
                if (!telemetry_worker_running_ && telemetry_queue_.empty()) {
                    break;
                }
                item = std::move(telemetry_queue_.front());
                telemetry_queue_.pop_front();
            }

#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
            while (g_telemetry_worker_stall.load() && telemetry_worker_running_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
#endif

            const auto now_ms = current_server_time_ms();
            std::string record_error;
            exam::TelemetryAck ack;
            if (telemetry_journal_.is_open()) {
                ack = telemetry_journal_.record_batch(item.batch, now_ms, &record_error);
            } else {
                ack.session_id = item.batch.session_id;
                ack.producer_id = item.batch.producer_id;
                ack.sequence = item.batch.sequence;
                ack.batch_hash = exam::compute_telemetry_batch_hash(item.batch).value_or(security::Sha256Digest{});
                ack.server_time_unix_milliseconds = now_ms;
                ack.status = exam::TelemetryAckStatus::unavailable;
            }

            const auto payload = exam::encode_telemetry_ack(ack);
            if (!payload.empty()) {
                auto state = state_for_connection(item.connection_id);
                if (state) {
                    std::scoped_lock state_lock(state->mutex);
                    if (state->stage == Stage::authenticated &&
                        state->connection_id == item.connection_id) {
                        send_authenticated_locked(*state, protocol::CommandType::exam_telemetry_ack,
                                                  item.request_id, payload, nullptr);
                    }
                }
            }
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
            g_telemetry_worker_processed_count.fetch_add(1);
#endif
        }
    }

    bool start(ServerControlPlaneConfig config, std::string* error) {
        if (dispatcher_.running()) {
            set_error(error, "server control plane is already running");
            return false;
        }
        config_ = std::move(config);
        programming_broker_ = std::make_unique<ProgrammingBroker>(config_.programming_broker);
        if (!config_.exam_journal_path.empty() &&
            !exam_journal_.open(config_.exam_journal_path, error)) {
            config_ = {};
            return false;
        }
        if (!config_.telemetry_journal_path.empty()) {
            if (!telemetry_journal_.open(config_.telemetry_journal_path, current_server_time_ms(), error)) {
                exam_journal_.close();
                config_ = {};
                return false;
            }
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
            {
                std::scoped_lock lock(g_active_telemetry_journal_mutex);
                g_active_telemetry_journal = &telemetry_journal_;
                if (g_telemetry_journal_disk_failure.load()) {
                    telemetry_journal_.set_disk_failure_injection(true);
                }
            }
#endif
            telemetry_worker_running_ = true;
            telemetry_worker_ = std::thread([this] { telemetry_worker_loop(); });
        }
        if (!config_.exam_journal_path.empty()) {
            // Central audit sink lives beside the server-owned journal, never
            // under any client freeze/UWF overlay. A sink that cannot open is
            // non-fatal: the server still runs and still acknowledges uploads,
            // it simply cannot persist them centrally until this is resolved.
            std::string audit_error;
            if (!audit_sink_.open(
                    config_.exam_journal_path.parent_path() / "audit",
                    &audit_error)) {
                OutputDebugStringA("NSTU audit sink could not be opened\n");
            }
        }
        if (keyring_file_exists(config_.keyring_path) &&
            !security::load_keyring(key_store_, config_.keyring_path,
                                    config_.keyring_entropy, error)) {
            exam_journal_.close();
            config_ = {};
            return false;
        }
        if (config_.enrollment_secret.size() >=
            security::kMinimumProtocolKeyBytes) {
            enrollment_authority_ = std::make_unique<
                security::EnrollmentAuthority>(config_.enrollment_secret);
        }
        security::secure_zero(config_.enrollment_secret);
        config_.enrollment_secret.clear();

        net::IocpDispatcherConfig dispatcher_config;
        dispatcher_config.port = config_.port;
        dispatcher_config.maximum_connections = config_.maximum_clients;
        dispatcher_config.idle_timeout = std::chrono::seconds(15);
        dispatcher_config.accept_depth = std::clamp<std::size_t>(
            config_.maximum_clients / 8, 8, 64);
        const auto callbacks = [this] {
            net::IocpDispatcherCallbacks value;
            value.on_connected = [this](net::ConnectionId id,
                                        const std::string& source) {
                auto state = std::make_shared<ConnectionState>();
                state->connection_id = id;
                state->source = source;
                std::scoped_lock lock(states_mutex_);
                states_.emplace(id, std::move(state));
            };
            value.on_bytes = [this](net::ConnectionId id,
                                    std::vector<std::byte> bytes) {
                on_bytes(id, std::move(bytes));
            };
            value.on_disconnected = [this](net::ConnectionId id) {
                auto run = [this, id] {
                    on_disconnected(id);
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
                    g_completed_disconnects.fetch_add(1);
#endif
                };
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
                {
                    std::scoped_lock hold_lock(g_disconnect_hold_mutex);
                    if (g_disconnect_hold) {
                        g_held_disconnects.emplace_back(std::move(run));
                        return;
                    }
                }
#endif
                run();
            };
            return value;
        };

        // Production uses one configured TCP/UDP port. Tests and embedders may
        // request port zero; Windows chooses TCP and UDP ephemeral ports from
        // different exclusion ranges, so a TCP-selected number can be denied
        // to UDP with WSAEACCES. Retry the pair rather than making a valid
        // ephemeral request fail depending on host networking configuration.
        // Both binds are retried: releasing the previous attempt's listener can
        // leave the next TCP bind transiently unavailable, and failing the whole
        // start on that would defeat the retry. Each attempt asks for a fresh
        // ephemeral pair, which is what actually breaks the conflict. A
        // configured port keeps a single attempt, so a genuine conflict there
        // still fails fast instead of being retried 32 times.
        // Windows hands out TCP ephemeral ports roughly in sequence, while UDP
        // exclusion blocks (Hyper-V/WinNAT) are reserved 100 at a time and are
        // often adjacent, so the budget must walk past several of them.
        // ponytail: fixed walk budget; pick random candidates from the dynamic
        // range if exclusions ever grow wider than this.
        constexpr int maximum_ephemeral_attempts = 1024;
        const int attempts = config_.port == 0 ? maximum_ephemeral_attempts : 1;
        bool started = false;
        std::string start_error;
        for (int attempt = 0; attempt < attempts; ++attempt) {
            start_error.clear();
            if (!dispatcher_.start(dispatcher_config, callbacks(),
                                   &start_error)) {
                continue;
            }
            const auto control_port = dispatcher_.local_port();
            if (discovery_responder_.start(control_port, control_port,
                                           key_store_, &start_error)) {
                started = true;
                break;
            }
            dispatcher_.stop();
        }
        if (!started) {
            set_error(error, start_error.empty()
                                 ? "server control plane could not bind"
                                 : start_error.c_str());
            enrollment_authority_.reset();
            exam_journal_.close();
            security::secure_zero(config_.keyring_entropy);
            config_ = {};
            return false;
        }
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            server_name_ = discovery::sanitize_server_name(config_.server_name);
        }
        return true;
    }

    void stop() noexcept {
        discovery_responder_.stop();
        dispatcher_.stop();
        if (programming_broker_) programming_broker_->stop();
        {
            std::scoped_lock lock(pairing_mutex_);
            pending_pairings_.clear();
            pairing_window_open_ = false;
            server_name_.clear();
        }
        {
            std::scoped_lock lock(states_mutex_);
            states_.clear();
            client_connections_.clear();
        }
        {
            std::scoped_lock lock(exam_contexts_mutex_);
            active_exam_contexts_.clear();
            retained_programming_contexts_.clear();
        }
        {
            std::scoped_lock lock(broadcast_mode_mutex_);
            broadcast_mode_ = control::BroadcastModeMessage{};
        }
        enrollment_authority_.reset();
        {
            std::scoped_lock queue_lock(telemetry_queue_mutex_);
            telemetry_worker_running_ = false;
            telemetry_queue_cv_.notify_all();
        }
        if (telemetry_worker_.joinable()) {
            telemetry_worker_.join();
        }
        telemetry_journal_.close();
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
        {
            std::scoped_lock lock(g_active_telemetry_journal_mutex);
            g_active_telemetry_journal = nullptr;
        }
#endif
        exam_journal_.close();
        security::secure_zero(config_.enrollment_secret);
        security::secure_zero(config_.keyring_entropy);
        config_ = {};
    }

    bool send_command(std::uint64_t client_id, protocol::CommandType type,
                      std::span<const std::byte> payload,
                      std::string* error) {
        // Exam start/stop have side effects on the server authorization map;
        // route callers through the stateful entry points so a raw command
        // cannot bypass that bookkeeping.
        if (type == protocol::CommandType::exam_start) {
            const auto request = exam::decode_exam_start_request(payload);
            if (!request) {
                set_error(error, "invalid exam start request");
                return false;
            }
            return start_exam(client_id, *request, error);
        }
        if (type == protocol::CommandType::exam_stop) {
            if (!payload.empty()) {
                set_error(error, "exam stop command must not have a payload");
                return false;
            }
            return stop_exam(client_id, error);
        }
        auto state = state_for_client(client_id);
        if (!state) {
            set_error(error, "client is not authenticated");
            return false;
        }
        std::scoped_lock lock(state->mutex);
        if (state->stage != Stage::authenticated ||
            state->send_sequence == std::numeric_limits<std::uint64_t>::max()) {
            set_error(error, "authenticated command sequence is unavailable");
            return false;
        }
        return send_authenticated_locked(
            *state, type, next_request_id_.fetch_add(1), payload, error);
    }

    bool launch_exam(std::uint64_t client_id,
                     const ExamLaunchRequest& launch,
                     std::string* error) {
        return launch_exam(client_id, launch, launch.authorization_ticket, error);
    }

    bool launch_exam(std::uint64_t client_id,
                     const ExamLaunchRequest& launch,
                     const std::optional<exam::auth::InstructorAuthorizationTicket>& ticket,
                     std::string* error) {
        const auto state = state_for_client(client_id);
        if (!state) {
            set_error(error, "client is not authenticated");
            return false;
        }
        exam::ExamStartRequest request;
        request.package_root = launch.package_root;
        request.web_root = launch.web_root;
        request.user_data_root = launch.user_data_root;
        request.package_id = launch.package_id;
        request.candidate_id = launch.candidate_id;
        request.package_digest = launch.package_digest;
        {
            std::scoped_lock lock(state->mutex);
            if (state->stage != Stage::authenticated ||
                state->registry_id.load() != client_id) {
                set_error(error, "client is not authenticated");
                return false;
            }
            request.client_id = state->hello.client_id;
        }
        if (ticket.has_value() &&
            std::any_of(ticket->session_id.begin(), ticket->session_id.end(),
                        [](std::byte b) { return b != std::byte{0}; })) {
            request.session_id = ticket->session_id;
        } else if (!security::generate_random(request.session_id)) {
            set_error(error, "could not generate exam session identity");
            return false;
        }
        return start_exam(client_id, request, ticket, error, launch.programming_mode, launch.programming_duration_seconds);
    }

    bool start_exam(std::uint64_t client_id,
                    const exam::ExamStartRequest& request,
                    std::string* error) {
        return start_exam(client_id, request, std::nullopt, error);
    }

    bool start_exam(std::uint64_t client_id,
                    const exam::ExamStartRequest& request,
                    const std::optional<exam::auth::InstructorAuthorizationTicket>& ticket,
                    std::string* error, std::string_view programming_mode = {},
                    std::uint32_t programming_duration_seconds = 0) {
        if (!exam::validate_exam_start_request(request)) {
            set_error(error, "invalid exam start request");
            return false;
        }
        const auto state = state_for_client(client_id);
        if (!state) {
            set_error(error, "client is not authenticated");
            return false;
        }

        std::string authorized_instructor;
        bool instructor_authorized = false;
        const auto created = telemetry_clock_now();

        std::vector<std::byte> instructor_key;
        bool require_ticket = false;
        {
            std::scoped_lock lock(states_mutex_);
            instructor_key = config_.instructor_key;
            require_ticket = config_.require_instructor_ticket || !instructor_key.empty();
        }

        if (ticket.has_value()) {
            const auto result = exam::auth::verify_ticket_for_exam(
                instructor_key, *ticket, request, created.wall_ms);
            if (result != exam::auth::TicketVerificationResult::valid) {
                audit::Event rejected;
                rejected.category = audit::Category::exam;
                rejected.severity = audit::Severity::warning;
                rejected.component = "exam_auth";
                rejected.action = "ticket_verify_failed";
                rejected.result = exam::auth::ticket_verification_result_to_string(result);
                rejected.client_id = client_id;
                rejected.detail = std::string("instructor ticket rejected: ") +
                                  exam::auth::ticket_verification_result_to_string(result);
                audit_emit(rejected);
                set_error(error, std::string("instructor authorization failed: ") +
                                 exam::auth::ticket_verification_result_to_string(result));
                return false;
            }
            audit::Event verified;
            verified.category = audit::Category::exam;
            verified.severity = audit::Severity::info;
            verified.component = "exam_auth";
            verified.action = "ticket_verified";
            verified.result = "authorized";
            verified.client_id = client_id;
            verified.detail = std::string("instructor authorization ticket verified for instructor: ") +
                              ticket->instructor_id;
            audit_emit(verified);
            authorized_instructor = ticket->instructor_id;
            instructor_authorized = true;
        } else if (require_ticket) {
            audit::Event missing;
            missing.category = audit::Category::exam;
            missing.severity = audit::Severity::warning;
            missing.component = "exam_auth";
            missing.action = "ticket_missing";
            missing.result = "unauthorized";
            missing.client_id = client_id;
            missing.detail = "exam blocked: instructor authorization ticket required";
            audit_emit(missing);
            set_error(error, "exam blocked: instructor authorization ticket required");
            return false;
        }

        const auto payload = exam::encode_exam_start_request(request);
        if (payload.empty()) {
            set_error(error, "exam start request could not be encoded");
            return false;
        }
        ActiveExamContext context;
        context.client_id = request.client_id;
        context.package_digest = request.package_digest;
        context.session_id = request.session_id;
        context.package_id = request.package_id;
        context.candidate_id = request.candidate_id;
        context.instructor_id = std::move(authorized_instructor);
        context.instructor_authorized = instructor_authorized;
        if (!programming_mode.empty()) {
            if ((programming_mode != "exam" && programming_mode != "contest" && programming_mode != "practice") ||
                programming_duration_seconds < 60 || programming_duration_seconds > 86400 ||
                !programming_broker_ || !programming_broker_->configured() ||
                !programming_broker_->prepare_session(programming_context(context), programming_mode, config_.programming_grading_digest)) {
                set_error(error, "CS session preparation unavailable: configure the registered public package, private grading and broker");
                return false;
            }
            context.programming_mode = programming_mode;
            context.programming_duration_seconds = programming_duration_seconds;
        }

        // Existing state/context serialization prevents inbound answer traffic
        // from observing a half-started session. Take both locks before the
        // short ownership scope; ownership must never wait for either mutex.
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
        rendezvous_exam_admission(ExamAdmissionTestPoint::selected,
            state->connection_id, client_id,
            [this, id = state->connection_id] { dispatcher_.disconnect(id); });
#endif
        std::scoped_lock state_lock(state->mutex);
        std::scoped_lock context_lock(exam_contexts_mutex_);
        context.telemetry = {created.wall_ms, created.steady + std::chrono::hours(25), false};
        const auto registry_id = state->registry_id.load();
        bool protection_proven = false;
        auto inserted_context = active_exam_contexts_.end();
        bool inserted = false;
        {
            std::scoped_lock ownership_lock(states_mutex_);
            if (!is_current_state_locked(*state) || registry_id != client_id ||
                state->hello.client_id != request.client_id) {
                set_error(error, "exam request identity does not match client");
                return false;
            }
            // Re-read boot/operation-bound proof at the same ownership boundary
            // that installs authorization. A pre-lock copy cannot authorize it.
            const auto registry_snapshot = registry_.snapshot();
            const auto client_record = std::find_if(
                registry_snapshot.begin(), registry_snapshot.end(),
                [registry_id](const ClientRecord& client) {
                    return client.id == registry_id;
                });
            protection_proven = client_record != registry_snapshot.end() &&
                client_record->uwf.proves_current_protection();
            if (protection_proven || NSTU_DEV_UNPROTECTED_EXAM) {
                const auto result = active_exam_contexts_.try_emplace(
                    registry_id, std::move(context));
                inserted_context = result.first;
                inserted = result.second;
            }
        }
        // No transport, telemetry, audit or rollback runs under ownership.
#if NSTU_DEV_UNPROTECTED_EXAM
        if (!protection_proven) {
            // DEV (UNPROTECTED) build only. This is the single readiness gate
            // the DEV channel bypasses; authentication, pairing, package digest
            // validation and answer durability are untouched. The bypass is
            // compile-time and cannot be toggled at runtime. Every bypassed
            // start is audited at severity=warning.
            audit::Event bypass;
            bypass.category = audit::Category::exam;
            bypass.severity = audit::Severity::warning;
            bypass.component = "exam_gate";
            bypass.action = "start_bypassed_dev";
            bypass.result = "unprotected";
            bypass.client_id = client_id;
            bypass.detail =
                "DEV build started exam without proven UWF protection";
            audit_emit(bypass);
        }
#else
        if (!protection_proven) {
            audit::Event blocked;
            blocked.category = audit::Category::exam;
            blocked.severity = audit::Severity::warning;
            blocked.component = "exam_gate";
            blocked.action = "start_blocked";
            blocked.result = "unprotected";
            blocked.client_id = client_id;
            blocked.detail = "exam blocked: no current-session UWF protection";
            audit_emit(blocked);
            set_error(error,
                      "exam blocked: this client has not proven current-session "
                      "UWF protection");
            return false;
        }
#endif
        if (!inserted) {
            set_error(error, "client already has an active exam session");
            return false;
        }
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
        rendezvous_exam_admission(ExamAdmissionTestPoint::before_send,
            state->connection_id, client_id,
            [this, id = state->connection_id] { dispatcher_.disconnect(id); });
#endif
        if (!send_authenticated_locked(
                *state, protocol::CommandType::exam_start,
                next_request_id_.fetch_add(1), payload, error)) {
            active_exam_contexts_.erase(inserted_context);
            return false;
        }
        send_telemetry_enable_locked(*state, inserted_context->second);
        if (telemetry_journal_.is_open()) {
            (void)telemetry_journal_.authorize_context(inserted_context->second.session_id, created.wall_ms);
        }
        audit::Event started;
        started.category = audit::Category::exam;
        started.severity =
            protection_proven ? audit::Severity::info : audit::Severity::warning;
        started.component = "exam_gate";
        started.action = "start";
        started.result = protection_proven ? "protected" : "unprotected_dev";
        started.client_id = registry_id;
        started.detail = "exam session started";
        audit_emit(started);
        return true;
    }

    bool stop_exam(std::uint64_t client_id, std::string* error) {
        const auto issued_context = active_exam_for(client_id);
        if (issued_context && !issued_context->programming_mode.empty() &&
            (!programming_broker_ || !programming_broker_->stop_session(programming_context(*issued_context),
                programming_lifecycle_id("stop", issued_context->session_id)))) {
            set_error(error, "CS stop was not durably acknowledged by the broker; pending work is retained");
            return false;
        }
        auto state = state_for_client(client_id);
        if (!state) {
            set_error(error, "client is not authenticated");
            return false;
        }
        std::unique_lock state_lock(state->mutex);
        if (state->stage != Stage::authenticated ||
            state->registry_id.load() == 0) {
            set_error(error, "authenticated command sequence is unavailable");
            return false;
        }
        std::unique_lock context_lock(exam_contexts_mutex_);
        const auto found_ctx = active_exam_contexts_.find(state->registry_id.load());
        if (issued_context && (found_ctx == active_exam_contexts_.end() ||
            !matches_exam_context(found_ctx->second, programming_context(*issued_context)))) {
            set_error(error, "exam context changed while stop was pending");
            return false;
        }
        if (found_ctx != active_exam_contexts_.end() && !found_ctx->second.programming_mode.empty() &&
            retained_programming_contexts_.size() >= 4096) {
            set_error(error, "retained CS context quota exhausted; completed work remains authorized");
            return false;
        }
        {
            std::scoped_lock ownership_lock(states_mutex_);
            if (!is_current_state_locked(*state)) {
                set_error(error, "exam stop connection was superseded");
                return false;
            }
        }
        if (!send_authenticated_locked(
                *state, protocol::CommandType::exam_stop,
                next_request_id_.fetch_add(1), {}, error)) {
            return false;
        }
        // Remove only after the stop command was queued successfully.  If a
        // connection is unavailable, retaining the context allows a later
        // reconnect to recover answers and receive an explicit stop.
        std::optional<exam::SessionId> stopped_session;
        if (found_ctx != active_exam_contexts_.end()) {
            if (!found_ctx->second.programming_mode.empty()) {
                found_ctx->second.programming_stopped = true;
                retained_programming_contexts_.insert_or_assign(programming_lifecycle_id("session", found_ctx->second.session_id), found_ctx->second);
            }
            stopped_session = found_ctx->second.session_id;
            active_exam_contexts_.erase(found_ctx);
        }
        context_lock.unlock();
        state_lock.unlock();
        if (stopped_session && telemetry_journal_.is_open()) {
            (void)telemetry_journal_.stop_authorization(*stopped_session);
            (void)telemetry_journal_.remove_context(*stopped_session);
        }
        return true;
    }

    bool begin_exam(std::uint64_t client_id, std::uint32_t duration_seconds,
                    std::string* error) {
        const auto issued_context = active_exam_for(client_id);
        std::optional<exam::programming::LifecycleReply> programming_begin;
        if (issued_context && !issued_context->programming_mode.empty()) {
            if (!issued_context->ready) {
                set_error(error, "CS host has not reported readiness");
                return false;
            }
            const auto policy_state = state_for_client(client_id);
            if (!policy_state || !programming_policy_current(*issued_context, policy_state->connection_id)) {
                set_error(error, "Protected CS begin blocked: verified OS application launch policy evidence is missing");
                return false;
            }
            const auto context = programming_context(*issued_context);
            if (!programming_broker_ || !programming_broker_->ready(context)) {
                set_error(error, "CS begin blocked: the broker has not confirmed the actual public runner and both languages");
                return false;
            }
            const auto duration = duration_seconds == 0 ? issued_context->programming_duration_seconds : duration_seconds;
            programming_begin = programming_broker_->begin_session(context, programming_lifecycle_id("begin", issued_context->session_id), duration);
            if (!programming_begin) {
                set_error(error, "CS begin was not durably acknowledged by the broker");
                return false;
            }
        }
        auto state = state_for_client(client_id);
        if (!state) {
            set_error(error, "client is not authenticated");
            return false;
        }
        std::scoped_lock state_lock(state->mutex);
        if (state->stage != Stage::authenticated ||
            state->registry_id.load() == 0) {
            set_error(error, "authenticated command sequence is unavailable");
            return false;
        }
        const auto registry_id = state->registry_id.load();
        std::scoped_lock context_lock(exam_contexts_mutex_);
        const auto found = active_exam_contexts_.find(registry_id);
        if (found == active_exam_contexts_.end()) {
            set_error(error, "client has no active exam session");
            return false;
        }
        auto& context = found->second;
        if (programming_begin && (!issued_context || !matches_exam_context(context, programming_context(*issued_context)))) {
            set_error(error, "CS context changed while begin was pending");
            return false;
        }
        if (programming_begin && !programming_policy_current(context, state->connection_id)) {
            set_error(error, "Protected CS begin blocked: workstation policy evidence expired while begin was pending");
            return false;
        }
        if (!context.ready) {
            set_error(error, "client is not ready to begin the exam");
            return false;
        }
        if (context.begun && context.programming_mode.empty()) {
            set_error(error, "client exam has already begun");
            return false;
        }
        {
            std::scoped_lock ownership_lock(states_mutex_);
            if (!is_current_state_locked(*state)) {
                set_error(error, "exam begin connection was superseded");
                return false;
            }
        }
        exam::ExamBeginCommand begin;
        begin.package_id = context.package_id;
        begin.candidate_id = context.candidate_id;
        begin.package_digest = context.package_digest;
        begin.client_id = context.client_id;
        begin.session_id = context.session_id;
        begin.server_start_unix_milliseconds = programming_begin ? programming_begin->server_start : unix_milliseconds_now();
        begin.duration_seconds = programming_begin ? static_cast<std::uint32_t>((programming_begin->deadline - programming_begin->server_start) / 1000) : duration_seconds;
        const auto payload = exam::encode_exam_begin_command(begin);
        if (payload.empty()) {
            set_error(error, "could not encode exam begin command");
            return false;
        }
        if (!send_authenticated_locked(
                *state, protocol::CommandType::exam_begin,
                next_request_id_.fetch_add(1), payload, error)) {
            return false;
        }
        context.begun = true;
        context.server_start_unix_milliseconds =
            begin.server_start_unix_milliseconds;
        return true;
    }

    std::vector<std::uint64_t> ready_exam_clients() const {
        std::vector<std::uint64_t> clients;
        std::scoped_lock lock(exam_contexts_mutex_);
        for (const auto& [registry_id, context] : active_exam_contexts_) {
            if (context.ready) {
                clients.push_back(registry_id);
            }
        }
        return clients;
    }

    std::vector<ExamClientState> exam_client_states() const {
        std::vector<ExamClientState> clients;
        std::scoped_lock lock(exam_contexts_mutex_);
        clients.reserve(active_exam_contexts_.size());
        for (const auto& [registry_id, context] : active_exam_contexts_) {
            clients.push_back({registry_id, context.package_id,
                               context.candidate_id, context.ready,
                               context.begun, context.programming_mode});
        }
        return clients;
    }

    bool exam_active(std::uint64_t registry_id) const {
        std::scoped_lock lock(exam_contexts_mutex_);
        return active_exam_contexts_.find(registry_id) != active_exam_contexts_.end();
    }

    bool is_client_aead(std::uint64_t client_id) const {
        const auto state = state_for_client(client_id);
        if (!state) {
            return false;
        }
        std::scoped_lock lock(state->mutex);
        return state->aead_enabled;
    }

    void set_instructor_key(std::vector<std::byte> key) {
        std::scoped_lock lock(states_mutex_);
        config_.instructor_key = std::move(key);
    }

    bool has_instructor_key() const {
        std::scoped_lock lock(states_mutex_);
        return !config_.instructor_key.empty();
    }

    void set_require_instructor_ticket(bool require) {
        std::scoped_lock lock(states_mutex_);
        config_.require_instructor_ticket = require;
    }

    bool requires_instructor_ticket() const {
        std::scoped_lock lock(states_mutex_);
        return config_.require_instructor_ticket;
    }

    bool is_exam_instructor_authorized(std::uint64_t client_id) const {
        std::scoped_lock lock(exam_contexts_mutex_);
        const auto it = active_exam_contexts_.find(client_id);
        return it != active_exam_contexts_.end() && it->second.instructor_authorized;
    }

    std::string exam_instructor_id(std::uint64_t client_id) const {
        std::scoped_lock lock(exam_contexts_mutex_);
        const auto it = active_exam_contexts_.find(client_id);
        if (it != active_exam_contexts_.end()) {
            return it->second.instructor_id;
        }
        return {};
    }

    void record_remote_session_audit(
        std::uint64_t client_id, std::string_view action,
        std::string_view result, std::string_view detail) {
        audit::Event event;
        event.category = audit::Category::session;
        event.severity = (result == "failed" || result == "denied")
                             ? audit::Severity::warning
                             : audit::Severity::info;
        event.component = "remote_session";
        event.action = std::string(action);
        event.result = std::string(result);
        event.client_id = client_id;
        if (!detail.empty()) {
            event.detail = std::string(detail);
        }
        audit_emit(std::move(event));
    }

    // Writes one server-originated audit record. Best effort: a closed or
    // failing sink never disturbs the operation being audited.
    void audit_emit(audit::Event event) {
        if (!audit_sink_.is_open()) {
            return;
        }
        audit::Record record;
        record.sequence = next_audit_sequence_.fetch_add(1);
        record.timestamp_unix_milliseconds = unix_milliseconds_now();
        record.event = std::move(event);
        (void)audit_sink_.write(record);
    }

    bool configure_uwf_fleet(std::uint64_t client_id,
                             bool checkpoint_acknowledged,
                             bool restart_requested, std::string* error) {
        // Record the operation before sending it. begin_uwf_fleet_operation
        // pins the boot identity the request is issued against, which is what a
        // later "protected" report is checked against.
        const auto operation_id = next_uwf_operation_id_.fetch_add(1);
        bool recorded = false;
        {
            // Serialize proof retirement with carrier replacement and reports.
            // An offline known client still records an operation before the
            // existing send fails; no ownership lock may extend into transport.
            std::scoped_lock ownership_lock(states_mutex_);
            recorded = registry_.begin_uwf_fleet_operation(
                client_id, operation_id, restart_requested);
        }
        if (!recorded) {
            set_error(error, "client is not known to the registry");
            return false;
        }
        control::UwfFleetConfigureRequest request;
        request.operation_id = operation_id;
        request.checkpoint_acknowledged = checkpoint_acknowledged;
        request.restart_requested = restart_requested;
        const auto payload =
            control::encode_uwf_fleet_configure_request(request);
        if (payload.empty()) {
            set_error(error, "fleet UWF request could not be encoded");
            return false;
        }
        const bool sent =
            send_command(client_id, protocol::CommandType::uwf_fleet_configure,
                         payload, error);
        audit::Event event;
        event.category = audit::Category::uwf;
        event.severity = sent ? audit::Severity::info : audit::Severity::error;
        event.component = "uwf_fleet";
        event.action = restart_requested ? "arm_and_restart" : "arm";
        event.result = sent ? "sent" : "send_failed";
        event.operation_id = operation_id;
        event.client_id = client_id;
        audit_emit(event);
        return sent;
    }

    bool broadcast_command(protocol::CommandType type,
                           std::span<const std::byte> payload,
                           std::string* error) {
        std::vector<std::shared_ptr<ConnectionState>> states;
        {
            std::scoped_lock lock(states_mutex_);
            states.reserve(client_connections_.size());
            for (const auto& [client_id, connection_id] :
                 client_connections_) {
                (void)client_id;
                const auto found = states_.find(connection_id);
                if (found != states_.end()) {
                    states.push_back(found->second);
                }
            }
        }
        if (states.empty()) {
            set_error(error, "no authenticated clients are connected");
            return false;
        }
        bool succeeded = true;
        for (const auto& state : states) {
            std::scoped_lock lock(state->mutex);
            if (state->stage != Stage::authenticated ||
                state->send_sequence ==
                    std::numeric_limits<std::uint64_t>::max()) {
                succeeded = false;
                continue;
            }
            if (!send_authenticated_locked(
                    *state, type, next_request_id_.fetch_add(1), payload,
                    nullptr)) {
                succeeded = false;
                continue;
            }
        }
        if (!succeeded) {
            set_error(error, "one or more clients rejected the broadcast");
        }
        return succeeded;
    }

    std::size_t authenticated_client_count() const noexcept {
        std::scoped_lock lock(states_mutex_);
        return client_connections_.size();
    }

    void set_pairing_window(bool open, std::string_view server_name) {
        std::string effective_name;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            // The configured room name always wins. The caller-supplied name
            // (the computer name, passed by the server app) is only a fallback
            // for when no room name has been configured.
            effective_name = server_name_.empty() ? std::string(server_name)
                                                   : server_name_;
        }
        discovery_responder_.set_pairing_beacon(open, effective_name);
        std::vector<AbandonedPairing> abandoned;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            pairing_window_open_ = open;
            if (open) {
                return;
            }
            abandoned.reserve(pending_pairings_.size());
            for (const auto& [pairing_id, record] : pending_pairings_) {
                (void)pairing_id;
                abandoned.push_back(AbandonedPairing{
                    .connection_id = record.connection_id,
                    .request_id = record.request_id,
                });
            }
            pending_pairings_.clear();
        }
        // Closing the window refuses everything it admitted; a request the
        // teacher never answered must not survive into the next session.
        refuse_abandoned(abandoned,
                         pairing::PairingRejectReason::unavailable);
    }

    bool pairing_window_open() const noexcept {
        std::scoped_lock pairing_lock(pairing_mutex_);
        return pairing_window_open_;
    }

    PairingDiscoveryStats pairing_discovery_stats() const noexcept {
        return {
            .beacon_enabled = discovery_responder_.pairing_beacon_enabled(),
            .probes_received = discovery_responder_.pairing_probes_received(),
            .beacons_sent = discovery_responder_.pairing_beacons_sent(),
        };
    }

    std::string server_name() const {
        std::scoped_lock pairing_lock(pairing_mutex_);
        return server_name_;
    }

    void set_server_name(std::string_view name) {
        const auto sanitized = discovery::sanitize_server_name(name);
        bool window_open = false;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            server_name_ = sanitized;
            window_open = pairing_window_open_;
        }
        // If the operator renames the room while the window is open, re-arm the
        // beacon so the new label is advertised without reopening it.
        if (window_open) {
            discovery_responder_.set_pairing_beacon(true, sanitized);
        }
    }

    std::vector<PairingRequest> pairing_requests() const {
        const auto now = std::chrono::steady_clock::now();
        std::vector<PairingRequest> visible;
        std::scoped_lock pairing_lock(pairing_mutex_);
        visible.reserve(pending_pairings_.size());
        for (const auto& [pairing_id, record] : pending_pairings_) {
            if (record.expires_at <= now) continue;
            const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(record.expires_at - now);
            visible.push_back(PairingRequest{
                .pairing_id = pairing_id,
                .client_uuid = record.transcript.client_uuid,
                .hostname = record.transcript.client_hostname,
                .address = record.address,
                .short_authentication_string = record.secrets.short_authentication_string,
                .seconds_remaining = static_cast<std::uint32_t>(remaining.count()),
                .stage = record.client_confirmed ? PairingRequestStage::awaiting_teacher_approval
                                                 : PairingRequestStage::awaiting_client_confirmation,
            });
        }
        std::sort(visible.begin(), visible.end(),
                  [](const PairingRequest& left, const PairingRequest& right) {
                      return left.pairing_id < right.pairing_id;
                  });
        return visible;
    }

    std::vector<PendingPairing> pending_pairings() const {
        const auto now = std::chrono::steady_clock::now();
        std::vector<PendingPairing> visible;
        std::scoped_lock pairing_lock(pairing_mutex_);
        visible.reserve(pending_pairings_.size());
        for (const auto& [pairing_id, record] : pending_pairings_) {
            if (!record.client_confirmed || record.expires_at <= now) {
                continue;
            }
            const auto remaining = std::chrono::duration_cast<
                std::chrono::seconds>(record.expires_at - now);
            visible.push_back(PendingPairing{
                .pairing_id = pairing_id,
                .client_uuid = record.transcript.client_uuid,
                .hostname = record.transcript.client_hostname,
                .address = record.address,
                .short_authentication_string =
                    record.secrets.short_authentication_string,
                .seconds_remaining =
                    static_cast<std::uint32_t>(remaining.count()),
            });
        }
        std::sort(visible.begin(), visible.end(),
                  [](const PendingPairing& left, const PendingPairing& right) {
                      return left.pairing_id < right.pairing_id;
                  });
        return visible;
    }

    bool approve_pairing(std::uint64_t pairing_id, std::string* error) {
        PendingPairingRecord record;
        std::vector<AbandonedPairing> expired;
        bool found_record = false;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            expired = take_expired_locked(std::chrono::steady_clock::now());
            const auto found = pending_pairings_.find(pairing_id);
            found_record = found != pending_pairings_.end() &&
                           found->second.client_confirmed;
            if (found_record) {
                record = std::move(found->second);
                pending_pairings_.erase(found);
            }
        }
        refuse_abandoned(expired, pairing::PairingRejectReason::timed_out);
        if (!found_record) {
            set_error(error, "pairing request is no longer pending");
            return false;
        }
        const auto client_id =
            pairing::client_id_from_uuid(record.transcript.client_uuid);
        if (!client_id) {
            set_error(error, "client UUID is not a usable identity");
            return false;
        }
        const auto server_tag = pairing::confirmation_tag(
            record.secrets, record.transcript,
            pairing::ConfirmationRole::server);
        if (!server_tag) {
            set_error(error, "pairing confirmation tag could not be computed");
            return false;
        }
        // Rotate rather than enroll: a machine that is re-imaged and pairs
        // again keeps one identity and its previous key stops working.
        auto previous = key_store_.snapshot();
        const auto key_id = key_store_.rotate(
            *client_id, record.secrets.enrolled_key, error);
        if (!key_id) {
            for (auto& entry : previous) {
                security::secure_zero(entry.key);
            }
            return false;
        }
        std::string keyring_error;
        if (!config_.keyring_path.empty() &&
            !security::save_keyring(key_store_, config_.keyring_path,
                                    config_.keyring_entropy, &keyring_error)) {
            (void)key_store_.replace(previous, nullptr);
            for (auto& entry : previous) {
                security::secure_zero(entry.key);
            }
            set_error(error, "paired key could not be persisted");
            return false;
        }
        for (auto& entry : previous) {
            security::secure_zero(entry.key);
        }
        std::vector<net::ConnectionId> stale_connections;
        {
            std::scoped_lock ownership_lock(states_mutex_);
            for (const auto& [id, state] : states_) {
                if (state->auth_key_id != 0 &&
                    state->auth_client_id == *client_id &&
                    state->auth_key_id < *key_id) {
                    stale_connections.push_back(id);
                }
            }
        }
        // IDs increase on rotation; a later approval may already own a newer key.
        // Disconnect callbacks acquire ownership/pairing locks themselves.
        for (const auto id : stale_connections) {
            dispatcher_.disconnect(id);
        }
        const pairing::PairingAccept accept{
            .key_id = *key_id,
            .server_tag = *server_tag,
        };
        const auto payload = pairing::encode_pairing_accept(accept);
        if (payload.empty()) {
            set_error(error, "pairing acceptance encoding failed");
            return false;
        }
        const auto wire = plain_frame(protocol::CommandType::pairing_accept,
                                      record.request_id, payload);
        settle_pairing_connection(record.connection_id);
        if (!dispatcher_.send(record.connection_id, wire, nullptr)) {
            set_error(error,
                      "client disconnected before it could be told the result");
            return false;
        }
        dispatcher_.record_handshake_success(record.connection_id);
        return true;
    }

    bool reject_pairing(std::uint64_t pairing_id, std::string* error) {
        net::ConnectionId connection_id = 0;
        std::uint64_t request_id = 0;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            const auto found = pending_pairings_.find(pairing_id);
            if (found == pending_pairings_.end()) {
                set_error(error, "pairing request is no longer pending");
                return false;
            }
            connection_id = found->second.connection_id;
            request_id = found->second.request_id;
            pending_pairings_.erase(found);
        }
        send_pairing_reject(connection_id, request_id,
                            pairing::PairingRejectReason::operator_declined);
        settle_pairing_connection(connection_id);
        return true;
    }

    std::size_t expire_pending_pairings() {
        std::vector<AbandonedPairing> expired;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            expired = take_expired_locked(std::chrono::steady_clock::now());
        }
        refuse_abandoned(expired, pairing::PairingRejectReason::timed_out);
        return expired.size();
    }

private:
    // Caller holds state.mutex before taking the short ownership lock. Never
    // acquire a connection/context mutex, send, disconnect or persist inside it.
    bool is_live_state_locked(const ConnectionState& state) const {
        const auto live = states_.find(state.connection_id);
        return live != states_.end() && live->second.get() == &state;
    }

    bool is_current_state_locked(const ConnectionState& state) const {
        const auto registry_id = state.registry_id.load();
        const auto mapping = client_connections_.find(registry_id);
        return is_live_state_locked(state) && state.stage == Stage::authenticated &&
            registry_id != 0 && registry_id == registry_id_for(state.hello.client_id) &&
            mapping != client_connections_.end() && mapping->second == state.connection_id;
    }

    template <typename Mutation>
    bool mutate_current_registry(ConnectionState& state, Mutation&& mutation) {
        std::scoped_lock ownership_lock(states_mutex_);
        if (!is_current_state_locked(state)) {
            return false;
        }
        return std::forward<Mutation>(mutation)(state.registry_id.load());
    }

    bool send_authenticated_locked(ConnectionState& state,
                                    protocol::CommandType type,
                                    std::uint64_t request_id,
                                    std::span<const std::byte> payload,
                                    std::string* error) {
        if (state.stage != Stage::authenticated ||
            state.send_sequence == std::numeric_limits<std::uint64_t>::max() ||
            payload.size() > protocol::kMaxCommandPayload) {
            set_error(error, "authenticated command sequence is unavailable");
            return false;
        }
        const protocol::CommandEnvelope envelope{
            .version = protocol::kCommandVersion,
            .type = type,
            .payload_bytes = static_cast<std::uint32_t>(payload.size()),
            .request_id = request_id,
        };
        std::vector<std::byte> wire;
        if (state.aead_enabled) {
            wire = control::encode_authenticated_command_aead(
                state.send_key, state.send_iv_base, envelope, state.send_sequence, payload);
        } else {
            wire = control::encode_authenticated_command(
                state.session_key, envelope, state.send_sequence, payload);
        }
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
        if (g_authenticated_send_hook) {
            g_authenticated_send_hook(type,
                [this, id = state.connection_id] { dispatcher_.disconnect(id); });
        }
#endif
        if (wire.empty() ||
            !dispatcher_.send(state.connection_id, wire, error)) {
            return false;
        }
        ++state.send_sequence;
        return true;
    }

    std::shared_ptr<ConnectionState> state_for_connection(
        net::ConnectionId id) const {
        std::scoped_lock lock(states_mutex_);
        const auto found = states_.find(id);
        return found == states_.end() ? nullptr : found->second;
    }

    std::shared_ptr<ConnectionState> state_for_client(
        std::uint64_t client_id) const {
        std::scoped_lock lock(states_mutex_);
        const auto mapping = client_connections_.find(client_id);
        if (mapping == client_connections_.end()) {
            return nullptr;
        }
        const auto found = states_.find(mapping->second);
        return found == states_.end() ? nullptr : found->second;
    }

    std::optional<ActiveExamContext> active_exam_for(
        std::uint64_t registry_id) const {
        if (registry_id == 0) {
            return std::nullopt;
        }
        std::scoped_lock lock(exam_contexts_mutex_);
        const auto found = active_exam_contexts_.find(registry_id);
        return found == active_exam_contexts_.end()
                   ? std::nullopt
                   : std::optional<ActiveExamContext>(found->second);
    }

    static bool matches_exam_context(const ActiveExamContext& context,
                                     const exam::AnswerEvent& event) noexcept {
        return context.client_id == event.client_id &&
               context.package_digest == event.package_digest &&
               context.session_id == event.session_id &&
               context.package_id == event.package_id &&
               context.candidate_id == event.candidate_id;
    }

    static bool matches_exam_context(const ActiveExamContext& context,
                                     const exam::StateRequest& request) noexcept {
        return context.client_id == request.client_id &&
               context.package_digest == request.package_digest &&
               context.session_id == request.session_id &&
               context.package_id == request.package_id &&
               context.candidate_id == request.candidate_id;
    }

    static bool matches_exam_context(
        const ActiveExamContext& context,
        const exam::ExamReadyReport& report) noexcept {
        return context.client_id == report.client_id &&
               context.package_digest == report.package_digest &&
               context.session_id == report.session_id &&
               context.package_id == report.package_id &&
               context.candidate_id == report.candidate_id;
    }

    static bool matches_exam_context(
        const ActiveExamContext& context,
        const exam::TelemetryBatch& batch) noexcept {
        return context.client_id == batch.client_id &&
               context.package_digest == batch.package_digest &&
               context.session_id == batch.session_id &&
               context.package_id == batch.package_id &&
               context.candidate_id == batch.candidate_id;
    }

    void on_bytes(net::ConnectionId id, std::vector<std::byte> bytes) {
        auto state = state_for_connection(id);
        if (!state) {
            return;
        }
        std::scoped_lock lock(state->mutex);
        if (state->stage == Stage::initial) {
            state->initial_buffer.insert(state->initial_buffer.end(),
                                         bytes.begin(), bytes.end());
            if (state->initial_buffer.size() < sizeof(std::uint32_t)) {
                return;
            }
            if (read_u32_le(state->initial_buffer) == protocol::kMagic) {
                if (state->initial_buffer.size() <
                    protocol::kConnectionPreambleBytes) {
                    return;
                }
                const auto preamble = protocol::decode_connection_preamble(
                    std::span<const std::byte>(state->initial_buffer)
                        .first(protocol::kConnectionPreambleBytes));
                if (!preamble) {
                    fail_handshake(*state, "invalid client preamble");
                    return;
                }
                if (preamble->role == protocol::ConnectionRole::diagnostic) {
                    protocol::ConnectionPreamble response;
                    response.role = protocol::ConnectionRole::server;
                    const auto probe_response =
                        protocol::encode_connection_preamble(response);
                    if (probe_response.empty() ||
                        !dispatcher_.send(state->connection_id, probe_response,
                                          nullptr)) {
                        fail_handshake(*state,
                                       "diagnostic response could not be sent");
                        return;
                    }
                    state->initial_buffer.clear();
                    state->stage = Stage::probe_complete;
                    return;
                }
                if (preamble->role != protocol::ConnectionRole::client) {
                    fail_handshake(*state, "invalid client preamble");
                    return;
                }
                state->preamble = *preamble;
                state->stage = Stage::auth_hello;
                bytes.assign(
                    state->initial_buffer.begin() +
                        protocol::kConnectionPreambleBytes,
                    state->initial_buffer.end());
            } else {
                state->stage = Stage::enrollment;
                bytes.swap(state->initial_buffer);
            }
            state->initial_buffer.clear();
        }
        if (bytes.empty()) {
            return;
        }
        std::vector<protocol::TcpFrame> frames;
        if (!state->parser.feed(bytes, frames)) {
            fail_handshake(*state, "invalid control framing");
            return;
        }
        for (const auto& frame : frames) {
            if (!process_frame(*state, frame)) {
                return;
            }
        }
    }

    bool process_frame(ConnectionState& state,
                       const protocol::TcpFrame& frame) {
        if (state.stage == Stage::enrollment) {
            if (frame.envelope.type == protocol::CommandType::pairing_hello) {
                return process_pairing_hello(state, frame);
            }
            return process_enrollment(state, frame);
        }
        if (state.stage == Stage::pairing_offered) {
            return process_pairing_confirm(state, frame);
        }
        if (state.stage == Stage::pairing_pending) {
            return process_pairing_wait(state, frame);
        }
        if (state.stage == Stage::enrollment_complete ||
            state.stage == Stage::probe_complete) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        if (state.stage == Stage::auth_hello) {
            return process_auth_hello(state, frame);
        }
        if (state.stage == Stage::auth_proof) {
            return process_auth_proof(state, frame);
        }
        if (state.stage == Stage::authenticated) {
            return process_authenticated(state, frame);
        }
        fail_handshake(state, "unexpected control-plane state");
        return false;
    }

    // Refusing a request means closing its connection, and closing a
    // connection calls back into on_disconnected, which wants pairing_mutex_.
    // So the decision is made under the lock and acted on after it is dropped.
    struct AbandonedPairing {
        net::ConnectionId connection_id = 0;
        std::uint64_t request_id = 0;
    };

    void send_pairing_reject(net::ConnectionId connection_id,
                             std::uint64_t request_id,
                             pairing::PairingRejectReason reason) {
        const auto payload = pairing::encode_pairing_reject(reason);
        if (payload.empty()) {
            return;
        }
        const auto wire = plain_frame(protocol::CommandType::pairing_reject,
                                      request_id, payload);
        (void)dispatcher_.send(connection_id, wire, nullptr);
    }

    // The client is telling us who it claims to be and offering an ephemeral
    // public key. Nothing is trusted here; the exchange only exists so both
    // machines can compute the same six-digit code for a human to compare.
    bool process_pairing_hello(ConnectionState& state,
                               const protocol::TcpFrame& frame) {
        const auto hello = pairing::decode_pairing_hello(frame.payload);
        if (!hello) {
            return refuse_pairing(
                state, frame.envelope.request_id,
                pairing::PairingRejectReason::protocol_error,
                "invalid pairing hello");
        }
        auto key_pair = pairing::EphemeralKeyPair::generate(nullptr);
        if (!key_pair || key_pair->agreement() != hello->agreement) {
            return refuse_pairing(
                state, frame.envelope.request_id,
                pairing::PairingRejectReason::protocol_error,
                "pairing key agreement is unavailable");
        }
        pairing::PairingOffer offer;
        offer.agreement = key_pair->agreement();
        const auto public_key = key_pair->public_key();
        offer.server_public_key.assign(public_key.begin(), public_key.end());
        if (!security::generate_random(offer.server_nonce)) {
            return refuse_pairing(state, frame.envelope.request_id,
                                  pairing::PairingRejectReason::unspecified,
                                  "pairing nonce generation failed");
        }
        auto transcript = pairing::make_transcript(*hello, offer);
        if (!transcript) {
            return refuse_pairing(
                state, frame.envelope.request_id,
                pairing::PairingRejectReason::protocol_error,
                "pairing transcript is malformed");
        }
        auto shared = key_pair->agree(hello->client_public_key, nullptr);
        if (!shared) {
            return refuse_pairing(
                state, frame.envelope.request_id,
                pairing::PairingRejectReason::protocol_error,
                "pairing key agreement rejected the peer key");
        }
        auto secrets = pairing::derive_pairing_secrets(*shared, *transcript);
        security::secure_zero(*shared);
        if (!secrets) {
            return refuse_pairing(state, frame.envelope.request_id,
                                  pairing::PairingRejectReason::unspecified,
                                  "pairing key derivation failed");
        }
        const auto offer_payload = pairing::encode_pairing_offer(offer);
        if (offer_payload.empty()) {
            pairing::secure_zero(*secrets);
            fail_handshake(state, "pairing offer encoding failed");
            return false;
        }

        std::uint64_t pairing_id = 0;
        std::vector<AbandonedPairing> expired;
        const char* refusal = nullptr;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            expired = take_expired_locked(std::chrono::steady_clock::now());
            if (!pairing_window_open_) {
                refusal = "pairing window is closed";
            } else if (pending_pairings_.size() >= kMaximumPendingPairings) {
                refusal = "too many pairing requests are pending";
            } else {
                pairing_id = next_pairing_id_++;
                PendingPairingRecord record;
                record.pairing_id = pairing_id;
                record.connection_id = state.connection_id;
                record.request_id = frame.envelope.request_id;
                record.address = state.source;
                record.transcript = std::move(*transcript);
                record.secrets = std::move(*secrets);
                record.expires_at =
                    std::chrono::steady_clock::now() + kPairingApprovalWindow;
                pending_pairings_.emplace(pairing_id, std::move(record));
            }
        }
        refuse_abandoned(expired, pairing::PairingRejectReason::timed_out);
        // Moving a PairingSecrets copies its digests, so the local copy still
        // holds key material whether or not the record was stored.
        pairing::secure_zero(*secrets);
        if (refusal != nullptr) {
            return refuse_pairing(state, frame.envelope.request_id,
                                  pairing::PairingRejectReason::unavailable,
                                  refusal);
        }

        const auto wire = plain_frame(protocol::CommandType::pairing_offer,
                                      frame.envelope.request_id, offer_payload);
        if (!dispatcher_.send(state.connection_id, wire, nullptr)) {
            drop_pending_pairing(pairing_id);
            return false;
        }
        state.pairing_id = pairing_id;
        state.handshake_request_id = frame.envelope.request_id;
        state.stage = Stage::pairing_offered;
        return true;
    }

    // The client's tag proves it derived the same secret from the same
    // transcript. That is not proof of identity - a man in the middle can do
    // it too - but only requests that got that far can become approvable.
    // The read-only offered view shows the SAS earlier for bilateral comparison.
    bool process_pairing_confirm(ConnectionState& state,
                                 const protocol::TcpFrame& frame) {
        if (frame.envelope.type == protocol::CommandType::heartbeat) {
            return answer_pairing_heartbeat(state, frame);
        }
        if (frame.envelope.type != protocol::CommandType::pairing_confirm ||
            frame.envelope.request_id != state.handshake_request_id) {
            fail_handshake(state, "expected pairing confirmation");
            return false;
        }
        const auto confirm = pairing::decode_pairing_confirm(frame.payload);
        bool verified = false;
        bool found_record = false;
        {
            std::scoped_lock pairing_lock(pairing_mutex_);
            const auto found = pending_pairings_.find(state.pairing_id);
            found_record = found != pending_pairings_.end();
            if (found_record) {
                verified = confirm.has_value() &&
                           pairing::verify_confirmation_tag(
                               found->second.secrets, found->second.transcript,
                               pairing::ConfirmationRole::client,
                               confirm->client_tag);
                if (verified) {
                    found->second.client_confirmed = true;
                    found->second.expires_at =
                        std::chrono::steady_clock::now() +
                        kPairingApprovalWindow;
                } else {
                    pending_pairings_.erase(found);
                }
            }
        }
        if (!found_record) {
            fail_handshake(state, "pairing request is no longer pending");
            return false;
        }
        if (!verified) {
            return refuse_pairing(
                state, frame.envelope.request_id,
                pairing::PairingRejectReason::confirmation_failed,
                "pairing confirmation did not verify");
        }
        state.stage = Stage::pairing_pending;
        return true;
    }

    // Waiting on a human. The dispatcher closes idle connections after fifteen
    // seconds, so the client keeps this one alive with heartbeats rather than
    // the server holding the timeout open for anything that connects.
    bool process_pairing_wait(ConnectionState& state,
                              const protocol::TcpFrame& frame) {
        if (state.pairing_settled.load()) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        if (frame.envelope.type != protocol::CommandType::heartbeat) {
            fail_handshake(state, "unexpected frame while pairing is pending");
            return false;
        }
        return answer_pairing_heartbeat(state, frame);
    }

    bool answer_pairing_heartbeat(ConnectionState& state,
                                  const protocol::TcpFrame& frame) {
        if (!frame.payload.empty()) {
            fail_handshake(state, "invalid pairing heartbeat");
            return false;
        }
        const auto wire = plain_frame(protocol::CommandType::heartbeat,
                                      frame.envelope.request_id, {});
        return dispatcher_.send(state.connection_id, wire, nullptr);
    }

    // Tells the client why before closing, so the machine in front of the
    // student can say something more useful than "connection lost". Must not
    // be called while pairing_mutex_ is held.
    bool refuse_pairing(ConnectionState& state, std::uint64_t request_id,
                        pairing::PairingRejectReason reason,
                        const char* detail) {
        send_pairing_reject(state.connection_id, request_id, reason);
        fail_handshake(state, detail);
        return false;
    }

    void refuse_abandoned(const std::vector<AbandonedPairing>& abandoned,
                          pairing::PairingRejectReason reason) {
        for (const auto& entry : abandoned) {
            send_pairing_reject(entry.connection_id, entry.request_id, reason);
            settle_pairing_connection(entry.connection_id);
        }
    }

    void drop_pending_pairing(std::uint64_t pairing_id) {
        std::scoped_lock pairing_lock(pairing_mutex_);
        pending_pairings_.erase(pairing_id);
    }

    void drop_pending_pairings_for(net::ConnectionId connection_id) {
        std::scoped_lock pairing_lock(pairing_mutex_);
        std::erase_if(pending_pairings_, [connection_id](const auto& entry) {
            return entry.second.connection_id == connection_id;
        });
    }

    void settle_pairing_connection(net::ConnectionId connection_id) {
        const auto state = state_for_connection(connection_id);
        if (state) {
            state->pairing_settled.store(true);
        }
    }

    std::vector<AbandonedPairing> take_expired_locked(
        std::chrono::steady_clock::time_point now) {
        std::vector<AbandonedPairing> expired;
        for (auto entry = pending_pairings_.begin();
             entry != pending_pairings_.end();) {
            if (entry->second.expires_at > now) {
                ++entry;
                continue;
            }
            expired.push_back(AbandonedPairing{
                .connection_id = entry->second.connection_id,
                .request_id = entry->second.request_id,
            });
            entry = pending_pairings_.erase(entry);
        }
        return expired;
    }

    bool process_enrollment(ConnectionState& state,
                            const protocol::TcpFrame& frame) {
        std::scoped_lock enrollment_lock(enrollment_mutex_);
        if (!enrollment_authority_ ||
            frame.envelope.type != protocol::CommandType::enrollment_request) {
            fail_handshake(state, "enrollment is disabled or malformed");
            return false;
        }
        const auto request =
            security::decode_enrollment_request(frame.payload);
        if (!request) {
            fail_handshake(state, "invalid enrollment payload");
            return false;
        }
        auto previous = key_store_.snapshot();
        std::string enrollment_error;
        if (!enrollment_authority_->accept(*request, unix_seconds_now(),
                                           key_store_, &enrollment_error)) {
            fail_handshake(state, enrollment_error);
            return false;
        }
        if (!config_.keyring_path.empty() &&
            !security::save_keyring(key_store_, config_.keyring_path,
                                    config_.keyring_entropy,
                                    &enrollment_error)) {
            (void)key_store_.replace(previous, nullptr);
            fail_handshake(state, "enrolled key could not be persisted");
            return false;
        }
        for (auto& record : previous) {
            security::secure_zero(record.key);
        }
        const auto response = encode_u32(request->key_id);
        const auto wire = plain_frame(protocol::CommandType::enrollment_accept,
                                      frame.envelope.request_id, response);
        if (!dispatcher_.send(state.connection_id, wire, nullptr)) {
            return false;
        }
        state.stage = Stage::enrollment_complete;
        dispatcher_.record_handshake_success(state.connection_id);
        return true;
    }

    bool process_auth_hello(ConnectionState& state,
                            const protocol::TcpFrame& frame) {
        if (frame.envelope.type != protocol::CommandType::auth_hello) {
            fail_handshake(state, "expected authentication hello");
            return false;
        }
        const auto hello = security::decode_auth_hello(frame.payload);
        if (!hello || !security::validate_auth_hello(*hello) ||
            hello->client_id != state.preamble.identity ||
            hello->key_id != state.preamble.key_id) {
            fail_handshake(state, "authentication identity mismatch");
            return false;
        }
        std::optional<std::vector<std::byte>> key;
        {
            std::scoped_lock ownership_lock(states_mutex_);
            if (!is_live_state_locked(state)) return false;
            // KeyStore never calls the control plane or acquires states_mutex_.
            key = key_store_.resolve(hello->client_id, hello->key_id);
            if (key) {
                state.auth_client_id = hello->client_id;
                state.auth_key_id = hello->key_id;
            }
        }
        if (!key) {
            fail_handshake(state, "unknown or revoked client key");
            return false;
        }
        state.hello = *hello;
        state.pre_shared_key = std::move(*key);
        state.challenge.unix_time_seconds = unix_seconds_now();
        if (!security::generate_random(state.challenge.server_nonce)) {
            fail_handshake(state, "challenge generation failed");
            return false;
        }
        protocol::ConnectionPreamble server_preamble;
        server_preamble.role = protocol::ConnectionRole::server;
        if ((state.preamble.flags & protocol::kPreambleFlagAead) != 0) {
            server_preamble.flags |= protocol::kPreambleFlagAead;
            state.aead_enabled = true;
        }
        auto wire = protocol::encode_connection_preamble(server_preamble);
        const auto challenge = plain_frame(
            protocol::CommandType::auth_challenge, frame.envelope.request_id,
            security::encode_auth_challenge(state.challenge));
        wire.insert(wire.end(), challenge.begin(), challenge.end());
        if (!dispatcher_.send(state.connection_id, wire, nullptr)) {
            security::secure_zero(state.pre_shared_key);
            state.pre_shared_key.clear();
            return false;
        }
        state.handshake_request_id = frame.envelope.request_id;
        state.stage = Stage::auth_proof;
        return true;
    }

    bool process_auth_proof(ConnectionState& state,
                            const protocol::TcpFrame& frame) {
        struct HandshakeKeyWiper {
            std::vector<std::byte>& key;
            ~HandshakeKeyWiper() {
                security::secure_zero(key);
                key.clear();
            }
        } key_wiper{state.pre_shared_key};
        if (frame.envelope.type != protocol::CommandType::auth_proof ||
            frame.envelope.request_id != state.handshake_request_id ||
            frame.payload.size() != security::kSha256Bytes) {
            fail_handshake(state, "unexpected authentication proof");
            return false;
        }
        auto current_key = key_store_.resolve(state.hello.client_id,
                                              state.hello.key_id);
        const bool current_key_matches = current_key &&
            security::constant_time_equal(*current_key, state.pre_shared_key);
        if (current_key) security::secure_zero(*current_key);
        if (!current_key_matches) {
            fail_handshake(state, "client key was revoked or rotated during handshake");
            return false;
        }
        auto expected = security::compute_client_proof(
            state.pre_shared_key, state.hello, state.challenge);
        if (!expected || !security::constant_time_equal(*expected,
                                                        frame.payload) ||
            !replay_protector_.accept(state.hello, unix_seconds_now())) {
            if (expected) {
                security::secure_zero(*expected);
            }
            fail_handshake(state, "authentication proof or replay rejected");
            return false;
        }
        security::secure_zero(*expected);
        auto session_key = security::derive_session_key(
            state.pre_shared_key, state.hello, state.challenge);
        if (!session_key) {
            fail_handshake(state, "session key derivation failed");
            return false;
        }
        auto server_proof = security::compute_server_proof(
            *session_key, state.hello, state.challenge);
        if (!server_proof) {
            security::secure_zero(*session_key);
            fail_handshake(state, "server proof generation failed");
            return false;
        }
        const auto wire = plain_frame(protocol::CommandType::auth_accept,
                                      state.handshake_request_id,
                                      *server_proof);
        security::secure_zero(*server_proof);
        if (!dispatcher_.send(state.connection_id, wire, nullptr)) {
            security::secure_zero(*session_key);
            return false;
        }
        state.session_key = *session_key;
        security::secure_zero(*session_key);
        if (state.aead_enabled) {
            const auto keys = control::derive_aead_session_keys(state.session_key);
            if (!keys) {
                fail_handshake(state, "AEAD session key derivation failed");
                return false;
            }
            state.send_key = keys->server_to_client_key;
            state.send_iv_base = keys->server_to_client_iv;
            state.receive_key = keys->client_to_server_key;
            state.receive_iv_base = keys->client_to_server_iv;
        }
        state.receive_sequence.reset(0);
        state.send_sequence = 0;
        const auto registry_id = registry_id_for(state.hello.client_id);

#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
        AuthPublicationRendezvous publication_rendezvous(
            state.connection_id, [this, id = state.connection_id] {
                dispatcher_.disconnect(id);
            });
#endif

        ClientRecord record;
        record.id = registry_id;
        record.hostname = fallback_hostname(registry_id);
        record.address = state.source;
        record.status = ClientStatus::online;
        record.last_seen = std::chrono::steady_clock::now();
        net::ConnectionId previous_connection = 0;
        bool live_key_matches = false;
        {
            std::scoped_lock ownership_lock(states_mutex_);
            // Auth acceptance can race transport removal. A shared in-flight
            // state is not authority to republish an already disconnected peer.
            if (!is_live_state_locked(state)) return false;
            // KeyStore's internal mutex has no path back to states_mutex_.
            auto live_key = key_store_.resolve(state.hello.client_id,
                                               state.hello.key_id);
            live_key_matches = live_key &&
                security::constant_time_equal(*live_key, state.pre_shared_key);
            if (live_key) security::secure_zero(*live_key);
            if (live_key_matches) {
                const auto previous = client_connections_.find(registry_id);
                if (previous != client_connections_.end()) {
                    previous_connection = previous->second;
                }
                state.registry_id = registry_id;
                state.stage = Stage::authenticated;
                client_connections_[registry_id] = state.connection_id;
                // Retire before publishing online state, including for registry
                // snapshot readers that do not take the ownership mutex.
                (void)registry_.demote_uwf_verification(registry_id);
                registry_.upsert(std::move(record));
            }
        }
        if (!live_key_matches) {
            fail_handshake(state, "client key was revoked or rotated during handshake");
            return false;
        }
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
        // Publication is complete, but the superseded transport is still open.
        rendezvous_auth_published(state.connection_id);
#endif
        dispatcher_.record_handshake_success(state.connection_id);
        if (previous_connection != 0 &&
            previous_connection != state.connection_id) {
            dispatcher_.disconnect(previous_connection);
        }
        if (!config_.exam_journal_path.empty()) {
            std::scoped_lock context_lock(exam_contexts_mutex_);
            const auto found_ctx = active_exam_contexts_.find(registry_id);
            if (found_ctx != active_exam_contexts_.end()) {
                send_telemetry_enable_locked(state, found_ctx->second);
            }
        }
        return true;
    }

    bool process_authenticated(ConnectionState& state,
                               const protocol::TcpFrame& frame) {
        std::string decode_error;
        std::optional<control::AuthenticatedCommand> command;
        if (state.aead_enabled) {
            command = control::decode_authenticated_command_aead(
                state.receive_key, state.receive_iv_base, frame, &decode_error);
        } else {
            command = control::decode_authenticated_command(
                state.session_key, frame, &decode_error);
        }
        if (!command || !state.receive_sequence.accept(command->sequence)) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
        RegistryMutationRendezvous mutation_rendezvous(state.connection_id,
                                                       *command);
#endif
        if (command->envelope.type == protocol::CommandType::exam_answer_event) {
            return process_exam_answer_event(state, *command);
        }
        if (command->envelope.type == protocol::CommandType::exam_programming_request) {
            return process_programming_request(state, *command);
        }
        if (command->envelope.type == protocol::CommandType::exam_state_request) {
            return process_exam_state_request(state, *command);
        }
        if (command->envelope.type == protocol::CommandType::exam_ready) {
            return process_exam_ready(state, *command);
        }
        if (command->envelope.type == protocol::CommandType::exam_telemetry_batch) {
            return process_exam_telemetry_batch(state, *command);
        }
        if (command->envelope.type == protocol::CommandType::heartbeat) {
            (void)mutate_current_registry(state, [&](std::uint64_t id) {
                return registry_.touch(id);
            });
            return true;
        }
        if (command->envelope.type == protocol::CommandType::uwf_report) {
            const auto report =
                control::decode_uwf_configure_report(command->payload);
            if (!report || !mutate_current_registry(state,
                    [&](std::uint64_t id) {
                        return registry_.set_uwf_report(id, *report);
                    })) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type ==
            protocol::CommandType::uwf_fleet_status) {
            const auto report =
                control::decode_uwf_fleet_status_report(command->payload);
            if (!report || !mutate_current_registry(state,
                    [&](std::uint64_t id) {
                        return registry_.set_uwf_fleet_status(id, *report);
                    })) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type == protocol::CommandType::audit_upload) {
            // process_authenticated runs with state.mutex already held (see
            // on_bytes), so the reply goes out through send_authenticated_locked
            // without taking the lock again.
            const auto records = audit::decode_audit_chunk(command->payload);
            if (!records) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            const auto registry_id = state.registry_id.load();
            std::uint64_t last_accepted = 0;
            if (audit_rate_limiter_.allow(registry_id,
                                          unix_milliseconds_now())) {
                if (!audit_sink_.is_open()) {
                    // No central sink is configured on this server. Acknowledge
                    // so a client does not spool forever, accepting that these
                    // records are not persisted centrally.
                    for (const auto& record : *records) {
                        last_accepted = std::max(last_accepted, record.sequence);
                    }
                } else {
                    // Records arrive in ascending sequence order. Advance the
                    // acknowledgement only past records actually written, and
                    // stop at the first failed write so the client retries from
                    // there rather than dropping records on a full disk or a
                    // failed rotation.
                    for (const auto& record : *records) {
                        if (!audit_sink_.write(record)) {
                            break;
                        }
                        last_accepted = record.sequence;
                    }
                }
            }
            // A throttled chunk, or one the sink could not accept, is
            // acknowledged with the last durably written sequence (0 if none),
            // so the client keeps the rest and retries later.
            const auto ack = audit::encode_audit_ack(last_accepted);
            if (!send_authenticated_locked(
                    state, protocol::CommandType::audit_ack,
                    command->envelope.request_id, ack, nullptr)) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type ==
            protocol::CommandType::freeze_report) {
            const auto frozen =
                control::decode_freeze_state(command->payload);
            if (!frozen || !mutate_current_registry(state,
                    [&](std::uint64_t id) {
                        return registry_.set_frozen(id, *frozen);
                    })) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type ==
            protocol::CommandType::help_request) {
            const auto help =
                control::decode_help_request(command->payload);
            if (!help || !mutate_current_registry(state,
                    [&](std::uint64_t id) {
                        return registry_.set_help_request(
                            id, help->active, help->message,
                            help->timestamp_unix_ms);
                    })) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type ==
            protocol::CommandType::wol_report) {
            const auto wol =
                control::decode_wol_report(command->payload);
            if (!wol || !mutate_current_registry(state,
                    [&](std::uint64_t id) {
                        return registry_.set_wol_report(
                            id, wol->mac, wol->support);
                    })) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type ==
            protocol::CommandType::fleet_metadata) {
            const auto metadata =
                control::decode_fleet_metadata(command->payload);
            if (!metadata || !mutate_current_registry(state,
                    [&](std::uint64_t id) {
                        return registry_.set_fleet_metadata(
                            id, metadata->client_version,
                            metadata->agent_connected);
                    })) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type == protocol::CommandType::status_report ||
            command->envelope.type == protocol::CommandType::hello) {
            const auto report = control::decode_status_report(command->payload);
            if (!report) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            ClientRecord record;
            record.id = state.registry_id.load();
            record.hostname = report->hostname;
            record.address = state.source;
            record.status = report->locked ? ClientStatus::locked
                                           : ClientStatus::online;
            record.delivery = report->delivery;
            record.latency_ms = report->latency_ms;
            record.packet_loss_per_mille = report->packet_loss_per_mille;
            record.packet_loss_sample_size = report->packet_loss_sample_size;
            record.streaming = report->streaming;
            record.snapshotting = report->snapshotting;
            record.viewing_broadcast = report->viewing_broadcast;
            record.frames_per_second = report->frames_per_second;
            record.snapshot_interval_seconds =
                report->snapshot_interval_seconds;
            record.last_seen = std::chrono::steady_clock::now();
            (void)mutate_current_registry(state, [&](std::uint64_t id) {
                record.id = id;
                registry_.upsert(std::move(record));
                return true;
            });
            return true;
        }
        if (command->envelope.type ==
            protocol::CommandType::snapshot_frame) {
            const auto snapshot =
                control::decode_snapshot_frame(command->payload);
            if (!snapshot || !mutate_current_registry(state,
                    [&](std::uint64_t id) {
                        return registry_.update_snapshot(id, *snapshot);
                    })) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
            return true;
        }
        if (command->envelope.type == protocol::CommandType::client_chat) {
            // Ignore invalid chat without dropping the authenticated connection.
            if (!command->payload.empty()) {
                const std::string_view text(
                    reinterpret_cast<const char*>(command->payload.data()),
                    command->payload.size());
                if (valid_utf8_chat(text)) {
                    record_chat(state.registry_id.load(), false, std::string(text));
                }
            }
            return true;
        }
        return true;
    }

    bool process_programming_request(ConnectionState& state, const control::AuthenticatedCommand& command) {
        using exam::programming::Operation;
        const auto request = exam::programming::decode_request(command.payload);
        if (!request || request->context.client_id != state.hello.client_id) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        {
            std::scoped_lock ownership_lock(states_mutex_);
            if (!is_current_state_locked(state)) return false;
        }
        const auto registry_id = state.registry_id.load();
        auto current = active_exam_for(registry_id);
        const bool active = current && !current->programming_mode.empty() &&
            !current->programming_stopped && matches_exam_context(*current, request->context);
        const bool recoverable = request->operation == Operation::draft || request->operation == Operation::submit ||
            request->operation == Operation::finalize || request->operation == Operation::recover;
        if (active && request->operation == Operation::ready) {
            std::scoped_lock context_lock(exam_contexts_mutex_);
            std::scoped_lock ownership_lock(states_mutex_);
            const auto found = active_exam_contexts_.find(registry_id);
            if (!is_current_state_locked(state) || found == active_exam_contexts_.end() ||
                !matches_exam_context(found->second, request->context)) return false;
            found->second.programming_policy_ready = request->workstation_policy_ready;
            found->second.programming_policy_connection = state.connection_id;
            found->second.programming_policy_checked = std::chrono::steady_clock::now();
            current = found->second;
        }
        const bool policy_current = active && programming_policy_current(*current, state.connection_id);
        const bool recovery_only = !active || (!policy_current && recoverable);
        if (active && !policy_current && (request->operation == Operation::ready || request->operation == Operation::run)) {
            const auto json = exam::programming::unavailable_response_json(*request, "workstation_policy_unavailable");
            return send_authenticated_locked(state, protocol::CommandType::exam_programming_response, command.envelope.request_id,
                std::span<const std::byte>{reinterpret_cast<const std::byte*>(json.data()), json.size()}, nullptr);
        }
        if (recovery_only && !recoverable) {
            const auto json = exam::programming::unavailable_response_json(*request, "context_unavailable");
            return send_authenticated_locked(state, protocol::CommandType::exam_programming_response, command.envelope.request_id,
                std::span<const std::byte>{reinterpret_cast<const std::byte*>(json.data()), json.size()}, nullptr);
        }
        const auto response_id = command.envelope.request_id;
        const bool queued = programming_broker_ && programming_broker_->submit(*request,
            [this, registry_id, request = *request, response_id, recovery_only](std::string json) {
                const auto response = exam::programming::parse_response_json(json, &request);
                if (!response) return;
                const auto target = state_for_client(registry_id);
                if (!target) return;
                std::scoped_lock state_lock(target->mutex);
                if (target->stage != Stage::authenticated || target->hello.client_id != request.context.client_id) return;
                const auto current_context = active_exam_for(registry_id);
                const bool same = current_context && !current_context->programming_mode.empty() &&
                    matches_exam_context(*current_context, request.context);
                const bool recovery = request.operation == Operation::draft || request.operation == Operation::submit ||
                    request.operation == Operation::finalize || request.operation == Operation::recover;
                bool retained = false;
                if (!same && recovery) {
                    std::scoped_lock context_lock(exam_contexts_mutex_);
                    const auto found = retained_programming_contexts_.find(programming_lifecycle_id("session", request.context.session_id));
                    retained = found != retained_programming_contexts_.end() && matches_exam_context(found->second, request.context);
                }
                if (!same && !(recovery && (recovery_only || retained))) return;
                {
                    std::scoped_lock ownership_lock(states_mutex_);
                    if (!is_current_state_locked(*target)) return;
                }
                (void)send_authenticated_locked(*target, protocol::CommandType::exam_programming_response, response_id,
                    std::span<const std::byte>{reinterpret_cast<const std::byte*>(response->json.data()), response->json.size()}, nullptr);
            }, recovery_only);
        if (queued) return true;
        const auto json = exam::programming::unavailable_response_json(*request, "broker_queue_unavailable");
        return send_authenticated_locked(state, protocol::CommandType::exam_programming_response, response_id,
            std::span<const std::byte>{reinterpret_cast<const std::byte*>(json.data()), json.size()}, nullptr);
    }

    bool process_exam_answer_event(
        ConnectionState& state, const control::AuthenticatedCommand& command) {
        std::string decode_error;
        const auto event = exam::decode_answer_event(command.payload,
                                                     &decode_error);
        // The client id is authenticated by the handshake, but the complete
        // exam tuple is server-issued.  Never accept an event merely because
        // its embedded client id matches the socket identity.
        const auto context = active_exam_for(state.registry_id.load());
        if (!event || !context || !context->programming_mode.empty() || event->client_id != state.hello.client_id ||
            !matches_exam_context(*context, *event)) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }

        exam::AppendOutcome outcome;
        if (exam_journal_.is_open()) {
            outcome = exam_journal_.append(*event, &decode_error);
        } else {
            outcome.status = exam::AppendStatus::unavailable;
            outcome.ack.status = exam::AnswerAckStatus::unavailable;
            outcome.ack.session_id = event->session_id;
            outcome.ack.sequence = event->sequence;
            outcome.ack.server_time_unix_milliseconds =
                unix_milliseconds_now();
        }
        const auto ack = exam::encode_answer_ack(outcome.ack);
        if (ack.empty() || !send_authenticated_locked(
                                state, protocol::CommandType::exam_answer_ack,
                                command.envelope.request_id, ack, nullptr)) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        return true;
    }

    bool process_exam_state_request(
        ConnectionState& state, const control::AuthenticatedCommand& command) {
        const auto request = exam::decode_state_request(command.payload);
        const auto context = active_exam_for(state.registry_id.load());
        if (!request || !context || !context->programming_mode.empty() || request->client_id != state.hello.client_id ||
            !matches_exam_context(*context, *request) ||
            !exam_journal_.is_open()) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        std::string state_error;
        const auto response = exam_journal_.state(*request, &state_error);
        if (!response) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        const auto payloads = exam::encode_state_response_chunks(*response);
        if (payloads.empty()) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        for (const auto& payload : payloads) {
            if (!send_authenticated_locked(
                    state, protocol::CommandType::exam_state_response,
                    command.envelope.request_id, payload, nullptr)) {
                dispatcher_.disconnect(state.connection_id);
                return false;
            }
        }
        return true;
    }

    bool process_exam_ready(
        ConnectionState& state, const control::AuthenticatedCommand& command) {
        const auto report = exam::decode_exam_ready_report(command.payload);
        // Same discipline as answer events: the socket identity is
        // authenticated, but the full exam tuple is server-issued, so a report
        // is only honored when it matches this client's active context.
        const auto context = active_exam_for(state.registry_id.load());
        if (!report || !context || report->client_id != state.hello.client_id ||
            !matches_exam_context(*context, *report)) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }
        {
            std::scoped_lock lock(exam_contexts_mutex_);
            const auto found =
                active_exam_contexts_.find(state.registry_id.load());
            if (found != active_exam_contexts_.end()) {
                found->second.ready = true;
            }
        }
        return true;
    }

    bool process_exam_telemetry_batch(
        ConnectionState& state, const control::AuthenticatedCommand& command) {
        std::string decode_error;
        const auto batch = exam::decode_telemetry_batch(command.payload, &decode_error);
        if (!batch) {
            dispatcher_.disconnect(state.connection_id);
            return false;
        }

        const auto now = telemetry_clock_now();
        auto context = active_exam_for(state.registry_id.load());
        const bool context_matches = context.has_value() &&
            batch->client_id == state.hello.client_id &&
            matches_exam_context(*context, *batch) &&
            telemetry_is_eligible(context->telemetry, now);

        if (!context_matches || !exam::validate_telemetry_batch(*batch)) {
            exam::TelemetryAck rejected_ack;
            rejected_ack.session_id = batch->session_id;
            rejected_ack.producer_id = batch->producer_id;
            rejected_ack.sequence = batch->sequence;
            rejected_ack.batch_hash = exam::compute_telemetry_batch_hash(*batch).value_or(security::Sha256Digest{});
            rejected_ack.server_time_unix_milliseconds = now.wall_ms;
            rejected_ack.status = exam::TelemetryAckStatus::rejected;
            const auto ack_payload = exam::encode_telemetry_ack(rejected_ack);
            if (!ack_payload.empty()) {
                send_authenticated_locked(state, protocol::CommandType::exam_telemetry_ack,
                                          command.envelope.request_id, ack_payload, nullptr);
            }
            return true;
        }

        if (!telemetry_rate_limiter_.allow(state.registry_id.load(), now.wall_ms)) {
            exam::TelemetryAck unavail_ack;
            unavail_ack.session_id = batch->session_id;
            unavail_ack.producer_id = batch->producer_id;
            unavail_ack.sequence = batch->sequence;
            unavail_ack.batch_hash = exam::compute_telemetry_batch_hash(*batch).value_or(security::Sha256Digest{});
            unavail_ack.server_time_unix_milliseconds = now.wall_ms;
            unavail_ack.status = exam::TelemetryAckStatus::unavailable;
            const auto ack_payload = exam::encode_telemetry_ack(unavail_ack);
            if (!ack_payload.empty()) {
                send_authenticated_locked(state, protocol::CommandType::exam_telemetry_ack,
                                          command.envelope.request_id, ack_payload, nullptr);
            }
            return true;
        }

        bool enqueued = false;
        {
            std::unique_lock queue_lock(telemetry_queue_mutex_, std::try_to_lock);
            if (queue_lock.owns_lock() && telemetry_worker_running_ &&
                telemetry_queue_.size() < kMaximumQueuedTelemetryBatches) {
                telemetry_queue_.push_back(TelemetryWorkItem{
                    state.registry_id.load(),
                    state.connection_id,
                    command.envelope.request_id,
                    *batch
                });
                telemetry_queue_cv_.notify_one();
                enqueued = true;
            }
        }

        if (!enqueued) {
            exam::TelemetryAck unavail_ack;
            unavail_ack.session_id = batch->session_id;
            unavail_ack.producer_id = batch->producer_id;
            unavail_ack.sequence = batch->sequence;
            unavail_ack.batch_hash = exam::compute_telemetry_batch_hash(*batch).value_or(security::Sha256Digest{});
            unavail_ack.server_time_unix_milliseconds = now.wall_ms;
            unavail_ack.status = exam::TelemetryAckStatus::unavailable;
            const auto ack_payload = exam::encode_telemetry_ack(unavail_ack);
            if (!ack_payload.empty()) {
                send_authenticated_locked(state, protocol::CommandType::exam_telemetry_ack,
                                          command.envelope.request_id, ack_payload, nullptr);
            }
            return true;
        }

        return true;
    }

    void fail_handshake(ConnectionState& state, std::string detail) {
        security::secure_zero(state.pre_shared_key);
        state.pre_shared_key.clear();
        dispatcher_.record_handshake_failure(state.connection_id,
                                             std::move(detail));
    }

    void on_disconnected(net::ConnectionId id) {
        std::shared_ptr<ConnectionState> state;
        {
            std::scoped_lock lock(states_mutex_);
            const auto found = states_.find(id);
            if (found == states_.end()) {
                return;
            }
            state = found->second;
            states_.erase(found);
            const auto registry_id = state->registry_id.load();
            if (registry_id != 0) {
                const auto mapping = client_connections_.find(
                    registry_id);
                // Act only when this disconnect still owns the registry
                // mapping. On a reconnect the replacement connection has
                // already claimed it and may have reported a fresh
                // current-session UWF proof; a late disconnect from the
                // superseded connection must not mark the client offline or
                // retire that new proof. The registry update stays under
                // states_mutex_ so a replacement handshake cannot claim the
                // mapping between this ownership check and the demotion.
                if (mapping != client_connections_.end() &&
                    mapping->second == id) {
                    client_connections_.erase(mapping);
                    (void)registry_.set_status(registry_id,
                                               ClientStatus::offline);
                    (void)registry_.demote_uwf_verification(registry_id);
                }
            }
        }
        drop_pending_pairings_for(id);
    }

public:
    ClientRegistry& registry_;
    security::KeyStore& key_store_;
    ServerControlPlaneConfig config_;
    std::unique_ptr<ProgrammingBroker> programming_broker_;
    std::unordered_map<std::string, ActiveExamContext> retained_programming_contexts_;
    // This journal is server-owned and intentionally never placed under a
    // client freeze/UWF overlay. It remains authoritative across reconnects.
    exam::AnswerJournal exam_journal_;
    ExamTelemetryJournal telemetry_journal_;
    std::thread telemetry_worker_;
    std::mutex telemetry_queue_mutex_;
    std::condition_variable telemetry_queue_cv_;
    std::deque<TelemetryWorkItem> telemetry_queue_;
    bool telemetry_worker_running_ = false;
    static constexpr std::size_t kMaximumQueuedTelemetryBatches = 64;
    TelemetryRateLimiter telemetry_rate_limiter_;
    // Central audit sink. Distinct from the answer journal and from telemetry:
    // it records that NSTU activity happened, never exam or answer content.
    audit::Sink audit_sink_;
    audit::UploadRateLimiter audit_rate_limiter_;
    std::atomic<std::uint64_t> next_audit_sequence_ = 1;
    discovery::AuthenticatedDiscoveryResponder discovery_responder_;
    net::IocpDispatcher dispatcher_;
    security::ReplayProtector replay_protector_;
    std::unique_ptr<security::EnrollmentAuthority> enrollment_authority_;
    std::mutex enrollment_mutex_;
    mutable std::mutex pairing_mutex_;
    std::unordered_map<std::uint64_t, PendingPairingRecord> pending_pairings_;
    bool pairing_window_open_ = false;
    // Operator-facing room label advertised on the pairing beacon. Guarded by
    // pairing_mutex_ alongside the window flag. A display hint, never a
    // credential: sanitized to the discovery name bound, empty means "not set".
    std::string server_name_;
    std::uint64_t next_pairing_id_ = 1;
    // Per-client chat transcript for the teacher UI. A display convenience,
    // bounded so a long lesson cannot grow it without limit. Never holds exam
    // or answer content, which stay in the journal and audit sink.
    mutable std::mutex chat_mutex_;
    std::unordered_map<std::uint64_t, std::vector<ChatMessage>> chat_history_;
    void record_chat(std::uint64_t id, bool from_teacher, std::string text) {
        if (text.empty()) {
            return;
        }
        std::scoped_lock lock(chat_mutex_);
        auto& log = chat_history_[id];
        log.push_back(ChatMessage{from_teacher, std::move(text)});
        constexpr std::size_t kMaxChatEntries = 200;
        if (log.size() > kMaxChatEntries) {
            log.erase(log.begin(),
                      log.begin() + (log.size() - kMaxChatEntries));
        }
    }
    std::vector<ChatMessage> chat_snapshot(std::uint64_t id) const {
        std::scoped_lock lock(chat_mutex_);
        const auto it = chat_history_.find(id);
        return it == chat_history_.end() ? std::vector<ChatMessage>{}
                                         : it->second;
    }
    std::unordered_map<std::uint64_t, std::size_t> chat_counts() const {
        std::scoped_lock lock(chat_mutex_);
        std::unordered_map<std::uint64_t, std::size_t> counts;
        counts.reserve(chat_history_.size());
        for (const auto& [id, log] : chat_history_) {
            std::size_t inbound = 0;
            for (const auto& message : log) {
                if (!message.from_teacher) {
                    ++inbound;
                }
            }
            if (inbound != 0) {
                counts.emplace(id, inbound);
            }
        }
        return counts;
    }
    bool set_broadcast_mode(control::DemonstrationMode mode, bool lock_input,
                            std::string* error) {
        if (static_cast<std::uint8_t>(mode) >
            static_cast<std::uint8_t>(control::DemonstrationMode::follow_along)) {
            set_error(error, "invalid demonstration mode");
            return false;
        }
        const control::BroadcastModeMessage msg{
            .mode = mode,
            .lock_input = lock_input,
        };
        const auto payload = control::encode_broadcast_mode(msg);
        if (payload.empty()) {
            set_error(error, "failed to encode demonstration mode payload");
            return false;
        }
        {
            std::scoped_lock lock(broadcast_mode_mutex_);
            broadcast_mode_ = msg;
        }
        return broadcast_command(protocol::CommandType::host_broadcast_mode,
                                 payload, error);
    }
    control::BroadcastModeMessage broadcast_mode() const {
        std::scoped_lock lock(broadcast_mode_mutex_);
        return broadcast_mode_;
    }
    bool stop_host_broadcast(std::string* error) {
        {
            std::scoped_lock lock(broadcast_mode_mutex_);
            broadcast_mode_.lock_input = false;
        }
        return broadcast_command(
            protocol::CommandType::host_broadcast_stop, {}, error);
    }
    mutable std::mutex broadcast_mode_mutex_;
    control::BroadcastModeMessage broadcast_mode_{};
    mutable std::mutex states_mutex_;
    mutable std::mutex exam_contexts_mutex_;
    std::unordered_map<net::ConnectionId,
                       std::shared_ptr<ConnectionState>> states_;
    std::unordered_map<std::uint64_t, net::ConnectionId> client_connections_;
    std::unordered_map<std::uint64_t, ActiveExamContext>
        active_exam_contexts_;
    std::atomic<std::uint64_t> next_request_id_ = 1;
    // Fleet operation ids must be non-zero, so this counter starts at 1 and only
    // ever increases. Every fleet status report is matched back to an operation
    // by this id.
    std::atomic<std::uint64_t> next_uwf_operation_id_ = 1;
};

ServerControlPlane::ServerControlPlane(ClientRegistry& registry,
                                       security::KeyStore& key_store)
    : impl_(std::make_unique<Impl>(registry, key_store)) {}

ServerControlPlane::~ServerControlPlane() = default;

bool ServerControlPlane::start(ServerControlPlaneConfig config,
                               std::string* error) {
    return impl_->start(std::move(config), error);
}

void ServerControlPlane::stop() noexcept { impl_->stop(); }

void ServerControlPlane::set_pairing_window(bool open,
                                            std::string_view server_name) {
    impl_->set_pairing_window(open, server_name);
}

bool ServerControlPlane::pairing_window_open() const noexcept {
    return impl_->pairing_window_open();
}

PairingDiscoveryStats
ServerControlPlane::pairing_discovery_stats() const noexcept {
    return impl_->pairing_discovery_stats();
}

std::string ServerControlPlane::server_name() const {
    return impl_->server_name();
}

void ServerControlPlane::set_server_name(std::string_view name) {
    impl_->set_server_name(name);
}

std::vector<PendingPairing> ServerControlPlane::pending_pairings() const {
    return impl_->pending_pairings();
}

std::vector<PairingRequest> ServerControlPlane::pairing_requests() const {
    return impl_->pairing_requests();
}

bool ServerControlPlane::approve_pairing(std::uint64_t pairing_id,
                                         std::string* error) {
    return impl_->approve_pairing(pairing_id, error);
}

bool ServerControlPlane::reject_pairing(std::uint64_t pairing_id,
                                        std::string* error) {
    return impl_->reject_pairing(pairing_id, error);
}

std::size_t ServerControlPlane::expire_pending_pairings() {
    return impl_->expire_pending_pairings();
}

bool ServerControlPlane::send_command(std::uint64_t client_id,
                                      protocol::CommandType type,
                                      std::span<const std::byte> payload,
                                      std::string* error) {
    return impl_->send_command(client_id, type, payload, error);
}

bool ServerControlPlane::set_locked(std::uint64_t client_id, bool locked,
                                    std::string* error) {
    return send_command(client_id, locked ? protocol::CommandType::lock
                                          : protocol::CommandType::unlock,
                        {}, error);
}

bool ServerControlPlane::set_frozen(std::uint64_t client_id, bool frozen,
                                    std::string* error) {
    const auto payload = control::encode_freeze_state(frozen);
    return send_command(client_id, protocol::CommandType::freeze_set,
                        payload, error);
}

bool ServerControlPlane::resolve_help_request(std::uint64_t client_id,
                                              std::string* error) {
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    const auto payload = control::encode_help_ack(control::HelpAckMessage{
        .resolved = true,
        .timestamp_unix_ms = now_ms,
    });
    (void)impl_->registry_.set_help_request(client_id, false, "", 0);
    return send_command(client_id, protocol::CommandType::help_ack,
                        payload, error);
}

bool ServerControlPlane::launch_url(std::uint64_t client_id, const std::string& url,
                                    std::string* error) {
    if (!url::is_valid_launch_url(url, error)) {
        return false;
    }
    const auto payload = control::encode_launch_url(control::LaunchUrlMessage{
        .url = url,
    });
    if (payload.empty()) {
        if (error != nullptr) {
            *error = "Failed to encode launch URL payload.";
        }
        return false;
    }
    return send_command(client_id, protocol::CommandType::launch_url,
                        payload, error);
}

bool ServerControlPlane::power_action(std::uint64_t client_id,
                                     control::PowerActionKind action,
                                     bool force,
                                     OperatorRole caller_role,
                                     std::string* error) {
    const char* action_name = (action == control::PowerActionKind::reboot)
        ? "power_reboot" : "power_shutdown";

    if (exam_active(client_id)) {
        if (error != nullptr) {
            *error = "Cannot execute power action: exam active on client.";
        }
        record_remote_session_audit(client_id, action_name, "denied",
                                    "exam active on client");
        return false;
    }

    const auto required_action = (action == control::PowerActionKind::reboot)
        ? OperatorAction::reboot_client
        : OperatorAction::shutdown_client;
    if (!is_action_permitted(caller_role, required_action)) {
        if (error != nullptr) {
            *error = "Caller role is not authorized for power actions.";
        }
        record_remote_session_audit(client_id, action_name, "denied",
                                    "unauthorized role");
        return false;
    }

    if (force && caller_role != OperatorRole::technician &&
        caller_role != OperatorRole::developer) {
        if (error != nullptr) {
            *error = "Forced power action requires Technician or Developer role.";
        }
        record_remote_session_audit(client_id, action_name, "denied",
                                    "forced power action unauthorized");
        return false;
    }

    const auto payload = control::encode_power_action(control::PowerActionMessage{
        .action = action,
        .force = force,
    });
    if (payload.empty()) {
        if (error != nullptr) {
            *error = "Failed to encode power action payload.";
        }
        return false;
    }

    const bool sent = send_command(client_id, protocol::CommandType::power_action,
                                   payload, error);
    record_remote_session_audit(client_id, action_name,
                                sent ? "dispatched" : "failed",
                                sent ? (force ? "force" : "graceful")
                                     : (error != nullptr ? *error : "unknown error"));
    return sent;
}

bool ServerControlPlane::wake_client(std::uint64_t client_id,
                                     OperatorRole caller_role,
                                     std::string* error) {
    if (exam_active(client_id)) {
        if (error != nullptr) {
            *error = "Cannot execute Wake-on-LAN: exam active on client.";
        }
        record_remote_session_audit(client_id, "wake_on_lan", "denied",
                                    "exam active on client");
        return false;
    }

    if (!is_action_permitted(caller_role, OperatorAction::wake_on_lan)) {
        if (error != nullptr) {
            *error = "Caller role is not authorized for Wake-on-LAN.";
        }
        record_remote_session_audit(client_id, "wake_on_lan", "denied",
                                    "unauthorized role");
        return false;
    }

    const auto clients = impl_->registry_.snapshot();
    const auto it = std::find_if(clients.begin(), clients.end(),
                                 [client_id](const ClientRecord& r) {
                                     return r.id == client_id;
                                 });
    if (it == clients.end()) {
        if (error != nullptr) {
            *error = "Client not found in registry.";
        }
        record_remote_session_audit(client_id, "wake_on_lan", "failed",
                                    "client not found");
        return false;
    }

    if (it->status == ClientStatus::online || it->status == ClientStatus::locked) {
        if (error != nullptr) {
            *error = "Client is already online.";
        }
        record_remote_session_audit(client_id, "wake_on_lan", "ignored",
                                    "client is already online");
        return false;
    }

    if (it->wol_support == net::WolSupportState::unsupported) {
        if (error != nullptr) {
            *error = "Wake-on-LAN is not supported by client hardware.";
        }
        record_remote_session_audit(client_id, "wake_on_lan", "denied",
                                    "hardware unsupported");
        return false;
    }

    if (it->mac_address.empty()) {
        if (error != nullptr) {
            *error = "Cannot wake client: MAC address is unknown.";
        }
        record_remote_session_audit(client_id, "wake_on_lan", "failed",
                                    "missing MAC address");
        return false;
    }

    const auto mac = net::parse_mac_address(it->mac_address);
    if (!mac) {
        if (error != nullptr) {
            *error = "Invalid client MAC address recorded in registry.";
        }
        record_remote_session_audit(client_id, "wake_on_lan", "failed",
                                    "invalid MAC address");
        return false;
    }

    const bool dispatched = net::send_wake_on_lan_packet(*mac, {}, error);
    record_remote_session_audit(client_id, "wake_on_lan",
                                dispatched ? "dispatched" : "failed",
                                dispatched ? it->mac_address
                                           : (error != nullptr ? *error : "broadcast failed"));
    return dispatched;
}

bool ServerControlPlane::distribute_file(std::uint64_t client_id,
                                         const std::filesystem::path& file_path,
                                         OperatorRole caller_role,
                                         std::string* error) {
    if (exam_active(client_id)) {
        if (error != nullptr) {
            *error = "Cannot distribute file: exam active on client.";
        }
        record_remote_session_audit(client_id, "distribute_file", "denied",
                                    "exam active on client");
        return false;
    }

    if (!is_action_permitted(caller_role, OperatorAction::distribute_file)) {
        if (error != nullptr) {
            *error = "Caller role is not authorized for file distribution.";
        }
        record_remote_session_audit(client_id, "distribute_file", "denied",
                                    "unauthorized role");
        return false;
    }

    const auto clients = impl_->registry_.snapshot();
    const auto it = std::find_if(clients.begin(), clients.end(),
                                 [client_id](const ClientRecord& r) {
                                     return r.id == client_id;
                                 });
    if (it == clients.end()) {
        if (error != nullptr) {
            *error = "Client not found in registry.";
        }
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "client not found");
        return false;
    }

    if (it->status == ClientStatus::offline) {
        if (error != nullptr) {
            *error = "Cannot distribute file: client is offline.";
        }
        record_remote_session_audit(client_id, "distribute_file", "ignored",
                                    "client is offline");
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(file_path, ec) || !std::filesystem::is_regular_file(file_path, ec)) {
        if (error != nullptr) {
            *error = "File does not exist or is not a regular file.";
        }
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "file not found or not regular");
        return false;
    }

    const auto file_size = std::filesystem::file_size(file_path, ec);
    if (ec || file_size > file_dist::kMaxFileSize) {
        if (error != nullptr) {
            *error = "File size exceeds maximum distribution limit of 64 MiB.";
        }
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "file exceeds maximum limit");
        return false;
    }

    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) {
        if (error != nullptr) {
            *error = "Unable to open file for reading.";
        }
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "unable to open file");
        return false;
    }

    std::vector<std::uint8_t> buffer(static_cast<std::size_t>(file_size));
    if (file_size > 0) {
        file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(file_size));
        if (!file) {
            if (error != nullptr) {
                *error = "Failed to read complete file data.";
            }
            record_remote_session_audit(client_id, "distribute_file", "failed",
                                        "read failure");
            return false;
        }
    }

    const auto digest = security::sha256(std::as_bytes(std::span(buffer)));
    if (!digest.has_value()) {
        if (error != nullptr) {
            *error = "Failed to compute SHA-256 digest of file.";
        }
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "sha256 calculation failure");
        return false;
    }

    const std::string filename = file_dist::sanitize_filename(file_path.filename().string());
    if (!file_dist::is_safe_filename(filename)) {
        if (error != nullptr) {
            *error = "Filename cannot be sanitized to a safe name.";
        }
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "unsafe filename");
        return false;
    }

    static std::atomic<std::uint64_t> s_file_session_counter{1};
    const std::uint64_t session_id = s_file_session_counter.fetch_add(1);

    // 1. Send start message
    const auto start_payload = file_dist::encode_file_dist_start(file_dist::FileDistStartMessage{
        .session_id = session_id,
        .file_size = file_size,
        .sha256 = *digest,
        .filename = filename,
    });
    if (start_payload.empty()) {
        if (error != nullptr) {
            *error = "Failed to encode file distribution start message.";
        }
        return false;
    }

    if (!send_command(client_id, protocol::CommandType::file_dist_start,
                      std::as_bytes(std::span(start_payload)), error)) {
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "send start failed");
        return false;
    }

    // 2. Stream chunks
    std::size_t offset = 0;
    while (offset < buffer.size()) {
        const std::size_t chunk_len = std::min(file_dist::kMaxChunkSize, buffer.size() - offset);
        std::vector<std::uint8_t> chunk_data(buffer.begin() + offset, buffer.begin() + offset + chunk_len);
        const auto chunk_payload = file_dist::encode_file_dist_chunk(file_dist::FileDistChunkMessage{
            .session_id = session_id,
            .offset = static_cast<std::uint64_t>(offset),
            .data = std::move(chunk_data),
        });

        if (!send_command(client_id, protocol::CommandType::file_dist_chunk,
                          std::as_bytes(std::span(chunk_payload)), error)) {
            record_remote_session_audit(client_id, "distribute_file", "failed",
                                        "send chunk failed");
            return false;
        }
        offset += chunk_len;
    }

    // 3. Send finish message
    const auto finish_payload = file_dist::encode_file_dist_finish(file_dist::FileDistFinishMessage{
        .session_id = session_id,
    });
    if (!send_command(client_id, protocol::CommandType::file_dist_finish,
                      std::as_bytes(std::span(finish_payload)), error)) {
        record_remote_session_audit(client_id, "distribute_file", "failed",
                                    "send finish failed");
        return false;
    }

    record_remote_session_audit(client_id, "distribute_file", "dispatched",
                                filename + " (" + std::to_string(file_size) + " bytes)");
    return true;
}

bool ServerControlPlane::configure_uwf(
    std::uint64_t client_id, bool checkpoint_acknowledged,
    std::string* error) {
    const auto payload =
        control::encode_uwf_configure_request(checkpoint_acknowledged);
    return send_command(client_id, protocol::CommandType::uwf_configure,
                        payload, error);
}

bool ServerControlPlane::configure_uwf_fleet(
    std::uint64_t client_id, bool checkpoint_acknowledged,
    bool restart_requested, std::string* error) {
    return impl_->configure_uwf_fleet(client_id, checkpoint_acknowledged,
                                      restart_requested, error);
}

bool ServerControlPlane::set_streaming(std::uint64_t client_id, bool enabled,
                                       std::uint8_t frames_per_second,
                                       std::string* error) {
    if (!enabled) {
        return send_command(client_id, protocol::CommandType::stop_stream, {},
                            error);
    }
    const auto payload =
        control::encode_start_stream_request(frames_per_second);
    if (payload.empty()) {
        set_error(error, "stream frame rate must be between 5 and 15 fps");
        return false;
    }
    return send_command(client_id, protocol::CommandType::start_stream,
                        payload, error);
}

bool ServerControlPlane::set_snapshots(std::uint64_t client_id, bool enabled,
                                       std::uint16_t interval_seconds,
                                       std::string* error) {
    if (!enabled) {
        return send_command(client_id,
                            protocol::CommandType::stop_snapshots, {}, error);
    }
    const auto payload = control::encode_snapshot_schedule(interval_seconds);
    if (payload.empty()) {
        set_error(error, "snapshot interval must be between 5 and 10 seconds");
        return false;
    }
    return send_command(client_id, protocol::CommandType::start_snapshots,
                        payload, error);
}

bool ServerControlPlane::send_overlay_stroke(
    std::uint64_t client_id, const control::OverlayStroke& stroke,
    std::string* error) {
    const auto payload = control::encode_overlay_stroke(stroke);
    if (payload.empty()) {
        set_error(error, "invalid overlay stroke");
        return false;
    }
    return send_command(client_id, protocol::CommandType::overlay_stroke,
                        payload, error);
}

bool ServerControlPlane::send_overlay_erase(
    std::uint64_t client_id, const control::OverlayStroke& stroke,
    std::string* error) {
    const auto payload = control::encode_overlay_stroke(stroke);
    if (payload.empty()) {
        set_error(error, "invalid overlay erase path");
        return false;
    }
    return send_command(client_id, protocol::CommandType::overlay_erase,
                        payload, error);
}

bool ServerControlPlane::clear_overlay(std::uint64_t client_id,
                                       std::string* error) {
    return send_command(client_id, protocol::CommandType::overlay_clear, {},
                        error);
}

bool ServerControlPlane::broadcast_host_snapshot(
    const control::SnapshotFrame& frame, std::string* error) {
    const auto payload = control::encode_snapshot_frame(frame);
    if (payload.empty()) {
        set_error(error, "invalid host snapshot");
        return false;
    }
    return impl_->broadcast_command(protocol::CommandType::host_snapshot,
                                    payload, error);
}

bool ServerControlPlane::set_broadcast_mode(control::DemonstrationMode mode,
                                            bool lock_input,
                                            std::string* error) {
    return impl_->set_broadcast_mode(mode, lock_input, error);
}

control::BroadcastModeMessage ServerControlPlane::broadcast_mode() const {
    return impl_->broadcast_mode();
}

bool ServerControlPlane::stop_host_broadcast(std::string* error) {
    return impl_->stop_host_broadcast(error);
}

bool ServerControlPlane::request_keyframe(std::uint64_t client_id,
                                          std::string* error) {
    return send_command(client_id, protocol::CommandType::keyframe_request, {},
                        error);
}

bool ServerControlPlane::send_chat(std::uint64_t client_id,
                                   std::string_view utf8_message,
                                   std::string* error) {
    if (utf8_message.empty() || utf8_message.size() > 4096) {
        set_error(error, "chat message is empty or too long");
        return false;
    }
    if (!valid_utf8_chat(utf8_message)) {
        set_error(error, "chat message is not valid UTF-8");
        return false;
    }
    const auto payload = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(utf8_message.data()),
        utf8_message.size());
    if (!send_command(client_id, protocol::CommandType::chat, payload,
                      error)) {
        return false;
    }
    impl_->record_chat(client_id, true, std::string(utf8_message));
    return true;
}

std::vector<ChatMessage> ServerControlPlane::chat_history(
    std::uint64_t client_id) const {
    return impl_->chat_snapshot(client_id);
}

std::unordered_map<std::uint64_t, std::size_t>
ServerControlPlane::chat_message_counts() const {
    return impl_->chat_counts();
}

bool ServerControlPlane::start_remote_control(std::uint64_t client_id,
                                              std::string* error) {
    if (exam_active(client_id)) {
        set_error(error, "remote control is blocked while an exam is active");
        return false;
    }
    return send_command(client_id, protocol::CommandType::remote_start, {},
                        error);
}

bool ServerControlPlane::send_remote_input(
    std::uint64_t client_id, const wire::RemoteInputPacket& packet,
    std::string* error) {
    if (exam_active(client_id)) {
        set_error(error, "remote control is blocked while an exam is active");
        return false;
    }
    if ((packet.input_type !=
             static_cast<std::uint8_t>(wire::RemoteInputType::mouse) &&
         packet.input_type !=
             static_cast<std::uint8_t>(wire::RemoteInputType::keyboard)) ||
        packet.reserved != 0) {
        set_error(error, "invalid remote input packet");
        return false;
    }
    std::vector<std::byte> payload(sizeof(packet));
    std::memcpy(payload.data(), &packet, sizeof(packet));
    return send_command(client_id, protocol::CommandType::remote_input,
                        payload, error);
}

bool ServerControlPlane::stop_remote_control(std::uint64_t client_id,
                                              std::string* error) {
    return send_command(client_id, protocol::CommandType::remote_end, {},
                        error);
}

bool ServerControlPlane::launch_exam(
    std::uint64_t client_id, const ExamLaunchRequest& request,
    std::string* error) {
    return impl_->launch_exam(client_id, request, error);
}

bool ServerControlPlane::launch_exam(
    std::uint64_t client_id, const ExamLaunchRequest& request,
    const exam::auth::InstructorAuthorizationTicket& ticket,
    std::string* error) {
    return impl_->launch_exam(client_id, request, ticket, error);
}

bool ServerControlPlane::start_exam(
    std::uint64_t client_id, const exam::ExamStartRequest& request,
    std::string* error) {
    return impl_->start_exam(client_id, request, error);
}

bool ServerControlPlane::start_exam(
    std::uint64_t client_id, const exam::ExamStartRequest& request,
    const exam::auth::InstructorAuthorizationTicket& ticket,
    std::string* error) {
    return impl_->start_exam(client_id, request, ticket, error);
}

void ServerControlPlane::set_instructor_key(std::vector<std::byte> key) {
    impl_->set_instructor_key(std::move(key));
}

bool ServerControlPlane::has_instructor_key() const {
    return impl_->has_instructor_key();
}

void ServerControlPlane::set_require_instructor_ticket(bool required) {
    impl_->set_require_instructor_ticket(required);
}

bool ServerControlPlane::requires_instructor_ticket() const {
    return impl_->requires_instructor_ticket();
}

bool ServerControlPlane::is_exam_instructor_authorized(std::uint64_t client_id) const {
    return impl_->is_exam_instructor_authorized(client_id);
}

std::string ServerControlPlane::exam_instructor_id(std::uint64_t client_id) const {
    return impl_->exam_instructor_id(client_id);
}

bool ServerControlPlane::stop_exam(std::uint64_t client_id,
                                   std::string* error) {
    return impl_->stop_exam(client_id, error);
}

bool ServerControlPlane::begin_exam(std::uint64_t client_id,
                                    std::uint32_t duration_seconds,
                                    std::string* error) {
    return impl_->begin_exam(client_id, duration_seconds, error);
}

std::vector<std::uint64_t> ServerControlPlane::ready_exam_clients() const {
    return impl_->ready_exam_clients();
}

std::vector<ExamClientState> ServerControlPlane::exam_client_states() const {
    return impl_->exam_client_states();
}

bool ServerControlPlane::exam_active(std::uint64_t client_id) const {
    return impl_->exam_active(client_id);
}

bool ServerControlPlane::is_client_aead(std::uint64_t client_id) const {
    return impl_->is_client_aead(client_id);
}

void ServerControlPlane::record_remote_session_audit(
    std::uint64_t client_id, std::string_view action,
    std::string_view result, std::string_view detail) {
    impl_->record_remote_session_audit(client_id, action, result, detail);
}

bool ServerControlPlane::running() const noexcept {
    return impl_->dispatcher_.running();
}

std::uint16_t ServerControlPlane::local_port() const noexcept {
    return impl_->dispatcher_.local_port();
}

std::size_t ServerControlPlane::authenticated_client_count() const noexcept {
    return impl_->authenticated_client_count();
}

#ifdef NSTU_CONTROL_PLANE_AUTH_TESTING
void set_exam_admission_hook_for_testing(ExamAdmissionHook hook) {
    std::scoped_lock lock(g_ownership_hook_mutex);
    g_exam_admission_hook = std::move(hook);
}

void set_auth_published_hook_for_testing(
    std::function<void(net::ConnectionId)> hook) {
    std::scoped_lock lock(g_ownership_hook_mutex);
    g_auth_published_hook = std::move(hook);
}

void set_registry_mutation_hook_for_testing(RegistryMutationHook hook) {
    std::scoped_lock lock(g_ownership_hook_mutex);
    g_registry_mutation_hook = std::move(hook);
}

void set_auth_publication_hook_for_testing(AuthPublicationHook hook) {
    std::scoped_lock lock(g_ownership_hook_mutex);
    g_auth_publication_hook = std::move(hook);
}

void set_authenticated_send_hook_for_testing(
    std::function<void(protocol::CommandType, std::function<void()>)> hook) {
    g_authenticated_send_hook = std::move(hook);
}

void set_telemetry_clock_for_testing(std::optional<TelemetryClockSnapshot> value) {
    std::scoped_lock lock(g_telemetry_clock_mutex);
    g_frozen_telemetry_clock = std::move(value);
}

void set_telemetry_clock_offset_for_testing(std::chrono::milliseconds offset) noexcept {
    g_telemetry_clock_offset_ms.store(offset.count());
}

// ponytail: process-global test hooks, single control plane per test binary.
// Release every held disconnect before stop(); held callbacks capture the plane.
void set_disconnect_hold_for_testing(bool hold) noexcept {
    std::scoped_lock lock(g_disconnect_hold_mutex);
    g_disconnect_hold = hold;
}

std::size_t held_disconnect_count_for_testing() noexcept {
    std::scoped_lock lock(g_disconnect_hold_mutex);
    return g_held_disconnects.size();
}

std::size_t release_held_disconnects_for_testing() {
    std::vector<std::function<void()>> held;
    {
        std::scoped_lock lock(g_disconnect_hold_mutex);
        held.swap(g_held_disconnects);
    }
    for (auto& run : held) {
        run();
    }
    return held.size();
}

std::uint64_t completed_disconnect_count_for_testing() noexcept {
    return g_completed_disconnects.load();
}

std::uint64_t telemetry_server_time_ms_for_testing() noexcept {
    return current_server_time_ms();
}

void set_telemetry_journal_disk_failure_for_testing(bool enable) noexcept {
    g_telemetry_journal_disk_failure.store(enable);
    std::scoped_lock lock(g_active_telemetry_journal_mutex);
    if (g_active_telemetry_journal) {
        g_active_telemetry_journal->set_disk_failure_injection(enable);
    }
}

void set_telemetry_worker_stall_for_testing(bool stall) noexcept {
    g_telemetry_worker_stall.store(stall);
}

std::uint64_t telemetry_worker_processed_count_for_testing() noexcept {
    return g_telemetry_worker_processed_count.load();
}
#endif

} // namespace nstu::server
