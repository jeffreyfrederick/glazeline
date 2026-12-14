// ────────────────────────────────────────────────────────────────────────────
// Glazeline — font picker (Polish #8).
//
// Fixed-size floating dialog for selecting a font family. Anchored-prominent left of the
// inspector — modeled on Figma's font picker (and on every modern Cmd+K-style searchable
// list): the panel stays put while filtering, only the listbox contents change. No dim
// backdrop — the picker reads as a lighter floating surface closer to the popup-menu
// vocabulary, not a modal-style "editor paused" emphasis.
//
// Architectural peer to Editor_Modal / Editor_Popup / Editor_ColorPicker. Shares vocabulary
// (DrawEditorPanel, DrawFloatingPanelShadow, the EditorTheme palette, Editor_StepFade +
// Editor_EaseOutCubic, the recessed-lozenge tokens) but owns its own composition.
//
// Why NOT built on Editor_ShowModal_Generic:
//   The modal primitive's body shape is title + body-lines + pills. The
//   font picker is search-input + scrollable-listbox. Shoehorning would
//   either bypass ModalBodyLine (losing the primitive) or extend the
//   modal with a non-modal body shape (coupling). The right reuse is
//   helpers — DrawEditorPanel + the panel render primitives + the dim
//   overlay alpha — not the primitive itself.
//
// Why NOT built on Editor_ShowPopup (Polish #8 first attempt):
//   The popup is a menu — sizes to fit content and resizes as items
//   change. The font picker is a dialog — fixed size, listbox scrolls
//   internally. The resize-on-filter behavior the popup naturally has
//   is the wrong UX for a picker (panel shifting under the cursor every
//   keystroke is jarring). Salvaged from that attempt: substring filter
//   logic, Spotlight keyboard model, WM_CHAR routing pattern, initial-
//   focus-scroll one-shot — all transferred to this TU.
//
// ─── Async-callback contract ─────────────────────────────────────────────
// Editor_ShowFontPicker returns IMMEDIATELY. No nested message pump. onPick fires ONCE when
// the user commits a selection (Enter on focused row, click on row). Cancel paths (Esc,
// click on dim backdrop) do NOT fire — same no-callback-on-cancel convention as the color
// picker. Caller's previous value is preserved untouched on cancel.
//
// ─── Input gating ────────────────────────────────────────────────────────
// The picker gates input at the EDITOR ENTRY-POINT level (editor_input.cpp's Editor_OnXxx),
// one step after the color picker:
//   1. Modal       → forward to Editor_Modal_OnXxx
//   2. Popup       → forward to Editor_Popup_OnXxx
//   3. ColorPicker → forward to Editor_ColorPicker_OnXxx
//   4. FontPicker  → forward to Editor_FontPicker_OnXxx (NEW)
//   5. Editor      → fall through
// main.cpp's WM_CHAR handler also probes Editor_FontPicker_IsActive() AFTER the
// color-picker gate so the picker's search buffer wins keystrokes when active.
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

// Show the picker. `families` is the alphabetized list of selectable font
// families (the caller is the inspector — passes CachedSystemFamilies()'s
// snapshot). The "(inherit)" / clear-override entry is added by the picker
// itself at the top of the list (callers do NOT include it in families).
//
// `anchorRect` is the source UI element's client-space rect (the
// inspector's font_family row). Used for spatial positioning: the panel
// anchors to the LEFT of the inspector, with auto-flip to the right
// when the left side doesn't fit (mirrors Editor_Popup's edge-flip).
//
// `currentFamily` is the zone's current font_family value. Empty = inherit.
// The picker pre-seeds focus to this if matching a list entry (or to the
// "(inherit)" row when empty) and scrolls it into view on the first frame.
//
// `onPick` fires with the chosen family on commit:
//   • family string non-empty → user picked that family
//   • family string empty     → user picked "(inherit)"
// Does NOT fire on cancel (Esc / click-outside).
//
// No-op if a picker is already active (drop-on-double-show, same as the
// modal / popup / color-picker).
void Editor_ShowFontPicker(HWND                                  hwnd,
                           D2D1_RECT_F                           anchorRect,
                           std::vector<std::wstring>             families,
                           std::wstring                          currentFamily,
                           std::function<void(std::wstring)>     onPick);

// True iff the picker is currently visible (open or closing tween in
// flight). Editor input gates probe this BEFORE forwarding to the
// picker's input handlers; main.cpp Render() probes it to step the
// open/close tween + render the panel.
bool Editor_FontPicker_IsActive();

// Per-frame tween step. Called from main.cpp Render() AFTER the color
// picker's StepAnim — ordering is for determinism (the picker doesn't
// co-render with the color picker in practice).
void Editor_FontPicker_StepAnim(float dt);

// Render the active picker. Called from main.cpp Render() AFTER all
// other floating surfaces so the picker sits above them in z-order
// (in practice they don't overlap; the ordering is deterministic by
// spec). Self-no-ops when not active.
void Editor_FontPicker_Render(float winW, float winH);

// Input forwarders. Each returns true when the picker consumed the
// message (caller's Editor_OnXxx should return true and the WndProc
// router returns 0).
bool Editor_FontPicker_OnKeyDown    (HWND hwnd, WPARAM wParam);
bool Editor_FontPicker_OnChar       (HWND hwnd, wchar_t ch);
bool Editor_FontPicker_OnLButtonDown(HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_FontPicker_OnLButtonUp  (HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_FontPicker_OnMouseMove  (HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_FontPicker_OnMouseWheel (HWND hwnd, WPARAM wParam, LPARAM lParam);
