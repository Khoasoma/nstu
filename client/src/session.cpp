#include "nstu/session.hpp"

#include <windows.h>
#include <sddl.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace nstu::client {
namespace {

void set_error(std::string* error, const char* message) {
    if (error != nullptr) {
        *error = message;
    }
}

std::vector<DWORD> interactive_session_candidates() {
    std::vector<DWORD> candidates;
    const DWORD console_session = WTSGetActiveConsoleSessionId();
    if (console_session != 0xffffffffu) {
        candidates.push_back(console_session);
    }

    PWTS_SESSION_INFOW sessions = nullptr;
    DWORD count = 0;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions,
                               &count)) {
        return candidates;
    }
    const auto append_state = [&](WTS_CONNECTSTATE_CLASS state) {
        for (DWORD index = 0; index < count; ++index) {
            if (sessions[index].State != state ||
                std::ranges::find(candidates, sessions[index].SessionId) !=
                    candidates.end()) {
                continue;
            }
            candidates.push_back(sessions[index].SessionId);
        }
    };
    append_state(WTSActive);
    append_state(WTSConnected);
    WTSFreeMemory(sessions);
    return candidates;
}

} // namespace

bool launch_agent_in_active_session(const std::wstring& agent_path,
                                     std::string* error,
                                     PipeProcessIncarnation* launched_incarnation) {
    if (launched_incarnation != nullptr) {
        *launched_incarnation = {};
    }
    HANDLE user_token = nullptr;
    for (const DWORD session_id : interactive_session_candidates()) {
        if (WTSQueryUserToken(session_id, &user_token)) {
            break;
        }
    }
    if (user_token == nullptr) {
        set_error(error, "no active interactive user token");
        return false;
    }
    void* environment = nullptr;
    CreateEnvironmentBlock(&environment, user_token, FALSE);
    std::wstring command = L"\"" + agent_path + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.lpDesktop = const_cast<wchar_t*>(L"winsta0\\default");
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessAsUserW(
        user_token, agent_path.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_UNICODE_ENVIRONMENT, environment, nullptr, &startup, &process);
    if (environment != nullptr) {
        DestroyEnvironmentBlock(environment);
    }
    CloseHandle(user_token);
    if (!created) {
        set_error(error, "CreateProcessAsUserW failed");
        return false;
    }
    FILETIME creation{}, exit_time{}, kernel_time{}, user_time{};
    const bool queried = GetProcessTimes(process.hProcess, &creation, &exit_time,
                                        &kernel_time, &user_time) != FALSE;
    if (queried && launched_incarnation != nullptr) {
        launched_incarnation->pid = process.dwProcessId;
        launched_incarnation->creation_time_100ns =
            (static_cast<std::uint64_t>(creation.dwHighDateTime) << 32u) |
            creation.dwLowDateTime;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (!queried) {
        set_error(error, "GetProcessTimes for launched agent failed");
    }
    return queried;
}

bool allow_limited_process_query_on_current_process(std::string* error) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        set_error(error, "OpenProcessToken failed");
        return false;
    }
    const auto close_token = [](void* handle) noexcept { CloseHandle(handle); };
    const std::unique_ptr<void, decltype(close_token)> token_owner(token, close_token);
    DWORD token_bytes = 0;
    if (GetTokenInformation(token, TokenUser, nullptr, 0, &token_bytes) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        set_error(error, "GetTokenInformation size query failed");
        return false;
    }
    std::vector<std::byte> token_buffer(token_bytes);
    if (!GetTokenInformation(token, TokenUser, token_buffer.data(),
                             token_bytes, &token_bytes)) {
        set_error(error, "GetTokenInformation failed");
        return false;
    }
    const auto* token_user = reinterpret_cast<const TOKEN_USER*>(token_buffer.data());
    LPWSTR sid_string = nullptr;
    if (!ConvertSidToStringSidW(token_user->User.Sid, &sid_string)) {
        set_error(error, "ConvertSidToStringSidW failed");
        return false;
    }
    const auto free_sid = [](wchar_t* sid) noexcept { LocalFree(sid); };
    const std::unique_ptr<wchar_t, decltype(free_sid)> sid_owner(sid_string, free_sid);
    const bool owner_is_system = IsWellKnownSid(token_user->User.Sid, WinLocalSystemSid) != FALSE;
    const bool owner_is_admin = IsWellKnownSid(token_user->User.Sid, WinBuiltinAdministratorsSid) != FALSE;
    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x1000;;;AU)";
    if (!owner_is_system && !owner_is_admin) {
        sddl += L"(A;;GA;;;";
        sddl += sid_string;
        sddl += L")";
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(),
            SDDL_REVISION_1, &descriptor, nullptr)) {
        set_error(error, "process SDDL conversion failed");
        return false;
    }
    const bool applied = SetKernelObjectSecurity(
        GetCurrentProcess(), DACL_SECURITY_INFORMATION, descriptor) != FALSE;
    LocalFree(descriptor);
    if (!applied) {
        set_error(error, "process DACL update failed");
    }
    return applied;
}

AgentIncarnationRegistry::AgentIncarnationRegistry(
    std::uint64_t service_start_time_100ns) noexcept
    : service_start_time_100ns_(service_start_time_100ns) {}

void AgentIncarnationRegistry::record_launched(
    PipeProcessIncarnation incarnation) noexcept {
    if (incarnation.pid == 0 || incarnation.creation_time_100ns == 0) {
        return;
    }
    launched_[next_] = incarnation;
    next_ = (next_ + 1) % launched_.size();
}

bool AgentIncarnationRegistry::is_authorized(
    PipeProcessIncarnation candidate) const noexcept {
    if (candidate.pid == 0 || candidate.creation_time_100ns == 0) {
        return false;
    }
    const auto matches = [candidate](PipeProcessIncarnation known) {
        return candidate.pid == known.pid &&
               candidate.creation_time_100ns == known.creation_time_100ns;
    };
    // Duplicate launches must not evict admitted sessions' reconnect identities.
    if (std::ranges::any_of(admitted_, matches)) {
        return true;
    }
    if (std::ranges::any_of(launched_, matches)) {
        admitted_[next_admitted_] = candidate;
        next_admitted_ = (next_admitted_ + 1) % admitted_.size();
        launched_admitted_ = true;
        return true;
    }
    if (launched_admitted_ ||
        candidate.creation_time_100ns > service_start_time_100ns_) {
        return false;
    }
    if (survivor_.pid == 0) {
        survivor_ = candidate;
        admitted_[next_admitted_] = candidate;
        next_admitted_ = (next_admitted_ + 1) % admitted_.size();
    }
    return matches(survivor_);
}

bool harden_service_dacl(const std::wstring& service_name, std::string* error) {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        set_error(error, "OpenSCManagerW failed");
        return false;
    }
    SC_HANDLE service = OpenServiceW(manager, service_name.c_str(), WRITE_DAC);
    if (service == nullptr) {
        CloseServiceHandle(manager);
        set_error(error, "OpenServiceW failed");
        return false;
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    constexpr wchar_t sddl[] =
        L"D:P(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;SY)"
        L"(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)"
        L"(A;;LCLORC;;;AU)";
    const bool converted = ConvertStringSecurityDescriptorToSecurityDescriptorW(
        sddl, SDDL_REVISION_1, &descriptor, nullptr) != FALSE;
    const bool applied = converted &&
        SetServiceObjectSecurity(service, DACL_SECURITY_INFORMATION,
                                 descriptor) != FALSE;
    if (descriptor != nullptr) {
        LocalFree(descriptor);
    }
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (!applied) {
        set_error(error, "service DACL update failed");
    }
    return applied;
}

} // namespace nstu::client
