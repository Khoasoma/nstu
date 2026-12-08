// Managed mode, both halves: the one-byte wire form the server and client use
// to agree on it, and the registry flag the client service actually enforces.
// The flag round trip runs against the per-user hive so an unelevated test
// runner proves the same code path the service uses under HKLM.
#include "nstu/client_freeze.hpp"
#include "nstu/client_uwf_request.hpp"
#include "nstu/control_messages.hpp"
#include "nstu/service_policies.hpp"

#include <windows.h>
#include <aclapi.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <thread>
#include <string>
#include <vector>

namespace {

nstu::client::FreezeLocation test_location() {
    nstu::client::FreezeLocation location;
    location.per_user = true;
    location.subkey = L"Software\\NSTU-Test\\freeze-" +
        std::to_wstring(GetCurrentProcessId());
    return location;
}

void remove_test_key(const nstu::client::FreezeLocation& location) {
    RegDeleteKeyExW(HKEY_CURRENT_USER, location.subkey.c_str(),
                    KEY_WOW64_64KEY, 0);
    RegDeleteKeyExW(HKEY_CURRENT_USER, L"Software\\NSTU-Test", KEY_WOW64_64KEY,
                    0);
}

void disconnect_lock_grace_tests() {
    using namespace std::chrono_literals;
    using Tracker = nstu::client::DisconnectLockGraceTracker;
    const Tracker::Clock::time_point start{};
    Tracker tracker;
    tracker.on_server_online(start);
    tracker.set_desired_locked(true, start);
    tracker.on_server_disconnected(start);
    assert(!tracker.poll_grace_expired(start + 30s));
    assert(tracker.desired_locked());
    tracker.on_server_disconnected(start + 30s); // Must not extend the deadline.
    assert(!tracker.poll_grace_expired(start + 89s));
    assert(tracker.desired_locked());
    tracker.on_server_online(start + 89s);
    assert(!tracker.poll_grace_expired(start + 95s));
    assert(tracker.desired_locked());
    tracker.on_server_disconnected(start + 100s);
    assert(!tracker.poll_grace_expired(start + 189s));
    assert(tracker.poll_grace_expired(start + 190s));
    assert(!tracker.desired_locked());
    assert(!tracker.poll_grace_expired(start + 191s));
    tracker.set_desired_locked(true, start + 200s);
    tracker.set_desired_locked(false, start + 210s);
    assert(!tracker.poll_grace_expired(start + 300s));
    assert(!tracker.desired_locked());
    tracker.set_desired_locked(true, start + 300s);
    assert(tracker.poll_grace_expired(start + 390s));
    tracker.set_desired_locked(true, start + 400s);
    tracker.on_server_disconnected(start + 401s, 5s);
    assert(!tracker.poll_grace_expired(start + 406s)); // Existing deadline wins.
    tracker.set_desired_locked(false, start + 407s);
    tracker.on_server_disconnected(start + 408s, 5s);
    tracker.set_desired_locked(true, start + 409s);
    assert(!tracker.poll_grace_expired(start + 498s));
    assert(tracker.poll_grace_expired(start + 499s));
    assert(!nstu::client::compute_observed_lock_state(false, true));
    assert(!nstu::client::compute_observed_lock_state(false, false));
    assert(!nstu::client::compute_observed_lock_state(true, false));
    assert(nstu::client::compute_observed_lock_state(true, true));
}

void exam_arm_teardown_race_tests() {
    for (const bool emergency : {false, true}) {
        nstu::client::ExamArmLifecycleGate gate;
        bool lockdown = false;
        bool suppression = false;
        unsigned suppression_arms = 0;
        unsigned rollbacks = 0;
        const auto token = gate.begin_attempt([] { return std::uint64_t{1}; });
        std::promise<void> lockdown_armed;
        std::promise<void> resume;
        auto resumed = resume.get_future();
        std::thread worker([&] {
            lockdown = true;
            lockdown_armed.set_value();
            resumed.wait();
            assert(!gate.complete(token, [&] {
                suppression = true;
                ++suppression_arms;
            }, [&] { lockdown = false; ++rollbacks; }));
        });
        lockdown_armed.get_future().wait();
        std::atomic_bool emergency_requested{false};
        if (emergency) emergency_requested.store(true, std::memory_order_release);
        std::thread teardown([&] {
            assert(!emergency || emergency_requested.load(std::memory_order_acquire));
            gate.teardown([&] { suppression = false; lockdown = false; });
        });
        teardown.join();
        resume.set_value();
        worker.join();
        assert(!lockdown && !suppression);
        assert(suppression_arms == 0 && rollbacks == 1);
    }
    nstu::client::ExamArmLifecycleGate gate;
    const auto old = gate.begin_attempt([] { return std::uint64_t{1}; });
    const auto current = gate.begin_attempt([] { return std::uint64_t{2}; });
    bool published = false;
    bool rolled_back = false;
    assert(!gate.complete(old, [&] { published = true; }, [&] { rolled_back = true; }));
    assert(!published && rolled_back);
    assert(gate.complete(current, [&] { published = true; }, [] {}));
    assert(published);
    gate.teardown([&] { published = false; });
    assert(!published);
}

void reconnect_unlock_serialization_tests() {
    for (const bool reconnect_first : {false, true}) {
        std::recursive_mutex mutex;
        std::atomic_bool desired{true};
        std::vector<bool> outbound;
        std::promise<void> read_locked;
        std::promise<void> resume;
        auto resumed = resume.get_future();
        const auto unlock = [&] {
            std::scoped_lock lock(mutex);
            desired = false;
            outbound.push_back(false);
        };
        if (!reconnect_first) unlock();
        std::thread reconnect([&] {
            nstu::client::replay_desired_lock(mutex, desired, [&](bool locked) {
                read_locked.set_value();
                resumed.wait();
                outbound.push_back(locked);
            });
        });
        read_locked.get_future().wait();
        std::promise<void> unlock_started;
        std::thread expiry([&] {
            const bool entered = mutex.try_lock();
            if (entered) mutex.unlock();
            assert(!entered); // The reconnect enqueue still owns the desired-state lock.
            unlock_started.set_value();
            unlock();
        });
        unlock_started.get_future().wait();
        resume.set_value();
        reconnect.join();
        expiry.join();
        assert(!desired.load());
        bool saw_unlock = false;
        for (bool locked : outbound) {
            assert(!saw_unlock || !locked);
            saw_unlock = saw_unlock || !locked;
        }
        assert(saw_unlock && !outbound.back());
    }
}

void assert_student_read_only_dacl(const std::filesystem::path& path) {
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    assert(GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr,
        &descriptor) == ERROR_SUCCESS);
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    assert(GetSecurityDescriptorControl(descriptor, &control, &revision));
    assert((control & SE_DACL_PROTECTED) != 0);
    assert(dacl != nullptr);
    bool found_interactive = false;
    for (DWORD index = 0; index < dacl->AceCount; ++index) {
        void* entry = nullptr;
        assert(GetAce(dacl, index, &entry));
        const auto* header = static_cast<const ACE_HEADER*>(entry);
        assert(header->AceType == ACCESS_ALLOWED_ACE_TYPE);
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
        if (IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), WinInteractiveSid)) {
            found_interactive = true;
            assert(ace->Mask == 0x1200a9u);
            assert((ace->Mask & (FILE_WRITE_DATA | FILE_APPEND_DATA |
                FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE |
                FILE_DELETE_CHILD | WRITE_DAC | WRITE_OWNER)) == 0);
        } else {
            assert(!IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart),
                                  WinAuthenticatedUserSid));
            assert(!IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart),
                                  WinWorldSid));
        }
    }
    assert(found_interactive);
    LocalFree(descriptor);
}

void write_test_file(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << bytes;
    file.close();
    assert(file.good());
}

std::string read_test_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    assert(file.is_open());
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void create_test_junction(const std::filesystem::path& link,
                          const std::filesystem::path& target) {
    std::wstring command = L"cmd.exe /d /c mklink /J \"" + link.wstring() +
        L"\" \"" + target.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    assert(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process));
    assert(WaitForSingleObject(process.hProcess, 10000) == WAIT_OBJECT_0);
    DWORD exit_code = 1;
    assert(GetExitCodeProcess(process.hProcess, &exit_code));
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    assert(exit_code == 0);
    const DWORD attrs = GetFileAttributesW(link.c_str());
    assert(attrs != INVALID_FILE_ATTRIBUTES);
    assert((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
}

void protected_handout_publication_tests() {
    const auto root = std::filesystem::temp_directory_path() /
        (L"nstu-handout-" + std::to_wstring(GetCurrentProcessId()) +
         L"-" + std::to_wstring(GetTickCount64()));
    assert(std::filesystem::create_directory(root));
    const auto staging = root / L"staging";
    const auto public_base = root / L"public";
    const auto sensitive = root / L"sensitive_target";
    assert(std::filesystem::create_directory(staging));
    assert(std::filesystem::create_directory(public_base));
    assert(std::filesystem::create_directory(sensitive));
    const auto sentinel = sensitive / L"target_file.txt";
    write_test_file(sentinel, "DO_NOT_OVERWRITE");
    const auto part = staging / L"handout.pdf.nstu_part";
    const auto expected = public_base / L"Documents" / L"NSTU_Received" / L"handout.pdf";
    std::string error;
    std::filesystem::path published;
    write_test_file(part, "Hello students");
    const bool first_published = nstu::client::publish_staged_handout_file(part, public_base,
        "handout.pdf", &published, &error);
    if (!first_published) std::fprintf(stderr, "publication failed: %s (Win32 %lu)\n",
                                     error.c_str(), GetLastError());
    assert(first_published);
    assert(published == expected);
    assert(read_test_file(expected) == "Hello students");
    assert(!std::filesystem::exists(part));
    assert_student_read_only_dacl(expected.parent_path());
    assert(nstu::client::has_trusted_directory_owner(expected.parent_path(), &error));
    assert(!nstu::client::has_trusted_directory_owner(root / L"missing", &error));
    assert_student_read_only_dacl(expected);
    assert(SetFileAttributesW(expected.c_str(), FILE_ATTRIBUTE_READONLY));
    write_test_file(part, "Replacement");
    assert(nstu::client::publish_staged_handout_file(part, public_base,
        "handout.pdf", &published, &error));
    assert(read_test_file(expected) == "Replacement");
    assert_student_read_only_dacl(expected);
    write_test_file(part, "unsafe");
    assert(!nstu::client::publish_staged_handout_file(part, public_base,
        "../target_file.txt", nullptr, &error));
    assert(!error.empty());
    assert(!std::filesystem::exists(part));
    write_test_file(part, std::string(150000, 'x'));
    assert(nstu::client::publish_staged_handout_file(part, public_base,
        "large.bin", nullptr, &error));
    assert(read_test_file(expected.parent_path() / L"large.bin") == std::string(150000, 'x'));
    const auto hard_link = expected.parent_path() / L"target_file.txt";
    assert(CreateHardLinkW(hard_link.c_str(), sentinel.c_str(), nullptr));
    write_test_file(part, "hard link overwrite");
    assert(!nstu::client::publish_staged_handout_file(part, public_base,
        "target_file.txt", nullptr, &error));
    assert(!std::filesystem::exists(part));
    assert(read_test_file(sentinel) == "DO_NOT_OVERWRITE");
    assert(DeleteFileW(hard_link.c_str()));
    // Reject a reparse destination itself, as well as reparse ancestors.
    create_test_junction(hard_link, sensitive);
    write_test_file(part, "reparse overwrite");
    assert(!nstu::client::publish_staged_handout_file(part, public_base,
        "target_file.txt", nullptr, &error));
    assert(error == "destination file is a reparse point");
    assert(!std::filesystem::exists(part));
    assert(RemoveDirectoryW(hard_link.c_str()));

    const auto attack_base = root / L"public_attack";
    assert(std::filesystem::create_directories(attack_base / L"Documents"));
    const auto junction = attack_base / L"Documents" / L"NSTU_Received";
    create_test_junction(junction, sensitive);
    assert(nstu::client::has_reparse_point_in_chain(attack_base, junction, &error));
    write_test_file(part, "malicious overwrite");
    assert(!nstu::client::publish_staged_handout_file(part, attack_base,
        "target_file.txt", nullptr, &error));
    assert(!error.empty());
    assert(!std::filesystem::exists(part));
    assert(read_test_file(sentinel) == "DO_NOT_OVERWRITE");
    write_test_file(part, "malicious new file");
    assert(!nstu::client::publish_staged_handout_file(part, attack_base,
        "new_file.txt", nullptr, &error));
    assert(!std::filesystem::exists(part));
    assert(!std::filesystem::exists(sensitive / L"new_file.txt"));
    assert(RemoveDirectoryW(junction.c_str()));

    // A junction in Documents or the public anchor must also be rejected.
    assert(RemoveDirectoryW((attack_base / L"Documents").c_str()));
    create_test_junction(attack_base / L"Documents", sensitive);
    write_test_file(part, "malicious");
    assert(!nstu::client::publish_staged_handout_file(part, attack_base,
        "target_file.txt", nullptr, &error));
    assert(!std::filesystem::exists(part));
    assert(!std::filesystem::exists(sensitive / L"NSTU_Received"));
    assert(RemoveDirectoryW((attack_base / L"Documents").c_str()));
    assert(RemoveDirectoryW(attack_base.c_str()));
    create_test_junction(attack_base, sensitive);
    write_test_file(part, "malicious");
    assert(!nstu::client::publish_staged_handout_file(part, attack_base,
        "target_file.txt", nullptr, &error));
    assert(!std::filesystem::exists(part));
    assert(RemoveDirectoryW(attack_base.c_str()));
    assert(read_test_file(sentinel) == "DO_NOT_OVERWRITE");

    // The legacy publisher must retain and validate the complete source chain too.
    const auto source_alias = root / L"source_alias";
    write_test_file(part, "source custody");
    create_test_junction(source_alias, staging);
    assert(!nstu::client::publish_staged_handout_file(source_alias / part.filename(),
        public_base, "handout.pdf", nullptr, &error));
    assert(read_test_file(part) == "source custody");
    assert(read_test_file(expected) == "Replacement");
    assert(RemoveDirectoryW(source_alias.c_str()));
    assert(DeleteFileW(part.c_str()));
    assert(CreateHardLinkW(part.c_str(), sentinel.c_str(), nullptr));
    assert(!nstu::client::publish_staged_handout_file(part, public_base,
        "handout.pdf", nullptr, &error));
    assert(read_test_file(sentinel) == "DO_NOT_OVERWRITE");
    assert(DeleteFileW(part.c_str()));
    assert(!nstu::client::publish_staged_handout_file(part, public_base,
        "handout.pdf", nullptr, &error));
    assert(read_test_file(expected) == "Replacement");
    assert_student_read_only_dacl(expected);
    assert(std::filesystem::remove_all(root) > 0);
}

void emergency_stop_access_denied_test() {
    static_assert(nstu::client::kEmergencyStopExamControl == 131);
    static_assert(nstu::client::kEmergencyStopExamControl != 128 &&
                  nstu::client::kEmergencyStopExamControl != 129 &&
                  nstu::client::kEmergencyStopExamControl != nstu::client::kFreezeReloadControl);
    // An anonymous thread cannot signal a live host service even on an elevated runner.
    assert(ImpersonateAnonymousToken(GetCurrentThread()));
    std::string error;
    const bool stopped = nstu::client::emergency_stop_exam_locally(&error);
    assert(RevertToSelf());
    assert(!stopped);
    assert(!error.empty());
}

void held_staging_and_atomic_replacement_tests() {
    const auto root = std::filesystem::temp_directory_path() /
        (L"nstu-custody-" + std::to_wstring(GetCurrentProcessId()) +
         L"-" + std::to_wstring(GetTickCount64()));
    assert(std::filesystem::create_directory(root));
    const auto data = root / L"data";
    const auto public_base = root / L"public";
    assert(std::filesystem::create_directory(public_base));
    const auto part = data / L"staging" / L"received" / L"handout.pdf.nstu_part";
    const auto destination = public_base / L"Documents" / L"NSTU_Received" / L"handout.pdf";
    const auto bytes = [](std::string_view value) {
        return std::as_bytes(std::span(value.data(), value.size()));
    };
    const auto digest = [&](std::string_view value) {
        const auto hash = nstu::security::sha256(bytes(value));
        assert(hash);
        return *hash;
    };
    const auto assert_no_temps = [&] {
        for (const auto& entry : std::filesystem::directory_iterator(destination.parent_path())) {
            assert(entry.path() == destination);
        }
    };
    std::string error;
    nstu::client::StagedHandoutSession session;
    assert(session.begin(data, "handout.pdf", &error));
    assert(session.write_chunk(bytes("handout-"), &error));
    assert(session.write_chunk(bytes("v1"), &error));
    HANDLE outsider = CreateFileW(part.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    assert(outsider == INVALID_HANDLE_VALUE);
    assert(!MoveFileW(part.parent_path().c_str(), (data / L"moved").c_str()));
    assert(session.verify_sha256(digest("handout-v1"), 10, &error));
    assert(!session.write_chunk(bytes("tamper"), &error));
    assert(session.publish(public_base, "handout.pdf", nullptr, &error));
    assert(!std::filesystem::exists(part));
    assert(read_test_file(destination) == "handout-v1");
    assert_student_read_only_dacl(destination);
    assert_no_temps();

    assert(session.begin(data, "handout.pdf", &error));
    assert(session.write_chunk(bytes("handout-v2"), &error));
    assert(!session.verify_sha256(digest("handout-v1"), 10, &error));
    assert(!std::filesystem::exists(part));
    assert(!session.publish(public_base, "handout.pdf", nullptr, &error));
    assert(read_test_file(destination) == "handout-v1");
    assert_student_read_only_dacl(destination);
    assert_no_temps();

    // A reader denying delete sharing forces a real atomic-rename failure.
    HANDLE reader = CreateFileW(destination.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(reader != INVALID_HANDLE_VALUE);
    assert(session.begin(data, "handout.pdf", &error));
    assert(session.write_chunk(bytes("handout-v2"), &error));
    assert(session.verify_sha256(digest("handout-v2"), 10, &error));
    assert(!session.publish(public_base, "handout.pdf", nullptr, &error));
    assert(CloseHandle(reader));
    assert(!std::filesystem::exists(part));
    assert(read_test_file(destination) == "handout-v1");
    assert_student_read_only_dacl(destination);
    assert_no_temps();

    assert(session.begin(data, "handout.pdf", &error));
    assert(session.write_chunk(bytes("handout-v2"), &error));
    assert(session.verify_sha256(digest("handout-v2"), 10, &error));
    assert(session.publish(public_base, "handout.pdf", nullptr, &error));
    assert(read_test_file(destination) == "handout-v2");
    assert_student_read_only_dacl(destination);
    assert(!std::filesystem::exists(part));
    assert_no_temps();

    // A trailing separator must not bypass protected staging-directory ACLs.
    const auto trailing_data = root / L"trailing_data";
    const auto trailing_received = trailing_data / L"staging" / L"received";
    assert(std::filesystem::create_directories(trailing_received));
    assert(session.begin(trailing_data / L"", "handout.pdf", &error));
    for (const auto& directory : {trailing_data, trailing_data / L"staging", trailing_received}) {
        PACL dacl = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        assert(GetNamedSecurityInfoW(directory.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
            nullptr, nullptr, &dacl, nullptr, &descriptor) == ERROR_SUCCESS);
        SECURITY_DESCRIPTOR_CONTROL control{};
        DWORD revision = 0;
        assert(GetSecurityDescriptorControl(descriptor, &control, &revision));
        assert((control & SE_DACL_PROTECTED) != 0 && dacl != nullptr);
        for (DWORD index = 0; index < dacl->AceCount; ++index) {
            void* entry = nullptr;
            assert(GetAce(dacl, index, &entry));
            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
            assert(!IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), WinInteractiveSid));
            assert(!IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), WinWorldSid));
            assert(!IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), WinAuthenticatedUserSid));
        }
        LocalFree(descriptor);
    }
    session.abort();
    assert(!std::filesystem::exists(trailing_received / L"handout.pdf.nstu_part"));

    // Stale ordinary files are replaced; unsafe objects are never unlinked.
    write_test_file(part, "stale");
    assert(session.begin(data, "handout.pdf", &error));
    session.abort();
    assert(!std::filesystem::exists(part));
    const auto sentinel = root / L"sentinel.txt";
    write_test_file(sentinel, "DO_NOT_TOUCH");
    assert(CreateHardLinkW(part.c_str(), sentinel.c_str(), nullptr));
    assert(!session.begin(data, "handout.pdf", &error));
    assert(std::filesystem::exists(part));
    assert(read_test_file(sentinel) == "DO_NOT_TOUCH");
    assert(DeleteFileW(part.c_str()));
    create_test_junction(part, public_base);
    assert(!session.begin(data, "handout.pdf", &error));
    assert(RemoveDirectoryW(part.c_str()));
    assert(std::filesystem::create_directory(part));
    assert(!session.begin(data, "handout.pdf", &error));
    assert(RemoveDirectoryW(part.c_str()));

    // Check the configured root, an ancestor, and each staging child.
    const auto alias = root / L"alias";
    create_test_junction(alias, data);
    assert(!session.begin(alias, "handout.pdf", &error));
    assert(!session.begin(alias / L"nested", "handout.pdf", &error));
    assert(RemoveDirectoryW(alias.c_str()));
    assert(RemoveDirectoryW(part.parent_path().c_str()));
    create_test_junction(part.parent_path(), public_base);
    assert(!session.begin(data, "handout.pdf", &error));
    assert(RemoveDirectoryW(part.parent_path().c_str()));
    assert(RemoveDirectoryW((data / L"staging").c_str()));
    create_test_junction(data / L"staging", public_base);
    assert(!session.begin(data, "handout.pdf", &error));
    assert(RemoveDirectoryW((data / L"staging").c_str()));
    assert(!std::filesystem::exists(public_base / L"received"));
    assert(read_test_file(sentinel) == "DO_NOT_TOUCH");
    assert(std::filesystem::remove_all(root) > 0);
}

} // namespace

int main() {
    exam_arm_teardown_race_tests();
    reconnect_unlock_serialization_tests();
    disconnect_lock_grace_tests();
    protected_handout_publication_tests();
    held_staging_and_atomic_replacement_tests();
    emergency_stop_access_denied_test();
    // One byte, two meanings, and nothing else accepted. A third value is a
    // sender that disagrees with us about the message, not a third state.
    assert(nstu::control::encode_freeze_state(true).size() == 1);
    assert(nstu::control::decode_freeze_state(
               nstu::control::encode_freeze_state(true)) == true);
    assert(nstu::control::decode_freeze_state(
               nstu::control::encode_freeze_state(false)) == false);
    assert(!nstu::control::decode_freeze_state({}).has_value());
    const std::vector<std::byte> two_bytes{std::byte{1}, std::byte{0}};
    assert(!nstu::control::decode_freeze_state(two_bytes).has_value());
    const std::vector<std::byte> out_of_range{std::byte{2}};
    assert(!nstu::control::decode_freeze_state(out_of_range).has_value());
    const std::vector<std::byte> sign_bit{std::byte{0xff}};
    assert(!nstu::control::decode_freeze_state(sign_bit).has_value());

    const auto location = test_location();
    remove_test_key(location);

    // A machine with no flag written is not managed. Freezing has to be an
    // act someone took, never a default a missing key falls into.
    assert(!nstu::client::machine_frozen(location));

    std::string error;
    assert(nstu::client::set_machine_frozen(true, location, &error));
    assert(nstu::client::machine_frozen(location));
    assert(nstu::client::set_machine_frozen(false, location, &error));
    assert(!nstu::client::machine_frozen(location));

    // Wrong type where the flag should be: the service reads that as not
    // managed rather than as managed, so a corrupted value cannot lock a
    // machine that was never frozen.
    assert(nstu::client::set_machine_frozen(true, location, &error));
    {
        HKEY key = nullptr;
        assert(RegOpenKeyExW(HKEY_CURRENT_USER, location.subkey.c_str(), 0,
                             KEY_SET_VALUE | KEY_WOW64_64KEY,
                             &key) == ERROR_SUCCESS);
        const wchar_t text[] = L"1";
        assert(RegSetValueExW(key, location.value.c_str(), 0, REG_SZ,
                              reinterpret_cast<const BYTE*>(text),
                              sizeof(text)) == ERROR_SUCCESS);
        RegCloseKey(key);
    }
    assert(!nstu::client::machine_frozen(location));

    // A subkey that was never created reads the same way, which is what a
    // machine looks like before the installer has ever run.
    nstu::client::FreezeLocation absent = location;
    absent.subkey += L"\\missing";
    assert(!nstu::client::machine_frozen(absent));

    nstu::client::UwfRequestLocation uwf_location;
    uwf_location.per_user = true;
    uwf_location.subkey = location.subkey;
    assert(!nstu::client::uwf_configuration_requested(uwf_location));
    assert(nstu::client::set_uwf_configuration_requested(
        true, uwf_location, &error));
    assert(nstu::client::uwf_configuration_requested(uwf_location));
    assert(nstu::client::set_uwf_configuration_requested(
        false, uwf_location, &error));
    assert(!nstu::client::uwf_configuration_requested(uwf_location));
    {
        HKEY key = nullptr;
        assert(RegOpenKeyExW(HKEY_CURRENT_USER, uwf_location.subkey.c_str(), 0,
                             KEY_SET_VALUE | KEY_WOW64_64KEY,
                             &key) == ERROR_SUCCESS);
        const DWORD malformed_request = 2;
        assert(RegSetValueExW(
                   key, uwf_location.value.c_str(), 0, REG_DWORD,
                   reinterpret_cast<const BYTE*>(&malformed_request),
                   sizeof(malformed_request)) == ERROR_SUCCESS);
        RegCloseKey(key);
    }
    assert(!nstu::client::uwf_configuration_requested(uwf_location));

    remove_test_key(location);
    assert(!nstu::client::machine_frozen(location));
    return 0;
}
