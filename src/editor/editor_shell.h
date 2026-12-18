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

#include "editor_design_system.h"   // frame tokens: gapFrame, barHeight, leftPanelWidth,
                                    // inspectorWidth
#include "editor_chrome.h"          // kStatusStripHeightPx, consumed by the bottom reserve.
                                    // chrome.h does not include shell.h — no circular
                                    // dependency.

// Editor-wide mode discriminator. Runtime is the production render path;
// LayoutEdit activates the shell, the canvas frame, the inspector, the
// toolbar/rail/status chrome, and the selection / drag interaction model.
enum class EditorMode { Runtime, LayoutEdit };

// The active mode global. Storage lives in main.cpp; this is the
// declaration so any TU including editor_shell.h can read or compare it.
extern EditorMode g_editorMode;

// The editor frame (phase 2a, GLAZELINE_REDESIGN.md section 4): a top bar across the
// window, then three columns that run to the bottom edge: the left panel, the middle
// column and the inspector. The middle column holds the tool row, the canvas and the
// status line.
//
//   ┌──────────────────────────── top bar ─────────────────────────────┐
//   ├────────────┬─────────────────────────────────────┬───────────────┤
//   │            │              tool row               │               │
//   │    left    ├─────────────────────────────────────┤   inspector   │
//   │   panel    │      interior (framed canvas)       │               │
//   │            ├─────────────────────────────────────┤               │
//   │            │             status line             │               │
//   └────────────┴─────────────────────────────────────┴───────────────┘
//
// Every gap, window edge and between panels, is EditorSemantic::gapFrame (s12). The
// tracks are fixed sizes from the design system, so the frame is a short token sum; the
// controls inside each panel are laid out with Clay.
//
// Reserves are the pixels around the interior, used to size the window around the canvas.
static constexpr float kEditorShellTopReservePx    =
    EditorSemantic::gapFrame + EditorSize::barHeight     // top bar
  + EditorSemantic::gapFrame + EditorSize::barHeight     // tool row
  + EditorSemantic::gapFrame;                            // tool row → canvas
static constexpr float kEditorShellBottomReservePx =
    EditorSemantic::gapFrame + kStatusStripHeightPx      // canvas → status line
  + EditorSemantic::gapFrame;                            // status line → window bottom
static constexpr float kEditorShellLeftReservePx   =
    EditorSemantic::gapFrame + EditorSize::leftPanelWidth
  + EditorSemantic::gapFrame;
static constexpr float kEditorShellRightReservePx  =
    EditorSemantic::gapFrame + EditorSize::inspectorWidth
  + EditorSemantic::gapFrame;

// EditorShell — the frame's panel rects in editor mode (the panels' own outlines, gaps
// already taken out):
//   toolbarSlot   — the top bar
//   leftPanelSlot — the left panel, top bar to window bottom
//   toolRowSlot   — the tool row at the top of the middle column
//   interior      — the framed design surface where the canvas renders
//   statusSlot    — the status line at the bottom of the middle column
//   inspectorSlot — the inspector, top bar to window bottom
//
// In runtime mode the shell collapses (interior == full client, all panels zero-area), so
// production output is unchanged.
struct EditorShell {
    D2D1_RECT_F toolbarSlot;
    D2D1_RECT_F leftPanelSlot;
    D2D1_RECT_F toolRowSlot;
    D2D1_RECT_F statusSlot;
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
    const float g    = EditorSemantic::gapFrame;
    const float bar  = EditorSize::barHeight;
    // Columns.
    const float leftL = g;
    const float leftR = leftL + EditorSize::leftPanelWidth;
    const float inspR = clientW - g;
    const float inspL = inspR - EditorSize::inspectorWidth;
    const float midL  = leftR + g;
    const float midR  = inspL - g;
    // Rows.
    const float barTop    = g;
    const float barBottom = barTop + bar;
    const float colTop    = barBottom + g;        // top of the three columns
    const float colBottom = clientH - g;
    const float rowBottom = colTop + bar;         // tool row
    const float statusTop = colBottom - kStatusStripHeightPx;

    s.toolbarSlot   = {g,     barTop,          clientW - g, barBottom};
    s.leftPanelSlot = {leftL, colTop,          leftR,       colBottom};
    s.toolRowSlot   = {midL,  colTop,          midR,        rowBottom};
    s.interior      = {midL,  rowBottom + g,   midR,        statusTop - g};
    s.statusSlot    = {midL,  statusTop,       midR,        colBottom};
    s.inspectorSlot = {inspL, colTop,          inspR,       colBottom};
    s.active        = true;
    return s;
}
