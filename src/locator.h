// locator.h — top-level window matching (EnumWindows) and UIA element
// resolution for parsed selectors.
#pragma once

#include "common.h"
#include "selector.h"

#include <UIAutomation.h>
#include <wrl/client.h>

#include <string>
#include <vector>

namespace hl {

using Microsoft::WRL::ComPtr;

struct WindowInfo {
    std::wstring title;
    std::wstring class_name;
    HWND hwnd = nullptr;
    DWORD process_id = 0;
    RECT rect{};   // physical pixels (PMv2 client)
    UINT dpi = 96; // DPI of the window's monitor
};

struct ElementInfo {
    std::wstring name;
    std::wstring automation_id;
    std::wstring class_name;
    std::wstring localized_control_type;
    std::wstring runtime_id;
    int control_type_id = 0;
    bool is_enabled = true;
    bool is_offscreen = false;
    HWND native_hwnd = nullptr; // UIA_NativeWindowHandle, often null

    // Coordinate reconciliation (see README "DPI awareness"):
    //   rect_uia_raw      — exactly what UIA reported
    //   rect_logical      — PhysicalToLogicalPointForPerMonitorDPI view (debug)
    //   rect              — authoritative physical rect the overlay uses
    //   rect_converted    — true when raw looked logical and was converted
    RECT rect_uia_raw{};
    RECT rect_logical{};
    RECT rect{};
    bool rect_converted = false;
};

// One line per selector step: how many candidates it matched. This is the
// main debugging aid for selectors that resolve to nothing.
struct StepStat {
    size_t step_index = 0;
    std::string description;
    int matched = 0;
    bool indexed = false;
    int index_value = 0;
};

struct Resolution {
    WindowInfo window;
    ElementInfo element;
    std::vector<StepStat> steps;
};

// Renders the per-step match counts as a single-line diagnostic.
std::string describe_steps(const std::vector<StepStat>& steps);

class UiaSession {
public:
    // CoCreates CUIAutomation and the shared cache request / tree walker.
    Result<void> init();

    // Matches a visible top-level window by title OR class against the regex.
    // First match in Z-order wins, except that the foreground window wins when
    // it also matches (deterministic enough for scripting; see README).
    Result<WindowInfo> find_window(std::wstring_view pattern) const;

    // Resolves the selector against the UIA tree rooted at the window.
    Result<Resolution> resolve(const WindowInfo& window, const Selector& selector) const;

    // Describes an already-resolved element (probe output). `context_hwnd` is
    // the matched top-level window, used only for the debug logical-rect view
    // when the element itself has no native window handle.
    Result<ElementInfo> describe_element(IUIAutomationElement* element,
                                         HWND context_hwnd = nullptr) const;

private:
    ComPtr<IUIAutomation> uia_;
    ComPtr<IUIAutomationCacheRequest> cache_;
};

std::string format_window_json(const WindowInfo& window);
std::string format_element_json(const ElementInfo& element);

} // namespace hl
