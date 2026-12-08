#pragma once

#include "nstu/agent_protocol.hpp"
#include "nstu/exam_bridge.hpp"
#include "nstu/exam_control.hpp"
#include "nstu/exam_telemetry.hpp"
#include "nstu/programming.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nstu::client {

enum class ExamHostPolicy : std::uint8_t { managed, ordinary_user };

[[nodiscard]] constexpr bool is_local_exam_recovery_chord_allowed(
    ExamHostPolicy policy, bool dev_unprotected_exam) noexcept {
    return policy == ExamHostPolicy::ordinary_user || dev_unprotected_exam;
}

struct ExamHostWindowPolicy {
    DWORD style = WS_POPUP;
    DWORD extended_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    bool managed_lockdown = true;
};

[[nodiscard]] std::optional<ExamHostWindowPolicy> exam_host_window_policy(
    ExamHostPolicy policy) noexcept;

// The host consumes an unpacked, verified package. It never accepts
// a path supplied by the web page; the trusted native owner supplies the
// package root and identity-bound context before the window is created.
struct ExamHostOptions {
    std::filesystem::path package_root;
    std::filesystem::path web_root;
    std::filesystem::path user_data_root;
    // When set, package and WebView2 profile paths must stay below the
    // installed NSTU data root. The agent supplies this value for commands
    // received from the server; leaving it empty preserves the standalone
    // package-inspection API used by diagnostics and tests.
    std::filesystem::path allowed_data_root;
    // WebView2 profile data is user-scoped and normally lives below
    // %LOCALAPPDATA%, because the interactive student account may not be able
    // to write the SYSTEM/admin-protected data root.
    std::filesystem::path allowed_user_data_root;
    std::string context_json;
    std::string expected_digest_hex;
    bool require_digest = true;
    ExamHostPolicy policy = ExamHostPolicy::managed;
    // Ordinary callers supply the trusted per-user packages directory and a
    // separate trusted profile root. Neither root may come from the web page.
    std::filesystem::path allowed_package_root;
};

struct ExamCloseCaptureDocument {
    std::string problem_id;
    std::uint32_t problem_revision = 0;
    std::string language;
    std::uint64_t draft_revision = 0;
    std::string source_digest;
    std::string request_id;
    // Browser observations only: forwarded/queued/received never prove native durability.
    std::string status;
    bool operator==(const ExamCloseCaptureDocument&) const = default;
};

enum class ExamHostContestPhase { draft, joining, prepared, running, closed };
struct ExamHostContestLifecycle {
    exam::StateRequest context;
    ExamHostContestPhase phase = ExamHostContestPhase::draft;
    std::uint64_t revision = 0, server_start = 0, deadline = 0, server_time = 0;
};
class ExamHostContestLifecycleState {
public:
    [[nodiscard]] bool accept(const ExamHostContestLifecycle& value);
    [[nodiscard]] std::string json() const;
    [[nodiscard]] bool publish(const std::function<bool(std::string_view)>& post) const;
    void reset() noexcept { current_.reset(); ++publication_; }
private:
    std::optional<ExamHostContestLifecycle> current_;
    std::uint64_t publication_ = 0;
};

struct ExamCloseCaptureReport {
    exam::StateRequest context;
    std::uint64_t generation = 0;
    std::string nonce;
    bool complete = false;
    bool local_saved = false;
    std::vector<ExamCloseCaptureDocument> documents;
    std::string reason;
};

// UI-thread state independent of WebView creation, like host telemetry state.
// Keeps the native nonce live through preservation; cancellation invalidates it
// before posting to JS. Metadata never contains source or grants durable proof.
class ExamHostCloseCaptureState {
public:
    using Clock = std::chrono::steady_clock;
    [[nodiscard]] bool start(exam::StateRequest context, std::string_view manifest,
                             std::uint64_t generation);
    void stop() noexcept;
    [[nodiscard]] bool prepare(const std::function<bool(std::string_view)>& post,
                               Clock::time_point now = Clock::now());
    // Failed posts retain only the cancellation for retry, never a closing report.
    [[nodiscard]] bool cancel(const std::function<bool(std::string_view)>& post);
    // Allocation-free revocation; keep only the nonce needed to release the browser barrier.
    void invalidate() noexcept;
    [[nodiscard]] bool accept(std::string_view json, Clock::time_point now = Clock::now());
    [[nodiscard]] bool expired(Clock::time_point now = Clock::now()) const noexcept;
    [[nodiscard]] std::optional<ExamCloseCaptureReport> report() const { return report_; }
    [[nodiscard]] bool is_current_complete(const ExamCloseCaptureReport& report) const noexcept;
    // Runs the owner's bounded durable predicate against a snapshot, then checks
    // that it remained live. Only actual host teardown consumes a successful one.
    [[nodiscard]] bool preserve(const std::function<bool(const ExamCloseCaptureReport&)>& predicate);
private:
    exam::StateRequest context_{};
    std::map<std::string, std::uint32_t> problems_;
    std::uint64_t generation_ = 0;
    std::string nonce_;
    std::string cancellation_nonce_;
    std::optional<ExamCloseCaptureReport> report_;
    Clock::time_point deadline_{};
    std::set<std::string> issued_nonces_;
    bool preserving_ = false;
    bool cancelling_ = false;
};

struct ExamHostCallbacks {
    // Called from the agent UI thread.  The callback must enqueue the message
    // for the service pipe; it must not perform blocking I/O on this thread.
    std::function<void(AgentMessage)> send_to_service;
    std::function<void(std::string)> status;
    // Ordinary policy uses only these typed callbacks, never the service pipe.
    // True means the owner accepted the request into its queue, not Received.
    std::function<bool(const exam::programming::Request&)> enqueue_programming_request;
    std::function<bool(const exam::ExamReadyReport&)> report_ready;
    // Bounded, nonblocking UI-thread predicate. False keeps the editor open
    // while the owner captures current drafts (including IME) asynchronously.
    // True requires completed capture and durable preservation of drafts and
    // these pending immutable requests. It never means Submit/Finish/Received.
    // For an editable ordinary page the host requires a live complete capture
    // before calling this predicate. The owner must verify EVERY capture_report()
    // document's exact tuple/revision/digest/request ID using native durable
    // outbox or validated receipt evidence, plus pending requests. Browser status,
    // localSaved and the pending map are insufficient. Re-checks after this
    // callback reject cancellation/revocation/replacement during preservation.
    std::function<bool(const std::map<std::string, exam::programming::Request>&)> before_close;
    // Optional bounded, nonblocking UI-thread notification. A missing report
    // means capture was consumed/cancelled; failed reports revoke completion.
    std::function<void(std::optional<ExamCloseCaptureReport>)> capture_updated;
};

enum class ExamHostState : std::uint8_t {
    idle = 0,
    preparing = 1,
    initializing = 2,
    running = 3,
    degraded = 4,
    failed = 5,
};

struct ExamPackageReport {
    std::filesystem::path package_root;
    std::filesystem::path web_root;
    std::filesystem::path page_path;
    std::string manifest_json;
    std::string digest_hex;
};

// The same package/context validation used by start(), without creating UI.
[[nodiscard]] bool validate_exam_host_options(
    const ExamHostOptions& options, ExamPackageReport& report,
    std::string* error = nullptr);

struct ExamLockdownPolicy {
    std::vector<std::string> allowed_origins;   // validated, de-duplicated
    std::uint32_t duration_seconds = 0;         // 60..86400, from manifest
    std::string programming_mode;             // only from a fully validated CS manifest
};

[[nodiscard]] bool extract_exam_lockdown_policy(
    std::string_view manifest_json, ExamLockdownPolicy& out,
    std::string* error = nullptr);

[[nodiscard]] bool validate_programming_manifest(
    std::string_view manifest_json, std::string* error = nullptr);
[[nodiscard]] bool validate_programming_policy_probe_json(
    std::string_view json, std::uint32_t exit_code);
// SYSTEM only, with fixed pinned installed scripts and the authenticated agent session.
[[nodiscard]] bool probe_programming_workstation_policy(std::uint32_t student_session_id);
[[nodiscard]] std::optional<exam::programming::Request> parse_browser_programming_request(
    std::string_view json, std::string_view manifest_json,
    const exam::StateRequest& trusted_context, std::string* error = nullptr);
[[nodiscard]] bool track_browser_programming_request(
    std::map<std::string, exam::programming::Request>& pending,
    const exam::programming::Request& request);


// Validates the bounded, unpacked package boundary without starting a browser.
// Manifest-declared media and document paths must resolve to regular files
// inside the package; deployment metadata (manifest.json/manifest.p7s) is not
// a browser asset. The digest covers sorted relative file names and file bytes,
// so a pinned digest detects both manifest and media changes. ZIP extraction
// and release signature verification remain deployment-layer responsibilities.
[[nodiscard]] bool inspect_exam_package(
    const std::filesystem::path& package_root,
    const std::filesystem::path& web_root,
    std::string_view expected_digest_hex,
    bool require_digest,
    ExamPackageReport& report,
    std::string* error = nullptr);

// Enforces the installed client package boundary before a browser is created.
// Packages must live below <data-root>\\exams. The WebView2 profile has its
// own user-writable policy root and is validated with
// validate_exam_user_data_path(). Paths are canonicalized before comparison so
// traversal and sibling-prefix tricks fail closed.
[[nodiscard]] bool validate_exam_path_policy(
    const std::filesystem::path& allowed_data_root,
    const std::filesystem::path& package_root,
    const std::filesystem::path& web_root,
    const std::filesystem::path& user_data_root,
    std::string* error = nullptr);

// Validates a user-scoped WebView2 profile path. The leaf may not be the
// policy root itself, and it may not escape that root through traversal or a
// reparse point. The leaf is allowed not to exist yet; the host creates it.
[[nodiscard]] bool validate_exam_user_data_path(
    const std::filesystem::path& allowed_user_data_root,
    const std::filesystem::path& user_data_root,
    std::string* error = nullptr);

// Parses and validates raw browser telemetry samples JSON against strict limits.
// Overrides browser-claimed identity/source and binds the native collector ID.
// Rejects hostile JSON, oversized messages, disallowed fields, invalid reasons,
// stale collector IDs, and bursts exceeding quota.
[[nodiscard]] bool parse_browser_telemetry_samples(
    std::string_view json,
    std::uint64_t native_collector_id,
    const std::set<std::string>& allowed_question_ids,
    std::vector<nstu::exam::TelemetrySample>& out_samples,
    std::string* error = nullptr);

// IPC payload serialization for AgentMessageType::exam_telemetry_samples.
[[nodiscard]] std::vector<std::byte> encode_exam_telemetry_samples_payload(
    std::span<const nstu::exam::TelemetrySample> samples);

[[nodiscard]] std::optional<std::vector<nstu::exam::TelemetrySample>>
decode_exam_telemetry_samples_payload(
    std::span<const std::byte> payload,
    std::string* error = nullptr);

// Helper for testing blocked shortcut recording outside of the Win32 hook.
void record_blocked_shortcut_for_testing(std::uint32_t count = 1) noexcept;

// Drains recorded blocked shortcuts into a coalesced TelemetrySample.
// Returns std::nullopt if count is 0.
[[nodiscard]] std::optional<nstu::exam::TelemetrySample>
drain_blocked_shortcuts(std::uint64_t collector_id,
                        std::uint64_t monotonic_elapsed_ms,
                        std::uint64_t client_time_unix_ms) noexcept;

// UI-thread telemetry state used by the native host independently of browser
// creation. Only a validated bound tuple can enable its atomic shortcut gate.
inline constexpr std::uint64_t kMaximumExamCollectorId = (1ULL << 53) - 1;
// Random process origin, then monotonically allocated IDs for every host and
// document generation. Zero means allocation unavailable; never wrap or reuse.
[[nodiscard]] std::uint64_t allocate_exam_telemetry_collector_id() noexcept;

// Local WebView JSON only; the existing wire and IPC codecs are unchanged.
[[nodiscard]] std::string make_exam_telemetry_enable_json(
    const exam::TelemetryEnable& enable, std::uint64_t collector_id,
    std::uint64_t collector_elapsed_milliseconds, bool startup_retry = false);

class ExamHostTelemetryState {
public:
    using Clock = std::chrono::steady_clock;
    // Explicit IDs allow deterministic state tests. Production uses the native
    // allocator. A valid context still starts if its ID is unavailable, with
    // collection disabled, so telemetry cannot block an otherwise valid exam.
    [[nodiscard]] bool start(exam::StateRequest context,
        std::uint64_t collector_id = allocate_exam_telemetry_collector_id(),
        Clock::time_point origin = Clock::now()) noexcept;
    void stop() noexcept;
    [[nodiscard]] bool apply_enable(const exam::TelemetryEnable& enable) noexcept;
    void advance_collector(
        std::uint64_t collector_id = allocate_exam_telemetry_collector_id(),
        Clock::time_point origin = Clock::now()) noexcept;
    // The posting callback is the real WebView publication boundary. Only a
    // successful post establishes a generation-bound pending anchor.
    [[nodiscard]] bool post_browser_enable(
        const std::function<bool(std::string_view)>& post,
        Clock::time_point now = Clock::now());
    // UI maintenance retries the original pending startup at most once/second,
    // with three attempts. Successful mapping ends retry scheduling.
    [[nodiscard]] bool maintain_browser_startup(
        const std::function<bool(std::string_view)>& post,
        Clock::time_point now = Clock::now());
    [[nodiscard]] std::optional<std::uint64_t> native_elapsed(
        Clock::time_point now = Clock::now()) noexcept;
    [[nodiscard]] bool forward_browser_samples(
        std::string_view json, const std::set<std::string>& allowed_question_ids,
        Clock::time_point receipt, std::vector<exam::TelemetrySample>& samples,
        std::string* error = nullptr);
    void record_blocked_shortcuts(std::uint32_t count = 1) noexcept;
    [[nodiscard]] std::optional<exam::TelemetrySample> drain_blocked_shortcuts(
        std::uint64_t monotonic_elapsed_ms, std::uint64_t client_time_unix_ms) noexcept;

    [[nodiscard]] bool enabled() const noexcept { return active_enable_.has_value(); }
    [[nodiscard]] std::uint64_t collector_id() const noexcept { return collector_id_; }
    [[nodiscard]] const std::optional<exam::TelemetryEnable>& active_enable() const noexcept {
        return active_enable_;
    }

private:
    exam::StateRequest context_{};
    std::uint64_t collector_id_ = 0;
    std::optional<exam::TelemetryEnable> active_enable_;
    ExamShortcutCounter shortcuts_;
    Clock::time_point generation_origin_{};
    std::optional<Clock::time_point> last_native_observation_;
    std::optional<std::uint64_t> pending_browser_anchor_;
    std::optional<std::uint64_t> last_browser_elapsed_;
    bool browser_clock_bound_ = false;
    std::optional<Clock::time_point> last_startup_attempt_;
    unsigned startup_retry_attempts_ = 0;
    // Quota belongs to the host lifetime, so document reload never resets it.
    std::optional<Clock::time_point> browser_rate_window_start_;
    std::uint32_t browser_rate_samples_ = 0;
    void clear_browser_clock() noexcept;
};

class ExamHost {
public:
    ExamHost();
    ~ExamHost();
    ExamHost(const ExamHost&) = delete;
    ExamHost& operator=(const ExamHost&) = delete;

    // Must be called on the owner's UI/STA thread. WebView2 initialization is
    // asynchronous; success means the window and validation completed,
    // while the state may remain `initializing` until the browser is ready.
    // Agent command publications preserve enables for subsequently queued
    // operations. The default publication is for standalone callers.
    // Replacing an ordinary host first passes its existing close gate.
    [[nodiscard]] bool start(HWND owner, const ExamHostOptions& options,
                             ExamHostCallbacks callbacks,
                             std::string* error = nullptr,
                             std::uint64_t command_publication = 0);
    // A queued stop clears only through its publication; a standalone stop
    // (publication zero) clears the entire pending enable slot.
    // Forced teardown does not capture drafts; ordinary owners must complete
    // their preservation contract before calling stop() or destroying the host.
    void stop(std::uint64_t command_publication = 0) noexcept;
    // Ordinary WM_CLOSE uses this preservation gate. Managed callers use stop.
    [[nodiscard]] bool request_close() noexcept;
    [[nodiscard]] bool prepare_capture() noexcept;
    [[nodiscard]] bool cancel_capture() noexcept;
    [[nodiscard]] std::optional<ExamCloseCaptureReport> capture_report() const;
    void drain_bridge();
    // Trusted ordinary-owner publication; coalesced until WebView is ready.
    [[nodiscard]] bool apply_contest_lifecycle(const ExamHostContestLifecycle& lifecycle) noexcept;
    void enforce_foreground() noexcept;

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] ExamHostState state() const noexcept;
    [[nodiscard]] HWND window() const noexcept;
    [[nodiscard]] std::uint64_t command_publication() const noexcept;

    // Applies matching telemetry enable from service. Idempotent on duplicate.
    // Stale or wrong-context enable is rejected/ignored.
    [[nodiscard]] bool apply_telemetry_enable(
        const nstu::exam::TelemetryEnable& enable) noexcept;
    [[nodiscard]] bool telemetry_enabled() const noexcept;
    [[nodiscard]] std::uint64_t telemetry_collector_id() const noexcept;

    // Routes messages from the agent window procedure.  Returns true when the
    // message belongs to the exam host and sets `result`.
    [[nodiscard]] bool handle_window_message(UINT message, WPARAM wparam,
                                             LPARAM lparam,
                                             LRESULT& result) noexcept;

public:
    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace nstu::client
