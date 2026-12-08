#include "nstu/agent_protocol.hpp"
#include "nstu/audit.hpp"
#include "nstu/client_config.hpp"
#include "nstu/client_control.hpp"
#include "nstu/client_freeze.hpp"
#include "nstu/service_policies.hpp"
#include "nstu/client_pairing.hpp"
#include "nstu/service_pairing_confirmation.hpp"
#include "nstu/client_uwf_request.hpp"
#include "nstu/control_messages.hpp"
#include "nstu/deployment.hpp"
#include "nstu/file_distribution.hpp"
#include "nstu/exam_app_suppression.hpp"
#include "nstu/exam_control.hpp"
#include "nstu/exam_host.hpp"
#include "nstu/exam_lockdown_controller.hpp"
#include "nstu/exam_sync.hpp"
#include "nstu/programming_outbox.hpp"
#include "nstu/exam_telemetry_router.hpp"
#include "nstu/exam_telemetry_service.hpp"
#include "nstu/exam_telemetry_stop_reporting.hpp"
#include "nstu/exam_telemetry_disconnect_reporting.hpp"
#include "nstu/exam_telemetry_shutdown_close_reporting.hpp"
#include "nstu/remote_input_guard.hpp"
#include "nstu/detail/exam_telemetry_result_reporting.hpp"
#include "nstu/session.hpp"
#include "nstu/service_install.hpp"
#include "nstu/setup/diagnostics.hpp"
#include "nstu/setup/uwf.hpp"
#include "nstu/stream_host_service.hpp"
#include "nstu/wake_on_lan.hpp"
#include "nstu/wfp_allowlist.hpp"

#include <windows.h>
#include <reason.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef NSTU_PROJECT_VERSION
#define NSTU_PROJECT_VERSION "0.1.0"
#endif

namespace {

constexpr const wchar_t* kServiceName = nstu::client::kManagedServiceName;
constexpr DWORD kServiceControlLock = 128;
constexpr DWORD kServiceControlUnlock = 129;
constexpr DWORD kServiceControlReloadFreeze =
    static_cast<DWORD>(nstu::client::kFreezeReloadControl);
SERVICE_STATUS_HANDLE g_status_handle = nullptr;
std::mutex g_service_status_mutex;
DWORD g_service_state = SERVICE_STOPPED;
HANDLE g_stop_event = nullptr;
std::filesystem::path g_agent_path;
std::mutex g_agent_path_mutex;
std::mutex g_agent_queue_mutex;
std::deque<nstu::client::AgentMessage> g_agent_queue;
std::mutex g_outbound_queue_mutex;
HANDLE g_outbound_wake_event = nullptr;
std::deque<nstu::client::ClientOutboundCommand> g_outbound_queue;
// Client-side NSTU activity audit. The spool is internally synchronised; the
// upload cadence timer is only touched on the single control-session thread.
nstu::audit::Spool g_audit_spool;
std::chrono::steady_clock::time_point g_audit_next_upload{};
nstu::exam::AnswerOutbox g_exam_outbox;
nstu::client::ProgrammingOutbox g_programming_outbox;
std::mutex g_programming_retry_mutex;
std::map<std::string, std::chrono::steady_clock::time_point> g_programming_retry_after;
std::mutex g_programming_policy_mutex;
std::condition_variable g_programming_policy_changed;
std::optional<nstu::exam::StateRequest> g_programming_issued_context;
std::string g_programming_mode;
bool g_programming_stopped = true;
bool g_programming_policy_ready = false;
std::chrono::steady_clock::time_point g_programming_policy_checked{};
std::uint32_t g_programming_agent_session = 0xffffffffu;
std::deque<nstu::exam::programming::Request> g_programming_ready_requests;
void queue_agent_message(nstu::client::AgentMessage message);
nstu::client::ExamTelemetryServiceCoordinator g_exam_telemetry_coordinator;
nstu::client::ExamTelemetryRouter g_exam_telemetry_router(
    g_exam_telemetry_coordinator,
    [](std::span<const std::byte> payload) {
        queue_agent_message({
            nstu::client::AgentMessageType::exam_telemetry_enable,
            std::vector<std::byte>(payload.begin(), payload.end())
        });
    });
std::mutex g_exam_inflight_mutex;
// The value is the complete exam context key.  Keeping it alongside the
// event key lets the scheduler enforce one in-flight event per context while
// still matching acknowledgements by the event hash.
std::map<std::string, std::string> g_exam_inflight;
std::map<std::string, std::chrono::steady_clock::time_point>
    g_exam_retry_after;
std::mutex g_exam_ingress_mutex;
std::deque<nstu::exam::AnswerEvent> g_exam_ingress_queue;
std::mutex g_client_identity_mutex;
nstu::security::ClientId g_configured_client_id{};
bool g_configured_client_id_ready = false;
std::filesystem::path g_exam_outbox_path;
std::mutex g_exam_outbox_state_mutex;
bool g_exam_outbox_ready = false;
std::atomic_bool g_stop_requested = false;
std::atomic_bool g_agent_connected = false;
std::atomic<std::uint32_t> g_validated_agent_session{0};
std::atomic_bool g_workstation_locked{false};
std::atomic_bool g_session_rebind_requested{false};
// Whether this machine currently holds a live authenticated session to the
// teacher server. Only the control-session loop writes it; the agent handshake
// reads it to seed a freshly-connected agent, and the agent gates its chat
// window on the server_online messages driven from it.
std::atomic_bool g_server_online = false;
// Managed mode as this service currently believes it to be. The registry
// value is the source of truth; this is the copy the control handler can
// consult without touching the registry on every SCM callback.
std::atomic_bool g_frozen = false;
std::atomic_bool g_uwf_configuring = false;
std::mutex g_uwf_worker_mutex;
std::thread g_uwf_worker;
// Boot identity for the fleet reboot-to-restore workflow.  Random, generated
// once when the service starts, and held in memory only: it therefore differs
// after every restart without needing persistence or a trustworthy clock.  A
// client claiming UWF protection under the same boot identity the server
// configured has not actually rebooted, whatever else its report says.
nstu::control::BootId g_boot_id{};
std::mutex g_fleet_mutex;
nstu::control::UwfFleetPhase g_fleet_phase =
    nstu::control::UwfFleetPhase::idle;
std::uint64_t g_fleet_operation_id = 0;
std::mutex g_server_endpoint_mutex;
std::string g_server_address;
std::uint16_t g_server_port = 0;
nstu::net::WfpWebsiteAllowlist g_wfp_allowlist;
nstu::client::ExamLockdownController g_exam_lockdown_controller(
    [](const nstu::net::WfpAllowlistConfig& config, std::string* error) {
        return g_wfp_allowlist.apply(config, error);
    },
    [](std::string* error) {
        return g_wfp_allowlist.clear(error);
    });
std::atomic_bool g_exam_arming = false;
nstu::client::ExamArmLifecycleGate g_exam_arm_lifecycle_gate;

void emit_audit(nstu::audit::Category category, nstu::audit::Severity severity,
                std::string component, std::string action, std::string result,
                std::string detail = {}, std::uint64_t operation_id = 0);

nstu::client::ExamAppSuppressionExecutor g_app_suppression_executor(
    nullptr, nullptr,
    [](std::uint32_t pid, std::string_view image_name, std::uint32_t session_id) {
        emit_audit(nstu::audit::Category::exam, nstu::audit::Severity::warning,
                   "app_suppression", "app_suppress", "terminated",
                   "image=" + std::string(image_name) + " pid=" + std::to_string(pid) +
                   " session=" + std::to_string(session_id));
    });
std::mutex g_exam_arm_worker_mutex;
std::jthread g_exam_arm_worker;
nstu::client::StreamHostSupervisor g_stream_host_supervisor;
std::atomic_bool g_agent_locked = false;
std::atomic_bool g_agent_streaming = false;
std::atomic<std::uint8_t> g_agent_stream_fps = 0;
std::atomic_bool g_agent_snapshotting = false;
std::atomic<std::uint64_t> g_dropped_snapshot_frames{0};
std::atomic<std::uint16_t> g_agent_snapshot_interval_seconds = 0;
std::atomic_bool g_agent_viewing_broadcast = false;
std::atomic_bool g_desired_locked = false;
nstu::client::DisconnectLockGraceTracker g_lock_grace_tracker;
// Expiry and a concurrent teacher lock must update both desired-state copies together.
// Lock order: desired lock -> agent queue; the pipe writer releases the queue before IPC.
std::recursive_mutex g_desired_lock_mutex;
std::atomic_bool g_emergency_exam_stop_requested = false;
std::mutex g_agent_launch_mutex;
nstu::client::AgentIncarnationRegistry g_agent_incarnations(0);
std::chrono::steady_clock::time_point g_next_agent_launch{};
// Pairing state. Only the control loop runs an attempt, but the answer
// to the selection menu arrives on the pipe thread, so the handoff is
// guarded.
std::mutex g_pairing_mutex;
std::condition_variable g_pairing_signal;
std::optional<std::uint16_t> g_pairing_selection;
std::size_t g_pairing_choice_count = 0;
std::chrono::steady_clock::time_point g_next_pairing_sweep{};
nstu::client::ServicePairingConfirmation g_pairing_confirmation;
constexpr std::size_t kMaximumQueuedAgentMessages = 256;
constexpr std::size_t kMaximumQueuedOutboundMessages = 32;
constexpr std::size_t kMaximumQueuedExamIngress = 64;
constexpr auto kExamTransientRetryDelay = std::chrono::seconds(2);
constexpr auto kExamRejectedRetryDelay = std::chrono::seconds(30);
constexpr auto kExamAckTimeout = std::chrono::seconds(5);
// An unenrolled machine sweeps the LAN until it finds a server. Doing
// that on the reconnect cadence would put a broadcast from every machine
// in a lab on the wire every few seconds at bell time, which is noise
// nobody benefits from: a teacher opening the pairing window is not in a
// hurry.
constexpr auto kPairingSweepInterval = std::chrono::seconds(10);
// Long enough for somebody to read a short list and point at a name.
constexpr auto kPairingSelectionTimeout = std::chrono::seconds(120);
constexpr auto kPairingSelectionSlice = std::chrono::milliseconds(200);

void pairing_debug(std::string_view message) noexcept {
    try {
        SYSTEMTIME time{};
        GetLocalTime(&time);
        char stamp[32]{};
        std::snprintf(stamp, sizeof(stamp),
                      "%04u-%02u-%02u %02u:%02u:%02u",
                      time.wYear, time.wMonth, time.wDay,
                      time.wHour, time.wMinute, time.wSecond);
        const auto root = nstu::deployment::data_root(nullptr);
        // Opt-in only: the file log is written when an administrator drops a
        // `pairing-debug.enable` marker in the data root, so a production
        // client never accumulates a debug log on its own. OutputDebugString
        // is always emitted (free unless a debugger is attached).
        std::error_code marker_ec;
        if (!root.empty() &&
            std::filesystem::exists(root / L"pairing-debug.enable",
                                    marker_ec)) {
            std::ofstream log(root / L"pairing-debug.log",
                              std::ios::binary | std::ios::app);
            if (log) {
                log << stamp << " [NSTU][cli] " << message << '\n';
            }
        }
        OutputDebugStringA(
            (std::string("[NSTU][cli] ") + std::string(message) + "\n")
                .c_str());
    } catch (...) {
    }
}

void report_status(DWORD state, DWORD error = NO_ERROR);
void refresh_running_status();
void reload_local_freeze_state();
bool apply_remote_freeze_state(bool frozen, std::string* error);
bool begin_service_stop();

void update_diagnostic_endpoint_cache(
    const nstu::discovery::ServerEndpoint& endpoint) noexcept {
    HKEY key = nullptr;
    const LONG opened = RegOpenKeyExW(
        HKEY_LOCAL_MACHINE, L"Software\\NSTU", 0,
        KEY_SET_VALUE | KEY_WOW64_64KEY, &key);
    if (opened != ERROR_SUCCESS) {
        OutputDebugStringA(
            "NSTU diagnostic endpoint registry cache could not be opened\n");
        return;
    }
    const std::wstring address(endpoint.address.begin(), endpoint.address.end());
    const DWORD address_bytes = static_cast<DWORD>(
        (address.size() + 1) * sizeof(wchar_t));
    const DWORD port = endpoint.port;
    const LONG address_result = RegSetValueExW(
        key, L"ServerAddress", 0, REG_SZ,
        reinterpret_cast<const BYTE*>(address.c_str()), address_bytes);
    const LONG port_result = RegSetValueExW(
        key, L"ServerPort", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&port), sizeof(port));
    RegCloseKey(key);
    if (address_result != ERROR_SUCCESS || port_result != ERROR_SUCCESS) {
        OutputDebugStringA(
            "NSTU diagnostic endpoint registry cache update failed\n");
    }
}

std::string exam_inflight_key(const nstu::exam::AnswerEvent& event) {
    // Keep the session/sequence/hash prefix fixed so an ACK can retire only
    // the exact event it acknowledges. The variable-length context suffix
    // prevents colliding contexts from suppressing one another in the set.
    const auto& session_id = event.session_id;
    std::string key(reinterpret_cast<const char*>(session_id.data()),
                    session_id.size());
    for (std::size_t index = 0; index < sizeof(event.sequence); ++index) {
        key.push_back(static_cast<char>((event.sequence >> (index * 8u)) &
                                        0xffu));
    }
    const auto event_hash = nstu::exam::hash_answer_event(event);
    if (event_hash) {
        key.append(reinterpret_cast<const char*>(event_hash->data()),
                   event_hash->size());
    } else {
        // Pending outbox events have already passed validation, but retain a
        // fixed-width key if hashing unexpectedly fails so parsing remains
        // bounded and deterministic.
        key.resize(key.size() + nstu::security::kSha256Bytes, '\0');
    }
    key.append(event.package_id);
    key.push_back('\0');
    key.append(reinterpret_cast<const char*>(event.package_digest.data()),
               event.package_digest.size());
    key.append(reinterpret_cast<const char*>(event.client_id.data()),
               event.client_id.size());
    key.append(reinterpret_cast<const char*>(event.candidate_id.data()),
               event.candidate_id.size());
    return key;
}

std::string exam_context_key(const nstu::exam::AnswerEvent& event) {
    // Length-prefix the variable fields and append the fixed-size identities
    // verbatim.  This is an internal map key, not a wire or security token,
    // but the framing prevents ambiguous concatenations.
    std::string key;
    const auto append_text = [&key](std::string_view value) {
        for (std::size_t index = 0; index < sizeof(std::uint32_t); ++index) {
            key.push_back(static_cast<char>((value.size() >> (index * 8u)) &
                                             0xffu));
        }
        key.append(value);
    };
    append_text(event.package_id);
    key.append(reinterpret_cast<const char*>(event.package_digest.data()),
               event.package_digest.size());
    key.append(reinterpret_cast<const char*>(event.client_id.data()),
               event.client_id.size());
    key.append(reinterpret_cast<const char*>(event.session_id.data()),
               event.session_id.size());
    append_text(event.candidate_id);
    return key;
}

bool inflight_matches_boundary(std::string_view key,
                               const nstu::exam::SessionId& session_id,
                               std::uint64_t sequence) noexcept {
    constexpr std::size_t boundary_bytes =
        sizeof(nstu::exam::SessionId) + sizeof(std::uint64_t);
    if (key.size() < boundary_bytes) {
        return false;
    }
    if (!nstu::security::constant_time_equal(
            std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(key.data()),
                session_id.size()),
            std::span<const std::byte>(session_id))) {
        return false;
    }
    for (std::size_t index = 0; index < sizeof(sequence); ++index) {
        const auto expected = static_cast<char>((sequence >> (index * 8u)) &
                                                0xffu);
        if (key[session_id.size() + index] != expected) {
            return false;
        }
    }
    return true;
}

bool inflight_matches_ack(std::string_view key,
                          const nstu::exam::SessionId& session_id,
                          std::uint64_t sequence,
                          std::span<const std::byte> event_hash) noexcept {
    constexpr std::size_t prefix_bytes =
        sizeof(nstu::exam::SessionId) + sizeof(std::uint64_t) +
        nstu::security::kSha256Bytes;
    if (key.size() < prefix_bytes) {
        return false;
    }
    if (!inflight_matches_boundary(key, session_id, sequence) ||
        event_hash.size() != nstu::security::kSha256Bytes) {
        return false;
    }
    return nstu::security::constant_time_equal(
        std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(key.data()) +
                sizeof(nstu::exam::SessionId) + sizeof(std::uint64_t),
            nstu::security::kSha256Bytes),
        event_hash);
}

void clear_exam_inflight() {
    std::scoped_lock lock(g_exam_inflight_mutex);
    g_exam_inflight.clear();
    g_exam_retry_after.clear();
}

void clear_outbound_queue() {
    std::scoped_lock lock(g_outbound_queue_mutex);
    g_outbound_queue.clear();
}

void clear_agent_queue() {
    std::scoped_lock lock(g_agent_queue_mutex);
    g_agent_queue.clear();
}

void disarm_exam_controllers() {
    g_exam_arm_lifecycle_gate.teardown([] {
        g_app_suppression_executor.disarm();
        g_exam_lockdown_controller.disarm();
        g_exam_arming = false;
    });
}

void queue_exam_stop() {
    g_exam_arm_lifecycle_gate.teardown([] {
        {
            std::scoped_lock lock(g_programming_policy_mutex);
            g_programming_stopped = true;
            g_programming_policy_ready = false;
            g_programming_policy_changed.notify_all();
        }
        {
            std::scoped_lock lock(g_agent_queue_mutex);
            // A stop is a terminal boundary for the current authenticated session.
            // Remove stale start/stop commands so a reconnect cannot resurrect an old
            // exam before the fail-closed stop is delivered.
            std::erase_if(g_agent_queue, [](const auto& message) {
                return message.type == nstu::client::AgentMessageType::exam_start ||
                       message.type == nstu::client::AgentMessageType::exam_begin ||
                       message.type == nstu::client::AgentMessageType::exam_stop;
            });
            if (g_agent_queue.size() >= kMaximumQueuedAgentMessages) {
                g_agent_queue.pop_front();
            }
            g_agent_queue.push_back(
                {nstu::client::AgentMessageType::exam_stop, {}});
        }
        g_exam_lockdown_controller.disarm();
        g_exam_arming = false;
        g_app_suppression_executor.disarm();
    });
}

void clear_exam_ingress() {
    std::scoped_lock lock(g_exam_ingress_mutex);
    g_exam_ingress_queue.clear();
}

void set_configured_client_id(const nstu::security::ClientId& client_id) {
    bool changed = false;
    {
        std::scoped_lock lock(g_client_identity_mutex);
        changed = !g_configured_client_id_ready ||
                  g_configured_client_id != client_id;
        g_configured_client_id = client_id;
        g_configured_client_id_ready = true;
    }
    if (changed) {
        {
            std::scoped_lock lock(g_programming_policy_mutex);
            g_programming_issued_context.reset();
            g_programming_mode.clear();
            g_programming_policy_ready = false;
        }
        // Commands and in-flight exam records are identity-scoped.  Do not
        // carry them across reprovisioning, where a new authenticated session
        // could otherwise transmit an old client's data.
        clear_exam_inflight();
        clear_outbound_queue();
        clear_exam_ingress();
        clear_agent_queue();
        disarm_exam_controllers();
    }
}

void clear_configured_client_id() {
    bool was_ready = false;
    {
        std::scoped_lock lock(g_client_identity_mutex);
        was_ready = g_configured_client_id_ready;
        g_configured_client_id.fill(std::byte{0});
        g_configured_client_id_ready = false;
    }
    if (was_ready) {
        {
            std::scoped_lock lock(g_programming_policy_mutex);
            g_programming_issued_context.reset();
            g_programming_mode.clear();
            g_programming_policy_ready = false;
        }
        clear_exam_inflight();
        clear_outbound_queue();
        clear_exam_ingress();
        clear_agent_queue();
        disarm_exam_controllers();
    }
}

std::chrono::steady_clock::duration exam_retry_delay(
    nstu::exam::AnswerAckStatus status) noexcept {
    switch (status) {
    case nstu::exam::AnswerAckStatus::rejected:
    case nstu::exam::AnswerAckStatus::conflict:
        return kExamRejectedRetryDelay;
    case nstu::exam::AnswerAckStatus::gap:
    case nstu::exam::AnswerAckStatus::unavailable:
        return kExamTransientRetryDelay;
    default:
        return kExamTransientRetryDelay;
    }
}

bool configured_client_id_matches(
    const nstu::security::ClientId& client_id) noexcept {
    std::scoped_lock lock(g_client_identity_mutex);
    return g_configured_client_id_ready && client_id == g_configured_client_id;
}

std::optional<nstu::security::ClientId> configured_client_id() {
    std::scoped_lock lock(g_client_identity_mutex);
    if (!g_configured_client_id_ready) return std::nullopt;
    return g_configured_client_id;
}

bool queue_exam_event_payload(std::span<const std::byte> payload) {
    std::string decode_error;
    const auto event = nstu::exam::decode_answer_event(payload, &decode_error);
    if (!event) {
        OutputDebugStringA(("NSTU exam event rejected: " + decode_error + "\n").c_str());
        return false;
    }
    const auto client_id = configured_client_id();
    if (client_id && event->client_id != *client_id) {
        // The interactive agent is authenticated as a process, but its
        // variable-length exam payload must still be bound to the client
        // identity provisioned for this service instance.
        OutputDebugStringA("NSTU exam event rejected: client identity mismatch\n");
        return false;
    }
    std::string outbox_error;
    {
        std::scoped_lock lock(g_exam_outbox_state_mutex);
        if (g_exam_outbox_ready && client_id &&
            g_exam_outbox.enqueue(*event, &outbox_error)) {
            if (g_outbound_wake_event != nullptr) SetEvent(g_outbound_wake_event);
            return true;
        }
    }
    // Keep a validated event until the configuration/outbox becomes usable;
    // the browser's own durable queue remains the second recovery layer.
    {
        std::scoped_lock lock(g_exam_ingress_mutex);
        if (g_exam_ingress_queue.size() >= kMaximumQueuedExamIngress) {
            g_exam_ingress_queue.pop_front();
        }
        g_exam_ingress_queue.push_back(*event);
    }
    if (g_outbound_wake_event != nullptr) SetEvent(g_outbound_wake_event);
    if (!outbox_error.empty()) {
        OutputDebugStringA(("NSTU exam event queued for retry: " + outbox_error +
                            "\n").c_str());
    }
    return false;
}

void drain_exam_ingress() {
    const auto client_id = configured_client_id();
    if (!client_id) return;
    std::deque<nstu::exam::AnswerEvent> batch;
    {
        std::scoped_lock lock(g_exam_ingress_mutex);
        batch.swap(g_exam_ingress_queue);
    }
    if (batch.empty()) return;
    std::deque<nstu::exam::AnswerEvent> retry;
    while (!batch.empty()) {
        auto event = std::move(batch.front());
        batch.pop_front();
        if (event.client_id != *client_id) {
            OutputDebugStringA("NSTU queued exam event discarded after identity change\n");
            continue;
        }
        std::string error;
        bool queued = false;
        {
            std::scoped_lock lock(g_exam_outbox_state_mutex);
            queued = g_exam_outbox_ready && g_exam_outbox.enqueue(event, &error);
        }
        if (!queued) {
            retry.push_back(std::move(event));
            if (!error.empty()) {
                OutputDebugStringA(("NSTU queued exam event remains pending: " +
                                    error + "\n").c_str());
            }
        }
    }
    if (!retry.empty()) {
        std::scoped_lock lock(g_exam_ingress_mutex);
        while (!retry.empty()) {
            if (g_exam_ingress_queue.size() >= kMaximumQueuedExamIngress) {
                g_exam_ingress_queue.pop_front();
            }
            g_exam_ingress_queue.push_back(std::move(retry.front()));
            retry.pop_front();
        }
    }
}

void emit_audit(nstu::audit::Category category, nstu::audit::Severity severity,
                std::string component, std::string action, std::string result,
                std::string detail, std::uint64_t operation_id) {
    nstu::audit::Event event;
    event.category = category;
    event.severity = severity;
    event.component = std::move(component);
    event.action = std::move(action);
    event.result = std::move(result);
    event.operation_id = operation_id;
    event.detail = std::move(detail);
    (void)g_audit_spool.emit(event);
}

using TelemetryOperation = nstu::client::detail::TelemetryResultOperation;

void report_telemetry_result(TelemetryOperation operation, bool succeeded,
                             std::string_view error = {}) noexcept {
    static std::atomic_flag initialization_failed = ATOMIC_FLAG_INIT;
    nstu::client::detail::ExamTelemetryResultReporter* reporter = nullptr;
    try {
        static nstu::client::detail::ExamTelemetryResultReporter instance(
            [](const nstu::audit::Event& event) {
                return g_audit_spool.emit(event);
            },
            [](const std::string& line) {
                OutputDebugStringA(line.c_str());
            });
        reporter = &instance;
        initialization_failed.clear(std::memory_order_relaxed);
    } catch (...) {
        if (!initialization_failed.test_and_set(std::memory_order_relaxed)) {
            OutputDebugStringA("NSTU telemetry failure reporting unavailable.\n");
        }
        return;
    }
    reporter->report(operation, succeeded, error);
}

void report_telemetry_stop(
    const nstu::client::TelemetryStopDispatchResult& snapshot) noexcept {
    static std::atomic_flag initialization_failed = ATOMIC_FLAG_INIT;
    nstu::client::ExamTelemetryStopReporter* reporter = nullptr;
    try {
        static nstu::client::ExamTelemetryStopReporter instance(
            [](const nstu::audit::Event& event) {
                return g_audit_spool.emit(event);
            },
            [](const std::string& line) {
                OutputDebugStringA(line.c_str());
            });
        reporter = &instance;
        initialization_failed.clear(std::memory_order_relaxed);
    } catch (...) {
        if (!initialization_failed.test_and_set(std::memory_order_relaxed)) {
            OutputDebugStringA(
                "NSTU exam telemetry stop: reporter initialization unavailable.\n");
        }
        return;
    }
    (void)reporter->report(snapshot);
}

void report_telemetry_disconnect(
    const nstu::client::TelemetryDisconnectDispatchResult& snapshot) noexcept {
    static std::atomic_flag initialization_failed = ATOMIC_FLAG_INIT;
    nstu::client::ExamTelemetryDisconnectReporter* reporter = nullptr;
    try {
        static nstu::client::ExamTelemetryDisconnectReporter instance(
            [](const nstu::audit::Event& event) {
                return g_audit_spool.emit(event);
            },
            [](const std::string& line) {
                OutputDebugStringA(line.c_str());
            });
        reporter = &instance;
        initialization_failed.clear(std::memory_order_relaxed);
    } catch (...) {
        if (!initialization_failed.test_and_set(std::memory_order_relaxed)) {
            OutputDebugStringA(
                "NSTU exam telemetry disconnect: reporter initialization unavailable.\n");
        }
        return;
    }
    (void)reporter->report(snapshot);
}

void report_telemetry_shutdown_close(
    const nstu::client::TelemetryShutdownDispatchResult& snapshot) noexcept {
    static std::atomic_flag initialization_failed = ATOMIC_FLAG_INIT;
    nstu::client::ExamTelemetryShutdownCloseReporter* reporter = nullptr;
    try {
        static nstu::client::ExamTelemetryShutdownCloseReporter instance(
            [](const nstu::audit::Event& event) {
                return g_audit_spool.emit(event);
            },
            [](const std::string& line) {
                OutputDebugStringA(line.c_str());
            });
        reporter = &instance;
        initialization_failed.clear(std::memory_order_relaxed);
    } catch (...) {
        if (!initialization_failed.test_and_set(std::memory_order_relaxed)) {
            OutputDebugStringA(
                "NSTU exam telemetry shutdown and close: reporter initialization unavailable.\n");
        }
        return;
    }
    (void)reporter->report(snapshot);
}

void queue_outbound_message(nstu::protocol::CommandType type,
                            std::vector<std::byte> payload) {
    std::scoped_lock lock(g_outbound_queue_mutex);
    if (type == nstu::protocol::CommandType::snapshot_frame) {
        std::erase_if(g_outbound_queue, [](const auto& message) {
            return message.type == nstu::protocol::CommandType::snapshot_frame;
        });
    }
    while (g_outbound_queue.size() >= kMaximumQueuedOutboundMessages) {
        const auto replaceable = std::find_if(g_outbound_queue.begin(), g_outbound_queue.end(), [](const auto& message) {
            return message.type != nstu::protocol::CommandType::exam_programming_request;
        });
        if (replaceable == g_outbound_queue.end()) return;
        g_outbound_queue.erase(replaceable);
    }
    g_outbound_queue.push_back({type, std::move(payload)});
    if (g_outbound_wake_event != nullptr) SetEvent(g_outbound_wake_event);
}

std::optional<nstu::client::ClientOutboundCommand> pop_outbound_message() {
    {
        std::scoped_lock lock(g_outbound_queue_mutex);
        if (!g_outbound_queue.empty()) {
            auto message = std::move(g_outbound_queue.front());
            g_outbound_queue.pop_front();
            return message;
        }
    }

    // Drain the audit spool at a bounded cadence, behind the higher-priority
    // command queue above. Records are peeked, not removed: an audit_ack from
    // the server advances the spool, so a lost upload is retried rather than
    // lost, and a client that cannot reach the server bounds its own memory.
    {
        const auto now = std::chrono::steady_clock::now();
        if (!g_audit_spool.empty() && now >= g_audit_next_upload) {
            const auto chunk = g_audit_spool.peek_chunk();
            if (!chunk.empty()) {
                auto payload = nstu::audit::encode_audit_chunk(chunk);
                if (!payload.empty()) {
                    g_audit_next_upload = now + std::chrono::seconds(5);
                    return nstu::client::ClientOutboundCommand{
                        nstu::protocol::CommandType::audit_upload,
                        std::move(payload)};
                }
            }
        }
    }

    const auto client_id = configured_client_id();
    if (!client_id) {
        return std::nullopt;
    }
    for (const auto& request : g_programming_outbox.pending_for_client(*client_id)) {
        const auto key = nstu::exam::programming::context_json(request.context) + request.request_id;
        const auto now = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock(g_programming_retry_mutex);
            const auto retry = g_programming_retry_after.find(key);
            if (retry != g_programming_retry_after.end() && retry->second > now) continue;
            g_programming_retry_after.insert_or_assign(key, now + std::chrono::seconds(5));
        }
        return nstu::client::ClientOutboundCommand{nstu::protocol::CommandType::exam_programming_request,
                                                 nstu::exam::programming::encode_request(request)};
    }
    std::vector<nstu::exam::AnswerEvent> pending;
    {
        std::scoped_lock lock(g_exam_outbox_state_mutex);
        if (!g_exam_outbox_ready) {
            return std::nullopt;
        }
        pending = g_exam_outbox.pending_for_client(*client_id, 8);
    }
    const auto now = std::chrono::steady_clock::now();
    for (const auto& event : pending) {
        const auto key = exam_inflight_key(event);
        const auto context_key = exam_context_key(event);
        {
            std::scoped_lock lock(g_exam_inflight_mutex);
            // Never pipeline events from one exam context.  If the first ACK
            // is lost, sending the next sequence would let a cumulative ACK
            // retire both records while the browser still owns the first
            // pending event.  A timed retry may release the guard, but only
            // after the same event has had a chance to be acknowledged.
            bool context_inflight = false;
            for (auto inflight = g_exam_inflight.begin();
                 inflight != g_exam_inflight.end();) {
                if (inflight->second != context_key) {
                    ++inflight;
                    continue;
                }
                const auto retry = g_exam_retry_after.find(inflight->first);
                if (retry != g_exam_retry_after.end() &&
                    retry->second <= now) {
                    g_exam_retry_after.erase(retry);
                    inflight = g_exam_inflight.erase(inflight);
                    continue;
                }
                context_inflight = true;
                break;
            }
            if (context_inflight) {
                continue;
            }
            const auto retry = g_exam_retry_after.find(key);
            if (retry != g_exam_retry_after.end()) {
                if (retry->second > now) {
                    continue;
                }
                g_exam_retry_after.erase(retry);
            }
            if (!g_exam_inflight.emplace(key, context_key).second) {
                continue;
            }
            g_exam_retry_after.insert_or_assign(
                key, now + kExamAckTimeout);
        }
        const auto payload = nstu::exam::encode_answer_event(event);
        if (payload.empty()) {
            std::scoped_lock lock(g_exam_inflight_mutex);
            g_exam_inflight.erase(key);
            continue;
        }
        return nstu::client::ClientOutboundCommand{
            nstu::protocol::CommandType::exam_answer_event,
            payload};
    }

    // Low-priority telemetry scheduling: offer <=1 telemetry batch/s, only after
    // higher-priority commands, audit, and answer events have no work to send.
    {
        static auto s_next_telemetry_time = std::chrono::steady_clock::now();
        if (now >= s_next_telemetry_time) {
            const auto now_unix_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            auto telemetry_cmd = g_exam_telemetry_router.poll_outbound_batch(
                now_unix_ms, 5000);
            if (telemetry_cmd.has_value()) {
                s_next_telemetry_time = now + std::chrono::seconds(1);
                return telemetry_cmd;
            }
        }
    }
    return std::nullopt;
}

void queue_agent_message(nstu::client::AgentMessage message) {
    std::scoped_lock lock(g_agent_queue_mutex);
    if (g_agent_queue.size() >= kMaximumQueuedAgentMessages) {
        g_agent_queue.pop_front();
    }
    g_agent_queue.push_back(std::move(message));
}

void queue_pairing_status(nstu::client::PairingOutcome outcome,
                          std::string_view detail) {
    nstu::client::AgentPairingStatus status;
    status.outcome = static_cast<std::uint8_t>(outcome);
    status.detail = detail.empty()
        ? std::string(nstu::client::pairing_outcome_text(outcome))
        : std::string(detail.substr(
              0, std::min(detail.size(),
                          nstu::client::kMaximumPairingTextBytes)));
    auto payload = nstu::client::encode_agent_pairing_status(status);
    if (payload.empty()) {
        // The detail is whatever the failing layer wrote, so it can carry
        // characters the codec will not put on a screen. The outcome
        // still has to reach the agent, so fall back to the sentence that
        // goes with it.
        status.detail = nstu::client::pairing_outcome_text(outcome);
        payload = nstu::client::encode_agent_pairing_status(status);
    }
    if (!payload.empty()) {
        queue_agent_message(
            {nstu::client::AgentMessageType::pairing_status,
             std::move(payload)});
    }
}

void open_pairing_menu(std::size_t choices) {
    std::scoped_lock lock(g_pairing_mutex);
    g_pairing_choice_count = choices;
    g_pairing_selection.reset();
}

// An index for a menu nobody is showing, or one past its end, is dropped
// rather than trusted. The agent runs as the interactive user, and this
// is the service deciding which server it is about to hand an identity.
void record_pairing_selection(std::span<const std::byte> payload) {
    const auto index =
        nstu::client::decode_agent_pairing_selection(payload);
    std::scoped_lock lock(g_pairing_mutex);
    if (!index || *index >= g_pairing_choice_count) {
        return;
    }
    g_pairing_selection = *index;
    g_pairing_signal.notify_all();
}

void cancel_pairing_menu() {
    std::scoped_lock lock(g_pairing_mutex);
    g_pairing_choice_count = 0;
    g_pairing_selection.reset();
    g_pairing_signal.notify_all();
}

std::optional<std::uint16_t> await_pairing_selection(
    const std::stop_token& stop_token) {
    const auto deadline =
        std::chrono::steady_clock::now() + kPairingSelectionTimeout;
    std::unique_lock lock(g_pairing_mutex);
    while (!g_pairing_selection && !stop_token.stop_requested() &&
           g_agent_connected.load() &&
           std::chrono::steady_clock::now() < deadline) {
        // A desktop that goes away mid-menu never signals the condition
        // variable, so the wait is sliced rather than left to a wake-up
        // that may never arrive.
        g_pairing_signal.wait_for(lock, kPairingSelectionSlice);
    }
    auto selection = g_pairing_selection;
    g_pairing_selection.reset();
    g_pairing_choice_count = 0;
    return selection;
}

void set_desired_lock(bool locked) {
    std::scoped_lock lock(g_desired_lock_mutex);
    g_desired_locked = locked;
    g_lock_grace_tracker.set_desired_locked(locked);
    queue_agent_message({locked ? nstu::client::AgentMessageType::lock
                                : nstu::client::AgentMessageType::unlock,
                         {}});
}

void wake_pipe_listener() {
    nstu::client::NamedPipe wake;
    if (wake.connect_client(nstu::client::kControlPipeName, 100, nullptr)) {
        (void)nstu::client::send_agent_message(
            wake, {nstu::client::AgentMessageType::status_request, {}}, nullptr);
    }
}

void launch_agent();
nstu::control::ClientStatusReport current_status();

bool same_programming_context(const nstu::exam::StateRequest& left,
                              const nstu::exam::StateRequest& right) {
    return left.package_id == right.package_id && left.package_digest == right.package_digest &&
        left.client_id == right.client_id && left.session_id == right.session_id && left.candidate_id == right.candidate_id;
}

void programming_unavailable(const nstu::exam::programming::Request& request, std::string_view reason) {
    const auto json = nstu::exam::programming::unavailable_response_json(request, reason);
    if (json.empty()) return;
    queue_agent_message({nstu::client::AgentMessageType::exam_programming_response,
        std::vector<std::byte>(reinterpret_cast<const std::byte*>(json.data()),
                              reinterpret_cast<const std::byte*>(json.data()) + json.size())});
}

bool queue_programming_request(const nstu::exam::programming::Request& request) {
    auto payload = nstu::exam::programming::encode_request(request);
    if (payload.empty()) return false;
    std::scoped_lock lock(g_outbound_queue_mutex);
    if (g_outbound_queue.size() >= kMaximumQueuedOutboundMessages) return false;
    g_outbound_queue.push_back({nstu::protocol::CommandType::exam_programming_request, std::move(payload)});
    if (g_outbound_wake_event != nullptr) SetEvent(g_outbound_wake_event);
    return true;
}

void programming_policy_loop(std::stop_token stop) {
    auto next_probe = std::chrono::steady_clock::time_point{};
    while (!stop.stop_requested() && !g_stop_requested.load()) {
        std::optional<nstu::exam::StateRequest> context;
        std::string mode;
        std::uint32_t session = 0xffffffffu;
        std::deque<nstu::exam::programming::Request> requests;
        {
            std::unique_lock lock(g_programming_policy_mutex);
            g_programming_policy_changed.wait_for(lock, std::chrono::seconds(1), [&] {
                return stop.stop_requested() || g_stop_requested.load() || !g_programming_ready_requests.empty();
            });
            if (!g_programming_stopped && !g_programming_mode.empty() && g_agent_connected.load()) {
                context = g_programming_issued_context;
                mode = g_programming_mode;
                session = g_programming_agent_session;
            }
            requests.swap(g_programming_ready_requests);
        }
        if (!context) {
            for (const auto& request : requests) programming_unavailable(request, "context_unavailable");
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        if (requests.empty() && now < next_probe) continue;
        const bool verified = mode != "practice" && g_exam_lockdown_controller.is_actually_blocked() &&
            nstu::client::probe_programming_workstation_policy(session) && g_exam_lockdown_controller.is_actually_blocked();
        next_probe = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        {
            std::scoped_lock lock(g_programming_policy_mutex);
            if (!g_programming_issued_context || !same_programming_context(*context, *g_programming_issued_context) ||
                g_programming_stopped || session != g_programming_agent_session || !g_agent_connected.load()) {
                context.reset();
            } else {
                g_programming_policy_ready = verified;
                g_programming_policy_checked = std::chrono::steady_clock::now();
            }
        }
        if (!context) {
            for (const auto& request : requests) programming_unavailable(request, "context_unavailable");
            continue;
        }
        nstu::exam::programming::Request attestation;
        attestation.context = *context;
        attestation.operation = nstu::exam::programming::Operation::ready;
        attestation.request_id = "service-policy-ready";
        attestation.workstation_policy_ready = verified;
        (void)queue_programming_request(attestation);
        for (auto& request : requests) {
            if (!same_programming_context(request.context, *context)) {
                programming_unavailable(request, "context_unavailable");
                continue;
            }
            request.workstation_policy_ready = verified;
            if (!queue_programming_request(request)) programming_unavailable(request, "local_queue_unavailable");
        }
    }
}

void agent_pipe_loop() {
    while (!g_stop_requested.load()) {
        g_session_rebind_requested = false;
        nstu::client::NamedPipe pipe;
        if (!pipe.create_server(nstu::client::kControlPipeName, nullptr) ||
            !pipe.wait_for_client(nullptr)) {
            if (!g_stop_requested.load()) {
                Sleep(250);
            }
            continue;
        }
        std::filesystem::path expected_agent_path;
        {
            std::scoped_lock lock(g_agent_path_mutex);
            expected_agent_path = g_agent_path;
        }
        std::uint32_t validated_session = 0;
        nstu::client::PipeProcessIncarnation incarnation;
        bool authorized = false;
        if (!pipe.validate_client_process(expected_agent_path.wstring(),
                                          &validated_session, nullptr, &incarnation)) {
            if (!g_stop_requested.load()) {
                Sleep(250);
            }
            continue;
        }
        {
            std::scoped_lock launch_lock(g_agent_launch_mutex);
            authorized = g_agent_incarnations.is_authorized(incarnation);
        }
        if (!authorized) {
            // The pipe DACL permits the interactive user to connect, but only
            // the installed agent may occupy the service channel. Closing an
            // untrusted client here also lets the watchdog accept the real
            // agent on the next pipe instance.
            if (!g_stop_requested.load()) {
                Sleep(250);
            }
            continue;
        }
        g_validated_agent_session = validated_session;
        const auto pairing_peer = g_pairing_confirmation.connect_agent(validated_session);
        {
            std::scoped_lock lock(g_agent_queue_mutex);
            nstu::client::discard_pairing_confirmation_messages(g_agent_queue);
        }
        g_agent_connected = true;
        {
            std::scoped_lock lock(g_programming_policy_mutex);
            g_programming_agent_session = validated_session;
            g_programming_policy_ready = false;
            g_programming_policy_changed.notify_all();
        }
        const auto meta_connect = nstu::control::encode_fleet_metadata(
            nstu::control::FleetMetadataMessage{
                .client_version = NSTU_PROJECT_VERSION,
                .agent_connected = true,
            });
        if (!meta_connect.empty()) {
            queue_outbound_message(
                nstu::protocol::CommandType::fleet_metadata,
                meta_connect);
        }
        {
            std::scoped_lock launch_lock(g_agent_launch_mutex);
            // A completed pipe connection proves that the previous launch
            // succeeded. Permit the disconnect path to replace this process
            // even when it exits inside the normal launch cooldown.
            g_next_agent_launch = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(500);
        }
        nstu::client::replay_desired_lock(g_desired_lock_mutex, g_desired_locked, [](bool locked) {
            queue_agent_message({locked ? nstu::client::AgentMessageType::lock
                                        : nstu::client::AgentMessageType::unlock, {}});
        });
        queue_agent_message(
            {nstu::client::AgentMessageType::managed_state,
             nstu::control::encode_freeze_state(g_frozen.load())});
        // Seed the freshly-connected agent with the current teacher-connection
        // state so its chat gate is correct from the first frame, without
        // waiting for the next connect/disconnect edge.
        queue_agent_message(
            {nstu::client::AgentMessageType::server_online,
             {std::byte{g_server_online.load()
                            ? static_cast<unsigned char>(1)
                            : static_cast<unsigned char>(0)}}});
        queue_agent_message(
            {nstu::client::AgentMessageType::status_request, {}});
        while (!g_stop_requested.load()) {
            const DWORD active_console = WTSGetActiveConsoleSessionId();
            if (g_session_rebind_requested.exchange(false) ||
                (active_console != 0xFFFFFFFF && active_console != 0 &&
                 active_console != validated_session)) {
                break;
            }
            bool did_work = false;
            std::deque<nstu::client::AgentMessage> pending;
            {
                std::scoped_lock lock(g_agent_queue_mutex);
                pending.swap(g_agent_queue);
            }
            bool write_failed = false;
            while (!pending.empty()) {
                auto message = std::move(pending.front());
                pending.pop_front();
                if ((message.type == nstu::client::AgentMessageType::pairing_confirmation_request ||
                     message.type == nstu::client::AgentMessageType::pairing_confirmation_end) &&
                    !nstu::client::pairing_agent_message_current(g_pairing_confirmation, pairing_peer, message))
                    continue;
                if (!nstu::client::send_agent_message(pipe, message, nullptr)) {
                    pending.push_front(std::move(message));
                    write_failed = true;
                    break;
                }
                did_work = true;
            }
            if (write_failed) {
                nstu::client::discard_pairing_confirmation_messages(pending);
                std::scoped_lock lock(g_agent_queue_mutex);
                while (!pending.empty()) {
                    if (g_agent_queue.size() >=
                        kMaximumQueuedAgentMessages) {
                        g_agent_queue.pop_back();
                    }
                    g_agent_queue.push_front(std::move(pending.back()));
                    pending.pop_back();
                }
                break;
            }
            bool read_failed = false;
            for (int received = 0; received < 32 && !g_stop_requested.load();
                 ++received) {
                std::uint32_t available = 0;
                if (!pipe.available_bytes(available, nullptr)) {
                    read_failed = true;
                    break;
                }
                if (available == 0) {
                    break;
                }
                const auto message =
                    nstu::client::receive_agent_message(pipe, nullptr);
                if (!message) {
                    read_failed = true;
                    break;
                }
                did_work = true;
                if (message->type ==
                    nstu::client::AgentMessageType::status_report) {
                    const auto status =
                        nstu::client::decode_agent_status(message->payload);
                    if (status) {
                        g_agent_locked = status->locked;
                        g_agent_streaming = status->streaming;
                        g_agent_stream_fps = status->frames_per_second;
                        g_agent_snapshotting = status->snapshotting;
                        g_agent_snapshot_interval_seconds =
                            status->snapshot_interval_seconds;
                        g_agent_viewing_broadcast =
                            status->viewing_broadcast;
                    }
                } else if (message->type ==
                           nstu::client::AgentMessageType::snapshot_frame) {
                    if (message->payload.size() <=
                            nstu::control::kMaximumSnapshotTransportJpegBytes +
                                nstu::control::kSnapshotFrameHeaderBytes &&
                        nstu::control::decode_snapshot_frame(message->payload)) {
                        queue_outbound_message(
                            nstu::protocol::CommandType::snapshot_frame,
                            std::move(message->payload));
                    } else {
                        ++g_dropped_snapshot_frames;
                    }
                } else if (message->type ==
                           nstu::client::AgentMessageType::exam_answer_event) {
                    (void)queue_exam_event_payload(message->payload);
                } else if (message->type ==
                           nstu::client::AgentMessageType::pairing_confirmation_reply) {
                    std::uint32_t current_session = 0;
                    nstu::client::PipeProcessIncarnation current_incarnation;
                    if (!pipe.validate_client_process(expected_agent_path.wstring(), &current_session, nullptr, &current_incarnation) ||
                        current_incarnation.pid != incarnation.pid ||
                        current_incarnation.creation_time_100ns != incarnation.creation_time_100ns ||
                        current_session != pairing_peer.session_id) {
                        g_pairing_confirmation.disconnect_agent(pairing_peer);
                        read_failed = true;
                        break;
                    }
                    (void)g_pairing_confirmation.receive_reply(pairing_peer, message->payload);
                } else if (message->type ==
                           nstu::client::AgentMessageType::pairing_select) {
                    record_pairing_selection(message->payload);
                } else if (message->type ==
                           nstu::client::AgentMessageType::exam_programming_request) {
                    const auto request = nstu::exam::programming::decode_request(message->payload);
                    if (!request || request->workstation_policy_ready || !configured_client_id_matches(request->context.client_id)) continue;
                    bool request_authorized = false, stopped = true, policy_ready = false, protected_mode = true;
                    {
                        std::scoped_lock lock(g_programming_policy_mutex);
                        request_authorized = g_programming_issued_context && !g_programming_mode.empty() &&
                            nstu::exam::programming::validate_service_request(*request, *g_programming_issued_context);
                        stopped = g_programming_stopped;
                        protected_mode = g_programming_mode != "practice";
                        policy_ready = g_programming_mode == "practice" || (g_programming_policy_ready &&
                            std::chrono::steady_clock::now() - g_programming_policy_checked < std::chrono::seconds(30));
                    }
                    if (!request_authorized) { programming_unavailable(*request, "context_unavailable"); continue; }
                    if (request->operation == nstu::exam::programming::Operation::ready) {
                        bool accepted = false;
                        {
                            std::scoped_lock lock(g_programming_policy_mutex);
                            if (!stopped && g_programming_ready_requests.size() < 8 &&
                                std::none_of(g_programming_ready_requests.begin(), g_programming_ready_requests.end(),
                                    [&](const auto& queued_ready) { return queued_ready.request_id == request->request_id; })) {
                                g_programming_ready_requests.push_back(*request);
                                accepted = true;
                                g_programming_policy_changed.notify_one();
                            }
                        }
                        if (!accepted) programming_unavailable(*request, "local_queue_unavailable");
                        continue;
                    }
                    if (request->operation == nstu::exam::programming::Operation::run &&
                        (stopped || !policy_ready || (protected_mode && !g_exam_lockdown_controller.is_actually_blocked()))) {
                        programming_unavailable(*request, "workstation_policy_unavailable");
                        continue;
                    }
                    const bool durable = request->operation == nstu::exam::programming::Operation::draft ||
                        request->operation == nstu::exam::programming::Operation::submit ||
                        request->operation == nstu::exam::programming::Operation::finalize;
                    if (durable) {
                        std::string error;
                        if (!g_programming_outbox.enqueue(*request, &error)) {
                            programming_unavailable(*request, "local_outbox_unavailable");
                        } else if (g_outbound_wake_event != nullptr) {
                            SetEvent(g_outbound_wake_event);
                        }
                    } else {
                        if (!queue_programming_request(*request)) programming_unavailable(*request, "local_queue_unavailable");
                    }
                } else if (message->type ==
                           nstu::client::AgentMessageType::exam_state_request) {
                    const auto request =
                        nstu::exam::decode_state_request(message->payload);
                    if (request &&
                        configured_client_id_matches(request->client_id)) {
                        queue_outbound_message(
                            nstu::protocol::CommandType::exam_state_request,
                            std::move(message->payload));
                    }
                } else if (message->type ==
                           nstu::client::AgentMessageType::exam_ready) {
                    // Synchronized-start barrier: relay the agent's readiness
                    // (kiosk up, package verified) to the server, bound to this
                    // service's provisioned identity.
                    const auto report =
                        nstu::exam::decode_exam_ready_report(message->payload);
                    if (report &&
                        configured_client_id_matches(report->client_id)) {
                        queue_outbound_message(
                            nstu::protocol::CommandType::exam_ready,
                            std::move(message->payload));
                    }
                } else if (message->type ==
                           nstu::client::AgentMessageType::chat_submit) {
                    // Relay the student's chat line to the teacher. The server
                    // validates and stores it; bound the size here to match.
                    if (!message->payload.empty() &&
                        message->payload.size() <= 4096) {
                        queue_outbound_message(
                            nstu::protocol::CommandType::client_chat,
                            std::move(message->payload));
                    }
                } else if (message->type ==
                           nstu::client::AgentMessageType::help_request) {
                    // Relay the student's help request to the teacher server.
                    if (!message->payload.empty() &&
                        message->payload.size() <= nstu::control::kMaximumHelpMessageBytes + 16) {
                        queue_outbound_message(
                            nstu::protocol::CommandType::help_request,
                            std::move(message->payload));
                    }
                } else if (message->type ==
                           nstu::client::AgentMessageType::exam_alive) {
                    const auto now_ms = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    g_exam_lockdown_controller.heartbeat(now_ms);
                } else if (message->type ==
                           nstu::client::AgentMessageType::exam_telemetry_samples) {
                    const auto now_ms = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count());
                    std::string telemetry_error;
                    const bool admitted = g_exam_telemetry_router.handle_agent_samples(
                        message->payload, now_ms, &telemetry_error);
                    report_telemetry_result(TelemetryOperation::samples, admitted, telemetry_error);
                }
            }
            if (read_failed) {
                break;
            }
            if (!did_work) {
                Sleep(25);
            }
        }
        g_agent_connected = false;
        g_validated_agent_session = 0;
        g_agent_locked = false;
        g_agent_streaming = false;
        g_agent_stream_fps = 0;
        g_agent_snapshotting = false;
        g_agent_snapshot_interval_seconds = 0;
        g_agent_viewing_broadcast = false;
        const auto meta_disconnect = nstu::control::encode_fleet_metadata(
            nstu::control::FleetMetadataMessage{
                .client_version = NSTU_PROJECT_VERSION,
                .agent_connected = false,
            });
        if (!meta_disconnect.empty()) {
            queue_outbound_message(
                nstu::protocol::CommandType::fleet_metadata,
                meta_disconnect);
        }
        queue_outbound_message(nstu::protocol::CommandType::status_report,
                               nstu::control::encode_status_report(current_status()));
        g_pairing_confirmation.disconnect_agent(pairing_peer);
        {
            std::scoped_lock lock(g_agent_queue_mutex);
            nstu::client::discard_pairing_confirmation_messages(g_agent_queue);
        }
        cancel_pairing_menu();
        pipe.close();
        if (!g_stop_requested.load()) {
            // A replacement agent must never inherit an active exam from a
            // stale interactive process. The agent also stops its host locally
            // when it observes this pipe loss; this queued command covers the
            // short reconnect window and any newly launched process.
            queue_exam_stop();
        }
        if (!g_stop_requested.load()) {
            // A student can close the interactive agent with End Task. Give
            // the desktop a short settling period, then restore the agent in
            // the active session without creating a tight restart loop.
            for (int tick = 0; tick < 10 && !g_stop_requested.load(); ++tick) {
                Sleep(50);
            }
            if (!g_stop_requested.load()) {
                (void)launch_agent();
            }
        }
    }
}

std::filesystem::path client_config_path() {
    const auto root = nstu::deployment::data_root(nullptr);
    return root.empty() ? std::filesystem::path{}
                        : root / L"client-config.bin";
}

std::filesystem::path exam_outbox_path() {
    const auto root = nstu::deployment::data_root(nullptr);
    return root.empty() ? std::filesystem::path{}
                        : root / L"exam-answer-outbox.bin";
}

std::filesystem::path exam_telemetry_outbox_path() {
    const auto root = nstu::deployment::data_root(nullptr);
    return root.empty() ? std::filesystem::path{}
                        : root / L"exam-telemetry-outbox.bin";
}

nstu::control::ClientStatusReport current_status() {
    char hostname[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD hostname_bytes = static_cast<DWORD>(std::size(hostname));
    if (!GetComputerNameA(hostname, &hostname_bytes) || hostname_bytes == 0) {
        strcpy_s(hostname, "NSTU-CLIENT");
    }
    nstu::control::ClientStatusReport status;
    status.hostname = hostname;
    status.locked = nstu::client::compute_observed_lock_state(
        g_agent_connected.load(), g_agent_locked.load());
    status.streaming = g_agent_streaming.load();
    status.snapshotting = g_agent_snapshotting.load();
    status.viewing_broadcast = g_agent_viewing_broadcast.load();
    status.frames_per_second = g_agent_stream_fps.load();
    status.snapshot_interval_seconds =
        g_agent_snapshot_interval_seconds.load();
    status.session_id = WTSGetActiveConsoleSessionId();
    return status;
}

nstu::control::UwfConfigureOutcome wire_uwf_outcome(
    nstu::setup::UwfConfigureOutcome outcome) noexcept {
    using Setup = nstu::setup::UwfConfigureOutcome;
    using Wire = nstu::control::UwfConfigureOutcome;
    switch (outcome) {
    case Setup::armed: return Wire::armed;
    case Setup::already_enabled: return Wire::already_enabled;
    case Setup::unsupported_edition: return Wire::unsupported_edition;
    case Setup::feature_missing: return Wire::feature_missing;
    case Setup::probe_unavailable: return Wire::probe_unavailable;
    case Setup::provider_unavailable: return Wire::provider_unavailable;
    case Setup::reboot_pending: return Wire::reboot_pending;
    case Setup::invalid_data_root: return Wire::invalid_data_root;
    case Setup::readiness_failed: return Wire::readiness_failed;
    case Setup::checkpoint_required: return Wire::checkpoint_required;
    case Setup::access_denied: return Wire::access_denied;
    case Setup::failed: return Wire::failed;
    }
    return Wire::failed;
}

void queue_uwf_report(nstu::control::UwfConfigureReport report) {
    auto payload = nstu::control::encode_uwf_configure_report(report);
    if (!payload.empty()) {
        queue_outbound_message(nstu::protocol::CommandType::uwf_report,
                               std::move(payload));
    }
}

bool schedule_uwf_restart() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_PRIVILEGES requested{};
    requested.PrivilegeCount = 1;
    if (!LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege",
                               &requested.Privileges[0].Luid)) {
        CloseHandle(token);
        return false;
    }
    requested.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    TOKEN_PRIVILEGES previous{};
    DWORD previous_bytes = sizeof(previous);
    SetLastError(ERROR_SUCCESS);
    const bool enabled =
        AdjustTokenPrivileges(token, FALSE, &requested, sizeof(previous),
                              &previous, &previous_bytes) != FALSE &&
        GetLastError() == ERROR_SUCCESS;
    bool scheduled = false;
    if (enabled) {
        // Visible countdown, no forced app close. The operator can cancel with
        // `shutdown /a` during the minute if work still needs saving.
        // Sources:
        // https://learn.microsoft.com/en-us/windows/win32/api/winreg/nf-winreg-initiatesystemshutdownexw
        // https://learn.microsoft.com/en-us/windows/win32/shutdown/system-shutdown-reason-codes
        scheduled = InitiateSystemShutdownExW(
            nullptr,
            const_cast<wchar_t*>(
                L"NSTU reboot-to-restore setup completed. Save work; this "
                L"computer will restart in 60 seconds."),
            60, FALSE, TRUE,
            SHTDN_REASON_MAJOR_APPLICATION |
                SHTDN_REASON_MINOR_INSTALLATION |
                SHTDN_REASON_FLAG_PLANNED) != FALSE;
        if (previous.PrivilegeCount != 0) {
            (void)AdjustTokenPrivileges(token, FALSE, &previous, 0, nullptr,
                                        nullptr);
        }
    }
    CloseHandle(token);
    return scheduled;
}

bool execute_power_action(const nstu::control::PowerActionMessage& message) noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_PRIVILEGES requested{};
    requested.PrivilegeCount = 1;
    if (!LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege",
                               &requested.Privileges[0].Luid)) {
        CloseHandle(token);
        return false;
    }
    requested.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    TOKEN_PRIVILEGES previous{};
    DWORD previous_bytes = sizeof(previous);
    SetLastError(ERROR_SUCCESS);
    const bool enabled =
        AdjustTokenPrivileges(token, FALSE, &requested, sizeof(previous),
                              &previous, &previous_bytes) != FALSE &&
        GetLastError() == ERROR_SUCCESS;
    bool scheduled = false;
    if (enabled) {
        const bool is_reboot = (message.action == nstu::control::PowerActionKind::reboot);
        const BOOL bForceApps = message.force ? TRUE : FALSE;
        const BOOL bRebootAfterShutdown = is_reboot ? TRUE : FALSE;
        const DWORD timeout_seconds = message.force ? 0 : 5;
        wchar_t graceful_msg[] = L"NSTU remote power action requested. Please save open work.";
        wchar_t* lpMessage = message.force ? nullptr : graceful_msg;
        scheduled = InitiateSystemShutdownExW(
            nullptr,
            lpMessage,
            timeout_seconds,
            bForceApps,
            bRebootAfterShutdown,
            SHTDN_REASON_MAJOR_OPERATINGSYSTEM |
                SHTDN_REASON_MINOR_RECONFIG |
                SHTDN_REASON_FLAG_PLANNED) != FALSE;
        if (previous.PrivilegeCount != 0) {
            (void)AdjustTokenPrivileges(token, FALSE, &previous, 0, nullptr,
                                        nullptr);
        }
    }
    CloseHandle(token);
    return scheduled;
}

void configure_uwf_async(bool checkpoint_acknowledged,
                         bool clear_installer_request = false) {
    bool expected = false;
    if (!g_uwf_configuring.compare_exchange_strong(expected, true)) {
        queue_uwf_report({
            .outcome = nstu::control::UwfConfigureOutcome::busy,
            .detail = "UWF configuration is already running",
        });
        return;
    }
    try {
        std::scoped_lock worker_lock(g_uwf_worker_mutex);
        if (g_uwf_worker.joinable()) {
            g_uwf_worker.join();
        }
        std::string server_address;
        std::uint16_t server_port = 0;
        {
            std::scoped_lock endpoint_lock(g_server_endpoint_mutex);
            server_address = g_server_address;
            server_port = g_server_port;
        }
        g_uwf_worker = std::thread([
            checkpoint_acknowledged, clear_installer_request,
            server_address = std::move(server_address), server_port] {
            struct BusyGuard {
                ~BusyGuard() { g_uwf_configuring = false; }
            } guard;
            try {
                bool readiness_passed = true;
                nstu::setup::DiagnosticOptions options;
                options.role = nstu::setup::DiagnosticRole::client;
                options.boot_check = true;
                options.server_address.assign(server_address.begin(),
                                              server_address.end());
                options.server_port = server_port;
                nstu::setup::run_startup_diagnostics(
                    options, {}, [&](nstu::setup::DiagnosticResult result) {
                        if (result.severity ==
                            nstu::setup::DiagnosticSeverity::failure) {
                            readiness_passed = false;
                        }
                    });
                const auto data_root = nstu::deployment::data_root(nullptr);
                const auto result = nstu::setup::configure_uwf({
                    .data_root = data_root,
                    .diagnostic_readiness_passed = readiness_passed,
                    .checkpoint_acknowledged = checkpoint_acknowledged,
                });
                std::string detail = result.detail;
                if (detail.empty()) detail = "UWF configuration failed";
                if (result.reboot_required) {
                    detail = schedule_uwf_restart()
                        ? "UWF is ready; restart scheduled in 60 seconds"
                        : "UWF is ready; automatic restart failed, restart manually";
                }
                detail.resize(std::min(
                    detail.size(), nstu::control::kMaximumUwfDetailBytes));
                queue_uwf_report({
                    .outcome = wire_uwf_outcome(result.outcome),
                    .reboot_required = result.reboot_required,
                    .data_exclusion_ready = result.data_exclusion_added,
                    .registry_exclusion_ready =
                        result.registry_exclusion_added,
                    .detail = std::move(detail),
                });
            } catch (...) {
                queue_uwf_report({
                    .outcome = nstu::control::UwfConfigureOutcome::failed,
                    .detail = "UWF configuration failed unexpectedly",
                });
            }
            if (clear_installer_request) {
                std::string clear_error;
                if (!nstu::client::set_uwf_configuration_requested(
                        false, {}, &clear_error)) {
                    OutputDebugStringA(
                        ("NSTU UWF installer request was not cleared: " +
                         clear_error + "\n")
                            .c_str());
                }
            }
        });
    } catch (...) {
        g_uwf_configuring = false;
        queue_uwf_report({
            .outcome = nstu::control::UwfConfigureOutcome::failed,
            .detail = "UWF configuration worker could not start",
        });
    }
}

// Fleet reboot-to-restore.
//
// The single-client path above reports what a configuration attempt did. That
// report is produced before the restart, so at best it proves UWF was armed.
// A fleet operation has to answer the stronger question the exam gate asks -
// "is this machine protected in the session it is running right now?" - which
// needs a read-only probe plus the boot identity showing a restart really
// happened. Both paths share g_uwf_configuring and the single g_uwf_worker
// slot, so only one of them can ever be touching UWF, and the shutdown join
// already in service_main covers both.

nstu::control::UwfProtectionProbe wire_uwf_probe(
    const nstu::setup::UwfProtectionProbeResult& result) noexcept {
    nstu::control::UwfProtectionProbe probe;
    // A probe that never reached an answer reports nothing at all. "Unknown"
    // and "unprotected" are different states, and the wire format refuses a
    // report carrying observations without a completed probe.
    if (!result.probe_succeeded) {
        return probe;
    }
    probe.probe_succeeded = true;
    probe.filter_current_enabled = result.filter_current_enabled;
    probe.filter_next_enabled = result.filter_next_enabled;
    probe.system_volume_current_protected =
        result.system_volume_current_protected;
    probe.data_exclusion_present = result.data_exclusion_present;
    probe.registry_exclusion_present = result.registry_exclusion_present;
    return probe;
}

// The status codec refuses a detail that is empty, oversized, or not printable
// ASCII, and a refused encode silently drops the whole report. Every detail is
// forced into that shape here rather than trusted to arrive in it.
std::string fleet_detail(std::string detail, const char* fallback) {
    constexpr char kSpace = 0x20;
    for (char& value : detail) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte < 0x20 || byte >= 0x7f) {
            value = kSpace;
        }
    }
    while (!detail.empty() && detail.back() == kSpace) {
        detail.pop_back();
    }
    if (detail.empty()) {
        detail = fallback;
    }
    if (detail.size() > nstu::control::kMaximumUwfDetailBytes) {
        detail.resize(nstu::control::kMaximumUwfDetailBytes);
    }
    return detail;
}

void queue_fleet_status(nstu::control::UwfFleetPhase phase,
                        const nstu::control::UwfProtectionProbe& probe,
                        std::string detail) {
    if (phase == nstu::control::UwfFleetPhase::verified_protected &&
        !nstu::control::probe_proves_protection(probe)) {
        // Fail closed. This phase is what authorizes an exam, so it is never
        // claimed on the strength of anything but the probe in this report.
        phase = nstu::control::UwfFleetPhase::failed;
    }
    nstu::control::UwfFleetStatusReport report;
    {
        std::scoped_lock lock(g_fleet_mutex);
        g_fleet_phase = phase;
        report.operation_id = g_fleet_operation_id;
    }
    report.boot_id = g_boot_id;
    report.phase = phase;
    report.probe = probe;
    report.detail =
        fleet_detail(std::move(detail), "UWF state reported without detail");
    auto payload = nstu::control::encode_uwf_fleet_status_report(report);
    if (payload.empty()) {
        OutputDebugStringA(
            "NSTU UWF fleet status could not be encoded and was dropped\n");
        return;
    }
    queue_outbound_message(nstu::protocol::CommandType::uwf_fleet_status,
                           std::move(payload));
}

// Current-session UWF state cannot change without a restart, and a restart
// replaces g_boot_id along with this cache. The window therefore bounds how
// often a reconnect loop hits WMI without making the answer any less current.
constexpr auto kFleetProbeCacheLifetime = std::chrono::seconds(30);
std::mutex g_fleet_probe_cache_mutex;
std::optional<nstu::setup::UwfProtectionProbeResult> g_fleet_probe_cache;
std::chrono::steady_clock::time_point g_fleet_probe_cache_expiry{};

nstu::setup::UwfProtectionProbeResult probe_uwf_state() {
    {
        std::scoped_lock lock(g_fleet_probe_cache_mutex);
        if (g_fleet_probe_cache &&
            std::chrono::steady_clock::now() < g_fleet_probe_cache_expiry) {
            return *g_fleet_probe_cache;
        }
    }
    nstu::setup::UwfProtectionProbeResult result;
    try {
        result = nstu::setup::probe_uwf_protection(
            nstu::deployment::data_root(nullptr));
    } catch (...) {
        result = {};
        result.detail = "the UWF probe failed unexpectedly";
    }
    {
        std::scoped_lock lock(g_fleet_probe_cache_mutex);
        g_fleet_probe_cache = result;
        g_fleet_probe_cache_expiry =
            std::chrono::steady_clock::now() + kFleetProbeCacheLifetime;
    }
    return result;
}

void invalidate_uwf_probe_cache() {
    std::scoped_lock lock(g_fleet_probe_cache_mutex);
    g_fleet_probe_cache.reset();
}

// Reports what this machine currently is, rather than what an operation hoped
// it would become. The server demotes a previously verified client back to
// verifying the moment it reconnects, and this is the report that resolves it;
// until one arrives, no exam can start here.
void report_current_fleet_state() {
    const auto result = probe_uwf_state();
    const auto probe = wire_uwf_probe(result);
    nstu::control::UwfFleetPhase phase = nstu::control::UwfFleetPhase::idle;
    if (nstu::control::probe_proves_protection(probe)) {
        phase = nstu::control::UwfFleetPhase::verified_protected;
    } else if (result.probe_succeeded && !result.supported_product) {
        phase = nstu::control::UwfFleetPhase::unsupported;
    } else {
        // This machine is demonstrably not protected now. Whatever step an
        // operation had reached is still what the server needs to see, except
        // a verified claim, which this probe has just disproved.
        std::scoped_lock lock(g_fleet_mutex);
        phase =
            g_fleet_phase == nstu::control::UwfFleetPhase::verified_protected
                ? nstu::control::UwfFleetPhase::verifying
                : g_fleet_phase;
    }
    queue_fleet_status(phase, probe, result.detail);
}

void report_current_fleet_state_async() {
    bool expected = false;
    if (!g_uwf_configuring.compare_exchange_strong(expected, true)) {
        // A configuration is already running and reports on its own. Probing
        // underneath it would only describe a half-applied state.
        return;
    }
    try {
        std::scoped_lock worker_lock(g_uwf_worker_mutex);
        if (g_uwf_worker.joinable()) {
            g_uwf_worker.join();
        }
        g_uwf_worker = std::thread([] {
            struct BusyGuard {
                ~BusyGuard() { g_uwf_configuring = false; }
            } guard;
            try {
                report_current_fleet_state();
            } catch (...) {
                OutputDebugStringA(
                    "NSTU UWF fleet state could not be reported\n");
            }
        });
    } catch (...) {
        g_uwf_configuring = false;
    }
}

void configure_uwf_fleet_async(std::uint64_t operation_id,
                               bool checkpoint_acknowledged,
                               bool restart_requested) {
    if (operation_id == 0) {
        // Every later status report is matched back by operation id, so an
        // unattributable request is refused rather than half honoured.
        return;
    }
    bool duplicate = false;
    {
        std::scoped_lock lock(g_fleet_mutex);
        duplicate = g_fleet_operation_id == operation_id;
        if (!duplicate) {
            g_fleet_operation_id = operation_id;
            g_fleet_phase = nstu::control::UwfFleetPhase::requested;
        }
    }
    if (duplicate) {
        // The server retransmits when a reply is lost. Re-running the arming
        // sequence - above all re-scheduling a restart - on a duplicate would
        // be a far worse answer than repeating where this machine got to.
        report_current_fleet_state_async();
        return;
    }
    bool expected = false;
    if (!g_uwf_configuring.compare_exchange_strong(expected, true)) {
        queue_fleet_status(
            nstu::control::UwfFleetPhase::failed, {},
            "a UWF operation is already running on this computer");
        return;
    }
    try {
        std::scoped_lock worker_lock(g_uwf_worker_mutex);
        if (g_uwf_worker.joinable()) {
            g_uwf_worker.join();
        }
        std::string server_address;
        std::uint16_t server_port = 0;
        {
            std::scoped_lock endpoint_lock(g_server_endpoint_mutex);
            server_address = g_server_address;
            server_port = g_server_port;
        }
        g_uwf_worker = std::thread([checkpoint_acknowledged, restart_requested,
                                    server_address = std::move(server_address),
                                    server_port] {
            struct BusyGuard {
                ~BusyGuard() { g_uwf_configuring = false; }
            } guard;
            try {
                // Proof first, mutation only where it is missing. A machine
                // already protected in the session it is running needs
                // nothing armed and, above all, no classroom reboot.
                invalidate_uwf_probe_cache();
                auto result = probe_uwf_state();
                auto probe = wire_uwf_probe(result);
                if (nstu::control::probe_proves_protection(probe)) {
                    queue_fleet_status(
                        nstu::control::UwfFleetPhase::verified_protected, probe,
                        result.detail);
                    return;
                }
                if (result.probe_succeeded && !result.supported_product) {
                    queue_fleet_status(
                        nstu::control::UwfFleetPhase::unsupported, probe,
                        result.detail);
                    return;
                }
                queue_fleet_status(nstu::control::UwfFleetPhase::configuring,
                                   probe, "running UWF readiness checks");

                bool readiness_passed = true;
                nstu::setup::DiagnosticOptions options;
                options.role = nstu::setup::DiagnosticRole::client;
                options.boot_check = true;
                options.server_address.assign(server_address.begin(),
                                              server_address.end());
                options.server_port = server_port;
                nstu::setup::run_startup_diagnostics(
                    options, {}, [&](nstu::setup::DiagnosticResult check) {
                        if (check.severity ==
                            nstu::setup::DiagnosticSeverity::failure) {
                            readiness_passed = false;
                        }
                    });
                const auto configured = nstu::setup::configure_uwf({
                    .data_root = nstu::deployment::data_root(nullptr),
                    .diagnostic_readiness_passed = readiness_passed,
                    .checkpoint_acknowledged = checkpoint_acknowledged,
                });

                // Re-read afterwards so the report carries observed state
                // rather than the opinion of the configure call itself.
                invalidate_uwf_probe_cache();
                result = probe_uwf_state();
                probe = wire_uwf_probe(result);

                using Outcome = nstu::setup::UwfConfigureOutcome;
                const bool armed =
                    configured.outcome == Outcome::armed ||
                    configured.outcome == Outcome::already_enabled ||
                    configured.outcome == Outcome::reboot_pending;
                if (!armed) {
                    queue_fleet_status(
                        configured.outcome == Outcome::unsupported_edition
                            ? nstu::control::UwfFleetPhase::unsupported
                            : nstu::control::UwfFleetPhase::failed,
                        probe, configured.detail);
                    return;
                }
                if (!restart_requested) {
                    // Armed, but the operator did not ask for the restart that
                    // would make it real. Saying so is the honest answer, and
                    // the exam gate still refuses this machine.
                    queue_fleet_status(
                        nstu::control::UwfFleetPhase::awaiting_restart, probe,
                        "UWF is armed; restart this computer to apply it");
                    return;
                }
                if (!schedule_uwf_restart()) {
                    queue_fleet_status(
                        nstu::control::UwfFleetPhase::awaiting_restart, probe,
                        "UWF is armed; the automatic restart failed, restart "
                        "this computer manually");
                    return;
                }
                queue_fleet_status(
                    nstu::control::UwfFleetPhase::restarting, probe,
                    "UWF is armed; this computer restarts in 60 seconds");
            } catch (...) {
                queue_fleet_status(nstu::control::UwfFleetPhase::failed, {},
                                   "the UWF operation failed unexpectedly");
            }
        });
    } catch (...) {
        g_uwf_configuring = false;
        queue_fleet_status(nstu::control::UwfFleetPhase::failed, {},
                           "the UWF operation worker could not start");
    }
}

std::string bytes_to_hex(std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned int>(byte);
        result.push_back(digits[(value >> 4u) & 0x0fu]);
        result.push_back(digits[value & 0x0fu]);
    }
    return result;
}

std::filesystem::path utf8_to_path(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), wide.data(),
                            length) != length) {
        return {};
    }
    return std::filesystem::path(wide);
}

void run_exam_arm_worker(
    std::uint64_t token,
    nstu::exam::ExamStartRequest request,
    nstu::security::ClientId configured_client_id) {
    struct ArmingGuard {
        std::uint64_t token;
        ~ArmingGuard() {
            (void)g_exam_arm_lifecycle_gate.complete(token, [] { g_exam_arming = false; }, [] {});
        }
    } arming_guard{token};
    try {
        std::string data_root_error;
        const auto data_root = nstu::deployment::data_root(&data_root_error);
        if (data_root.empty()) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "exam_lockdown",
                       "verify_package", "failed",
                       "data root unavailable: " + data_root_error);
            return;
        }

        const auto package_root = utf8_to_path(request.package_root);
        const auto web_root = utf8_to_path(request.web_root);
        if (package_root.empty() ||
            (!request.web_root.empty() && web_root.empty())) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "exam_lockdown",
                       "verify_package", "failed",
                       "package or web root is not valid UTF-8");
            return;
        }

        std::string path_error;
        if (!nstu::client::validate_exam_path_policy(
                data_root, package_root, web_root, {}, &path_error)) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "exam_lockdown",
                       "verify_package", "failed",
                       "path policy rejected: " + path_error);
            return;
        }

        nstu::client::ExamPackageReport report;
        std::string inspect_error;
        const std::string digest_hex = bytes_to_hex(request.package_digest);
        if (!nstu::client::inspect_exam_package(
                package_root, web_root, digest_hex,
                /*require_digest=*/true, report, &inspect_error)) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "exam_lockdown",
                       "verify_package", "failed",
                       "package inspection failed: " + inspect_error);
            return;
        }

        nstu::client::ExamLockdownPolicy policy;
        std::string policy_error;
        if (!nstu::client::extract_exam_lockdown_policy(
                report.manifest_json, policy, &policy_error)) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "exam_lockdown",
                       "extract_policy", "failed",
                       "policy extraction failed: " + policy_error);
            return;
        }

        if (!policy.programming_mode.empty()) {
            const nstu::exam::StateRequest context{request.package_id, request.package_digest, request.client_id,
                                                  request.session_id, request.candidate_id};
            std::scoped_lock lock(g_programming_policy_mutex);
            if (g_programming_issued_context && same_programming_context(*g_programming_issued_context, context) &&
                g_exam_lockdown_controller.current_epoch() == token && !g_programming_stopped) {
                g_programming_mode = policy.programming_mode;
                g_programming_policy_changed.notify_all();
            }
        }

        const bool protected_programming = !policy.programming_mode.empty() && policy.programming_mode != "practice";
        if (policy.allowed_origins.empty() && !protected_programming) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::info, "exam_lockdown",
                       "arm", "skipped", "manifest has no allowedOrigins");
            return;
        }

        auto resolved_ips =
            nstu::client::resolve_allowed_origins(policy.allowed_origins);
        if (resolved_ips.empty() && !protected_programming) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "exam_lockdown",
                       "arm", "skipped",
                       "declared origins failed to resolve");
            return;
        }

        std::string teacher_address;
        {
            std::scoped_lock lock(g_server_endpoint_mutex);
            teacher_address = g_server_address;
        }
        if (!teacher_address.empty()) {
            std::vector<std::string> teacher_origins = {teacher_address};
            const auto teacher_ips =
                nstu::client::resolve_allowed_origins(teacher_origins);
            for (const auto tip : teacher_ips) {
                resolved_ips.push_back(tip);
            }
            std::sort(resolved_ips.begin(), resolved_ips.end());
            resolved_ips.erase(
                std::unique(resolved_ips.begin(), resolved_ips.end()),
                resolved_ips.end());
        }

        nstu::client::ExamLockdownArmParams arm_params;
        arm_params.session_id = request.session_id;
        arm_params.client_id = request.client_id;
        arm_params.package_verified = true;
        arm_params.duration_seconds = policy.duration_seconds;
        arm_params.allowed_ipv4 = std::move(resolved_ips);

        const auto now_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());

        std::string arm_error;
        if (!g_exam_lockdown_controller.arm(
                token, arm_params, configured_client_id, now_ms, &arm_error)) {
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "exam_lockdown",
                       "arm", "rejected", arm_error);
        } else {
            (void)g_exam_arm_lifecycle_gate.complete(token, [] {
                g_app_suppression_executor.arm();
                g_exam_arming = false;
                emit_audit(nstu::audit::Category::security,
                           nstu::audit::Severity::info, "exam_lockdown", "arm", "success");
            }, [token] {
                // A newer attempt owns a different controller epoch and must survive.
                if (g_exam_lockdown_controller.current_epoch() == token) {
                    g_exam_lockdown_controller.disarm();
                }
            });
        }
    } catch (...) {
        emit_audit(nstu::audit::Category::security,
                   nstu::audit::Severity::warning, "exam_lockdown",
                   "arm", "failed", "unexpected exception in arm worker");
    }
}

struct ActiveFileReceiveSession {
    std::uint64_t session_id = 0;
    std::uint64_t total_size = 0;
    std::uint64_t bytes_received = 0;
    nstu::security::Sha256Digest expected_sha256{};
    std::string filename;
    nstu::client::StagedHandoutSession staging;
    bool active = false;
};

std::mutex g_file_receive_mutex;
ActiveFileReceiveSession g_file_receive_session;

std::filesystem::path get_staging_data_root() {
    auto root = nstu::deployment::data_root(nullptr);
    if (root.empty()) {
        wchar_t local[MAX_PATH]{};
        const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) return {};
        root = std::filesystem::path(local) / L"NSTU";
    }
    return root;
}

void send_file_dist_status(std::uint64_t session_id,
                           std::uint64_t bytes_received,
                           nstu::file_dist::FileDistStatus status) {
    const auto encoded = nstu::file_dist::encode_file_dist_status(
        nstu::file_dist::FileDistStatusMessage{
            .session_id = session_id,
            .bytes_received = bytes_received,
            .status = status,
        });
    std::vector<std::byte> payload(encoded.size());
    std::memcpy(payload.data(), encoded.data(), encoded.size());
    queue_outbound_message(nstu::protocol::CommandType::file_dist_status,
                           std::move(payload));
}

void handle_server_command(
    const nstu::control::AuthenticatedCommand& command) {
    switch (command.envelope.type) {
    case nstu::protocol::CommandType::lock:
        set_desired_lock(true);
        break;
    case nstu::protocol::CommandType::unlock:
        set_desired_lock(false);
        break;
    case nstu::protocol::CommandType::chat:
        if (command.payload.size() <= nstu::client::kMaximumAgentPayloadBytes) {
            queue_agent_message({nstu::client::AgentMessageType::chat,
                                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::start_stream: {
        const auto fps =
            nstu::control::decode_start_stream_request(command.payload);
        if (fps) {
            queue_agent_message(
                {nstu::client::AgentMessageType::start_stream,
                 {static_cast<std::byte>(*fps)}});
        }
        break;
    }
    case nstu::protocol::CommandType::stop_stream:
        queue_agent_message(
            {nstu::client::AgentMessageType::stop_stream, {}});
        break;
    case nstu::protocol::CommandType::keyframe_request:
        queue_agent_message(
            {nstu::client::AgentMessageType::keyframe_request, {}});
        break;
    case nstu::protocol::CommandType::start_snapshots:
        if (nstu::control::decode_snapshot_schedule(command.payload)) {
            queue_agent_message(
                {nstu::client::AgentMessageType::start_snapshots,
                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::stop_snapshots:
        queue_agent_message(
            {nstu::client::AgentMessageType::stop_snapshots, {}});
        break;
    case nstu::protocol::CommandType::overlay_stroke:
        if (nstu::control::decode_overlay_stroke(command.payload)) {
            queue_agent_message(
                {nstu::client::AgentMessageType::overlay_stroke,
                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::overlay_erase:
        if (nstu::control::decode_overlay_stroke(command.payload)) {
            queue_agent_message(
                {nstu::client::AgentMessageType::overlay_erase,
                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::overlay_clear:
        queue_agent_message(
            {nstu::client::AgentMessageType::overlay_clear, {}});
        break;
    case nstu::protocol::CommandType::host_snapshot:
        if (nstu::control::decode_snapshot_frame(command.payload)) {
            queue_agent_message(
                {nstu::client::AgentMessageType::host_snapshot,
                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::host_broadcast_mode:
        if (nstu::control::decode_broadcast_mode(command.payload)) {
            queue_agent_message(
                {nstu::client::AgentMessageType::host_broadcast_mode,
                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::host_broadcast_stop:
        queue_agent_message(
            {nstu::client::AgentMessageType::host_broadcast_stop, {}});
        break;
    case nstu::protocol::CommandType::remote_start:
        if (nstu::client::is_remote_blocked_by_exam(
                g_exam_arming.load(), g_exam_lockdown_controller.is_armed())) {
            OutputDebugStringA("NSTU remote_start rejected: exam is active\n");
            break;
        }
        queue_agent_message({nstu::client::AgentMessageType::remote_start, {}});
        g_stream_host_supervisor.handle_remote_session_start();
        break;
    case nstu::protocol::CommandType::remote_input:
        if (!nstu::client::is_remote_blocked_by_exam(
                g_exam_arming.load(), g_exam_lockdown_controller.is_armed()) &&
            nstu::client::decode_remote_input(command.payload)) {
            queue_agent_message({nstu::client::AgentMessageType::remote_input,
                                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::remote_end:
        queue_agent_message({nstu::client::AgentMessageType::remote_end, {}});
        g_stream_host_supervisor.handle_remote_session_stop();
        break;
    case nstu::protocol::CommandType::exam_start: {
        g_stream_host_supervisor.handle_exam_lockdown();
        queue_agent_message({nstu::client::AgentMessageType::remote_end, {}});
        // The TCP command is authenticated by the client control session.
        // Bind the variable-length request to the identity provisioned for
        // this service before it crosses into the interactive agent.
        const auto request =
            nstu::exam::decode_exam_start_request(command.payload);
        if (request && configured_client_id_matches(request->client_id)) {
            const auto token = g_exam_arm_lifecycle_gate.begin_attempt([&] {
                g_exam_arming = true;
                {
                    std::scoped_lock lock(g_programming_policy_mutex);
                    g_programming_issued_context = nstu::exam::StateRequest{request->package_id, request->package_digest,
                        request->client_id, request->session_id, request->candidate_id};
                    g_programming_mode.clear();
                    g_programming_stopped = false;
                    g_programming_policy_ready = false;
                    g_programming_policy_changed.notify_all();
                }
                queue_agent_message({nstu::client::AgentMessageType::exam_start,
                                     command.payload});
                return g_exam_lockdown_controller.begin_attempt();
            });
            nstu::security::ClientId current_client_id{};
            {
                std::scoped_lock lock(g_client_identity_mutex);
                current_client_id = g_configured_client_id;
            }
            std::scoped_lock worker_lock(g_exam_arm_worker_mutex);
            g_exam_arm_worker = std::jthread(
                [token, req = *request, current_client_id]() {
                    run_exam_arm_worker(token, req, current_client_id);
                });
        }
        break;
    }
    case nstu::protocol::CommandType::exam_stop:
        if (command.payload.empty()) {
            queue_exam_stop();
            const auto snapshot =
                g_exam_telemetry_router.handle_explicit_stop_with_outcome();
            report_telemetry_stop(snapshot);
        }
        break;
    case nstu::protocol::CommandType::help_ack:
        if (nstu::control::decode_help_ack(command.payload).has_value()) {
            queue_agent_message({nstu::client::AgentMessageType::help_ack,
                                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::launch_url:
        if (g_exam_lockdown_controller.is_armed()) {
            break;
        }
        if (nstu::control::decode_launch_url(command.payload).has_value()) {
            queue_agent_message({nstu::client::AgentMessageType::launch_url,
                                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::power_action: {
        if (g_exam_lockdown_controller.is_armed()) {
            OutputDebugStringA("NSTU power action rejected: exam lockdown is armed\n");
            break;
        }
        const auto power_msg = nstu::control::decode_power_action(command.payload);
        if (!power_msg.has_value()) {
            OutputDebugStringA("NSTU invalid power action command payload\n");
            break;
        }
        execute_power_action(*power_msg);
        break;
    }
    case nstu::protocol::CommandType::exam_telemetry_enable: {
        std::string telemetry_error;
        const bool enabled = g_exam_telemetry_router.handle_server_enable(
            command.payload, &telemetry_error);
        report_telemetry_result(TelemetryOperation::enable, enabled, telemetry_error);
        break;
    }
    case nstu::protocol::CommandType::exam_telemetry_ack: {
        const auto now_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        std::string telemetry_error;
        const auto applied = g_exam_telemetry_router.handle_server_ack(
            command.payload, now_ms, &telemetry_error);
        const bool succeeded = applied == nstu::exam::TelemetryAckApplyResult::retired ||
                               applied == nstu::exam::TelemetryAckApplyResult::retry_scheduled;
        if (!succeeded && telemetry_error.empty()) {
            telemetry_error = applied == nstu::exam::TelemetryAckApplyResult::deleted_terminal
                ? "telemetry ACK terminal rejection"
                : applied == nstu::exam::TelemetryAckApplyResult::storage_failed
                    ? "telemetry ACK persistence failed" : "telemetry ACK did not match";
        }
        report_telemetry_result(TelemetryOperation::ack, succeeded, telemetry_error);
        break;
    }
    case nstu::protocol::CommandType::exam_begin: {
        // Authenticated server release of the synchronized start. Bind the
        // authoritative begin to this service's provisioned identity before it
        // reaches the interactive agent.
        const auto begin =
            nstu::exam::decode_exam_begin_command(command.payload);
        if (begin && configured_client_id_matches(begin->client_id)) {
            queue_agent_message({nstu::client::AgentMessageType::exam_begin,
                                 command.payload});
            g_exam_lockdown_controller.update_duration(begin->duration_seconds);
        }
        break;
    }
    case nstu::protocol::CommandType::exam_answer_ack: {
        const auto ack = nstu::exam::decode_answer_ack(command.payload);
        if (!ack) {
            break;
        }
        const bool durable_ack =
            ack->status == nstu::exam::AnswerAckStatus::accepted ||
            ack->status == nstu::exam::AnswerAckStatus::duplicate;
        bool outbox_ready = false;
        bool outbox_acknowledged = false;
        std::string outbox_ack_error;
        if (durable_ack) {
            std::scoped_lock lock(g_exam_outbox_state_mutex);
            outbox_ready = g_exam_outbox_ready;
            if (outbox_ready) {
                outbox_acknowledged = g_exam_outbox.acknowledge(
                    ack->session_id, ack->sequence, ack->event_hash,
                    &outbox_ack_error);
            }
        }
        std::vector<std::string> matching_keys;
        {
            std::scoped_lock lock(g_exam_inflight_mutex);
            for (const auto& [key, context] : g_exam_inflight) {
                (void)context;
                if (inflight_matches_ack(key, ack->session_id,
                                         ack->sequence, ack->event_hash)) {
                    matching_keys.push_back(key);
                }
            }
            const auto key_is_matched = [&](const std::string& key) {
                return std::find(matching_keys.begin(), matching_keys.end(),
                                 key) != matching_keys.end();
            };
            std::erase_if(g_exam_inflight, [&](const auto& entry) {
                return key_is_matched(entry.first);
            });
            if (outbox_acknowledged) {
                std::erase_if(g_exam_retry_after, [&](const auto& entry) {
                    return key_is_matched(entry.first);
                });
            } else {
                const auto retry_at = std::chrono::steady_clock::now() +
                    (durable_ack ? kExamRejectedRetryDelay
                                 : exam_retry_delay(ack->status));
                for (const auto& key : matching_keys) {
                    // The next send is deliberately delayed. This keeps a
                    // rejected or temporarily unavailable event durable
                    // without spinning the control loop or dropping it.
                    g_exam_retry_after.insert_or_assign(key, retry_at);
                }
            }
            if (matching_keys.empty()) {
                // Do not associate a stale or malformed response with a
                // context using session/sequence alone.  A unique boundary
                // is safe only as a retry hint; the in-flight record remains
                // until the timeout above releases it, and no ACK is exposed
                // to the browser.
                std::vector<std::string> boundary_keys;
                for (const auto& [key, context] : g_exam_inflight) {
                    (void)context;
                    if (inflight_matches_boundary(key, ack->session_id,
                                                   ack->sequence)) {
                        boundary_keys.push_back(key);
                    }
                }
                if (boundary_keys.size() == 1) {
                    g_exam_retry_after.insert_or_assign(
                        boundary_keys.front(),
                        std::chrono::steady_clock::now() +
                            exam_retry_delay(ack->status));
                }
            }
        }
        // A response that cannot be tied to the exact in-flight event is
        // stale or malformed.  Never forward it to the browser, where a
        // session/sequence-only check could mutate the wrong context.
        if (matching_keys.empty()) {
            break;
        }
        if (durable_ack && (!outbox_ready || !outbox_acknowledged)) {
            const auto detail = outbox_ack_error.empty()
                                    ? (outbox_ready
                                           ? "durable outbox rejected ACK"
                                           : "durable outbox is unavailable")
                                    : outbox_ack_error;
            OutputDebugStringA(("NSTU exam ACK suppressed: " + detail +
                                "\n")
                                   .c_str());
            // An accepted/duplicate ACK is exposed to the exam UI only after
            // the local write-ahead outbox has verified and retired the exact
            // event hash. Otherwise the UI could discard an answer that is
            // still only present in volatile transport state.
            break;
        }
        queue_agent_message(
            {nstu::client::AgentMessageType::exam_answer_ack,
             command.payload});
        break;
    }
    case nstu::protocol::CommandType::uwf_configure: {
        const auto acknowledged =
            nstu::control::decode_uwf_configure_request(command.payload);
        if (acknowledged) {
            configure_uwf_async(*acknowledged);
        }
        break;
    }
    case nstu::protocol::CommandType::uwf_fleet_configure: {
        const auto request =
            nstu::control::decode_uwf_fleet_configure_request(command.payload);
        if (!request) {
            break;
        }
        // The recovery-checkpoint acknowledgement is not re-checked here on
        // purpose: configure_uwf() owns that gate and reports exactly why it
        // refused, so a teacher sees one answer rather than two.
        emit_audit(nstu::audit::Category::uwf, nstu::audit::Severity::info,
                   "client_uwf", "fleet_configure_received",
                   request->restart_requested ? "restart_requested"
                                               : "no_restart",
                   {}, request->operation_id);
        configure_uwf_fleet_async(request->operation_id,
                                  request->checkpoint_acknowledged,
                                  request->restart_requested);
        break;
    }
    case nstu::protocol::CommandType::audit_ack: {
        const auto sequence =
            nstu::audit::decode_audit_ack(command.payload);
        if (sequence) {
            g_audit_spool.acknowledge(*sequence);
        }
        break;
    }
    case nstu::protocol::CommandType::freeze_set: {
        const auto requested =
            nstu::control::decode_freeze_state(command.payload);
        if (!requested) {
            break;
        }
        std::string freeze_error;
        const bool applied =
            apply_remote_freeze_state(*requested, &freeze_error);
        if (!applied) {
            OutputDebugStringA(("NSTU managed mode not applied: " +
                                (freeze_error.empty()
                                     ? std::string("registry write failed")
                                     : freeze_error) +
                                "\n")
                                   .c_str());
        }
        // What this machine is now, not what it was asked to be. A teacher
        // whose freeze did not take has to see that here rather than find out
        // when a student stops the service.
        queue_outbound_message(
            nstu::protocol::CommandType::freeze_report,
            nstu::control::encode_freeze_state(g_frozen.load()));
        break;
    }
    case nstu::protocol::CommandType::exam_state_response:
        if (const auto response =
                nstu::exam::decode_state_response(command.payload);
            response && configured_client_id_matches(response->client_id)) {
            queue_agent_message(
                {nstu::client::AgentMessageType::exam_state_response,
                 command.payload});
        }
        break;
    case nstu::protocol::CommandType::exam_programming_response: {
        const std::string json(reinterpret_cast<const char*>(command.payload.data()), command.payload.size());
        const auto response = nstu::exam::programming::parse_response_json(json);
        if (response && configured_client_id_matches(response->context.client_id)) {
            std::string error;
            if (g_programming_outbox.acknowledge(*response, &error)) {
                std::scoped_lock lock(g_programming_retry_mutex);
                g_programming_retry_after.erase(nstu::exam::programming::context_json(response->context) + response->request_id);
            }
            queue_agent_message({nstu::client::AgentMessageType::exam_programming_response, command.payload});
        }
        break;
    }
    case nstu::protocol::CommandType::file_dist_start: {
        const auto u8_span = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(command.payload.data()),
            command.payload.size());
        const auto msg = nstu::file_dist::decode_file_dist_start(u8_span);
        if (!msg) {
            break;
        }
        if (g_exam_lockdown_controller.is_armed()) {
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::rejected_exam_active);
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "file_distribution",
                       "start", "rejected", "exam lockdown active");
            break;
        }
        if (!nstu::file_dist::is_safe_filename(msg->filename)) {
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::rejected_unsafe_path);
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "file_distribution",
                       "start", "rejected", "unsafe filename rejected");
            break;
        }
        if (msg->file_size > nstu::file_dist::kMaxFileSize) {
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::rejected_quota_exceeded);
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::warning, "file_distribution",
                       "start", "rejected", "file size quota exceeded");
            break;
        }

        std::scoped_lock lock(g_file_receive_mutex);
        g_file_receive_session = {};
        const auto data_root = get_staging_data_root();
        std::string staging_error;
        if (!g_file_receive_session.staging.begin(data_root, msg->filename, &staging_error)) {
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::rejected_unsafe_path);
            emit_audit(nstu::audit::Category::security, nstu::audit::Severity::warning,
                       "file_distribution", "start", "rejected", staging_error);
            break;
        }

        g_file_receive_session.session_id = msg->session_id;
        g_file_receive_session.total_size = msg->file_size;
        g_file_receive_session.bytes_received = 0;
        g_file_receive_session.expected_sha256 = msg->sha256;
        g_file_receive_session.filename = msg->filename;
        g_file_receive_session.active = true;

        send_file_dist_status(msg->session_id, 0,
                              nstu::file_dist::FileDistStatus::in_progress);
        break;
    }
    case nstu::protocol::CommandType::file_dist_chunk: {
        const auto u8_span = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(command.payload.data()),
            command.payload.size());
        const auto msg = nstu::file_dist::decode_file_dist_chunk(u8_span);
        if (!msg) {
            break;
        }

        std::scoped_lock lock(g_file_receive_mutex);
        if (!g_file_receive_session.active ||
            g_file_receive_session.session_id != msg->session_id) {
            break;
        }

        if (g_exam_lockdown_controller.is_armed()) {
            g_file_receive_session = {};
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::rejected_exam_active);
            break;
        }

        if (msg->offset != g_file_receive_session.bytes_received ||
            g_file_receive_session.bytes_received + msg->data.size() > g_file_receive_session.total_size) {
            g_file_receive_session = {};
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::write_error);
            break;
        }

        if (!g_file_receive_session.staging.write_chunk(std::as_bytes(std::span(msg->data)))) {
            g_file_receive_session = {};
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::write_error);
            break;
        }

        g_file_receive_session.bytes_received += msg->data.size();
        send_file_dist_status(g_file_receive_session.session_id,
                              g_file_receive_session.bytes_received,
                              nstu::file_dist::FileDistStatus::in_progress);
        break;
    }
    case nstu::protocol::CommandType::file_dist_finish: {
        const auto u8_span = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(command.payload.data()),
            command.payload.size());
        const auto msg = nstu::file_dist::decode_file_dist_finish(u8_span);
        if (!msg) {
            break;
        }

        std::scoped_lock lock(g_file_receive_mutex);
        if (!g_file_receive_session.active ||
            g_file_receive_session.session_id != msg->session_id) {
            break;
        }

        if (g_exam_lockdown_controller.is_armed()) {
            g_file_receive_session = {};
            send_file_dist_status(msg->session_id, 0,
                                  nstu::file_dist::FileDistStatus::rejected_exam_active);
            break;
        }

        if (g_file_receive_session.bytes_received != g_file_receive_session.total_size) {
            const auto session_id = g_file_receive_session.session_id;
            g_file_receive_session = {};
            send_file_dist_status(session_id, 0, nstu::file_dist::FileDistStatus::write_error);
            break;
        }
        std::string verify_error;
        if (!g_file_receive_session.staging.verify_sha256(g_file_receive_session.expected_sha256,
                g_file_receive_session.total_size, &verify_error)) {
            const auto session_id = g_file_receive_session.session_id;
            g_file_receive_session = {};
            send_file_dist_status(session_id, 0, nstu::file_dist::FileDistStatus::hash_mismatch);
            emit_audit(nstu::audit::Category::security,
                       nstu::audit::Severity::error, "file_distribution",
                       "finish", "failed", verify_error);
            break;
        }

        wchar_t public_buf[MAX_PATH]{};
        const DWORD public_length = GetEnvironmentVariableW(L"PUBLIC", public_buf, MAX_PATH);
        std::filesystem::path published_path;
        std::string publish_error;
        if (public_length == 0 || public_length >= MAX_PATH ||
            !g_file_receive_session.staging.publish(
                std::filesystem::path(public_buf), g_file_receive_session.filename,
                &published_path, &publish_error)) {
            const auto session_id = g_file_receive_session.session_id;
            g_file_receive_session = {};
            send_file_dist_status(session_id, 0,
                                  nstu::file_dist::FileDistStatus::rejected_unsafe_path);
            emit_audit(nstu::audit::Category::security, nstu::audit::Severity::warning,
                       "file_distribution", "publish", "rejected",
                       publish_error.empty() ? "public handout directory unavailable" : publish_error);
            break;
        }

        if (!publish_error.empty()) {
            emit_audit(nstu::audit::Category::system, nstu::audit::Severity::warning,
                       "file_distribution", "staging_cleanup", "warning", publish_error);
        }
        const auto final_session_id = g_file_receive_session.session_id;
        const auto final_size = g_file_receive_session.total_size;
        g_file_receive_session = {};

        send_file_dist_status(final_session_id, final_size,
                              nstu::file_dist::FileDistStatus::completed);
        emit_audit(nstu::audit::Category::system,
                   nstu::audit::Severity::info, "file_distribution",
                   "finish", "success", "file staged successfully; no auto-execution");
        break;
    }
    case nstu::protocol::CommandType::file_dist_cancel: {
        const auto u8_span = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(command.payload.data()),
            command.payload.size());
        const auto msg = nstu::file_dist::decode_file_dist_cancel(u8_span);
        if (!msg) {
            break;
        }

        std::scoped_lock lock(g_file_receive_mutex);
        if (g_file_receive_session.active &&
            g_file_receive_session.session_id == msg->session_id) {
            const auto session_id = g_file_receive_session.session_id;
            g_file_receive_session = {};
            send_file_dist_status(session_id, 0,
                                  nstu::file_dist::FileDistStatus::cancelled);
        }
        break;
    }
    default:
        break;
    }
}

// One whole pairing attempt for a machine that holds no key yet. Nothing
// here grants anything by itself: the operator at the server decides, and
// the person at this machine has to be able to read the same six digits,
// which is why an attempt is not started at all when no agent is on the
// desktop to show them. Returns true only once a usable identity is on
// disk.
bool attempt_pairing(const std::stop_token& stop_token,
                     const std::filesystem::path& path,
                     std::span<const std::byte> entropy) {
    if (!g_agent_connected.load()) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < g_next_pairing_sweep) {
        return false;
    }
    g_next_pairing_sweep = now + kPairingSweepInterval;
    pairing_debug("sweep: broadcasting NSTP probes");
    std::string discovery_error;
    auto candidates = nstu::discovery::discover_pairing_candidates(
        {}, &discovery_error);
    pairing_debug(candidates.empty()
        ? "sweep: 0 candidates; " +
              (discovery_error.empty() ? std::string("no detail")
                                       : discovery_error)
        : "sweep: discovered " + std::to_string(candidates.size()) +
              " candidate(s), first=" + candidates.front().address + ":" +
              std::to_string(candidates.front().port) + " name=" +
              candidates.front().server_name);
    if (candidates.empty() || stop_token.stop_requested()) {
        return false;
    }
    // A room preference from the installer routes this machine straight to its
    // own classroom's server when that server is answering, so a labelled fleet
    // pairs with no menu at all. It is only a hint: the operator's six-digit
    // approval still gates the pairing, so a wrong or absent room degrades to
    // the menu or a paused sweep, never to a silent mis-pairing. Matching runs
    // against the full sweep result, before the menu clamp below, so a server
    // beyond the menu bound can still be found by name.
    const std::string preferred_room = nstu::client::read_preferred_room_seed();
    const auto room_selection = nstu::client::select_preferred_room_candidate(
        candidates, preferred_room);
    std::size_t chosen = 0;
    if (room_selection.kind == nstu::client::RoomSelection::matched) {
        chosen = room_selection.index;
    } else if (room_selection.kind ==
               nstu::client::RoomSelection::unmatched) {
        // A room was asked for but no single server here carries it. Rather
        // than pair to the wrong classroom, wait for the next sweep by which
        // time the right server may have come up.
        return false;
    } else {
        // No preference configured: today's behaviour. Clamp to the menu bound,
        // then let a student skip the menu only when there is one server. One
        // server on the LAN is the ordinary classroom, and asking a student to
        // pick the only name on a list teaches them nothing; the approval on
        // the far side is what makes this safe to skip, not the menu.
        if (candidates.size() > nstu::client::kMaximumPairingChoices) {
            candidates.resize(nstu::client::kMaximumPairingChoices);
        }
        if (candidates.size() > 1) {
            std::vector<nstu::client::AgentPairingChoice> choices;
            choices.reserve(candidates.size());
            for (const auto& candidate : candidates) {
                choices.push_back({candidate.server_name, candidate.address,
                                   candidate.port});
            }
            auto payload =
                nstu::client::encode_agent_pairing_choices(choices);
            if (payload.empty()) {
                return false;
            }
            open_pairing_menu(candidates.size());
            queue_agent_message(
                {nstu::client::AgentMessageType::pairing_choices,
                 std::move(payload)});
            const auto selection = await_pairing_selection(stop_token);
            if (!selection) {
                return false;
            }
            chosen = *selection;
        }
    }

    std::string identity_error;
    const auto uuid = nstu::client::machine_uuid(&identity_error);
    if (uuid.empty()) {
        queue_pairing_status(nstu::client::PairingOutcome::failed,
                             identity_error);
        return false;
    }
    pairing_debug("pair: connecting to " + candidates[chosen].address + ":" +
                  std::to_string(candidates[chosen].port) + " name=" +
                  candidates[chosen].server_name);
    std::string error;
    const auto pairing_peer = g_pairing_confirmation.peer();
    auto result = nstu::client::pair_with_interactive_agent(
        candidates[chosen], uuid, nstu::client::machine_hostname(),
        g_pairing_confirmation,
        [pairing_peer](nstu::client::AgentMessage message) {
            std::scoped_lock lock(g_agent_queue_mutex);
            return nstu::client::enqueue_pairing_agent_message(g_pairing_confirmation,
                pairing_peer, g_agent_queue, kMaximumQueuedAgentMessages, std::move(message));
        },
        stop_token, {}, &error);
    if (result.outcome != nstu::client::PairingOutcome::enrolled) {
        pairing_debug("pair: failed; " +
                      (error.empty() ? std::string("no detail") : error));
        nstu::client::clear_client_runtime_config(result.config);
        queue_pairing_status(result.outcome, error);
        return false;
    }
    pairing_debug("pair: approved by server; saving client identity");
    // Carry the room this machine was told to prefer into its identity so a
    // later re-pair (after a reset) keeps routing to the same classroom without
    // needing the installer's registry seed a second time. Empty when no
    // preference was set, which is the common case.
    result.config.preferred_room = preferred_room;
    if (stop_token.stop_requested() || g_stop_requested.load()) {
        nstu::client::clear_client_runtime_config(result.config);
        queue_pairing_status(nstu::client::PairingOutcome::failed, "Pairing cancelled before saving identity");
        return false;
    }
    std::string save_error;
    const bool saved = nstu::client::save_client_runtime_config(
        result.config, path.wstring(), entropy, &save_error);
    nstu::client::clear_client_runtime_config(result.config);
    if (!saved) {
        // The server has recorded a key this machine can no longer
        // produce, so claiming success would leave a computer that looks
        // enrolled and never connects. Saying it failed is also what gets
        // it paired again, and the server replaces the key for the same
        // identity rather than accumulating one.
        queue_pairing_status(nstu::client::PairingOutcome::failed,
                             save_error);
        return false;
    }
    update_diagnostic_endpoint_cache(nstu::discovery::ServerEndpoint{
        .address = candidates[chosen].address,
        .port = candidates[chosen].port});
    queue_pairing_status(nstu::client::PairingOutcome::enrolled, {});
    return true;
}

void remote_control_loop(std::stop_token stop_token) {
    const auto path = client_config_path();
    if (path.empty()) {
        return;
    }
    constexpr char entropy_text[] = "NSTU-CLIENT-CONFIG-V1";
    const auto entropy = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(entropy_text),
        sizeof(entropy_text) - 1);
    while (!stop_token.stop_requested()) {
        nstu::client::ClientRuntimeConfig config;
        if (nstu::client::load_client_runtime_config(
                config, path.wstring(), entropy, nullptr)) {
            set_configured_client_id(config.client_id);
            // Replay validated browser events that arrived before the
            // service finished opening its identity-bound outbox.
            drain_exam_ingress();
            // A teacher reconnecting sees managed mode as the machine has it,
            // not as the server last remembered it.
            queue_outbound_message(
                nstu::protocol::CommandType::freeze_report,
                nstu::control::encode_freeze_state(g_frozen.load()));
            // ... and reboot-to-restore protection as this machine can
            // currently prove it, rather than as an earlier operation hoped.
            // The probe runs off this thread so a slow WMI call cannot delay
            // reconnecting to the teacher.
            report_current_fleet_state_async();
            // Hardware MAC address and Wake-on-LAN support capability
            const auto hw_wol = nstu::net::detect_local_hardware_wol();
            const auto wol_payload = nstu::control::encode_wol_report(
                nstu::control::WolReportMessage{
                    .mac = hw_wol.mac,
                    .support = hw_wol.wol_support,
                });
            if (!wol_payload.empty()) {
                queue_outbound_message(
                    nstu::protocol::CommandType::wol_report,
                    wol_payload);
            }
            // Low-frequency fleet metadata (version & agent connectivity)
            const auto metadata_payload = nstu::control::encode_fleet_metadata(
                nstu::control::FleetMetadataMessage{
                    .client_version = NSTU_PROJECT_VERSION,
                    .agent_connected = g_agent_connected.load(),
                });
            if (!metadata_payload.empty()) {
                queue_outbound_message(
                    nstu::protocol::CommandType::fleet_metadata,
                    metadata_payload);
            }
            std::string ignored_error;
            const auto endpoint_observer =
                [&](const nstu::discovery::ServerEndpoint& endpoint) {
                    // The observer runs only after mutual authentication. An
                    // installer request therefore cannot mutate UWF merely
                    // because a config file names an unreachable or spoofed
                    // endpoint.
                    // This is also the one point that proves a live teacher
                    // session exists, so tell the agent its chat may open.
                    {
                        std::scoped_lock lock(g_desired_lock_mutex);
                        g_lock_grace_tracker.on_server_online();
                    }
                    if (!g_server_online.exchange(true)) {
                        queue_agent_message(
                            {nstu::client::AgentMessageType::server_online,
                             {std::byte{static_cast<unsigned char>(1)}}});
                    }
                    {
                        std::scoped_lock endpoint_lock(g_server_endpoint_mutex);
                        g_server_address = endpoint.address;
                        g_server_port = endpoint.port;
                    }
                    if (nstu::client::uwf_configuration_requested()) {
                        configure_uwf_async(true, true);
                    }
                    if (endpoint.address == config.server_address &&
                        endpoint.port == config.server_port) {
                        return;
                    }
                    auto updated = config;
                    updated.server_address = endpoint.address;
                    updated.server_port = endpoint.port;
                    std::string save_error;
                    if (!nstu::client::save_client_runtime_config(
                            updated, path.wstring(), entropy, &save_error)) {
                        OutputDebugStringA(
                            ("NSTU authenticated endpoint cache update failed: " +
                             save_error + "\n")
                                .c_str());
                    } else {
                        update_diagnostic_endpoint_cache(endpoint);
                    }
                    nstu::client::clear_client_runtime_config(updated);
                };
            {
                std::scoped_lock endpoint_lock(g_server_endpoint_mutex);
                g_server_address = config.server_address;
                g_server_port = config.server_port;
            }
            nstu::client::ClientConnectionOptions connection_options;
            connection_options.outbound_wake_event = g_outbound_wake_event;
            (void)nstu::client::run_client_control_session(
                config, stop_token, current_status, handle_server_command,
                pop_outbound_message,
                &ignored_error, endpoint_observer, connection_options);
            // Commands are only marked in-flight until the authenticated TCP
            // session successfully delivers an acknowledgement. A disconnect
            // must make every unsatisfied event eligible on the next session.
            clear_exam_inflight();
            {
                std::scoped_lock lock(g_programming_retry_mutex);
                g_programming_retry_after.clear();
            }
            queue_exam_stop();
            const auto disconnect_snapshot =
                g_exam_telemetry_router.handle_disconnect_with_outcome();
            report_telemetry_disconnect(disconnect_snapshot);
            {
                std::scoped_lock lock(g_desired_lock_mutex);
                g_lock_grace_tracker.on_server_disconnected();
            }
            // The authenticated teacher session has ended. Tell the agent so it
            // hides / refuses chat until a teacher is reachable again.
            if (g_server_online.exchange(false)) {
                queue_agent_message(
                    {nstu::client::AgentMessageType::server_online,
                     {std::byte{static_cast<unsigned char>(0)}}});
            }
            {
                std::scoped_lock lock(g_file_receive_mutex);
                if (g_file_receive_session.active) {
                    g_file_receive_session = {};
                }
            }
            queue_agent_message(
                {nstu::client::AgentMessageType::stop_stream, {}});
            queue_agent_message(
                {nstu::client::AgentMessageType::stop_snapshots, {}});
            queue_agent_message(
                {nstu::client::AgentMessageType::host_broadcast_stop, {}});
            queue_agent_message(
                {nstu::client::AgentMessageType::overlay_clear, {}});
            queue_agent_message({nstu::client::AgentMessageType::remote_end, {}});
            g_stream_host_supervisor.handle_disconnect();
            nstu::client::clear_client_runtime_config(config);
        } else if (attempt_pairing(stop_token, path, entropy)) {
            // A machine that just earned an identity should use it now
            // rather than sit out the reconnect delay first.
            continue;
        }
        std::array<std::byte, 2> jitter_bytes{};
        const bool have_jitter = nstu::security::generate_random(jitter_bytes);
        const auto jitter = have_jitter
            ? (std::to_integer<unsigned int>(jitter_bytes[0]) |
               (std::to_integer<unsigned int>(jitter_bytes[1]) << 8u)) % 31u
            : 20u;
        const auto reconnect_ticks = 30u + jitter;
        for (std::uint32_t tick = 0;
             tick < reconnect_ticks && !stop_token.stop_requested(); ++tick) {
            Sleep(100);
        }
    }
}

void launch_agent() {
    std::scoped_lock launch_lock(g_agent_launch_mutex);
    if (g_stop_requested.load()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < g_next_agent_launch) {
        return;
    }
    g_next_agent_launch = now + std::chrono::seconds(2);
    std::filesystem::path agent_path;
    {
        std::scoped_lock lock(g_agent_path_mutex);
        agent_path = g_agent_path;
    }
    if (agent_path.empty()) {
        return;
    }
    std::string ignored_error;
    nstu::client::PipeProcessIncarnation launched_incarnation;
    const bool agent_started = nstu::client::launch_agent_in_active_session(
        agent_path.wstring(), &ignored_error, &launched_incarnation);
    if (agent_started) {
        g_agent_incarnations.record_launched(launched_incarnation);
    } else {
        g_next_agent_launch = now + std::chrono::seconds(5);
    }
}

void agent_supervisor_loop(std::stop_token stop_token) {
    while (!stop_token.stop_requested() && !g_stop_requested.load()) {
        const auto now_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        g_exam_lockdown_controller.tick(now_ms);
        const DWORD active_console_session = WTSGetActiveConsoleSessionId();
        if (active_console_session != 0xFFFFFFFF && active_console_session != 0) {
            (void)g_app_suppression_executor.scan(
                static_cast<std::uint32_t>(active_console_session));
        }
        if (!g_agent_connected.load()) {
            launch_agent();
        }
        for (int tick = 0;
             tick < 20 && !stop_token.stop_requested() &&
             !g_stop_requested.load();
             ++tick) {
            if (g_emergency_exam_stop_requested.exchange(false, std::memory_order_acquire)) {
                queue_exam_stop();
                const auto snapshot = g_exam_telemetry_router.handle_explicit_stop_with_outcome();
                report_telemetry_stop(snapshot);
                emit_audit(nstu::audit::Category::exam, nstu::audit::Severity::warning,
                           "exam_host", "emergency_stop_local", "stopped",
                           "local administrator invoked --emergency-stop-exam");
            }
            {
                std::scoped_lock lock(g_desired_lock_mutex);
                if (g_lock_grace_tracker.poll_grace_expired()) {
                    set_desired_lock(false);
                    emit_audit(nstu::audit::Category::system, nstu::audit::Severity::info,
                               "classroom_lock", "disconnect_grace_expired", "unlocked",
                               "auto-unlocked after 90s teacher disconnect");
                }
            }
            Sleep(100);
        }
    }
}

void publish_status(DWORD state, DWORD error) {
    SERVICE_STATUS status{};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwWin32ExitCode = error;
    // A frozen machine does not advertise stop at all, so Services and
    // `sc stop` grey it out rather than appearing to work and then failing.
    const DWORD running_controls = SERVICE_ACCEPT_SESSIONCHANGE |
        (g_frozen.load() ? 0u : static_cast<DWORD>(SERVICE_ACCEPT_STOP));
    status.dwControlsAccepted =
        state == SERVICE_RUNNING ? running_controls : 0;
    if (g_status_handle != nullptr) {
        SetServiceStatus(g_status_handle, &status);
    }
}

void report_status(DWORD state, DWORD error) {
    std::scoped_lock lock(g_service_status_mutex);
    g_service_state = state;
    publish_status(state, error);
}

void refresh_running_status() {
    std::scoped_lock lock(g_service_status_mutex);
    // A freeze reply can race an SCM stop. Never move the service from
    // STOP_PENDING back to RUNNING merely to update accepted controls.
    if (g_service_state == SERVICE_RUNNING) {
        publish_status(SERVICE_RUNNING, NO_ERROR);
    }
}

void reload_local_freeze_state() {
    std::scoped_lock lock(g_service_status_mutex);
    g_frozen = nstu::client::machine_frozen();
    if (g_service_state == SERVICE_RUNNING) {
        publish_status(SERVICE_RUNNING, NO_ERROR);
    }
    queue_agent_message(
        {nstu::client::AgentMessageType::managed_state,
         nstu::control::encode_freeze_state(g_frozen.load())});
}

bool apply_remote_freeze_state(bool frozen, std::string* error) {
    std::scoped_lock lock(g_service_status_mutex);
    if (g_service_state != SERVICE_RUNNING) {
        if (error != nullptr) {
            *error = "service is stopping";
        }
        return false;
    }
    // Serialize persistence with the SCM stop decision. Once this write
    // succeeds, no stop can slip through before g_frozen is enforced.
    if (!nstu::client::set_machine_frozen(frozen, {}, error)) {
        return false;
    }
    g_frozen = frozen;
    publish_status(SERVICE_RUNNING, NO_ERROR);
    queue_agent_message(
        {nstu::client::AgentMessageType::managed_state,
         nstu::control::encode_freeze_state(frozen)});
    return true;
}

bool begin_service_stop() {
    std::scoped_lock lock(g_service_status_mutex);
    if (g_frozen.load() || g_service_state != SERVICE_RUNNING) {
        return false;
    }
    g_service_state = SERVICE_STOP_PENDING;
    publish_status(SERVICE_STOP_PENDING, NO_ERROR);
    return true;
}

DWORD WINAPI control_handler(DWORD control, DWORD event_type, void* event_data, void*) {
    if (control == nstu::client::kEmergencyStopExamControl) {
        g_emergency_exam_stop_requested.store(true, std::memory_order_release);
        return NO_ERROR;
    }
    if (control == SERVICE_CONTROL_STOP && g_stop_event != nullptr) {
        if (!begin_service_stop()) {
            // Refused out loud rather than ignored: whoever asked gets an
            // error they can act on - clear managed mode from the server,
            // or run `nstu-service.exe --thaw-local` elevated.
            refresh_running_status();
            return static_cast<DWORD>(ERROR_ACCESS_DENIED);
        }
        g_stop_requested = true;
        g_pairing_confirmation.disconnect_agent(g_pairing_confirmation.peer());
        SetEvent(g_stop_event);
        wake_pipe_listener();
    } else if (control == kServiceControlReloadFreeze) {
        // A local thaw writes the registry and then sends this, so the stop
        // verb comes back without waiting for a restart.
        reload_local_freeze_state();
    } else if (control == kServiceControlLock) {
        set_desired_lock(true);
    } else if (control == kServiceControlUnlock) {
        set_desired_lock(false);
    } else if (control == SERVICE_CONTROL_SESSIONCHANGE) {
        switch (event_type) {
        case WTS_SESSION_LOCK:
            g_workstation_locked = true;
            break;
        case WTS_SESSION_UNLOCK:
            g_workstation_locked = false;
            launch_agent();
            break;
        case WTS_SESSION_LOGOFF: {
            const auto* session =
                static_cast<const WTSSESSION_NOTIFICATION*>(event_data);
            if (session != nullptr &&
                session->dwSessionId == g_validated_agent_session.load()) {
                g_workstation_locked = false;
                g_session_rebind_requested = true;
            }
            break;
        }
        case WTS_SESSION_LOGON:
        case WTS_CONSOLE_CONNECT:
            launch_agent();
            break;
        default:
            break;
        }
    }
    return NO_ERROR;
}

void WINAPI service_main(DWORD, wchar_t**) {
    FILETIME creation{}, exit_time{}, kernel_time{}, user_time{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel_time,
                        &user_time)) {
        g_agent_incarnations = nstu::client::AgentIncarnationRegistry(
            (static_cast<std::uint64_t>(creation.dwHighDateTime) << 32u) |
            creation.dwLowDateTime);
    }
    g_status_handle = RegisterServiceCtrlHandlerExW(kServiceName,
                                                     control_handler, nullptr);
    if (g_status_handle == nullptr) {
        return;
    }
    if (!nstu::client::allow_limited_process_query_on_current_process()) {
        report_status(SERVICE_STOPPED, ERROR_ACCESS_DENIED);
        return;
    }
    g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_stop_event == nullptr) {
        report_status(SERVICE_STOPPED, GetLastError());
        return;
    }
    g_outbound_wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_outbound_wake_event == nullptr) {
        const DWORD error = GetLastError();
        CloseHandle(g_stop_event);
        g_stop_event = nullptr;
        report_status(SERVICE_STOPPED, error);
        return;
    }
    g_frozen = nstu::client::machine_frozen();
    if (!nstu::security::generate_random(g_boot_id)) {
        // Without a boot identity this service cannot prove that a restart
        // ever happened, so every fleet report it made would be
        // unverifiable.  Refusing to start is the only answer that keeps the
        // exam gate meaningful.
        CloseHandle(g_outbound_wake_event);
        g_outbound_wake_event = nullptr;
        CloseHandle(g_stop_event);
        g_stop_event = nullptr;
        report_status(SERVICE_STOPPED, ERROR_GEN_FAILURE);
        return;
    }
    report_status(SERVICE_START_PENDING);
    wchar_t executable[MAX_PATH]{};
    GetModuleFileNameW(nullptr, executable, MAX_PATH);
    {
        std::scoped_lock lock(g_agent_path_mutex);
        g_agent_path = std::filesystem::path(executable).parent_path() /
                       L"nstu-agent.exe";
    }
    std::string dacl_error;
    if (!nstu::client::harden_service_dacl(kServiceName, &dacl_error)) {
        CloseHandle(g_outbound_wake_event);
        g_outbound_wake_event = nullptr;
        CloseHandle(g_stop_event);
        g_stop_event = nullptr;
        report_status(SERVICE_STOPPED, ERROR_ACCESS_DENIED);
        return;
    }
    {
        const auto outbox_path = exam_outbox_path();
        std::string outbox_error;
        const bool opened = !outbox_path.empty() &&
            g_exam_outbox.open(outbox_path, &outbox_error);
        {
            std::scoped_lock lock(g_exam_outbox_state_mutex);
            g_exam_outbox_path = outbox_path;
            g_exam_outbox_ready = opened;
        }
        if (!opened) {
            OutputDebugStringA(("NSTU exam outbox unavailable: " +
                                (outbox_error.empty()
                                     ? "path is unavailable"
                                     : outbox_error) +
                                "; refusing to start service\n")
                                   .c_str());
            {
                std::scoped_lock lock(g_exam_outbox_state_mutex);
                g_exam_outbox.close();
                g_exam_outbox_ready = false;
                g_exam_outbox_path.clear();
            }
            CloseHandle(g_outbound_wake_event);
            g_outbound_wake_event = nullptr;
            CloseHandle(g_stop_event);
            g_stop_event = nullptr;
            report_status(SERVICE_STOPPED, ERROR_OPEN_FAILED);
            return;
        }
        std::string programming_error;
        if (!g_programming_outbox.open(outbox_path.parent_path() / "programming-outbox", &programming_error)) {
            OutputDebugStringA("NSTU CS durable outbox unavailable; programming requests will be refused.\n");
        }
    }
    {
        const auto telemetry_path = exam_telemetry_outbox_path();
        std::string telemetry_error;
        const bool restored = !telemetry_path.empty() &&
            g_exam_telemetry_router.handle_restart(telemetry_path, &telemetry_error);
        if (!restored && telemetry_error.empty()) telemetry_error = "telemetry storage path unavailable";
        report_telemetry_result(TelemetryOperation::startup, restored, telemetry_error);
    }
    std::string sweep_error;
    if (!g_exam_lockdown_controller.startup_sweep(&sweep_error)) {
        emit_audit(nstu::audit::Category::security,
                   nstu::audit::Severity::warning, "exam_lockdown",
                   "startup_sweep", "failed", sweep_error);
    } else {
        emit_audit(nstu::audit::Category::security,
                   nstu::audit::Severity::info, "exam_lockdown",
                   "startup_sweep", "cleared");
    }
    g_stop_requested = false;
    std::thread pipe_thread(agent_pipe_loop);
    std::jthread control_thread(remote_control_loop);
    std::jthread agent_supervisor_thread(agent_supervisor_loop);
    std::jthread programming_policy_thread(programming_policy_loop);
    launch_agent();
    report_status(SERVICE_RUNNING);
    // The service thread remains available for bounded periodic maintenance
    // even without an authenticated control connection. No connection/control
    // lock is held while local durable cleanup runs.
    constexpr DWORD kTelemetryMaintenancePeriodMs = 1000;
    for (;;) {
        const DWORD wait_result = WaitForSingleObject(g_stop_event, kTelemetryMaintenancePeriodMs);
        if (wait_result == WAIT_OBJECT_0) break;
        if (wait_result != WAIT_TIMEOUT) {
            emit_audit(nstu::audit::Category::system, nstu::audit::Severity::error,
                       "service", "stop_wait", "failed", "service stop wait failed");
            break;
        }
        std::string telemetry_error;
        const bool maintained = g_exam_telemetry_router.handle_maintenance(0, &telemetry_error);
        report_telemetry_result(TelemetryOperation::maintenance, maintained, telemetry_error);
    }
    g_stop_requested = true;
    g_pairing_confirmation.disconnect_agent(g_pairing_confirmation.peer());
    queue_exam_stop();
    queue_agent_message({nstu::client::AgentMessageType::remote_end, {}});
    g_stream_host_supervisor.handle_disconnect();
    control_thread.request_stop();
    agent_supervisor_thread.request_stop();
    programming_policy_thread.request_stop();
    g_programming_policy_changed.notify_all();
    wake_pipe_listener();
    if (pipe_thread.joinable()) {
        pipe_thread.join();
    }
    if (control_thread.joinable()) {
        control_thread.join();
    }
    if (agent_supervisor_thread.joinable()) {
        agent_supervisor_thread.join();
    }
    if (programming_policy_thread.joinable()) programming_policy_thread.join();
    {
        std::scoped_lock worker_lock(g_uwf_worker_mutex);
        if (g_uwf_worker.joinable()) {
            g_uwf_worker.join();
        }
    }
    {
        std::scoped_lock arm_lock(g_exam_arm_worker_mutex);
        if (g_exam_arm_worker.joinable()) {
            g_exam_arm_worker.join();
        }
    }
    disarm_exam_controllers();
    CloseHandle(g_outbound_wake_event);
    g_outbound_wake_event = nullptr;
    CloseHandle(g_stop_event);
    g_stop_event = nullptr;
    {
        std::scoped_lock lock(g_agent_path_mutex);
        g_agent_path.clear();
    }
    {
        std::scoped_lock lock(g_exam_outbox_state_mutex);
        g_exam_outbox.close();
        g_programming_outbox.close();
        g_exam_outbox_ready = false;
        g_exam_outbox_path.clear();
    }
    const auto shutdown_close_snapshot =
        g_exam_telemetry_router.handle_shutdown_with_outcome();
    report_telemetry_shutdown_close(shutdown_close_snapshot);
    {
        clear_configured_client_id();
    }
    report_status(SERVICE_STOPPED);
}

} // namespace

int main(int argc, char** argv) {
    // The only command line this service takes. Managed mode has to be
    // undoable on the machine itself, by someone who is already an
    // administrator, or it would be a lock with no key for a school whose
    // server has been reinstalled.
    if (argc > 1) {
        const std::string_view argument(
            argc == 2 && argv[1] != nullptr ? argv[1] : "");
        std::string error;
        bool succeeded = false;
        const char* success = nullptr;
        if (argument == "--install") {
            const auto root = nstu::deployment::data_root(&error);
            succeeded = !root.empty() &&
                nstu::deployment::ensure_data_root(root, &error) &&
                nstu::client::install_service(&error);
            success = "nstu-service: service registered; restart Windows to activate\n";
        } else if (argument == "--prepare-update") {
            succeeded = nstu::client::prepare_service_update(&error);
            success = "nstu-service: service stopped for update\n";
        } else if (argument == "--uninstall") {
            succeeded = nstu::client::uninstall_service(&error);
            success = "nstu-service: service registration removed\n";
        } else if (argument == "--thaw-local") {
            succeeded = nstu::client::thaw_locally(&error);
            success = "nstu-service: managed mode cleared on this computer\n";
        } else if (argument == "--emergency-stop-exam") {
            succeeded = nstu::client::emergency_stop_exam_locally(&error);
            success = "nstu-service: emergency exam stop signaled\n";
        } else {
            std::fputs(
                "usage: nstu-service [--install|--prepare-update|--uninstall|--thaw-local|--emergency-stop-exam]\n",
                stderr);
            return 2;
        }
        if (!succeeded) {
            std::fputs(("nstu-service: " +
                        (error.empty() ? std::string("operation failed")
                                       : error) +
                        "\n")
                           .c_str(),
                       stderr);
            return 1;
        }
        std::fputs(success, stdout);
        return 0;
    }
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<wchar_t*>(kServiceName), service_main},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table) &&
        GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
        return 2;
    }
    return 0;
}
