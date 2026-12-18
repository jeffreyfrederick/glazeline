// ────────────────────────────────────────────────────────────────────────────
// Glazeline — color + gradient pickers.
//
// Combined TU for the two async-floating-surface components consumed by the Inspector's
// Effects sections (5d) and by any future solid-color or gradient-bearing surface.
// Architectural precedent: Editor_Modal + Editor_Popup at src/editor/editor_modal.{h,cpp} +
// editor_popup.{h,cpp}.
//
// ─── Module shape ───────────────────────────────────────────────────────
//
// • Editor_ColorPicker_Show — async show. Caller passes anchor rect + initial color +
//   onChoice callback. Returns immediately. Callback fires ONCE on dismiss-with-selection;
//   does NOT fire on cancel (Esc / click-outside). No-callback-on-cancel keeps caller's
//   storage untouched on cancel — cleaner than the modal's cmd=0 cancel signal for the
//   gradient-stop case.
//
// • Editor_ColorPicker_IsActive — predicate. Editor input gates chain modal-first /
//   popup-second / picker-third / editor-fourth.
//
// • Per-frame: StepAnim drives open/close tweens; Render paints the floating panel. Both
//   called from main.cpp's Render() AFTER popup so the picker sits above the popup in
//   z-order (in practice they don't co-render since popup is dismissed when the picker
//   opens, but ordering is deterministic by spec).
//
// • Input forwarders: same shape as Editor_Popup. Each returns true when the picker
//   consumed the message.
//
// ─── F24-B resolution ───────────────────────────────────────────────────
// 5a/5b widgets stay in editor_inspector.cpp (function-scope lambdas inside
// RenderInspectorPanel capture local render state and file-statics; refactor cost would
// dominate the file-size gain). 5c color picker + 5d gradient editor land here — naturally
// separable because they're async floating surfaces, not inline widgets.
//
// ─── 5c plumbing-slice scope ────────────────────────────────────────────
// This commit (5c-1) ships the TU shell + input-gate wiring. All public functions are no-op
// stubs; IsActive returns false; Show drops its callback. Body work (5c-2 through 5c-7)
// lands in the second commit. Byte-identity dumps vs HEAD held at this plumbing checkpoint
// per the 5a/5b plumbing-byte-identity-gate discipline.
//
// ─── Threading ──────────────────────────────────────────────────────────
// UI thread only. State globals not synchronized — every entry runs under WndProc on a
// single thread.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <functional>
#include <vector>

#include <windows.h>
#include <d2d1.h>

#include "../scene_types.h"  // ColorSpec (full type — Show takes by value)

// ─── Color picker (5c) ─────────────────────────────────────────────────────
// Show the picker. Captures the callback by move. Returns immediately; onChoice fires:
//   • with the chosen D2D1_COLOR_F  — picker dismissed with a selection
//     (drag-release-inside-panel, Enter on hex field with valid parse, click on a palette
//     swatch)
//   • NOT called                     — picker dismissed via Esc or click-outside
//     (no-callback-on-cancel per A4 decision)
//
// If a picker is already active, the second call is dropped (no stacking) — same
// drop-on-double-show policy as modal + popup.
//
// Anchor coords are CLIENT space. U3c-2 — onChoice signature gains the second arg
// `wantsInherit`. True when the user dismissed via the "Inherit" pill in the picker chrome
// (the consumer should clear its presence flag — e.g. hasTextColor=false — and treat the
// color carried alongside as advisory only). False on all other commit paths
// (drag-release-with-pending, hex-Enter, palette click). Inspector callsite ignores the
// flag: gradient stops have no "inherit" concept (5d-1 semantic preserved for that
// consumer); see editor_inspector.cpp for the documented ignore.
//
// onValueChange — NEW. Fires per composed-color mutation: every SV / hue / alpha drag-tick,
// every hex commit, every palette click. The callback receives the current composed color
// (NOT the inherit flag — preview is purely the color value). Optional; pass nullptr to
// preserve 5d-1 (commit-on-dismiss only). Consumers using snapshot undo + live preview
// pass a real callback (Content mode's color swatch); Inspector passes nullptr.
//
// onCancel — NEW. Fires on cancel-shaped teardowns: Esc, click-outside-without-pending,
// native WM_KILLFOCUS, Editor_ColorPicker_Dismiss Immediate. Mirrors the popup's onCancel
// contract (U3d-1). Optional; pass nullptr to preserve the existing "drop silently on
// cancel" behavior (Inspector). Consumers using snapshot undo pass a real callback to
// restore the BEFORE snapshot on cancel.
//
// AUDIT INVARIANT (every picker teardown path fires onCancel-OR-onChoice exactly once when
// callbacks are set):
//   • Esc                   → onCancel
//   • Click-outside (no pending) → onCancel
//   • Click-outside (pending)    → onChoice(color, false)
//   • SV/Hue/Alpha drag-release  → no dismiss (picker stays open; onValueChange fired
//     during drag)
//   • Palette click              → no dismiss; sets pending + onValueChange
//   • Inherit pill click         → onChoice(color, true)
//   • DismissImmediate           → onCancel; drops onChoice
//   • Native WM_KILLFOCUS        → onCancel via DismissImmediate
// Show signature migrates to ColorSpec (solid + gradient). initialSpec carries the spec the
// picker opens with (isGradient=true → gradient mode; isGradient=false → solid mode).
// initiallyInherit overrides mode to Inherit regardless of initialSpec.isGradient — the
// editingSpec persists as the "remembered" color for inherit mode's commit path (the swatch
// shows the remembered color when inherit-state is restored). Callbacks receive ColorSpec
// verbatim — consumers wrap or unwrap as needed (the inspector stop-color consumer reads
// .solid; the content panel stores the ColorSpec as given). The picker is a three-way segmented control at panel top: Inherit | Solid |
// Gradient. Mode switches apply seeding rules and fire onValueChange (preview semantics);
// Enter commits the active mode; Esc / click-out cancels (stash-revert covers mode
// changes).
//
// MIGRATION CONSUMERS (audit,
//   • editor_content_panel.cpp (swatch onChoice) → receives ColorSpec verbatim.
//   • editor_content_panel.cpp (onValueChange) → same.
//   • editor_inspector.cpp (inspector gradient-stop color) → consumes chosen.solid.r/.g/.b
//     only; gradient stops have no gradient-on-gradient concept.
void Editor_ColorPicker_Show(HWND hwnd,
                             D2D1_RECT_F anchorRect,
                             ColorSpec initialSpec,
                             bool initiallyInherit,
                             std::function<void(ColorSpec, bool wantsInherit)> onChoice,
                             std::function<void(ColorSpec)> onValueChange = nullptr,
                             std::function<void()> onCancel = nullptr);

// U3c-2 — synchronous teardown for re-anchor / host-going-away contexts (host WM_MOVE /
// WM_ENTERSIZEMOVE / WM_DESTROY). Mirror of Editor_ Popup_DismissImmediate (U3d-1). Fires
// onCancel exactly once if set; drops onChoice + onValueChange without invoking; tears down
// state synchronously (no close tween — the host needs the picker GONE this frame).
// Self-no-op when picker is not active. Idempotent via move-then-clear-then-call so the
// onCancel callback can re-enter Editor_ColorPicker_Show without racing the teardown.
void Editor_ColorPicker_DismissImmediate();

// True iff the picker panel is currently visible (open or closing tween
// in flight). Editor input handlers early-return to
// Editor_ColorPicker_OnXxx when true.
bool Editor_ColorPicker_IsActive();

// Step open/close tweens. Called once per frame from main.cpp's Render()
// AFTER Editor_Popup_StepAnim so the picker ordering is deterministic
// relative to the popup.
void Editor_ColorPicker_StepAnim(float dt);

// Render the active picker. Called from Render() AFTER Editor_Popup_Render
// so the picker sits above the popup in z-order.
void Editor_ColorPicker_Render(float winW, float winH);

// Input forwarders. Each returns true when the picker consumed the
// message (caller's Editor_OnXxx should return true and the WndProc
// router returns 0).
bool Editor_ColorPicker_OnKeyDown    (HWND hwnd, WPARAM wParam);
bool Editor_ColorPicker_OnChar       (HWND hwnd, wchar_t ch);
bool Editor_ColorPicker_OnLButtonDown(HWND hwnd, LPARAM lParam,
                                      float winW, float winH);
bool Editor_ColorPicker_OnLButtonUp  (HWND hwnd, LPARAM lParam,
                                      float winW, float winH);
bool Editor_ColorPicker_OnMouseMove  (HWND hwnd, LPARAM lParam,
                                      float winW, float winH);

// ─── Gradient editor (5d) ──────────────────────────────────────────────────
// Unlike the color picker, the gradient editor renders INLINE inside the Inspector's
// Effects section bodies — no floating surface, no Show() entry point. The Inspector calls
// Editor_GradientEditor_Render once per frame per Effects section, passing the allocated
// outer rect + the source ColorSpec to edit.
//
// Hit-rect publishing (Part 1): this TU stays pure-render. The render pass fills an
// out-param GradientEditorHitLayout with every clickable control's rect; the Inspector
// caller translates those into s_fieldHits entries (where the hit table lives) and owns
// click dispatch + commit. Keeps geometry here, hit-table ownership there.
//
// Returns the height consumed by the editor — caller advances its vertical cursor by this
// much. Allows the editor to grow or shrink based on stop count or angle-control layout
// without the caller hardcoding dimensions.

struct ColorSpec;  // from scene_types.h

// Part 1 — clickable-control geometry published by the render pass. The render function
// computes every sub-rect anyway (strip handles, angle presets, table swatch / delete /
// row); this struct hands those rects back to the Inspector caller, which translates them
// into s_fieldHits entries. Keeps this TU pure-render: it never touches the Inspector's hit
// table.
//
// All rects are in the same CLIENT-space coordinates the controls render at (the caller
// passes an already-scrolled `outer`), so the caller can push them into s_fieldHits
// verbatim. Per-stop entries are parallel to src.gradStops by `index`. Empty when src is
// not a gradient (solid preview has no editable controls in this slice).
struct GradientEditorHitLayout {
    struct PresetHit { D2D1_RECT_F rect; int angle; };
    struct StopHit {
        int         index = -1;   // gradStops index
        D2D1_RECT_F handle{};     // marker column below the strip → select
        D2D1_RECT_F row{};        // table row → select
        D2D1_RECT_F swatch{};     // color swatch → open color picker
        D2D1_RECT_F minus{};      // row delete button
        D2D1_RECT_F posCell{};    // position % cell → type-edit
        D2D1_RECT_F opacityCell{};// opacity %  cell → type-edit
    };
    PresetHit            presets[4]{};
    int                  presetCount = 0;
    D2D1_RECT_F          addButton{};   // stops-table "+" header button
    bool                 hasAdd = false;
    D2D1_RECT_F          angleField{};  // numeric angle readout → type-edit
    bool                 hasAngleField = false;
    D2D1_RECT_F          angleDisc{};   // rotary disc → drag-rotate
    bool                 hasAngleDisc = false;
    D2D1_RECT_F          strip{};       // gradient strip rect — handle drag
                                        // maps cursorX → position over it
    // Color swatch above the selected handle → opens the color picker for
    // that stop (same as the stops-table swatch). Only present when a stop
    // is selected; selectedSwatchStop is the gradStops index it targets.
    D2D1_RECT_F          selectedSwatch{};
    bool                 hasSelectedSwatch = false;
    int                  selectedSwatchStop = -1;
    std::vector<StopHit> stops;
    // Relay B2 Pass-1 — stops table scrollbar geometry. Track is the full vertical bar;
    // thumb is the draggable handle within. hasScrollbar gates both the render AND the
    // "stops.scrollbar.thumb" region registration. Published only when stop count >
    // kStopsTableMaxVisible.
    D2D1_RECT_F          scrollbarTrack{};
    D2D1_RECT_F          scrollbarThumb{};
    bool                 hasScrollbar = false;
};

// `selectedStopIdx` — gradStops index rendered as the selected tab (-1 = none). Replaces
// the F33-1a hardcoded demo selection; the Inspector now resolves it from live click-driven
// selection state.
//
// `mouseClient` — last known cursor position in client coords; the degree chips +
// stops-table +/- buttons hover-pulse when it's over them (pass {-1,-1} to suppress hover).
//
// `outHits` — optional. When non-null, the render pass fills it with the clickable-control
// geometry (see GradientEditorHitLayout). Pass null for a pure display render.
float Editor_GradientEditor_Render(const D2D1_RECT_F& outer,
                                   const ColorSpec& src,
                                   float fade,
                                   int selectedStopIdx,
                                   D2D1_POINT_2F mouseClient,
                                   GradientEditorHitLayout* outHits);

// gradient stop-list mutation primitives. Promoted from editor_inspector.cpp file-static
// helpers (InspectorGradientInsertStop / InspectorSortGradStops) to shared exports here
// because the picker now uses them too (the picker's gradient mode). Both
// operate on cs in-place; identity / position invariants documented at the inspector-side
// use sites still hold.
//
//  • Gradient_InsertStop — adds a stop at the largest-gap midpoint with the
//    linear-interpolated color (Figma "add stop on the line"). Mints a fresh stopId;
//    gradStops stays sorted ascending by position; stopIds parallel-resync if the lockstep
//    invariant drifts. Returns the inserted index, or -1 for degenerate input (<1 stop).
//  • Gradient_SortStops — re-sorts gradStops + stopIds in lockstep by position. Stable.
//    Used after position drags / typed edits that can reorder the ramp; stop identity (and
//    therefore selection) survives.
int  Gradient_InsertStop(ColorSpec& cs);
void Gradient_SortStops (ColorSpec& cs);

// Relay B — single source for the gradient editor's height, shared by
// Editor_GradientEditor_Render's return statement AND the chrome layout walk's Content
// child (the picker's "gradient" entry). Closes the CR-CLIP class for the picker port: one
// formula, two consumers, no parallel arithmetic. Stop count drives the table-row portion;
// ≥2-stops invariant is the caller's responsibility (the formula accepts any non-negative
// count).
float Editor_GradientEditor_MeasureHeight(int stopCount);

// Card-style gradient editor for the inspector's glass cards (editor redesign). Same
// controls, same hits and drags as Editor_GradientEditor_Render, drawn in the glass style:
// the bar in a sunk pill well with round stop knobs above it, the angle disc plus the four
// presets as a full-width segmented control, then a "Stops" line with a round + and one
// quiet row per stop. `outer` is the card's content column; its width is used as given.
// Fills GradientEditorHitLayout the same way, except there is no swatch above the selected
// handle (hasSelectedSwatch stays false). Returns Editor_GradientEditor_MeasureCardHeight
// for a gradient, or EditorSize::fieldHeight (just the bar) for a solid color.
float Editor_GradientEditor_RenderCard(const D2D1_RECT_F& outer,
                                       const ColorSpec& src,
                                       float fade,
                                       int selectedStopIdx,
                                       D2D1_POINT_2F mouseClient,
                                       GradientEditorHitLayout* outHits);

// Height of the card-style editor for a gradient with `stopCount` stops. Pure, so a
// caller can size its layout row before rendering.
float Editor_GradientEditor_MeasureCardHeight(int stopCount);
// The height either editor takes for this spec (gradient or solid), so a layout row can be
// sized before drawing. card = the card style (RenderCard), else the classic one (Render).
float Editor_GradientEditor_MeasureSpecHeight(const ColorSpec& src, bool card);
