#include "../server/app/interim_presentation.hpp"
#include "../server/app/server_diagnostics.hpp"
#ifdef NSTU_REMOTE_WINDOW_GRAPHICS_TESTING
#define NSTU_ENABLE_REMOTE_WINDOW_HOST
#endif
#include "../server/app/remote_window.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <iostream>
#include <windows.h>

#ifdef NSTU_REMOTE_WINDOW_GRAPHICS_TESTING
namespace nstu::server_app {

struct RemoteControlWindowGraphicsTest {
    static void run() {
        using Microsoft::WRL::ComPtr;
        assert(remote_device_loss_hresult(DXGI_ERROR_DEVICE_REMOVED));
        assert(remote_device_loss_hresult(DXGI_ERROR_DEVICE_RESET));
        assert(remote_device_loss_hresult(DXGI_ERROR_DRIVER_INTERNAL_ERROR));
        assert(!remote_device_loss_hresult(DXGI_ERROR_INVALID_CALL));
        assert(!remote_device_loss_hresult(S_OK));
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        assert(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP,
            nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)));
        ComPtr<ID3D11Device> replacement;
        ComPtr<ID3D11DeviceContext> replacement_context;
        assert(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP,
            nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &replacement, nullptr,
            &replacement_context)));
        RemoteControlWindow host;
        host.diagnostic_ = [](const char*, const char*, const std::string&) {};
        host.window_ = CreateWindowW(L"STATIC", L"NSTU graphics regression",
            WS_OVERLAPPEDWINDOW, 0, 0, 400, 300, nullptr, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        assert(host.window_ != nullptr);
        assert(host.bind_graphics_resources(device.Get(), context.Get()));
        assert(host.swap_chain_ && host.render_target_ && host.vertex_shader_ &&
               host.pixel_shader_ && host.sampler_ && host.sampler_point_);
        assert(SUCCEEDED(host.render(nullptr, 0, 0, false)));
        ComPtr<ID3D11RenderTargetView> bound;
        context->OMGetRenderTargets(1, &bound, nullptr);
        assert(!bound);
        for (const auto size : {std::array<UINT, 2>{320, 240}, {640, 480}, {800, 600}}) {
            // Also cover WM_SIZE arriving while another draw still has the RTV bound.
            context->OMSetRenderTargets(1, host.render_target_.GetAddressOf(), nullptr);
            assert(host.handle_message(host.window_, WM_SIZE, SIZE_RESTORED,
                                       MAKELPARAM(size[0], size[1])) == 0);
            assert(host.render_target_);
            ComPtr<ID3D11Texture2D> buffer;
            assert(SUCCEEDED(host.swap_chain_->GetBuffer(0, IID_PPV_ARGS(&buffer))));
            D3D11_TEXTURE2D_DESC description{};
            buffer->GetDesc(&description);
            assert(description.Width == size[0] && description.Height == size[1]);
            assert(SUCCEEDED(host.render(nullptr, 0, 0, false)));
        }
        const auto* original_target = host.render_target_.Get();
        assert(host.handle_message(host.window_, WM_SIZE, SIZE_RESTORED, MAKELPARAM(0, 480)) == 0);
        assert(host.render_target_.Get() == original_target);
        assert(host.handle_message(host.window_, WM_SIZE, SIZE_MINIMIZED, MAKELPARAM(0, 0)) == 0);
        assert(host.render_target_.Get() == original_target);
        context->VSSetShader(host.vertex_shader_.Get(), nullptr, 0);
        context->PSSetShader(host.pixel_shader_.Get(), nullptr, 0);
        context->PSSetSamplers(0, 1, host.sampler_.GetAddressOf());
        assert(host.bind_graphics_resources(replacement.Get(), replacement_context.Get()));
        ComPtr<ID3D11Device> shader_device;
        host.vertex_shader_->GetDevice(&shader_device);
        assert(shader_device.Get() == replacement.Get());
        ComPtr<ID3D11Device> swap_device;
        assert(SUCCEEDED(host.swap_chain_->GetDevice(IID_PPV_ARGS(&swap_device))));
        assert(swap_device.Get() == replacement.Get());
        ComPtr<ID3D11VertexShader> old_vertex;
        ComPtr<ID3D11PixelShader> old_pixel;
        ComPtr<ID3D11SamplerState> old_sampler;
        context->VSGetShader(&old_vertex, nullptr, nullptr);
        context->PSGetShader(&old_pixel, nullptr, nullptr);
        context->PSGetSamplers(0, 1, &old_sampler);
        assert(!old_vertex && !old_pixel && !old_sampler);
        assert(SUCCEEDED(host.render(nullptr, 0, 0, false)));
        host.reset_graphics_resources();
        assert(!host.render_target_ && !host.swap_chain_ && !host.vertex_shader_ &&
               !host.pixel_shader_ && !host.sampler_ && !host.sampler_point_);
        assert(host.device_ == nullptr && host.context_ == nullptr);
        host.reset_graphics_resources();
        assert(host.bind_graphics_resources(replacement.Get(), replacement_context.Get()));
        assert(SUCCEEDED(host.render(nullptr, 0, 0, false)));
        host.reset_graphics_resources();
        assert(DestroyWindow(host.window_));
        host.window_ = nullptr;
    }
};

} // namespace nstu::server_app
#endif

namespace {

void diagnostic_hresult_codes_and_text_preserve_32_bit_values() {
    using namespace nstu::server_app;
    for (const std::uint32_t code : {0x887A0005u, 0x887A0007u, 0x887A0006u, 0x887A0020u}) {
        assert(is_device_loss_hresult_code(code));
    }
    assert(!is_device_loss_hresult_code(0x80004005u)); // E_FAIL
    assert(!is_device_loss_hresult_code(0u)); // S_OK
    assert(!is_device_loss_hresult_code(0x887A0001u)); // DXGI_ERROR_INVALID_CALL
    assert(hresult_text(0L) == "0x0");
    assert(hresult_text(1L) == "0x1");
    assert(hresult_text(-2147467259L) == "0x80004005");
    assert(hresult_text(-2005270523L) == "0x887A0005");
    assert(hresult_text(-1L) == "0xFFFFFFFF");
}

void diagnostic_vendor_names_and_report_defaults_are_stable() {
    using namespace nstu::server_app;
    assert(std::string_view(graphics_vendor_name(0x10DEu)) == "NVIDIA");
    assert(std::string_view(graphics_vendor_name(0x1002u)) == "AMD");
    assert(std::string_view(graphics_vendor_name(0x8086u)) == "Intel");
    assert(std::string_view(graphics_vendor_name(0x1414u)) == "Microsoft");
    assert(std::string_view(graphics_vendor_name(0x1234u)) == "Unknown");
    assert(std::string_view(graphics_vendor_name(0u)) == "Unknown");
    assert(report_value_or_unknown("") == "Unknown");
    assert(report_value_or_unknown("Hardware") == "Hardware");
    assert(report_value_or_unknown(" ") == " ");
}

void diagnostic_client_buckets_preserve_every_boundary() {
    using nstu::server_app::client_count_bucket;
    assert(client_count_bucket(0) == "0");
    assert(client_count_bucket(1) == "1-10");
    assert(client_count_bucket(10) == "1-10");
    assert(client_count_bucket(11) == "11-25");
    assert(client_count_bucket(25) == "11-25");
    assert(client_count_bucket(26) == "26-50");
    assert(client_count_bucket(50) == "26-50");
    assert(client_count_bucket(51) == "51+");
    assert(client_count_bucket(200) == "51+");
}

void pairing_code_grouping_preserves_leading_zeroes_and_passthrough() {
    using nstu::server_app::format_grouped_sas_code;
    assert(format_grouped_sas_code("048213") == "048 213");
    assert(format_grouped_sas_code("123456") == "123 456");
    assert(format_grouped_sas_code("12345") == "12345");
    assert(format_grouped_sas_code("1234567") == "1234567");
    assert(format_grouped_sas_code("").empty());
    assert(format_grouped_sas_code("abcdef") == "abc def");
}

void bounded_copy_terminates_exact_fit_truncation_and_empty_values() {
    using nstu::server_app::copy_bounded_cstr;
    std::array<char, 4> dest{'x', 'x', 'x', 'x'};
    copy_bounded_cstr(dest.data(), dest.size(), "abc");
    assert(std::string_view(dest.data()) == "abc" && dest.back() == '\0');
    copy_bounded_cstr(dest.data(), dest.size(), "abcdef");
    assert(std::string_view(dest.data()) == "abc" && dest.back() == '\0');
    copy_bounded_cstr(dest.data(), dest.size(), std::string_view{});
    assert(dest.front() == '\0');
    dest.front() = 'x';
    copy_bounded_cstr(dest.data(), 0, "abc");
    assert(dest.front() == 'x');
    copy_bounded_cstr(dest.data(), 1, "abc");
    assert(dest.front() == '\0' && dest[1] == 'b');
    copy_bounded_cstr(nullptr, 0, "abc");
    copy_bounded_cstr(nullptr, 4, "abc");
    const std::array<char, 3> unterminated{'a', 'b', 'c'};
    copy_bounded_cstr(dest.data(), dest.size(),
                      std::string_view(unterminated.data(), unterminated.size()));
    assert(std::string_view(dest.data()) == "abc" && dest.back() == '\0');
}

void remote_letterbox_preserves_aspect_and_centers_the_image() {
    using nstu::server_app::compute_remote_letterbox_rect;
    constexpr auto wide = compute_remote_letterbox_rect(1600.0f, 720.0f, 1280u, 720u);
    static_assert(wide.x == 160.0f && wide.y == 0.0f &&
                  wide.w == 1280.0f && wide.h == 720.0f);
    constexpr auto tall = compute_remote_letterbox_rect(1280.0f, 1000.0f, 1280u, 720u);
    static_assert(tall.x == 0.0f && tall.y == 140.0f &&
                  tall.w == 1280.0f && tall.h == 720.0f);
    constexpr auto exact = compute_remote_letterbox_rect(1920.0f, 1080.0f, 1280u, 720u);
    static_assert(exact.x == 0.0f && exact.y == 0.0f &&
                  exact.w == 1920.0f && exact.h == 1080.0f);
    for (const auto texture : {std::array<std::uint32_t, 2>{0u, 720u},
                               std::array<std::uint32_t, 2>{1280u, 0u},
                               std::array<std::uint32_t, 2>{0u, 0u}}) {
        const auto fallback = compute_remote_letterbox_rect(800.0f, 600.0f, texture[0], texture[1]);
        assert(fallback.x == 0.0f && fallback.y == 0.0f);
        assert(fallback.w == 800.0f && fallback.h == 600.0f);
    }
}

void remote_upscale_filter_changes_only_above_native_dimensions() {
    using nstu::server_app::should_use_point_upscale_filter;
    static_assert(!should_use_point_upscale_filter({0.0f, 0.0f, 640.0f, 360.0f}, 1280u, 720u));
    static_assert(!should_use_point_upscale_filter({0.0f, 0.0f, 1280.0f, 720.0f}, 1280u, 720u));
    static_assert(should_use_point_upscale_filter({0.0f, 0.0f, 1920.0f, 1080.0f}, 1280u, 720u));
    static_assert(should_use_point_upscale_filter({0.0f, 0.0f, 1281.0f, 720.0f}, 1280u, 720u));
    static_assert(should_use_point_upscale_filter({0.0f, 0.0f, 1280.0f, 721.0f}, 1280u, 720u));
    static_assert(!should_use_point_upscale_filter({0.0f, 0.0f, 1920.0f, 1080.0f}, 0u, 720u));
    static_assert(!should_use_point_upscale_filter({0.0f, 0.0f, 1920.0f, 1080.0f}, 1280u, 0u));
}

void remote_mouse_rejects_bars_and_clamps_captured_drags_and_releases() {
    using namespace nstu::server_app;
    constexpr RemoteImageRect rect{100.0f, 50.0f, 400.0f, 200.0f};
    for (const auto point : {std::array<int, 2>{99, 150}, {501, 150}, {300, 49}, {300, 251}}) {
        assert(!map_remote_window_mouse(point[0], point[1], rect, false, false));
    }
    const auto center = map_remote_window_mouse(300, 150, rect, false, false);
    assert(center && center->norm_x == 32767 && center->norm_y == 32767);
    const auto quarter = map_remote_window_mouse(200, 200, rect, false, false);
    assert(quarter && quarter->norm_x == 16383 && quarter->norm_y == 49151);
    const auto top_left = map_remote_window_mouse(100, 50, rect, false, false);
    assert(top_left && top_left->norm_x == 0 && top_left->norm_y == 0);
    const auto bottom_right = map_remote_window_mouse(500, 250, rect, false, false);
    assert(bottom_right && bottom_right->norm_x == 65535 && bottom_right->norm_y == 65535);
    for (const bool captured : {false, true}) {
        for (const bool releasing : {false, true}) {
            if (!captured && !releasing) continue;
            const auto before = map_remote_window_mouse(-300, -500, rect, captured, releasing);
            assert(before && before->norm_x == 0 && before->norm_y == 0);
            const auto after = map_remote_window_mouse(900, 800, rect, captured, releasing);
            assert(after && after->norm_x == 65535 && after->norm_y == 65535);
            const auto drag = map_remote_window_mouse(-300, 150, rect, captured, releasing);
            assert(drag && drag->norm_x == 0 && drag->norm_y == 32767);
        }
    }
    assert(!map_remote_window_mouse(0, 0, {}, true, true));
    assert(!map_remote_window_mouse(0, 0, {0.0f, 0.0f, -1.0f, 200.0f}, true, true));
    assert(!map_remote_window_mouse(0, 0, {0.0f, 0.0f, 400.0f, 0.0f}, true, true));
}

void approved_native_metrics_replace_the_interim_values() {
    assert(nstu::ui::typography::page_title == 20.0f);
    assert(nstu::ui::radius::control == 4.0f);
    assert(nstu::ui::radius::card == 5.0f);
    assert(nstu::ui::radius::dialog == 8.0f);
    assert(nstu::ui::geometry::toolbar_min == 46.0f);
    assert(nstu::ui::geometry::statusbar == 26.0f);
    assert(nstu::ui::geometry::snapshot_aspect == 1.777778f);
    assert(nstu::ui::controls::default_height == 34.0f);
    assert(nstu::ui::controls::command_height == 32.0f);
    assert(nstu::ui::controls::row_height == 28.0f);
    assert(nstu::ui::controls::icon_size == 16.0f);
    assert(nstu::ui::controls::icon_stroke == 1.7f);
    assert(nstu::ui::controls::border_width == 1.0f);
    assert(nstu::ui::controls::focus_ring == 2.0f);
    struct Metric { float actual; float expected; };
    constexpr Metric unchanged[]{
        {nstu::ui::spacing::xs,4.0f}, {nstu::ui::spacing::sm,8.0f},
        {nstu::ui::spacing::md,12.0f}, {nstu::ui::spacing::lg,16.0f},
        {nstu::ui::spacing::xl,24.0f}, {nstu::ui::spacing::xxl,32.0f},
        {nstu::ui::radius::window,0.0f}, {nstu::ui::radius::badge,0.0f},
        {nstu::ui::geometry::reference_dpi,96.0f}, {nstu::ui::geometry::outline,1.0f},
        {nstu::ui::geometry::sidebar,200.0f}, {nstu::ui::geometry::sidebar_compact,176.0f},
        {nstu::ui::geometry::header,64.0f}, {nstu::ui::geometry::content_inset,24.0f},
        {nstu::ui::geometry::content_inset_compact,16.0f},
        {nstu::ui::geometry::table_row_min,40.0f}, {nstu::ui::geometry::table_header,36.0f},
        {nstu::ui::geometry::card_min_width,208.0f}, {nstu::ui::geometry::grid_gap,12.0f},
        {nstu::ui::geometry::focus_targets,220.0f}, {nstu::ui::geometry::focus_targets_compact,180.0f},
        {nstu::ui::geometry::dialog_width,640.0f}, {nstu::ui::geometry::dialog_max_width,860.0f},
        {nstu::ui::geometry::dialog_inset,24.0f}, {nstu::ui::typography::section_title,16.0f},
        {nstu::ui::typography::body,14.0f}, {nstu::ui::typography::caption,12.0f},
        {nstu::ui::typography::candidate_body,16.0f},
        {nstu::ui::geometry::shell_compact_breakpoint,1100.0f},
        {nstu::ui::geometry::classroom_table_min,920.0f},
        {nstu::ui::geometry::classroom_search_min,220.0f},
        {nstu::ui::geometry::classroom_filter,136.0f},
        {nstu::ui::geometry::focus_viewport_min,250.0f},
    };
    for (const auto& value : unchanged) assert(value.actual == value.expected);
}

void every_native_role_projects_the_approved_palette() {
    using Role = nstu::ui::ColorRole;
    struct Expected { Role role; std::uint32_t light; std::uint32_t dark; };
    // Independently named values from the approved source, in the stable native order.
    constexpr std::array<Expected, 30> expected{{
        {Role::canvas, 0xF7F8FA, 0x202124}, {Role::window, 0xF1F2F4, 0x26272B},
        {Role::surface, 0xFFFFFF, 0x232427}, {Role::raised, 0xFFFFFF, 0x2B2D31},
        {Role::control, 0xFFFFFF, 0x2B2D31}, {Role::hover, 0xEAECF0, 0x34363B},
        {Role::pressed, 0xDFE3E9, 0x3A3D43}, {Role::border, 0xDADDE3, 0x41444B},
        {Role::input_border, 0x818A96, 0x7C8390}, {Role::text, 0x25282D, 0xE4E6EB},
        {Role::muted, 0x5D626B, 0xB0B5BE}, {Role::disabled, 0x858C96, 0x777D88},
        {Role::accent, 0x2B6590, 0x365F7D}, {Role::accent_hover, 0x235779, 0x416F91},
        {Role::on_accent, 0xFFFFFF, 0xF3F8FC}, {Role::selected, 0xE7EDF3, 0x323842},
        {Role::selected_text, 0x25282D, 0xE4E6EB}, {Role::focus, 0x2B6590, 0x90BDDF},
        {Role::success, 0x237547, 0x8FCAA5}, {Role::success_bg, 0xEBF4ED, 0x28382E},
        {Role::warning, 0x86611D, 0xE0BD7B}, {Role::warning_bg, 0xFFF4DB, 0x3D3426},
        {Role::danger, 0xAE3941, 0xE3A0A6}, {Role::danger_bg, 0xFBEFF0, 0x402D32},
        {Role::offline, 0x5F6974, 0xB3BAC5}, {Role::offline_bg, 0xEEF1F4, 0x30343B},
        {Role::info, 0x235D88, 0xA2CBE9}, {Role::info_bg, 0xECF3F9, 0x2B3A49},
        {Role::media, 0xE9EDF2, 0x17191D}, {Role::action_text, 0x235D88, 0xA2CBE9},
    }};
    assert(static_cast<std::size_t>(Role::count) == expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        const auto& value = expected[index];
        assert(static_cast<std::size_t>(value.role) == index);
        assert(nstu::ui::kLightPalette[index] == value.light);
        assert(nstu::ui::kDarkPalette[index] == value.dark);
        for (const bool dark : {false, true}) {
            const auto rgb = dark ? value.dark : value.light;
            const auto color = nstu::ui::interim_color(value.role, dark);
            assert(std::lround(color.x * 255.0f) == static_cast<long>((rgb >> 16u) & 0xFFu));
            assert(std::lround(color.y * 255.0f) == static_cast<long>((rgb >> 8u) & 0xFFu));
            assert(std::lround(color.z * 255.0f) == static_cast<long>(rgb & 0xFFu));
            assert(color.w == 1.0f);
        }
    }
}

std::array<float, 25> geometry(const ImGuiStyle& style) {
    return {
        style.WindowPadding.x, style.WindowPadding.y,
        style.FramePadding.x, style.FramePadding.y,
        style.CellPadding.x, style.CellPadding.y,
        style.ItemSpacing.x, style.ItemSpacing.y,
        style.ItemInnerSpacing.x, style.ItemInnerSpacing.y,
        style.WindowRounding, style.ChildRounding, style.FrameRounding,
        style.PopupRounding, style.ScrollbarRounding, style.GrabRounding,
        style.TabRounding, style.IndentSpacing, style.ScrollbarSize,
        style.GrabMinSize, style.WindowBorderSize, style.ChildBorderSize,
        style.PopupBorderSize, style.FrameBorderSize, style.TabBorderSize,
    };
}

void repeated_theme_swaps_preserve_absolute_geometry() {
    for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        ImGuiStyle expected;
        nstu::ui::apply_interim_style(expected, false, scale);
        const auto expected_geometry = geometry(expected);
        ImGuiStyle reused;
        for (int swap = 0; swap < 40; ++swap) {
            // Other components may temporarily customize style. A theme swap
            // must reconstruct its baseline rather than rescale those changes.
            reused.WindowPadding = {137.0f, 89.0f};
            reused.ScrollbarSize = 55.0f;
            reused.FrameRounding = 97.0f;
            nstu::ui::apply_interim_style(reused, swap % 2 == 0, scale);
            assert(geometry(reused) == expected_geometry);
        }
    }
}

void monitor_scale_changes_do_not_reuse_scaled_metrics() {
    ImGuiStyle reused;
    for (const float scale : {2.0f, 1.0f, 1.5f, 1.25f, 2.0f, 1.0f}) {
        nstu::ui::apply_interim_style(reused, true, scale);
        ImGuiStyle expected;
        nstu::ui::apply_interim_style(expected, true, scale);
        assert(geometry(reused) == geometry(expected));
    }
}

void theme_restores_defaults_and_applies_the_absolute_scale_once() {
    const ImGuiStyle defaults;
    ImGuiStyle reused;
    for (const float scale : {1.0f, 1.1f, 1.25f, 1.5f, 2.0f}) {
        for (const bool dark : {false, true}) {
            reused.WindowMinSize = {777.0f, 555.0f};
            reused.Alpha = 0.1f;
            nstu::ui::apply_interim_style(reused, dark, scale);
            assert(reused.Alpha == defaults.Alpha);
            assert(reused.WindowMinSize.x ==
                   std::trunc(defaults.WindowMinSize.x * scale));
            assert(reused.WindowMinSize.y ==
                   std::trunc(defaults.WindowMinSize.y * scale));
            // The specification fixes the baseline inset at 24 DIP. The
            // expected value is independent of the adapter under test.
            assert(reused.WindowPadding.x == std::trunc(24.0f * scale));
            assert(reused.WindowPadding.y == std::trunc(24.0f * scale));
        }
    }
}

double linear_channel(float channel) {
    const double value = static_cast<double>(channel);
    return value <= 0.04045 ? value / 12.92
                           : std::pow((value + 0.055) / 1.055, 2.4);
}

double luminance(const ImVec4& color) {
    return 0.2126 * linear_channel(color.x) +
           0.7152 * linear_channel(color.y) +
           0.0722 * linear_channel(color.z);
}

double contrast(const ImVec4& foreground, const ImVec4& background) {
    const double a = luminance(foreground);
    const double b = luminance(background);
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

void normal_text_and_primary_actions_keep_readable_contrast() {
    for (const bool dark : {false, true}) {
        ImGuiStyle style;
        nstu::ui::apply_interim_style(style, dark, 1.0f);
        for (const auto background : {
                 ImGuiCol_WindowBg, ImGuiCol_ChildBg, ImGuiCol_PopupBg,
                 ImGuiCol_FrameBg, ImGuiCol_Button}) {
            assert(contrast(style.Colors[ImGuiCol_Text],
                            style.Colors[background]) >= 4.5);
            // Existing native renderers use TextDisabled for address, latency
            // and other readable metadata, rather than only disabled controls.
            assert(contrast(style.Colors[ImGuiCol_TextDisabled],
                            style.Colors[background]) >= 4.5);
            assert(contrast(
                       nstu::ui::interim_color(nstu::ui::ColorRole::muted, dark),
                       style.Colors[background]) >= 4.5);
        }
        const auto label =
            nstu::ui::interim_color(nstu::ui::ColorRole::on_accent, dark);
        assert(contrast(label, nstu::ui::interim_color(
                                   nstu::ui::ColorRole::accent, dark)) >= 4.5);
        assert(contrast(label, nstu::ui::interim_color(
                                   nstu::ui::ColorRole::accent_hover, dark)) >= 4.5);
        for (const auto background : {ImGuiCol_WindowBg, ImGuiCol_ChildBg,
                                      ImGuiCol_PopupBg, ImGuiCol_FrameBg,
                                      ImGuiCol_Button}) {
            assert(contrast(nstu::ui::interim_color(
                                nstu::ui::ColorRole::action_text, dark),
                            style.Colors[background]) >= 4.5);
        }
    }
}

} // namespace

void teacher_reading_sizes_fit_real_vietnamese_fonts() {
    char directory[MAX_PATH]{};
    const auto length = GetWindowsDirectoryA(directory, MAX_PATH);
    assert(length > 0 && length < MAX_PATH);
    const auto fonts = std::string(directory) + "\\Fonts\\";
    for (const float dpi : {1.0f, 1.25f, 1.5f, 2.0f}) {
        for (int preset = 0; preset < 4; ++preset) {
            const float zoom = std::array{1.0f, 1.25f, 1.5f, 2.0f}[static_cast<std::size_t>(preset)];
            assert(std::abs(nstu::ui::reading::font_size(14.0f, dpi, preset) - 18.2f * dpi * zoom) < 0.001f);
            assert(std::abs(nstu::ui::reading::font_size(12.0f, dpi, preset) - 15.6f * dpi * zoom) < 0.001f);
            ImGui::CreateContext();
            auto& io = ImGui::GetIO();
            io.IniFilename = nullptr;
            io.DisplaySize = {500.0f * dpi, 400.0f * dpi};
            io.DeltaTime = 1.0f / 60.0f;
            const auto body = nstu::ui::reading::load_font(*io.Fonts, fonts, false,
                nstu::ui::reading::font_size(14.0f, dpi, preset));
            assert(body.system_font && body.font);
            io.FontDefault = body.font;
            const auto caption = nstu::ui::reading::load_font(*io.Fonts, fonts, false,
                nstu::ui::reading::font_size(12.0f, dpi, preset));
            const auto heading = nstu::ui::reading::load_font(*io.Fonts, fonts, true,
                nstu::ui::reading::font_size(16.0f, dpi, preset));
            const auto title = nstu::ui::reading::load_font(*io.Fonts, fonts, true,
                nstu::ui::reading::font_size(20.0f, dpi, preset));
            assert(caption.system_font && heading.system_font && title.system_font);
            assert(io.Fonts->Build());
            nstu::ui::apply_teacher_style(ImGui::GetStyle(), false, dpi, preset);
            ImGui::NewFrame();
            ImGui::SetNextWindowPos({0, 0}); ImGui::SetNextWindowSize(io.DisplaySize);
            ImGui::Begin("Actual teacher font", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
            assert(std::abs(body.font->LegacySize - 18.2f * dpi * zoom) < 0.001f);
            assert(ImGui::GetFontSize() == std::round(body.font->LegacySize));
            assert(ImGui::GetFrameHeight() + 0.01f >= 44.2f * dpi * zoom);
            const auto text = ImGui::CalcTextSize("Giáo viên kiểm tra đề thi: ế ể ợ Đ");
            assert(text.x > 0 && text.y > 0 && text.y < ImGui::GetFrameHeight());
            for (const int codepoint : {0x1EBF, 0x1EC3, 0x1EE3, 0x0110}) {
                const auto* glyph = ImGui::GetFontBaked()->FindGlyphNoFallback(static_cast<ImWchar>(codepoint));
                assert(glyph && glyph->Visible);
                assert(glyph->Y0 >= -ImGui::GetStyle().FramePadding.y);
                assert(glyph->Y1 <= ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.y);
            }
            for (const auto& [font, logical] : {std::pair{caption.font, 15.6f},
                    std::pair{heading.font, 20.8f}, std::pair{title.font, 26.0f}}) {
                assert(std::abs(font->LegacySize - logical * dpi * zoom) < 0.001f);
                ImGui::PushFont(font);
                assert(ImGui::GetFontSize() == std::round(font->LegacySize));
                assert(ImGui::GetFontBaked()->FindGlyphNoFallback(0x1EE3));
                ImGui::PopFont();
            }
            bool checked = false;
            for (const auto* label : {"Monitor every computer automatically",
                    "Thu thập chẩn đoán đã lọc riêng tư trên máy"}) {
                const float left = ImGui::GetCursorScreenPos().x;
                nstu::ui::wrapped_checkbox(label, label, &checked);
                assert(ImGui::GetItemRectMax().x <= left + ImGui::GetContentRegionAvail().x + 1.0f);
            }
            const float available = ImGui::GetContentRegionAvail().x;
            if (nstu::ui::begin_workspace_combo("dev-workspace", "Cuộc thi", true,
                    "DEV · Không bảo vệ", "DEV: exams run without UWF", caption.font, dpi, preset)) ImGui::EndCombo();
            assert(ImGui::GetItemRectSize().y + 0.01f >=
                nstu::ui::layout::navigation_frame(dpi, preset, ImGui::GetFrameHeight(), true));
            assert(ImGui::CalcTextSize("Cuộc thi").x < available - ImGui::GetItemRectSize().y);
            for (const auto* label : {"Load on ALL Online Computers###wrapped-en",
                    "Thu thập chẩn đoán đã lọc riêng tư trên máy###wrapped-vi"}) {
                const float left = ImGui::GetCursorScreenPos().x;
                const float width = ImGui::GetContentRegionAvail().x;
                const ImGuiID identity = ImGui::GetID(label);
                nstu::ui::wrapped_button(label);
                assert(ImGui::GetItemID() == identity);
                assert(ImGui::GetItemRectMax().x <= left + width + 0.01f);
                assert(ImGui::GetItemRectSize().y >= ImGui::GetFrameHeight());
                if (ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f > width)
                    assert(ImGui::GetItemRectSize().y > ImGui::GetFrameHeight());
            }
            ImGui::End(); ImGui::Render(); ImGui::DestroyContext();
        }
    }
    assert(std::abs(nstu::ui::reading::font_size(14.0f, 1.0f, 1) - 22.75f) < 0.001f);
    assert(nstu::ui::reading::zoom(-1) == 1.0f && nstu::ui::reading::zoom(4) == 1.0f);
}

void installed_bold_fallback_retains_vietnamese_coverage() {
    char windows[MAX_PATH]{}, temporary[MAX_PATH]{}, sentinel[MAX_PATH]{};
    assert(GetWindowsDirectoryA(windows, MAX_PATH));
    assert(GetTempPathA(MAX_PATH, temporary));
    assert(GetTempFileNameA(temporary, "nfr", 0, sentinel));
    const auto fixture = std::filesystem::path(std::string(sentinel) + ".fonts");
    assert(std::filesystem::create_directory(fixture));
    assert(std::filesystem::copy_file(std::filesystem::path(windows) / "Fonts" / "segoeuib.ttf",
                                     fixture / "segoeuib.ttf"));
    ImGui::CreateContext();
    auto& atlas = *ImGui::GetIO().Fonts;
    const auto directory = fixture.string() + "\\";
    for (const bool heading : {false, true}) {
        const auto loaded = nstu::ui::reading::load_font(atlas, directory, heading, 26.0f);
        assert(loaded.system_font && loaded.font);
        assert(atlas.Build());
        assert(std::string_view(loaded.font->GetDebugName()).find("segoeuib.ttf") != std::string_view::npos);
        assert(loaded.font->GetFontBaked(26.0f)->FindGlyphNoFallback(0x1EE3));
    }
    const auto exhausted = nstu::ui::reading::load_font(atlas, "", false, 22.75f);
    assert(!exhausted.system_font && exhausted.font && exhausted.font->LegacySize == 22.75f);
    ImGui::DestroyContext();
    assert(std::filesystem::remove(fixture / "segoeuib.ttf"));
    assert(std::filesystem::remove(fixture));
    assert(std::filesystem::remove(sentinel));
}

void compact_shell_preserves_content_at_largest_reading_size() {
    for (const float dpi : {1.0f, 1.25f, 1.5f, 2.0f}) for (int preset = 0; preset < 4; ++preset) {
        const float frame = nstu::ui::reading::font_size(34.0f, dpi, preset);
        assert(nstu::ui::layout::compact(500.0f * dpi, 400.0f * dpi, dpi));
        assert(nstu::ui::layout::content_height(400.0f * dpi, dpi, preset, frame) >= 160.0f * dpi);
        assert(nstu::ui::layout::content_height(400.0f * dpi, dpi, preset, frame, true) >= 160.0f * dpi);
        assert(nstu::ui::layout::minimum_client_width * dpi == 500.0f * dpi);
        assert(nstu::ui::layout::minimum_client_height * dpi == 400.0f * dpi);
    }
    assert(!nstu::ui::layout::compact(1280, 820, 1));
    assert(nstu::ui::layout::compact(1280, 600, 1));
    assert(nstu::ui::layout::minimum_scale(1, 2) == 2);
    assert(nstu::ui::layout::minimum_scale(2, 1) == 2);
}

void native_dpi_and_manual_zoom_compose_without_losing_monitor_changes() {
    using namespace nstu::ui::layout;
    assert(effective_scale(1.0f, 1.5f) == 1.5f);
    assert(effective_scale(2.0f, 1.5f) == 3.0f);
    assert(effective_scale(1.0f, 1.5f) == 1.5f);
    assert(effective_scale(2.0f, 0.75f) == 1.5f);
    assert(minimum_scale(effective_scale(2.0f, 0.75f), 2.0f) == 2.0f);
    assert(minimum_scale(effective_scale(2.0f, 1.5f), 2.0f) == 3.0f);
    assert(minimum_scale(1.25f, 1.25f) == 1.25f);
    for (const float native : {1.0f, 1.25f, 1.5f, 1.75f, 2.0f}) {
        for (const float manual : {0.75f, 1.0f, 1.5f, 3.0f}) {
            const float effective = effective_scale(native, manual);
            assert(effective == native * manual);
            assert(minimum_scale(effective, native) >= native);
            assert(minimum_scale(effective, native) >= effective);
        }
    }
    const auto maximum = modal_maximum({500.0f, 400.0f});
    assert(maximum.x == 460.0f && maximum.y == 360.0f);
}

int main() {
    diagnostic_hresult_codes_and_text_preserve_32_bit_values();
    diagnostic_vendor_names_and_report_defaults_are_stable();
    diagnostic_client_buckets_preserve_every_boundary();
    pairing_code_grouping_preserves_leading_zeroes_and_passthrough();
    bounded_copy_terminates_exact_fit_truncation_and_empty_values();
#ifdef NSTU_REMOTE_WINDOW_GRAPHICS_TESTING
    nstu::server_app::RemoteControlWindowGraphicsTest::run();
#endif
    remote_letterbox_preserves_aspect_and_centers_the_image();
    remote_upscale_filter_changes_only_above_native_dimensions();
    remote_mouse_rejects_bars_and_clamps_captured_drags_and_releases();
    native_dpi_and_manual_zoom_compose_without_losing_monitor_changes();
    approved_native_metrics_replace_the_interim_values();
    every_native_role_projects_the_approved_palette();
    repeated_theme_swaps_preserve_absolute_geometry();
    monitor_scale_changes_do_not_reuse_scaled_metrics();
    theme_restores_defaults_and_applies_the_absolute_scale_once();
    normal_text_and_primary_actions_keep_readable_contrast();
    teacher_reading_sizes_fit_real_vietnamese_fonts();
    installed_bold_fallback_retains_vietnamese_coverage();
    compact_shell_preserves_content_at_largest_reading_size();
    std::cout << "interim presentation tests passed\n";
}
