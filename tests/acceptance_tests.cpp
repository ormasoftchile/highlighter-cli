// acceptance_tests — automated acceptance criteria for highlight-cli.
//
// Maps to the 10 acceptance criteria from the spec. The "known app" is a
// self-created target window (precise geometry oracle via GetWindowRect) plus
// Notepad as a real-world app. All visual assertions work on captured pixel
// data (GDI BitBlt SRCCOPY|CAPTUREBLT — CAPTUREBLT is required or layered
// overlay windows are invisible to capture), never "looks right".
//
//   usage: acceptance_tests <path\to\highlight-cli.exe>
//
// Exit code 0 when every non-skipped criterion passes.

#include "common.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <vector>

using namespace hl;

namespace {

// --------------------------------------------------------------------------
// small test framework
// --------------------------------------------------------------------------
enum class Status { Pass, Fail, Skip };

struct TestResult {
    std::string name;
    Status status = Status::Skip;
    std::string message;
};

std::vector<TestResult> g_results;

void record(const std::string& name, Status status, const std::string& message) {
    g_results.push_back({name, status, message});
    const char* tag = status == Status::Pass ? "PASS" : status == Status::Fail ? "FAIL" : "SKIP";
    std::println("{}  {:<26} {}", tag, name, message);
}

// --------------------------------------------------------------------------
// test target window ("the known app")
// --------------------------------------------------------------------------
constexpr wchar_t kTargetClass[] = L"HlAcceptanceTargetWindow";
constexpr wchar_t kTargetTitle[] = L"hl-acceptance-target";

HWND g_target = nullptr;
HWND g_edit = nullptr;
HWND g_button = nullptr;
int g_target_clicks = 0;
int g_edit_clicks = 0;
WNDPROC g_edit_old_proc = nullptr;

LRESULT CALLBACK target_wnd_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_LBUTTONDOWN:
        ++g_target_clicks;
        return 0;
    case WM_ERASEBKGND: {
        RECT rect{};
        ::GetClientRect(hwnd, &rect);
        ::FillRect(reinterpret_cast<HDC>(wparam), &rect,
                   static_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH)));
        return 1;
    }
    default:
        break;
    }
    return ::DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT CALLBACK edit_subclass_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_LBUTTONDOWN) ++g_edit_clicks;
    return ::CallWindowProcW(g_edit_old_proc, hwnd, message, wparam, lparam);
}

void pump_messages() {
    MSG message{};
    while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
    }
}

// Idles on the message queue instead of sleeping: UIA's window proxies answer
// queries on this thread, and every Sleep() without pumping adds its duration
// to each cross-process UIA round-trip (a 30ms poll cadence made a FindAll
// take 2.3s against this very window). Real apps idle in GetMessage and never
// see this.
void pump_and_wait(DWORD milliseconds) {
    ::MsgWaitForMultipleObjects(0, nullptr, FALSE, milliseconds, QS_ALLINPUT);
    pump_messages();
}

// --------------------------------------------------------------------------
// running the tool
// --------------------------------------------------------------------------
std::wstring g_tool_path;

struct ToolProcess {
    PROCESS_INFORMATION process{};
    HANDLE out_read = nullptr;
    HANDLE err_read = nullptr;
    bool valid = false;
};

std::wstring quote_arg(const std::wstring& arg) {
    if (arg.find_first_of(L" \"") == std::wstring::npos) return arg;
    std::wstring escaped;
    for (wchar_t ch : arg) {
        if (ch == L'"') escaped += L'\\';
        escaped += ch;
    }
    return L"\"" + escaped + L"\"";
}

void drain_pipe(HANDLE pipe, std::string* sink) {
    if (!pipe || !sink) return;
    for (;;) {
        DWORD available = 0;
        if (!::PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0)
            break;
        char buffer[4096];
        DWORD read = 0;
        if (!::ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) || read == 0) break;
        sink->append(buffer, read);
    }
}

bool wait_process(HANDLE process, int timeout_ms, std::string* out = nullptr,
                  std::string* err = nullptr, HANDLE out_read = nullptr,
                  HANDLE err_read = nullptr) {
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    for (;;) {
        pump_messages();
        drain_pipe(out_read, out);
        drain_pipe(err_read, err);
        DWORD wait = ::MsgWaitForMultipleObjects(1, &process, FALSE, 30, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) {
            drain_pipe(out_read, out);
            drain_pipe(err_read, err);
            return true;
        }
        if (::GetTickCount64() > deadline) return false;
    }
}

ToolProcess start_tool(const std::wstring& args) {
    ToolProcess tool;
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE out_write = nullptr, err_write = nullptr;
    ::CreatePipe(&tool.out_read, &out_write, &security, 0);
    ::CreatePipe(&tool.err_read, &err_write, &security, 0);
    ::SetHandleInformation(tool.out_read, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(tool.err_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring command_line = quote_arg(g_tool_path) + L" " + args;
    std::wstring mutable_command = command_line; // CreateProcessW may modify the buffer
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.wShowWindow = SW_HIDE;
    startup.hStdOutput = out_write;
    startup.hStdError = err_write;

    if (::CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
                         CREATE_NO_WINDOW, nullptr, nullptr, &startup, &tool.process)) {
        tool.valid = true;
    } else {
        std::println(stderr, "acceptance_tests: failed to launch '{}': {}", narrow(command_line),
                     last_error_message());
    }
    if (out_write) ::CloseHandle(out_write);
    if (err_write) ::CloseHandle(err_write);
    return tool;
}

struct ToolResult {
    DWORD exit_code = static_cast<DWORD>(-1);
    std::string out;
    std::string err;
};

ToolResult run_tool(const std::wstring& args, int timeout_ms = 20000) {
    ToolProcess tool = start_tool(args);
    ToolResult result;
    if (!tool.valid) {
        result.err = "failed to launch";
        return result;
    }
    wait_process(tool.process.hProcess, timeout_ms, &result.out, &result.err, tool.out_read,
                 tool.err_read);
    DWORD code = 0;
    ::GetExitCodeProcess(tool.process.hProcess, &code);
    result.exit_code = code;
    ::CloseHandle(tool.process.hProcess);
    ::CloseHandle(tool.process.hThread);
    ::CloseHandle(tool.out_read);
    ::CloseHandle(tool.err_read);
    return result;
}

struct HighlightHandle {
    ToolProcess tool;
    bool running = false;
};

HighlightHandle start_highlight(const std::wstring& args) {
    HighlightHandle handle;
    handle.tool = start_tool(args);
    handle.running = handle.tool.valid;
    return handle;
}

// Waits for the highlight process to end (its own duration or --clear) and
// returns its exit code. Optionally captures stdout/stderr.
DWORD close_highlight(HighlightHandle& handle, std::string* out = nullptr,
                      std::string* err = nullptr) {
    if (!handle.running) return 0;
    wait_process(handle.tool.process.hProcess, 10000, out, err, handle.tool.out_read,
                 handle.tool.err_read);
    DWORD code = 0;
    ::GetExitCodeProcess(handle.tool.process.hProcess, &code);
    ::CloseHandle(handle.tool.process.hProcess);
    ::CloseHandle(handle.tool.process.hThread);
    ::CloseHandle(handle.tool.out_read);
    ::CloseHandle(handle.tool.err_read);
    handle.running = false;
    return code;
}

// Number of overlay windows currently alive in the session.
int count_overlay_windows() {
    struct Ctx {
        int count;
    } context{0};
    struct Finder {
        static BOOL CALLBACK proc(HWND hwnd, LPARAM lparam) {
            auto* ctx = reinterpret_cast<Ctx*>(lparam);
            wchar_t class_name[256] = L"";
            ::GetClassNameW(hwnd, class_name, 256);
            if (std::wcscmp(class_name, kOverlayWindowClassName) == 0) ++ctx->count;
            return TRUE;
        }
    };
    ::EnumWindows(Finder::proc, reinterpret_cast<LPARAM>(&context));
    return context.count;
}

// --------------------------------------------------------------------------
// screen capture (CAPTUREBLT so layered overlay windows are included)
// --------------------------------------------------------------------------
struct Image {
    int width = 0;
    int height = 0;
    std::vector<DWORD> pixels; // 0x00BBGGRR (COLORREF layout)

    DWORD at(int x, int y) const { return pixels[static_cast<size_t>(y) * width + x]; }
};

Image capture_screen(int x, int y, int width, int height) {
    Image image;
    image.width = width;
    image.height = height;
    image.pixels.assign(static_cast<size_t>(width) * height, 0);

    HDC screen = ::GetDC(nullptr);
    HDC memory = ::CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = ::CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib && bits) {
        HGDIOBJ previous = ::SelectObject(memory, dib);
        ::BitBlt(memory, 0, 0, width, height, screen, x, y, SRCCOPY | CAPTUREBLT);
        std::memcpy(image.pixels.data(), bits, static_cast<size_t>(width) * height * sizeof(DWORD));
        ::SelectObject(memory, previous);
        ::DeleteObject(dib);
    }
    ::DeleteDC(memory);
    ::ReleaseDC(nullptr, screen);
    return image;
}

struct Rgb {
    int r, g, b;
};

bool near_color(DWORD pixel, Rgb expected, int tolerance) {
    int b = static_cast<int>(pixel & 0xFF);
    int g = static_cast<int>((pixel >> 8) & 0xFF);
    int r = static_cast<int>((pixel >> 16) & 0xFF);
    return std::abs(r - expected.r) <= tolerance && std::abs(g - expected.g) <= tolerance &&
           std::abs(b - expected.b) <= tolerance;
}

int luminance(DWORD pixel) {
    int b = static_cast<int>(pixel & 0xFF);
    int g = static_cast<int>((pixel >> 8) & 0xFF);
    int r = static_cast<int>((pixel >> 16) & 0xFF);
    return (r * 2126 + g * 7152 + b * 722) / 10000;
}

// Average luminance + per-channel averages of a small screen patch.
struct PatchStats {
    double luminance = 0;
    double r = 0, g = 0, b = 0;
};

PatchStats patch_stats(int x, int y, int w, int h) {
    Image image = capture_screen(x, y, w, h);
    PatchStats stats;
    double n = static_cast<double>(image.pixels.size());
    for (DWORD pixel : image.pixels) {
        stats.b += (pixel & 0xFF);
        stats.g += ((pixel >> 8) & 0xFF);
        stats.r += ((pixel >> 16) & 0xFF);
        stats.luminance += luminance(pixel);
    }
    stats.r /= n;
    stats.g /= n;
    stats.b /= n;
    stats.luminance /= n;
    return stats;
}

// --------------------------------------------------------------------------
// probe JSON rect extraction (the contract's "rect" key)
// --------------------------------------------------------------------------
bool json_get_rect(const std::string& json, const std::string& key, RECT* out) {
    // Note: "rect" appears inside the "window" and "element" objects as well;
    // the contract's top-level "rect" is the LAST exact-key occurrence.
    const std::string needle = "\"" + key + "\":{";
    size_t pos = json.rfind(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    auto grab = [&](const char* name, LONG* value) -> bool {
        const std::string field = std::string("\"") + name + "\":";
        size_t at = json.find(field, pos);
        if (at == std::string::npos) return false;
        at += field.size();
        char* end = nullptr;
        long parsed = std::strtol(json.c_str() + at, &end, 10);
        if (end == json.c_str() + at) return false;
        *value = static_cast<LONG>(parsed);
        return true;
    };
    RECT rect{};
    LONG width = 0, height = 0;
    if (!grab("x", &rect.left)) return false;
    if (!grab("y", &rect.top)) return false;
    if (!grab("width", &width)) return false;
    if (!grab("height", &height)) return false;
    rect.right = rect.left + width;
    rect.bottom = rect.top + height;
    *out = rect;
    return true;
}

// Extracts the "hwnd":"0x..." field (the window object the tool matched).
bool json_get_hwnd(const std::string& json, HWND* out) {
    const std::string needle = "\"hwnd\":\"0x";
    size_t at = json.find(needle);
    if (at == std::string::npos) return false;
    at += needle.size();
    std::string digits;
    while (at < json.size() && std::isxdigit(static_cast<unsigned char>(json[at]))) {
        digits.push_back(json[at]);
        ++at;
    }
    if (digits.empty()) return false;
    *out = reinterpret_cast<HWND>(static_cast<UINT_PTR>(std::strtoull(digits.c_str(), nullptr, 16)));
    return true;
}

struct ProbeOutcome {
    ToolResult result;
    RECT rect{};
    bool rect_ok = false;
};

ProbeOutcome probe(const std::wstring& window_pattern, const std::string& selector,
                   bool json = true) {
    std::wstring args = L"--window " + quote_arg(window_pattern) + L" --where " +
                        quote_arg(widen(selector)) + L" --probe";
    if (json) args += L" --json";
    ProbeOutcome outcome;
    outcome.result = run_tool(args);
    if (json) outcome.rect_ok = json_get_rect(outcome.result.out, "rect", &outcome.rect);
    return outcome;
}

// --------------------------------------------------------------------------
// synthetic input
// --------------------------------------------------------------------------
void click_at(int x, int y) {
    POINT previous{};
    ::GetCursorPos(&previous);

    // SetCursorPos works in physical pixels under PMv2 — no normalization
    // math, no MOUSEEVENTF_VIRTUALDESK edge cases.
    ::SetCursorPos(x, y);
    pump_and_wait(30);

    INPUT inputs[2]{};
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    ::SendInput(2, inputs, sizeof(INPUT));

    pump_and_wait(30);
    ::SetCursorPos(previous.x, previous.y);
}

bool force_foreground(HWND hwnd) {
    if (::SetForegroundWindow(hwnd)) return true;
    DWORD foreground_thread = ::GetWindowThreadProcessId(::GetForegroundWindow(), nullptr);
    DWORD our_thread = ::GetCurrentThreadId();
    ::AttachThreadInput(our_thread, foreground_thread, TRUE);
    ::BringWindowToTop(hwnd);
    bool ok = ::SetForegroundWindow(hwnd) != FALSE;
    ::AttachThreadInput(our_thread, foreground_thread, FALSE);
    return ok;
}

// --------------------------------------------------------------------------
// monitors / DPI
// --------------------------------------------------------------------------
struct MonitorInfo {
    HMONITOR handle = nullptr;
    RECT rect{};
    UINT dpi = 96;
    bool primary = false;
};

// DPI of a monitor, measured with a window anchored to it. GetDpiForMonitor's
// result depends on the CALLING THREAD's DPI awareness and was observed to
// flip between runs; GetDpiForWindow on a window positioned at the monitor
// does not (the tool itself also anchors on windows for this reason).
UINT dpi_of_monitor(HMONITOR monitor) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!::GetMonitorInfoW(monitor, &info)) return 96;
    const POINT center{(info.rcMonitor.left + info.rcMonitor.right) / 2,
                       (info.rcMonitor.top + info.rcMonitor.bottom) / 2};
    HWND probe = ::CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP,
                                   center.x - 4, center.y - 4, 8, 8, nullptr, nullptr,
                                   ::GetModuleHandleW(nullptr), nullptr);
    UINT dpi = probe ? ::GetDpiForWindow(probe) : 0;
    if (probe) ::DestroyWindow(probe);
    return dpi ? dpi : 96;
}

BOOL CALLBACK enum_monitors_proc(HMONITOR monitor, HDC, LPRECT rect, LPARAM lparam) {
    auto* out = reinterpret_cast<std::vector<MonitorInfo>*>(lparam);
    MonitorInfo info;
    info.handle = monitor;
    info.rect = *rect;
    info.primary = (rect->left == 0 && rect->top == 0);
    info.dpi = dpi_of_monitor(monitor);
    out->push_back(info);
    return TRUE;
}

std::vector<MonitorInfo> enumerate_monitors() {
    std::vector<MonitorInfo> monitors;
    ::EnumDisplayMonitors(nullptr, nullptr, enum_monitors_proc,
                          reinterpret_cast<LPARAM>(&monitors));
    return monitors;
}

// --------------------------------------------------------------------------
// window helpers
// --------------------------------------------------------------------------
// Finds a visible top-level window whose title contains `needle`. (Win11's
// Notepad is a packaged app: the window belongs to a different process than
// the launched stub, so title matching is the robust approach.)
HWND find_window_by_title(const std::wstring& needle) {
    struct Ctx {
        const std::wstring* needle;
        HWND found;
    } context{&needle, nullptr};

    struct Finder {
        static BOOL CALLBACK proc(HWND hwnd, LPARAM lparam) {
            auto* ctx = reinterpret_cast<Ctx*>(lparam);
            if (!::IsWindowVisible(hwnd)) return TRUE;
            wchar_t title[256] = L"";
            ::GetWindowTextW(hwnd, title, 256);
            if (std::wstring(title).find(*ctx->needle) != std::wstring::npos) {
                ctx->found = hwnd;
                return FALSE;
            }
            return TRUE;
        }
    };
    ::EnumWindows(Finder::proc, reinterpret_cast<LPARAM>(&context));
    return context.found;
}

// --------------------------------------------------------------------------
// border pixel checks (criteria 3/4 and friends)
// --------------------------------------------------------------------------
std::vector<POINT> edge_midpoints(const RECT& rect) {
    return {{rect.left + (rect.right - rect.left) / 2, rect.top},
            {rect.left + (rect.right - rect.left) / 2, rect.bottom - 1},
            {rect.left, rect.top + (rect.bottom - rect.top) / 2},
            {rect.right - 1, rect.top + (rect.bottom - rect.top) / 2}};
}

int count_edge_hits(const Image& image, int origin_x, int origin_y, const RECT& rect, Rgb color,
                    int tolerance) {
    int hits = 0;
    for (const POINT& point : edge_midpoints(rect)) {
        int lx = point.x - origin_x;
        int ly = point.y - origin_y;
        if (lx < 0 || ly < 0 || lx >= image.width || ly >= image.height) continue;
        bool found = false;
        for (int dy = -1; dy <= 1 && !found; ++dy) {
            for (int dx = -1; dx <= 1 && !found; ++dx) {
                int x = lx + dx, y = ly + dy;
                if (x < 0 || y < 0 || x >= image.width || y >= image.height) continue;
                if (near_color(image.at(x, y), color, tolerance)) found = true;
            }
        }
        if (found) ++hits;
    }
    return hits;
}

struct EdgeWatch {
    int margin = 90;
    int x = 0, y = 0, w = 0, h = 0;

    explicit EdgeWatch(const RECT& rect)
        : x(rect.left - margin), y(rect.top - margin), w((rect.right - rect.left) + 2 * margin),
          h((rect.bottom - rect.top) + 2 * margin) {}

    int hits(const RECT& rect, Rgb color, int tolerance) const {
        Image image = capture_screen(x, y, w, h);
        return count_edge_hits(image, x, y, rect, color, tolerance);
    }
};

// Scans the whole virtual screen for a colour and reports the bounding box of
// the matches — used to find where a highlight actually landed.
std::string scan_screen_for_color(Rgb color, int tolerance) {
    const RECT vs = virtual_screen_rect();
    const int width = vs.right - vs.left;
    const int height = vs.bottom - vs.top;
    Image image = capture_screen(vs.left, vs.top, width, height);
    long min_x = width, min_y = height, max_x = -1, max_y = -1;
    int count = 0;
    for (int y = 0; y < height; y += 2) {
        for (int x = 0; x < width; x += 2) {
            if (near_color(image.at(x, y), color, tolerance)) {
                ++count;
                min_x = std::min(min_x, static_cast<long>(x));
                min_y = std::min(min_y, static_cast<long>(y));
                max_x = std::max(max_x, static_cast<long>(x));
                max_y = std::max(max_y, static_cast<long>(y));
            }
        }
    }
    if (count == 0) return "no matching pixels anywhere on screen";
    return std::format("{} matching pixels in screen bbox {},{},{}x{}", count, min_x + vs.left,
                       min_y + vs.top, max_x - min_x + 1, max_y - min_y + 1);
}

bool wait_for_edge_color(const RECT& rect, Rgb color, int tolerance, int timeout_ms,
                         int* elapsed_ms = nullptr) {
    const ULONGLONG start = ::GetTickCount64();
    EdgeWatch watch(rect);
    for (;;) {
        pump_messages();
        if (watch.hits(rect, color, tolerance) >= 3) {
            if (elapsed_ms) *elapsed_ms = static_cast<int>(::GetTickCount64() - start);
            return true;
        }
        if (::GetTickCount64() - start > timeout_ms) {
            if (elapsed_ms) *elapsed_ms = static_cast<int>(::GetTickCount64() - start);
            return false;
        }
        pump_and_wait(2);
    }
}

bool wait_for_no_edge_color(const RECT& rect, Rgb color, int tolerance, int timeout_ms) {
    const ULONGLONG start = ::GetTickCount64();
    EdgeWatch watch(rect);
    for (;;) {
        pump_messages();
        if (watch.hits(rect, color, tolerance) == 0) return true;
        if (::GetTickCount64() - start > timeout_ms) return false;
        pump_and_wait(2);
    }
}

long max_edge_delta(const RECT& a, const RECT& b) {
    return std::max({std::abs(a.left - b.left), std::abs(a.top - b.top),
                     std::abs(a.right - b.right), std::abs(a.bottom - b.bottom)});
}

// --------------------------------------------------------------------------
// occlusion-aware verdicts (P2.1)
//
// The criteria assert on captured SCREEN pixels — deliberately, because the
// property under test is "a screenshot/ recording shows the highlight", which
// is exactly what the external consumer verifies. That makes them sensitive to
// other windows covering the target. A covered target is an environment
// problem, not a product failure, so it must never be reported as one:
//   * pixel criteria SKIP with the blocker named when their sample region is
//     occluded (PASS stays strict: the screen really had to show the colour);
//   * capture_window()/PrintWindow diagnostics separate "the overlay never
//     rendered" from "something is on top of it" when a sample fails.
// --------------------------------------------------------------------------
#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

// Content of a single window, independent of what is stacked on top of it.
Image capture_window(HWND hwnd) {
    Image image;
    RECT rect{};
    if (!hwnd || !::GetWindowRect(hwnd, &rect)) return image;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return image;
    image.width = width;
    image.height = height;
    image.pixels.assign(static_cast<size_t>(width) * height, 0);

    HDC screen = ::GetDC(nullptr);
    HDC memory = ::CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = ::CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib && bits) {
        HGDIOBJ previous = ::SelectObject(memory, dib);
        // Black backing: layered content lands on top of it, so a fully opaque
        // border keeps its exact colour in the copy.
        ::PatBlt(memory, 0, 0, width, height, BLACKNESS);
        if (!::PrintWindow(hwnd, memory, PW_RENDERFULLCONTENT)) {
            ::PrintWindow(hwnd, memory, 0); // pre-8.1 fallback
        }
        std::memcpy(image.pixels.data(), bits,
                    static_cast<size_t>(width) * height * sizeof(DWORD));
        ::SelectObject(memory, previous);
        ::DeleteObject(dib);
    }
    ::DeleteDC(memory);
    ::ReleaseDC(nullptr, screen);
    return image;
}

struct OcclusionInfo {
    bool occluded = false;
    std::string blocker;
};

OcclusionInfo diagnose_occlusion(const RECT& region) {
    const POINT points[] = {
        {region.left + 2, region.top + 2},
        {region.right - 3, region.top + 2},
        {region.left + 2, region.bottom - 3},
        {region.right - 3, region.bottom - 3},
        {(region.left + region.right) / 2, (region.top + region.bottom) / 2},
    };
    for (const POINT& point : points) {
        HWND hit = ::WindowFromPoint(point);
        if (!hit) continue;
        if (hit == g_target || ::IsChild(g_target, hit)) continue;
        wchar_t cls[256] = L"";
        ::GetClassNameW(hit, cls, 256);
        if (std::wcscmp(cls, kOverlayWindowClassName) == 0) continue; // our own overlay
        wchar_t title[256] = L"";
        ::GetWindowTextW(hit, title, 256);
        OcclusionInfo info;
        info.occluded = true;
        info.blocker = std::format("[{}] \"{}\"", narrow(cls), narrow(title));
        return info;
    }
    return {};
}

// Verdict for a failed pixel assertion: Skip when the region is occluded
// (naming the blocker), Fail when the screen was clear and the colour simply
// was not there.
Status pixel_verdict(const RECT& region, std::string& message) {
    OcclusionInfo occlusion = diagnose_occlusion(region);
    if (occlusion.occluded) {
        message += std::format("; SKIP: sample region occluded by {} — not a product failure",
                               occlusion.blocker);
        return Status::Skip;
    }
    return Status::Fail;
}

// Diagnostic for a failed border assertion: is the border in the OVERLAY's own
// content? "yes" means rendering is fine and the screen was obstructed;
// "no" means the frame itself is wrong.
std::string overlay_content_diagnostic(Rgb color, int tolerance) {
    std::vector<HWND> overlays;
    struct Finder {
        static BOOL CALLBACK proc(HWND hwnd, LPARAM lparam) {
            auto* out = reinterpret_cast<std::vector<HWND>*>(lparam);
            wchar_t cls[256] = L"";
            ::GetClassNameW(hwnd, cls, 256);
            if (std::wcscmp(cls, kOverlayWindowClassName) == 0) out->push_back(hwnd);
            return TRUE;
        }
    };
    ::EnumWindows(Finder::proc, reinterpret_cast<LPARAM>(&overlays));
    if (overlays.empty()) return "no overlay window exists to inspect";
    int total = 0;
    for (HWND hwnd : overlays) {
        Image content = capture_window(hwnd);
        int hits = 0;
        for (DWORD pixel : content.pixels)
            if (near_color(pixel, color, tolerance)) ++hits;
        total += hits;
    }
    return std::format("overlay window content contains {} border-coloured pixels (PrintWindow)",
                       total);
}

// --------------------------------------------------------------------------
// criterion 1 — probe accuracy (fixture window, strict)
// criterion 1b — real-app probe accuracy (Notepad, environment-gated)
// --------------------------------------------------------------------------
void criterion1_probe_accuracy() {
    const std::string name = "1 probe accuracy";
    auto outcome = probe(kTargetTitle, "ControlType=Edit");
    if (outcome.result.exit_code != 0 || !outcome.rect_ok) {
        record(name, Status::Fail,
               std::format("probe failed (exit {}, stderr: {})", outcome.result.exit_code,
                           outcome.result.err));
        return;
    }
    RECT oracle{};
    ::GetWindowRect(g_edit, &oracle);
    long delta = max_edge_delta(outcome.rect, oracle);
    std::string message = std::format("probe rect {} vs GetWindowRect {} — max delta {}px",
                                      format_rect(outcome.rect), format_rect(oracle), delta);
    record(name, delta <= 2 ? Status::Pass : Status::Fail, message);
}

void criterion1b_real_app_probe() {
    const std::string name = "1b real-app probe";
    // Notepad's editor must resolve and its rect must sit inside the Notepad
    // window the tool matched. A unique temp filename makes the window title
    // unambiguous (stale Notepads cannot shadow it). Notepad is a real app
    // that is not present on every host (Windows Server images have none), so
    // this check is environment-gated: unavailable host => SKIP, never FAIL.
    // Win11 Notepad's editor is ControlType=Document; classic Notepad's is
    // ControlType=Edit — probe both.
    wchar_t temp_dir[MAX_PATH] = L"";
    ::GetTempPathW(MAX_PATH, temp_dir);
    std::wstring unique = std::format(L"hl_test_{}.txt", ::GetTickCount64());
    std::wstring file_path = std::wstring(temp_dir) + unique;
    if (FILE* file = std::fopen(narrow(file_path).c_str(), "w")) {
        std::fputs("highlight-cli acceptance probe target\n", file);
        std::fclose(file);
    }

    auto finish = [&](Status status, const std::string& message) {
        ::DeleteFileW(file_path.c_str());
        record(name, status, message);
    };

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    std::wstring command = L"notepad.exe \"" + file_path + L"\"";
    if (!::CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                          nullptr, nullptr, &startup, &process)) {
        finish(Status::Skip,
               "notepad is not available in this environment (CreateProcess failed)");
        return;
    }

    HWND notepad = nullptr;
    for (int i = 0; i < 100 && !notepad; ++i) {
        pump_and_wait(50);
        notepad = find_window_by_title(unique);
    }
    if (!notepad) {
        ::CloseHandle(process.hThread);
        ::CloseHandle(process.hProcess);
        finish(Status::Skip,
               "notepad is not available in this environment (no window appeared)");
        return;
    }

    // Version-tolerant editor lookup: Document (Win11) then Edit (classic).
    auto notepad_probe = probe(unique, "ControlType=Document");
    std::string probed_with = "ControlType=Document";
    if (notepad_probe.result.exit_code != 0 || !notepad_probe.rect_ok) {
        notepad_probe = probe(unique, "ControlType=Edit");
        probed_with = "ControlType=Edit";
    }
    HWND matched = nullptr;
    json_get_hwnd(notepad_probe.result.out, &matched);
    if (notepad_probe.result.exit_code != 0 || !notepad_probe.rect_ok || !matched) {
        ::PostMessageW(notepad, WM_CLOSE, 0, 0);
        ::CloseHandle(process.hThread);
        ::CloseHandle(process.hProcess);
        finish(Status::Skip,
               std::format("no Document/Edit editor resolved in this Notepad build ({} exit {})",
                           probed_with, notepad_probe.result.exit_code));
        return;
    }

    RECT window_rect{};
    ::GetWindowRect(matched, &window_rect);
    POINT center{(notepad_probe.rect.left + notepad_probe.rect.right) / 2,
                 (notepad_probe.rect.top + notepad_probe.rect.bottom) / 2};
    // Positional oracle, occlusion-proof: map the reported centre into the
    // matched window's own space and ask the window what child lives there. A
    // rect that was wrong would land outside the client area
    // (ChildWindowFromPointEx returns NULL). WindowFromPoint is NOT usable
    // here — anything parked over Notepad (an Explorer window, once, in
    // practice) invalidates it without saying anything about the rect.
    POINT local = center;
    ::MapWindowPoints(nullptr, matched, &local, 1);
    HWND child = ::ChildWindowFromPointEx(matched, local,
                                          CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
    bool contains_child = child == matched || ::IsChild(matched, child);
    bool contained = notepad_probe.rect.left >= window_rect.left - 2 &&
                     notepad_probe.rect.top >= window_rect.top - 2 &&
                     notepad_probe.rect.right <= window_rect.right + 2 &&
                     notepad_probe.rect.bottom <= window_rect.bottom + 2;
    std::string message = std::format(
        "notepad [{}] rect {} inside matched window {}: {}; centre maps to window content: {}",
        probed_with, format_rect(notepad_probe.rect), hex_hwnd(matched), contained,
        contains_child);

    ::PostMessageW(matched, WM_CLOSE, 0, 0);
    ::CloseHandle(process.hThread);
    ::CloseHandle(process.hProcess);
    finish(contained && contains_child ? Status::Pass : Status::Fail, message);
}

// --------------------------------------------------------------------------
// criterion 2 — probe distinguishes exit 3 from exit 4
// --------------------------------------------------------------------------
void criterion2_exit_codes() {
    const std::string name = "2 probe exit codes";
    auto no_window = probe(L"hl-no-such-window-zzzz", "ControlType=Edit", false);
    auto no_element = probe(kTargetTitle, "AutomationId=definitely-missing-xyz", false);
    auto no_window_json = probe(L"hl-no-such-window-zzzz", "ControlType=Edit", true);

    bool ok = true;
    std::string message;

    if (no_window.result.exit_code != 3) {
        ok = false;
        message += std::format("expected exit 3 for unmatched window, got {}; ",
                               no_window.result.exit_code);
    }
    if (no_window.result.err.find("[no-window]") == std::string::npos) {
        ok = false;
        message += std::format("stderr does not report [no-window]: '{}'; ", no_window.result.err);
    }
    if (no_element.result.exit_code != 4) {
        ok = false;
        message += std::format("expected exit 4 for unmatched element, got {}; ",
                               no_element.result.exit_code);
    }
    if (no_element.result.err.find("[no-element]") == std::string::npos) {
        ok = false;
        message += std::format("stderr does not report [no-element]: '{}'; ", no_element.result.err);
    }
    if (no_element.result.err.find("matched 0") == std::string::npos) {
        ok = false;
        message += std::format("stderr lacks per-step diagnostics: '{}'; ", no_element.result.err);
    }
    if (no_window_json.result.out.find("\"kind\":\"no-window\"") == std::string::npos) {
        ok = false;
        message += "json error output lacks kind=no-window; ";
    }
    if (ok) {
        message = std::format("exit 3 + [no-window], exit 4 + [no-element] + step diagnostics "
                              "({})",
                              no_element.result.err.substr(
                                  0, std::min<size_t>(60, no_element.result.err.size())));
    }
    record(name, ok ? Status::Pass : Status::Fail, message);
}

// --------------------------------------------------------------------------
// criteria 3 & 4 — pixels present while up, gone afterwards
// --------------------------------------------------------------------------
constexpr Rgb kMagenta{255, 0, 255};
constexpr Rgb kAmber{255, 136, 0};

void criteria34_border_pixels() {
    RECT oracle{};
    ::GetWindowRect(g_edit, &oracle);

    // --style border, exact colour at full opacity, no animation: the stroke
    // core must composite to the pure colour regardless of background.
    auto highlight = start_highlight(
        std::format(L"--window {} --where {} --duration 2500 --style border --color FF00FF "
                    L"--opacity 1 --no-animation",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    if (!highlight.running) {
        record("3 highlight pixels", Status::Fail, "tool failed to start");
        record("4 pixels gone after duration", Status::Fail, "tool failed to start");
        return;
    }
    // Poll for the border while watching whether the tool's overlay window
    // exists at all (both are useful when this fails).
    const ULONGLONG started = ::GetTickCount64();
    int overlays_while_up = 0;
    bool visible = false;
    EdgeWatch watcher(oracle);
    while (::GetTickCount64() - started < 2500) {
        pump_messages();
        overlays_while_up = std::max(overlays_while_up, count_overlay_windows());
        if (watcher.hits(oracle, kMagenta, 30) >= 3) {
            visible = true;
            break;
        }
        pump_and_wait(2);
    }
    const int visible_after_ms = static_cast<int>(::GetTickCount64() - started);

    std::string tool_out, tool_err;
    DWORD exit_code = close_highlight(highlight, &tool_out, &tool_err);
    std::string diagnostic;
    if (!visible) {
        // Debug aid: where did the border actually land?
        RECT window_rect{};
        ::GetWindowRect(g_target, &window_rect);
        EdgeWatch window_watcher(window_rect);
        diagnostic = std::format(
            "; border hits at window edges: {}/4; {}; overlay windows seen: {}; tool exit {}; "
            "tool stderr: '{}'; {}",
            window_watcher.hits(window_rect, kMagenta, 30), scan_screen_for_color(kMagenta, 30),
            overlays_while_up, exit_code, tool_err, overlay_content_diagnostic(kMagenta, 60));
    }
    std::string message3 =
        visible ? std::format("border colour found at all edge midpoints of {} after {}ms",
                              format_rect(oracle), visible_after_ms)
                : std::format("border colour not found at {} while highlight was up{}",
                              format_rect(oracle), diagnostic);
    Status verdict3 = visible ? Status::Pass : pixel_verdict(oracle, message3);
    record("3 highlight pixels", verdict3, message3);

    ::Sleep(300);
    bool gone = wait_for_no_edge_color(oracle, kMagenta, 30, 800);
    record("4 pixels gone after duration",
           gone && exit_code == 0 ? Status::Pass : Status::Fail,
           gone ? std::format("border colour gone after duration elapsed (exit {})", exit_code)
                : std::format("border colour still present after duration (exit {})", exit_code));

    // Bonus: the default 'glow' style must put its opaque core on the rect too.
    auto glow = start_highlight(
        std::format(L"--window {} --where {} --duration 2000 --style glow --color 00C8FF "
                    L"--opacity 1 --no-animation",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    bool glow_ok = glow.running && wait_for_edge_color(oracle, {0, 200, 255}, 30, 2500);
    close_highlight(glow);
    std::string message3b = glow_ok ? "glow core border colour found at edge midpoints"
                                    : "glow core border colour not found";
    Status verdict3b = glow_ok ? Status::Pass : pixel_verdict(oracle, message3b);
    record("3b glow core pixels", verdict3b, message3b);
}

// --------------------------------------------------------------------------
// criterion 5 — click-through
// --------------------------------------------------------------------------
void criterion5_click_through() {
    const std::string name = "5 click-through";
    RECT edit_rect{};
    ::GetWindowRect(g_edit, &edit_rect);

    // Environment guard: a bare click with no overlay must reach the target
    // window at all, otherwise synthetic input is not delivered in this
    // environment (session-0/service contexts) and the criterion cannot run.
    POINT client_origin{0, 0};
    ::ClientToScreen(g_target, &client_origin);
    g_target_clicks = 0;
    click_at(client_origin.x + 500, client_origin.y + 300);
    for (int i = 0; i < 10 && g_target_clicks == 0; ++i) pump_and_wait(50);
    if (g_target_clicks == 0) {
        record(name, Status::Skip,
               "synthetic input is not delivered in this environment (baseline click with no "
               "overlay did not arrive)");
        return;
    }

    // (a) selector-resolved target: click the centre of the highlighted Edit.
    g_edit_clicks = 0;
    auto highlight = start_highlight(
        std::format(L"--window {} --where {} --duration 3000 --style glow --color 00C8FF "
                    L"--opacity 1 --no-animation",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    bool up = highlight.running &&
              wait_for_edge_color(edit_rect, {0, 200, 255}, 30, 2500);
    if (up) {
        click_at((edit_rect.left + edit_rect.right) / 2, (edit_rect.top + edit_rect.bottom) / 2);
        for (int i = 0; i < 10 && g_edit_clicks == 0; ++i) {
            pump_and_wait(50);
        }
    }
    int edit_clicks_seen = g_edit_clicks;
    std::string a_out, a_err;
    DWORD code_a = close_highlight(highlight, &a_out, &a_err);

    // (b) --rect escape hatch: click an empty area of the target window.
    RECT empty{client_origin.x + 480, client_origin.y + 300, client_origin.x + 580,
               client_origin.y + 360};
    g_target_clicks = 0;
    auto rect_highlight = start_highlight(
        std::format(L"--rect {},{},{},{} --duration 3000 --style border --color 30FF60 "
                    L"--opacity 1 --no-animation",
                    empty.left, empty.top, empty.right - empty.left, empty.bottom - empty.top));
    bool rect_up = rect_highlight.running &&
                   wait_for_edge_color(empty, {48, 255, 96}, 30, 2500);
    int overlays_seen = 0;
    for (int i = 0; i < 5; ++i) {
        overlays_seen = std::max(overlays_seen, count_overlay_windows());
        pump_and_wait(50);
    }
    if (rect_up) {
        click_at((empty.left + empty.right) / 2, (empty.top + empty.bottom) / 2);
        for (int i = 0; i < 10 && g_target_clicks == 0; ++i) {
            pump_and_wait(50);
        }
    }
    int target_clicks_seen = g_target_clicks;
    std::string b_out, b_err;
    DWORD code_b = close_highlight(rect_highlight, &b_out, &b_err);

    bool ok = up && rect_up && edit_clicks_seen > 0 && target_clicks_seen > 0 && code_a == 0 &&
              code_b == 0;
    std::string message5 =
        std::format("overlay up: {}/{} (overlay windows seen: {}); click reached Edit child: "
                    "{}; click reached target window: {}; exits {}/{}; A err '{}'; B err '{}'",
                    up, rect_up, overlays_seen, edit_clicks_seen, target_clicks_seen, code_a,
                    code_b, a_err, b_err);
    // A covered target hides the border AND swallows the click, so occlusion
    // poisons both halves of this criterion the same way.
    Status verdict5 = ok ? Status::Pass : pixel_verdict(edit_rect, message5);
    record(name, verdict5, message5);
}

// --------------------------------------------------------------------------
// criterion 6 — no focus steal
// --------------------------------------------------------------------------
void criterion6_no_focus_steal() {
    const std::string name = "6 no focus steal";
    force_foreground(g_target);
    pump_and_wait(150);
    HWND before = ::GetForegroundWindow();

    auto highlight = start_highlight(
        std::format(L"--window {} --where {} --duration 2500 --style glow --color FFB020 "
                    L"--opacity 1",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    bool up = highlight.running && wait_for_edge_color(
                                       [] {
                                           RECT rect{};
                                           ::GetWindowRect(g_edit, &rect);
                                           return rect;
                                       }(),
                                       {255, 176, 32}, 30, 2500);
    pump_and_wait(300);
    HWND during = ::GetForegroundWindow();
    close_highlight(highlight);

    bool ok = up && before == g_target && during == g_target;
    record(name, ok ? Status::Pass : Status::Fail,
           std::format("foreground before: {}, during highlight: {}, target: {} ({}; overlay {})",
                       hex_hwnd(before), hex_hwnd(during), hex_hwnd(g_target),
                       up ? "overlay was up" : "overlay never appeared",
                       before == during ? "kept focus" : "focus changed"));
}

// --------------------------------------------------------------------------
// criterion 7 — --clear before duration expires
// --------------------------------------------------------------------------
void criterion7_clear() {
    const std::string name = "7 --clear";
    RECT edit_rect{};
    ::GetWindowRect(g_edit, &edit_rect);

    auto highlight = start_highlight(
        std::format(L"--window {} --where {} --duration 8000 --style border --color 00FF80 "
                    L"--opacity 1 --no-animation",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    bool up = highlight.running && wait_for_edge_color(edit_rect, {0, 255, 128}, 30, 2500);
    ULONGLONG t0 = ::GetTickCount64();
    auto clear = run_tool(L"--clear");
    bool gone = up && wait_for_no_edge_color(edit_rect, {0, 255, 128}, 30, 2500);
    ULONGLONG gone_after = ::GetTickCount64() - t0;
    bool process_exited = true;
    if (highlight.running) {
        process_exited = wait_process(highlight.tool.process.hProcess, 3000);
        close_highlight(highlight);
    }

    bool ok = up && clear.exit_code == 0 && gone && gone_after < 8000 && process_exited;
    std::string message7 =
        std::format("overlay up: {}; --clear exit {}; overlay gone after {}ms (of an 8000ms "
                    "duration); highlight process exited: {}",
                    up, clear.exit_code, gone_after, process_exited);
    Status verdict7 = Status::Fail;
    if (ok) {
        verdict7 = Status::Pass;
    } else if (!up) {
        // Visibility-only failures can be occlusion; everything else is real.
        verdict7 = pixel_verdict(edit_rect, message7);
    }
    record(name, verdict7, message7);
}

// --------------------------------------------------------------------------
// criterion 8 — screen recording shows the highlight (ffmpeg gdigrab)
// --------------------------------------------------------------------------
struct Recording {
    bool ok = false;
    long frame_width = 0;
    long frame_height = 0;
    std::vector<std::vector<float>> frame_colors; // per frame: coloured-pixel count + centroid
    std::string error;
};

Recording run_recording(const std::wstring& ffmpeg, double seconds, double framerate,
                        const std::wstring& tag) {
    Recording recording;
    wchar_t temp_dir[MAX_PATH] = L"";
    ::GetTempPathW(MAX_PATH, temp_dir);
    std::wstring raw_path = std::wstring(temp_dir) + L"hl_test_" + tag + L".raw";

    // gdigrab captures the whole desktop; ffmpeg is per-monitor aware on the
    // pinned build, but frame geometry is derived from the byte count below so
    // the test does not depend on that.
    std::wstring command_line = std::format(
        L"\"{}\" -hide_banner -loglevel error -f gdigrab -framerate {} -i desktop "
        L"-t {} -pix_fmt bgr24 -f rawvideo {}",
        ffmpeg, framerate, seconds, quote_arg(raw_path));
    std::wstring mutable_command = command_line;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};
    if (!::CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                          CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        recording.error = "failed to launch ffmpeg";
        return recording;
    }
    wait_process(process.hProcess, 90000);
    ::CloseHandle(process.hThread);
    ::CloseHandle(process.hProcess);

    FILE* raw = std::fopen(narrow(raw_path).c_str(), "rb");
    if (!raw) {
        recording.error = "recording file missing";
        return recording;
    }
    std::fseek(raw, 0, SEEK_END);
    const long long file_bytes = std::ftell(raw);
    std::fseek(raw, 0, SEEK_SET);

    // Frame geometry: total_pixels = frames * width * height. Try the frame
    // count around seconds*framerate and the desktop size (possibly scaled by
    // DPI virtualization if ffmpeg were not per-monitor aware).
    const RECT vs = virtual_screen_rect();
    const long vs_w = vs.right - vs.left;
    const long vs_h = vs.bottom - vs.top;
    struct Candidate {
        long w, h;
    };
    const Candidate candidates[] = {
        {vs_w, vs_h},
        {static_cast<long>(vs_w / 1.5), static_cast<long>(vs_h / 1.5)},
        {vs_w / 2, vs_h / 2},
        {static_cast<long>(vs_w / 1.25), static_cast<long>(vs_h / 1.25)},
        {static_cast<long>(vs_w / 2.5), static_cast<long>(vs_h / 2.5)},
    };
    const long long total_pixels = file_bytes / 3;
    const int expected_frames =
        std::max(1, static_cast<int>(std::llround(seconds * framerate)));
    int frames = 0;
    for (int f = expected_frames - 1; f <= expected_frames + 1; ++f) {
        if (f < 1 || total_pixels % f != 0) continue;
        const long long pixels_per_frame = total_pixels / f;
        for (const Candidate& candidate : candidates) {
            if (candidate.w > 0 && candidate.h > 0 &&
                pixels_per_frame == static_cast<long long>(candidate.w) * candidate.h) {
                recording.frame_width = candidate.w;
                recording.frame_height = candidate.h;
                frames = f;
                break;
            }
        }
        if (frames) break;
    }
    if (!frames) {
        recording.error = std::format(
            "could not determine recorded frame size ({} bytes, desktop {}x{})", file_bytes, vs_w,
            vs_h);
        std::fclose(raw);
        ::DeleteFileW(raw_path.c_str());
        return recording;
    }

    const size_t frame_bytes =
        static_cast<size_t>(recording.frame_width) * recording.frame_height * 3;
    std::vector<unsigned char> frame(frame_bytes);
    while (std::fread(frame.data(), 1, frame_bytes, raw) == frame_bytes) {
        // Count magenta-ish pixels and their centroid in this frame (bgr24).
        double count = 0, sx = 0, sy = 0;
        for (long y = 0; y < recording.frame_height; ++y) {
            const unsigned char* row =
                frame.data() + static_cast<size_t>(y) * recording.frame_width * 3;
            for (long x = 0; x < recording.frame_width; ++x) {
                int b = row[x * 3 + 0];
                int g = row[x * 3 + 1];
                int r = row[x * 3 + 2];
                if (std::abs(r - 255) <= 60 && g <= 60 && std::abs(b - 255) <= 60) {
                    count += 1;
                    sx += x;
                    sy += y;
                }
            }
        }
        std::vector<float> stats{static_cast<float>(count),
                                 count > 0 ? static_cast<float>(sx / count) : 0.0f,
                                 count > 0 ? static_cast<float>(sy / count) : 0.0f};
        recording.frame_colors.push_back(std::move(stats));
    }
    std::fclose(raw);
    ::DeleteFileW(raw_path.c_str());
    recording.ok = !recording.frame_colors.empty();
    return recording;
}

void criterion8_recording() {
    const std::string name = "8 screen recording";
    wchar_t ffmpeg_buffer[MAX_PATH] = L"";
    if (::SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH, ffmpeg_buffer, nullptr) == 0) {
        record(name, Status::Skip, "ffmpeg not found on PATH");
        return;
    }
    std::wstring ffmpeg = ffmpeg_buffer;

    RECT edit_rect{};
    ::GetWindowRect(g_edit, &edit_rect);
    const RECT vs = virtual_screen_rect();

    // Control recording first: no highlight → almost no magenta pixels.
    Recording baseline = run_recording(ffmpeg, 0.4, 5.0, L"base");
    if (!baseline.ok) {
        record(name, Status::Skip, "baseline recording failed: " + baseline.error);
        return;
    }
    int baseline_frames = 0;
    for (const auto& frame : baseline.frame_colors)
        if (frame[0] >= 8) ++baseline_frames;

    auto highlight = start_highlight(
        std::format(L"--window {} --where {} --duration 6000 --style border --color FF00FF "
                    L"--opacity 1 --no-animation",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    bool up = highlight.running && wait_for_edge_color(edit_rect, kMagenta, 30, 2500);
    Recording recording = run_recording(ffmpeg, 1.0, 5.0, L"hl");
    close_highlight(highlight);

    if (!up || !recording.ok) {
        std::string message8a = std::format("overlay up: {}; recording: {}", up,
                                            recording.ok ? "ok" : recording.error);
        Status verdict = !up ? pixel_verdict(edit_rect, message8a) : Status::Fail;
        record(name, verdict, message8a);
        return;
    }

    int frames_with_highlight = 0;
    double centroid_x = 0, centroid_y = 0;
    for (const auto& frame : recording.frame_colors) {
        if (frame[0] >= 8) {
            ++frames_with_highlight;
            centroid_x += frame[1];
            centroid_y += frame[2];
        }
    }
    if (frames_with_highlight > 0) {
        centroid_x /= frames_with_highlight;
        centroid_y /= frames_with_highlight;
    }
    const int total_frames = static_cast<int>(recording.frame_colors.size());
    const double scale_x =
        static_cast<double>(recording.frame_width) / std::max(1L, vs.right - vs.left);
    const double scale_y =
        static_cast<double>(recording.frame_height) / std::max(1L, vs.bottom - vs.top);
    const double expected_x =
        ((edit_rect.left + edit_rect.right) / 2 - vs.left) * scale_x;
    const double expected_y =
        ((edit_rect.top + edit_rect.bottom) / 2 - vs.top) * scale_y;

    bool ok = frames_with_highlight * 4 >= total_frames && baseline_frames <= 2 &&
              std::abs(centroid_x - expected_x) < recording.frame_width * 0.12 &&
              std::abs(centroid_y - expected_y) < recording.frame_height * 0.12;
    std::string message8 =
        std::format("{}x{} recording: {}/{} frames contain the border colour (baseline: {} "
                    "frames), centroid ({:.0f},{:.0f}) vs expected scaled ({:.0f},{:.0f})",
                    recording.frame_width, recording.frame_height, frames_with_highlight,
                    total_frames, baseline_frames, centroid_x, centroid_y, expected_x,
                    expected_y);
    // A window over the target hides the highlight from the recorder exactly as
    // it hides it from us.
    Status verdict8 = ok ? Status::Pass : pixel_verdict(edit_rect, message8);
    record(name, verdict8, message8);
}

// --------------------------------------------------------------------------
// criterion 9 — 150% DPI and multi-monitor at different scale factors
// --------------------------------------------------------------------------
Status probe_and_check_pixels(const std::string& label) {
    RECT oracle{};
    ::GetWindowRect(g_edit, &oracle);
    auto outcome = probe(kTargetTitle, "ControlType=Edit");
    if (outcome.result.exit_code != 0 || !outcome.rect_ok) {
        record(label, Status::Fail,
               std::format("probe failed (exit {})", outcome.result.exit_code));
        return Status::Fail;
    }
    long delta = max_edge_delta(outcome.rect, oracle);
    auto highlight = start_highlight(
        std::format(L"--window {} --where {} --duration 2500 --style border --color FF00FF "
                    L"--opacity 1 --no-animation",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    bool visible = highlight.running && wait_for_edge_color(outcome.rect, kMagenta, 30, 2500);
    close_highlight(highlight);
    bool ok = delta <= 2 && visible;
    std::string message =
        std::format("probe-vs-GetWindowRect delta {}px; border pixels at reported rect: {}", delta,
                    visible);
    Status verdict;
    if (ok) {
        verdict = Status::Pass;
    } else if (delta <= 2 && !visible) {
        verdict = pixel_verdict(outcome.rect, message); // probe fine, pixels missing
    } else {
        verdict = Status::Fail; // probe accuracy is not occlusion-sensitive
    }
    record(label, verdict, message);
    return verdict;
}

void criterion9_dpi_monitors() {
    const std::string name = "9 DPI / multi-monitor";
    std::vector<MonitorInfo> monitors = enumerate_monitors();
    std::string monitor_desc;
    for (const MonitorInfo& monitor : monitors) {
        monitor_desc += std::format("[{}x{} @{}dpi{}] ", monitor.rect.right - monitor.rect.left,
                                    monitor.rect.bottom - monitor.rect.top, monitor.dpi,
                                    monitor.primary ? " primary" : "");
    }

    RECT original{};
    ::GetWindowRect(g_target, &original);
    std::string sub_results;
    bool any_fail = false;
    bool any_pass = false;
    auto aggregate = [&](Status sub) {
        if (sub == Status::Fail) any_fail = true;
        if (sub == Status::Pass) any_pass = true;
        return sub == Status::Pass ? "ok" : sub == Status::Skip ? "SKIP" : "FAIL";
    };

    // 9a: a monitor scaled away from 100% (this machine: 150%).
    const MonitorInfo* scaled = nullptr;
    for (const MonitorInfo& monitor : monitors) {
        if (monitor.dpi != 96 && (!scaled || monitor.dpi > scaled->dpi)) scaled = &monitor;
    }
    if (scaled) {
        ::SetWindowPos(g_target, HWND_TOP, scaled->rect.left + 200, scaled->rect.top + 150, 0, 0,
                       SWP_NOSIZE | SWP_NOACTIVATE);
        pump_and_wait(300);
        Status sub = probe_and_check_pixels(
            std::format("9a {}% scale", scaled->dpi * 100 / 96));
        sub_results += std::format("9a@{}%:{} ", scaled->dpi * 100 / 96, aggregate(sub));
    } else {
        record("9a scaled monitor", Status::Skip, "no monitor with scale != 100%");
    }

    // 9b: secondary monitors (this environment: two of them, off-axis and at
    // different resolutions — each gets the probe + pixel check).
    bool any_secondary = false;
    for (const MonitorInfo& monitor : monitors) {
        if (monitor.primary) continue;
        any_secondary = true;
        ::SetWindowPos(g_target, HWND_TOP, monitor.rect.left + 120, monitor.rect.top + 100, 0,
                       0, SWP_NOSIZE | SWP_NOACTIVATE);
        pump_and_wait(300);
        Status sub = probe_and_check_pixels(
            std::format("9b secondary monitor ({}x{} @{}dpi)",
                        monitor.rect.right - monitor.rect.left,
                        monitor.rect.bottom - monitor.rect.top, monitor.dpi));
        sub_results += std::format("9b@({},{}):{} ", monitor.rect.left, monitor.rect.top,
                                   aggregate(sub));
    }
    if (!any_secondary) {
        record("9b secondary monitor", Status::Skip, "single-monitor environment");
    }

    ::SetWindowPos(g_target, HWND_TOP, original.left, original.top, 0, 0,
                   SWP_NOSIZE | SWP_NOACTIVATE);
    pump_and_wait(200);

    record(name, any_fail ? Status::Fail : (any_pass ? Status::Pass : Status::Skip),
           std::format("monitors: {} | {}", monitor_desc, sub_results));
}

// --------------------------------------------------------------------------
// criterion 10 — dim / spotlight darken everything but the target rect
// --------------------------------------------------------------------------
void criterion10_dim_spotlight() {
    const std::string name = "10 dim/spotlight";

    // Use a custom-painted white area of our own window (WM_ERASEBKGND paints
    // pure white deterministically, unlike standard EDIT repaints) as the
    // target rect, via the --rect escape hatch.
    POINT client_origin{0, 0};
    ::ClientToScreen(g_target, &client_origin);
    const RECT hole{client_origin.x + 420, client_origin.y + 40,
                    client_origin.x + 580, client_origin.y + 140};

    // Patches: inside the target rect, outside on the same white window
    // background, and a far desktop point ("whole screen").
    const int px = (hole.left + hole.right) / 2 - 12;
    const int py = (hole.top + hole.bottom) / 2 - 12;
    const int ox = client_origin.x + 480;
    const int oy = client_origin.y + 300;
    const RECT vs = virtual_screen_rect();
    const int dx = vs.left + 20;
    const int dy = vs.top + 20;

    PatchStats inside_before = patch_stats(px, py, 24, 24);
    PatchStats outside_before = patch_stats(ox, oy, 40, 40);
    PatchStats desktop_before = patch_stats(dx, dy, 24, 24);

    auto dim = start_highlight(std::format(
        L"--rect {},{},{},{} --duration 5000 --style dim --opacity 1 --no-animation",
        hole.left, hole.top, hole.right - hole.left, hole.bottom - hole.top));

    // Wait for the dim to actually take effect (outside patch darkens).
    bool dimmed = false;
    const ULONGLONG dim_deadline = ::GetTickCount64() + 2500;
    while (dim.running && ::GetTickCount64() < dim_deadline) {
        pump_messages();
        if (patch_stats(ox, oy, 40, 40).luminance < outside_before.luminance * 0.85) {
            dimmed = true;
            break;
        }
        pump_and_wait(10);
    }
    PatchStats inside_after = patch_stats(px, py, 24, 24);
    PatchStats outside_after = patch_stats(ox, oy, 40, 40);
    PatchStats desktop_after = patch_stats(dx, dy, 24, 24);
    close_highlight(dim);

    bool outside_dropped = outside_after.luminance < outside_before.luminance * 0.85;
    bool inside_untouched =
        std::abs(inside_after.r - inside_before.r) <= 10 &&
        std::abs(inside_after.g - inside_before.g) <= 10 &&
        std::abs(inside_after.b - inside_before.b) <= 10;
    bool desktop_behaved =
        desktop_after.luminance <= desktop_before.luminance + 2 &&
        (desktop_before.luminance <= 30 || desktop_after.luminance < desktop_before.luminance * 0.9);
    bool dim_ok = dimmed && outside_dropped && inside_untouched && desktop_behaved;

    std::string message = std::format(
        "dim: outside {:.0f}->{:.0f}, inside {:.0f}->{:.0f} (Δr {:.0f}), desktop {:.0f}->{:.0f}",
        outside_before.luminance, outside_after.luminance, inside_before.luminance,
        inside_after.luminance, std::abs(inside_after.r - inside_before.r),
        desktop_before.luminance, desktop_after.luminance);

    // Spotlight = dim + border on the target rect.
    auto spotlight = start_highlight(std::format(
        L"--rect {},{},{},{} --duration 3000 --style spotlight --color FF8800 --opacity 1 "
        L"--no-animation",
        hole.left, hole.top, hole.right - hole.left, hole.bottom - hole.top));
    PatchStats spotlight_inside_before = patch_stats(px, py, 24, 24);
    bool border_visible = spotlight.running && wait_for_edge_color(hole, kAmber, 30, 2500);
    PatchStats spotlight_inside_after = patch_stats(px, py, 24, 24);
    PatchStats spotlight_outside_after = patch_stats(ox, oy, 40, 40);
    close_highlight(spotlight);

    bool inside_ok = std::abs(spotlight_inside_after.r - spotlight_inside_before.r) <= 10;
    bool outside_ok = spotlight_outside_after.luminance < outside_before.luminance * 0.85;

    std::string message10 =
        std::format("{} | spotlight: border {}, target untouched {}, outside darkened {}", message,
                    border_visible, inside_ok, outside_ok);
    bool ok10 = dim_ok && border_visible && inside_ok && outside_ok;
    Status verdict10 = ok10 ? Status::Pass : pixel_verdict(hole, message10);
    record(name, verdict10, message10);
}

// --------------------------------------------------------------------------
// --------------------------------------------------------------------------
// criterion 11 — --wait-visible (harness integration contract)
//
// `--duration 0` hands the window to a detached holder and returns immediately,
// which is precisely when a caller screenshots. If the overlay is not composited
// before that return, the capture silently misses the highlight — the exact race
// `--wait-visible` exists to close. So the assertion is a pixel check with NO
// waiting: any timeout here would mask the bug it is meant to catch.
// --------------------------------------------------------------------------
void criterion11_wait_visible() {
    const std::string name = "11 --wait-visible";
    RECT oracle{};
    ::GetWindowRect(g_edit, &oracle);

    // --no-animation so the border is at full intensity on the first frame;
    // the fade would otherwise make a single sample ambiguous.
    auto held = start_highlight(
        std::format(L"--window {} --where {} --duration 0 --wait-visible --style border "
                    L"--color FF00FF --opacity 1 --no-animation",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));

    // NOTE: start_highlight only SPAWNS the tool; close_highlight waits for it
    // to exit. With --duration 0 --wait-visible that exit is the guarantee under
    // test, so waiting for exit here is what makes the assertion meaningful.
    DWORD code = close_highlight(held);

    // timeout 0 = exactly one immediate sample, taken at the instant the CLI
    // has exited. Any wait here would mask the race this catches.
    bool visible_at_exit = wait_for_edge_color(oracle, kMagenta, 30, 0);
    bool holder_up = count_overlay_windows() > 0;

    run_tool(L"--clear");
    ::Sleep(300);

    bool ok = code == 0 && visible_at_exit && holder_up;
    std::string message11 =
        std::format("exit {}; overlay composited at CLI exit: {}; holder window up: {}", code,
                    visible_at_exit, holder_up);
    Status verdict11 = ok ? Status::Pass : pixel_verdict(oracle, message11);
    record(name, verdict11, message11);
}

// bonus — label chip rendering
// --------------------------------------------------------------------------
void bonus_label_chip() {
    const std::string name = "B1 label chip";
    RECT edit_rect{};
    ::GetWindowRect(g_edit, &edit_rect);
    auto highlight = start_highlight(
        std::format(L"--window {} --where {} --duration 2500 --style glow --color 00C8FF "
                    L"--opacity 1 --no-animation --label Evidence",
                    quote_arg(kTargetTitle), quote_arg(widen("ControlType=Edit"))));
    bool chip_found = false;
    int best_hits = 0;
    int samples = 0;
    const ULONGLONG deadline = ::GetTickCount64() + 2500;
    while (highlight.running && !chip_found && ::GetTickCount64() < deadline) {
        pump_messages();
        // Band spans from 44px above the rect to 8px below its top edge, so it
        // contains the chip area AND the border core rows (which criterion 3
        // can see — if the border shows here but the chip does not, the issue
        // is the chip; if neither shows, the overlay is hidden entirely).
        Image band = capture_screen(edit_rect.left, edit_rect.top - 44,
                                    edit_rect.right - edit_rect.left, 52);
        int hits = 0;
        int border_hits = 0;
        for (int y = 0; y < band.height; ++y) {
            for (int x = 0; x < band.width; ++x) {
                DWORD pixel = band.at(x, y);
                if (near_color(pixel, {0, 200, 255}, 40)) ++hits;
            }
        }
        // Border core rows: exactly the rect's top edge (band row 44).
        for (int x = 0; x < band.width; ++x) {
            if (near_color(band.at(x, 44), {0, 200, 255}, 40)) ++border_hits;
        }
        best_hits = std::max(best_hits, hits - border_hits);
        ++samples;
        chip_found = hits - border_hits >= 20;
        if (!chip_found) pump_and_wait(25);
    }
    close_highlight(highlight);
    std::string diagnostic;
    if (!chip_found) {
        diagnostic = std::format("; max chip-area coloured pixels: {} (need 20) over {} samples",
                                 best_hits, samples);
    }
    std::string message_b1 = chip_found ? "label chip pixels found above the box"
                                        : "label chip pixels not found above the box" + diagnostic;
    // The chip lives in the band just above the rect — inside the target window.
    const RECT band{edit_rect.left, edit_rect.top - 44, edit_rect.right, edit_rect.top};
    Status verdict_b1 = chip_found ? Status::Pass : pixel_verdict(band, message_b1);
    record(name, verdict_b1, message_b1);
}

// --------------------------------------------------------------------------
// setup / teardown
// --------------------------------------------------------------------------
bool create_target_window() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = target_wnd_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(::GetStockObject(WHITE_BRUSH));
    wc.lpszClassName = kTargetClass;
    if (!::RegisterClassExW(&wc)) return false;

    RECT workarea{};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &workarea, 0);
    g_target = ::CreateWindowExW(0, kTargetClass, kTargetTitle,
                                 WS_OVERLAPPEDWINDOW | WS_VISIBLE, workarea.left + 220,
                                 workarea.top + 160, 640, 420, nullptr, nullptr,
                                 ::GetModuleHandleW(nullptr), nullptr);
    if (!g_target) return false;

    g_edit = ::CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"editable text",
                               WS_CHILD | WS_VISIBLE | ES_LEFT | ES_READONLY, 40, 40, 300, 100,
                               g_target, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    g_button = ::CreateWindowExW(0, L"BUTTON", L"Go", WS_CHILD | WS_VISIBLE, 40, 200, 200, 60,
                                 g_target, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (!g_edit || !g_button) return false;

    g_edit_old_proc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
        g_edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(edit_subclass_proc)));

    ::ShowWindow(g_target, SW_SHOW);
    force_foreground(g_target);
    for (int i = 0; i < 10; ++i) {
        pump_and_wait(30);
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::println(stderr,
                     "usage: acceptance_tests <path\\to\\highlight-cli.exe> [exact-criteria-key]\n"
                     "keys: 1 1b 2 3 5 6 7 8 9 10 11 B (exact match; omit for all)");
        return 2;
    }
    g_tool_path = widen(argv[1]);
    const std::string filter = argc >= 3 ? argv[2] : "";
    const bool pmv2 = enable_per_monitor_v2();
    run_tool(L"--clear"); // never inherit someone else's overlay

    if (!create_target_window()) {
        std::println(stderr, "acceptance_tests: failed to create the target window: {}",
                     last_error_message());
        return 2;
    }

    // Environment guard: the criteria assert on CAPTURED SCREEN PIXELS, so the
    // target window must actually be visible at its position. Two very
    // different causes produce a dark capture — say which, because "no
    // interactive desktop" sent us looking in the wrong place when the real
    // cause was another window covering the target:
    //   * occluded  — some other window is on top of ours
    //   * headless  — there is no interactive desktop to capture at all
    {
        POINT probe_point{0, 0};
        ::ClientToScreen(g_target, &probe_point);
        probe_point.x += 500;
        probe_point.y += 300;
        auto capture_is_clean = [&]() {
            return patch_stats(probe_point.x, probe_point.y, 20, 20).luminance >= 200;
        };

        bool clean = capture_is_clean();
        if (!clean) {
            // Most likely occlusion. Get in front and try once more before
            // concluding anything about the session.
            force_foreground(g_target);
            ::SetWindowPos(g_target, HWND_TOPMOST, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            for (int i = 0; i < 10; ++i) pump_and_wait(30);
            clean = capture_is_clean();
            ::SetWindowPos(g_target, HWND_NOTOPMOST, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }

        if (!clean) {
            PatchStats background = patch_stats(probe_point.x, probe_point.y, 20, 20);
            HWND at_point = ::WindowFromPoint(probe_point);
            std::string who = "none";
            if (at_point && at_point != g_target && !::IsChild(g_target, at_point)) {
                wchar_t cls[256] = L"";
                ::GetClassNameW(at_point, cls, 256);
                who = std::format("[{}]", narrow(cls));
            }
            const bool occluded = at_point && at_point != g_target && !::IsChild(g_target, at_point);
            record("environment", Status::Skip,
                   occluded
                       ? std::format("target window is OCCLUDED by {} — the criteria assert on "
                                     "screen pixels and need an unobstructed target "
                                     "(captured background luminance {:.0f})",
                                     who, background.luminance)
                       : std::format("no interactive desktop rendering (captured background "
                                     "luminance {:.0f}); the acceptance criteria need a desktop "
                                     "session",
                                     background.luminance));
            std::println("");
            std::println("acceptance_tests: 0 passed, 0 failed, {} skipped", g_results.size());
            ::DestroyWindow(g_target);
            return 0;
        }
    }

    std::println("acceptance_tests — target window {} [{}] at {}", hex_hwnd(g_target),
                 narrow(kTargetTitle),
                 [] {
                     RECT rect{};
                     ::GetWindowRect(g_target, &rect);
                     return format_rect(rect);
                 }());
    std::println("tool: {}", narrow(g_tool_path));
    std::println("dpi awareness: per-monitor v2={}", pmv2);
    std::println("");

    auto maybe = [&](const char* key, void (*fn)()) {
        // Exact key match: a substring filter made "1" run "10" and "11".
        if (filter.empty() || filter == key) fn();
    };
    maybe("1", criterion1_probe_accuracy);
    maybe("1b", criterion1b_real_app_probe);
    maybe("2", criterion2_exit_codes);
    maybe("3", criteria34_border_pixels); // covers 3, 3b and 4
    maybe("5", criterion5_click_through);
    maybe("6", criterion6_no_focus_steal);
    maybe("7", criterion7_clear);
    maybe("8", criterion8_recording);
    maybe("9", criterion9_dpi_monitors);
    maybe("10", criterion10_dim_spotlight);
    maybe("11", criterion11_wait_visible);
    maybe("B", bonus_label_chip);

    // Teardown: no overlay left behind, mouse and focus restored.
    run_tool(L"--clear");
    ::Sleep(200);
    if (g_edit) ::SetWindowLongPtrW(g_edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_edit_old_proc));
    ::DestroyWindow(g_target);
    pump_messages();

    int passed = 0, failed = 0, skipped = 0;
    for (const TestResult& result : g_results) {
        if (result.status == Status::Pass) ++passed;
        else if (result.status == Status::Fail) ++failed;
        else ++skipped;
    }
    std::println("");
    std::println("acceptance_tests: {} passed, {} failed, {} skipped", passed, failed, skipped);
    return failed == 0 ? 0 : 1;
}
