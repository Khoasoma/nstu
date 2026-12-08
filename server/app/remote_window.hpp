#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace nstu::server_app {

struct RemoteImageRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

[[nodiscard]] constexpr RemoteImageRect compute_remote_letterbox_rect(
    float client_w, float client_h, std::uint32_t tex_w, std::uint32_t tex_h) noexcept {
    RemoteImageRect rect{0.0f, 0.0f, client_w, client_h};
    if (tex_w > 0 && tex_h > 0) {
        const float texture_aspect = static_cast<float>(tex_w) / static_cast<float>(tex_h);
        const float client_aspect = client_w / client_h;
        if (client_aspect > texture_aspect) {
            rect.w = client_h * texture_aspect;
            rect.x = (client_w - rect.w) * 0.5f;
        } else {
            rect.h = client_w / texture_aspect;
            rect.y = (client_h - rect.h) * 0.5f;
        }
    }
    return rect;
}

[[nodiscard]] constexpr bool should_use_point_upscale_filter(
    const RemoteImageRect& rect, std::uint32_t tex_w, std::uint32_t tex_h) noexcept {
    return tex_w > 0 && tex_h > 0 &&
        (rect.w > static_cast<float>(tex_w) || rect.h > static_cast<float>(tex_h));
}

struct MappedRemoteMousePoint {
    std::int32_t norm_x = 0;
    std::int32_t norm_y = 0;
};

[[nodiscard]] inline std::optional<MappedRemoteMousePoint> map_remote_window_mouse(
    int mouse_x, int mouse_y, const RemoteImageRect& rect,
    bool has_capture, bool is_button_release) noexcept {
    if (rect.w <= 0.0f || rect.h <= 0.0f) {
        return std::nullopt;
    }
    const float x = static_cast<float>(mouse_x);
    const float y = static_cast<float>(mouse_y);
    const bool inside = x >= rect.x && x <= rect.x + rect.w &&
                        y >= rect.y && y <= rect.y + rect.h;
    // Ignore initial clicks and moves in the bars to avoid remote edge clicks.
    if (!inside && !has_capture && !is_button_release) {
        return std::nullopt;
    }
    const float rx = std::clamp((x - rect.x) / rect.w, 0.0f, 1.0f);
    const float ry = std::clamp((y - rect.y) / rect.h, 0.0f, 1.0f);
    return MappedRemoteMousePoint{static_cast<std::int32_t>(rx * 65535.0f),
                                 static_cast<std::int32_t>(ry * 65535.0f)};
}

}  // namespace nstu::server_app

#ifdef NSTU_ENABLE_REMOTE_WINDOW_HOST

#include "nstu/control_plane.hpp"
#include "nstu/remote_input_tracker.hpp"

#include <atomic>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>
#include <windowsx.h>
#include <wrl/client.h>
#include <sstream>
#include <string>

namespace nstu::server_app {

[[nodiscard]] inline bool remote_device_loss_hresult(HRESULT result) noexcept {
    return result == DXGI_ERROR_DEVICE_REMOVED ||
           result == DXGI_ERROR_DEVICE_RESET ||
           result == DXGI_ERROR_DEVICE_HUNG ||
           result == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

inline void apply_suggested_dpi_rect(HWND window, LPARAM lparam) {
    const auto* suggested = reinterpret_cast<const RECT*>(lparam);
    if (suggested == nullptr) {
        return;
    }
    SetWindowPos(window, nullptr, suggested->left, suggested->top,
                 suggested->right - suggested->left,
                 suggested->bottom - suggested->top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

// Created, pumped, rendered and closed on the UI thread; graphics resources
// are borrowed from the main window's device and context.
class RemoteControlWindow {
public:
    using Diagnostic = void (*)(const char*, const char*, const std::string&);

    ~RemoteControlWindow() { reset_graphics_resources(); }

    [[nodiscard]] HWND window() const noexcept { return window_; }
    [[nodiscard]] std::uint64_t target_client_id() const noexcept { return target_client_id_; }
    [[nodiscard]] bool close_pending() const noexcept { return close_pending_.load(); }
    [[nodiscard]] bool device_lost_observed() const noexcept { return device_lost_observed_; }

    void reset_graphics_resources() noexcept {
        if (context_ != nullptr) {
            ID3D11RenderTargetView* null_rtv = nullptr;
            ID3D11ShaderResourceView* null_srv = nullptr;
            ID3D11SamplerState* null_sampler = nullptr;
            context_->OMSetRenderTargets(1, &null_rtv, nullptr);
            context_->PSSetShaderResources(0, 1, &null_srv);
            context_->VSSetShader(nullptr, nullptr, 0);
            context_->PSSetShader(nullptr, nullptr, 0);
            context_->PSSetSamplers(0, 1, &null_sampler);
        }
        render_target_.Reset();
        swap_chain_.Reset();
        vertex_shader_.Reset();
        pixel_shader_.Reset();
        sampler_.Reset();
        sampler_point_.Reset();
        device_ = nullptr;
        context_ = nullptr;
        device_lost_observed_ = false;
    }

    [[nodiscard]] bool bind_graphics_resources(ID3D11Device* device,
                                               ID3D11DeviceContext* context) {
        if (device_ != device) reset_graphics_resources();
        device_ = device;
        context_ = context;
        if (!device_ || !context_ || !ensure_remote_pipeline()) return false;
        if (window_ == nullptr || swap_chain_) return true;
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory> factory;
        if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&dxgi_device))) ||
            FAILED(dxgi_device->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;
        DXGI_SWAP_CHAIN_DESC description{};
        description.BufferCount = 2;
        description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        description.OutputWindow = window_;
        description.SampleDesc.Count = 1;
        description.Windowed = TRUE;
        description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        if (FAILED(factory->CreateSwapChain(device_, &description, &swap_chain_)) ||
            !create_remote_render_target()) {
            render_target_.Reset();
            swap_chain_.Reset();
            return false;
        }
        return true;
    }

    void close(nstu::server::ServerControlPlane& control_plane) {
        flush_remote_input_releases();
        if (target_client_id_ != 0) {
            (void)control_plane.stop_remote_control(target_client_id_, nullptr);
            target_client_id_ = 0;
        }
        reset_graphics_resources();
        if (window_ != nullptr) {
            DestroyWindow(window_);
            window_ = nullptr;
        }
        image_rect_ = {};
        close_pending_.store(false);
    }

    bool open(nstu::server::ServerControlPlane& control_plane,
              std::uint64_t client_id, ID3D11Device* device,
              ID3D11DeviceContext* context, float remote_scale,
              Diagnostic diagnostic) {
        if (control_plane.exam_active(client_id)) {
            return false;
        }
        if (!device || !context || client_id == 0) {
            return false;
        }
        diagnostic_ = diagnostic;
        control_plane_ = &control_plane;
        if (!bind_graphics_resources(device, context)) {
            return false;
        }
        if (window_ == nullptr) {
            if (!class_registered_) {
                WNDCLASSW window_class{};
                window_class.lpfnWndProc = window_proc;
                window_class.hInstance = GetModuleHandleW(nullptr);
                window_class.lpszClassName = L"NstuRemoteWindow";
                window_class.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
                window_class.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
                RegisterClassW(&window_class);
                class_registered_ = true;
            }
            window_ = CreateWindowW(
                L"NstuRemoteWindow", L"NSTU Remote control", WS_OVERLAPPEDWINDOW,
                CW_USEDEFAULT, CW_USEDEFAULT,
                static_cast<int>(1120.0f * remote_scale),
                static_cast<int>(700.0f * remote_scale), nullptr, nullptr,
                GetModuleHandleW(nullptr), this);
            if (window_ == nullptr) {
                return false;
            }
        }
        if (!swap_chain_) {
            if (!bind_graphics_resources(device, context)) {
                DestroyWindow(window_);
                window_ = nullptr;
                return false;
            }
            RECT client{};
            GetClientRect(window_, &client);
            image_rect_ = {0.0f, 0.0f,
                           static_cast<float>(client.right - client.left),
                           static_cast<float>(client.bottom - client.top)};
            ShowWindow(window_, SW_SHOW);
        }
        if (target_client_id_ != 0 && target_client_id_ != client_id) {
            flush_remote_input_releases();
            (void)control_plane.stop_remote_control(target_client_id_, nullptr);
            target_client_id_ = 0;
        }
        std::string error;
        const bool ok = control_plane.start_remote_control(client_id, &error);
        if (ok) {
            target_client_id_ = client_id;
            SetForegroundWindow(window_);
        } else {
            diagnostic_("warning", "RemoteControl",
                        error.empty() ? "Start command failed" : "Start command failed: " + error);
        }
        return ok;
    }

    [[nodiscard]] HRESULT render(ID3D11ShaderResourceView* srv, std::uint32_t tex_w,
                                 std::uint32_t tex_h, bool device_lost) {
        if (!window_ || !swap_chain_ || !render_target_ ||
            !context_ || device_lost) {
            return S_OK;
        }
        RECT client{};
        GetClientRect(window_, &client);
        const float cw = static_cast<float>(client.right - client.left);
        const float ch = static_cast<float>(client.bottom - client.top);
        if (cw < 1.0f || ch < 1.0f) {
            return S_OK;
        }
        image_rect_ = compute_remote_letterbox_rect(cw, ch, tex_w, tex_h);
        const float clear_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context_->OMSetRenderTargets(1, render_target_.GetAddressOf(),
                                     nullptr);
        context_->ClearRenderTargetView(render_target_.Get(), clear_color);
        if (srv != nullptr && ensure_remote_pipeline()) {
            D3D11_VIEWPORT viewport{};
            viewport.TopLeftX = image_rect_.x;
            viewport.TopLeftY = image_rect_.y;
            viewport.Width = image_rect_.w;
            viewport.Height = image_rect_.h;
            viewport.MinDepth = 0.0f;
            viewport.MaxDepth = 1.0f;
            context_->RSSetViewports(1, &viewport);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(
                D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
            context_->PSSetShader(pixel_shader_.Get(), nullptr, 0);
            ID3D11ShaderResourceView* views[1] = {srv};
            context_->PSSetShaderResources(0, 1, views);
            // Enlarged past the source: nearest-filter keeps text crisp instead of
            // blurring it. At or below native, linear avoids downscale aliasing.
            const bool upscaling = should_use_point_upscale_filter(image_rect_, tex_w, tex_h);
            ID3D11SamplerState* sampler =
                (upscaling ? sampler_point_ : sampler_).Get();
            context_->PSSetSamplers(0, 1, &sampler);
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* null_views[1] = {nullptr};
            context_->PSSetShaderResources(0, 1, null_views);
        }
        ID3D11RenderTargetView* null_rtv = nullptr;
        context_->OMSetRenderTargets(1, &null_rtv, nullptr);
        const HRESULT present_hr = swap_chain_->Present(0, 0);
        if (remote_device_loss_hresult(present_hr)) {
            device_lost_observed_ = true;
        }
        return present_hr;
    }

private:
#ifdef NSTU_REMOTE_WINDOW_GRAPHICS_TESTING
    friend struct RemoteControlWindowGraphicsTest;
#endif
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam,
                                        LPARAM lparam) {
        auto* host = reinterpret_cast<RemoteControlWindow*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            host = static_cast<RemoteControlWindow*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(host));
        }
        if (host != nullptr) {
            return host->handle_message(hwnd, message, wparam, lparam);
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    static std::string hresult_text(HRESULT result) {
        std::ostringstream stream;
        stream << "0x" << std::uppercase << std::hex << static_cast<unsigned long>(result);
        return stream.str();
    }

    bool ensure_remote_pipeline() {
        if (vertex_shader_ && pixel_shader_ && sampler_ &&
            sampler_point_) {
            return true;
        }
        if (!device_) {
            return false;
        }
        static const char kVertexShader[] =
            "struct VSOut{float4 pos:SV_POSITION;float2 uv:TEXCOORD0;};"
            "VSOut main(uint id:SV_VertexID){VSOut o;"
            "float2 uv=float2((id<<1)&2,id&2);o.uv=uv;"
            "o.pos=float4(uv*float2(2,-2)+float2(-1,1),0,1);return o;}";
        static const char kPixelShader[] =
            "Texture2D tex:register(t0);SamplerState smp:register(s0);"
            "float4 main(float4 pos:SV_POSITION,float2 uv:TEXCOORD0):SV_TARGET"
            "{return tex.Sample(smp,uv);}";
        Microsoft::WRL::ComPtr<ID3DBlob> vs_blob;
        Microsoft::WRL::ComPtr<ID3DBlob> ps_blob;
        Microsoft::WRL::ComPtr<ID3DBlob> errors;
        HRESULT hr = D3DCompile(kVertexShader, sizeof(kVertexShader) - 1, "remote_vs",
                                nullptr, nullptr, "main", "vs_4_0", 0, 0, &vs_blob,
                                &errors);
        if (FAILED(hr)) {
            diagnostic_("error", "D3D11",
                        "Remote vertex shader compile failed " + hresult_text(hr));
            return false;
        }
        hr = D3DCompile(kPixelShader, sizeof(kPixelShader) - 1, "remote_ps", nullptr,
                        nullptr, "main", "ps_4_0", 0, 0, &ps_blob, &errors);
        if (FAILED(hr)) {
            diagnostic_("error", "D3D11",
                        "Remote pixel shader compile failed " + hresult_text(hr));
            return false;
        }
        if (FAILED(device_->CreateVertexShader(vs_blob->GetBufferPointer(),
                                               vs_blob->GetBufferSize(), nullptr,
                                               &vertex_shader_)) ||
            FAILED(device_->CreatePixelShader(ps_blob->GetBufferPointer(),
                                              ps_blob->GetBufferSize(), nullptr,
                                              &pixel_shader_))) {
            vertex_shader_.Reset();
            pixel_shader_.Reset();
            return false;
        }
        D3D11_SAMPLER_DESC sampler_desc{};
        sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&sampler_desc, &sampler_))) {
            return false;
        }
        sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (FAILED(device_->CreateSamplerState(&sampler_desc,
                                               &sampler_point_))) {
            return false;
        }
        return true;
    }

    bool create_remote_render_target() {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> back_buffer;
        if (!swap_chain_ ||
            FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) {
            return false;
        }
        return SUCCEEDED(device_->CreateRenderTargetView(
            back_buffer.Get(), nullptr, &render_target_));
    }

    void flush_remote_input_releases() {
        if (control_plane_ != nullptr && target_client_id_ != 0) {
            for (const auto& packet : input_tracker_.flush_releases()) {
                std::string ignored;
                (void)control_plane_->send_remote_input(
                    target_client_id_, packet, &ignored);
            }
        }
    }

    LRESULT handle_message(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP: {
            if (control_plane_ != nullptr && target_client_id_ != 0) {
                const int mx = GET_X_LPARAM(lparam);
                const int my = GET_Y_LPARAM(lparam);
                const bool release = message == WM_LBUTTONUP || message == WM_RBUTTONUP;
                const auto mapped = map_remote_window_mouse(
                    mx, my, image_rect_, GetCapture() == hwnd, release);
                if (!mapped) {
                    return 0;
                }
                nstu::wire::RemoteInputPacket packet{};
                packet.input_type =
                    static_cast<std::uint8_t>(nstu::wire::RemoteInputType::mouse);
                packet.flags =
                    static_cast<std::uint8_t>(
                        nstu::wire::RemoteInputFlags::mouse_absolute) |
                    static_cast<std::uint8_t>(
                        nstu::wire::RemoteInputFlags::mouse_normalized);
                packet.x = mapped->norm_x;
                packet.y = mapped->norm_y;
                input_tracker_.record_mouse_move(packet.x, packet.y);
                if (message == WM_LBUTTONDOWN) {
                    packet.flags |= static_cast<std::uint8_t>(
                        nstu::wire::RemoteInputFlags::mouse_left_down);
                    input_tracker_.record_left_down();
                    SetCapture(hwnd);
                } else if (message == WM_LBUTTONUP) {
                    packet.flags |= static_cast<std::uint8_t>(
                        nstu::wire::RemoteInputFlags::mouse_left_up);
                    input_tracker_.record_left_up();
                    if (!input_tracker_.any_mouse_down() &&
                        GetCapture() == hwnd) {
                        ReleaseCapture();
                    }
                } else if (message == WM_RBUTTONDOWN) {
                    packet.flags |= static_cast<std::uint8_t>(
                        nstu::wire::RemoteInputFlags::mouse_right_down);
                    input_tracker_.record_right_down();
                    SetCapture(hwnd);
                } else if (message == WM_RBUTTONUP) {
                    packet.flags |= static_cast<std::uint8_t>(
                        nstu::wire::RemoteInputFlags::mouse_right_up);
                    input_tracker_.record_right_up();
                    if (!input_tracker_.any_mouse_down() &&
                        GetCapture() == hwnd) {
                        ReleaseCapture();
                    }
                }
                std::string ignored;
                (void)control_plane_->send_remote_input(
                    target_client_id_, packet, &ignored);
            }
            return 0;
        }
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP: {
            if (control_plane_ != nullptr && target_client_id_ != 0) {
                nstu::wire::RemoteInputPacket packet{};
                packet.input_type =
                    static_cast<std::uint8_t>(nstu::wire::RemoteInputType::keyboard);
                packet.virtual_key = static_cast<std::uint16_t>(wparam);
                if (message == WM_KEYUP || message == WM_SYSKEYUP) {
                    packet.flags = static_cast<std::uint8_t>(
                        nstu::wire::RemoteInputFlags::key_up);
                    input_tracker_.record_key_up(packet.virtual_key);
                } else {
                    input_tracker_.record_key_down(packet.virtual_key);
                }
                std::string ignored;
                (void)control_plane_->send_remote_input(
                    target_client_id_, packet, &ignored);
            }
            return 0;
        }
        case WM_KILLFOCUS:
        case WM_CAPTURECHANGED:
        case WM_CANCELMODE:
            flush_remote_input_releases();
            if (message != WM_CAPTURECHANGED && GetCapture() == hwnd) {
                ReleaseCapture();
            }
            return 0;
        case WM_DPICHANGED:
            apply_suggested_dpi_rect(hwnd, lparam);
            return 0;
        case WM_SIZE:
            if (swap_chain_ && wparam != SIZE_MINIMIZED) {
                const UINT resize_w = LOWORD(lparam);
                const UINT resize_h = HIWORD(lparam);
                if (resize_w == 0 || resize_h == 0) return 0;
                if (context_ != nullptr) {
                    ID3D11RenderTargetView* null_rtv = nullptr;
                    context_->OMSetRenderTargets(1, &null_rtv, nullptr);
                }
                render_target_.Reset();
                const HRESULT resize_hr = swap_chain_->ResizeBuffers(
                    0, resize_w, resize_h, DXGI_FORMAT_UNKNOWN, 0);
                if (SUCCEEDED(resize_hr)) {
                    if (!create_remote_render_target()) {
                        device_lost_observed_ = true;
                    }
        } else if (remote_device_loss_hresult(resize_hr)) {
                    device_lost_observed_ = true;
        } else {
            device_lost_observed_ = true;
                }
            }
            return 0;
        case WM_CLOSE:
            // Tear-down runs on the main loop (COM release + control-plane stop)
            // rather than inside this synchronous window callback.
            close_pending_.store(true);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    HWND window_ = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain> swap_chain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> render_target_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_point_;
    std::uint64_t target_client_id_ = 0;
    nstu::server::RemoteInputTracker input_tracker_;
    nstu::server::ServerControlPlane* control_plane_ = nullptr;
    RemoteImageRect image_rect_;
    std::atomic_bool close_pending_{false};
    bool class_registered_ = false;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    Diagnostic diagnostic_ = nullptr;
    bool device_lost_observed_ = false;
};

}  // namespace nstu::server_app

#endif  // NSTU_ENABLE_REMOTE_WINDOW_HOST
