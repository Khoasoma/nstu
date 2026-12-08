#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>

namespace nstu::server_app {

[[nodiscard]] inline std::string hresult_text(long result) {
    std::ostringstream stream;
    stream << "0x" << std::uppercase << std::hex
           << static_cast<unsigned long>(static_cast<std::uint32_t>(result));
    return stream.str();
}

[[nodiscard]] constexpr bool is_device_loss_hresult_code(std::uint32_t code) noexcept {
    return code == 0x887A0005u || code == 0x887A0007u ||
           code == 0x887A0006u || code == 0x887A0020u;
}

[[nodiscard]] constexpr const char* graphics_vendor_name(std::uint32_t vendor_id) noexcept {
    switch (vendor_id) {
    case 0x10DE: return "NVIDIA";
    case 0x1002: return "AMD";
    case 0x8086: return "Intel";
    case 0x1414: return "Microsoft";
    default: return "Unknown";
    }
}

[[nodiscard]] inline std::string client_count_bucket(std::size_t count) {
    if (count == 0) return "0";
    if (count <= 10) return "1-10";
    if (count <= 25) return "11-25";
    if (count <= 50) return "26-50";
    return "51+";
}

[[nodiscard]] inline std::string report_value_or_unknown(const std::string& value) {
    return value.empty() ? "Unknown" : value;
}

// Six digits compared out loud across a room are easier to read in two groups.
[[nodiscard]] inline std::string format_grouped_sas_code(std::string_view code) {
    return code.size() == 6
        ? std::string(code.substr(0, 3)) + " " + std::string(code.substr(3))
        : std::string(code);
}

inline void copy_bounded_cstr(char* dest, std::size_t dest_size, std::string_view src) noexcept {
    if (dest == nullptr || dest_size == 0) return;
    const std::size_t count = std::min(dest_size - 1, src.size());
    if (count != 0) std::memcpy(dest, src.data(), count);
    dest[count] = '\0';
}

} // namespace nstu::server_app

#ifdef NSTU_ENABLE_SERVER_DIAGNOSTICS_HOST

#include "nstu/telemetry.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <windows.h>
#include <wrl/client.h>

#include <deque>
#include <filesystem>
#include <fstream>
#include <vector>

namespace nstu::server_app {

struct DiagnosticEvent {
    std::string timestamp;
    std::string severity;
    std::string source;
    std::string message;
};

struct GraphicsReport {
    std::vector<std::string> adapters;
    std::string selected_adapter;
    std::string selected_vendor;
    std::string feature_level;
    std::string device_mode;
    std::string desktop_duplication;
    std::string h264_encoders;
};

inline constexpr wchar_t kServerSettingsKey[] = L"Software\\NSTU\\Server";
inline constexpr wchar_t kTelemetryEnabledValue[] = L"TelemetryEnabled";
inline constexpr wchar_t kTelemetryPromptValue[] = L"TelemetryPromptOnError";
class RegistryKey final {
public:
    RegistryKey() = default;
    ~RegistryKey() {
        if (key_ != nullptr) {
            RegCloseKey(key_);
        }
    }
    RegistryKey(const RegistryKey&) = delete;
    RegistryKey& operator=(const RegistryKey&) = delete;

    HKEY* put() noexcept { return &key_; }
    HKEY get() const noexcept { return key_; }

private:
    HKEY key_ = nullptr;
};

inline bool read_server_setting(const wchar_t* name, bool fallback) noexcept {
    DWORD value = 0;
    DWORD bytes = sizeof(value);
    const auto status = RegGetValueW(
        HKEY_CURRENT_USER, kServerSettingsKey, name, RRF_RT_REG_DWORD,
        nullptr, &value, &bytes);
    return status == ERROR_SUCCESS ? value != 0 : fallback;
}

inline nstu::telemetry::ConsentPolicy load_telemetry_policy() noexcept {
    nstu::telemetry::ConsentPolicy policy;
    policy.collect_in_background =
        read_server_setting(kTelemetryEnabledValue, false);
    policy.prompt_on_error = policy.collect_in_background &&
        read_server_setting(kTelemetryPromptValue, false);
    return policy;
}

inline bool save_telemetry_policy(
    const nstu::telemetry::ConsentPolicy& policy) noexcept {
    const DWORD previous_prompt =
        read_server_setting(kTelemetryPromptValue, false) ? 1u : 0u;
    RegistryKey key;
    DWORD disposition = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kServerSettingsKey, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr,
                        key.put(), &disposition) != ERROR_SUCCESS) {
        return false;
    }
    (void)disposition;
    const DWORD enabled = policy.collect_in_background ? 1u : 0u;
    const DWORD prompt = policy.collect_in_background && policy.prompt_on_error
        ? 1u : 0u;
    if (RegSetValueExW(key.get(), kTelemetryPromptValue, 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&prompt),
                       sizeof(prompt)) != ERROR_SUCCESS) {
        return false;
    }
    if (RegSetValueExW(key.get(), kTelemetryEnabledValue, 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&enabled),
                       sizeof(enabled)) == ERROR_SUCCESS) {
        return true;
    }
    (void)RegSetValueExW(key.get(), kTelemetryPromptValue, 0, REG_DWORD,
                         reinterpret_cast<const BYTE*>(&previous_prompt),
                         sizeof(previous_prompt));
    return false;
}

inline nstu::telemetry::Severity telemetry_severity(
    std::string_view severity) noexcept {
    if (severity == "error") {
        return nstu::telemetry::Severity::error;
    }
    if (severity == "warning") {
        return nstu::telemetry::Severity::warning;
    }
    return nstu::telemetry::Severity::information;
}

[[nodiscard]] inline bool is_device_loss_hresult(HRESULT result) noexcept {
    return is_device_loss_hresult_code(static_cast<std::uint32_t>(result));
}

inline std::wstring diagnostics_text(const std::deque<DiagnosticEvent>& diagnostics) {
    std::wstring text = L"NSTU graphics initialization failed.\n\n";
    for (const auto& event : diagnostics) {
        const int length = MultiByteToWideChar(
            CP_UTF8, 0, event.message.c_str(), -1, nullptr, 0);
        std::wstring message;
        if (length > 1) {
            message.resize(static_cast<std::size_t>(length));
            MultiByteToWideChar(CP_UTF8, 0, event.message.c_str(), -1,
                                message.data(), length);
            message.resize(static_cast<std::size_t>(length - 1));
        }
        text += L"[" + std::wstring(event.severity.begin(),
                                     event.severity.end()) + L"] " +
                std::wstring(event.source.begin(), event.source.end()) +
                L": " + message + L"\n";
    }
    return text;
}

inline std::string wide_to_utf8(const wchar_t* text) {
    if (text == nullptr || *text == L'\0') return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0,
                                           nullptr, nullptr);
    if (length <= 1) return {};
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), length,
                        nullptr, nullptr);
    result.resize(static_cast<std::size_t>(length - 1));
    return result;
}

inline void refresh_graphics_report(
    GraphicsReport& report, const Microsoft::WRL::ComPtr<ID3D11Device>& device,
    void (*record_diagnostic)(const char*, const char*, const std::string&)) {
    report = {};
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(result)) {
        record_diagnostic("error", "DXGI", "CreateDXGIFactory1 failed " +
            hresult_text(result));
        return;
    }
    for (UINT index = 0;; ++index) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        result = factory->EnumAdapters1(index, &adapter);
        if (result == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(result)) {
            record_diagnostic("warning", "DXGI", "EnumAdapters1 failed " +
                hresult_text(result));
            break;
        }
        DXGI_ADAPTER_DESC1 description{};
        if (FAILED(adapter->GetDesc1(&description))) continue;
        std::ostringstream line;
        line << wide_to_utf8(description.Description) << " | "
             << graphics_vendor_name(description.VendorId) << " | "
             << (description.DedicatedVideoMemory / (1024u * 1024u))
             << " MB VRAM";
        if ((description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            line << " | software";
        }
        report.adapters.push_back(line.str());
    }
    if (!report.adapters.empty()) {
        record_diagnostic("info", "DXGI", "Enumerated " +
            std::to_string(report.adapters.size()) + " adapter(s)");
    }

    if (device) {
        D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
        std::ostringstream feature;
        switch (level) {
        case D3D_FEATURE_LEVEL_11_1: feature << "11.1"; break;
        case D3D_FEATURE_LEVEL_11_0: feature << "11.0"; break;
        case D3D_FEATURE_LEVEL_10_1: feature << "10.1"; break;
        case D3D_FEATURE_LEVEL_10_0: feature << "10.0"; break;
        default: feature << "unknown"; break;
        }
        report.feature_level = feature.str();
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
        if (SUCCEEDED(device.As(&dxgi_device))) {
            Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(dxgi_device->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC description{};
                if (SUCCEEDED(adapter->GetDesc(&description))) {
                    report.selected_adapter =
                        wide_to_utf8(description.Description);
                    report.selected_vendor =
                        graphics_vendor_name(description.VendorId);
                    report.device_mode =
                        report.device_mode.empty()
                            ? "Hardware" : report.device_mode;
                }
                Microsoft::WRL::ComPtr<IDXGIOutput> output;
                if (SUCCEEDED(adapter->EnumOutputs(0, &output))) {
                    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
                    if (SUCCEEDED(output.As(&output1))) {
                        Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication;
                        const HRESULT duplicate_result =
                            output1->DuplicateOutput(device.Get(), &duplication);
                        report.desktop_duplication =
                            SUCCEEDED(duplicate_result) ? "Available"
                                                        : "Unavailable (" +
                            hresult_text(duplicate_result) + ")";
                    }
                }
            }
        }
    }
    HRESULT mf_result = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    UINT32 encoder_count = 0;
    if (SUCCEEDED(mf_result)) {
        IMFActivate** activates = nullptr;
        MFT_REGISTER_TYPE_INFO output_type{MFMediaType_Video,
                                           MFVideoFormat_H264};
        const HRESULT enum_result = MFTEnumEx(
            MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE,
            nullptr, &output_type, &activates, &encoder_count);
        if (FAILED(enum_result)) encoder_count = 0;
        if (activates != nullptr) {
            for (UINT32 i = 0; i < encoder_count; ++i) activates[i]->Release();
            CoTaskMemFree(activates);
        }
        MFShutdown();
    }
    report.h264_encoders = std::to_string(encoder_count);
}

inline nstu::telemetry::PublicReport make_telemetry_report(
    const GraphicsReport& graphics, const std::deque<nstu::telemetry::Event>& events,
    int snapshot_interval_seconds, std::size_t client_count,
    std::string_view version, std::string_view build_channel) {
    nstu::telemetry::PublicReport report;
    report.application = "NSTU Server";
    report.version = version;
    report.build_channel = build_channel;
    report.fields = {
        {"Graphics device mode", report_value_or_unknown(graphics.device_mode)},
        {"Graphics adapter", report_value_or_unknown(graphics.selected_adapter)},
        {"Graphics vendor", report_value_or_unknown(graphics.selected_vendor)},
        {"D3D feature level", report_value_or_unknown(graphics.feature_level)},
        {"Desktop Duplication",
         report_value_or_unknown(graphics.desktop_duplication)},
        {"Hardware H.264 encoders",
         report_value_or_unknown(graphics.h264_encoders)},
        {"Snapshot interval",
         std::to_string(snapshot_interval_seconds) + " seconds"},
        {"Known client count", client_count_bucket(client_count)},
    };
    report.events = events;
    return report;
}

// The computer name is the only label a teacher reliably recognises in a
// selection menu. The beacon sanitizes it again before it reaches the wire.
inline std::string local_server_name() {
    char name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD length = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameA(name, &length) && length > 0) {
        return std::string(name, length);
    }
    return "NSTU";
}

// The room name is a persisted display hint, not a secret, so it lives in a
// small plaintext file under the data root rather than the protected keyring. A
// missing or unreadable file means "no room configured" and the beacon falls
// back to the computer name. Only the first line is the label; trailing CR (a
// CRLF file) and surrounding spaces are trimmed so a hand-edited file still
// round-trips. The control plane sanitizes the value to the discovery bound
// before it reaches the wire, so a corrupt file can only mangle the label,
// never the pairing that the six-digit code secures.
inline std::string load_room_name(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return {};
    }
    std::string line;
    std::getline(file, line);
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = line.find_last_not_of(" \t");
    return line.substr(first, last - first + 1);
}

} // namespace nstu::server_app

#endif // NSTU_ENABLE_SERVER_DIAGNOSTICS_HOST
