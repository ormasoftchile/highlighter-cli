#include "overlay.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>

namespace hl {
namespace {

constexpr UINT_PTR kTimerId = 1;
constexpr UINT kTickMs = 15;
constexpr int kFadeMs = 150;
constexpr int kPulsePeriodMs = 1200;

// Cross-process --clear: the same registered message resolves to the same id
// in every process in the session.
UINT clear_message_id() {
    static const UINT id = ::RegisterWindowMessageW(L"highlight-cli.clear");
    return id;
}

struct OverlayState {
    OverlayConfig config;
    Renderer renderer;
    HWND hwnd = nullptr;
    RECT overlay_rect{};
    RECT target_local{}; // target in DIB coordinates
    UINT dpi = 96;
    ULONGLONG start_ms = 0;
    bool rendered_once = false;
    bool composited = false; // first frame delivered to the DWM
    float drawn_fade = -1.0f;
    float drawn_pulse = -1.0f;
    ExitCode result = ExitCode::Ok;
};

OverlayState* g_state = nullptr;

// Cross-process "first frame delivered" marker: the overlay sets this window
// property after its first successful UpdateLayeredWindow on a shown window;
// --wait-visible reads it from whichever process is waiting. A global atom
// makes the property name identical across processes.
ATOM composited_atom() {
    static const ATOM atom = ::GlobalAddAtomW(L"hlcli.composited");
    return atom;
}

// Temporary lifecycle tracing (HLC_LOG=<path>), mirroring main.cpp.
std::FILE* g_log = nullptr;
void log_line(const std::string& text) {
    if (!g_log) {
        if (const char* log_path = std::getenv("HLC_LOG"))
            g_log = std::fopen(log_path, "a");
        if (!g_log) return;
    }
    std::fprintf(g_log, "[%llu] %s\n", static_cast<unsigned long long>(::GetTickCount64()),
                 text.c_str());
    std::fflush(g_log);
}

float margin_scale(UINT dpi) {
    return static_cast<float>(dpi) / 96.0f;
}

UINT dpi_at_point(POINT point) {
    HMONITOR monitor = ::MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST);
    UINT x = 96, y = 96;
    using GetDpiForMonitorFn = HRESULT(STDAPICALLTYPE*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE shcore = ::GetModuleHandleW(L"shcore.dll")) {
        if (auto fn = reinterpret_cast<GetDpiForMonitorFn>(
                ::GetProcAddress(shcore, "GetDpiForMonitor"))) {
            if (SUCCEEDED(fn(monitor, 0 /* MDT_EFFECTIVE_DPI */, &x, &y))) return x;
        }
    }
    return 96;
}

RECT inflate_rect(const RECT& rect, int left, int top, int right, int bottom) {
    return RECT{rect.left - left, rect.top - top, rect.right + right, rect.bottom + bottom};
}

bool intersect_rect(RECT& rect, const RECT& bounds) {
    RECT result{};
    if (!::IntersectRect(&result, &rect, &bounds)) return false;
    rect = result;
    return true;
}

void cleanup_orphan_overlay() {
    if (g_state && g_state->hwnd) {
        HWND hwnd = g_state->hwnd;
        g_state->hwnd = nullptr;
        ::DestroyWindow(hwnd);
    }
}

BOOL CALLBACK enum_overlay_proc(HWND hwnd, LPARAM lparam) {
    auto* out = reinterpret_cast<std::vector<HWND>*>(lparam);
    wchar_t class_name[256] = L"";
    ::GetClassNameW(hwnd, class_name, 256);
    if (std::wcscmp(class_name, kOverlayWindowClassName) == 0) out->push_back(hwnd);
    return TRUE;
}

BOOL WINAPI console_ctrl_handler(DWORD) {
    // Crash-safe teardown: never leave the overlay behind. (Windows also
    // destroys a process's windows when it dies, so orphans are impossible
    // even if this handler does not run.)
    cleanup_orphan_overlay();
    return FALSE;
}

Result<void> render_frame(OverlayState& state, float fade, float pulse) {
    RenderRequest request;
    request.target = state.config.target;
    request.overlay = state.overlay_rect;
    request.style = state.config.style;
    request.color = D2D1::ColorF(((state.config.color >> 16) & 0xFF) / 255.0f,
                                 ((state.config.color >> 8) & 0xFF) / 255.0f,
                                 (state.config.color & 0xFF) / 255.0f);
    request.opacity = state.config.opacity;
    request.fade = fade;
    request.pulse = pulse;
    request.label = state.config.label;
    request.dpi = state.dpi;

    auto drawn = state.renderer.draw(request);
    if (!drawn) return drawn;

    POINT dst{state.overlay_rect.left, state.overlay_rect.top};
    SIZE size{state.overlay_rect.right - state.overlay_rect.left,
              state.overlay_rect.bottom - state.overlay_rect.top};
    POINT src{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (!::UpdateLayeredWindow(state.hwnd, nullptr, &dst, &size, state.renderer.dc(), &src, 0,
                               &blend, ULW_ALPHA)) {
        return error(ExitCode::Runtime,
                     std::format("UpdateLayeredWindow failed: {}", last_error_message()));
    }
    return {};
}

void on_tick(OverlayState& state) {
    const ULONGLONG now = ::GetTickCount64();
    const ULONGLONG elapsed = now - state.start_ms;

    if (state.config.duration_ms && elapsed >= static_cast<ULONGLONG>(*state.config.duration_ms)) {
        log_line(std::format("on_tick: duration {} reached at elapsed {} — destroying",
                             *state.config.duration_ms, elapsed));
        ::KillTimer(state.hwnd, kTimerId);
        HWND hwnd = state.hwnd;
        state.hwnd = nullptr;
        ::DestroyWindow(hwnd);
        return;
    }

    float fade = 1.0f;
    if (state.config.animate) {
        fade = std::clamp(static_cast<float>(elapsed) / kFadeMs, 0.0f, 1.0f);
        if (state.config.duration_ms) {
            const float remaining =
                static_cast<float>(*state.config.duration_ms) - static_cast<float>(elapsed);
            fade = std::min(fade, std::clamp(remaining / kFadeMs, 0.0f, 1.0f));
        }
    }

    float pulse = 0.0f;
    if (state.config.pulse &&
        (state.config.style == Style::Glow || state.config.style == Style::Border)) {
        const float phase =
            static_cast<float>(elapsed % kPulsePeriodMs) / static_cast<float>(kPulsePeriodMs);
        pulse = 0.5f + 0.5f * std::sin(phase * 6.2831853f);
    }

    if (!state.rendered_once || std::abs(fade - state.drawn_fade) > 0.004f ||
        std::abs(pulse - state.drawn_pulse) > 0.004f) {
        auto result = render_frame(state, fade, pulse);
        if (!result) {
            // Rendering failure: tear down and report exit code 5.
            log_line("on_tick: render failed: " + result.error().message);
            state.result = ExitCode::Runtime;
            ::KillTimer(state.hwnd, kTimerId);
            HWND hwnd = state.hwnd;
            state.hwnd = nullptr;
            ::DestroyWindow(hwnd);
            return;
        }
        state.rendered_once = true;
        state.drawn_fade = fade;
        state.drawn_pulse = pulse;
        if (!state.composited && state.hwnd && ::IsWindowVisible(state.hwnd)) {
            // First frame handed to the DWM on a shown window — this is what
            // --wait-visible verifies (see overlay.h for the exact guarantee).
            state.composited = true;
            ::SetPropW(state.hwnd, MAKEINTATOM(composited_atom()), reinterpret_cast<HANDLE>(1));
        }
    }
}

LRESULT CALLBACK overlay_wnd_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    OverlayState* state = g_state;
    switch (message) {
    case WM_TIMER:
        if (state && wparam == kTimerId) on_tick(*state);
        return 0;
    case WM_CLOSE:
        log_line("wndproc: WM_CLOSE — destroying");
        ::DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        log_line("wndproc: WM_DESTROY");
        if (state && state->hwnd == hwnd) state->hwnd = nullptr;
        ::PostQuitMessage(0);
        return 0;
    default:
        if (state && message == clear_message_id()) {
            // --clear from any process: drop the overlay immediately.
            log_line("wndproc: clear message — destroying");
            ::DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    return ::DefWindowProcW(hwnd, message, wparam, lparam);
}

Result<void> register_overlay_class() {
    static bool registered = false;
    if (registered) return {};
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = overlay_wnd_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kOverlayWindowClassName;
    if (!::RegisterClassExW(&wc)) {
        DWORD last_error = ::GetLastError();
        if (last_error != ERROR_CLASS_ALREADY_EXISTS) {
            return error(ExitCode::Runtime,
                         std::format("RegisterClassExW failed: {}", last_error_message(last_error)));
        }
    }
    registered = true;
    return {};
}

} // namespace

int run_overlay(const OverlayConfig& config, bool* composited_out) {
    if (composited_out) *composited_out = false;
    log_line(std::format("run_overlay: target {} style {} animate {}", format_rect(config.target),
                         static_cast<int>(config.style), config.animate));
    OverlayState state;
    state.config = config;
    g_state = &state;
    std::atexit(cleanup_orphan_overlay);
    ::SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    auto registered = register_overlay_class();
    if (!registered) {
        std::println(stderr, "highlight-cli: error: {}", registered.error().message);
        g_state = nullptr;
        return static_cast<int>(ExitCode::Runtime);
    }

    // --- geometry ----------------------------------------------------------
    const RECT virtual_screen = virtual_screen_rect();
    RECT overlay_rect{};
    if (config.style == Style::Dim || config.style == Style::Spotlight) {
        // These styles darken the whole screen except the target rect, so the
        // overlay has to cover the entire virtual screen.
        overlay_rect = virtual_screen;
    } else {
        const UINT dpi = dpi_at_point(
            POINT{(config.target.left + config.target.right) / 2,
                  (config.target.top + config.target.bottom) / 2});
        const float scale = margin_scale(dpi);
        const int margin = config.style == Style::Glow
                               ? static_cast<int>(std::ceil(15.0f * scale)) + 8
                               : static_cast<int>(std::ceil(4.0f * scale)) + 6;
        overlay_rect = inflate_rect(config.target, margin, margin, margin, margin);
        if (!config.label.empty()) {
            overlay_rect.top -= static_cast<int>(std::ceil(30.0f * scale));
        }
        if (!intersect_rect(overlay_rect, virtual_screen)) {
            std::println(stderr,
                         "highlight-cli: error: target rect {} is outside the virtual screen",
                         format_rect(config.target));
            g_state = nullptr;
            return static_cast<int>(ExitCode::Runtime);
        }
    }
    state.overlay_rect = overlay_rect;

    // --- window ------------------------------------------------------------
    // Never activate: WS_EX_NOACTIVATE + SWP_NOACTIVATE, both.
    const DWORD ex_style = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
                           WS_EX_NOACTIVATE | WS_EX_TOPMOST;
    HWND hwnd = ::CreateWindowExW(ex_style, kOverlayWindowClassName, L"highlight-cli overlay",
                                  WS_POPUP, overlay_rect.left, overlay_rect.top,
                                  overlay_rect.right - overlay_rect.left,
                                  overlay_rect.bottom - overlay_rect.top, nullptr, nullptr,
                                  ::GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) {
        log_line("run_overlay: CreateWindowExW failed: " + last_error_message());
        std::println(stderr, "highlight-cli: error: CreateWindowExW failed: {}",
                     last_error_message());
        g_state = nullptr;
        return static_cast<int>(ExitCode::Runtime);
    }
    state.hwnd = hwnd;
    log_line(std::format("run_overlay: window {} at {} size {}x{}", hex_hwnd(hwnd),
                         format_rect(overlay_rect), overlay_rect.right - overlay_rect.left,
                         overlay_rect.bottom - overlay_rect.top));
    state.dpi = ::GetDpiForWindow(hwnd);
    if (state.dpi == 0) state.dpi = 96;

    auto init = state.renderer.init(overlay_rect.right - overlay_rect.left,
                                    overlay_rect.bottom - overlay_rect.top, state.dpi);
    if (!init) {
        std::println(stderr, "highlight-cli: error: {}", init.error().message);
        ::DestroyWindow(hwnd);
        g_state = nullptr;
        return static_cast<int>(ExitCode::Runtime);
    }

    // If the launcher passed STARTF_USESHOWWINDOW + SW_HIDE (our own detached
    // --duration 0 holder does, as may test harnesses), the first show
    // operation is overridden to SW_HIDE and the overlay would exist without
    // ever being displayed. Consume that override here so the SetWindowPos
    // below always shows the window.
    ::ShowWindow(hwnd, SW_HIDE);

    // Topmost, shown, but never activated.
    if (!::SetWindowPos(hwnd, HWND_TOPMOST, overlay_rect.left, overlay_rect.top,
                        overlay_rect.right - overlay_rect.left,
                        overlay_rect.bottom - overlay_rect.top,
                        SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
        std::println(stderr, "highlight-cli: error: SetWindowPos failed: {}", last_error_message());
        ::DestroyWindow(hwnd);
        g_state = nullptr;
        return static_cast<int>(ExitCode::Runtime);
    }

    state.start_ms = ::GetTickCount64();
    on_tick(state); // first frame immediately (fade starts at 0 when animating)
    if (state.result == ExitCode::Runtime) {
        g_state = nullptr;
        return static_cast<int>(ExitCode::Runtime);
    }
    ::SetTimer(hwnd, kTimerId, kTickMs, nullptr);

    MSG message{};
    for (;;) {
        BOOL got = ::GetMessageW(&message, nullptr, 0, 0);
        if (got <= 0) {
            log_line(std::format("run_overlay: GetMessage returned {} (wParam {})", got,
                                 static_cast<int>(message.wParam)));
            break;
        }
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
    }

    cleanup_orphan_overlay();
    g_state = nullptr;
    if (composited_out) *composited_out = state.composited;
    return static_cast<int>(state.result);
}

bool clear_all_overlays() {
    // Registered broadcast reaches every overlay in the session.
    ::SendNotifyMessageW(HWND_BROADCAST, clear_message_id(), 0, 0);
    // Belt and braces: also post WM_CLOSE to anything of our class directly.
    std::vector<HWND> overlays;
    ::EnumWindows(enum_overlay_proc, reinterpret_cast<LPARAM>(&overlays));
    for (HWND hwnd : overlays) ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
    return true;
}

// --wait-visible: block until an overlay is actually on screen.
//
// The caller must not return before the overlay is composited, or a
// non-blocking `--duration 0` races the caller's next screenshot.
//
// NOTE on sleep loops: the known pitfall is a sleep loop that starves a
// thread with a pending UIA/COM round-trip (a proxy call needs the *target*
// thread to pump). Nothing here is in flight — no UIA, no COM, no callbacks —
// so a plain poll is safe and is deliberately not a message pump.
bool wait_for_overlay_visible(int timeout_ms) {
    const ATOM atom = composited_atom();
    const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);
    for (;;) {
        std::vector<HWND> overlays;
        ::EnumWindows(enum_overlay_proc, reinterpret_cast<LPARAM>(&overlays));
        for (HWND hwnd : overlays) {
            if (!::IsWindowVisible(hwnd)) continue;
            RECT rect{};
            if (!::GetWindowRect(hwnd, &rect)) continue;
            if (rect.right - rect.left <= 0 || rect.bottom - rect.top <= 0) continue;
            // Composited = the overlay has delivered its first frame (see
            // overlay.h). A bare visible window can still be a blank one.
            if (::GetPropW(hwnd, MAKEINTATOM(atom)) == nullptr) continue;
            return true;
        }
        if (::GetTickCount64() >= deadline) return false;
        ::Sleep(15);
    }
}

std::wstring build_holder_arguments(const OverlayConfig& config) {
    const std::wstring style = widen(style_name(config.style));
    std::wstring args = std::format(
        L"--internal-hold --rect {},{},{},{} --style {} --color {:06X} --opacity {}",
        config.target.left, config.target.top, config.target.right - config.target.left,
        config.target.bottom - config.target.top, style, config.color, config.opacity);
    if (!config.label.empty()) {
        std::wstring escaped;
        for (wchar_t ch : config.label) {
            if (ch == L'"') escaped += L'\\';
            escaped += ch;
        }
        args += L" --label \"" + escaped + L"\"";
    }
    if (!config.animate) args += L" --no-animation";
    if (config.pulse) args += L" --pulse";
    return args;
}

} // namespace hl
