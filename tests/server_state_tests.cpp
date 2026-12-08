#include "nstu/client_registry.hpp"
#include "nstu/operator_role.hpp"
#include "nstu/remote_input_tracker.hpp"
#include "nstu/snapshot_generation_gate.hpp"
#include "nstu/stream_rearm_watchdog.hpp"
#include "nstu/support_bundle.hpp"
#include "nstu/room_profile.hpp"
#include "nstu/update_manifest.hpp"

#include <cassert>
#include <chrono>

namespace {

nstu::control::BootId boot_id(unsigned char seed) {
    nstu::control::BootId id{};
    for (std::size_t index = 0; index < id.size(); ++index) {
        id[index] = static_cast<std::byte>(seed + index);
    }
    return id;
}

nstu::control::UwfProtectionProbe protected_probe() {
    nstu::control::UwfProtectionProbe probe;
    probe.probe_succeeded = true;
    probe.filter_current_enabled = true;
    probe.system_volume_current_protected = true;
    return probe;
}

void test_fleet_update_draft() {
    using nstu::server::FleetUpdateConfig;
    using nstu::server::OperatorRole;
    using nstu::server::try_set_fleet_update_config;
    using nstu::update::ReleaseChannel;

    FleetUpdateConfig current;
    assert(current.channel == ReleaseChannel::ltsc_stable);
    assert(current.canary_rollout_percentage == 0);
    assert(!current.maintenance_window_planned);

    const FleetUpdateConfig requested{ReleaseChannel::pilot, true, 10};
    assert(!try_set_fleet_update_config(OperatorRole::teacher, current, requested));
    assert(current.channel == ReleaseChannel::ltsc_stable);
    assert(current.canary_rollout_percentage == 0);
    assert(!current.maintenance_window_planned);
    assert(!try_set_fleet_update_config(static_cast<OperatorRole>(-1), current, requested));
    assert(current.channel == ReleaseChannel::ltsc_stable);
    assert(current.canary_rollout_percentage == 0);
    assert(!current.maintenance_window_planned);

    for (const auto role : {OperatorRole::technician, OperatorRole::developer}) {
        for (const auto channel : {ReleaseChannel::ltsc_stable, ReleaseChannel::security, ReleaseChannel::pilot}) {
            for (const int percentage : {0, 10, 100}) {
                const FleetUpdateConfig valid{channel, true, percentage};
                assert(try_set_fleet_update_config(role, current, valid));
                assert(current.channel == channel);
                assert(current.canary_rollout_percentage == percentage);
                assert(current.maintenance_window_planned);
            }
        }
    }
    for (const auto invalid_channel : {static_cast<ReleaseChannel>(0), static_cast<ReleaseChannel>(4)}) {
        const FleetUpdateConfig invalid{invalid_channel, false, 10};
        assert(!try_set_fleet_update_config(OperatorRole::technician, current, invalid));
        assert(current.channel == ReleaseChannel::pilot);
        assert(current.canary_rollout_percentage == 100);
        assert(current.maintenance_window_planned);
    }
    for (const int invalid_percentage : {-1, 101}) {
        const FleetUpdateConfig invalid{ReleaseChannel::security, false, invalid_percentage};
        assert(!try_set_fleet_update_config(OperatorRole::developer, current, invalid));
        assert(current.channel == ReleaseChannel::pilot);
        assert(current.canary_rollout_percentage == 100);
        assert(current.maintenance_window_planned);
    }
    assert(!try_set_fleet_update_config(OperatorRole::teacher, current, requested));
    assert(current.channel == ReleaseChannel::pilot);
    assert(current.canary_rollout_percentage == 100);
    assert(current.maintenance_window_planned);
}

} // namespace

int main() {
    test_fleet_update_draft();
    using namespace std::chrono_literals;
    nstu::server::ClientRegistry registry;
    assert(registry.size() == 0);
    assert(registry.snapshot().empty());
    const auto now = std::chrono::steady_clock::now();
    registry.upsert({
        .id = 1,
        .hostname = "LAB-PC-01",
        .address = "192.168.1.101",
        .status = nstu::server::ClientStatus::online,
        .snapshot_jpeg = {},
        .last_seen = now,
    });
    assert(registry.size() == 1);
    assert(registry.set_frozen(1, true));
    assert(registry.snapshot()[0].frozen);
    // Ordinary status upserts must preserve the independently reported
    // managed state.
    registry.upsert({
        .id = 1,
        .hostname = "LAB-PC-01",
        .address = "192.168.1.101",
        .status = nstu::server::ClientStatus::online,
        .snapshot_jpeg = {},
        .last_seen = now,
    });
    assert(registry.snapshot()[0].frozen);
    assert(registry.set_frozen(1, false));
    assert(!registry.snapshot()[0].frozen);
    assert(!registry.set_frozen(99, true));

    // Fleet metadata tests (FLEET-METADATA-SERVER-UI-1)
    {
        // 1. Initial state defaults
        assert(registry.snapshot()[0].client_version.empty());
        assert(!registry.snapshot()[0].agent_connected);

        // 2. Set fleet metadata
        assert(registry.set_fleet_metadata(1, "0.1.0", true));
        auto client = registry.snapshot()[0];
        assert(client.client_version == "0.1.0");
        assert(client.agent_connected);

        // 3. Status upsert preserves fleet metadata
        registry.upsert({
            .id = 1,
            .hostname = "LAB-PC-01",
            .address = "192.168.1.101",
            .status = nstu::server::ClientStatus::online,
            .snapshot_jpeg = {},
            .last_seen = now,
        });
        client = registry.snapshot()[0];
        assert(client.client_version == "0.1.0");
        assert(client.agent_connected);

        // 4. Update agent connectivity on disconnect event (empty version preserves existing)
        assert(registry.set_fleet_metadata(1, "", false));
        client = registry.snapshot()[0];
        assert(client.client_version == "0.1.0");
        assert(!client.agent_connected);

        // 5. Rejection on unknown client ID
        assert(!registry.set_fleet_metadata(99, "0.2.0", true));
    }
    const nstu::control::UwfConfigureReport uwf_report{
        .outcome = nstu::control::UwfConfigureOutcome::armed,
        .reboot_required = true,
        .data_exclusion_ready = true,
        .registry_exclusion_ready = true,
        .detail = "UWF is armed",
    };
    assert(registry.set_uwf_report(1, uwf_report));
    auto uwf_state = registry.snapshot()[0].uwf;
    assert(uwf_state.reported);
    assert(uwf_state.phase ==
           nstu::control::UwfFleetPhase::awaiting_restart);
    assert(!uwf_state.proves_current_protection());
    assert(!registry.set_uwf_report(99, uwf_report));

    // A fleet proof is bound to operation and boot identity. A stale operation
    // is ignored, and a claim from the configure boot is refused once this
    // operation has entered a restart-only phase.
    const auto configure_boot = boot_id(0x10);
    nstu::control::UwfFleetStatusReport initial_state;
    initial_state.boot_id = configure_boot;
    initial_state.phase = nstu::control::UwfFleetPhase::idle;
    initial_state.detail = "UWF is disabled";
    assert(registry.set_uwf_fleet_status(1, initial_state));
    assert(registry.begin_uwf_fleet_operation(1, 41, true));
    assert(!registry.begin_uwf_fleet_operation(1, 0, true));
    assert(!registry.begin_uwf_fleet_operation(99, 41, true));

    nstu::control::UwfFleetStatusReport restarting;
    restarting.operation_id = 41;
    restarting.boot_id = configure_boot;
    restarting.phase = nstu::control::UwfFleetPhase::restarting;
    restarting.detail = "restarting";
    assert(registry.set_uwf_fleet_status(1, restarting));

    auto same_boot_claim = restarting;
    same_boot_claim.phase =
        nstu::control::UwfFleetPhase::verified_protected;
    same_boot_claim.probe = protected_probe();
    same_boot_claim.detail = "protected";
    assert(registry.set_uwf_fleet_status(1, same_boot_claim));
    uwf_state = registry.snapshot()[0].uwf;
    assert(uwf_state.phase == nstu::control::UwfFleetPhase::verifying);
    assert(!uwf_state.proves_current_protection());

    auto stale_claim = same_boot_claim;
    stale_claim.operation_id = 40;
    stale_claim.boot_id = boot_id(0x20);
    assert(registry.set_uwf_fleet_status(1, stale_claim));
    uwf_state = registry.snapshot()[0].uwf;
    assert(uwf_state.operation_id == 41);
    assert(uwf_state.observed_boot_id == configure_boot);

    auto verified = same_boot_claim;
    verified.boot_id = boot_id(0x20);
    assert(registry.set_uwf_fleet_status(1, verified));
    uwf_state = registry.snapshot()[0].uwf;
    assert(uwf_state.operation_id == 41);
    assert(uwf_state.proves_current_protection());
    assert(uwf_state.verified_boot_id == verified.boot_id);

    // Periodic status upserts preserve live state. Connection boundaries retire
    // proof and require a fresh probe from the current session.
    registry.upsert({
        .id = 1,
        .hostname = "LAB-PC-01",
        .address = "192.168.1.101",
        .status = nstu::server::ClientStatus::online,
        .snapshot_jpeg = {},
        .last_seen = now,
    });
    assert(registry.snapshot()[0].uwf.proves_current_protection());
    assert(registry.demote_uwf_verification(1));
    uwf_state = registry.snapshot()[0].uwf;
    assert(uwf_state.phase == nstu::control::UwfFleetPhase::verifying);
    assert(!uwf_state.proves_current_protection());
    assert(!registry.demote_uwf_verification(1));

    nstu::control::SnapshotFrame frame;
    frame.width = 320;
    frame.height = 180;
    frame.captured_at_unix_milliseconds = 123;
    frame.jpeg = {std::byte{0xff}, std::byte{0xd8}, std::byte{0xff},
                  std::byte{0xd9}};
    assert(registry.update_snapshot(1, frame));
    const auto first_snapshot = registry.snapshot();
    const auto second_snapshot = registry.snapshot();
    assert(first_snapshot[0].snapshot_jpeg);
    assert(first_snapshot[0].snapshot_jpeg ==
           second_snapshot[0].snapshot_jpeg);
    assert(*first_snapshot[0].snapshot_jpeg == frame.jpeg);

    nstu::server::SnapshotGenerationGate generation_gate;
    assert(!generation_gate.begin(0));
    assert(generation_gate.begin(1));
    assert(!generation_gate.begin(1));
    generation_gate.mark_failed(1);
    assert(generation_gate.failed(1));
    assert(!generation_gate.begin(1));
    assert(generation_gate.begin(2));
    generation_gate.mark_succeeded(2);
    assert(generation_gate.succeeded(2));
    assert(!generation_gate.begin(2));
    // A graphics-resource reset must permit the same published generation to
    // be uploaded again after its previous shader-resource view is discarded.
    generation_gate.reset();
    assert(generation_gate.begin(2));
    generation_gate.mark_succeeded(2);
    assert(generation_gate.succeeded(2));
    assert(generation_gate.begin(3));
    generation_gate.reset();
    assert(generation_gate.begin(3));

    assert(registry.update_health(
        1, 4, 80, 1000, nstu::net::VideoDeliveryMode::unicast));
    assert(registry.update_health(
        1, 4, 80, 1000, nstu::net::VideoDeliveryMode::unicast));
    assert(registry.update_health(
        1, 4, 80, 1000, nstu::net::VideoDeliveryMode::unicast));
    auto clients = registry.snapshot();
    assert(clients.size() == 1);
    assert(clients[0].status == nstu::server::ClientStatus::degraded);
    assert(clients[0].delivery == nstu::net::VideoDeliveryMode::unicast);

    for (int sample = 0; sample < 4; ++sample) {
        assert(registry.update_health(
            1, 4, 10, 1000, nstu::net::VideoDeliveryMode::multicast));
    }
    clients = registry.snapshot();
    assert(clients[0].status == nstu::server::ClientStatus::degraded);
    assert(registry.update_health(
        1, 4, 10, 1000, nstu::net::VideoDeliveryMode::multicast));
    clients = registry.snapshot();
    assert(clients[0].status == nstu::server::ClientStatus::online);

    assert(registry.update_health(
        1, 4, 100, 20, nstu::net::VideoDeliveryMode::multicast));
    assert(registry.update_health(
        1, 4, 100, 20, nstu::net::VideoDeliveryMode::multicast));
    assert(registry.update_health(
        1, 4, 100, 20, nstu::net::VideoDeliveryMode::multicast));
    clients = registry.snapshot();
    assert(clients[0].status == nstu::server::ClientStatus::online);
    assert(registry.expire(now + 10s, 5s) == 1);
    clients = registry.snapshot();
    assert(clients[0].status == nstu::server::ClientStatus::offline);

    // StreamRearmWatchdog: level-triggered self-heal for a stalled live stream.
    // stalled_since resets to the timestamp of the last delivered frame, so the
    // stall window is measured from the most recent generation change. The first
    // re-arm of a contiguous stall episode returns `first`; later ones `repeat`.
    {
        using nstu::server::StreamRearm;
        nstu::server::StreamRearmWatchdog watchdog;
        const auto base = std::chrono::steady_clock::now();
        constexpr auto stall = 2000ms;

        // Wanting no client never re-arms.
        assert(watchdog.update(0, 0, base, stall) == StreamRearm::none);

        // First arm of client 7 seeds the baseline without re-arming on the
        // same tick the edge-triggered path already issued set_streaming.
        assert(watchdog.update(7, 100, base, stall) == StreamRearm::none);
        assert(watchdog.watched_client_id() == 7);

        // Frames flowing (generation advances) hold the watchdog off and move
        // the stall baseline forward to each frame's timestamp.
        assert(watchdog.update(7, 101, base + 1s, stall) == StreamRearm::none);
        assert(watchdog.update(7, 102, base + 2s, stall) ==
               StreamRearm::none);  // last frame at +2s

        // Frames stop (generation frozen at 102). Measured from +2s:
        assert(watchdog.update(7, 102, base + 3s, stall) ==
               StreamRearm::none);  // 1.0s < 2s
        assert(watchdog.update(7, 102, base + 3900ms, stall) ==
               StreamRearm::none);  // 1.9s < 2s
        assert(watchdog.update(7, 102, base + 4s, stall) ==
               StreamRearm::first);  // 2.0s -> first re-arm of episode

        // Subsequent re-arms in the same episode are `repeat` (re-sent quietly),
        // one per full window.
        assert(watchdog.update(7, 102, base + 5s, stall) ==
               StreamRearm::none);  // 1.0s since +4s
        assert(watchdog.update(7, 102, base + 6s, stall) ==
               StreamRearm::repeat);  // 2.0s since +4s

        // A delivered frame ends the episode; the next stall logs `first` again.
        assert(watchdog.update(7, 103, base + 6500ms, stall) ==
               StreamRearm::none);  // frame -> baseline +6.5s
        assert(watchdog.update(7, 103, base + 8s, stall) ==
               StreamRearm::none);  // 1.5s since +6.5s

        // Switching the wanted client re-seeds; no immediate re-arm even if the
        // new client has delivered nothing yet.
        assert(watchdog.update(9, 500, base + 100s, stall) == StreamRearm::none);
        assert(watchdog.watched_client_id() == 9);
        assert(watchdog.update(9, 500, base + 101s, stall) ==
               StreamRearm::none);  // 1s stalled
        assert(watchdog.update(9, 500, base + 102s, stall) ==
               StreamRearm::first);  // 2s stalled -> first re-arm of new episode

        // Dropping to no wanted client disarms; re-selecting seeds fresh.
        assert(watchdog.update(0, 0, base + 103s, stall) == StreamRearm::none);
        assert(watchdog.watched_client_id() == 0);
        assert(watchdog.update(9, 500, base + 103s, stall) ==
               StreamRearm::none);  // seeds, no re-arm
    }

    {
        // Support bundle role and consent decision evaluation
        using nstu::server::OperatorRole;
        using nstu::server::OperatorAction;
        using nstu::server::is_action_permitted;
        using nstu::support::SupportBundleConsentDecision;

        // Role action permissions
        assert(is_action_permitted(OperatorRole::technician, OperatorAction::view_fleet_health));
        assert(is_action_permitted(OperatorRole::developer, OperatorAction::export_telemetry_report));
        assert(!is_action_permitted(OperatorRole::teacher, OperatorAction::view_fleet_health));
        assert(!is_action_permitted(OperatorRole::technician, OperatorAction::export_telemetry_report));
        assert(!is_action_permitted(OperatorRole::teacher, OperatorAction::export_telemetry_report));

        // Support bundle consent gating
        assert(nstu::support::evaluate_support_bundle_export(
                   static_cast<int>(OperatorRole::teacher), false) ==
               SupportBundleConsentDecision::denied_no_consent);
        assert(nstu::support::evaluate_support_bundle_export(
                   static_cast<int>(OperatorRole::teacher), true) ==
               SupportBundleConsentDecision::denied_insufficient_role);
        assert(nstu::support::evaluate_support_bundle_export(
                   static_cast<int>(OperatorRole::technician), true) ==
               SupportBundleConsentDecision::permitted);
        assert(nstu::support::evaluate_support_bundle_export(
                   static_cast<int>(OperatorRole::developer), true) ==
               SupportBundleConsentDecision::permitted);

        // Fleet inventory summary aggregation into support bundle
        nstu::server::ClientRegistry reg;
        nstu::server::ClientRecord c1{};
        c1.id = 1;
        c1.hostname = "PC-01";
        c1.address = "192.168.1.10";
        c1.status = nstu::server::ClientStatus::online;
        c1.agent_connected = true;
        reg.upsert(c1);

        nstu::server::ClientRecord c2{};
        c2.id = 2;
        c2.hostname = "PC-02";
        c2.address = "192.168.1.11";
        c2.status = nstu::server::ClientStatus::online;
        c2.agent_connected = false;
        reg.upsert(c2);

        nstu::server::ClientRecord c3{};
        c3.id = 3;
        c3.hostname = "PC-03";
        c3.address = "192.168.1.12";
        c3.status = nstu::server::ClientStatus::offline;
        c3.agent_connected = false;
        reg.upsert(c3);

        const auto snapshot = reg.snapshot();
        assert(snapshot.size() == 3);

        std::size_t online_count = 0;
        std::size_t agent_count = 0;
        for (const auto& c : snapshot) {
            if (c.status != nstu::server::ClientStatus::offline) {
                online_count++;
                if (c.agent_connected) {
                    agent_count++;
                }
            }
        }
        assert(online_count == 2);
        assert(agent_count == 1);

        nstu::support::SystemDiagnosticSummary summary{
            .application = "NSTU Server",
            .version = "0.1.0",
            .build_channel = "Release",
            .os_version = "Windows",
            .operator_role = "Technician",
            .graphics_mode = "Direct3D 11",
            .network_adapter = "",
            .total_clients_known = static_cast<std::uint32_t>(snapshot.size()),
            .active_clients_count = static_cast<std::uint32_t>(online_count),
            .stale_clients_count = 0,
            .agent_connected_count = static_cast<std::uint32_t>(agent_count),
            .uwf_protected_count = 0,
        };

        std::deque<nstu::support::DiagnosticEvent> events;
        events.push_back({
            .timestamp = "12:00:00",
            .severity = nstu::support::Severity::information,
            .component = "Registry",
            .detail = "Clients snapshot synchronized",
        });

        const auto bundle = nstu::support::create_sanitized_bundle(summary, events);
        assert(bundle.canaries_verified);
        assert(bundle.summary.total_clients_known == 3);
        assert(bundle.summary.active_clients_count == 2);
        assert(bundle.summary.agent_connected_count == 1);

        const auto md = nstu::support::build_support_bundle_markdown(bundle);
        assert(md.find("Total Known Clients | 3") != std::string::npos);
        assert(md.find("Active Clients | 2") != std::string::npos);
        assert(md.find("Agent Connected Clients | 1") != std::string::npos);
        assert(nstu::support::verify_bundle_canaries(md));
    }

    // -------------------------------------------------------------------------
    // Room Profile Server State Integration Tests (FLEET-ROOM-PROFILE-UI-1)
    // -------------------------------------------------------------------------
    {
        using nstu::server::OperatorRole;
        using nstu::server::OperatorAction;
        using nstu::server::is_action_permitted;

        // 1. Role permission gating
        assert(is_action_permitted(OperatorRole::technician, OperatorAction::view_fleet_health));
        assert(is_action_permitted(OperatorRole::developer, OperatorAction::view_fleet_health));
        assert(!is_action_permitted(OperatorRole::teacher, OperatorAction::view_fleet_health));

        // 2. Room profile construction from server client records
        nstu::fleet::RoomProfile profile;
        profile.room_name = "Lab 501";
        profile.grid_columns = 6;
        profile.grid_rows = 5;

        nstu::server::ClientRecord c1;
        c1.id = 1;
        c1.hostname = "ws-01";
        c1.status = nstu::server::ClientStatus::online;

        nstu::server::ClientRecord c2;
        c2.id = 2;
        c2.hostname = "ws-02";
        c2.status = nstu::server::ClientStatus::online;

        std::vector<nstu::server::ClientRecord> records = {c1, c2};
        for (std::size_t i = 0; i < records.size(); ++i) {
            nstu::fleet::SeatAssignment seat;
            seat.hostname = records[i].hostname;
            seat.seat_label = "Seat " + std::to_string(i + 1);
            seat.row = static_cast<std::uint32_t>(i / 6);
            seat.col = static_cast<std::uint32_t>(i % 6);
            profile.seats.push_back(seat);
        }
        profile.allowed_websites.push_back("https://portal.school.edu");

        const std::string exported_json = nstu::fleet::export_room_profile_json(profile);
        assert(!exported_json.empty());
        assert(exported_json.find("\"room_name\": \"Lab 501\"") != std::string::npos);
        assert(exported_json.find("\"hostname\": \"ws-01\"") != std::string::npos);
        assert(exported_json.find("\"https://portal.school.edu\"") != std::string::npos);
        assert(!nstu::fleet::contains_forbidden_profile_secrets(exported_json));

        // 3. Fail-closed canary rejection on malicious import payload
        const std::string hostile_json = R"({
            "room_name": "Lab 501",
            "pairing_key": "injected_pairing_secret_key"
        })";
        assert(nstu::fleet::contains_forbidden_profile_secrets(hostile_json));
        const auto rejected = nstu::fleet::import_room_profile_json(hostile_json);
        assert(!rejected.ok());
        assert(rejected.error == nstu::fleet::RoomProfileError::forbidden_secret_detected);

        // 4. Successful import and application to room name
        const auto imported = nstu::fleet::import_room_profile_json(exported_json);
        assert(imported.ok());
        assert(imported.profile.room_name == "Lab 501");
        assert(imported.profile.seats.size() == 2);
        assert(imported.profile.allowed_websites.size() == 1);
    }
    {
        // Remote input keeps capture until both mouse buttons are released.
        nstu::server::RemoteInputTracker tracker;
        assert(!tracker.any_mouse_down());
        tracker.record_left_down();
        tracker.record_right_down();
        tracker.record_left_up();
        assert(tracker.any_mouse_down());
        tracker.record_right_up();
        assert(!tracker.any_mouse_down());
        assert(tracker.flush_releases().empty());
    }
    {
        // Remote input flush releases each held key and button exactly once.
        using nstu::wire::RemoteInputFlags;
        using nstu::wire::RemoteInputType;
        nstu::server::RemoteInputTracker tracker;
        tracker.record_key_down(0x10);
        tracker.record_key_down(0x41);
        tracker.record_key_down(0x41);
        tracker.record_key_down(0x42);
        tracker.record_key_up(0x42);
        tracker.record_key_up(0x43);
        tracker.record_left_down();
        tracker.record_right_down();
        tracker.record_mouse_move(1234, 5678);
        tracker.record_mouse_move(2345, 6789);

        const auto releases = tracker.flush_releases();
        assert(releases.size() == 4);
        assert(releases[0].virtual_key == 0x10);
        assert(releases[1].virtual_key == 0x41);
        for (std::size_t i = 0; i < 2; ++i) {
            assert(releases[i].input_type ==
                   static_cast<std::uint8_t>(RemoteInputType::keyboard));
            assert(releases[i].flags ==
                   static_cast<std::uint8_t>(RemoteInputFlags::key_up));
            assert(releases[i].reserved == 0);
        }
        const auto mouse_flags =
            static_cast<std::uint8_t>(RemoteInputFlags::mouse_absolute) |
            static_cast<std::uint8_t>(RemoteInputFlags::mouse_normalized);
        assert(releases[2].flags ==
               (mouse_flags | static_cast<std::uint8_t>(RemoteInputFlags::mouse_left_up)));
        assert(releases[3].flags ==
               (mouse_flags | static_cast<std::uint8_t>(RemoteInputFlags::mouse_right_up)));
        for (std::size_t i = 2; i < releases.size(); ++i) {
            assert(releases[i].input_type ==
                   static_cast<std::uint8_t>(RemoteInputType::mouse));
            assert(releases[i].x == 2345);
            assert(releases[i].y == 6789);
            assert(releases[i].reserved == 0);
        }
        assert(!tracker.any_mouse_down());
        assert(tracker.flush_releases().empty());
    }
    return 0;
}
