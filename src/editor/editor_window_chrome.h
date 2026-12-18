// ────────────────────────────────────────────────────────────────────────────
// Glazeline — borderless-window NC chrome helpers.
//
// Math + modal-loop choreography for borderless top-level windows that need to behave like
// standard Windows titlebars while owning their own non-client frame. The project's
// borderless window (the main runtime/editor HWND) uses a small set of WM_NC* gestures
// whose implementations are mechanical but non-trivial: drag-to-restore from maximized +
// (future) at-work-area predicates + (future) NCHITTEST edge-zone classification.
//
// ─── Origin ─────────────────────────────────────────────────────────────
// The proportional-restore math was written for main's WM_NCLBUTTONDOWN HTCAPTION handler
// and lifted here when a second window needed it. That window is gone; main is the only
// consumer today.
//
// ─── Future home for at-work-area predicates (do not move them now) ─────
//
// ToggleEditorMaximize keeps its file-static pre-max rect in main.cpp. It can lift here,
// parameterized on the consumer's pre-max rect by reference, if another borderless window
// needs it.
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
//                       file-static; main has g_editorPreMaxRect).
//                       Width/height define the restored size.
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
// Promoted from main.cpp (was file-static ClampPosToWorkArea). Consumers: main's
// Editor_ApplyWindowPositionOnEnter + main's runtime bootstrap. It lives here, with the
// other borderless-window chrome math, alongside Editor_RestoreFromMaximizedUnderCursor.
//
// In/out: x,y are clamped in-place. w,h are read-only sizing inputs.
void Editor_ClampPosToWorkArea(int& x, int& y, int w, int h);
