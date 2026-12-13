// contract_tests — pins the CLI surface (P1).
//
// The acceptance suite exercises BEHAVIOUR; this suite exercises the ARGV
// CONTRACT. An external consumer (a proof/demo-video harness) builds these
// exact argument forms and pins them byte-identically on its side
// (nativeHighlightArgs, mirrored in two harnesses). Flag names and exit codes
// are public API: if a form here stops returning the pinned exit code, the
// consumer breaks — that is a failure of THIS test, before anything else.
//
// The canonical resolvable target is the desktop's own list view
// ("Program Manager" / ControlType=List && AutomationId=1): it exists on every
// interactive Windows session, so the suite needs no fixture window.
//
//   usage: contract_tests <path\to\highlight-cli.exe>

#include "common.h"

#include <format>
#include <print>
#include <string>
#include <vector>

using namespace hl;

namespace {

// --------------------------------------------------------------------------
// minimal test framework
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
    std::println("{}  {:<44} {}", tag, name, message);
}

// --------------------------------------------------------------------------
// running the tool
// --------------------------------------------------------------------------
std::wstring g_tool_path;

std::wstring quote_arg(const std::wstring& arg) {
    if (arg.find_first_of(L" \"") == std::wstring::npos) return arg;
    std::wstring escaped;
    for (wchar_t ch : arg) {
        if (ch == L'"') escaped += L'\\';
        escaped += ch;
    }
    return L"\"" + escaped + L"\"";
}

struct ToolResult {
    DWORD exit_code = static_cast<DWORD>(-1);
    std::string out;
    std::string err;
    ULONGLONG elapsed_ms = 0;
};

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

ToolResult run_tool(const std::wstring& args, int timeout_ms = 20000) {
    ToolResult result;
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    ::CreatePipe(&out_read, &out_write, &security, 0);
    ::CreatePipe(&err_read, &err_write, &security, 0);
    ::SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring command_line = quote_arg(g_tool_path) + L" " + args;
    std::wstring mutable_command = command_line;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.wShowWindow = SW_HIDE;
    startup.hStdOutput = out_write;
    startup.hStdError = err_write;

    PROCESS_INFORMATION process{};
    const ULONGLONG started = ::GetTickCount64();
    if (::CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
                          CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        const ULONGLONG deadline = started + timeout_ms;
        for (;;) {
            drain_pipe(out_read, &result.out);
            drain_pipe(err_read, &result.err);
            DWORD wait = ::MsgWaitForMultipleObjects(1, &process.hProcess, FALSE, 20,
                                                     QS_ALLINPUT);
            if (wait == WAIT_OBJECT_0) break;
            if (::GetTickCount64() > deadline) break;
        }
        drain_pipe(out_read, &result.out);
        drain_pipe(err_read, &result.err);
        DWORD code = 0;
        ::GetExitCodeProcess(process.hProcess, &code);
        result.exit_code = code;
        ::CloseHandle(process.hProcess);
        ::CloseHandle(process.hThread);
    } else {
        result.err = "failed to launch: " + last_error_message();
    }
    result.elapsed_ms = ::GetTickCount64() - started;
    if (out_write) ::CloseHandle(out_write);
    if (err_write) ::CloseHandle(err_write);
    ::CloseHandle(out_read);
    ::CloseHandle(err_read);
    return result;
}

int count_overlay_windows() {
    struct Ctx {
        int count = 0;
    } context;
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
// the pinned argv forms (the consumer's builder emits exactly these)
// --------------------------------------------------------------------------
const wchar_t* kWindow = L"Program Manager";
const char* kSelector = "ControlType=List && AutomationId=1";

void expect_exit(const std::string& name, const std::wstring& args, DWORD expected,
                 const std::string& expect_in_err = {}) {
    ToolResult result = run_tool(args);
    bool ok = result.exit_code == expected;
    std::string message = std::format("exit {} (expected {})", result.exit_code, expected);
    if (ok && !expect_in_err.empty()) {
        if (result.err.find(expect_in_err) == std::string::npos) {
            ok = false;
            message += std::format("; stderr missing '{}': '{}'", expect_in_err, result.err);
        } else {
            message += std::format("; stderr reports '{}'", expect_in_err);
        }
    }
    if (!ok && !result.err.empty()) message += std::format("; stderr: '{}'", result.err);
    record(name, ok ? Status::Pass : Status::Fail, message);
}

void form_probe_json() {
    const std::string name = "form: --probe --json --window --where";
    ToolResult result = run_tool(std::format(
        L"--probe --json --window {} --where {}", quote_arg(kWindow), quote_arg(widen(kSelector))));
    bool ok = result.exit_code == 0 && result.out.find("\"ok\":true") != std::string::npos &&
              result.out.find("\"rect\":{") != std::string::npos;
    record(name, ok ? Status::Pass : Status::Fail,
           std::format("exit {}; JSON has ok+rect: {}", result.exit_code,
                       result.out.find("\"ok\":true") != std::string::npos));
}

void form_draw_blocking() {
    const std::string name = "form: draw --window --where --style --label --wait-visible --duration";
    ToolResult result = run_tool(std::format(
        L"--window {} --where {} --style border --label contract --wait-visible --duration 300",
        quote_arg(kWindow), quote_arg(widen(kSelector))));
    // Blocking semantics: the call runs its full duration and returns 0.
    bool ok = result.exit_code == 0 && result.elapsed_ms >= 280;
    record(name, ok ? Status::Pass : Status::Fail,
           std::format("exit {}; elapsed {}ms (blocking draw should span its 300ms duration)",
                       result.exit_code, result.elapsed_ms));
}

void form_draw_nonblocking() {
    const std::string name = "form: --wait-visible --duration 0 (non-blocking)";
    const int before = count_overlay_windows();
    ToolResult result = run_tool(std::format(
        L"--window {} --where {} --wait-visible --duration 0 --style glow --color FF00FF",
        quote_arg(kWindow), quote_arg(widen(kSelector))));
    // --wait-visible guarantees the overlay is composited AT EXIT.
    const int during = count_overlay_windows();
    bool ok = result.exit_code == 0 && during > before && result.elapsed_ms < 2500;
    record(name, ok ? Status::Pass : Status::Fail,
           std::format("exit {}; overlay up at exit: {} (was {}); returned in {}ms",
                       result.exit_code, during > before, before, result.elapsed_ms));

    // --clear must reap it session-wide.
    ToolResult clear = run_tool(L"--clear");
    ::Sleep(300);
    const int after = count_overlay_windows();
    bool cleared = clear.exit_code == 0 && after <= before;
    record("form: --clear reaps the held overlay", cleared ? Status::Pass : Status::Fail,
           std::format("--clear exit {}; overlays after clear: {} (baseline {})", clear.exit_code,
                       after, before));
}

void form_rect_full_flags() {
    const std::string name = "form: --rect with the full optional-flag set";
    ToolResult result = run_tool(
        L"--rect 120,120,200,120 --style border --label rect --color 30FF60 --opacity 0.9 "
        L"--no-animation --wait-visible --duration 200");
    bool ok = result.exit_code == 0;
    record(name, ok ? Status::Pass : Status::Fail,
           std::format("exit {} (style/label/color/opacity/no-animation/wait-visible/duration "
                       "combined)",
                       result.exit_code));
}

void form_rect_nonblocking() {
    const std::string name = "form: --rect --wait-visible --duration 0";
    ToolResult result = run_tool(L"--rect 120,120,200,120 --wait-visible --duration 0");
    bool ok = result.exit_code == 0 && count_overlay_windows() > 0;
    record(name, ok ? Status::Pass : Status::Fail,
           std::format("exit {}; overlay up at exit: {}", result.exit_code,
                       count_overlay_windows() > 0));
    run_tool(L"--clear");
    ::Sleep(200);
}

void form_clear_and_help() {
    expect_exit("form: --clear (nothing to clear)", L"--clear", 0);
    expect_exit("form: --help", L"--help", 0);
}

// --------------------------------------------------------------------------
// the pinned error surface (exit codes are public API)
// --------------------------------------------------------------------------
void error_surface() {
    expect_exit("error: unknown option",
                std::format(L"--window {} --frobnicate", quote_arg(kWindow)), 2, "bad-arguments");
    expect_exit("error: bad --style", L"--rect 1,1,10,10 --style bogus --duration 10", 2,
                "bad-arguments");
    expect_exit("error: bad --opacity", L"--rect 1,1,10,10 --opacity 2 --duration 10", 2);
    expect_exit("error: bad --color", L"--rect 1,1,10,10 --color zzzzzz --duration 10", 2);
    expect_exit("error: bad --rect", L"--rect 1,2,-5,4 --duration 10", 2);
    expect_exit("error: bad --wait-visible-timeout",
                L"--rect 1,1,10,10 --wait-visible-timeout abc --duration 10", 2);
    expect_exit("error: draw without --where/--rect", L"--window x --duration 10", 2);
    // Pinned decision: form 3 of the consumer's builder is shorthand — the
    // builder always supplies --window for selector forms. --where without
    // --window stays a hard error rather than guessing a target.
    expect_exit("error: --where without --window",
                L"--where ControlType=Edit --wait-visible --duration 0", 2, "bad-arguments");
    expect_exit("error: selector parse error",
                std::format(L"--window {} --where Foo=1 --probe", quote_arg(kWindow)), 2,
                "bad-arguments");

    // exit 3 vs 4 (probe must distinguish them)
    expect_exit("error: no window matched", L"--window hl-none-zzzz --where ControlType=Edit --probe",
                3, "no-window");
    expect_exit("error: no element matched",
                std::format(L"--window {} --where AutomationId=hl-missing-zz --probe",
                            quote_arg(kWindow)),
                4, "no-element");

    // machine-readable kinds for harnesses
    ToolResult no_window = run_tool(L"--probe --json --window hl-none-zzzz --where ControlType=Edit");
    ToolResult no_element = run_tool(std::format(
        L"--probe --json --window {} --where AutomationId=hl-missing-zz", quote_arg(kWindow)));
    ToolResult bad_args = run_tool(L"--json --window x --bogus");
    bool kinds_ok = no_window.out.find("\"kind\":\"no-window\"") != std::string::npos &&
                    no_window.exit_code == 3 &&
                    no_element.out.find("\"kind\":\"no-element\"") != std::string::npos &&
                    no_element.exit_code == 4 &&
                    bad_args.out.find("\"kind\":\"bad-arguments\"") != std::string::npos &&
                    bad_args.exit_code == 2;
    record("error: --json error kinds",
           kinds_ok ? Status::Pass : Status::Fail,
           std::format("no-window/no-element/bad-arguments kinds present: {}", kinds_ok));

    // exit 5: a rendering failure. --rect outside the virtual screen cannot
    // produce an overlay at all.
    const RECT vs = virtual_screen_rect();
    ToolResult offscreen = run_tool(
        std::format(L"--rect {},{},50,50 --duration 10", vs.left - 100000, vs.top - 100000));
    record("error: rendering failure is exit 5", offscreen.exit_code == 5 ? Status::Pass : Status::Fail,
           std::format("off-screen --rect exit {} (expected 5)", offscreen.exit_code));
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::println(stderr, "usage: contract_tests <path\\to\\highlight-cli.exe>");
        return 2;
    }
    g_tool_path = widen(argv[1]);
    enable_per_monitor_v2();
    run_tool(L"--clear");

    // Environment guard: the draw forms need the overlay to actually work. A
    // tiny self-contained --rect draw is the cheapest probe of that.
    ToolResult env_probe = run_tool(L"--rect 10,10,60,40 --duration 50");
    const bool can_draw = env_probe.exit_code == 0;
    if (!can_draw) {
        record("environment", Status::Skip,
               std::format("overlay cannot render in this session (probe exit {}); draw-form "
                           "assertions are skipped, argv/error surface is still pinned",
                           env_probe.exit_code));
    }

    form_probe_json(); // probe needs UIA + window matching, not rendering
    if (can_draw) {
        form_draw_blocking();
        form_draw_nonblocking();
        form_rect_full_flags();
        form_rect_nonblocking();
    }
    form_clear_and_help();
    error_surface();

    run_tool(L"--clear");

    int passed = 0, failed = 0, skipped = 0;
    for (const TestResult& result : g_results) {
        if (result.status == Status::Pass) ++passed;
        else if (result.status == Status::Fail) ++failed;
        else ++skipped;
    }
    std::println("");
    std::println("contract_tests: {} passed, {} failed, {} skipped", passed, failed, skipped);
    return failed == 0 ? 0 : 1;
}
