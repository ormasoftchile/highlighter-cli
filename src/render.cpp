#include "render.h"

#include <d2d1helper.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace hl {

using Microsoft::WRL::ComPtr;

// Temporary lifecycle tracing (HLC_LOG=<path>), mirroring main.cpp/overlay.cpp.
void render_debug_log(const std::string& text) {
    static std::FILE* log = []() -> std::FILE* {
        if (const char* log_path = std::getenv("HLC_LOG")) return std::fopen(log_path, "a");
        return nullptr;
    }();
    if (!log) return;
    std::fprintf(log, "[%llu] %s\n", static_cast<unsigned long long>(::GetTickCount64()),
                 text.c_str());
    std::fflush(log);
}

const char* style_name(Style style) {
    switch (style) {
    case Style::Border: return "border";
    case Style::Glow: return "glow";
    case Style::Dim: return "dim";
    case Style::Spotlight: return "spotlight";
    }
    return "glow";
}

std::uint32_t theme_accent_color() {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", 0, KEY_READ,
                        &key) == ERROR_SUCCESS) {
        DWORD value = 0;
        DWORD size = sizeof(value);
        DWORD type = 0;
        if (::RegQueryValueExW(key, L"AccentColor", nullptr, &type,
                               reinterpret_cast<LPBYTE>(&value), &size) == ERROR_SUCCESS &&
            type == REG_DWORD) {
            ::RegCloseKey(key);
            // AccentColor is 0xAABBGGRR (COLORREF layout with alpha).
            std::uint32_t r = value & 0xFF;
            std::uint32_t g = (value >> 8) & 0xFF;
            std::uint32_t b = (value >> 16) & 0xFF;
            return (r << 16) | (g << 8) | b;
        }
        ::RegCloseKey(key);
    }
    return kDefaultColor;
}

namespace {

float clamp01(float value) {
    return std::clamp(value, 0.0f, 1.0f);
}

D2D1_RECT_F rect_f(const RECT& rect) {
    return D2D1::RectF(static_cast<float>(rect.left), static_cast<float>(rect.top),
                       static_cast<float>(rect.right), static_cast<float>(rect.bottom));
}

D2D1_COLOR_F with_alpha(D2D1_COLOR_F color, float alpha) {
    color.a = clamp01(alpha);
    return color;
}

// The glow is a multi-pass overstroke: wide, very transparent strokes inward
// toward a fully opaque 3px core. This is what UpdateLayeredWindow's per-pixel
// alpha is for; SetLayeredWindowAttributes could never do this.
struct GlowPass {
    float width;
    float alpha;
};

constexpr GlowPass kGlowPasses[] = {
    {26.0f, 0.040f}, {19.0f, 0.065f}, {13.0f, 0.10f}, {8.5f, 0.15f}, {5.5f, 0.22f}, {3.5f, 0.32f},
};

constexpr float kStrokeWidth = 3.0f;
constexpr float kCornerRadius = 8.0f;
constexpr float kChipCornerRadius = 5.0f;

} // namespace

Renderer::~Renderer() {
    discard_device_resources();
    if (dc_) {
        if (previous_) ::SelectObject(dc_, previous_);
        ::DeleteDC(dc_);
        dc_ = nullptr;
    }
    if (dib_) {
        ::DeleteObject(dib_);
        dib_ = nullptr;
    }
}

void Renderer::discard_device_resources() {
    brush_.Reset();
    target_.Reset();
}

Result<void> Renderer::create_device_resources() {
    if (!d2d_) {
        HRESULT hr = ::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf());
        if (FAILED(hr) || !d2d_) {
            return error(ExitCode::Runtime,
                         std::format("D2D1CreateFactory failed (hr=0x{:08X})",
                                     static_cast<unsigned>(hr)));
        }
    }
    if (!dwrite_) {
        HRESULT hr = ::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));
        if (FAILED(hr) || !dwrite_) {
            return error(ExitCode::Runtime,
                         std::format("DWriteCreateFactory failed (hr=0x{:08X})",
                                     static_cast<unsigned>(hr)));
        }
    }

    D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f); // 1 render unit = 1 physical pixel; type is scaled manually
    HRESULT hr = d2d_->CreateDCRenderTarget(&properties, target_.GetAddressOf());
    if (FAILED(hr) || !target_) {
        return error(ExitCode::Runtime,
                     std::format("CreateDCRenderTarget failed (hr=0x{:08X})",
                                 static_cast<unsigned>(hr)));
    }
    target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // ClearType text is invalid on an alpha surface — grayscale AA instead.
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    hr = target_->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White),
                                        brush_.GetAddressOf());
    if (FAILED(hr) || !brush_) {
        return error(ExitCode::Runtime,
                     std::format("CreateSolidColorBrush failed (hr=0x{:08X})",
                                 static_cast<unsigned>(hr)));
    }
    return {};
}

Result<void> Renderer::init(int width, int height, UINT dpi) {
    if (width <= 0 || height <= 0) {
        return error(ExitCode::Runtime, "internal: invalid overlay size");
    }
    width_ = width;
    height_ = height;
    dpi_ = dpi > 0 ? dpi : 96;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    dib_ = ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits_, nullptr, 0);
    if (!dib_ || !bits_) {
        return error(ExitCode::Runtime,
                     std::format("CreateDIBSection failed: {}", last_error_message()));
    }
    dc_ = ::CreateCompatibleDC(nullptr);
    if (!dc_) {
        return error(ExitCode::Runtime,
                     std::format("CreateCompatibleDC failed: {}", last_error_message()));
    }
    previous_ = ::SelectObject(dc_, dib_);

    return create_device_resources();
}

Result<void> Renderer::draw(const RenderRequest& request) {
    if (!target_ || !bits_) return error(ExitCode::Runtime, "internal: renderer not initialized");

    // Start from fully transparent; per-pixel alpha is the whole point.
    std::memset(bits_, 0, static_cast<size_t>(width_) * height_ * 4);

    RECT bind{0, 0, width_, height_};
    HRESULT hr = target_->BindDC(dc_, &bind);
    if (FAILED(hr)) {
        return error(ExitCode::Runtime,
                     std::format("BindDC failed (hr=0x{:08X})", static_cast<unsigned>(hr)));
    }

    const float scale = static_cast<float>(dpi_) / 96.0f;
    const float opacity = clamp01(request.opacity);
    const float fade = clamp01(request.fade);
    const float global_alpha = opacity * fade;
    const float pulse_scale = 1.0f - 0.12f * clamp01(request.pulse);

    RECT local_target{request.target.left - request.overlay.left,
                      request.target.top - request.overlay.top, 0, 0};
    local_target.right = local_target.left + (request.target.right - request.target.left);
    local_target.bottom = local_target.top + (request.target.bottom - request.target.top);

    const D2D1_RECT_F target_rect = rect_f(local_target);
    const D2D1_ROUNDED_RECT rounded{target_rect, kCornerRadius, kCornerRadius};

    target_->BeginDraw();
    target_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    switch (request.style) {
    case Style::Border: {
        brush_->SetColor(with_alpha(request.color, global_alpha * pulse_scale));
        target_->DrawRoundedRectangle(rounded, brush_.Get(), kStrokeWidth);
        break;
    }
    case Style::Glow: {
        for (const GlowPass& pass : kGlowPasses) {
            brush_->SetColor(with_alpha(request.color, pass.alpha * global_alpha * pulse_scale));
            target_->DrawRoundedRectangle(rounded, brush_.Get(), pass.width * scale);
        }
        brush_->SetColor(with_alpha(request.color, global_alpha * pulse_scale));
        target_->DrawRoundedRectangle(rounded, brush_.Get(), kStrokeWidth);
        break;
    }
    case Style::Dim:
    case Style::Spotlight: {
        // Darken everything except the target: screen rect with the rounded
        // target rect excluded, so the hole stays perfectly transparent.
        ComPtr<ID2D1RectangleGeometry> screen_geometry;
        ComPtr<ID2D1RoundedRectangleGeometry> hole_geometry;
        const D2D1_RECT_F screen_rect = rect_f(RECT{0, 0, width_, height_});
        HRESULT geometry_hr = d2d_->CreateRectangleGeometry(&screen_rect,
                                                            screen_geometry.GetAddressOf());
        if (SUCCEEDED(geometry_hr)) {
            geometry_hr = d2d_->CreateRoundedRectangleGeometry(&rounded,
                                                               hole_geometry.GetAddressOf());
        }
        if (SUCCEEDED(geometry_hr) && screen_geometry && hole_geometry) {
            ComPtr<ID2D1PathGeometry> combined;
            geometry_hr = d2d_->CreatePathGeometry(combined.GetAddressOf());
            if (SUCCEEDED(geometry_hr) && combined) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(combined->Open(sink.GetAddressOf())) && sink) {
                    screen_geometry->CombineWithGeometry(hole_geometry.Get(),
                                                         D2D1_COMBINE_MODE_EXCLUDE, nullptr,
                                                         sink.Get());
                    sink->Close();
                    // Dim factor: black at 62% * --opacity * fade.
                    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.62f * global_alpha));
                    target_->FillGeometry(combined.Get(), brush_.Get());
                }
            }
        }
        if (request.style == Style::Spotlight) {
            brush_->SetColor(with_alpha(request.color, global_alpha * pulse_scale));
            target_->DrawRoundedRectangle(rounded, brush_.Get(), kStrokeWidth);
        }
        break;
    }
    }

    // Label chip, drawn just above the box.
    if (!request.label.empty()) {
        ComPtr<IDWriteTextFormat> format;
        HRESULT text_hr = dwrite_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, 12.0f * scale, L"en-us", format.GetAddressOf());
        if (SUCCEEDED(text_hr) && format) {
            format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

            const float padding_x = 10.0f * scale;
            const float padding_y = 4.0f * scale;
            const float max_width = std::max(40.0f, static_cast<float>(width_) - 16.0f);
            const float max_height = 28.0f * scale;

            ComPtr<IDWriteTextLayout> layout;
            HRESULT layout_hr = dwrite_->CreateTextLayout(
                request.label.c_str(), static_cast<UINT32>(request.label.size()), format.Get(),
                max_width, max_height, layout.GetAddressOf());
            if (SUCCEEDED(layout_hr) && layout) {
                DWRITE_TEXT_METRICS metrics{};
                layout->GetMetrics(&metrics);

                const float chip_width =
                    std::min(max_width, metrics.widthIncludingTrailingWhitespace + 2.0f * padding_x);
                const float chip_height = metrics.height + 2.0f * padding_y;

                float chip_x = target_rect.left +
                               ((target_rect.right - target_rect.left) - chip_width) * 0.5f;
                chip_x = std::clamp(chip_x, 2.0f, std::max(2.0f, width_ - chip_width - 2.0f));
                float chip_y = target_rect.top - 6.0f * scale - chip_height;
                const bool fell_back_inside = chip_y < 2.0f;
                if (fell_back_inside) chip_y = target_rect.top + 6.0f * scale; // no room above
                render_debug_log(std::format(
                    "chip: metrics {:.1f}x{:.1f} chip {:.1f}x{:.1f} at dib ({:.1f},{:.1f}) "
                    "target.top={:.1f} fell_back={}",
                    metrics.widthIncludingTrailingWhitespace, metrics.height, chip_width,
                    chip_height, chip_x, chip_y, target_rect.top, fell_back_inside));

                const D2D1_ROUNDED_RECT chip{D2D1::RectF(chip_x, chip_y, chip_x + chip_width,
                                                         chip_y + chip_height),
                                            kChipCornerRadius, kChipCornerRadius};
                brush_->SetColor(with_alpha(request.color, 0.95f * global_alpha));
                target_->FillRoundedRectangle(chip, brush_.Get());

                // Pick readable text against the chip colour.
                const float luminance = 0.2126f * request.color.r + 0.7152f * request.color.g +
                                        0.0722f * request.color.b;
                brush_->SetColor(with_alpha(luminance > 0.55f
                                                ? D2D1::ColorF(0.05f, 0.05f, 0.05f)
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f),
                                            global_alpha));
                target_->DrawTextLayout(D2D1::Point2F(chip_x, chip_y), layout.Get(), brush_.Get());
            }
        }
    }

    hr = target_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        discard_device_resources();
        auto recreated = create_device_resources();
        if (!recreated) return recreated;
        return error(ExitCode::Runtime, "D2D target lost; frame dropped, retry next tick");
    }
    if (FAILED(hr)) {
        return error(ExitCode::Runtime,
                     std::format("Direct2D EndDraw failed (hr=0x{:08X})",
                                 static_cast<unsigned>(hr)));
    }
    return {};
}

} // namespace hl
