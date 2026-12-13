#include "locator.h"

#include <dwmapi.h>
#include <oleauto.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <regex>

namespace hl {
namespace {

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

std::string json_escape(std::wstring_view text) {
    std::string out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        switch (ch) {
        case L'"': out += "\\\""; break;
        case L'\\': out += "\\\\"; break;
        case L'\n': out += "\\n"; break;
        case L'\r': out += "\\r"; break;
        case L'\t': out += "\\t"; break;
        default:
            if (ch < 0x20) {
                out += std::format("\\u{:04x}", static_cast<unsigned>(ch));
            } else {
                char buffer[8] = {};
                int n = ::WideCharToMultiByte(CP_UTF8, 0, &ch, 1, buffer, sizeof(buffer),
                                              nullptr, nullptr);
                out.append(buffer, n > 0 ? static_cast<size_t>(n) : 0);
            }
        }
    }
    return out;
}

// Reads a property, preferring the UIA cache (resolution is cache-backed) and
// falling back to a live read.
bool get_property(IUIAutomationElement* element, PROPERTYID property_id, VARIANT* out) {
    ::VariantInit(out);
    if (SUCCEEDED(element->GetCachedPropertyValue(property_id, out)) && out->vt != VT_EMPTY)
        return true;
    ::VariantClear(out);
    ::VariantInit(out);
    return SUCCEEDED(element->GetCurrentPropertyValue(property_id, out)) && out->vt != VT_EMPTY;
}

std::wstring variant_string(const VARIANT& value) {
    if (value.vt == VT_BSTR && value.bstrVal)
        return std::wstring(value.bstrVal, ::SysStringLen(value.bstrVal));
    return {};
}

int variant_int(const VARIANT& value) {
    if (value.vt == VT_I4) return value.lVal;
    if (value.vt == VT_I2) return value.iVal;
    if (value.vt == VT_BOOL) return value.boolVal ? 1 : 0;
    return 0;
}

bool variant_bool(const VARIANT& value) {
    return value.boolVal != VARIANT_FALSE;
}

long deviation(const RECT& a, const RECT& b) {
    return std::abs(a.left - b.left) + std::abs(a.top - b.top) + std::abs(a.right - b.right) +
           std::abs(a.bottom - b.bottom);
}

struct EnumContext {
    const std::wregex* pattern = nullptr;
    std::vector<WindowInfo>* matches = nullptr;
};

BOOL CALLBACK enum_windows_proc(HWND hwnd, LPARAM lparam) {
    auto* context = reinterpret_cast<EnumContext*>(lparam);
    if (!::IsWindowVisible(hwnd)) return TRUE;

    wchar_t class_name[256] = L"";
    ::GetClassNameW(hwnd, class_name, 256);
    // Never match our own overlay windows (--clear must be able to target them).
    if (std::wcscmp(class_name, kOverlayWindowClassName) == 0) return TRUE;

    // Skip cloaked (invisible) UWP shells so phantom windows don't shadow
    // the real match.
    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0)
        return TRUE;

    int title_len = ::GetWindowTextLengthW(hwnd);
    std::wstring title(static_cast<size_t>(title_len) + 1, L'\0');
    if (title_len > 0) {
        int copied = ::GetWindowTextW(hwnd, title.data(), title_len + 1);
        title.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
    } else {
        title.clear();
    }

    if (!std::regex_search(title.begin(), title.end(), *context->pattern) &&
        !std::regex_search(class_name, class_name + std::wcslen(class_name), *context->pattern))
        return TRUE;

    WindowInfo info;
    info.title = std::move(title);
    info.class_name = class_name;
    info.hwnd = hwnd;
    ::GetWindowThreadProcessId(hwnd, &info.process_id);
    ::GetWindowRect(hwnd, &info.rect);
    info.dpi = ::GetDpiForWindow(hwnd);
    if (info.dpi == 0) info.dpi = 96;
    context->matches->push_back(std::move(info));
    return TRUE;
}

Result<ComPtr<IUIAutomationCondition>> build_condition(IUIAutomation* uia, const Step& step) {
    ComPtr<IUIAutomationCondition> combined;
    for (const Predicate& predicate : step.predicates) {
        VARIANT value{};
        ::VariantInit(&value);
        HRESULT hr = S_OK;
        ComPtr<IUIAutomationCondition> condition;

        switch (predicate.value.kind) {
        case Value::Kind::Int:
            // ControlType is the only integer-valued property in the subset.
            value.vt = VT_I4;
            value.lVal = predicate.value.int_value;
            hr = uia->CreatePropertyCondition(UIA_ControlTypePropertyId, value, &condition);
            break;
        case Value::Kind::Bool:
            value.vt = VT_BOOL;
            value.boolVal = predicate.value.int_value ? VARIANT_TRUE : VARIANT_FALSE;
            hr = uia->CreatePropertyCondition(
                predicate.property == PropId::IsEnabled ? UIA_IsEnabledPropertyId
                                                        : UIA_IsOffscreenPropertyId,
                value, &condition);
            break;
        case Value::Kind::String: {
            PROPERTYID property_id = UIA_NamePropertyId;
            switch (predicate.property) {
            case PropId::AutomationId: property_id = UIA_AutomationIdPropertyId; break;
            case PropId::Name: property_id = UIA_NamePropertyId; break;
            case PropId::ClassName: property_id = UIA_ClassNamePropertyId; break;
            case PropId::LocalizedControlType:
                property_id = UIA_LocalizedControlTypePropertyId;
                break;
            default: break;
            }
            value.vt = VT_BSTR;
            value.bstrVal =
                ::SysAllocStringLen(predicate.value.string_value.data(),
                                    static_cast<UINT>(predicate.value.string_value.size()));
            // Case-insensitive by default; '~=' additionally matches substrings.
            PropertyConditionFlags flags = PropertyConditionFlags_IgnoreCase;
            if (predicate.op == MatchOp::Contains)
                flags = static_cast<PropertyConditionFlags>(flags |
                                                            PropertyConditionFlags_MatchSubstring);
            hr = uia->CreatePropertyConditionEx(property_id, value, flags, &condition);
            break;
        }
        }

        ::VariantClear(&value);
        if (FAILED(hr) || !condition) {
            return error(ExitCode::Runtime,
                         std::format("UIA CreatePropertyCondition failed for {} (hr=0x{:08X})",
                                     property_name(predicate.property),
                                     static_cast<unsigned>(hr)));
        }

        if (!combined) {
            combined = condition;
        } else {
            ComPtr<IUIAutomationCondition> and_condition;
            hr = uia->CreateAndCondition(combined.Get(), condition.Get(), &and_condition);
            if (FAILED(hr) || !and_condition) {
                return error(ExitCode::Runtime,
                             std::format("UIA CreateAndCondition failed (hr=0x{:08X})",
                                         static_cast<unsigned>(hr)));
            }
            combined = and_condition;
        }
    }

    if (!combined) {
        // Defensive: a step without predicates matches nothing.
        ComPtr<IUIAutomationCondition> false_condition;
        uia->CreateFalseCondition(&false_condition);
        combined = false_condition;
    }
    return combined;
}

// How far the raw UIA rect is from an HWND-backed element's actual window rect.
long window_rect_delta(const RECT& rect, HWND hwnd) {
    RECT actual{};
    if (!::GetWindowRect(hwnd, &actual)) return 0;
    return deviation(rect, actual);
}

RECT convert_rect_logical_to_physical(HWND hwnd, const RECT& rect) {
    POINT tl{rect.left, rect.top};
    POINT br{rect.right, rect.bottom};
    ::LogicalToPhysicalPointForPerMonitorDPI(hwnd, &tl);
    ::LogicalToPhysicalPointForPerMonitorDPI(hwnd, &br);
    return RECT{tl.x, tl.y, br.x, br.y};
}

RECT convert_rect_physical_to_logical(HWND hwnd, const RECT& rect) {
    POINT tl{rect.left, rect.top};
    POINT br{rect.right, rect.bottom};
    ::PhysicalToLogicalPointForPerMonitorDPI(hwnd, &tl);
    ::PhysicalToLogicalPointForPerMonitorDPI(hwnd, &br);
    return RECT{tl.x, tl.y, br.x, br.y};
}

} // namespace

Result<void> UiaSession::init() {
    HRESULT hr = ::CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(uia_.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !uia_) {
        return error(ExitCode::Runtime,
                     std::format("CoCreateInstance(CUIAutomation) failed (hr=0x{:08X})",
                                 static_cast<unsigned>(hr)));
    }

    hr = uia_->CreateCacheRequest(&cache_);
    if (FAILED(hr) || !cache_) {
        return error(ExitCode::Runtime,
                     std::format("UIA CreateCacheRequest failed (hr=0x{:08X})",
                                 static_cast<unsigned>(hr)));
    }
    // One cache request for the whole session: resolution round-trips the
    // element properties we report in --probe --json in one pass.
    for (PROPERTYID property_id :
         {UIA_NamePropertyId, UIA_AutomationIdPropertyId, UIA_ClassNamePropertyId,
          UIA_ControlTypePropertyId, UIA_LocalizedControlTypePropertyId, UIA_IsEnabledPropertyId,
          UIA_IsOffscreenPropertyId, UIA_BoundingRectanglePropertyId,
          UIA_NativeWindowHandlePropertyId}) {
        cache_->AddProperty(property_id);
    }
    return {};
}

Result<WindowInfo> UiaSession::find_window(std::wstring_view pattern) const {
    std::wregex title_regex;
    try {
        title_regex = std::wregex(std::wstring(pattern),
                                  std::regex_constants::ECMAScript | std::regex_constants::icase |
                                      std::regex_constants::nosubs);
    } catch (const std::regex_error& ex) {
        return error(ExitCode::BadArgs,
                     std::format("invalid --window regular expression '{}': {}", narrow(pattern),
                                 ex.what()));
    }

    std::vector<WindowInfo> matches;
    EnumContext context{&title_regex, &matches};
    ::EnumWindows(enum_windows_proc, reinterpret_cast<LPARAM>(&context));
    if (matches.empty()) {
        return error(ExitCode::NoWindow,
                     std::format("no visible top-level window matched --window '{}'",
                                 narrow(pattern)));
    }

    // Deterministic-enough pick: the foreground window when it matches, else
    // the first match in Z-order.
    HWND foreground = ::GetForegroundWindow();
    for (const WindowInfo& candidate : matches) {
        if (candidate.hwnd == foreground) return candidate;
    }
    return matches.front();
}

Result<Resolution> UiaSession::resolve(const WindowInfo& window, const Selector& selector) const {
    ComPtr<IUIAutomationElement> root;
    log_line("resolve: ElementFromHandle begin");
    HRESULT hr = uia_->ElementFromHandle(window.hwnd, &root);
    log_line(std::format("resolve: ElementFromHandle done hr=0x{:08X}", static_cast<unsigned>(hr)));
    if (FAILED(hr) || !root) {
        return error(ExitCode::Runtime,
                     std::format("UIA ElementFromHandle failed (hr=0x{:08X})",
                                 static_cast<unsigned>(hr)));
    }

    std::vector<ComPtr<IUIAutomationElement>> current;
    current.push_back(root);
    std::vector<StepStat> stats;

    for (size_t step_index = 0; step_index < selector.steps.size(); ++step_index) {
        const Step& step = selector.steps[step_index];
        auto condition = build_condition(uia_.Get(), step);
        if (!condition) return error(condition.error().code, condition.error().message);

        std::vector<ComPtr<IUIAutomationElement>> next;
        TreeScope scope = step.direct_child ? TreeScope_Children : TreeScope_Descendants;
        for (const auto& element : current) {
            ComPtr<IUIAutomationElementArray> array;
            log_line(std::format("resolve: step {} FindAll begin", step_index));
            hr = element->FindAllBuildCache(scope, condition->Get(), cache_.Get(), &array);
            log_line(std::format("resolve: step {} FindAll done hr=0x{:08X}", step_index,
                                static_cast<unsigned>(hr)));
            if (FAILED(hr) || !array) continue; // provider failure == no matches here
            int length = 0;
            array->get_Length(&length);
            for (int i = 0; i < length; ++i) {
                ComPtr<IUIAutomationElement> match;
                if (SUCCEEDED(array->GetElement(i, &match)) && match) next.push_back(match);
            }
        }

        // Deduplicate while preserving order (chain steps can visit overlapping
        // subtrees in degenerate trees; duplicates would shift [n] indexing).
        std::vector<ComPtr<IUIAutomationElement>> unique;
        for (const auto& candidate : next) {
            bool duplicate = false;
            for (const auto& kept : unique) {
                BOOL same = FALSE;
                if (SUCCEEDED(uia_->CompareElements(candidate.Get(), kept.Get(), &same)) && same) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) unique.push_back(candidate);
        }
        next = std::move(unique);

        StepStat stat;
        stat.step_index = step_index;
        stat.description = describe_step(step, step_index);
        stat.matched = static_cast<int>(next.size());
        stat.indexed = step.index.has_value();
        stat.index_value = step.index ? static_cast<int>(*step.index) : 0;
        stats.push_back(stat);

        if (step.index) {
            if (*step.index > next.size()) {
                return error(ExitCode::NoElement,
                             std::format("index {} is out of range (step matched {} element(s)); "
                                         "steps: [{}]",
                                         *step.index, next.size(), describe_steps(stats)));
            }
            ComPtr<IUIAutomationElement> picked = next[*step.index - 1];
            next.clear();
            next.push_back(picked);
        }

        current = std::move(next);
        if (current.empty()) {
            return error(ExitCode::NoElement,
                         std::format("no element matched; steps: [{}]", describe_steps(stats)));
        }
    }

    if (current.empty()) {
        return error(ExitCode::NoElement, "no element matched (empty selector result)");
    }

    Resolution resolution;
    resolution.window = window;
    resolution.steps = std::move(stats);
    auto info = describe_element(current.front().Get(), window.hwnd);
    if (!info) return error(info.error().code, info.error().message);
    resolution.element = std::move(*info);
    return resolution;
}

Result<ElementInfo> UiaSession::describe_element(IUIAutomationElement* element,
                                                 HWND context_hwnd) const {
    if (!element) return error(ExitCode::Runtime, "internal: null element");

    ElementInfo info;
    VARIANT value{};

    if (get_property(element, UIA_NamePropertyId, &value))
        info.name = variant_string(value);
    ::VariantClear(&value);
    if (get_property(element, UIA_AutomationIdPropertyId, &value))
        info.automation_id = variant_string(value);
    ::VariantClear(&value);
    if (get_property(element, UIA_ClassNamePropertyId, &value))
        info.class_name = variant_string(value);
    ::VariantClear(&value);
    if (get_property(element, UIA_LocalizedControlTypePropertyId, &value))
        info.localized_control_type = variant_string(value);
    ::VariantClear(&value);
    if (get_property(element, UIA_ControlTypePropertyId, &value))
        info.control_type_id = variant_int(value);
    ::VariantClear(&value);
    if (get_property(element, UIA_IsEnabledPropertyId, &value))
        info.is_enabled = variant_bool(value);
    ::VariantClear(&value);
    if (get_property(element, UIA_IsOffscreenPropertyId, &value))
        info.is_offscreen = variant_bool(value);
    ::VariantClear(&value);
    if (get_property(element, UIA_NativeWindowHandlePropertyId, &value)) {
        int handle = variant_int(value);
        if (handle != 0) info.native_hwnd = reinterpret_cast<HWND>(static_cast<INT_PTR>(handle));
    }
    ::VariantClear(&value);

    if (get_property(element, UIA_BoundingRectanglePropertyId, &value) &&
        (value.vt & VT_ARRAY) && value.parray && (value.vt & VT_TYPEMASK) == VT_R8) {
        SAFEARRAY* array = value.parray;
        if (::SafeArrayGetDim(array) == 1 && array->rgsabound[0].cElements >= 4) {
            double* data = nullptr;
            if (SUCCEEDED(::SafeArrayAccessData(array, reinterpret_cast<void**>(&data)))) {
                // UIA BoundingRectangle = left, top, width, height (doubles).
                RECT raw{static_cast<LONG>(data[0]), static_cast<LONG>(data[1]),
                         static_cast<LONG>(data[0] + data[2]), static_cast<LONG>(data[1] + data[3])};
                info.rect_uia_raw = raw;
                info.rect = raw;
                ::SafeArrayUnaccessData(array);
            }
        }
    }
    ::VariantClear(&value);

    // Runtime id (for reporting/dedup; parts joined with '.').
    SAFEARRAY* runtime_ids = nullptr;
    if (SUCCEEDED(element->GetRuntimeId(&runtime_ids)) && runtime_ids) {
        LONG lower = 0, upper = -1;
        if (SUCCEEDED(::SafeArrayGetLBound(runtime_ids, 1, &lower)) &&
            SUCCEEDED(::SafeArrayGetUBound(runtime_ids, 1, &upper))) {
            std::string joined;
            for (LONG i = lower; i <= upper; ++i) {
                int part = 0;
                ::SafeArrayGetElement(runtime_ids, &i, &part);
                if (!joined.empty()) joined += ".";
                joined += std::to_string(part);
            }
            info.runtime_id = widen(joined);
        }
        ::SafeArrayDestroy(runtime_ids);
    }

    // --- DPI reconciliation (see README "DPI awareness") ---------------------
    // UIA reports physical pixels when the client is Per-Monitor aware, which
    // we are. If raw disagrees with an HWND-backed element's actual window
    // rect, try treating it as logical and converting instead. All views are
    // logged in --probe --json so the numbers are debuggable either way.
    HWND anchor = info.native_hwnd ? info.native_hwnd : context_hwnd;
    if (anchor && ::IsWindow(anchor)) {
        info.rect_logical = convert_rect_physical_to_logical(anchor, info.rect_uia_raw);
        long raw_delta = window_rect_delta(info.rect_uia_raw, anchor);
        if (info.native_hwnd && raw_delta > 2) {
            RECT converted = convert_rect_logical_to_physical(anchor, info.rect_uia_raw);
            if (window_rect_delta(converted, anchor) < raw_delta) {
                info.rect = converted;
                info.rect_converted = true;
            }
        }
    } else {
        info.rect_logical = info.rect_uia_raw;
    }

    return info;
}

std::string describe_steps(const std::vector<StepStat>& steps) {
    std::string out;
    for (const StepStat& stat : steps) {
        if (!out.empty()) out += " | ";
        out += stat.description + std::format(" matched {}", stat.matched);
    }
    return out;
}

std::string format_window_json(const WindowInfo& window) {
    return std::format(
        R"({{"title":"{}","class":"{}","hwnd":"{}","process_id":{},"rect":{},"dpi":{}}})",
        json_escape(window.title), json_escape(window.class_name), hex_hwnd(window.hwnd),
        window.process_id, format_rect_json(window.rect), window.dpi);
}

std::string format_element_json(const ElementInfo& element) {
    return std::format(
        R"({{"name":"{}","automation_id":"{}","class_name":"{}","control_type":"{}",)"
        R"("control_type_id":{},"localized_control_type":"{}","is_enabled":{},)"
        R"("is_offscreen":{},"runtime_id":"{}","native_window_handle":"{}",)"
        R"("rect":{},"rect_uia_raw":{},"rect_logical":{},"rect_converted":{}}})",
        json_escape(element.name), json_escape(element.automation_id),
        json_escape(element.class_name),
        json_escape(control_type_name(element.control_type_id)), element.control_type_id,
        json_escape(element.localized_control_type), element.is_enabled ? "true" : "false",
        element.is_offscreen ? "true" : "false", json_escape(element.runtime_id),
        hex_hwnd(element.native_hwnd), format_rect_json(element.rect),
        format_rect_json(element.rect_uia_raw), format_rect_json(element.rect_logical),
        element.rect_converted ? "true" : "false");
}

} // namespace hl
