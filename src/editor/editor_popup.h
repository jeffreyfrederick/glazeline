// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor popup-menu infrastructure.
//
// Custom Direct2D popup menu, replacing the two TrackPopupMenuEx sites:
//   • Toolbar profile dropdown (editor_input.cpp WM_LBUTTONDOWN on the profile chip — opens
//     BelowRect, anchored to chip).
//   • Right-click context menu (main.cpp WM_NCRBUTTONUP — opens AtPoint, anchored to
//     cursor; available in both editor and runtime modes).
//
// ─── Why a separate TU (not editor_modal.cpp) ───────────────────────────
// Modals are one-at-a-time, input-blocking, focus-grabbing CTAs (Save / Discard / Cancel).
// Popups are anchored option lists with submenu support, click-outside-dismiss semantics,
// mouse-wheel overflow, and variable item counts. Different lifecycle, different state
// shape, and the popup needs nested rendering (parent + submenu panels) that the modal's
// flat 3-pill layout doesn't. Forcing them into one TU would either branch through every
// code path or force the popup to pay for modal-specific machinery (dim overlay,
// center-of-window layout, fixed pill count).
//
// The popup DOES reuse the modal's primitives — DrawEditorPanel, the EditorTheme palette,
// g_fmtPillCenter / g_fmtInspectorVal text formats, Editor_StepFade + Editor_EaseOutCubic.
// Shared vocabulary, separate composition logic.
//
// ─── Async-callback contract ─────────────────────────────────────────────
// Editor_ShowPopup returns IMMEDIATELY. No nested message pump. The supplied onChoice
// callback fires on:
//   • Item click (cmd > 0)        — the chosen item's cmd
//   • Click-outside / Esc / Dismiss (cmd == 0) — popup dismissed without selection
//
// Same shape as Editor_ShowModal_UnsavedChanges. Caller structures work as "show popup →
// return → pick up in callback."
//
// ─── Modal/popup interaction (synchronous-dismiss-before-callback) ───────
// When the popup's onChoice path eventually opens a modal (right-click → Close → WM_CLOSE →
// unsaved-changes modal), the popup MUST be torn down BEFORE the user callback fires. The
// internal firing path follows an explicit three-step ordering:
//
//   1. Capture chosen cmd into a local.
//   2. Null all popup state + ReleaseCapture.
//   3. Invoke the user callback with the local cmd.
//
// Step (2) makes the popup non-active so Editor_Popup_IsActive() returns false during the
// callback. The callback may legitimately open a modal (Editor_ShowModal_UnsavedChanges);
// by then the popup is fully gone, so the modal's dim overlay covers a clean canvas with no
// frame of popup-still-visible-during-modal-fade.
//
// This is documented as an explicit step, not relied on as a side effect.
// editor_popup.cpp's FireChoice() has a corresponding comment block.
//
// ─── Input gating ────────────────────────────────────────────────────────
// Same pattern as the modal — gates live at editor input entry-point level
// (editor_input.cpp's Editor_OnXxx). Order per handler:
//   1. if (Editor_Modal_IsActive())  → forward to modal handler
//   2. if (Editor_Popup_IsActive())  → forward to popup handler
//   3. existing editor-mode dispatch
//
// WM_NCRBUTTONUP in main.cpp also gets an explicit Editor_Modal_IsActive early-return —
// that handler doesn't go through Editor_OnXxx.
//
// ─── Submenu (one level deep) ────────────────────────────────────────────
// The right-click menu has one submenu (Profiles). PopupItem.submenu is recursive in type
// but capped to one level in practice — nothing in the slice scope authors nested-nested
// submenus, and the renderer doesn't grow a second submenu panel slot. A future slice that
// needs deeper nesting can lift the cap; the present implementation is explicitly one-level
// for clarity.
//
// Submenu opens to the right of its parent row, vertically centered on the row. Auto-flips
// horizontally (opens to the left) when right-edge would clip the screen. Parent panel
// auto-flips vertically (opens above the anchor) when bottom-edge would clip.
//
// Submenu open trigger: click on parent row fires immediately; hover on parent row arms an
// 280ms timer that fires the open transition. Hover into submenu keeps it open; hover into
// a NON-parent row of the main menu closes the submenu immediately. If users complain,
// follow-up can add the magic triangle.)
//
// ─── Threading ───────────────────────────────────────────────────────────
// UI thread only. State globals are not synchronized — every entry runs under WndProc on a
// single thread.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <functional>
#include <string>
#include <vector>

#include <windows.h>
#include <d2d1.h>

// Item kinds. Action fires its cmd on click; Submenu opens a flyout
// when hovered/clicked (its `cmd` is ignored); Separator is a non-
// selectable visual divider (its `label` and `cmd` are ignored).
enum class PopupItemKind { Action, Submenu, Separator };

struct PopupItem {
    PopupItemKind          kind = PopupItemKind::Action;
    std::wstring           label;          // ignored when Separator
    int                    cmd      = 0;   // dispatched on click (Action only)
    bool                   checked  = false;
    bool                   disabled = false;
    // persistent-toggle items (Always-on-top, Snap-to-edges) render their checked-state
    // accent in popupPersistentToggleAccent (gold) instead of inspectorAccent (cyan).
    // Signals to the user that toggling these persists across launches; transient toggles +
    // radio-style markers (profile selection) keep the cyan accent.
    bool                   isPersistentToggle = false;
    std::vector<PopupItem> submenu;        // Submenu only; one level deep
};

// Anchor mode for the popup panel.
//
//   BelowRect — the panel docks just below `anchorRect`, aligned to its
//               left edge by default. Auto-flips above when the panel
//               would clip the bottom edge.
//   AtPoint   — the panel anchors at `anchorRect.left`/`anchorRect.top`
//               (degenerate rect with topLeft = cursor). Auto-flips
//               above OR to the left as needed to stay on-screen.
enum class PopupAnchor { BelowRect, AtPoint };

// Show the popup. Captures the items by move. Returns immediately; onChoice fires on the
// eventual outcome:
//   • cmd > 0  — the user clicked an Action item, that item's cmd
//   • cmd == 0 — dismissed without selection (Esc / click-outside)
//
// If a popup is already active, the second call is dropped (no stacking) — same
// drop-on-double-show policy as the modal.
//
// Anchor coords are CLIENT space (the popup renders client-space). The right-click call
// site (WM_NCRBUTTONUP, screen coords) must call ScreenToClient before invoking
// Editor_ShowPopup.
//
// U3d — onCancel: optional hook fired EXACTLY ONCE on every teardown that doesn't commit a
// user choice (Esc / click-outside via dismiss-tween completion, AND every
// Editor_Popup_DismissImmediate site). Does NOT fire on item commit (FireChoice with cmd >
// 0). Idempotent via move-then-clear-then-call. Live-preview callers register both onChoice
// (commit path) and onCancel (revert path) — onFocusChange writes candidates as the user
// navigates; onCancel restores the stash; onChoice commits the candidate. Existing callers
// that omit the parameter get nullptr — no behavioral change. U3d — onFocusChange: optional
// hook fired each time the focused item settles on a new cmd. Wires through StepAnim's
// single per-frame choke so arrow nav + hover-move + same-frame focus-reset all dispatch
// via one path. Used by live-preview callers to write the candidate to the staged session
// as the user navigates the popup. At most one call per cmd change. Empty (nullptr) callers
// pay nothing.
void Editor_ShowPopup(HWND hwnd,
                      D2D1_RECT_F anchorRect,
                      PopupAnchor anchor,
                      std::vector<PopupItem> items,
                      std::function<void(int cmd)> onChoice,
                      std::function<void()> onCancel = nullptr,
                      std::function<void(int cmd)> onFocusChange = nullptr);

// True iff a popup is currently visible (open or closing tween in flight).
// Editor input handlers early-return to Editor_Popup_OnXxx when true.
bool Editor_Popup_IsActive();

// re-anchor support. DismissImmediate tears down the popup synchronously (no exit tween) so
// a fresh Editor_ShowPopup satisfies the drop-on-double-show guard via state. HitTestsPanel
// returns true when (px, py) is inside the main panel OR open submenu panel
// (cursor-inside-popup right-clicks are no-ops per OS convention).
void Editor_Popup_DismissImmediate();
bool Editor_Popup_HitTestsPanel(int px, int py);

// Step open/close tweens + hover-arm timer. Called once per frame from
// main.cpp's Render() AFTER Editor_Modal_StepAnim so the popup ordering
// is deterministic relative to the modal.
void Editor_Popup_StepAnim(float dt);

// Render the active popup. Called from Render() AFTER Editor_Modal_Render
// so the popup sits above the modal in z-order. (In practice the modal
// blocks the popup, so they never overlap; the ordering is for
// determinism, not for compositing.)
void Editor_Popup_Render(float winW, float winH);

// Input forwarders. Each returns true when the popup consumed the
// message (caller's Editor_OnXxx should return true and the WndProc
// router returns 0).
//
// `winW` / `winH` are needed for hit-test against the per-frame computed
// panel rect (and for screen-edge auto-flip in StepAnim).
bool Editor_Popup_OnKeyDown    (HWND hwnd, WPARAM wParam);
bool Editor_Popup_OnLButtonDown(HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_Popup_OnLButtonUp  (HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_Popup_OnMouseMove  (HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_Popup_OnMouseWheel (HWND hwnd, WPARAM wParam, LPARAM lParam);
