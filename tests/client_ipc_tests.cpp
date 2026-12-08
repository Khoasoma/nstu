#include "nstu/agent_lock_window.hpp"
#include "nstu/agent_protocol.hpp"
#include "nstu/client_config.hpp"
#include "nstu/control_messages.hpp"
#include "nstu/session.hpp"

#include <windows.h>
#include <wtsapi32.h>

#include <array>
#include <atomic>
#include <cassert>
#include <cstring>
#include <cstdio>
#include <string>
#include <thread>
#include <filesystem>
#include <vector>

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--debug-pipe-client") {
        nstu::client::NamedPipe debug_client;
        assert(debug_client.connect_client(std::filesystem::path(argv[2]).wstring(), 2000));
        std::array<std::byte, 1> byte{std::byte{1}};
        assert(debug_client.write(byte) == 1);
        assert(debug_client.read(byte) == 1);
        return 0;
    }
    {
        // A squatter can identify the caller, but cannot obtain an impersonation token.
        const std::wstring name = L"\\\\.\\pipe\\nstu-sqos-test-" +
            std::to_wstring(GetCurrentProcessId());
        const HANDLE raw_server = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 64, 64, 0, nullptr);
        assert(raw_server != INVALID_HANDLE_VALUE);
        nstu::client::NamedPipe sqos_client;
        assert(sqos_client.connect_client(name, 2000));
        assert(ConnectNamedPipe(raw_server, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED);
        const std::array<std::byte, 1> byte{std::byte{1}};
        assert(sqos_client.write(byte) == 1);
        std::byte received{};
        DWORD read_bytes = 0;
        assert(ReadFile(raw_server, &received, 1, &read_bytes, nullptr));
        assert(read_bytes == 1 && received == byte[0]);
        assert(ImpersonateNamedPipeClient(raw_server));
        HANDLE token = nullptr;
        const BOOL token_opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
        SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
        DWORD token_bytes = 0;
        const BOOL token_queried = token_opened && GetTokenInformation(token,
            TokenImpersonationLevel, &level, sizeof(level), &token_bytes);
        assert(RevertToSelf());
        assert(token_opened && token_queried);
        assert(level == SecurityIdentification);
        assert(CloseHandle(token));
        assert(CloseHandle(raw_server));
    }
    {
        // Validate an actual debugged child, holding its pipe open until rejection.
        wchar_t executable[32768]{};
        assert(GetModuleFileNameW(nullptr, executable, 32768) != 0);
        const std::wstring name = L"\\\\.\\pipe\\nstu-debug-test-" +
            std::to_wstring(GetCurrentProcessId());
        nstu::client::NamedPipe debug_server;
        assert(debug_server.create_server(name));
        std::wstring command = L"\"" + std::wstring(executable) +
            L"\" --debug-pipe-client " + name;
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        assert(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE,
            DEBUG_ONLY_THIS_PROCESS | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child));
        std::thread verifier([&] {
            assert(debug_server.wait_for_client());
            std::array<std::byte, 1> byte{};
            assert(debug_server.read(byte) == 1);
            std::string debug_error;
            nstu::client::PipeProcessIncarnation incarnation{1, 1};
            std::uint32_t session = 1;
            assert(!debug_server.validate_client_process(executable, &session,
                                                         &debug_error, &incarnation));
            assert(debug_error == "pipe client is under a debugger");
            assert(session == 0 && incarnation.pid == 0 && incarnation.creation_time_100ns == 0);
            assert(debug_server.write(byte) == 1);
        });
        bool exited = false;
        while (!exited) {
            DEBUG_EVENT event{};
            assert(WaitForDebugEvent(&event, 10000));
            DWORD disposition = DBG_CONTINUE;
            if (event.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT &&
                event.u.CreateProcessInfo.hFile != nullptr) {
                assert(CloseHandle(event.u.CreateProcessInfo.hFile));
            } else if (event.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT &&
                       event.u.LoadDll.hFile != nullptr) {
                assert(CloseHandle(event.u.LoadDll.hFile));
            } else if (event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT &&
                       event.u.Exception.ExceptionRecord.ExceptionCode != EXCEPTION_BREAKPOINT) {
                disposition = DBG_EXCEPTION_NOT_HANDLED;
            } else if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
                assert(event.u.ExitProcess.dwExitCode == 0);
                exited = true;
            }
            assert(ContinueDebugEvent(event.dwProcessId, event.dwThreadId, disposition));
        }
        verifier.join();
        assert(CloseHandle(child.hThread));
        assert(CloseHandle(child.hProcess));
    }
    {
        // PROD-04C: Session A survives service restart, then reconnects after B.
        using nstu::client::AgentIncarnationRegistry;
        AgentIncarnationRegistry registry(100);
        assert(!registry.is_authorized({0, 1}));
        assert(!registry.is_authorized({1, 0}));
        assert(!registry.is_authorized({7, 101}));
        assert(registry.is_authorized({1, 99}));
        assert(registry.is_authorized({1, 99}));
        assert(!registry.is_authorized({2, 98}));
        registry.record_launched({3, 102});
        assert(!registry.is_authorized({3, 103}));
        assert(registry.is_authorized({1, 99}));
        assert(registry.is_authorized({3, 102}));
        assert(registry.is_authorized({1, 99}));
        assert(!registry.is_authorized({1, 100}));
        assert(!registry.is_authorized({4, 98}));
        assert(!registry.is_authorized({4, 104}));
        AgentIncarnationRegistry boundary(100);
        assert(boundary.is_authorized({1, 100}));
        AgentIncarnationRegistry ring(100);
        ring.record_launched({0, 200});
        ring.record_launched({1, 0});
        for (std::uint32_t pid = 1; pid <= 8; ++pid) {
            ring.record_launched({pid, 200 + pid});
        }
        assert(ring.is_authorized({1, 201}));
        ring.record_launched({9, 209});
        assert(ring.is_authorized({1, 201}));
        assert(!ring.is_authorized({1, 210}));
        for (std::uint32_t pid = 2; pid <= 9; ++pid) {
            assert(ring.is_authorized({pid, 200 + pid}));
        }
        assert(!ring.is_authorized({1, 201}));
        AgentIncarnationRegistry duplicate_launches(100);
        duplicate_launches.record_launched({1, 201});
        assert(duplicate_launches.is_authorized({1, 201}));
        for (std::uint32_t pid = 2; pid <= 20; ++pid) {
            duplicate_launches.record_launched({pid, 200 + pid});
        }
        assert(duplicate_launches.is_authorized({1, 201}));
        assert(!duplicate_launches.is_authorized({1, 202}));
        assert(!duplicate_launches.is_authorized({2, 202}));
        assert(duplicate_launches.is_authorized({20, 220}));
        assert(duplicate_launches.is_authorized({1, 201}));
    }
    {
        // Exercise only this test process's DACL, restoring it before client checks.
        DWORD descriptor_bytes = 0;
        assert(!GetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION,
                                        nullptr, 0, &descriptor_bytes));
        assert(GetLastError() == ERROR_INSUFFICIENT_BUFFER);
        std::vector<std::byte> original_descriptor(descriptor_bytes);
        assert(GetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION,
                                       original_descriptor.data(), descriptor_bytes,
                                       &descriptor_bytes));
        std::string dacl_error;
        const std::wstring name = L"\\\\.\\pipe\\nstu-query-dacl-test-" +
            std::to_wstring(GetCurrentProcessId());
        nstu::client::NamedPipe dacl_server;
        assert(dacl_server.create_server(name));
        nstu::client::NamedPipe dacl_client;
        const bool dacl_connected = dacl_client.connect_client(name, 2000, &dacl_error);
        if (!dacl_connected) {
            std::fprintf(stderr, "DACL test pipe connect: %s (Win32 %lu)\n",
                         dacl_error.c_str(), GetLastError());
        }
        assert(dacl_connected);
        assert(dacl_server.wait_for_client());
        assert(nstu::client::allow_limited_process_query_on_current_process(&dacl_error));
        assert(dacl_error.empty());
        DWORD applied_bytes = 0;
        assert(!GetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION,
                                        nullptr, 0, &applied_bytes));
        assert(GetLastError() == ERROR_INSUFFICIENT_BUFFER);
        std::vector<std::byte> applied_descriptor(applied_bytes);
        assert(GetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION,
            applied_descriptor.data(), applied_bytes, &applied_bytes));
        BOOL dacl_present = FALSE;
        BOOL dacl_defaulted = FALSE;
        PACL dacl = nullptr;
        assert(GetSecurityDescriptorDacl(applied_descriptor.data(), &dacl_present,
                                         &dacl, &dacl_defaulted));
        HANDLE token = nullptr;
        assert(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
        DWORD token_bytes = 0;
        assert(!GetTokenInformation(token, TokenUser, nullptr, 0, &token_bytes));
        assert(GetLastError() == ERROR_INSUFFICIENT_BUFFER);
        std::vector<std::byte> token_buffer(token_bytes);
        assert(GetTokenInformation(token, TokenUser, token_buffer.data(),
                                   token_bytes, &token_bytes));
        assert(CloseHandle(token));
        const auto* token_user = reinterpret_cast<const TOKEN_USER*>(token_buffer.data());
        assert(dacl_present && dacl != nullptr && dacl->AceCount >= 3u);
        constexpr ACCESS_MASK kVistaProcessAllAccess =
            STANDARD_RIGHTS_REQUIRED | SYNCHRONIZE | 0xFFFFu;
        const auto is_full_process_mask = [](ACCESS_MASK mask) noexcept {
            return mask == GENERIC_ALL || mask == PROCESS_ALL_ACCESS ||
                   mask == kVistaProcessAllAccess;
        };
        bool owner_full_access = false;
        for (DWORD index = 0; index < dacl->AceCount; ++index) {
            void* entry = nullptr;
            assert(GetAce(dacl, index, &entry));
            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
            if (EqualSid(token_user->User.Sid, const_cast<DWORD*>(&ace->SidStart))) {
                owner_full_access = is_full_process_mask(ace->Mask);
            }
        }
        assert(owner_full_access);
        HANDLE owner_access = OpenProcess(PROCESS_ALL_ACCESS, FALSE, GetCurrentProcessId());
        assert(owner_access != nullptr);
        assert(CloseHandle(owner_access));
        const std::array<WELL_KNOWN_SID_TYPE, 3> sid_types{
            WinLocalSystemSid, WinBuiltinAdministratorsSid, WinAuthenticatedUserSid};
        for (const auto sid_type : sid_types) {
            BYTE sid[SECURITY_MAX_SID_SIZE]{};
            DWORD sid_bytes = sizeof(sid);
            assert(CreateWellKnownSid(sid_type, nullptr, sid, &sid_bytes));
            bool found = false;
            for (DWORD index = 0; index < dacl->AceCount; ++index) {
                void* entry = nullptr;
                assert(GetAce(dacl, index, &entry));
                const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
                assert(ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE);
                if (EqualSid(sid, const_cast<DWORD*>(&ace->SidStart))) {
                    assert(!found);
                    found = true;
                    if (sid_type == WinAuthenticatedUserSid) {
                        assert(ace->Mask == PROCESS_QUERY_LIMITED_INFORMATION);
                    } else {
                        assert(is_full_process_mask(ace->Mask));
                    }
                }
            }
            assert(found);
        }
        HANDLE query = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                   GetCurrentProcessId());
        assert(query != nullptr);
        FILETIME creation{}, exit_time{}, kernel_time{}, user_time{};
        assert(GetProcessTimes(query, &creation, &exit_time, &kernel_time, &user_time));
        assert(CloseHandle(query));
        wchar_t executable[32768]{};
        assert(GetModuleFileNameW(nullptr, executable, 32768) != 0);
        assert(dacl_client.validate_server_process(executable, false));
        assert(SetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION,
                                       original_descriptor.data()));
    }
    {
        using nstu::client::AgentMessage;
        using nstu::client::AgentMessageType;
        nstu::client::AgentServiceQueue queue(2);
        queue.push({AgentMessageType::exam_answer_event, {std::byte{1}}});
        queue.push({AgentMessageType::exam_ready, {std::byte{2}}});
        for (unsigned i = 0; i < 256; ++i) queue.push({AgentMessageType::exam_telemetry_samples, {std::byte{3}}});
        auto pending = queue.take_pending();
        assert(pending.size() == 3);
        assert(pending[0].type == AgentMessageType::exam_answer_event);
        assert(pending[0].payload == std::vector{std::byte{1}});
        assert(pending[1].type == AgentMessageType::exam_ready);
        assert(pending[2].type == AgentMessageType::exam_telemetry_samples);
        // Failed IPC retries keep their original order and stay ahead of
        // telemetry received while the transport was stalled.
        queue.push({AgentMessageType::exam_state_request, {std::byte{4}}});
        queue.push(std::move(pending.back()), true); pending.pop_back();
        while (!pending.empty()) { queue.push(std::move(pending.back()), true); pending.pop_back(); }
        auto retry = queue.take_pending();
        assert(retry.size() == 3);
        assert(retry[0].type == AgentMessageType::exam_answer_event);
        assert(retry[1].type == AgentMessageType::exam_ready);
        assert(retry[2].type == AgentMessageType::exam_telemetry_samples);
        assert(queue.take_pending().size() <= 1);
    }
    const std::wstring pipe_name = L"\\\\.\\pipe\\nstu-test-" +
                                   std::to_wstring(GetCurrentProcessId());
    nstu::client::NamedPipe server;
    std::string error;
    assert(server.create_server(pipe_name, &error));

    std::thread server_thread([&server] {
        std::string thread_error;
        assert(server.wait_for_client(&thread_error));
        wchar_t executable[MAX_PATH]{};
        assert(GetModuleFileNameW(nullptr, executable, MAX_PATH) != 0);
        std::uint32_t session_id = 0;
        DWORD current_session = 0;
        assert(ProcessIdToSessionId(GetCurrentProcessId(), &current_session));
        LPWSTR state_buffer = nullptr;
        DWORD state_bytes = 0;
        const bool state_queried =
            current_session != 0 &&
            WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,
                                        current_session, WTSConnectState,
                                        &state_buffer, &state_bytes) != FALSE;
        WTS_CONNECTSTATE_CLASS state = WTSDown;
        if (state_queried && state_buffer != nullptr &&
            state_bytes >= sizeof(state)) {
            state = *reinterpret_cast<WTS_CONNECTSTATE_CLASS*>(state_buffer);
        }
        if (state_buffer != nullptr) {
            WTSFreeMemory(state_buffer);
        }
        const bool interactive_session =
            state_queried && (state == WTSActive || state == WTSConnected);
        nstu::client::PipeProcessIncarnation incarnation;
        const bool valid_client = server.validate_client_process(
            executable, &session_id, &thread_error, &incarnation);
        assert(valid_client == interactive_session);
        if (interactive_session) {
            assert(session_id == current_session);
            assert(incarnation.pid == GetCurrentProcessId());
            assert(incarnation.creation_time_100ns != 0);
            FILETIME creation{}, exit_time{}, kernel_time{}, user_time{};
            assert(GetProcessTimes(GetCurrentProcess(), &creation, &exit_time,
                                    &kernel_time, &user_time));
            assert(incarnation.creation_time_100ns ==
                   ((static_cast<std::uint64_t>(creation.dwHighDateTime) << 32u) |
                    creation.dwLowDateTime));
        } else {
            assert(session_id == 0);
            assert(incarnation.pid == 0);
            assert(incarnation.creation_time_100ns == 0);
        }
        assert(!server.validate_client_process(
            L"C:\\NSTU\\missing\\nstu-agent.exe", &session_id,
            &thread_error));
        std::array<std::byte, 1> command{};
        assert(server.read(command, &thread_error) == 1);
        assert(command[0] == std::byte{0x01});
        const std::array<std::byte, 1> response{std::byte{0x02}};
        assert(server.write(response, &thread_error) == 1);
    });

    nstu::client::NamedPipe client;
    assert(!client.validate_server_process(L"nstu-service.exe", false, &error));
    assert(client.connect_client(pipe_name, 2000, &error));
    wchar_t executable[32768]{};
    assert(GetModuleFileNameW(nullptr, executable, 32768) != 0);
    assert(client.validate_server_process(executable, false, &error));
    assert(!client.validate_server_process(L"", false, &error));
    assert(!client.validate_server_process(L"C:\\NSTU\\missing\\nstu-service.exe",
                                           false, &error));
    DWORD server_session = 0;
    assert(ProcessIdToSessionId(GetCurrentProcessId(), &server_session));
    const bool session_zero_server = client.validate_server_process(executable, true, &error);
    assert(session_zero_server == (server_session == 0));
    if (server_session != 0) {
        assert(error == "pipe server is not running in Session 0");
    }
    const std::array<std::byte, 1> command{std::byte{0x01}};
    assert(client.write(command, &error) == 1);
    std::array<std::byte, 1> response{};
    assert(client.read(response, &error) == 1);
    assert(response[0] == std::byte{0x02});
    server_thread.join();

    const nstu::client::AgentStatus status{
        .locked = true,
        .streaming = true,
        .snapshotting = true,
        .viewing_broadcast = true,
        .frames_per_second = 10,
        .snapshot_interval_seconds = 7,
        .session_id = 7,
    };
    const nstu::client::AgentMessage status_message{
        nstu::client::AgentMessageType::status_report,
        nstu::client::encode_agent_status(status)};
    const auto status_wire =
        nstu::client::encode_agent_message(status_message);
    const auto decoded_message =
        nstu::client::decode_agent_message(status_wire);
    assert(decoded_message.has_value());
    const auto decoded_status =
        nstu::client::decode_agent_status(decoded_message->payload);
    assert(decoded_status.has_value());
    assert(decoded_status->locked);
    assert(decoded_status->streaming);
    assert(decoded_status->snapshotting);
    assert(decoded_status->viewing_broadcast);
    assert(decoded_status->frames_per_second == 10);
    assert(decoded_status->snapshot_interval_seconds == 7);
    assert(decoded_status->session_id == 7);
    const nstu::client::AgentMessage managed_message{
        nstu::client::AgentMessageType::managed_state,
        nstu::control::encode_freeze_state(true)};
    const auto managed_wire =
        nstu::client::encode_agent_message(managed_message);
    const auto decoded_managed =
        nstu::client::decode_agent_message(managed_wire);
    assert(decoded_managed.has_value());
    assert(decoded_managed->type ==
           nstu::client::AgentMessageType::managed_state);
    assert(nstu::control::decode_freeze_state(
               decoded_managed->payload) == true);

    // New IPC message types must be accepted by both ends of the agent-service
    // pipe. A stale upper bound here silently drops the message before it ever
    // reaches the service.
    const std::array<std::byte, 4> chat_payload{
        std::byte{'c'}, std::byte{'h'}, std::byte{'a'}, std::byte{'t'}};
    const auto chat_wire = nstu::client::encode_agent_message(
        {nstu::client::AgentMessageType::chat_submit,
         {chat_payload.begin(), chat_payload.end()}});
    assert(!chat_wire.empty());
    const auto decoded_chat = nstu::client::decode_agent_message(chat_wire);
    assert(decoded_chat.has_value());
    assert(decoded_chat->type == nstu::client::AgentMessageType::chat_submit);
    assert(decoded_chat->payload ==
           std::vector<std::byte>(chat_payload.begin(), chat_payload.end()));

    // A full-size chat frame preserves trailing Vietnamese and surrogate-pair text.
    for (const std::string& text : {
             std::string(4093, 'a') + "\xe1\xbb\x87",
             std::string(4092, 'a') + "\xf0\x9f\x98\x80"}) {
        const auto* bytes = reinterpret_cast<const std::byte*>(text.data());
        const auto wire = nstu::client::encode_agent_message(
            {nstu::client::AgentMessageType::chat_submit,
             std::vector<std::byte>(bytes, bytes + text.size())});
        assert(!wire.empty());
        const auto decoded = nstu::client::decode_agent_message(wire);
        assert(decoded.has_value());
        assert(decoded->type == nstu::client::AgentMessageType::chat_submit);
        assert(decoded->payload.size() == 4096);
        assert(std::memcmp(decoded->payload.data(), text.data(), text.size()) == 0);
    }

    const auto erase_wire = nstu::client::encode_agent_message(
        {nstu::client::AgentMessageType::overlay_erase, {std::byte{1}}});
    assert(!erase_wire.empty());
    const auto decoded_erase = nstu::client::decode_agent_message(erase_wire);
    assert(decoded_erase.has_value());
    assert(decoded_erase->type == nstu::client::AgentMessageType::overlay_erase);

    // server_online is the newest IPC type (service -> agent teacher-connection
    // state, 1-byte payload). Guard the valid_type() upper bound: if it is not
    // raised to include server_online, encode/decode silently drop it and the
    // agent never learns a teacher connected -- the same stale-bound bug that
    // previously swallowed chat_submit and overlay_erase.
    for (const std::byte flag : {std::byte{1}, std::byte{0}}) {
        const auto online_wire = nstu::client::encode_agent_message(
            {nstu::client::AgentMessageType::server_online, {flag}});
        assert(!online_wire.empty());
        const auto decoded_online =
            nstu::client::decode_agent_message(online_wire);
        assert(decoded_online.has_value());
        assert(decoded_online->type ==
               nstu::client::AgentMessageType::server_online);
        assert(decoded_online->payload == std::vector<std::byte>{flag});
    }

    // exam_ready / exam_begin are the synchronized-start barrier IPC types
    // (agent <-> service). Same stale-bound guard as server_online: if
    // valid_type() is not raised to include them, the start handshake is
    // silently dropped and no cohort ever begins together.
    for (const auto barrier_type :
         {nstu::client::AgentMessageType::exam_ready,
          nstu::client::AgentMessageType::exam_begin}) {
        const auto barrier_wire = nstu::client::encode_agent_message(
            {barrier_type, {std::byte{7}, std::byte{8}}});
        assert(!barrier_wire.empty());
        const auto barrier_decoded =
            nstu::client::decode_agent_message(barrier_wire);
        assert(barrier_decoded.has_value());
        assert(barrier_decoded->type == barrier_type);
    }

    // exam_alive is the liveness signal (agent -> service) for network lockdown.
    {
        const auto alive_wire = nstu::client::encode_agent_message(
            {nstu::client::AgentMessageType::exam_alive, {}});
        assert(!alive_wire.empty());
        const auto alive_decoded =
            nstu::client::decode_agent_message(alive_wire);
        assert(alive_decoded.has_value());
        assert(alive_decoded->type == nstu::client::AgentMessageType::exam_alive);
        assert(alive_decoded->payload.empty());
    }

    // Telemetry IPC message types (service <-> agent).
    // Type 36 (exam_telemetry_enable) and Type 37 (exam_telemetry_samples).
    for (const auto telemetry_type :
         {nstu::client::AgentMessageType::exam_telemetry_enable,
          nstu::client::AgentMessageType::exam_telemetry_samples}) {
        const std::vector<std::byte> payload{std::byte{0xde}, std::byte{0xad}, std::byte{0xbe}, std::byte{0xef}};
        const auto telem_wire = nstu::client::encode_agent_message({telemetry_type, payload});
        assert(!telem_wire.empty());
        const auto telem_decoded = nstu::client::decode_agent_message(telem_wire);
        assert(telem_decoded.has_value());
        assert(telem_decoded->type == telemetry_type);
        assert(telem_decoded->payload == payload);
    }

    // Bound checks: 37 is accepted, 38 and above must be rejected, 0 must be rejected.
    {
        const auto valid_wire = nstu::client::encode_agent_message(
            {nstu::client::AgentMessageType::exam_telemetry_samples, {}});
        assert(!valid_wire.empty());
        assert(nstu::client::decode_agent_message(valid_wire).has_value());

        // Type 42 (just above bound 41) must be rejected
        auto wire38 = valid_wire;
        wire38[6] = std::byte{42};
        wire38[7] = std::byte{0};
        assert(!nstu::client::decode_agent_message(wire38).has_value());

        // Type 0 (below bound) must be rejected
        auto wire0 = valid_wire;
        wire0[6] = std::byte{0};
        wire0[7] = std::byte{0};
        assert(!nstu::client::decode_agent_message(wire0).has_value());
    }

    auto corrupt = status_wire;
    corrupt[0] ^= std::byte{1};
    assert(!nstu::client::decode_agent_message(corrupt).has_value());

    const nstu::wire::RemoteInputPacket remote_input{
        .input_type = static_cast<std::uint8_t>(nstu::wire::RemoteInputType::mouse),
        .flags = static_cast<std::uint8_t>(nstu::wire::RemoteInputFlags::mouse_absolute),
        .x = 640,
        .y = 360,
        .virtual_key = 0,
        .reserved = 0,
        .mouse_data = 0,
    };
    const auto remote_payload = nstu::client::encode_remote_input(remote_input);
    assert(remote_payload.size() == sizeof(remote_input));
    const auto decoded_remote =
        nstu::client::decode_remote_input(remote_payload);
    assert(decoded_remote.has_value());
    assert(std::memcmp(&*decoded_remote, &remote_input,
                       sizeof(remote_input)) == 0);
    const auto remote_message = nstu::client::encode_agent_message(
        {nstu::client::AgentMessageType::remote_input, remote_payload});
    assert(nstu::client::decode_agent_message(remote_message).has_value());

    // Pairing IPC. The selection list and the six digits come off the network
    // and go straight onto a screen, so the decoder is the place that has to
    // refuse anything that is not what it claims to be.
    const std::vector<nstu::client::AgentPairingChoice> choices{
        {.server_name = "Lab A", .address = "192.168.1.10", .port = 47001},
        {.server_name = "Lab B", .address = "192.168.1.11", .port = 47002},
    };
    const auto choices_payload =
        nstu::client::encode_agent_pairing_choices(choices);
    assert(!choices_payload.empty());
    const auto decoded_choices =
        nstu::client::decode_agent_pairing_choices(choices_payload);
    assert(decoded_choices.has_value());
    assert(decoded_choices->size() == 2);
    assert((*decoded_choices)[1].server_name == "Lab B");
    assert((*decoded_choices)[1].address == "192.168.1.11");
    assert((*decoded_choices)[1].port == 47002);
    // Nothing useful can be said about an empty list, a port of zero, or a
    // name carrying control characters, so none of them encode at all.
    assert(nstu::client::encode_agent_pairing_choices({}).empty());
    const std::vector<nstu::client::AgentPairingChoice> portless{
        {.server_name = "Lab A", .address = "10.0.0.1", .port = 0}};
    assert(nstu::client::encode_agent_pairing_choices(portless).empty());
    const std::vector<nstu::client::AgentPairingChoice> escaped{
        {.server_name = "Lab[2J", .address = "10.0.0.1", .port = 47001}};
    assert(nstu::client::encode_agent_pairing_choices(escaped).empty());
    auto truncated_choices = choices_payload;
    truncated_choices.pop_back();
    assert(!nstu::client::decode_agent_pairing_choices(truncated_choices)
                .has_value());
    auto trailing_choices = choices_payload;
    trailing_choices.push_back(std::byte{0});
    assert(!nstu::client::decode_agent_pairing_choices(trailing_choices)
                .has_value());

    const auto selection = nstu::client::encode_agent_pairing_selection(1);
    assert(!selection.empty());
    assert(nstu::client::decode_agent_pairing_selection(selection) == 1);
    assert(nstu::client::encode_agent_pairing_selection(
               static_cast<std::uint16_t>(
                   nstu::client::kMaximumPairingChoices))
               .empty());
    const std::array<std::byte, 2> out_of_range{std::byte{9}, std::byte{0}};
    assert(!nstu::client::decode_agent_pairing_selection(out_of_range)
                .has_value());

    const nstu::client::AgentPairingCode code{.code = "048213",
                                              .server_name = "Lab A"};
    const auto code_payload = nstu::client::encode_agent_pairing_code(code);
    assert(!code_payload.empty());
    const auto decoded_code =
        nstu::client::decode_agent_pairing_code(code_payload);
    assert(decoded_code.has_value());
    // The leading zero has to survive: it is the difference between a code a
    // teacher can match and one they cannot.
    assert(decoded_code->code == "048213");
    assert(decoded_code->server_name == "Lab A");
    assert(nstu::client::encode_agent_pairing_code(
               {.code = "4821", .server_name = "Lab A"})
               .empty());
    assert(nstu::client::encode_agent_pairing_code(
               {.code = "04821x", .server_name = "Lab A"})
               .empty());

    const nstu::client::AgentPairingStatus pairing_status{
        .outcome = 1, .detail = "the teacher did not approve this computer"};
    const auto pairing_status_payload =
        nstu::client::encode_agent_pairing_status(pairing_status);
    assert(!pairing_status_payload.empty());
    const auto decoded_pairing_status =
        nstu::client::decode_agent_pairing_status(pairing_status_payload);
    assert(decoded_pairing_status.has_value());
    assert(decoded_pairing_status->outcome == 1);
    assert(decoded_pairing_status->detail == pairing_status.detail);

    nstu::client::ClientRuntimeConfig runtime;
    runtime.server_address = "127.0.0.1";
    runtime.server_port = 47001;
    runtime.client_id.fill(std::byte{0x22});
    runtime.key_id = 9;
    runtime.pre_shared_key.resize(nstu::security::kMinimumProtocolKeyBytes,
                                  std::byte{0x44});
    wchar_t temporary_directory[MAX_PATH]{};
    assert(GetTempPathW(MAX_PATH, temporary_directory) != 0);
    const auto config_path = std::filesystem::path(temporary_directory) /
        (L"nstu-client-config-test-" +
         std::to_wstring(GetCurrentProcessId()) + L".bin");
    const std::array<std::byte, 4> entropy{
        std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    assert(nstu::client::save_client_runtime_config(
        runtime, config_path.wstring(), entropy, &error));
    nstu::client::ClientRuntimeConfig loaded;
    assert(nstu::client::load_client_runtime_config(
        loaded, config_path.wstring(), entropy, &error));
    assert(loaded.server_address == runtime.server_address);
    assert(loaded.client_id == runtime.client_id);
    assert(loaded.pre_shared_key == runtime.pre_shared_key);
    nstu::client::clear_client_runtime_config(runtime);
    nstu::client::clear_client_runtime_config(loaded);
    assert(DeleteFileW(config_path.c_str()));

    {
        // Student Help Request IPC and queue test
        using nstu::client::AgentMessage;
        using nstu::client::AgentMessageType;
        nstu::client::AgentServiceQueue queue(10);

        nstu::control::HelpRequestMessage req{
            .active = true,
            .timestamp_unix_ms = 1730592500000ULL,
            .message = "Exam question 4 clarification",
        };
        const auto req_payload = nstu::control::encode_help_request(req);
        assert(!req_payload.empty());
        queue.push({AgentMessageType::help_request, req_payload});

        nstu::control::HelpAckMessage ack{
            .resolved = true,
            .timestamp_unix_ms = 1730592505000ULL,
        };
        const auto ack_payload = nstu::control::encode_help_ack(ack);
        assert(!ack_payload.empty());
        queue.push({AgentMessageType::help_ack, ack_payload});

        auto pending = queue.take_pending();
        assert(pending.size() == 2);
        assert(pending[0].type == AgentMessageType::help_request);
        const auto decoded_req = nstu::control::decode_help_request(pending[0].payload);
        assert(decoded_req.has_value());
        assert(decoded_req->active == true);
        assert(decoded_req->timestamp_unix_ms == req.timestamp_unix_ms);
        assert(decoded_req->message == req.message);

        assert(pending[1].type == AgentMessageType::help_ack);
        const auto decoded_ack = nstu::control::decode_help_ack(pending[1].payload);
        assert(decoded_ack.has_value());
        assert(decoded_ack->resolved == true);
        assert(decoded_ack->timestamp_unix_ms == ack.timestamp_unix_ms);
    }

    {
        // Launch URL IPC encode/decode and queue test
        using nstu::client::AgentMessage;
        using nstu::client::AgentMessageType;
        nstu::client::AgentServiceQueue queue(10);

        nstu::control::LaunchUrlMessage launch{
            .url = "https://lms.nstu.edu.vn/courses/cs101?view=syllabus",
        };
        const auto payload = nstu::control::encode_launch_url(launch);
        assert(!payload.empty());

        // Test encode_agent_message and decode_agent_message round-trip
        const AgentMessage original_msg{
            .type = AgentMessageType::launch_url,
            .payload = payload,
        };
        const auto wire = nstu::client::encode_agent_message(original_msg);
        assert(!wire.empty());

        const auto decoded_wire = nstu::client::decode_agent_message(wire);
        assert(decoded_wire.has_value());
        assert(decoded_wire->type == AgentMessageType::launch_url);
        assert(decoded_wire->payload == payload);

        // Test queue delivery
        queue.push(*decoded_wire);
        auto pending = queue.take_pending();
        assert(pending.size() == 1);
        assert(pending[0].type == AgentMessageType::launch_url);

        const auto decoded_launch = nstu::control::decode_launch_url(pending[0].payload);
        assert(decoded_launch.has_value());
        assert(decoded_launch->url == launch.url);
    }

    {
        // Host broadcast mode IPC encode/decode and queue test
        using nstu::client::AgentMessage;
        using nstu::client::AgentMessageType;
        nstu::client::AgentServiceQueue queue(10);

        nstu::control::BroadcastModeMessage mode_msg{
            .mode = nstu::control::DemonstrationMode::follow_along,
            .lock_input = true,
        };
        const auto payload = nstu::control::encode_broadcast_mode(mode_msg);
        assert(!payload.empty());
        assert(payload.size() == 4);

        // Test encode_agent_message and decode_agent_message round-trip
        const AgentMessage original_msg{
            .type = AgentMessageType::host_broadcast_mode,
            .payload = payload,
        };
        const auto wire = nstu::client::encode_agent_message(original_msg);
        assert(!wire.empty());

        const auto decoded_wire = nstu::client::decode_agent_message(wire);
        assert(decoded_wire.has_value());
        assert(decoded_wire->type == AgentMessageType::host_broadcast_mode);
        assert(decoded_wire->payload == payload);

        // Test queue delivery
        queue.push(*decoded_wire);
        auto pending = queue.take_pending();
        assert(pending.size() == 1);
        assert(pending[0].type == AgentMessageType::host_broadcast_mode);

        const auto decoded_mode = nstu::control::decode_broadcast_mode(pending[0].payload);
        assert(decoded_mode.has_value());
        assert(decoded_mode->mode == nstu::control::DemonstrationMode::follow_along);
        assert(decoded_mode->lock_input);
    }

    {
        // T01 classroom lock close-admission, hide-resistance, and private-queue
        // handoff regression over NamedPipe + real HWND using shipped dispatcher
        using nstu::client::AgentMessage;
        using nstu::client::AgentMessageType;

        struct LockTestState {
            std::atomic_bool locked{false};
            std::atomic_bool exam_engaged{false};
            nstu::client::LockOverlayQueue queue;
            unsigned restore_order_calls = 0;
            unsigned enforce_exam_calls = 0;
        };

        constexpr UINT kTestAgentCommandMsg = WM_APP + 2;
        auto test_wnd_proc = [](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) -> LRESULT {
            if (msg == WM_NCCREATE) {
                const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                                  reinterpret_cast<LONG_PTR>(create->lpCreateParams));
                return DefWindowProcW(hwnd, msg, wparam, lparam);
            }
            auto* state = reinterpret_cast<LockTestState*>(
                GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (state == nullptr) {
                return DefWindowProcW(hwnd, msg, wparam, lparam);
            }
            const auto dispatch = nstu::client::dispatch_lock_overlay_message(
                hwnd, msg, wparam, lparam, kTestAgentCommandMsg, state->locked,
                state->queue, state->exam_engaged.load());
            if (dispatch.enforce_exam_foreground) {
                ++state->enforce_exam_calls;
            }
            if (dispatch.restore_order) {
                ++state->restore_order_calls;
                if (state->locked.load() && !state->exam_engaged.load() &&
                    IsWindowVisible(hwnd) != FALSE) {
                    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                                     SWP_NOOWNERZORDER);
                }
            }
            if (dispatch.handled) {
                return dispatch.lresult;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        };

        const HINSTANCE instance = GetModuleHandleW(nullptr);
        const std::wstring class_name =
            L"NstuLockWindowTest_" + std::to_wstring(GetCurrentProcessId());
        WNDCLASSW wc{};
        wc.hInstance = instance;
        wc.lpfnWndProc = +test_wnd_proc;
        wc.lpszClassName = class_name.c_str();
        const ATOM atom = RegisterClassW(&wc);
        assert(atom != 0);

        LockTestState state;
        HWND lock_hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW, class_name.c_str(), L"NSTU Lock",
            WS_POPUP, -10000, -10000, 800, 600, nullptr, nullptr, instance, &state);
        assert(lock_hwnd != nullptr);

        struct WindowCleanup {
            HWND hwnd;
            std::wstring cls;
            HINSTANCE inst;
            ~WindowCleanup() {
                if (hwnd != nullptr) {
                    DestroyWindow(hwnd);
                }
                if (!cls.empty()) {
                    UnregisterClassW(cls.c_str(), inst);
                }
            }
        } cleanup{lock_hwnd, class_name, instance};

        const std::wstring lock_pipe_name =
            L"\\\\.\\pipe\\nstu-lock-test-" + std::to_wstring(GetCurrentProcessId());
        nstu::client::NamedPipe lock_server;
        std::string lock_err;
        assert(lock_server.create_server(lock_pipe_name, &lock_err));

        std::thread lock_server_thread([&lock_server] {
            std::string thread_err;
            assert(lock_server.wait_for_client(&thread_err));
            assert(nstu::client::send_agent_message(
                lock_server, {AgentMessageType::lock, {}}, &thread_err));
            assert(nstu::client::send_agent_message(
                lock_server, {AgentMessageType::unlock, {}}, &thread_err));
        });

        nstu::client::NamedPipe lock_client;
        assert(lock_client.connect_client(lock_pipe_name, 2000, &lock_err));

        const auto lock_cmd = nstu::client::receive_agent_message(lock_client, &lock_err);
        assert(lock_cmd.has_value() && lock_cmd->type == AgentMessageType::lock);
        state.queue.enqueue(lock_cmd->type);
        SendMessageW(lock_hwnd, kTestAgentCommandMsg,
                     static_cast<WPARAM>(lock_cmd->type), 0);

        assert(state.locked.load());
        assert(IsWindowVisible(lock_hwnd) != FALSE);
        assert(IsWindowEnabled(lock_hwnd) != FALSE);
        assert((GetWindowLongPtrW(lock_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
        RECT rect{};
        assert(GetWindowRect(lock_hwnd, &rect) != FALSE);
        assert((rect.right - rect.left) == 800 && (rect.bottom - rect.top) == 600);
        assert(SendMessageW(lock_hwnd, WM_NCHITTEST, 0,
                            MAKELPARAM(rect.left + 100, rect.top + 100)) == HTCLIENT);

        // Unqueued external WM_APP+2 unlock must be rejected without clearing lock.
        SendMessageW(lock_hwnd, kTestAgentCommandMsg,
                     static_cast<WPARAM>(AgentMessageType::unlock), 0);
        assert(state.locked.load());
        assert(IsWindowVisible(lock_hwnd) != FALSE);

        // Close and hide attempts while locked must never hide the lock overlay.
        SendMessageW(lock_hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
        assert(state.locked.load());
        assert(IsWindowVisible(lock_hwnd) != FALSE);

        SendMessageW(lock_hwnd, WM_CLOSE, 0, 0);
        assert(state.locked.load());
        assert(IsWindowVisible(lock_hwnd) != FALSE);

        ShowWindow(lock_hwnd, SW_HIDE);
        assert(state.locked.load());
        assert(IsWindowVisible(lock_hwnd) != FALSE);

        SetWindowPos(lock_hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_HIDEWINDOW);
        assert(state.locked.load());
        assert(IsWindowVisible(lock_hwnd) != FALSE);

        const unsigned before_restore = state.restore_order_calls;
        SetWindowPos(lock_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                         SWP_HIDEWINDOW | SWP_NOSENDCHANGING);
        assert(state.locked.load());
        assert(state.restore_order_calls > before_restore);
        assert(IsWindowVisible(lock_hwnd) != FALSE);
        assert((GetWindowLongPtrW(lock_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);

        SendMessageW(lock_hwnd, WM_SYSKEYDOWN, VK_F4, static_cast<LPARAM>(1) << 29);
        MSG msg{};
        while (PeekMessageW(&msg, lock_hwnd, 0, 0, PM_REMOVE) != FALSE) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        assert(state.locked.load());
        assert(IsWindowVisible(lock_hwnd) != FALSE);

        // In-process queued unlock from pipe delivery hides the overlay.
        const auto unlock_cmd = nstu::client::receive_agent_message(lock_client, &lock_err);
        assert(unlock_cmd.has_value() && unlock_cmd->type == AgentMessageType::unlock);
        state.queue.enqueue(unlock_cmd->type);
        SendMessageW(lock_hwnd, kTestAgentCommandMsg,
                     static_cast<WPARAM>(unlock_cmd->type), 0);
        lock_server_thread.join();

        assert(!state.locked.load());
        assert(IsWindowVisible(lock_hwnd) == FALSE);

        // Unlocked close behavior remains unchanged (WM_CLOSE and SC_CLOSE hide).
        ShowWindow(lock_hwnd, SW_SHOWNOACTIVATE);
        assert(IsWindowVisible(lock_hwnd) != FALSE);
        SendMessageW(lock_hwnd, WM_CLOSE, 0, 0);
        assert(IsWindowVisible(lock_hwnd) == FALSE);

        ShowWindow(lock_hwnd, SW_SHOWNOACTIVATE);
        assert(IsWindowVisible(lock_hwnd) != FALSE);
        SendMessageW(lock_hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
        assert(IsWindowVisible(lock_hwnd) == FALSE);

        // While exam_engaged is true, close, hide, and queued unlock cannot hide
        // or linger in the queue once the exam ends.
        state.exam_engaged = true;
        ShowWindow(lock_hwnd, SW_SHOWNOACTIVATE);
        SendMessageW(lock_hwnd, WM_CLOSE, 0, 0);
        SendMessageW(lock_hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
        ShowWindow(lock_hwnd, SW_HIDE);
        assert(IsWindowVisible(lock_hwnd) != FALSE);
        state.queue.enqueue(AgentMessageType::unlock);
        SendMessageW(lock_hwnd, kTestAgentCommandMsg,
                     static_cast<WPARAM>(AgentMessageType::unlock), 0);
        assert(state.enforce_exam_calls == 1);
        assert(IsWindowVisible(lock_hwnd) != FALSE);
        assert(!state.queue.pop().has_value());
    }

    {
        // Pairing status preserves Vietnamese and valid four-byte UTF-8.
        for (const auto* detail : {
                 "Kh\xc3\xb4ng th\xe1\xbb\x83 gh\xc3\xa9p n\xe1\xbb\x91i "
                 "v\xe1\xbb\x9bi m\xc3\xa1y gi\xc3\xa1o vi\xc3\xaan",
                 "\xf0\x90\x80\x80\xf4\x8f\xbf\xbf"}) {
            const nstu::client::AgentPairingStatus utf8_pairing_status{.outcome = 1, .detail = detail};
            const auto payload = nstu::client::encode_agent_pairing_status(utf8_pairing_status);
            assert(!payload.empty());
            const auto decoded = nstu::client::decode_agent_pairing_status(payload);
            assert(decoded.has_value());
            assert(decoded->outcome == utf8_pairing_status.outcome);
            assert(decoded->detail == utf8_pairing_status.detail);
        }
    }
    {
        // Reject controls and malformed UTF-8 in outgoing and incoming details.
        for (const std::string detail : {"bad\nline", "bad\x7f", "\xff\xfe", "\xc0\xaf",
                 "\xe0\x80\xaf", "\xed\xa0\x80", "\xf0\x80\x80\xaf",
                 "\xf4\x90\x80\x80", "\xe1\x80", "\xe1x\x80", "\x80"}) {
            assert(nstu::client::encode_agent_pairing_status(
                {.outcome = 1, .detail = detail}).empty());
            auto payload = nstu::client::encode_agent_pairing_status(
                {.outcome = 1, .detail = std::string(detail.size(), 'x')});
            assert(!payload.empty());
            std::memcpy(payload.data() + payload.size() - detail.size(),
                        detail.data(), detail.size());
            assert(!nstu::client::decode_agent_pairing_status(payload).has_value());
        }
    }

    return 0;
}
