# highlight-cli

Scriptable highlight overlay for arbitrary Windows windows.

When you record a demo of a desktop app you often need to *point at* something:
"put a glowing border around this pane while the narration mentions it." In a
browser you'd inject a `position:fixed` div. For a native window there is no
page to inject into, and the highlight must survive being captured by a screen
recorder. `highlight-cli` is that missing tool: a scriptable, selector-driven,
click-through overlay for any top-level window.

    highlight-cli --window "Visual Studio Code" --where "#workbench.parts.panel" --duration 2500 --label "the panel"

![what it looks like: a glowing rounded border with a label chip]

## The contract

    highlight-cli --window <regex> --where <selector> --duration <ms>
                  [--style <s>] [--label <text>] [--color RRGGBB] [--opacity 0..1]
                  [--rect x,y,w,h] [--no-animation] [--pulse] [--wait-visible]

    highlight-cli --window <regex> --where <selector> --probe [--json]
        Resolve only; print the rectangle and exit. No overlay, no waiting.
        --json emits {"window":{...},"element":{...},"rect":{"x":,"y":,"width":,"height":}}
        (plus debugging fields). This is what test harnesses use to assert that a
        locator works. Failures are reported as exit 3 (no window) vs exit 4
        (no element) — with per-step match counts, because debugging selectors is
        the main cost of using a tool like this.

    highlight-cli --rect x,y,w,h ...
        Explicit rectangle in physical screen pixels. Bypasses selector
        resolution entirely. This is a feature, not a fallback: some surfaces
        (owner-drawn, DirectX, some Qt builds) are genuinely not UIA-visible.
        When both --rect and --where are given, --rect wins.

    highlight-cli --clear
        Remove any highlight this tool is currently showing (any process).

### Options

| option | meaning |
|---|---|
| `--window <regex>` | match a visible top-level window by **title or class** (regex, case-insensitive). First match in Z-order wins; the foreground window wins when it also matches. |
| `--where <selector>` | resolve a descendant of that window (see "Locator language") |
| `--duration <ms>` | highlight lifetime. `0` = return immediately and leave the highlight up until a later `--clear`. Required for highlighting (omitted for `--probe`/`--clear`). |
| `--style <s>` | `border` \| `glow` (default) \| `dim` \| `spotlight` |
| `--label <text>` | chip drawn just above the box |
| `--color <RRGGBB>` | highlight colour. Default: the Windows accent colour, falling back to amber `#FFB020`. |
| `--opacity <0..1>` | global opacity |
| `--probe` | resolve only, print the rectangle, exit |
| `--json` | machine-readable output for `--probe` (and for errors) |
| `--clear` | remove any highlight this tool is showing |
| `--no-animation` | disable the fade in/out and pulse |
| `--pulse` | gentle pulsing of the border/glow (off by default) |
| `--wait-visible` | return only once the overlay is **composited** (see below). Guards `--duration 0` against racing the caller's screenshot and verifies composition on blocking draws. |
| `--wait-visible-timeout <ms>` | bound for the `--wait-visible` check (default `5000`) |

The default style is **`glow`**. (An early draft of the spec listed `border`
first in the synopsis; the rendering spec says the default "should look like"
glow, and this is the single source of truth for the default.)

### Exit codes

`0` ok · `2` bad arguments · `3` no window matched · `4` window matched but no
element matched · `5` rendering/runtime failure.

On failure a human-readable diagnostic goes to stderr and, with `--json`, a
machine-readable `{"ok":false,"error":{"code":3,"kind":"no-window","message":…}}`
goes to stdout. `kind` is `bad-arguments`, `no-window`, `no-element`,
`runtime-failure`, `wait-visible-timeout` or `not-composited` — parse-time
errors honour `--json` too (the flag is pre-scanned), so a harness can always
read the error as JSON. The last two kinds share exit code 5 with rendering
failures (exit codes are pinned public API); the kind is what distinguishes
them.

## Locator language

Resolved against the **UI Automation (UIA)** tree rooted at the matched
window. A small CSS-like subset:

    "#workbench.parts.panel"                  shorthand for AutomationId=workbench.parts.panel
    "ControlType=Pane && AutomationId=foo"    property AND (same element)
    "Name=Terminal ControlType=Edit"          descendant chain (two compounds)
    "ControlType=Pane > ControlType=Edit"     direct child
    "ControlType=List[2]"                     1-based index into the step's matches (tree order)
    "Name~=Terminal"                          substring match

Grammar:

    selector  := compound ( relation compound )*
    relation  := ws* '>' ws*        direct child of the previous compound
               | ws+               descendant of the previous compound
    compound  := simple ( ws* '&&' ws* simple )*   ('&&' = AND on the same element)
               [ '[' 1-based-index ']' ]           selects among the step's matches
    simple    := '#' value                          AutomationId shorthand (dots allowed)
               | prop ( '=' | '~=' ) value          property match
               | ident                              ControlType shorthand ("Pane", "Edit", …)
    value     := quoted ('"' … '"' / "'" … "'") or bare (no spaces/&/>/[/]/quotes)

Semantics:

* Properties (case-insensitive names): `AutomationId`, `Name`, `ClassName`,
  `ControlType`, `LocalizedControlType`, `IsEnabled`, `IsOffscreen`.
* `ControlType` values accept the PascalCase UIA names (`Button`, `Edit`,
  `Pane`, `Document`, …) and their numeric ids (`ControlType=50004`).
* `IsEnabled` / `IsOffscreen` take `true`/`false`, `yes`/`no`, `1`/`0`.
* String comparisons are **case-insensitive**. `=` is full-string equality,
  `~=` is a substring match. Both are pushed down into a UIA condition
  (`CreatePropertyConditionEx`), so resolution stays provider-fast.
* Each step resolves its matches in UIA tree order; `[n]` picks the n-th (1-based).
  If several elements remain at the end, the first in tree order is used —
  probe with `--probe` when a selector is ambiguous.
* A step that matches nothing reports **exit 4** with per-step counts, e.g.
  `steps: [[0] descendant: ControlType=Edit matched 1 | [1] child: Name=Save matched 0]`.

### `--probe --json` output

    {
      "ok": true,
      "mode": "probe",
      "selector": "ControlType=Edit",
      "window":   {"title":…,"class":…,"hwnd":"0x…","process_id":…,"rect":{…},"dpi":144},
      "element":  {"name":…,"automation_id":…,"class_name":…,"control_type":"Edit",
                   "control_type_id":50004,"localized_control_type":…,"is_enabled":true,
                   "is_offscreen":false,"runtime_id":…,"native_window_handle":"0x…",
                   "rect":{…},"rect_uia_raw":{…},"rect_logical":{…},"rect_converted":false},
      "rect":         {"x":…,"y":…,"width":…,"height":…},   // authoritative physical px
      "rect_uia_raw": {"x":…,"y":…,"width":…,"height":…},   // exactly what UIA reported
      "rect_logical": {"x":…,"y":…,"width":…,"height":…},   // PhysicalToLogicalPointForPerMonitorDPI view
      "steps": [{"index":0,"description":"[0] descendant: ControlType=Edit","matched":1}]
    }

## Rendering

The overlay is a **separate topmost window**, never injected into the target
process. Window styles: `WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
WS_EX_NOACTIVATE | WS_EX_TOPMOST` (positioned with `SWP_NOACTIVATE`), so it
never takes focus, never appears in the taskbar or Alt-Tab, and never swallows
clicks. The acceptance suite verifies all three properties on every run.

Drawing uses `UpdateLayeredWindow` with a 32bpp **premultiplied ARGB** DIB so
each pixel carries its own alpha — that is what makes a real soft glow
possible. `SetLayeredWindowAttributes` is uniform-alpha only and is never used
as the primary path. Rendering is Direct2D + DirectWrite: rounded rect, glow,
label chip (grayscale text AA — ClearType is invalid on an alpha surface).

Styles: `border` (3px rounded rect), `glow` (border + multi-pass soft outer
glow — the default), `dim` (darken the whole virtual screen except the target
rect, implemented as a geometry with the rounded rect *excluded* so the hole
stays perfectly transparent), `spotlight` (dim + border). `dim`/`spotlight`
use a full-screen overlay. Fade in/out is ~150ms; `--pulse` adds a gentle
pulsing; `--no-animation` disables both. The label chip is drawn just above the
box (and falls back to just inside it when there is no room above).

`--duration 0` is special: the CLI returns immediately (exit 0) while a
detached holder process keeps the overlay up until `--clear`. Because that
holder is spawned detached, the CLI can return before the holder has shown
anything — which is exactly when a caller screenshots. `--wait-visible` closes
that race: the CLI blocks until the overlay is **composited** and exits **5**
rather than letting a capture silently miss the highlight. A process's
windows die with the process, so a background holder is the only way to honour
both "return immediately" and "leave cleanup to a later `--clear`". `--clear`
broadcasts a registered message and posts `WM_CLOSE` to every overlay window in
the session, so it reaps holders started by other invocations. The overlay is
crash-safe regardless: Windows destroys a process's windows when it dies, and
the tool additionally registers `SetConsoleCtrlHandler` + `atexit` cleanup and
handles `WM_DESTROY`.

### `--wait-visible` semantics (pinned)

The flag means **"do not report success before the overlay is composited"**,
in both draw modes:

* `--duration 0` (non-blocking): the CLI waits (bounded by
  `--wait-visible-timeout`, default 5000ms) for the holder's overlay to be
  composited before returning. On timeout it exits **5**.
* `--duration N > 0` (blocking draw): the call still blocks for the full
  duration — callers that time their scripts depend on that — but if the
  overlay was never composited during the run the exit is **5** instead of 0.

"Composited" is a deliberately cheap, precise guarantee: the overlay window is
visible with a non-empty rect **and** carries the `hlcli.composited` property,
which is set only after the first `UpdateLayeredWindow` succeeded on a shown
window (i.e. the first frame was handed to the DWM). It is not a proof of the
compositor's output — asserting that would require screen capture, which is
occlusion-dependent and exactly the class of flakiness this check exists to
avoid.

Timeouts and the not-composited case keep **exit code 5** (pinned public API —
an external consumer was verified against it) and are distinguishable
programmatically via `--json` error kinds `wait-visible-timeout` and
`not-composited`. `--wait-visible` is never forwarded to the detached holder.

## DPI awareness

Per-Monitor V2 is declared at startup (`SetProcessDpiAwarenessContext`). UIA
reports physical pixels and window creation agrees, so the box lands in the
right place on scaled and multi-monitor setups. The probe output logs
`rect_uia_raw`, `rect_logical` and `rect_converted` so coordinate disagreements
are debuggable: when an HWND-backed element's raw rect disagrees with its
actual window rect by more than 2px, the rect is re-derived via
`LogicalToPhysicalPointForPerMonitorDPI` and the decision is reported.

## Limitations (read before blaming the selector)

* **Exclusive-fullscreen and DRM-protected content do not composite the
  overlay.** The DWM will not show a layered window over an exclusive-fullscreen
  surface. Windowed/borderless content is fine.
* **Some surfaces are not UIA-visible** (owner-drawn, DirectX, some Qt builds).
  Use `--rect`. Do not pretend the selector works.
* **UIA is slow against unresponsive windows.** Resolution is a few fast
  `FindFirst`/`FindAll`-with-condition round-trips rooted at the target window
  (never the desktop tree), but every round-trip needs the *target* thread to
  answer. An app stuck in a tight loop can stall resolution for seconds.
* **`dim`/`spotlight` allocate a full-virtual-screen bitmap** (~66 MB for a
  7680×2160 desktop) and redraw it per animation frame.
* **A recorder must capture layered windows.** OBS does; ffmpeg's `gdigrab`
  does; a raw `BitBlt` needs the `CAPTUREBLT` flag or the highlight is
  invisible to it.
* **Click-through** relies on `WS_EX_TRANSPARENT`; a target that does its own
  hit-testing oddities may behave differently, but plain Win32 content is
  verified click-through by the test suite.

## Toolchain

Pinned, exact:

| component | version |
|---|---|
| Compiler | MSVC **19.44.35211** (Visual Studio 2022 **17.14**, v143 toolset **14.44**), x64 |
| Windows SDK | 10.0.26100 |
| CMake | **3.30.0** (minimum 3.25) |
| Language mode | `/std:c++latest` (MSVC's C++26 draft mode) |

**C++26 honesty note.** The build is requested as C++26 (`/std:c++latest` on
the pinned compiler — MSVC has no `/std:c++26` switch yet, and CMake 3.30 has
no CXX26→MSVC flag mapping, so the declared CMake floor is C++23 and the C++26
mode is passed explicitly). The *design* deliberately does not depend on
bleeding-edge features: it uses C++23 library facilities
(`std::expected`, `std::print`, `std::format`, `std::span`, ranges), all of
which are complete on the pinned compiler. Nothing is silently worked around —
this is the documented fallback the C++26 brief asked for.

Build:

    cmake -S . -B build -G "Visual Studio 17 2022" -A x64
    cmake --build build --config Release

To pin the exact toolset (as CI does): add `-T "v143,version=14.44.35207"` with
the installed `VC\Tools\MSVC` directory name. A bare version string is taken by
MSBuild as a toolset *name* and fails with MSB8020 — the `v143,version=` form is
required.

Binaries land in `build/Release/`: `highlight-cli.exe`, `selector_tests.exe`,
`acceptance_tests.exe`.

## Tests

    ctest --test-dir build -C Release --output-on-failure

or run the acceptance suite directly (it flashes overlays and moves the mouse
briefly):

    build\Release\acceptance_tests.exe build\Release\highlight-cli.exe [criteria-filter]

Every acceptance criterion from the brief is automated and asserts on captured
pixel data, never "looks right":

| # | criterion | how it is checked |
|---|---|---|
| 1 | `--probe --json` rect within 2px | self-created target window (`GetWindowRect` oracle): measured 0px |
| 1b | probe accuracy against a real app | Notepad's editor (`Document` on Win11, `Edit` on classic) with a unique-title document: containment in the matched window + occlusion-proof centre mapping (`ChildWindowFromPointEx`). Environment-gated — **skips** on hosts without Notepad (Windows Server images), never fails on availability |
| 2 | probe distinguishes exit 3 vs 4 | exit codes + `[no-window]`/`[no-element]` diagnostics + `--json` `kind` field + per-step "matched 0" output |
| 3 | border colour at expected coordinates while up | GDI capture (`SRCCOPY\|CAPTUREBLT`) at the rect's four edge midpoints, exact colour at full opacity. Bonus: same for the default `glow` core. |
| 4 | gone after `--duration` | re-capture after the process exits: colour absent |
| 5 | synthetic click reaches the target | `SetCursorPos`+`SendInput` at the highlighted centre; the target app's WndProc counts the click — through a selector-resolved highlight **and** a `--rect` highlight |
| 6 | no focus steal | `GetForegroundWindow` before/during the highlight |
| 7 | `--clear` before expiry | overlay up → `--clear` → gone in <1s of an 8000ms duration, process exits |
| 8 | recording shows the highlight | ffmpeg `gdigrab` raw recording; frames scanned for the border colour (5/5 frames) with a centroid check against the scaled expected position; a control recording without the highlight must contain none |
| 9 | 150% DPI + secondary monitors | probe + pixel check per monitor (exercised here on a 3-monitor layout incl. a 150%-scaled one). Skips sub-checks the environment cannot provide and says so. |
| 10 | `dim`/`spotlight` darken all but the target | before/after captures: outside luminance 255→97, inside unchanged ±0, far desktop darkened; spotlight additionally shows the border |
| 11 | `--wait-visible` (harness integration contract) | `--duration 0 --wait-visible`, then a pixel sample with **zero** timeout taken at the instant the CLI exits, plus the holder window being up. Any wait here would mask the race it exists to catch. |

Environment notes: criterion 8 needs `ffmpeg` on `PATH` (skips with a message
otherwise); criterion 9's sub-checks skip when the machine has no scaled
monitor or no second monitor. The suite that produced the table above ran on
Windows 11 with three monitors (3440×1440, 5120×1440, 1920×1080 @150%).
`selector_tests` (67 checks) covers the parser grammar and runs anywhere.
`contract_tests` pins the **CLI surface** — every accepted argv form of the
consumer's builder exits 0, and bad input keeps its documented exit code
(2/3/4/5) with the right `--json` error kind. That surface is public API: an
external harness builds these forms and asserts them byte-identically on its
side, so a flag rename or exit-code change is a breaking change, not a refactor.

**The criteria assert on captured screen pixels** — deliberately, because the
property under test is "a screenshot or recording shows the highlight", which
is exactly what the external consumer verifies, and what `criteria 3/8` say
verbatim. Capturing the overlay window instead (`PrintWindow`) would be
occlusion-proof but would stop testing screen composition at all — an overlay
that renders but sits behind every other window would pass, which is precisely
the failure that matters. So screen pixels stay the primary assertion, with two
protections:

* an occluded sample region **skips** the criterion with the blocker named
  (`SKIP: sample region occluded by [CabinetWClass] "…"`), never fails it — a
  window parked over the target can no longer masquerade as breakage (it once
  reported "no interactive desktop", which sent debugging in the wrong
  direction entirely). PASS stays strict: the screen really had to show the
  colour;
* on a failed border assertion the suite also captures the overlay's own
  content (`PrintWindow`, `PW_RENDERFULLCONTENT`) and reports whether the
  border is *in the frame* — separating "rendering is broken" from "something
  is on top of it" in the same message.

Oracles that do not need the screen use occlusion-proof methods instead:
probe accuracy compares against `GetWindowRect`, and the real-app (Notepad)
check maps the reported centre into the matched window's own space
(`ChildWindowFromPointEx`) — hit-testing with `WindowFromPoint` is not usable
there, because anything parked over Notepad invalidates it without saying
anything about the rect (an Explorer window did exactly that in practice).

Switching machines, locking the session, or leaving another window over the
target mid-run produces those skips; they are not test failures.

## Debugging

Set `HLC_LOG=<path>` to make the tool append a lifecycle trace (argument
parsing, UIA stage timings, overlay geometry, teardown reasons) to that file.
This is how "why did my selector resolve to nothing" and "where did the window
go" questions get answered in one run.

## Non-goals

Cross-platform support, recording/capture, injection into or modification of
the target process (inspection is read-only), a GUI, accessibility-tree editing.

## CI

`.github/workflows/ci.yml` builds on a pinned Windows runner with the pinned
14.44 MSVC toolset (it fails loudly if the toolset disappears instead of
silently drifting) and runs `ctest`: the selector unit tests, the CLI contract
tests (argv surface), and the acceptance suite as the automated subset — each
criterion skips itself with a message when the runner cannot exercise it (no
ffmpeg, no desktop, single monitor, occluded target). A weekly scheduled run
makes toolset drift visible before it blocks a real change.
