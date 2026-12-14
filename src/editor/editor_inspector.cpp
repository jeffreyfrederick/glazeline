// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor inspector implementation.
//
// Owns the inspector panel BODY. The mount-point (rect computation, hit-test helper, open-T
// global, kInspector*Px chrome-reserve geometry) stays in editor_chrome.{h,cpp} per the A2
// decision so the layout reserves are owned by chrome layout decisions.
//
// Section model (5a-2):
//   • Fixed section order keyed by stable internal identifiers (Path → Type → Identity →
//     Geometry → Typography → Behavior → Render → Animation → Effects(Bg/Ov/Sh) →
//     Structure).
//   • Collapsible sections render a left-edge chevron; click on the header row toggles
//     collapse state. Path and Type are non-collapsible (identity-load-bearing).
//   • Collapse state lives in a file-static map keyed by section identifier (NOT display
//     string) so future label-tuning doesn't reset user state. Session-scoped —
//     settings.json persistence is F15.
//   • Section-header hit rects published per-frame for click consumption via
//     Editor_Inspector_HandleClick.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_inspector.h"

#include <algorithm>
#include <cmath>
#include <cstdio>      // swprintf_s
#include <cwchar>      // wcslen
#include <fstream>     // GLAZELINE_INSPECTOR_TRACE file sink
#include <limits>      // F34a: numeric_limits for cyMax pass-through
#include <string>
#include <unordered_map>
#include <vector>

#include "editor_theme.h"      // EditorTheme, g_editorTheme
#include "editor_design_system.h"  // migration: EditorSpacing / EditorSemantic tokens
#include "editor_chrome.h"     // Editor_InspectorRect, g_inspectorOpenT,
                                // DrawEditorPanel
#include "editor_constants.h"  // Editor_EaseOutCubic
#include "editor_input.h"      // g_editorSelectIdx, g_activeProfileIdx,
                                // Editor_ActiveProfileMut, ApplyFullLayoutPipeline
#include "editor_undo.h"       // Editor_Undo_Begin/Commit/Abort
#include "editor_popup.h"      // 5b-3: Editor_ShowPopup + PopupItem
#include "editor_font_picker.h"  // Polish #8: Editor_ShowFontPicker (font_family row)
#include "editor_scrollbar.h"  // shared scrollbar primitive (post)
#include "editor_inspector_pickers.h"  // 5d: Editor_GradientEditor_Render
#include "editor_field.h"      // P2-S1: InspectorFieldVisualState + field bg tokens + Editor_Field_DrawBackground
#include "editor_overlay.h"    // LayoutTypeStr
#include "../app_config.h"     // g_cfg, AppConfig, EffectsConfig
#include "../render/render_layout.h" // ResolveWindowHeight (root container size.h commit)
#include "../scene_types.h"    // ZoneConfig, TextAlign,
                                // ZoneMode, RenderMode, Edges
#include "../render/render_d2d.h"  // g_rt, g_dynBrush, g_fmtDebug,
                                    // g_fmtInspectorHead/Val (legacy),
                                    // g_fmtInspectorHeader/Label/Value/Caption (design-system foundation)
#include "../render/render_brushes.h"  // MakeAlphaRampBrush — field-lozenge fill gradient
#include "../render/render_assets.h"   // g_assetBitmaps — inspector prefix icons (rows-2 / columns-2)

// Root-container size commit path: size.w writes pp.containerWidth, size.h
// writes pp.containerHeight. Both are drafty profile-data mutations with
// identical lifecycles — Editor_ApplyWindowSize keeps the runtime HWND in
// sync after either commit (no-op in editor mode where the user owns the
// HWND extent). g_windowHeight is the height-axis cache; width has no cache
// (ArtboardWidth reads containerWidth directly).
extern float         g_windowHeight;
bool Editor_ApplyWindowSize(HWND hwnd);

// ─── GLAZELINE_INSPECTOR_TRACE — env-gated trace channel ───────────────────
// Verbatim mirror of the GLAZELINE_DRAG_TRACE / GLAZELINE_HOVER_TRACE machinery in
// editor_input.cpp. Env-gated; one cached static bool after first probe. File-sink mirrors
// via GLAZELINE_TRACE_LOG (shared with every other trace channel — one log path serves the
// whole editor).
//
// Cost when GLAZELINE_INSPECTOR_TRACE is unset: one GetEnvironmentVariableW at first call,
// then a cached bool branch on every subsequent call. Zero allocation, zero formatting,
// zero file IO in the disabled path. The field-rect emit runs per-frame
// per-visible-editable-field so callers MUST guard the swprintf_s with
// Editor_InspectorTraceEnabled().
namespace {
    bool         s_itEnabled = false, s_itProbed = false;
    std::wstring s_itPath;
    void InspectorTraceProbe() {
        if (s_itProbed) return;
        s_itProbed = true;
        wchar_t b[8] = {};
        DWORD n = GetEnvironmentVariableW(L"GLAZELINE_INSPECTOR_TRACE", b, 8);
        s_itEnabled = (n > 0 && b[0] == L'1');
        if (!s_itEnabled) return;
        wchar_t p[MAX_PATH] = {};
        DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_TRACE_LOG", p, MAX_PATH);
        if (pl > 0 && pl < MAX_PATH) s_itPath = p;
    }
}
bool Editor_InspectorTraceEnabled() { InspectorTraceProbe(); return s_itEnabled; }
void Editor_InspectorTrace(const wchar_t* line) {
    InspectorTraceProbe();
    if (!s_itEnabled) return;
    OutputDebugStringW(line);
    if (s_itPath.empty()) return;
    std::ofstream f(s_itPath, std::ios::binary | std::ios::app);
    if (!f.is_open()) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return;
    std::string buf((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, buf.data(), n, nullptr, nullptr);
    f << buf;
}

// ─── Design-system spacing reference ────────────────
// 4/8 grid. Base unit = 8. Margins, padding, and inter-element gaps inside the inspector
// reference EditorSpacing / EditorSemantic tokens from editor_design_system.h.
// Inspector-specific constants below redefine to design-system tokens at their RHS; direct
// spacing usage at call sites references the design-system token that matches the semantic.
//
// PROPAGATION PATTERN: every spacing decision in this file flows through EditorSpacing::sN
// (primitives) or EditorSemantic::* (semantic aliases). No raw numeric literals for
// spacing/sizing; if a value doesn't fit the scale, the design is wrong — reconsider before
// adding an exception. All exceptions carry inline reasoning.
//
// The historical kSpace4/8/12/16/24 file-local aliases were deleted; consumers now
// reference design-system tokens directly.

// ─── Inspector body layout constants (now token-anchored) ─────────────────
// The Width / RightGap / TopGap / BottomReserve constants stay in chrome
// because they participate in the editor shell's reserve computation; these
// govern internal layout of the panel body and have no chrome-mount
// consumer.
//
// kInspectorContentPadY stays at 12 (EditorSpacing::s12) deliberately: 16
// reads too generous above the breadcrumb / first section header, and 8 is
// too tight; 12 is the documented 4-grid exception per the foundation
// spacing scale (no semantic alias fits — paddingPanel=16, paddingControl=8).
static constexpr float kInspectorContentPadX     = EditorSemantic::paddingPanel;
static constexpr float kInspectorContentPadY     = EditorSpacing::s12;
static constexpr float kInspectorSectionGapY     = EditorSemantic::gapSection;
// Field-row geometry tokens. Field = the lozenge / hit-rect / text rect (all four agree at
// kInspectorFieldH). Row pitch = field + inter-field gap; cy advances by kInspectorRowH
// between rows so each field reads as a distinct chip with breathing room above/below. The
// four-place invariant: drawn lozenge / text vertical-centering / hit rect / row pitch all
// derive from these two values.
//
// kInspectorFieldH: TRY 24 (strict 8-grid, 8×3). Fallback is 20 if 24 reads too tall /
// radius under-rounded / text floats — flip this one constant and rebuild. The user makes
// the visual call.
static constexpr float kInspectorFieldH          = 24.0f;
static constexpr float kInspectorFieldGap        = EditorSemantic::gapTight;
static constexpr float kInspectorRowH            = kInspectorFieldH + kInspectorFieldGap;
// kInspectorHeaderH is a HEIGHT, not a gap. Value matches gapSection (s16) but the semantic
// is height, not gap — primitive direct keeps the semantics honest.
static constexpr float kInspectorHeaderH         = EditorSpacing::s16;

// Label column width ratio — the proportion of the value cell's width taken by the
// key/label column. Single source of truth; eight call sites across the field lambdas
// reference this token. Was inlined as `cxW * 0.34f` at every site before the foundation
// slice.
static constexpr float kInspectorLabelColRatio   = 0.34f;

// ─── F34a scroll constants ────────────────────────────────────────────────
// One wheel notch = 3 row-heights worth of scroll. WHEEL_DELTA = 120 is the Win32
// single-notch unit; deltas come in as multiples of 120.
static constexpr float kInspectorWheelStep    = 3.0f * kInspectorRowH;
// Scrollbar geometry.
static constexpr float kInspectorScrollbarW       = 6.0f;
static constexpr float kInspectorScrollbarMarginR = 2.0f;
static constexpr float kInspectorScrollbarMinThumb = 20.0f;
static constexpr float kInspectorScrollbarTrackA   = 0.10f;
static constexpr float kInspectorScrollbarThumbA   = 0.40f;

// Content right-edge → scrollbar left-edge: EditorSpacing::s12 breath. The
// full right-reserve = scrollbar (6) + right-edge margin (2) + breath (12)
// = 20px. ALWAYS reserved (independent of whether content currently
// overflows the inspector's interior) so content position stays invariant
// to scrollbar visibility — no reflow when content crosses the scrollable
// threshold. Asymmetric vs left-pad (paddingPanel = s16) because the
// scrollbar lives only on the right; the right gutter is naturally wider.
// Primitive direct (not a semantic alias) — 4-grid scrollbar exception
// alongside the documented track / margin / minimum-thumb exceptions.
static constexpr float kInspectorScrollGutterPad   = EditorSpacing::s12;
static constexpr float kInspectorScrollGutterTotal =
    kInspectorScrollbarW
  + kInspectorScrollbarMarginR
  + kInspectorScrollGutterPad;  // = 20

// Width reserved for the section-header chevron glyph.
static constexpr float kInspectorChevronW = EditorSemantic::gapSection;

// ─── Field-lozenge token (foundational inspector visual) ──────────────────
// Three-state background drawn behind every focusable text + numeric field
// (drawEditableTextField, drawEditableNumField, drawEditableNullableNumField). Render order
// inside the helper: base fill → vertical linear gradient overlay → stroke (two-layer for
// enabled states). All pieces composite onto the inspector panel; no clip / translation /
// text positioning is affected.
//
// Two-layer stroke (enabled states): flat dim #585858 around the full rounded rect, then a
// horizontal top-edge highlight (transparent → #D3D3D3 center → transparent) drawn via
// DrawRoundedRectangle clipped to a thin strip at the top — the rounded-rect path curves
// the highlight with the corners while the L→R gradient gives the top-lit falloff along the
// wide axis (room for the falloff to read, unlike a radial brush on a 1px hairline).
//
// Focus pulse (EnabledFocused only): the top-highlight center color brightens 1.0 → 1.25×
// (clamped to white) on a cosine cycle — never dims below the static base #D3D3D3. Drives a
// visible "highlight breathes brighter" effect at the same place the eye already lands.
// Orthogonal field-state axes — encoded as (state enum, focused bool):
//   STATE axis ("has committed value")
//     • Disabled         — field is non-editable in current context
//     • EnabledInherited — editable but no value set yet ("(inherited)" on nullables,
//       "(inherits role)" on text). No SHINE (Layer B top highlight) — visually signals "no
//       value here yet."
//     • EnabledSet       — editable and has a committed value. Draws the SHINE as the
//       field's value affordance.
//
//   FOCUS axis (separate `bool focused` parameter on the helpers)
//     • Not focused — static render
//     • Focused    — PULSE applied to gradBot (fill bottom band) and, if Layer B is drawn,
//       the highlight center. Pulse is what makes focus visible even on an inherited field
//       that has no shine — the breathing fill IS the focus signal in that state.
//
// State table:
//                        PULSE (focused)   SHINE (Layer B drawn)
//   Disabled              —                 no
//   EnabledInherited      yes (fill only)   no
//   EnabledSet            yes (fill+layer)  yes
// Part 2: InspectorFieldVisualState + the field background tokens (corner / stroke /
// top-highlight / focus-pulse / colors) + the Editor_Field_DrawBackground painter live in
// editor_field.h now. The text-editing constants below (kInsFieldTextPadX + the caret
// tokens) stay here — they belong to drawFocusedFieldBox, not the shared background
// vocabulary.

// Horizontal text inset INSIDE the lozenge. Single source of truth — all
// three paths that touch field-text position MUST reference this:
//   1. unfocused text draw (drawEditableTextField / NumField /
//      NullableNumField / Dropdown)
//   2. focused text draw (drawFocusedFieldBox)
//   3. hit-test caret resolution (InspectorHitTestClickToCaret)
// Disagreement between these paths makes text JUMP when the user clicks
// in (paths 1 vs 2 disagree on text origin) or makes caret land on the
// wrong glyph (paths 2 vs 3 disagree on layout offset). Value (8) chosen
// to clear the kInsFieldCornerRadius (7.5) — at 4px the text crowds the
// curve; at 8px it clears. Semantic: padding INSIDE a control surface.
static constexpr float kInsFieldTextPadX               = EditorSemantic::paddingControl;

// Prefix-inside-field mode (W/H/X/Y short-glyph numerics). Reserves a
// fixed slot INSIDE the lozenge for the prefix glyph; the editable value
// region starts AFTER the slot. The slot lives BETWEEN kInsFieldTextPadX
// (corner-radius clearance) and the value text — pad still buffers
// against the curve, prefix sits flush after the pad, value starts past
// the slot.
//
// LOAD-BEARING INVARIANT — kFieldPrefixSlotW must appear in ALL FOUR
// x-position paths inside the prefix lambda. Any miss → clicks / caret /
// selection land offset by the slot width. The fork into
// drawEditableNumFieldPrefix + InspectorHitTestClickToCaretPrefix +
// drawFocusedFieldBox(prefixInsetL=) is designed to CONTAIN the offset:
//   path 1 — unfocused draw origin   : valRect.left + kInsFieldTextPadX + kFieldPrefixSlotW
//   path 2 — focused draw (text/caret/selection)
//                                    : interiorL via drawFocusedFieldBox's prefixInsetL param
//   path 3 — hit-test interiorL      : InspectorHitTestClickToCaretPrefix
//                                      adds kFieldPrefixSlotW past the pad
//   path 4 — maxwidth / interiorW    : halfW - 2*kInsFieldTextPadX - kFieldPrefixSlotW
//                                      (unfocused path) + drawFocusedFieldBox's
//                                      interiorW computation (focused path)
// Plus: Editor_Inspector_HandleMouseMove (drag-select) MUST route to
// InspectorHitTestClickToCaretPrefix when s_focusedFieldIsPrefix is true.
//
// 20px chosen to: clear the kInsFieldCornerRadius (7.5) on the left,
// fit a single Geist Regular 13 glyph (X/Y/W/H) with breath, divide
// cleanly into the 8-grid (8 + 12 = 20). Tune after first render vs
// the mockup.
static constexpr float kFieldPrefixSlotW               = 20.0f;

// Text-prefix slot width — wider than the single-glyph numeric slot
// so it fits the IDENTITY "ROLE" label at g_fmtInspectorPrefix
// (ExtraBold 13). 36 px chosen to cover "ROLE" (~32 px measured) plus
// ~4 px of typographic breath so ID (the shorter sibling, right-
// aligned within the same slot via TRAILING text alignment) doesn't
// kiss the slot's right edge. Shared by ROLE and ID so both VALUES
// align at the same x.
//
// Why a separate token instead of expanding the numeric slot: the
// numeric prefix (X/Y/W/H) is one glyph and benefits from a tight
// 20 px slot — widening it would push every Geometry value 16 px to
// the right with no benefit. Per-field slot width is the model (see
// InspectorPrefixSlotW), but the two specific values stay distinct
// constants so each domain owns its calibration.
static constexpr float kFieldPrefixSlotTextW           = 36.0f;

// Breathing gap between the prefix slot's right edge and the value text's left edge.
// PER-FIELD (mirrors InspectorPrefixSlotW's per-field model) — text prefixes want more
// visual breath after the longer caps label, numeric prefixes want a tight gap so the value
// reads as the dominant content:
//   ROLE / ID (text)     → 12 px
//   W / H / X / Y (num)  →  4 px
// Without a gap, the prefix label butts directly against the value glyph ("Wcustomer_view"
// / "ROLEcustomer_view"), reading as one typographic blob rather than label-then-value.
//
// LOAD-BEARING — the gap participates in the five-facet offset invariant on top of the slot
// width. Total prefix-induced left offset past the pad = InspectorPrefixSlotW(f) +
// InspectorPrefixGap(f), surfaced via InspectorPrefixValueOffsetW. All five facets (value
// origin / focused draw / hit-test interiorL / scroll clip / maxwidth) MUST consume the
// combined offset; if any one consumes only the slot or the wrong per-field gap,
// click-to-caret lands off by the per-field delta. The prefix lambdas compute the combined
// offset once per call via slotW + per-field gap; the prefix RENDER slot stays at the bare
// slotW so the TRAILING-aligned glyph hugs the slot's right edge, with the gap as
// unclickable dead space.
//
// InspectorPrefixGap(f) lives alongside InspectorPrefixSlotW(f) — see below for the
// function body (defined after InspectorFieldId is in scope).

// Paired-row inter-pair gap (X+Y on one row, W+H on the next).
// EditorSemantic::gapTight lands the right lozenge edge exactly at cx1
// (= outer.right - kInspectorScrollGutterTotal) — scrollbar gutter
// respected for free. halfW = (cxW - kInspectorPairGap) / 2.
static constexpr float kInspectorPairGap               = EditorSemantic::gapTight;

// Editing-caret geometry (kInsCaretInsetY = 7.0, kCaretWidth = 2.0) lives in editor_field.h
// alongside the field tokens.

// ─── TYPE-section node badges ───────────────────────────────────
// Bordered-chip family for the TYPE section: each badge declares a node's hierarchy role /
// kind / layout direction. Rendered as a rounded pill with
// (1) a saturated hue border, (2) a dark same-hue fill, (3) caption text in
// the same saturated hue. Same chip family as the field lozenges (shares
// kInsFieldCornerRadius / kInsFieldStrokeWidth) — visually they read as one vocabulary at
// smaller height (kBadgeHeight) + tighter typography (g_fmtInspectorCaption Medium 11).
//
// Mapping (all predicates against sd = p.debugRects[selIdx]):
//   • Root      — sd.parentIdx == -1
//   • Container — sd.isContainer
//   • Zone      — !sd.isContainer
//   • Parent    — any other rect has parentIdx == selIdx (O(N) scan)
//   • Child     — sd.parentIdx != -1
//   • Row       — sd.isContainer && sd.type == LayoutType::Row
//   • Column    — sd.isContainer && sd.type == LayoutType::Column
// All applicable badges render together. Container and Parent co-occur in this engine
// (every container has children); they're kept as DISTINCT badges deliberately — "what it
// is" vs "its hierarchy role" — per the original TYPE-section intent.
//
// NO Grid badge. The engine is grid-based throughout — every container is solved with
// grid-style math under the hood — so "Grid" doesn't distinguish anything at the inspector
// level. A LayoutType::Grid container shows NO direction badge (Container · Parent ·
// Root/Child only); the CONTAINER/GEOMETRY section already surfaces grid-cell dims when
// applicable. Deliberately NOT mapped to Row or Column — a grid isn't either, and the
// lozenge palette would mislead.
enum class InspectorBadgeKind : int {
    Container = 0,
    Parent,
    Root,
    Zone,
    Child,
    Row,
    Column,
    _Count
};

struct InspectorBadgeStyle {
    const wchar_t* label;
    D2D1_COLOR_F   border;   // == text color (saturated hue)
    D2D1_COLOR_F   fill;     // dark same-hue
};

// Order MUST match InspectorBadgeKind. Colors are the locked palette from
// the build instruction; each pair is a saturated hue (border + text) over
// a dark same-hue background.
static constexpr InspectorBadgeStyle kBadgeStyles[(int)InspectorBadgeKind::_Count] = {
    // Container — red    border #FF6467 / fill #3B1C1D
    { L"Container",
        { 0xFF/255.0f, 0x64/255.0f, 0x67/255.0f, 1.0f },
        { 0x3B/255.0f, 0x1C/255.0f, 0x1D/255.0f, 1.0f } },
    // Parent    — blue   border #7BA2DA / fill #162456
    { L"Parent",
        { 0x7B/255.0f, 0xA2/255.0f, 0xDA/255.0f, 1.0f },
        { 0x16/255.0f, 0x24/255.0f, 0x56/255.0f, 1.0f } },
    // Root      — green  border #79E791 / fill #032E15
    { L"Root",
        { 0x79/255.0f, 0xE7/255.0f, 0x91/255.0f, 1.0f },
        { 0x03/255.0f, 0x2E/255.0f, 0x15/255.0f, 1.0f } },
    // Zone      — amber  border #F5A524 / fill #3A2606
    // (recolored from neutral grey #D9D9D9/#0A0A0A in the follow-up:
    //  the Grid badge retired, freeing the amber palette for Zone —
    //  the engine surfaces leaves often enough that giving them a hue
    //  reads better than the neutral chip.)
    { L"Zone",
        { 0xF5/255.0f, 0xA5/255.0f, 0x24/255.0f, 1.0f },
        { 0x3A/255.0f, 0x26/255.0f, 0x06/255.0f, 1.0f } },
    // Child     — purple border #8987FF / fill #3C0366
    { L"Child",
        { 0x89/255.0f, 0x87/255.0f, 0xFF/255.0f, 1.0f },
        { 0x3C/255.0f, 0x03/255.0f, 0x66/255.0f, 1.0f } },
    // Row       — teal   border #69C7F9 / fill #052F4A
    { L"Row",
        { 0x69/255.0f, 0xC7/255.0f, 0xF9/255.0f, 1.0f },
        { 0x05/255.0f, 0x2F/255.0f, 0x4A/255.0f, 1.0f } },
    // Column    — crimson border #FF3776 / fill #3F0014
    { L"Column",
        { 0xFF/255.0f, 0x37/255.0f, 0x76/255.0f, 1.0f },
        { 0x3F/255.0f, 0x00/255.0f, 0x14/255.0f, 1.0f } },
};

// Badge box dimensions. Height (20) is denser than the 24-px field row —
// badges are secondary identifiers, not interactive surfaces. kBadgePadX
// mirrors kInsFieldTextPadX (both EditorSemantic::paddingControl = 8) so
// glyphs clear the rounded-corner curve (radius 7.5).
static constexpr float kBadgeHeight = 20.0f;
static constexpr float kBadgePadX   = EditorSemantic::paddingControl;
static constexpr float kBadgeGap    = EditorSemantic::gapTight;
static constexpr float kBadgeRowGap = EditorSpacing::s4;

// Maximum simultaneous badges per node. The data model produces at most
// 4 in practice (e.g. Container + Parent + Child + Row), but the static
// array sizes for the full enum range so the writer never has to know
// the maximum at the call site.
static constexpr int kMaxBadgesPerNode = (int)InspectorBadgeKind::_Count;

// Canonical render order for the badge row, independent of predicate
// evaluation order in InspectorComputeNodeBadges. Smaller rank renders
// first (leftward). Sequence:
//   0  Container / Zone   — node kind (mutually exclusive; share rank)
//   1  Column             — layout direction (cross-axis)
//   2  Row                — layout direction (main-axis)
//   3  Parent             — hierarchy role (has children)
//   4  Child              — hierarchy role (has a parent)
//   5  Root               — hierarchy role (top of tree)
// "What it is" (kind) leftmost, "how it's laid out" (direction) next,
// "where it sits in the tree" (hierarchy) rightmost. Container and
// Zone share rank 0 because no node carries both — the slot is the
// node-kind slot regardless of which one fills it.
static constexpr int InspectorBadgeRank(InspectorBadgeKind k) {
    switch (k) {
        case InspectorBadgeKind::Container: return 0;
        case InspectorBadgeKind::Zone:      return 0;
        case InspectorBadgeKind::Column:    return 1;
        case InspectorBadgeKind::Row:       return 2;
        case InspectorBadgeKind::Parent:    return 3;
        case InspectorBadgeKind::Child:     return 4;
        case InspectorBadgeKind::Root:      return 5;
        case InspectorBadgeKind::_Count:    break;
    }
    return 100;  // unreachable — _Count is the sentinel, never a real badge
}

// Populate `out` with the applicable badges for the rect at `selIdx`,
// sorted by InspectorBadgeRank. Predicate evaluation order inside this
// function is incidental — the sort at the tail is the single source of
// truth for display sequence. Returns the count written.
//
// Parent-detection is an O(N) scan over p.debugRects looking for any rect
// whose parentIdx == selIdx. Inspector renders for ONE selection per frame
// and N is small (typical profile <30 rects), so the cost is negligible.
static int InspectorComputeNodeBadges(int selIdx,
                                       const std::vector<LayoutDebugRect>& rects,
                                       InspectorBadgeKind out[kMaxBadgesPerNode])
{
    if (selIdx < 0 || selIdx >= (int)rects.size()) return 0;
    const auto& sd = rects[(size_t)selIdx];
    int n = 0;
    if (sd.isContainer)   out[n++] = InspectorBadgeKind::Container;

    bool hasChildren = false;
    for (const auto& r : rects) {
        if (r.parentIdx == selIdx) { hasChildren = true; break; }
    }
    if (hasChildren)      out[n++] = InspectorBadgeKind::Parent;

    if (sd.parentIdx == -1) out[n++] = InspectorBadgeKind::Root;
    if (!sd.isContainer)    out[n++] = InspectorBadgeKind::Zone;
    if (sd.parentIdx != -1) out[n++] = InspectorBadgeKind::Child;

    if (sd.isContainer) {
        switch (sd.type) {
            case LayoutType::Row:    out[n++] = InspectorBadgeKind::Row;    break;
            case LayoutType::Column: out[n++] = InspectorBadgeKind::Column; break;
            // Grid containers: deliberately no direction badge. The engine
            // is grid-based throughout, so "Grid" isn't a meaningful
            // distinguishing tag. The CONTAINER/GEOMETRY section already
            // surfaces grid-cell dims when applicable. Mapping Grid →
            // Row/Column would mislead — a grid is neither.
            case LayoutType::Grid:   break;
            case LayoutType::Unset:  break;
        }
    }

    // Sort by canonical rank so the row reads in the same sequence
    // regardless of node type or which predicates fire. n is at most
    // ~5 in practice, well under any algorithmic threshold.
    std::sort(out, out + n,
              [](InspectorBadgeKind a, InspectorBadgeKind b) {
                  return InspectorBadgeRank(a) < InspectorBadgeRank(b);
              });
    return n;
}

// ─── Collapse-state map (file-static, session-scoped) ──────────────────────
// Keys are stable internal identifiers (per A6); display strings live next to the section
// calls. An ABSENT entry means "use the section's default collapsed state" — explicit
// writes only happen when the user toggles.
//
// Session-scoped: not persisted to settings.json this slice (F15 follow-up). Storage shape
// (string → bool) chosen so future serialization is trivial.
static std::unordered_map<std::wstring, bool> s_collapseState;

static bool InspectorIsCollapsed(const wchar_t* key, bool defaultCollapsed)
{
    auto it = s_collapseState.find(key);
    return (it != s_collapseState.end()) ? it->second : defaultCollapsed;
}

static void InspectorToggleCollapsed(const wchar_t* key, bool defaultCollapsed)
{
    const bool cur = InspectorIsCollapsed(key, defaultCollapsed);
    s_collapseState[key] = !cur;
}

// ─── Section-header hit rects (published per frame, consumed at click) ─────
// Re-populated every RenderInspectorPanel call so the hit zones track the
// live panel layout (slide-in tween, collapse-driven re-flow). Non-
// collapsible sections (Path, Type) do not publish a hit rect.
struct InspectorHeaderHit {
    D2D1_RECT_F    rect;
    const wchar_t* key;
    bool           defaultCollapsed;
};
static std::vector<InspectorHeaderHit> s_headerHits;

// ─── Editable field state (5a-4 / 5b-1 extension) ──────────────────────────
// Stable per-field identity so the buffer / hit rect surfaces survive
// recompiles within an edit gesture (debugRects rebuild can reorder
// indices; the field id stays constant for the duration of one focus).
//
// 5a: numeric Geometry fields only. 5b extends with text / dropdown /
// multi-select / nullable-override widgets — see InspectorWidgetKind
// below for the dispatch fan-out.
enum class InspectorFieldId : int {
    None,
    // ── 5a Geometry (Number) ──
    PositionX,
    PositionY,
    SizeW,
    SizeH,
    // ── 5b Identity (Text) ──
    RoleId,
    ZoneId,
    // ── 5b Behavior ──
    AlignmentDropdown,
    SyncGroup,             // picker; "(new...)" enters Text edit on this same field
    // ── 5b Render ──
    RenderModeDropdown,
    EdgesLeft,
    EdgesRight,
    EdgesTop,
    EdgesBottom,
    FadeEdgesLeft,
    FadeEdgesRight,
    FadeWidth,
    // ── 5b Typography (Nullable Number) ──
    FontSize,
    ScrollSpeed,
    // Font — per-zone content font. Picker over the machine-installed font list, with an
    // "(inherit)" reset at the top.
    FontFamily,
    // per-zone weight + italic dropdowns. Dropdowns (drawEditableDropdown vocabulary)
    // backed by Editor_ShowPopup with fixed preset lists:
    // (inherit)/Light/Regular/Medium/Bold/Black for weight, (inherit)/Regular/Italic for
    // italic.
    FontWeight,
    FontItalic,
    // ── F33-3 Shadow editing ──
    ShadowSide,         // Dropdown (LEFT/RIGHT); RegionShadow.side
    ShadowWidth,        // Number;  RegionShadow.width
    ShadowAlpha,        // Number;  RegionShadow.alpha
    // ── F33-4 Effects toggles + overlay opacity ──
    OverlayOpacity,     // Number;  RegionOverlay.opacity
    BackgroundEnabled,  // EffectsEnabledToggle; RegionBackground.enabled
    OverlayEnabled,     // EffectsEnabledToggle; RegionOverlay.enabled
    ShadowEnabled,      // EffectsEnabledToggle; RegionShadow.enabled
    // ── — grid container params (4 pills) ── Container-bound (not zone-bound); commit
    // targets the selected grid container's ProfileLayout. Rows/Cols >= 1; Gaps >= 0;
    // shrink that would orphan placed children refuses with flash.
    GridRows,           // Number; ProfileLayout.rows
    GridCols,           // Number; ProfileLayout.columns
    GridRowGap,         // Number; ProfileLayout.rowGap
    GridColGap,         // Number; ProfileLayout.columnGap
    // Synthetic field id used as the FLASH target for the matrix drag-pick. The matrix
    // isn't a focusable field (no buffer / no commit branch), but the orphan-refuse path
    // needs a target the existing InspectorTriggerFieldFlash mechanism can address. The
    // matrix render block matches on this id to draw a refuse-flash outline around the dot
    // grid.
    GridMatrix,
    // ── Gradient editor Part 1 — discrete-click controls ── Region-agnostic ids; the
    // InspectorFieldHit carries gradRegion (Background / Overlay) + gradAux (stop INDEX for
    // per-stop controls, preset ANGLE for GradAnglePreset). All five dispatch through
    // InspectorHandleGradientClick via InspectorWidgetKind::GradientButton.
    GradAnglePreset,    // chip click → set ColorSpec.gradAngle = gradAux
    GradStopSelect,     // handle / row click → set selection (no mutation)
    GradStopColor,      // swatch click → open color picker for the stop
    GradAddStop,        // "+" header → insert a stop (largest-gap midpoint)
    GradDeleteStop,     // "−" row → delete the stop (≥2-stop floor)
    // ── Gradient editor Part 1 — typed-edit (click-to-type) ── FocusableNumber fields;
    // flow through the normal edit machinery. The edit state carries gradRegion +
    // gradStopIdx; commit lands in the gradient branch of InspectorCommitFocusedField.
    GradStopPos,        // stop position %  (0..100 → position 0..1)
    GradStopOpacity,    // stop opacity %   (0..100 → color.a 0..1)
    GradAngle,          // gradient angle in degrees (normalized [0,360))
};

// Stable wide-string name for each InspectorFieldId. Used exclusively by
// the GLAZELINE_INSPECTOR_TRACE emit sites — keep the strings stable
// across refactors because scenario scripts grep on them.
static const wchar_t* InspectorFieldName(InspectorFieldId f) {
    switch (f) {
        case InspectorFieldId::None:               return L"None";
        case InspectorFieldId::PositionX:          return L"PositionX";
        case InspectorFieldId::PositionY:          return L"PositionY";
        case InspectorFieldId::SizeW:              return L"SizeW";
        case InspectorFieldId::SizeH:              return L"SizeH";
        case InspectorFieldId::RoleId:             return L"RoleId";
        case InspectorFieldId::ZoneId:             return L"ZoneId";
        case InspectorFieldId::AlignmentDropdown:  return L"AlignmentDropdown";
        case InspectorFieldId::SyncGroup:          return L"SyncGroup";
        case InspectorFieldId::RenderModeDropdown: return L"RenderModeDropdown";
        case InspectorFieldId::EdgesLeft:          return L"EdgesLeft";
        case InspectorFieldId::EdgesRight:         return L"EdgesRight";
        case InspectorFieldId::EdgesTop:           return L"EdgesTop";
        case InspectorFieldId::EdgesBottom:        return L"EdgesBottom";
        case InspectorFieldId::FadeEdgesLeft:      return L"FadeEdgesLeft";
        case InspectorFieldId::FadeEdgesRight:     return L"FadeEdgesRight";
        case InspectorFieldId::FadeWidth:          return L"FadeWidth";
        case InspectorFieldId::FontSize:           return L"FontSize";
        case InspectorFieldId::ScrollSpeed:        return L"ScrollSpeed";
        case InspectorFieldId::FontFamily:         return L"FontFamily";
        case InspectorFieldId::FontWeight:         return L"FontWeight";
        case InspectorFieldId::FontItalic:         return L"FontItalic";
        case InspectorFieldId::ShadowSide:         return L"ShadowSide";
        case InspectorFieldId::ShadowWidth:        return L"ShadowWidth";
        case InspectorFieldId::ShadowAlpha:        return L"ShadowAlpha";
        case InspectorFieldId::OverlayOpacity:     return L"OverlayOpacity";
        case InspectorFieldId::BackgroundEnabled:  return L"BackgroundEnabled";
        case InspectorFieldId::OverlayEnabled:     return L"OverlayEnabled";
        case InspectorFieldId::ShadowEnabled:      return L"ShadowEnabled";
        case InspectorFieldId::GridRows:           return L"GridRows";
        case InspectorFieldId::GridCols:           return L"GridCols";
        case InspectorFieldId::GridRowGap:         return L"GridRowGap";
        case InspectorFieldId::GridColGap:         return L"GridColGap";
        case InspectorFieldId::GridMatrix:         return L"GridMatrix";
        case InspectorFieldId::GradAnglePreset:    return L"GradAnglePreset";
        case InspectorFieldId::GradStopSelect:     return L"GradStopSelect";
        case InspectorFieldId::GradStopColor:      return L"GradStopColor";
        case InspectorFieldId::GradAddStop:        return L"GradAddStop";
        case InspectorFieldId::GradDeleteStop:     return L"GradDeleteStop";
        case InspectorFieldId::GradStopPos:        return L"GradStopPos";
        case InspectorFieldId::GradStopOpacity:    return L"GradStopOpacity";
        case InspectorFieldId::GradAngle:          return L"GradAngle";
    }
    return L"?";
}

// human-readable labels for the weight + italic dropdowns. Separate from FontWeightStr
// (config_parse.cpp) which emits lowercase JSON tokens ("light", "bold") — the inspector
// wants capitalized presentation ("Light", "Bold"). The 0-sentinel (inherit) gets the
// standard "(inherit)" label the rest of the inspector uses for unset-overrides.
//
// Six-item preset for weight: Light/Regular/Medium/Bold/Black skips Thin/SemiBold/ExtraBold
// from the picker (less common in signage), though ParseFontWeight still understands those
// tokens for hand-authored JSON edge cases.
static const wchar_t* FontWeightDisplay(DWRITE_FONT_WEIGHT w) {
    if ((int)w == 0) return L"(inherit)";
    switch (w) {
        case DWRITE_FONT_WEIGHT_THIN:       return L"Thin";
        case DWRITE_FONT_WEIGHT_LIGHT:      return L"Light";
        case DWRITE_FONT_WEIGHT_REGULAR:    return L"Regular";
        case DWRITE_FONT_WEIGHT_MEDIUM:     return L"Medium";
        case DWRITE_FONT_WEIGHT_SEMI_BOLD:  return L"SemiBold";
        case DWRITE_FONT_WEIGHT_BOLD:       return L"Bold";
        case DWRITE_FONT_WEIGHT_EXTRA_BOLD: return L"ExtraBold";
        case DWRITE_FONT_WEIGHT_BLACK:      return L"Black";
        default:                            return L"Regular";
    }
}

// Tri-state italic label. 0 = inherit / 1 = explicitly Regular / 2 =
// Italic. Lined up with ZoneConfig::fontItalic's documented sentinels.
static const wchar_t* FontItalicDisplay(int tri) {
    switch (tri) {
        case 1:  return L"Regular";
        case 2:  return L"Italic";
        case 0:  default: return L"(inherit)";
    }
}

// Prefix-mode predicate. Fields whose label renders INSIDE the lozenge as a fixed-width
// prefix instead of in the separate label column. Every text-position path that hits one of
// these fields must use the prefix variant: drawEditableNumFieldPrefix /
// drawEditableTextFieldPrefix at draw time, drawFocusedFieldBox(prefixInsetL=...) when
// focused, InspectorHitTestClickToCaretPrefix(..., slotW) when click-routing or
// drag-selecting. The field id IS the source of truth for mode — no per-hit flag needed.
//
// Numeric prefix family: X/Y/W/H (one glyph, 20 px slot). Text prefix family:    ROLE/ID
// (label caps, 36 px shared slot). RoleId/ZoneId removed. The visual revert flipped the
// live render dispatch for RoleId/ZoneId to drawEditableTextField (the non-prefix lambda,
// separate label column + full-lozenge value at +4 from rect.left) but this predicate was
// left claiming they were prefix-mode (+52 from rect.left). That's the 48 px hit-test bias
// the user reported as "click on last char doesn't land at end" — render drew the value
// text at +4 while the hit-test interpreted clicks against a +52 layout origin. Aligning
// the predicate with the actual render dispatch dissolves the bias.
static bool InspectorFieldIsPrefix(InspectorFieldId f) {
    return f == InspectorFieldId::PositionX ||
           f == InspectorFieldId::PositionY ||
           f == InspectorFieldId::SizeW     ||
           f == InspectorFieldId::SizeH;
}

// Prefix glyph for prefix-mode field IDs. Numeric prefixes are one
// char (X/Y/W/H, single-glyph caps for the geometry vocabulary);
// text prefixes are short labels authored at their FINAL casing —
// no blanket uppercase transform downstream, so the literals
// render verbatim:
//   "Role"  title-case (common noun — title-case reads as a tag,
//                       all-caps would look like a CSS class)
//   "ID"    all-caps initialism (initialisms keep caps in any
//                       casing convention; "Id" would look wrong)
// Used as the slot decoration inside the prefix draw lambdas.
// Other field ids return L"" (caller must guard via
// InspectorFieldIsPrefix first).
static const wchar_t* InspectorPrefixGlyph(InspectorFieldId f) {
    switch (f) {
        case InspectorFieldId::PositionX: return L"X";
        case InspectorFieldId::PositionY: return L"Y";
        case InspectorFieldId::SizeW:     return L"W";
        case InspectorFieldId::SizeH:     return L"H";
        case InspectorFieldId::RoleId:    return L"Role";
        case InspectorFieldId::ZoneId:    return L"ID";
        default:                          return L"";
    }
}

// Per-field prefix slot width. Numeric and text prefix families have
// distinct widths; this is the single source of truth queried by the
// hit-test path + the drag-select dispatch + (call sites pass it
// directly into the draw lambdas via their own constants — they own
// the SAME value but at compile time for slot-rect geometry).
//
// LOAD-BEARING: must agree with the constant passed at the draw sites
// — drawEditableNumFieldPrefix uses kFieldPrefixSlotW (20),
// drawEditableTextFieldPrefix uses kFieldPrefixSlotTextW (36). If
// this lookup returns a different value than the draw-time slot, the
// hit-test interiorL diverges from where the value text was actually
// drawn and click-to-caret lands offset.
static float InspectorPrefixSlotW(InspectorFieldId f) {
    // RoleId/ZoneId removed (see InspectorFieldIsPrefix banner).
    switch (f) {
        case InspectorFieldId::PositionX:
        case InspectorFieldId::PositionY:
        case InspectorFieldId::SizeW:
        case InspectorFieldId::SizeH:
        case InspectorFieldId::GridRows:
        case InspectorFieldId::GridCols:
        case InspectorFieldId::GridRowGap:
        case InspectorFieldId::GridColGap: return kFieldPrefixSlotW;
        default:                           return 0.0f;
    }
}

// Per-field gap between the prefix slot's right edge and the value
// text's left edge. Docstring on the forward-declaration comment
// earlier in the file. Numeric prefix wants a tight gap (value
// reads as the dominant content); text prefix wants more breath
// so the longer caps label has its own visual region.
static float InspectorPrefixGap(InspectorFieldId f) {
    // RoleId/ZoneId removed (see InspectorFieldIsPrefix banner).
    switch (f) {
        case InspectorFieldId::PositionX:
        case InspectorFieldId::PositionY:
        case InspectorFieldId::SizeW:
        case InspectorFieldId::SizeH:
        case InspectorFieldId::GridRows:
        case InspectorFieldId::GridCols:
        case InspectorFieldId::GridRowGap:
        case InspectorFieldId::GridColGap: return 4.0f;
        default:                           return 0.0f;
    }
}

// Combined prefix-induced offset past the lozenge content-pad to
// where the value text actually starts:
//     InspectorPrefixSlotW(f) + InspectorPrefixGap(f)
// This is what facet 3 (hit-test interiorL) and facet 4 (drag-
// select hit-test) consume from outside the prefix lambdas — the
// caller doesn't need to know the slot width separately, only the
// total offset that defines the prefix-vs-value boundary.
//
// The prefix lambdas themselves DON'T go through this helper:
// they need the slot width (for the prefix render rect) AND the
// combined offset (for the value origin / focused draw /
// maxwidth) separately, so they inline the math from the two
// distinct lookups.
static float InspectorPrefixValueOffsetW(InspectorFieldId f) {
    const float s = InspectorPrefixSlotW(f);
    return (s > 0.0f) ? (s + InspectorPrefixGap(f)) : 0.0f;
}

// Widget kind discriminates how a click should be handled. Focusable
// widgets (Number / Text / NullableNum) enter the edit state machine
// the same way 5a's Number fields do. Immediate-commit widgets (Dropdown
// / MultiSelectToggle / SyncGroupPicker) skip the focus model — the click
// directly invokes a popup OR toggles a bit + commits in one beat.
enum class InspectorWidgetKind : int {
    FocusableNumber,        // 5a Geometry (Number)
    FocusableText,          // 5b Identity, sync_group "(new...)" path
    FocusableNullableNum,   // 5b Typography (0 = inherits)
    Dropdown,               // 5b Behavior.alignment, Render.mode; F33-3 ShadowSide
    MultiSelectToggle,      // 5b Render.edges / .fade_edges individual toggle
    SyncGroupPicker,        // 5b Behavior.sync_group (composed of popup + Text)
    EffectsEnabledToggle,   // F33-4 single labeled checkbox for Bg/Ov/Sh enabled
    FontFamilyPicker,       // Font — Typography.font_family
                            // (system family list + "(inherit)" reset)
    GradientButton,         // Gradient editor Part 1 — discrete
                            // click control (preset / select / swatch /
                            // add / delete); dispatched by field id.
    GradientStopDrag,       // stop handle: LBDOWN arms a drag
                            // candidate (click→select, drag→reposition).
    GradientAngleDrag,      // angle disc: LBDOWN arms rotary drag.
};

// Gradient editor (Part 1) — which Effects region a gradient hit targets.
// Carried on InspectorFieldHit so the flat s_fieldHits dispatch loop can
// resolve background vs overlay without per-region field ids.
enum class InspectorEffectsRegion : int { None, Background, Overlay };

// Edit state. At most one field can be focused at a time. profileIdx / zoneId pin the
// target identity at focus-set so a downstream pipeline recompile doesn't strand the edit
// on a dead index.
//
// primedForReplace: set by the numeric commit-and-stay paths (Enter-commit on
// SizeW/SizeH/FadeWidth/FontSize/ScrollSpeed) so the very next character keystroke clears
// the buffer first, then inserts. Emulates "select-all-on- Enter" without a real selection
// model — gives the iterate-on-a-number pattern (Enter → see result → type new number).
// Cleared by any cursor / edit keystroke (arrow / Home / End / Back / Delete) — navigating
// means the user is editing the existing value, not replacing it. Also cleared by
// CancelEdit + by the first char-keystroke that consumes the prime + by
// click-to-position-caret (a click means "edit here," same intent as the cursor keys).
//
// anchor: selection anchor — sibling of caret. anchor == caret ⇒ no selection (collapsed).
// Modeling selection as anchor + caret (not start + end) preserves direction, which slice 2
// needs for shift-extension and drag-select. Anchor mirrors caret at every reset point
// (CancelEdit, EnterFieldEdit, HandleChar's primed-clear, click-to-position); the gestures
// that let anchor != caret are drag-select (slice 2 LBDOWN / MOUSEMOVE / LBUP), shift+arrow
// / shift+Home / shift+End (slice 2 HandleKey), and Ctrl+A (slice 2 HandleKey).
//
// dragSelecting: true between mouse-down on a focusable field and mouse-up. Mouse-move
// while true sets caret = hit-test result (anchor stays), extending the selection. The
// inspector holds SetCapture(hwnd) for the drag's lifetime so cursor leaving the field rect
// — or the inspector entirely — still drives selection. Mutual exclusion with canvas drags
// holds because both consume the same LBUTTONDOWN: inspector takes priority via HandleClick
// consuming the click, after which the canvas drag-candidate code below it doesn't run.
// Reset by CancelEdit, by MouseUp, and by OnCaptureLost (capture yanked by Alt+Tab /
// foreign grab).
struct InspectorEditState {
    InspectorFieldId field             = InspectorFieldId::None;
    std::wstring     buffer;
    int              caret             = 0;
    int              anchor            = 0;
    int              profileIdx        = -1;
    std::wstring     zoneId;
    bool             primedForReplace  = false;
    bool             dragSelecting     = false;
    // bufferDirty: true iff the user actually mutated buffer content since focus-enter /
    // last commit (a real keystroke / backspace / delete / Ctrl+X / Ctrl+V). FALSE for
    // caret moves, selection changes, focus, clicks, priming. Captures the user's
    // mental-model invariant "did the user type anything?" — the unconditionally correct
    // gate for no-op detection regardless of whether the seed came from stored value or a
    // resolved/computed/default source.
    //
    // Replaces the three prior value-comparison no-op patches (bb568e2, Q3 Branch 3, and
    // the layout-child resolved-seed miss diagnosed in the field-restyle gate run) as the
    // PRIMARY commit gate: !bufferDirty short-circuits InspectorCommitFocusedField to
    // noop-success before any Editor_Undo_Begin / mutation / dirty-flip can fire. The
    // value-comparison checks below remain as the secondary gate for the "user typed then
    // backspaced back to seed" case (bufferDirty=true, value-comparison catches the
    // equivalence).
    bool             bufferDirty       = false;
    // Horizontal scroll offset in layout-space pixels. Updated by
    // drawFocusedFieldBox's caret-follows rule (keeps the caret inside
    // the value cell as text grows past field width). Reset to 0 by
    // CancelEdit (fresh focus starts unscrolled) and by HandleChar's
    // primed-clear branch (new value renders from the left). Never
    // mutated by the input handlers themselves — pure render state.
    float            scrollX           = 0.0f;
    // Gradient editor Part 1 — typed-edit context. Set when entering edit on a gradient
    // FocusableNumber field (GradStopPos/Opacity/Angle); the commit branch resolves the
    // target via gradRegion + gradStopIdx. gradStopIdx is the gradStops index at focus time
    // (stable for the edit's lifetime — any add/delete/sort flushes the focused edit
    // first). -1 / None for non-gradient fields and the angle field (region-only).
    InspectorEffectsRegion gradRegion  = InspectorEffectsRegion::None;
    int                    gradStopIdx = -1;
    // cached IDWriteTextLayout for the focused field's buffer. Built lazily by
    // InspectorEnsureFocusedLayout on demand, invalidated when buffer changes (helper
    // compares cachedLayoutBuffer == buffer), consumed by drawFocusedFieldBox AND by the
    // hit-test resolver — same layout shape on both sides by construction, so the tnum /
    // metrics they see are identical. Per-click + per-frame CreateTextLayout allocations
    // die. Lifetime: created lazily on first focused-draw or hit-test after a buffer
    // change; released by InspectorCancelEdit (focus exit) and re-created lazily by
    // EnterFieldEdit's next access.
    IDWriteTextLayout*     cachedLayout       = nullptr;
    std::wstring           cachedLayoutBuffer;
};
static InspectorEditState s_edit;

// Field hit rects published every frame for click consumption. Disabled fields do NOT
// publish (clicking them is a no-op — the inline rationale tells the user why).
// `currentValue` is the value the render path painted; click-to-focus seeds the edit buffer
// with it so the user's first keystroke replaces it cleanly (Enter alone is a no-op).
// `kind` disambiguates the click handler's dispatch.
struct InspectorFieldHit {
    D2D1_RECT_F         rect;
    InspectorFieldId    field;
    InspectorWidgetKind kind;
    int                 profileIdx;
    std::wstring        zoneId;
    std::wstring        currentValue;
    // Gradient editor (Part 1). region = which Effects region the gradient
    // control targets; aux = stop INDEX (per-stop controls) or preset ANGLE
    // (GradAnglePreset). Defaulted so all existing 6-field aggregate inits
    // stay valid and non-gradient hits ignore them.
    InspectorEffectsRegion gradRegion = InspectorEffectsRegion::None;
    int                    gradAux    = -1;
};
static std::vector<InspectorFieldHit> s_fieldHits;

// Where Tab is taking the focus; applied once the panel has been redrawn.
struct InspectorPendingFocus {
    InspectorFieldId       field      = InspectorFieldId::None;
    InspectorEffectsRegion gradRegion = InspectorEffectsRegion::None;
    int                    gradAux    = -1;
};
static InspectorPendingFocus s_pendingFocus;

static bool InspectorIsTypedKind(InspectorWidgetKind k)
{
    return k == InspectorWidgetKind::FocusableNumber || k == InspectorWidgetKind::FocusableText ||
           k == InspectorWidgetKind::FocusableNullableNum;
}

// ─── Gradient editor (Part 1) — stop selection state ──────────────
// Which gradient stop is selected, identified by the stable in-memory stopId
// (ColorSpec.stopIds) so identity survives a sort / color edit / reorder rather than
// dangling on an array index. Editor-only UI state — never serialized, never part of an
// undo snapshot. The render pass reads it (resolving stopId → current index) to draw the
// selected-stop tab.
struct GradientStopSelection {
    bool                   active     = false;
    int                    profileIdx = -1;
    std::wstring           zoneId;
    InspectorEffectsRegion region     = InspectorEffectsRegion::None;
    int                    stopId     = -1;
};
static GradientStopSelection s_gradSel;

// Resolve the selected gradStops INDEX for a region/zone, or -1 when no
// selection applies here (different region/zone/profile) OR the selected
// stopId is no longer present — the structural-change clear guard: a
// hot-reload or delete that drops the selected stop makes its stopId
// unfindable, and selection silently falls away.
static int InspectorResolveSelectedStopIdx(InspectorEffectsRegion region,
                                           int profileIdx,
                                           const std::wstring& zoneId,
                                           const ColorSpec& cs)
{
    if (!s_gradSel.active)                  return -1;
    if (s_gradSel.region     != region)     return -1;
    if (s_gradSel.profileIdx != profileIdx) return -1;
    if (s_gradSel.zoneId     != zoneId)     return -1;
    for (size_t i = 0; i < cs.stopIds.size(); ++i)
        if (cs.stopIds[i] == s_gradSel.stopId) return (int)i;
    return -1;
}

// ─── Gradient editor (Part 1) — drag state ────────────────────────
// Two genuinely-new drag gestures, modeled on the grid-pill scrub: LBDOWN arms a candidate
// (focus/select deferred); a move past the 5-px threshold escalates to a live drag
// (Editor_Undo_Begin once); LBUP commits (the undo memento self-discards when nothing
// net-changed). A stop-handle click that never escalates falls through to stop-select.
//
//   • StopPosition — drag a handle horizontally; position = cursor mapped over the strip
//     rect, clamped [0,1]. The ramp re-sorts live (tracked by stable stopId so identity
//     survives the reorder).
//   • Angle — drag on the rotary disc; gradAngle = atan2 of the cursor about the disc
//     center, in the renderer's CSS angle convention, plus a grab offset so the indicator
//     doesn't jump to the cursor on grab. Normalized to [0,360).
enum class GradDragKind { None, StopPosition, Angle };
struct GradientDragState {
    bool                   active     = false;  // armed OR escalated
    bool                   escalated  = false;
    GradDragKind           kind       = GradDragKind::None;
    int                    profileIdx = -1;
    std::wstring           zoneId;
    InspectorEffectsRegion region     = InspectorEffectsRegion::None;
    int                    stopId     = -1;     // StopPosition: tracked stop
    D2D1_RECT_F            strip{};             // StopPosition: cursorX map
    float                  discCX     = 0.0f;   // Angle: disc center
    float                  discCY     = 0.0f;
    float                  grabOffset = 0.0f;   // Angle: value − cursorAngle
    float                  downX      = 0.0f;
    float                  downY      = 0.0f;
    bool                   undoBegun  = false;
};
static GradientDragState s_gradDrag;

// Most-recent published strip rect per region (Background=0, Overlay=1), set
// during InspectorPublishGradientHits. The stop-handle drag arm reads it to
// map cursorX → position; the handle hit rect alone doesn't carry the strip
// bounds.
static D2D1_RECT_F s_gradStripRect[2] = {};

// Last known cursor position (client coords), updated on every inspector
// mouse-move. The gradient editor's degree chips + +/- buttons hover-pulse
// when it's over them — render runs continuously (ticker), so the pulse
// animates without extra invalidation. {-1,-1} = off-panel / unknown.
static D2D1_POINT_2F s_inspectorMouse = {-1.0f, -1.0f};

// Drag handlers — defined alongside the other gradient helpers (after the commit path);
// forward-declared here for HandleClick / HandleMouseMove / HandleMouseUp / OnCaptureLost
// which precede them.
static void InspectorGradientDragArm(HWND hwnd, const InspectorFieldHit& fh,
                                     float px, float py);
static bool InspectorGradientDragMove(HWND hwnd, float px, float py);
static bool InspectorGradientDragUp(HWND hwnd);
static void InspectorGradientDragCaptureLost();

// Forward decl for the helper that HandleClick (defined ABOVE the scrub
// helpers block) uses to gate scrub-arm vs focus-on-click. Definition
// sits with the other scrub helpers immediately before
// Editor_Inspector_HandleMouseMove.
static bool IsGridScrubField(InspectorFieldId f);

// Mirror of editor_input.cpp's file-static kEditorDragThresholdPx (5 px). Inspector and
// canvas drag families both honor the same 5-px arm threshold; rather than promote the
// canvas constant to a shared header, inspector-side keeps its own copy. Any tuning to the
// canvas value should mirror here — both values are the same gesture vocabulary.
static constexpr float kInspectorScrubThresholdPx = 5.0f;

// ─── — drag-scrub state ─────────────────────────────
// On LBDOWN over a grid-param pill (Rows/Cols/RowGap/ColGap), the click is ARMED as a SCRUB
// CANDIDATE — focus is DEFERRED until LBUP. Mouse-move before LBUP determines the gesture's
// identity:
//   • release-before-threshold (<kEditorDragThresholdPx) → click-to-type fires.
//   • vertical movement ≥threshold → escalate to true scrub. Editor_Undo_ Begin fires once
//     on the first escalation step; subsequent steps mutate the grid ProfileLayout directly
//     + ApplyFullLayoutPipeline; LBUP commits the snapshot via Editor_Undo_Commit.
//
// Sensitivity (spec): 8 px-of-drag per ±1 step for rows/cols; 4 px-of-drag per ±1 step for
// gaps. Direction: up = +.
//
// Clamp-not-refuse during scrub (per the spec): a downward drag that would orphan placed
// children CLAMPS at the min-feasible value rather than refusing — the gesture is
// continuous and "wall" feedback reads cleaner than per-tick rejection flashes. The same
// orphan predicate the typed-commit path uses (see "grid-params" branch) computes the
// floor.
//
// State is file-static; one active scrub at a time (matches the click / drag-select /
// canvas-drag mutual exclusion model). Cleared by LBUP, by OnCaptureLost, and by any
// external focus change.
struct InspectorScrubState {
    bool             active     = false;   // armed OR escalated
    bool             escalated  = false;   // crossed the threshold
    InspectorFieldId field      = InspectorFieldId::None;
    int              profileIdx = -1;
    std::wstring     zoneId;                // empty for container grids
    int              rectIdx    = -1;       // selected debugRect at arm time
    InspectorFieldHit captured;             // for fall-through-as-click
    float            downX      = 0.0f;     // LBDOWN client coords
    float            downY      = 0.0f;
    int              startValue = 0;        // value at scrub-start
    bool             undoBegun  = false;
};
static InspectorScrubState s_scrub;

// ─── — matrix hover-preview + click-commit ────────
// The matrix is a 12×10 dot grid. Interaction model (reworked from the original
// DOWN/MOVE/UP drag-pick — no drag machinery anywhere):
//
//   • IDLE (cursor not over the matrix): lit region = current rows×cols.
//   • HOVER (cursor over cell R,C): lit region = corner (1,1)→(R,C), painted with a
//     visually distinct treatment so the user can tell "this is what I'd commit" from "this
//     is what's set."
//   • CLICK (LBDOWN on cell R,C): commits rows=R, cols=C synchronously — same
//     commit/refuse/no-op pipeline the original drag-pick used.
//   • MOUSE-LEAVE (cursor exits matrix bounds): hover clears; render falls back to idle.
//
// s_matrixHit is published every frame from the GRID section render block; carries the
// matrix's full rect plus the dot-grid origin and stride for hit-test math. Single matrix
// per inspector frame — no vector; one optional struct.
struct InspectorMatrixHit {
    bool         present     = false;   // rebuilt per frame; false → no grid section visible
    D2D1_RECT_F  rect;                   // outer bounds of the dot grid
    float        originX     = 0.0f;     // top-left of the first dot
    float        originY     = 0.0f;
    float        dotPitchX   = 0.0f;     // kDotSize + kDotGap
    float        dotPitchY   = 0.0f;
    int          maxCols     = 12;
    int          maxRows     = 10;
    int          profileIdx  = -1;
    int          rectIdx     = -1;       // debugRect index of the grid container
};
static InspectorMatrixHit s_matrixHit;

// (reworked) — hover-preview state. Replaces the original DOWN/MOVE/UP drag-pick:
// hover-preview reads every WM_MOUSEMOVE passively (no SetCapture, no anchor), and the
// commit fires on LBDOWN inside the matrix (single-click). The hover region is always
// corner-to-cursor (1,1)→(R,C) — same geometry the drag-pick used, just driven by passive
// hover instead of an armed drag. Cleared whenever the cursor moves outside the matrix or
// s_matrixHit goes absent (selection change / section collapse).
struct InspectorMatrixHoverState {
    bool active = false;
    int  profileIdx = -1;
    int  rectIdx    = -1;
    int  hoverCols  = 1;   // 1-based; hoverCols=3 means cursor previewing cols=3
    int  hoverRows  = 1;
};
static InspectorMatrixHoverState s_matrixHover;

// Polish #6: font-row "not installed" hint. Per-render publish + per-frame
// hover dwell. The font_family row in the TYPOGRAPHY section checks the
// selected zone's family against g_fontColl (bundled) + g_sysColl (OS) at
// draw time; a family present in neither is dimmed + asterisk'd, and a
// hover-dwell over the value column surfaces a tooltip explaining why.
//
// State split: s_lastFontRow is OUTPUT from the render path (the latest
// row's missing flag + hit rect); s_fontTip is INPUT from the mouse-move
// path (does the cursor currently sit on the hoverable region, and when
// did the dwell begin). Reset of s_lastFontRow at the top of each render
// ensures the hover handler can't latch onto a stale rect after the row
// stops drawing (section collapsed, non-leaf selection, etc.).
struct InspectorFontRowMissingHint {
    bool         missing = false;     // family is non-empty and absent from both collections
    D2D1_RECT_F  rect    = {0,0,0,0}; // value column (matches click hit-rect)
};
static InspectorFontRowMissingHint s_lastFontRow;

struct InspectorFontTooltipState {
    bool   active       = false;  // cursor currently inside the hoverable region
    double activeStartT = 0.0;    // g_animTime when active became true
};
static InspectorFontTooltipState s_fontTip;

// GLAZELINE_INSPECTOR_TRACE — commit-boundary helper. Captures the per-
// branch outcome of an InspectorCommitFocusedField return point. Caller
// supplies the static branch tag (one of: "fade-font-scroll",
// "root-container", "layout-child", "parse-failed") so scenario scripts
// can assert against the branch the commit took. Must be called BEFORE
// any caller-side CancelEdit so s_edit.buffer / s_edit.profileIdx are
// still populated. The trace is suppressed entirely when the channel is
// off (single cached-bool branch).
static void InspectorTraceCommit(InspectorFieldId field,
                                  const wchar_t* branch,
                                  bool committed,
                                  bool mutated,
                                  bool noop)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[512];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] commit field=%ls buffer=\"%ls\" profile=%d "
        L"branch=%ls committed=%d mutated=%d noop=%d\n",
        InspectorFieldName(field),
        s_edit.buffer.c_str(),
        s_edit.profileIdx,
        branch,
        (int)committed, (int)mutated, (int)noop);
    Editor_InspectorTrace(tb);
}

// F33-3/4: variant for dropdown / effects-toggle commits where s_edit is
// not populated (no focus state — popup IS the focus surface, click is
// immediate-commit). Caller passes the captured profile index from the
// InspectorFieldHit; buffer is omitted (no typed buffer).
static void InspectorTraceCommitExplicit(InspectorFieldId field,
                                          const wchar_t* branch,
                                          int profileIdx,
                                          bool committed,
                                          bool mutated,
                                          bool noop)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[512];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] commit field=%ls buffer=\"\" profile=%d "
        L"branch=%ls committed=%d mutated=%d noop=%d\n",
        InspectorFieldName(field),
        profileIdx,
        branch,
        (int)committed, (int)mutated, (int)noop);
    Editor_InspectorTrace(tb);
}

// GLAZELINE_INSPECTOR_TRACE — per-frame per-field-rect emit. Called from
// the drawEditable*Field / drawEditableDropdown / drawEditableMultiSelect /
// sync-group-picker render sites after each s_fieldHits.push_back, so
// scenario scripts can locate fields by ID at runtime (eliminates
// brittle hardcoded click coords). Coords integer-truncated — scripts
// click the rect center and the half-pixel rounding doesn't matter.
//
// Hot path: runs per-visible-editable-field per-frame. The
// Editor_InspectorTraceEnabled() guard at the top is the load-bearing
// zero-cost-when-unset path — formatting / file IO never run when off.
static void InspectorTraceFieldRect(InspectorFieldId field,
                                     const D2D1_RECT_F& r,
                                     int profileIdx,
                                     const std::wstring& zoneId)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[256];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] field-rect field=%ls profile=%d zone=\"%ls\" "
        L"x=%d y=%d w=%d h=%d\n",
        InspectorFieldName(field),
        profileIdx, zoneId.c_str(),
        (int)r.left, (int)r.top,
        (int)(r.right - r.left), (int)(r.bottom - r.top));
    Editor_InspectorTrace(tb);
}

// focused-field bounds published every frame by drawFocusedFieldBox (one focused field at
// most, so single rect — no list). Read by Editor_Inspector_HandleMouseMove during a
// drag-select to convert cursor px into a caret index via the same
// InspectorHitTestClickToCaret helper the click handler uses. Zero-rect when no field is
// focused (the move handler guards on s_edit.dragSelecting before reading, so the empty
// state is unreachable in practice).
//
// The slice-1 lesson applied: drawFocusedFieldBox runs UNCONDITIONALLY inside the focused
// branch of all three drawEditable*Field lambdas, so the publish here is unconditional too
// — no sub-branch can hide it.
static D2D1_RECT_F s_focusedFieldRect = {};

// s_focusedFieldIsPrefix retired. The drag-select handler
// (Editor_Inspector_HandleMouseMove) now resolves the prefix offset from s_edit.field via
// InspectorFieldValueOriginX, which consumes the same InspectorPrefixValueOffsetW source
// the hit-test and focused-draw paths use. One source of truth for "is this field's row
// prefix-mode AND what's the offset"; no companion flag needed.

// ─── F34a inspector content scroll ─────────────────────────────────────────
// Preserve-across-selections (Q5 option A): scrollY persists when the active selection
// changes. Per-frame clamp at BOTH start-of-frame (before the render reads scrollY for the
// cursor offset, so the scrollbar sizes against the actual viewable range) AND end-of-frame
// (after s_inspectorContentBottom updates from this frame's content, so the next frame's
// clamp uses fresh data). The clamp self-heals when content height shrinks — no explicit
// lifecycle hook needed.
//
// contentBottom = (final cy at end of render) + scrollY — i.e., the total content height in
// inner-content-space, captured at the bottom of every frame. First frame after
// editor-mode-on, contentBottom is 0; the first frame's scrollbar is hidden, the second
// frame onward has accurate data. Acceptable one-frame lag.
static float s_inspectorScrollY      = 0.0f;
static float s_inspectorContentH     = 0.0f;

// ─── Scrollbar interaction state ───────────────────────────────────────
// File-static drag state + thumb-hover flag. Routed by the LBDOWN /
// MOUSEMOVE / LBUP handlers in editor_input.cpp via the public Editor_
// Inspector_Scrollbar_* shim functions below. Cleared by Editor_Inspector_
// CancelEdit / on editor-exit; persists across selection changes (matches
// the "scroll preserves across selections" pattern above).
static Scrollbar::DragState s_inspectorSbDrag;
static bool                 s_inspectorSbThumbHover = false;
// Stamped at the bottom of render so the input handlers can hit-test
// without re-deriving outer rect / inner rect / content height. Cleared
// to {} when the inspector isn't drawn this frame (the input handlers
// short-circuit on !hasOverflow).
static D2D1_RECT_F          s_inspectorScrollPanelRect = {0,0,0,0};
static float                s_inspectorScrollContentH  = 0.0f;
static bool                 s_inspectorScrollFrameValid = false;

// ─── 5b-2: invalid-commit flash state ──────────────────────────────────────
// When a Text-field commit rejects (empty role / collision), the field briefly flashes its
// border red in the V15-3.1 rejection vocabulary (kEditorRejectionFlashColor). The flash
// decays over 300 ms; a Win32 timer (Editor_Inspector_OnFlashTimer) kills itself and
// invalidates at expiry so steady editor mode (no other input) still sees the flash resolve
// cleanly.
//
// Only ONE flash active at a time. A new rejection overwrites the prior flash; only the
// most recent gesture's feedback paints.
struct InspectorFieldFlash {
    InspectorFieldId field      = InspectorFieldId::None;
    std::wstring     zoneId;
    int              profileIdx = -1;
    double           startT     = 0.0;
    // Per-flash color. Defaults to the global rejection tone; grid refuses override to the
    // Container-badge coral so the flash visually links to the same-color refuse-hint line.
    D2D1_COLOR_F     color      = {0.95f, 0.25f, 0.22f, 1.0f};
};
static InspectorFieldFlash s_flash;

static constexpr double kInspectorFlashDurationSec = 0.30;

// GRID polish — matrix-outline triple flash. The matrix outline is a larger,
// less-incidental visual than a pill border; 3 back-to-back pulses (~900 ms total) read as
// "this was a refuse" more decisively than a single 300 ms fade that's easy to miss when
// the eye was on the dot grid itself. Per-pulse shape is the same linear fade-out as the
// single-pulse flash so the matrix flash and pill flashes share visual DNA — the matrix
// just repeats. Field-pill flashes (typed rows/cols/gap refuses) stay 1 pulse.
static constexpr int    kInspectorMatrixFlashPulses      = 3;
static constexpr double kInspectorMatrixFlashDurationSec =
    kInspectorFlashDurationSec * (double)kInspectorMatrixFlashPulses;

// Rejection-flash color, mirror of editor_overlay's kEditorRejectionFlashColor (red-orange
// used by V15-3.1 + V15-4b). Inline-defined here to avoid pulling the overlay header in
// just for this constant.
static constexpr D2D1_COLOR_F kInspectorFlashColor = {0.95f, 0.25f, 0.22f, 1.0f};

// ─── GRID polish — refuse-legibility hint ────────────────────────
// Companion to InspectorTriggerFieldFlash. The flash is a fast (300 ms) eye-grab pulse, too
// brief to read text by; the hint is the readable explanation. They render in the same
// Container-badge coral so the visual link reads as "the flashed thing was a refuse, here's
// why."
//
// Hint lifetime: 2.5 s linger OR cleared at the next successful grid-params commit,
// whichever fires first. The render check pins display to the matching (profileIdx, zoneId)
// — wandering to a different rect implicitly hides the hint; coming back within 2.5 s would
// show it again. Timer-killed at expiry the same way the flash timer is, so steady editor
// mode (no other input) still clears at the documented duration.
//
// Single in-flight hint at a time (mirrors the flash). Synthetic field id not needed — the
// hint isn't field-anchored, it's grid-anchored.
struct InspectorRefuseHint {
    bool         active     = false;
    int          profileIdx = -1;
    std::wstring zoneId;        // matches sd.zoneId at the refusing grid
    std::wstring text;          // the reason copy ("Max 12 columns" etc.)
    double       startT     = 0.0;
};
static InspectorRefuseHint s_refuseHint;

static constexpr double kInspectorRefuseHintDurationSec = 2.5;

// True iff a field is currently focused. Editor input routes WM_CHAR /
// WM_KEYDOWN here when this returns true.
bool Editor_Inspector_HasFocus()
{
    return s_edit.field != InspectorFieldId::None;
}

// Cancel the in-flight edit. Buffer + caret + anchor + primed-for-replace flag + scroll
// offset + drag-select flag discarded; focus cleared. dragSelecting cleanup is defensive:
// if CancelEdit fires mid-drag (F3 toggle, profile switch, undo) we must also release
// capture so the outer event loop doesn't keep funneling mouse-move into a now-dead drag
// state.

// forward decl (definition lives next to its sibling InspectorEnsureFocusedLayout below the
// hit-test resolver). Called from CancelEdit + EnterFieldEdit, both of which appear
// textually above the definition.
static void InspectorReleaseFocusedLayout();

void Editor_Inspector_CancelEdit()
{
    const bool wasDragSelecting = s_edit.dragSelecting;
    // GLAZELINE_INSPECTOR_TRACE — emit BEFORE clearing s_edit so the
    // field id is still readable. Idempotent CancelEdit calls (called
    // when no field is focused) emit nothing — focus-doesn't-leak
    // assertions key on cancel events that actually closed a focus.
    if (s_edit.field != InspectorFieldId::None &&
        Editor_InspectorTraceEnabled())
    {
        wchar_t tb[256];
        _snwprintf_s(tb, _TRUNCATE,
            L"[inspector] cancel field=%ls profile=%d zone=\"%ls\"\n",
            InspectorFieldName(s_edit.field),
            s_edit.profileIdx,
            s_edit.zoneId.c_str());
        Editor_InspectorTrace(tb);
    }
    s_edit.field             = InspectorFieldId::None;
    s_edit.buffer.clear();
    s_edit.caret             = 0;
    s_edit.anchor            = 0;
    s_edit.profileIdx        = -1;
    s_edit.zoneId.clear();
    s_edit.primedForReplace  = false;
    s_edit.dragSelecting     = false;
    s_edit.scrollX           = 0.0f;
    s_edit.bufferDirty       = false;
    s_edit.gradRegion        = InspectorEffectsRegion::None;
    s_edit.gradStopIdx       = -1;
    // release the cached focused-field layout (lifetime bounded by the focused-edit
    // session; the next focus-enter rebuilds lazily on first draw / hit-test).
    InspectorReleaseFocusedLayout();
    if (wasDragSelecting) {
        // Capture is on the editor hwnd, which we don't have here — the outer terminator
        // (FlushOnFocusChange's caller, the F3 path, etc.) holds the HWND. Defensive
        // release-if-held by the current process: only triggers when capture is actually
        // held by us.
        if (GetCapture() != nullptr) ReleaseCapture();
    }
}

// 5b-2: invalid-commit rejection feedback. Records the field that just rejected its commit
// + arms a Win32 timer so the flash visual clears itself at the 300 ms mark even when no
// other input fires. Overwrites any prior in-flight flash (only the most recent rejection
// paints).
//
// GRID polish: optional color override. nullptr (default) = global red-orange rejection
// tone (kInspectorFlashColor). Non-null pointer = caller-specified color (the grid refuses
// pass Container-badge coral so the flash visually links to the coral hint text). The
// override is recorded on s_flash so the per-rect render-time paint reads back the right
// tone for THIS rejection.
static void InspectorTriggerFieldFlash(InspectorFieldId field,
                                       int profileIdx,
                                       const std::wstring& zoneId,
                                       HWND hwnd,
                                       const D2D1_COLOR_F* colorOverride = nullptr)
{
    s_flash.field      = field;
    s_flash.zoneId     = zoneId;
    s_flash.profileIdx = profileIdx;
    s_flash.startT     = g_animTime;
    s_flash.color      = colorOverride ? *colorOverride : kInspectorFlashColor;
    // GRID polish — matrix outline flashes 3 times (~900 ms); every other field-level flash
    // stays at the single-pulse 300 ms. Single timer id for both — the render path picks
    // the right per-pulse alpha based on the recorded field at paint time.
    const double dur = (field == InspectorFieldId::GridMatrix)
                         ? kInspectorMatrixFlashDurationSec
                         : kInspectorFlashDurationSec;
    SetTimer(hwnd, kInspectorFlashTimerId,
             (UINT)(dur * 1000.0), nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_Inspector_OnFlashTimer(HWND hwnd)
{
    KillTimer(hwnd, kInspectorFlashTimerId);
    s_flash.field = InspectorFieldId::None;
    s_flash.color = kInspectorFlashColor;  // restore default for next flash
    InvalidateRect(hwnd, nullptr, FALSE);
}

// GRID polish — refuse-hint trigger. Paired with a coral InspectorTriggerFieldFlash call at
// each grid refuse site. The pair reads as one event: fast pulse to catch the eye,
// lingering text to explain. (profileIdx, zoneId) pins the hint to one grid so navigating
// to a different rect implicitly hides it from the render path.
//
// Overwrites any prior in-flight hint — only the most recent refuse shows. Arming the timer
// at every call re-bases the 2.5 s linger from each new refuse, so a rapid-fire refuse
// sequence stays visible through the last gesture.
static void InspectorTriggerGridRefuseHint(const wchar_t* text,
                                           int profileIdx,
                                           const std::wstring& zoneId,
                                           HWND hwnd)
{
    s_refuseHint.active     = true;
    s_refuseHint.profileIdx = profileIdx;
    s_refuseHint.zoneId     = zoneId;
    s_refuseHint.text       = text ? text : L"";
    s_refuseHint.startT     = g_animTime;
    SetTimer(hwnd, kInspectorRefuseHintTimerId,
             (UINT)(kInspectorRefuseHintDurationSec * 1000.0), nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_Inspector_OnRefuseHintTimer(HWND hwnd)
{
    KillTimer(hwnd, kInspectorRefuseHintTimerId);
    s_refuseHint.active = false;
    s_refuseHint.text.clear();
    InvalidateRect(hwnd, nullptr, FALSE);
}

// GRID polish — clear the hint when a grid edit COMMITS successfully. Spec: hint lingers
// ~2.5 s OR until next successful edit, whichever fires first. Called from the mutate path
// of the grid-params and matrix-click commits.
static void InspectorClearGridRefuseHint()
{
    s_refuseHint.active = false;
    s_refuseHint.text.clear();
    // Don't kill the timer explicitly — letting it fire late is harmless
    // (the active flag already guards render and the second clear is a
    // no-op). Saves a hwnd parameter at every call site.
}

// ─── Zone-field formatters (read-only-now per A1) ──────────────────────────
// Small helpers that turn schema enums / values into short user-readable
// strings. Inline in this TU because the strings are display-vocabulary owned
// by the inspector — no other surface needs them.

// Mirrors config_parse.cpp's EmitNumberF: integer-valued floats render as
// bare integers ("0", "40", "1998"); non-integer values render via %g
// (6 sigfigs, e.g. "535.364"). Keeps the inspector display byte-aligned
// with what SerializeProfileToFile writes to profiles/<slug>.json so an
// authored "x": 535.364 surfaces as "535.364" in the inspector instead of
// being rounded to "535" by a display-only %.0f.
static void InspectorFormatNumber(float v, wchar_t* out, size_t cap)
{
    if (v == std::floor(v) && std::fabs(v) < 1.0e9f)
        swprintf_s(out, cap, L"%d", (int)v);
    else
        swprintf_s(out, cap, L"%g", v);
}

static const wchar_t* InspectorAlignStr(TextAlign a)
{
    switch (a) {
        case TextAlign::Left:   return L"left";
        case TextAlign::Center: return L"center";
        case TextAlign::Right:  return L"right";
    }
    return L"?";
}

static const wchar_t* InspectorLayoutModeStr(ZoneMode m)
{
    return m == ZoneMode::Ticker ? L"ticker" : L"static";
}

static const wchar_t* InspectorRenderModeStr(RenderMode m)
{
    return m == RenderMode::Bounded ? L"bounded" : L"seamless";
}

// Compact "left+right+top+bottom" representation of an Edges set; "(none)"
// when nothing is opted in. Matches the docs' bracketed array conceptually
// without spending a row per edge.
static void InspectorFormatEdges(const Edges& e, wchar_t* out, size_t cap)
{
    out[0] = 0;
    bool any = false;
    auto append = [&](const wchar_t* tok) {
        if (any) {
            wchar_t tmp[64];
            _snwprintf_s(tmp, 64, _TRUNCATE, L", %ls", tok);
            wcsncat_s(out, cap, tmp, _TRUNCATE);
        } else {
            wcsncpy_s(out, cap, tok, _TRUNCATE);
            any = true;
        }
    };
    if (e.left)   append(L"left");
    if (e.right)  append(L"right");
    if (e.top)    append(L"top");
    if (e.bottom) append(L"bottom");
    if (!any) wcsncpy_s(out, cap, L"(none)", _TRUNCATE);
}

static void InspectorFormatFadeEdges(const Edges& e, wchar_t* out, size_t cap)
{
    out[0] = 0;
    bool any = false;
    auto append = [&](const wchar_t* tok) {
        if (any) {
            wchar_t tmp[64];
            _snwprintf_s(tmp, 64, _TRUNCATE, L", %ls", tok);
            wcsncat_s(out, cap, tmp, _TRUNCATE);
        } else {
            wcsncpy_s(out, cap, tok, _TRUNCATE);
            any = true;
        }
    };
    if (e.fadeLeft)  append(L"left");
    if (e.fadeRight) append(L"right");
    if (!any) wcsncpy_s(out, cap, L"(none)", _TRUNCATE);
}

// Find the live ZoneConfig matching a leaf debugRect's zoneId. The match key
// is `id` (or `role` when id is empty) — same lookup used by render+commit
// paths. Returns nullptr for container rects, empty zoneId, or no match.
static const ZoneConfig* InspectorFindZoneConfig(const DisplayProfile& p,
                                                  const LayoutDebugRect& sd)
{
    if (sd.isContainer || sd.zoneId.empty()) return nullptr;
    for (const auto& z : p.zones) {
        const std::wstring& key = z.id.empty() ? z.role : z.id;
        if (key == sd.zoneId) return &z;
    }
    return nullptr;
}

// Resolve sync_group leader/follower hint. First-declared zone with a given
// key is the leader; subsequent zones are followers (README sync_group
// section). Returns nullptr when the zone has no sync_group OR no peers
// share the key (defensive — leader semantics apply only with 2+ members).
static const ZoneConfig* InspectorFindSyncLeader(const DisplayProfile& p,
                                                  const std::wstring& key)
{
    if (key.empty()) return nullptr;
    int count = 0;
    const ZoneConfig* leader = nullptr;
    for (const auto& z : p.zones) {
        if (z.syncGroup == key) {
            if (!leader) leader = &z;
            ++count;
        }
    }
    return count >= 2 ? leader : nullptr;
}

// Effects-section enabled lookup. id is the user-authoring identity key in the effects map
// (per the docs at app_config.h). We probe id first when set (instance-level override),
// then fall back to role (semantic key). Returns the (explicitConfig, enabled) pair so the
// indicator can distinguish "configured + on" from "not configured."
struct InspectorEffectFlag {
    bool configured = false;
    bool enabled    = false;
};
template <typename TMap>
static InspectorEffectFlag InspectorEffectFlagLookup(const TMap& m,
                                                      const ZoneConfig& z)
{
    auto probe = [&](const std::wstring& k) -> const auto* {
        if (k.empty()) return decltype(&m.begin()->second)(nullptr);
        auto it = m.find(k);
        return it != m.end() ? &it->second : decltype(&m.begin()->second)(nullptr);
    };
    if (const auto* hit = probe(z.id))   return {true, hit->enabled};
    if (const auto* hit = probe(z.role)) return {true, hit->enabled};
    return {};
}

// F33-3/4: resolve the effects-map lookup key for a zone (id preferred,
// role fallback). Returns the first non-empty of (id, role); empty wstring
// means "no usable key" (defensive — shouldn't happen post-validation).
static std::wstring InspectorEffectKeyFor(const ZoneConfig& z) {
    if (!z.id.empty())   return z.id;
    if (!z.role.empty()) return z.role;
    return {};
}

// F33-3/4: ensure p.effects allocated. Created lazily so profiles that
// authored no effects block stay nullptr until first edit. Returns the
// EffectsConfig pointer; caller mutates the appropriate region map.
// Returns nullptr if the profile index is invalid (defensive).
static EffectsConfig* InspectorEnsureEffects(DisplayProfile& pp) {
    if (!pp.effects) {
        pp.effects = std::make_unique<EffectsConfig>();
    }
    return pp.effects.get();
}

// F33-3/4: emit the override-creation trace line. Fires exactly once per commit gesture
// that allocates a new entry in regionBackgrounds / regionOverlays / regionShadows. V10
// asserts on this line shape. `kind` is one of "background" / "overlay" / "shadow".
static void InspectorTraceOverrideCreated(InspectorFieldId field,
                                           int profileIdx,
                                           const std::wstring& zoneId,
                                           const wchar_t* kind)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[256];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] effects-override-created field=%ls profile=%d "
        L"zone=\"%ls\" kind=%ls\n",
        InspectorFieldName(field),
        profileIdx, zoneId.c_str(), kind);
    Editor_InspectorTrace(tb);
}

// ============================================================================
// Public click entry.
// ============================================================================
// Forward declarations — bodies defined further below alongside the
// keystroke handler / commit helper that consume them.
static void InspectorEnterFieldEdit(InspectorFieldId field,
                                    const wchar_t* initialValue,
                                    int profileIdx,
                                    const std::wstring& zoneId);
struct InspectorFieldHit;
static void InspectorOpenDropdownPopup(HWND hwnd,
                                       const InspectorFieldHit& fh);
static void InspectorToggleMultiSelectBit(HWND hwnd,
                                           const InspectorFieldHit& fh);
static void InspectorToggleEffectsEnabled(HWND hwnd,
                                           const InspectorFieldHit& fh);
static void InspectorOpenSyncGroupPicker(HWND hwnd,
                                          const InspectorFieldHit& fh);
static void InspectorOpenFontFamilyPicker(HWND hwnd,
                                          const InspectorFieldHit& fh);
static void InspectorHandleGradientClick(HWND hwnd,
                                         const InspectorFieldHit& fh);

// pixel→caret-index inverse hit test. Mirrors drawFocusedFieldBox's forward transform: that
// lambda draws text at `interiorL - scrollX`, so a click at client x = px corresponds to
// layout x = (px - interiorL) + scrollX. HitTestPoint converts that into a textPosition;
// the trailingHit flag disambiguates leading/trailing half of the hit char (caret-before vs
// caret-after the character). Out-of-range x clamps natively to 0 / buffer.size().
//
// Per-click IDWriteTextLayout build is the canonical DirectWrite measurement idiom (same
// shape as drawFocusedFieldBox / editor_chrome's DrawTab tier). Same layout parameters as
// drawFocusedFieldBox (single-line, max-width 10000) so the character bounds match what was
// rendered. One allocation per click is cheap; clicks are user-paced.
//
// Defensive: returns caret-at-end on any failure (no DWrite globals, layout creation fails)
// — matches the render path's inert behavior in that state. single x-origin function
// consumed by every focused-text path (unfocused editable draw, focused draw, caret rect,
// selection rect, hit-test, caret-follows-scroll math). One source of truth for "where does
// the value text's left edge sit, in screen-x, for THIS field row":
//
//   origin = rect.left + kInsFieldTextPadX + InspectorPrefixValueOffsetW(f)
//
// The prior shape had two independent predicates (render call-site picked the
// prefix-vs-non-prefix lambda hardcoded; hit-test routed via the separate
// InspectorFieldIsPrefix predicate). The IDENTITY visual revert flipped one and not the
// other, leaving RoleId/ZoneId drawn at +4 from rect.left while the hit-test computed
// against +52 (the 48 px bias the user reported). With this helper as the single source,
// future visual reverts or new prefix-mode fields only have to touch the offset functions
// (InspectorPrefixSlotW / InspectorPrefixGap) — every consumer stays in sync by
// construction.
static float InspectorFieldValueOriginX(InspectorFieldId field,
                                        const D2D1_RECT_F& rect) {
    return rect.left + kInsFieldTextPadX +
           InspectorPrefixValueOffsetW(field);
}

// cached focused-field IDWriteTextLayout. Built lazily; one allocation per buffer change
// instead of per click / per paint frame. Same layout shape
// (CreateTextLayout(g_fmtInspectorValue) + SetTypography(g_typoTnum) when present) on both
// the focused-draw and hit-test sides, by construction — the prior shape created two
// separate layouts and called SetTypography on both; this version builds once and hands the
// SAME object out, eliminating any per-site divergence risk.
//
// rowH is fixed at 24 — single-line layout, MaxHeight bigger than the 24px field height
// does not affect HitTestPoint/HitTestTextPosition metrics. MaxWidth stays 10000 (no wrap;
// same as the prior per-site values).
//
// Lifetime:
//   • Created on first call when s_edit.cachedLayout is null OR s_edit.cachedLayoutBuffer
//     differs from current s_edit.buffer.
//   • Released by InspectorCancelEdit on focus exit (the buffer it was built for is about
//     to be replaced anyway).
//   • InspectorEnterFieldEdit also releases (defensive; preserves the "cached layout
//     matches s_edit.buffer" invariant across the focus transition window).
//   • Buffer mutations (HandleChar / HandleKey edits) don't need to call this — the
//     buffer-mismatch check above rebuilds lazily on next access.
static IDWriteTextLayout* InspectorEnsureFocusedLayout() {
    if (!g_dw || !g_fmtInspectorValue) return nullptr;
    if (s_edit.cachedLayout &&
        s_edit.cachedLayoutBuffer == s_edit.buffer)
    {
        return s_edit.cachedLayout;
    }
    if (s_edit.cachedLayout) {
        s_edit.cachedLayout->Release();
        s_edit.cachedLayout = nullptr;
    }
    const UINT32 N = (UINT32)s_edit.buffer.size();
    HRESULT hr = g_dw->CreateTextLayout(
        s_edit.buffer.c_str(), N, g_fmtInspectorValue,
        10000.0f, 24.0f, &s_edit.cachedLayout);
    if (FAILED(hr) || !s_edit.cachedLayout) {
        s_edit.cachedLayout = nullptr;
        return nullptr;
    }
    if (g_typoTnum) {
        s_edit.cachedLayout->SetTypography(
            g_typoTnum, DWRITE_TEXT_RANGE{0, N});
    }
    s_edit.cachedLayoutBuffer = s_edit.buffer;
    return s_edit.cachedLayout;
}

// release the cached focused layout. Called from InspectorCancelEdit + the head of
// InspectorEnterFieldEdit.
static void InspectorReleaseFocusedLayout() {
    if (s_edit.cachedLayout) {
        s_edit.cachedLayout->Release();
        s_edit.cachedLayout = nullptr;
    }
    s_edit.cachedLayoutBuffer.clear();
}

// unified hit-test resolver. The prior shape had two variants (plain vs Prefix) routed by
// InspectorFieldIsPrefix. That predicate was the load-bearing piece that disagreed with the
// actual render dispatch after the IDENTITY visual revert — RoleId/ZoneId rendered as
// non-prefix (+4 from rect.left) but the predicate still claimed prefix (+52). The unified
// resolver pulls its origin from InspectorFieldValueOriginX(field, rect) — the SAME
// function the focused-draw + caret + selection rects consume — so future visual reverts or
// new prefix-mode fields stay in sync by construction.
//
// Reads the cached focused-field layout (InspectorEnsureFocusedLayout) instead of building
// a fresh per-click layout. Same layout shape as the focused-draw consumes — typography
// (tnum) parity guaranteed because it's the SAME object on both sides.
//
// `buffer` is preserved as a parameter for symmetry with the call sites that already pass
// s_edit.buffer; the cached layout is built from s_edit.buffer, so buffer here is
// informational + a safety fallback for the (g_dw / g_fmtInspectorValue null) early-return
// path.
static int InspectorHitTestClickToCaret(const D2D1_RECT_F& valRect,
                                         InspectorFieldId field,
                                         float px,
                                         const std::wstring& buffer,
                                         float scrollX)
{
    if (!g_dw || !g_fmtInspectorValue) return (int)buffer.size();

    const float interiorL = InspectorFieldValueOriginX(field, valRect);
    const float rowH      = std::max(1.0f, valRect.bottom - valRect.top);
    const float layoutX   = (px - interiorL) + scrollX;
    const float layoutY   = rowH * 0.5f;

    IDWriteTextLayout* layout = InspectorEnsureFocusedLayout();
    if (!layout) return (int)buffer.size();

    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS htm{};
    layout->HitTestPoint(layoutX, layoutY, &trailing, &inside, &htm);

    int caret = (int)htm.textPosition + (trailing ? 1 : 0);
    if (caret < 0)                       caret = 0;
    if (caret > (int)buffer.size())      caret = (int)buffer.size();
    return caret;
}

// Forward decl: the matrix click-commit path inside HandleClick resolves
// the target grid via the same helper the scrub gesture uses. Body is
// defined further down (next to the scrub state machine).
static ProfileLayout* GridPLForScrubRect(int profileIdx, int rectIdx);

bool Editor_Inspector_HandleClick(HWND hwnd,
                                  float /*winW*/, float /*winH*/,
                                  float px, float py)
{
    // ─── Scrollbar gates ────────────────────────────────────────────────
    // MUST run before the field-hit walk. A thumb-down or track-click in
    // the scrollbar gutter would otherwise miss any field rect (gutter is
    // outside cx1) and fall through to "no hit" — but it also has to NOT
    // arm a focus-on-row gesture on a row that happens to align with the
    // cursor's Y. Routing scrollbar input first keeps the contract clean:
    // the gutter belongs to the scrollbar, and the scrollbar consumes the
    // click before anything else gets a look.
    if (s_inspectorScrollFrameValid) {
        Scrollbar::Params sbP;
        sbP.panelRect        = s_inspectorScrollPanelRect;
        sbP.contentH         = s_inspectorScrollContentH;
        sbP.scrollY          = s_inspectorScrollY;
        sbP.trackInsetTop    = 0.0f;
        sbP.trackInsetBottom = 0.0f;
        sbP.trackInsetRight  = kInspectorScrollbarMarginR;
        sbP.trackW           = kInspectorScrollbarW;
        sbP.minThumbPx       = kInspectorScrollbarMinThumb;
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        if (Scrollbar::HitThumb(sbG, px, py)) {
            // Flush any in-flight focus before stealing the gesture so a
            // pending edit doesn't lose its commit when we capture the
            // mouse.
            if (Editor_Inspector_HasFocus()) {
                Editor_Inspector_FlushOnFocusChange(hwnd);
            }
            if (s_inspectorScrollY < 0.0f)         s_inspectorScrollY = 0.0f;
            if (s_inspectorScrollY > sbG.overflow) s_inspectorScrollY = sbG.overflow;
            Scrollbar::BeginDrag(s_inspectorSbDrag, sbG, py, s_inspectorScrollY);
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        const int trackDir = Scrollbar::HitTrackPage(sbG, px, py);
        if (trackDir != 0) {
            if (Editor_Inspector_HasFocus()) {
                Editor_Inspector_FlushOnFocusChange(hwnd);
            }
            const float step = Scrollbar::PageStep(sbG);
            s_inspectorScrollY += (float)trackDir * step;
            s_inspectorScrollY = std::clamp(s_inspectorScrollY, 0.0f, sbG.overflow);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }

    // Field hits first — they sit INSIDE the GEOMETRY section header
    // rect, so a header click on top of a field would otherwise route to
    // the section toggle. (Geometry's header isn't over field rows in the
    // current layout, but the section-first walk is defensive against
    // future overlap.)
    for (const auto& fh : s_fieldHits) {
        if (px >= fh.rect.left && px <= fh.rect.right &&
            py >= fh.rect.top  && py <= fh.rect.bottom)
        {
            // Snapshot the hit data before any flush — the flush may run
            // ApplyFullLayoutPipeline, which rebuilds debugRects and
            // clears s_fieldHits on the next render. Captured values
            // survive the recompile.
            const InspectorFieldHit captured = fh;

            // Q2 auto-flush: switching from a different focused field (or clicking a
            // non-focusable widget) commits-when-valid / cancels-when-invalid before the
            // new gesture lands. Idempotent click on the same focused field stays in edit
            // mode unchanged.
            const bool switchingField =
                s_edit.field != InspectorFieldId::None &&
                (s_edit.field != captured.field ||
                 s_edit.profileIdx != captured.profileIdx ||
                 s_edit.zoneId != captured.zoneId ||
                 s_edit.gradRegion != captured.gradRegion ||
                 s_edit.gradStopIdx != captured.gradAux);

            // ── — pre-empt the focus-on-click path
            //    for grid-param pills. Arm a scrub candidate; the gesture
            //    resolves at LBUP:
            //      • released within 5 px of LBDOWN → fire the deferred click-to-type via
            //        InspectorEnterFieldEdit (preserves behavior verbatim).
            //      • moved ≥5 px vertically → escalate to scrub mode in HandleMouseMove;
            //        commit on LBUP.
            //    Other FocusableNumber fields (W/H/PositionX/Y) keep
            //    their pre-Slice-2 focus-on-LBDOWN behavior. ──
            if (captured.kind == InspectorWidgetKind::FocusableNumber &&
                IsGridScrubField(captured.field))
            {
                // Flush any prior focus before arming — same Q2 contract the focus-on-click
                // path already enforces. Idempotent when nothing is focused.
                if (switchingField) {
                    Editor_Inspector_FlushOnFocusChange(hwnd);
                }
                s_scrub.active     = true;
                s_scrub.escalated  = false;
                s_scrub.field      = captured.field;
                s_scrub.profileIdx = captured.profileIdx;
                s_scrub.zoneId     = captured.zoneId;
                // Container grids: zoneId is empty; the rect identity is the live
                // g_editorSelectIdx (same fallback the typed commit branch uses at
                // editor_inspector.cpp).
                s_scrub.rectIdx    = g_editorSelectIdx;
                s_scrub.captured   = captured;
                s_scrub.downX      = px;
                s_scrub.downY      = py;
                s_scrub.startValue = 0;
                s_scrub.undoBegun  = false;
                SetCapture(hwnd);
                if (Editor_InspectorTraceEnabled()) {
                    wchar_t tb[256];
                    _snwprintf_s(tb, _TRUNCATE,
                        L"[inspector] scrub-arm field=%ls downX=%d downY=%d\n",
                        InspectorFieldName(captured.field),
                        (int)px, (int)py);
                    Editor_InspectorTrace(tb);
                }
                return true;
            }

            switch (captured.kind) {
                case InspectorWidgetKind::FocusableNumber:
                case InspectorWidgetKind::FocusableText:
                case InspectorWidgetKind::FocusableNullableNum: {
                    // distinguish three click cases:
                    //   • Entry (no current focus): EnterFieldEdit seeds the buffer from
                    //     the displayed value, then the hit test repositions caret to the
                    //     click.
                    //   • Switch (different field/identity focused): flush the in-flight
                    //     edit, then EnterFieldEdit, then hit test.
                    //   • Same-field re-click: PRESERVE the in-flight buffer; only
                    //     reposition caret + collapse selection. (Previously this path
                    //     re-ran EnterFieldEdit and wiped unsaved typing — latent bug fixed
                    //     as a side-effect of slice 1.)
                    const bool sameField =
                        s_edit.field == captured.field &&
                        s_edit.profileIdx == captured.profileIdx &&
                        s_edit.zoneId == captured.zoneId &&
                        s_edit.gradRegion == captured.gradRegion &&
                        s_edit.gradStopIdx == captured.gradAux;

                    if (!sameField) {
                        if (switchingField) {
                            Editor_Inspector_FlushOnFocusChange(hwnd);
                        }
                        InspectorEnterFieldEdit(captured.field,
                                                captured.currentValue.c_str(),
                                                captured.profileIdx,
                                                captured.zoneId);
                    }

                    // Gradient typed-edit context (Part 1). Harmless defaults (None / -1)
                    // for non-gradient fields. Set on entry / switch / re-click so the
                    // commit branch always sees the right region + stop.
                    s_edit.gradRegion  = captured.gradRegion;
                    s_edit.gradStopIdx = captured.gradAux;

                    // Reposition caret to click point in ALL three cases.
                    // Collapse selection (anchor mirrors caret). Clear
                    // primedForReplace: a click means "edit at this
                    // point," same intent as VK_LEFT / VK_HOME — not
                    // "replace from scratch."
                    //
                    // Prefix-mode routing: the field id determines which
                    // hit-test variant to use. A non-prefix field's
                    // interiorL is valRect.left + kInsFieldTextPadX; a
                    // prefix field's interiorL adds the field's slot
                    // width (per-family: 20 px for X/Y/W/H, 36 px for
                    // ROLE/ID). Click in the prefix region of a prefix
                    // field → layoutX < 0 → HitTestPoint clamps to
                    // caret=0 (clamp-to-value-start, never lands within
                    // prefix).
                    const int prevCaret = s_edit.caret;
                    // single resolver, field-id-driven origin.
                    const int newCaret = InspectorHitTestClickToCaret(
                        captured.rect, captured.field, px,
                        s_edit.buffer, s_edit.scrollX);
                    s_edit.caret            = newCaret;
                    s_edit.anchor           = newCaret;
                    s_edit.primedForReplace = false;
                    // GLAZELINE_INSPECTOR_TRACE — re-click on the same
                    // focused field (caret repositions, buffer preserved).
                    // The !sameField paths emit focus-enter from inside
                    // InspectorEnterFieldEdit instead.
                    if (sameField && Editor_InspectorTraceEnabled()) {
                        wchar_t tb[256];
                        _snwprintf_s(tb, _TRUNCATE,
                            L"[inspector] focus-reclick field=%ls "
                            L"caret=%d prev-caret=%d\n",
                            InspectorFieldName(captured.field),
                            newCaret, prevCaret);
                        Editor_InspectorTrace(tb);
                    }
                    // arm drag-select. SetCapture so cursor leaving the field rect (or the
                    // inspector entirely) still drives mouse-move into the inspector's drag
                    // handler. Released by HandleMouseUp on LBUP or by OnCaptureLost on
                    // Alt-Tab / foreign grab. Mutually exclusive with canvas drags: canvas
                    // LBDOWN starts those, this LBDOWN was consumed by HandleClick BEFORE
                    // the canvas drag-candidate code ran.
                    s_edit.dragSelecting = true;
                    SetCapture(hwnd);
                    return true;
                }
                case InspectorWidgetKind::Dropdown: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorOpenDropdownPopup(hwnd, captured);
                    return true;
                }
                case InspectorWidgetKind::MultiSelectToggle: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorToggleMultiSelectBit(hwnd, captured);
                    return true;
                }
                case InspectorWidgetKind::EffectsEnabledToggle: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorToggleEffectsEnabled(hwnd, captured);
                    return true;
                }
                case InspectorWidgetKind::SyncGroupPicker: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorOpenSyncGroupPicker(hwnd, captured);
                    return true;
                }
                case InspectorWidgetKind::FontFamilyPicker: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorOpenFontFamilyPicker(hwnd, captured);
                    return true;
                }
                case InspectorWidgetKind::GradientButton: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorHandleGradientClick(hwnd, captured);
                    return true;
                }
                case InspectorWidgetKind::GradientStopDrag:
                case InspectorWidgetKind::GradientAngleDrag: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorGradientDragArm(hwnd, captured, px, py);
                    return true;
                }
            }
        }
    }
    // ── — matrix click-commit ── LBDOWN inside the dot grid commits rows=R, cols=C
    // atomically (single click). The hover-preview that was showing under the cursor
    // already told the user what they'd commit — no drag, no anchor, no LBUP wait. Three
    // outcomes:
    //   • feasible       → COMMIT (Editor_Undo_Begin / Commit atomic two-axis snapshot;
    //     ApplyFullLayoutPipeline).
    //   • shrink-orphan  → REFUSE-WITH-FLASH on synthetic GridMatrix field; model
    //     unchanged.
    //   • dims unchanged → no-op short-circuit (no undo entry).
    // Flushes any in-flight focus first (same Q2 contract as field switches). Holds no
    // capture.
    if (s_matrixHit.present &&
        px >= s_matrixHit.rect.left && px <= s_matrixHit.rect.right &&
        py >= s_matrixHit.rect.top  && py <= s_matrixHit.rect.bottom)
    {
        if (s_edit.field != InspectorFieldId::None) {
            Editor_Inspector_FlushOnFocusChange(hwnd);
        }
        const float relX = px - s_matrixHit.originX;
        const float relY = py - s_matrixHit.originY;
        const int   ci   = std::clamp((int)(relX / s_matrixHit.dotPitchX),
                                       0, s_matrixHit.maxCols - 1);
        const int   ri   = std::clamp((int)(relY / s_matrixHit.dotPitchY),
                                       0, s_matrixHit.maxRows - 1);
        const int   pickedCols = ci + 1;
        const int   pickedRows = ri + 1;
        const int   profIdx    = s_matrixHit.profileIdx;
        const int   rectIdx    = s_matrixHit.rectIdx;

        // Resolve the grid PL for the click target (defensive — if the
        // selection or recompile reordered debugRects between render
        // and click, bail out cleanly).
        ProfileLayout* gridPL = GridPLForScrubRect(profIdx, rectIdx);
        if (!gridPL) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }

        // Orphan check: same predicate as typed-commit shrink-orphan
        // and the original drag-pick — single source of truth for
        // "would this new dims orphan placed children."
        int  usedCells   = 0;
        bool wouldOrphan = false;
        for (const auto& ch : gridPL->children) {
            const int csp = std::max(1, ch.colSpan);
            const int rsp = std::max(1, ch.rowSpan);
            usedCells += csp * rsp;
            if (ch.hasCol && ch.col + csp > pickedCols) { wouldOrphan = true; break; }
            if (ch.hasRow && ch.row + rsp > pickedRows) { wouldOrphan = true; break; }
        }
        if (!wouldOrphan && usedCells > pickedRows * pickedCols) {
            wouldOrphan = true;
        }

        // Resolve zoneId for flash / undo. Container grids have empty
        // zoneId; matches the typed-commit convention via s_edit.zoneId.
        std::wstring zoneIdSv;
        if (profIdx >= 0 && profIdx < (int)g_cfg.profiles.size()) {
            DisplayProfile& pp = g_cfg.profiles[(size_t)profIdx];
            if (rectIdx >= 0 && rectIdx < (int)pp.debugRects.size()) {
                zoneIdSv = pp.debugRects[(size_t)rectIdx].zoneId;
            }
        }

        if (wouldOrphan) {
            // GRID polish — refuse-hint pair. Coral flash on the matrix bounds + coral hint
            // between pills and matrix. The N in the message is the grid's actual
            // placed-child count, computed at refuse time (uniform across grow-orphan and
            // shrink-orphan — both are blocked by the same predicate).
            const D2D1_COLOR_F coral =
                kBadgeStyles[(int)InspectorBadgeKind::Container].border;
            InspectorTriggerFieldFlash(InspectorFieldId::GridMatrix,
                                       profIdx, zoneIdSv, hwnd, &coral);
            const int childN = (int)gridPL->children.size();
            wchar_t hintBuf[64];
            _snwprintf_s(hintBuf, _TRUNCATE, L"Can't shrink below %d child%ls",
                       childN, childN == 1 ? L"" : L"ren");
            InspectorTriggerGridRefuseHint(hintBuf, profIdx, zoneIdSv, hwnd);
            if (Editor_InspectorTraceEnabled()) {
                wchar_t tb[256];
                swprintf_s(tb,
                    L"[inspector] matrix-refuse reason=orphan cols=%d rows=%d\n",
                    pickedCols, pickedRows);
                Editor_InspectorTrace(tb);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }

        // No-op short-circuit: clicked dims match current. No undo
        // snapshot, no pipeline call.
        if (gridPL->rows == pickedRows && gridPL->columns == pickedCols) {
            if (Editor_InspectorTraceEnabled()) {
                wchar_t tb[256];
                swprintf_s(tb,
                    L"[inspector] matrix-commit cols=%d rows=%d noop=1\n",
                    pickedCols, pickedRows);
                Editor_InspectorTrace(tb);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }

        // Commit both axes in ONE undo snapshot.
        Editor_Undo_Begin(profIdx);
        gridPL->columns = pickedCols;
        gridPL->rows    = pickedRows;
        // GRID polish — a successful commit clears any in-flight refuse hint (spec: linger
        // ~2.5 s OR next successful edit).
        InspectorClearGridRefuseHint();
        ApplyFullLayoutPipeline();
        Editor_Undo_Commit(profIdx, zoneIdSv);
        if (Editor_InspectorTraceEnabled()) {
            wchar_t tb[256];
            swprintf_s(tb,
                L"[inspector] matrix-commit cols=%d rows=%d noop=0\n",
                pickedCols, pickedRows);
            Editor_InspectorTrace(tb);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    for (const auto& h : s_headerHits) {
        if (px >= h.rect.left && px <= h.rect.right &&
            py >= h.rect.top  && py <= h.rect.bottom)
        {
            // Section collapse may hide the focused field row. Flush the in-flight edit so
            // the user doesn't end up typing into an invisible buffer.
            if (s_edit.field != InspectorFieldId::None) {
                Editor_Inspector_FlushOnFocusChange(hwnd);
            }
            InspectorToggleCollapsed(h.key, h.defaultCollapsed);
            return true;
        }
    }
    // Click landed inside the inspector panel but didn't hit any focusable field, picker
    // widget, or section header. If a field is currently focused, this is a "click outside
    // the field" gesture just like clicking the viewport or another field — commit and
    // defocus. Closes the gap where dead-space clicks (labels, blank rows, panel
    // background) left focus stuck while the other two outside-the-field gestures
    // defocused: viewport-click flushes via editor_input.cpp (gated on
    // !PointInsideInspector); field-switch flushes via line 612 above (gated on
    // switchingField). Dead-space had no flush gate — neither outside-the-inspector nor a
    // field hit — so focus persisted.
    //
    // Uses FlushOnFocusChange = commit-then-cancel, matching the viewport-click and
    // field-switch semantic exactly (commit-not-discard).
    if (s_edit.field != InspectorFieldId::None) {
        Editor_Inspector_FlushOnFocusChange(hwnd);
        return true;
    }
    return false;
}

// ─── Field edit lifecycle helpers ──────────────────────────────────────────
// Enter edit on `field` with the field's current value as the initial buffer. profileIdx +
// zoneId pin the target identity for the gesture so recompile-induced rect reordering
// doesn't strand the edit. The actual commit (parse + g_cfg mutation +
// Editor_Undo_Begin/Commit) lands in 5a-5; 5a-4 ships the focus/buffer/cancel machinery.
static void InspectorEnterFieldEdit(InspectorFieldId field,
                                    const wchar_t* initialValue,
                                    int profileIdx,
                                    const std::wstring& zoneId)
{
    // release any stale cached layout BEFORE reseeding the buffer. The lazy-rebuild check
    // inside InspectorEnsureFocusedLayout would also catch this (it compares
    // cachedLayoutBuffer == buffer), but an explicit release at the focus-transition seam
    // keeps the invariant "cache exists iff focused" tight and saves one
    // stale-pointer-but-buffer-matches edge case (the new field happens to seed an
    // identical buffer to the prior field).
    InspectorReleaseFocusedLayout();
    s_edit.field       = field;
    s_edit.buffer      = initialValue ? initialValue : L"";
    s_edit.caret       = (int)s_edit.buffer.size();
    s_edit.anchor      = s_edit.caret;   // entry has no selection
    s_edit.profileIdx  = profileIdx;
    s_edit.zoneId      = zoneId;
    s_edit.bufferDirty = false;          // fresh focus = clean seed
    // scrollX is a per-field render-time scroll offset, not a per-edit-session property;
    // without this reset, a prior field's non-zero scrollX leaks into the new field's first
    // hit-test (layoutX = (px - interiorL) + scrollX shifts by the leaked amount, making
    // the very first click on the new field land at the wrong glyph). Subsequent clicks on
    // the same field self-correct via the caret-follows-scroll rule in drawFocusedFieldBox,
    // but the first-click error was visible enough to surface as the user-reported "sticky
    // click-to-caret" symptom. Reset belongs here at the focus-entry choke point — the
    // sameField re-click branch (editor_inspector.cpp `if (!sameField)` gate) SKIPS this
    // function and preserves mid-edit scroll for ongoing typing.
    s_edit.scrollX     = 0.0f;
    // GLAZELINE_INSPECTOR_TRACE — fresh focus on a field. Scenario scripts
    // use this paired with field-rect to assert "click reached the
    // intended field." Re-clicks on the same focused field route through
    // the focus-reclick site in Editor_Inspector_HandleClick, not here.
    if (Editor_InspectorTraceEnabled()) {
        wchar_t tb[256];
        _snwprintf_s(tb, _TRUNCATE,
            L"[inspector] focus-enter field=%ls profile=%d zone=\"%ls\" "
            L"caret=%d anchor=%d\n",
            InspectorFieldName(field),
            profileIdx, zoneId.c_str(),
            s_edit.caret, s_edit.anchor);
        Editor_InspectorTrace(tb);
    }
}

// drag-select mouse-move. Dispatched from Editor_OnMouseMove when s_edit.dragSelecting is
// true. Hit-tests the cursor px against the published focused-field rect using the same
// InspectorHitTestClickToCaret helper the click handler uses; the result becomes the new
// caret while anchor stays put, extending the selection.
//
// Returns true (consumes the WM_MOUSEMOVE) when a drag-select is in flight, false
// otherwise. The caller's dispatch is gated on this — when false, the canvas move handler
// runs as usual.
//
// HitTestPoint clamps px outside the field bounds to {0, buffer.size()} natively, so cursor
// leaving the field horizontally just clamps the caret at an end (the audit-flagged "clamp
// only, no auto-scroll-while-dragging" decision). With SetCapture on the editor hwnd,
// mouse-move continues to fire even when the cursor leaves the inspector entirely.

// ─── — drag-scrub helpers ──────────────────────────
// Field-class predicate: only the 4 grid-param pills participate in the scrub gesture. All
// other FocusableNumber fields keep their pre-Slice-2 click-to-type-on-LBDOWN behavior.
static bool IsGridScrubField(InspectorFieldId f)
{
    return f == InspectorFieldId::GridRows   ||
           f == InspectorFieldId::GridCols   ||
           f == InspectorFieldId::GridRowGap ||
           f == InspectorFieldId::GridColGap;
}

// Sensitivity: pixels-of-drag per ±1 step. Rows/Cols are integer counts (coarse-feel — 8
// px/step prevents accidental over-shoot at small counts); Gaps are pixel values (fine-feel
// — 4 px/step gives a closer-to-1:1 drag-distance-to-pixel-value mapping).
static float GridScrubPxPerStep(InspectorFieldId f)
{
    if (f == InspectorFieldId::GridRowGap ||
        f == InspectorFieldId::GridColGap) return 4.0f;
    return 8.0f;
}

// Resolves the grid ProfileLayout for the selected debugRect (same logic
// as the typed-commit branch). Returns nullptr if the resolution is
// invalid (the rect was deselected or the rect's grid identity changed
// out from under the scrub gesture — defensive against an in-flight
// recompile reordering debugRects).
static ProfileLayout* GridPLForScrubRect(int profileIdx, int rectIdx)
{
    if (profileIdx < 0 || profileIdx >= (int)g_cfg.profiles.size()) return nullptr;
    DisplayProfile& pp = g_cfg.profiles[(size_t)profileIdx];
    if (rectIdx < 0 || rectIdx >= (int)pp.debugRects.size()) return nullptr;
    const LayoutDebugRect& sd = pp.debugRects[(size_t)rectIdx];
    if (!sd.isContainer || sd.type != LayoutType::Grid) return nullptr;
    ProfileLayout* gridPL = sd.editChild
                              ? sd.editChild->nested.get()
                              : sd.editParent;
    if (!gridPL || gridPL->type != LayoutType::Grid) return nullptr;
    return gridPL;
}

// Min-feasible rows/cols for the shrink-clamp during scrub. Mirror of
// the typed-commit shrink-orphan predicate (in the "grid-params" commit
// branch) — finds the LOWEST value the proposed axis can take without
// orphaning any placed child. Two sources of floor:
//   • Explicit placements: max(ch.row + ch.rowSpan) across hasRow
//     children sets the row floor; max(ch.col + ch.colSpan) the col
//     floor.
//   • Auto-placed safety: total used cells Σ(colSpan*rowSpan) must
//     fit in newRows*newCols, so the floor of (rows) is
//     ceil(used / cols) and vice versa.
// Returns max(1, …) — the model can't represent a 0-row or 0-col grid.
static int GridScrubMinFeasibleRows(const ProfileLayout* pl)
{
    if (!pl) return 1;
    int explicitFloor = 1;
    int usedCells = 0;
    for (const auto& ch : pl->children) {
        const int csp = std::max(1, ch.colSpan);
        const int rsp = std::max(1, ch.rowSpan);
        usedCells += csp * rsp;
        if (ch.hasRow) {
            explicitFloor = std::max(explicitFloor, ch.row + rsp);
        }
    }
    const int cols = std::max(1, pl->columns);
    const int packFloor = (usedCells + cols - 1) / cols;  // ceil(used/cols)
    return std::max(1, std::max(explicitFloor, packFloor));
}
static int GridScrubMinFeasibleCols(const ProfileLayout* pl)
{
    if (!pl) return 1;
    int explicitFloor = 1;
    int usedCells = 0;
    for (const auto& ch : pl->children) {
        const int csp = std::max(1, ch.colSpan);
        const int rsp = std::max(1, ch.rowSpan);
        usedCells += csp * rsp;
        if (ch.hasCol) {
            explicitFloor = std::max(explicitFloor, ch.col + csp);
        }
    }
    const int rows = std::max(1, pl->rows);
    const int packFloor = (usedCells + rows - 1) / rows;  // ceil(used/rows)
    return std::max(1, std::max(explicitFloor, packFloor));
}

// Read/write the field's current int value on the grid PL.
static int GridScrubReadField(const ProfileLayout* pl, InspectorFieldId f)
{
    if (!pl) return 0;
    if (f == InspectorFieldId::GridRows)   return pl->rows;
    if (f == InspectorFieldId::GridCols)   return pl->columns;
    if (f == InspectorFieldId::GridRowGap) return pl->rowGap;
    if (f == InspectorFieldId::GridColGap) return pl->columnGap;
    return 0;
}
static void GridScrubWriteField(ProfileLayout* pl, InspectorFieldId f, int v)
{
    if (!pl) return;
    if      (f == InspectorFieldId::GridRows)   pl->rows      = v;
    else if (f == InspectorFieldId::GridCols)   pl->columns   = v;
    else if (f == InspectorFieldId::GridRowGap) pl->rowGap    = v;
    else if (f == InspectorFieldId::GridColGap) pl->columnGap = v;
}

// GRID polish — fixed caps on rows/cols, dynamic relative cap on gaps. Both caps reuse the
// existing refuse-on-discrete / clamp-on-continuous policy (typed-commit + matrix-pick
// REFUSE-with-flash; scrub CLAMPS).
//
//   • kGridMaxCols / kGridMaxRows: EXACT match to the matrix picker's range (kMatrixMaxCols
//     / kMatrixMaxRows at editor_inspector.cpp). Single source of truth — matrix-range ==
//     scrub-ceiling == type-ceiling. The matrix can never exceed because it IS the cap;
//     typed/scrub enforces it explicitly.
//   • kGridMinCellPx: degeneracy floor for resolved cell extent. Guards against cells
//     collapsing to ≤0 or single-pixel slivers when gaps consume too much of the container.
//     Small enough that real configs (existing 2-20px gaps in small grids) are never
//     affected.
static constexpr int kGridMaxCols   = 12;
static constexpr int kGridMaxRows   = 10;
static constexpr int kGridMinCellPx = 4;

// Dynamic upper bound on a single-axis gap that keeps cells ≥ kGridMinCellPx.
// Derived from the CompileGrid cell formula
//     colW = (innerW - (cols-1)*columnGap) / cols
// solved for the gap value at which colW == kGridMinCellPx:
//     maxGap = (innerExtent - kGridMinCellPx * count) / (count - 1)
//
// EDGE: count == 1 has zero gaps on that axis (N-1 == 0). The gap is
// irrelevant — the count==1 case returns INT_MAX so the std::min clamp is a
// no-op. Without this, divide-by-zero or a meaningless cap.
//
// Floor of the float result — integer gaps round DOWN to stay strictly
// inside the bound. Negative result (container already too small for even
// minCell-sized cells at the current count) → 0.
static int GridMaxGapForAxis(float innerExtent, int count)
{
    if (count <= 1) return std::numeric_limits<int>::max();
    const float maxGap =
        (innerExtent - (float)kGridMinCellPx * (float)count) / (float)(count - 1);
    if (maxGap < 0.0f) return 0;
    return (int)maxGap;  // truncate toward zero — stays inside the bound
}

// Clamp the proposed value into the feasible range for the given axis.
// Rows/Cols: clamp at [min-feasible, max-cap] (shrink-orphan floor below,
// matrix-parity ceiling above). Gaps: clamp at [0, dynamic-max] where the
// dynamic max is the gap value that keeps cells ≥ kGridMinCellPx given the
// container's current inner extent and the OTHER axis's count. Caller passes
// innerW/innerH from the grid's resolved LayoutDebugRect.
static int GridScrubClampValue(const ProfileLayout* pl,
                               float innerW, float innerH,
                               InspectorFieldId f, int proposed)
{
    if (f == InspectorFieldId::GridRows) {
        return std::clamp(proposed,
                          GridScrubMinFeasibleRows(pl),
                          kGridMaxRows);
    }
    if (f == InspectorFieldId::GridCols) {
        return std::clamp(proposed,
                          GridScrubMinFeasibleCols(pl),
                          kGridMaxCols);
    }
    // Gaps: 0 floor, dynamic ceiling. rowGap is bounded by innerH × rows;
    // columnGap by innerW × cols.
    if (f == InspectorFieldId::GridRowGap) {
        const int rows = pl ? std::max(1, pl->rows) : 1;
        return std::clamp(proposed, 0, GridMaxGapForAxis(innerH, rows));
    }
    if (f == InspectorFieldId::GridColGap) {
        const int cols = pl ? std::max(1, pl->columns) : 1;
        return std::clamp(proposed, 0, GridMaxGapForAxis(innerW, cols));
    }
    return std::max(0, proposed);
}

// Trace helper — emits one line per gesture lifecycle event. Suppressed
// when GLAZELINE_INSPECTOR_TRACE is off.
static void InspectorTraceScrub(const wchar_t* phase,
                                InspectorFieldId field,
                                int from, int to)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[256];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] scrub-%ls field=%ls from=%d to=%d\n",
        phase, InspectorFieldName(field), from, to);
    Editor_InspectorTrace(tb);
}

bool Editor_Inspector_HandleMouseMove(HWND hwnd, LPARAM lParam)
{
    // Track the cursor for gradient-editor hover (degree chips + +/- buttons).
    // Set before any early-return so it's always current.
    s_inspectorMouse = {(float)(int)(short)LOWORD(lParam),
                        (float)(int)(short)HIWORD(lParam)};

    // ─── Active scrollbar drag → update scrollY ─────────────────────────
    // Takes absolute precedence over every other gesture state (matrix
    // pick, scrub, drag-select). The drag was armed by HandleClick and
    // holds SetCapture, so the cursor's Y is meaningful even outside the
    // inspector panel.
    if (s_inspectorSbDrag.active && s_inspectorScrollFrameValid) {
        const float py = (float)(int)(short)HIWORD(lParam);
        Scrollbar::Params sbP;
        sbP.panelRect        = s_inspectorScrollPanelRect;
        sbP.contentH         = s_inspectorScrollContentH;
        sbP.scrollY          = s_inspectorScrollY;
        sbP.trackInsetTop    = 0.0f;
        sbP.trackInsetBottom = 0.0f;
        sbP.trackInsetRight  = kInspectorScrollbarMarginR;
        sbP.trackW           = kInspectorScrollbarW;
        sbP.minThumbPx       = kInspectorScrollbarMinThumb;
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        const float nextY = Scrollbar::UpdateDrag(s_inspectorSbDrag, py);
        s_inspectorScrollY = std::clamp(nextY, 0.0f, sbG.overflow);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // ─── Gradient drag ───────────────────────────────────────
    // Holds capture; takes precedence over passive hover + scrub + drag-select. Mutually
    // exclusive with those (armed from distinct controls).
    {
        const float px = (float)(int)(short)LOWORD(lParam);
        const float py = (float)(int)(short)HIWORD(lParam);
        if (InspectorGradientDragMove(hwnd, px, py)) return true;
    }

    // Thumb hover for tint. Doesn't consume the event — falls through
    // to the matrix-pick / scrub / drag-select state machines below.
    if (s_inspectorScrollFrameValid) {
        const float px = (float)(int)(short)LOWORD(lParam);
        const float py = (float)(int)(short)HIWORD(lParam);
        Scrollbar::Params sbP;
        sbP.panelRect        = s_inspectorScrollPanelRect;
        sbP.contentH         = s_inspectorScrollContentH;
        sbP.scrollY          = s_inspectorScrollY;
        sbP.trackInsetTop    = 0.0f;
        sbP.trackInsetBottom = 0.0f;
        sbP.trackInsetRight  = kInspectorScrollbarMarginR;
        sbP.trackW           = kInspectorScrollbarW;
        sbP.minThumbPx       = kInspectorScrollbarMinThumb;
        const bool hover = Scrollbar::HitThumb(Scrollbar::Compute(sbP), px, py);
        if (hover != s_inspectorSbThumbHover) {
            s_inspectorSbThumbHover = hover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    // Matrix hover-preview update. Passive read of cursor position: if inside the published
    // matrix rect, set hoverCols/Rows from the cell under cursor; if outside (or
    // s_matrixHit absent), clear the hover. Doesn't consume the event — scrollbar-thumb
    // tint, scrub, and drag-select still see the move below. Holds no capture.
    {
        const float px = (float)(int)(short)LOWORD(lParam);
        const float py = (float)(int)(short)HIWORD(lParam);
        const bool insideMatrix =
            s_matrixHit.present &&
            px >= s_matrixHit.rect.left && px <= s_matrixHit.rect.right &&
            py >= s_matrixHit.rect.top  && py <= s_matrixHit.rect.bottom;
        if (insideMatrix) {
            // Cell under cursor — clamp to the visible matrix bounds
            // (12×10). Cursor BEFORE the origin clamps to (1,1) (zero-
            // indexed cell 0 → 1-based count 1).
            const float relX = px - s_matrixHit.originX;
            const float relY = py - s_matrixHit.originY;
            const int   ci   = std::clamp((int)(relX / s_matrixHit.dotPitchX),
                                           0, s_matrixHit.maxCols - 1);
            const int   ri   = std::clamp((int)(relY / s_matrixHit.dotPitchY),
                                           0, s_matrixHit.maxRows - 1);
            const int   newCols = ci + 1;
            const int   newRows = ri + 1;
            const bool stateChanged =
                !s_matrixHover.active ||
                s_matrixHover.profileIdx != s_matrixHit.profileIdx ||
                s_matrixHover.rectIdx    != s_matrixHit.rectIdx ||
                s_matrixHover.hoverCols  != newCols ||
                s_matrixHover.hoverRows  != newRows;
            if (stateChanged) {
                s_matrixHover.active     = true;
                s_matrixHover.profileIdx = s_matrixHit.profileIdx;
                s_matrixHover.rectIdx    = s_matrixHit.rectIdx;
                s_matrixHover.hoverCols  = newCols;
                s_matrixHover.hoverRows  = newRows;
                if (Editor_InspectorTraceEnabled()) {
                    wchar_t tb[256];
                    swprintf_s(tb,
                        L"[inspector] matrix-hover cols=%d rows=%d\n",
                        newCols, newRows);
                    Editor_InspectorTrace(tb);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (s_matrixHover.active) {
            // Cursor moved out of the matrix bounds — revert to idle.
            s_matrixHover = {};
            if (Editor_InspectorTraceEnabled()) {
                Editor_InspectorTrace(L"[inspector] matrix-hover-clear\n");
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    // Polish #6: font-row missing-hint tooltip dwell. Activates only when
    // the last-rendered font row was flagged missing AND the cursor sits
    // inside the value column. Hover region matches the click hit-rect
    // (symmetric); the 0.42s dwell gate prevents accidental tooltip
    // surfaces during quick passes en route to clicking the picker.
    // Fade math lives in the render path (driven by g_animTime), so all
    // we publish here is the on/off toggle and the dwell-start timestamp.
    {
        const float px = (float)(int)(short)LOWORD(lParam);
        const float py = (float)(int)(short)HIWORD(lParam);
        const D2D1_RECT_F& r = s_lastFontRow.rect;
        const bool insideRow = s_lastFontRow.missing &&
            (r.right > r.left) &&
            px >= r.left && px <= r.right &&
            py >= r.top  && py <= r.bottom;
        if (insideRow && !s_fontTip.active) {
            s_fontTip.active       = true;
            s_fontTip.activeStartT = g_animTime;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (!insideRow && s_fontTip.active) {
            s_fontTip.active = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    // scrub: candidate or escalated takes precedence over any text drag-select (the two
    // states are mutually exclusive by construction — grid-pill clicks arm scrub and skip
    // dragSelecting=true setup).
    if (s_scrub.active) {
        const float px = (float)(int)(short)LOWORD(lParam);
        const float py = (float)(int)(short)HIWORD(lParam);
        const float dx = px - s_scrub.downX;
        const float dy = py - s_scrub.downY;
        const float dist = std::sqrt(dx * dx + dy * dy);

        if (!s_scrub.escalated) {
            // Still a candidate. Escalate only past the threshold; below
            // it the gesture might still be a click.
            if (dist < kInspectorScrubThresholdPx) return true;
            // Escalation. Capture the snapshot once (Editor_Undo_Begin)
            // and emit the escalation trace.
            ProfileLayout* pl = GridPLForScrubRect(s_scrub.profileIdx,
                                                   s_scrub.rectIdx);
            if (!pl) {
                // Selected grid evaporated mid-gesture — abort scrub.
                s_scrub = {};
                if (GetCapture() == hwnd) ReleaseCapture();
                return true;
            }
            s_scrub.startValue = GridScrubReadField(pl, s_scrub.field);
            Editor_Undo_Begin(s_scrub.profileIdx);
            s_scrub.undoBegun = true;
            s_scrub.escalated = true;
            InspectorTraceScrub(L"escalate", s_scrub.field,
                                s_scrub.startValue, s_scrub.startValue);
        }

        // Step computation. Vertical drag drives value: up = +,
        // down = −. The integer delta is (downY − py) / pxPerStep,
        // rounded toward zero (no fractional steps). Reading the
        // ABSOLUTE delta from downY (not lastStepY) means the gesture
        // is fully reversible mid-drag — dragging up then back down
        // returns to startValue without accumulated drift.
        ProfileLayout* pl = GridPLForScrubRect(s_scrub.profileIdx,
                                               s_scrub.rectIdx);
        if (!pl) return true;
        // Resolve the grid's resolved inner extent (post-padding) — the
        // CompileGrid cell-math container. Needed for the gap dynamic-max
        // clamp. Bail safely if the debugRect lookup falls out of range
        // mid-gesture (recompile during scrub).
        float innerW = 0.0f, innerH = 0.0f;
        if (s_scrub.profileIdx >= 0 &&
            s_scrub.profileIdx < (int)g_cfg.profiles.size())
        {
            const DisplayProfile& pp =
                g_cfg.profiles[(size_t)s_scrub.profileIdx];
            if (s_scrub.rectIdx >= 0 &&
                s_scrub.rectIdx < (int)pp.debugRects.size())
            {
                innerW = pp.debugRects[(size_t)s_scrub.rectIdx].innerW;
                innerH = pp.debugRects[(size_t)s_scrub.rectIdx].innerH;
            }
        }
        const float pxPerStep = GridScrubPxPerStep(s_scrub.field);
        const int   deltaSteps = (int)((s_scrub.downY - py) / pxPerStep);
        const int   proposed   = s_scrub.startValue + deltaSteps;
        const int   clamped    = GridScrubClampValue(pl, innerW, innerH,
                                                     s_scrub.field, proposed);
        const int   current    = GridScrubReadField(pl, s_scrub.field);
        if (clamped != current) {
            GridScrubWriteField(pl, s_scrub.field, clamped);
            ApplyFullLayoutPipeline();
            InspectorTraceScrub(L"step", s_scrub.field, current, clamped);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        // NS-resize cursor for the duration of the escalated scrub.
        // SetCursor inside a captured-drag is honored by Windows for
        // the next message; reset implicitly on LBUP when the cursor
        // moves over a non-scrub region.
        SetCursor(LoadCursor(nullptr, IDC_SIZENS));
        return true;
    }

    if (!s_edit.dragSelecting) return false;
    const float px = (float)(int)(short)LOWORD(lParam);
    // single resolver consumes InspectorFieldValueOriginX, which knows whether the focused
    // field is prefix-mode via InspectorPrefixValueOffsetW(s_edit.field). The
    // s_focusedFieldIsPrefix companion flag is retired (no callers remain after the
    // collapse).
    const int newCaret = InspectorHitTestClickToCaret(
        s_focusedFieldRect, s_edit.field, px,
        s_edit.buffer, s_edit.scrollX);
    if (newCaret != s_edit.caret) {
        s_edit.caret = newCaret;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

// drag-select mouse-up. Ends the drag and releases capture. Returns true (consumes
// WM_LBUTTONUP) when a drag was active, false otherwise — the caller falls through to
// canvas LBUP only when this returns false.
//
// No selection-state mutation here — whatever caret + anchor are at release stays as the
// final selection. anchor == caret (drag stayed within one character bound) collapses to a
// no-selection state naturally; the next typed char is a normal insert.
bool Editor_Inspector_HandleMouseUp(HWND hwnd)
{
    // ─── Scrollbar drag terminator ──────────────────────────────────────
    // CRITICAL: must run BEFORE the matrix-pick / scrub / drag-select
    // release paths. An LBUP terminating a thumb-drag is NOT a click on
    // whatever's under the cursor — it would otherwise fall through and
    // (a) clear a focus the drag never touched or (b) commit an in-flight
    // scrub. Consume the event and stop.
    if (s_inspectorSbDrag.active) {
        Scrollbar::EndDrag(s_inspectorSbDrag);
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Gradient drag release — commit (escalated) or stop-select (handle click without
    // drag). Before the scrub / drag-select paths.
    if (InspectorGradientDragUp(hwnd)) return true;


    // ── — scrub release ── Resolves the gesture identity at LBUP:
    //   • escalated == true → COMMIT the snapshot via Editor_Undo_Commit (the mutations
    //     landed live via HandleMouseMove's per-step ApplyFullLayoutPipeline calls). The
    //     grid PL is in its final state; the snapshot is the pre-scrub baseline.
    //   • escalated == false → the gesture was a click. Fire the deferred focus via
    //     InspectorEnterFieldEdit so click-to-type takes over. The hit rect / current value
    //     stored at arm-time seeds the focus.
    if (s_scrub.active) {
        const bool wasEscalated = s_scrub.escalated;
        const InspectorFieldHit cap = s_scrub.captured;
        const int  profIdx          = s_scrub.profileIdx;
        const std::wstring zoneIdSv = s_scrub.zoneId;
        const int  startValue       = s_scrub.startValue;
        const bool undoBegun        = s_scrub.undoBegun;
        // Clear state BEFORE any callback so a re-arm (focus-change
        // flush, etc.) can run cleanly. Capture released after the
        // commit-or-focus action below.
        s_scrub = {};

        if (wasEscalated && undoBegun) {
            ProfileLayout* pl = GridPLForScrubRect(profIdx, g_editorSelectIdx);
            const int finalValue = pl ? GridScrubReadField(pl, cap.field) : startValue;
            if (finalValue == startValue) {
                // No net change after clamping (e.g. dragged down into a
                // clamp wall, then back up to the start). Abort the
                // snapshot to avoid an empty undo entry.
                Editor_Undo_Abort();
            } else {
                Editor_Undo_Commit(profIdx, zoneIdSv);
                // GRID polish — a scrub that produced a net change is a successful edit;
                // clear any in-flight refuse hint (spec: linger ~2.5 s OR next successful
                // edit).
                InspectorClearGridRefuseHint();
            }
            InspectorTraceScrub(L"commit", cap.field, startValue, finalValue);
        } else {
            // Fall through to click-to-type. InspectorEnterFieldEdit
            // seeds buffer with the captured value the render path
            // painted at LBDOWN time — same shape as a non-grid pill
            // click. Caret to end (no hit-test caret-place since the
            // user's release point is meaningless once we know this was
            // a click).
            InspectorEnterFieldEdit(cap.field,
                                    cap.currentValue.c_str(),
                                    cap.profileIdx,
                                    cap.zoneId);
            if (Editor_InspectorTraceEnabled()) {
                wchar_t tb[256];
                _snwprintf_s(tb, _TRUNCATE,
                    L"[inspector] scrub-cancel-as-click field=%ls\n",
                    InspectorFieldName(cap.field));
                Editor_InspectorTrace(tb);
            }
        }
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    if (!s_edit.dragSelecting) return false;
    s_edit.dragSelecting = false;
    if (GetCapture() == hwnd) ReleaseCapture();
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

// WM_CAPTURECHANGED cleanup. Capture yanked away by Alt+Tab, foreign SetCapture, focus loss
// — the drag-select state needs to bail without committing OR mutating selection. The
// partial selection at the moment of capture loss stays as-is (it's the user's intent up to
// that point); only the dragSelecting flag clears so subsequent mouse-moves stop driving
// the now-dead drag.
//
// Dispatched from Editor_OnCaptureChanged. Mirror of the other capture-loss cleanups there
// (scrollbar / canvas pan / drag-mode). Returns nothing — capture-changed cleanup is
// non-consuming.
void Editor_Inspector_OnCaptureLost()
{
    s_edit.dragSelecting = false;
    // Keep what the interrupted drag already changed, as one undo step.
    if (s_scrub.active) {
        if (s_scrub.undoBegun) Editor_Undo_Commit(s_scrub.profileIdx, s_scrub.zoneId);
        s_scrub = {};
    }
    // Gradient drag — same contract.
    InspectorGradientDragCaptureLost();
    // No matrix cleanup needed on capture loss — the reworked hover-
    // preview + click-commit model holds no capture and accumulates no
    // pending snapshot. The next WM_MOUSEMOVE inside the panel will
    // re-derive s_matrixHover from cursor position vs s_matrixHit.
}

// double-click select-all. Dispatched from main.cpp's WM_LBUTTONDBLCLK case — Windows emits
// LBUTTONDBLCLK in place of the 2nd LBUTTONDOWN when click-spacing falls under the system
// double-click threshold (CS_DBLCLKS is set on the editor class at main.cpp, so this
// message is delivered today). The 1st click of the dblclk ran through HandleClick (slice 1
// focus + caret positioning + slice 2 SetCapture + dragSelecting=true), then WM_LBUTTONUP
// ended that drag-select. This second click consults s_fieldHits to confirm the cursor is
// on a focusable field, then selects all if the focused field matches the dblclk target.
//
// Behavior choice: select-all for BOTH numeric and text fields. Short identifiers
// (role/id/sync_group) and single-token numerics make the whole-value semantic equally
// useful as word-boundary, and it matches standard Windows edit-control behavior.
//
// The 2nd click's LBUTTONUP is delivered as a normal WM_LBUTTONUP (not dblclk-aware). Since
// this handler doesn't SetCapture or set dragSelecting, HandleMouseUp returns false for
// that LBUTTONUP and it falls through to the canvas LBUP handler — which is a no-op when no
// canvas drag is active. Clean.
//
// Returns true iff a focusable field was double-clicked AND it's the currently-focused
// field — the caller (WndProc) consumes the message on true; on false the message falls to
// DefWindowProcW (silent).
bool Editor_Inspector_HandleDoubleClick(HWND hwnd, float px, float py)
{
    if (s_edit.field == InspectorFieldId::None) return false;
    for (const auto& fh : s_fieldHits) {
        if (px < fh.rect.left || px > fh.rect.right ||
            py < fh.rect.top  || py > fh.rect.bottom) continue;
        if (fh.kind != InspectorWidgetKind::FocusableNumber &&
            fh.kind != InspectorWidgetKind::FocusableText &&
            fh.kind != InspectorWidgetKind::FocusableNullableNum) {
            return false;
        }
        if (s_edit.field != fh.field ||
            s_edit.profileIdx != fh.profileIdx ||
            s_edit.zoneId != fh.zoneId) {
            // Cursor on a different field than the focused one — should
            // not normally happen (LBUTTONDBLCLK requires positional
            // proximity to the 1st LBUTTONDOWN, which focused this
            // field). Defensive no-op.
            return false;
        }
        s_edit.primedForReplace = false;
        s_edit.anchor = 0;
        s_edit.caret  = (int)s_edit.buffer.size();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    return false;
}

// Classify a field by its input vocabulary at WM_CHAR time. Numeric fields
// accept digits + decimal + minus; text fields accept any printable char
// (validation happens at commit). Nullable-Number fields (Typography in
// 5b-6) classify as numeric — the "0 = inherits" semantic lives in
// commit/display logic, not in keystroke filtering.
static bool InspectorFieldIsTextual(InspectorFieldId f)
{
    return f == InspectorFieldId::RoleId ||
           f == InspectorFieldId::ZoneId ||
           f == InspectorFieldId::SyncGroup;  // "(new...)" Text edit path
}

// per-field char-accept predicate. Used by HandleChar (keystroke input) AND by the Ctrl+V
// paste filter — one source of truth so paste and typing can't diverge on what each field
// accepts. Mirrors HandleChar's original inline logic plus the ch < 32 control-char reject
// that HandleChar applies before the per-field check.
//
// Textual fields reject JSON-unsafe chars (", \, \n, \r, \t) so a typed or pasted role/id
// can't break settings.json round-trip. Numeric fields accept only digit / decimal / minus
// — parse-time validation (InspectorParseNumber at commit) catches structurally invalid
// strings like "1.5.5" or "--3" rather than enforcing single-decimal here (matches
// keystroke input: today's HandleChar lets the user type "1.5.5" char-by-char and rejects
// at commit).
static size_t InspectorFieldMaxLen(InspectorFieldId f)
{
    return InspectorFieldIsTextual(f) ? 64 : 12;
}

static bool InspectorAcceptCharForField(InspectorFieldId f, wchar_t ch)
{
    if (ch < 32 || ch == 0x7F) return false;   // 0x7F: Ctrl+Backspace
    if (InspectorFieldIsTextual(f)) {
        return ch != L'"' && ch != L'\\' &&
               ch != L'\n' && ch != L'\r' && ch != L'\t';
    }
    return (ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L'-';
}

// read the Windows clipboard as CF_UNICODETEXT. Returns true on success with `out`
// populated; false on empty/non-text clipboard or system failure. Standard Win32 idiom:
// OpenClipboard / GetClipboardData / GlobalLock / copy out / GlobalUnlock / CloseClipboard.
// Sized to the clipboard string's actual length (GlobalSize gives byte count; we scan for
// NUL so embedded NULs don't truncate but oversize allocations don't either).
static bool InspectorClipboardGet(HWND hwnd, std::wstring& out)
{
    out.clear();
    if (!OpenClipboard(hwnd)) return false;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) { CloseClipboard(); return false; }
    const wchar_t* p = (const wchar_t*)GlobalLock(h);
    if (!p) { CloseClipboard(); return false; }
    // GlobalSize returns the byte allocation, which can be larger than
    // the string. Scan for NUL with an upper bound to avoid running off
    // a malformed allocation.
    const SIZE_T cap = GlobalSize(h) / sizeof(wchar_t);
    SIZE_T n = 0;
    while (n < cap && p[n] != 0) ++n;
    out.assign(p, p + n);
    GlobalUnlock(h);
    CloseClipboard();
    return true;
}

// write a wide string to the Windows clipboard as CF_UNICODETEXT. Standard idiom with the
// MOVEABLE allocation pattern Win32 expects. No return value — failure is silent (clipboard
// ops can fail under foreground-window contention; the keystroke gesture has no meaningful
// recovery path). Allocates n+1 wchar_t for the trailing NUL.
static void InspectorClipboardSet(HWND hwnd, const std::wstring& s)
{
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    const SIZE_T bytes = (s.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        wchar_t* dst = (wchar_t*)GlobalLock(hMem);
        if (dst) {
            wmemcpy(dst, s.c_str(), s.size());
            dst[s.size()] = 0;
            GlobalUnlock(hMem);
            // After SetClipboardData succeeds, ownership of hMem
            // transfers to the system — do NOT GlobalFree.
            if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
}

// Strict numeric parser. Accepts decimal floats; rejects empty buffers, non-numeric
// content, trailing garbage. Negative is allowed at the parse level so the user can type a
// partial "-" before completing a positive number; the commit path applies the non-negative
// bound (positions / sizes can't be negative under the layout schema).
static bool InspectorParseNumber(const std::wstring& s, float& out)
{
    if (s.empty()) return false;
    wchar_t* end = nullptr;
    out = wcstof(s.c_str(), &end);
    if (end == s.c_str()) return false;
    while (*end == L' ' || *end == L'\t') ++end;
    if (*end != 0) return false;
    return true;
}

// Find the ZoneConfig matching `zoneId` (by id, falling back to role) in
// the given profile. Same lookup used by render+commit paths elsewhere.
static ZoneConfig* InspectorFindZoneConfigMut(DisplayProfile& pp,
                                              const std::wstring& zoneId)
{
    if (zoneId.empty()) return nullptr;
    for (auto& z : pp.zones) {
        const std::wstring& key = z.id.empty() ? z.role : z.id;
        if (key == zoneId) return &z;
    }
    return nullptr;
}

// Resolve the LayoutDebugRect that matches the in-flight edit. Returns -1
// when no leaf rect with the captured zoneId exists in the profile's
// rebuilt debugRects (e.g., the zone was removed by an earlier mutation).
static int InspectorResolveRectIdx(const DisplayProfile& pp,
                                    const std::wstring& zoneId)
{
    if (zoneId.empty()) return -1;
    for (int i = 0; i < (int)pp.debugRects.size(); ++i) {
        const auto& d = pp.debugRects[(size_t)i];
        if (!d.isContainer && d.zoneId == zoneId) return i;
    }
    return -1;
}

// Commit the focused field's buffer. Parse → validate → mutate via the memento command
// primitives → ApplyFullLayoutPipeline → undo-stack push. Returns true on a clean commit
// (caller invalidates); false on any failure (caller is responsible for canceling — the
// helper does NOT cancel on its own, so the caller can choose between "let the user
// continue editing" vs "drop the focus."). On true return, focus is cleared and the
// post-state is now in g_cfg.profiles[idx].
//
// Mutation routes (mirrors Editor_CommitDrag's resize parity):
//   • Manual-coord profile → ZoneConfig.x/y/width/height (0..1 normalized)
//   • Row parent + width   → LayoutChild.size  (main axis, pushes siblings)
//   • Row parent + height  → LayoutChild.height (cross axis)
//   • Column parent + height → LayoutChild.size  (main axis)
//   • Column parent + width  → LayoutChild.width (cross axis)
//   • Grid parent → LayoutChild.width / .height (5b will add the shrink-only constraint
//     check; 5a-5 doesn't enforce it yet — V2 in the verification gate will surface any
//     divergence from drag parity).
// 5b-2: per-profile effective-key collision check. The new role/id combination (newRole,
// newId) must not produce an effective key (id if non-empty, else role) that collides with
// another zone's effective key in the SAME profile. IDs are unique per profile (NOT per
// config) — a "main" role in Profile 1 and a "main" role in Profile 2 are unrelated.
// Returns true iff a collision would occur.
static bool InspectorWouldCollide(const DisplayProfile& pp,
                                  const ZoneConfig& self,
                                  const std::wstring& newRole,
                                  const std::wstring& newId)
{
    const std::wstring& newKey = newId.empty() ? newRole : newId;
    if (newKey.empty()) return false;
    for (const auto& z : pp.zones) {
        if (&z == &self) continue;
        const std::wstring& otherKey = z.id.empty() ? z.role : z.id;
        if (otherKey == newKey) return true;
    }
    return false;
}

// 5b-3: dropdown commit. Called asynchronously from Editor_ShowPopup's
// onChoice callback after the user selects an item. (profileIdx, zoneId,
// field) are captured at popup-open time so a recompile / profile-switch
// between open and select doesn't strand the mutation against a stale
// identity. cmd is the PopupItem.cmd of the chosen entry (1-indexed per
// the items vector built in InspectorOpenDropdownPopup).
static void InspectorCommitDropdown(HWND hwnd,
                                    InspectorFieldId field,
                                    int profileIdx,
                                    const std::wstring& zoneId,
                                    int cmd)
{
    if (cmd <= 0) return;  // dismissed without selection
    if (profileIdx < 0 ||
        profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, zoneId);
    if (!zc) return;

    Editor_Undo_Begin(profileIdx);
    bool mutated      = false;
    bool createdOverride = false;
    if (field == InspectorFieldId::AlignmentDropdown) {
        TextAlign newAlign = TextAlign::Left;
        if (cmd == 2) newAlign = TextAlign::Center;
        else if (cmd == 3) newAlign = TextAlign::Right;
        if (zc->hAlign != newAlign) {
            zc->hAlign = newAlign;
            mutated = true;
        }
    } else if (field == InspectorFieldId::RenderModeDropdown) {
        RenderMode newMode = (cmd == 2) ? RenderMode::Seamless
                                         : RenderMode::Bounded;
        if (zc->renderMode != newMode) {
            zc->renderMode = newMode;
            mutated = true;
        }
    } else if (field == InspectorFieldId::FontWeight) {
        // weight commit. cmd encoding matches the popup builder above. cmd==1 → inherit
        // (sentinel 0). 2..6 map to DWRITE_FONT_WEIGHT_{LIGHT,REGULAR,MEDIUM,BOLD,BLACK}.
        DWRITE_FONT_WEIGHT newW = (DWRITE_FONT_WEIGHT)0;
        switch (cmd) {
            case 1: newW = (DWRITE_FONT_WEIGHT)0;            break;  // inherit
            case 2: newW = DWRITE_FONT_WEIGHT_LIGHT;         break;
            case 3: newW = DWRITE_FONT_WEIGHT_REGULAR;       break;
            case 4: newW = DWRITE_FONT_WEIGHT_MEDIUM;        break;
            case 5: newW = DWRITE_FONT_WEIGHT_BOLD;          break;
            case 6: newW = DWRITE_FONT_WEIGHT_BLACK;         break;
            default: /* Esc / click-outside → cmd 0 caught upstream */ break;
        }
        if (zc->fontWeight != newW) {
            zc->fontWeight = newW;
            mutated = true;
        }
    } else if (field == InspectorFieldId::FontItalic) {
        // Tri-state italic. cmd==1 → inherit (0), cmd==2 → Regular (1),
        // cmd==3 → Italic (2). Mirrors the popup builder's encoding.
        int newI = 0;
        switch (cmd) {
            case 1: newI = 0; break;
            case 2: newI = 1; break;
            case 3: newI = 2; break;
            default: break;
        }
        if (zc->fontItalic != newI) {
            zc->fontItalic = newI;
            mutated = true;
        }
    } else if (field == InspectorFieldId::FontSize) {
        // combo control's preset commit. cmd==1 → inherit (sentinel 0.0f). cmd 2..10 →
        // 10/12/14/16/18/24/32/48/64. Mirrors the popup builder's preset table; if the
        // table changes one place, change both. Same float comparison as the no-op path (a
        // re-pick of the current preset matches mutated==false → no undo entry).
        float newSize = 0.0f;
        switch (cmd) {
            case 1:  newSize = 0.0f;  break;  // inherit
            case 2:  newSize = 10.0f; break;
            case 3:  newSize = 12.0f; break;
            case 4:  newSize = 14.0f; break;
            case 5:  newSize = 16.0f; break;
            case 6:  newSize = 18.0f; break;
            case 7:  newSize = 24.0f; break;
            case 8:  newSize = 32.0f; break;
            case 9:  newSize = 48.0f; break;
            case 10: newSize = 64.0f; break;
            default: break;
        }
        if (zc->fontSize != newSize) {
            zc->fontSize = newSize;
            mutated = true;
        }
    } else if (field == InspectorFieldId::ShadowSide) {
        // F33-3: cmd=1 → Right, cmd=2 → Left. Create-on-edit: if the shadow override is
        // absent for this zone, allocate p.effects (if needed) and insert a default
        // RegionShadow keyed by zone id/role. Mutation triggers dirty via
        // ProfilesSectionsAllEqual's (ea == nullptr) != (eb == nullptr) check
        // (config_parse.cpp).
        const ShadowSide newSide = (cmd == 2) ? ShadowSide::Left
                                              : ShadowSide::Right;
        const std::wstring key = InspectorEffectKeyFor(*zc);
        if (key.empty()) {
            Editor_Undo_Abort();
            InspectorTraceCommit(field, L"dropdown",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            return;
        }
        EffectsConfig* fx = InspectorEnsureEffects(pp);
        auto it = fx->regionShadows.find(key);
        if (it == fx->regionShadows.end()) {
            // Create-on-edit. RegionShadow{} defaults: enabled=true,
            // side=Right, width=14, alpha=0.95 — explicitConfig flipped
            // true to mark "user authored this."
            RegionShadow rs;
            rs.explicitConfig = true;
            rs.side           = newSide;
            fx->regionShadows[key] = rs;
            createdOverride = true;
            mutated         = true;
        } else {
            if (it->second.side != newSide) {
                it->second.side           = newSide;
                it->second.explicitConfig = true;
                mutated = true;
            }
        }
    }

    if (!mutated) {
        // Q3 no-op-as-success: report committed=true / mutated=false / noop=true so the
        // harness can distinguish "user repicked the current selection" from "commit
        // rejected." No focus to retain (Dropdown has no focus state — popup IS the focus
        // surface), so no behavior change beyond the trace signal.
        Editor_Undo_Abort();
        InspectorTraceCommitExplicit(field, L"dropdown", profileIdx,
                                     /*committed*/true, /*mutated*/false,
                                     /*noop*/true);
        return;
    }
    if (createdOverride) {
        InspectorTraceOverrideCreated(field, profileIdx, zoneId, L"shadow");
    }
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommitExplicit(field, L"dropdown", profileIdx,
                                 /*committed*/true, /*mutated*/true,
                                 /*noop*/false);
}

// 5b-3: build popup items for a dropdown field + open the popup. The
// onChoice callback captures identity by value so the mutation routes to
// the right zone regardless of subsequent state changes.
static void InspectorOpenDropdownPopup(HWND hwnd,
                                       const InspectorFieldHit& fh)
{
    std::vector<PopupItem> items;

    if (fh.field == InspectorFieldId::AlignmentDropdown) {
        const wchar_t* curStr = fh.currentValue.c_str();
        items.push_back({PopupItemKind::Action, L"left",   1,
                         wcscmp(curStr, L"left")   == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"center", 2,
                         wcscmp(curStr, L"center") == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"right",  3,
                         wcscmp(curStr, L"right")  == 0, false, false, {}});
    } else if (fh.field == InspectorFieldId::RenderModeDropdown) {
        const wchar_t* curStr = fh.currentValue.c_str();
        items.push_back({PopupItemKind::Action, L"bounded",  1,
                         wcscmp(curStr, L"bounded")  == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"seamless", 2,
                         wcscmp(curStr, L"seamless") == 0, false, false, {}});
    } else if (fh.field == InspectorFieldId::ShadowSide) {
        // F33-3: LEFT/RIGHT only (per F30 — top/bottom shadow rendering deferred). cmd
        // encoding matches the InspectorCommitDropdown ShadowSide branch (1=Right, 2=Left).
        const wchar_t* curStr = fh.currentValue.c_str();
        items.push_back({PopupItemKind::Action, L"right", 1,
                         wcscmp(curStr, L"right") == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"left",  2,
                         wcscmp(curStr, L"left")  == 0, false, false, {}});
    } else if (fh.field == InspectorFieldId::FontWeight) {
        // six-item weight preset (Thin / SemiBold / ExtraBold deliberately skipped from the
        // picker; less common in signage). cmd encoding matches the commit branch:
        //   1=(inherit), 2=Light, 3=Regular, 4=Medium, 5=Bold, 6=Black.
        // currentValue is the display-label string ("Light", "Bold", etc. or "(inherit)")
        // published by the render path — compare against it for the checked-state marker.
        const wchar_t* cur = fh.currentValue.c_str();
        items.push_back({PopupItemKind::Action, L"(inherit)", 1,
                         wcscmp(cur, L"(inherit)") == 0, false, false, {}});
        items.push_back({PopupItemKind::Separator, L"", 0, false, false, false, {}});
        items.push_back({PopupItemKind::Action, L"Light",     2,
                         wcscmp(cur, L"Light")     == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"Regular",   3,
                         wcscmp(cur, L"Regular")   == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"Medium",    4,
                         wcscmp(cur, L"Medium")    == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"Bold",      5,
                         wcscmp(cur, L"Bold")      == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"Black",     6,
                         wcscmp(cur, L"Black")     == 0, false, false, {}});
    } else if (fh.field == InspectorFieldId::FontItalic) {
        // Tri-state italic. cmd encoding for the commit branch:
        //   1=(inherit), 2=Regular, 3=Italic.
        const wchar_t* cur = fh.currentValue.c_str();
        items.push_back({PopupItemKind::Action, L"(inherit)", 1,
                         wcscmp(cur, L"(inherit)") == 0, false, false, {}});
        items.push_back({PopupItemKind::Separator, L"", 0, false, false, false, {}});
        items.push_back({PopupItemKind::Action, L"Regular",   2,
                         wcscmp(cur, L"Regular") == 0, false, false, {}});
        items.push_back({PopupItemKind::Action, L"Italic",    3,
                         wcscmp(cur, L"Italic")  == 0, false, false, {}});
    } else if (fh.field == InspectorFieldId::FontSize) {
        // combo control's preset dropdown. cmd encoding (1=inherit, 2..10=presets) matches
        // the commit branch below. fh.currentValue arrives as the raw numeric string (e.g.
        // "18", or empty when inherited) — published by the render path alongside the
        // chevron hit-rect. Checked-state marker fires when the stored fontSize equals the
        // preset; arbitrary typed values (e.g. 23) leave nothing in the dropdown checked
        // (the typed value persists in the lozenge regardless).
        const wchar_t* cur = fh.currentValue.c_str();
        const bool curInherit = (cur[0] == 0);
        items.push_back({PopupItemKind::Action, L"(inherit)", 1,
                         curInherit, false, false, {}});
        items.push_back({PopupItemKind::Separator, L"", 0, false, false, false, {}});
        struct SizePreset { const wchar_t* label; int cmd; };
        static const SizePreset kSizePresets[] = {
            {L"10", 2}, {L"12", 3}, {L"14", 4}, {L"16", 5}, {L"18", 6},
            {L"24", 7}, {L"32", 8}, {L"48", 9}, {L"64", 10},
        };
        for (const auto& p : kSizePresets) {
            items.push_back({PopupItemKind::Action, p.label, p.cmd,
                             !curInherit && wcscmp(cur, p.label) == 0,
                             false, false, {}});
        }
    }

    // Capture identity for the async callback.
    const InspectorFieldId capturedField   = fh.field;
    const int              capturedProfile = fh.profileIdx;
    const std::wstring     capturedZoneId  = fh.zoneId;

    Editor_ShowPopup(hwnd, fh.rect, PopupAnchor::BelowRect,
                     std::move(items),
                     [hwnd, capturedField, capturedProfile,
                      capturedZoneId](int cmd) {
                         InspectorCommitDropdown(hwnd, capturedField,
                                                 capturedProfile,
                                                 capturedZoneId, cmd);
                     });
}

// Font — system-installed family enumeration.
//
// One pull, snapshot for the session. The IDWriteFontCollection that g_sysColl pins was
// fetched at InitD2D (GetSystemFontCollection with checkForUpdates=FALSE); refreshing
// mid-session is out of scope for this slice. EnumerateSystemFamilies pulls the en-us
// display name of every family in the collection, sorts case-insensitively, and dedups.
// CachedSystemFamilies returns a const-ref to the lazy session cache — first call (after
// g_sysColl is ready) populates; subsequent calls are O(1). Picker opens read this
// directly; if g_sysColl was null at boot the list is empty and the picker degrades to
// "(inherit)" only.
static std::vector<std::wstring> EnumerateSystemFamilies() {
    std::vector<std::wstring> out;
    if (!g_sysColl) return out;
    const UINT32 count = g_sysColl->GetFontFamilyCount();
    out.reserve(count);
    UINT32 skipped = 0;   // families that yielded no usable name (logged below)
    for (UINT32 i = 0; i < count; ++i) {
        IDWriteFontFamily* fam = nullptr;
        if (FAILED(g_sysColl->GetFontFamily(i, &fam)) || !fam) {
            ++skipped; continue;
        }
        bool collected = false;
        IDWriteLocalizedStrings* names = nullptr;
        if (SUCCEEDED(fam->GetFamilyNames(&names)) && names) {
            UINT32 idx = 0; BOOL exists = FALSE;
            if (FAILED(names->FindLocaleName(L"en-us", &idx, &exists)) || !exists) {
                idx = 0;   // fall back to the first localized variant
            }
            UINT32 len = 0;
            if (SUCCEEDED(names->GetStringLength(idx, &len)) && len > 0) {
                std::wstring name(len, L'\0');
                if (SUCCEEDED(names->GetString(idx, name.data(), len + 1))) {
                    out.push_back(std::move(name));
                    collected = true;
                }
            }
            names->Release();
        }
        if (!collected) ++skipped;
        fam->Release();
    }
    std::sort(out.begin(), out.end(),
              [](const std::wstring& a, const std::wstring& b) {
                  return _wcsicmp(a.c_str(), b.c_str()) < 0;
              });
    const size_t beforeDedup = out.size();
    out.erase(std::unique(out.begin(), out.end()), out.end());
    const size_t deduped = beforeDedup - out.size();
    // No-truncation diagnostic. After the kPopupMaxItems=32 cap was found
    // to be silently dropping picker items past "C" alphabetically, this
    // line surfaces the full collected/skipped/deduped breakdown so any
    // future drop (whether in enumeration or downstream popup capacity)
    // shows up in the trace without needing a debugger. Fires once per
    // session because CachedSystemFamilies caches the first call's result.
    wchar_t diag[200];
    swprintf_s(diag,
        L"[glazeline] font_family: enumerated %u of %u system families "
        L"(skipped=%u, deduped=%zu)\n",
        (unsigned)out.size(), (unsigned)count, (unsigned)skipped, deduped);
    OutputDebugStringW(diag);
    return out;
}
static const std::vector<std::wstring>& CachedSystemFamilies() {
    static std::vector<std::wstring> cached;
    static bool initialized = false;
    if (!initialized && g_sysColl) {
        cached = EnumerateSystemFamilies();
        initialized = true;
    }
    return cached;
}

// Font — picker commit. Mutates ZoneConfig::fontFamily on the matched zone (identity
// captured at popup-open time). Empty newValue = picker's "(inherit)" reset. Same
// Editor_Undo_Begin/Commit lifecycle as the SyncGroup picker — single one-line mutation,
// draft + undoable.
static void InspectorCommitFontFamilyPick(HWND hwnd,
                                          int profileIdx,
                                          const std::wstring& zoneId,
                                          const std::wstring& newValue)
{
    if (profileIdx < 0 ||
        profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, zoneId);
    if (!zc) return;
    if (zc->fontFamily == newValue) return;   // no-op pick (re-select same family)

    Editor_Undo_Begin(profileIdx);
    zc->fontFamily = newValue;
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Font Family — picker open. The picker handles "(inherit)" + separator + family list
// internally; callers pass just the family names. The onPick callback receives the chosen
// family directly (empty string = inherit), bypassing the cmd-encoding the popup needed.
static void InspectorOpenFontFamilyPicker(HWND hwnd,
                                          const InspectorFieldHit& fh)
{
    if (fh.profileIdx < 0 ||
        fh.profileIdx >= (int)g_cfg.profiles.size()) return;

    // Snapshot the families list for the picker. The cached list is stable
    // for the session, but copying removes lifetime coupling — the picker
    // takes ownership of its working copy.
    std::vector<std::wstring> familiesSnapshot = CachedSystemFamilies();

    const int          capturedProfile = fh.profileIdx;
    const std::wstring capturedZoneId  = fh.zoneId;

    Editor_ShowFontPicker(hwnd, fh.rect,
                          std::move(familiesSnapshot),
                          fh.currentValue,
                          [hwnd, capturedProfile, capturedZoneId]
                          (std::wstring picked) {
                              InspectorCommitFontFamilyPick(hwnd,
                                  capturedProfile, capturedZoneId, picked);
                          });
}

// 5b-5: sync_group picker — enumerate existing groups in the active
// profile (sorted, distinct, non-empty), present as a popup with three
// reserved options at the top: "(independent)" to clear, separator, then
// the existing groups, then a separator + "(new...)" entry that opens
// the Text editor for a fresh group name. Picker NEVER cascades — picking
// an existing group is a single one-line mutation; picking "(new...)"
// transitions to Text-edit mode.
//
// cmd encoding (matches PopupItem cmds built below):
//    1            → clear (syncGroup = "")
//    2..1+N       → select existing group [cmd-2] from the sorted list
//    2+N          → enter Text edit (focus SyncGroup field)
static void InspectorCommitSyncGroupPick(HWND hwnd,
                                         int profileIdx,
                                         const std::wstring& zoneId,
                                         const std::wstring& newValue)
{
    if (profileIdx < 0 ||
        profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, zoneId);
    if (!zc) return;
    if (zc->syncGroup == newValue) return;  // no-op pick

    Editor_Undo_Begin(profileIdx);
    zc->syncGroup = newValue;
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
}

static void InspectorOpenSyncGroupPicker(HWND hwnd,
                                          const InspectorFieldHit& fh)
{
    if (fh.profileIdx < 0 ||
        fh.profileIdx >= (int)g_cfg.profiles.size()) return;
    const DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];

    // Enumerate distinct non-empty sync_group keys in the active profile.
    // Sorted alphabetically for stable presentation.
    std::vector<std::wstring> groups;
    for (const auto& z : pp.zones) {
        if (z.syncGroup.empty()) continue;
        bool seen = false;
        for (const auto& g : groups) if (g == z.syncGroup) { seen = true; break; }
        if (!seen) groups.push_back(z.syncGroup);
    }
    std::sort(groups.begin(), groups.end());

    std::vector<PopupItem> items;
    items.push_back({PopupItemKind::Action, L"(independent)", 1,
                     fh.currentValue.empty(), false, false, {}});
    if (!groups.empty()) {
        items.push_back({PopupItemKind::Separator, L"", 0, false, false,
                         false, {}});
        for (int i = 0; i < (int)groups.size(); ++i) {
            items.push_back({PopupItemKind::Action, groups[(size_t)i],
                             2 + i,
                             groups[(size_t)i] == fh.currentValue,
                             false, false, {}});
        }
    }
    items.push_back({PopupItemKind::Separator, L"", 0, false, false,
                     false, {}});
    const int newCmd = 2 + (int)groups.size();
    items.push_back({PopupItemKind::Action, L"(new...)", newCmd,
                     false, false, false, {}});

    const int          capturedProfile = fh.profileIdx;
    const std::wstring capturedZoneId  = fh.zoneId;
    // Snapshot the groups vector for the callback so it survives the
    // popup's async dismiss.
    const std::vector<std::wstring> groupsSnapshot = groups;

    Editor_ShowPopup(hwnd, fh.rect, PopupAnchor::BelowRect,
                     std::move(items),
                     [hwnd, capturedProfile, capturedZoneId, groupsSnapshot,
                      newCmd](int cmd) {
                         if (cmd <= 0) return;
                         if (cmd == 1) {
                             InspectorCommitSyncGroupPick(hwnd,
                                 capturedProfile, capturedZoneId, L"");
                             return;
                         }
                         if (cmd == newCmd) {
                             // "(new...)": transition to Text edit on the
                             // SyncGroup field. User types the new name +
                             // Enter to commit through the Text-field path.
                             InspectorEnterFieldEdit(
                                 InspectorFieldId::SyncGroup, L"",
                                 capturedProfile, capturedZoneId);
                             InvalidateRect(hwnd, nullptr, FALSE);
                             return;
                         }
                         const int idx = cmd - 2;
                         if (idx >= 0 && idx < (int)groupsSnapshot.size()) {
                             InspectorCommitSyncGroupPick(hwnd,
                                 capturedProfile, capturedZoneId,
                                 groupsSnapshot[(size_t)idx]);
                         }
                     });
}

// 5b-4: MultiSelect toggle commit. Atomic single-commit semantics:
// toggling an `edges` bit OFF that also has its `fade_edges` peer set
// clears BOTH in the same Editor_Undo_Begin/Commit pair, so ONE undo
// step reverts the cascade. The cascade is ONE-WAY (remove-only) — toggling
// an `edges` bit back ON does NOT restore a previously-cascade-cleared
// fade_edges entry. Re-adding fade is an explicit second gesture.
//
// fade_edges toggles never cascade. The subset constraint
// (fade_edges ⊆ edges) is enforced visually via disabled checkboxes when
// the parent edges bit is off — the hit rect is not published for
// disabled cells, so the click can't even reach this helper for an
// invalid pairing.
static void InspectorToggleMultiSelectBit(HWND hwnd,
                                           const InspectorFieldHit& fh)
{
    if (fh.profileIdx < 0 ||
        fh.profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, fh.zoneId);
    if (!zc) return;

    Editor_Undo_Begin(fh.profileIdx);
    bool mutated = false;

    auto toggle = [&](bool& flag) { flag = !flag; mutated = true; };

    switch (fh.field) {
        case InspectorFieldId::EdgesLeft:
            toggle(zc->edges.left);
            // Cascade-clear: turning OFF this edge auto-clears its fade
            // peer (one-way; re-adding doesn't restore).
            if (!zc->edges.left && zc->edges.fadeLeft) {
                zc->edges.fadeLeft = false;
            }
            break;
        case InspectorFieldId::EdgesRight:
            toggle(zc->edges.right);
            if (!zc->edges.right && zc->edges.fadeRight) {
                zc->edges.fadeRight = false;
            }
            break;
        case InspectorFieldId::EdgesTop:
            toggle(zc->edges.top);
            // No fadeTop in the schema — nothing to cascade.
            break;
        case InspectorFieldId::EdgesBottom:
            toggle(zc->edges.bottom);
            // No fadeBottom in the schema.
            break;
        case InspectorFieldId::FadeEdgesLeft:
            toggle(zc->edges.fadeLeft);
            break;
        case InspectorFieldId::FadeEdgesRight:
            toggle(zc->edges.fadeRight);
            break;
        default:
            break;
    }

    if (!mutated) {
        Editor_Undo_Abort();
        return;
    }
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(fh.profileIdx, fh.zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// F33-4: toggle one of three Effects.enabled flags (BackgroundEnabled / OverlayEnabled /
// ShadowEnabled). Create-on-edit: if the corresponding region override is absent for this
// zone, allocate p.effects (if needed) and insert a default RegionBackground/Overlay/Shadow
// entry, then flip enabled. Single-commit semantics; trace emits the Q3 contract
// (committed=true mutated=true) on the mutate path and (committed=true mutated=false
// noop=true) on the defensive no-op path (no user-reachable no-op exists today; emitted for
// shape uniformity).
static void InspectorToggleEffectsEnabled(HWND hwnd,
                                           const InspectorFieldHit& fh)
{
    if (fh.profileIdx < 0 ||
        fh.profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, fh.zoneId);
    if (!zc) return;

    const std::wstring key = InspectorEffectKeyFor(*zc);
    if (key.empty()) {
        InspectorTraceCommitExplicit(fh.field, L"effects-toggle", fh.profileIdx,
                                     /*committed*/false, /*mutated*/false,
                                     /*noop*/false);
        return;
    }

    Editor_Undo_Begin(fh.profileIdx);
    bool mutated         = false;
    bool createdOverride = false;
    const wchar_t* kind  = L"?";

    switch (fh.field) {
        case InspectorFieldId::BackgroundEnabled: {
            kind = L"background";
            EffectsConfig* fx = InspectorEnsureEffects(pp);
            auto it = fx->regionBackgrounds.find(key);
            if (it == fx->regionBackgrounds.end()) {
                RegionBackground rb;
                rb.explicitConfig = true;
                rb.enabled        = false;  // toggle from implicit-true → explicit-false
                fx->regionBackgrounds[key] = rb;
                createdOverride = true;
            } else {
                it->second.enabled        = !it->second.enabled;
                it->second.explicitConfig = true;
            }
            mutated = true;
            break;
        }
        case InspectorFieldId::OverlayEnabled: {
            kind = L"overlay";
            EffectsConfig* fx = InspectorEnsureEffects(pp);
            auto it = fx->regionOverlays.find(key);
            if (it == fx->regionOverlays.end()) {
                RegionOverlay ro;
                ro.explicitConfig = true;
                ro.enabled        = false;
                fx->regionOverlays[key] = ro;
                createdOverride = true;
            } else {
                it->second.enabled        = !it->second.enabled;
                it->second.explicitConfig = true;
            }
            mutated = true;
            break;
        }
        case InspectorFieldId::ShadowEnabled: {
            kind = L"shadow";
            EffectsConfig* fx = InspectorEnsureEffects(pp);
            auto it = fx->regionShadows.find(key);
            if (it == fx->regionShadows.end()) {
                RegionShadow rs;
                rs.explicitConfig = true;
                rs.enabled        = false;
                fx->regionShadows[key] = rs;
                createdOverride = true;
            } else {
                it->second.enabled        = !it->second.enabled;
                it->second.explicitConfig = true;
            }
            mutated = true;
            break;
        }
        default:
            break;
    }

    if (!mutated) {
        Editor_Undo_Abort();
        InspectorTraceCommitExplicit(fh.field, L"effects-toggle", fh.profileIdx,
                                     /*committed*/true, /*mutated*/false,
                                     /*noop*/true);
        return;
    }
    if (createdOverride) {
        InspectorTraceOverrideCreated(fh.field, fh.profileIdx, fh.zoneId, kind);
    }
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(fh.profileIdx, fh.zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommitExplicit(fh.field, L"effects-toggle", fh.profileIdx,
                                 /*committed*/true, /*mutated*/true,
                                 /*noop*/false);
}

// ─── Gradient editor (Part 1) — discrete-click commit helpers ─────

// Read-only lookup of a region's gradient ColorSpec (no allocation, no
// explicitConfig mutation). Used by the pure-select path so that merely
// selecting a stop never turns a non-override region into a serialized
// override. Returns nullptr when the region isn't configured.
static const ColorSpec* InspectorFindRegionGradient(
    const DisplayProfile& pp,
    const std::wstring& key,
    InspectorEffectsRegion region)
{
    if (!pp.effects) return nullptr;
    if (region == InspectorEffectsRegion::Background) {
        auto it = pp.effects->regionBackgrounds.find(key);
        return it == pp.effects->regionBackgrounds.end()
                   ? nullptr : &it->second.gradient;
    }
    if (region == InspectorEffectsRegion::Overlay) {
        auto it = pp.effects->regionOverlays.find(key);
        return it == pp.effects->regionOverlays.end()
                   ? nullptr : &it->second.gradient;
    }
    return nullptr;
}

// Resolve (creating on first edit) the mutable gradient ColorSpec for a
// region. Marks the override explicit so EmitColorSpecValue serializes it on
// save. Returns nullptr only on internal inconsistency. In practice the
// region always exists here — gradient hits are published only for already-
// configured gradient regions — but the create-on-edit path mirrors the
// effects-toggle semantic and is harmless.
static ColorSpec* InspectorEnsureRegionGradient(DisplayProfile& pp,
                                                const std::wstring& key,
                                                InspectorEffectsRegion region,
                                                bool* outCreated)
{
    EffectsConfig* fx = InspectorEnsureEffects(pp);
    if (!fx) return nullptr;
    if (region == InspectorEffectsRegion::Background) {
        auto it = fx->regionBackgrounds.find(key);
        if (it == fx->regionBackgrounds.end()) {
            RegionBackground rb; rb.explicitConfig = true;
            it = fx->regionBackgrounds.emplace(key, rb).first;
            if (outCreated) *outCreated = true;
        }
        it->second.explicitConfig = true;
        return &it->second.gradient;
    }
    if (region == InspectorEffectsRegion::Overlay) {
        auto it = fx->regionOverlays.find(key);
        if (it == fx->regionOverlays.end()) {
            RegionOverlay ro; ro.explicitConfig = true;
            it = fx->regionOverlays.emplace(key, ro).first;
            if (outCreated) *outCreated = true;
        }
        it->second.explicitConfig = true;
        return &it->second.gradient;
    }
    return nullptr;
}

// primitives hoisted to editor_inspector_pickers.cpp (the picker uses them too now that
// gradient mode lives there). Call shape is identical (free function on ColorSpec&); names
// drop the Inspector prefix. Inspector callsites updated below to call Gradient_InsertStop
// / Gradient_SortStops via the editor_inspector_pickers.h declarations.

// Discrete-click dispatch for the gradient editor. fh.field selects the action,
// fh.gradRegion picks background vs overlay, fh.gradAux carries the stop index (per-stop
// controls) or preset angle (GradAnglePreset).
//
// Mutating actions (preset / add / delete / color) run the effects-override + per-profile
// undo path exactly like F33-3/F33-4: EnsureEffects → mark explicit → mutate →
// ApplyFullLayoutPipeline → Editor_Undo_Commit. Drafty until Ctrl+S, undoable via Ctrl+Z.
// GradStopSelect is pure editor UI state (no mutation, no undo). GradStopColor opens the
// async color picker and commits on its choice callback.
static void InspectorHandleGradientClick(HWND hwnd,
                                         const InspectorFieldHit& fh)
{
    if (fh.profileIdx < 0 ||
        fh.profileIdx >= (int)g_cfg.profiles.size()) return;
    if (fh.gradRegion == InspectorEffectsRegion::None) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, fh.zoneId);
    if (!zc) return;
    const std::wstring key = InspectorEffectKeyFor(*zc);
    if (key.empty()) return;

    const InspectorEffectsRegion region = fh.gradRegion;

    // ── GradStopSelect / GradStopColor — both select the clicked stop ──
    // Selection is read-only against the existing gradient (no allocation,
    // no explicitConfig flip): resolve the clicked index → stable stopId.
    if (fh.field == InspectorFieldId::GradStopSelect ||
        fh.field == InspectorFieldId::GradStopColor)
    {
        const ColorSpec* cs = InspectorFindRegionGradient(pp, key, region);
        if (!cs || fh.gradAux < 0 ||
            fh.gradAux >= (int)cs->gradStops.size()) return;

        if (fh.gradAux < (int)cs->stopIds.size()) {
            s_gradSel.active     = true;
            s_gradSel.profileIdx = fh.profileIdx;
            s_gradSel.zoneId     = fh.zoneId;
            s_gradSel.region     = region;
            s_gradSel.stopId     = cs->stopIds[(size_t)fh.gradAux];
        }

        if (fh.field == InspectorFieldId::GradStopSelect) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }

        // GradStopColor — open the async picker anchored at the swatch. The
        // callback mutates the stop's RGB (alpha stays on the opacity
        // column per the α-split design) and commits through undo.
        const int stopId = (fh.gradAux < (int)cs->stopIds.size())
                            ? cs->stopIds[(size_t)fh.gradAux] : -1;
        // Show signature now takes ColorSpec + initially Inherit. Wrap the stop's solid
        // color in a degenerate solid ColorSpec; initiallyInherit=false (stops have no
        // inherit).
        ColorSpec initialSpec;
        initialSpec.isGradient = false;
        initialSpec.solid = cs->gradStops[(size_t)fh.gradAux].color;
        const int profileIdx = fh.profileIdx;
        const std::wstring zoneId = fh.zoneId;
        Editor_ColorPicker_Show(
            hwnd, fh.rect, initialSpec, /*initiallyInherit=*/false,
            // U3c-2 — signature gained `bool wantsInherit`. Gradient stops have no inherit
            // concept (each stop authors a concrete color; "inherit" would require a
            // parent-zone or parent-profile color tree that gradient editors don't model).
            // Ignore the flag here per the documented Inspector exemption at
            // editor_inspector_pickers.h:Editor_Color Picker_Show.
            //
            // — `chosen` is a ColorSpec; gradient-on-gradient is invalid for stops, so we
            // consume chosen.solid only. If the picker hands back isGradient=true (would
            // only happen if user switched to Gradient mode in the picker — a UI anomaly
            // for the stop-color consumer), Editor_Undo_ Abort + return.
            [profileIdx, zoneId, region, stopId, hwnd](ColorSpec chosen, bool /*wantsInherit*/) {
                if (chosen.isGradient) return;  // stops can't carry gradients
                if (profileIdx < 0 ||
                    profileIdx >= (int)g_cfg.profiles.size()) return;
                DisplayProfile& p = g_cfg.profiles[(size_t)profileIdx];
                ZoneConfig* z = InspectorFindZoneConfigMut(p, zoneId);
                if (!z) return;
                const std::wstring k = InspectorEffectKeyFor(*z);
                if (k.empty()) return;
                Editor_Undo_Begin(profileIdx);
                bool created2 = false;
                ColorSpec* g = InspectorEnsureRegionGradient(p, k, region,
                                                             &created2);
                int idx = -1;
                if (g) for (size_t i = 0; i < g->stopIds.size(); ++i)
                    if (g->stopIds[i] == stopId) { idx = (int)i; break; }
                if (!g || idx < 0) { Editor_Undo_Abort(); return; }
                D2D1_COLOR_F& dst = g->gradStops[(size_t)idx].color;
                if (dst.r == chosen.solid.r && dst.g == chosen.solid.g &&
                    dst.b == chosen.solid.b) { Editor_Undo_Abort(); return; }
                dst.r = chosen.solid.r;
                dst.g = chosen.solid.g;
                dst.b = chosen.solid.b;
                ApplyFullLayoutPipeline();
                Editor_Undo_Commit(profileIdx, zoneId);
                InvalidateRect(hwnd, nullptr, FALSE);
            });
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }

    // ── Mutating actions ──
    Editor_Undo_Begin(fh.profileIdx);
    bool created = false;
    ColorSpec* cs = InspectorEnsureRegionGradient(pp, key, region, &created);
    if (!cs || !cs->isGradient) { Editor_Undo_Abort(); return; }

    bool mutated = false;
    switch (fh.field) {
        case InspectorFieldId::GradAnglePreset: {
            const float target = (float)fh.gradAux;
            if (cs->gradAngle != target) { cs->gradAngle = target; mutated = true; }
            break;
        }
        case InspectorFieldId::GradAddStop: {
            if (Gradient_InsertStop(*cs) >= 0) mutated = true;
            break;
        }
        case InspectorFieldId::GradDeleteStop: {
            // ≥2-stop floor: a gradient needs at least two stops to render.
            if (cs->gradStops.size() > 2 &&
                fh.gradAux >= 0 && fh.gradAux < (int)cs->gradStops.size())
            {
                const int delId = (fh.gradAux < (int)cs->stopIds.size())
                                  ? cs->stopIds[(size_t)fh.gradAux] : -1;
                cs->gradStops.erase(cs->gradStops.begin() + fh.gradAux);
                if (fh.gradAux < (int)cs->stopIds.size())
                    cs->stopIds.erase(cs->stopIds.begin() + fh.gradAux);
                if (s_gradSel.active && s_gradSel.stopId == delId)
                    s_gradSel.active = false;
                mutated = true;
            }
            break;
        }
        default: break;
    }

    if (!mutated) { Editor_Undo_Abort(); return; }
    if (created) {
        InspectorTraceOverrideCreated(
            fh.field, fh.profileIdx, fh.zoneId,
            region == InspectorEffectsRegion::Background ? L"background"
                                                         : L"overlay");
    }
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(fh.profileIdx, fh.zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Translate the gradient editor's published hit geometry into s_fieldHits. Specific
// controls (swatch, delete, typed cells) are pushed BEFORE the full-width row so the flat
// first-match dispatch resolves them ahead of row-select. Discrete clicks register as
// GradientButton; typed cells register as FocusableNumber so they flow through the
// click-to-type machinery. Every hit carries region + aux (stop index, or preset angle for
// GradAnglePreset).
static void InspectorPublishGradientHits(const GradientEditorHitLayout& L,
                                         InspectorEffectsRegion region,
                                         const std::wstring& zoneId,
                                         const ColorSpec& cs)
{
    auto pushBtn = [&](const D2D1_RECT_F& r, InspectorFieldId field, int aux) {
        InspectorFieldHit h{};
        h.rect       = r;
        h.field      = field;
        h.kind       = InspectorWidgetKind::GradientButton;
        h.profileIdx = g_activeProfileIdx;
        h.zoneId     = zoneId;
        h.gradRegion = region;
        h.gradAux    = aux;
        s_fieldHits.push_back(h);
    };
    auto pushNum = [&](const D2D1_RECT_F& r, InspectorFieldId field,
                       int aux, float seed) {
        wchar_t buf[32];
        InspectorFormatNumber(seed, buf, 32);
        InspectorFieldHit h{};
        h.rect         = r;
        h.field        = field;
        h.kind         = InspectorWidgetKind::FocusableNumber;
        h.profileIdx   = g_activeProfileIdx;
        h.zoneId       = zoneId;
        h.currentValue = buf;
        h.gradRegion   = region;
        h.gradAux      = aux;
        s_fieldHits.push_back(h);
    };
    auto pushDrag = [&](const D2D1_RECT_F& r, InspectorFieldId field,
                        InspectorWidgetKind kind, int aux) {
        InspectorFieldHit h{};
        h.rect       = r;
        h.field      = field;
        h.kind       = kind;
        h.profileIdx = g_activeProfileIdx;
        h.zoneId     = zoneId;
        h.gradRegion = region;
        h.gradAux    = aux;
        s_fieldHits.push_back(h);
    };

    // Stash the strip rect so the stop-handle drag can map cursorX → position
    // (the handle hit rect alone doesn't carry the strip bounds).
    if (region == InspectorEffectsRegion::Background) s_gradStripRect[0] = L.strip;
    else if (region == InspectorEffectsRegion::Overlay) s_gradStripRect[1] = L.strip;

    for (int i = 0; i < L.presetCount; ++i)
        pushBtn(L.presets[i].rect, InspectorFieldId::GradAnglePreset,
                L.presets[i].angle);
    if (L.hasAdd)
        pushBtn(L.addButton, InspectorFieldId::GradAddStop, -1);
    // Color swatch above the selected handle → open the color picker for that
    // stop (reuses the GradStopColor dispatch — selects + opens the picker).
    if (L.hasSelectedSwatch)
        pushBtn(L.selectedSwatch, InspectorFieldId::GradStopColor,
                L.selectedSwatchStop);
    // Rotary disc — drag to rotate. Disjoint from the angle field and presets, so order is
    // free.
    if (L.hasAngleDisc)
        pushDrag(L.angleDisc, InspectorFieldId::GradAngle,
                 InspectorWidgetKind::GradientAngleDrag, -1);
    if (L.hasAngleField)
        pushNum(L.angleField, InspectorFieldId::GradAngle, -1, cs.gradAngle);
    for (const auto& s : L.stops) {
        const bool valid = s.index >= 0 && s.index < (int)cs.gradStops.size();
        const float posPct = valid
            ? std::clamp(cs.gradStops[(size_t)s.index].position, 0.0f, 1.0f) * 100.0f
            : 0.0f;
        const float opaPct = valid
            ? std::clamp(cs.gradStops[(size_t)s.index].color.a, 0.0f, 1.0f) * 100.0f
            : 0.0f;
        // Specific sub-rects of the row first (swatch / delete / typed
        // cells), then the full-width row-select last.
        pushBtn(s.swatch, InspectorFieldId::GradStopColor,  s.index);
        pushBtn(s.minus,  InspectorFieldId::GradDeleteStop, s.index);
        pushNum(s.posCell,     InspectorFieldId::GradStopPos,     s.index, posPct);
        pushNum(s.opacityCell, InspectorFieldId::GradStopOpacity, s.index, opaPct);
        // Handle: drag to reposition; a non-escalated click falls through to stop-select.
        pushDrag(s.handle, InspectorFieldId::GradStopSelect,
                 InspectorWidgetKind::GradientStopDrag, s.index);
        pushBtn(s.row,    InspectorFieldId::GradStopSelect, s.index);
    }
}

// ─── Gradient editor (Part 1) — drag gesture handlers ─────────────

// Cursor angle about the disc center, in the renderer's CSS angle convention
// (0 = up, 90 = right, 180 = down, 270 = left). Screen Y is down, so the
// inverse of the renderer's `th = (angleDeg - 90)` is angleDeg = atan2(dy,dx)
// + 90. Returned un-normalized (the caller adds the grab offset, then
// normalizes once).
static float InspectorGradCursorAngleDeg(float cx, float cy,
                                         float px, float py)
{
    return std::atan2(py - cy, px - cx) * 180.0f / 3.14159265f + 90.0f;
}

static void InspectorGradientDragArm(HWND hwnd, const InspectorFieldHit& fh,
                                     float px, float py)
{
    if (fh.profileIdx < 0 ||
        fh.profileIdx >= (int)g_cfg.profiles.size()) return;
    if (fh.gradRegion == InspectorEffectsRegion::None) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, fh.zoneId);
    if (!zc) return;
    const std::wstring key = InspectorEffectKeyFor(*zc);
    if (key.empty()) return;
    const ColorSpec* cs = InspectorFindRegionGradient(pp, key, fh.gradRegion);
    if (!cs) return;

    s_gradDrag = {};
    s_gradDrag.active     = true;
    s_gradDrag.escalated  = false;
    s_gradDrag.profileIdx = fh.profileIdx;
    s_gradDrag.zoneId     = fh.zoneId;
    s_gradDrag.region     = fh.gradRegion;
    s_gradDrag.downX      = px;
    s_gradDrag.downY      = py;

    if (fh.kind == InspectorWidgetKind::GradientStopDrag) {
        s_gradDrag.kind = GradDragKind::StopPosition;
        if (fh.gradAux < 0 || fh.gradAux >= (int)cs->stopIds.size()) {
            s_gradDrag = {};  // stale index — bail without arming
            return;
        }
        s_gradDrag.stopId = cs->stopIds[(size_t)fh.gradAux];
        const int ri = (fh.gradRegion == InspectorEffectsRegion::Background)
                       ? 0 : 1;
        s_gradDrag.strip = s_gradStripRect[ri];
        // Grabbing a handle selects its stop immediately — so it highlights
        // on press whether the gesture turns into a click or a drag (a drag
        // escalation skips the LBUP click path, so selecting here is what
        // makes the dragged stop become the selected/highlighted one).
        s_gradSel.active     = true;
        s_gradSel.profileIdx = fh.profileIdx;
        s_gradSel.zoneId     = fh.zoneId;
        s_gradSel.region     = fh.gradRegion;
        s_gradSel.stopId     = s_gradDrag.stopId;
        InvalidateRect(hwnd, nullptr, FALSE);
    } else {  // GradientAngleDrag
        s_gradDrag.kind   = GradDragKind::Angle;
        s_gradDrag.discCX = (fh.rect.left + fh.rect.right) * 0.5f;
        s_gradDrag.discCY = (fh.rect.top  + fh.rect.bottom) * 0.5f;
        // Grab offset: the angle doesn't jump on grab — at the down point
        // newAngle == current. Subsequent movement rotates relative to it.
        const float cursorDeg = InspectorGradCursorAngleDeg(
            s_gradDrag.discCX, s_gradDrag.discCY, px, py);
        s_gradDrag.grabOffset = cs->gradAngle - cursorDeg;
    }
    SetCapture(hwnd);
}

static bool InspectorGradientDragMove(HWND hwnd, float px, float py)
{
    if (!s_gradDrag.active) return false;

    const float dx = px - s_gradDrag.downX;
    const float dy = py - s_gradDrag.downY;
    if (!s_gradDrag.escalated) {
        if (std::sqrt(dx * dx + dy * dy) < kInspectorScrubThresholdPx)
            return true;  // still a click candidate
        Editor_Undo_Begin(s_gradDrag.profileIdx);
        s_gradDrag.undoBegun = true;
        s_gradDrag.escalated = true;
    }

    if (s_gradDrag.profileIdx < 0 ||
        s_gradDrag.profileIdx >= (int)g_cfg.profiles.size()) return true;
    DisplayProfile& pp = g_cfg.profiles[(size_t)s_gradDrag.profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(pp, s_gradDrag.zoneId);
    if (!zc) return true;
    const std::wstring key = InspectorEffectKeyFor(*zc);
    if (key.empty()) return true;
    bool created = false;
    ColorSpec* cs = InspectorEnsureRegionGradient(pp, key,
                                                  s_gradDrag.region, &created);
    if (!cs || !cs->isGradient) return true;

    bool changed = false;
    if (s_gradDrag.kind == GradDragKind::StopPosition) {
        const float w = s_gradDrag.strip.right - s_gradDrag.strip.left;
        if (w > 1.0f) {
            const float pos = std::clamp(
                (px - s_gradDrag.strip.left) / w, 0.0f, 1.0f);
            int idx = -1;
            for (size_t i = 0; i < cs->stopIds.size(); ++i)
                if (cs->stopIds[i] == s_gradDrag.stopId) { idx = (int)i; break; }
            if (idx >= 0 && cs->gradStops[(size_t)idx].position != pos) {
                cs->gradStops[(size_t)idx].position = pos;
                Gradient_SortStops(*cs);  // ramp may reorder; stopId rides
                changed = true;
            }
        }
        // No cursor override — the default arrow reads cleaner during the handle drag (user
        // call; the SIZEWE arrow was distracting).
    } else {  // Angle
        float a = InspectorGradCursorAngleDeg(s_gradDrag.discCX,
                                              s_gradDrag.discCY, px, py)
                  + s_gradDrag.grabOffset;
        a = std::fmod(a, 360.0f);
        if (a < 0.0f) a += 360.0f;
        if (cs->gradAngle != a) { cs->gradAngle = a; changed = true; }
    }

    if (changed) {
        ApplyFullLayoutPipeline();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

static bool InspectorGradientDragUp(HWND hwnd)
{
    if (!s_gradDrag.active) return false;

    const bool         wasEscalated = s_gradDrag.escalated;
    const bool         undoBegun    = s_gradDrag.undoBegun;
    const int          profIdx      = s_gradDrag.profileIdx;
    const std::wstring zoneIdSv     = s_gradDrag.zoneId;
    s_gradDrag = {};

    if (wasEscalated && undoBegun) {
        // Live mutations already landed; commit the pre-snapshot. The undo
        // memento self-discards if pre == current (no net change). Selection
        // already happened at arm (LBDOWN), so a click-without-drag needs
        // nothing here; an angle-disc click-without-drag is a no-op.
        Editor_Undo_Commit(profIdx, zoneIdSv);
    }

    if (GetCapture() == hwnd) ReleaseCapture();
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

static void InspectorGradientDragCaptureLost()
{
    if (s_gradDrag.active) {
        if (s_gradDrag.undoBegun) Editor_Undo_Commit(s_gradDrag.profileIdx, s_gradDrag.zoneId);
        s_gradDrag = {};
    }
}

// Largest value each numeric field accepts. Bigger input is clamped, so a slip
// of the keyboard can't produce a window or font too large to work with.
static float InspectorFieldMax(InspectorFieldId f)
{
    switch (f) {
        case InspectorFieldId::ShadowAlpha:
        case InspectorFieldId::OverlayOpacity: return 1.0f;
        case InspectorFieldId::FontSize:       return 400.0f;
        case InspectorFieldId::FadeWidth:
        case InspectorFieldId::ShadowWidth:    return 1000.0f;
        case InspectorFieldId::ScrollSpeed:    return 4000.0f;
        case InspectorFieldId::SizeW:
        case InspectorFieldId::SizeH:          return 8192.0f;
        default:                               return 100000.0f;
    }
}

static std::wstring InspectorNumberText(float v)
{
    wchar_t b[32];
    swprintf_s(b, L"%g", v);
    return b;
}

static bool InspectorCommitFocusedField(HWND hwnd)
{
    if (s_edit.field == InspectorFieldId::None) return false;

    if (s_edit.profileIdx < 0 ||
        s_edit.profileIdx >= (int)g_cfg.profiles.size()) return false;
    DisplayProfile& pp = g_cfg.profiles[(size_t)s_edit.profileIdx];

    // Resolve which debugRect the edit lands on. Containers have empty
    // zoneId (they aren't bound to a ZoneConfig), so InspectorResolveRectIdx
    // — which keys on zoneId and skips containers — can't find them. Use
    // the live g_editorSelectIdx as the container identity instead: focus
    // and edit are synchronous with selection (clicking another rect runs
    // Editor_Inspector_FlushOnFocusChange first), so the selection index
    // hasn't shifted between focus and commit. Defensive isContainer check
    // guards against an out-of-band selection swap.
    int rectIdx;
    if (s_edit.zoneId.empty()) {
        rectIdx = g_editorSelectIdx;
        if (rectIdx < 0 || rectIdx >= (int)pp.debugRects.size() ||
            !pp.debugRects[(size_t)rectIdx].isContainer)
        {
            return false;
        }
    } else {
        rectIdx = InspectorResolveRectIdx(pp, s_edit.zoneId);
        if (rectIdx < 0) return false;
    }
    const LayoutDebugRect& sd = pp.debugRects[(size_t)rectIdx];
    // Containers reach the commit path through the SizeW/SizeH fields only — the
    // inspector's display gate keeps Identity / Typography / Behavior fields zone-only.
    // Container handling lives in the numeric branch below (after newVal is parsed); the
    // early-out here just rejects any non-numeric field that somehow reached the commit on
    // a container (defensive — would only fire on a stale focus across a leaf→container
    // selection swap mid-edit). Allowlist them alongside Size/Position so the commit path
    // can reach the grid-params branch below.
    if (sd.isContainer &&
        s_edit.field != InspectorFieldId::SizeW &&
        s_edit.field != InspectorFieldId::SizeH &&
        s_edit.field != InspectorFieldId::PositionX &&
        s_edit.field != InspectorFieldId::PositionY &&
        s_edit.field != InspectorFieldId::GridRows &&
        s_edit.field != InspectorFieldId::GridCols &&
        s_edit.field != InspectorFieldId::GridRowGap &&
        s_edit.field != InspectorFieldId::GridColGap)
    {
        return false;
    }

    // ─── Primary no-op gate: user didn't type ─────────────────────────────
    // Captures the user's invariant directly — "did the user actually edit?" — instead of
    // inferring it via seed-vs-stored value comparison. The latter approach silently
    // mutated fields whose seed comes from a RESOLVED display value (layout-child SizeW
    // with hasWidth=false displays the solver-derived width but stores 0, so a
    // click-and-flush would commit the display value as a new stored override even though
    // the buffer was never touched). This short-circuit runs BEFORE any Editor_Undo_Begin /
    // pp mutation / dirty flip, so a focus-only gesture is structurally incapable of
    // producing a draft regardless of which commit branch the field routes to.
    //
    // Returns committed=true / mutated=false / noop=true: honors the no-op-as-success
    // contract (bb568e2 / Q3 Branch 3), so Enter-on-unchanged stays focused with
    // primedForReplace, and click-away gets a clean success that the caller's
    // FlushOnFocusChange follows with CancelEdit.
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        s_edit.bufferDirty      = false;  // post-commit value is the new baseline
        InspectorTraceCommit(s_edit.field, L"no-edit",
                             /*committed*/true, /*mutated*/false,
                             /*noop*/true);
        return true;
    }

    // Gradient editor typed-edit commit (Part 1). Targets the effects region's gradient
    // (resolved via s_edit.gradRegion + s_edit.gradStopIdx) rather than the debugRect.
    // GradAngle normalizes to [0,360); GradStopPos sets position and re-sorts the ramp;
    // GradStopOpacity sets the stop alpha. Same effects-override + undo path as the click
    // controls; drafty until Ctrl+S.
    if (s_edit.field == InspectorFieldId::GradStopPos     ||
        s_edit.field == InspectorFieldId::GradStopOpacity ||
        s_edit.field == InspectorFieldId::GradAngle)
    {
        ZoneConfig* zc = InspectorFindZoneConfigMut(pp, s_edit.zoneId);
        if (!zc) return false;
        const std::wstring key = InspectorEffectKeyFor(*zc);
        if (key.empty()) return false;

        wchar_t* endp = nullptr;
        const float typed = wcstof(s_edit.buffer.c_str(), &endp);
        if (endp == s_edit.buffer.c_str()) {   // non-numeric → reject + flash
            InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                       s_edit.zoneId, hwnd);
            return false;
        }

        Editor_Undo_Begin(s_edit.profileIdx);
        bool created = false;
        ColorSpec* cs = InspectorEnsureRegionGradient(pp, key,
                                                      s_edit.gradRegion,
                                                      &created);
        if (!cs || !cs->isGradient) { Editor_Undo_Abort(); return false; }

        bool mutated = false;
        if (s_edit.field == InspectorFieldId::GradAngle) {
            float a = std::fmod(typed, 360.0f);
            if (a < 0.0f) a += 360.0f;
            if (cs->gradAngle != a) { cs->gradAngle = a; mutated = true; }
        } else if (s_edit.gradStopIdx >= 0 &&
                   s_edit.gradStopIdx < (int)cs->gradStops.size()) {
            auto& stop = cs->gradStops[(size_t)s_edit.gradStopIdx];
            if (s_edit.field == InspectorFieldId::GradStopPos) {
                const float pos = std::clamp(typed / 100.0f, 0.0f, 1.0f);
                if (stop.position != pos) {
                    stop.position = pos;
                    Gradient_SortStops(*cs);  // ramp may reorder
                    mutated = true;
                }
            } else {  // GradStopOpacity
                const float al = std::clamp(typed / 100.0f, 0.0f, 1.0f);
                if (stop.color.a != al) { stop.color.a = al; mutated = true; }
            }
        }

        const int          committedProfile = s_edit.profileIdx;
        const std::wstring committedZone     = s_edit.zoneId;
        if (!mutated) {
            Editor_Undo_Abort();
            Editor_Inspector_CancelEdit();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        if (created) {
            InspectorTraceOverrideCreated(
                s_edit.field, committedProfile, committedZone,
                s_edit.gradRegion == InspectorEffectsRegion::Background
                    ? L"background" : L"overlay");
        }
        Editor_Inspector_CancelEdit();
        ApplyFullLayoutPipeline();
        Editor_Undo_Commit(committedProfile, committedZone);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // 5b-5: SyncGroup text commit (no collision concept — sync groups
    // are deliberately many-to-one). Empty buffer commits as "" which
    // means "(independent)" per the schema. Reuses the existing
    // Editor_Undo_Begin/Commit chokepoint.
    if (s_edit.field == InspectorFieldId::SyncGroup) {
        ZoneConfig* zc = InspectorFindZoneConfigMut(pp, s_edit.zoneId);
        if (!zc) return false;
        const std::wstring newBuffer = s_edit.buffer;
        if (zc->syncGroup == newBuffer) {
            Editor_Inspector_CancelEdit();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        Editor_Undo_Begin(s_edit.profileIdx);
        zc->syncGroup = newBuffer;
        const std::wstring committedZoneIdSG = s_edit.zoneId;
        const int          committedProfileSG = s_edit.profileIdx;
        Editor_Inspector_CancelEdit();
        ApplyFullLayoutPipeline();
        Editor_Undo_Commit(committedProfileSG, committedZoneIdSG);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // 5b-2: Text-field branch (RoleId / ZoneId). Validates non-empty (role) / collision
    // (both) before mutating. Commit-side validation is the second line of defense — the
    // parse-time validator at config_parse.cpp (CollectAndValidateLeaves) only runs at
    // LoadAppConfig and would miss in-session collisions silently (FindZoneById resolves to
    // the first match; binding misbehavior is visible only as "wrong content").
    if (s_edit.field == InspectorFieldId::RoleId ||
        s_edit.field == InspectorFieldId::ZoneId)
    {
        ZoneConfig* zc = InspectorFindZoneConfigMut(pp, s_edit.zoneId);
        if (!zc) return false;

        // Layout children find their zone by id, so a zone always has one.
        // Clearing the field goes back to the default: the role name.
        std::wstring newBuffer = s_edit.buffer;
        if (s_edit.field == InspectorFieldId::ZoneId && newBuffer.empty()) newBuffer = zc->role;
        if (s_edit.field == InspectorFieldId::ZoneId && newBuffer.empty()) {
            InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
            return false;
        }
        const std::wstring proposedRole =
            (s_edit.field == InspectorFieldId::RoleId) ? newBuffer : zc->role;
        const std::wstring proposedId =
            (s_edit.field == InspectorFieldId::ZoneId) ? newBuffer : zc->id;

        // Empty role is invalid when id is also empty (closed-mapping rule).
        // Empty id with non-empty role is fine (id falls back to role).
        if (s_edit.field == InspectorFieldId::RoleId &&
            newBuffer.empty() && zc->id.empty())
        {
            InspectorTraceCommit(s_edit.field, L"role-id",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                       s_edit.zoneId, hwnd);
            return false;
        }

        // No-op commit (typed value matches current): not a failure, just
        // skip the snapshot push so the undo stack doesn't carry empties.
        const bool isNoOp =
            (s_edit.field == InspectorFieldId::RoleId &&
             newBuffer == zc->role) ||
            (s_edit.field == InspectorFieldId::ZoneId &&
             newBuffer == zc->id);
        if (isNoOp) {
            const std::wstring committedZoneIdNoOp = s_edit.zoneId;
            const int          committedProfileNoOp = s_edit.profileIdx;
            (void)committedZoneIdNoOp; (void)committedProfileNoOp;
            InspectorTraceCommit(s_edit.field, L"role-id",
                                 /*committed*/true, /*mutated*/false,
                                 /*noop*/true);
            Editor_Inspector_CancelEdit();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }

        if (InspectorWouldCollide(pp, *zc, proposedRole, proposedId)) {
            // Collision rejected — caller treats false return as an invalid-commit and (in
            // flush context) auto-cancels per Q2. Flash to give visual feedback before the
            // buffer goes away.
            InspectorTraceCommit(s_edit.field, L"role-id",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                       s_edit.zoneId, hwnd);
            return false;
        }

        Editor_Undo_Begin(s_edit.profileIdx);
        if (s_edit.field == InspectorFieldId::RoleId) {
            zc->role = newBuffer;
        } else {
            // ── zone-id rename is an identifier repoint; every persistent reference holder
            // of that identifier must move with it. Meta-pattern: identifier repoints
            // require consumer audits.
            //
            // Holders walked (audit, RULING (a)):
            //   • LayoutChild::zoneId — recursive through ProfileLayout children + nested.
            //     Triggers the CollectAndValidateLeaves "layout child references unknown
            //     zone id" error if left stale (config_parse.cpp), which surfaces as a
            //     Save-time warning AND keeps the renamed zone out of the compiled layout.
            //   • EffectsConfig region maps (regionBackgrounds / regionOverlays /
            //     regionShadows). Keyed by InspectorEffectKeyFor = id-if-set else role; an
            //     id-rename moves the effective key, so the map entry must move too or the
            //     renamed zone silently loses its background / overlay / shadow override.
            //
            // Holders intentionally NOT walked here:
            //   • EffectsConfig::transitions — region-pair keys ("brand_to_main"), anchored
            //     on role-named regions, not on zone ids.
            //   • DisplayProfile::animationOverrides — keyed by ROLE.
            //   • g_contentZones (content.scl id-override binding) — cross-file, ledgered
            //     as separate task per RULING (c).
            //   • RoleId branch (immediately above) — has its own holder set
            //     (animationOverrides, transitions, content role-match), separate fix when
            //     needed.
            //
            // Effects-map collision (a stale entry at newBuffer already exists, orphaned
            // from a deleted zone): per RULING (b), abort that map's rekey, keep BOTH
            // entries, log via Editor_InspectorTrace so "zone adopted different effects" is
            // diagnosable not mysterious.
            const std::wstring oldId = s_edit.zoneId;
            zc->id = newBuffer;
            if (!oldId.empty() && oldId != newBuffer) {
                auto rewriteLayout = [&](auto& self, ProfileLayout& pl) -> void {
                    for (auto& ch : pl.children) {
                        if (ch.zoneId == oldId) ch.zoneId = newBuffer;
                        if (ch.nested) self(self, *ch.nested);
                    }
                };
                rewriteLayout(rewriteLayout, pp.layout);

                if (pp.effects) {
                    auto rekey = [&](auto& m, const wchar_t* mapName) {
                        auto itOld = m.find(oldId);
                        if (itOld == m.end()) return;
                        if (m.find(newBuffer) != m.end()) {
                            wchar_t buf[256];
                            _snwprintf_s(buf, _TRUNCATE,
                                L"[inspector] effects-map collision on "
                                L"rekey map=%ls oldId=%ls newId=%ls — "
                                L"both entries kept\n",
                                mapName, oldId.c_str(), newBuffer.c_str());
                            Editor_InspectorTrace(buf);
                            return;
                        }
                        auto node = m.extract(itOld);
                        node.key() = newBuffer;
                        m.insert(std::move(node));
                    };
                    rekey(pp.effects->regionBackgrounds, L"regionBackgrounds");
                    rekey(pp.effects->regionOverlays,    L"regionOverlays");
                    rekey(pp.effects->regionShadows,     L"regionShadows");
                }
            }
        }

        // After role/id rename, the selection's effective key changes. Use the OLD key as
        // the post-commit selectionZoneId so Ctrl+Z restores selection cleanly to the
        // pre-rename state. Ctrl+Y after a rename silently fails selection-restore
        // (acceptable failure mode — selection clears, user can re-click). Future
        // enhancement would extend Editor_Undo_Commit to carry separate undo/redo selection
        // keys.
        const std::wstring committedZoneIdRename = s_edit.zoneId;
        const int          committedProfileRename = s_edit.profileIdx;
        InspectorTraceCommit(s_edit.field, L"role-id",
                             /*committed*/true, /*mutated*/true,
                             /*noop*/false);
        Editor_Inspector_CancelEdit();
        ApplyFullLayoutPipeline();
        Editor_Undo_Commit(committedProfileRename, committedZoneIdRename);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // ── Numeric / NullableNumber branch (5a Geometry, 5b-4 FadeWidth,
    //    5b-6 Typography) ──
    float newVal = 0.0f;
    if (!InspectorParseNumber(s_edit.buffer, newVal) || newVal < 0.0f) {
        InspectorTraceCommit(s_edit.field, L"parse-failed",
                             /*committed*/false, /*mutated*/false, /*noop*/false);
        InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
        return false;
    }
    if (newVal > InspectorFieldMax(s_edit.field)) {
        newVal = InspectorFieldMax(s_edit.field);
        s_edit.buffer = InspectorNumberText(newVal);
        s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    }

    // ── — grid container params ── Rows / Cols / RowGap / ColGap on a selected grid
    // container. The grid being edited is the ProfileLayout at:
    //   • sd.editChild->nested.get() for non-root containers
    //   • sd.editParent              for the root grid
    // Validation:
    //   • Rows/Cols: integer >= 1; shrink that would orphan placements (any explicit ch.col
    //     + ch.colSpan > newCols or ch.row + ch.rowSpan > newRows, or total used cells >
    //     newCols*newRows) refuses with the field flash. Growth is trivially safe.
    //   • Gaps: integer >= 0 (parse-time gate above already rejects <0).
    if (s_edit.field == InspectorFieldId::GridRows ||
        s_edit.field == InspectorFieldId::GridCols ||
        s_edit.field == InspectorFieldId::GridRowGap ||
        s_edit.field == InspectorFieldId::GridColGap)
    {
        if (!sd.isContainer || sd.type != LayoutType::Grid) {
            InspectorTraceCommit(s_edit.field, L"grid-params",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            return false;
        }
        ProfileLayout* gridPL = sd.editChild
                                  ? sd.editChild->nested.get()
                                  : sd.editParent;
        if (!gridPL || gridPL->type != LayoutType::Grid) {
            InspectorTraceCommit(s_edit.field, L"grid-params",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            return false;
        }

        const int newInt = (int)newVal;
        const bool isRowsOrCols = (s_edit.field == InspectorFieldId::GridRows ||
                                   s_edit.field == InspectorFieldId::GridCols);
        // GRID polish — Container-badge coral for the flash AND hint (one color reads "this
        // is a grid refuse"). Single source — the same constant the Container badge paints
        // with.
        const D2D1_COLOR_F kGridRefuseColor =
            kBadgeStyles[(int)InspectorBadgeKind::Container].border;

        // Rows/Cols must be >= 1. Refuse-with-flash on 0 (parse already
        // rejected negative). Hint mirrors the matrix-parity caps below
        // ("Max N rows" / "Max N columns" ↔ "Min 1 row" / "Min 1 column").
        if (isRowsOrCols && newInt < 1) {
            InspectorTraceCommit(s_edit.field, L"grid-params",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                       s_edit.zoneId, hwnd, &kGridRefuseColor);
            const wchar_t* hintTxt =
                (s_edit.field == InspectorFieldId::GridRows) ? L"Min 1 row"
                                                             : L"Min 1 column";
            InspectorTriggerGridRefuseHint(hintTxt, s_edit.profileIdx,
                                           s_edit.zoneId, hwnd);
            return false;
        }

        // GRID polish — fixed per-axis cap on rows/cols. Matches the matrix picker's range
        // exactly (kGridMaxCols / kGridMaxRows == kMatrixMaxCols / kMatrixMaxRows) so all
        // three input paths agree on the ceiling. Typed values past the cap
        // refuse-with-flash.
        if (s_edit.field == InspectorFieldId::GridRows && newInt > kGridMaxRows) {
            InspectorTraceCommit(s_edit.field, L"grid-params",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                       s_edit.zoneId, hwnd, &kGridRefuseColor);
            wchar_t hintBuf[64];
            swprintf_s(hintBuf, L"Max %d rows", kGridMaxRows);
            InspectorTriggerGridRefuseHint(hintBuf, s_edit.profileIdx,
                                           s_edit.zoneId, hwnd);
            return false;
        }
        if (s_edit.field == InspectorFieldId::GridCols && newInt > kGridMaxCols) {
            InspectorTraceCommit(s_edit.field, L"grid-params",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                       s_edit.zoneId, hwnd, &kGridRefuseColor);
            wchar_t hintBuf[64];
            swprintf_s(hintBuf, L"Max %d columns", kGridMaxCols);
            InspectorTriggerGridRefuseHint(hintBuf, s_edit.profileIdx,
                                           s_edit.zoneId, hwnd);
            return false;
        }

        // GRID polish — dynamic relative cap on gaps. A gap value that would shrink
        // resolved cells below kGridMinCellPx refuses with flash. The bound is per-axis AND
        // container-relative (depends on innerW/innerH × current rows/cols) — a 50px gap is
        // fine in an 800px container but degenerate in a 100px one. count==1 edge (single
        // row or col) returns INT_MAX from GridMaxGapForAxis, making this check a no-op on
        // that axis.
        if (s_edit.field == InspectorFieldId::GridRowGap) {
            const int rowsForCap = std::max(1, gridPL->rows);
            const int maxRowGap  = GridMaxGapForAxis(sd.innerH, rowsForCap);
            if (newInt > maxRowGap) {
                InspectorTraceCommit(s_edit.field, L"grid-params",
                                     /*committed*/false, /*mutated*/false,
                                     /*noop*/false);
                InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                           s_edit.zoneId, hwnd, &kGridRefuseColor);
                InspectorTriggerGridRefuseHint(L"Gap too large for this container",
                                               s_edit.profileIdx,
                                               s_edit.zoneId, hwnd);
                return false;
            }
        }
        if (s_edit.field == InspectorFieldId::GridColGap) {
            const int colsForCap = std::max(1, gridPL->columns);
            const int maxColGap  = GridMaxGapForAxis(sd.innerW, colsForCap);
            if (newInt > maxColGap) {
                InspectorTraceCommit(s_edit.field, L"grid-params",
                                     /*committed*/false, /*mutated*/false,
                                     /*noop*/false);
                InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                           s_edit.zoneId, hwnd, &kGridRefuseColor);
                InspectorTriggerGridRefuseHint(L"Gap too large for this container",
                                               s_edit.profileIdx,
                                               s_edit.zoneId, hwnd);
                return false;
            }
        }

        // Shrink-orphan check. Mirror of the grid auto-grow capacity primitive
        // (editor_input.cpp) — capacity = rows*cols, used = Σ(colSpan*rowSpan); plus
        // explicit-placement bounds.
        if (isRowsOrCols) {
            const int newRows = (s_edit.field == InspectorFieldId::GridRows)
                                  ? newInt : gridPL->rows;
            const int newCols = (s_edit.field == InspectorFieldId::GridCols)
                                  ? newInt : gridPL->columns;
            int usedCells = 0;
            bool wouldOrphan = false;
            for (const auto& ch : gridPL->children) {
                const int csp = std::max(1, ch.colSpan);
                const int rsp = std::max(1, ch.rowSpan);
                usedCells += csp * rsp;
                if (ch.hasCol && ch.col + csp > newCols) { wouldOrphan = true; break; }
                if (ch.hasRow && ch.row + rsp > newRows) { wouldOrphan = true; break; }
            }
            if (!wouldOrphan && usedCells > newRows * newCols) {
                wouldOrphan = true;
            }
            if (wouldOrphan) {
                InspectorTraceCommit(s_edit.field, L"grid-params",
                                     /*committed*/false, /*mutated*/false,
                                     /*noop*/false);
                InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx,
                                           s_edit.zoneId, hwnd, &kGridRefuseColor);
                const int childN = (int)gridPL->children.size();
                wchar_t hintBuf[64];
                _snwprintf_s(hintBuf, _TRUNCATE, L"Can't shrink below %d child%ls",
                           childN, childN == 1 ? L"" : L"ren");
                InspectorTriggerGridRefuseHint(hintBuf, s_edit.profileIdx,
                                               s_edit.zoneId, hwnd);
                return false;
            }
        }

        // No-op short-circuit. Stored value already matches typed value
        // (after the integer narrowing) → commit-and-stay without snapshot.
        const int curRows    = gridPL->rows;
        const int curCols    = gridPL->columns;
        const int curRowGap  = gridPL->rowGap;
        const int curColGap  = gridPL->columnGap;
        bool isNoOp = false;
        if      (s_edit.field == InspectorFieldId::GridRows)   isNoOp = (curRows   == newInt);
        else if (s_edit.field == InspectorFieldId::GridCols)   isNoOp = (curCols   == newInt);
        else if (s_edit.field == InspectorFieldId::GridRowGap) isNoOp = (curRowGap == newInt);
        else if (s_edit.field == InspectorFieldId::GridColGap) isNoOp = (curColGap == newInt);
        if (isNoOp) {
            s_edit.primedForReplace = true;
            s_edit.bufferDirty      = false;
            InspectorTraceCommit(s_edit.field, L"grid-params",
                                 /*committed*/true, /*mutated*/false,
                                 /*noop*/true);
            return true;
        }

        Editor_Undo_Begin(s_edit.profileIdx);
        if      (s_edit.field == InspectorFieldId::GridRows)   gridPL->rows      = newInt;
        else if (s_edit.field == InspectorFieldId::GridCols)   gridPL->columns   = newInt;
        else if (s_edit.field == InspectorFieldId::GridRowGap) gridPL->rowGap    = newInt;
        else if (s_edit.field == InspectorFieldId::GridColGap) gridPL->columnGap = newInt;

        // GRID polish — successful commit clears any in-flight refuse hint (spec: linger
        // ~2.5 s OR next successful edit).
        InspectorClearGridRefuseHint();

        const std::wstring committedZoneIdGP   = s_edit.zoneId;
        const int          committedProfileGP  = s_edit.profileIdx;
        s_edit.primedForReplace = true;
        s_edit.bufferDirty      = false;
        ApplyFullLayoutPipeline();
        Editor_Undo_Commit(committedProfileGP, committedZoneIdGP);
        InvalidateRect(hwnd, nullptr, FALSE);
        InspectorTraceCommit(s_edit.field, L"grid-params",
                             /*committed*/true, /*mutated*/true, /*noop*/false);
        return true;
    }

    // F33-3/4: numeric Effects fields (ShadowWidth/ShadowAlpha/OverlayOpacity). Live on
    // EffectsConfig, not ZoneConfig, so the mutation path resolves through
    // InspectorEnsureEffects + the region-shadows / region-overlays map keyed by zone
    // id/role. Create-on-edit: absent override → allocate p.effects (if needed) + insert a
    // default RegionShadow/Overlay with explicitConfig=true and the field set to the new
    // value. ProfilesSectionsAllEqual at config_parse.cpp detects "override added where
    // baseline had none" via the (ea == nullptr) != (eb == nullptr) check, so dirty flips
    // on this first edit. Discard (reload from disk) cleanly removes the created override;
    // undo restores the snapshot's unique_ptr state (Editor_Undo captures the full
    // profile).
    //
    // Q3 contract: no-op short-circuit returns committed=true / noop=true with
    // primedForReplace=true so Enter-on-unchanged preserves focus (mirrors the
    // fade-font-scroll shape directly below).
    if (s_edit.field == InspectorFieldId::ShadowWidth ||
        s_edit.field == InspectorFieldId::ShadowAlpha ||
        s_edit.field == InspectorFieldId::OverlayOpacity)
    {
        ZoneConfig* zc = InspectorFindZoneConfigMut(pp, s_edit.zoneId);
        if (!zc) {
            InspectorTraceCommit(s_edit.field, L"effects-num",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            return false;
        }
        const std::wstring key = InspectorEffectKeyFor(*zc);
        if (key.empty()) {
            InspectorTraceCommit(s_edit.field, L"effects-num",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            return false;
        }

        const bool isShadowField =
            (s_edit.field == InspectorFieldId::ShadowWidth ||
             s_edit.field == InspectorFieldId::ShadowAlpha);
        const wchar_t* kindStr = isShadowField ? L"shadow" : L"overlay";

        // Read current value (from existing override OR from defaults if
        // no override exists yet). The displayed value the editor seeded
        // the buffer with came from the same source — equality here means
        // a true no-op.
        float current = 0.0f;
        bool  haveOverride = false;
        if (isShadowField) {
            EffectsConfig* fxLook = pp.effects.get();
            if (fxLook) {
                auto it = fxLook->regionShadows.find(key);
                if (it != fxLook->regionShadows.end()) {
                    haveOverride = true;
                    current = (s_edit.field == InspectorFieldId::ShadowWidth)
                                ? it->second.width
                                : it->second.alpha;
                }
            }
            if (!haveOverride) {
                RegionShadow defaults;
                current = (s_edit.field == InspectorFieldId::ShadowWidth)
                            ? defaults.width
                            : defaults.alpha;
            }
        } else { // OverlayOpacity
            EffectsConfig* fxLook = pp.effects.get();
            if (fxLook) {
                auto it = fxLook->regionOverlays.find(key);
                if (it != fxLook->regionOverlays.end()) {
                    haveOverride = true;
                    current = it->second.opacity;
                }
            }
            if (!haveOverride) {
                RegionOverlay defaults;
                current = defaults.opacity;
            }
        }

        if (current == newVal && haveOverride) {
            // True no-op: value matches AND the override already exists,
            // so committing would change nothing. (Without haveOverride,
            // the commit would still create the override — that's a real
            // change even if the value matches, because dirty depends on
            // unique_ptr presence per ProfilesSectionsAllEqual:2847.)
            s_edit.primedForReplace = true;
            s_edit.bufferDirty      = false;
            InspectorTraceCommit(s_edit.field, L"effects-num",
                                 /*committed*/true, /*mutated*/false,
                                 /*noop*/true);
            return true;
        }

        Editor_Undo_Begin(s_edit.profileIdx);
        bool createdOverride = false;
        EffectsConfig* fx = InspectorEnsureEffects(pp);
        if (isShadowField) {
            auto it = fx->regionShadows.find(key);
            if (it == fx->regionShadows.end()) {
                RegionShadow rs;
                rs.explicitConfig = true;
                if (s_edit.field == InspectorFieldId::ShadowWidth) rs.width = newVal;
                else                                                rs.alpha = newVal;
                fx->regionShadows[key] = rs;
                createdOverride = true;
            } else {
                it->second.explicitConfig = true;
                if (s_edit.field == InspectorFieldId::ShadowWidth)
                    it->second.width = newVal;
                else
                    it->second.alpha = newVal;
            }
        } else { // OverlayOpacity
            auto it = fx->regionOverlays.find(key);
            if (it == fx->regionOverlays.end()) {
                RegionOverlay ro;
                ro.explicitConfig = true;
                ro.opacity        = newVal;
                fx->regionOverlays[key] = ro;
                createdOverride = true;
            } else {
                it->second.explicitConfig = true;
                it->second.opacity        = newVal;
            }
        }

        const std::wstring committedZoneIdFX = s_edit.zoneId;
        const int          committedProfileFX = s_edit.profileIdx;
        s_edit.primedForReplace = true;
        s_edit.bufferDirty      = false;  // post-commit value is the new baseline
        if (createdOverride) {
            InspectorTraceOverrideCreated(s_edit.field, committedProfileFX,
                                          committedZoneIdFX, kindStr);
        }
        ApplyFullLayoutPipeline();
        Editor_Undo_Commit(committedProfileFX, committedZoneIdFX);
        InvalidateRect(hwnd, nullptr, FALSE);
        InspectorTraceCommit(s_edit.field, L"effects-num",
                             /*committed*/true, /*mutated*/true, /*noop*/false);
        return true;
    }

    // 5b-4: FadeWidth lives in ZoneConfig.edges regardless of layout type — the render-time
    // fade ramp consults the merged ZoneConfig directly. Mutation path is the same for
    // manual and declarative. 5b-6: FontSize / ScrollSpeed share the same ZoneConfig
    // mutation shape (Typography fields live on ZoneConfig directly). The 0=inherit
    // semantic is honored by the renderer's resolution path (see render_layout.cpp for
    // scroll_speed); no special handling here.
    if (s_edit.field == InspectorFieldId::FadeWidth ||
        s_edit.field == InspectorFieldId::FontSize  ||
        s_edit.field == InspectorFieldId::ScrollSpeed)
    {
        ZoneConfig* zc = InspectorFindZoneConfigMut(pp, s_edit.zoneId);
        if (!zc) {
            InspectorTraceCommit(s_edit.field, L"fade-font-scroll",
                                 /*committed*/false, /*mutated*/false, /*noop*/false);
            return false;
        }
        // No-op short-circuit: parsed value matches stored value. Skip
        // the undo push so the profile doesn't dirty for a focus-touch-
        // defocus gesture. Matches the equality-check pattern already
        // used by Text (RoleId/ZoneId at 1366), SyncGroup (1319), and
        // root container width/height (1476) — applying the existing
        // pattern where it was missing.
        //
        // Returns true (not false): a no-op commit succeeded, no
        // value to reject. False would make VK_RETURN's invalid-commit
        // path cancel + clear the buffer.
        //
        // primedForReplace = true mirrors the SUCCESS path below (line
        // 1449): Enter-on-unchanged behaves identically to Enter-on-
        // changed (stay focused, primed for the next keystroke), minus
        // the dirty + recompile. In the FlushOnFocusChange path the
        // outer CancelEdit fires anyway, so the prime is harmless
        // there.
        float current = 0.0f;
        if      (s_edit.field == InspectorFieldId::FadeWidth)
            current = zc->edges.fadeWidth;
        else if (s_edit.field == InspectorFieldId::FontSize)
            current = zc->fontSize;
        else
            current = zc->scrollSpeed;
        if (current == newVal) {
            s_edit.primedForReplace = true;
            s_edit.bufferDirty      = false;
            InspectorTraceCommit(s_edit.field, L"fade-font-scroll",
                                 /*committed*/true, /*mutated*/false, /*noop*/true);
            return true;
        }
        Editor_Undo_Begin(s_edit.profileIdx);
        if (s_edit.field == InspectorFieldId::FadeWidth) {
            zc->edges.fadeWidth = newVal;
        } else if (s_edit.field == InspectorFieldId::FontSize) {
            zc->fontSize = newVal;
        } else {
            zc->scrollSpeed = newVal;
        }
        const std::wstring committedZoneIdFN = s_edit.zoneId;
        const int          committedProfileFN = s_edit.profileIdx;
        // Commit-and-stay: leave s_edit focused so the user can iterate (type → Enter → see
        // → tweak → Enter). primedForReplace makes the next char keystroke clear the buffer
        // first — emulates the "select-all-on-Enter" UX of Figma/Blender/AE without a real
        // selection model. FlushOnFocusChange handles forced exits (Save / F3 / Undo /
        // profile-switch) with an unconditional CancelEdit so this stay-focused state
        // doesn't leak past external focus-changers.
        s_edit.primedForReplace = true;
        s_edit.bufferDirty      = false;  // post-commit value is the new baseline
        ApplyFullLayoutPipeline();
        Editor_Undo_Commit(committedProfileFN, committedZoneIdFN);
        InvalidateRect(hwnd, nullptr, FALSE);
        InspectorTraceCommit(s_edit.field, L"fade-font-scroll",
                             /*committed*/true, /*mutated*/true, /*noop*/false);
        return true;
    }

    // Capture the (pre) snapshot. Any early return BEFORE the mutation
    // call must abort so the next gesture's Begin starts clean.
    Editor_Undo_Begin(s_edit.profileIdx);
    bool mutated = false;

    // Root container (selected via canvas / tab; sd.isContainer && no
    // parent LayoutChild) — size.w writes pp.containerWidth, size.h writes
    // pp.containerHeight. Both are per-profile artboard dimensions with
    // identical drafty lifecycle: mutate in-memory profile → live-apply via
    // ApplyFullLayoutPipeline (ArtboardWidth/Height resolvers re-read the
    // mutated value) → Editor_ApplyWindowSize syncs HWND in runtime mode →
    // Editor_Undo_Commit captures undo → DRAFT badge fires via
    // ProfilesSectionsAllEqual on the next dirty check → Ctrl+S persists
    // through SerializeProfileToFile. Position fields are not exposed on
    // the root (canvas origin is fixed at 0,0); this branch only handles
    // SizeW/SizeH. The legacy width path (writing g_settings.window.size.width
    // + SaveUserSettings inline) retired with the per-profile-width move —
    // width and height are now symmetric profile data.
    if (sd.isContainer && !sd.editChild) {
        if (s_edit.field == InspectorFieldId::SizeW) {
            if (newVal > 0.0f && pp.containerWidth != newVal) {
                pp.containerWidth = newVal;
                mutated = true;
            }
        } else if (s_edit.field == InspectorFieldId::SizeH) {
            if (newVal > 0.0f && pp.containerHeight != newVal) {
                pp.containerHeight = newVal;
                mutated = true;
            }
        }
        // PositionX/Y on root: position fields aren't displayed for root
        // (posEditable gate at the display site requires editChild), so a
        // commit reaching here only happens if the user somehow held focus
        // across a selection swap. Defensive no-op via the "if (!mutated)"
        // check below.
        if (mutated) {
            // Sync the height-axis cache (g_windowHeight) from the resolver
            // and let Editor_ApplyWindowSize sync the runtime HWND. Width
            // has no cache to sync — ArtboardWidth reads containerWidth
            // directly. ApplyFullLayoutPipeline rebuilds debugRects against
            // the new dims so the inspector reads correct outerW/outerH
            // next frame.
            g_windowHeight = ResolveWindowHeight();
            Editor_ApplyWindowSize(hwnd);

            const std::wstring committedZoneIdRoot   = s_edit.zoneId;
            const int          committedProfileRoot = s_edit.profileIdx;
            // Commit-and-stay: see the FadeWidth/FontSize/ScrollSpeed
            // branch above for the rationale. Same shape — drop the
            // CancelEdit, prime for replace so the next char keystroke
            // resets the buffer.
            s_edit.primedForReplace = true;
            s_edit.bufferDirty      = false;
            ApplyFullLayoutPipeline();
            Editor_Undo_Commit(committedProfileRoot, committedZoneIdRoot);
            InvalidateRect(hwnd, nullptr, FALSE);
            InspectorTraceCommit(s_edit.field, L"root-container",
                                 /*committed*/true, /*mutated*/true, /*noop*/false);
            return true;
        }
        // Fall-through: either no-op (typed value == stored value) or bad input (newVal <=
        // 0). Distinguish:
        //   * No-op -> return TRUE with primedForReplace so VK_RETURN preserves focus
        //     instead of dropping it via CancelEdit. Mirrors Branch 1's fade-font-scroll
        //     shape at the `if (current == newVal)` short-circuit and Branch 2's
        //     layout-child noOp short-circuit below. Closes Q3 Branch 3 (the regression
        //     bb568e2 missed -- its scope was Branches 1+2 only).
        //   * Bad input (newVal <= 0) -> return FALSE so VK_RETURN's invalid-commit path
        //     cancels + clears the buffer.
        Editor_Undo_Abort();
        const bool isNoOp =
            (s_edit.field == InspectorFieldId::SizeW &&
             newVal > 0.0f && pp.containerWidth  == newVal) ||
            (s_edit.field == InspectorFieldId::SizeH &&
             newVal > 0.0f && pp.containerHeight == newVal);
        if (isNoOp) {
            s_edit.primedForReplace = true;
            s_edit.bufferDirty      = false;
            InspectorTraceCommit(s_edit.field, L"root-container",
                                 /*committed*/true, /*mutated*/false, /*noop*/true);
            return true;
        }
        InspectorTraceCommit(s_edit.field, L"root-container",
                             /*committed*/false, /*mutated*/false, /*noop*/false);
        InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
        return false;
    }

    // all profiles route through the layout-child path — manual-coord profile editor commit
    // is retired alongside the bbox-max scheme. Position fields are commit-enabled only
    // when the parent container is Absolute (D4 rule, applied at the display gate too at
    // posEditable below); Size fields dispatch by parent layout type as before, with
    // Absolute as a new case.
    //
    // Absolute children store x/y/width/height as authored pixels (literal, not 0..1
    // fractions of parent). The inspector displays those same pixel values, so commit is a
    // direct assignment — no divide by container dims.
    LayoutChild*   lc     = sd.editChild;
    ProfileLayout* parent = sd.editParent;
    if (!lc || !parent) {
        Editor_Undo_Abort();
        InspectorTraceCommit(s_edit.field, L"layout-child",
                             /*committed*/false, /*mutated*/false, /*noop*/false);
        return false;
    }
    const LayoutType pt = parent->type;

    // No-op short-circuit: parsed value matches stored value AND the
    // override flags are already in the post-commit state (so the
    // switch's assignments below would be no-ops). Each condition
    // mirrors the four/two assignments the switch performs — any
    // divergence means a real change. The Undo_Abort unwinds the
    // Begin from above (line 1458) since we're skipping the commit;
    // primedForReplace = true matches the SUCCESS path below (line
    // 1583) so Enter-on-unchanged behaves identically to Enter-on-
    // changed (stay focused, primed). Returns true so VK_RETURN's
    // invalid-commit path doesn't cancel.
    //
    // The noOp condition INTENTIONALLY requires both value AND flag
    // match — a flex→explicit transition at the "same" numeric value
    // is a REAL change (hasFlex flips true→false, flex zeroes) and
    // must dirty.
    {
        bool noOp = false;
        if (s_edit.field == InspectorFieldId::SizeW) {
            if (pt == LayoutType::Row) {
                noOp = lc->hasSize && lc->size == newVal &&
                       lc->flex == 0.0f && !lc->hasFlex;
            } else if (pt == LayoutType::Column ||
                       pt == LayoutType::Grid) {
                noOp = lc->hasWidth && lc->width == newVal;
            }
        } else if (s_edit.field == InspectorFieldId::SizeH) {
            if (pt == LayoutType::Column) {
                noOp = lc->hasSize && lc->size == newVal &&
                       lc->flex == 0.0f && !lc->hasFlex;
            } else if (pt == LayoutType::Row ||
                       pt == LayoutType::Grid) {
                noOp = lc->hasHeight && lc->height == newVal;
            }
        }
        if (noOp) {
            Editor_Undo_Abort();
            s_edit.primedForReplace = true;
            s_edit.bufferDirty      = false;
            InspectorTraceCommit(s_edit.field, L"layout-child",
                                 /*committed*/true, /*mutated*/false, /*noop*/true);
            return true;
        }
    }

    switch (s_edit.field) {
        // B: PositionX/PositionY commits retired with the absolute layout type — no shape
        // authors x/y any more. The inspector still DISPLAYS compiled x/y read-only (solver
        // output); the typed-edit commit paths are gone.
        case InspectorFieldId::SizeW:
            if (pt == LayoutType::Row) {
                lc->size    = newVal;
                lc->hasSize = true;
                lc->flex    = 0.0f;
                lc->hasFlex = false;
                mutated = true;
            } else if (pt == LayoutType::Column || pt == LayoutType::Grid) {
                lc->width    = newVal;
                lc->hasWidth = true;
                mutated = true;
            }
            break;
        case InspectorFieldId::SizeH:
            if (pt == LayoutType::Column) {
                lc->size    = newVal;
                lc->hasSize = true;
                lc->flex    = 0.0f;
                lc->hasFlex = false;
                mutated = true;
            } else if (pt == LayoutType::Row || pt == LayoutType::Grid) {
                lc->height    = newVal;
                lc->hasHeight = true;
                mutated = true;
            }
            break;
        default:
            break;
    }

    if (!mutated) {
        Editor_Undo_Abort();
        InspectorTraceCommit(s_edit.field, L"layout-child",
                             /*committed*/false, /*mutated*/false, /*noop*/false);
        return false;
    }

    // Capture identity defensively (commit-and-stay leaves s_edit intact,
    // but the locals are cheap and survive any future refactor that drops
    // the stay-focused behavior).
    const std::wstring committedZoneId   = s_edit.zoneId;
    const int          committedProfile  = s_edit.profileIdx;

    // Commit-and-stay: numeric LayoutChild edits (lc->size / width /
    // height) follow the same iterate-on-a-number pattern as root SizeW/
    // SizeH and the zone numerics above. See the root branch for the
    // primedForReplace rationale.
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(committedProfile, committedZoneId);

    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommit(s_edit.field, L"layout-child",
                         /*committed*/true, /*mutated*/true, /*noop*/false);
    return true;
}

// Public commit path — split into a helper above so internal call sites (FlushOnFocusChange
// in 5a-6) can reach the same code without cycling through a header re-entry.
//
// Flush always ends with focus cleared, regardless of commit success or failure. The
// callers (F3 toggle / Save / Undo / profile-switch / click-into-other-field) are all
// forcing a context exit — the commit-and-stay behavior of VK_RETURN does NOT apply here,
// because no one's iterating on the field; they're moving on. Without this unconditional
// clear, numeric commit-success would leak focus past Runtime-mode entry / past Save /
// etc., and the next WM_CHAR would route to a dead field.
void Editor_Inspector_FlushOnFocusChange(HWND hwnd)
{
    if (s_edit.field == InspectorFieldId::None) return;
    InspectorCommitFocusedField(hwnd);
    Editor_Inspector_CancelEdit();
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_Inspector_ApplyPendingFocus()
{
    if (s_pendingFocus.field == InspectorFieldId::None) return;
    for (const auto& fh : s_fieldHits) {
        if (fh.field != s_pendingFocus.field || fh.gradRegion != s_pendingFocus.gradRegion ||
            fh.gradAux != s_pendingFocus.gradAux || !InspectorIsTypedKind(fh.kind)) continue;
        InspectorEnterFieldEdit(fh.field, fh.currentValue.c_str(), fh.profileIdx, fh.zoneId);
        s_edit.gradRegion  = fh.gradRegion;
        s_edit.gradStopIdx = fh.gradAux;
        s_edit.anchor      = 0;   // select all, so typing replaces the value
        break;
    }
    s_pendingFocus = {};
}

bool Editor_Inspector_HandleChar(HWND hwnd, wchar_t ch)
{
    if (s_edit.field == InspectorFieldId::None) return false;

    // Non-printable chars (Enter, Backspace, etc.) go through WM_KEYDOWN
    // — consume here so Windows doesn't beep, but don't act on them.
    // (Also consumed by InspectorAcceptCharForField's `if (ch < 32)`
    // check, but the early return here keeps the WM_CHAR contract
    // explicit: no nav/control keys EVER mutate buffer via this path.)
    if (ch < 32) return true;

    // shared accept predicate — same gate that the Ctrl+V paste filter uses, so typing and
    // paste can't diverge on per-field validation.
    if (InspectorAcceptCharForField(s_edit.field, ch)) {
        // primedForReplace (set by the numeric commit-and-stay paths after
        // an Enter-commit): the first char keystroke clears the buffer
        // before inserting, emulating "select-all-on-Enter." Cleared here
        // so subsequent chars within the same edit append normally. Also
        // cleared by any navigation/edit keystroke in HandleKey below.
        // scrollX resets too so the new value renders from the left of
        // the field, not stuck at the prior value's scroll offset.
        if (s_edit.primedForReplace) {
            s_edit.buffer.clear();
            s_edit.caret            = 0;
            s_edit.anchor           = 0;
            s_edit.scrollX          = 0.0f;
            s_edit.primedForReplace = false;
        }
        // selection-aware insert. When a selection exists, erase [selMin, selMax) first and
        // collapse caret/anchor to selMin; the insert below then runs on the collapsed
        // state. primedForReplace cleared just above implies anchor == caret, so this
        // branch is a no-op when primed — convergent semantics.
        if (s_edit.anchor != s_edit.caret) {
            const int lo = std::min(s_edit.anchor, s_edit.caret);
            const int hi = std::max(s_edit.anchor, s_edit.caret);
            s_edit.buffer.erase((size_t)lo, (size_t)(hi - lo));
            s_edit.caret  = lo;
            s_edit.anchor = lo;
        }
        if (s_edit.buffer.size() >= InspectorFieldMaxLen(s_edit.field)) return true;
        s_edit.buffer.insert((size_t)s_edit.caret, 1, ch);
        s_edit.caret++;
        s_edit.anchor = s_edit.caret;   // collapse to caret after insert
        s_edit.bufferDirty = true;      // actual char typed → real edit
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

bool Editor_Inspector_HandleKey(HWND hwnd, WPARAM vk)
{
    if (s_edit.field == InspectorFieldId::None) return false;

    switch (vk) {
        case VK_RETURN:
            if (!InspectorCommitFocusedField(hwnd)) {
                // Invalid value → cancel per Q2's invalid-on-Enter rule
                // (caller doesn't get to keep typing on an invalid value).
                Editor_Inspector_CancelEdit();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return true;
        case VK_ESCAPE:
            Editor_Inspector_CancelEdit();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        case VK_TAB: {
            // Keep the value and move to the next (Shift: previous) field. The
            // commit can rebuild the panel, so focus lands after the next paint.
            const int dir = (GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1;
            const int n = (int)s_fieldHits.size();
            int at = -1;
            for (int i = 0; i < n; ++i)
                if (s_fieldHits[(size_t)i].field == s_edit.field &&
                    s_fieldHits[(size_t)i].gradRegion == s_edit.gradRegion &&
                    s_fieldHits[(size_t)i].gradAux == s_edit.gradStopIdx) { at = i; break; }
            for (int step = 1; at >= 0 && step <= n; ++step) {
                const auto& fh = s_fieldHits[(size_t)(((at + dir * step) % n + n) % n)];
                if (!InspectorIsTypedKind(fh.kind)) continue;
                s_pendingFocus = { fh.field, fh.gradRegion, fh.gradAux };
                break;
            }
            Editor_Inspector_FlushOnFocusChange(hwnd);
            return true;
        }
        case VK_UP:
        case VK_DOWN: {
            // Step a number: 1, or 10 with Shift; a tenth of that for 0-1 values.
            if (InspectorFieldIsTextual(s_edit.field)) return true;
            float v = 0.0f;
            if (!InspectorParseNumber(s_edit.buffer, v)) return true;
            float step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10.0f : 1.0f;
            if (InspectorFieldMax(s_edit.field) <= 1.0f) step *= 0.05f;
            v = std::clamp(v + (vk == VK_UP ? step : -step), 0.0f, InspectorFieldMax(s_edit.field));
            const std::wstring before = s_edit.buffer;
            s_edit.buffer = InspectorNumberText(v);
            s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
            s_edit.bufferDirty = true;
            if (!InspectorCommitFocusedField(hwnd)) {
                s_edit.buffer = before;
                s_edit.caret = s_edit.anchor = (int)before.size();
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        // Navigation/edit keys all clear primedForReplace — once the user moves the caret
        // or deletes a char, they're editing the existing value, not replacing it from
        // scratch.
        //
        // selection-aware shape, applied to every nav/edit case:
        //   • hasSel (anchor != caret): the "selection-replaces" branch runs first. For
        //     BACK/DELETE that means erase [selMin, selMax) and collapse. For
        //     arrow/Home/End without shift it means collapse to the appropriate edge.
        //   • no-sel, no-shift: the existing today's-behavior path preserved
        //     byte-identically (the safety argument); the anchor = caret collapse line
        //     after is a no-op when anchor was already caret.
        //   • shift: extend — move caret, leave anchor.
        case VK_BACK:
            s_edit.primedForReplace = false;
            if (s_edit.anchor != s_edit.caret) {
                const int lo = std::min(s_edit.anchor, s_edit.caret);
                const int hi = std::max(s_edit.anchor, s_edit.caret);
                s_edit.buffer.erase((size_t)lo, (size_t)(hi - lo));
                s_edit.caret  = lo;
                s_edit.anchor = lo;
                s_edit.bufferDirty = true;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (s_edit.caret > 0) {
                s_edit.buffer.erase((size_t)(s_edit.caret - 1), 1);
                s_edit.caret--;
                s_edit.anchor = s_edit.caret;
                s_edit.bufferDirty = true;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // BACKSPACE on empty buffer / caret=0 erases nothing — no
            // bufferDirty flip, matches the "no actual content mutation"
            // invariant.
            return true;
        case VK_DELETE:
            s_edit.primedForReplace = false;
            if (s_edit.anchor != s_edit.caret) {
                const int lo = std::min(s_edit.anchor, s_edit.caret);
                const int hi = std::max(s_edit.anchor, s_edit.caret);
                s_edit.buffer.erase((size_t)lo, (size_t)(hi - lo));
                s_edit.caret  = lo;
                s_edit.anchor = lo;
                s_edit.bufferDirty = true;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (s_edit.caret < (int)s_edit.buffer.size()) {
                s_edit.buffer.erase((size_t)s_edit.caret, 1);
                s_edit.anchor = s_edit.caret;
                s_edit.bufferDirty = true;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return true;
        case VK_LEFT: {
            s_edit.primedForReplace = false;
            const bool shift  = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool hasSel = s_edit.anchor != s_edit.caret;
            if (!shift && hasSel) {
                // Collapse to selection's left edge — standard arrow-
                // collapses-toward-direction behavior.
                const int lo = std::min(s_edit.anchor, s_edit.caret);
                s_edit.caret  = lo;
                s_edit.anchor = lo;
            } else {
                if (s_edit.caret > 0) s_edit.caret--;
                if (!shift) s_edit.anchor = s_edit.caret;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        case VK_RIGHT: {
            s_edit.primedForReplace = false;
            const bool shift  = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool hasSel = s_edit.anchor != s_edit.caret;
            if (!shift && hasSel) {
                const int hi = std::max(s_edit.anchor, s_edit.caret);
                s_edit.caret  = hi;
                s_edit.anchor = hi;
            } else {
                if (s_edit.caret < (int)s_edit.buffer.size()) s_edit.caret++;
                if (!shift) s_edit.anchor = s_edit.caret;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        case VK_HOME: {
            s_edit.primedForReplace = false;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            s_edit.caret = 0;
            if (!shift) s_edit.anchor = s_edit.caret;
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        case VK_END: {
            s_edit.primedForReplace = false;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            s_edit.caret = (int)s_edit.buffer.size();
            if (!shift) s_edit.anchor = s_edit.caret;
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        default: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (!ctrl) {
                // Keys that type a character belong to the text field, so
                // '[' ']' '\\' don't also change the selection. Function keys
                // still reach the editor.
                return InspectorFieldIsTextual(s_edit.field) && !(vk >= VK_F1 && vk <= VK_F24);
            }
            // Ctrl+A → select all. Dispatched to the inspector by main.cpp BEFORE any
            // editor-mode keys; no existing Ctrl+A binding exists, so this is the only
            // handler. WM_CHAR for Ctrl+A produces ch = '\x01' which HandleChar's `if (ch <
            // 32) return true;` consumes without acting on — no double-handling.
            if (vk == 'A') {
                s_edit.primedForReplace = false;
                s_edit.anchor = 0;
                s_edit.caret  = (int)s_edit.buffer.size();
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
            // Clipboard ops. Same dispatch priority as Ctrl+A: HandleKey first when
            // focused, no canvas binding to conflict with. WM_CHAR for each Ctrl-combo (ch
            // = 0x03 / 0x18 / 0x16) is consumed by HandleChar's `if (ch < 32) return true;`
            // — no double-handling.
            //
            // Selection convention:
            //   • Ctrl+C / Ctrl+X: no-op when no selection (don't auto-copy the whole field
            //     — standard text-field behavior; user can Ctrl+A first).
            //   • Ctrl+V: works without selection (paste at caret) AND with selection
            //     (replace [selMin, selMax)).
            // Paste filters through InspectorAcceptCharForField — the SAME predicate
            // HandleChar uses, so paste and typing accept identical chars. Numeric paste
            // strips letters; textual paste strips JSON-unsafe chars.
            if (vk == 'C' || vk == 'X') {
                if (s_edit.anchor != s_edit.caret) {
                    const int lo = std::min(s_edit.anchor, s_edit.caret);
                    const int hi = std::max(s_edit.anchor, s_edit.caret);
                    InspectorClipboardSet(hwnd,
                        s_edit.buffer.substr((size_t)lo,
                                              (size_t)(hi - lo)));
                    if (vk == 'X') {
                        s_edit.buffer.erase((size_t)lo,
                                            (size_t)(hi - lo));
                        s_edit.caret            = lo;
                        s_edit.anchor           = lo;
                        s_edit.primedForReplace = false;
                        s_edit.bufferDirty      = true;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    // Ctrl+C: copy-only, no buffer mutation → bufferDirty
                    // unchanged. Selection state is metadata, not content.
                }
                return true;
            }
            if (vk == 'V') {
                std::wstring pasted;
                if (!InspectorClipboardGet(hwnd, pasted)) return true;
                // Filter each char through the same predicate
                // HandleChar uses. Numeric paste of "abc" → "" → no-op
                // below; "1a2" → "12". Per-char filtering keeps
                // parseability honest with keystroke input (e.g.
                // "1.5.5" pastes through and rejects at commit, same
                // as typing it).
                std::wstring filtered;
                filtered.reserve(pasted.size());
                for (wchar_t c : pasted) {
                    if (InspectorAcceptCharForField(s_edit.field, c)) {
                        filtered.push_back(c);
                    }
                }
                if (filtered.empty()) return true;   // nothing to insert
                s_edit.primedForReplace = false;
                if (s_edit.anchor != s_edit.caret) {
                    const int lo = std::min(s_edit.anchor, s_edit.caret);
                    const int hi = std::max(s_edit.anchor, s_edit.caret);
                    s_edit.buffer.erase((size_t)lo,
                                        (size_t)(hi - lo));
                    s_edit.caret  = lo;
                    s_edit.anchor = lo;
                }
                const size_t room = InspectorFieldMaxLen(s_edit.field) -
                    std::min(InspectorFieldMaxLen(s_edit.field), s_edit.buffer.size());
                if (filtered.size() > room) filtered.resize(room);
                s_edit.buffer.insert((size_t)s_edit.caret, filtered);
                s_edit.caret  += (int)filtered.size();
                s_edit.anchor  = s_edit.caret;
                s_edit.bufferDirty = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
            // Unhandled Ctrl-combos (Ctrl+S, Ctrl+Z, etc.) fall through so the editor
            // router can claim them. The explicit flushes at those sites (main.cpp,
            // editor_input.cpp) handle the focused-field state before running their action.
            return false;
        }
    }
}

// chevron-down indicator shared by inspector dropdown / picker / preset-combo field
// rendering. The 4 consumer sites (drawEditableDropdown, Typography preset combo via
// showPresetChevron, font_family picker row, SyncGroup picker row) all painted the same
// Unicode "▾" glyph in g_fmtInspectorValue with th.inspectorKey color × fade. This helper
// consolidates the boilerplate (~4-line block × 4 sites → 1-line call × 4).
//
// Path C scope — explicitly NOT a general chevron primitive:
//   * Direction is fixed Down. The inspector section header chevron (which also switches to
//     ▸ when collapsed) uses TRAILING text-layout positioning and stays bespoke at
//     editor_inspector.cpp.
//   * Color is fixed to th.inspectorKey × fade. Other surfaces using chevrons (toolbar
//     profile selector, popup submenu, content panel) have different style families (Lucide
//     SVG, DrawLine vector) and stay bespoke at their own sites.
//
// Visual unification across surfaces is deferred to a future design slice where each
// surface's canonical style gets visual evaluation rather than primitive-by-default.
static void DrawInspectorChevron(const D2D1_RECT_F& slotRect,
                                  const EditorTheme& theme, float fade)
{
    D2D1_COLOR_F c = theme.inspectorKey;
    c.a *= fade;
    g_dynBrush->SetColor(c);
    g_rt->DrawTextW(L"▾", 1, g_fmtInspectorValue, slotRect, g_dynBrush);
}

// single labeled on/off toggle row, extracted from the drawEditableEffectsToggle lambda
// inside RenderInspectorPanel. Consumed by the three Effects.enabled toggle sites
// (BackgroundEnabled / OverlayEnabled / ShadowEnabled). Path C analog of
// DrawInspectorChevron: narrow inspector-scoped helper for the EffectsEnabledToggle widget
// family.
//
// MultiSelectRow (drawEditableMultiSelectRow at editor_inspector.cpp) has a different
// widget shape (24×20 letter cells with single-letter glyph inside) and is NOT consumed by
// this helper. Future slices may revisit MultiSelectRow's visual treatment if the design
// vocabulary stabilizes.
//
// Migration applied:
//   • Box dimension 14 → 16 via EditorSize::toggleBoxSize
//   • Label gap 6 → 8 via EditorSemantic::gapTight
//   • Corner radius 2.5 → 4 via EditorRadius::sm (pre-migration radius was 2.5f, not 3.0f
//     as spec implied; the audit surfaced the discrepancy and the migration target 4 is the
//     design system's EditorRadius::sm honest semantic)
//
// Deliberate visual change — NOT pixel-identical to the pre-extraction lambda. Verified at
// spot-check before commit.
static void DrawInspectorToggle(float& cy, float cyMax,
                                 float cx0, float cx1,
                                 const wchar_t* keyLabel,
                                 InspectorFieldId fieldId,
                                 bool checked,
                                 const std::wstring& currentZoneId,
                                 const EditorTheme& theme,
                                 float fade)
{
    if (cy + kInspectorRowH >= cyMax) return;

    // alphaScale inlined — the lambda of the same name inside
    // RenderInspectorPanel is not visible at file scope. Mathematically
    // identical: returns ColorF(c.r, c.g, c.b, c.a * k).
    auto alphaScale = [](const D2D1_COLOR_F& c, float k) -> D2D1_COLOR_F {
        return D2D1::ColorF(c.r, c.g, c.b, c.a * k);
    };

    const float cxW = cx1 - cx0;
    const float keyW = cxW * kInspectorLabelColRatio;

    g_dynBrush->SetColor(alphaScale(theme.inspectorKey, fade));
    g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                    g_fmtInspectorLabel,
                    D2D1_RECT_F{cx0, cy,
                                cx0 + keyW, cy + kInspectorFieldH},
                    g_dynBrush);

    const float valLeft = cx0 + keyW;
    const D2D1_RECT_F valRect = {valLeft, cy,
                                  cx1, cy + kInspectorFieldH};

    // Toggle box: 16×16 square (EditorSize::toggleBoxSize), vertically
    // centered in the 24-tall row gives 4px breathing top + bottom.
    // Filled accent when checked, outline-only when unchecked.
    const float boxTop = cy + (kInspectorFieldH - EditorSize::toggleBoxSize) * 0.5f;
    const D2D1_RECT_F boxRect = {valLeft, boxTop,
                                  valLeft + EditorSize::toggleBoxSize,
                                  boxTop + EditorSize::toggleBoxSize};
    const D2D1_ROUNDED_RECT boxRR = {boxRect, EditorRadius::sm, EditorRadius::sm};
    if (checked) {
        g_dynBrush->SetColor(alphaScale(theme.inspectorAccent, fade));
        g_rt->FillRoundedRectangle(boxRR, g_dynBrush);

        // Vector checkmark glyph (Lucide check polyline scaled to 12×12, centered in the
        // 16×16 box with 2px inset). Matches the DrawChevronDown precedent at
        // editor_content_panel.cpp for editor-chrome vector glyphs. Lucide SVG pipeline
        // rasterizes icons white at startup (PreprocessSvgForD2D Step 4); a Lucide bitmap
        // drawn here would be invisible against the white-foreground accent fill. Vector
        // polyline bypasses the SVG tinting question; promoting DrawIconGlyphGradient to a
        // public tinted-icon primitive is a separate architectural slice.
        //
        // Source polyline (Lucide check.svg): P1=(20,6) P2=(9,17) P3=(4,12) in 24×24
        // viewBox. Scale 0.5 → 12×12; +2px inset → 16×16 box.
        const float kCheckInset = 2.0f;
        const float left = boxRect.left + kCheckInset;
        const float top  = boxRect.top  + kCheckInset;
        const D2D1_POINT_2F p1 = { left + 10.0f, top + 3.0f  };  // (20,6) × 0.5
        const D2D1_POINT_2F p2 = { left + 4.5f,  top + 8.5f  };  // (9,17) × 0.5
        const D2D1_POINT_2F p3 = { left + 2.0f,  top + 6.0f  };  // (4,12) × 0.5
        g_dynBrush->SetColor(alphaScale(theme.canvasBg, fade));
        g_rt->DrawLine(p1, p2, g_dynBrush, 1.2f);
        g_rt->DrawLine(p2, p3, g_dynBrush, 1.2f);
    } else {
        D2D1_COLOR_F border = theme.inspectorKey;
        border.a *= 0.55f;
        g_dynBrush->SetColor(alphaScale(border, fade));
        g_rt->DrawRoundedRectangle(boxRR, g_dynBrush, 1.0f);
    }

    // State label adjacent to the box ("on" / "off") — gives the row a readable value at a
    // glance without forcing the user to parse the box fill state.
    const wchar_t* stateLabel = checked ? L"on" : L"off";
    D2D1_COLOR_F valCol = checked ? theme.inspectorValue : theme.inspectorKey;
    g_dynBrush->SetColor(alphaScale(valCol, fade));
    g_rt->DrawTextW(stateLabel, (UINT32)wcslen(stateLabel),
                    g_fmtInspectorValue,
                    D2D1_RECT_F{valLeft + EditorSize::toggleBoxSize
                                       + EditorSemantic::gapTight,
                                cy, cx1, cy + kInspectorFieldH},
                    g_dynBrush);

    s_fieldHits.push_back({
        valRect, fieldId,
        InspectorWidgetKind::EffectsEnabledToggle,
        g_activeProfileIdx, currentZoneId,
        std::wstring()
    });
    InspectorTraceFieldRect(fieldId, valRect,
                            g_activeProfileIdx, currentZoneId);
    cy += kInspectorRowH;
}

// ============================================================================
// Inspector panel body.
// ============================================================================
void RenderInspectorPanel(const DisplayProfile& p, float winW, float winH)
{
    if (!g_rt || !g_dynBrush || !g_fmtDebug ||
        !g_fmtInspectorHead || !g_fmtInspectorValue) return;
    if (g_inspectorOpenT <= 0.001f) return;

    const D2D1_RECT_F outer = Editor_InspectorRect(winW, winH);
    if (outer.right - outer.left < 8.0f) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(g_inspectorOpenT);

    // Reset published hit rects for this frame; the section framework
    // re-emits them as headers + editable fields render.
    s_headerHits.clear();
    s_fieldHits.clear();
    // The matrix-hit is a single optional entry (one grid section can render per inspector
    // frame), so present is reset to false here and re-set inside the GRID section render
    // if a grid container is selected.
    s_matrixHit.present = false;
    // Polish #6 — clear the font-row missing hint each frame; re-published
    // by the TYPOGRAPHY section render only when the row actually draws.
    // Without this, collapsing the section while hovering would leave the
    // hover handler latched onto a stale rect.
    s_lastFontRow = {};

    // Cubic-out fade on alpha so the panel materializes (not just slides).
    // Selection halo is one of multiple cinematic motion signatures in the
    // editor; the inspector matches that vocabulary.
    auto alphaScale = [&](const D2D1_COLOR_F& c, float k) -> D2D1_COLOR_F {
        return D2D1::ColorF(c.r, c.g, c.b, c.a * k);
    };

    // Base panel: glass-cockpit translucent. No corner radius — the panel is
    // a docked surface, not a pill. Slim left-edge accent hairline is the
    // canvas-facing affordance. Painted BEFORE the scroll clip so the
    // panel chrome is unaffected by scroll state.
    const D2D1_COLOR_F panelFill = alphaScale(th.inspectorPanel, fade);
    DrawEditorPanel(outer, panelFill, D2D1::ColorF(0, 0, 0, 0),
                    /*radius=*/0.0f);

    // Interior content rectangle (with side + top padding).
    const float cx0 = outer.left + kInspectorContentPadX;
    // cx1 reserves the scrollbar gutter (kInspectorScrollGutterTotal:
    // scrollbar + margin + breath). Always-on reservation prevents
    // content reflow when the scrollable threshold is crossed —
    // section headers, lozenges, labels, values all anchor to the
    // same cx1 whether the scrollbar is currently visible or hidden.
    const float cx1 = outer.right - kInspectorScrollGutterTotal;
    const float cxW = cx1 - cx0;
    const float innerTop    = outer.top    + kInspectorContentPadY;
    const float innerBottom = outer.bottom - kInspectorContentPadY;
    const float innerH      = std::max(0.0f, innerBottom - innerTop);

    // F34a start-of-frame clamp: scrollY clamps against LAST frame's contentH. self-heals
    // when the previous render shrank the content (e.g. a section collapsed) and scrollY is
    // now past the bottom.
    {
        const float maxScroll = std::max(0.0f, s_inspectorContentH - innerH);
        if (s_inspectorScrollY > maxScroll) s_inspectorScrollY = maxScroll;
        if (s_inspectorScrollY < 0.0f)      s_inspectorScrollY = 0.0f;
    }

    // F34a content clip: drawing past innerBottom is silently discarded. Replaces the
    // cyMax-based truncation that used to drop entire sections — content now renders
    // unconditionally; clip hides what doesn't fit. ALIASED clip (default) matches the rest
    // of the editor's pixel-grid posture.
    const D2D1_RECT_F contentClip = {outer.left,  innerTop,
                                      outer.right, innerBottom};
    g_rt->PushAxisAlignedClip(contentClip,
                              D2D1_ANTIALIAS_MODE_ALIASED);

    // F34a cursor offset by scrollY. cy advances normally inside the render lambdas;
    // subtracting scrollY at the start moves the entire content frame upward when scrolled.
    // Hit rects published against this offset cy automatically scroll with the content.
    float cy = innerTop - s_inspectorScrollY;
    // cyMax stays in scope for the existing truncation short-circuits, but it's now
    // effectively unbounded — D2D clip handles cutoff at the real panel boundary. The check
    // sites are kept as no-ops to keep F34a's diff narrow; F34b can clean them up.
    const float cyMax = std::numeric_limits<float>::max();

    // Reusable section primitives. Lambdas because they reference local
    // theme/fade/format state; no surface beyond this function.
    auto drawSeparator = [&]() {
        if (cy + 1.0f >= cyMax) return;
        g_dynBrush->SetColor(alphaScale(th.inspectorSeparator, fade));
        g_rt->FillRectangle({cx0, cy, cx1, cy + 1.0f}, g_dynBrush);
        cy += 1.0f + kInspectorSectionGapY;
    };
    auto drawValueLine = [&](const wchar_t* text, const D2D1_COLOR_F& col,
                             IDWriteTextFormat* fmt) {
        if (cy + kInspectorRowH >= cyMax) return;
        g_dynBrush->SetColor(alphaScale(col, fade));
        g_rt->DrawTextW(text, (UINT32)wcslen(text), fmt,
                        D2D1_RECT_F{cx0, cy, cx1, cy + kInspectorFieldH},
                        g_dynBrush);
        cy += kInspectorRowH;
    };
    auto drawKeyVal = [&](const wchar_t* key, const wchar_t* val) {
        if (cy + kInspectorRowH >= cyMax) return;
        const float keyW = cxW * kInspectorLabelColRatio;
        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(key, (UINT32)wcslen(key), g_fmtInspectorLabel,
                        D2D1_RECT_F{cx0, cy, cx0 + keyW, cy + kInspectorFieldH},
                        g_dynBrush);
        g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
        g_rt->DrawTextW(val, (UINT32)wcslen(val), g_fmtInspectorValue,
                        D2D1_RECT_F{cx0 + keyW, cy, cx1, cy + kInspectorFieldH},
                        g_dynBrush);
        cy += kInspectorRowH;
    };

    // Section-header primitive. Returns true iff the section's body should
    // render this frame (false ⇒ collapsed; caller skips the body lambda).
    // Always advances cy past the header row + 2 px of breathing room so
    // separator placement stays consistent between collapsed and expanded
    // states.
    //
    // showIndicator: render a small right-edge ● / ○ dot reflecting an
    // enabled / disabled state. Used by Effects sections (A1 refinement) to
    // surface the most important piece of state at a glance even when the
    // section body is empty. Always paints regardless of collapse state.
    auto drawSectionHeader = [&](const wchar_t* key,
                                 const wchar_t* displayName,
                                 bool collapsible,
                                 bool defaultCollapsed,
                                 bool showIndicator = false,
                                 bool indicatorOn   = false) -> bool {
        if (cy + kInspectorHeaderH >= cyMax) return false;

        const bool collapsed = collapsible &&
                               InspectorIsCollapsed(key, defaultCollapsed);
        const float headerTop = cy;

        // Right-edge strip layout relocate). Chevron now sits at the FAR RIGHT (was the far
        // left); when an indicator dot is also shown for this section (Effects sections
        // only — Background / Overlay / Shadow), the dot sits LEFT of the chevron with a
        // small gap so both glyphs coexist without overlap. cx1 is already gutter-aware
        // (kInspectorScrollGutterTotal reserved upstream), so positioning at cx1 respects
        // the scrollbar — neither glyph paints under the scrollbar track.
        //
        // Hit target is unchanged: the whole header row publishes one rect to s_headerHits
        // (further down), so clicking ANYWHERE on the row toggles. The chevron is a visual
        // affordance, not the hit target — moving it requires no hit-rect work.
        constexpr float kIndicatorW = 14.0f;
        const float chevronLeft = cx1 - kInspectorChevronW;   // [cx1-16, cx1]
        const float dotRight    = collapsible
                                    ? (chevronLeft - EditorSpacing::s4)
                                    : cx1;
        const float dotLeft     = dotRight - kIndicatorW;

        // Header text right boundary: reserve space for whichever
        // right-edge glyphs this header carries, plus a small breath
        // gap so the text never optically touches the affordance.
        float textRight = cx1;
        if (showIndicator) textRight = dotLeft - EditorSpacing::s4;
        else if (collapsible) textRight = chevronLeft - EditorSpacing::s4;

        const float headerLeft = cx0;
        g_dynBrush->SetColor(alphaScale(th.inspectorHeader, fade));
        // Design-system Header tier: SemiBold 11 + slight letterspacing
        // (uppercase comes from the call sites — the displayName literals
        // are already authored as ALL CAPS). Letterspacing applied via
        // CreateTextLayout + SetCharacterSpacing because IDWriteTextFormat
        // carries no transform. trailingSpacing = 0.5px adds a subtle
        // breath between glyphs; minimumAdvanceWidth = 0 leaves narrow
        // glyphs (I, l) unchanged.
        if (g_dw && g_fmtInspectorHeader) {
            IDWriteTextLayout* hl = nullptr;
            if (SUCCEEDED(g_dw->CreateTextLayout(
                    displayName, (UINT32)wcslen(displayName),
                    g_fmtInspectorHeader,
                    textRight - headerLeft, kInspectorHeaderH, &hl)) && hl)
            {
                IDWriteTextLayout1* hl1 = nullptr;
                if (SUCCEEDED(hl->QueryInterface(
                        __uuidof(IDWriteTextLayout1), (void**)&hl1)) && hl1)
                {
                    hl1->SetCharacterSpacing(
                        /*leadingSpacing*/ 0.0f,
                        /*trailingSpacing*/ 0.5f,
                        /*minimumAdvanceWidth*/ 0.0f,
                        DWRITE_TEXT_RANGE{0, (UINT32)wcslen(displayName)});
                    hl1->Release();
                }
                g_rt->DrawTextLayout({headerLeft, cy}, hl, g_dynBrush);
                hl->Release();
            }
        }

        if (showIndicator) {
            const wchar_t* dot = indicatorOn ? L"●" : L"○";
            const D2D1_COLOR_F& dotCol = indicatorOn
                                          ? th.inspectorAccent
                                          : th.inspectorKey;
            g_dynBrush->SetColor(alphaScale(dotCol, fade));
            g_rt->DrawTextW(dot, 1, g_fmtInspectorValue,
                            D2D1_RECT_F{dotLeft, cy,
                                        dotRight, cy + kInspectorHeaderH},
                            g_dynBrush);
        }

        // Chevron — far right. TRAILING text alignment via a per-call
        // IDWriteTextLayout so the glyph sits flush near the right edge
        // of its slot rather than at the LEADING (left) position the
        // shared g_fmtInspectorValue format would otherwise produce.
        // ~9 layouts per frame is negligible against the inspector's
        // existing per-frame layout work (header text, every field).
        if (collapsible) {
            const wchar_t* chev = collapsed ? L"▸" : L"▾";
            g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
            if (g_dw && g_fmtInspectorValue) {
                IDWriteTextLayout* cl = nullptr;
                if (SUCCEEDED(g_dw->CreateTextLayout(
                        chev, 1, g_fmtInspectorValue,
                        kInspectorChevronW, kInspectorHeaderH, &cl)) && cl)
                {
                    cl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    g_rt->DrawTextLayout({chevronLeft, cy}, cl, g_dynBrush);
                    cl->Release();
                }
            }
        }

        if (collapsible) {
            // Generous click target: the whole header row (chevron + label), not just the
            // chevron glyph.
            const D2D1_RECT_F headerRect = {cx0, headerTop,
                                             cx1, headerTop + kInspectorHeaderH};
            s_headerHits.push_back({headerRect, key, defaultCollapsed});
            // F33-3/4 harness adoption: emit a header-rect trace line so
            // scenario scripts can locate collapsible section headers by
            // their stable internal key (mirrors InspectorTraceFieldRect's
            // role for editable fields). Hot path: per-visible-header
            // per-frame; suppressed entirely when the trace channel is off.
            if (Editor_InspectorTraceEnabled()) {
                wchar_t tb[256];
                _snwprintf_s(tb, _TRUNCATE,
                    L"[inspector] header-rect key=%ls collapsed=%d "
                    L"x=%d y=%d w=%d h=%d\n",
                    key,
                    (int)collapsed,
                    (int)headerRect.left, (int)headerRect.top,
                    (int)(headerRect.right - headerRect.left),
                    (int)(headerRect.bottom - headerRect.top));
                Editor_InspectorTrace(tb);
            }
        }

        // Header-to-content gap (foundation slice refinement): EditorSemantic::gapTight (8)
        // below the header before the first field/row so the header gets breathing room on
        // both sides — above is kInspectorSectionGapY (s16) via drawSeparator, below is
        // gapTight. Previously 2px, which stuck the header to its first field.
        cy += kInspectorHeaderH + EditorSemantic::gapTight;
        return !collapsed;
    };

    // Focused-state visual for an inspector input field — shared by the
    // drawEditable{Text,Num,NullableNum}Field lambdas below so future field-render changes
    // (bg, border, caret, scroll, clip) touch one spot. Replaces the
    // splice-a-pipe-into-the-buffer fake-caret with proper DirectWrite measurement.
    //
    // Renders:
    //   • brighter bg fill + accent border (visual chrome of focused state).
    //   • s_edit.buffer via IDWriteTextLayout + DrawTextLayout, scrolled horizontally by
    //     s_edit.scrollX so the caret stays inside the value cell.
    //   • 1-px vertical caret line via FillRectangle at the measured HitTestTextPosition x
    //     — zero-width, displaces no glyphs.
    //   • PushAxisAlignedClip on a 1-px-inset rect so text never overdraws the border and
    //     scrolled-out text never bleeds past the field edge.
    //
    // Side effect: updates s_edit.scrollX per the caret-follows rule (caret off left edge →
    // scroll left; caret off right edge → scroll right; clamped to [0, max(0, textW -
    // interiorW)]).
    //
    // Pattern mirrors editor_chrome.cpp — raw IDWriteTextLayout* with explicit Release. One
    // layout per frame for the at-most-one focused field; no caching needed. Straight-line
    // block between push/pop, no early returns → F40-class clip-leak can't happen here.
    // Shared field-lozenge background — the foundational visual token every focusable field
    // inherits. Two orthogonal axes:
    //   STATE (st)       : Disabled / EnabledInherited / EnabledSet
    //   FOCUS (focused)  : independent bool — pulses gradBot regardless of
    //                      shine, so a focused-inherited field still
    //                      visibly breathes (fill carries the focus signal
    //                      when no Layer B is drawn).
    // Render-only; touches no hit rect, commit path, focus state, or text positioning.
    // Per-call create+release for the two gradient brushes — ~6-20 fields × thin strokes
    // per frame is well under perf budget; cache deferred unless frame_perf flags it.
    // P2-S1: the recessed-lozenge background painter is now the free function
    // Editor_Field_DrawBackground (editor_field.{h,cpp}); this thin lambda forwards the
    // captured `fade` so the ~6 call sites stay unchanged. The gradient editor (and the
    // font picker, later) call the free function directly. Render output is byte-identical
    // to the former inline body.
    auto drawFieldBackground = [&](const D2D1_RECT_F& rect,
                                   InspectorFieldVisualState st,
                                   bool focused) {
        Editor_Field_DrawBackground(rect, st, focused, fade);
    };

    // hasShine: whether the focused field has a committed value (drives Layer B). Inherited
    // focused fields pass false — they pulse via gradBot but show no top highlight (the
    // visual "no value yet" signal stays consistent across the inherited resting state).
    //
    // prefixInsetL: extra inset added to interiorL (and subtracted from interiorW) for
    // prefix-mode fields. Non-prefix callers omit the parameter (default 0). Prefix callers
    // pass kFieldPrefixSlotW; the value-text origin then lands past the prefix slot, caret
    // + selection rects render in the value region, and the s_focusedFieldIsPrefix
    // companion is set so drag-select routes to the prefix hit-test variant. Path 2 + 4 of
    // the all-paths-must-agree invariant (focused-draw text/caret/selection + interiorW
    // math).
    //
    // rightInsetW: mirror of prefixInsetL on the right side. Reserves space at
    // valRect.right so the text/caret area shrinks but the LOZENGE BG still fills the full
    // valRect (the chevron glyph sits visually inside the lozenge edge, drawn separately by
    // the caller AFTER the focused box paints). Default 0 → no right-side reservation →
    // existing callers unchanged.
    auto drawFocusedFieldBox = [&](const D2D1_RECT_F& valRect,
                                    bool hasShine,
                                    float prefixInsetL = 0.0f,
                                    float rightInsetW  = 0.0f) {
        // publish the focused-field rect for HandleMouseMove's drag-select hit-test.
        // Unconditional — called whenever a field is focused; the slice-1 lesson
        // explicitly: don't gate publish by sub-state. Companion s_focusedFieldIsPrefix
        // tracks whether the focused field is prefix-mode so the drag-select handler picks
        // the right hit-test variant.
        s_focusedFieldRect     = valRect;
        // s_focusedFieldIsPrefix retired. The drag-select path (HandleMouseMove) now
        // resolves the prefix offset from s_edit.field via InspectorFieldValueOriginX, so
        // the companion flag has no consumers.

        drawFieldBackground(valRect,
                            hasShine ? InspectorFieldVisualState::EnabledSet
                                     : InspectorFieldVisualState::EnabledInherited,
                            /*focused*/ true);

        if (!g_dw || !g_fmtInspectorValue) return;

        // interiorL via the unified origin function (InspectorFieldValueOriginX consumes
        // the same InspectorPrefixValueOffsetW source the hit-test uses). prefixInsetL is
        // preserved as a parameter for back-compat with any caller-side override but only
        // consulted as a safety fallback when s_edit.field reports None; in steady state
        // the field-driven path is the one source of truth.
        const float pad       = kInsFieldTextPadX;
        const float interiorL = (s_edit.field != InspectorFieldId::None)
            ? InspectorFieldValueOriginX(s_edit.field, valRect)
            : (valRect.left + pad + prefixInsetL);
        const float interiorR = valRect.right - pad - rightInsetW;
        const float interiorW = std::max(0.0f, interiorR - interiorL);
        const float rowH      = valRect.bottom - valRect.top;

        // consume the cached focused-field layout (built lazily by
        // InspectorEnsureFocusedLayout from s_edit.buffer with SetTypography(g_typoTnum)
        // applied). The SAME object is read by the hit-test resolver, so the layouts agree
        // by construction. No per-paint allocation; no Release at the end (lifetime owned
        // by s_edit / InspectorCancelEdit).
        IDWriteTextLayout* layout = InspectorEnsureFocusedLayout();
        if (!layout) return;

        // Caret-x in layout space. textPosition = s_edit.caret,
        // isTrailingHit = FALSE gives "caret-before-char-N" semantics
        // matching how HandleChar inserts at the index. Caret at end
        // (caret == buffer.size()) returns past-the-end x natively.
        FLOAT caretX = 0.0f, caretY = 0.0f;
        DWRITE_HIT_TEST_METRICS hitM{};
        layout->HitTestTextPosition((UINT32)s_edit.caret, FALSE,
                                     &caretX, &caretY, &hitM);

        DWRITE_TEXT_METRICS textM{};
        layout->GetMetrics(&textM);
        const float textW = textM.widthIncludingTrailingWhitespace;

        // Caret-follows scroll-to-caret. Post-block invariant: the caret
        // screen-x (= interiorL + caretX - scrollX) sits inside
        // [interiorL, interiorR].
        if (caretX - s_edit.scrollX < 0.0f)
            s_edit.scrollX = caretX;
        if (caretX - s_edit.scrollX > interiorW)
            s_edit.scrollX = caretX - interiorW;

        // Clamp: never scroll past start, never scroll beyond end-of-text.
        // When text fits entirely (textW <= interiorW), maxScroll = 0 →
        // scrollX clamps to 0 (leftmost view).
        const float maxScroll = std::max(0.0f, textW - interiorW);
        if (s_edit.scrollX < 0.0f)      s_edit.scrollX = 0.0f;
        if (s_edit.scrollX > maxScroll) s_edit.scrollX = maxScroll;

        // 1-px inset clip — keeps the accent border crisp (text never overdraws it) and
        // prevents scrolled-out text from bleeding past the field edge.
        //
        // Prefix mode (path 5 of the all-paths-must-agree invariant — discovered shipped):
        // when prefixInsetL > 0, the clip's LEFT edge moves to interiorL (= valRect.left +
        // pad + prefixInsetL = the value-text origin). This prevents scrolled value glyphs
        // from painting INTO the prefix slot. Without this narrowing, a long value scrolled
        // to a high scrollX would draw its leading glyphs at x positions within the prefix
        // slot area [valRect.left + pad .. interiorL]; the prefix glyph drawn over them
        // after this lambda returns would only partially obscure the bright white value
        // bleed, reading as a broken/disappearing prefix to the user. Clipping the value at
        // interiorL keeps the prefix slot pristine for the post-pop prefix paint.
        //
        // Non-prefix mode (prefixInsetL == 0): preserves the existing +1.0f border-buffer
        // behavior. The value's origin is at valRect.left + pad = valRect.left + 8, and the
        // +1 clip allows up to 7 px of bleed into the rounded-corner buffer area — the
        // intended "value fills the lozenge to the corner-radius edge" behavior carried
        // over from the foundation slice.
        const float clipLeft = (prefixInsetL > 0.0f)
                                 ? interiorL
                                 : (valRect.left + 1.0f);
        // Symmetric to the prefix clipLeft narrowing: when a right-side inset is reserved,
        // the clip's RIGHT edge narrows so scrolled value glyphs don't paint INTO the
        // chevron area. Non-combo mode (rightInsetW == 0) preserves the existing
        // valRect.right - 1 border-buffer behavior unchanged.
        const float clipRight = (rightInsetW > 0.0f)
                                  ? interiorR
                                  : (valRect.right - 1.0f);
        const D2D1_RECT_F clipRect = {
            clipLeft, valRect.top    + 1.0f,
            clipRight, valRect.bottom - 1.0f
        };
        g_rt->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        // selection highlight. Painted BEFORE the text so glyphs render on top of the fill.
        // HitTestTextRange returns one rect for our single-line single-script case
        // (defensive 4-rect buffer covers script segmentation that won't happen for ASCII
        // numeric / role strings, but the cost is one stack array). The same clipRect that
        // gates text scroll also clips an off-screen portion of the selection — no extra
        // clip work.
        if (s_edit.anchor != s_edit.caret) {
            const UINT32 selStart = (UINT32)std::min(s_edit.anchor,
                                                     s_edit.caret);
            const UINT32 selLen   = (UINT32)(std::max(s_edit.anchor,
                                                     s_edit.caret) -
                                              (int)selStart);
            DWRITE_HIT_TEST_METRICS selRects[4]{};
            UINT32 actualCount = 0;
            layout->HitTestTextRange(selStart, selLen, 0.0f, 0.0f,
                                      selRects, 4, &actualCount);
            D2D1_COLOR_F selFill = th.inspectorAccent;
            selFill.a *= 0.35f;
            g_dynBrush->SetColor(alphaScale(selFill, fade));
            for (UINT32 i = 0; i < actualCount && i < 4; ++i) {
                const D2D1_RECT_F r = {
                    interiorL + selRects[i].left  - s_edit.scrollX,
                    valRect.top    + 2.0f,
                    interiorL + selRects[i].left +
                                 selRects[i].width - s_edit.scrollX,
                    valRect.bottom - 2.0f
                };
                g_rt->FillRectangle(r, g_dynBrush);
            }
        }

        g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
        g_rt->DrawTextLayout(
            D2D1::Point2F(interiorL - s_edit.scrollX, valRect.top),
            layout, g_dynBrush);

        // Caret drawn AFTER text so a glyph-coincident caret (e.g. "8|0")
        // stays visible on top of any glyph extents. Geometry: cap-height
        // centered (kInsCaretInsetY top + bottom), kCaretWidth wide. The
        // bar's color is pure-white base modulated by a counter-phase
        // brightness pulse — bright when the bg pulse is dim, never below
        // caretBreathFloor. Same g_animTime + caretBreathRate as
        // drawFieldBackground's pulseScale (caretBreathRate ALIASES
        // focusPulseRate by construction in editor_design_system.h), with
        // (1 + cos θ) instead of (1 − cos θ) so the two are phase-locked
        // in opposition. Caret x / index / hit-test / selection logic
        // unchanged.
        const float caretAbsX = interiorL + caretX - s_edit.scrollX;
        const float caretT     =
            0.5f * (1.0f + cosf((float)g_animTime * EditorTiming::caretBreathRate));
        const float caretScale =
            EditorTiming::caretBreathFloor
          + (1.0f - EditorTiming::caretBreathFloor) * caretT;
        D2D1_COLOR_F caretCol = {1.0f, 1.0f, 1.0f, caretScale};
        g_dynBrush->SetColor(alphaScale(caretCol, fade));
        const D2D1_RECT_F caretRect = {
            caretAbsX,                valRect.top    + kInsCaretInsetY,
            caretAbsX + kCaretWidth,  valRect.bottom - kInsCaretInsetY
        };
        g_rt->FillRectangle(caretRect, g_dynBrush);

        g_rt->PopAxisAlignedClip();
        // layout is cached by s_edit, NOT owned here; released by InspectorCancelEdit / on
        // next buffer mismatch inside InspectorEnsureFocusedLayout.
    };

    // 5b-1 / 5b-2: render an editable text field row. Same focus
    // vocabulary as drawEditableNumField (inset background + accent border
    // + buffer text + caret when focused), but the buffer is free-text —
    // no numeric parse at edit time. Commit-time validation lives in
    // InspectorCommitFocusedField. `displayValue` is what renders when
    // the field is NOT focused; placeholder displays at reduced alpha for
    // empty-but-defaulted values (e.g., id="" → "(inherits role)").
    //
    // currentZoneId is captured into the published hit's identity so
    // click-to-focus pins the right zone even when selection changes
    // between publish and click (defensive — selection clears on flush).
    auto drawEditableTextField = [&](const wchar_t* keyLabel,
                                     InspectorFieldId fieldId,
                                     const std::wstring& displayValue,
                                     const wchar_t* emptyPlaceholder,
                                     const std::wstring& currentZoneId) {
        if (cy + kInspectorRowH >= cyMax) return;
        const float keyW = cxW * kInspectorLabelColRatio;

        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel,
                        D2D1_RECT_F{cx0, cy,
                                    cx0 + keyW, cy + kInspectorFieldH},
                        g_dynBrush);

        const float valLeft = cx0 + keyW;
        const D2D1_RECT_F valRect = {valLeft, cy, cx1, cy + kInspectorFieldH};

        const bool isFocused = s_edit.field == fieldId &&
                               s_edit.profileIdx == g_activeProfileIdx &&
                               s_edit.zoneId == currentZoneId;

        // hasShine: text field has a committed value iff displayValue is
        // non-empty. Empty → showing placeholder ("(inherits role)") →
        // inherited → no shine even when focused. The PULSE still draws
        // via fill modulation so focus is visible.
        const bool hasShine = !displayValue.empty();
        if (isFocused) {
            drawFocusedFieldBox(valRect, hasShine);
        } else {
            // Lozenge background sits BENEATH the existing text draw —
            // text rect, text position, and text color are unchanged.
            drawFieldBackground(valRect,
                                hasShine
                                  ? InspectorFieldVisualState::EnabledSet
                                  : InspectorFieldVisualState::EnabledInherited,
                                /*focused*/ false);
            const bool isEmpty = displayValue.empty();
            const wchar_t* shown = isEmpty
                                     ? emptyPlaceholder
                                     : displayValue.c_str();
            D2D1_COLOR_F valCol = isEmpty ? th.inspectorKey
                                           : th.inspectorValue;
            g_dynBrush->SetColor(alphaScale(valCol, fade));
            // moved from DrawTextW (which builds an internal layout WITHOUT SetTypography)
            // to the explicit-layout shape with SetTypography(g_typoTnum). Tnum parity with
            // the focused-draw + hit-test sides, so click coords against the unfocused
            // rendering land on the same glyphs the hit-test computes against. interiorL
            // via the unified origin function.
            const UINT32 textLen = (UINT32)wcslen(shown);
            if (g_dw && g_fmtInspectorValue && textLen > 0) {
                IDWriteTextLayout* tl = nullptr;
                if (SUCCEEDED(g_dw->CreateTextLayout(
                        shown, textLen, g_fmtInspectorValue,
                        valRect.right - valRect.left - kInsFieldTextPadX,
                        valRect.bottom - valRect.top, &tl)) && tl)
                {
                    if (g_typoTnum) {
                        tl->SetTypography(g_typoTnum,
                            DWRITE_TEXT_RANGE{0, textLen});
                    }
                    g_rt->DrawTextLayout(
                        {InspectorFieldValueOriginX(fieldId, valRect),
                         valRect.top},
                        tl, g_dynBrush);
                    tl->Release();
                }
            }
        }

        // Publish hit rect REGARDLESS of focus state. Without this, a re-click on the
        // focused field finds no match in s_fieldHits, HandleClick falls through, and the
        // caller panel-swallows the click — so click-to-position-caret never reaches the
        // hit-test.
        s_fieldHits.push_back({
            valRect, fieldId,
            InspectorWidgetKind::FocusableText,
            g_activeProfileIdx, currentZoneId,
            displayValue
        });
        InspectorTraceFieldRect(fieldId, valRect,
                                g_activeProfileIdx, currentZoneId);

        // 5b-2 rejection-flash overlay. Renders independently of focus —
        // the flash is set AFTER focus clears (rejected commit calls
        // CancelEdit). Paint a red border at fading alpha based on elapsed
        // time; the WM_TIMER hook clears the state at expiry.
        if (s_flash.field == fieldId &&
            s_flash.profileIdx == g_activeProfileIdx &&
            s_flash.zoneId == currentZoneId)
        {
            const double elapsed = g_animTime - s_flash.startT;
            if (elapsed >= 0.0 && elapsed < kInspectorFlashDurationSec) {
                const float t = (float)(elapsed / kInspectorFlashDurationSec);
                D2D1_COLOR_F flashCol = s_flash.color;
                flashCol.a *= (1.0f - t) * fade;
                g_dynBrush->SetColor(flashCol);
                g_rt->DrawRectangle(valRect, g_dynBrush, 1.5f);
            }
        }
        cy += kInspectorRowH;
    };

    // 5a-4 (hoisted in 5b-4): editable Number widget. Renders the value as plain text when
    // not focused, or as an inset box with caret-at-end when focused. Disabled fields
    // render at reduced alpha; click rect is NOT published for disabled fields (clicking
    // does nothing — the adjacent rationale tells the user why).
    //
    // `currentZoneId` is the identity captured into the published hit; used by the click
    // handler's identity-pinning during focus. Geometry call sites pass `sd.zoneId`;
    // Render/Typography call sites pass the same.
    auto drawEditableNumField = [&](const wchar_t* keyLabel,
                                    InspectorFieldId fieldId,
                                    bool enabled,
                                    float currentValue,
                                    const std::wstring& currentZoneId) {
        if (cy + kInspectorRowH >= cyMax) return;
        const float keyW = cxW * kInspectorLabelColRatio;

        D2D1_COLOR_F keyCol = th.inspectorKey;
        if (!enabled) keyCol.a *= 0.5f;
        g_dynBrush->SetColor(alphaScale(keyCol, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel,
                        D2D1_RECT_F{cx0, cy,
                                    cx0 + keyW, cy + kInspectorFieldH},
                        g_dynBrush);

        const float valLeft = cx0 + keyW;
        const D2D1_RECT_F valRect = {valLeft, cy,
                                      cx1, cy + kInspectorFieldH};

        const bool isFocused = enabled &&
                               s_edit.field == fieldId &&
                               s_edit.profileIdx == g_activeProfileIdx &&
                               s_edit.zoneId == currentZoneId;

        // Hoisted so the publish below sees it whether focused or not.
        // The seed value (used by InspectorEnterFieldEdit on ENTRY/SWITCH
        // clicks) is the formatted current value either way.
        wchar_t buf[32];
        InspectorFormatNumber(currentValue, buf, 32);

        // Numeric fields always SHOW a real value (the solver-resolved
        // dimension is itself a value), so EnabledSet whenever enabled.
        // hasShine semantically maps to "field has a value the user can
        // read" — true for all enabled numeric fields. Disabled stays
        // Disabled (no shine, no pulse).
        if (isFocused) {
            drawFocusedFieldBox(valRect, /*hasShine*/ true);
        } else {
            // Lozenge background — Disabled vs EnabledSet per the
            // `enabled` parameter (same gate the value-text alpha already
            // honors). Drawn beneath the text; text rect/position/color
            // unchanged.
            drawFieldBackground(valRect,
                                enabled
                                  ? InspectorFieldVisualState::EnabledSet
                                  : InspectorFieldVisualState::Disabled,
                                /*focused*/ false);
            D2D1_COLOR_F valCol = th.inspectorValue;
            if (!enabled) valCol.a *= 0.5f;
            g_dynBrush->SetColor(alphaScale(valCol, fade));
            // Layout + g_typoTnum so the numeric digits render with
            // tabular metrics — Size/Position rows stacked vertically
            // stay column-aligned regardless of which digits they
            // contain. DrawTextW would have used proportional figures
            // (Geist's default), which causes subtle right-edge jitter
            // on a column of mixed 1s/8s.
            const UINT32 bufLen = (UINT32)wcslen(buf);
            IDWriteTextLayout* numLayout = nullptr;
            if (g_dw && g_fmtInspectorValue && bufLen > 0 &&
                SUCCEEDED(g_dw->CreateTextLayout(
                    buf, bufLen, g_fmtInspectorValue,
                    valRect.right - valRect.left - kInsFieldTextPadX,
                    valRect.bottom - valRect.top, &numLayout))
                && numLayout)
            {
                if (g_typoTnum) {
                    numLayout->SetTypography(g_typoTnum,
                                              DWRITE_TEXT_RANGE{0, bufLen});
                }
                // kInsFieldTextPadX — shared text inset (path 1 of 3).
                g_rt->DrawTextLayout(
                    {valRect.left + kInsFieldTextPadX, valRect.top},
                    numLayout, g_dynBrush);
                numLayout->Release();
            }
        }

        // Publish hit rect REGARDLESS of focus state, so re-clicking the
        // focused field reaches HandleClick's hit-test (without this it
        // panel-swallows). The enabled gate is preserved — disabled
        // fields still publish nothing (a disabled field can't be
        // focused per the isFocused predicate above, so this also leaves
        // the disabled-rendered-as-text behavior unchanged).
        if (enabled) {
            s_fieldHits.push_back({
                valRect, fieldId,
                InspectorWidgetKind::FocusableNumber,
                g_activeProfileIdx, currentZoneId,
                std::wstring(buf)
            });
            InspectorTraceFieldRect(fieldId, valRect,
                                    g_activeProfileIdx, currentZoneId);
        }
        cy += kInspectorRowH;
    };

    // prefix-inside-field editable Number widget. Same focus / state / pulse / shine / tnum
    // vocabulary as drawEditableNumField, but the label glyph (X/Y/W/H) renders INSIDE the
    // lozenge as a fixed-width prefix instead of in the separate label column. The editable
    // value region starts AFTER the prefix slot.
    //
    // Half-width: caller supplies the lozenge rect (lozRect) — the paired-row driver
    // (drawPairedPrefixRow) does the halfW math so two prefix fields share one row. No `cy
    // += kInspectorRowH` here: the paired-row driver advances cy ONCE per pair (both halves
    // share the row pitch).
    //
    // LOAD-BEARING — the COMBINED offset (kFieldPrefixSlotW + InspectorPrefixGap(fieldId))
    // appears in the four x-position paths inside this lambda:
    //   path 1 unfocused draw origin   : lozRect.left + kInsFieldTextPadX + offsetW
    //   path 2 focused draw            : drawFocusedFieldBox(..., offsetW)
    //   path 4 maxwidth (unfocused)    : valW - kInsFieldTextPadX - offsetW
    //   (path 3 = InspectorHitTestClickToCaretPrefix, routed via
    //    InspectorPrefixValueOffsetW in HandleClick + HandleMouseMove —
    //    SAME math, just looked up per-field from outside the lambda.)
    //   path 5 = clip in drawFocusedFieldBox auto-follows path 2.
    // If any one path drops the gap (or uses the wrong per-field gap), clicks / caret /
    // selection land offset by the per-field delta. The prefix RENDER slot still uses the
    // bare kFieldPrefixSlotW so the TRAILING-aligned glyph hugs the slot's right edge, with
    // the gap as unclickable dead space between the slot and the value. Optional
    // `iconBasename` swaps the prefix-text glyph for a cached SVG icon (right-aligned in
    // the slot, dim opacity to match the inspectorKey prefix-text tone). Cache miss → falls
    // back to the wchar_t prefixGlyph silently, so a deploy-time asset miss never breaks
    // the inspector visually.
    //
    // Optional `valueSuffix` is appended to the formatted value (e.g. " px row" on row-gap
    // so the unfocused display reads "4px row"). Append happens in the UNFOCUSED render
    // path only — the focused input shows the raw editable buffer (suffix is display-only
    // and would be ambiguous mid-typing).
    auto drawEditableNumFieldPrefix = [&](const wchar_t* prefixGlyph,
                                           InspectorFieldId fieldId,
                                           bool enabled,
                                           float currentValue,
                                           const D2D1_RECT_F& lozRect,
                                           const std::wstring& currentZoneId,
                                           const wchar_t* iconBasename = nullptr,
                                           const wchar_t* valueSuffix  = nullptr) {
        const bool isFocused = enabled &&
                               s_edit.field == fieldId &&
                               s_edit.profileIdx == g_activeProfileIdx &&
                               s_edit.zoneId == currentZoneId;

        // Two display strings:
        //   • numStr — raw integer value, used by the hit-rect publish
        //     (which seeds the editable buffer on focus). NEVER carries
        //     the suffix — the editor mid-typing only sees raw digits.
        //   • buf    — numStr + optional unit/axis suffix, used by the
        //     unfocused render. Suffix is display-only.
        wchar_t numStr[32];
        InspectorFormatNumber(currentValue, numStr, 32);
        wchar_t buf[48];
        if (valueSuffix && !isFocused) {
            _snwprintf_s(buf, _TRUNCATE, L"%ls%ls", numStr, valueSuffix);
        } else {
            wcscpy_s(buf, numStr);
        }

        // DRAW ORDER (consistent in both focused and unfocused states):
        //   1. Lozenge background (full interior — fills the prefix slot
        //      area as part of the lozenge composite).
        //   2. Value text (scrolled when focused, clipped to the value
        //      region; static when unfocused, origin past the prefix
        //      slot). The value text is the LAYER THAT MAY SCROLL.
        //   3. Prefix glyph — pinned in its FIXED slot, drawn LAST, on
        //      top of everything. NEVER inside any scroll transform or
        //      clip; sees lozRect.left + kInsFieldTextPadX as its
        //      origin regardless of value scrollX.
        //
        // The focused path defers steps 1+2 to drawFocusedFieldBox, then
        // step 3 runs after that lambda returns (clip already popped).
        // The unfocused path runs all three steps inline, with the prefix
        // last for the same prefix-on-top invariant.

        // Combined offset for the value text (all five facets):
        // slotW + per-field gap. The slot itself stays at slotW for
        // the prefix RENDER (so the TRAILING-aligned glyph hugs the
        // slot's right edge); the gap is unclickable dead space
        // between the slot and the value text. Per-field gap looked
        // up via InspectorPrefixGap — numeric returns 4, text returns
        // 12; this lambda only ever runs for the numeric four, but
        // the helper keeps gap policy in one place.
        const float kPrefixValueOffsetW =
            kFieldPrefixSlotW + InspectorPrefixGap(fieldId);

        // Step 1+2 (focused) or step 1 (unfocused).
        if (isFocused) {
            drawFocusedFieldBox(lozRect, /*hasShine*/ true,
                                /*prefixInsetL*/ kPrefixValueOffsetW);
        } else {
            drawFieldBackground(lozRect,
                                enabled
                                  ? InspectorFieldVisualState::EnabledSet
                                  : InspectorFieldVisualState::Disabled,
                                /*focused*/ false);

            // Step 2 (unfocused): value text. Origin and max-width both
            // account for the prefix slot + gap (paths 1 + 4 of the
            // all-paths-must-agree invariant). Drawn BEFORE the prefix
            // so the prefix paints on top — same layering as focused.
            D2D1_COLOR_F valCol = th.inspectorValue;
            if (!enabled) valCol.a *= 0.5f;
            g_dynBrush->SetColor(alphaScale(valCol, fade));
            const UINT32 bufLen = (UINT32)wcslen(buf);
            const float valW    = lozRect.right - lozRect.left;
            const float layoutMaxW = std::max(
                0.0f, valW - kInsFieldTextPadX - kPrefixValueOffsetW);
            IDWriteTextLayout* numLayout = nullptr;
            if (g_dw && g_fmtInspectorValue && bufLen > 0 &&
                SUCCEEDED(g_dw->CreateTextLayout(
                    buf, bufLen, g_fmtInspectorValue,
                    layoutMaxW,
                    lozRect.bottom - lozRect.top, &numLayout))
                && numLayout)
            {
                if (g_typoTnum) {
                    numLayout->SetTypography(g_typoTnum,
                                              DWRITE_TEXT_RANGE{0, bufLen});
                }
                g_rt->DrawTextLayout(
                    {lozRect.left + kInsFieldTextPadX + kPrefixValueOffsetW,
                     lozRect.top},
                    numLayout, g_dynBrush);
                numLayout->Release();
            }
        }

        // Step 3 (both states): prefix glyph or icon — pinned at
        // lozRect.left + kInsFieldTextPadX, drawn UNCLIPPED and ON TOP
        // of the value. Slot rect stays at the bare kFieldPrefixSlotW
        // — the gap to the value is OUTSIDE the slot, not part of it.
        //
        // Branch on iconBasename:
        //   • basename + cached bitmap → draw 12-px icon centered
        //     vertically in the slot, RIGHT-aligned to the slot's
        //     right edge (mirrors the text path's trailing alignment).
        //     Opacity matches the inspectorKey alpha so the icon reads
        //     at the same visual weight as the text glyph it replaces.
        //   • basename + cache miss → fall through to the text path
        //     (silent — same fallback discipline as the toolbar icons).
        //   • no basename → text path (ExtraBold 13 via
        //     g_fmtInspectorPrefix, th.inspectorKey color).
        const D2D1_RECT_F prefixRect = {
            lozRect.left + kInsFieldTextPadX, lozRect.top,
            lozRect.left + kInsFieldTextPadX + kFieldPrefixSlotW,
            lozRect.bottom
        };
        // per-context lookup with lazy upload-on-miss.
        ID2D1Bitmap* iconBmp = nullptr;
        if (iconBasename) {
            iconBmp = Render_LookupAssetBitmap(iconBasename);
        }
        if (iconBmp) {
            // 16-px icon LEFT-aligned in the 20-px prefix slot —
            // mirrors how the ExtraBold-13 text glyph it replaces
            // sits (g_fmtInspectorPrefix is DWRITE_TEXT_ALIGNMENT_
            // LEADING; the X/Y/W/H letter hugs the slot's left edge).
            // Identical left anchor means the perceived gap between
            // prefix mark and value digit reads consistent across
            // CONTAINER and GRID rows even though icon vs glyph have
            // different effective widths.
            constexpr float kPrefixIconPx = 16.0f;
            const float cy_ = (prefixRect.top + prefixRect.bottom) * 0.5f;
            const D2D1_RECT_F dst = {
                prefixRect.left,
                cy_ - kPrefixIconPx * 0.5f,
                prefixRect.left + kPrefixIconPx,
                cy_ + kPrefixIconPx * 0.5f
            };
            // Icon opacity bumped to 0.85 (was 0.66) so the line-art
            // reads at parity with the heavy text glyph it replaces —
            // Lucide icons render thin at small sizes and need a
            // brighter tone to match an ExtraBold tag's perceived
            // weight. Dims 0.5× when disabled.
            const float baseOpacity = 0.85f;
            const float opacity = (enabled ? baseOpacity : baseOpacity * 0.5f) * fade;
            g_rt->DrawBitmap(iconBmp, dst, opacity,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            D2D1_COLOR_F prefixCol = th.inspectorKey;
            if (!enabled) prefixCol.a *= 0.5f;
            g_dynBrush->SetColor(alphaScale(prefixCol, fade));
            g_rt->DrawTextW(prefixGlyph, (UINT32)wcslen(prefixGlyph),
                            g_fmtInspectorPrefix, prefixRect, g_dynBrush);
        }

        // Publish hit rect REGARDLESS of focus state (same rationale as
        // drawEditableNumField: a re-click on the focused field needs a
        // hit rect to find). Disabled fields publish nothing — clicking
        // an X/Y display-only field stays a no-op.
        // Stored buf is numStr (raw, no suffix) — the suffix is display
        // chrome only; the editable buffer on focus must be the bare
        // value.
        if (enabled) {
            s_fieldHits.push_back({
                lozRect, fieldId,
                InspectorWidgetKind::FocusableNumber,
                g_activeProfileIdx, currentZoneId,
                std::wstring(numStr)
            });
            InspectorTraceFieldRect(fieldId, lozRect,
                                    g_activeProfileIdx, currentZoneId);
        }
        // NOTE: no cy advance here — drawPairedPrefixRow advances cy ONCE
        // after both halves render (they share the row pitch).
    };

    // ─── text-prefix editable field (ROLE / ID) ────────────
    // Sibling of drawEditableNumFieldPrefix for the TEXT field path. Same five-facet offset
    // story (value origin, focused draw, hit-test interiorL, maxwidth, clip render-bounds),
    // same focus / pulse / shine vocabulary, same hit-rect publish discipline.
    //
    // DIFFERENCES from the numeric variant:
    //   • Wider slot: kFieldPrefixSlotTextW (36) instead of 20, so "ROLE" fits and both
    //     ROLE + ID share a slot wide enough for the longest label.
    //   • TRAILING prefix alignment via per-call IDWriteTextLayout (g_fmtInspectorLabel is
    //     LEADING + CENTER). Right-aligning the glyph within the slot makes ID (the shorter
    //     sibling) hug its value text rather than floating at the slot's left edge with a
    //     gap.
    //   • Text semantics: empty value renders placeholder ("(inherits role)") in muted key
    //     color with no shine; non-empty value renders normal value text with shine. No
    //     g_typoTnum (tabular figures are for digits, not text).
    //   • Caller supplies the FULL-WIDTH lozenge rect (lozRect = [cx0, cx1]) — text-prefix
    //     fields are not paired, one per row. Advances cy by kInspectorRowH at the end (no
    //     external paired-row driver).
    //
    // LOAD-BEARING — the COMBINED offset (kFieldPrefixSlotTextW +
    // InspectorPrefixGap(fieldId)) appears in the four x-position paths inside this lambda:
    //   path 1 unfocused draw origin   : lozRect.left + kInsFieldTextPadX + offsetW
    //   path 2 focused draw            : drawFocusedFieldBox(..., offsetW)
    //   path 4 maxwidth (unfocused)    : valW - kInsFieldTextPadX - offsetW
    //   (path 3 = InspectorHitTestClickToCaretPrefix, routed via
    //    InspectorPrefixValueOffsetW in HandleClick + HandleMouseMove —
    //    SAME math, just looked up per-field from outside the lambda.)
    //   path 5 = clip in drawFocusedFieldBox auto-follows path 2.
    // The prefix RENDER slot still uses the bare kFieldPrefixSlotTextW so the
    // TRAILING-aligned label hugs the slot's right edge, with the gap as unclickable dead
    // space between it and the value text.
    auto drawEditableTextFieldPrefix = [&](InspectorFieldId fieldId,
                                            const std::wstring& displayValue,
                                            const wchar_t* emptyPlaceholder,
                                            const std::wstring& currentZoneId) {
        if (cy + kInspectorRowH >= cyMax) return;
        const D2D1_RECT_F lozRect = {cx0, cy, cx1, cy + kInspectorFieldH};

        const bool isFocused = s_edit.field == fieldId &&
                               s_edit.profileIdx == g_activeProfileIdx &&
                               s_edit.zoneId == currentZoneId;

        // hasShine — same semantic as drawEditableTextField: non-empty
        // value → committed → shine. Empty → showing placeholder →
        // inherited → no shine (PULSE still draws via fill modulation
        // when focused, so focus stays visible on an inherited field).
        const bool hasShine = !displayValue.empty();

        // Combined offset for value text (all five facets): slotW + gap.
        // Per-field gap via InspectorPrefixGap (text = 12, numeric = 4);
        // this lambda only runs for RoleId/ZoneId so the helper always
        // returns 12 here, but the indirection keeps gap policy in one
        // place alongside slot width.
        const float kPrefixValueOffsetW =
            kFieldPrefixSlotTextW + InspectorPrefixGap(fieldId);

        // Step 1+2 (focused) or step 1 (unfocused). drawFocusedFieldBox
        // handles bg + value text + caret + selection + scroll + clip;
        // unfocused branch handles bg + value text inline.
        if (isFocused) {
            drawFocusedFieldBox(lozRect, hasShine,
                                /*prefixInsetL*/ kPrefixValueOffsetW);
        } else {
            drawFieldBackground(lozRect,
                                hasShine
                                  ? InspectorFieldVisualState::EnabledSet
                                  : InspectorFieldVisualState::EnabledInherited,
                                /*focused*/ false);

            // Step 2 (unfocused): value text or placeholder. Both
            // path 1 (origin) and path 4 (maxwidth) account for the
            // prefix slot + gap. Drawn BEFORE the prefix so the prefix
            // paints on top, mirroring the numeric variant's layering.
            const bool isEmpty = displayValue.empty();
            const wchar_t* shown = isEmpty
                                     ? emptyPlaceholder
                                     : displayValue.c_str();
            D2D1_COLOR_F valCol = isEmpty ? th.inspectorKey
                                           : th.inspectorValue;
            g_dynBrush->SetColor(alphaScale(valCol, fade));
            const UINT32 textLen = (UINT32)wcslen(shown);
            const float  valW      = lozRect.right - lozRect.left;
            const float  layoutMaxW = std::max(
                0.0f, valW - kInsFieldTextPadX - kPrefixValueOffsetW);
            IDWriteTextLayout* txtLayout = nullptr;
            if (g_dw && g_fmtInspectorValue && textLen > 0 &&
                SUCCEEDED(g_dw->CreateTextLayout(
                    shown, textLen, g_fmtInspectorValue,
                    layoutMaxW,
                    lozRect.bottom - lozRect.top, &txtLayout))
                && txtLayout)
            {
                // SetTypography(g_typoTnum) for tnum parity with the hit-test +
                // focused-draw layouts. Dormant today (the IDENTITY visual revert routed
                // RoleId/ZoneId through drawEditableTextField, not here), but the
                // typography call belongs here for the day this lambda is re-enabled — no
                // future re-enable diff has to re-discover the asymmetry.
                if (g_typoTnum) {
                    txtLayout->SetTypography(g_typoTnum,
                        DWRITE_TEXT_RANGE{0, textLen});
                }
                g_rt->DrawTextLayout(
                    {InspectorFieldValueOriginX(fieldId, lozRect),
                     lozRect.top},
                    txtLayout, g_dynBrush);
                txtLayout->Release();
            }
        }

        // Step 3 (both states): prefix label — pinned at slot start,
        // drawn UNCLIPPED and ON TOP of the value. TRAILING alignment
        // within the slot box so ROLE/ID right-align (ID hugs the
        // slot's right edge rather than floating at the slot's left
        // edge). Per-call IDWriteTextLayout because g_fmtInspectorPrefix
        // is LEADING + CENTER — same idiom used for the right-edge
        // chevron in drawSectionHeader. ExtraBold 13 via
        // g_fmtInspectorPrefix; th.inspectorKey color (dim) — heavy
        // weight + dim color reads as a quiet-but-present tag.
        {
            const wchar_t* prefixGlyph = InspectorPrefixGlyph(fieldId);
            const D2D1_RECT_F prefixRect = {
                lozRect.left + kInsFieldTextPadX, lozRect.top,
                lozRect.left + kInsFieldTextPadX + kFieldPrefixSlotTextW,
                lozRect.bottom
            };
            g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
            if (g_dw && g_fmtInspectorPrefix) {
                IDWriteTextLayout* pl = nullptr;
                const UINT32 pLen = (UINT32)wcslen(prefixGlyph);
                if (SUCCEEDED(g_dw->CreateTextLayout(
                        prefixGlyph, pLen, g_fmtInspectorPrefix,
                        kFieldPrefixSlotTextW,
                        kInspectorFieldH, &pl)) && pl)
                {
                    pl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    g_rt->DrawTextLayout(
                        {prefixRect.left, prefixRect.top}, pl, g_dynBrush);
                    pl->Release();
                }
            }
        }

        // Publish hit rect REGARDLESS of focus state (same rationale
        // as drawEditableNumField / drawEditableTextField). Text-
        // prefix fields are always enabled (no posEditable-like gate
        // on identity edits in current scope).
        s_fieldHits.push_back({
            lozRect, fieldId,
            InspectorWidgetKind::FocusableText,
            g_activeProfileIdx, currentZoneId,
            displayValue
        });
        InspectorTraceFieldRect(fieldId, lozRect,
                                g_activeProfileIdx, currentZoneId);

        // 5b-2 rejection-flash overlay (same as drawEditableTextField).
        if (s_flash.field == fieldId &&
            s_flash.profileIdx == g_activeProfileIdx &&
            s_flash.zoneId == currentZoneId)
        {
            const double elapsed = g_animTime - s_flash.startT;
            if (elapsed >= 0.0 && elapsed < kInspectorFlashDurationSec) {
                const float t = (float)(elapsed / kInspectorFlashDurationSec);
                D2D1_COLOR_F flashCol = s_flash.color;
                flashCol.a *= (1.0f - t) * fade;
                g_dynBrush->SetColor(flashCol);
                g_rt->DrawRectangle(lozRect, g_dynBrush, 1.5f);
            }
        }
        cy += kInspectorRowH;
    };

    // paired-row driver. Two prefix fields side-by-side on one row (X+Y, W+H). Owns halfW
    // math and the inter-pair gap, then calls drawEditableNumFieldPrefix twice with the
    // per-half lozenge rects.
    //
    // Row geometry:
    //   content column width = cxW (= cx1 - cx0, ≈ 264 px at 300-px panel)
    //   halfW                = (cxW - kInspectorPairGap) / 2   (≈ 128 px)
    //   left  lozenge        = [cx0,                       cx0 + halfW]
    //   right lozenge        = [cx0 + halfW + kInspectorPairGap, cx1]
    //
    // The right lozenge's right edge lands exactly at cx1 by construction — scrollbar
    // gutter respected for free (cx1 already excludes kInspectorScrollGutterTotal).
    //
    // The 8-px dead zone between the two lozenges falls through to the dead-space-click
    // handler in Editor_Inspector_HandleClick (commit-then-defocus). Acceptable: the gap is
    // narrow, user intent at exactly-8-px is ambiguous, behavior matches the existing
    // dead-space pattern. Trailing optional params (leftIcon / leftSuffix / rightIcon /
    // rightSuffix) forward straight through to drawEditableNumFieldPrefix. Default nullptr
    // → existing callers (X/Y, W/H pos/size pills) render text prefix + bare value,
    // unchanged. GRID callers pass rows-2.svg / columns-2.svg basenames + optional unit
    // suffixes (" px row" / " px col" on the gap pills).
    auto drawPairedPrefixRow = [&](const wchar_t* leftGlyph,
                                    InspectorFieldId leftField,
                                    bool leftEnabled,
                                    float leftValue,
                                    const wchar_t* rightGlyph,
                                    InspectorFieldId rightField,
                                    bool rightEnabled,
                                    float rightValue,
                                    const std::wstring& currentZoneId,
                                    const wchar_t* leftIcon    = nullptr,
                                    const wchar_t* leftSuffix  = nullptr,
                                    const wchar_t* rightIcon   = nullptr,
                                    const wchar_t* rightSuffix = nullptr) {
        if (cy + kInspectorRowH >= cyMax) return;
        const float halfW       = (cxW - kInspectorPairGap) * 0.5f;
        const D2D1_RECT_F leftLoz = {
            cx0, cy, cx0 + halfW, cy + kInspectorFieldH
        };
        const D2D1_RECT_F rightLoz = {
            cx0 + halfW + kInspectorPairGap, cy,
            cx1,                              cy + kInspectorFieldH
        };
        drawEditableNumFieldPrefix(leftGlyph, leftField, leftEnabled,
                                    leftValue, leftLoz, currentZoneId,
                                    leftIcon, leftSuffix);
        drawEditableNumFieldPrefix(rightGlyph, rightField, rightEnabled,
                                    rightValue, rightLoz, currentZoneId,
                                    rightIcon, rightSuffix);
        cy += kInspectorRowH;
    };

    // 5b-6: render an editable nullable-number field (Typography). Tri-state visual:
    //   • unfocused + value == 0  → "(inherited)" rendered in muted key color (no inset
    //     box, no border) — communicates "falls through to role default per schema
    //     0=inherit semantic"
    //   • unfocused + value > 0   → "<n> <unit>" rendered as normal value
    //   • focused                  → input box + caret-at-end (identical to
    //     drawEditableNumField's focused state)
    // Type 0 explicitly to clear the override. Buffer commits raw value; the renderer's
    // "(inherited)" treatment kicks in automatically when value lands at 0. the optional
    // combo control: a nullable-num field with a preset-dropdown chevron at the right edge.
    // When `showPresetChevron` is true:
    //   • a chevron-down glyph renders at the right of the lozenge (same visual idiom as
    //     drawEditableDropdown);
    //   • the lozenge BODY hit-rect (FocusableNullableNum, click-to-type) shrinks to
    //     exclude the chevron area;
    //   • a SECOND hit-rect publishes for the chevron region (kind Dropdown, same fieldId —
    //     the click router opens a preset popup via InspectorOpenDropdownPopup).
    // The two rects are disjoint, so the hit-test loop dispatches cleanly without an
    // ambiguity tiebreak. Callers that don't want presets omit the flag (default false) and
    // the row renders exactly as before — scroll_speed stays a pure click-to-type field;
    // font_size opts in (the TYPOGRAPHY use site).
    auto drawEditableNullableNumField = [&](const wchar_t* keyLabel,
                                            InspectorFieldId fieldId,
                                            float currentValue,
                                            const wchar_t* unitSuffix,
                                            const std::wstring& currentZoneId,
                                            bool showPresetChevron = false) {
        if (cy + kInspectorRowH >= cyMax) return;
        const float keyW = cxW * kInspectorLabelColRatio;

        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel,
                        D2D1_RECT_F{cx0, cy,
                                    cx0 + keyW, cy + kInspectorFieldH},
                        g_dynBrush);

        // Chevron geometry. kChevronSlotW carves out the right portion of
        // the value cell when the preset chevron is enabled — the lozenge
        // background still fills the full valRect (visually one widget),
        // but TEXT rendering and the click hit-rect both stop short of
        // the chevron region so the dropdown click target is unambiguous.
        constexpr float kChevronSlotW = 14.0f;
        constexpr float kChevronGlyphW = 12.0f;  // visible chevron text rect width

        const float valLeft = cx0 + keyW;
        const D2D1_RECT_F valRect = {valLeft, cy,
                                      cx1, cy + kInspectorFieldH};
        // Body rect = valRect minus chevron slot (when enabled). Used for
        // text layout width AND the body hit-rect publish below.
        const D2D1_RECT_F bodyRect = showPresetChevron
            ? D2D1_RECT_F{valRect.left, valRect.top,
                           valRect.right - kChevronSlotW, valRect.bottom}
            : valRect;

        const bool isFocused = s_edit.field == fieldId &&
                               s_edit.profileIdx == g_activeProfileIdx &&
                               s_edit.zoneId == currentZoneId;

        // Hoisted: `inherited` is needed by both the unfocused render (for the
        // "(inherited)" placeholder + muted color) and the hit-rect publish below (raw
        // numeric string when overridden; empty when inherited so the user starts with a
        // fresh buffer and types the desired value).
        const bool inherited = (currentValue <= 0.0f);
        wchar_t hitVal[32];
        if (inherited) hitVal[0] = 0;
        else           InspectorFormatNumber(currentValue, hitVal, 32);

        // hasShine: nullable has a committed value iff !inherited.
        // Inherited state shows "(inherited)" placeholder and gets no
        // SHINE even when focused — focused-inherited still pulses via
        // gradBot, the visual focus signal carried by the fill.
        const bool hasShine = !inherited;
        if (isFocused) {
            // Combo control: pass kChevronSlotW as rightInsetW so the
            // focused-state text + caret area shrinks to bodyRect's
            // bounds (chevron stays unobscured during edit). Non-combo
            // callers pass 0 implicitly — focused behavior unchanged.
            drawFocusedFieldBox(valRect, hasShine,
                                /*prefixInsetL=*/0.0f,
                                /*rightInsetW=*/showPresetChevron ? kChevronSlotW : 0.0f);
        } else {
            // Lozenge background. Nullable fields have no Disabled state
            // (they're always interactive when visible — the inherited /
            // override distinction is value-state, not enable-state).
            drawFieldBackground(valRect,
                                hasShine
                                  ? InspectorFieldVisualState::EnabledSet
                                  : InspectorFieldVisualState::EnabledInherited,
                                /*focused*/ false);
            wchar_t buf[48];
            if (inherited) {
                wcscpy_s(buf, L"(inherited)");
            } else {
                wchar_t num[32];
                InspectorFormatNumber(currentValue, num, 32);
                _snwprintf_s(buf, _TRUNCATE, L"%ls%ls", num, unitSuffix);
            }
            D2D1_COLOR_F valCol = inherited ? th.inspectorKey
                                             : th.inspectorValue;
            g_dynBrush->SetColor(alphaScale(valCol, fade));
            // Layout + g_typoTnum (mirrors drawEditableNumField's path).
            // tnum is a no-op for the "(inherited)" placeholder branch
            // (no digits) but a column of Typography numerics with
            // mixed values needs the tabular advance to stay aligned.
            // Width caps at bodyRect.right (= valRect.right when no
            // chevron) so long values don't bleed into the chevron slot.
            const UINT32 bufLen = (UINT32)wcslen(buf);
            IDWriteTextLayout* numLayout = nullptr;
            if (g_dw && g_fmtInspectorValue && bufLen > 0 &&
                SUCCEEDED(g_dw->CreateTextLayout(
                    buf, bufLen, g_fmtInspectorValue,
                    bodyRect.right - bodyRect.left - kInsFieldTextPadX,
                    bodyRect.bottom - bodyRect.top, &numLayout))
                && numLayout)
            {
                if (g_typoTnum) {
                    numLayout->SetTypography(g_typoTnum,
                                              DWRITE_TEXT_RANGE{0, bufLen});
                }
                // kInsFieldTextPadX — shared text inset (path 1 of 3).
                g_rt->DrawTextLayout(
                    {bodyRect.left + kInsFieldTextPadX, bodyRect.top},
                    numLayout, g_dynBrush);
                numLayout->Release();
            }
        }

        // chevron glyph at the right edge. Same visual language as drawEditableDropdown's
        // chevron. Drawn AFTER the value text so a clipped long value never overpaints the
        // chevron. The chevron renders unconditionally (independent of focus) — the
        // dropdown affordance shouldn't disappear when the user is typing in the body.
        if (showPresetChevron) {
            DrawInspectorChevron({valRect.right - kChevronGlyphW, cy,
                                  valRect.right, cy + kInspectorFieldH},
                                 th, fade);
        }

        // Publish hit rect(s) REGARDLESS of focus state (see drawEditableText
        // / drawEditableNum for the rationale — re-click on a focused
        // field needs a hit rect to find). Combo control: TWO hits — body
        // (FocusableNullableNum, click-to-type, sized to bodyRect) and
        // chevron (Dropdown, click opens preset popup, sized to the
        // chevron slot). Both share the same fieldId; the widget kind
        // discriminates dispatch.
        s_fieldHits.push_back({
            bodyRect, fieldId,
            InspectorWidgetKind::FocusableNullableNum,
            g_activeProfileIdx, currentZoneId,
            std::wstring(hitVal)
        });
        if (showPresetChevron) {
            const D2D1_RECT_F chevRect = {valRect.right - kChevronSlotW, valRect.top,
                                           valRect.right,                 valRect.bottom};
            s_fieldHits.push_back({
                chevRect, fieldId,
                InspectorWidgetKind::Dropdown,
                g_activeProfileIdx, currentZoneId,
                std::wstring(hitVal)   // numeric string (or empty for inherit) — popup builder re-reads zone for the live value
            });
        }
        InspectorTraceFieldRect(fieldId, bodyRect,
                                g_activeProfileIdx, currentZoneId);
        cy += kInspectorRowH;
    };

    // 5b-3: render a dropdown field row. Displays the current value
    // with a small chevron-down at the right edge. Click anywhere on the
    // value cell opens an Editor_Popup with the enum's options anchored
    // BelowRect. No focus state — the popup IS the focus surface.
    auto drawEditableDropdown = [&](const wchar_t* keyLabel,
                                    InspectorFieldId fieldId,
                                    const wchar_t* currentLabel,
                                    const std::wstring& currentZoneId) {
        if (cy + kInspectorRowH >= cyMax) return;
        const float keyW = cxW * kInspectorLabelColRatio;

        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel,
                        D2D1_RECT_F{cx0, cy,
                                    cx0 + keyW, cy + kInspectorFieldH},
                        g_dynBrush);

        const float valLeft = cx0 + keyW;
        const D2D1_RECT_F valRect = {valLeft, cy, cx1, cy + kInspectorFieldH};

        // Value text (leaves room for the chevron at the right edge).
        g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
        g_rt->DrawTextW(currentLabel, (UINT32)wcslen(currentLabel),
                        g_fmtInspectorValue,
                        D2D1_RECT_F{valRect.left, cy,
                                    valRect.right - 14.0f,
                                    cy + kInspectorFieldH},
                        g_dynBrush);

        // Chevron-down indicator at the right edge.
        DrawInspectorChevron({valRect.right - 12.0f, cy,
                              valRect.right, cy + kInspectorFieldH},
                             th, fade);

        s_fieldHits.push_back({
            valRect, fieldId,
            InspectorWidgetKind::Dropdown,
            g_activeProfileIdx, currentZoneId,
            std::wstring(currentLabel)
        });
        InspectorTraceFieldRect(fieldId, valRect,
                                g_activeProfileIdx, currentZoneId);
        cy += kInspectorRowH;
    };

    // 5b-4: render a row of small labeled checkbox toggles. Each cell
    // gets its own published hit rect (with disambiguating InspectorFieldId
    // per cell) so the click handler routes directly to the bit toggle.
    // Disabled cells render at reduced alpha and do NOT publish hits —
    // clicks pass through (no-op).
    //
    // Capacity 4 is the schema's max width (edges.left/right/top/bottom);
    // fade_edges uses count=2 (only left/right have fade support today).
    struct InspectorCheckboxCell {
        const wchar_t*    label;
        InspectorFieldId  field;
        bool              checked;
        bool              disabled;
    };
    auto drawEditableMultiSelectRow = [&](const wchar_t* keyLabel,
                                          const InspectorCheckboxCell* cells,
                                          int count,
                                          const std::wstring& currentZoneId) {
        if (cy + kInspectorRowH >= cyMax) return;
        const float keyW = cxW * kInspectorLabelColRatio;

        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel,
                        D2D1_RECT_F{cx0, cy,
                                    cx0 + keyW, cy + kInspectorFieldH},
                        g_dynBrush);

        // Cells laid out evenly in the value column. Each cell is a small
        // rounded rect with the letter centered; published hit rect is
        // the cell itself (generous click target).
        constexpr float kCellW = 24.0f;
        constexpr float kCellGap = 4.0f;
        const float top = cy + 2.0f;
        const float h = kInspectorFieldH - 4.0f;
        const float xStart = cx0 + keyW;
        for (int i = 0; i < count; ++i) {
            const InspectorCheckboxCell& c = cells[i];
            const float x = xStart + i * (kCellW + kCellGap);
            const D2D1_RECT_F cell = {x, top, x + kCellW, top + h};
            const D2D1_ROUNDED_RECT rr = {cell, 3.0f, 3.0f};

            if (c.checked) {
                D2D1_COLOR_F fill = th.inspectorAccent;
                if (c.disabled) fill.a *= 0.3f;
                g_dynBrush->SetColor(alphaScale(fill, fade));
                g_rt->FillRoundedRectangle(rr, g_dynBrush);
            } else {
                D2D1_COLOR_F border = th.inspectorKey;
                border.a *= c.disabled ? 0.35f : 0.55f;
                g_dynBrush->SetColor(alphaScale(border, fade));
                g_rt->DrawRoundedRectangle(rr, g_dynBrush, 1.0f);
            }

            D2D1_COLOR_F labelCol = c.checked
                                     ? th.inspectorValue
                                     : th.inspectorKey;
            if (c.disabled) labelCol.a *= 0.4f;
            g_dynBrush->SetColor(alphaScale(labelCol, fade));
            g_rt->DrawTextW(c.label, 1, g_fmtInspectorValue,
                            cell, g_dynBrush);

            if (!c.disabled) {
                s_fieldHits.push_back({
                    cell, c.field,
                    InspectorWidgetKind::MultiSelectToggle,
                    g_activeProfileIdx, currentZoneId,
                    std::wstring()
                });
                InspectorTraceFieldRect(c.field, cell,
                                        g_activeProfileIdx, currentZoneId);
            }
        }
        cy += kInspectorRowH;
    };

    // drawEditableEffectsToggle lambda extracted to file-static DrawInspectorToggle just
    // above RenderInspectorPanel. The 3 consumer call sites (BackgroundEnabled /
    // OverlayEnabled / ShadowEnabled) now invoke the helper directly with cy + cyMax + cx0
    // + cx1 passed as explicit parameters (the lambda captured these by reference). See
    // helper definition for details.

    // Gradient typed-edit focus overlay (Part 1). When a gradient FocusableNumber field for
    // THIS region is focused, paint the edit box over its cell. The gradient already drew
    // static text there; the focused-field base fill is opaque (alpha 1.0 × fade) and
    // editing only happens at fade==1.0, so the static text is fully covered. Called at
    // each Effects render site AFTER Editor_GradientEditor_Render fills the cell rects.
    auto overlayGradientFocus = [&](InspectorEffectsRegion region,
                                    const std::wstring& zoneId,
                                    const GradientEditorHitLayout& L) {
        if (s_edit.gradRegion != region) return;
        if (s_edit.profileIdx != g_activeProfileIdx) return;
        if (s_edit.zoneId != zoneId) return;
        D2D1_RECT_F cell{};
        bool have = false;
        if (s_edit.field == InspectorFieldId::GradAngle && L.hasAngleField) {
            cell = L.angleField; have = true;
        } else if (s_edit.field == InspectorFieldId::GradStopPos ||
                   s_edit.field == InspectorFieldId::GradStopOpacity) {
            for (const auto& st : L.stops) {
                if (st.index == s_edit.gradStopIdx) {
                    cell = (s_edit.field == InspectorFieldId::GradStopPos)
                             ? st.posCell : st.opacityCell;
                    have = true;
                    break;
                }
            }
        }
        if (have) drawFocusedFieldBox(cell, /*hasShine*/ true);
    };

    // Caption-tier flowing wrapped text — reference / warning copy that
    // wraps within the panel content width at the caption font's natural
    // line height (g_fmtInspectorCaption's DWRITE_LINE_SPACING_METHOD_DEFAULT
    // ≈ font-recommended baseline-to-baseline). NOT row-by-row at
    // kInspectorRowH — that's the editable-row pitch (32px), which
    // produces a paragraph-sized gap on what should be a continuous
    // sentence wrap. Color parameter so the IDENTITY warning tone (muted
    // key-color) and the STRUCTURE reference tone (value-color) share the
    // same flow logic without duplicating it. Caller-supplied color so
    // the helper stays one concept (caption flow) with two styling sites.
    auto drawCaptionFlow = [&](const wchar_t* text,
                               const D2D1_COLOR_F& color) {
        if (!g_dw || !g_fmtInspectorCaption || !text || !*text) return;
        const size_t n = wcslen(text);
        // Wrap width = content column width = same right boundary that
        // fields use (cx1 already reserves kInspectorScrollGutterTotal).
        // Every flowing caption — Structure rationale, Identity role-
        // collision warning, future caption-tier text — wraps at this
        // exact boundary so caption text never overflows past field
        // edges or into the scrollbar gutter.
        const float  maxW = cx1 - cx0;
        IDWriteTextLayout* layout = nullptr;
        if (FAILED(g_dw->CreateTextLayout(text, (UINT32)n,
                                           g_fmtInspectorCaption,
                                           maxW, 10000.0f, &layout))
            || !layout)
        {
            return;
        }
        // Explicit layout overrides — don't rely on format defaults:
        //   • Paragraph alignment NEAR — g_fmtInspectorCaption is created
        //     CENTER for its other use as a mid-row field label; with the
        //     10000-tall layout box that would position glyphs ~5000px
        //     below the draw origin. NEAR pins text to the box top so it
        //     renders at the actual cursor.
        //   • MaxWidth — passed via CreateTextLayout but re-asserted in
        //     case the format inherited a different value somewhere.
        //   • WordWrapping EMERGENCY_BREAK — wraps on word boundaries
        //     (spaces) when possible, falls back to within-word breaks if
        //     a single token exceeds maxWidth. Safer than plain WRAP for
        //     technical rationale text (compile-derived strings with
        //     "[" / "]" / "=" / "/" / "|" which DirectWrite may not treat
        //     as word-break opportunities). Without this, a long
        //     unbreakable token overflows past the content column and
        //     clips at the panel edge.
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        layout->SetMaxWidth(maxW);
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        DWRITE_TEXT_METRICS m{};
        layout->GetMetrics(&m);
        if (cy + m.height < cyMax) {
            g_dynBrush->SetColor(alphaScale(color, fade));
            g_rt->DrawTextLayout({cx0, cy}, layout, g_dynBrush);
            cy += m.height;
        }
        layout->Release();
    };

    // Inline caption — used between fields within a section (Geometry's
    // "Position is solved by the parent layout..." explainer and the
    // IDENTITY role-collision warning). Muted key-color at 0.7α.
    //
    // Tight to the field(s) ABOVE that it annotates, spaced from
    // unrelated fields BELOW via a trailing EditorSemantic::gapTight —
    // same logic as the header-to-content gap (separation from what it
    // doesn't explain). The STRUCTURE section's rationale calls
    // drawCaptionFlow directly and does NOT take this gap because it
    // sits at the section tail with no subsequent field to crowd.
    auto drawRationaleText = [&](const wchar_t* text) {
        D2D1_COLOR_F col = th.inspectorKey;
        col.a *= 0.7f;
        drawCaptionFlow(text, col);
        cy += EditorSemantic::gapTight;
    };

    // ── Section 1: title strip ─────────────────────────────────────────────
    // INSPECTOR title + selection pip. Always rendered, not part of the
    // collapsible section sequence — it's the panel's identity strip.
    // Header tier (g_fmtInspectorHeader) so the title sits in the same
    // type rhythm as the collapsible section headers below it. Same
    // letterspacing treatment is desirable but the title-strip draw is
    // simple enough that we skip the layout path here — the section
    // headers already establish the visual rhythm; the title is a
    // distinct one-off strip where the extra letterspacing wouldn't
    // visibly compound. Switch to the layout path if the title later
    // needs to align glyph-for-glyph with the section headers.
    {
        if (cy + kInspectorHeaderH < cyMax) {
            g_dynBrush->SetColor(alphaScale(th.inspectorHeader, fade));
            g_rt->DrawTextW(L"INSPECTOR", 9, g_fmtInspectorHeader,
                            D2D1_RECT_F{cx0, cy, cx1,
                                        cy + kInspectorHeaderH},
                            g_dynBrush);
            cy += kInspectorHeaderH + 2.0f;
        }
    }
    const bool hasSel = (g_editorSelectIdx >= 0 &&
                         g_editorSelectIdx < (int)p.debugRects.size());
    const wchar_t* selPip = hasSel ? L"●" : L"○";
    const D2D1_COLOR_F& pipCol = hasSel ? th.inspectorAccent : th.inspectorKey;
    g_dynBrush->SetColor(alphaScale(pipCol, fade));
    g_rt->DrawTextW(selPip, 1, g_fmtInspectorValue,
                    D2D1_RECT_F{cx1 - 14.0f,
                                outer.top + kInspectorContentPadY,
                                cx1,
                                outer.top + kInspectorContentPadY +
                                    kInspectorHeaderH},
                    g_dynBrush);
    cy += 4.0f;  // air below title before the first separator
    drawSeparator();

    // ── Empty state (no selection) ─────────────────────────────────────────
    if (!hasSel) {
        drawValueLine(L"No zone selected.", th.inspectorKey, g_fmtInspectorValue);
        drawValueLine(L"Click a zone or use ] / [", th.inspectorKey,
                      g_fmtInspectorValue);
        // F34a defect-fix: the D2D clip pushed at the top of this function must be popped
        // before EVERY exit, not just the function's natural bottom. Without this pop, the
        // leaked clip swallows every subsequent draw call in Render() — toolbar / status
        // strip / tool rail all render outside the leaked rect and become invisible. See
        // F40 (RAII-style clip scope guard) for the class-level fix; this is the local
        // patch for the F34a ship blocker.
        g_rt->PopAxisAlignedClip();
        return;
    }

    const auto& sd = p.debugRects[(size_t)g_editorSelectIdx];
    const ZoneConfig* const zc = InspectorFindZoneConfig(p, sd);

    // PATH section removed: redundant with the status-bar breadcrumb
    // (editor_chrome.cpp-...), which renders the same parentIdx-walked root→leaf path
    // independently. The PATH walker here was a verbatim duplicate of the chrome version —
    // chrome keeps its own copy; nothing else consumes the inspector's. The
    // InspectorSectionKeys::kPath constant was deleted alongside (no collapse-state lookup
    // ever referenced it because the section was non-collapsible).

    // ── TYPE ── (non-collapsible) badge row replaces the prior text body. The node's
    // hierarchy role / kind / layout direction render as bordered chips (kBadgeStyles
    // palette) flowing horizontally with wrap. All information shown is derived purely from
    // `sd` + p.debugRects — no new data; behavior-neutral (display only, no hit rects).
    // Grid cell dims previously shown here for grid containers are dropped: the GEOMETRY
    // section's per-leaf "col X, row Y" and the status-bar breadcrumb cover the nesting
    // context. Depth is dropped — the breadcrumb shows the path explicitly.
    drawSectionHeader(InspectorSectionKeys::kType, L"TYPE",
                      /*collapsible=*/false, /*defaultCollapsed=*/false);
    {
        // Measure a badge's caption + frame width via DirectWrite. Returns
        // 0 on failure; caller treats that as "skip this badge" so a font
        // glitch can't bleed visual debris.
        auto measureBadgeW = [&](InspectorBadgeKind kind) -> float {
            if (!g_dw || !g_fmtInspectorCaption) return 0.0f;
            const auto& bs = kBadgeStyles[(int)kind];
            const UINT32 n = (UINT32)wcslen(bs.label);
            IDWriteTextLayout* layout = nullptr;
            if (FAILED(g_dw->CreateTextLayout(bs.label, n, g_fmtInspectorCaption,
                                              1000.0f, kBadgeHeight, &layout))
                || !layout)
            {
                return 0.0f;
            }
            DWRITE_TEXT_METRICS m{};
            layout->GetMetrics(&m);
            layout->Release();
            return m.widthIncludingTrailingWhitespace + 2.0f * kBadgePadX;
        };

        // Render one badge at (x, y) with measured width `badgeW`. Fill → stroke → caption
        // text, all gated through fade so the chip matches the inspector panel's open-T
        // alpha curve. CAPTION format is created LEADING + CENTER (main.cpp) — horizontally
        // left-anchored inside the inset, vertically centered against the kBadgeHeight box.
        // Text origin is (left + kBadgePadX, top).
        auto drawBadge = [&](float x, float y, float badgeW,
                              InspectorBadgeKind kind) {
            const auto& bs = kBadgeStyles[(int)kind];
            const D2D1_RECT_F r = { x, y, x + badgeW, y + kBadgeHeight };
            const D2D1_ROUNDED_RECT rr = { r, kInsFieldCornerRadius,
                                               kInsFieldCornerRadius };

            g_dynBrush->SetColor(alphaScale(bs.fill, fade));
            g_rt->FillRoundedRectangle(rr, g_dynBrush);
            g_dynBrush->SetColor(alphaScale(bs.border, fade));
            g_rt->DrawRoundedRectangle(rr, g_dynBrush, kInsFieldStrokeWidth);

            if (!g_dw || !g_fmtInspectorCaption) return;
            const UINT32 n = (UINT32)wcslen(bs.label);
            IDWriteTextLayout* layout = nullptr;
            if (SUCCEEDED(g_dw->CreateTextLayout(bs.label, n, g_fmtInspectorCaption,
                                                  badgeW - 2.0f * kBadgePadX,
                                                  kBadgeHeight, &layout))
                && layout)
            {
                g_rt->DrawTextLayout({ x + kBadgePadX, y }, layout, g_dynBrush);
                layout->Release();
            }
        };

        // Compute + flow. Per-badge measured width drives layout — wrap when
        // the next badge would exceed cx1 (gutter-aware). Advances cy by
        // the total rendered height (rows × badgeH + interior row gaps).
        InspectorBadgeKind kinds[kMaxBadgesPerNode];
        const int kindCount = InspectorComputeNodeBadges(
            g_editorSelectIdx, p.debugRects, kinds);
        if (kindCount > 0) {
            float bx = cx0;
            float by = cy;
            bool  firstOnRow = true;
            for (int i = 0; i < kindCount; ++i) {
                const float bw = measureBadgeW(kinds[i]);
                if (bw <= 0.0f) continue;
                const float advance = firstOnRow ? bw : (kBadgeGap + bw);
                if (!firstOnRow && bx + advance > cx1) {
                    // Wrap to next row.
                    by += kBadgeHeight + kBadgeRowGap;
                    bx  = cx0;
                    firstOnRow = true;
                }
                const float drawX = firstOnRow ? bx : (bx + kBadgeGap);
                drawBadge(drawX, by, bw, kinds[i]);
                bx = drawX + bw;
                firstOnRow = false;
            }
            cy = by + kBadgeHeight;
        }
    }
    // Normalize bottom rhythm to match every other section's
    // content-to-separator spacing. Pattern across the inspector
    // (IDENTITY / GEOMETRY / TYPOGRAPHY / BEHAVIOR / RENDER /
    // ANIMATION / all three EFFECTS): the last field-row advance
    // includes kInspectorRowH's trailing kInspectorFieldGap (=8 px)
    // past the field's bottom edge, then `cy += 4.0f;` literal, then
    // drawSeparator — totalling 12 px below the field bottom.
    //
    // The badge row has no row-pitch trailing (cy = by + kBadgeHeight
    // ends flush at the badge bottom), so we add kInspectorFieldGap
    // explicitly to put cy in the same position a field row would
    // leave it, then the matching `cy += 4.0f` lands the separator
    // at the identical 12-px gap. Result: TYPE's content-to-
    // separator spacing is visually indistinguishable from every
    // other section.
    cy += kInspectorFieldGap;
    cy += 4.0f;
    drawSeparator();

    // ── IDENTITY ── (leaf-only, OPEN by default; EDITABLE in 5b-2)
    // role + id text fields. Renaming role triggers the inline warning
    // below the field at edit time; commit-time collision check (scoped to
    // the active profile) rejects any rename that would produce a duplicate
    // effective key in p.zones.
    if (zc) {
        if (drawSectionHeader(InspectorSectionKeys::kIdentity, L"IDENTITY",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/false))
        {
            // revert: role/id back to the normal separate-column form (label in the left
            // key column, value in the full-width lozenge) — matches the BEHAVIOR section's
            // alignment / layout_mode / sync_group rows so IDENTITY reads as part of the
            // same vocabulary. The text-prefix variant (drawEditableTextFieldPrefix + the
            // kFieldPrefixSlotTextW slot + RoleId/ZoneId entries in InspectorPrefixGlyph /
            // InspectorPrefixSlotW / InspectorPrefixGap) is left intact but dormant — no
            // live call site uses it after this revert. Keeping the machinery in place so
            // it can be re-enabled by flipping these two call sites back without
            // re-implementing the text-prefix path; the dormant gate
            // tests/text_prefix_field_editing.ps1 documents and could re-verify the dormant
            // code if revived.
            drawEditableTextField(L"role", InspectorFieldId::RoleId,
                                  zc->role, L"(empty)", sd.zoneId);

            // Inline rename warning — renders only when the role field is focused, so users
            // learn the cascade only at the moment they're authoring it. Same load-bearing
            // copy principle as A3 (WHAT happens + WHERE to look).
            const bool roleFocused =
                s_edit.field == InspectorFieldId::RoleId &&
                s_edit.profileIdx == g_activeProfileIdx &&
                s_edit.zoneId == sd.zoneId;
            if (roleFocused) {
                drawRationaleText(
                    L"Role binds content, effects, and animation "
                    L"overrides. Renaming will leave those bindings "
                    L"on the old name — recompile warnings will list "
                    L"any that no longer resolve.");
            }

            drawEditableTextField(L"id", InspectorFieldId::ZoneId,
                                  zc->id, L"(inherits role)", sd.zoneId);
            cy += 4.0f;
        }
        drawSeparator();
    }

    // ── GEOMETRY ── (collapsible, OPEN by default; EDITABLE per A7)
    //
    // A7 affordance matrix (mirrors Editor_CommitDrag's resize-predicate):
    //   • Manual-coord parent (p.layout.type == None) → all 4 fields free
    //   • Row parent → main-axis width pushes siblings via size; cross-axis height sets
    //     LayoutChild.height (clips within cross extent). BOTH axes editable.
    //   • Column parent → mirror of Row (height main, width cross).
    //   • Grid cell parent → both axes editable, shrink-only constraint enforced at commit
    //     (5a-5).
    //   • Containers → size + position read-only (containers aren't the authoring surface).
    //
    // Position is only authorable on manual-coord profiles. On declarative profiles the
    // parent layout solves position; user can't override.
    //
    // Note (P22 strengthening, surfaced during 5a-4): the plan-entry A7 claim that
    // cross-axis edit is DISABLED for Row/Column was wrong — grepping Editor_CommitDrag
    // (editor_input.cpp) shows both axes mutate LayoutChild storage on drag-resize. The
    // load-bearing invariant "typed edit and drag-resize cannot diverge" trumps the plan's
    // letter; cross-axis is editable per resize parity. Section label is "CONTAINER" when
    // the selection is a container (root or nested) and "GEOMETRY" otherwise — keeps the
    // same persistent collapse-state key (InspectorSectionKeys::kGeometry) so the header's
    // open/closed memory survives selection swaps.
    const wchar_t* geomSectionLabel = sd.isContainer ? L"CONTAINER" : L"GEOMETRY";
    if (drawSectionHeader(InspectorSectionKeys::kGeometry, geomSectionLabel,
                          /*collapsible=*/true, /*defaultCollapsed=*/false))
    {
        // authored-resolution side-cache was reverted — geometry now reads from the LIVE
        // p.debugRects (sd) so the inspector reflects the actual current canvas size. When
        // the user resizes / maximizes the editor window, size.w/size.h track the new
        // dimensions instead of staying pinned to the 1920-anchored broadcast readout.
        const auto& sdGeo = sd;

        // B: position is now read-only for every shape — the absolute layout type retired
        // alongside its x/y typed-edit. The inspector displays compiled x/y (solver output)
        // but never commits an authored position.
        const bool posEditable  = false;
        // Size editability cases:
        //   • Leaf or nested container (editChild != nullptr): standard
        //     LayoutChild commit path (lc->size / width / height per
        //     parent type).
        //   • Root container (isContainer && !editChild): canvas-level
        //     commit — size.w writes pp.containerWidth, size.h writes
        //     pp.containerHeight. Both are drafty per-profile artboard
        //     dimensions with identical lifecycles; Ctrl+S persists them
        //     to the per-profile JSON file via SerializeProfileToFile.
        const bool isRootContainer = sd.isContainer && !sd.editChild;
        const bool sizeEditable    = sd.editChild != nullptr || isRootContainer;

        // Geometry uses paired prefix rows. X+Y share one row, W+H share the next —
        // half-width lozenges with the label glyph rendered INSIDE the lozenge as a
        // fixed-width prefix slot. Replaces the four full-width drawEditableNumField rows
        // with two drawPairedPrefixRow calls. Section height:
        //   before — 4 rows × 32 = 128 px
        //   after  — 2 rows × 32 =  64 px (−64 px Geometry shrink)
        // The behavior surface for the four field ids is unchanged: same posEditable /
        // sizeEditable gates, same hit-rect publish for the editable fields, same focus →
        // commit lifecycle. The differences are visual (prefix slot, paired layout,
        // narrower value region) and the click-hit-test variant
        // (InspectorHitTestClickToCaretPrefix accounts for the prefix offset).

        // Position pair (X + Y) — posEditable=false today, so both render
        // as Disabled prefix fields with no hit-rect publish (clicking is
        // a no-op). The inline rationale below explains why.
        drawPairedPrefixRow(L"X", InspectorFieldId::PositionX,
                            posEditable, sd.outerX,
                            L"Y", InspectorFieldId::PositionY,
                            posEditable, sd.outerY,
                            sd.zoneId);
        if (!sd.isContainer) {
            // Position is always solved by the parent layout post-32.4; adjust via parent's
            // gap, padding, or sibling sizes.
            drawRationaleText(L"Position is solved by the parent layout — "
                              L"adjust via parent's gap, padding, or "
                              L"sibling sizes.");
        }

        // Size pair (W + H) — editable when sizeEditable holds (leaf /
        // nested container / root container). Standard prefix-field
        // editing: click value → focus, type → buffer, Enter → commit.
        drawPairedPrefixRow(L"W", InspectorFieldId::SizeW,
                            sizeEditable, sdGeo.outerW,
                            L"H", InspectorFieldId::SizeH,
                            sizeEditable, sdGeo.outerH,
                            sd.zoneId);

        // Inner-dim row (read-only — derived from padding, not edited here).
        const bool padded =
            sdGeo.outerX != sdGeo.innerX || sdGeo.outerY != sdGeo.innerY ||
            sdGeo.outerW != sdGeo.innerW || sdGeo.outerH != sdGeo.innerH;
        if (padded) {
            wchar_t buf[64];
            wchar_t w[32], h[32];
            InspectorFormatNumber(sdGeo.innerW, w, 32);
            InspectorFormatNumber(sdGeo.innerH, h, 32);
            _snwprintf_s(buf, _TRUNCATE, L"%ls × %ls", w, h);
            drawKeyVal(L"inner", buf);
        }

        // Grid cell row + shrink-only rationale (existing, retained).
        if (sd.gridCol >= 0) {
            wchar_t buf[96];
            if (sd.colSpan > 1 || sd.rowSpan > 1)
                swprintf_s(buf, L"col %d, row %d · %d × %d",
                           sd.gridCol, sd.gridRow, sd.colSpan, sd.rowSpan);
            else
                swprintf_s(buf, L"col %d, row %d", sd.gridCol, sd.gridRow);
            drawKeyVal(L"cell", buf);
            // Caption-flow: single sentence wrapping at the content-column boundary at the
            // caption's natural line height. Pre-fix this was two manually-split
            // drawValueLine calls at the 32px row pitch, producing a paragraph-sized gap
            // mid-sentence on the wrapped line — the same class of bug the STRUCTURE +
            // IDENTITY captions resolved via drawCaptionFlow. The Sibling-site audit
            // follow-up) confirmed this was the last caption site not going through the
            // helper.
            drawRationaleText(L"Grid cell — resize shrinks leaf within "
                              L"cell only (no neighbor push).");
        }
        cy += 4.0f;
    }
    drawSeparator();

    // ── GRID ── (container-only, gated on sd.type == LayoutType::Grid)
    //
    // Grid container configurator.
    //   • Big "R×C" header (Bold 28 Geist) + "rowGap px / colGap px" caption underneath.
    //     Both live — reflect the model on every edit. "20px / 4px").
    //   • 2×2 pill grid via drawPairedPrefixRow ×2: Rows + Cols, then RowGap + ColGap.
    //     CLICK-TO-TYPE only this slice; drag-scrub and matrix drag-pick layer on without
    //     touching the click-to-type path.
    //   • 12×10 dot matrix display-only preview.
    //
    // Section is collapsible; OPEN by default (the primary config surface for grid
    // containers — collapsed feels wrong for the selected-grid-container affordance).
    if (sd.isContainer && sd.type == LayoutType::Grid) {
        if (drawSectionHeader(InspectorSectionKeys::kGrid, L"GRID",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/false))
        {
            ProfileLayout* gridPL = sd.editChild
                                      ? sd.editChild->nested.get()
                                      : sd.editParent;
            if (gridPL && gridPL->type == LayoutType::Grid) {
                const int gRows = gridPL->rows;
                const int gCols = gridPL->columns;
                const int gRG   = gridPL->rowGap;
                const int gCG   = gridPL->columnGap;

                // ── Header block ──
                // Big "R×C" (Bold 28 Geist) on its own row; caption
                // "RgPx / CgPx" below it. Header line height calibrated
                // to give the 28pt glyphs breathing room.
                constexpr float kGridHeaderBigH      = 36.0f;
                constexpr float kGridHeaderCaptionH  = 20.0f;
                if (cy + kGridHeaderBigH + kGridHeaderCaptionH < cyMax) {
                    wchar_t hbuf[64];
                    swprintf_s(hbuf, L"%d×%d", gRows, gCols);
                    if (g_dw && g_fmtGridSectionHeader) {
                        IDWriteTextLayout* hl = nullptr;
                        const UINT32 hlen = (UINT32)wcslen(hbuf);
                        if (SUCCEEDED(g_dw->CreateTextLayout(
                                hbuf, hlen, g_fmtGridSectionHeader,
                                cxW, kGridHeaderBigH, &hl)) && hl)
                        {
                            if (g_typoTnum) {
                                hl->SetTypography(g_typoTnum,
                                                  DWRITE_TEXT_RANGE{0, hlen});
                            }
                            g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
                            g_rt->DrawTextLayout({cx0, cy}, hl, g_dynBrush);
                            hl->Release();
                        }
                    }
                    cy += kGridHeaderBigH;

                    // Caption: "<rowGap>px row / <colGap>px col" — both
                    // axes always emitted, with axis labels disambiguating
                    // which gap is which (the pills below carry only
                    // axis icons, so the verbal axis tag lives here).
                    wchar_t cbuf[64];
                    swprintf_s(cbuf, L"%dpx row / %dpx col", gRG, gCG);
                    g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
                    if (g_dw && g_fmtInspectorCaption) {
                        IDWriteTextLayout* cl = nullptr;
                        const UINT32 clen = (UINT32)wcslen(cbuf);
                        if (SUCCEEDED(g_dw->CreateTextLayout(
                                cbuf, clen, g_fmtInspectorCaption,
                                cxW, kGridHeaderCaptionH, &cl)) && cl)
                        {
                            if (g_typoTnum) {
                                cl->SetTypography(g_typoTnum,
                                                  DWRITE_TEXT_RANGE{0, clen});
                            }
                            g_rt->DrawTextLayout({cx0, cy}, cl, g_dynBrush);
                            cl->Release();
                        }
                    }
                    cy += kGridHeaderCaptionH;
                    cy += EditorSpacing::s12;
                }

                // ── 2×2 pill grid ──
                // Reuses drawPairedPrefixRow + drawEditableNumFieldPrefix
                // unchanged — the 4 new InspectorFieldId values route
                // through the existing FocusableNumber field-hit machinery
                // and the new GridParams commit branch above.
                // Prefix glyphs: single-char to fit the existing 20-px
                // numeric prefix slot. Uppercase R/C = counts (rows /
                // columns); lowercase r/c = the gap on the matching
                // axis (row-gap / column-gap). ASCII-only — Geist-
                // ExtraBold lacks reliable coverage for the bidirectional-
                // arrow glyphs (↕ falls back to a different codepoint
                // entirely). The R/r and C/c visual hierarchy reads
                // cleanly as count → gap on each axis. Future visual
                // polish can swap to hand-drawn icons in a dedicated
                // asset path.
                // Top row (R/C counts): rows-2 / columns-2 icons —
                // axis glyphs.
                // Bottom row (r/c gaps): between-horizontal-start /
                // between-vertical-start icons — gap-specific glyphs
                // that read as "spacing between two stacked / side-by-
                // side blocks." Distinct from the count icons so the
                // count vs gap purpose is visually evident at a glance
                // (in addition to the "<rowGap>px row / <colGap>px col"
                // caption above). R/r/C/c text glyphs stay as the
                // cache-miss fallback.
                drawPairedPrefixRow(L"R", InspectorFieldId::GridRows,
                                    /*enabled*/true, (float)gRows,
                                    L"C", InspectorFieldId::GridCols,
                                    /*enabled*/true, (float)gCols,
                                    sd.zoneId,
                                    /*leftIcon*/ L"rows-2.svg",
                                    /*leftSuffix*/ nullptr,
                                    /*rightIcon*/ L"columns-2.svg",
                                    /*rightSuffix*/ nullptr);
                drawPairedPrefixRow(L"r", InspectorFieldId::GridRowGap,
                                    /*enabled*/true, (float)gRG,
                                    L"c", InspectorFieldId::GridColGap,
                                    /*enabled*/true, (float)gCG,
                                    sd.zoneId,
                                    /*leftIcon*/ L"between-horizontal-start.svg",
                                    /*leftSuffix*/ nullptr,
                                    /*rightIcon*/ L"between-vertical-start.svg",
                                    /*rightSuffix*/ nullptr);

                // ── GRID polish — refuse-legibility hint slot ── RESERVED slot (always
                // allocates kGridHintSlotH height, empty when no refuse is in flight) — the
                // matrix never shifts when the hint appears or clears, which keeps the dot
                // grid as a stable spatial anchor for the eye.
                //
                // Renders single-line at caption-tier line height. All four refuse messages
                // ("Max 12 columns", "Max 10 rows", "Gap too large for this container",
                // "Can't shrink below N children") fit comfortably on one line at the
                // inspector content width — no wrap needed. drawCaptionFlow could wrap if a
                // future message grew long, but the single-line path keeps the slot a known
                // fixed height (predictable matrix position, no jump from a wrap).
                //
                // Pin: only renders if profileIdx + zoneId match THIS grid's identity
                // (sd.zoneId — empty for container grids, matches the typed-commit +
                // matrix-click pinning). Cross-selection visit doesn't show another grid's
                // leftover hint.
                constexpr float kGridHintSlotH    = 18.0f;
                constexpr float kGridHintGapAbove = EditorSpacing::s4;
                constexpr float kGridHintGapBelow = EditorSemantic::gapTight;
                cy += kGridHintGapAbove;
                if (cy + kGridHintSlotH < cyMax) {
                    const bool hintMatches =
                        s_refuseHint.active &&
                        s_refuseHint.profileIdx == g_activeProfileIdx &&
                        s_refuseHint.zoneId == sd.zoneId &&
                        !s_refuseHint.text.empty();
                    if (hintMatches && g_dw && g_fmtInspectorCaption) {
                        // Container-badge coral — same constant the badge
                        // and the flash use. Single source of truth.
                        const D2D1_COLOR_F coral =
                            kBadgeStyles[(int)InspectorBadgeKind::Container].border;
                        IDWriteTextLayout* hl = nullptr;
                        const UINT32 hlen = (UINT32)s_refuseHint.text.size();
                        if (SUCCEEDED(g_dw->CreateTextLayout(
                                s_refuseHint.text.c_str(), hlen,
                                g_fmtInspectorCaption,
                                cxW, kGridHintSlotH, &hl)) && hl)
                        {
                            // NEAR so glyphs sit at the slot's top (the
                            // 10000-tall caption-flow workaround isn't
                            // needed here — slot height is exact).
                            hl->SetParagraphAlignment(
                                DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                            hl->SetMaxWidth(cxW);
                            // No wrap — single line. If a future message
                            // grew past cxW it would clip; today's
                            // messages all fit comfortably.
                            hl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                            g_dynBrush->SetColor(alphaScale(coral, fade));
                            g_rt->DrawTextLayout({cx0, cy}, hl, g_dynBrush);
                            hl->Release();
                        }
                    }
                    cy += kGridHintSlotH;
                }
                cy += kGridHintGapBelow;

                // ── Matrix (display-only) ── 12×10 dot grid. Each dot is a small rounded
                // square (kDotSize square, kDotRadius corner). Centered within the content
                // column so the matrix sits visually balanced against the header above it.
                constexpr int   kMatrixMaxCols = 12;
                constexpr int   kMatrixMaxRows = 10;
                constexpr float kDotSize       = 14.0f;
                constexpr float kDotGap        = 3.0f;
                constexpr float kDotRadius     = 3.0f;
                const float matrixW =
                    kMatrixMaxCols * kDotSize + (kMatrixMaxCols - 1) * kDotGap;
                const float matrixH =
                    kMatrixMaxRows * kDotSize + (kMatrixMaxRows - 1) * kDotGap;

                if (cy + matrixH + EditorSpacing::s4 < cyMax) {
                    const float matrixX = cx0 + std::max(0.0f, (cxW - matrixW) * 0.5f);
                    const float matrixY = cy;

                    // Publish matrix-hit so HandleClick can route an LBDOWN inside the dot
                    // grid to the matrix-pick path. Origin + pitch captured here so the
                    // hit-test math stays in one place (avoids per-call recomputation in
                    // the input handlers).
                    s_matrixHit.present     = true;
                    s_matrixHit.rect        = {matrixX, matrixY,
                                               matrixX + matrixW,
                                               matrixY + matrixH};
                    s_matrixHit.originX     = matrixX;
                    s_matrixHit.originY     = matrixY;
                    s_matrixHit.dotPitchX   = kDotSize + kDotGap;
                    s_matrixHit.dotPitchY   = kDotSize + kDotGap;
                    s_matrixHit.maxCols     = kMatrixMaxCols;
                    s_matrixHit.maxRows     = kMatrixMaxRows;
                    s_matrixHit.profileIdx  = g_activeProfileIdx;
                    s_matrixHit.rectIdx     = g_editorSelectIdx;
                    // Trace the matrix's client-space bounds so the
                    // smoke harness can target dots without re-deriving
                    // the inspector layout math.
                    if (Editor_InspectorTraceEnabled()) {
                        wchar_t tb[256];
                        swprintf_s(tb,
                            L"[inspector] matrix-rect profile=%d x=%d y=%d w=%d h=%d "
                            L"pitchX=%d pitchY=%d maxCols=%d maxRows=%d\n",
                            g_activeProfileIdx,
                            (int)matrixX, (int)matrixY,
                            (int)matrixW, (int)matrixH,
                            (int)(kDotSize + kDotGap),
                            (int)(kDotSize + kDotGap),
                            kMatrixMaxCols, kMatrixMaxRows);
                        Editor_InspectorTrace(tb);
                    }

                    // Visual states (matrix-only — pills above use the
                    // standard recessed field-lozenge; not touched here):
                    //   • Every dot: base fill + REVERSED field gradient
                    //                (light-top, dark-bottom). The field
                    //                lozenge reads recessed (dark-top,
                    //                light-bottom — "you type into it");
                    //                the matrix dots are buttons, so the
                    //                gradient is flipped to read raised /
                    //                embossed ("you click them"). All
                    //                dots get the raised treatment — the
                    //                full 12×10 grid is the clickable
                    //                surface, not just the lit subset.
                    //   • unlit dot:    base fill + faint inspectorKey
                    //                   stroke (dim border).
                    //   • idle-lit dot: base fill + brighter inspectorValue
                    //                   stroke — "this cell exists in
                    //                   the current grid."
                    //   • hover-preview cell: inspectorAccent FILL +
                    //                   accent stroke. Lit region =
                    //                   corner-to-cursor (1,1)→(hoverCols,
                    //                   hoverRows). PULSES gently (alpha
                    //                   breathing on the accent fill)
                    //                   while hovered — same g_animTime-
                    //                   driven cosine modulation the
                    //                   field focus pulse uses; main
                    //                   loop already renders every frame
                    //                   so no extra invalidation needed.
                    //                   Idle cells do NOT pulse.
                    // Hover OVERRIDES idle while active.
                    const D2D1_COLOR_F idleLitStroke = alphaScale(th.inspectorValue, fade);
                    D2D1_COLOR_F unlitStroke = th.inspectorKey;
                    unlitStroke.a *= 0.45f * fade;
                    D2D1_COLOR_F idleFill = kInsFieldBaseFill;
                    idleFill.a *= fade;
                    // Hover stroke muted (~0.55 of accent) so the lit
                    // region reads as a soft glow rather than a hard
                    // bright outline.
                    D2D1_COLOR_F hoverStroke = th.inspectorAccent;
                    hoverStroke.a *= 0.55f * fade;

                    const bool hoverActive = s_matrixHover.active &&
                                             s_matrixHover.profileIdx == g_activeProfileIdx &&
                                             s_matrixHover.rectIdx    == g_editorSelectIdx;
                    const int hoverCols = hoverActive ? s_matrixHover.hoverCols : 0;
                    const int hoverRows = hoverActive ? s_matrixHover.hoverRows : 0;

                    // Reversed gradient brush — created ONCE per matrix
                    // render and repositioned per dot via SetStartPoint /
                    // SetEndPoint (same pattern as g_clockFade /
                    // g_brandShadow in main.cpp). Flipped vs the field
                    // lozenge: top = kInsFieldGradBotEnabled (light),
                    // bottom = kInsFieldGradTopEnabled (dark) →
                    // raised/embossed read.
                    ID2D1LinearGradientBrush* dotGrad = MakeAlphaRampBrush(
                        { matrixX, matrixY },
                        { matrixX, matrixY + kDotSize },
                        alphaScale(kInsFieldGradBotEnabled, fade),
                        alphaScale(kInsFieldGradTopEnabled, fade));

                    // Hover-pulse t — same cosine breathing curve as the
                    // field focus pulse (kFocusPulseRate / kFocusPulseAmp
                    // are the canonical knobs). Computed once per frame;
                    // applied to every hover-region cell so the breath
                    // is coherent across the region (not per-cell phase
                    // drift). Alpha-modulation rather than RGB scaling
                    // since the accent color is near-white — RGB scaling
                    // saturates clamped, alpha modulation actually shows.
                    const float hoverPulseT = hoverActive
                        ? 0.5f * (1.0f - cosf((float)g_animTime * kFocusPulseRate))
                        : 0.0f;
                    // Hover accent baseline ~0.40 alpha (significantly
                    // muted vs full-bright accent — the matrix sits in
                    // a dark panel and saturated white reads as
                    // screaming). Pulse modulates ~0.20 below baseline:
                    // alpha sweeps [0.20, 0.40] across the breath cycle
                    // — clearly visible motion without bright peaks.
                    constexpr float kMatrixHoverFillBase = 0.40f;
                    constexpr float kMatrixHoverPulseAmp = 0.20f;
                    const float hoverFillAlpha =
                        (kMatrixHoverFillBase - kMatrixHoverPulseAmp * hoverPulseT) * fade;
                    D2D1_COLOR_F hoverFill = th.inspectorAccent;
                    hoverFill.a = hoverFillAlpha;

                    for (int r = 0; r < kMatrixMaxRows; ++r) {
                        for (int c = 0; c < kMatrixMaxCols; ++c) {
                            const bool inHover = hoverActive &&
                                                 (r < hoverRows) && (c < hoverCols);
                            const bool inIdle  = !hoverActive &&
                                                 (r < gRows) && (c < gCols);
                            const float dx = matrixX + c * (kDotSize + kDotGap);
                            const float dy = matrixY + r * (kDotSize + kDotGap);
                            const D2D1_ROUNDED_RECT rr = {
                                {dx, dy, dx + kDotSize, dy + kDotSize},
                                kDotRadius, kDotRadius
                            };

                            // Layer 1: base solid fill. Accent on hover
                            // cells (pulse-modulated alpha), dark idle
                            // fill on everything else.
                            if (inHover) {
                                g_dynBrush->SetColor(hoverFill);
                            } else {
                                g_dynBrush->SetColor(idleFill);
                            }
                            g_rt->FillRoundedRectangle(rr, g_dynBrush);

                            // Layer 2: reversed vertical gradient (raised
                            // look). Same brush, reanchored to the
                            // current dot's top/bottom.
                            if (dotGrad) {
                                dotGrad->SetStartPoint({ dx, dy });
                                dotGrad->SetEndPoint  ({ dx, dy + kDotSize });
                                g_rt->FillRoundedRectangle(rr, dotGrad);
                            }

                            // Layer 3: stroke (idle/hover/unlit).
                            if (inHover) {
                                g_dynBrush->SetColor(hoverStroke);
                                g_rt->DrawRoundedRectangle(rr, g_dynBrush, 1.0f);
                            } else {
                                g_dynBrush->SetColor(inIdle ? idleLitStroke : unlitStroke);
                                g_rt->DrawRoundedRectangle(rr, g_dynBrush,
                                                           inIdle ? 1.0f : 0.75f);
                            }
                        }
                    }
                    if (dotGrad) dotGrad->Release();

                    // refuse-flash overlay on the matrix bounds. Fires when a click landed
                    // on an orphaning rows×cols and the commit branch triggered
                    // InspectorTriggerFieldFlash with field=GridMatrix.
                    //
                    // GRID polish — TRIPLE-PULSE flash. Total window =
                    // kInspectorMatrixFlashDurationSec (~900 ms). Per-pulse alpha is the
                    // same linear fade-out as the single field flash, but repeated 3 times
                    // back-to-back. fmod(elapsed, pulseLen) wraps elapsed into each pulse's
                    // local 0→pulseLen interval; alpha drops 1.0 → 0.0 within each pulse,
                    // then snaps back to 1.0 at the pulse boundary. The snap is the
                    // load-bearing visual cue — it's what makes the eye count
                    // "blink-blink-blink" instead of seeing one long fade.
                    if (s_flash.field == InspectorFieldId::GridMatrix &&
                        s_flash.profileIdx == g_activeProfileIdx)
                    {
                        const double elapsed = g_animTime - s_flash.startT;
                        if (elapsed >= 0.0 &&
                            elapsed < kInspectorMatrixFlashDurationSec)
                        {
                            const double pulseLen = kInspectorFlashDurationSec;
                            const double tInPulse =
                                std::fmod(elapsed, pulseLen) / pulseLen;
                            const float  pulseAlpha = (float)(1.0 - tInPulse);
                            D2D1_COLOR_F flashCol = s_flash.color;
                            flashCol.a *= pulseAlpha * fade;
                            g_dynBrush->SetColor(flashCol);
                            const D2D1_ROUNDED_RECT outline = {
                                {matrixX - 2.0f, matrixY - 2.0f,
                                 matrixX + matrixW + 2.0f,
                                 matrixY + matrixH + 2.0f},
                                kDotRadius + 1.0f, kDotRadius + 1.0f
                            };
                            g_rt->DrawRoundedRectangle(outline, g_dynBrush, 1.5f);
                        }
                    }

                    // Trailing space below the matrix matches the
                    // kInspectorFieldGap (8) that drawPairedPrefixRow
                    // leaves below the last pill in CONTAINER's W/H
                    // row — keeps section footers visually consistent
                    // (matrix-bottom → separator = pill-bottom →
                    // separator = 12 px, after the outer cy += 4
                    // below).
                    cy += matrixH + EditorSemantic::gapTight;
                }
            }
            cy += EditorSpacing::s4;
        }
        drawSeparator();
    }

    // ── TYPOGRAPHY ── (leaf-only, COLLAPSED by default; EDITABLE in 5b-6)
    // Nullable-override widgets (font_size, scroll_speed): zero value renders "(inherited)"
    // in muted key color; non-zero renders the override. Type 0 explicitly to clear the
    // override. Schema verifier at render_layout.cpp confirmed both fields share the
    // 0=inherit semantic (no reset-glyph asymmetry).
    //
    // Font: font_family picker (above font_size) — picker row over system-installed
    // families with "(inherit)" reset.
    if (zc) {
        if (drawSectionHeader(InspectorSectionKeys::kTypography,
                              L"TYPOGRAPHY",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/true))
        {
            // font_family — picker row. Same chevron-down rhythm as the
            // SyncGroup picker; "(inherit)" in muted key color when empty,
            // family name in value color otherwise.
            //
            // Polish #6: when a non-empty family is absent from BOTH the
            // bundled collection (g_fontColl — carries Geist) and the
            // system collection (g_sysColl — installed OS fonts), render
            // dimmed + asterisk to flag a font that won't render as-
            // authored. Checking both collections (not just g_sysColl)
            // mirrors the renderer's actual resolution path in
            // render_layout.cpp — so explicit `fontFamily: "Geist"`
            // (bundled, no system entry) doesn't get a false positive.
            if (cy + kInspectorRowH < cyMax) {
                const float keyW = cxW * kInspectorLabelColRatio;
                g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
                g_rt->DrawTextW(L"font_family", 11, g_fmtInspectorValue,
                                D2D1_RECT_F{cx0, cy,
                                            cx0 + keyW,
                                            cy + kInspectorFieldH},
                                g_dynBrush);
                const float valLeft = cx0 + keyW;
                const D2D1_RECT_F valRect = {valLeft, cy, cx1,
                                             cy + kInspectorFieldH};
                bool familyMissing = false;
                if (!zc->fontFamily.empty()) {
                    UINT32 dummyIdx = 0;
                    BOOL existsBundled = FALSE;
                    BOOL existsSystem  = FALSE;
                    if (g_fontColl) {
                        (void)g_fontColl->FindFamilyName(zc->fontFamily.c_str(),
                                                         &dummyIdx, &existsBundled);
                    }
                    if (!existsBundled && g_sysColl) {
                        (void)g_sysColl->FindFamilyName(zc->fontFamily.c_str(),
                                                        &dummyIdx, &existsSystem);
                    }
                    familyMissing = !(existsBundled || existsSystem);
                }
                std::wstring shownStr;
                if (zc->fontFamily.empty()) {
                    shownStr = L"(inherit)";
                } else if (familyMissing) {
                    shownStr = zc->fontFamily + L"*";   // no space — "Roboto*", not "Roboto *"
                } else {
                    shownStr = zc->fontFamily;
                }
                D2D1_COLOR_F valCol = (zc->fontFamily.empty() || familyMissing)
                                       ? th.inspectorKey      // muted: empty (inherit) OR missing
                                       : th.inspectorValue;   // bright: resolves locally
                g_dynBrush->SetColor(alphaScale(valCol, fade));
                g_rt->DrawTextW(shownStr.c_str(), (UINT32)shownStr.size(),
                                g_fmtInspectorValue,
                                D2D1_RECT_F{valRect.left, cy,
                                            valRect.right - 14.0f,
                                            cy + kInspectorFieldH},
                                g_dynBrush);
                DrawInspectorChevron({valRect.right - 12.0f, cy,
                                      valRect.right,
                                      cy + kInspectorFieldH},
                                     th, fade);
                s_fieldHits.push_back({
                    valRect, InspectorFieldId::FontFamily,
                    InspectorWidgetKind::FontFamilyPicker,
                    g_activeProfileIdx, sd.zoneId,
                    zc->fontFamily
                });
                InspectorTraceFieldRect(InspectorFieldId::FontFamily,
                                        valRect,
                                        g_activeProfileIdx, sd.zoneId);
                // Polish #6: publish the missing flag + value-column rect
                // so Editor_Inspector_HandleMouseMove can drive the
                // tooltip dwell, and so the deferred tooltip draw at
                // the END of RenderInspectorPanel knows where/whether
                // to paint. Hover region is the full value rect
                // (matches the click hit-rect) — symmetric, and the
                // dwell delay prevents accidental tooltips during a
                // quick pass en route to opening the picker.
                //
                // The tooltip is NOT drawn here — rendering inline
                // would let the rows below (font_size, scroll_speed,
                // and subsequent BEHAVIOR / RENDER / ANIMATION /
                // BACKGROUND sections) paint over the tooltip panel.
                // Deferred draw runs after the entire body finishes.
                s_lastFontRow.missing = familyMissing;
                s_lastFontRow.rect    = valRect;
                cy += kInspectorRowH;
            }
            // weight + italic dropdowns. Below the family picker so the rows read
            // top-to-bottom in increasing specificity: family → weight → italic → size →
            // scroll. Both are drawEditableDropdown (existing inspector vocab) — click
            // opens an Editor_ShowPopup with the fixed preset list (six items for weight,
            // three for italic). Display labels come from FontWeightDisplay /
            // FontItalicDisplay; popup builder and commit dispatch live alongside the
            // alignment / render-mode / shadow-side branches below.
            drawEditableDropdown(L"font_weight",
                                 InspectorFieldId::FontWeight,
                                 FontWeightDisplay(zc->fontWeight),
                                 sd.zoneId);
            drawEditableDropdown(L"font_style",
                                 InspectorFieldId::FontItalic,
                                 FontItalicDisplay(zc->fontItalic),
                                 sd.zoneId);
            drawEditableNullableNumField(L"font_size",
                                         InspectorFieldId::FontSize,
                                         zc->fontSize, L" px",
                                         sd.zoneId,
                                         /*showPresetChevron=*/true);
            drawEditableNullableNumField(L"scroll_speed",
                                         InspectorFieldId::ScrollSpeed,
                                         zc->scrollSpeed, L" px/s",
                                         sd.zoneId);
            cy += 4.0f;
        }
        drawSeparator();
    }

    // ── BEHAVIOR ── (leaf-only, OPEN by default) alignment editable via dropdown (5b-3);
    // layout_mode read-only (F20 deferral — see plan); sync_group still read-only until
    // 5b-5.
    if (zc) {
        if (drawSectionHeader(InspectorSectionKeys::kBehavior, L"BEHAVIOR",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/false))
        {
            drawEditableDropdown(L"alignment",
                                 InspectorFieldId::AlignmentDropdown,
                                 InspectorAlignStr(zc->hAlign),
                                 sd.zoneId);
            drawKeyVal(L"layout_mode", InspectorLayoutModeStr(zc->mode));

            // 5b-5: sync_group picker. When the field is focused (after
            // the popup's "(new...)" path entered Text edit), render as
            // a Text input via the shared drawEditableTextField widget.
            // Otherwise render as a picker (dropdown-style with chevron)
            // that opens the existing-groups + "(new...)" popup.
            const bool syncFocused =
                s_edit.field == InspectorFieldId::SyncGroup &&
                s_edit.profileIdx == g_activeProfileIdx &&
                s_edit.zoneId == sd.zoneId;
            if (syncFocused) {
                drawEditableTextField(L"sync_group",
                                      InspectorFieldId::SyncGroup,
                                      zc->syncGroup, L"(type a name)",
                                      sd.zoneId);
            } else {
                // Picker row — same chevron-down rhythm as Dropdown, but
                // publishes a SyncGroupPicker hit so the click handler
                // opens the existing-keys popup instead of the enum
                // dropdown.
                if (cy + kInspectorRowH < cyMax) {
                    const float keyW = cxW * kInspectorLabelColRatio;
                    g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
                    g_rt->DrawTextW(L"sync_group", 10, g_fmtInspectorValue,
                                    D2D1_RECT_F{cx0, cy,
                                                cx0 + keyW,
                                                cy + kInspectorFieldH},
                                    g_dynBrush);
                    const float valLeft = cx0 + keyW;
                    const D2D1_RECT_F valRect = {valLeft, cy, cx1,
                                                 cy + kInspectorFieldH};
                    const wchar_t* shown = zc->syncGroup.empty()
                                            ? L"(independent)"
                                            : zc->syncGroup.c_str();
                    D2D1_COLOR_F valCol = zc->syncGroup.empty()
                                           ? th.inspectorKey
                                           : th.inspectorValue;
                    g_dynBrush->SetColor(alphaScale(valCol, fade));
                    g_rt->DrawTextW(shown, (UINT32)wcslen(shown),
                                    g_fmtInspectorValue,
                                    D2D1_RECT_F{valRect.left, cy,
                                                valRect.right - 14.0f,
                                                cy + kInspectorFieldH},
                                    g_dynBrush);
                    DrawInspectorChevron({valRect.right - 12.0f, cy,
                                          valRect.right,
                                          cy + kInspectorFieldH},
                                         th, fade);
                    s_fieldHits.push_back({
                        valRect, InspectorFieldId::SyncGroup,
                        InspectorWidgetKind::SyncGroupPicker,
                        g_activeProfileIdx, sd.zoneId,
                        zc->syncGroup
                    });
                    InspectorTraceFieldRect(InspectorFieldId::SyncGroup,
                                            valRect,
                                            g_activeProfileIdx, sd.zoneId);
                    cy += kInspectorRowH;
                }
            }
            cy += 4.0f;
        }
        drawSeparator();
    }

    // ── RENDER ── (leaf-only, COLLAPSED by default)
    // mode editable via dropdown (5b-3); edges / fade_edges via
    // MultiSelect (5b-4); fade_width via Number (5b-4).
    if (zc) {
        if (drawSectionHeader(InspectorSectionKeys::kRender, L"RENDER",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/true))
        {
            drawEditableDropdown(L"mode",
                                 InspectorFieldId::RenderModeDropdown,
                                 InspectorRenderModeStr(zc->renderMode),
                                 sd.zoneId);

            // 5b-4: edges + fade_edges multi-select.
            //   fade_edges checkboxes for top/bottom are perpetually
            //   disabled (no fadeTop/fadeBottom in the Edges schema —
            //   only left/right have fade support today). Render-time
            //   subset constraint: fade_edges[i] is disabled when
            //   edges[i] is false (the corresponding bit can't fade
            //   without a base edge to fade FROM).
            const InspectorCheckboxCell edgeCells[4] = {
                {L"L", InspectorFieldId::EdgesLeft,   zc->edges.left,   false},
                {L"R", InspectorFieldId::EdgesRight,  zc->edges.right,  false},
                {L"T", InspectorFieldId::EdgesTop,    zc->edges.top,    false},
                {L"B", InspectorFieldId::EdgesBottom, zc->edges.bottom, false},
            };
            drawEditableMultiSelectRow(L"edges", edgeCells, 4, sd.zoneId);

            const InspectorCheckboxCell fadeCells[2] = {
                {L"L", InspectorFieldId::FadeEdgesLeft,
                 zc->edges.fadeLeft, !zc->edges.left},
                {L"R", InspectorFieldId::FadeEdgesRight,
                 zc->edges.fadeRight, !zc->edges.right},
            };
            drawEditableMultiSelectRow(L"fade_edges", fadeCells, 2,
                                       sd.zoneId);

            drawEditableNumField(L"fade_width", InspectorFieldId::FadeWidth,
                                 /*enabled=*/true, zc->edges.fadeWidth,
                                 sd.zoneId);
            cy += 4.0f;
        }
        drawSeparator();
    }

    // ── ANIMATION ── (leaf-only, COLLAPSED by default)
    // sync_group leader / follower hint. README's sync_group section: the
    // first-declared zone with a given key is the leader; the rest follow.
    if (zc) {
        if (drawSectionHeader(InspectorSectionKeys::kAnimation,
                              L"ANIMATION",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/true))
        {
            if (zc->syncGroup.empty()) {
                drawKeyVal(L"sync", L"independent");
            } else {
                const ZoneConfig* leader =
                    InspectorFindSyncLeader(p, zc->syncGroup);
                if (!leader || leader == zc) {
                    wchar_t buf[96];
                    _snwprintf_s(buf, _TRUNCATE, L"leader '%ls'", zc->syncGroup.c_str());
                    drawKeyVal(L"sync", buf);
                } else {
                    wchar_t buf[96];
                    _snwprintf_s(buf, _TRUNCATE, L"follows '%ls'", zc->syncGroup.c_str());
                    drawKeyVal(L"sync", buf);
                    const std::wstring& leaderKey =
                        leader->id.empty() ? leader->role : leader->id;
                    drawKeyVal(L"leader", leaderKey.c_str());
                }
            }
            cy += 4.0f;
        }
        drawSeparator();
    }

    // ── EFFECTS (Background / Overlay / Shadow) ── Per A1: header only this slice +
    // enabled-indicator dot reflecting the region's configured enabled state. 5d adds the
    // gradient editor body. Lookup walks id → role (mirrors render-side resolution order).
    if (zc) {
        // Resolve the effects region by id (preferred) → role (fallback). Same lookup order
        // as the renderer at render_layout.cpp.
        auto findBgKey = [&](const ZoneConfig& z) -> const wchar_t* {
            const auto& m = ActiveEffectsConfig().regionBackgrounds;
            if (!z.id.empty() && m.find(z.id) != m.end())   return z.id.c_str();
            if (!z.role.empty() && m.find(z.role) != m.end()) return z.role.c_str();
            return nullptr;
        };
        auto findOvKey = [&](const ZoneConfig& z) -> const wchar_t* {
            const auto& m = ActiveEffectsConfig().regionOverlays;
            if (!z.id.empty() && m.find(z.id) != m.end())   return z.id.c_str();
            if (!z.role.empty() && m.find(z.role) != m.end()) return z.role.c_str();
            return nullptr;
        };

        const auto bgF = InspectorEffectFlagLookup(
            ActiveEffectsConfig().regionBackgrounds, *zc);
        if (drawSectionHeader(InspectorSectionKeys::kEffectsBackground,
                              L"BACKGROUND",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/true,
                              /*showIndicator=*/true,
                              /*indicatorOn=*/bgF.configured && bgF.enabled))
        {
            const wchar_t* bgKey = findBgKey(*zc);
            if (bgKey) {
                const auto& bgRegion =
                    ActiveEffectsConfig().regionBackgrounds.at(bgKey);
                // Gradient editor — interactive (Part 1). Resolve the live selected-stop
                // index, render, then publish the returned control geometry into
                // s_fieldHits so clicks land.
                const int selIdx = InspectorResolveSelectedStopIdx(
                    InspectorEffectsRegion::Background,
                    g_activeProfileIdx, sd.zoneId, bgRegion.gradient);
                const D2D1_RECT_F geRect = {cx0, cy, cx1, cy + 96.0f};
                GradientEditorHitLayout geHits;
                const float consumed =
                    Editor_GradientEditor_Render(geRect, bgRegion.gradient,
                                                  fade, selIdx,
                                                  s_inspectorMouse, &geHits);
                InspectorPublishGradientHits(
                    geHits, InspectorEffectsRegion::Background, sd.zoneId,
                    bgRegion.gradient);
                overlayGradientFocus(InspectorEffectsRegion::Background,
                                     sd.zoneId, geHits);
                cy += consumed;
            } else {
                drawValueLine(L"(not configured)",
                              th.inspectorKey, g_fmtInspectorValue);
            }
            // F33-4: enabled toggle. Renders even when not configured — clicking creates
            // the override with enabled=false (the create-on-edit semantic; commit path in
            // InspectorToggleEffectsEnabled handles the allocation). bgF.enabled defaults
            // to false when not configured, so the displayed state is honest.
            DrawInspectorToggle(cy, cyMax, cx0, cx1,
                                L"enabled",
                                InspectorFieldId::BackgroundEnabled,
                                bgF.configured ? bgF.enabled : true,
                                sd.zoneId, th, fade);
            cy += 4.0f;
        }
        drawSeparator();

        const auto ovF = InspectorEffectFlagLookup(
            ActiveEffectsConfig().regionOverlays, *zc);
        if (drawSectionHeader(InspectorSectionKeys::kEffectsOverlay,
                              L"OVERLAY",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/true,
                              /*showIndicator=*/true,
                              /*indicatorOn=*/ovF.configured && ovF.enabled))
        {
            const wchar_t* ovKey = findOvKey(*zc);
            float currentOpacity = RegionOverlay{}.opacity;
            if (ovKey) {
                const auto& ovRegion =
                    ActiveEffectsConfig().regionOverlays.at(ovKey);
                const int selIdx = InspectorResolveSelectedStopIdx(
                    InspectorEffectsRegion::Overlay,
                    g_activeProfileIdx, sd.zoneId, ovRegion.gradient);
                const D2D1_RECT_F geRect = {cx0, cy, cx1, cy + 96.0f};
                GradientEditorHitLayout geHits;
                const float consumed =
                    Editor_GradientEditor_Render(geRect, ovRegion.gradient,
                                                  fade, selIdx,
                                                  s_inspectorMouse, &geHits);
                InspectorPublishGradientHits(
                    geHits, InspectorEffectsRegion::Overlay, sd.zoneId,
                    ovRegion.gradient);
                overlayGradientFocus(InspectorEffectsRegion::Overlay,
                                     sd.zoneId, geHits);
                cy += consumed;
                currentOpacity = ovRegion.opacity;
            } else {
                drawValueLine(L"(not configured)",
                              th.inspectorKey, g_fmtInspectorValue);
            }
            // F33-4: opacity Number + enabled toggle. Defaults shown when not configured
            // (opacity 1.0 / enabled true from RegionOverlay's struct defaults).
            drawEditableNumField(L"opacity",
                                  InspectorFieldId::OverlayOpacity,
                                  /*enabled=*/true,
                                  currentOpacity,
                                  sd.zoneId);
            DrawInspectorToggle(cy, cyMax, cx0, cx1,
                                L"enabled",
                                InspectorFieldId::OverlayEnabled,
                                ovF.configured ? ovF.enabled : true,
                                sd.zoneId, th, fade);
            cy += 4.0f;
        }
        drawSeparator();

        const auto shF = InspectorEffectFlagLookup(
            ActiveEffectsConfig().regionShadows, *zc);
        if (drawSectionHeader(InspectorSectionKeys::kEffectsShadow,
                              L"SHADOW",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/true,
                              /*showIndicator=*/true,
                              /*indicatorOn=*/shF.configured && shF.enabled))
        {
            // F33-3: side dropdown + width + alpha; F33-4: enabled toggle. Defaults
            // (Right/14/0.95/enabled=true) shown when not configured — first edit allocates
            // the override via the create-on-edit path in InspectorCommitDropdown /
            // InspectorCommitFocusedField / InspectorToggleEffectsEnabled.
            const auto& shKeyZc = sd.zoneId;
            RegionShadow shDefaults;
            const RegionShadow* shCur = nullptr;
            {
                const auto& m = ActiveEffectsConfig().regionShadows;
                auto probe = [&](const std::wstring& k) -> const RegionShadow* {
                    if (k.empty()) return nullptr;
                    auto it = m.find(k);
                    return it != m.end() ? &it->second : nullptr;
                };
                shCur = probe(zc->id);
                if (!shCur) shCur = probe(zc->role);
            }
            const RegionShadow& shView = shCur ? *shCur : shDefaults;
            const wchar_t* sideStr = (shView.side == ShadowSide::Left)
                                       ? L"left" : L"right";
            drawEditableDropdown(L"side",
                                  InspectorFieldId::ShadowSide,
                                  sideStr,
                                  shKeyZc);
            drawEditableNumField(L"width",
                                  InspectorFieldId::ShadowWidth,
                                  /*enabled=*/true,
                                  shView.width,
                                  shKeyZc);
            drawEditableNumField(L"alpha",
                                  InspectorFieldId::ShadowAlpha,
                                  /*enabled=*/true,
                                  shView.alpha,
                                  shKeyZc);
            DrawInspectorToggle(cy, cyMax, cx0, cx1,
                                L"enabled",
                                InspectorFieldId::ShadowEnabled,
                                shView.enabled,
                                shKeyZc, th, fade);
            cy += 4.0f;
        }
        drawSeparator();
    }

    // ── STRUCTURE ── (collapsible, COLLAPSED by default; gate: non-empty
    // rationale per A5). The compile-time rationale string answers "why does
    // this rect look like this?" — kept as the last section because it's
    // reference info, not an actionable surface.
    if (!sd.rationale.empty()) {
        if (drawSectionHeader(InspectorSectionKeys::kStructure,
                              L"STRUCTURE",
                              /*collapsible=*/true,
                              /*defaultCollapsed=*/true))
        {
            // Caption-tier flowing wrap (foundation-slice refinement): sd.rationale renders
            // as a single continuous paragraph at the caption font's natural line height,
            // NOT row-by-row at kInspectorRowH. The pre-refinement loop manually wrapped at
            // 36 chars then called drawValueLine, which advanced cy by the editable-row
            // pitch (32px) per line — producing a paragraph-sized gap on what should be a
            // sentence wrap.
            drawCaptionFlow(sd.rationale.c_str(), th.inspectorValue);
            cy += EditorSpacing::s4;  // small breath before the trailing separator
        }
        drawSeparator();
    }

    // F34a — content height capture + end-of-frame clamp + clip pop. contentH is the total
    // content rendered in inner-content-space (with scrollY backed out so the value is
    // invariant to scroll position). End-of-frame clamp re-validates scrollY against this
    // frame's content so the NEXT frame's start-of-frame clamp uses fresh data — covers the
    // case where this frame's content shrank (a section just collapsed) leaving scrollY
    // momentarily past the new bottom.
    s_inspectorContentH = (cy + s_inspectorScrollY) - innerTop;
    {
        const float maxScroll = std::max(0.0f, s_inspectorContentH - innerH);
        if (s_inspectorScrollY > maxScroll) s_inspectorScrollY = maxScroll;
        if (s_inspectorScrollY < 0.0f)      s_inspectorScrollY = 0.0f;
    }

    g_rt->PopAxisAlignedClip();

    // Inspector scrollbar — routed through the shared primitive so
    // thumb-drag + track-page-step + hover tint match the popup +
    // (eventually) canvas viewport. Hidden when content fits. Rendered
    // AFTER the clip pop so the indicator isn't masked at scroll
    // extremes.
    //
    // Panel rect for the primitive: spans the inner-content area
    // vertically (innerTop / innerBottom) and the full outer width.
    // trackInsetTop/Bottom = 0 (innerTop / innerBottom are already
    // inset from the chrome); trackInsetRight = kInspectorScrollbarMarginR.
    Scrollbar::Params sbP;
    sbP.panelRect        = {outer.left, innerTop, outer.right, innerBottom};
    sbP.contentH         = s_inspectorContentH;
    sbP.scrollY          = s_inspectorScrollY;
    sbP.trackInsetTop    = 0.0f;
    sbP.trackInsetBottom = 0.0f;
    sbP.trackInsetRight  = kInspectorScrollbarMarginR;
    sbP.trackW           = kInspectorScrollbarW;
    sbP.minThumbPx       = kInspectorScrollbarMinThumb;
    sbP.trackCol         = th.inspectorSeparator;
    sbP.trackCol.a       = kInspectorScrollbarTrackA;
    sbP.thumbColIdle     = th.inspectorAccent;
    sbP.thumbColIdle.a   = kInspectorScrollbarThumbA;
    sbP.thumbColHover    = th.inspectorAccent;
    sbP.thumbColHover.a  = kInspectorScrollbarThumbA + 0.20f;   // ~+50% over idle
    sbP.thumbColDrag     = th.inspectorAccent;
    sbP.thumbColDrag.a   = 0.85f;                                // pinned bright while dragging
    sbP.fade             = fade;
    const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
    Scrollbar::Draw(sbG, sbP, s_inspectorSbThumbHover, s_inspectorSbDrag.active);

    // Stamp the panel/content for input hit-tests on the next frame's
    // mouse events (the inspector's input shims read these instead of
    // recomputing layout in the input path).
    s_inspectorScrollPanelRect = sbP.panelRect;
    s_inspectorScrollContentH  = s_inspectorContentH;
    s_inspectorScrollFrameValid = sbG.hasOverflow;

    // Polish #6: deferred font-row missing-hint tooltip draw. Lives at the
    // very end of the inspector body so it paints on top of every other
    // row + section (font_size / scroll_speed / BEHAVIOR / RENDER /
    // ANIMATION / BACKGROUND / scrollbar). State comes from s_lastFontRow
    // (published by the TYPOGRAPHY row earlier in this same frame) and
    // s_fontTip (toggled by Editor_Inspector_HandleMouseMove). Fade math:
    // dwell gate at kEditorTooltipDwellSec, then eased ramp over
    // kEditorTooltipFadeSec — driven by g_animTime, no dt needed at this
    // site.
    if (s_lastFontRow.missing && s_fontTip.active) {
        const double elapsed    = g_animTime - s_fontTip.activeStartT;
        const double afterDwell = elapsed - (double)kEditorTooltipDwellSec;
        if (afterDwell > 0.0) {
            const float t = (float)std::min(
                afterDwell / (double)kEditorTooltipFadeSec, 1.0);
            const float ttFade = Editor_EaseOutCubic(t) * fade;
            if (ttFade > 0.001f) {
                static const wchar_t kFontMissingTooltip[] =
                    L"Font not available.";
                const int tlen = (int)(sizeof(kFontMissingTooltip)/sizeof(wchar_t)) - 1;
                const float ttW = (float)tlen * 7.0f
                                  + 2.0f * kEditorTooltipPadXPx;
                const float ttH = kEditorTooltipHeightPx;
                const D2D1_RECT_F& vr = s_lastFontRow.rect;
                float ttX = vr.left;
                const float ttY = vr.bottom + 4.0f;
                // Clamp horizontally — the message is wider than the
                // inspector (300px); without this it would overflow the
                // window.
                const float winRight = winW - 8.0f;
                if (ttX + ttW > winRight) ttX = winRight - ttW;
                if (ttX < 8.0f) ttX = 8.0f;
                const D2D1_RECT_F ttR = {ttX, ttY, ttX + ttW, ttY + ttH};
                Editor_DrawTooltipPanel(ttR, kFontMissingTooltip,
                                        tlen, ttFade);
            }
        }
    }
}

// ─── F34a public surface — wheel forwarder ────────────────────────────────
// Returns true iff the wheel was consumed (cursor over inspector, content scrollable,
// scrollY actually changed). When content fits, returns false so the wheel falls through to
// whatever else might claim it (today: nothing; future: zone-canvas zoom etc.).
//
// Win32 WM_MOUSEWHEEL lParam encodes SCREEN coords. Caller's Editor_OnMouseWheel does the
// ScreenToClient conversion + the modal/popup/picker gating; this function just consumes
// the already-converted px/py and the unwrapped wheel delta.
bool Editor_Inspector_OnMouseWheel(HWND hwnd, int delta,
                                   float winW, float winH,
                                   float px, float py)
{
    if (g_inspectorOpenT <= 0.001f) return false;
    if (!Editor_PointInsideInspector(winW, winH, px, py)) return false;
    const D2D1_RECT_F outer = Editor_InspectorRect(winW, winH);
    const float innerTop    = outer.top    + kInspectorContentPadY;
    const float innerBottom = outer.bottom - kInspectorContentPadY;
    const float innerH      = std::max(0.0f, innerBottom - innerTop);
    const float maxScroll   = std::max(0.0f, s_inspectorContentH - innerH);
    if (maxScroll <= 0.0f) return false;  // content fits; nothing to scroll
    // Positive wheel delta = wheel-up = content scrolls UP visually
    // = scrollY DECREASES. WHEEL_DELTA = 120 per notch; convert to
    // notch-units before multiplying by the step size so trackpads
    // (which send sub-notch deltas) feel proportional.
    const float notches = (float)delta / (float)WHEEL_DELTA;
    const float before = s_inspectorScrollY;
    s_inspectorScrollY -= notches * kInspectorWheelStep;
    if (s_inspectorScrollY > maxScroll) s_inspectorScrollY = maxScroll;
    if (s_inspectorScrollY < 0.0f)      s_inspectorScrollY = 0.0f;
    if (s_inspectorScrollY != before) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;  // consume even when clamped at extremes — the wheel
                   // is "over the inspector," not destined elsewhere.
}
