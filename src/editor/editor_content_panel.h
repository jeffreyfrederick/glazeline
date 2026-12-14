// ────────────────────────────────────────────────────────────────────────────
//
// Read-only window-flow render of a zone's authored content, opened by double-clicking a
// leaf zone on the artboard while in editor mode. U1' is purely a render surface — no
// caret, no editing, no commits. U2+ extends this same modal with the selection model,
// typing, chip insertion, and Save serialization.
//
// ─── v1 U1 Call 4 typography correction (load-bearing) ───────────────────
// U1' deliberately does NOT consume the artboard's `elem.layout` for editor rendering —
// that was v1's mistake (zone-sized layouts in zone typography bleeding into the editor).
// MakeWindowInputsFromText and MakeWindowInputsFromInline both BUILD their own panel-side
// IDWriteTextLayout using `g_fmtContentPanelBody` (Geist Medium 13px + EMERGENCY_BREAK +
// UNIFORM line spacing). Zone typography surfaces ONLY as the header summary STRING (e.g.
// "Geist 36px Bold Italic") — text, not visual fidelity. The editor shows STRUCTURE; the
// artboard shows RESULT.
//
// ─── Why standalone (not built on Editor_ShowModal_Generic) ──────────────
// Editor_ShowModal_Generic's body shape is `vector<ModalBodyLine>` at fixed pitch. The
// content panel's body is a flowing element sequence with multi-line wrap + window header
// chrome + per-kind chip rendering. That shape cannot compose into a line-pitched body;
// same reasoning as editor_font_picker (see editor_font_picker.h). Reuse helpers
// (DrawEditorPanel + Editor_StepFade + Editor_Field_DrawStroke + the theme palette), not
// the modal primitive.
//
// ─── Warp animation ──────────────────────────────
// Double-clicking a leaf zone in editor mode opens the panel via a ~300ms EaseOutCubic warp
// from the clicked zone's screen rect to the modal's centered final position, with a
// parallel opacity tween 0→1. Cancel / OK / Esc reverse the warp.
//
// Implementation: bitmap-based capture-and-blit. At warp-open start, the fully-laid-out
// panel renders into an off-screen ID2D1Bitmap (via ID2D1BitmapRenderTarget at destination
// size). During the warp, each frame DrawBitmap renders the captured bitmap at the
// interpolated rect with eased opacity. ClearType stays consistent throughout (the bitmap
// holds glyphs at native resolution; D2D scales the bitmap via linear interpolation). At
// warp-open completion, the bitmap is released and live rendering takes over. Warp-close
// re-captures the bitmap (so the close animation reflects any edits during Open state —
// relevant for U2+).
//
// The warp primitive is reusable: when a second consumer materializes (Preferences modal,
// future "open from anchor" surfaces), promote the private warp helpers in
// editor_content_panel.cpp to a shared file `editor_warp_modal.{h,cpp}`. Project N=2
// promotion discipline.
//
// ─── Window-flow render walk ─────────────────────────────────────────────
// The slide's elements render as a wrapping left-to-right flow of:
//   • Space       — small visible gap handle of `spaceWidth` width
//   • Variable    — yellow lozenge with `@tokenId` label
//   • Badge       — purple lozenge with `#badgeType` label
//   • Asset       — cyan lozenge: standalone shows image preview; inline (inside a window
//     body) shows `[asset]` text
// Walk wraps at element boundaries when the next element wouldn't fit on the current row.
// Per-frame rebuild (no caching) — fine at MVP content sizes per the v1 U2 audit
// experience.
//
// U1' walk produces a PanelWalkResult containing per-element screen placements. U2 will
// consume the structure for per-window-body caret tables; U5 will consume it for
// drag-reorder hit-testing.
//
// ─── Async-callback contract (no nested message pump) ────────────────────
// Editor_ShowContentPanel returns IMMEDIATELY after setting up state. It does NOT spin its
// own message loop. U1' has no edits, so there is no commit callback yet — U2 adds
// Content_Save wiring on OK.
//
// ─── Input gating ────────────────────────────────────────────────────────
// Gates input at the EDITOR ENTRY-POINT level (editor_input.cpp's Editor_OnXxx) as a 5TH
// GATE after Modal / Popup / ColorPicker / FontPicker:
//   1. Modal         → forward to Editor_Modal_OnXxx
//   2. Popup         → forward to Editor_Popup_OnXxx
//   3. ColorPicker   → forward to Editor_ColorPicker_OnXxx
//   4. FontPicker    → forward to Editor_FontPicker_OnXxx
//   5. ContentPanel  → forward to Editor_ContentPanel_OnXxx (NEW)
//   6. Editor        → fall through to the canvas
//
// F3 is also blocked while the panel is open — pressing F3 to exit editor mode would yank
// the panel's parent out from under it. The block is installed at U1' (not deferred) so U2+
// inherits commit-loss prevention for free.
//
// ─── Threading ───────────────────────────────────────────────────────────
// UI thread only. State globals are not synchronized — every entry runs under WndProc on a
// single thread.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>

#include <windows.h>
#include <d2d1.h>

// ─── Path C migration: content-edit is dock-hosted ─────────
//
// The panel TU survives as the dock's CONTENT-EDIT IMPLEMENTATION home. All the panel's
// state machinery (selection / undo / dirty / edit targets) stays file-local; what changes
// is the host: instead of a modal-in-main-RT with its own warp, the content edit attaches
// to a dock open via Editor_DockWindow_Open. The dock owns the warp; the panel owns the
// content surface inside the dock's body.
//
// Lifecycle:
//   Editor_OnLButtonDblClk (editor_input.cpp) →
//     Editor_ContentPanel_AttachToDock(zoneId)   // state seeded
//     Editor_DockWindow_Open(desc with onApply / onCloseDecision /
//                            onClosed wired to Commit / Rollback /
//                            Detach)
//   ...edit session...
//   Dock close (OK / Cancel / Esc / X / WM_CLOSE) →
//     onApply (OK only)      → ContentPanel_CommitEdits
//     onCloseDecision (all)  → ContentPanel_RollbackEdits (idempotent
//                                                          via s_dirty)
//     warp reverse animation
//     onClosed (all)         → Editor_ContentPanel_DetachFromDock
//
// Commit/Rollback are pure functions on g_contentZones — safe to call repeatedly because
// both self-gate on s_dirty.

// Seed the content-edit state for `zoneId`. Resolves the edited-zone index in
// g_contentZones (id-override first, role-match default), captures the carousel slice
// (groupIdx/itemIdx from the live g_zones), clears selection / undo / dirty state. Caller
// is expected to follow with Editor_DockWindow_Open passing the descriptor wiring this
// attach's lifecycle.
//
// BUG-4 AMENDMENT — RETURNS BOOL. true ⇒ attachment landed (both FindZoneById succeeded AND
// a content zone bound via id-override or role-match). false ⇒ resolution failed; NO state
// seeded, attachment flag stays false, caller must NOT open the dock. "Zone unresolvable
// between click and attach" becomes a clean no-op instead of a crash trigger.
//
// Drop-on-double: harmless to call twice — second successful call re-seeds. The dblclk
// handler gates on Editor_DockWindow_IsOpen() (Amendment C) before attempting Attach to
// avoid seeded-then-cleared churn during a close warp.
bool Editor_ContentPanel_AttachToDock(const std::wstring& zoneId);

// Drop any in-progress chip, text or scrollbar drag (mouse capture was lost).
void Editor_ContentPanel_CancelDrag();

// Pure state clear — drops the attachment, clears edit machinery,
// releases the snapshot. BeginDraw-safe (no ApplyFullLayoutPipeline,
// no Content_ResumeWorker). Wired to the dock's onClosed (teardown
// context). Self-gates via s_contentEditAttached so repeat calls
// no-op.
void Editor_ContentPanel_DetachFromDock();

// BUG-4 AMENDMENT — drain the deferred-dock-close flag. Returns true (and clears the flag)
// when RenderInto requested a close during a render pass; false otherwise. The CALLER is
// responsible for firing Editor_DockWindow_Close on true return — but ONLY from a
// post-EndDraw context (the whole point of the defer/drain is to keep destructive calls out
// of BeginDraw scopes; see s_deferredDockClose banner in editor_content_panel.cpp for the
// full rule).
//
// Both EndDraw callers MUST drain (Pin 1 of the amendment):
//   • main.cpp Render() after main's EndDraw.
//   • editor_dock_window.cpp DockWndProc WM_PAINT after dock's EndDraw.
bool Editor_ContentPanel_ConsumeDeferredDockClose();

// EFFECT-LIVENESS amendment — drain the deferred-reapply flag. Returns
// true (after invoking ReapplyContent internally) when a popup callback
// queued a content mutation; false otherwise. Drains the editor-mutation
// (g_contentZones) → render-source (g_zones) bridge that typed-char +
// Ctrl+Z/Y already call synchronously. Popup callbacks defer because
// StepAnim-fired ones run inside main's BeginDraw — see s_deferredReapply
// banner in editor_content_panel.cpp.
//
// Both EndDraw-adjacent sites MUST drain (Pin 1):
//   • main.cpp Render() after EndDraw — on true return, bump InvalidateRect
//     on the dock HWND so the freshly-reapplied g_zones makes it onto
//     screen this frame.
//   • editor_dock_window.cpp DockWndProc WM_PAINT HEAD (before BeginDraw)
//     — the invalidate-triggered paint that follows consumes the fresh
//     g_zones for free; no need to bump invalidate.
bool Editor_ContentPanel_ConsumeDeferredReapply();

// EFFECT-LIVENESS amendment — animation-driving predicate. True iff the
// currently-attached edited slide contains any element with a time-varying
// effect (alpha advances per frame in ComputeEffectAlpha). Used by the
// dock's anim-timer to stay alive on a 16ms tick — the dock has no
// per-frame idle render, and event-driven WM_PAINT alone would freeze
// a breathing alpha one tick in. Cheap walk over slide.elements (and
// Inline children) of the edited slide; called from the dock's
// DockAnimAtRest predicate and post-paint kick.
bool Editor_ContentPanel_HasLiveTimeVaryingEffect();

// Render the attached content into `contentRect` (in the active
// render context — caller is the dock's RenderDockInto under
// SetActiveRenderContext(s_dockCtx)). Self-no-ops when no content
// is attached, so the unattached Ctrl+Shift+D harness path leaves
// the dock's content area empty.
void Editor_ContentPanel_RenderInto(D2D1_RECT_F contentRect);

// Pure commit — writes the dirty g_contentZones to disk via
// Content_Save. No-op when not dirty. Wired to dock's onApply.
// BeginDraw-safe? No — Content_Save spawns disk I/O but doesn't
// re-enter the renderer. Wired to onApply (INPUT-context only).
// Returns false when the file could not be written (or the user declined to
// overwrite a newer version); edits stay in memory and stay dirty.
bool ContentPanel_CommitEdits();

// True while the open session has edits that OK would write.
bool Editor_ContentPanel_HasUnsavedChanges();

// Pure rollback — restores the pre-edit zone snapshot when dirty,
// then re-runs ApplyFullLayoutPipeline + Content_ResumeWorker so
// the canvas reverts to last-saved state IMMEDIATELY (visible
// snap-back before the close warp completes). Self-gates via
// s_dirty so repeat calls (canonical fires once; defensive
// WM_DESTROY may fire again) no-op. Wired to dock's onCloseDecision
// (INPUT context — the layout pipeline + worker resume run safely
// here, NOT inside main's BeginDraw).
void ContentPanel_RollbackEdits();

// Input forwarders. Called from DockWndProc with dock-local
// coordinates; the dock handler is responsible for hit-testing the
// content area band [titlebarHeight, clientH - footerStrip) before
// forwarding. Each returns true when the content edit consumed the
// message; dock returns 0 on consume.
bool Editor_ContentPanel_OnKeyDown    (HWND hwnd, WPARAM wParam);
bool Editor_ContentPanel_OnChar       (HWND hwnd, wchar_t ch);
bool Editor_ContentPanel_OnLButtonDown(HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_ContentPanel_OnLButtonUp  (HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_ContentPanel_OnMouseMove  (HWND hwnd, LPARAM lParam, float winW, float winH);
bool Editor_ContentPanel_OnMouseWheel (HWND hwnd, WPARAM wParam);

// True iff a content edit is attached to a live dock. Used by:
//   - DockWndProc input branches (gate forwarding to OnKey/Char/LBtn);
//   - editor_dock_window.cpp:RenderDockInto (gate Editor_ContentPanel_
//     RenderInto so the empty harness path doesn't draw).
// NOT a substitute for Editor_DockWindow_IsOpen — the dock can be open
// without content attached (Ctrl+Shift+D harness).
bool Editor_ContentPanel_IsAttached();

// True while a chip drag-to-reorder is armed/active. DockWndProc uses this to keep
// forwarding WM_MOUSEMOVE and to hold mouse capture across the whole drag, even when the
// cursor leaves the content viewport, so the ghost + drop indicator track smoothly and the
// drop still commits.
bool Editor_ContentPanel_IsDragging();

// PART 1b — WM_APP test-command hook entry points. Direct dispatch to the file-static
// Undo/Redo so the F42 harness can drive Ctrl+Z/Y equivalents via PostMessage instead of
// SendInput. Same behavior as VK_Z/VK_Y arriving via DockWndProc's WM_KEYDOWN gate, but
// routed through main's WM_APP gate (env-gated on GLAZELINE_INSPECTOR_TRACE so production
// builds with the env unset pay zero cost — the WM_APP gate self-no-ops). Self-gate on
// attachment: no-op when content panel isn't hosted. See main.cpp's WM_APP gate for the
// routing.
void Editor_ContentPanel_TestCommand_Undo();
void Editor_ContentPanel_TestCommand_Redo();
