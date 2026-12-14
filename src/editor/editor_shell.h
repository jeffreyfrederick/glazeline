// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor shell (4-edge chrome layout).
//
// "embedded design application" model. In editor mode the HWND grows so the shell wraps the
// authored canvas on all four sides:
//
//   ┌─ kEditorShellTopReservePx ───────────────────────────────────────┐
//   │                       toolbar slot                                │
//   ├──────┬──────────────────────────────────────────┬─────────────────┤
//   │      │                                          │                 │
//   │ rail │              interior viewport           │   inspector     │
//   │ slot │     (framed canvas + stage padding)      │      slot       │
//   │      │                                          │                 │
//   ├──────┴──────────────────────────────────────────┴─────────────────┤
//   │                       status slot                                 │
//   └─ kEditorShellBottomReservePx ─────────────────────────────────────┘
//
// In runtime mode the shell collapses (interior == full client, all slots zero-area,
// active=false) so production code paths see the same geometry they did before the shell
// existed.
//
// extracted from main.cpp. Header-only — the resolver is short and inline-eligible,
// matching the prior `static inline` impl.
//
// EditorMode lives here for now as the editor-wide mode discriminator. First needed by
// Editor_ResolveShell's runtime/edit branch. If a future slice creates a dedicated
// editor-state header, EditorMode moves with it.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

#include "editor_design_system.h"   // shell top reserve derived from
                                    // EditorSemantic::gapTight + EditorSize::titlebarHeight
#include "editor_chrome.h"          // chrome geometry constants
                                    // (kInspectorRightGapPx, kToolRailWidthPx/LeftGapPx,
                                    // kStatusStripHeightPx/BottomGapPx) consumed by the
                                    // reserve derivations below. chrome.h does not include
                                    // shell.h — verified no circular dependency.

// Editor-wide mode discriminator. Runtime is the production render path;
// LayoutEdit activates the shell, the canvas frame, the inspector, the
// toolbar/rail/status chrome, and the selection / drag interaction model.
enum class EditorMode { Runtime, LayoutEdit };

// The active mode global. Storage lives in main.cpp; this is the
// declaration so any TU including editor_shell.h can read or compare it.
extern EditorMode g_editorMode;

// Shell reserves. Pixels on the outside of the interior viewport.
//
// CANVAS-FACING CONSISTENCY RULE: every chrome surface has the same canvas-facing breathing
// gap, expressed by EditorSemantic::gapChromeToCanvas. All four reserves derive their
// canvas-facing component from this single token; the surface's own dimension and
// window-edge gap make up the other two terms. Any future retune of the canvas-facing gap
// flows through to all four surfaces.
//
//   Top reserve     = window-edge gap (gapTight) + toolbar height + canvas-facing gap
//   Bottom reserve  = canvas-facing gap + status strip height + window-edge gap (s4)
//   Left reserve    = window-edge gap (s4) + rail width + canvas-facing gap
//   Right reserve   = canvas-facing gap + inspector width + window-edge gap (s4)
//
// Window-edge gap consistency is FLAGGED (toolbar 8/8 symmetric vs rail/status/inspector
// using 4 at window edge) but DEFERRED to a separate audit. Mixing canvas-facing and
// window-edge consistency conflates two distinct concerns; the canvas-facing rule lands
// first.
static constexpr float kEditorShellTopReservePx    =
    EditorSemantic::gapTight              // window-edge gap (toolbar top → window top)
  + EditorSize::titlebarHeight            // toolbar height
  + EditorSemantic::gapChromeToCanvas;    // canvas-facing gap (toolbar bottom → canvas top)
static constexpr float kEditorShellBottomReservePx =
    EditorSemantic::gapChromeToCanvas     // canvas-facing gap (status top → canvas bottom)
  + kStatusStripHeightPx                  // status strip height
  + kStatusStripBottomGapPx;              // window-edge gap (status bottom → window bottom)
static constexpr float kEditorShellLeftReservePx   =
    kToolRailLeftGapPx                    // window-edge gap (rail left → window left)
  + kToolRailWidthPx                      // rail width
  + EditorSemantic::gapChromeToCanvas;    // canvas-facing gap (rail right → canvas left)
static constexpr float kEditorShellRightReservePx  =
    EditorSemantic::gapChromeToCanvas     // canvas-facing gap (inspector left → canvas right)
  + EditorSize::inspectorWidth            // inspector panel width
  + kInspectorRightGapPx;                 // window-edge gap (inspector right → window right)

// EditorShell — the 4-edge chrome layout in editor mode. The shell wraps the authored
// canvas on all four sides:
//   toolbarSlot   — top strip (full client width)
//   statusSlot    — bottom strip (full client width)
//   railSlot      — left strip, between toolbar and status
//   inspectorSlot — right strip, between toolbar and status
//   interior      — the framed design surface where the canvas renders
//
// In runtime mode the shell collapses (interior == full client), so callers get identity
// geometry and production output is bit-identical to pre-28.1c.
struct EditorShell {
    D2D1_RECT_F toolbarSlot;
    D2D1_RECT_F statusSlot;
    D2D1_RECT_F railSlot;
    D2D1_RECT_F inspectorSlot;
    D2D1_RECT_F interior;
    bool        active;
};

// Resolve the editor shell for the given client dimensions. Cheap — no
// allocations, ~20 float ops; callers needn't cache. Runtime mode returns
// the identity shell (interior == full client, all slots zero-area,
// active=false) so production code paths see the same geometry they did
// before the shell existed.
inline EditorShell Editor_ResolveShell(float clientW, float clientH)
{
    EditorShell s{};
    if (g_editorMode != EditorMode::LayoutEdit) {
        s.interior = {0.0f, 0.0f, clientW, clientH};
        s.active   = false;
        return s;
    }
    const float L = kEditorShellLeftReservePx;
    const float R = kEditorShellRightReservePx;
    const float T = kEditorShellTopReservePx;
    const float B = kEditorShellBottomReservePx;
    s.toolbarSlot   = {0.0f,        0.0f,        clientW,     T};
    s.statusSlot    = {0.0f,        clientH - B, clientW,     clientH};
    s.railSlot      = {0.0f,        T,           L,           clientH - B};
    s.inspectorSlot = {clientW - R, T,           clientW,     clientH - B};
    s.interior      = {L,           T,           clientW - R, clientH - B};
    s.active        = true;
    return s;
}
