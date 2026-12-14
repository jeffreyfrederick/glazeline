// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor modal infrastructure.
//
// Owns transient interactive overlays that gate input until the user makes a choice.
//
// ─── Generic primitive vs concrete wrappers ──────────────────────────────
// Editor_ShowModal_Generic takes title + body lines + pill list + callback; the renderer /
// input handlers operate purely on this generic state. The concrete wrappers
// (Editor_ShowModal_UnsavedChanges, Editor_ShowModal_DeleteConfirm) build their
// domain-specific body/pills and translate the generic int-indexed callback into a domain
// enum/bool. Adding a new modal type means writing one wrapper, not duplicating the
// render/input/animation surface.
//
// ─── Why a separate TU (not editor_chrome.cpp) ───────────────────────────
// Chrome surfaces (toolbar / status strip / tool rail / inspector) are docked,
// always-on-when-editor-on, animation-stepped against g_editorMode. Modals are transient,
// lifetime-scoped, and input-gating. Different lifecycle, different ownership domain.
//
// The modal does reuse chrome primitives (DrawEditorPanel from editor_chrome.h, the same
// g_fontCollEditor / g_fmtInspectorVal / g_fmtPillCenter formats, plus g_fmtModalTitle for
// the title, the same EditorTheme colors). It composes from existing chrome vocabulary but
// lives in its own TU.
//
// ─── Async-callback contract (no nested message pump) ────────────────────
// Editor_ShowModal_* returns IMMEDIATELY after setting up state. It does NOT spin its own
// message loop. The caller is expected to return from its own handler; the user's eventual
// choice fires the registered callback.
//
// Why async, not modal-loop: a nested PeekMessage/DispatchMessage inside WndProc would
// re-enter Render() and re-enter the Editor_OnXxx handlers, which would then need a
// re-entrancy guard. The async shape matches every other input event in this codebase:
// nothing blocks the pump.
//
// ─── Input gating ────────────────────────────────────────────────────────
// The modal gates input at the EDITOR ENTRY-POINT LEVEL (Editor_OnKeyDown /
// Editor_OnLButtonDown / Editor_OnLButtonUp / Editor_OnMouseMove in editor_input.cpp), NOT
// at the WndProc level. Each entry point early-returns to a corresponding
// Editor_Modal_OnXxx when Editor_Modal_IsActive() is true.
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

// ─── Generic modal primitive ───────────────────────────────────────────────
//
// One body line. Caller supplies pre-rendered text + color (theme accessed
// via the inline EditorTheme members in the wrappers) + optional indent flag.
// The renderer paints lines in order at kModalBodyLineH pitch.
struct ModalBodyLine {
    std::wstring text;
    D2D1_COLOR_F color;
    bool         indent;  // true = +6px left inset (used for bulleted list items)
};

// One pill. Caller supplies label + visual primary-or-neutral + commit policy.
//
// playCloseOut:
//   true  → on commit, animate the modal's 260ms ease-out close-tween before
//            firing the callback. The modal vanishes smoothly.
//   false → fire the callback IMMEDIATELY (no tween). For pills whose callback
//            destroys the window (Unsaved-Changes Save / Discard); the
//            DestroyWindow would cover any tween anyway, so skipping it
//            avoids a 260ms visual stall before the window vanishes. New
//            modals default this to true.
struct ModalPill {
    std::wstring label;
    bool         isPrimary;
    bool         playCloseOut;
};

// Show a generic modal. State globals are populated from the arguments; the modal
// renders/animates/handles input via the existing Editor_Modal_* surface below.
//   title           — modal title (rendered in g_fmtModalTitle bold).
//   body            — pre-rendered body lines, painted top-to-bottom.
//   pills           — semantic-index pill list. Pill 0 is conventionally the
//                      primary/positive action and paints on the RIGHT; pills
//                      paint right-to-left in declaration order, so pill N-1
//                      ends up on the left edge of the row.
//                      action convention: for destructive primaries, focus the
//                      non-destructive (dismiss) pill so reflexive Enter
//                      doesn't commit. For non-destructive primaries, focus
//                      the primary.
//   dismissIdx      — pill that fires on Esc / click-outside. Conventionally
//                      the Cancel pill.
//   onChoice        — fires with the chosen pill's semantic index after
//                      commit. Empty pills vector / out-of-range indices are
//                      caller bugs and will crash; assert at call site.
//
// No-ops with no callback fire when invoked while a modal is already active (single modal
// at a time; the second show is silently dropped).
void Editor_ShowModal_Generic(HWND                              hwnd,
                              std::wstring                      title,
                              std::vector<ModalBodyLine>        body,
                              std::vector<ModalPill>            pills,
                              int                               initialFocusIdx,
                              int                               dismissIdx,
                              std::function<void(int)>          onChoice);

// ─── Concrete wrapper: unsaved-changes prompt ──────────────────────────────
//
// Snapshots Persist_DirtyCount + Persist_DirtyProfileNames at call time
// (body/labels are stable across the modal's lifetime). Pills:
//   • idx 0: "Save All" / "Save"        — primary, playCloseOut=false
//   • idx 1: "Discard All" / "Discard"  — neutral, playCloseOut=false
//   • idx 2: "Cancel"                   — neutral, playCloseOut=true
// Initial focus: 0 (Save). Dismiss: 2 (Cancel).
// The Save/Discard playCloseOut=false preserves the pre-generalization
// behavior — the WM_CLOSE caller calls DestroyWindow in its onChoice and the
// window destruction tears the modal down immediately; animating the close
// would stall window destruction by 260ms.
//
// No-ops if invoked while a modal is already active.
enum class UnsavedChoice {
    SaveAll,
    DiscardAll,
    Cancel,
};
void Editor_ShowModal_UnsavedChanges(HWND hwnd,
                                     std::function<void(UnsavedChoice)> onChoice);

// ─── Concrete wrapper: delete-confirm prompt ───────────────────────────────
//
// Used by Editor_DeleteSelected when the selected node is a populated container (a
// container with any children). Empty containers and zones delete immediately without a
// prompt. Pills:
//   • idx 0: "Delete"  — primary, playCloseOut=true
//   • idx 1: "Cancel"  — neutral, playCloseOut=true
// Dismiss: 1 (Cancel).
//
// onChoice fires AFTER the close-out tween:
//   • true  → user committed Delete (caller proceeds with the mutation).
//   • false → user cancelled (Esc / click-outside / Cancel pill).
//
// No-ops if invoked while a modal is already active.
void Editor_ShowModal_DeleteConfirm(HWND                              hwnd,
                                    const std::wstring&               containerName,
                                    int                               childCount,
                                    std::function<void(bool)>         onChoice);

// True iff a modal is currently visible (openT > 0 OR active+closing tween).
// Callers should early-return from editor input handlers when this is true.
bool Editor_Modal_IsActive();

// Step the modal's open/close animation by `dt`. Called from main.cpp's
// Render() loop alongside the other Editor_StepFade sites. Self-no-ops when
// no modal is active.
void Editor_Modal_StepAnim(float dt);

// Render the active modal. Called from Render() AFTER all chrome surfaces
// (toolbar / status / rail / inspector) so the modal sits above everything.
// (winW, winH) are the current client-pixel dimensions — the modal panel is
// re-centered every frame from these, so window drag keeps the modal
// centered. Self-no-ops when no modal is active.
void Editor_Modal_Render(float winW, float winH);

// Input forwarders. Each returns true when the modal consumed the message
// (caller's Editor_OnXxx should return true and the WndProc router returns 0).
// `winW` / `winH` are needed for click hit-test against the per-frame-computed
// panel rect.
bool Editor_Modal_OnKeyDown    (HWND hwnd, WPARAM wParam);
bool Editor_Modal_OnLButtonDown(HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_Modal_OnLButtonUp  (HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_Modal_OnMouseMove  (HWND hwnd, LPARAM lParam, float winW, float winH);
