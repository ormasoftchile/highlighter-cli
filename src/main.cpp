// main.cpp — CLI parsing + process lifecycle for highlight-cli.
//
//   highlight-cli --window <regex> --where <selector> --duration <ms>
//                 [--style <s>] [--label <text>] [--color RRGGBB] [--opacity 0..1]
//                 [--rect x,y,w,h] [--no-animation] [--pulse]
//   highlight-cli --window <regex> --where <selector> --probe [--json]
//   highlight-cli --clear
//
// Exit codes: 0 ok | 2 bad arguments | 3 no window matched |
//             4 window matched but no element matched | 5 rendering/runtime failure.
#include "common.h"
#include "locator.h"
#include "overlay.h"
#include "render.h"
#include "selector.h"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace hl;

// Temporary lifecycle tracing (enabled via HLC_LOG=<path>): settles "where did
// the process go" questions in one run instead of one guess per rebuild.
std::FILE* g_log = nullptr;
void log_line(const std::string& text) {
    if (!g_log) return;
    std::fprintf(g_log, "[%llu] %s\n", static_cast<unsigned long long>(::GetTickCount64()),
                 text.c_str());
    std::fflush(g_log);
}

std::string json_escape_utf8(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20)
                out += std::format("\\u{:04x}", static_cast<unsigned char>(ch));
            else
                out.push_back(ch);
        }
    }
    return out;
}

void print_usage(std::FILE* out) {
    std::println(out,
                 "highlight-cli — scriptable highlight overlay for Windows windows\n"
                 "\n"
                 "usage:\n"
                 "  highlight-cli --window <regex> --where <selector> --duration <ms>\n"
                 "                [--style border|glow|dim|spotlight] [--label <text>]\n"
                 "                [--color RRGGBB] [--opacity 0..1] [--rect x,y,w,h]\n"
                 "                [--no-animation] [--pulse] [--wait-visible]\n"
                 "  highlight-cli --window <regex> --where <selector> --probe [--json]\n"
                 "  highlight-cli --rect x,y,w,h --probe [--json]\n"
                 "  highlight-cli --clear\n"
                 "\n"
                 "options:\n"
                 "  --window <regex>   match a visible top-level window by title or class\n"
                 "  --where <selector> resolve a descendant element (see README)\n"
                 "  --duration <ms>    highlight lifetime; 0 = leave up until --clear\n"
                 "  --style <s>        border | glow (default) | dim | spotlight\n"
                 "  --label <text>     chip drawn just above the box\n"
                 "  --color <RRGGBB>   highlight colour (default: Windows accent colour)\n"
                 "  --opacity <0..1>   global opacity\n"
                 "  --rect <x,y,w,h>   explicit rectangle in physical pixels; bypasses\n"
                 "                     selector resolution entirely\n"
                 "  --probe            resolve only, print the rectangle and exit\n"
                 "  --json             machine-readable output for --probe\n"
                 "  --clear            remove any highlight this tool is showing\n"
                 "  --no-animation     disable fade in/out and pulse\n"
                 "  --pulse            gentle pulsing of the border/glow\n"
                 "  --wait-visible     return only once the overlay is composited;\n"
                 "                     guards --duration 0 against racing a screenshot and\n"
                 "                     verifies composition on blocking draws\n"
                 "  --wait-visible-timeout <ms>\n"
                 "                     bound for the --wait-visible check (default 5000)\n"
                 "\n"
                 "exit codes: 0 ok | 2 bad arguments | 3 no window matched |\n"
                 "            4 no element matched | 5 rendering/runtime failure");
}

struct CliOptions {
    std::wstring window_pattern;
    std::optional<std::string> selector;
    std::optional<RECT> rect;
    std::optional<int> duration_ms;
    Style style = Style::Glow;
    std::uint32_t color = theme_accent_color();
    float opacity = 1.0f;
    std::wstring label;
    bool probe = false;
    bool json = false;
    bool clear = false;
    bool help = false;
    bool animation = true;
    bool pulse = false;
    bool wait_visible = false;
    int wait_visible_timeout_ms = 5000;
    bool internal_hold = false;
};

bool parse_int(const std::wstring& text, long* out) {
    wchar_t* end = nullptr;
    long value = std::wcstol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != L'\0') return false;
    *out = value;
    return true;
}

bool parse_float(const std::wstring& text, float* out) {
    wchar_t* end = nullptr;
    float value = std::wcstof(text.c_str(), &end);
    if (end == text.c_str() || *end != L'\0') return false;
    *out = value;
    return true;
}

bool parse_rect(const std::wstring& text, RECT* out) {
    long values[4] = {0, 0, 0, 0};
    size_t start = 0;
    for (int i = 0; i < 4; ++i) {
        size_t comma = text.find(L',', start);
        std::wstring part = text.substr(start, comma == std::wstring::npos ? comma : comma - start);
        if (part.empty() || !parse_int(part, &values[i])) return false;
        if (comma == std::wstring::npos) {
            if (i != 3) return false;
            break;
        }
        start = comma + 1;
    }
    if (values[2] <= 0 || values[3] <= 0) return false;
    out->left = values[0];
    out->top = values[1];
    out->right = values[0] + values[2];
    out->bottom = values[1] + values[3];
    return true;
}

bool parse_color(const std::wstring& text, std::uint32_t* out) {
    std::wstring hex = text;
    if (!hex.empty() && hex[0] == L'#') hex.erase(0, 1);
    if (hex.size() != 6) return false;
    wchar_t* end = nullptr;
    unsigned long value = std::wcstoul(hex.c_str(), &end, 16);
    if (end == hex.c_str() || *end != L'\0') return false;
    *out = static_cast<std::uint32_t>(value & 0xFFFFFF);
    return true;
}

bool parse_style(const std::wstring& text, Style* out) {
    std::wstring lower = text;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
    if (lower == L"border") *out = Style::Border;
    else if (lower == L"glow") *out = Style::Glow;
    else if (lower == L"dim") *out = Style::Dim;
    else if (lower == L"spotlight") *out = Style::Spotlight;
    else return false;
    return true;
}

Result<CliOptions> parse_arguments(int argc, wchar_t** argv) {
    CliOptions options;
    std::vector<std::wstring> positional;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            options.help = true;
            continue;
        }
        if (arg == L"--probe") { options.probe = true; continue; }
        if (arg == L"--json") { options.json = true; continue; }
        if (arg == L"--clear") { options.clear = true; continue; }
        if (arg == L"--no-animation") { options.animation = false; continue; }
        if (arg == L"--pulse") { options.pulse = true; continue; }
        if (arg == L"--wait-visible") { options.wait_visible = true; continue; }
        if (arg == L"--internal-hold") { options.internal_hold = true; continue; }

        if (arg.rfind(L"--", 0) != 0) {
            positional.push_back(arg);
            continue;
        }

        std::wstring name = arg;
        std::wstring inline_value;
        bool has_inline = false;
        size_t equals = arg.find(L'=');
        if (equals != std::wstring::npos) {
            inline_value = arg.substr(equals + 1);
            name = arg.substr(0, equals);
            has_inline = true;
        }

        auto need_value = [&](std::wstring* out) -> Result<void> {
            if (has_inline) {
                *out = inline_value;
                return {};
            }
            if (i + 1 >= argc) {
                return error(ExitCode::BadArgs,
                             std::format("option {} requires a value", narrow(name)));
            }
            *out = argv[++i];
            return {};
        };

        std::wstring value;
        if (name == L"--window") {
            if (auto r = need_value(&options.window_pattern); !r) return error(r.error().code, r.error().message);
        } else if (name == L"--where") {
            if (auto r = need_value(&value); !r) return error(r.error().code, r.error().message);
            options.selector = narrow(value);
        } else if (name == L"--label") {
            if (auto r = need_value(&options.label); !r) return error(r.error().code, r.error().message);
        } else if (name == L"--duration") {
            if (auto r = need_value(&value); !r) return error(r.error().code, r.error().message);
            long duration = 0;
            if (!parse_int(value, &duration) || duration < 0 || duration > 86'400'000) {
                return error(ExitCode::BadArgs,
                             std::format("--duration expects a non-negative number of ms, got '{}'",
                                         narrow(value)));
            }
            options.duration_ms = static_cast<int>(duration);
        } else if (name == L"--wait-visible-timeout") {
            if (auto r = need_value(&value); !r) return error(r.error().code, r.error().message);
            long timeout = 0;
            if (!parse_int(value, &timeout) || timeout < 0 || timeout > 600'000) {
                return error(ExitCode::BadArgs,
                             std::format("--wait-visible-timeout expects a number of ms (0..600000), "
                                         "got '{}'",
                                         narrow(value)));
            }
            options.wait_visible_timeout_ms = static_cast<int>(timeout);
        } else if (name == L"--style") {
            if (auto r = need_value(&value); !r) return error(r.error().code, r.error().message);
            if (!parse_style(value, &options.style)) {
                return error(ExitCode::BadArgs,
                             std::format("--style expects border|glow|dim|spotlight, got '{}'",
                                         narrow(value)));
            }
        } else if (name == L"--color") {
            if (auto r = need_value(&value); !r) return error(r.error().code, r.error().message);
            if (!parse_color(value, &options.color)) {
                return error(ExitCode::BadArgs,
                             std::format("--color expects 6 hex digits RRGGBB, got '{}'",
                                         narrow(value)));
            }
        } else if (name == L"--opacity") {
            if (auto r = need_value(&value); !r) return error(r.error().code, r.error().message);
            if (!parse_float(value, &options.opacity) || options.opacity < 0.0f ||
                options.opacity > 1.0f) {
                return error(ExitCode::BadArgs,
                             std::format("--opacity expects a value between 0 and 1, got '{}'",
                                         narrow(value)));
            }
        } else if (name == L"--rect") {
            if (auto r = need_value(&value); !r) return error(r.error().code, r.error().message);
            RECT rect{};
            if (!parse_rect(value, &rect)) {
                return error(ExitCode::BadArgs,
                             std::format("--rect expects x,y,w,h with w,h > 0, got '{}'",
                                         narrow(value)));
            }
            options.rect = rect;
        } else {
            return error(ExitCode::BadArgs, std::format("unknown option '{}'", narrow(name)));
        }
    }

    if (!positional.empty()) {
        return error(ExitCode::BadArgs,
                     std::format("unexpected argument '{}'", narrow(positional.front())));
    }
    return options;
}

int report_error(const Error& failure, bool json, const char* kind_override = nullptr) {
    const char* kind = kind_override ? kind_override : exit_code_kind(failure.code);
    std::println(stderr, "highlight-cli: error: [{}] {}", kind, failure.message);
    if (json) {
        std::println("{{\"ok\":false,\"error\":{{\"code\":{},\"kind\":\"{}\",\"message\":\"{}\"}}}}",
                     static_cast<int>(failure.code), kind, json_escape_utf8(failure.message));
    }
    return static_cast<int>(failure.code);
}

int report_error(const std::unexpected<Error>& failure, bool json,
                 const char* kind_override = nullptr) {
    return report_error(failure.error(), json, kind_override);
}

// Everything resolution produces, whichever mode consumes it.
struct ResolvedTarget {
    RECT rect{};
    bool have_window = false;
    WindowInfo window;
    bool have_element = false;
    ElementInfo element;
    std::vector<StepStat> steps;
    std::string selector_source;
    bool from_rect_option = false;
};

Result<ResolvedTarget> resolve_target(const CliOptions& cli, UiaSession& session) {
    ResolvedTarget out;

    if (cli.rect) {
        // Escape hatch: --rect bypasses resolution entirely.
        out.rect = *cli.rect;
        out.from_rect_option = true;
        return out;
    }

    if (!cli.selector || cli.selector->empty()) {
        return error(ExitCode::BadArgs,
                     "either --where <selector> or --rect x,y,w,h is required");
    }

    Selector selector;
    auto parsed = parse_selector(*cli.selector);
    if (!parsed) return error(parsed.error().code, parsed.error().message);
    selector = std::move(*parsed);
    out.selector_source = selector.source;

    if (cli.window_pattern.empty()) {
        return error(ExitCode::BadArgs, "--window <regex> is required unless --rect is given");
    }

    auto window = session.find_window(cli.window_pattern);
    if (!window) return error(window.error().code, window.error().message);
    out.have_window = true;
    out.window = *window;

    auto resolution = session.resolve(*window, selector);
    if (!resolution) return error(resolution.error().code, resolution.error().message);
    out.have_element = true;
    out.element = resolution->element;
    out.steps = resolution->steps;
    out.rect = resolution->element.rect;
    return out;
}

std::string probe_json(const ResolvedTarget& target) {
    std::string out = "{";
    out += R"("ok":true,"mode":"probe",)";
    out += std::format("\"selector\":\"{}\",", json_escape_utf8(target.selector_source));
    out += std::format("\"window\":{},",
                       target.have_window ? format_window_json(target.window) : std::string("null"));
    out += std::format("\"element\":{},",
                       target.have_element ? format_element_json(target.element)
                                           : std::string("null"));
    out += std::format("\"rect\":{},", format_rect_json(target.rect));
    out += std::format("\"rect_uia_raw\":{},", format_rect_json(target.element.rect_uia_raw));
    out += std::format("\"rect_logical\":{},", format_rect_json(target.element.rect_logical));
    out += "\"steps\":[";
    for (size_t i = 0; i < target.steps.size(); ++i) {
        const StepStat& stat = target.steps[i];
        if (i) out += ",";
        out += std::format(R"({{"index":{},"description":"{}","matched":{}}})", stat.step_index,
                           json_escape_utf8(stat.description), stat.matched);
    }
    out += "]";
    out += "}";
    return out;
}

void print_probe_human(const ResolvedTarget& target) {
    if (target.from_rect_option) {
        std::println("rect:    {} (physical pixels, from --rect)", format_rect(target.rect));
        return;
    }
    std::println("window:  \"{}\" [{}] hwnd={} pid={} dpi={}", narrow(target.window.title),
                 narrow(target.window.class_name), hex_hwnd(target.window.hwnd),
                 target.window.process_id, target.window.dpi);
    std::println("element: {} \"{}\" AutomationId=\"{}\" ClassName=\"{}\" enabled={} offscreen={}",
                 narrow(control_type_name(target.element.control_type_id)),
                 narrow(target.element.name), narrow(target.element.automation_id),
                 narrow(target.element.class_name), target.element.is_enabled ? "true" : "false",
                 target.element.is_offscreen ? "true" : "false");
    std::println("rect:    {} (physical pixels)", format_rect(target.rect));
    std::println("uia raw: {} | logical view: {} | converted: {}",
                 format_rect(target.element.rect_uia_raw), format_rect(target.element.rect_logical),
                 target.element.rect_converted ? "true" : "false");
    std::println("steps:   {}", describe_steps(target.steps));
}

std::wstring executable_path() {
    std::wstring path(512, L'\0');
    DWORD length = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length > 0 ? length : 0);
    return path;
}

// --duration 0: the CLI must return immediately while the highlight lives on
// until --clear. A process's windows die with the process, so the overlay is
// hosted by a detached holder process spawned here.
Result<void> spawn_holder(const OverlayConfig& config) {
    std::wstring exe = executable_path();
    std::wstring command_line = L"\"" + exe + L"\" " + build_holder_arguments(config);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};

    std::wstring mutable_command = command_line; // CreateProcessW may modify the buffer
    if (!::CreateProcessW(exe.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
                          DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &startup,
                          &process)) {
        return error(ExitCode::Runtime,
                     std::format("failed to spawn background holder: {}",
                                 last_error_message()));
    }
    ::CloseHandle(process.hThread);
    ::CloseHandle(process.hProcess);
    return {};
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (const char* log_path = std::getenv("HLC_LOG")) {
        g_log = std::fopen(log_path, "a");
        log_line("---- tool start ----");
    }
    enable_per_monitor_v2();

    auto parsed = parse_arguments(argc, argv);
    if (!parsed) {
        // Parse failures honour --json too: pre-scan so a harness can parse the
        // error even when the option that broke was the last one.
        bool json_hint = false;
        for (int i = 1; i < argc; ++i)
            if (std::wcscmp(argv[i], L"--json") == 0) json_hint = true;
        log_line("parse failed: " + parsed.error().message);
        report_error(parsed.error(), json_hint);
        std::println(stderr, "try 'highlight-cli --help'");
        return static_cast<int>(ExitCode::BadArgs);
    }
    const CliOptions& cli = *parsed;
    log_line(std::format("parsed: window='{}' selector='{}' duration={} style={} rect={} probe={} "
                         "json={} hold={}",
                         narrow(cli.window_pattern), cli.selector.value_or(""),
                         cli.duration_ms.value_or(-1), static_cast<int>(cli.style),
                         cli.rect ? format_rect(*cli.rect) : "-", cli.probe, cli.json,
                         cli.internal_hold));

    if (cli.help) {
        print_usage(stdout);
        return 0;
    }

    if (cli.clear) {
        if (cli.probe || cli.selector || cli.rect || cli.duration_ms || !cli.window_pattern.empty() ||
            !cli.label.empty()) {
            return report_error(
                error(ExitCode::BadArgs, "--clear takes no other arguments"), cli.json);
        }
        clear_all_overlays();
        return 0;
    }

    if (cli.internal_hold) {
        // Internal: spawned by --duration 0. Shows the overlay until --clear.
        if (!cli.rect) {
            return report_error(error(ExitCode::BadArgs, "internal-hold requires --rect"), cli.json);
        }
        OverlayConfig config;
        config.target = *cli.rect;
        config.style = cli.style;
        config.color = cli.color;
        config.opacity = cli.opacity;
        config.label = cli.label;
        config.animate = cli.animation;
        config.pulse = cli.pulse;
        config.duration_ms = std::nullopt;
        return run_overlay(config);
    }

    ComApartment apartment;
    if (!apartment.ok()) {
        return report_error(error(ExitCode::Runtime, "COM initialization failed"), cli.json);
    }
    log_line("com init ok");

    UiaSession session;
    // --rect bypasses UIA entirely, so only initialize when resolution runs.
    if (!cli.rect) {
        auto init = session.init();
        if (!init) return report_error(init.error(), cli.json);
        log_line("uia session init ok");
    }

    if (!cli.rect && !cli.window_pattern.empty()) {
        auto window = session.find_window(cli.window_pattern);
        log_line(window ? std::format("find_window ok: {}", hex_hwnd(window->hwnd))
                        : "find_window failed: " + window.error().message);
    }

    auto target = resolve_target(cli, session);
    if (!target) {
        log_line("resolve failed: " + target.error().message);
        return report_error(target.error(), cli.json);
    }
    log_line(std::format("resolved rect {}", format_rect(target->rect)));

    if (cli.probe) {
        if (cli.json) {
            std::println("{}", probe_json(*target));
        } else {
            print_probe_human(*target);
        }
        return 0;
    }

    if (!cli.duration_ms) {
        return report_error(error(ExitCode::BadArgs,
                                 "--duration <ms> is required (use 0 to leave the highlight up "
                                 "until --clear)"),
                            cli.json);
    }

    OverlayConfig config;
    config.target = target->rect;
    config.style = cli.style;
    config.color = cli.color;
    config.opacity = cli.opacity;
    config.label = cli.label;
    config.animate = cli.animation;
    config.pulse = cli.pulse;

    if (*cli.duration_ms == 0) {
        // --wait-visible: the holder owns the window and is spawned detached, so
        // returning before it has composited would race the caller's next
        // screenshot. Fail loudly instead of letting a capture silently miss
        // the highlight. The timeout keeps exit code 5 (pinned public API) but
        // is distinguishable via kind:"wait-visible-timeout" in --json errors.
        auto spawned = spawn_holder(config);
        if (!spawned) return report_error(spawned.error(), cli.json);
        if (cli.wait_visible &&
            !wait_for_overlay_visible(cli.wait_visible_timeout_ms)) {
            return report_error(
                error(ExitCode::Runtime,
                      std::format("overlay did not become composited within {}ms (--wait-visible)",
                                  cli.wait_visible_timeout_ms)),
                cli.json, "wait-visible-timeout");
        }
        return 0;
    }

    // Blocking draw: the highlight runs its full duration in this process.
    // --wait-visible additionally verifies the overlay was actually composited
    // during the run — "return only once the overlay is composited" also means
    // never claiming success for a frame that never landed.
    config.duration_ms = *cli.duration_ms;
    bool composited = false;
    int code = run_overlay(config, &composited);
    if (code == 0 && cli.wait_visible && !composited) {
        return report_error(
            error(ExitCode::Runtime,
                  "overlay was never composited during the run (--wait-visible)"),
            cli.json, "not-composited");
    }
    return code;
}
