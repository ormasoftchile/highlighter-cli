// render.h — Direct2D + DirectWrite rendering of the highlight styles into a
// 32bpp premultiplied ARGB DIB that overlay.cpp hands to UpdateLayeredWindow.
//
// UpdateLayeredWindow + per-pixel alpha is the only path that can draw a real
// soft glow. SetLayeredWindowAttributes is uniform-alpha only and is never
// used here (see README "Rendering").
#pragma once

#include "common.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <string>

namespace hl {

enum class Style {
    Border,    // 3px rounded rect stroke in the theme colour
    Glow,      // border + soft multi-pass outer glow (default)
    Dim,       // darken everything except the target rect
    Spotlight, // dim + a border on the target rect
};

const char* style_name(Style style);

struct RenderRequest {
    RECT target{};  // target rect in physical screen pixels
    RECT overlay{}; // overlay window rect in physical screen pixels
    Style style = Style::Glow;
    D2D1_COLOR_F color = D2D1::ColorF(1.0f, 0.69f, 0.13f); // theme colour (rgb)
    float opacity = 1.0f; // --opacity 0..1
    float fade = 1.0f;    // animation fade 0..1
    float pulse = 0.0f;   // 0..1 gentle pulse modulation
    std::wstring label;   // optional chip text
    UINT dpi = 96;        // monitor DPI, scales the label type
};

class Renderer {
public:
    Renderer() = default;
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Creates the DIB + D2D/DWrite device resources for `width` x `height`.
    Result<void> init(int width, int height, UINT dpi);
    // Renders one frame into the DIB. Coordinates in the request are physical
    // screen pixels; the overlay rect is subtracted here.
    Result<void> draw(const RenderRequest& request);

    HDC dc() const { return dc_; }
    int width() const { return width_; }
    int height() const { return height_; }

private:
    Result<void> create_device_resources();
    void discard_device_resources();

    int width_ = 0;
    int height_ = 0;
    UINT dpi_ = 96;

    HBITMAP dib_ = nullptr;
    HDC dc_ = nullptr;
    HGDIOBJ previous_ = nullptr;
    void* bits_ = nullptr;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
};

// Default theme colour: reads the Windows accent colour (HKCU DWM AccentColor)
// and falls back to the tool's amber default. Returns RRGGBB.
std::uint32_t theme_accent_color();
constexpr std::uint32_t kDefaultColor = 0xFFB020;

} // namespace hl
