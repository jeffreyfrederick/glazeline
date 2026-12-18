// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor inspector panel.
//
// Promoted from editor_chrome's inspector block.
//
//   • editor_chrome.{h,cpp}      — owns Editor_InspectorRect (mount math),
//     Editor_PointInsideInspector (hit-test), g_inspectorOpenT + kInspectorOpenSec, and the
//     kInspector*Px chrome-reserve geometry constants (Width, side gaps, bottom reserve).
//
//   • editor_inspector.{h,cpp}   — owns the panel render BODY, the section model +
//     collapsible framework, per-section render bodies, Geometry edit state, and the
//     Editor_Undo_Begin / Commit / Abort integration.
//
// main.cpp's Render() calls RenderInspectorPanel each frame; the panel uses
// Editor_InspectorRect (from chrome) to know where to draw, then renders its body inside.
//
// Ownership invariants (inherited closure):
//
//   • Invariant 8 — editor-overlay-only. Runtime mode self-no-ops at g_inspectorOpenT ≈ 0.
//     The TU adds nothing to the runtime render path; layout dumps stay byte-identical
//     against the build/dump_pre_phase30_5_3k baseline.
//
//   • Invariant 9 — drafts explicit. Inspector edits route through Editor_Undo_Begin →
//     mutate g_cfg.profiles[idx] → Editor_Undo_Commit, exactly like drag-resize gestures.
//     No settings.json side effects; Save / Discard are the only paths back to disk.
//
// Threading: UI thread only. The content worker (the only other thread) never touches g_cfg
// or the editor TUs.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include "../scene_types.h"   // DisplayProfile

// ─── Section identifier vocabulary ─────────────────────────────────────────
// Stable internal keys consumed by the collapse-state map. NOT display strings — renaming
// the user-visible label (e.g., "Typography" → "Type & Animation") must not reset the
// user's collapse state. Display strings live alongside the section body lambdas inside
// editor_inspector.cpp.
//
// String literals (not enum) because the storage map is keyed by std::wstring for
// forward-compat: future settings.json persistence (F15) serializes these verbatim.
namespace InspectorSectionKeys {
    // kPath removed alongside the PATH section render (redundant with the status-bar
    // breadcrumb). The constant had no collapse-state consumer (PATH was non-collapsible).
    inline constexpr const wchar_t* kType              = L"type";
    inline constexpr const wchar_t* kIdentity          = L"identity";
    inline constexpr const wchar_t* kGeometry          = L"geometry";
    inline constexpr const wchar_t* kTypography        = L"typography";
    inline constexpr const wchar_t* kBehavior          = L"behavior";
    inline constexpr const wchar_t* kRender            = L"render";
    inline constexpr const wchar_t* kAnimation         = L"animation";
    inline constexpr const wchar_t* kEffectsBackground = L"effects.background";
    inline constexpr const wchar_t* kEffectsOverlay    = L"effects.overlay";
    inline constexpr const wchar_t* kEffectsShadow     = L"effects.shadow";
    inline constexpr const wchar_t* kEffectsFade       = L"effects.fade";
    inline constexpr const wchar_t* kStructure         = L"structure";
    // Grid container configurator section (rows / cols / rowGap / columnGap pills +
    // display-only matrix). Renders only when the selected container has type == Grid.
    inline constexpr const wchar_t* kGrid              = L"grid";
    // ARRANGE card (containers and the strip): Direction, Gap, Padding.
    inline constexpr const wchar_t* kArrange           = L"arrange";
}

// ─── Render entry point ────────────────────────────────────────────────────
// Pre-conditions: g_rt + g_dynBrush + g_fmtInspectorHead + g_fmtInspectorVal
// are non-null. The renderer in main.cpp verifies. Self-no-ops when
// g_inspectorOpenT < ~0.001, so callers can issue the call unconditionally
// without paying a measurable cost during the off state.
//
// Inspector body reads from chrome the mount rect via Editor_InspectorRect;
// renders sections in fixed order; routes click + keyboard input through
// the editor_input side surface declared below.
void RenderInspectorPanel(const DisplayProfile& p, float winW, float winH);

// ─── Click handling (5a-2 / 5a-4 / 5a-6) ───────────────────────────────────
// Section headers double as collapse-toggle affordances; editable Geometry fields are
// click-to-focus surfaces. Each frame the renderer publishes both hit-rect arrays; this
// helper walks them at click time and either toggles a section's collapse state OR moves
// field focus to the clicked field. Returns true iff the click was consumed.
//
// Caller (editor_input.cpp's WM_LBUTTONDOWN) chains this BEFORE
// Editor_PointInsideInspector's panel-swallow so header / field clicks aren't absorbed by
// the swallow. Caller is responsible for InvalidateRect on a true return.
//
// Q2 auto-flush: when the click targets a DIFFERENT field than the currently-focused one
// (or any section header while a field is focused), the previous edit is flushed first via
// Editor_Inspector_FlushOnFocusChange (commit-when-valid / cancel-when-invalid). hwnd is
// needed for the flush path's InvalidateRect + ApplyFullLayoutPipeline calls.
// Release the inspector's own text formats (the panel title). Call at shutdown.
void Editor_Inspector_ReleaseFormats();

// Opens an inspector card and scrolls the inspector to it on the next frame (the canvas
// quick bar's Overlay, Shadow, Type and Colors). key: L"effects.overlay", L"effects.shadow",
// L"typography", L"chrome.brand.background".
void Editor_Inspector_RevealSection(const wchar_t* key);
// Edit text (the brand's quick bar): reveal the brand's TEXT card and focus its Text field
// with the whole text selected, so typing replaces it. Call with the brand selected.
void Editor_Inspector_EditBrandText(HWND hwnd);
// After Add zone: focus the zone's Name field with the whole name selected, so typing
// renames it. Focus alone changes nothing (no undo step). Call with the zone selected.
void Editor_Inspector_EditZoneName(HWND hwnd, const std::wstring& zoneId);

bool Editor_Inspector_HandleClick(HWND hwnd,
                                  float winW, float winH,
                                  float px, float py);

// ─── Field edit lifecycle (5a-4) ───────────────────────────────────────────
// True iff a Geometry field is currently focused (caret visible, buffer
// receiving keystrokes). editor_input.cpp uses this to route WM_CHAR /
// WM_KEYDOWN to the inspector when applicable.
bool Editor_Inspector_HasFocus();

// Cancel the in-flight edit without committing. The buffer is discarded;
// focus clears. Idempotent when no field is focused. Bound to Escape.
void Editor_Inspector_CancelEdit();

// Auto-flush on focus change (Q2): if a field is focused, commit when valid / cancel when
// invalid. Always clears focus. Called from every site that mutates selection / editor mode
// / active profile (5a-6 integration). hwnd is needed by the commit path's
// ApplyFullLayoutPipeline.
void Editor_Inspector_FlushOnFocusChange(HWND hwnd);

// Keystroke routing — called from WM_CHAR / WM_KEYDOWN when
// Editor_Inspector_HasFocus() returns true. Return value follows the
// editor_input convention: true ⇒ consumed; false ⇒ let the router fall
// through to its default path.
// Finish a Tab move. Call once after the panel is drawn.
void Editor_Inspector_ApplyPendingFocus();

bool Editor_Inspector_HandleChar(HWND hwnd, wchar_t ch);
bool Editor_Inspector_HandleKey (HWND hwnd, WPARAM vk);

// (drag-select) mouse routing. WM_MOUSEMOVE / WM_LBUTTONUP dispatch these BEFORE the canvas
// drag handlers so an active drag-select consumes the event before any canvas processing.
// Returns true iff a drag-select is in flight and the event was consumed. When false,
// canvas handlers run unchanged — runtime mode + no-drag-select cases are byte-identical to
// today.
bool Editor_Inspector_HandleMouseMove(HWND hwnd, LPARAM lParam);
bool Editor_Inspector_HandleMouseUp (HWND hwnd);

// WM_CAPTURECHANGED cleanup. Capture yanked (Alt+Tab, foreign SetCapture, focus loss) —
// clear the dragSelecting flag so subsequent mouse-moves stop driving a dead drag. Partial
// selection preserved as the user's intent up to the moment of capture loss. Dispatched
// from Editor_OnCaptureChanged alongside the other capture-loss cleanups.
void Editor_Inspector_OnCaptureLost();

// double-click select-all on a focusable field. Dispatched from main.cpp's WM_LBUTTONDBLCLK
// case. Returns true iff a focusable field hit and the focused field matches (caller
// consumes the message); false otherwise (caller falls through to DefWindowProcW).
// CS_DBLCLKS is already set on the editor class (main.cpp), so WM_LBUTTONDBLCLK is
// delivered today and DefWindowProcW silently absorbs it — adding this dispatch is purely
// additive.
bool Editor_Inspector_HandleDoubleClick(HWND hwnd, float px, float py);

// ─── 5b-2: invalid-commit flash timer (300 ms decay) ───────────────────────
// Win32 timer id used by the field-rejection red flash. main.cpp's WM_TIMER
// dispatches to Editor_Inspector_OnFlashTimer, which kills the timer and
// invalidates so the flash visual clears at exactly the 300 ms mark.
// Distinct from main.cpp's DRAG_RENDER_TIMER_ID.
static constexpr UINT_PTR kInspectorFlashTimerId = 0x5B0F1A;
void Editor_Inspector_OnFlashTimer(HWND hwnd);

// ─── GRID polish: refuse-hint linger timer (~2.5 s) ──────────────
// Companion to the flash timer above. The flash is a fast pulse (300 ms); the hint is the
// readable explanation that lingers long enough to read. Distinct timer id so the two clear
// independently — the flash fades fast, the hint stays until either (a) this timer fires or
// (b) the next successful grid edit explicitly clears it.
static constexpr UINT_PTR kInspectorRefuseHintTimerId = 0x5B0F1B;
void Editor_Inspector_OnRefuseHintTimer(HWND hwnd);

// ─── F34a content scroll ──────────────────────────────────────────────────
// Wheel forwarder. Caller (Editor_OnMouseWheel in editor_input.cpp) does the ScreenToClient
// conversion + modal/popup/picker gating; this consumes pre-converted client coords and the
// unwrapped delta. Returns true iff consumed (cursor over inspector AND content overflows
// the panel). Returns false otherwise so the router falls through.
bool Editor_Inspector_OnMouseWheel(HWND hwnd, int delta,
                                   float winW, float winH,
                                   float px, float py);

// ─── GLAZELINE_INSPECTOR_TRACE (smoke-gate channel) ────────────────────────
// Env-gated trace; mirror of GLAZELINE_DRAG_TRACE / HOVER_TRACE (editor_input.cpp). Emit
// sites cover focus enter/reclick, per-branch commit outcomes, cancel, and per-frame
// field-rect publication for scripted scenario harnesses to locate fields by ID at runtime.
//
// Performance contract: when GLAZELINE_INSPECTOR_TRACE is unset, cost is one cached-bool
// read per call site. Callers in hot paths (field-rect: per-frame per-visible-field) MUST
// wrap the emit in `if (Editor_InspectorTraceEnabled()) { ... swprintf_s ...; emit; }` to
// avoid every-frame formatting + file IO when the trace is off.
bool Editor_InspectorTraceEnabled();
void Editor_InspectorTrace(const wchar_t* line);
// A rect line drawn every frame: skipped when it repeats the same line from the frame
// before with no other inspector line in between.
void Editor_InspectorTraceFrameLine(const wchar_t* line);
// Appends a line to the GLAZELINE_TRACE_LOG file (one handle, kept open). Every trace
// channel writes through here; the channel decides whether the line is wanted.
void Editor_TraceAppend(const wchar_t* line);
// Frames drawn so far (main.cpp counts them in Render).
uint64_t Editor_FrameIndex();

// Test sync (GLAZELINE_INSPECTOR_TRACE only). A script posts WM_KEYUP VK_F24; once every
// message posted before it is handled, at least one whole frame has been drawn after it and
// then two frames in a row wrote no inspector trace line (rects stopped moving), the
// trace gets "[test] sync n=N" (N counts the requests). Lets tests wait for the editor
// instead of sleeping. Request: Editor_OnKeyUp. Step: once per frame, at its start.
void Editor_TestSync_Request();
void Editor_TestSync_Step();

// Show the selected widget's panel with one card open and in view (quick bar pills:
// "Shadow" for either widget, "Format" for the clock; "Overlay" and "Fade" also work).
// Card names as the panel shows them.
void Editor_Inspector_OpenWidgetCard(const wchar_t* cardName);
