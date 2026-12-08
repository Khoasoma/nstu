#include "nstu/client_freeze.hpp"
#include "nstu/service_policies.hpp"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <bcrypt.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>
#include <utility>

namespace nstu::client {
namespace {

void set_error(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

HKEY hive_of(const FreezeLocation& location) noexcept {
    return location.per_user ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
}

// The service and the installer are both 64-bit, but a 32-bit build reading
// the same value has to land on it rather than in the WOW6432Node mirror,
// where a freeze would silently stop applying.
constexpr REGSAM kRegistryView = KEY_WOW64_64KEY;

struct CloseHandleDeleter {
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};
using OwnedHandle = std::unique_ptr<void, CloseHandleDeleter>;

struct LocalFreeDeleter {
    void operator()(void* pointer) const noexcept { LocalFree(pointer); }
};
using OwnedLocal = std::unique_ptr<void, LocalFreeDeleter>;

OwnedHandle own_handle(HANDLE handle) {
    return OwnedHandle(handle == INVALID_HANDLE_VALUE ? nullptr : handle);
}

bool policy_error(std::string* error, const char* message) {
    set_error(error, message);
    return false;
}

OwnedLocal handout_descriptor(bool directory, std::string* error, bool student_read = true) {
    auto token = own_handle(nullptr);
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
        set_error(error, "cannot query handout owner token");
        return {};
    }
    token.reset(raw_token);
    DWORD bytes = 0;
    (void)GetTokenInformation(token.get(), TokenUser, nullptr, 0, &bytes);
    if (bytes == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        set_error(error, "cannot size handout owner token");
        return {};
    }
    std::vector<std::byte> buffer(bytes);
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), bytes, &bytes)) {
        set_error(error, "cannot read handout owner token");
        return {};
    }
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    const wchar_t* inherit = directory ? L"OICI" : L"";
    const std::wstring full = std::wstring(L"(A;") + inherit + L";FA;;;";
    std::wstring sddl = L"D:P" + full + L"SY)" + full + L"BA)";
    if (student_read) sddl += L"(A;" + std::wstring(inherit) + L";0x1200a9;;;IU)";
    if (!IsWellKnownSid(user->User.Sid, WinLocalSystemSid) &&
        !IsWellKnownSid(user->User.Sid, WinBuiltinAdministratorsSid)) {
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(user->User.Sid, &sid)) {
            set_error(error, "cannot format handout owner SID");
            return {};
        }
        const OwnedLocal sid_owner(sid);
        sddl += full + sid + L")";
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
        set_error(error, "cannot build protected handout DACL");
        return {};
    }
    return OwnedLocal(descriptor);
}

OwnedHandle open_handout_directory(const std::filesystem::path& path,
                                  DWORD access, std::string* error) {
    auto handle = own_handle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | access,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!handle ||
        !GetFileInformationByHandle(handle.get(), &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        set_error(error, "handout directory is inaccessible or a reparse point: " +
            path.string() + " (Win32 " + std::to_string(GetLastError()) + ")");
        return {};
    }
    return handle;
}

bool retain_directory_chain(const std::filesystem::path& directory,
    std::vector<OwnedHandle>& custody, std::string* error,
    const std::filesystem::path& protect_from = {}) {
    const auto target = directory.lexically_normal();
    if (!target.is_absolute()) return policy_error(error, "custody path must be absolute");
    auto current = target.root_path();
    auto root = open_handout_directory(current, READ_CONTROL, error);
    if (!root) return false;
    custody.push_back(std::move(root));
    const auto descriptor = protect_from.empty() ? OwnedLocal{} : handout_descriptor(true, error, false);
    if (!protect_from.empty() && !descriptor) return false;
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    bool protect = false;
    for (const auto& component : target.relative_path()) {
        current /= component;
        protect = protect || current == protect_from.lexically_normal();
        if (protect && !CreateDirectoryW(current.c_str(), &attributes) &&
            GetLastError() != ERROR_ALREADY_EXISTS) {
            return policy_error(error, "cannot create protected staging directory");
        }
        auto handle = open_handout_directory(current,
            READ_CONTROL | (protect ? static_cast<DWORD>(WRITE_DAC) : 0u), error);
        if (!handle) return false;
        custody.push_back(std::move(handle));
        if (protect && (!has_trusted_directory_owner(current, error) ||
            !SetKernelObjectSecurity(custody.back().get(),
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor.get()))) {
            return policy_error(error, "cannot secure staging directory");
        }
    }
    return true;
}

bool prepare_handout_directory(const std::filesystem::path& public_base,
    std::filesystem::path& received, std::vector<OwnedHandle>& custody,
    std::string* error) {
    if (!retain_directory_chain(public_base, custody, error)) return false;
    if (!has_trusted_directory_owner(public_base, error)) return false;
    const auto documents = public_base / L"Documents";
    if (!CreateDirectoryW(documents.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        return policy_error(error, "cannot create public Documents directory");
    }
    auto documents_handle = open_handout_directory(documents, READ_CONTROL, error);
    if (!documents_handle) return false;
    if (!has_trusted_directory_owner(documents, error)) return false;
    custody.push_back(std::move(documents_handle));
    received = documents / L"NSTU_Received";
    const auto descriptor = handout_descriptor(true, error);
    if (!descriptor) return false;
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    if (!CreateDirectoryW(received.c_str(), &attributes) && GetLastError() != ERROR_ALREADY_EXISTS) {
        return policy_error(error, "cannot create protected handout directory");
    }
    auto directory = open_handout_directory(received, WRITE_DAC | READ_CONTROL, error);
    if (!directory || has_reparse_point_in_chain(public_base, received, error) ||
        !has_trusted_directory_owner(received, error)) return false;
    if (!SetKernelObjectSecurity(directory.get(),
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor.get())) {
        return policy_error(error, "cannot protect handout directory DACL");
    }
    custody.push_back(std::move(directory));
    return true;
}

} // namespace

bool machine_frozen(const FreezeLocation& location) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(hive_of(location), location.subkey.c_str(), 0,
                      KEY_QUERY_VALUE | kRegistryView, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD frozen = 0;
    DWORD bytes = sizeof(frozen);
    DWORD type = 0;
    const LONG read =
        RegQueryValueExW(key, location.value.c_str(), nullptr, &type,
                         reinterpret_cast<BYTE*>(&frozen), &bytes);
    RegCloseKey(key);
    return read == ERROR_SUCCESS && type == REG_DWORD &&
           bytes == sizeof(frozen) && frozen != 0;
}

bool set_machine_frozen(bool frozen, const FreezeLocation& location,
                        std::string* error) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(hive_of(location), location.subkey.c_str(), 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE | kRegistryView,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) {
        set_error(error,
                  "managed mode could not be opened for writing; run this "
                  "as an administrator");
        return false;
    }
    const DWORD value = frozen ? 1u : 0u;
    const LONG written =
        RegSetValueExW(key, location.value.c_str(), 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    if (written != ERROR_SUCCESS) {
        set_error(error, "managed mode could not be written");
        return false;
    }
    return true;
}

bool thaw_locally(std::string* error) {
    if (!set_machine_frozen(false, {}, error)) {
        return false;
    }
    // From here on the machine is thawed whatever happens: the flag on disk is
    // the only source of truth, and a service that is stopped, or that this
    // process cannot reach, reads it again at its next start. Telling a
    // running service now only saves the operator a restart, so a failure to
    // do so is not a failure to thaw.
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        return true;
    }
    SC_HANDLE service = OpenServiceW(manager, kManagedServiceName,
                                     SERVICE_USER_DEFINED_CONTROL);
    if (service != nullptr) {
        SERVICE_STATUS status{};
        (void)ControlService(service, static_cast<DWORD>(kFreezeReloadControl),
                             &status);
        CloseServiceHandle(service);
    }
    CloseServiceHandle(manager);
    return true;
}

bool emergency_stop_exam_locally(std::string* error) {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        return policy_error(error, "cannot connect to service control manager");
    }
    SC_HANDLE service = OpenServiceW(manager, kManagedServiceName,
        SERVICE_USER_DEFINED_CONTROL | SERVICE_QUERY_STATUS);
    const DWORD open_error = service == nullptr ? GetLastError() : ERROR_SUCCESS;
    CloseServiceHandle(manager);
    if (service == nullptr) {
        return policy_error(error, open_error == ERROR_ACCESS_DENIED
            ? "emergency exam stop requires an administrator"
            : "cannot open nstu-service for emergency exam stop");
    }
    SERVICE_STATUS status{};
    const bool signaled = ControlService(service,
        static_cast<DWORD>(kEmergencyStopExamControl), &status) != FALSE;
    const DWORD control_error = signaled ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(service);
    if (!signaled) {
        return policy_error(error, control_error == ERROR_SERVICE_NOT_ACTIVE
            ? "nstu-service is not running"
            : (control_error == ERROR_ACCESS_DENIED
                ? "emergency exam stop requires an administrator"
                : "could not signal emergency exam stop"));
    }
    return true;
}

bool has_reparse_point_in_chain(const std::filesystem::path& base_anchor,
    const std::filesystem::path& target_dir, std::string* error) {
    const auto base = base_anchor.lexically_normal();
    const auto target = target_dir.lexically_normal();
    const auto relative = target.lexically_relative(base);
    if (!base.is_absolute() || !target.is_absolute() || relative.empty()) {
        set_error(error, "directory must be inside an absolute custody anchor");
        return true;
    }
    for (const auto& component : relative) {
        if (component == L"..") {
            set_error(error, "directory escapes custody anchor");
            return true;
        }
    }
    auto current = base;
    const auto unsafe = [&](bool required) {
        const DWORD attrs = GetFileAttributesW(current.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES && !required) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return false;
        }
        auto handle = own_handle(CreateFileW(current.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (attrs == INVALID_FILE_ATTRIBUTES ||
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || !handle ||
            !GetFileInformationByHandle(handle.get(), &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            set_error(error, "directory chain is inaccessible or contains a reparse point");
            return true;
        }
        return false;
    };
    if (unsafe(true)) return true;
    for (const auto& component : relative) {
        if (component == L".") continue;
        current /= component;
        if (unsafe(false)) return true;
    }
    return false;
}

bool ensure_protected_handout_directory(const std::filesystem::path& public_base,
    std::filesystem::path& out_received_dir, std::string* error) {
    std::vector<OwnedHandle> custody;
    return prepare_handout_directory(public_base, out_received_dir, custody, error);
}

bool has_trusted_directory_owner(const std::filesystem::path& directory, std::string* error) {
    auto handle = open_handout_directory(directory, READ_CONTROL, error);
    if (!handle) return false;
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetSecurityInfo(handle.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
            &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) {
        return policy_error(error, "cannot inspect directory owner");
    }
    const OwnedLocal security_owner(descriptor);
    if (owner == nullptr) return policy_error(error, "directory owner is missing");
    if (IsWellKnownSid(owner, WinLocalSystemSid) ||
        IsWellKnownSid(owner, WinBuiltinAdministratorsSid)) return true;
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
        return policy_error(error, "cannot query directory custodian");
    }
    const OwnedHandle token(raw_token);
    DWORD bytes = 0;
    (void)GetTokenInformation(token.get(), TokenUser, nullptr, 0, &bytes);
    if (bytes == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return policy_error(error, "cannot size directory custodian token");
    }
    std::vector<std::byte> buffer(bytes);
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), bytes, &bytes)) {
        return policy_error(error, "cannot read directory custodian token");
    }
    if (!EqualSid(owner, reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid)) {
        return policy_error(error, "directory has an untrusted owner");
    }
    return true;
}

namespace {

bool delete_held_file(HANDLE handle) noexcept {
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(handle, FileDispositionInfo,
        &disposition, sizeof(disposition)) != FALSE;
}

struct DiscardFile {
    void operator()(void* handle) const noexcept {
        (void)delete_held_file(handle);
        CloseHandle(handle);
    }
};
using PendingFile = std::unique_ptr<void, DiscardFile>;

bool single_regular_file(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileInformationByHandle(handle, &info) && info.nNumberOfLinks == 1 &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0;
}

OwnedHandle open_staged_source(const std::filesystem::path& path, std::string* error) {
    auto source = own_handle(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE,
        0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!source || !single_regular_file(source.get())) {
        set_error(error, "staged file is inaccessible, a reparse point, a directory, or multi-link");
        return {};
    }
    return source;
}

bool rewind_file(HANDLE source) {
    LARGE_INTEGER zero{};
    return SetFilePointerEx(source, zero, nullptr, FILE_BEGIN) != FALSE;
}

bool write_all(HANDLE handle, std::span<const std::byte> bytes) {
    while (!bytes.empty()) {
        const DWORD chunk = static_cast<DWORD>((std::min)(bytes.size(), std::size_t{64 * 1024}));
        DWORD written = 0;
        if (!WriteFile(handle, bytes.data(), chunk, &written, nullptr) || written == 0) return false;
        bytes = bytes.subspan(written);
    }
    return true;
}

bool inspect_destination(const std::filesystem::path& path, bool& read_only, std::string* error) {
    auto existing = own_handle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!existing) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return true;
        return policy_error(error, "cannot inspect handout destination");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(existing.get(), &info)) return policy_error(error, "cannot inspect handout destination");
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return policy_error(error, "destination file is a reparse point");
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return policy_error(error, "destination file is a directory");
    if (info.nNumberOfLinks != 1) return policy_error(error, "destination file is multi-link");
    read_only = (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    return true;
}

bool publish_held_handout(HANDLE source, std::uint64_t verified_size,
    const std::filesystem::path& public_base, std::string_view filename,
    std::filesystem::path* published_path, std::string* error) {
    if (published_path != nullptr) published_path->clear();
    if (!nstu::file_dist::is_safe_filename(filename)) return policy_error(error, "unsafe handout filename");
    std::vector<OwnedHandle> custody;
    std::filesystem::path received;
    if (!prepare_handout_directory(public_base.lexically_normal(), received, custody, error)) return false;
    const auto path = nstu::file_dist::compute_staging_path(received, filename);
    if (!path) return policy_error(error, "unsafe handout destination");
    bool read_only = false;
    if (!inspect_destination(*path, read_only, error)) return false;
    LARGE_INTEGER size{};
    if (!single_regular_file(source) || !GetFileSizeEx(source, &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) != verified_size || !rewind_file(source)) {
        return policy_error(error, "staged handout size changed or cannot rewind");
    }
    const auto descriptor = handout_descriptor(false, error);
    if (!descriptor) return false;
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    PendingFile temporary;
    static std::atomic<std::uint64_t> sequence{0};
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const auto sibling = received / (L".nstu_publish-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(sequence.fetch_add(1)) + L".tmp");
        auto handle = own_handle(CreateFileW(sibling.c_str(), GENERIC_READ | GENERIC_WRITE |
            DELETE | WRITE_DAC, 0, &attributes, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (handle) { temporary.reset(handle.release()); break; }
        if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    if (!temporary) return policy_error(error, "cannot create temporary handout");
    std::array<std::byte, 64 * 1024> buffer{};
    std::uint64_t copied = 0;
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(source, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
            return policy_error(error, "cannot read staged handout");
        }
        if (read == 0) break;
        if (copied > verified_size || read > verified_size - copied ||
            !write_all(temporary.get(), std::span<const std::byte>(buffer.data(), read))) {
            return policy_error(error, "cannot copy staged handout");
        }
        copied += read;
    }
    if (copied != verified_size || !FlushFileBuffers(temporary.get()) ||
        !SetKernelObjectSecurity(temporary.get(),
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor.get())) {
        return policy_error(error, "cannot flush or protect temporary handout");
    }
    const auto name = path->wstring();
    const auto name_bytes = name.size() * sizeof(wchar_t);
    const auto rename_bytes = sizeof(FILE_RENAME_INFO) + name_bytes;
    if (rename_bytes > (std::numeric_limits<DWORD>::max)()) return policy_error(error, "handout path too long");
    std::vector<std::byte> storage(rename_bytes);
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists = TRUE;
    rename->FileNameLength = static_cast<DWORD>(name_bytes);
    std::memcpy(rename->FileName, name.data(), name_bytes);
    FILE_INFO_BY_HANDLE_CLASS info_class = FileRenameInfo;
    if (read_only) {
        // Preserve legacy read-only replacement without changing the old file before commit.
        constexpr DWORD flags = 0x00000001u | 0x00000040u; // REPLACE_IF_EXISTS | IGNORE_READONLY_ATTRIBUTE
        std::memcpy(storage.data(), &flags, sizeof(flags));
        // FileRenameInfoEx is ABI value 22, hidden by older SDK target macros.
        info_class = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
    }
    if (!SetFileInformationByHandle(temporary.get(), info_class, rename, static_cast<DWORD>(rename_bytes))) {
        return policy_error(error, "cannot atomically replace handout");
    }
    const OwnedHandle published(temporary.release());
    if (published_path != nullptr) *published_path = *path;
    return true;
}

} // namespace

struct StagedHandoutSession::State {
    std::vector<OwnedHandle> custody;
    PendingFile source;
    std::uint64_t verified_size = 0;
    bool verified = false;
};

StagedHandoutSession::StagedHandoutSession() = default;
StagedHandoutSession::~StagedHandoutSession() = default;
StagedHandoutSession::StagedHandoutSession(StagedHandoutSession&&) noexcept = default;
StagedHandoutSession& StagedHandoutSession::operator=(StagedHandoutSession&&) noexcept = default;
void StagedHandoutSession::abort() noexcept { state_.reset(); }

bool StagedHandoutSession::begin(const std::filesystem::path& data_root,
    std::string_view filename, std::string* error) {
    abort();
    if (data_root.empty() || !data_root.is_absolute() || data_root.lexically_normal() == data_root.root_path() ||
        !nstu::file_dist::is_safe_filename(filename)) return policy_error(error, "unsafe staging root or filename");
    auto state = std::make_unique<State>();
    auto root = data_root.lexically_normal();
    if (root.filename().empty()) root = root.parent_path();
    const auto directory = root / L"staging" / L"received";
    if (!retain_directory_chain(directory, state->custody, error, root)) return false;
    const auto target = nstu::file_dist::compute_staging_path(directory, filename);
    if (!target) return policy_error(error, "unsafe staging filename");
    auto part = *target;
    part += L".nstu_part";
    auto stale = own_handle(CreateFileW(part.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (stale) {
        if (!single_regular_file(stale.get())) return policy_error(error, "unsafe pre-existing staged part");
        if (!delete_held_file(stale.get())) return policy_error(error, "cannot remove stale staged part");
        stale.reset();
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        return policy_error(error, "cannot inspect pre-existing staged part");
    }
    const auto descriptor = handout_descriptor(false, error, false);
    if (!descriptor) return false;
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    auto source = own_handle(CreateFileW(part.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0,
        &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!source) return policy_error(error, "cannot create exclusive staged part");
    state->source.reset(source.release());
    state_ = std::move(state);
    return true;
}

bool StagedHandoutSession::write_chunk(std::span<const std::byte> bytes, std::string* error) {
    if (!state_ || state_->verified) return policy_error(error, "staging session is absent or already verified");
    if (!write_all(state_->source.get(), bytes)) {
        abort();
        return policy_error(error, "cannot write staged handout");
    }
    return true;
}

bool StagedHandoutSession::verify_sha256(const security::Sha256Digest& expected,
    std::uint64_t expected_size, std::string* error) {
    const auto fail = [&](const char* message) { abort(); return policy_error(error, message); };
    if (!state_) return fail("no staging session");
    const HANDLE source = state_->source.get();
    LARGE_INTEGER size{};
    if (!FlushFileBuffers(source) || !GetFileSizeEx(source, &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) != expected_size || !rewind_file(source)) {
        return fail("cannot flush/rewind staged file or staged size mismatch");
    }
    struct HashHandles {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        ~HashHandles() {
            if (hash != nullptr) BCryptDestroyHash(hash);
            if (algorithm != nullptr) BCryptCloseAlgorithmProvider(algorithm, 0);
        }
    } handles;
    if (BCryptOpenAlgorithmProvider(&handles.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptCreateHash(handles.algorithm, &handles.hash, nullptr, 0, nullptr, 0, 0) < 0) {
        return fail("cannot initialize staged SHA-256");
    }
    std::array<UCHAR, 64 * 1024> buffer{};
    std::uint64_t hashed = 0;
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(source, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
            return fail("cannot read staged SHA-256 input");
        }
        if (read == 0) break;
        if (BCryptHashData(handles.hash, buffer.data(), read, 0) < 0) return fail("cannot hash staged bytes");
        hashed += read;
    }
    security::Sha256Digest actual{};
    if (hashed != expected_size || BCryptFinishHash(handles.hash, reinterpret_cast<UCHAR*>(actual.data()),
            static_cast<ULONG>(actual.size()), 0) < 0 || !security::constant_time_equal(actual, expected)) {
        return fail("staged SHA-256 mismatch");
    }
    state_->verified_size = expected_size;
    state_->verified = true;
    return true;
}

bool StagedHandoutSession::publish(const std::filesystem::path& public_base,
    std::string_view filename, std::filesystem::path* published_path, std::string* error) {
    if (published_path != nullptr) published_path->clear();
    if (!state_ || !state_->verified) return policy_error(error, "staging session has not verified SHA-256");
    const bool published = publish_held_handout(state_->source.get(), state_->verified_size,
        public_base, filename, published_path, error);
    if (published && !delete_held_file(state_->source.get())) {
        set_error(error, "handout published; staged cleanup failed");
    }
    abort();
    return published;
}

bool publish_staged_handout_file(const std::filesystem::path& staged_part_path,
    const std::filesystem::path& public_base, std::string_view safe_filename,
    std::filesystem::path* published_path, std::string* error) {
    if (published_path != nullptr) published_path->clear();
    std::vector<OwnedHandle> custody;
    const auto part = staged_part_path.lexically_normal();
    if (!retain_directory_chain(part.parent_path(), custody, error)) return false;
    auto handle = open_staged_source(part, error);
    if (!handle) return false;
    const PendingFile source(handle.release());
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(source.get(), &size) || size.QuadPart < 0) return policy_error(error, "cannot size staged file");
    return publish_held_handout(source.get(), static_cast<std::uint64_t>(size.QuadPart),
        public_base, safe_filename, published_path, error);
}

} // namespace nstu::client
