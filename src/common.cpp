#include "common.h"

#include <oleauto.h>

#include <cstdio>
#include <cwchar>

namespace hl {

const char* exit_code_kind(ExitCode code) {
    switch (code) {
    case ExitCode::Ok: return "ok";
    case ExitCode::BadArgs: return "bad-arguments";
    case ExitCode::NoWindow: return "no-window";
    case ExitCode::NoElement: return "no-element";
    case ExitCode::Runtime: return "runtime-failure";
    }
    return "runtime-failure";
}

std::string narrow(std::wstring_view text) {
    if (text.empty()) return {};
    int needed = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                          needed, nullptr, nullptr);
    return out;
}

std::wstring widen(std::string_view text) {
    if (text.empty()) return {};
    int needed = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                          needed);
    return out;
}

std::string last_error_message(DWORD error_code) {
    wchar_t* buffer = nullptr;
    DWORD len = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, error_code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::string message;
    if (len && buffer) {
        std::wstring_view view(buffer, len);
        while (!view.empty() && (view.back() == L'\r' || view.back() == L'\n' || view.back() == L' '))
            view.remove_suffix(1);
        message = narrow(view);
    } else {
        message = "unknown error";
    }
    if (buffer) ::LocalFree(buffer);
    return message + " (error " + std::to_string(error_code) + ")";
}

std::string format_rect(const RECT& rect) {
    return std::format("{},{},{}x{}", rect.left, rect.top, rect.right - rect.left,
                       rect.bottom - rect.top);
}

std::string format_rect_json(const RECT& rect) {
    return std::format(R"({{"x":{},"y":{},"width":{},"height":{}}})", rect.left, rect.top,
                       rect.right - rect.left, rect.bottom - rect.top);
}

std::string hex_hwnd(HWND hwnd) {
    return std::format("0x{:016X}", static_cast<uintptr_t>(reinterpret_cast<uintptr_t>(hwnd)));
}

bool enable_per_monitor_v2() {
    // Windows 10 1703+: exact PMv2.
    if (::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        return true;
    }
    // Windows 8.1+ fallback: per-monitor (V1) — still physical coordinates.
    using SetProcessDpiAwarenessFn = HRESULT(STDAPICALLTYPE*)(int);
    if (HMODULE shcore = ::GetModuleHandleW(L"shcore.dll")) {
        if (auto fn = reinterpret_cast<SetProcessDpiAwarenessFn>(
                ::GetProcAddress(shcore, "SetProcessDpiAwareness"))) {
            if (SUCCEEDED(fn(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) return true;
        }
    }
    // Last resort: system DPI aware. The window will be virtualized on scaled
    // displays — the README documents this as an unsupported configuration.
    return ::SetProcessDPIAware() != FALSE;
}

RECT virtual_screen_rect() {
    RECT rect{::GetSystemMetrics(SM_XVIRTUALSCREEN), ::GetSystemMetrics(SM_YVIRTUALSCREEN), 0, 0};
    rect.right = rect.left + ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    rect.bottom = rect.top + ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return rect;
}

ComApartment::ComApartment() {
    HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    constexpr HRESULT kChangedMode = static_cast<HRESULT>(0x80010106L); // RPC_E_CHANGEDMODE
    if (SUCCEEDED(hr)) {
        ok_ = true;
        uninit_ = true;
    } else if (hr == kChangedMode) {
        // Already initialized with a different model; UIA works from either.
        ok_ = true;
        uninit_ = false;
    } else {
        ok_ = false;
        uninit_ = false;
    }
}

ComApartment::~ComApartment() {
    if (uninit_) ::CoUninitialize();
}

} // namespace hl
