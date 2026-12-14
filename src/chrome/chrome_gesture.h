// ────────────────────────────────────────────────────────────────────────────
// Glazeline — chrome runtime: GESTURE CORE
//
// Designed at 0571618; amendments A2 (single GestureVerdict enum), A4 (per-HWND dispatcher
// state), A5 (no wheel, no hover in v1), A7 (declaration implies dispatch — registered
// regions debug-asserted against published rects), A8 (name-preserved idempotent
// re-registration — see Chrome_RegisterRegions below) apply here. Sibling header to
// chrome_layout.h.
//
// Declared hit regions = the layout core's NamedRect output. The gesture core does not
// compute geometry; it consumes the rects the layout walk published. One source of truth.
//
// The dispatcher owns the gesture lifecycle:
//   onDown    — region decides Ignore / Consume / BeginDrag (A2).
//   onMove    — fires only while a drag is active; the dispatcher hides
//               the drag-active gate from the region callbacks.
//   onUp      — fires at WM_LBUTTONUP if onDown returned Consume or
//               BeginDrag. The terminal pt is routed by construction
//               (CR-LIFECYCLE closes the ae462f7 LBUTTONUP gap class).
//   onCancel  — fires on capture loss, KILLFOCUS, programmatic teardown.
//
// Capture acquire/release is OWNED by the dispatcher: SetCapture at BeginDrag,
// ReleaseCapture at every exit point (onUp, onCancel, programmatic Reset). Region callbacks
// cannot leak capture.
//
// Per-HWND state (A4): the picker and U3b popup will coexist as live surfaces. Each HWND
// has its own DispatcherState (registered regions, active drag index, capture flag). Two
// surfaces with concurrent drags is a valid arrangement.
//
// Synthetic-input entry point (CR-HARNESS): Chrome_Inject_Click / Chrome_Inject_Drag run
// the SAME lifecycle path as real input. F42 scenarios target these directly;
// PostMessage-vs-real-mouse divergence becomes structurally impossible because there is ONE
// dispatch path.
//
// This TU is dormant in Relay A: no surface registers any region yet.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d2d1.h>
#include <windows.h>
#include <functional>
#include <vector>

namespace Chrome {

// ─── Published rect types ──────────────────────────────────────────────────
// Moved here when chrome_layout.* (the Chrome_WalkStack engine) was retired in favor of
// Clay — the gesture region map is their only remaining consumer. A NamedRect binds a
// stable name to a published rect; LayoutResult is a list of them. Surfaces build a
// LayoutResult (now hand-populated from the Clay walk; formerly from Chrome_WalkStack) and
// pass it to Chrome_RegisterRegions, which resolves region names against it.
struct NamedRect {
    const char* name;
    D2D1_RECT_F rect;
};
struct LayoutResult {
    std::vector<NamedRect> rects;
    float                  consumedMain  = 0.0f;
    float                  consumedCross = 0.0f;
};

// Replaces the design-doc draft's two-bool onDown/onDrag pair. One enum self-documents the
// region's intent: Ignore = passthrough; Consume = tap (no drag; onUp still fires for
// terminal action); BeginDrag = dispatcher acquires capture and routes onMove + onUp to
// this region until release or cancel.
enum class GestureVerdict : int {
    Ignore,     // region declines this event; dispatcher keeps walking
                // the registration list.
    Consume,    // tap-style consume; onUp will fire at the next
                // WM_LBUTTONUP. No drag; no capture acquisition.
    BeginDrag,  // capture acquired; onMove fires per WM_MOUSEMOVE; onUp
                // fires at WM_LBUTTONUP with the terminal pt by
                // construction.
};

// ─── Region declaration ───────────────────────────────────────────────────
//
// `name` MUST match a Chrome_RegisterRegions-time published NamedRect (A7
// guarantee — debug-asserted at registration). Callbacks are optional; a
// null callback is treated as Ignore (for onDown) or no-op (for the
// others).
//
// The dispatcher passes pt in the SAME coordinate frame the layout walk
// published — typically window-local for floating surfaces. Region
// callbacks read pt verbatim; no frame translation inside callbacks.
struct GestureRegion {
    const char* name;
    std::function<GestureVerdict(D2D1_POINT_2F)> onDown;
    std::function<void(D2D1_POINT_2F)>           onMove;
    std::function<void(D2D1_POINT_2F)>           onUp;
    std::function<void()>                         onCancel;
};

// ─── Per-HWND registration (A7 guarantee point) ───────────────────────────
//
// Register the layout + regions for a window. Replaces any prior registration for the same
// HWND.
//
// A7 — DECLARATION IMPLIES DISPATCH (the by-construction guarantee):
//   For every regions[i], regions[i].name MUST appear in layout.rects[*].
//   name. Debug builds assert with the bad name + the full list of
//   available rect names interpolated (same shape as Chrome_RectByName's
//   loud-on-miss). Release builds emit a [chrome] orphaned-region trace
//   and DROP the orphan from the dispatcher's region list — the
//   orphan can never fire, but the surface still functions for the
//   region names that did resolve.
//
// A8 — NAME-PRESERVED IDEMPOTENT RE-REGISTRATION (added
//   during B2 client zero). Walk-per-paint (A3) means the picker
//   re-registers its regions on every frame. If re-registration
//   cancelled the active drag unconditionally, every WM_MOUSEMOVE
//   after the first paint following onDown would return Passthrough
//   (the dispatcher's activeIdx got nulled by re-registration) and
//   drags would be limited to one move tick. Re-registration instead
//   MAPS the previously-active region's NAME to its index in the new
//   list:
//     • name persists in new list -> activeIdx + captureHeld preserved (drag continues
//       seamlessly across the paint).
//     • name disappears (e.g., mode switch dropped the region) -> CancelActiveDrag fires
//       cleanly: region's onCancel + OS-capture release.
//   Cancellation is therefore NAME-DRIVEN, not paint-cycle-driven.
//   Pre-existing surfaces (popup, U3b) that rely on Chrome_Register
//   Regions get the new semantic transparently: a re-registration
//   with identical region names is a no-op for the dispatcher state.
void Chrome_RegisterRegions(HWND hwnd,
                             const LayoutResult& layout,
                             std::vector<GestureRegion> regions);

// True iff Chrome_RegisterRegions has been called for hwnd and the
// dispatcher state is still alive. Mostly for testing.
bool Chrome_HasState(HWND hwnd);

// Drop all per-HWND state for hwnd. Call on window destroy. Cancels any
// active drag first.
void Chrome_ResetHwnd(HWND hwnd);

// ─── WndProc-facing event entry points ────────────────────────────────────
//
// The picker's WndProc becomes one line per case:
//   case WM_LBUTTONDOWN: Chrome_OnLButtonDown(hwnd, pt); break;
//   case WM_MOUSEMOVE:   Chrome_OnMouseMove (hwnd, pt); break;
//   case WM_LBUTTONUP:   Chrome_OnLButtonUp (hwnd, pt); break;
//   case WM_KILLFOCUS:   Chrome_OnCancel    (hwnd);    break;
//
// Each entry returns Consumed (the gesture handled the event) or
// Passthrough (the WndProc may DefWindowProc / fall through to its
// existing handlers).

enum class GestureResult : int { Consumed, Passthrough };

GestureResult Chrome_OnLButtonDown(HWND hwnd, POINT pt);
GestureResult Chrome_OnMouseMove (HWND hwnd, POINT pt);
GestureResult Chrome_OnLButtonUp (HWND hwnd, POINT pt);
void          Chrome_OnCancel   (HWND hwnd);

// ─── Synthetic-input entry points (CR-HARNESS) ────────────────────────────
//
// F42 scenarios target these directly. Both run the SAME lifecycle as the WndProc entries
// (onDown -> [if BeginDrag, onMove×N ->] onUp), so a scenario that passes against
// Chrome_Inject_Click is provably equivalent to a real-mouse click. PostMessage stays
// available for testing the WndProc itself but is not the default route for region-level
// scenarios.
//
// Chrome_Inject_Click: dispatch onDown with the given pt.
void Chrome_Inject_Click(HWND hwnd, const char* regionName, POINT pt);

// Chrome_Inject_Drag: dispatch onDown at down.
void Chrome_Inject_Drag(HWND hwnd, const char* regionName,
                         POINT down,
                         const std::vector<POINT>& mids,
                         POINT up);

// ─── Non-goals in v1 (amendment A5 deferrals; documented here so the
// header is self-contained) ───────────────────────────────────────────────
//
//   D1 — No WM_MOUSEWHEEL routing. Surfaces handle wheel locally until a
//        real consumer needs coordinated wheel across regions.
//   D2 — No hover-state tracking. WM_MOUSEMOVE with no button is not
//        dispatched to regions. Surfaces track hover with their own
//        mouseClient parameter when needed.
//   D3 — No WM_RBUTTONDOWN / context menu through the runtime. One new
//        GestureVerdict + a WM_RBUTTONDOWN entry point land when a
//        consumer arrives.
//   D4 — No multi-touch / pointer events. Single-mouse only.
//
// Each deferral converts to an amendment slot when a real consumer forces the design.

}  // namespace Chrome
