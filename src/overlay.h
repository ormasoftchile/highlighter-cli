// overlay.h — the topmost, click-through, non-activating overlay window and
// its message loop, plus the --clear cross-process teardown.
#pragma once

#include "common.h"
#include "render.h"

#include <optional>

namespace hl {

struct OverlayConfig {
    RECT target{}; // target rect in physical screen pixels
    Style style = Style::Glow;
    std::uint32_t color = kDefaultColor; // RRGGBB theme colour
    float opacity = 1.0f;                // 0..1
    std::wstring label;                  // optional chip
    bool animate = true;                 // ~150ms fade in/out
    bool pulse = false;                  // gentle pulse
    // nullopt = no automatic expiry (holder mode: lives until --clear).
    std::optional<int> duration_ms;
};

// Shows the overlay and runs the message loop on the calling thread until the
// highlight ends (or --clear / WM_CLOSE arrives). Returns the process exit
// code: 0 on clean teardown, 5 on rendering failure.
//
// `composited_out` (optional) receives whether the first frame was actually
// delivered to the DWM (UpdateLayeredWindow succeeded on a shown window) —
// this is what --wait-visible verifies.
//
// Window contract: WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
// WS_EX_NOACTIVATE | WS_EX_TOPMOST, positioned with SWP_NOACTIVATE. Never
// takes focus, never shows in the taskbar or Alt-Tab, never swallows clicks.
int run_overlay(const OverlayConfig& config, bool* composited_out = nullptr);

// Broadcasts a registered message + posts WM_CLOSE to every overlay window in
// the session (any process). Used by --clear. Returns true when the request
// was sent (not a guarantee that some process acted on it).
bool clear_all_overlays();

// --wait-visible: blocks until an overlay window belonging to this session is
// composited, or `timeout_ms` elapses.
//
// "Composited" is deliberately stronger than "the window exists": the window
// must be visible with a non-empty rect AND carry the `hlcli.composited`
// property, which the overlay sets only after its first successful
// UpdateLayeredWindow on a shown window (i.e. the first frame was handed to
// the DWM). It is still not a proof of the compositor's output — asserting
// that would require screen capture, which is occlusion-dependent and exactly
// the class of flakiness this check exists to avoid.
//
// `--duration 0` hands the window to a detached holder process and returns
// immediately, so without this the caller can screenshot before the holder has
// shown anything. Returns false on timeout — callers should treat that as a
// hard failure rather than proceeding with a capture that will not show the
// highlight. The timeout stays exit code 5 (pinned public API) with a
// distinct message and `kind:"wait-visible-timeout"` in --json errors.
bool wait_for_overlay_visible(int timeout_ms);

// Serialized config for a detached holder process command line
// (see main.cpp --duration 0).
std::wstring build_holder_arguments(const OverlayConfig& config);

} // namespace hl
