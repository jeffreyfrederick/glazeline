// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor dock window.
//
// A standalone top-level OS window (WS_POPUP | WS_THICKFRAME, owner = main HWND) used as
// the host surface for substantive editor sub-experiences (Content Editor, Preferences,
// future dock-class consumers). Distinct from the in-window content panel
// (editor_content_panel) — that surface lives inside the main HWND's render target and uses
// a bitmap-capture warp; the dock is a real second HWND on the desktop with its own pixels.
//
// SLICE 3.1 SCOPE — mechanical skeleton only.
//   • Window class L"GlazelineDock" (lazy registered, NativePopup_EnsureClass pattern at
//     editor_popup.cpp).
//   • CreateWindowExW with WS_POPUP | WS_THICKFRAME, owner = main HWND, centered 720x520
//     default. Persistence is 3.6.
//   • Borderless chrome: WM_NCCALCSIZE→0 / WM_NCACTIVATE→TRUE / WM_NCPAINT→0 /
//     WM_ERASEBKGND→1 — same defensive set the main WndProc installs at main.cpp against
//     borderless-popup frame flash.
//   • WM_PAINT: GDI FillRect with a dark stand-in fill. TEMPORARY — slice 3.2 replaces with
//     a per-dock ID2D1HwndRenderTarget.
//   • WM_KEYDOWN VK_ESCAPE → Close. WM_CLOSE → Close.
//   • Default thickframe edge-resize works.
//   • g_editorMode-gated at Open(): runtime mode never opens the dock.
//
// ─── Owner-modal pause (load-bearing close ordering) ──────────────────────
// The dock is owner-modal: main pauses input while the dock is up but keeps rendering.
// Implemented as two layers of defense:
//   (1) EnableWindow(mainHwnd, FALSE) at Open / TRUE at Close — Win32-native owner-modal.
//       Disables mouse + keyboard input to main; WM_PAINT / WM_TIMER still fire so
//       animations keep running.
//   (2) Editor_DockWindow_IsOpen() gates at the top of every Editor_On* entry point in
//       editor_input.cpp — covers the captured-input bypass (Win32 routes captured input to
//       its capturer regardless of enabled state, so a long-held drag at Open time could
//       otherwise reach main).
// Close ordering is load-bearing — see Editor_DockWindow_Close body.
//
// ─── Future N=2 consumer (Preferences) ────────────────────────────────────
// DockWindowDescriptor::skipWarp is a pre-provision for the Preferences N=2 consumer
// (orphan-token convention — declared now so 3.5's cross-window warp lands additively). No
// live consumer yet; Preferences slot is the natural one when it materializes.
//
// ─── Threading ────────────────────────────────────────────────────────────
// UI thread only. The dock shares the main message loop; no separate pump. State globals
// are not synchronized.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <functional>
#include <string>

#include <windows.h>
#include <d2d1.h>

// Open-time descriptor. Shape designed to grow additively across 3.2+ slices (D2D RT, body
// rendering, titlebar callbacks, save-prompt cascade); 3.1 consumed only `title` + the
// legacy `onClose`.
//
// TWO-PHASE CLOSE (Amendment A). Replaces the prior single onClose with onCloseDecision
// (INPUT-context, before warp) and onClosed (COMPLETION-context, at teardown). The split
// exists because the content-edit rollback runs ApplyFullLayoutPipeline + Content_
// ResumeWorker, which would re-enter inside main's BeginDraw if it fired from StepAnim's
// onCloseComplete (the 3.5 PostMessage fallback's anticipated hazard).
// Decision-in-input-context, teardown-at-completion makes the re-entrancy unreachable.
struct DockWindowDescriptor {
    std::wstring          title;                  // titlebar string (rendered in 3.3b)

    // Fired when the bottom-strip OK pill or Enter key commits. Content-surface hook: the
    // dock invokes onApply synchronously BEFORE closing so the host can persist / validate
    // / mutate state from a live-dock context. The close then routes through
    // Editor_DockWindow_Close → onCloseDecision → warp → onClosed. Returns false when the
    // work could not be saved; the dock then stays open so nothing is lost. If unset, OK is
    // equivalent to Cancel.
    std::function<bool()> onApply;

    // DECISION hook. Fires synchronously INSIDE Editor_DockWindow_Close BEFORE
    // Editor_Warp_RequestClose. Runs in INPUT context (a keyboard / mouse / WM_CLOSE
    // handler — NOT inside main's BeginDraw). Safe to call ApplyFullLayoutPipeline +
    // Content_ResumeWorker here.
    //
    // Content-host wires this to ContentPanel_RollbackEdits. After OK, the prior onApply
    // already cleared s_dirty, so this Rollback self-gates to no-op — same idempotence
    // pattern that protects the WM_DESTROY defensive tail below.
    //
    // Capture ordering note: the rollback executes BEFORE the DockOnCloseStart capture
    // (which re-captures the dock's current visual into the warp bitmap). The close warp
    // therefore shows REVERTED content, matching the canvas snap-back the user sees on the
    // artboard.
    std::function<void()> onCloseDecision;

    // TEARDOWN hook (renamed from `onClose` for clarity about timing). Fires at
    // DockOnCloseComplete, AFTER the warp's reverse animation and the canonical 3.1
    // teardown ordering (EnableWindow TRUE → SetActiveWindow → ReleaseContext →
    // DestroyWindow). Runs inside main's BeginDraw via StepAnim's T=0 trigger —
    // BeginDraw-safe operations ONLY (pure state clear).
    //
    // Content-host wires this to Editor_ContentPanel_DetachFromDock (also self-gated via
    // s_contentEditAttached so the WM_DESTROY defensive call is idempotent).
    std::function<void()> onClosed;
    // Pre-provisioned at 3.1 for the Preferences N=2 consumer; CONSUMED. When true, Open()
    // skips the warp animation and presents the dock immediately (CreateWindowExW +
    // CreateDockContext + EnableWindow(main, FALSE) + ShowWindow(dock, SW_SHOW)). Also
    // implicitly forced true at Open if the dest rect doesn't fit inside main's client (the
    // in-main-RT warp clips at main's edges — see editor_dock_window.cpp's fit-check +
    // DECISION-A AMENDMENT doc-comment).
    bool                  skipWarp = false;

    // warp source rect in MAIN-CLIENT coordinates. The warp animation lerps from sourceRect
    // to the dock's centered dest. Caller supplies a meaningful source — for the toolbar /
    // menu entry point that lands later, this will be the originating button's screen rect
    // (converted to main-client). The current Ctrl+Shift+D smoke harness passes a 120×80
    // main-client-center placeholder with a small upward Y rise per the 3.5 c2 audit Q6.
    // When skipWarp=true the field is ignored.
    D2D1_RECT_F           sourceRect = {};
};

// Open the dock with the given descriptor. NO-OP if a dock is already open
// (drop-on-double-show — mirrors the modal / popup / picker / content-panel
// convention). Load-bearing g_editorMode gate: returns immediately in
// runtime mode (the Ctrl+Shift+D keybind also gates on g_editorMode, this
// is the defense-in-depth layer covering any future programmatic caller).
//
// Open sequence (exact order, load-bearing — see body):
//   CreateWindowExW → EnableWindow(mainHwnd, FALSE) → ShowWindow(SW_SHOW).
void Editor_DockWindow_Open(HWND                          mainHwnd,
                            const DockWindowDescriptor&   desc);

// Close + tear down. Safe to call when no dock is open (no-op).
//
// Close sequence (exact order, load-bearing — see body):
//   EnableWindow(mainHwnd, TRUE) → SetActiveWindow(mainHwnd) →
//   DestroyWindow(dockHwnd).
// Re-enabling main BEFORE destroy prevents Windows from activating an
// arbitrary other window (possibly another app's) when the focused owned
// window is destroyed while its owner is still disabled.
void Editor_DockWindow_Close();

// True iff the dock HWND exists. Editor input-pause gates probe this at the
// top of every Editor_On* entry point in editor_input.cpp.
bool Editor_DockWindow_IsOpen();

// Returns the dock HWND, or nullptr if no dock is open. Do not cache across Open/Close
// cycles.
HWND Editor_DockWindow_GetHwnd();

// paint the dock warp bitmap at the lerped rect inside main's RT. Called from
// main.cpp:Render() AFTER Editor_ContentPanel_ Render (the floating-surface stacking
// order). Self-no-ops unless the dock is the active warp consumer in Opening or Closing —
// disambiguates from the panel consumer via a file-local s_dockIsWarpConsumer flag.
void Editor_DockWindow_RenderWarp(float winW, float winH);

// Dock Relay B1 (client-two chrome adoption).
//
// Returns the dock's contentViewport rect (the panel-content area, inside titlebar / above
// footer / inset by marginEdge on all four sides) in DOCK-CLIENT coordinates. The single
// source of truth for the three sites that previously hand-summed the same offsets:
//   1. RenderDockInto's content rect.
//   2. DockWndProc's WM_LBUTTONDOWN / MOUSEMOVE / LBUTTONUP click translation.
//   3. editor_content_panel.cpp's anchor translation (popup / picker anchor reverse-shift
//      back to dock-client).
// All three now read this rect; the chrome runtime's BuildDockStackSpec owns the
// computation. Returns a zero rect when no dock is open OR before the first RenderDockInto
// has populated the layout cache.
D2D1_RECT_F Editor_DockWindow_GetContentViewportRect();

// Dock Relay B1 — true iff the layout cache has been populated by at least one
// RenderDockInto. Callers (click-translation sites) gate on this so they don't read a zero
// rect before first paint.
bool Editor_DockWindow_HasLayoutCache();
