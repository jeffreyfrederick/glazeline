// ────────────────────────────────────────────────────────────────────────────
// Glazeline — borderless-window NC chrome helpers.
//
// Math + modal-loop choreography for borderless top-level windows that need to behave like
// standard Windows titlebars while owning their own non-client frame. The project's
// borderless windows (main runtime/editor HWND + the editor dock HWND) share a small set of
// WM_NC* gestures whose implementations are mechanical enough to share but non-trivial
// enough to resist duplication: drag-to-restore from maximized + (future) at-work-area
// predicates + (future) NCHITTEST edge-zone classification.
//
// ─── N=2 promotion ──────────────────────────────────────────────────────
// Promoted as the dock's drag-to-restore (3.6c) arrives — the SECOND consumer of the
// proportional-restore math originally written for main's WM_NCLBUTTONDOWN HTCAPTION
// handler. Per the project's promote-on-second-consumer rule, the math lands here once and
// both consumers route through it.
//
// ─── Future home for at-work-area predicates (do not move them now) ─────
//
// Same reasoning applies to ToggleEditorMaximize / ToggleDockMaximize: shared math but
// per-window file-static pre-max rects. They can lift here when N=3 materializes,
// parameterizing on the consumer's pre-max rect by reference. Until then they stay
// duplicated under D3.
//
// ─── Threading ──────────────────────────────────────────────────────────
// UI thread only. All entry points are called from a WndProc on the thread that owns the
// HWND.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <windows.h>

// Drag-from-maximized → restore the window to `preMaxRect`'s dimensions,
// positioned so the cursor stays at the SAME proportional X within the
// restored width and the SAME screen Y (which places the cursor in the
// same chrome-strip pixel of the restored window, since the chrome strip
// starts at the window's top edge for every borderless caller).
//
// Pure math + a single SetWindowPos. Caller owns the gate (is-maximized
// predicate, pre-max-rect availability, DragDetect timing) — this helper
// just executes the geometric move.
//
// Mirrors the standard Windows titlebar gesture: when the user grabs the
// chrome of a maximized window and drags, the window un-maximizes
// mid-drag AND repositions itself proportionally so the cursor doesn't
// "jump" relative to the window. The caller's DefWindowProc HTCAPTION
// drag loop then enters cleanly: it reads the (newly-set) window rect
// when entering its modal loop and tracks cursor delta from there.
//
// Parameters:
//   hwnd              — window to restore.
//   preMaxRect        — captured pre-maximize window rect (consumer's
//                       file-static; main has g_editorPreMaxRect, dock
//                       has s_dockPreMaxRect). Width/height define the
//                       restored size.
//   cursorScreenX/Y   — cursor screen position at the moment the drag
//                       was detected (LOWORD/HIWORD of WM_NCLBUTTONDOWN's
//                       lParam — caller passes the ORIGINAL click point,
//                       which is guaranteed to be in the chrome strip;
//                       the cursor may have wandered by the time
//                       DragDetect returns true).
//
// No-op when preMaxRect is empty (width or height ≤ 0).
void Editor_RestoreFromMaximizedUnderCursor(HWND        hwnd,
                                              const RECT& preMaxRect,
                                              int         cursorScreenX,
                                              int         cursorScreenY);

// Clamp a desired top-left so a window of size (w,h) lands as on-screen as possible on the
// monitor nearest to the proposed rect. When the window is larger than that monitor's work
// area on some axis, the axis's coordinate pins to the work-area edge (so the user can
// still reach the chrome strip / edge handles) — never shrink, matching how a real Windows
// window behaves when its persisted size exceeds the current display geometry.
//
// Promoted from main.cpp (was file-static ClampPosToWorkArea). N=3 consumers: main's
// Editor_ApplyWindowPositionOnEnter + main's runtime bootstrap + dock Open (3.6b
// restore-persisted-rect path). The promote brings the helper to the natural domain home
// (borderless-window chrome math) alongside Editor_RestoreFromMaximizedUnderCursor.
//
// In/out: x,y are clamped in-place. w,h are read-only sizing inputs.
void Editor_ClampPosToWorkArea(int& x, int& y, int w, int h);
