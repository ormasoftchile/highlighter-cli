// common.h — shared error handling, string conversion, COM/DPI RAII.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <oleauto.h> // BSTR + SysStringLen; WIN32_LEAN_AND_MEAN skips this

#include <cstdint>
#include <expected>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace hl {

// Exit codes are part of the CLI contract — do not renumber.
enum class ExitCode : int {
    Ok = 0,
    BadArgs = 2,   // bad arguments
    NoWindow = 3,  // no top-level window matched --window
    NoElement = 4, // window matched but no element matched --where
    Runtime = 5,   // rendering / COM / internal failure
};

// Stable machine-readable token used in --probe --json error output.
const char* exit_code_kind(ExitCode code);

struct Error {
    ExitCode code = ExitCode::Runtime;
    std::string message;
};

template <typename T>
using Result = std::expected<T, Error>;

// Returns an error in a form that converts to any Result<T> via
// std::expected's unexpected constructor: `return error(...)`.
inline std::unexpected<Error> error(ExitCode code, std::string message) {
    return std::unexpected<Error>(Error{code, std::move(message)});
}

// --- strings (UTF-8 is the internal text encoding, UTF-16 at the Win32 edge) --
std::string narrow(std::wstring_view text);
std::wstring widen(std::string_view text);
std::string last_error_message(DWORD error_code = ::GetLastError());

// --- misc formatting --------------------------------------------------------
std::string format_rect(const RECT& rect);
std::string format_rect_json(const RECT& rect);
std::string hex_hwnd(HWND hwnd);

// Window class of the overlay window. --window never matches it and --clear
// targets it, so it lives in one place for both sides to agree on.
inline constexpr wchar_t kOverlayWindowClassName[] = L"highlight_cli_overlay_wnd";

// --- process-wide setup -----------------------------------------------------

// Declares Per-Monitor V2 DPI awareness. UIA reports physical pixels; window
// creation must agree or the box lands in the wrong place on scaled monitors.
// Returns true when PMv2 (or at least per-monitor) awareness is active.
bool enable_per_monitor_v2();

// Virtual screen bounds in physical pixels (multi-monitor aware).
RECT virtual_screen_rect();

// COM apartment guard (STA). Initialized once per process entry point.
class ComApartment {
public:
    ComApartment();
    ~ComApartment();
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;
    bool ok() const { return ok_; }

private:
    bool ok_ = false;
    bool uninit_ = false;
};

// Minimal move-only BSTR owner (COM string lifetime; a leak here hangs the
// process, so never pass bare BSTRs around).
class UniqueBstr {
public:
    UniqueBstr() = default;
    explicit UniqueBstr(BSTR value) : value_(value) {}
    ~UniqueBstr() { reset(); }
    UniqueBstr(const UniqueBstr&) = delete;
    UniqueBstr& operator=(const UniqueBstr&) = delete;
    UniqueBstr(UniqueBstr&& other) noexcept : value_(other.value_) { other.value_ = nullptr; }
    UniqueBstr& operator=(UniqueBstr&& other) noexcept {
        if (this != &other) {
            reset();
            value_ = other.value_;
            other.value_ = nullptr;
        }
        return *this;
    }
    void reset(BSTR value = nullptr) {
        if (value_) ::SysFreeString(value_);
        value_ = value;
    }
    // For out-params: `SysStringLen(b.put())`-style APIs write into storage.
    BSTR* put() {
        reset();
        return &value_;
    }
    BSTR get() const { return value_; }
    std::wstring_view view() const {
        return value_ ? std::wstring_view(value_, ::SysStringLen(value_)) : std::wstring_view{};
    }

private:
    BSTR value_ = nullptr;
};

} // namespace hl
