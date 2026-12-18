// ────────────────────────────────────────────────────────────────────────────
// Glazeline — color + gradient pickers implementation.
//
// 5c-1: TU shell. All public functions are no-op stubs. IsActive returns false so the
// input-gate chain falls through cleanly to existing handlers. Show drops its callback.
// Body work (state machine, HSV math, rendering, interaction) lands in subsequent 5c
// sub-sub-slices in the second commit. Byte-identical dumps vs HEAD held at this checkpoint
// per the 5a/5b plumbing-byte-identity-gate discipline.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_inspector_pickers.h"

#include <algorithm>
#include <cmath>
#include <cstdio>      // swprintf_s
#include <cwchar>      // wcslen
#include <string>
#include <unordered_map>
#include <vector>

#include "editor_constants.h"  // Editor_EaseOutCubic
#include "editor_design_system.h"   // EditorRadius
#include "editor_field.h"      // P2-S2a: Editor_Field_DrawStroke + field tokens
#include "editor_controls.h"   // glass segmented control (mode row)
#include "editor_floating_panel.h"  // Editor_DrawCloseGlyph, EditorRadius
#include "editor_theme.h"      // EditorTheme type
#include "editor_surface.h"       // Editor_DrawFloatingGlass — glass style panel
#include "editor_overlay.h"    // g_editorTheme extern + g_animTime
#include "editor_chrome.h"     // inspector chrome geometry / extern globals
#include "../app_config.h"     // g_cfg
#include "../render/render_d2d.h"  // g_rt, g_dynBrush, g_fmtInspectorVal
#include "../render/render_brushes.h"  // P2-S2b: MakeAlphaRampBrush — raised handle depth
#include "editor_input.h"      // g_activeProfileIdx
#include "editor_shell.h"      // U3c-1 — g_editorMode + EditorMode for invoker class-name gate
#include "../render/frame_perf.h"  // U3c-6 — PerfNow / PerfUs for picker dirty-flag frame cap
#include "../chrome/chrome_gesture.h" // gesture dispatcher (+ Chrome::LayoutResult / NamedRect types) seeds the region map
#include "../chrome/editor_clay.h"    // Clay layout calculator (supersedes Chrome_WalkStack)

// U3c-4 — fixture rider: trace surface for the scenario's native-window click targeting
// (mirror of the U3a header-rect fixture). Local extern to avoid pulling in
// editor_inspector.h's larger surface.
extern bool Editor_InspectorTraceEnabled();
extern void Editor_InspectorTrace(const wchar_t* line);

// U3c-6 — Picker dirty-flag gating. The pre-fix path called NativePicker_RenderToBitmap
// every main frame regardless of state change → ~189 ms/sec wasted CPU at idle (~19% on one
// core), per the Part B diagnosis. Dirty flag set on every visual state mutation;
// NativePicker_RenderToBitmap early-returns when clean OR when called too soon after the
// last render (frame-rate cap). Missed site = frozen visuals — the popup-hover starvation
// lesson's sibling on the picker side.
static bool    s_pickerBitmapDirty    = true;   // first render must fire
static int64_t s_pickerLastRenderTick = 0;
static constexpr int64_t kPickerMinFrameUs = 16666;  // ~60 Hz cap

static inline void MarkPickerDirty() {
    s_pickerBitmapDirty = true;
}

// ─── 5c-2 HSV ↔ RGB ↔ hex math helpers ─────────────────────────────────────
// All free functions in the anonymous namespace; no state. The picker's
// state machine (5c-3) calls these but decides itself how to handle the
// gray-axis case (S=0 → H mathematically undefined). RgbToHsv returns
// H=0 when S=0 by convention; callers preserve their existing H when
// the incoming H is meaningless (per implementation note from user
// review of 5c-2).
//
// HSV ranges:
//   h ∈ [0, 360)  (degrees)
//   s ∈ [0, 1]
//   v ∈ [0, 1]
namespace {

struct InspectorHsv {
    float h = 0.0f;   // degrees [0, 360)
    float s = 0.0f;   // [0, 1]
    float v = 0.0f;   // [0, 1]
};

InspectorHsv RgbToHsv(const D2D1_COLOR_F& c)
{
    InspectorHsv out{};
    const float r = c.r;
    const float g = c.g;
    const float b = c.b;
    const float maxv = std::max({r, g, b});
    const float minv = std::min({r, g, b});
    const float delta = maxv - minv;
    out.v = maxv;
    out.s = (maxv > 0.0f) ? (delta / maxv) : 0.0f;

    // S=0 → H mathematically undefined. Returning H=0 by convention;
    // the picker state preserves its current H when delta==0 (gray-axis
    // case) so sliding saturation back up doesn't reset the hue.
    if (delta <= 0.0f) {
        out.h = 0.0f;
        return out;
    }

    float h;
    if (maxv == r)      h = std::fmod((g - b) / delta, 6.0f);
    else if (maxv == g) h = (b - r) / delta + 2.0f;
    else                h = (r - g) / delta + 4.0f;
    h *= 60.0f;
    if (h < 0.0f) h += 360.0f;
    out.h = h;
    return out;
}

D2D1_COLOR_F HsvToRgb(float h, float s, float v, float alpha)
{
    // Normalize h to [0, 360).
    h = std::fmod(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    s = std::clamp(s, 0.0f, 1.0f);
    v = std::clamp(v, 0.0f, 1.0f);

    const float c    = v * s;
    const float hp   = h / 60.0f;
    const float x    = c * (1.0f - std::fabs(std::fmod(hp, 2.0f) - 1.0f));
    const float m    = v - c;

    float rp = 0, gp = 0, bp = 0;
    if      (hp < 1.0f) { rp = c; gp = x; bp = 0; }
    else if (hp < 2.0f) { rp = x; gp = c; bp = 0; }
    else if (hp < 3.0f) { rp = 0; gp = c; bp = x; }
    else if (hp < 4.0f) { rp = 0; gp = x; bp = c; }
    else if (hp < 5.0f) { rp = x; gp = 0; bp = c; }
    else                { rp = c; gp = 0; bp = x; }
    return D2D1::ColorF(rp + m, gp + m, bp + m, alpha);
}

// Hex parsing. Accepts:
//   "#RRGGBB"   → alpha defaults to 1.0
//   "#RRGGBBAA" → alpha read from final pair
// Leading '#' is required (strict; matches the schema convention at scene_types.h). Returns
// false on parse failure; caller surfaces rejection feedback.
bool ParseHexNibble(wchar_t ch, int& out)
{
    if (ch >= L'0' && ch <= L'9') { out = ch - L'0';        return true; }
    if (ch >= L'a' && ch <= L'f') { out = 10 + (ch - L'a'); return true; }
    if (ch >= L'A' && ch <= L'F') { out = 10 + (ch - L'A'); return true; }
    return false;
}

bool ParseHexColor(const std::wstring& s, D2D1_COLOR_F& out)
{
    if (s.empty() || s[0] != L'#') return false;
    if (s.size() != 7 && s.size() != 9) return false;
    int comp[4] = {0, 0, 0, 255};
    const int numPairs = (s.size() == 7) ? 3 : 4;
    for (int i = 0; i < numPairs; ++i) {
        int hi, lo;
        if (!ParseHexNibble(s[1 + 2 * i],     hi)) return false;
        if (!ParseHexNibble(s[1 + 2 * i + 1], lo)) return false;
        comp[i] = (hi << 4) | lo;
    }
    out = D2D1::ColorF(comp[0] / 255.0f, comp[1] / 255.0f,
                       comp[2] / 255.0f, comp[3] / 255.0f);
    return true;
}

// Always serialize 8-digit canonical (A6 decision). Leading '#'.
void FormatHexColor8(const D2D1_COLOR_F& c, wchar_t* out, size_t cap)
{
    auto byteOf = [](float f) -> int {
        const float v = std::clamp(f, 0.0f, 1.0f);
        return (int)std::lround(v * 255.0f);
    };
    swprintf_s(out, cap, L"#%02X%02X%02X%02X",
               byteOf(c.r), byteOf(c.g), byteOf(c.b), byteOf(c.a));
}

}  // anonymous namespace

// ─── 5c-3 picker state machine ─────────────────────────────────────────────
// Mirrors Editor_Popup's lifecycle: open / closing tween-driven via
// StepAnim, single-active drop-on-double-show, fires onChoice once on
// dismiss-with-selection, NO callback on cancel (no-callback-on-cancel
// per A4 decision).
namespace {

// Tween + panel dimensions. The panel houses (top-to-bottom): SV square (sqaurish), hue
// strip, alpha slider, hex input row, recently-used palette row.
//
// kPickerOpenSec / kPickerCloseSec retired; now source EditorTiming::popupOpenSec /
// popupCloseSec (same values 0.16 / 0.12). All inner elements derive cross-axis size from
// kPickerPanelW via paddingCross — widening the panel widens every consumer.
constexpr float kPickerPanelW   = 260.0f;

// ────────────────────────────────────────────────────────────────────────
// STRUCTURAL: authored panel-height constants RETIRED.
//
// Class-kill: the prior surface (U3c-2's hard-coded 308, PART 2c's clip fix to 328,
// gradient parity's 338/488/Max triple) was a recurring offense pattern — every time a new
// row was added, the constant silently lagged the actual content stack. Both classes (clip
// + grid spacing) hit the same root: AUTHORED heights diverged from what the rows actually
// consumed.
//
// Heights now DERIVE from the row stack at ComputePickerPanelH(mode, stopCount) — single
// source for layout AND native window/bitmap sizing. Inline literals migrate to grid tokens
// (EditorSemantic::gapTight / gapStandard / gapInline, EditorSize::fieldHeight) so a future
// row addition recomputes by construction.
//
// Bitmap size at Open is ComputePickerPanelH for the most-stops case the picker can
// practically host (kPickerStopsTableMax). The visible window snaps via SetWindowPos on
// every height change (mode toggle, stop add / delete); UpdateLayeredWindow's SIZE tracks
// the live window so only the visible portion blits.
// ────────────────────────────────────────────────────────────────────────

// Segment control + gap-from-anchor: not derived from content (chrome).
// Glass segmented control: a well holding EditorSize::segmentHeight pills, inset by
// kPickerSegmentInset on every side and spaced by the same amount.
constexpr float kPickerSegmentInset     = EditorSpacing::s4;
constexpr float kPickerSegmentRowH      = EditorSize::segmentHeight + 2.0f * kPickerSegmentInset; // 32
constexpr float kPickerSegmentRowGap    = EditorSemantic::gapTight; //  8
constexpr float kPickerSegmentInsetX    = EditorSemantic::gapStandard; // 12 (matches kPickerPadX)
constexpr float kPickerSegmentInsetTop  = EditorSemantic::gapStandard; // 12 (matches kPickerPadY)
constexpr float kPickerPanelGap         = 4.0f;   // gap from anchor (visual, not grid)

// Relay B2 Pass-1 (scroll slice) — bumped 4 → 8 so the picker can host up to 8 stops with
// per-row regions. The static region-name arrays in PickerRegisterRegions are sized by this
// constant; growing it grows them at compile time.
constexpr int   kPickerStopsTableMax    = 8;

// Relay B2 Pass-1 — stops table cap & scrollbar tokens. kStopsTableMaxVisible is the
// rendered row count; rows beyond cap stay in editingSpec but render off-band (clipped).
// Scrollbar reserves kStopsScrollbarW + kStopsScrollbarGap on the right edge of the table
// area when the table is scrollable.
constexpr int   kStopsTableMaxVisible   = 4;
constexpr float kStopsScrollbarW        = 8.0f;
constexpr float kStopsScrollbarGap      = 4.0f;
constexpr float kStopsScrollWheelStep   = 1.0f;   // rows per wheel notch

enum class PickerDragKind {
    None,
    SvSquare,
    HueStrip,
    AlphaSlider,
    // gradient parity:
    GradStopPosition,   // dragging a stop handle horizontally
    GradAngleDial,      // dragging the angle dial's pointer
};

// three-way mode. Inherit | Solid | Gradient. Segment switch is a PREVIEW (fires
// onValueChange, write+flag per the dcf2689 invalidate-at-drain rule); Enter commits the
// active mode; Esc cancels (stash-revert covers mode changes by construction — stash is an
// Element deep copy that includes textColor's gradStops vector by struct value).
enum class PickerMode {
    Inherit,
    Solid,
    Gradient,
};

// ComputePickerPanelH defined AFTER the picker + gradient row-height
// constants below. Forward-decl here so the constexpr / state code
// above can reference it; definition lands near the end of the
// anonymous namespace.
static float ComputePickerPanelH(PickerMode mode, int stopCount);
// picker Clay-tree emitter shares its forward decl here; body lives next to
// ComputePickerPanelH (both consume the same row-height constants). Assumes
// Editor_Clay_Begin is already active; the caller does Editor_Clay_End + reads rects by id.
static void EmitPickerClayTree(PickerMode mode, int stopCount);
// Bodies live at file scope further down the TU.
void RenderRaisedButton(const D2D1_RECT_F& rect, float cornerR,
                        bool accent, bool hovered, float fade);
void DrawCenteredVal(const wchar_t* s, UINT32 n, const D2D1_RECT_F& r);

struct ColorPickerState {
    bool                                active     = false;
    bool                                closing    = false;
    float                               openT      = 0.0f;
    D2D1_RECT_F                         anchorRect = {0, 0, 0, 0};
    D2D1_RECT_F                         panelRect  = {0, 0, 0, 0};
    InspectorHsv                        hsv;
    float                               alpha      = 1.0f;
    PickerDragKind                      dragKind   = PickerDragKind::None;
    std::wstring                        hexBuffer;
    int                                 hexCaret   = 0;
    bool                                hexFocused = false;
    // 5d-1: DELIBERATE PRIOR-SLICE REVISION of 5c onChoice-firing
    // semantic (NOT a bugfix). Revised onChoice-firing semantic from
    // FirstChange to Dismiss. The original 5c fired onChoice on the
    // first commit-triggering gesture (drag-release / palette click /
    // hex Enter) and dropped the callback; subsequent fine-tuning within
    // the same Show session was provisional and silently lost on Esc /
    // click-outside cancel.
    //
    // The revised semantic: onChoice fires ONCE on
    // dismiss-with-selection with the final composed color. State-
    // mutating gestures within the open session set this flag (live
    // preview is purely visual; caller's storage NOT updated mid-
    // session). Esc / click-outside without prior changes → no fire.
    // Click outside panel WITH prior changes → fires onChoice with
    // current color (Figma model). Single memento step per Show.
    //
    // Rationale for the global revision (not a per-Show mode flag): no
    // production solid-color consumers per the 5c audit, so revising the
    // global semantic costs nothing in compatibility; the revised
    // semantic is strictly better for any hypothetical solid-color use
    // case (nudge after first click without losing it).
    bool                                hasPendingSelection = false;
    // U3c-2 — onChoice gains the wantsInherit bool. onValueChange (per-mutation preview) +
    // onCancel (cancel-shaped teardowns) are new. All three default to empty
    // std::function<>; null-check before invoking. 5d-1 single-onChoice semantic stays for
    // any consumer that passes only onChoice (Inspector).
    std::function<void(ColorSpec, bool)> onChoice;
    std::function<void(ColorSpec)>       onValueChange;
    std::function<void()>                onCancel;
    HWND                                hwndOwner  = nullptr;
    std::wstring                        profileName;

    // three-way mode + the WIP ColorSpec the picker is composing. For Solid / Inherit
    // modes, editingSpec.solid is the live color (synced from HSV widgets each tick — see
    // PickerSync EditingFromHsv); editingSpec.isGradient is false. For Gradient mode,
    // editingSpec carries gradStops + gradAngle + isGradient=true; the gradient surface
    // (next commit) mutates these directly. Either way, FirePickerChoice /
    // FirePickerValueChange send editingSpec verbatim to consumers.
    PickerMode                          mode       = PickerMode::Solid;
    ColorSpec                           editingSpec;

    // gradient mode state. selectedGradStopId is the stopId of the currently-selected stop
    // (-1 = none). Stable across reorderings (Gradient_SortStops carries stopIds in
    // lockstep).
    int                                 selectedGradStopId = -1;
    // Drag state for gradient stop handles + angle dial.
    int                                 gradDragStopId = -1;
    D2D1_RECT_F                         gradDragStripRect = {};
    float                               gradDragAngleCx = 0.0f;
    float                               gradDragAngleCy = 0.0f;
    float                               gradDragAngleGrabOffset = 0.0f;

    // Horizontal scrub is the triangle handles' job; the row's job is vertical
    // drag-to-reorder. Threshold-armed so a plain click still selects (no accidental
    // reorder on jitter):
    //   rowReorderArmed   — onDown set, threshold not yet crossed.
    //   rowReorderActive  — vertical movement exceeded threshold;
    //                       insertion indicator rendered; onUp commits
    //                       the drop.
    //   rowReorderStopId  — stopId of the row being dragged (survives
    //                       any mid-drag re-sort, even though we
    //                       deliberately don't write until drop).
    //   rowReorderStartY  — pointer Y at onDown for threshold check.
    //   rowReorderDropSlot— current drop slot index ∈ [0, N] where N
    //                       is the rendered row count. Slot k = "insert
    //                       above row k"; slot N = "insert below the
    //                       last row". Rendered as a horizontal line
    //                       at the boundary.
    bool                                rowReorderArmed    = false;
    bool                                rowReorderActive   = false;
    int                                 rowReorderStopId   = -1;
    float                               rowReorderStartY   = 0.0f;
    int                                 rowReorderDropSlot = -1;

    // Relay B2 Pass-1 — stops table scroll. Float so wheel ticks can land between rows
    // during inertial scrolls in the future; current input quantizes to integer rows (wheel
    // step = kStopsScrollWheelStep). Clamped to [0, max(0, N - maxVisible)].
    float                               stopsScrollRows    = 0.0f;
    // Scrollbar thumb drag: stash the {pointer Y at down, scroll value
    // at down} so onMove can compute the delta cleanly.
    float                               stopsScrollDragStartY      = 0.0f;
    float                               stopsScrollDragStartRows   = 0.0f;
    float                               stopsScrollDragTrackTop    = 0.0f;
    float                               stopsScrollDragTrackHeight = 0.0f;
};
static ColorPickerState s_picker;

// STRUCTURAL — height derives from the row stack via ComputePickerPanelH.
// CurrentPickerPanelH evaluates against the LIVE editingSpec.gradStops.size() (gradient
// mode's table grows with stop count); previewModeSwitch + add-stop + delete-stop sites
// call this then SetWindowPos to snap the window.
static float CurrentPickerPanelH() {
    const int stopCount = (int)s_picker.editingSpec.gradStops.size();
    return ComputePickerPanelH(s_picker.mode, stopCount);
}

}  // anonymous namespace — temporarily close so U3c-1's native-window
   // file-statics + forward decls sit at file scope, matching the
   // implementations defined at end of file. Reopened immediately below.

// ─── U3c-1 Native-window picker (DORMANT) ──────────────────────────────────
//
// Mirror of editor_popup.cpp's NativePopup_* section (U3d-1). The picker today renders
// in-window into whatever RT is active when Render() is called from main.cpp — that's
// MAIN's RT only. Outside the main window's editor mode the picker takes the same
// native-top-level path the popup got in U3d-1: a layered HWND owned by the invoker, a
// DIBSECTION + ID2D1DCRenderTarget, and UpdateLayeredWindow blits.
//
// In editor mode every callsite invokes from MAIN HWND, so the invoker class-name gate
// evaluates `false` and the in-window path is used. F41 byte-identity is the proof.
//
// IN-WINDOW vs NATIVE CONTRACT (mirror of U3d-1's popup contract):
//   • In-window callers (Inspector today) pass MAIN HWND as anchor owner. The picker paints
//     into g_renderActive (= main's RT during main.cpp's Render scope) at the
//     StepAnim-computed panelRect against the invoker's client coords. Caller is
//     responsible for invalidating the host on state changes (existing InvalidateRect at
//     Show + per-mouse-move in OnMouseMove).
//   • Native callers (runtime mode, any non-main window) pass their own HWND. The picker creates
//     its own top-level layered + NOACTIVATE + TOPMOST + TOOLWINDOW HWND and self-paints
//     via UpdateLayeredWindow. Per meta-pattern 7 (popup-hover starvation lesson), the
//     invoker does NOT invalidate on picker-gated input — the native picker self-paints via
//     main's per-frame Editor_ColorPicker_Render call into NativePicker_RenderToBitmap.
//
// CROSS-DEVICE PEER PATTERN (mirror of U3d-1 + popup-adoption + brush-cache slices):
// s_pickerCtx is a peer RenderContext. NativePicker_ EnsureBitmap populates rtBase /
// dynBrush (rtHwnd stays nullptr — DCRT, not HwndRT). NativePicker_RenderToBitmap saves
// g_renderActive and calls SetActiveRenderContext(s_pickerCtx); the existing picker draw
// code routes through g_rt / g_dynBrush and lands on the picker's RT. Restore the SAVED
// context (NOT &g_renderMain) on the way out — defensive against nested peer paints even
// though they don't occur today.
//
// Per-context brush + asset caches: paired by construction with the EnsureBitmap-side
// population so any future picker-side cache consumer gets cleanup wired automatically.
// Today's picker paint uses only direct create-release brushes (RenderHueStrip +
// RenderSvSquare + RenderAlphaStrip) — caches stay empty, same as popup's pre-cache state.
static constexpr wchar_t kPickerWndClass[] = L"GlazelinePicker";

HWND                 s_pickerHwnd       = nullptr;
HWND                 s_pickerOwner      = nullptr;
bool                 s_pickerClassReg   = false;
bool                 s_pickerUsingNative = false;
ID2D1DCRenderTarget* s_pickerRT         = nullptr;
ID2D1SolidColorBrush* s_pickerBrush     = nullptr;
HBITMAP              s_pickerBitmap     = nullptr;
HDC                  s_pickerMemDC      = nullptr;
int                  s_pickerBmpW       = 0;
int                  s_pickerBmpH       = 0;
POINT                s_pickerScreenPos  = {0, 0};
static RenderContext s_pickerCtx;

// Forward decls — defs below; the WndProc forwards to the public
// Editor_ColorPicker_OnXxx handlers via bitmap-relative client coords.
static LRESULT CALLBACK NativePicker_WndProc(HWND hwnd, UINT msg,
                                             WPARAM wParam, LPARAM lParam);
static bool NativePicker_EnsureClass();
static bool NativePicker_EnsureHwnd(HWND owner);
static void NativePicker_ReleaseRTAndBitmap();
static bool NativePicker_EnsureBitmap(int w, int h);
static void NativePicker_RenderToBitmap();
static void NativePicker_Hide();
static bool NativePicker_Open(HWND owner, POINT screenAnchor);

namespace {  // reopen the anonymous namespace closed above for the
             // U3c-1 file-statics + forward decls; remaining file-local helpers
             // (BeginPickerClose, DismissPickerWithSelection, etc.) keep their original
             // anon-namespace scope.

// 5c-6: recently-used palette. Per-profile, session-scoped. Keyed by
// profile name (P15 stability — name survives recompiles AND profile-
// index shifts; same convention editor_undo's memento stacks use).
// Cap-size eviction at kPickerPaletteCap (A2: 8 chosen because it fits
// the panel's value column with kPickerPaletteSwatchW + kPickerPaletteGap
// rhythm cleanly). Definition lives here (above Render) so the render
// function sees the declaration; the registration + lookup helpers
// land further down with the interaction handlers.
static std::unordered_map<std::wstring,
                          std::vector<D2D1_COLOR_F>> s_palette;

// True when the current profile has recent colors. The palette row exists only
// then, so a picker with none hugs the hex field instead of leaving an empty band.
// The palette changes only when the picker closes, so the height is stable while open.
static bool PickerHasPalette()
{
    const auto it = s_palette.find(s_picker.profileName);
    return it != s_palette.end() && !it->second.empty();
}

// 5d-1: forward declaration so DismissPickerWithSelection can register
// the chosen color in the recently-used palette. Body lives with the
// rest of the palette helpers further down in this TU (alongside
// PaletteSwatchAt + ColorByteEqual). `static` (file-scope) linkage
// matches the definition's internal linkage explicitly — anonymous-
// namespace cross-block forward declarations exhibit MSVC name-
// mangling quirks (each top-level `namespace { ... }` block produces
// a fresh mangled scope), so explicit static avoids that hazard.
static void PaletteRegisterColor(const D2D1_COLOR_F& c);

// Reset to inactive after the close tween finishes. Drops callback +
// clears dynamic state.
void ResetPickerStateInactive()
{
    // U3c-1 — hide the native HWND BEFORE clearing the active flag so any in-flight ULW
    // blit (NativePicker_RenderToBitmap) sees the window as a valid teardown target.
    // Self-no-op when never opened native (the dormant case — InspectorEditor mode
    // invocations). Mirror of editor_popup.cpp.
    NativePicker_Hide();

    s_picker.active              = false;
    s_picker.closing             = false;
    s_picker.openT               = 0.0f;
    s_picker.dragKind            = PickerDragKind::None;
    s_picker.hexBuffer.clear();
    s_picker.hexCaret            = 0;
    s_picker.hexFocused          = false;
    s_picker.hasPendingSelection = false;
    s_picker.mode                = PickerMode::Solid;
    s_picker.editingSpec         = ColorSpec{};
    s_picker.selectedGradStopId  = -1;
    s_picker.gradDragStopId      = -1;
    s_picker.onChoice            = nullptr;
    s_picker.onValueChange       = nullptr;
    s_picker.onCancel            = nullptr;
    s_picker.hwndOwner           = nullptr;
    s_picker.profileName.clear();
}

// Start the close tween. No callback fire — used by both
// dismiss-with-selection (after the callback has fired) and cancel
// (no callback).
void BeginPickerClose()
{
    s_picker.closing  = true;
    s_picker.dragKind = PickerDragKind::None;
    // release mouse capture SYNCHRONOUSLY at every close-tween entry, not just when
    // StepAnim eventually drains the tween (~120ms later via ResetPickerStateInactive →
    // NativePicker_Hide).
    //
    // The asymmetry this closes: mouse-driven commit paths already release at WM_LBUTTONUP
    // (NativePicker_WndProc line 2704, BEFORE dispatching to
    // DismissPickerWith{Selection,Inherit}). But the KEYBOARD-driven dismiss paths (Esc →
    // DismissPickerCancel; Enter → DismissPickerWithSelection) come straight from OnKeyDown
    // without going through WM_LBUTTONUP, so capture stayed held for the full popupCloseSec
    // tween. During that 120ms window any real mouse click — including on a swatch trying
    // to re-open the picker for a fresh edit — routed via capture to the dismissing picker,
    // was consumed as in-bounds/out-of-bounds, and never reached the invoker.
    // User-perceived symptom: swatches read DEAD for ~120ms after every keyboard
    // commit/cancel.
    //
    // F42 scenario blindness: PostMessage queues events to a target HWND, bypassing capture
    // routing entirely. The harness's Press-Key VK_RETURN + follow-up Click-At PostMessage
    // chain never saw capture state. This fix is a manual-gate-only contract —
    // real-mouse-only repro, no F42 coverage today. Relay B2 — capture is now
    // dispatcher-owned. Route the close-tween's teardown through Chrome_OnCancel so the
    // active region's onCancel callback fires (clears its drag state) AND the dispatcher's
    // captureHeld flag + the OS capture get released together. Same end-state as the prior
    // inline ReleaseCapture for the keyboard-dismiss-during-tween asymmetry the 230e3d8 fix
    // closed, but routed through one owner instead of two.
    //
    // With dispatcher-owned capture, Chrome_OnCancel BOTH releases the OS capture (via
    // ReleaseCaptureIfHeld) AND fires the active region's onCancel — which is strictly more
    // correct than the inline release. The inline call is replaced, not augmented.
    if (s_pickerHwnd) Chrome::Chrome_OnCancel(s_pickerHwnd);
    if (s_picker.hwndOwner)
        InvalidateRect(s_picker.hwndOwner, nullptr, FALSE);
}

// 5d-1 revised semantic: fire onChoice (if a pending change was registered during the open
// session AND the callback is still set) with the FINAL composed color, register the color
// in the recently-used palette, then start close. If hasPendingSelection is false (user
// opened picker but made no state-mutating gesture), this path degrades to a clean close
// without callback fire — equivalent to DismissPickerCancel for the no-op case. U3c-2 —
// fire helpers. Each MOVES the callback out + clears the remaining callbacks before
// invoking so re-entry into Show from inside the callback can't see stale state. Mirror of
// editor_ popup.cpp.

void FirePickerCancel()
{
    auto cancelCb = std::move(s_picker.onCancel);
    s_picker.onCancel      = nullptr;
    s_picker.onValueChange = nullptr;
    {
        auto discardChoice = std::move(s_picker.onChoice);
        s_picker.onChoice = nullptr;
        (void)discardChoice;
    }
    if (cancelCb) cancelCb();
}

// sync the SV/hue/alpha widget state into editingSpec. For Solid + Inherit: writes
// editingSpec.solid. For Gradient + a selected stop: writes the selected stop's color (per
// ONE-WINDOW per-stop editing). Gradient with no stop selected: no-op (the widgets still
// update their own state for visual feedback).
static void PickerSyncEditingFromHsv() {
    const D2D1_COLOR_F c =
        HsvToRgb(s_picker.hsv.h, s_picker.hsv.s, s_picker.hsv.v,
                 s_picker.alpha);
    if (s_picker.mode == PickerMode::Gradient) {
        if (s_picker.selectedGradStopId < 0) return;
        int idx = -1;
        for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
            if (s_picker.editingSpec.stopIds[i] ==
                s_picker.selectedGradStopId)
            { idx = (int)i; break; }
        }
        if (idx >= 0 &&
            idx < (int)s_picker.editingSpec.gradStops.size())
        {
            s_picker.editingSpec.gradStops[(size_t)idx].color = c;
        }
        return;
    }
    s_picker.editingSpec.isGradient = false;
    s_picker.editingSpec.solid = c;
}

// Compose the ColorSpec the picker will hand to consumers. For Solid /
// Inherit modes this means refreshing editingSpec.solid from the live
// HSV widget state; for Gradient it returns editingSpec untouched.
static ColorSpec PickerComposeChoice() {
    PickerSyncEditingFromHsv();
    return s_picker.editingSpec;
}

void FirePickerChoice(ColorSpec spec, bool wantsInherit)
{
    auto choiceCb = std::move(s_picker.onChoice);
    s_picker.onChoice      = nullptr;
    s_picker.onValueChange = nullptr;
    {
        auto discardCancel = std::move(s_picker.onCancel);
        s_picker.onCancel = nullptr;
        (void)discardCancel;
    }
    if (choiceCb) choiceCb(std::move(spec), wantsInherit);
}

void FirePickerValueChange()
{
    // onValueChange does NOT move-out — it fires repeatedly during the
    // session. Caller is responsible for sampling current state.
    if (!s_picker.onValueChange) return;
    s_picker.onValueChange(PickerComposeChoice());
}

void DismissPickerWithSelection()
{
    if (!s_picker.active || s_picker.closing) return;
    if (s_picker.hasPendingSelection && s_picker.onChoice) {
        const ColorSpec chosen = PickerComposeChoice();
        // palette registry stays solid-only; gradient commits skip the palette (gradient
        // stops would distort the 8-slot recently-used pattern).
        if (!chosen.isGradient) PaletteRegisterColor(chosen.solid);
        const bool wantsInherit = (s_picker.mode == PickerMode::Inherit);
        FirePickerChoice(chosen, wantsInherit);
    } else {
        // U3c-2 — degraded-no-fire path now fires onCancel (cancel-shaped teardown). 5d-1
        // stays preserved for any consumer that didn't pass onCancel (Inspector) —
        // FirePickerCancel is a no-op when onCancel is null.
        FirePickerCancel();
    }
    BeginPickerClose();
}

// DismissPickerWithInherit retained for backwards-compatible call shape but now equivalent
// to DismissPickerWithSelection when mode == Inherit. The bottom Inherit pill is gone
// (replaced by the top-of-panel segmented control); this function is no longer called by
// any in-tree caller but kept for the U3c-2 contract.
void DismissPickerWithInherit()
{
    if (!s_picker.active || s_picker.closing) return;
    if (s_picker.onChoice) {
        const ColorSpec chosen = PickerComposeChoice();
        FirePickerChoice(chosen, /*wantsInherit=*/true);
    } else {
        FirePickerCancel();
    }
    BeginPickerClose();
}

// Cancel — fires onCancel (U3c-2). Esc / out-of-bounds clicks land here.
void DismissPickerCancel()
{
    if (!s_picker.active || s_picker.closing) return;
    FirePickerCancel();  // U3c-2 — fires onCancel; drops onChoice
    BeginPickerClose();
}

}  // anonymous namespace

void Editor_ColorPicker_Show(HWND hwnd,
                             D2D1_RECT_F anchorRect,
                             ColorSpec initialSpec,
                             bool initiallyInherit,
                             std::function<void(ColorSpec, bool)> onChoice,
                             std::function<void(ColorSpec)> onValueChange,
                             std::function<void()> onCancel)
{
    // Drop-on-double-show: a second Show while one is already active is
    // ignored. Caller's callback is dropped. Matches Editor_Popup +
    // Editor_Modal policy.
    if (s_picker.active) return;

    s_picker.active     = true;
    s_picker.closing    = false;
    s_picker.openT      = 0.0f;
    s_picker.anchorRect = anchorRect;
    s_picker.panelRect  = {0, 0, 0, 0};  // computed in StepAnim
    // derive initial mode from args. initiallyInherit wins (it's an explicit "this consumer
    // says inherit" signal); otherwise mode follows initialSpec.isGradient. Either way,
    // editingSpec holds the "remembered" color so a switch back to Solid/Gradient seeds
    // from the user's prior intent.
    s_picker.editingSpec = initialSpec;
    s_picker.mode = initiallyInherit
                  ? PickerMode::Inherit
                  : (initialSpec.isGradient && initialSpec.gradStops.size() >= 2
                     ? PickerMode::Gradient
                     : PickerMode::Solid);
    // seed selected stop in gradient mode (first stop is the convenient default; user can
    // click another to reselect).
    s_picker.selectedGradStopId =
        (s_picker.mode == PickerMode::Gradient &&
         !initialSpec.stopIds.empty())
            ? initialSpec.stopIds[0]
            : -1;
    // HSV widget state seeded from the editingSpec's effective solid
    // color. For gradient mode it's seeded from gradStops[0].color so
    // the SV/hue/alpha sliders show a sensible value if the user
    // toggles to Solid mode mid-session.
    const D2D1_COLOR_F seedRgb =
        (s_picker.mode == PickerMode::Gradient &&
         !initialSpec.gradStops.empty())
            ? initialSpec.gradStops[0].color
            : initialSpec.solid;
    s_picker.hsv        = RgbToHsv(seedRgb);
    s_picker.alpha      = seedRgb.a;
    s_picker.dragKind   = PickerDragKind::None;
    s_picker.hexFocused = false;
    s_picker.hexCaret   = 0;
    wchar_t hexInit[16];
    FormatHexColor8(seedRgb, hexInit, 16);
    s_picker.hexBuffer = hexInit;
    s_picker.onChoice      = std::move(onChoice);
    s_picker.onValueChange = std::move(onValueChange);
    s_picker.onCancel      = std::move(onCancel);
    s_picker.hwndOwner     = hwnd;
    MarkPickerDirty();   // U3c-6 — initial state seed
    if (g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        s_picker.profileName =
            g_cfg.profiles[(size_t)g_activeProfileIdx].name;
    } else {
        s_picker.profileName.clear();
    }
    InvalidateRect(hwnd, nullptr, FALSE);

    // U3c-1 — Native top-level picker window opens for:
    //   (a) runtime mode — pickers can float outside the ticker bounds.
    //   (b) editor mode but invoker != main. Main HWND is identified by class name
    //       "GlazelineTicker"; anything else gets native, by exclusion. Mirror of
    //       editor_popup.cpp's gate.
    //   Every editor-mode callsite invokes with main HWND → in-window render. No
    //   callsite passes a non-main HWND in editor mode today. F41 byte-identity is
    //   the proof.
    s_pickerUsingNative = false;
    bool wantNativeWindow = (g_editorMode != EditorMode::LayoutEdit);
    if (!wantNativeWindow) {
        wchar_t cls[64] = {};
        if (GetClassNameW(hwnd, cls, 64) > 0 &&
            wcscmp(cls, L"GlazelineTicker") != 0)
        {
            wantNativeWindow = true;
        }
    }
    if (wantNativeWindow) {
        // Picker anchor is the trigger rect. Open below-anchor by
        // default; the auto-flip inside NativePicker_Open clamps to
        // the primary monitor work area when below would clip.
        POINT screenAnchor;
        screenAnchor.x = (int)anchorRect.left;
        screenAnchor.y = (int)anchorRect.bottom;
        ClientToScreen(hwnd, &screenAnchor);
        NativePicker_Open(hwnd, screenAnchor);
    }
}

bool Editor_ColorPicker_IsActive()
{
    // True for both opening AND closing phases — input-gate chain
    // keeps consuming until the close tween settles, so a click outside
    // mid-close doesn't immediately re-trigger something in the editor.
    return s_picker.active;
}

// U3c-2 — Synchronous teardown for re-anchor / host-going-away contexts. Mirror of
// Editor_Popup_DismissImmediate at editor_popup.cpp. Fires onCancel exactly once (if set),
// drops onChoice + onValueChange without invoking, tears down state synchronously (skips
// the close tween). Idempotent via move-then-clear-then-call so the onCancel body can
// re-enter Editor_ColorPicker_Show.
void Editor_ColorPicker_DismissImmediate()
{
    if (!s_picker.active) return;
    // Drain all three callbacks atomically (move-then-clear) BEFORE the
    // sync teardown so re-entry from inside cancelCb sees a fully-
    // cleared state.
    auto cancelCb = std::move(s_picker.onCancel);
    s_picker.onCancel = nullptr;
    s_picker.onValueChange = nullptr;
    {
        auto discardChoice = std::move(s_picker.onChoice);
        s_picker.onChoice = nullptr;
        (void)discardChoice;
    }
    // Sync teardown: NativePicker_Hide drops the native HWND visibility
    // + releases mouse capture; ResetPickerStateInactive zeros out the
    // state (also calls NativePicker_Hide defensively — idempotent).
    ResetPickerStateInactive();
    if (cancelCb) cancelCb();
}

void Editor_ColorPicker_StepAnim(float dt)
{
    if (!s_picker.active) return;

    // Advance the open / close tween. Reaching 0 while closing tears
    // down the state.
    if (s_picker.closing || s_picker.openT < 1.0f) Editor_KeepAnimating();   // tween in flight
    if (s_picker.closing) {
        const float dec = dt / std::max(0.001f, EditorTiming::popupCloseSec);
        s_picker.openT  = std::max(0.0f, s_picker.openT - dec);
        MarkPickerDirty();   // U3c-6 — close tween in flight
        if (s_picker.openT <= 0.0f) {
            ResetPickerStateInactive();
            // Test trace: the close tween is over. Choosing or cancelling already ran its
            // callback when the close began, so nothing the close causes comes after this.
            if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(L"[picker] closed which=color\n");
            return;
        }
    } else {
        const float inc = dt / std::max(0.001f, EditorTiming::popupOpenSec);
        const float oldT = s_picker.openT;
        s_picker.openT  = std::min(1.0f, s_picker.openT + inc);
        if (s_picker.openT != oldT) MarkPickerDirty();   // U3c-6 — open tween
    }
    // U3c-6 — caret blink while hex is focused. The hex caret render reads g_animTime each
    // frame for the breathing pulse — render must repaint each frame to keep the caret
    // moving.
    if (s_picker.hexFocused) MarkPickerDirty();

    // U3c-1 — when native (dormant in this slice), the panel rect was pinned to
    // window-local (0,0,W,H) by NativePicker_Open and the native HWND was positioned at
    // screen coords by SetWindowPos. Skip the per-frame in-window recompute so it doesn't
    // clobber the window-local rect. Mirror of editor_popup.cpp's structure where
    // ComputePanelGeometry is bypassed entirely in the native path.
    if (s_pickerUsingNative) return;

    // Compute panel rect — anchor below the trigger by default, flip
    // above when bottom-edge would clip the client. Horizontal anchor
    // is the trigger's left edge, clamped to keep the panel inside the
    // window. The HWND's client rect is consulted once per frame for
    // the auto-flip.
    if (!s_picker.hwndOwner) return;
    RECT rc;
    GetClientRect(s_picker.hwndOwner, &rc);
    const float winW = (float)(rc.right - rc.left);
    const float winH = (float)(rc.bottom - rc.top);

    // Margin to the window edge and gap to the inspector: one token each.
    constexpr float kEdge = EditorSemantic::gapTight;
    const float curH = CurrentPickerPanelH();
    float left, top;
    // The bottom limit is the status line's top edge when it is showing, else the window.
    const D2D1_RECT_F status = Editor_StatusStripRect(winW, winH);
    const float bottomLimit = (status.bottom > status.top)
                                ? std::min(status.top, winH) - kEdge
                                : winH - kEdge;
    const D2D1_RECT_F insp = Editor_InspectorRect(winW, winH);
    const D2D1_POINT_2F anchorMid = {
        0.5f * (s_picker.anchorRect.left + s_picker.anchorRect.right),
        0.5f * (s_picker.anchorRect.top  + s_picker.anchorRect.bottom)};
    const bool fromInspector = insp.right > insp.left &&
        anchorMid.x >= insp.left && anchorMid.x <= insp.right &&
        anchorMid.y >= insp.top  && anchorMid.y <= insp.bottom;
    if (fromInspector) {
        // Beside the inspector, level with the row it edits, so the section stays in view.
        left = insp.left - EditorSemantic::gapTight - kPickerPanelW;
        top  = s_picker.anchorRect.top;
    } else {
        // Below the anchor, flipped above when it would run off the bottom.
        left = s_picker.anchorRect.left;
        top  = s_picker.anchorRect.bottom + kPickerPanelGap;
        if (top + curH > bottomLimit)
            top = s_picker.anchorRect.top - kPickerPanelGap - curH;
    }
    // Always inside the window and clear of the status line.
    left = std::clamp(left, kEdge, std::max(kEdge, winW - kEdge - kPickerPanelW));
    top  = std::clamp(top,  kEdge, std::max(kEdge, bottomLimit - curH));
    s_picker.panelRect = {left, top,
                          left + kPickerPanelW, top + curH};
}

// ─── 5c-4 sub-rect layout + visual rendering ───────────────────────────────
// Sub-rects computed per-frame inside Render; published as file-statics
// so 5c-5's interaction handlers can hit-test against them.
namespace {

constexpr float kPickerPadX     = 12.0f;
constexpr float kPickerPadY     = 12.0f;
constexpr float kPickerSvSize   = 168.0f;  // SV square is squarish
constexpr float kPickerStripH   = 14.0f;
constexpr float kPickerGapY     = 8.0f;
// kPickerHexH retired — post-2.7b the hex row IS a field (full inspector-field parity
// migration), so the row height correctly sources the foundation EditorSize::fieldHeight
// token instead of carrying a coincidental local 24.0f. Same numeric value; the
// "coincidence not equivalence" rationale from da60972's straggler note no longer applies
// once the row genuinely became a field. Horizontal half-widths of the hue + alpha slider
// thumb (the centered black-framed white bar straddling each track). Two thumbs are
// byte-identical duplicates — one token-pair, two consumers, kept in lockstep. Inner = 8 px
// total (white bar), outer = 10 px total (black frame; 1 px border on each side of the
// white bar). The outer rect also overhangs the strip top/bottom by 1 px for a "framed
// handle" silhouette.
constexpr float kPickerSliderThumbInnerHalfW = 4.0f;
constexpr float kPickerSliderThumbOuterHalfW = 5.0f;
constexpr float kPickerPaletteH = 22.0f;
constexpr float kPickerPaletteSwatchW = 22.0f;
constexpr float kPickerPaletteGap     = 2.0f;
constexpr int   kPickerPaletteCap     = 8;  // A2 cap-size (fits cleanly)

// two-tone checker backdrop for inline color swatches in the gradient editor (table
// swatches + selected-stop swatch above the strip). Duplicated literals across two adjacent
// sites were folded into these tokens; caller multiplies by fade per the existing
// alpha-modulation pattern. Theme promotion deferred — only two consumers and both in this
// file. (Larger 6×6 checker in RenderAlphaStrip is a separate visible-strip vocabulary —
// different cell size, different colors, intentionally not folded.)
constexpr D2D1_COLOR_F kGradCheckerLo = {0.10f, 0.10f, 0.11f, 1.0f};
constexpr D2D1_COLOR_F kGradCheckerHi = {0.22f, 0.22f, 0.24f, 1.0f};

struct PickerSubRects {
    // Three-way segmented control at panel top (Inherit | Solid |
    // Gradient). Replaces U3c-2's bottom Inherit pill — Inherit is a
    // MODE now, not a special commit affordance.
    D2D1_RECT_F segRow;        // the well around the three segments
    D2D1_RECT_F segInherit;
    D2D1_RECT_F segSolid;
    D2D1_RECT_F segGradient;
    D2D1_RECT_F sv;
    D2D1_RECT_F hue;
    D2D1_RECT_F alpha;
    D2D1_RECT_F hex;
    D2D1_RECT_F palette;
};
static PickerSubRects s_subRects;
// gradient hit layout populated each frame by Editor_ GradientEditor_Render (gradient
// mode). Hit dispatch in NativePicker_ WndProc reads these to route clicks onto stop
// handles / dial / presets / add / minus / per-stop swatches.
static GradientEditorHitLayout s_gradHits;
// Outer rect passed to the editor each frame so hit-dispatch + click
// translation are consistent with what was drawn.
static D2D1_RECT_F s_gradEditorRect = {};

// sub-rect derivation lives in the Clay walk (EmitPickerClayTree). The 6 top-level rects
// (segments / sv / hue / alpha / hex / palette OR gradient) come from Editor_Clay_RectById
// against the same tree ComputePickerPanelH consumes for the height authority. The 3
// segment sub-pills are inline-computed from the segments parent rect (HStack split).
//
// s_lastLayout is re-published (as a Chrome::LayoutResult) from the Clay rects so
// RenderPickerPanelInto's gradient outer rect AND the region registration
// (PickerRegisterRegions → the gesture region map) consume the same rects the draws do.
// Walk-per-paint per A3 — this cache is per-paint scratch, not cross-paint state.
static Chrome::LayoutResult s_lastLayout;
void ComputePickerSubRects(const D2D1_RECT_F& panel,
                            PickerSubRects& out)
{
    const int stopCount = (int)s_picker.editingSpec.gradStops.size();

    // Clay walk for the picker's top-level column. The named rects are re-published into
    // s_lastLayout (a Chrome::LayoutResult) so PickerRegisterRegions can still seed the
    // gesture region map by name.
    Editor_Clay_Begin(panel);
    EmitPickerClayTree(s_picker.mode, stopCount);
    Editor_Clay_End();

    s_lastLayout.rects.clear();
    s_lastLayout.consumedMain  = 0.0f;
    s_lastLayout.consumedCross = 0.0f;
    auto pub = [&](const char* n) -> D2D1_RECT_F {
        const D2D1_RECT_F r = Editor_Clay_RectById(n);
        s_lastLayout.rects.push_back(Chrome::NamedRect{ n, r });
        return r;
    };

    out.sv    = pub("sv");
    out.hue   = pub("hue");
    out.alpha = pub("alpha");
    out.hex   = pub("hex");
    if (s_picker.mode == PickerMode::Gradient) {
        // Palette is not published in gradient mode — leave zero-sentinel.
        out.palette      = D2D1_RECT_F{0.0f, 0.0f, 0.0f, 0.0f};
        // Cache the gradient editor's outer rect; the render path reads it.
        s_gradEditorRect = pub("gradient");
    } else if (PickerHasPalette()) {
        out.palette = pub("palette");
    } else {
        out.palette = D2D1_RECT_F{0.0f, 0.0f, 0.0f, 0.0f};
    }

    // 3-segment HStack inside the "segments" parent. Inline math (unchanged):
    // the seg.inherit / seg.solid / seg.gradient sub-pills are derived from
    // the published "segments" rect and added to the region map downstream.
    out.segRow = pub("segments");
    const D2D1_RECT_F seg = { out.segRow.left  + kPickerSegmentInset,
                              out.segRow.top   + kPickerSegmentInset,
                              out.segRow.right - kPickerSegmentInset,
                              out.segRow.bottom - kPickerSegmentInset };
    const float segGap = kPickerSegmentInset;
    const float segW = (seg.right - seg.left - 2.0f * segGap) / 3.0f;
    out.segInherit  = {seg.left,                          seg.top,
                       seg.left + segW,                   seg.bottom};
    out.segSolid    = {seg.left + segW + segGap,          seg.top,
                       seg.left + 2.0f * segW + segGap,   seg.bottom};
    out.segGradient = {seg.left + 2.0f * (segW + segGap), seg.top,
                       seg.right,                         seg.bottom};
}

// Hue strip — six-stop horizontal gradient at full S=V=1.
void RenderHueStrip(const D2D1_RECT_F& r, float fade)
{
    ID2D1GradientStopCollection* stops = nullptr;
    D2D1_GRADIENT_STOP gs[7];
    constexpr struct { float h; } pts[7] = {
        {0.0f}, {60.0f}, {120.0f}, {180.0f}, {240.0f}, {300.0f}, {360.0f}
    };
    for (int i = 0; i < 7; ++i) {
        const D2D1_COLOR_F c = HsvToRgb(pts[i].h, 1.0f, 1.0f, fade);
        gs[i] = D2D1::GradientStop((float)i / 6.0f, c);
    }
    g_rt->CreateGradientStopCollection(gs, 7, &stops);
    if (!stops) return;
    ID2D1LinearGradientBrush* b = nullptr;
    g_rt->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties({r.left, 0}, {r.right, 0}),
        stops, &b);
    stops->Release();
    if (!b) return;
    g_rt->FillRectangle(r, b);
    b->Release();
}

// Saturation × Value square at the current hue. Layered composition:
// horizontal gradient white → fully-saturated hue, then vertical
// gradient transparent → opaque black on top. Result: V vertical
// (top=1, bottom=0); S horizontal (left=0, right=1).
void RenderSvSquare(const D2D1_RECT_F& r, float hue, float fade)
{
    // Layer 1: horizontal white → saturated hue.
    {
        ID2D1GradientStopCollection* stops = nullptr;
        D2D1_GRADIENT_STOP gs[2] = {
            D2D1::GradientStop(0.0f, D2D1::ColorF(1, 1, 1, fade)),
            D2D1::GradientStop(1.0f, HsvToRgb(hue, 1.0f, 1.0f, fade)),
        };
        g_rt->CreateGradientStopCollection(gs, 2, &stops);
        if (stops) {
            ID2D1LinearGradientBrush* b = nullptr;
            g_rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties({r.left, 0}, {r.right, 0}),
                stops, &b);
            stops->Release();
            if (b) {
                g_rt->FillRectangle(r, b);
                b->Release();
            }
        }
    }
    // Layer 2: vertical transparent → black.
    {
        ID2D1GradientStopCollection* stops = nullptr;
        D2D1_GRADIENT_STOP gs[2] = {
            D2D1::GradientStop(0.0f, D2D1::ColorF(0, 0, 0, 0.0f)),
            D2D1::GradientStop(1.0f, D2D1::ColorF(0, 0, 0, fade)),
        };
        g_rt->CreateGradientStopCollection(gs, 2, &stops);
        if (stops) {
            ID2D1LinearGradientBrush* b = nullptr;
            g_rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties({0, r.top}, {0, r.bottom}),
                stops, &b);
            stops->Release();
            if (b) {
                g_rt->FillRectangle(r, b);
                b->Release();
            }
        }
    }
}

// Alpha slider — checkerboard background + 2-stop gradient
// (transparent current color → opaque current color).
void RenderAlphaStrip(const D2D1_RECT_F& r, const D2D1_COLOR_F& base,
                      float fade)
{
    // Tiny checker pattern: 6x6 cells alternating darker/lighter gray.
    constexpr float kCheck = 6.0f;
    const float h = r.bottom - r.top;
    for (float y = r.top; y < r.bottom; y += kCheck) {
        for (float x = r.left; x < r.right; x += kCheck) {
            const int gx = (int)((x - r.left) / kCheck);
            const int gy = (int)((y - r.top)  / kCheck);
            const bool dark = ((gx + gy) & 1) == 0;
            D2D1_COLOR_F cc = dark
                ? D2D1::ColorF(0.30f, 0.30f, 0.30f, fade)
                : D2D1::ColorF(0.50f, 0.50f, 0.50f, fade);
            g_dynBrush->SetColor(cc);
            g_rt->FillRectangle(
                {x, y, std::min(x + kCheck, r.right),
                 std::min(y + kCheck, r.bottom)}, g_dynBrush);
        }
    }
    (void)h;
    // Overlay: transparent base → opaque base.
    ID2D1GradientStopCollection* stops = nullptr;
    D2D1_GRADIENT_STOP gs[2] = {
        D2D1::GradientStop(0.0f, D2D1::ColorF(base.r, base.g, base.b, 0.0f)),
        D2D1::GradientStop(1.0f, D2D1::ColorF(base.r, base.g, base.b, fade)),
    };
    g_rt->CreateGradientStopCollection(gs, 2, &stops);
    if (stops) {
        ID2D1LinearGradientBrush* b = nullptr;
        g_rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({r.left, 0}, {r.right, 0}),
            stops, &b);
        stops->Release();
        if (b) {
            g_rt->FillRectangle(r, b);
            b->Release();
        }
    }
}

}  // anonymous namespace

// Relay B2 — forward decl for the gesture-core region registration, called from the END of
// RenderPickerPanelInto below. The definition lives in the anonymous namespace just above
// NativePicker_WndProc (same TU section as the other native-picker internals).
namespace { void PickerRegisterRegions(HWND hwnd); }

// U3c-2 — Picker panel paint body, factored out so NativePicker_Render ToBitmap can call it
// under the swapped s_pickerCtx scope. The body reads s_picker.panelRect (window-local
// under native, owner-client under in-window) and renders into g_rt (= s_pickerRT under
// native, = main's RT under in-window). All g_renderActive-routed sites are per-context
// safe — see U3c-1 audit at editor_inspector_pickers .cpp top banner.
static void RenderPickerPanelInto()
{
    if (!g_rt || !g_dynBrush || !g_fmtInspectorVal || !g_editorTheme) return;

    const D2D1_RECT_F panel = s_picker.panelRect;
    if (panel.right - panel.left < 8.0f) return;

    ComputePickerSubRects(panel, s_subRects);
    // Test trace: the hex field's rect, whenever it moves (scenarios click it to type).
    if (Editor_InspectorTraceEnabled()) {
        static D2D1_RECT_F s_lastHex = {};
        const D2D1_RECT_F& hx = s_subRects.hex;
        if (hx.left != s_lastHex.left || hx.top != s_lastHex.top ||
            hx.right != s_lastHex.right || hx.bottom != s_lastHex.bottom) {
            s_lastHex = hx;
            wchar_t tb[128];
            swprintf_s(tb, L"[picker] hex-rect x=%d y=%d w=%d h=%d\n", (int)hx.left, (int)hx.top,
                       (int)(hx.right - hx.left), (int)(hx.bottom - hx.top));
            Editor_InspectorTrace(tb);
        }
    }

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(s_picker.openT);

    // Glass style: floating glass panel over an opaque black base. The corner stays
    // EditorRadius::md: in its native window the picker fills the window exactly, and the
    // window's corners are not transparent, so a large radius would show square corners.
    Editor_DrawFloatingGlass(panel, EditorRadius::md, th.surfacePanel,
                             th.chromeWindowBg, fade);

    // SV square.
    RenderSvSquare(s_subRects.sv, s_picker.hsv.h, fade);
    // Crosshair at (s, 1-v).
    {
        const float cx = s_subRects.sv.left +
                         s_picker.hsv.s *
                         (s_subRects.sv.right - s_subRects.sv.left);
        const float cy = s_subRects.sv.top +
                         (1.0f - s_picker.hsv.v) *
                         (s_subRects.sv.bottom - s_subRects.sv.top);
        // White crosshair with black outline for visibility on any bg.
        g_dynBrush->SetColor(D2D1::ColorF(0, 0, 0, fade * 0.55f));
        D2D1_ELLIPSE eOut = {{cx, cy}, 6.5f, 6.5f};
        g_rt->DrawEllipse(eOut, g_dynBrush, 2.0f);
        g_dynBrush->SetColor(D2D1::ColorF(1, 1, 1, fade));
        D2D1_ELLIPSE eIn = {{cx, cy}, 5.5f, 5.5f};
        g_rt->DrawEllipse(eIn, g_dynBrush, 1.5f);
    }

    // Hue strip.
    RenderHueStrip(s_subRects.hue, fade);
    {
        const float hx = s_subRects.hue.left +
                         (s_picker.hsv.h / 360.0f) *
                         (s_subRects.hue.right - s_subRects.hue.left);
        g_dynBrush->SetColor(D2D1::ColorF(0, 0, 0, fade * 0.55f));
        g_rt->DrawRectangle({hx - kPickerSliderThumbOuterHalfW, s_subRects.hue.top - 1.0f,
                             hx + kPickerSliderThumbOuterHalfW, s_subRects.hue.bottom + 1.0f},
                            g_dynBrush, 1.0f);
        g_dynBrush->SetColor(D2D1::ColorF(1, 1, 1, fade));
        g_rt->DrawRectangle({hx - kPickerSliderThumbInnerHalfW, s_subRects.hue.top,
                             hx + kPickerSliderThumbInnerHalfW, s_subRects.hue.bottom},
                            g_dynBrush, 1.0f);
    }

    // Alpha slider.
    const D2D1_COLOR_F baseColor =
        HsvToRgb(s_picker.hsv.h, s_picker.hsv.s, s_picker.hsv.v, 1.0f);
    RenderAlphaStrip(s_subRects.alpha, baseColor, fade);
    {
        const float ax = s_subRects.alpha.left +
                         s_picker.alpha *
                         (s_subRects.alpha.right - s_subRects.alpha.left);
        g_dynBrush->SetColor(D2D1::ColorF(0, 0, 0, fade * 0.55f));
        g_rt->DrawRectangle({ax - kPickerSliderThumbOuterHalfW, s_subRects.alpha.top - 1.0f,
                             ax + kPickerSliderThumbOuterHalfW, s_subRects.alpha.bottom + 1.0f},
                            g_dynBrush, 1.0f);
        g_dynBrush->SetColor(D2D1::ColorF(1, 1, 1, fade));
        g_rt->DrawRectangle({ax - kPickerSliderThumbInnerHalfW, s_subRects.alpha.top,
                             ax + kPickerSliderThumbInnerHalfW, s_subRects.alpha.bottom},
                            g_dynBrush, 1.0f);
    }

    // Hex input row — full inspector-field parity.
    //
    // Composes Editor_Field_DrawBackground with EnabledSet (hex value is always a concrete
    // committed color → SHINE always on) and the field's standard focus choreography
    // (perimeter stays kInsFieldStrokeEnabled #585858 on focus — NO strokeOverride; breath
    // modulates gradBot fill + SHINE center via Editor_Field_FocusPulse).
    //
    // Real positional caret cloned from drawFocusedFieldBox: IDWriteTextLayout + g_typoTnum
    // tabular figures + HitTestTextPosition + counter-phase BREATH pulse via
    // EditorTiming::caretBreathRate / caretBreathFloor + geometry from editor_field.h's
    // kCaretWidth / kInsCaretInsetY.
    //
    // No selection model — hex row's key handlers (VK_BACK / VK_LEFT / VK_RIGHT /
    // VK_RETURN, no shift-arrow / Home / End / DELETE) don't expose an anchor. No scroll —
    // buffer capped at 9 chars (#RRGGBBAA), ~81 px at Geist Medium 13, always fits the row
    // interior.
    //
    // Edit plumbing (WM_CHAR filter, FormatHexColor8, CommitHexBufferToColor, hexBuffer /
    // hexCaret / hexFocused) untouched. Text format swapped from g_fmtInspectorVal →
    // g_fmtInspectorValue so glyph weight / size / baseline match the inspector field
    // family.
    {
        const D2D1_RECT_F r = s_subRects.hex;

        Editor_Field_DrawBackground(r,
                                     InspectorFieldVisualState::EnabledSet,
                                     /*focused=*/s_picker.hexFocused, fade);

        // Hex-mono format; renamed from g_fmtPickerHexMono at N=2 promotion — gradient-stop
        // list joined as second consumer). g_fmtInspectorValue (Geist sans SemiBold 13) →
        // g_fmtHexMono (Geist Mono SemiBold 13). Spec-matched so the row height, baseline,
        // and weight stay constant; only the glyph cells switch to monospace. The
        // CreateTextLayout + Hit TestTextPosition pair below both consume the same `layout`
        // object built from this format — PadWrite rule satisfied by construction (single
        // source for draw + caret-math). Fallback to g_fmtInspectorValue if the Mono format
        // failed to mint (font file missing at boot) so the picker still functions visually
        // as a proportional hex display.
        IDWriteTextFormat* const hexFmt =
            g_fmtHexMono ? g_fmtHexMono : g_fmtInspectorValue;
        if (g_dw && hexFmt) {
            // Buffer to render: focused → user's typed buffer; unfocused →
            // canonical 8-digit hex of the current HSV+alpha.
            wchar_t shown[24];
            const wchar_t* renderText;
            UINT32 renderLen;
            if (s_picker.hexFocused) {
                renderText = s_picker.hexBuffer.c_str();
                renderLen  = (UINT32)s_picker.hexBuffer.size();
            } else {
                const D2D1_COLOR_F cur =
                    HsvToRgb(s_picker.hsv.h, s_picker.hsv.s, s_picker.hsv.v,
                             s_picker.alpha);
                FormatHexColor8(cur, shown, 24);
                renderText = shown;
                renderLen  = (UINT32)wcslen(shown);
            }

            const float pad       = EditorSemantic::paddingControl;
            const float interiorL = r.left  + pad;
            const float rowH      = r.bottom - r.top;

            IDWriteTextLayout* layout = nullptr;
            if (SUCCEEDED(g_dw->CreateTextLayout(renderText, renderLen,
                    hexFmt, 10000.0f, rowH, &layout))
                && layout)
            {
                if (g_typoTnum && renderLen > 0) {
                    layout->SetTypography(g_typoTnum,
                                          DWRITE_TEXT_RANGE{0, renderLen});
                }

                // 1-px inset clip — matches the field's perimeter buffer.
                const D2D1_RECT_F clipRect = {
                    r.left  + 1.0f, r.top    + 1.0f,
                    r.right - 1.0f, r.bottom - 1.0f
                };
                g_rt->PushAxisAlignedClip(clipRect,
                                          D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

                D2D1_COLOR_F tc = th.textPrimary; tc.a *= fade;
                g_dynBrush->SetColor(tc);
                g_rt->DrawTextLayout({interiorL, r.top}, layout, g_dynBrush);

                // Caret only when focused (mirrors drawFocusedFieldBox —
                // caret render is gated by focus, never paints when the
                // field is unfocused).
                if (s_picker.hexFocused) {
                    FLOAT caretX = 0.0f, caretY = 0.0f;
                    DWRITE_HIT_TEST_METRICS hitM{};
                    layout->HitTestTextPosition(
                        (UINT32)s_picker.hexCaret, FALSE,
                        &caretX, &caretY, &hitM);
                    const float caretAbsX = interiorL + caretX;
                    Editor_KeepAnimating();   // the caret breathes
                    const float caretT =
                        0.5f * (1.0f + cosf((float)g_animTime
                                            * EditorTiming::caretBreathRate));
                    const float caretScale =
                        EditorTiming::caretBreathFloor
                      + (1.0f - EditorTiming::caretBreathFloor) * caretT;
                    const D2D1_COLOR_F caretCol = {
                        1.0f, 1.0f, 1.0f, caretScale * fade
                    };
                    g_dynBrush->SetColor(caretCol);
                    const D2D1_RECT_F caretRect = {
                        caretAbsX,                r.top    + kInsCaretInsetY,
                        caretAbsX + kCaretWidth,  r.bottom - kInsCaretInsetY
                    };
                    g_rt->FillRectangle(caretRect, g_dynBrush);
                }

                g_rt->PopAxisAlignedClip();
                layout->Release();
            }
        }
    }

    // Recently-used palette row (5c-6) — solid + inherit modes only.
    // Gradient mode replaces the palette band with the gradient surface
    // (strip + handles + dial + stops table) below.
    if (s_picker.mode != PickerMode::Gradient) {
        const D2D1_RECT_F r = s_subRects.palette;
        const auto it = s_palette.find(s_picker.profileName);
        if (it != s_palette.end() && !it->second.empty()) {
            const auto& list = it->second;
            const int n = std::min((int)list.size(), kPickerPaletteCap);
            for (int i = 0; i < n; ++i) {
                const float x = r.left + i *
                                (kPickerPaletteSwatchW + kPickerPaletteGap);
                const D2D1_RECT_F sw = {x, r.top,
                                         x + kPickerPaletteSwatchW,
                                         r.bottom};
                D2D1_COLOR_F sc = list[(size_t)i];
                sc.a *= fade;
                g_dynBrush->SetColor(sc);
                const D2D1_ROUNDED_RECT rr = {sw, 3.0f, 3.0f};
                g_rt->FillRoundedRectangle(rr, g_dynBrush);
                // Hairline border for visibility against panel bg.
                D2D1_COLOR_F border = th.textMuted;
                border.a *= 0.5f * fade;
                g_dynBrush->SetColor(border);
                g_rt->DrawRoundedRectangle(rr, g_dynBrush, 0.5f);
            }
        }
    } else {
        // gradient outer rect was cached in s_gradEditorRect by
        // ComputePickerSubRects (the "gradient" child of the Clay walk —
        // the same rect the height authority ComputePickerPanelH consumes).
        // Selected stop index resolves from the stable stopId so the
        // editor's selection survives reorderings.
        int selIdx = -1;
        if (s_picker.selectedGradStopId >= 0) {
            for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
                if (s_picker.editingSpec.stopIds[i] ==
                    s_picker.selectedGradStopId)
                { selIdx = (int)i; break; }
            }
        }
        s_gradHits = GradientEditorHitLayout{};
        Editor_GradientEditor_Render(s_gradEditorRect,
                                     s_picker.editingSpec,
                                     fade, selIdx,
                                     D2D1_POINT_2F{-1, -1},
                                     &s_gradHits);
        // gradient-fixture trace for F42 scenario. Emits strip + dial + first-two-stops
        // sub-rects each paint while in gradient mode. Scenario reads the LATEST emission
        // to target clicks. Gated by GLAZELINE_INSPECTOR_TRACE so production builds pay
        // nothing.
        if (Editor_InspectorTraceEnabled()) {
            wchar_t tb[700];
            const auto& strip = s_gradHits.strip;
            const auto& dial  = s_gradHits.angleDisc;
            // First two stop handles (always present — gradient has
            // ≥2 stops). Padded with zeros if somehow under-populated.
            auto rectAt = [](int i) -> D2D1_RECT_F {
                if (i < (int)s_gradHits.stops.size())
                    return s_gradHits.stops[(size_t)i].handle;
                return D2D1_RECT_F{0, 0, 0, 0};
            };
            auto swatchAt = [](int i) -> D2D1_RECT_F {
                if (i < (int)s_gradHits.stops.size())
                    return s_gradHits.stops[(size_t)i].swatch;
                return D2D1_RECT_F{0, 0, 0, 0};
            };
            const auto& h0 = rectAt(0);
            const auto& h1 = rectAt(1);
            const auto& sw0 = swatchAt(0);
            const auto& sw1 = swatchAt(1);
            const float pos0 = s_picker.editingSpec.gradStops.size() > 0
                ? s_picker.editingSpec.gradStops[0].position : 0.0f;
            const float pos1 = s_picker.editingSpec.gradStops.size() > 1
                ? s_picker.editingSpec.gradStops[1].position : 0.0f;
            swprintf_s(tb,
                L"[picker] gradient-fixture stops=%d angle=%.1f selStopId=%d "
                L"pos0=%.3f pos1=%.3f "
                L"strip.L=%.1f strip.T=%.1f strip.R=%.1f strip.B=%.1f "
                L"dial.L=%.1f dial.T=%.1f dial.R=%.1f dial.B=%.1f "
                L"h0.L=%.1f h0.T=%.1f h0.R=%.1f h0.B=%.1f "
                L"h1.L=%.1f h1.T=%.1f h1.R=%.1f h1.B=%.1f "
                L"sw0.L=%.1f sw0.T=%.1f sw0.R=%.1f sw0.B=%.1f "
                L"sw1.L=%.1f sw1.T=%.1f sw1.R=%.1f sw1.B=%.1f\n",
                (int)s_picker.editingSpec.gradStops.size(),
                s_picker.editingSpec.gradAngle,
                s_picker.selectedGradStopId,
                pos0, pos1,
                strip.left, strip.top, strip.right, strip.bottom,
                dial.left,  dial.top,  dial.right,  dial.bottom,
                h0.left,    h0.top,    h0.right,    h0.bottom,
                h1.left,    h1.top,    h1.right,    h1.bottom,
                sw0.left,   sw0.top,   sw0.right,   sw0.bottom,
                sw1.left,   sw1.top,   sw1.right,   sw1.bottom);
            Editor_InspectorTrace(tb);
        }
    }

    // three-way segmented control at panel top (Inherit | Solid | Gradient). Segment switch
    // is a PREVIEW (fires onValueChange + write+flag per the dcf2689 invalidate-at-drain
    // contract); Enter commits; Esc cancels via stash-revert. Active segment renders filled
    // at higher alpha; inactive segments muted-outline, consistent with the existing chip
    // vocabulary. The visual language is unified — active segment matches active preset
    // chip; inactive segment matches inactive chip. Text centered via DrawCenteredVal
    // (matches preset chip's centered glyph).
    // Glass style: one well around the row, the chosen segment raised inside it.
    Editor_DrawSegmentWell(s_subRects.segRow, fade, th);
    auto drawSeg = [&](const D2D1_RECT_F& r, bool active,
                       const wchar_t* label, UINT32 labelLen) {
        Editor_DrawSegment(r, active, /*hoverT=*/0.0f, fade, th);
        if (g_fmtInspectorVal) {
            g_dynBrush->SetColor(Editor_SegmentLabelColor(active, /*hoverT=*/0.0f, fade, th));
            DrawCenteredVal(label, labelLen, r);
        }
    };
    drawSeg(s_subRects.segInherit,
            s_picker.mode == PickerMode::Inherit,
            L"Inherit", 7);
    drawSeg(s_subRects.segSolid,
            s_picker.mode == PickerMode::Solid,
            L"Solid", 5);
    drawSeg(s_subRects.segGradient,
            s_picker.mode == PickerMode::Gradient,
            L"Gradient", 8);

    // Relay B2 — register all interactive regions with the chrome gesture dispatcher AFTER
    // s_gradHits has been populated by Editor_GradientEditor_Render above. Walk-per-paint
    // per A3 — re-registration each frame keeps the dispatcher in sync with mode /
    // stop-count changes without an invalidation flag. A7 asserts every region name
    // resolves to a published rect (debug break on first mismatch; release drops orphan +
    // traces).
    PickerRegisterRegions(s_pickerHwnd);
}

// U3c-2 — public entry, dispatches to native ULW path or in-window composition. Body lives
// in RenderPickerPanelInto above; the dispatch here is the early-return guard at the
// popup-compatible call shape.
void Editor_ColorPicker_Render(float /*winW*/, float /*winH*/)
{
    if (!s_picker.active) return;
    if (s_picker.openT <= 0.001f) return;
    if (!g_rt || !g_dynBrush || !g_fmtInspectorVal || !g_editorTheme) return;

    // U3c-1 — native picker window path: render into its own RT each frame so animations
    // (open tween, hover, slider drag) stay smooth even when the invoker has no
    // per-frame idle render. Mirror of editor_popup.cpp. U3c-2 fills the body
    // (NativePicker_RenderToBitmap now calls RenderPickerPanelInto through the swapped
    // s_pickerCtx scope).
    if (s_pickerUsingNative && s_pickerHwnd) {
        NativePicker_RenderToBitmap();
        return;
    }
    RenderPickerPanelInto();
}

// ─── 5c-5 interaction handlers ─────────────────────────────────────────────
// Mouse + keyboard inside the picker panel. Drag on SV/hue/alpha updates
// picker state; mouse-up on a sub-control fires onChoice with the current
// composed color (per-gesture commit, per A4 — onChoice fires once per
// drag-release-inside-panel, NOT as a stream during drag). Click on a
// palette swatch (5c-6) selects that color and fires onChoice. Click
// outside the panel OR Esc dismisses-cancel (no callback fire).
namespace {

inline bool PointInRect(const POINT& p, const D2D1_RECT_F& r)
{
    return (float)p.x >= r.left && (float)p.x <= r.right &&
           (float)p.y >= r.top  && (float)p.y <= r.bottom;
}

void UpdateSvFromPoint(const POINT& p)
{
    const D2D1_RECT_F& r = s_subRects.sv;
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    if (w <= 0.0f || h <= 0.0f) return;
    const float sx = std::clamp(((float)p.x - r.left) / w, 0.0f, 1.0f);
    const float vy = std::clamp(((float)p.y - r.top)  / h, 0.0f, 1.0f);
    s_picker.hsv.s = sx;
    s_picker.hsv.v = 1.0f - vy;
}

void UpdateHueFromPoint(const POINT& p)
{
    const D2D1_RECT_F& r = s_subRects.hue;
    const float w = r.right - r.left;
    if (w <= 0.0f) return;
    const float t = std::clamp(((float)p.x - r.left) / w, 0.0f, 1.0f);
    s_picker.hsv.h = t * 360.0f;
    // Gray-axis preservation: when S == 0 the user-perceived color is
    // gray regardless of H; but we preserve H so a future S>0 doesn't
    // collapse to red. Setting H here is always a deliberate user
    // gesture (dragging the hue strip) — no preservation needed when
    // the user is moving H itself.
}

void UpdateAlphaFromPoint(const POINT& p)
{
    const D2D1_RECT_F& r = s_subRects.alpha;
    const float w = r.right - r.left;
    if (w <= 0.0f) return;
    s_picker.alpha = std::clamp(((float)p.x - r.left) / w, 0.0f, 1.0f);
}

// Resync hex buffer from current HSV+alpha. Called when the user adjusts
// the SV / hue / alpha and the hex display needs to reflect the new
// color (unfocused state shows canonical hex; focused state preserves
// the user's typed buffer until commit).
void ResyncHexBufferFromColor()
{
    if (s_picker.hexFocused) return;
    const D2D1_COLOR_F cur =
        HsvToRgb(s_picker.hsv.h, s_picker.hsv.s, s_picker.hsv.v,
                 s_picker.alpha);
    wchar_t buf[16];
    FormatHexColor8(cur, buf, 16);
    s_picker.hexBuffer = buf;
}

// Byte-equality at 8-bit precision so HSV-round-trip jitter doesn't
// produce duplicates that visually match.
bool ColorByteEqual(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b)
{
    auto byteOf = [](float f) -> int {
        return (int)std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f);
    };
    return byteOf(a.r) == byteOf(b.r) && byteOf(a.g) == byteOf(b.g) &&
           byteOf(a.b) == byteOf(b.b) && byteOf(a.a) == byteOf(b.a);
}

// 5d-1: explicit `static` linkage so the forward declaration at the top
// of this TU (around line 230) matches via file-scope name mangling.
// MSVC distinguishes anonymous-namespace blocks across the TU when
// resolving forward decls — the `static` keyword bypasses that and
// produces a single TU-scoped symbol both sides reference.
static void PaletteRegisterColor(const D2D1_COLOR_F& c)
{
    if (s_picker.profileName.empty()) return;
    auto& list = s_palette[s_picker.profileName];
    // Move-to-front on duplicate. Then cap-size eviction (FIFO from
    // back) at the configured capacity.
    list.erase(std::remove_if(list.begin(), list.end(),
                              [&](const D2D1_COLOR_F& x) {
                                  return ColorByteEqual(x, c);
                              }),
               list.end());
    list.insert(list.begin(), c);
    if ((int)list.size() > kPickerPaletteCap) {
        list.resize(kPickerPaletteCap);
    }
}

// Returns the swatch index for a hit point inside the palette row, or
// -1 if outside any swatch / no palette for this profile.
int PaletteSwatchAt(const POINT& p)
{
    if (s_picker.profileName.empty()) return -1;
    const auto it = s_palette.find(s_picker.profileName);
    if (it == s_palette.end()) return -1;
    const D2D1_RECT_F& r = s_subRects.palette;
    if (!PointInRect(p, r)) return -1;
    const float relX = (float)p.x - r.left;
    const float step = kPickerPaletteSwatchW + kPickerPaletteGap;
    if (step <= 0.0f) return -1;
    const int idx = (int)(relX / step);
    if (idx < 0 || idx >= (int)it->second.size()) return -1;
    // Make sure the click landed inside the swatch (not in the gap).
    const float swatchLeft = r.left + idx * step;
    if (p.x < swatchLeft || p.x > swatchLeft + kPickerPaletteSwatchW)
        return -1;
    return idx;
}

// 5d-1 revised semantic — replaces FireOnChoiceAndKeepOpen from 5c. State-mutating gestures
// (drag-release, palette swatch click, hex commit) call this to mark the open picker
// session as having a pending change. The actual onChoice fire happens at
// dismiss-with-selection (DismissPickerWithSelection) so the user's fine-tuning across
// multiple gestures collapses into a SINGLE onChoice fire + single memento step.
//
// Live preview during the session is purely visual — the picker's own swatch + sub-controls
// reflect the latest state, but the caller's storage is NOT updated until dismiss.
void PickerNotePendingChange()
{
    s_picker.hasPendingSelection = true;
    // any color-mutating gesture in Inherit mode auto-promotes to Solid. User intent: "I'm
    // authoring a color, so I'm not in inherit anymore." Without this, Enter after hex / SV
    // / hue / alpha / palette changes commits as wantsInherit (mode never left Inherit) and
    // the user's authored color is discarded. Gradient mode is NOT auto-promoted from
    // gestures — gradient mode mutations belong to the gradient surface (next commit).
    if (s_picker.mode == PickerMode::Inherit) {
        s_picker.mode = PickerMode::Solid;
        // Inherit and Solid share kPickerPanelH_Solid; no SetWindowPos here. Only Gradient
        // mode has a different height, and the Gradient transition has its own resize path
        // in previewModeSwitch. The earlier no-op SetWindowPos here triggered
        // WM_WINDOWPOSCHANGED → side-effects that broke hex commit (cancel fired instead of
        // commit on VK_RETURN inside hex).
        MarkPickerDirty();
    }
}

// Attempt to apply the hex buffer as a color update. Returns true on
// success. The 0-saturation gray-axis case from RgbToHsv produces H=0;
// to preserve the user's last-chosen hue (the implementation note
// flagged by the user review of 5c-2) we keep the existing HSV.h when
// the parsed hex is on the gray axis (S=0 after conversion).
bool CommitHexBufferToColor()
{
    D2D1_COLOR_F parsed;
    if (!ParseHexColor(s_picker.hexBuffer, parsed)) return false;
    const InspectorHsv newHsv = RgbToHsv(parsed);
    const float keepH = s_picker.hsv.h;
    s_picker.hsv = newHsv;
    if (newHsv.s <= 0.0f) {
        // Gray-axis preservation per 5c-2 implementation note.
        s_picker.hsv.h = keepH;
    }
    s_picker.alpha = parsed.a;
    // Normalize buffer to 8-digit canonical after commit (A6).
    wchar_t buf[16];
    FormatHexColor8(parsed, buf, 16);
    s_picker.hexBuffer = buf;
    return true;
}

}  // anonymous namespace

bool Editor_ColorPicker_OnKeyDown(HWND hwnd, WPARAM wParam)
{
    if (!s_picker.active || s_picker.closing) return false;

    // Escape — dismiss cancel. U3c-2: fires onCancel (if set).
    if (wParam == VK_ESCAPE) {
        DismissPickerCancel();
        return true;
    }

    // The picker consumes Enter so the host's own Enter handling never sees it and the
    // picker selection is committed instead.
    //
    //   • Outside hex field: commit on current composed color. DismissPickerWithSelection
    //     fires onChoice(color, false) when hasPendingSelection; otherwise onCancel via the
    //     degraded path.
    //   • Inside hex field:  commit hex buffer THEN dismiss. Invalid parse → revert buffer
    //     to current color, still dismiss. This is the "Enter always closes" idiom from
    //     spinbox + modal-edit-field UIs (Photoshop/Figma). Previously Enter inside hex
    //     committed-and-unfocused but stayed open — the new dismiss-after-commit is the
    //     change.
    if (wParam == VK_RETURN) {
        if (s_picker.hexFocused) {
            if (CommitHexBufferToColor()) {
                PickerNotePendingChange();
                FirePickerValueChange();
            } else {
                ResyncHexBufferFromColor();
            }
            s_picker.hexFocused = false;
        }
        MarkPickerDirty();   // U3c-6 — commit + dismiss tween about to start
        DismissPickerWithSelection();
        return true;
    }

    // Hex input field keys when focused.
    if (s_picker.hexFocused) {
        switch (wParam) {
            case VK_RETURN:
                // Handled above unconditionally (U3c-2). The case is kept here for clarity
                // but the unconditional handler returned already, so this branch is
                // unreachable. Left empty to make the structural omission explicit.
                return true;
            case VK_BACK:
                if (s_picker.hexCaret > 0) {
                    s_picker.hexBuffer.erase(
                        (size_t)(s_picker.hexCaret - 1), 1);
                    s_picker.hexCaret--;
                    MarkPickerDirty();   // U3c-6 — hex buffer / caret
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return true;
            case VK_LEFT:
                if (s_picker.hexCaret > 0) {
                    s_picker.hexCaret--;
                    MarkPickerDirty();   // U3c-6 — caret moved
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return true;
            case VK_RIGHT:
                if (s_picker.hexCaret < (int)s_picker.hexBuffer.size()) {
                    s_picker.hexCaret++;
                    MarkPickerDirty();   // U3c-6 — caret moved
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return true;
            default:
                // Other keys fall through unchanged.
                break;
        }
    }
    return false;
}

bool Editor_ColorPicker_OnChar(HWND hwnd, wchar_t ch)
{
    if (!s_picker.active || s_picker.closing) return false;
    if (!s_picker.hexFocused) return false;

    // Control characters → consume but don't insert.
    if (ch < 32) return true;

    // Accept hex digits and '#'.
    const bool ok = (ch == L'#') ||
                    (ch >= L'0' && ch <= L'9') ||
                    (ch >= L'a' && ch <= L'f') ||
                    (ch >= L'A' && ch <= L'F');
    if (ok) {
        // Limit buffer to 9 chars (#RRGGBBAA).
        if ((int)s_picker.hexBuffer.size() < 9) {
            s_picker.hexBuffer.insert(
                (size_t)s_picker.hexCaret, 1, ch);
            s_picker.hexCaret++;
            MarkPickerDirty();   // U3c-6 — hex buffer / caret
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    // Other printable chars — consume to suppress beep, ignore.
    return true;
}

bool Editor_ColorPicker_OnLButtonDown(HWND hwnd, LPARAM lParam,
                                      float /*winW*/, float /*winH*/)
{
    if (!s_picker.active || s_picker.closing) return false;
    // Relay B2 — when the picker is in NATIVE mode, this helper is reached by the main
    // window's WM_LBUTTONDOWN routing (editor_input.cpp). It routes here whenever the picker
    // is active, but the click coordinates are CALLER-window-local — not the native picker's window-local
    // frame. The legacy implementation would hit-test against s_subRects
    // (native-picker-local) AND then fall through to DismissPickerWithSelection when no
    // rect matched, EATING the caller's click. The native picker handles its own clicks via
    // NativePicker_WndProc + the chrome gesture core; the caller's click never legitimately
    // belongs to this helper. Early-return false so the caller's normal click handling
    // proceeds (e.g., a swatch chip reopens the picker).
    if (s_pickerUsingNative) return false;
    const POINT pt = {(int)(short)LOWORD(lParam),
                       (int)(short)HIWORD(lParam)};

    // Hex input — if currently focused, commit before any other action.
    if (s_picker.hexFocused && !PointInRect(pt, s_subRects.hex)) {
        if (!CommitHexBufferToColor()) ResyncHexBufferFromColor();
        s_picker.hexFocused = false;
        MarkPickerDirty();   // U3c-6 — hex blur + commit
    }

    // three-way segmented control hit-test FIRST (top of panel, small click targets — let
    // them claim before SV reaches the hit). Each segment click is a PREVIEW (write+flag +
    // onValueChange + MarkPickerDirty; no direct invalidate per dcf2689). Enter is the
    // commit; Esc / click-out cancels (stash-revert covers the mode change because the
    // stash is a whole-Element deep copy).
    {
        auto previewModeSwitch = [&](PickerMode newMode) {
            if (s_picker.mode == newMode) return;
            const PickerMode oldMode = s_picker.mode;
            s_picker.mode = newMode;
            // Seeding rules per the design:
            //  • Solid→Gradient: 2 stops of current solid at 0% / 100%.
            //  • Gradient→Solid: first stop's color into HSV widgets.
            //  • Inherit→Solid/Gradient: editingSpec stays as the
            //    "remembered" color; widgets already seeded at Show.
            if (newMode == PickerMode::Gradient && !s_picker.editingSpec.isGradient) {
                const D2D1_COLOR_F c =
                    HsvToRgb(s_picker.hsv.h, s_picker.hsv.s, s_picker.hsv.v,
                             s_picker.alpha);
                s_picker.editingSpec.isGradient = true;
                s_picker.editingSpec.gradStops.clear();
                s_picker.editingSpec.gradStops.push_back({0.0f, c});
                s_picker.editingSpec.gradStops.push_back({1.0f, c});
                s_picker.editingSpec.stopIds.clear();
                s_picker.editingSpec.stopIds.push_back(1);
                s_picker.editingSpec.stopIds.push_back(2);
                s_picker.editingSpec.gradAngle = 180.0f;
            } else if (newMode != PickerMode::Gradient &&
                       s_picker.editingSpec.isGradient)
            {
                // Gradient → Solid OR Gradient → Inherit: collapse to
                // first stop's color. Sync HSV widgets so subsequent
                // SV/hue/alpha drags read the right starting color.
                if (!s_picker.editingSpec.gradStops.empty()) {
                    const D2D1_COLOR_F c0 =
                        s_picker.editingSpec.gradStops[0].color;
                    s_picker.hsv   = RgbToHsv(c0);
                    s_picker.alpha = c0.a;
                    ResyncHexBufferFromColor();
                    s_picker.editingSpec.solid = c0;
                }
                s_picker.editingSpec.isGradient = false;
                s_picker.editingSpec.gradStops.clear();
                s_picker.editingSpec.stopIds.clear();
            }
            // Snap the native window to the new per-mode height. Bitmap
            // stays at MAX size; UpdateLayeredWindow uses the live
            // window size so only the visible portion blits.
            if (s_pickerUsingNative && s_pickerHwnd) {
                const int newHpx = (int)CurrentPickerPanelH();
                RECT wrect;
                GetWindowRect(s_pickerHwnd, &wrect);
                SetWindowPos(s_pickerHwnd, HWND_TOPMOST,
                             wrect.left, wrect.top,
                             wrect.right - wrect.left, newHpx,
                             SWP_NOACTIVATE | SWP_NOREDRAW);
                s_picker.panelRect.bottom =
                    s_picker.panelRect.top + (float)newHpx;
            }
            // Mark pending DIRECTLY — don't route through PickerNote
            // PendingChange's auto-promote (Inherit→Solid), which exists
            // for color-mutating gestures (hex / SV / hue / alpha /
            // palette). A user's deliberate switch to the Inherit
            // segment must NOT be auto-promoted right back to Solid.
            s_picker.hasPendingSelection = true;
            FirePickerValueChange();
            MarkPickerDirty();
            (void)oldMode;
        };
        if (PointInRect(pt, s_subRects.segInherit)) {
            previewModeSwitch(PickerMode::Inherit);
            return true;
        }
        if (PointInRect(pt, s_subRects.segSolid)) {
            previewModeSwitch(PickerMode::Solid);
            return true;
        }
        if (PointInRect(pt, s_subRects.segGradient)) {
            previewModeSwitch(PickerMode::Gradient);
            return true;
        }
    }

    if (PointInRect(pt, s_subRects.sv)) {
        s_picker.dragKind = PickerDragKind::SvSquare;
        UpdateSvFromPoint(pt);
        ResyncHexBufferFromColor();
        PickerNotePendingChange();
        FirePickerValueChange();   // U3c-2 — first drag tick is a value change
        MarkPickerDirty();         // U3c-6
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (PointInRect(pt, s_subRects.hue)) {
        s_picker.dragKind = PickerDragKind::HueStrip;
        UpdateHueFromPoint(pt);
        ResyncHexBufferFromColor();
        PickerNotePendingChange();
        FirePickerValueChange();   // U3c-2
        MarkPickerDirty();         // U3c-6
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (PointInRect(pt, s_subRects.alpha)) {
        s_picker.dragKind = PickerDragKind::AlphaSlider;
        UpdateAlphaFromPoint(pt);
        ResyncHexBufferFromColor();
        PickerNotePendingChange();
        FirePickerValueChange();   // U3c-2
        MarkPickerDirty();         // U3c-6
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (PointInRect(pt, s_subRects.hex)) {
        s_picker.hexFocused = true;
        s_picker.hexCaret   = (int)s_picker.hexBuffer.size();
        MarkPickerDirty();   // U3c-6 — hex focus on
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (s_picker.mode != PickerMode::Gradient &&
        PointInRect(pt, s_subRects.palette))
    {
        const int idx = PaletteSwatchAt(pt);
        if (idx >= 0) {
            const auto it = s_palette.find(s_picker.profileName);
            if (it != s_palette.end() && idx < (int)it->second.size()) {
                const D2D1_COLOR_F picked = it->second[(size_t)idx];
                const float keepH = s_picker.hsv.h;
                s_picker.hsv   = RgbToHsv(picked);
                if (s_picker.hsv.s <= 0.0f) s_picker.hsv.h = keepH;
                s_picker.alpha = picked.a;
                ResyncHexBufferFromColor();
                PickerNotePendingChange();
                FirePickerValueChange();   // U3c-2 — palette click is a mutation
                MarkPickerDirty();         // U3c-6
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return true;
    }

    // gradient surface hits (gradient mode only).
    if (s_picker.mode == PickerMode::Gradient) {
        auto selectStopByIndex = [](int idx) {
            if (idx < 0 ||
                idx >= (int)s_picker.editingSpec.stopIds.size()) return;
            s_picker.selectedGradStopId =
                s_picker.editingSpec.stopIds[(size_t)idx];
            const D2D1_COLOR_F c =
                s_picker.editingSpec.gradStops[(size_t)idx].color;
            const float keepH = s_picker.hsv.h;
            s_picker.hsv   = RgbToHsv(c);
            if (s_picker.hsv.s <= 0.0f) s_picker.hsv.h = keepH;
            s_picker.alpha = c.a;
            ResyncHexBufferFromColor();
            // F42 teeth: emit a trace so scenarios can assert the SV-block retargeted to
            // the clicked stop's color. Gated by GLAZELINE_INSPECTOR_TRACE.
            if (Editor_InspectorTraceEnabled()) {
                auto byteOf = [](float f) -> int {
                    const float v = std::clamp(f, 0.0f, 1.0f);
                    return (int)std::lround(v * 255.0f);
                };
                wchar_t tb[160];
                swprintf_s(tb,
                    L"[picker] grad-select stopIdx=%d stopId=%d "
                    L"hex=#%02X%02X%02X%02X\n",
                    idx, s_picker.selectedGradStopId,
                    byteOf(c.r), byteOf(c.g), byteOf(c.b), byteOf(c.a));
                Editor_InspectorTrace(tb);
            }
        };
        // Angle preset chips.
        for (int i = 0; i < s_gradHits.presetCount; ++i) {
            if (PointInRect(pt, s_gradHits.presets[i].rect)) {
                s_picker.editingSpec.gradAngle =
                    (float)s_gradHits.presets[i].angle;
                PickerNotePendingChange();
                FirePickerValueChange();
                MarkPickerDirty();
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        }
        // Add stop.
        if (s_gradHits.hasAdd && PointInRect(pt, s_gradHits.addButton)) {
            const int ins = Gradient_InsertStop(s_picker.editingSpec);
            if (ins >= 0 &&
                ins < (int)s_picker.editingSpec.stopIds.size())
            {
                selectStopByIndex(ins);
            }
            PickerNotePendingChange();
            FirePickerValueChange();
            MarkPickerDirty();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        // Angle dial — drag.
        if (s_gradHits.hasAngleDisc &&
            PointInRect(pt, s_gradHits.angleDisc))
        {
            s_picker.dragKind = PickerDragKind::GradAngleDial;
            s_picker.gradDragAngleCx =
                (s_gradHits.angleDisc.left + s_gradHits.angleDisc.right) * 0.5f;
            s_picker.gradDragAngleCy =
                (s_gradHits.angleDisc.top + s_gradHits.angleDisc.bottom) * 0.5f;
            // Grab offset: angle doesn't jump on grab.
            const float dx = (float)pt.x - s_picker.gradDragAngleCx;
            const float dy = (float)pt.y - s_picker.gradDragAngleCy;
            // CSS convention: 0=up, 90=right. atan2(dx, -dy) gives that.
            float cursorDeg = std::atan2(dx, -dy) * 180.0f /
                              3.14159265358979323846f;
            if (cursorDeg < 0.0f) cursorDeg += 360.0f;
            s_picker.gradDragAngleGrabOffset =
                s_picker.editingSpec.gradAngle - cursorDeg;
            PickerNotePendingChange();
            FirePickerValueChange();
            MarkPickerDirty();
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        // Stop handles / minus buttons / per-stop swatches.
        for (size_t i = 0; i < s_gradHits.stops.size(); ++i) {
            const auto& sh = s_gradHits.stops[i];
            if (PointInRect(pt, sh.minus) &&
                s_picker.editingSpec.gradStops.size() > 2)
            {
                // Delete stop. Clamp selection.
                const int dropIdx = (int)i;
                const int dropId  =
                    (dropIdx < (int)s_picker.editingSpec.stopIds.size())
                        ? s_picker.editingSpec.stopIds[(size_t)dropIdx]
                        : -1;
                s_picker.editingSpec.gradStops.erase(
                    s_picker.editingSpec.gradStops.begin() + dropIdx);
                if (dropIdx < (int)s_picker.editingSpec.stopIds.size()) {
                    s_picker.editingSpec.stopIds.erase(
                        s_picker.editingSpec.stopIds.begin() + dropIdx);
                }
                if (s_picker.selectedGradStopId == dropId) {
                    s_picker.selectedGradStopId =
                        !s_picker.editingSpec.stopIds.empty()
                            ? s_picker.editingSpec.stopIds[0] : -1;
                }
                PickerNotePendingChange();
                FirePickerValueChange();
                MarkPickerDirty();
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
            if (PointInRect(pt, sh.handle) ||
                PointInRect(pt, sh.swatch))
            {
                // Click on handle (above strip) OR per-row swatch =
                // select that stop AND begin a position drag (handle
                // case). Swatch click selects only.
                selectStopByIndex((int)i);
                if (PointInRect(pt, sh.handle)) {
                    s_picker.dragKind = PickerDragKind::GradStopPosition;
                    s_picker.gradDragStopId =
                        s_picker.selectedGradStopId;
                    s_picker.gradDragStripRect = s_gradHits.strip;
                    SetCapture(hwnd);
                }
                PickerNotePendingChange();
                FirePickerValueChange();
                MarkPickerDirty();
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        }
    }
    // Click inside the panel chrome (padding, etc.) — consume but no
    // action. Prevents the click from falling through to the editor
    // canvas behind the panel.
    if (PointInRect(pt, s_picker.panelRect)) return true;

    // 5d-1 revised semantic: click outside panel → dismiss WITH
    // selection (fires onChoice if hasPendingSelection was set during
    // the open session). DismissPickerWithSelection self-degrades to
    // dismiss-cancel when no change was registered (user opened picker
    // but never gestured). Esc remains dismiss-cancel unconditionally.
    DismissPickerWithSelection();
    return true;
}

bool Editor_ColorPicker_OnLButtonUp(HWND hwnd, LPARAM lParam,
                                    float /*winW*/, float /*winH*/)
{
    if (!s_picker.active || s_picker.closing) return false;
    // Relay B2 — see the OnLButtonDown guard. Same rationale: main's routing reaches
    // here even when the click was for the CALLER window, not the native picker. The native
    // picker owns its own input via NativePicker_WndProc + chrome gesture core.
    if (s_pickerUsingNative) return false;
    if (s_picker.dragKind == PickerDragKind::None) return false;

    const POINT pt = {(int)(short)LOWORD(lParam),
                       (int)(short)HIWORD(lParam)};
    // Apply any final-position update before clearing drag.
    //
    // gradient drag kinds (GradStopPosition / GradAngleDial) need the same finalize-on-up
    // that SV/Hue/Alpha get. Real-mouse release timing is asynchronous: the cursor often
    // moves between the last delivered WM_MOUSEMOVE and the LBUTTONUP, and dropping that
    // terminal position leaves the drag at an unpredictable spot (user-reported "stops drag
    // dead to real mouse"). PostMessage scenarios usually hide this because they send
    // WM_MOUSEMOVE immediately before WM_LBUTTONUP, so the last move == release position.
    bool wasGradientDrag = false;
    switch (s_picker.dragKind) {
        case PickerDragKind::SvSquare:    UpdateSvFromPoint(pt);    break;
        case PickerDragKind::HueStrip:    UpdateHueFromPoint(pt);   break;
        case PickerDragKind::AlphaSlider: UpdateAlphaFromPoint(pt); break;
        case PickerDragKind::GradStopPosition: {
            const float stripL = s_picker.gradDragStripRect.left;
            const float stripR = s_picker.gradDragStripRect.right;
            if (stripR - stripL > 1.0f) {
                const float pos = std::clamp(((float)pt.x - stripL) /
                                              (stripR - stripL),
                                              0.0f, 1.0f);
                int idx = -1;
                for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
                    if (s_picker.editingSpec.stopIds[i] ==
                        s_picker.gradDragStopId)
                    { idx = (int)i; break; }
                }
                if (idx >= 0 &&
                    idx < (int)s_picker.editingSpec.gradStops.size())
                {
                    s_picker.editingSpec.gradStops[(size_t)idx].position = pos;
                    Gradient_SortStops(s_picker.editingSpec);
                }
            }
            wasGradientDrag = true;
            break;
        }
        case PickerDragKind::GradAngleDial: {
            const float dx = (float)pt.x - s_picker.gradDragAngleCx;
            const float dy = (float)pt.y - s_picker.gradDragAngleCy;
            float cursorDeg = std::atan2(dx, -dy) * 180.0f /
                              3.14159265358979323846f;
            if (cursorDeg < 0.0f) cursorDeg += 360.0f;
            float a = cursorDeg + s_picker.gradDragAngleGrabOffset;
            a = std::fmod(a, 360.0f);
            if (a < 0.0f) a += 360.0f;
            s_picker.editingSpec.gradAngle = a;
            wasGradientDrag = true;
            break;
        }
        default: break;
    }
    s_picker.dragKind = PickerDragKind::None;
    ReleaseCapture();
    ResyncHexBufferFromColor();
    PickerNotePendingChange();
    // Gradient drag end: fire FirePickerValueChange so the caller sees the
    // FINAL state, not just the last WM_MOUSEMOVE's preview. Symmetric
    // with how SV/Hue/Alpha LBUTTONUP works via the next implicit
    // MOUSEMOVE (or the LBUTTONUP-time UpdateXxxFromPoint then
    // PickerSyncEditingFromHsv via subsequent flow).
    if (wasGradientDrag) FirePickerValueChange();
    MarkPickerDirty();   // U3c-6 — drag end + final-position update
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_ColorPicker_OnMouseMove(HWND hwnd, LPARAM lParam,
                                    float /*winW*/, float /*winH*/)
{
    if (!s_picker.active || s_picker.closing) return false;
    // Relay B2 — see the OnLButtonDown guard. Same rationale: main's routing reaches
    // here even when the move was for the CALLER window, not the native picker. The native
    // picker owns its own input via NativePicker_WndProc + chrome gesture core.
    if (s_pickerUsingNative) return false;
    if (s_picker.dragKind == PickerDragKind::None) return false;

    const POINT pt = {(int)(short)LOWORD(lParam),
                       (int)(short)HIWORD(lParam)};
    switch (s_picker.dragKind) {
        case PickerDragKind::SvSquare:    UpdateSvFromPoint(pt);    break;
        case PickerDragKind::HueStrip:    UpdateHueFromPoint(pt);   break;
        case PickerDragKind::AlphaSlider: UpdateAlphaFromPoint(pt); break;
        case PickerDragKind::GradStopPosition: {
            // Map cursor X onto strip [0,1]; sort + write selected
            // stop's position. Stop identity preserved via stopId so the
            // selection survives the sort.
            const float stripL = s_picker.gradDragStripRect.left;
            const float stripR = s_picker.gradDragStripRect.right;
            if (stripR - stripL > 1.0f) {
                const float pos = std::clamp(((float)pt.x - stripL) /
                                              (stripR - stripL),
                                              0.0f, 1.0f);
                int idx = -1;
                for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
                    if (s_picker.editingSpec.stopIds[i] ==
                        s_picker.gradDragStopId)
                    { idx = (int)i; break; }
                }
                if (idx >= 0 &&
                    idx < (int)s_picker.editingSpec.gradStops.size())
                {
                    s_picker.editingSpec.gradStops[(size_t)idx].position = pos;
                    Gradient_SortStops(s_picker.editingSpec);
                }
            }
            break;
        }
        case PickerDragKind::GradAngleDial: {
            const float dx = (float)pt.x - s_picker.gradDragAngleCx;
            const float dy = (float)pt.y - s_picker.gradDragAngleCy;
            float cursorDeg = std::atan2(dx, -dy) * 180.0f /
                              3.14159265358979323846f;
            if (cursorDeg < 0.0f) cursorDeg += 360.0f;
            float a = cursorDeg + s_picker.gradDragAngleGrabOffset;
            a = std::fmod(a, 360.0f);
            if (a < 0.0f) a += 360.0f;
            s_picker.editingSpec.gradAngle = a;
            break;
        }
        default: break;
    }
    // SV/Hue/Alpha drags resync hex; gradient drags don't touch hex.
    if (s_picker.dragKind == PickerDragKind::SvSquare ||
        s_picker.dragKind == PickerDragKind::HueStrip ||
        s_picker.dragKind == PickerDragKind::AlphaSlider)
    {
        // per-stop binding: in gradient mode, SV/hue/alpha mutations write to the SELECTED
        // stop's color, not editing Spec.solid. Hex stays bound to widget state for visual
        // feedback.
        ResyncHexBufferFromColor();
        if (s_picker.mode == PickerMode::Gradient &&
            s_picker.selectedGradStopId >= 0)
        {
            int idx = -1;
            for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
                if (s_picker.editingSpec.stopIds[i] ==
                    s_picker.selectedGradStopId)
                { idx = (int)i; break; }
            }
            if (idx >= 0 &&
                idx < (int)s_picker.editingSpec.gradStops.size())
            {
                s_picker.editingSpec.gradStops[(size_t)idx].color =
                    HsvToRgb(s_picker.hsv.h, s_picker.hsv.s,
                              s_picker.hsv.v, s_picker.alpha);
            }
        }
    }
    PickerNotePendingChange();        // U3c-2 — drag tick is a pending change
    FirePickerValueChange();          // U3c-2 — live preview for the caller
    MarkPickerDirty();                // U3c-6 — drag tick mutates hsv/alpha
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

// ============================================================================
// 5d Gradient editor.
// ============================================================================
//
// Renders inline inside the Inspector's Effects section bodies. The render function paints
// (top-to-bottom):
//
//   • Gradient strip preview — the actual gradient rendered via a D2D linear gradient brush
//     from the source ColorSpec's stops.
//   • Stop handles — small triangle markers below the strip at each stop's position. (5d-2
//     renders; 5d-3 wires drag interaction.)
//   • Position readout — selected stop's position as "NN%".
//   • Angle disc — small circle with a line indicator pointing in the direction of
//     `gradAngle`. (5d-2 renders; 5d-4 wires rotary drag.)
//   • Numeric angle field — current angle as "NN°". (5d-4 wires Text edit via 5b-2
//     patterns.)
//   • Preset chips — 0 / 90 / 180 / 270 quick-set buttons. (5d-4 wires.)
//
// 5d-2 ships PURE RENDER (no interaction); subsequent sub-sub-slices wire stop / angle
// interaction via the Inspector's existing s_fieldHits + 5a/5b click-dispatch
// infrastructure.
namespace {

constexpr float kGradStripH         = 28.0f;
// Horizontal inset of the strip from the editor's content edges. Keeps the
// 0% / 100% handles (and the color swatch above the selected one) inside the
// inspector so they never clip / shift at the edges — ≥ the selected tab's
// half-width so the widest marker clears the content edge.
constexpr float kGradStripInsetX    = 16.0f;
// Stop-handle triangles. Unselected + selected share one ~equilateral
// proportion (W:H ≈ 7:6) so the selected tab reads as a scaled-up version of
// the unselected marker, not a different shape. Selected ≈ 1.4x the
// unselected (size + shine + pulse carry the selected state).
constexpr float kGradStopHandleH    = 17.0f;
constexpr float kGradStopHandleW    = 20.0f;
constexpr float kGradReadoutH       = 18.0f;
// Angle row holds the preset segmented control: EditorSize::segmentHeight pills inset by
// kGradPresetInset inside a well.
constexpr float kGradPresetInset    = EditorSpacing::s4;
constexpr float kGradAngleRowH      = EditorSize::segmentHeight + 2.0f * kGradPresetInset;  // 32
constexpr float kGradGapY           = 4.0f;
constexpr float kGradAngleDiscD     = 24.0f;
constexpr float kGradPresetChipW    = EditorSpacing::s32 + EditorSpacing::s8;  // 40: "270°" clears the pill ends
constexpr float kGradPresetChipGap  = EditorSpacing::s4;

// Selected-handle tab — rendered ABOVE the strip pointing DOWN at the
// selected stop's column. Same ~equilateral proportion as the unselected
// marker (W:H ≈ 7:6), ~1.4x larger; the field stroke + shine + focus-pulse
// distinguish the selected state.
constexpr float kGradTabW           = 28.0f;
constexpr float kGradTabH           = 24.0f;
constexpr float kGradTabGapAboveStrip = 2.0f;

// F33-1a — stops table. Read-only in this slice. Rendered below the strip + handle row.
// Header row ("Stops" + "+" button placeholder) + one row per stop. Field column widths
// sized for the 304-px inspector inner content area (~276 px available after content
// padding).
constexpr float kGradTableHeaderH   = 22.0f;
constexpr float kGradTableRowH      = 22.0f;
constexpr float kGradTableRowGap    = 2.0f;
// Relay B2 — column widths re-tokened to fit the 196 px inner row (kPickerPanelW 220 minus
// 2 × paddingCross 12). Hex is now a Fill child (absorbs slack); pos / opacity / swatch
// trimmed to the minimum that holds their content cleanly under Geist Mono.
constexpr float kGradTablePosW      = 32.0f;   // "100%" in Geist Mono
constexpr float kGradTableSwatchW   = 24.0f;
constexpr float kGradTableSwatchH   = 14.0f;
constexpr float kGradTableOpacityW  = 32.0f;   // "100%" in Geist Mono
constexpr float kGradTableMinusW    = 20.0f;
constexpr float kGradTableColGap    = 4.0f;
constexpr float kGradTablePlusW     = 18.0f;
// Breathing room between the gradient bar and the angle row (disc + degree
// buttons) so the bar doesn't crowd the controls below it.
constexpr float kGradBarAngleGap    = 12.0f;

// Card-style gradient editor (inspector cards, editor redesign). Same controls and hits as
// the editor above, drawn in the glass style: bar in a well, round stop knobs above it,
// presets as a full-width segmented control, quiet stop rows.
constexpr float kGradCardKnobD        = EditorSpacing::s12;      // stop knob (mockup 12)
constexpr float kGradCardKnobSelD     = EditorSize::sliderKnob;  // selected stop knob
// Band above the bar that holds the knobs; as tall as the selected knob.
constexpr float kGradCardKnobBandH    = kGradCardKnobSelD;
constexpr float kGradCardKnobGap      = EditorSpacing::s4;       // knob band to bar (mockup 3)
constexpr float kGradCardBarH         = EditorSize::fieldHeight;
// The bar sits in from the card's edges by the selected knob's radius, so a knob at
// 0 % or 100 % stays inside the card.
constexpr float kGradCardBarInsetX    = 0.5f * kGradCardKnobSelD;
constexpr float kGradCardHandleHalfW  = EditorSpacing::s12;      // knob hit: 24 px wide
constexpr float kGradCardSectionGap   = EditorSemantic::gapStandard;
constexpr float kGradCardRowH         = EditorSize::fieldHeight;
constexpr float kGradCardRowGap       = EditorSpacing::s4;
constexpr float kGradCardColGap       = EditorSemantic::gapTight;
constexpr float kGradCardPosW         = EditorSpacing::s32;      // "100%" (mockup 34)
constexpr float kGradCardOpacityW     = EditorSpacing::s32;
constexpr float kGradCardButtonD      = EditorSize::fieldHeight; // round + and - buttons
constexpr float kGradCardCheckerCell  = EditorSpacing::s4;       // checker under see-through color
constexpr float kGradCardDiscD        = EditorSize::fieldHeight; // angle disc (24)
constexpr float kGradCardDiscDotR     = EditorStroke::medium;    // disc center dot radius
// Faint white wash and edge for the selected stop row and the swatch rim (no accent color).
constexpr float kGradCardSelRowAlpha  = 0.06f;
constexpr float kGradCardSwatchEdgeA  = 0.18f;
constexpr float kGradCardBarEdgeA     = 0.14f;   // the gradient bar's hairline

// Small raised button (the stops table's + and -), glass style: a glass pill, brighter
// under the pointer; `accent` (selected) is the white active pill.
void RenderRaisedButton(const D2D1_RECT_F& rect, float cornerR,
                        bool accent, bool hovered, float fade)
{
    const EditorTheme& th = *g_editorTheme;
    const EditorGlassRecipe& g = accent  ? th.surfaceActive
                               : hovered ? th.surfacePillHover
                                         : th.surfacePill;
    Editor_DrawGlass(rect, cornerR, g, fade);
}
// Cursor-in-rect test for hover.
inline bool PtInGradRect(D2D1_POINT_2F p, const D2D1_RECT_F& r) {
    return p.x >= r.left && p.x <= r.right && p.y >= r.top && p.y <= r.bottom;
}

// Draw value-format text horizontally centered in `r` (g_fmtInspectorVal is
// leading-aligned; center for this draw and restore after so other leading
// draws are unaffected). Caller sets g_dynBrush color first.
void DrawCenteredVal(const wchar_t* s, UINT32 n, const D2D1_RECT_F& r) {
    g_fmtInspectorVal->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    g_rt->DrawTextW(s, n, g_fmtInspectorVal, r, g_dynBrush);
    g_fmtInspectorVal->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

// Compose a D2D gradient brush from a ColorSpec's stops + direction.
// Returns a brush the caller must Release(). Null on allocation failure
// (defensive — same posture as the other transient gradient sites in this
// TU). The brush is constructed in screen space across the strip rect
// horizontally; angle baking into the strip preview is approximate (the
// strip is a 1D representation regardless of authored angle — angle's
// real effect lives in the renderer, not the editor preview).
ID2D1LinearGradientBrush* MakeGradientStripBrush(const ColorSpec& src,
                                                 const D2D1_RECT_F& strip,
                                                 float fade)
{
    if (src.gradStops.empty()) return nullptr;
    std::vector<D2D1_GRADIENT_STOP> gs;
    gs.reserve(src.gradStops.size());
    for (const auto& s : src.gradStops) {
        D2D1_COLOR_F c = s.color;
        c.a *= fade;
        gs.push_back(D2D1::GradientStop(s.position, c));
    }
    ID2D1GradientStopCollection* stops = nullptr;
    g_rt->CreateGradientStopCollection(gs.data(), (UINT32)gs.size(), &stops);
    if (!stops) return nullptr;
    ID2D1LinearGradientBrush* b = nullptr;
    g_rt->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties({strip.left, 0}, {strip.right, 0}),
        stops, &b);
    stops->Release();
    return b;
}

// Render an UNSELECTED stop marker — a small downward-pointing triangle
// ABOVE the strip, tip pointing down at the stop's column (conventional
// gradient-editor look: markers sit above the bar, not on it). Neutral fill
// so the selected handle (larger, accent — RenderGradientSelectedTab)
// dominates. Mirrors the selected tab's orientation at a smaller size and
// the same gap above the strip, so all markers share a tip baseline.
// (Functional shape + placement; final styling polish is Part 2.)
void RenderGradientStopHandle(float xCenter, float stripTop, float fade)
{
    const float w = kGradStopHandleW;
    const float h = kGradStopHandleH;
    const float yTop    = stripTop - kGradTabGapAboveStrip - h;
    const float yBottom = stripTop - kGradTabGapAboveStrip;  // downward tip
    ID2D1Factory* fac = nullptr;
    g_rt->GetFactory(&fac);
    if (!fac) return;
    ID2D1PathGeometry* path = nullptr;
    if (FAILED(fac->CreatePathGeometry(&path)) || !path) {
        fac->Release();
        return;
    }
    ID2D1GeometrySink* sink = nullptr;
    if (SUCCEEDED(path->Open(&sink)) && sink) {
        // top-left → top-right → bottom-center pointer (points down at strip)
        sink->BeginFigure({xCenter - w * 0.5f, yTop},
                          D2D1_FIGURE_BEGIN_FILLED);
        D2D1_POINT_2F pts[2] = {
            {xCenter + w * 0.5f, yTop},
            {xCenter,            yBottom},
        };
        sink->AddLines(pts, 2);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        sink->Release();
    }
    // Raised/embossed depth — base fill + REVERSED field gradient (light top
    // → dark bottom), the same flip the GRID matrix dots use to read as
    // raised buttons rather than recessed fields. Neutral; the selected tab
    // carries the accent + pulse.
    D2D1_COLOR_F base = kInsFieldBaseFill; base.a *= fade;
    g_dynBrush->SetColor(base);
    g_rt->FillGeometry(path, g_dynBrush);
    D2D1_COLOR_F gLight = kInsFieldGradBotEnabled; gLight.a *= fade;  // #666
    D2D1_COLOR_F gDark  = kInsFieldGradTopEnabled; gDark.a  *= fade;  // #141414
    ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(
        {xCenter, yTop}, {xCenter, yBottom}, gLight, gDark);
    if (grad) { g_rt->FillGeometry(path, grad); grad->Release(); }
    // Layer A perimeter (field stroke vocabulary), dim.
    D2D1_COLOR_F edge = kInsFieldStrokeEnabled; edge.a *= fade;
    g_dynBrush->SetColor(edge);
    g_rt->DrawGeometry(path, g_dynBrush, kInsFieldStrokeWidth);
    path->Release();
    fac->Release();
}

// Selected-handle tab — larger downward triangle ABOVE the strip at the selected stop's
// column. P2-S2b: same raised depth gradient as the unselected handles, but the light stop
// AND the accent outline pulse-brighten on the field focus-pulse (selection = focus), so
// the selected handle "breathes" like a focused inspector field. Accent outline keys it to
// the field family's focused state.
void RenderGradientSelectedTab(float xCenter, float stripTop, float fade)
{
    const float w = kGradTabW;
    const float h = kGradTabH;
    const float yTop    = stripTop - kGradTabGapAboveStrip - h;
    const float yBottom = stripTop - kGradTabGapAboveStrip;

    ID2D1Factory* fac = nullptr;
    g_rt->GetFactory(&fac);
    if (!fac) return;
    ID2D1PathGeometry* path = nullptr;
    if (FAILED(fac->CreatePathGeometry(&path)) || !path) {
        fac->Release();
        return;
    }
    ID2D1GeometrySink* sink = nullptr;
    if (SUCCEEDED(path->Open(&sink)) && sink) {
        // Tab outline: top-left corner → top-right corner → bottom-center
        // pointer. Filled triangle that visually "points" at the stop's
        // column on the strip.
        sink->BeginFigure({xCenter - w * 0.5f, yTop},
                          D2D1_FIGURE_BEGIN_FILLED);
        D2D1_POINT_2F pts[2] = {
            {xCenter + w * 0.5f, yTop},
            {xCenter,            yBottom},
        };
        sink->AddLines(pts, 2);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        sink->Release();
    }

    const float pulse = Editor_Field_FocusPulse();  // 1.0 .. 1.0+amp

    // Raised depth (base + reversed gradient), with the LIGHT stop pulse-
    // brightened — the focused-field breath, mapped onto the handle fill.
    D2D1_COLOR_F base = kInsFieldBaseFill; base.a *= fade;
    g_dynBrush->SetColor(base);
    g_rt->FillGeometry(path, g_dynBrush);
    D2D1_COLOR_F gLight = kInsFieldGradBotEnabled;
    gLight.r = std::min(1.0f, gLight.r * pulse);
    gLight.g = std::min(1.0f, gLight.g * pulse);
    gLight.b = std::min(1.0f, gLight.b * pulse);
    gLight.a *= fade;
    D2D1_COLOR_F gDark = kInsFieldGradTopEnabled; gDark.a *= fade;
    ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(
        {xCenter, yTop}, {xCenter, yBottom}, gLight, gDark);
    if (grad) { g_rt->FillGeometry(path, grad); grad->Release(); }

    // Same outline + shine as a focused text field, applied to the triangle:
    // Layer A flat perimeter (kInsFieldStrokeEnabled), then Layer B — the
    // shiny top-edge highlight (trans → bright center → trans, pulse-
    // brightened), clipped to a thin band along the triangle's top edge.
    D2D1_COLOR_F edge = kInsFieldStrokeEnabled; edge.a *= fade;
    g_dynBrush->SetColor(edge);
    g_rt->DrawGeometry(path, g_dynBrush, kInsFieldStrokeWidth);

    D2D1_COLOR_F centerCol = kInsFieldTopHighlightCenter;
    centerCol.r = std::min(1.0f, centerCol.r * pulse);
    centerCol.g = std::min(1.0f, centerCol.g * pulse);
    centerCol.b = std::min(1.0f, centerCol.b * pulse);
    const D2D1_COLOR_F shineCenter = {centerCol.r, centerCol.g, centerCol.b, fade};
    const D2D1_COLOR_F shineEdge   = {centerCol.r, centerCol.g, centerCol.b, 0.0f};
    D2D1_GRADIENT_STOP shineStops[3] = {
        {0.0f, shineEdge}, {0.5f, shineCenter}, {1.0f, shineEdge},
    };
    ID2D1GradientStopCollection* sc = nullptr;
    if (SUCCEEDED(g_rt->CreateGradientStopCollection(shineStops, 3, &sc)) && sc) {
        ID2D1LinearGradientBrush* shine = nullptr;
        g_rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(
                {xCenter - w * 0.5f, yTop}, {xCenter + w * 0.5f, yTop}),
            sc, &shine);
        if (shine) {
            const D2D1_RECT_F topClip = {
                xCenter - w * 0.5f, yTop,
                xCenter + w * 0.5f, yTop + kInsFieldTopHighlightBand
            };
            g_rt->PushAxisAlignedClip(topClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            g_rt->DrawGeometry(path, shine, kInsFieldTopHighlightThickness);
            g_rt->PopAxisAlignedClip();
            shine->Release();
        }
        sc->Release();
    }

    path->Release();
    fac->Release();
}

// Angle disc — small circle with a line from center pointing in the
// direction of `angle` (in degrees per CSS / ZoneConfig convention:
// 0 = up, 90 = right, 180 = down, 270 = left).
void RenderGradientAngleDisc(const D2D1_RECT_F& cell, float angleDeg,
                             float fade)
{
    const float cx = (cell.left + cell.right) * 0.5f;
    const float cy = (cell.top  + cell.bottom) * 0.5f;
    const float r  = kGradAngleDiscD * 0.5f - 2.0f;

    // P2-S2c: the disc wears the inspector field's RECESSED look, on a circle — base fill +
    // vertical depth gradient (dark top → light bottom, the recessed "you act on it"
    // direction, NOT the raised handle flip) + Layer A perimeter + a Layer B top-arc shine.
    // Static (no focus-pulse — the disc is a persistent control, not a focusable field).
    const D2D1_ELLIPSE disc = {{cx, cy}, r, r};

    D2D1_COLOR_F base = kInsFieldBaseFill; base.a *= fade;
    g_dynBrush->SetColor(base);
    g_rt->FillEllipse(disc, g_dynBrush);

    D2D1_COLOR_F gTop = kInsFieldGradTopEnabled; gTop.a *= fade;  // dark (top)
    D2D1_COLOR_F gBot = kInsFieldGradBotEnabled; gBot.a *= fade;  // light (bottom)
    ID2D1LinearGradientBrush* depth = MakeAlphaRampBrush(
        {cx, cy - r}, {cx, cy + r}, gTop, gBot);
    if (depth) { g_rt->FillEllipse(disc, depth); depth->Release(); }

    // Layer A perimeter.
    D2D1_COLOR_F edge = kInsFieldStrokeEnabled; edge.a *= fade;
    g_dynBrush->SetColor(edge);
    g_rt->DrawEllipse(disc, g_dynBrush, kInsFieldStrokeWidth);

    // Layer B — top-arc shine (trans → bright → trans across the width, clipped to a thin
    // band at the disc top so only the top arc lights).
    const D2D1_COLOR_F shineCtr  = {kInsFieldTopHighlightCenter.r,
                                    kInsFieldTopHighlightCenter.g,
                                    kInsFieldTopHighlightCenter.b, fade};
    const D2D1_COLOR_F shineEdge = {shineCtr.r, shineCtr.g, shineCtr.b, 0.0f};
    D2D1_GRADIENT_STOP shineStops[3] = {
        {0.0f, shineEdge}, {0.5f, shineCtr}, {1.0f, shineEdge},
    };
    ID2D1GradientStopCollection* sc = nullptr;
    if (SUCCEEDED(g_rt->CreateGradientStopCollection(shineStops, 3, &sc)) && sc) {
        ID2D1LinearGradientBrush* shine = nullptr;
        g_rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({cx - r, cy - r}, {cx + r, cy - r}),
            sc, &shine);
        if (shine) {
            const D2D1_RECT_F topClip = {cx - r, cy - r,
                                          cx + r, cy - r + kInsFieldTopHighlightBand};
            g_rt->PushAxisAlignedClip(topClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            g_rt->DrawEllipse(disc, shine, kInsFieldTopHighlightThickness);
            g_rt->PopAxisAlignedClip();
            shine->Release();
        }
        sc->Release();
    }

    // Direction line. CSS angle convention: 0 = bottom→top (so the
    // line points UP at 0°), 90 = left→right (points RIGHT), 180 =
    // top→bottom (points DOWN), 270 = right→left (points LEFT).
    // Convert to standard math angle: theta = (angleDeg - 90) in
    // degrees, then radians; sin/cos give (x, y) of the line end.
    const float th  = ((angleDeg - 90.0f) * 3.14159265f) / 180.0f;
    const float ex  = cx + std::cos(th) * (r - 3.0f);
    const float ey  = cy + std::sin(th) * (r - 3.0f);
    D2D1_COLOR_F line = g_editorTheme->inspectorAccent;
    line.a *= fade;
    g_dynBrush->SetColor(line);
    g_rt->DrawLine({cx, cy}, {ex, ey}, g_dynBrush, 1.5f);
    // Center dot for the rotary axis.
    g_rt->FillEllipse({{cx, cy}, 2.0f, 2.0f}, g_dynBrush);
}

// Preset chip — small rounded rect with the angle value as text.
// "Active" when the chip's angle matches the current angle.
void RenderGradientPresetChip(const D2D1_RECT_F& chip, int angle,
                              bool active, bool hovered, float fade)
{
    // Glass segment (the caller draws the well around all four): raised when it matches
    // the current angle, a faint pill under the pointer. Label centered.
    const float hoverT = hovered ? 1.0f : 0.0f;
    Editor_DrawSegment(chip, active, hoverT, fade, *g_editorTheme);

    wchar_t label[12];
    swprintf_s(label, L"%d°", angle);
    g_dynBrush->SetColor(Editor_SegmentLabelColor(active, hoverT, fade, *g_editorTheme));
    DrawCenteredVal(label, (UINT32)wcslen(label), chip);
}

// F33-1a — stops table read-only render. Each row corresponds to one stop in
// src.gradStops[], sorted ascending by position. The `selectedRowIdx` parameter is the row
// to render with the highlighted background (F33-1a hardcodes 0 for the visual-review demo;
// F33-1b will replace with click-driven selection state).
//
// Per-row field layout (left → right):
//   position % | swatch | hex (6-digit, RGB only — opacity is its
//                              own column per gate decision D-α)
//                 | opacity % | minus button
// Header row above all rows: "Stops" label + "+" button at right edge.
//
// All fields render in DISPLAY state (no edit capture, no commit dispatch). The "+" button
// and minus buttons render as visual placeholders only. F33-1b wires interaction.
//
// Returns the total height consumed (header + all rows + gap between rows). Caller advances
// its vertical cursor by this much.
float RenderGradientStopsTable(const D2D1_RECT_F& outer,
                                const ColorSpec& src,
                                int selectedRowIdx,
                                float fade,
                                D2D1_POINT_2F mouse,
                                GradientEditorHitLayout* outHits)
{
    if (!g_rt || !g_dynBrush || !g_fmtInspectorVal || !g_editorTheme) return 0.0f;
    if (src.gradStops.empty()) return 0.0f;

    const float left  = outer.left;
    const float right = outer.right;
    float cy = outer.top;

    // ── Header row: "Stops" + "+" button ──
    {
        const D2D1_RECT_F hdr = {left, cy, right, cy + kGradTableHeaderH};
        // "+" add button at right edge — raised matrix-dot button, centered glyph.
        const D2D1_RECT_F plus = {hdr.right - kGradTablePlusW,
                                   hdr.top + 2.0f,
                                   hdr.right,
                                   hdr.bottom - 2.0f};
        // "Stops" label, left-aligned, vertically centered to the + button
        // (same top/bottom band) so the two sit on a shared baseline.
        D2D1_COLOR_F labelCol = g_editorTheme->inspectorKey;
        labelCol.a *= fade;
        g_dynBrush->SetColor(labelCol);
        const D2D1_RECT_F labelRect = {hdr.left, plus.top,
                                        hdr.left + 60.0f, plus.bottom};
        g_rt->DrawTextW(L"Stops", 5, g_fmtInspectorVal, labelRect, g_dynBrush);

        RenderRaisedButton(plus, EditorRadius::swatch, /*accent=*/false,
                           /*hovered=*/PtInGradRect(mouse, plus), fade);
        D2D1_COLOR_F plusFg = g_editorTheme->textMuted;
        plusFg.a *= fade;
        g_dynBrush->SetColor(plusFg);
        DrawCenteredVal(L"+", 1, plus);

        if (outHits) {
            outHits->addButton = plus;
            outHits->hasAdd    = true;
        }
    }
    cy += kGradTableHeaderH + kGradTableRowGap;

    // Relay B2 Pass-1 — scroll cap. Render only the kStopsTableMaxVisible-tall band; rows
    // past the band stay in editingSpec but render off-band (clip hides them). Scrollbar on
    // the right edge reserves kStopsScrollbarW + kStopsScrollbarGap of row width when the
    // table is scrollable.
    const int   N            = (int)src.gradStops.size();
    const bool  scrollable   = N > kStopsTableMaxVisible;
    const float scrollResv   = scrollable
        ? (kStopsScrollbarW + kStopsScrollbarGap) : 0.0f;
    const float rowRight     = right - scrollResv;
    const float rowStep      = kGradTableRowH + kGradTableRowGap;
    const float bandTop      = cy;
    const float visibleRows  = (float)((N < kStopsTableMaxVisible)
                                        ? N : kStopsTableMaxVisible);
    const float bandHeight   = visibleRows > 0.0f
        ? (visibleRows * rowStep - kGradTableRowGap) : 0.0f;
    const float bandBottom   = bandTop + bandHeight;
    // Clamp scroll offset before rendering; max scroll = N - cap.
    const float maxScroll    = (float)std::max(0, N - kStopsTableMaxVisible);
    if (s_picker.stopsScrollRows < 0.0f) s_picker.stopsScrollRows = 0.0f;
    if (s_picker.stopsScrollRows > maxScroll)
        s_picker.stopsScrollRows = maxScroll;
    const float scrollOffsetY = s_picker.stopsScrollRows * rowStep;

    // Push clip so rows scrolled off-band don't paint past the cap.
    g_rt->PushAxisAlignedClip(
        D2D1_RECT_F{left, bandTop, right, bandBottom},
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // ── Row build: iterate stops in their stored order (already sorted
    //               by position from ParseColorSpec / drag commits). ──
    for (int i = 0; i < (int)src.gradStops.size(); ++i) {
        const auto& s = src.gradStops[(size_t)i];
        // Row Y derived from band top + index, minus scroll offset.
        const float rowTop    = bandTop + (float)i * rowStep - scrollOffsetY;
        const float rowBottom = rowTop + kGradTableRowH;
        // Skip rendering rows fully outside the visible band — clip
        // would hide them anyway, but skipping saves work.
        const bool rowVisible =
            (rowBottom > bandTop) && (rowTop < bandBottom);
        const D2D1_RECT_F row = {left, rowTop, rowRight, rowBottom};

        // Off-band rows: zero the hit rects so the dispatcher's
        // hit-test misses them. Render is skipped (clip would hide it
        // anyway, but skipping saves the column walk + the draws).
        if (!rowVisible) {
            if (outHits && i < (int)outHits->stops.size()) {
                outHits->stops[(size_t)i].row    = {0,0,0,0};
                outHits->stops[(size_t)i].swatch = {0,0,0,0};
                outHits->stops[(size_t)i].minus  = {0,0,0,0};
            }
            continue;
        }

        if (outHits && i < (int)outHits->stops.size())
            outHits->stops[(size_t)i].row = row;

        // Selected-row highlight: subtle cyan tint behind the row.
        if (i == selectedRowIdx) {
            D2D1_COLOR_F hi = g_editorTheme->inspectorAccent;
            hi.a *= fade * 0.18f;  // subtle — readable text on top
            g_dynBrush->SetColor(hi);
            const D2D1_ROUNDED_RECT hiRR = {row, 3.0f, 3.0f};
            g_rt->FillRoundedRectangle(hiRR, g_dynBrush);
        }

        // Relay B2 — per-row column layout runs through a chrome HStack walk (was:
        // hand-summed colX cursor that overshot the 196 px budget by 32 px and truncated
        // the opacity column). Children:
        //   row.pos      Fixed (kGradTablePosW)
        //   row.swatch   Fixed (kGradTableSwatchW)
        //   row.hex      Fill  (absorbs slack — hex display is the
        //                       widest variable cell)
        //   row.opacity  Fixed (kGradTableOpacityW)
        //   row.minus    Fixed (kGradTableMinusW)
        // Gap = kGradTableColGap. The render code reads RectByName for each column;
        // per-cell visual centering / vertical inset stays inside the cell's published
        // rect. — per-row column layout via Clay (horizontal). Safe to re-Begin Clay here:
        // the picker column's rects were already captured into s_lastLayout /
        // s_gradEditorRect before this render runs.
        Editor_Clay_Begin(row);
        CLAY({ .id = CLAY_ID("stopRow"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_GROW() },
                           .childGap = (uint16_t)kGradTableColGap,
                           .layoutDirection = CLAY_LEFT_TO_RIGHT } }) {
            CLAY({ .id = CLAY_ID("row.pos"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradTablePosW),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("row.swatch"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradTableSwatchW),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("row.hex"),  // absorbs slack — widest variable cell
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("row.opacity"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradTableOpacityW),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("row.minus"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradTableMinusW),
                                           .height = CLAY_SIZING_GROW() } } }) {}
        }
        Editor_Clay_End();
        const D2D1_RECT_F posR    = Editor_Clay_RectById("row.pos");
        const D2D1_RECT_F swCell  = Editor_Clay_RectById("row.swatch");
        const D2D1_RECT_F hexR    = Editor_Clay_RectById("row.hex");
        const D2D1_RECT_F opR     = Editor_Clay_RectById("row.opacity");
        const D2D1_RECT_F minusR  = Editor_Clay_RectById("row.minus");

        // (a) Position percent. e.g. "35%". Cell is "row.pos".
        {
            wchar_t buf[16];
            swprintf_s(buf, L"%.0f%%", std::clamp(s.position, 0.0f, 1.0f) * 100.0f);
            D2D1_COLOR_F posCol = (i == selectedRowIdx)
                                    ? g_editorTheme->textPrimary
                                    : g_editorTheme->inspectorValue;
            posCol.a *= fade;
            g_dynBrush->SetColor(posCol);
            DrawCenteredVal(buf, (UINT32)wcslen(buf), posR);
            // posCell UNPUBLISHED per the design — readout text only,
            // no GestureRegion consumer.
        }

        // (b) Color swatch. Vertically centered inside the swCell rect;
        //     swatch height is kGradTableSwatchH (smaller than row).
        {
            const float vPad =
                (kGradTableRowH - kGradTableSwatchH) * 0.5f;
            const D2D1_RECT_F sw = {
                swCell.left,
                swCell.top    + vPad,
                swCell.right,
                swCell.bottom - vPad
            };
            // Two-tone checker backdrop so alpha < 1.0 reads visibly.
            D2D1_COLOR_F lo = kGradCheckerLo; lo.a *= fade;
            g_dynBrush->SetColor(lo);
            g_rt->FillRectangle(sw, g_dynBrush);
            D2D1_COLOR_F hi = kGradCheckerHi; hi.a *= fade;
            g_dynBrush->SetColor(hi);
            const float hw = (sw.right - sw.left) * 0.5f;
            const float hh = (sw.bottom - sw.top) * 0.5f;
            const D2D1_RECT_F tl = {sw.left, sw.top, sw.left + hw, sw.top + hh};
            const D2D1_RECT_F br = {sw.left + hw, sw.top + hh, sw.right, sw.bottom};
            g_rt->FillRectangle(tl, g_dynBrush);
            g_rt->FillRectangle(br, g_dynBrush);
            // Actual stop color on top.
            D2D1_COLOR_F sCol = s.color;
            sCol.a *= fade;
            g_dynBrush->SetColor(sCol);
            const D2D1_ROUNDED_RECT swRR = {sw, 2.0f, 2.0f};
            g_rt->FillRoundedRectangle(swRR, g_dynBrush);
            // Subtle outline.
            D2D1_COLOR_F edge = g_editorTheme->textMuted;
            edge.a *= fade * 0.4f;
            g_dynBrush->SetColor(edge);
            g_rt->DrawRoundedRectangle(swRR, g_dynBrush, 0.5f);
            if (outHits && i < (int)outHits->stops.size())
                outHits->stops[(size_t)i].swatch = sw;
        }

        // (c) Hex (6-digit, RGB only — alpha lives in its own column).
        //     Fill column absorbs the row's remaining width; never
        //     truncates under the new HStack walk.
        {
            auto byteOf = [](float f) -> int {
                const float v = std::clamp(f, 0.0f, 1.0f);
                return (int)std::lround(v * 255.0f);
            };
            wchar_t hexBuf[10];
            swprintf_s(hexBuf, L"#%02X%02X%02X",
                       byteOf(s.color.r), byteOf(s.color.g), byteOf(s.color.b));
            D2D1_COLOR_F hexCol = (i == selectedRowIdx)
                                    ? g_editorTheme->textPrimary
                                    : g_editorTheme->inspectorValue;
            hexCol.a *= fade;
            g_dynBrush->SetColor(hexCol);
            IDWriteTextFormat* const hexFmt =
                g_fmtHexMono ? g_fmtHexMono : g_fmtInspectorVal;
            g_rt->DrawTextW(hexBuf, (UINT32)wcslen(hexBuf), hexFmt,
                            hexR, g_dynBrush);
        }

        // (d) Opacity percent. Cell is "row.opacity".
        {
            wchar_t buf[16];
            const float pct = std::clamp(s.color.a, 0.0f, 1.0f) * 100.0f;
            swprintf_s(buf, L"%.0f%%", pct);
            D2D1_COLOR_F opCol = (i == selectedRowIdx)
                                    ? g_editorTheme->textPrimary
                                    : g_editorTheme->inspectorValue;
            opCol.a *= fade;
            g_dynBrush->SetColor(opCol);
            DrawCenteredVal(buf, (UINT32)wcslen(buf), opR);
            // opacityCell UNPUBLISHED per the design.
        }

        // (e) Minus button. Vertical inset stays inside the cell.
        {
            const D2D1_RECT_F minus = {minusR.left,
                                        minusR.top    + 2.0f,
                                        minusR.right,
                                        minusR.bottom - 2.0f};
            RenderRaisedButton(minus, EditorRadius::swatch, /*accent=*/false,
                               /*hovered=*/PtInGradRect(mouse, minus), fade);
            D2D1_COLOR_F minusFg = g_editorTheme->textMuted;
            minusFg.a *= fade;
            g_dynBrush->SetColor(minusFg);
            DrawCenteredVal(L"−", 1, minus);
            if (outHits && i < (int)outHits->stops.size())
                outHits->stops[(size_t)i].minus = minus;
        }

        // No cy advance: row Y comes from i * rowStep, not a cursor.
    }

    g_rt->PopAxisAlignedClip();
    cy = bandBottom;

    // Relay B2 Pass-1 — scrollbar (right edge of table). Renders only when N >
    // kStopsTableMaxVisible; track + thumb sized by (visible / total) ratio; thumb position
    // by (scrollRows / maxScroll). Published as outHits->scrollbarThumb for the gesture
    // region "stops.scrollbar.thumb" — drag-to-scroll.
    if (scrollable && outHits) {
        const float trackLeft   = rowRight + kStopsScrollbarGap;
        const float trackRight  = trackLeft + kStopsScrollbarW;
        const D2D1_RECT_F track = {trackLeft, bandTop,
                                    trackRight, bandBottom};
        // Track background — subtle muted fill.
        D2D1_COLOR_F trackCol = g_editorTheme->textMuted;
        trackCol.a *= fade * 0.18f;
        g_dynBrush->SetColor(trackCol);
        const D2D1_ROUNDED_RECT trackRR = {track, kStopsScrollbarW * 0.5f,
                                            kStopsScrollbarW * 0.5f};
        g_rt->FillRoundedRectangle(trackRR, g_dynBrush);

        // Thumb.
        const float trackH    = track.bottom - track.top;
        const float ratio     = (float)kStopsTableMaxVisible / (float)N;
        const float thumbH    =
            std::max(kStopsScrollbarW * 1.5f, trackH * ratio);
        const float maxThumbY = trackH - thumbH;
        const float thumbY    = (maxScroll > 0.0f)
            ? (s_picker.stopsScrollRows / maxScroll) * maxThumbY : 0.0f;
        const D2D1_RECT_F thumb = {trackLeft, track.top + thumbY,
                                    trackRight, track.top + thumbY + thumbH};
        D2D1_COLOR_F thumbCol = g_editorTheme->textPrimary;
        thumbCol.a *= fade * 0.55f;
        g_dynBrush->SetColor(thumbCol);
        const D2D1_ROUNDED_RECT thumbRR = {thumb, kStopsScrollbarW * 0.5f,
                                            kStopsScrollbarW * 0.5f};
        g_rt->FillRoundedRectangle(thumbRR, g_dynBrush);

        outHits->scrollbarTrack       = track;
        outHits->scrollbarThumb       = thumb;
        outHits->hasScrollbar         = true;
    }

    // When the user is actively dragging a row (rowReorderActive set), draw a horizontal
    // accent line at the boundary corresponding to s_picker.rowReorderDropSlot ∈ [0, N].
    // Slot 0 = above row 0; slot k (1..N-1) = between rows k-1 and k; slot N = below the
    // last row. Cheaper than ghost-row-follow (no additional row render; just a single 2 px
    // rectangle).
    if (s_picker.rowReorderActive && outHits &&
        !outHits->stops.empty())
    {
        const int slot = s_picker.rowReorderDropSlot;
        const int N    = (int)outHits->stops.size();
        if (slot >= 0 && slot <= N) {
            float lineY;
            if (slot <= 0) {
                lineY = outHits->stops[0].row.top - 1.0f;
            } else if (slot >= N) {
                lineY = outHits->stops[(size_t)(N - 1)].row.bottom + 1.0f;
            } else {
                lineY = (outHits->stops[(size_t)(slot - 1)].row.bottom +
                          outHits->stops[(size_t)slot].row.top) * 0.5f;
            }
            D2D1_COLOR_F lineCol = g_editorTheme->inspectorAccent;
            lineCol.a *= fade;
            g_dynBrush->SetColor(lineCol);
            const float lineL = outHits->stops[0].row.left;
            const float lineR = outHits->stops[0].row.right;
            const D2D1_RECT_F lineRect = {lineL, lineY - 1.0f,
                                           lineR, lineY + 1.0f};
            g_rt->FillRectangle(lineRect, g_dynBrush);
        }
    }

    return cy - outer.top;
}

// ─── Card-style gradient editor helpers ─────────────────────────────────────

inline bool PtInRoundedRect(float x, float y, const D2D1_RECT_F& r, float rad) {
    if (x < r.left || x > r.right || y < r.top || y > r.bottom) return false;
    const float cx = std::clamp(x, r.left + rad, r.right - rad);
    const float cy = std::clamp(y, r.top + rad, r.bottom - rad);
    const float dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= rad * rad;
}

// Checker under see-through color, kept inside a rounded rect without a clip layer: a dark
// rounded fill, then the light cells that lie wholly inside the shape.
void FillCheckerRounded(const D2D1_RECT_F& r, float rad, float fade) {
    D2D1_COLOR_F lo = kGradCheckerLo; lo.a *= fade;
    g_dynBrush->SetColor(lo);
    g_rt->FillRoundedRectangle({r, rad, rad}, g_dynBrush);
    D2D1_COLOR_F hi = kGradCheckerHi; hi.a *= fade;
    g_dynBrush->SetColor(hi);
    const float c = kGradCardCheckerCell;
    int row = 0;
    for (float y = r.top; y + c <= r.bottom + 0.01f; y += c, ++row) {
        int col = 0;
        for (float x = r.left; x + c <= r.right + 0.01f; x += c, ++col) {
            if (((row + col) & 1) == 0) continue;
            if (!PtInRoundedRect(x,     y,     r, rad) ||
                !PtInRoundedRect(x + c, y,     r, rad) ||
                !PtInRoundedRect(x,     y + c, r, rad) ||
                !PtInRoundedRect(x + c, y + c, r, rad)) continue;
            g_rt->FillRectangle({x, y, x + c, y + c}, g_dynBrush);
        }
    }
}

// One line of text in `r`, vertically centered, with the given alignment. `tnum` turns on
// tabular figures so percent columns line up.
void DrawCardText(const wchar_t* s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r,
                  DWRITE_TEXT_ALIGNMENT align, bool tnum, D2D1_COLOR_F color)
{
    if (!fmt || !g_dw) return;
    const UINT32 n = (UINT32)wcslen(s);
    IDWriteTextLayout* tl = nullptr;
    if (FAILED(g_dw->CreateTextLayout(s, n, fmt, r.right - r.left, r.bottom - r.top, &tl))
        || !tl) return;
    tl->SetTextAlignment(align);
    tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (tnum && g_typoTnum) tl->SetTypography(g_typoTnum, DWRITE_TEXT_RANGE{0, n});
    g_dynBrush->SetColor(color);
    g_rt->DrawTextLayout({r.left, r.top}, tl, g_dynBrush);
    tl->Release();
}

// Gradient (or solid) bar in a sunk pill well: the well's base, a checker if any color is
// see-through, the color, then the well's inner shadow and edges over it.
void RenderGradientCardBar(const D2D1_RECT_F& bar, const ColorSpec& src, float fade) {
    const EditorTheme& th = *g_editorTheme;
    const float rad = Editor_PillRadius(bar);
    Editor_DrawWell(bar, rad, th.surfaceWell, fade);

    bool seeThrough = false;
    if (src.isGradient) {
        for (const auto& s : src.gradStops) if (s.color.a < 1.0f) { seeThrough = true; break; }
    } else {
        seeThrough = src.solid.a < 1.0f;
    }
    if (seeThrough) FillCheckerRounded(bar, rad, fade);

    ID2D1LinearGradientBrush* gb =
        (src.isGradient && !src.gradStops.empty()) ? MakeGradientStripBrush(src, bar, fade)
                                                   : nullptr;
    if (gb) {
        g_rt->FillRoundedRectangle({bar, rad, rad}, gb);
        gb->Release();
    } else {
        D2D1_COLOR_F c = (src.isGradient && !src.gradStops.empty())
                             ? src.gradStops[0].color : src.solid;
        c.a *= fade;
        g_dynBrush->SetColor(c);
        g_rt->FillRoundedRectangle({bar, rad, rad}, g_dynBrush);
    }

    // Second pass: shadow and edges only (zero-alpha fill and bottom light are skipped).
    EditorWellRecipe over = th.surfaceWell;
    over.fill.a             = 0.0f;
    over.outerBottomLight.a = 0.0f;
    Editor_DrawWell(bar, rad, over, fade);

    // A faint hairline all round, so a dark gradient still shows where the bar ends (the
    // same edge the stop swatches have).
    const float h = 0.5f * EditorStroke::hairline;
    g_dynBrush->SetColor(Hex(0xFFFFFF, kGradCardBarEdgeA * fade));
    g_rt->DrawRoundedRectangle(
        {{bar.left + h, bar.top + h, bar.right - h, bar.bottom - h}, rad - h, rad - h},
        g_dynBrush, EditorStroke::hairline);
}

// Angle disc in the glass style: a small round well with a light pointer (0 = up,
// 90 = right, as RenderGradientAngleDisc).
void RenderGradientCardDisc(const D2D1_RECT_F& cell, float angleDeg, float fade) {
    const EditorTheme& th = *g_editorTheme;
    const float cx = (cell.left + cell.right) * 0.5f;
    const float cy = (cell.top + cell.bottom) * 0.5f;
    const float r  = kGradCardDiscD * 0.5f;
    const D2D1_RECT_F disc = {cx - r, cy - r, cx + r, cy + r};
    Editor_DrawWell(disc, r, th.surfaceWell, fade);

    const float t  = ((angleDeg - 90.0f) * 3.14159265f) / 180.0f;
    const float len = r - EditorSpacing::s4;
    D2D1_COLOR_F line = th.textPrimary; line.a *= fade;
    g_dynBrush->SetColor(line);
    g_rt->DrawLine({cx, cy}, {cx + std::cos(t) * len, cy + std::sin(t) * len},
                   g_dynBrush, EditorStroke::thin);
    g_rt->FillEllipse({{cx, cy}, kGradCardDiscDotR, kGradCardDiscDotR}, g_dynBrush);
}

// Small round + / - button. `alwaysPill` draws the glass pill at rest (the + button);
// otherwise only the glyph shows until the pointer is over it (the quiet - button).
void RenderGradientCardButton(const D2D1_RECT_F& r, const wchar_t* glyph,
                              bool alwaysPill, bool hovered, float fade)
{
    const EditorTheme& th = *g_editorTheme;
    const float rad = Editor_PillRadius(r);
    if (hovered)         Editor_DrawGlass(r, rad, th.surfacePillHover, fade);
    else if (alwaysPill) Editor_DrawGlass(r, rad, th.surfacePill, fade);
    D2D1_COLOR_F fg = hovered ? th.textPrimary : th.textMuted;
    fg.a *= fade;
    g_dynBrush->SetColor(fg);
    DrawCenteredVal(glyph, (UINT32)wcslen(glyph), r);
}

// Stops list for the card editor: "Stops" label with a round + at its right, then one row
// per stop (position | swatch | hex | opacity | -), at most kStopsTableMaxVisible rows
// with a scrollbar past that. Fills the same per-stop hits as RenderGradientStopsTable.
void RenderGradientCardStops(const D2D1_RECT_F& outer, const ColorSpec& src,
                             int selectedRowIdx, float fade, D2D1_POINT_2F mouse,
                             GradientEditorHitLayout* outHits)
{
    const EditorTheme& th = *g_editorTheme;
    const float left  = outer.left;
    const float right = outer.right;
    float cy = outer.top;

    // Header: label + round "+".
    {
        const D2D1_RECT_F hdr = {left, cy, right, cy + kGradCardRowH};
        Editor_Clay_Begin(hdr);
        CLAY({ .id = CLAY_ID("cardStops.hdr"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_GROW() },
                           .childGap = (uint16_t)kGradCardColGap,
                           .layoutDirection = CLAY_LEFT_TO_RIGHT } }) {
            CLAY({ .id = CLAY_ID("cardStops.label"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("cardStops.add"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradCardButtonD),
                                           .height = CLAY_SIZING_GROW() } } }) {}
        }
        Editor_Clay_End();
        const D2D1_RECT_F labelR = Editor_Clay_RectById("cardStops.label");
        const D2D1_RECT_F plus   = Editor_Clay_RectById("cardStops.add");
        D2D1_COLOR_F labelCol = th.textMuted; labelCol.a *= fade;
        DrawCardText(L"Stops", g_fmtInspectorVal, labelR, DWRITE_TEXT_ALIGNMENT_LEADING,
                     false, labelCol);
        RenderGradientCardButton(plus, L"+", /*alwaysPill=*/true,
                                 PtInGradRect(mouse, plus), fade);
        if (outHits) {
            outHits->addButton = plus;
            outHits->hasAdd    = true;
        }
    }
    cy += kGradCardRowH;

    const int N = (int)src.gradStops.size();
    if (N <= 0) return;
    cy += kGradCardRowGap;

    const bool  scrollable  = N > kStopsTableMaxVisible;
    const float scrollResv  = scrollable ? (kStopsScrollbarW + kStopsScrollbarGap) : 0.0f;
    const float rowRight    = right - scrollResv;
    const float rowStep     = kGradCardRowH + kGradCardRowGap;
    const int   visible     = std::min(N, kStopsTableMaxVisible);
    const float bandTop     = cy;
    const float bandBottom  = bandTop + (float)visible * rowStep - kGradCardRowGap;
    const float maxScroll   = (float)std::max(0, N - kStopsTableMaxVisible);
    if (s_picker.stopsScrollRows < 0.0f) s_picker.stopsScrollRows = 0.0f;
    if (s_picker.stopsScrollRows > maxScroll) s_picker.stopsScrollRows = maxScroll;
    const float scrollOffsetY = s_picker.stopsScrollRows * rowStep;

    g_rt->PushAxisAlignedClip(D2D1_RECT_F{left, bandTop, right, bandBottom},
                              D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    for (int i = 0; i < N; ++i) {
        const auto& s = src.gradStops[(size_t)i];
        const float rowTop    = bandTop + (float)i * rowStep - scrollOffsetY;
        const float rowBottom = rowTop + kGradCardRowH;
        const bool  hasHit    = outHits && i < (int)outHits->stops.size();
        if (rowBottom <= bandTop || rowTop >= bandBottom) {
            if (hasHit) {
                outHits->stops[(size_t)i].row    = {0, 0, 0, 0};
                outHits->stops[(size_t)i].swatch = {0, 0, 0, 0};
                outHits->stops[(size_t)i].minus  = {0, 0, 0, 0};
            }
            continue;
        }
        const D2D1_RECT_F row = {left, rowTop, rowRight, rowBottom};
        if (hasHit) outHits->stops[(size_t)i].row = row;

        if (i == selectedRowIdx) {
            const float rr = Editor_PillRadius(row);
            g_dynBrush->SetColor(Hex(0xFFFFFF, kGradCardSelRowAlpha * fade));
            g_rt->FillRoundedRectangle({row, rr, rr}, g_dynBrush);
        }

        Editor_Clay_Begin(row);
        CLAY({ .id = CLAY_ID("cardRow"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_GROW() },
                           .childGap = (uint16_t)kGradCardColGap,
                           .layoutDirection = CLAY_LEFT_TO_RIGHT } }) {
            CLAY({ .id = CLAY_ID("cardRow.pos"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradCardPosW),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("cardRow.swatch"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(EditorSize::swatchSize),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("cardRow.hex"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("cardRow.opacity"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradCardOpacityW),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("cardRow.minus"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradCardButtonD),
                                           .height = CLAY_SIZING_GROW() } } }) {}
        }
        Editor_Clay_End();
        const D2D1_RECT_F posR   = Editor_Clay_RectById("cardRow.pos");
        const D2D1_RECT_F swCell = Editor_Clay_RectById("cardRow.swatch");
        const D2D1_RECT_F hexR   = Editor_Clay_RectById("cardRow.hex");
        const D2D1_RECT_F opR    = Editor_Clay_RectById("cardRow.opacity");
        const D2D1_RECT_F minusR = Editor_Clay_RectById("cardRow.minus");

        D2D1_COLOR_F valueCol = th.textPrimary; valueCol.a *= fade;
        D2D1_COLOR_F mutedCol = th.textMuted;   mutedCol.a *= fade;
        wchar_t buf[16];

        // Position.
        swprintf_s(buf, L"%.0f%%", std::clamp(s.position, 0.0f, 1.0f) * 100.0f);
        DrawCardText(buf, g_fmtInspectorVal, posR, DWRITE_TEXT_ALIGNMENT_LEADING, true,
                     mutedCol);

        // Swatch: checker under see-through color, the color, a faint rim.
        {
            const float sz = EditorSize::swatchSize;
            const float sy = 0.5f * (swCell.top + swCell.bottom) - 0.5f * sz;
            const D2D1_RECT_F sw = {swCell.left, sy, swCell.left + sz, sy + sz};
            const float rad = EditorRadius::swatch;
            if (s.color.a < 1.0f) FillCheckerRounded(sw, rad, fade);
            D2D1_COLOR_F sc = s.color; sc.a *= fade;
            g_dynBrush->SetColor(sc);
            g_rt->FillRoundedRectangle({sw, rad, rad}, g_dynBrush);
            const float h = 0.5f * EditorStroke::hairline;
            g_dynBrush->SetColor(Hex(0xFFFFFF, kGradCardSwatchEdgeA * fade));
            g_rt->DrawRoundedRectangle(
                {{sw.left + h, sw.top + h, sw.right - h, sw.bottom - h}, rad - h, rad - h},
                g_dynBrush, EditorStroke::hairline);
            if (hasHit) outHits->stops[(size_t)i].swatch = sw;
        }

        // Hex (RGB only; opacity has its own column).
        {
            auto byteOf = [](float f) -> int {
                return (int)std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f);
            };
            wchar_t hexBuf[10];
            swprintf_s(hexBuf, L"#%02X%02X%02X",
                       byteOf(s.color.r), byteOf(s.color.g), byteOf(s.color.b));
            IDWriteTextFormat* const fmt = g_fmtCodeMono ? g_fmtCodeMono
                                         : g_fmtHexMono  ? g_fmtHexMono
                                                         : g_fmtInspectorVal;
            DrawCardText(hexBuf, fmt, hexR, DWRITE_TEXT_ALIGNMENT_LEADING, false, valueCol);
        }

        // Opacity, right-aligned.
        swprintf_s(buf, L"%.0f%%", std::clamp(s.color.a, 0.0f, 1.0f) * 100.0f);
        DrawCardText(buf, g_fmtInspectorVal, opR, DWRITE_TEXT_ALIGNMENT_TRAILING, true,
                     valueCol);

        // Delete.
        RenderGradientCardButton(minusR, L"−", /*alwaysPill=*/false,
                                 PtInGradRect(mouse, minusR), fade);
        if (hasHit) outHits->stops[(size_t)i].minus = minusR;
    }

    g_rt->PopAxisAlignedClip();

    if (scrollable) {
        const float trackLeft  = rowRight + kStopsScrollbarGap;
        const float trackRight = trackLeft + kStopsScrollbarW;
        const D2D1_RECT_F track = {trackLeft, bandTop, trackRight, bandBottom};
        const float rad = kStopsScrollbarW * 0.5f;
        D2D1_COLOR_F trackCol = th.textMuted; trackCol.a *= fade * 0.18f;
        g_dynBrush->SetColor(trackCol);
        g_rt->FillRoundedRectangle({track, rad, rad}, g_dynBrush);

        const float trackH    = track.bottom - track.top;
        const float thumbH    = std::max(kStopsScrollbarW * 1.5f,
                                         trackH * (float)kStopsTableMaxVisible / (float)N);
        const float maxThumbY = trackH - thumbH;
        const float thumbY    = (maxScroll > 0.0f)
            ? (s_picker.stopsScrollRows / maxScroll) * maxThumbY : 0.0f;
        const D2D1_RECT_F thumb = {trackLeft, track.top + thumbY,
                                   trackRight, track.top + thumbY + thumbH};
        D2D1_COLOR_F thumbCol = th.textPrimary; thumbCol.a *= fade * 0.55f;
        g_dynBrush->SetColor(thumbCol);
        g_rt->FillRoundedRectangle({thumb, rad, rad}, g_dynBrush);

        if (outHits) {
            outHits->scrollbarTrack = track;
            outHits->scrollbarThumb = thumb;
            outHits->hasScrollbar   = true;
        }
    }
}

// Relay B (client zero) — panel height derives from the chrome layout walk. CR-CLIP closes
// by construction: layout walk owns consumedMain, which both the window/bitmap sizing and
// the render's rect-by-name consumers read. No parallel arithmetic survives in this TU (the
// prior parallel row-stack — itself the d05f884 fix's third strike — is gone).
//
// The Clay tree is built per-mode (Gradient gets a FIXED-height gradient child sized by
// Editor_GradientEditor_MeasureHeight — the SAME formula Editor_GradientEditor_Render's
// return statement uses). Solid / Inherit get the palette row at the same slot.
//
// frameLabel = "window-local" — the picker is a layered top-level window whose client
// origin == window origin; ComputePickerSubRects and the WM_LBUTTONDOWN lParam both arrive
// in window-local coords.
static float ComputePickerPanelH(PickerMode mode, int stopCount) {
    // Height authority: lay out the same tree at the panel width and read the
    // root column's FIT height. Matches the per-render ComputePickerSubRects
    // walk exactly (same tree, same width).
    Editor_Clay_Begin(D2D1_RECT_F{ 0.0f, 0.0f, kPickerPanelW, 100000.0f });
    EmitPickerClayTree(mode, stopCount);
    Editor_Clay_End();
    const D2D1_RECT_F col = Editor_Clay_RectById("pickerCol");
    return col.bottom - col.top;
}

// Emit the picker's top-level Clay column (vertical). Children are FIXED-
// height; the gradient child's height is the gradient editor's measured
// height for the current stop count (the Content-measure the prior StackSpec
// ran inline). Padding gapStandard (all sides), childGap gapTight — the
// segments→SV gap matched gapTight (both 8 px) so no special-case is needed.
// Assumes Editor_Clay_Begin is active; the caller does End + reads by id.
static void EmitPickerClayTree(PickerMode mode, int stopCount) {
    using namespace EditorSemantic;
    const float gradH = (mode == PickerMode::Gradient)
        ? Editor_GradientEditor_MeasureHeight(stopCount > 0 ? stopCount : 2)
        : 0.0f;
    CLAY({ .id = CLAY_ID("pickerCol"),
           .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                   .height = CLAY_SIZING_FIT() },
                       .padding = CLAY_PADDING_ALL((uint16_t)gapStandard),
                       .childGap = (uint16_t)gapTight,
                       .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
        CLAY({ .id = CLAY_ID("segments"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_FIXED(kPickerSegmentRowH) } } }) {}
        CLAY({ .id = CLAY_ID("sv"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_FIXED(kPickerSvSize) } } }) {}
        CLAY({ .id = CLAY_ID("hue"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_FIXED(kPickerStripH) } } }) {}
        CLAY({ .id = CLAY_ID("alpha"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_FIXED(kPickerStripH) } } }) {}
        CLAY({ .id = CLAY_ID("hex"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_FIXED((float)EditorSize::fieldHeight) } } }) {}
        if (mode == PickerMode::Gradient) {
            CLAY({ .id = CLAY_ID("gradient"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_FIXED(gradH) } } }) {}
        } else if (PickerHasPalette()) {
            CLAY({ .id = CLAY_ID("palette"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_FIXED(kPickerPaletteH) } } }) {}
        }
    }
}

}  // anonymous namespace

// hoisted from editor_inspector.cpp (InspectorGradient InsertStop / InspectorSortGradStops)
// because the picker's gradient mode now uses them too. Identical semantics; public exports
// via editor_inspector_pickers.h. Comments at the original sites kept here.
int Gradient_InsertStop(ColorSpec& cs)
{
    const size_t n = cs.gradStops.size();
    if (n == 0) return -1;

    float        newPos;
    D2D1_COLOR_F newCol;
    if (n == 1) {
        newPos = std::clamp(cs.gradStops[0].position + 0.1f, 0.0f, 1.0f);
        newCol = cs.gradStops[0].color;
    } else {
        size_t gapLeft = 0;
        float  gapW    = -1.0f;
        for (size_t i = 0; i + 1 < n; ++i) {
            const float w = cs.gradStops[i + 1].position -
                            cs.gradStops[i].position;
            if (w > gapW) { gapW = w; gapLeft = i; }
        }
        const auto& a = cs.gradStops[gapLeft];
        const auto& b = cs.gradStops[gapLeft + 1];
        newPos = (a.position + b.position) * 0.5f;
        const float span = (b.position - a.position);
        const float t = (span > 1e-5f) ? (newPos - a.position) / span : 0.5f;
        newCol = D2D1_COLOR_F{
            a.color.r + (b.color.r - a.color.r) * t,
            a.color.g + (b.color.g - a.color.g) * t,
            a.color.b + (b.color.b - a.color.b) * t,
            a.color.a + (b.color.a - a.color.a) * t,
        };
    }

    size_t ins = 0;
    while (ins < cs.gradStops.size() &&
           cs.gradStops[ins].position <= newPos) ++ins;

    int newId = 0;
    for (int id : cs.stopIds) newId = std::max(newId, id + 1);

    cs.gradStops.insert(cs.gradStops.begin() + (long)ins,
                        D2D1::GradientStop(newPos, newCol));
    if (cs.stopIds.size() + 1 == cs.gradStops.size())
        cs.stopIds.insert(cs.stopIds.begin() + (long)ins, newId);
    else {
        cs.stopIds.assign(cs.gradStops.size(), 0);
        for (size_t i = 0; i < cs.stopIds.size(); ++i) cs.stopIds[i] = (int)i;
    }
    return (int)ins;
}

void Gradient_SortStops(ColorSpec& cs)
{
    const size_t n = cs.gradStops.size();
    if (cs.stopIds.size() != n) return;
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(),
        [&](size_t a, size_t b) {
            return cs.gradStops[a].position < cs.gradStops[b].position;
        });
    std::vector<D2D1_GRADIENT_STOP> ns; ns.reserve(n);
    std::vector<int>                nid; nid.reserve(n);
    for (size_t i : order) {
        ns.push_back(cs.gradStops[i]);
        nid.push_back(cs.stopIds[i]);
    }
    cs.gradStops.swap(ns);
    cs.stopIds.swap(nid);
}

float Editor_GradientEditor_Render(const D2D1_RECT_F& outer,
                                   const ColorSpec& src,
                                   float fade,
                                   int selectedStopIdx,
                                   D2D1_POINT_2F mouseClient,
                                   GradientEditorHitLayout* outHits)
{
    if (!g_rt || !g_dynBrush || !g_fmtInspectorVal || !g_editorTheme)
        return 0.0f;
    if (!src.isGradient) {
        // Solid ColorSpec rendered as a flat color preview (degenerate
        // "gradient" — 5d's UI policy enforces ≥2 stops on add/delete,
        // but hand-authored solid ColorSpec via isGradient=false IS
        // valid and renders here without complaint).
        const D2D1_RECT_F strip = {outer.left, outer.top,
                                    outer.right, outer.top + kGradStripH};
        D2D1_COLOR_F c = src.solid;
        c.a *= fade;
        g_dynBrush->SetColor(c);
        g_rt->FillRectangle(strip, g_dynBrush);
        return kGradStripH + kGradGapY;
    }

    // Vertical reserve above the strip:
    //   • readout band — the selected stop's position %, shown above its
    //     handle (like the classic gradient-editor "100%" label).
    //   • handle band  — all stop markers are downward-pointing triangles
    //     that sit ABOVE the bar and point down at it; the strip can't start
    //     at outer.top or they'd clip into the section above.
    // Both are ALWAYS reserved (whether a stop is selected or not) so the
    // strip's Y doesn't jump as selection / stop state changes.
    const float kTabReserve = kGradTabH + kGradTabGapAboveStrip;
    const float kReadoutBand = kGradReadoutH;

    // Strip preview. Inset horizontally so the edge handles + the selected
    // stop's color swatch sit inside the inspector content (no edge clipping
    // or swatch-shifting near 0% / 100%).
    const float stripTop = outer.top + kReadoutBand + kTabReserve;
    const D2D1_RECT_F strip = {outer.left + kGradStripInsetX, stripTop,
                                outer.right - kGradStripInsetX,
                                stripTop + kGradStripH};
    if (outHits) outHits->strip = strip;
    // P2-S2a: the bar wears the inspector field's shiny gradient-stroke (Layer A perimeter
    // + Layer B top-highlight). SHARP corners (radius 0) — the user needs stop positions to
    // read precisely at the 0% / 100% edges, which rounded corners would blur. The bar
    // supplies its own fill (the actual gradient), so it borrows only the stroke, not the
    // recessed field fill.
    ID2D1LinearGradientBrush* gb = MakeGradientStripBrush(src, strip, fade);
    if (gb) {
        g_rt->FillRectangle(strip, gb);
        gb->Release();
    } else {
        // Fallback: solid first-stop color.
        D2D1_COLOR_F c = src.gradStops.empty()
                          ? src.solid
                          : src.gradStops[0].color;
        c.a *= fade;
        g_dynBrush->SetColor(c);
        g_rt->FillRectangle(strip, g_dynBrush);
    }
    // EnabledSet (committed-value look = Layer A + Layer B shine); not focused
    // (the bar isn't a focusable field, so no pulse); cornerRadius 0 = sharp.
    Editor_Field_DrawStroke(strip, InspectorFieldVisualState::EnabledSet,
                            /*focused=*/false, fade, /*cornerRadius=*/0.0f);

    // Part 1 — selection is now click-driven. selectedStopIdx is the gradStops index to
    // render as the tab (-1 = none); the Inspector resolves it from live selection state
    // (by stable stopId), replacing the F33-1a hardcoded demo selection. Out of range
    // clamps to -1.
    const int selectedIdx =
        (selectedStopIdx >= 0 && selectedStopIdx < (int)src.gradStops.size())
            ? selectedStopIdx : -1;

    if (outHits) {
        outHits->stops.assign(src.gradStops.size(),
                              GradientEditorHitLayout::StopHit{});
        for (int i = 0; i < (int)src.gradStops.size(); ++i)
            outHits->stops[(size_t)i].index = i;
    }

    // Stop handles — all ABOVE the strip, pointing down at their column.
    // Selected stop = large accent tab (RenderGradientSelectedTab); others =
    // small neutral downward triangles. The clickable handle rect is the
    // above-strip marker zone (constant whether selected or not, so the hit
    // target doesn't shift with selection state — the larger tab footprint
    // covers the smaller triangle too).
    const float kHandleHalfW = kGradTabW * 0.5f + 2.0f;
    for (int i = 0; i < (int)src.gradStops.size(); ++i) {
        const auto& s = src.gradStops[(size_t)i];
        const float x = strip.left +
                        std::clamp(s.position, 0.0f, 1.0f) *
                        (strip.right - strip.left);
        if (i == selectedIdx) {
            RenderGradientSelectedTab(x, strip.top, fade);
        } else {
            RenderGradientStopHandle(x, strip.top, fade);
        }
        if (outHits && i < (int)outHits->stops.size()) {
            outHits->stops[(size_t)i].handle =
                D2D1_RECT_F{x - kHandleHalfW, strip.top - kTabReserve,
                            x + kHandleHalfW, strip.top};
        }
    }

    // Color swatch for the selected stop — a small square in the band above
    // its handle, showing the stop's color over a checker backdrop (so alpha
    // reads). Clicking it opens the color picker for that stop (same as the
    // stops-table swatch); the hit is published by the Inspector.
    if (selectedIdx >= 0) {
        const float sx = strip.left +
                         std::clamp(src.gradStops[(size_t)selectedIdx].position,
                                    0.0f, 1.0f) * (strip.right - strip.left);
        const float swSize = 14.0f;
        // Centered on the handle, no clamp — the strip inset guarantees the
        // swatch stays inside the inspector even at 0% / 100%, so it tracks
        // the handle 1:1 instead of shifting near the edges.
        const float swLeft = sx - swSize * 0.5f;
        const float swTop = outer.top + (kReadoutBand - swSize) * 0.5f;
        const D2D1_RECT_F sw = {swLeft, swTop, swLeft + swSize, swTop + swSize};

        // Two-tone checker backdrop so alpha < 1.0 reads (matches the table
        // swatch — see kGradCheckerLo/Hi tokens above).
        D2D1_COLOR_F lo = kGradCheckerLo; lo.a *= fade;
        g_dynBrush->SetColor(lo);
        g_rt->FillRectangle(sw, g_dynBrush);
        D2D1_COLOR_F hi = kGradCheckerHi; hi.a *= fade;
        g_dynBrush->SetColor(hi);
        const float hw = (sw.right - sw.left) * 0.5f;
        const float hh = (sw.bottom - sw.top) * 0.5f;
        g_rt->FillRectangle({sw.left, sw.top, sw.left + hw, sw.top + hh}, g_dynBrush);
        g_rt->FillRectangle({sw.left + hw, sw.top + hh, sw.right, sw.bottom}, g_dynBrush);
        // Stop color on top.
        D2D1_COLOR_F sCol = src.gradStops[(size_t)selectedIdx].color;
        sCol.a *= fade;
        g_dynBrush->SetColor(sCol);
        const D2D1_ROUNDED_RECT swRR = {sw, 2.0f, 2.0f};
        g_rt->FillRoundedRectangle(swRR, g_dynBrush);
        // Subtle outline.
        D2D1_COLOR_F edge2 = g_editorTheme->textMuted;
        edge2.a *= fade * 0.5f;
        g_dynBrush->SetColor(edge2);
        g_rt->DrawRoundedRectangle(swRR, g_dynBrush, 0.75f);

        if (outHits) {
            outHits->selectedSwatch     = sw;
            outHits->hasSelectedSwatch  = true;
            outHits->selectedSwatchStop = selectedIdx;
        }
    }

    // Angle row sits below the strip with breathing room (kGradBarAngleGap)
    // so the disc + degree buttons aren't crowded against the bar.
    const float postHandleY = strip.bottom + kGradBarAngleGap;

    // Angle row — disc + numeric readout + four preset chips.
    const D2D1_RECT_F angleRow = {outer.left,
                                   postHandleY,
                                   outer.right,
                                   postHandleY + kGradAngleRowH};
    const D2D1_RECT_F discCell = {angleRow.left, angleRow.top,
                                   angleRow.left + kGradAngleDiscD,
                                   angleRow.bottom};
    RenderGradientAngleDisc(discCell, src.gradAngle, fade);
    if (outHits) {
        outHits->angleDisc    = discCell;
        outHits->hasAngleDisc = true;
    }

    // Numeric readout immediately right of the disc.
    {
        const D2D1_RECT_F angleR = {discCell.right + 4.0f, angleRow.top,
                                     discCell.right + 44.0f, angleRow.bottom};
        wchar_t buf[16];
        swprintf_s(buf, L"%.0f°", src.gradAngle);
        D2D1_COLOR_F tc = g_editorTheme->textPrimary;
        tc.a *= fade;
        g_dynBrush->SetColor(tc);
        g_rt->DrawTextW(buf, (UINT32)wcslen(buf), g_fmtInspectorVal,
                        angleR, g_dynBrush);
        // Relay B2 — angleField UNPUBLISHED. Readout text only; no GestureRegion consumer
        // for type-edit yet. The struct fields stay (header API contract) but hasAngleField
        // stays false → PickerRegisterRegions sees no angleField rect and does not register
        // a region for it. A future change introducing a typed-input runtime can republish.
        (void)outHits;
    }

    // Preset chips — 0 / 90 / 180 / 270 from right-edge inward.
    {
        const int presets[4] = {0, 90, 180, 270};
        // Active match — handle 360 == 0 normalization (the wrap math
        // in 5d-4 ensures commits land in [0, 360), but tolerate
        // intermediate states for the visual).
        const float angleNorm = std::fmod(src.gradAngle, 360.0f);
        const float angleClamped = (angleNorm < 0.0f)
                                    ? angleNorm + 360.0f
                                    : angleNorm;
        // Glass segmented control: one well, the four presets inside it.
        const float wellW = 4.0f * kGradPresetChipW + 3.0f * kGradPresetChipGap
                          + 2.0f * kGradPresetInset;
        Editor_DrawSegmentWell({angleRow.right - wellW, angleRow.top,
                                angleRow.right, angleRow.bottom},
                               fade, *g_editorTheme);
        float rightCursor = angleRow.right - kGradPresetInset;
        for (int i = 3; i >= 0; --i) {
            const D2D1_RECT_F chip = {rightCursor - kGradPresetChipW,
                                       angleRow.top + kGradPresetInset,
                                       rightCursor,
                                       angleRow.bottom - kGradPresetInset};
            const bool active =
                (std::fabs(angleClamped - (float)presets[i]) < 0.5f) ||
                (presets[i] == 0 &&
                 std::fabs(angleClamped - 360.0f) < 0.5f);
            RenderGradientPresetChip(chip, presets[i], active,
                                     PtInGradRect(mouseClient, chip), fade);
            if (outHits) {
                outHits->presets[i].rect  = chip;
                outHits->presets[i].angle = presets[i];
            }
            rightCursor -= kGradPresetChipW + kGradPresetChipGap;
        }
        if (outHits) outHits->presetCount = 4;
    }

    // Stops table below the angle row. selectedIdx is the row visually
    // highlighted; the table also fills per-row swatch / minus / row hit
    // rects into outHits.
    const float tableTop = angleRow.bottom + kGradGapY;
    const D2D1_RECT_F tableOuter = {outer.left, tableTop,
                                     outer.right, tableTop + 1000.0f};
    const float tableH = RenderGradientStopsTable(tableOuter, src,
                                                   selectedIdx, fade,
                                                   mouseClient, outHits);

    // Total consumed height — readout band + handle band + strip + bar↔angle gap + angle
    // row + table + small gap. The top bands are constant whether a stop is selected or not
    // (avoids strip-Y jumping with selection state). The handles now sit ABOVE the strip,
    // so there's no below-strip handle row.
    //
    // Relay B — return delegates to the shared height helper so the chrome layout's
    // "gradient" Content child consumes the SAME formula. CR-CLIP closes by construction: a
    // future row-stack change ripples to both surfaces because both call the same function.
    (void)tableH;
    return Editor_GradientEditor_MeasureHeight((int)src.gradStops.size());
}

// Relay B — gradient editor height (shared by the render's return statement and the chrome
// layout walk's Content child).
float Editor_GradientEditor_MeasureHeight(int stopCount) {
    const float kTabReserveLocal  = kGradTabH + kGradTabGapAboveStrip;
    const float kReadoutBandLocal = kGradReadoutH;
    // Relay B2 Pass-1 (scroll slice) — table height caps at kStopsTableMaxVisible rows.
    // Stop count beyond the cap stays in editingSpec; the additional rows render OFF the
    // visible band (clipped) and the scrollbar lets the user scan through them. Panel
    // height therefore stops growing once stops exceed the cap.
    const int visibleStops =
        (stopCount < kStopsTableMaxVisible) ? stopCount
                                             : kStopsTableMaxVisible;
    const float n = (float)(visibleStops > 0 ? visibleStops : 0);
    const float tableH =
        kGradTableHeaderH + kGradTableRowGap +
        n * (kGradTableRowH + kGradTableRowGap);
    // Pass-1 tuning — bottom-slot DOUBLE-PAD removed. The B1 trailing kPickerPadY (12 px)
    // predates the walk-based panel: the picker column wraps every mode with padding =
    // gapStandard (12 px), so the column already frames the panel bottom. Dropping the
    // internal pad lets the VStack's bottom padding alone frame the table, identical to the
    // palette modes. (kGradGapY above the table stays — intra-section.)
    return kReadoutBandLocal + kTabReserveLocal + kGradStripH +
           kGradBarAngleGap + kGradAngleRowH + kGradGapY + tableH;
}

// Card-style gradient editor height: knob band, bar, angle row, "Stops" line, then the
// visible stop rows (capped at kStopsTableMaxVisible). Pure; RenderCard returns the same.
float Editor_GradientEditor_MeasureSpecHeight(const ColorSpec& src, bool card) {
    if (!src.isGradient) return card ? kGradCardBarH : kGradStripH + kGradGapY;
    const int n = (int)src.gradStops.size();
    return card ? Editor_GradientEditor_MeasureCardHeight(n)
                : Editor_GradientEditor_MeasureHeight(n);
}

float Editor_GradientEditor_MeasureCardHeight(int stopCount) {
    const int visible = std::clamp(stopCount, 0, kStopsTableMaxVisible);
    float h = kGradCardKnobBandH + kGradCardKnobGap + kGradCardBarH
            + kGradCardSectionGap + kGradAngleRowH
            + kGradCardSectionGap + kGradCardRowH;
    if (visible > 0)
        h += kGradCardRowGap + (float)visible * kGradCardRowH
           + (float)(visible - 1) * kGradCardRowGap;
    return h;
}

float Editor_GradientEditor_RenderCard(const D2D1_RECT_F& outer,
                                       const ColorSpec& src,
                                       float fade,
                                       int selectedStopIdx,
                                       D2D1_POINT_2F mouseClient,
                                       GradientEditorHitLayout* outHits)
{
    if (!g_rt || !g_dynBrush || !g_fmtInspectorVal || !g_editorTheme) return 0.0f;
    const EditorTheme& th = *g_editorTheme;

    if (!src.isGradient) {
        // Solid color: a flat bar in the same well, no controls.
        const D2D1_RECT_F bar = {outer.left + kGradCardBarInsetX, outer.top,
                                 outer.right - kGradCardBarInsetX, outer.top + kGradCardBarH};
        RenderGradientCardBar(bar, src, fade);
        return kGradCardBarH;
    }

    const int nStops = (int)src.gradStops.size();
    const int selectedIdx =
        (selectedStopIdx >= 0 && selectedStopIdx < nStops) ? selectedStopIdx : -1;

    // Bar, below the knob band.
    const float barTop = outer.top + kGradCardKnobBandH + kGradCardKnobGap;
    const D2D1_RECT_F bar = {outer.left + kGradCardBarInsetX, barTop,
                             outer.right - kGradCardBarInsetX, barTop + kGradCardBarH};
    if (outHits) outHits->strip = bar;
    RenderGradientCardBar(bar, src, fade);

    if (outHits) {
        outHits->stops.assign((size_t)nStops, GradientEditorHitLayout::StopHit{});
        for (int i = 0; i < nStops; ++i) outHits->stops[(size_t)i].index = i;
    }

    // Stop knobs above the bar; the selected one larger and drawn last. The hit is the
    // whole knob band over the stop's column, the same whether selected or not.
    const float knobCY = outer.top + 0.5f * kGradCardKnobBandH;
    auto stopX = [&](int i) {
        return bar.left + std::clamp(src.gradStops[(size_t)i].position, 0.0f, 1.0f)
                          * (bar.right - bar.left);
    };
    for (int i = 0; i < nStops; ++i) {
        const float x = stopX(i);
        if (i != selectedIdx)
            Editor_DrawKnob({x, knobCY}, kGradCardKnobD, th.knobLight, th.knobDark,
                            EditorDepth::handle, fade, th);
        if (outHits)
            outHits->stops[(size_t)i].handle =
                D2D1_RECT_F{x - kGradCardHandleHalfW, outer.top,
                            x + kGradCardHandleHalfW, bar.top};
    }
    if (selectedIdx >= 0)
        Editor_DrawKnob({stopX(selectedIdx), knobCY}, kGradCardKnobSelD,
                        th.knobLight, th.knobDark, EditorDepth::handle, fade, th);

    // Angle row: disc (drag to rotate) + the four presets as a segmented control.
    const float rowTop = bar.bottom + kGradCardSectionGap;
    const D2D1_RECT_F angleRow = {outer.left, rowTop, outer.right, rowTop + kGradAngleRowH};
    Editor_Clay_Begin(angleRow);
    CLAY({ .id = CLAY_ID("cardAngle"),
           .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                   .height = CLAY_SIZING_GROW() },
                       .childGap = (uint16_t)EditorSemantic::gapTight,
                       .layoutDirection = CLAY_LEFT_TO_RIGHT } }) {
        CLAY({ .id = CLAY_ID("cardAngle.disc"),
               .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(kGradCardDiscD),
                                       .height = CLAY_SIZING_GROW() } } }) {}
        CLAY({ .id = CLAY_ID("cardAngle.presets"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_GROW() } } }) {}
    }
    Editor_Clay_End();
    const D2D1_RECT_F discCell = Editor_Clay_RectById("cardAngle.disc");
    const D2D1_RECT_F wellR    = Editor_Clay_RectById("cardAngle.presets");

    RenderGradientCardDisc(discCell, src.gradAngle, fade);
    if (outHits) {
        outHits->angleDisc    = discCell;
        outHits->hasAngleDisc = true;
    }

    {
        const int presets[4] = {0, 90, 180, 270};
        const float angleNorm = std::fmod(src.gradAngle, 360.0f);
        const float angle360  = (angleNorm < 0.0f) ? angleNorm + 360.0f : angleNorm;
        Editor_DrawSegmentWell(wellR, fade, th);
        const D2D1_RECT_F inner = {wellR.left + kGradPresetInset, wellR.top + kGradPresetInset,
                                   wellR.right - kGradPresetInset,
                                   wellR.bottom - kGradPresetInset};
        const float segW = (inner.right - inner.left - 3.0f * kGradPresetChipGap) / 4.0f;
        for (int i = 0; i < 4; ++i) {
            const float x0 = inner.left + (float)i * (segW + kGradPresetChipGap);
            const D2D1_RECT_F seg = {x0, inner.top, x0 + segW, inner.bottom};
            const bool chosen =
                (std::fabs(angle360 - (float)presets[i]) < 0.5f) ||
                (presets[i] == 0 && std::fabs(angle360 - 360.0f) < 0.5f);
            RenderGradientPresetChip(seg, presets[i], chosen,
                                     PtInGradRect(mouseClient, seg), fade);
            if (outHits) {
                outHits->presets[i].rect  = seg;
                outHits->presets[i].angle = presets[i];
            }
        }
        if (outHits) outHits->presetCount = 4;
    }

    // Stops list.
    const float stopsTop = angleRow.bottom + kGradCardSectionGap;
    RenderGradientCardStops({outer.left, stopsTop, outer.right, outer.bottom},
                            src, selectedIdx, fade, mouseClient, outHits);

    return Editor_GradientEditor_MeasureCardHeight(nStops);
}

// ─── U3c-1 Native-window picker — implementations (DORMANT) ───────────────
//
// All five helpers + the WndProc mirror editor_popup.cpp's NativePopup_* counterparts at
// lines 1820-2140 (U3d-1). Comments call out the deltas from popup; otherwise the
// structural choices and the cross-device peer-context discipline (s_pickerCtx,
// swap-and-restore- PREVIOUS, ReleaseAssetBitmapsFor/ReleaseBrushCachesFor pairing) match
// exactly. Read editor_popup.cpp's section as the template if anything here needs deeper
// context.

static bool NativePicker_EnsureClass() {
    if (s_pickerClassReg) return true;
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = NativePicker_WndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kPickerWndClass;
    if (RegisterClassExW(&wc) == 0 &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        return false;
    }
    s_pickerClassReg = true;
    return true;
}

static bool NativePicker_EnsureHwnd(HWND owner) {
    // Owned windows die with their owner; never reuse one across owners.
    if (s_pickerHwnd && s_pickerOwner == owner) return true;
    if (s_pickerHwnd) DestroyWindow(s_pickerHwnd);
    if (!NativePicker_EnsureClass()) return false;
    s_pickerOwner = owner;
    s_pickerHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kPickerWndClass, L"",
        WS_POPUP,
        0, 0, 100, 100,  // resized on each open
        owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    return s_pickerHwnd != nullptr;
}

static void NativePicker_ReleaseRTAndBitmap() {
    // Release any picker-RT-bound asset bitmaps + brush caches BEFORE
    // dropping the RT reference. Both are empty today (the picker's
    // paint code uses direct create-release brushes — RenderHueStrip /
    // RenderSvSquare / RenderAlphaStrip — and reaches no asset-bitmap
    // cache site) but pair-by-construction so any future picker-side
    // cache consumer gets cleanup wired automatically. Same shape as
    // editor_popup.cpp's NativePopup_ReleaseRTAndBitmap.
    ReleaseAssetBitmapsFor(s_pickerCtx);
    ReleaseBrushCachesFor(s_pickerCtx);
    Editor_Surface_ReleaseDeviceResourcesFor(s_pickerRT);   // shadow masks made for its device
    s_pickerCtx.rtBase   = nullptr;
    s_pickerCtx.rtHwnd   = nullptr;
    s_pickerCtx.dynBrush = nullptr;
    if (s_pickerBrush)  { s_pickerBrush->Release(); s_pickerBrush = nullptr; }
    if (s_pickerRT)     { s_pickerRT->Release();    s_pickerRT    = nullptr; }
    if (s_pickerMemDC)  { DeleteDC(s_pickerMemDC);  s_pickerMemDC = nullptr; }
    if (s_pickerBitmap) { DeleteObject(s_pickerBitmap); s_pickerBitmap = nullptr; }
    s_pickerBmpW = 0;
    s_pickerBmpH = 0;
}

static bool NativePicker_EnsureBitmap(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (s_pickerBmpW == w && s_pickerBmpH == h && s_pickerRT && s_pickerBitmap)
        return true;
    NativePicker_ReleaseRTAndBitmap();
    if (!g_factory) return false;
    // 32bpp top-down ARGB DIB — exact same layout the popup uses.
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screenDC = GetDC(nullptr);
    s_pickerMemDC = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);
    if (!s_pickerMemDC) return false;
    void* bits = nullptr;
    s_pickerBitmap = CreateDIBSection(s_pickerMemDC, &bi, DIB_RGB_COLORS,
                                       &bits, nullptr, 0);
    if (!s_pickerBitmap) { NativePicker_ReleaseRTAndBitmap(); return false; }
    SelectObject(s_pickerMemDC, s_pickerBitmap);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(g_factory->CreateDCRenderTarget(&props, &s_pickerRT))) {
        NativePicker_ReleaseRTAndBitmap();
        return false;
    }
    RECT bindRect = {0, 0, w, h};
    if (FAILED(s_pickerRT->BindDC(s_pickerMemDC, &bindRect))) {
        NativePicker_ReleaseRTAndBitmap();
        return false;
    }
    if (FAILED(s_pickerRT->CreateSolidColorBrush(D2D1::ColorF(0, 0),
                                                  &s_pickerBrush))) {
        NativePicker_ReleaseRTAndBitmap();
        return false;
    }
    s_pickerBmpW = w;
    s_pickerBmpH = h;
    // Populate the peer context. rtHwnd intentionally stays nullptr — this is a DCRT, not
    // an HwndRT (same pinned contract the popup documents at editor_popup.cpp: no g_rtHwnd
    // reader may execute inside the picker paint scope).
    s_pickerCtx.rtBase   = s_pickerRT;
    s_pickerCtx.rtHwnd   = nullptr;
    s_pickerCtx.dynBrush = s_pickerBrush;
    return true;
}

// Render the picker into the offscreen DIB and blit via UpdateLayeredWindow.
// Caller (Editor_ColorPicker_Render) decides between this and the in-window
// path via s_pickerUsingNative. Read-from-and-restore the SAVED active
// render context — defensive against nested peer paints even though none
// occur today.
static void NativePicker_RenderToBitmap() {
    if (!s_pickerHwnd || !s_pickerRT || !s_pickerBrush) return;
    // U3c-6 — dirty-flag gate + frame-rate cap. The pre-fix path ran every main frame
    // (~90/sec at idle, 58/sec under drag) burning ~189 ms/sec idle CPU re-rendering an
    // unchanged bitmap. Gate:
    //   1. Clean → early return. ULW also skipped — the layered window keeps showing the
    //      last buffer, which is what we want because nothing visual changed.
    //   2. Dirty but called too soon (< ~16.7 ms since last render) → early return. Caps at
    //      ~60 Hz so a 125-1000 Hz drag doesn't overdraw past main's cadence (the Part B
    //      diagnosis showed drag-tick rates climb to ~125 Hz with real mouse hardware).
    //   3. Dirty and timing OK → render + clear dirty + stamp.
    if (!s_pickerBitmapDirty) return;
    if (s_pickerLastRenderTick != 0 &&
        PerfUs(s_pickerLastRenderTick) < kPickerMinFrameUs) {
        return;
    }
    s_pickerBitmapDirty    = false;
    s_pickerLastRenderTick = PerfNow();

    // The picker panel size is fixed by kPickerPanelW / kPickerPanelH.
    // s_picker.panelRect is set to (0,0,W,H) at NativePicker_Open so the
    // existing draw code's ComputePickerSubRects + draw calls produce
    // window-local coords. Bitmap size matches the panel exactly (no
    // submenu equivalent for the picker — gradient stops table lives
    // inline in the inspector, not as a flyout).
    const int wPx = s_pickerBmpW;
    const int hPx = s_pickerBmpH;
    if (wPx <= 0 || hPx <= 0) return;

    // Save AND RESTORE THE PREVIOUS active context (not &g_renderMain) per the
    // popup-adoption precedent (editor_popup.cpp).
    //
    // PINNED CONTRACT: g_rtHwnd IS nullptr INSIDE THIS SCOPE. s_pickerCtx .rtHwnd is
    // nullptr (DCRT, not HwndRT). The audit (Step 1b of this slice) verified the picker
    // paint code uses neither g_rtHwnd nor MakeGradBrush / GetCachedSolidBrush /
    // Render_LookupAssetBitmap, so no null-deref or cross-device hazard exists. Future
    // paint additions must re-audit before crossing this scope boundary.
    RenderContext* prev = g_renderActive;
    SetActiveRenderContext(s_pickerCtx);
    s_pickerRT->BeginDraw();
    s_pickerRT->Clear(D2D1::ColorF(0, 0));
    // U3c-2 — body filled in. RenderPickerPanelInto consumes the active RT (now s_pickerRT)
    // + s_picker.panelRect (window-local under native per NativePicker_Open's pin). All
    // g_renderActive-routed sites (g_rt direct calls, g_dynBrush, future cached resources)
    // land on the picker's DCRT. The U3c-1 audit verified the picker paint code is
    // per-context safe.
    RenderPickerPanelInto();
    HRESULT hr = s_pickerRT->EndDraw();
    SetActiveRenderContext(*prev);
    if (FAILED(hr)) return;

    // Blit DIB → screen via UpdateLayeredWindow. The owner-attached top-level window paints
    // with per-pixel alpha so rounded corners stay anti-aliased through the popup-style
    // chrome.
    //
    // bitmap is allocated at kPickerPanelH_Max; the live window height (per mode) is what
    // UpdateLayeredWindow needs as SIZE. Only the top visibleH rows of the bitmap blit; the
    // rest of the bitmap stays unblitted (the window doesn't extend there).
    const int visibleH = (int)(s_picker.panelRect.bottom -
                                s_picker.panelRect.top);
    POINT srcPos = {0, 0};
    SIZE  size   = {s_pickerBmpW,
                    visibleH > 0 ? visibleH : s_pickerBmpH};
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    HDC screenDC = GetDC(nullptr);
    UpdateLayeredWindow(s_pickerHwnd, screenDC, &s_pickerScreenPos, &size,
                        s_pickerMemDC, &srcPos, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screenDC);
}

static void NativePicker_Hide() {
    if (s_pickerHwnd) {
        // Relay B2 — drop the entire dispatcher state for this HWND on hide.
        // Chrome_ResetHwnd cancels any active drag (fires onCancel + releases OS capture IF
        // the dispatcher's captureHeld flag is true) and clears the per-HWND
        // DispatcherState so the next NativePicker_Open starts clean.
        Chrome::Chrome_ResetHwnd(s_pickerHwnd);
        // Relay B2 (capture-leak fix) — explicit OS-level capture release.
        // NativePicker_Open establishes session capture so click-outside dismissal works;
        // that capture is SEPARATE from the dispatcher's drag-capture (dispatcher's
        // captureHeld only tracks per-drag acquires). Chrome_ResetHwnd releases only the
        // dispatcher's tracked capture — the session capture from Open leaks past hide.
        // Subsequent clicks (e.g., on a swatch to reopen) routed to the now-hidden
        // picker HWND, were consumed by the picker's WndProc fallthrough, and never reached
        // their intended target. Pattern mirrors editor_popup.cpp verbatim.
        if (GetCapture() == s_pickerHwnd) ReleaseCapture();
        ShowWindow(s_pickerHwnd, SW_HIDE);
    }
    s_pickerUsingNative = false;
}

// Open the native picker window at SCREEN-coord anchor, sized to the
// fixed picker panel dimensions. Returns true on success; false →
// caller falls back to in-window path (which today's only callsite
// (Inspector) takes by virtue of the invoker-class gate).
static bool NativePicker_Open(HWND owner, POINT screenAnchor) {
    if (!NativePicker_EnsureHwnd(owner)) return false;
    const int wPx     = (int)kPickerPanelW;
    // STRUCTURAL — bitmap at the largest height the picker can practically host so mode
    // switches AND in-mode stop-count changes don't churn DC / bitmap allocation. Initial
    // WINDOW height per current mode + current stop count.
    const int hPxMax  = (int)ComputePickerPanelH(PickerMode::Gradient,
                                                  kPickerStopsTableMax);
    const int hPx     = (int)CurrentPickerPanelH();
    // Stay inside the work area of the monitor the picker opens on.
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(screenAnchor, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT work = mi.rcWork;
    int xPx = screenAnchor.x;
    int yPx = screenAnchor.y;
    if (yPx + hPx > work.bottom - 8) {
        const int aboveTop = yPx - hPx;
        if (aboveTop >= work.top + 8) yPx = aboveTop;
        else                          yPx = work.bottom - 8 - hPx;
        if (yPx < work.top + 8)       yPx = work.top + 8;
    }
    if (xPx + wPx > work.right - 8) xPx = work.right - 8 - wPx;
    if (xPx < work.left + 8)        xPx = work.left + 8;
    s_pickerScreenPos = {xPx, yPx};
    // Panel renders at (0,0) in window-local coords; ComputePickerSubRects
    // + hit-tests inherit this frame. The StepAnim per-frame recompute
    // is gated on s_pickerUsingNative so it doesn't clobber this.
    // panelRect tracks the WINDOW height (current mode), not the bitmap
    // max — sub-rects layout against the visible region.
    s_picker.panelRect = {0.0f, 0.0f, (float)wPx, (float)hPx};
    if (!NativePicker_EnsureBitmap(wPx, hPxMax)) return false;
    SetWindowPos(s_pickerHwnd, HWND_TOPMOST, xPx, yPx, wPx, hPx,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    s_pickerUsingNative = true;
    // Mouse capture so clicks outside the picker land in our WndProc as
    // out-of-bounds coords → treated as dismiss (mirror of popup).
    SetCapture(s_pickerHwnd);
    // U3c-6 — force first render: dirty + reset frame-cap timestamp so the cap doesn't
    // suppress the initial paint after Open.
    s_pickerBitmapDirty    = true;
    s_pickerLastRenderTick = 0;
    NativePicker_RenderToBitmap();

    // U3c-4 — fixture rider. F42 scenario needs picker screen rect + key sub-rect coords
    // for SendInput drag targeting. ComputePicker SubRects against the window-local
    // panelRect we just set; emit SV-square / hex / Inherit-pill coords alongside the
    // screen origin. Mirror of the U3a header-rect fixture pattern. Cost: one trace line
    // per picker open, gated by GLAZELINE_INSPECTOR_TRACE.
    if (Editor_InspectorTraceEnabled()) {
        PickerSubRects sr{};
        ComputePickerSubRects(s_picker.panelRect, sr);
        wchar_t tb[600];
        swprintf_s(tb,
            L"[picker] native-open screen.x=%d screen.y=%d w=%d h=%d mode=%d "
            L"sv.L=%.1f sv.T=%.1f sv.R=%.1f sv.B=%.1f "
            L"hex.L=%.1f hex.T=%.1f hex.R=%.1f hex.B=%.1f "
            L"segI.L=%.1f segI.T=%.1f segI.R=%.1f segI.B=%.1f "
            L"segS.L=%.1f segS.T=%.1f segS.R=%.1f segS.B=%.1f "
            L"segG.L=%.1f segG.T=%.1f segG.R=%.1f segG.B=%.1f\n",
            xPx, yPx, wPx, hPx, (int)s_picker.mode,
            sr.sv.left,          sr.sv.top,          sr.sv.right,          sr.sv.bottom,
            sr.hex.left,         sr.hex.top,         sr.hex.right,         sr.hex.bottom,
            sr.segInherit.left,  sr.segInherit.top,  sr.segInherit.right,  sr.segInherit.bottom,
            sr.segSolid.left,    sr.segSolid.top,    sr.segSolid.right,    sr.segSolid.bottom,
            sr.segGradient.left, sr.segGradient.top, sr.segGradient.right, sr.segGradient.bottom);
        Editor_InspectorTrace(tb);
    }
    return true;
}

// Relay B2 — region-name tables for the gesture-core adoption. Names are const char* into
// GestureRegion + NamedRect — these arrays give the indexed entries (presets, per-stop
// handles/rows/swatches/minuses) stable storage. Singletons use string literals inline at
// the registration site.
namespace {
const char* const REG_PRESET_NAMES[4] = {
    "grad.preset.0", "grad.preset.1", "grad.preset.2", "grad.preset.3"
};
const char* const REG_STOP_HANDLE_NAMES[kPickerStopsTableMax] = {
    "grad.stop.0.handle", "grad.stop.1.handle",
    "grad.stop.2.handle", "grad.stop.3.handle",
    "grad.stop.4.handle", "grad.stop.5.handle",
    "grad.stop.6.handle", "grad.stop.7.handle"
};
const char* const REG_STOP_SWATCH_NAMES[kPickerStopsTableMax] = {
    "grad.stop.0.swatch", "grad.stop.1.swatch",
    "grad.stop.2.swatch", "grad.stop.3.swatch",
    "grad.stop.4.swatch", "grad.stop.5.swatch",
    "grad.stop.6.swatch", "grad.stop.7.swatch"
};
const char* const REG_STOP_ROW_NAMES[kPickerStopsTableMax] = {
    "grad.stop.0.row", "grad.stop.1.row",
    "grad.stop.2.row", "grad.stop.3.row",
    "grad.stop.4.row", "grad.stop.5.row",
    "grad.stop.6.row", "grad.stop.7.row"
};
const char* const REG_STOP_MINUS_NAMES[kPickerStopsTableMax] = {
    "grad.stop.0.minus", "grad.stop.1.minus",
    "grad.stop.2.minus", "grad.stop.3.minus",
    "grad.stop.4.minus", "grad.stop.5.minus",
    "grad.stop.6.minus", "grad.stop.7.minus"
};

// Mirror helpers hoisted from the legacy Editor_ColorPicker_OnLButtonDown switch arms so
// the region callbacks can call them by name. Semantics identical to the legacy paths — B2
// changes the DISPATCH layer, not the behavior layer.

void Picker_PreviewModeSwitch(PickerMode newMode, HWND hwnd) {
    if (s_picker.mode == newMode) return;
    s_picker.mode = newMode;
    if (newMode == PickerMode::Gradient &&
        !s_picker.editingSpec.isGradient) {
        const D2D1_COLOR_F c = HsvToRgb(s_picker.hsv.h, s_picker.hsv.s,
                                         s_picker.hsv.v, s_picker.alpha);
        s_picker.editingSpec.isGradient = true;
        s_picker.editingSpec.gradStops.clear();
        s_picker.editingSpec.gradStops.push_back({0.0f, c});
        s_picker.editingSpec.gradStops.push_back({1.0f, c});
        s_picker.editingSpec.stopIds.clear();
        s_picker.editingSpec.stopIds.push_back(1);
        s_picker.editingSpec.stopIds.push_back(2);
        s_picker.editingSpec.gradAngle = 180.0f;
    } else if (newMode != PickerMode::Gradient &&
               s_picker.editingSpec.isGradient) {
        if (!s_picker.editingSpec.gradStops.empty()) {
            const D2D1_COLOR_F c0 = s_picker.editingSpec.gradStops[0].color;
            s_picker.hsv   = RgbToHsv(c0);
            s_picker.alpha = c0.a;
            ResyncHexBufferFromColor();
            s_picker.editingSpec.solid = c0;
        }
        s_picker.editingSpec.isGradient = false;
        s_picker.editingSpec.gradStops.clear();
        s_picker.editingSpec.stopIds.clear();
    }
    if (s_pickerUsingNative && s_pickerHwnd) {
        const int newHpx = (int)CurrentPickerPanelH();
        RECT wrect;
        GetWindowRect(s_pickerHwnd, &wrect);
        SetWindowPos(s_pickerHwnd, HWND_TOPMOST,
                     wrect.left, wrect.top,
                     wrect.right - wrect.left, newHpx,
                     SWP_NOACTIVATE | SWP_NOREDRAW);
        s_picker.panelRect.bottom =
            s_picker.panelRect.top + (float)newHpx;
    }
    s_picker.hasPendingSelection = true;
    FirePickerValueChange();
    MarkPickerDirty();
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Relay B2 Pass-1 — stop-count-change resize. The panel height derives from
// MeasureHeight(stopCount), which grows with stop count up to kStopsTableMaxVisible.
// Picker_PreviewModeSwitch already resizes the native window on mode change; the same
// SetWindowPos must fire when stops are added or deleted, otherwise the new row fits in the
// CONTENT (clipped) but the WINDOW stays at its open size and the new row never reaches the
// screen.
void Picker_ResizeWindowToFitPanel() {
    if (!s_pickerUsingNative || !s_pickerHwnd) return;
    const int newHpx = (int)CurrentPickerPanelH();
    RECT wrect;
    GetWindowRect(s_pickerHwnd, &wrect);
    SetWindowPos(s_pickerHwnd, HWND_TOPMOST,
                 wrect.left, wrect.top,
                 wrect.right - wrect.left, newHpx,
                 SWP_NOACTIVATE | SWP_NOREDRAW);
    s_picker.panelRect.bottom =
        s_picker.panelRect.top + (float)newHpx;
}

void Picker_SelectStopByIndex(int idx) {
    if (idx < 0 ||
        idx >= (int)s_picker.editingSpec.stopIds.size()) return;
    s_picker.selectedGradStopId =
        s_picker.editingSpec.stopIds[(size_t)idx];
    const D2D1_COLOR_F c =
        s_picker.editingSpec.gradStops[(size_t)idx].color;
    const float keepH = s_picker.hsv.h;
    s_picker.hsv = RgbToHsv(c);
    if (s_picker.hsv.s <= 0.0f) s_picker.hsv.h = keepH;
    s_picker.alpha = c.a;
    ResyncHexBufferFromColor();
    if (Editor_InspectorTraceEnabled()) {
        auto byteOf = [](float f) -> int {
            const float v = std::clamp(f, 0.0f, 1.0f);
            return (int)std::lround(v * 255.0f);
        };
        wchar_t tb[160];
        swprintf_s(tb,
            L"[picker] grad-select stopIdx=%d stopId=%d "
            L"hex=#%02X%02X%02X%02X\n",
            idx, s_picker.selectedGradStopId,
            byteOf(c.r), byteOf(c.g), byteOf(c.b), byteOf(c.a));
        Editor_InspectorTrace(tb);
    }
}

// Apply current widget HSV to the selected stop (gradient mode only) —
// keeps SV/Hue/Alpha drag's per-stop-binding semantic the legacy
// OnMouseMove had at lines 2180-2196.
void Picker_ApplyHsvToSelectedStopIfNeeded() {
    if (s_picker.mode != PickerMode::Gradient ||
        s_picker.selectedGradStopId < 0) return;
    int idx = -1;
    for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
        if (s_picker.editingSpec.stopIds[i] ==
            s_picker.selectedGradStopId) { idx = (int)i; break; }
    }
    if (idx >= 0 &&
        idx < (int)s_picker.editingSpec.gradStops.size()) {
        s_picker.editingSpec.gradStops[(size_t)idx].color =
            HsvToRgb(s_picker.hsv.h, s_picker.hsv.s,
                     s_picker.hsv.v, s_picker.alpha);
    }
}

// Vertical row drag = REORDER. Horizontal scrub stays the triangle handles' job (the strip
// surface). Threshold-armed so a plain click still works as select-only: onDown selects +
// arms; vertical movement > kRowReorderThresholdPx engages active reorder; subsequent
// onMove updates the drop slot indicator; onUp commits the drop by rewriting the dragged
// stop's position to the midpoint of its new neighbors; auto-sort yields the dropped order.
//
// Preview semantics (dcf2689 write+flag): the position write at drop is a preview write —
// onValueChange fires, hasPendingSelection is set, the stash deep copy lets Esc revert.
constexpr float kRowReorderThresholdPx = 4.0f;

// Compute the drop slot (∈ [0, N]) from a pointer Y coordinate, given
// the rendered row rects in s_gradHits. Slot k = "insert above row k";
// slot N = "insert below the last row". Partitions Y space by row
// centers.
int Picker_RowReorder_SlotFromY(float y) {
    const int N = (int)s_gradHits.stops.size();
    if (N <= 0) return 0;
    for (int k = 0; k < N; ++k) {
        const auto& row = s_gradHits.stops[(size_t)k].row;
        const float cy = (row.top + row.bottom) * 0.5f;
        if (y < cy) return k;
    }
    return N;
}

// Commit the drop: map (currentIdx, dropSlot) → newRank, compute the
// new position as the midpoint of the new neighbors (excluding the
// dragged stop), write, sort. No-op when the drop maps onto the same
// rank (rowReorderDropSlot == rowReorderStopId's current sorted index).
void Picker_RowReorder_Commit() {
    if (!s_picker.rowReorderActive) return;
    const int stopId   = s_picker.rowReorderStopId;
    const int dropSlot = s_picker.rowReorderDropSlot;
    int currentIdx = -1;
    for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
        if (s_picker.editingSpec.stopIds[i] == stopId) {
            currentIdx = (int)i; break;
        }
    }
    if (currentIdx < 0) return;
    const int N = (int)s_picker.editingSpec.gradStops.size();
    if (N < 2) return;
    // Map dropSlot ∈ [0, N] → newRank ∈ [0, N-1].
    //   If dropSlot ≤ currentIdx: newRank = dropSlot (the rows below
    //                              the dragged one shift up by 1,
    //                              insertion above row[dropSlot]).
    //   If dropSlot > currentIdx: newRank = dropSlot - 1 (the dragged
    //                              row leaves the list, the slot above
    //                              row[dropSlot] becomes index dropSlot
    //                              - 1 after removal).
    int newRank = (dropSlot <= currentIdx) ? dropSlot : dropSlot - 1;
    if (newRank < 0) newRank = 0;
    if (newRank > N - 1) newRank = N - 1;
    if (newRank == currentIdx) return;  // dropped on self → no-op
    // Build sorted others list (positions, excluding the dragged stop).
    std::vector<float> others;
    others.reserve((size_t)N - 1);
    for (int i = 0; i < N; ++i) {
        if (i != currentIdx)
            others.push_back(
                s_picker.editingSpec.gradStops[(size_t)i].position);
    }
    std::sort(others.begin(), others.end());
    float newPos;
    if (others.empty()) {
        newPos = 0.5f;
    } else if (newRank == 0) {
        // Insert at head: midpoint of 0.0 and the next-other.
        newPos = others.front() * 0.5f;
    } else if (newRank == N - 1) {
        // Insert at tail: midpoint of last-other and 1.0.
        newPos = (others.back() + 1.0f) * 0.5f;
    } else {
        // Middle: midpoint of the two flanking others.
        newPos = (others[(size_t)newRank - 1] +
                  others[(size_t)newRank]) * 0.5f;
    }
    newPos = std::clamp(newPos, 0.0f, 1.0f);
    s_picker.editingSpec.gradStops[(size_t)currentIdx].position = newPos;
    Gradient_SortStops(s_picker.editingSpec);
}

// Reset all reorder state. Called from row region's onCancel + at
// teardown sites.
void Picker_RowReorder_Reset() {
    s_picker.rowReorderArmed    = false;
    s_picker.rowReorderActive   = false;
    s_picker.rowReorderStopId   = -1;
    s_picker.rowReorderStartY   = 0.0f;
    s_picker.rowReorderDropSlot = -1;
}

// Map cursor X (in window-local coords) onto the strip → write the
// gradDragStopId's position. Used by handle-drag (triangle marker
// scrub). Row drag is now reorder semantics — see
// Picker_RowReorder_*.
void Picker_StopDragWritePos(float px) {
    const float stripL = s_picker.gradDragStripRect.left;
    const float stripR = s_picker.gradDragStripRect.right;
    if (stripR - stripL <= 1.0f) return;
    const float pos = std::clamp(
        (px - stripL) / (stripR - stripL), 0.0f, 1.0f);
    int idx = -1;
    for (size_t i = 0; i < s_picker.editingSpec.stopIds.size(); ++i) {
        if (s_picker.editingSpec.stopIds[i] ==
            s_picker.gradDragStopId) { idx = (int)i; break; }
    }
    if (idx >= 0 &&
        idx < (int)s_picker.editingSpec.gradStops.size()) {
        s_picker.editingSpec.gradStops[(size_t)idx].position = pos;
        Gradient_SortStops(s_picker.editingSpec);
    }
}

// ─── PickerRegisterRegions ─────────────────────────────────────────────
//
// Called from the end of RenderPickerPanelInto, AFTER s_gradHits is
// populated. Builds a fresh LayoutResult by extending the chrome walk's
// rects (cached in s_lastLayout) with the segment sub-pills + gradient
// interior (presets / dial / per-stop / selectedSwatch), then registers
// the GestureRegion list. A7 asserts every region name resolves; debug
// builds break on the first mismatch.
//
// Walk-per-paint per A3: re-registration on every frame is idempotent
// (vector swap) and keeps the dispatcher in sync with mode / stop-count
// changes without an invalidation flag.
void PickerRegisterRegions(HWND hwnd) {
    if (!hwnd) return;
    using namespace Chrome;

    LayoutResult layout = s_lastLayout;
    layout.rects.push_back({"seg.inherit",  s_subRects.segInherit});
    layout.rects.push_back({"seg.solid",    s_subRects.segSolid});
    layout.rects.push_back({"seg.gradient", s_subRects.segGradient});

    const bool gradMode = (s_picker.mode == PickerMode::Gradient);
    if (gradMode) {
        for (int i = 0; i < s_gradHits.presetCount && i < 4; ++i) {
            layout.rects.push_back({REG_PRESET_NAMES[i],
                                     s_gradHits.presets[i].rect});
        }
        if (s_gradHits.hasAdd)
            layout.rects.push_back({"grad.add", s_gradHits.addButton});
        if (s_gradHits.hasAngleDisc)
            layout.rects.push_back({"grad.dial", s_gradHits.angleDisc});
        if (s_gradHits.hasSelectedSwatch)
            layout.rects.push_back({"grad.selectedSwatch",
                                     s_gradHits.selectedSwatch});
        const int N = (int)s_gradHits.stops.size();
        for (int i = 0; i < N && i < kPickerStopsTableMax; ++i) {
            const auto& sh = s_gradHits.stops[(size_t)i];
            layout.rects.push_back({REG_STOP_HANDLE_NAMES[i], sh.handle});
            layout.rects.push_back({REG_STOP_SWATCH_NAMES[i], sh.swatch});
            layout.rects.push_back({REG_STOP_ROW_NAMES[i],    sh.row});
            layout.rects.push_back({REG_STOP_MINUS_NAMES[i],  sh.minus});
        }
    }

    std::vector<GestureRegion> regions;
    auto notify = [hwnd]() {
        PickerNotePendingChange();
        FirePickerValueChange();
        MarkPickerDirty();
        InvalidateRect(hwnd, nullptr, FALSE);
    };

    // ─── Segments — tap, preview mode switch ─────────────────────────
    regions.push_back({"seg.inherit",
        [hwnd](D2D1_POINT_2F) {
            Picker_PreviewModeSwitch(PickerMode::Inherit, hwnd);
            return GestureVerdict::Consume;
        }, nullptr, nullptr, nullptr});
    regions.push_back({"seg.solid",
        [hwnd](D2D1_POINT_2F) {
            Picker_PreviewModeSwitch(PickerMode::Solid, hwnd);
            return GestureVerdict::Consume;
        }, nullptr, nullptr, nullptr});
    regions.push_back({"seg.gradient",
        [hwnd](D2D1_POINT_2F) {
            Picker_PreviewModeSwitch(PickerMode::Gradient, hwnd);
            return GestureVerdict::Consume;
        }, nullptr, nullptr, nullptr});

    // ─── SV / Hue / Alpha — drag ─────────────────────────────────────
    regions.push_back({"sv",
        [notify](D2D1_POINT_2F p) {
            s_picker.dragKind = PickerDragKind::SvSquare;
            UpdateSvFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            notify();
            return GestureVerdict::BeginDrag;
        },
        [notify](D2D1_POINT_2F p) {
            UpdateSvFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            notify();
        },
        [notify](D2D1_POINT_2F p) {
            UpdateSvFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            s_picker.dragKind = PickerDragKind::None;
            notify();
        },
        []() { s_picker.dragKind = PickerDragKind::None; }});

    regions.push_back({"hue",
        [notify](D2D1_POINT_2F p) {
            s_picker.dragKind = PickerDragKind::HueStrip;
            UpdateHueFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            notify();
            return GestureVerdict::BeginDrag;
        },
        [notify](D2D1_POINT_2F p) {
            UpdateHueFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            notify();
        },
        [notify](D2D1_POINT_2F p) {
            UpdateHueFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            s_picker.dragKind = PickerDragKind::None;
            notify();
        },
        []() { s_picker.dragKind = PickerDragKind::None; }});

    regions.push_back({"alpha",
        [notify](D2D1_POINT_2F p) {
            s_picker.dragKind = PickerDragKind::AlphaSlider;
            UpdateAlphaFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            notify();
            return GestureVerdict::BeginDrag;
        },
        [notify](D2D1_POINT_2F p) {
            UpdateAlphaFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            notify();
        },
        [notify](D2D1_POINT_2F p) {
            UpdateAlphaFromPoint(POINT{(LONG)p.x, (LONG)p.y});
            ResyncHexBufferFromColor();
            Picker_ApplyHsvToSelectedStopIfNeeded();
            s_picker.dragKind = PickerDragKind::None;
            notify();
        },
        []() { s_picker.dragKind = PickerDragKind::None; }});

    // ─── Hex — tap, focus the field ──────────────────────────────────
    regions.push_back({"hex",
        [hwnd](D2D1_POINT_2F) {
            s_picker.hexFocused = true;
            s_picker.hexCaret   = (int)s_picker.hexBuffer.size();
            MarkPickerDirty();
            InvalidateRect(hwnd, nullptr, FALSE);
            return GestureVerdict::Consume;
        }, nullptr, nullptr, nullptr});

    // ─── Palette (Solid / Inherit only, when there are recent colors) ─
    if (!gradMode && PickerHasPalette()) {
        regions.push_back({"palette",
            [notify](D2D1_POINT_2F p) {
                const POINT pt = {(LONG)p.x, (LONG)p.y};
                const int idx = PaletteSwatchAt(pt);
                if (idx >= 0) {
                    const auto it = s_palette.find(s_picker.profileName);
                    if (it != s_palette.end() &&
                        idx < (int)it->second.size()) {
                        const D2D1_COLOR_F picked =
                            it->second[(size_t)idx];
                        const float keepH = s_picker.hsv.h;
                        s_picker.hsv = RgbToHsv(picked);
                        if (s_picker.hsv.s <= 0.0f) s_picker.hsv.h = keepH;
                        s_picker.alpha = picked.a;
                        ResyncHexBufferFromColor();
                        notify();
                    }
                }
                return GestureVerdict::Consume;
            }, nullptr, nullptr, nullptr});
    }

    if (gradMode) {
        // ─── Grad presets — tap, set angle ───────────────────────────
        for (int i = 0; i < s_gradHits.presetCount && i < 4; ++i) {
            const int targetAngle = s_gradHits.presets[i].angle;
            regions.push_back({REG_PRESET_NAMES[i],
                [notify, targetAngle](D2D1_POINT_2F) {
                    s_picker.editingSpec.gradAngle = (float)targetAngle;
                    notify();
                    return GestureVerdict::Consume;
                }, nullptr, nullptr, nullptr});
        }

        // ─── Grad add — tap, insert + select ─────────────────────────
        if (s_gradHits.hasAdd) {
            regions.push_back({"grad.add",
                [notify](D2D1_POINT_2F) {
                    const int ins =
                        Gradient_InsertStop(s_picker.editingSpec);
                    if (ins >= 0 &&
                        ins < (int)s_picker.editingSpec.stopIds.size()) {
                        Picker_SelectStopByIndex(ins);
                    }
                    Picker_ResizeWindowToFitPanel();
                    notify();
                    return GestureVerdict::Consume;
                }, nullptr, nullptr, nullptr});
        }

        // ─── Grad dial — drag, rotate angle ──────────────────────────
        if (s_gradHits.hasAngleDisc) {
            regions.push_back({"grad.dial",
                [notify](D2D1_POINT_2F p) {
                    s_picker.dragKind = PickerDragKind::GradAngleDial;
                    s_picker.gradDragAngleCx =
                        (s_gradHits.angleDisc.left +
                         s_gradHits.angleDisc.right) * 0.5f;
                    s_picker.gradDragAngleCy =
                        (s_gradHits.angleDisc.top +
                         s_gradHits.angleDisc.bottom) * 0.5f;
                    const float dx = p.x - s_picker.gradDragAngleCx;
                    const float dy = p.y - s_picker.gradDragAngleCy;
                    float cursorDeg = std::atan2(dx, -dy) * 180.0f /
                                       3.14159265358979323846f;
                    if (cursorDeg < 0.0f) cursorDeg += 360.0f;
                    s_picker.gradDragAngleGrabOffset =
                        s_picker.editingSpec.gradAngle - cursorDeg;
                    notify();
                    return GestureVerdict::BeginDrag;
                },
                [notify](D2D1_POINT_2F p) {
                    const float dx = p.x - s_picker.gradDragAngleCx;
                    const float dy = p.y - s_picker.gradDragAngleCy;
                    float cursorDeg = std::atan2(dx, -dy) * 180.0f /
                                       3.14159265358979323846f;
                    if (cursorDeg < 0.0f) cursorDeg += 360.0f;
                    float a = cursorDeg +
                              s_picker.gradDragAngleGrabOffset;
                    a = std::fmod(a, 360.0f);
                    if (a < 0.0f) a += 360.0f;
                    s_picker.editingSpec.gradAngle = a;
                    notify();
                },
                [notify](D2D1_POINT_2F p) {
                    const float dx = p.x - s_picker.gradDragAngleCx;
                    const float dy = p.y - s_picker.gradDragAngleCy;
                    float cursorDeg = std::atan2(dx, -dy) * 180.0f /
                                       3.14159265358979323846f;
                    if (cursorDeg < 0.0f) cursorDeg += 360.0f;
                    float a = cursorDeg +
                              s_picker.gradDragAngleGrabOffset;
                    a = std::fmod(a, 360.0f);
                    if (a < 0.0f) a += 360.0f;
                    s_picker.editingSpec.gradAngle = a;
                    s_picker.dragKind = PickerDragKind::None;
                    notify();
                },
                []() { s_picker.dragKind = PickerDragKind::None; }});
        }

        // ─── Per-stop regions ────────────────────────────────────────
        // The handle-drag and row-drag share the same drag-kind (GradStopPosition) and the
        // same X→position math — vertical motion is MEANINGLESS under
        // auto-sort-by-position. The row region IS the convicted gap from ee6209f: click
        // selects; horizontal drag = position write.
        const int N = (int)s_gradHits.stops.size();
        for (int i = 0; i < N && i < kPickerStopsTableMax; ++i) {
            const int stopIdx = i;
            auto stopDragDown = [notify, stopIdx](D2D1_POINT_2F p) {
                Picker_SelectStopByIndex(stopIdx);
                s_picker.dragKind         = PickerDragKind::GradStopPosition;
                s_picker.gradDragStopId   = s_picker.selectedGradStopId;
                s_picker.gradDragStripRect = s_gradHits.strip;
                Picker_StopDragWritePos(p.x);
                notify();
                return GestureVerdict::BeginDrag;
            };
            auto stopDragMove = [notify](D2D1_POINT_2F p) {
                Picker_StopDragWritePos(p.x);
                notify();
            };
            auto stopDragUp = [notify](D2D1_POINT_2F p) {
                Picker_StopDragWritePos(p.x);
                s_picker.dragKind = PickerDragKind::None;
                notify();
            };
            auto stopDragCancel = [](){
                s_picker.dragKind = PickerDragKind::None;
            };

            // Relay B2 Pass-1 — per-stop region registration order is LOAD-BEARING. The
            // dispatcher walks regions in registration order and the first
            // Consume/BeginDrag claims the click. If row is registered first, every click
            // on a minus or swatch hits row first and the minus/swatch are dead. Sub-rects
            // therefore MUST come before row.
            //
            // handle — drag from triangle marker (horizontal scrub). Above the strip;
            // separate Y from row, but kept first for structural symmetry.
            regions.push_back({REG_STOP_HANDLE_NAMES[i],
                stopDragDown, stopDragMove, stopDragUp, stopDragCancel});
            // minus — tap delete (declines when ≤ 2 stops, the
            // gradient-must-have-≥2-stops invariant). MUST be
            // registered BEFORE row so a click on the minus column
            // doesn't get swallowed by the row's drag-anywhere
            // semantic.
            regions.push_back({REG_STOP_MINUS_NAMES[i],
                [notify, stopIdx](D2D1_POINT_2F) {
                    if (s_picker.editingSpec.gradStops.size() <= 2)
                        return GestureVerdict::Ignore;
                    const int dropIdx = stopIdx;
                    const int dropId =
                        (dropIdx <
                         (int)s_picker.editingSpec.stopIds.size())
                            ? s_picker.editingSpec.stopIds[(size_t)dropIdx]
                            : -1;
                    s_picker.editingSpec.gradStops.erase(
                        s_picker.editingSpec.gradStops.begin() + dropIdx);
                    if (dropIdx <
                        (int)s_picker.editingSpec.stopIds.size()) {
                        s_picker.editingSpec.stopIds.erase(
                            s_picker.editingSpec.stopIds.begin() + dropIdx);
                    }
                    if (s_picker.selectedGradStopId == dropId) {
                        s_picker.selectedGradStopId =
                            !s_picker.editingSpec.stopIds.empty()
                                ? s_picker.editingSpec.stopIds[0] : -1;
                    }
                    Picker_ResizeWindowToFitPanel();
                    notify();
                    return GestureVerdict::Consume;
                }, nullptr, nullptr, nullptr});
            // swatch — tap, select stop only. Also a sub-rect of row;
            // registered before row for the same reason as minus.
            regions.push_back({REG_STOP_SWATCH_NAMES[i],
                [notify, stopIdx](D2D1_POINT_2F) {
                    Picker_SelectStopByIndex(stopIdx);
                    notify();
                    return GestureVerdict::Consume;
                }, nullptr, nullptr, nullptr});
            // Last in registration order so the minus/swatch sub-rects get hit-precedence
            // within the row. onDown selects + arms (BeginDrag for capture); vertical
            // movement > kRowReorderThresholdPx engages active reorder (insertion indicator
            // renders); onUp commits the drop by rewriting the dragged stop's position to
            // the midpoint of its new neighbors; auto-sort yields the dropped order. Colors
            // ride with their stops (no color mutation). Plain click (no vertical motion)
            // lands as select-only. Horizontal motion is ignored — the triangle handles own
            // horizontal scrub.
            regions.push_back({REG_STOP_ROW_NAMES[i],
                [notify, stopIdx](D2D1_POINT_2F p) {
                    Picker_SelectStopByIndex(stopIdx);
                    Picker_RowReorder_Reset();
                    s_picker.rowReorderArmed = true;
                    s_picker.rowReorderStopId =
                        s_picker.selectedGradStopId;
                    s_picker.rowReorderStartY = p.y;
                    notify();
                    return Chrome::GestureVerdict::BeginDrag;
                },
                [hwnd](D2D1_POINT_2F p) {
                    if (!s_picker.rowReorderArmed) return;
                    const float dy =
                        std::fabs(p.y - s_picker.rowReorderStartY);
                    if (!s_picker.rowReorderActive &&
                        dy < kRowReorderThresholdPx) {
                        return;  // still in the click-vs-drag dead zone
                    }
                    s_picker.rowReorderActive = true;
                    const int slot = Picker_RowReorder_SlotFromY(p.y);
                    if (slot != s_picker.rowReorderDropSlot) {
                        s_picker.rowReorderDropSlot = slot;
                        MarkPickerDirty();
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                },
                [notify](D2D1_POINT_2F) {
                    if (s_picker.rowReorderActive) {
                        Picker_RowReorder_Commit();
                        notify();
                    }
                    Picker_RowReorder_Reset();
                },
                [](){ Picker_RowReorder_Reset(); }});
        }

        // ─── Scrollbar thumb (drag) ──────────────────────────────────
        // Published only when the table is scrollable (N > maxVisible).
        // onDown stashes the start state; onMove maps the cursor's Y
        // delta to a scroll-rows delta; onUp finalizes.
        if (s_gradHits.hasScrollbar) {
            layout.rects.push_back({"stops.scrollbar.thumb",
                                     s_gradHits.scrollbarThumb});
            regions.push_back({"stops.scrollbar.thumb",
                [notify](D2D1_POINT_2F p) {
                    s_picker.stopsScrollDragStartY    = p.y;
                    s_picker.stopsScrollDragStartRows =
                        s_picker.stopsScrollRows;
                    s_picker.stopsScrollDragTrackTop  =
                        s_gradHits.scrollbarTrack.top;
                    s_picker.stopsScrollDragTrackHeight =
                        s_gradHits.scrollbarTrack.bottom -
                        s_gradHits.scrollbarTrack.top;
                    notify();
                    return Chrome::GestureVerdict::BeginDrag;
                },
                [notify](D2D1_POINT_2F p) {
                    const int N =
                        (int)s_picker.editingSpec.gradStops.size();
                    const float maxScroll =
                        (float)std::max(0,
                                         N - kStopsTableMaxVisible);
                    if (maxScroll <= 0.0f ||
                        s_picker.stopsScrollDragTrackHeight <= 0.0f) {
                        return;
                    }
                    const float dy =
                        p.y - s_picker.stopsScrollDragStartY;
                    // Track height includes the thumb's own height; for a clean drag the
                    // cursor's Y delta over the track translates linearly to rows delta
                    // scaled by maxScroll / (track - thumb).
                    const float deltaRows =
                        (dy / s_picker.stopsScrollDragTrackHeight) *
                        (float)N;
                    float newScroll =
                        s_picker.stopsScrollDragStartRows + deltaRows;
                    if (newScroll < 0.0f)        newScroll = 0.0f;
                    if (newScroll > maxScroll)   newScroll = maxScroll;
                    if (newScroll != s_picker.stopsScrollRows) {
                        s_picker.stopsScrollRows = newScroll;
                        notify();
                    }
                },
                [notify](D2D1_POINT_2F) { notify(); },
                nullptr});
        }

        // selectedSwatch — tap, focus hex. FLAGGED for live veto.
        if (s_gradHits.hasSelectedSwatch) {
            regions.push_back({"grad.selectedSwatch",
                [hwnd](D2D1_POINT_2F) {
                    s_picker.hexFocused = true;
                    s_picker.hexCaret =
                        (int)s_picker.hexBuffer.size();
                    MarkPickerDirty();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return GestureVerdict::Consume;
                }, nullptr, nullptr, nullptr});
        }
    }

    Chrome_RegisterRegions(hwnd, layout, std::move(regions));
    // Relay B2 — restore session capture if re-registration's active-region-disappeared
    // cancel path released it (e.g., mode switch dropped the previously-active region). The
    // picker holds session capture from NativePicker_Open for click-outside-dismiss; any
    // path that releases must be paired with a re-acquire. Same idempotent SetCapture guard
    // as WM_LBUTTONUP.
    if (s_picker.active && !s_picker.closing && GetCapture() != hwnd)
        SetCapture(hwnd);
}
}  // anonymous namespace

static LRESULT CALLBACK NativePicker_WndProc(HWND hwnd, UINT msg,
                                             WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_LBUTTONDOWN: {
            const POINT pt = {(LONG)(short)LOWORD(lParam),
                               (LONG)(short)HIWORD(lParam)};
            // Hex blur — click outside hex field while focused commits
            // the buffer (or resyncs from the live color on parse fail)
            // and drops focus. Mirrors the legacy
            // Editor_ColorPicker_OnLButtonDown's prelude at lines
            // 1740-1744. Done BEFORE chrome dispatch so the chrome
            // hit-test fires against the post-blur state.
            if (s_picker.hexFocused &&
                !PointInRect(pt, s_subRects.hex)) {
                if (!CommitHexBufferToColor()) ResyncHexBufferFromColor();
                s_picker.hexFocused = false;
                MarkPickerDirty();
            }
            // Relay B2 — gesture core dispatches the click. Passthrough = no region's rect
            // contained pt; the WndProc handles outside-panel dismiss + in-panel chrome
            // consume below.
            if (Chrome::Chrome_OnLButtonDown(hwnd, pt) ==
                Chrome::GestureResult::Consumed) {
                return 0;
            }
            // Out-of-bounds (capture routes mouse-far-from-panel here
            // during drag exit; non-drag clicks can't arrive here for
            // a top-level layered window). Uses LIVE window height
            // (per-mode) — see the legacy comment at the prior site.
            const int visH = (int)(s_picker.panelRect.bottom -
                                    s_picker.panelRect.top);
            const int bmpH = visH > 0 ? visH : s_pickerBmpH;
            if (pt.x < 0 || pt.x >= s_pickerBmpW ||
                pt.y < 0 || pt.y >= bmpH) {
                DismissPickerWithSelection();   // clicking away keeps the color; Esc reverts
                return 0;
            }
            // Inside the panel chrome but not on any registered region
            // (padding gutters) → consume but no action; prevents the
            // click from falling through to the editor canvas behind.
            if (PointInRect(pt, s_picker.panelRect)) return 0;
            // Outside the panel → dismiss-with-selection (no-op if no
            // pending change registered).
            DismissPickerWithSelection();
            return 0;
        }
        case WM_LBUTTONUP: {
            const POINT pt = {(LONG)(short)LOWORD(lParam),
                               (LONG)(short)HIWORD(lParam)};
            Chrome::Chrome_OnLButtonUp(hwnd, pt);
            // Relay B2 — re-establish session capture after the dispatcher's drag-end
            // release. NativePicker_Open sets SetCapture(s_pickerHwnd) so clicks OUTSIDE
            // the picker route here (with out-of-bounds coords) and dismiss the picker.
            // Re-setting capture here keeps drag semantics (BeginDrag still acquires; Up
            // still routes onUp + the dispatcher's own activeIdx reset) AND restores the
            // session capture. SetCapture is idempotent — no-op when the OS already says
            // hwnd holds it.
            if (GetCapture() != hwnd) SetCapture(hwnd);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const POINT pt = {(LONG)(short)LOWORD(lParam),
                               (LONG)(short)HIWORD(lParam)};
            Chrome::Chrome_OnMouseMove(hwnd, pt);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            // Relay B2 Pass-1 — wheel scrolls the stops table when gradient mode is active
            // and the table is scrollable. Chrome gesture core declines wheel routing by
            // design (amendment A5 D1); WndProc handles it directly. One notch =
            // kStopsScrollWheelStep rows.
            if (s_picker.mode == PickerMode::Gradient &&
                s_gradHits.hasScrollbar)
            {
                const int N =
                    (int)s_picker.editingSpec.gradStops.size();
                const float maxScroll = (float)std::max(0,
                    N - kStopsTableMaxVisible);
                if (maxScroll > 0.0f) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                    const float rows = -(float)delta / (float)WHEEL_DELTA
                                       * kStopsScrollWheelStep;
                    float newScroll = s_picker.stopsScrollRows + rows;
                    if (newScroll < 0.0f)      newScroll = 0.0f;
                    if (newScroll > maxScroll) newScroll = maxScroll;
                    if (newScroll != s_picker.stopsScrollRows) {
                        s_picker.stopsScrollRows = newScroll;
                        MarkPickerDirty();
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
            }
            return 0;
        }
        case WM_KILLFOCUS:
            // Lost activation → cancel any active drag (the dispatcher
            // releases its capture in CancelActiveDrag); then dismiss.
            Chrome::Chrome_OnCancel(hwnd);
            Editor_ColorPicker_DismissImmediate();
            return 0;
        case WM_NCDESTROY:
            s_pickerHwnd  = nullptr;
            s_pickerOwner = nullptr;
            s_pickerUsingNative = false;
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
