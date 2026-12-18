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
#include <atomic>
#include <mutex>       // trace file handle
#include <limits>
#include <functional>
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
#include "editor_modal.h"      // Apply to all layouts: its confirmation
#include "editor_persist.h"    // Persist_FileChangedOnDisk
#include "editor_popup.h"      // 5b-3: Editor_ShowPopup + PopupItem
#include "editor_font_picker.h"  // Polish #8: Editor_ShowFontPicker (font_family row)
#include "editor_scrollbar.h"  // shared scrollbar primitive (post)
#include "editor_inspector_pickers.h"  // 5d: Editor_GradientEditor_Render
#include "editor_field.h"      // P2-S1: InspectorFieldVisualState + field bg tokens + Editor_Field_DrawBackground
#include "editor_controls.h"   // glass switch (effects "enabled" rows)
#include "editor_surface.h"    // Editor_DrawGlass — inspector panel
#include "editor_overlay.h"    // LayoutTypeStr
#include "editor_pill.h"       // brand panel's Replace... / Remove pills
#include "editor_logo.h"       // Editor_Logo_Replace / Editor_Logo_Remove
#include "editor_widgets.h"    // Editor_Widget_MoveToSide
#include "editor_structure.h"  // the ARRANGE card, Clear strip
#include "../chrome/editor_clay.h"  // 2c: sections laid out by Clay
#include "editor_source_card.h" // source card: syntax-colored layout JSON
#include "../config/config_parse.h" // SerializeZoneSource (source card)
#include "../render/render_text.h"  // MakeFmt (panel title format)
#include "../app_config.h"     // g_cfg, AppConfig, EffectsConfig
#include "../render/render_layout.h" // ResolveWindowHeight (root container size.h commit)
#include "../layout/layout_compile.h"  // ResolveBrandShadow / ResolveClockShadow (Shadow cards)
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
const std::wstring& ColorsJsonPath();             // main.cpp — colors.json, read and written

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

// ─── The trace file (GLAZELINE_TRACE_LOG) ──────────────────────────────────
// One handle for every channel, opened on the first line and kept open. Append-only
// access, so each WriteFile lands at the end of the file even if a test truncated it, and
// shared read / write / delete so tests can read it while the app runs. WriteFile goes
// straight to the system, so a reader sees each line as soon as it is written.
namespace {
    std::mutex s_traceFileMu;
    HANDLE     s_traceFile       = INVALID_HANDLE_VALUE;
    bool       s_traceFileProbed = false;
    // Bumped by every inspector-channel line that is not a per-frame rect line; a rect line
    // is written again after any such line (see Editor_InspectorTraceFrameLine).
    std::atomic<uint32_t> s_traceEventGen{0};
    // Bumped by every inspector-channel line (events and changed rect lines); the test sync
    // watches it go quiet. The hover / drag channels and frame stats don't count: some of them
    // write every frame.
    std::atomic<uint32_t> s_traceWrites{0};
}
void Editor_TraceAppend(const wchar_t* line) {
    if (!line || !*line) return;
    std::lock_guard<std::mutex> lk(s_traceFileMu);
    if (!s_traceFileProbed) {
        s_traceFileProbed = true;
        wchar_t p[MAX_PATH] = {};
        const DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_TRACE_LOG", p, MAX_PATH);
        if (pl > 0 && pl < MAX_PATH)
            s_traceFile = CreateFileW(p, FILE_APPEND_DATA,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (s_traceFile == INVALID_HANDLE_VALUE) return;
    // UTF-8 into a stack buffer; a longer line (a joined block) goes through the heap.
    constexpr int kStackBytes = 1024;
    char stackBuf[kStackBytes];
    const int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return;
    std::string heapBuf;
    char* out = stackBuf;
    if (n > kStackBytes) { heapBuf.resize((size_t)n); out = heapBuf.data(); }
    WideCharToMultiByte(CP_UTF8, 0, line, -1, out, n, nullptr, nullptr);
    DWORD written = 0;
    WriteFile(s_traceFile, out, (DWORD)(n - 1), &written, nullptr);
}

// ─── Test sync ─────────────────────────────────────────────────────────────
namespace {
    constexpr int kTestSyncMinFrames   = 2;   // frame starts after the request: one whole frame drawn
    constexpr int kTestSyncQuietFrames = 2;   // frames in a row that wrote no trace line
    uint32_t s_syncRequests = 0;   // requests seen (UI thread only)
    uint32_t s_syncAcked    = 0;   // requests answered
    int      s_syncFrames   = 0;   // frame starts since the newest request
    int      s_syncQuiet    = 0;   // frame starts in a row with no trace write
    uint32_t s_syncSeen     = 0;   // s_traceWrites at the last frame start
}
void Editor_TestSync_Request()
{
    if (!Editor_InspectorTraceEnabled()) return;
    ++s_syncRequests;
    s_syncFrames = 0;
    s_syncQuiet  = 0;
    s_syncSeen   = s_traceWrites.load(std::memory_order_relaxed);
}
void Editor_TestSync_Step()
{
    if (s_syncAcked == s_syncRequests) return;
    const uint32_t w = s_traceWrites.load(std::memory_order_relaxed);
    if (w != s_syncSeen) { s_syncSeen = w; s_syncQuiet = 0; }
    else                 ++s_syncQuiet;
    ++s_syncFrames;
    if (s_syncFrames < kTestSyncMinFrames || s_syncQuiet < kTestSyncQuietFrames) return;
    s_syncAcked = s_syncRequests;
    wchar_t line[48];
    swprintf_s(line, L"[test] sync n=%u\n", s_syncAcked);
    Editor_TraceAppend(line);   // not an inspector-channel line: the answer is not activity
}

void Editor_InspectorTrace(const wchar_t* line) {
    InspectorTraceProbe();
    if (!s_itEnabled) return;
    OutputDebugStringW(line);
    ++s_traceEventGen;
    ++s_traceWrites;
    if (s_itPath.empty()) return;
    Editor_TraceAppend(line);
}

// A rect line drawn every frame ("field-rect ... x= y= w= h="). Written when its text
// changes, when it was not drawn the frame before, and once after any other inspector
// line (so a test that reads the lines after an event still finds the rects). Otherwise
// the same line, frame after frame, is skipped. Keyed by the text before " x=".
namespace {
    constexpr int kFrameLineSlots = 1024;   // power of two; open addressing
    struct FrameLineSlot {
        uint64_t key = 0, text = 0;
        uint64_t frame = 0;
        uint32_t gen = 0;
        bool     used = false;
    };
    FrameLineSlot s_frameLines[kFrameLineSlots];
    constexpr uint64_t kFnvOffset = 1469598103934665603ull;   // 64-bit FNV-1a
    constexpr uint64_t kFnvPrime  = 1099511628211ull;
    uint64_t Fnv1a(const wchar_t* s, size_t n) {
        uint64_t h = kFnvOffset;
        for (size_t i = 0; i < n; ++i) { h ^= (uint64_t)s[i]; h *= kFnvPrime; }
        return h;
    }
}
void Editor_InspectorTraceFrameLine(const wchar_t* line) {
    InspectorTraceProbe();
    if (!s_itEnabled || !line) return;
    const size_t len = wcslen(line);
    const wchar_t* xAt = wcsstr(line, L" x=");
    const uint64_t key  = Fnv1a(line, xAt ? (size_t)(xAt - line) : len);
    const uint64_t text = Fnv1a(line, len);
    const uint64_t frame = Editor_FrameIndex();
    FrameLineSlot* slot = nullptr;
    for (int i = 0; i < kFrameLineSlots; ++i) {
        FrameLineSlot& s = s_frameLines[(key + (uint64_t)i) & (kFrameLineSlots - 1)];
        if (!s.used || s.key == key) { slot = &s; break; }
    }
    const uint32_t gen = s_traceEventGen.load(std::memory_order_relaxed);
    if (slot && slot->used && slot->text == text && slot->gen == gen &&
        (slot->frame == frame || slot->frame + 1 == frame)) {
        slot->frame = frame;
        return;
    }
    if (slot) *slot = FrameLineSlot{ key, text, frame, gen, true };
    ++s_traceWrites;
    OutputDebugStringW(line);
    if (!s_itPath.empty()) Editor_TraceAppend(line);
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
// Field-row geometry tokens. Field = the lozenge / hit-rect / text rect (all four agree at
// kInspectorFieldH). Cards put gapTight between rows.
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
// (drawEditableTextFieldAt, drawEditableNumFieldAt, drawEditableNullableNumFieldAt). Render order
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
//   1. unfocused text draw (drawEditableTextFieldAt / NumField /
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

// ─── Collapse-state map ─────────────────────────────────────────────────────
// Keys are stable internal identifiers (per A6); display strings live next to the section
// calls. An ABSENT entry means "use the section's default collapsed state" — explicit
// writes only happen when the user toggles. A toggle is kept between sessions
// (settings.json, editor "cards_open": key -> open), read back on first use.
static std::unordered_map<std::wstring, bool> s_collapseState;
static constexpr const wchar_t* kInspectorSourceKey = L"source";
extern UserSettings g_settings;
extern std::wstring g_settingsPath;

static bool InspectorIsCollapsed(const wchar_t* key, bool defaultCollapsed)
{
    static bool s_seeded = false;
    if (!s_seeded) {
        s_seeded = true;
        for (const auto& kv : g_settings.editor.cardsOpen) s_collapseState[kv.first] = !kv.second;
    }
    auto it = s_collapseState.find(key);
    return (it != s_collapseState.end()) ? it->second : defaultCollapsed;
}

static void InspectorToggleCollapsed(const wchar_t* key, bool defaultCollapsed)
{
    const bool cur = InspectorIsCollapsed(key, defaultCollapsed);
    s_collapseState[key] = !cur;
    g_settings.editor.cardsOpen[key] = cur;   // was collapsed -> now open
    SaveUserSettings(g_settingsPath.c_str(), g_settings);
}

// Reveal (the canvas quick bar): open a card and scroll the inspector to it on the next
// frame. The card's header records its top when it draws; the frame's end scrolls to it.
static std::wstring s_revealKey;
static bool         s_revealFound = false;
static float        s_revealTop   = 0.0f;   // card top, in content space (scroll backed out)
static float        s_revealBottom = 0.0f;

void Editor_Inspector_RevealSection(const wchar_t* key)
{
    if (!key || !*key) return;
    s_collapseState[key] = false;
    s_revealKey   = key;
    s_revealFound = false;
    if (Editor_InspectorTraceEnabled()) {
        wchar_t tb[128];
        swprintf_s(tb, L"[inspector] reveal key=%ls\n", key);
        Editor_InspectorTrace(tb);
    }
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
    WidthKind,             // Segment; Fill / Fixed (2c step 5), on the layout entry
    HeightKind,            // Segment; Fill / Fixed for the height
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
    // per-zone weight + italic dropdowns. Dropdowns (drawMenuAt vocabulary)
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
    // ── Fade card (zones, brand, clock) ── effects.regions.<key>.fade. FadeWidth above is
    // the EDGES card's Taper width (render.fade_width), hence FadeCardWidth here.
    FadeEnabled,        // EffectsEnabledToggle; RegionFade.enabled
    FadeSide,           // Segment (zones only; cmd 1 = left, 2 = right, 3 = both); RegionFade.side
    FadeCardWidth,      // Number; RegionFade.width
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
    // ── Brand and clock (phase 2b) ── Shown when the brand or clock is selected instead
    // of a zone. The edit's zoneId holds kChromeKeyBrand / kChromeKeyClock.
    ChromeWidth,        // Number; the brand / clock strip item's width
    LogoReplace,        // ChromeButton; pick a new logo file
    LogoRemove,         // ChromeButton; clear brand_chrome.image.path
    BrandText,          // FocusableText; brand_chrome.text (empty = kDefaultBrandText)
    BrandTextColor,     // ChromeButton; brand.color (this layout; colors.json's when unset)
    SourceCopy,         // ChromeButton; source card Copy (layout JSON to the clipboard)
    // ── Brand and clock: place, format and text ── zoneId kChromeKeyBrand / kChromeKeyClock.
    WidgetSide,         // Segment; brand_chrome.side / clock_chrome.side (1 = left, 2 = right)
    WidgetGap,          // Number; brand.margin_right / clock.margin_left
    ClockHours,         // Segment; clock_chrome.hours (cmd 12 or 24)
    ClockSeconds,       // switch (a Segment hit: cmd 1 = off, 2 = on); clock_chrome.seconds
    ClockTextSize,      // Number; typography.roles.clock.size (this layout)
    ClockTextWeight,    // Dropdown; typography.roles.clock.weight (this layout)
    ClockTextColor,     // ChromeButton; clock.color (this layout; colors.json's when unset)
    BrandApplyAll,      // ChromeButton; this layout's brand text color into every other layout
    ClockApplyAll,      // ChromeButton; the same for the clock
    // ── Containers and the strip: the ARRANGE card, Clear strip (format 2 step 4) ──
    // zoneId empty; the selected rect (g_editorSelectIdx) is the container.
    ContainerDirection, // Segment; ProfileLayout.type (cmd 1 = Across / Row, 2 = Stacked / Column)
    ContainerGap,       // Number; the gap between items (rowGap and columnGap together)
    ContainerGapQuick,  // Segment; a quick gap value (cmd = the pixels)
    ContainerPadding,   // Number; padding, all four sides
    ContainerPadQuick,  // Segment; a quick padding value (cmd = the pixels)
    ClearStrip,         // ChromeButton; Editor_ClearStrip
    // ── The SIZE card (format 2 step 5) ── on every item. WidthKind / HeightKind, SizeW /
    // SizeH (zones, containers, the strip) and ChromeWidth (the brand / clock) above.
    ChromeHeight,       // Number; the brand / clock item's Fixed height
    FillWeight,         // Number; a Fill item's share along its container ({"fill": n})
    MakeLastFill,       // ChromeButton; Editor_Size_MakeLastFill on the selected container
    ClearMargin,        // ChromeButton; Editor_ClearMargin, every side, on the selected item
    // ── The brand's / clock's Background card: Edge fade (step 7) ── zoneId "brand" / "clock".
    BgFadeEdge,         // Segment; background.fade.edge (cmd: kBgFadeCmd*)
    BgFadeWidth,        // Number; background.fade.width
    BgFadeWidthQuick,   // Segment; a quick fade width (cmd = the pixels)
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
        case InspectorFieldId::WidthKind:          return L"WidthKind";
        case InspectorFieldId::HeightKind:         return L"HeightKind";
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
        case InspectorFieldId::FadeEnabled:        return L"FadeEnabled";
        case InspectorFieldId::FadeSide:           return L"FadeSide";
        case InspectorFieldId::FadeCardWidth:      return L"FadeCardWidth";
        case InspectorFieldId::GridRows:          return L"GridRows";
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
        case InspectorFieldId::ChromeWidth:        return L"ChromeWidth";
        case InspectorFieldId::LogoReplace:        return L"LogoReplace";
        case InspectorFieldId::SourceCopy:         return L"SourceCopy";
        case InspectorFieldId::LogoRemove:         return L"LogoRemove";
        case InspectorFieldId::BrandText:          return L"BrandText";
        case InspectorFieldId::BrandTextColor:     return L"BrandTextColor";
        case InspectorFieldId::WidgetSide:         return L"WidgetSide";
        case InspectorFieldId::WidgetGap:          return L"WidgetGap";
        case InspectorFieldId::ClockHours:         return L"ClockHours";
        case InspectorFieldId::ClockSeconds:       return L"ClockSeconds";
        case InspectorFieldId::ClockTextSize:      return L"ClockTextSize";
        case InspectorFieldId::ClockTextWeight:    return L"ClockTextWeight";
        case InspectorFieldId::ClockTextColor:     return L"ClockTextColor";
        case InspectorFieldId::BrandApplyAll:      return L"BrandApplyAll";
        case InspectorFieldId::ClockApplyAll:      return L"ClockApplyAll";
        case InspectorFieldId::ContainerDirection: return L"ContainerDirection";
        case InspectorFieldId::ContainerGap:       return L"ContainerGap";
        case InspectorFieldId::ContainerGapQuick:  return L"ContainerGapQuick";
        case InspectorFieldId::ContainerPadding:   return L"ContainerPadding";
        case InspectorFieldId::ContainerPadQuick:  return L"ContainerPadQuick";
        case InspectorFieldId::ClearStrip:         return L"ClearStrip";
        case InspectorFieldId::ChromeHeight:       return L"ChromeHeight";
        case InspectorFieldId::FillWeight:         return L"FillWeight";
        case InspectorFieldId::MakeLastFill:       return L"MakeLastFill";
        case InspectorFieldId::ClearMargin:        return L"ClearMargin";
        case InspectorFieldId::BgFadeEdge:         return L"BgFadeEdge";
        case InspectorFieldId::BgFadeWidth:        return L"BgFadeWidth";
        case InspectorFieldId::BgFadeWidthQuick:   return L"BgFadeWidthQuick";
    }
    return L"?";
}

// The Edge fade choices' cmd numbers (InspectorFieldId::BgFadeEdge) and the quick widths
// under its Width field (px), as the ARRANGE card's quick values.
static constexpr int kBgFadeCmdOff   = 1;
static constexpr int kBgFadeCmdLeft  = 2;
static constexpr int kBgFadeCmdRight = 3;
static constexpr int kBgFadeCmdBoth  = 4;
static constexpr int kBgFadeQuickPx[] = {0, 4, 8, 12, 16, 24};
static constexpr const wchar_t* kBgFadeQuickLabel[] = {L"0", L"4", L"8", L"12", L"16", L"24"};
static constexpr int kBgFadeQuickCount = (int)(sizeof(kBgFadeQuickPx) / sizeof(kBgFadeQuickPx[0]));

// human-readable labels for the weight + italic dropdowns. Separate from FontWeightStr
// (config_parse.cpp) which emits lowercase JSON tokens ("light", "bold") — the inspector
// wants plain words ("Light", "Semibold", "Extra bold"). The 0-sentinel (no value of the
// zone's own) shows "Default".
//
// Six-item preset for weight: Light/Regular/Medium/Bold/Black skips Thin/SemiBold/ExtraBold
// from the picker (less common in signage), though ParseFontWeight still understands those
// tokens for hand-authored JSON edge cases.
static const wchar_t* FontWeightDisplay(DWRITE_FONT_WEIGHT w) {
    if ((int)w == 0) return L"Default";
    switch (w) {
        case DWRITE_FONT_WEIGHT_THIN:       return L"Thin";
        case DWRITE_FONT_WEIGHT_LIGHT:      return L"Light";
        case DWRITE_FONT_WEIGHT_REGULAR:    return L"Regular";
        case DWRITE_FONT_WEIGHT_MEDIUM:     return L"Medium";
        case DWRITE_FONT_WEIGHT_SEMI_BOLD:  return L"Semibold";
        case DWRITE_FONT_WEIGHT_BOLD:       return L"Bold";
        case DWRITE_FONT_WEIGHT_EXTRA_BOLD: return L"Extra bold";
        case DWRITE_FONT_WEIGHT_BLACK:      return L"Black";
        default:                            return L"Regular";
    }
}

// The clock's weights in the Weight menu: the Geist cuts the strip's font collection holds.
struct ClockWeightChoice { const wchar_t* label; DWRITE_FONT_WEIGHT weight; };
static constexpr ClockWeightChoice kClockWeights[] = {
    { L"Regular",    DWRITE_FONT_WEIGHT_REGULAR    },
    { L"Medium",     DWRITE_FONT_WEIGHT_MEDIUM     },
    { L"Semibold",   DWRITE_FONT_WEIGHT_SEMI_BOLD  },
    { L"Bold",       DWRITE_FONT_WEIGHT_BOLD       },
    { L"Extra bold", DWRITE_FONT_WEIGHT_EXTRA_BOLD },
    { L"Black",      DWRITE_FONT_WEIGHT_BLACK      },
};
static constexpr int kClockWeightCount = (int)(sizeof(kClockWeights) / sizeof(kClockWeights[0]));

static const wchar_t* ClockWeightLabel(DWRITE_FONT_WEIGHT w)
{
    for (const ClockWeightChoice& c : kClockWeights)
        if (c.weight == w) return c.label;
    return FontWeightDisplay(w);
}


// Tri-state italic label. 0 = inherit / 1 = explicitly Regular / 2 =
// Italic. Lined up with ZoneConfig::fontItalic's documented sentinels.
static const wchar_t* FontItalicDisplay(int tri) {
    switch (tri) {
        case 1:  return L"Regular";
        case 2:  return L"Italic";
        case 0:  default: return L"Default";
    }
}

// Prefix-mode predicate. Fields whose label renders INSIDE the lozenge as a fixed-width
// prefix instead of in the separate label column. Every text-position path that hits one of
// these fields must use the prefix variant: drawEditableNumFieldPrefix at draw time, drawFocusedFieldBox(prefixInsetL=...) when
// focused, InspectorHitTestClickToCaretPrefix(..., slotW) when click-routing or
// drag-selecting. The field id IS the source of truth for mode — no per-hit flag needed.
//
// Numeric prefix family: X/Y (one glyph, 20 px slot). Text prefix family:    ROLE/ID
// (label caps, 36 px shared slot). RoleId/ZoneId removed. The visual revert flipped the
// live render dispatch for RoleId/ZoneId to drawEditableTextFieldAt (the non-prefix lambda,
// separate label column + full-lozenge value at +4 from rect.left) but this predicate was
// left claiming they were prefix-mode (+52 from rect.left). That's the 48 px hit-test bias
// the user reported as "click on last char doesn't land at end" — render drew the value
// text at +4 while the hit-test interpreted clicks against a +52 layout origin. Aligning
// the predicate with the actual render dispatch dissolves the bias.
// SizeW / SizeH left the family when the SIZE rows got their own Width / Height labels:
// they draw through the same widget with no slot (InspectorPrefixSlotW returns 0).
static bool InspectorFieldIsPrefix(InspectorFieldId f) {
    return f == InspectorFieldId::PositionX ||
           f == InspectorFieldId::PositionY;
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
// — drawEditableNumFieldPrefix uses kFieldPrefixSlotW (20). If
// this lookup returns a different value than the draw-time slot, the
// hit-test interiorL diverges from where the value text was actually
// drawn and click-to-caret lands offset.
static float InspectorPrefixSlotW(InspectorFieldId f) {
    // RoleId/ZoneId removed (see InspectorFieldIsPrefix banner).
    switch (f) {
        case InspectorFieldId::PositionX:
        case InspectorFieldId::PositionY:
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
    ChromeButton,           // brand / clock panel pill button (Replace..., Remove);
                            // dispatched by field id.
    Segment,                // one choice of a segmented control: a click commits the
                            // choice gradAux through the dropdown commit (same cmd numbers
                            // the field's menu used).
    Slider,                 // slider track: LBDOWN sets the value at the pointer and starts
                            // a drag; one undo step per drag.
};

// Edit identity for the brand / clock width field (InspectorEditState::zoneId). Zone ids
// never reach this field, so these can't be mistaken for a zone.
static constexpr const wchar_t* kChromeKeyBrand = L"brand";
static constexpr const wchar_t* kChromeKeyClock = L"clock";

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

// Slider drag (Shadow Width / Strength). LBDOWN on the track sets the value at the pointer
// and captures; moves follow the pointer; LBUP ends it. One undo step per drag: the undo
// memento opens at LBDOWN and is committed at LBUP (it discards itself if nothing changed).
struct InspectorSliderDrag {
    bool             active     = false;
    InspectorFieldId field      = InspectorFieldId::None;
    int              profileIdx = -1;
    std::wstring     zoneId;
    D2D1_RECT_F      track{};
    bool             changed    = false;
};
static InspectorSliderDrag s_sliderDrag;
static void InspectorSliderArm(HWND hwnd, const InspectorFieldHit& fh, float px);
static bool InspectorSliderMove(HWND hwnd, float px);
static bool InspectorSliderUp(HWND hwnd);
static void InspectorSliderCaptureLost();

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
// The panel title (the selection's name, 2c step 7): Geist SemiBold 16, as the mockups'
// panel heading. Made on first use, released by Editor_Inspector_ReleaseFormats.
static constexpr float kInspectorTitleFontSize = 16.0f;
static IDWriteTextFormat* s_fmtInspectorTitle = nullptr;
static IDWriteTextFormat* InspectorTitleFormat() {
    if (!s_fmtInspectorTitle && g_fontCollEditor) {
        s_fmtInspectorTitle = MakeFmt(L"Geist", g_fontCollEditor, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                      DWRITE_FONT_STYLE_NORMAL, kInspectorTitleFontSize,
                                      DWRITE_TEXT_ALIGNMENT_LEADING,
                                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    return s_fmtInspectorTitle ? s_fmtInspectorTitle : g_fmtInspectorValue;
}
void Editor_Inspector_ReleaseFormats() {
    if (s_fmtInspectorTitle) { s_fmtInspectorTitle->Release(); s_fmtInspectorTitle = nullptr; }
}

// Test trace: the panel title, whenever it changes.
static void InspectorTraceTitle(const std::wstring& name, const wchar_t* kind) {
    if (!Editor_InspectorTraceEnabled()) return;
    static std::wstring s_last;
    std::wstring line = L"[inspector] title name=\"" + name + L"\" kind=\"" + kind + L"\"\n";
    if (line == s_last) return;
    s_last = line;
    Editor_InspectorTrace(line.c_str());
}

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
// the drawEditable*FieldAt / drawMenuAt / segment / slider /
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
    Editor_InspectorTraceFrameLine(tb);
}

// A slider's typed value (the number on the line above it), so a test can click it.
static void InspectorTraceSliderValueRect(InspectorFieldId field, const D2D1_RECT_F& r,
                                          const std::wstring& zoneId)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[256];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] slider-value-rect field=%ls zone=\"%ls\" x=%d y=%d w=%d h=%d\n",
        InspectorFieldName(field), zoneId.c_str(),
        (int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top));
    Editor_InspectorTraceFrameLine(tb);
}

// One choice of a segmented control, so a test can click a choice by its label.
static void InspectorTraceSegmentRect(InspectorFieldId field, const wchar_t* choice,
                                      bool chosen, const D2D1_RECT_F& r,
                                      const std::wstring& zoneId, bool disabled = false)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[256];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] segment-rect field=%ls choice=\"%ls\" chosen=%d zone=\"%ls\" "
        L"x=%d y=%d w=%d h=%d%ls\n",
        InspectorFieldName(field), choice, (int)chosen, zoneId.c_str(),
        (int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top),
        disabled ? L" disabled=1" : L"");
    Editor_InspectorTraceFrameLine(tb);
}

// A SIZE card caption row, so a test can read the card's order: which row it is (fixed:
// "Width stays Fixed for now."; note: a typed value not kept; help: what Fill means and the
// minimum; free: "N px free"), and where.
static void InspectorTraceSizeCaption(const wchar_t* which, const wchar_t* row,
                                      const D2D1_RECT_F& r, const wchar_t* text)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[384];
    _snwprintf_s(tb, _TRUNCATE,
        L"[inspector] size-caption which=%ls row=%ls x=%d y=%d w=%d h=%d text=\"%ls\"\n",
        which, row, (int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top),
        text);
    Editor_InspectorTraceFrameLine(tb);
}

// A card's words, so a test can read them: its collapsed summary and its caption.
static void InspectorTraceCardText(const wchar_t* key, const wchar_t* summary,
                                   const wchar_t* caption)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[512];
    _snwprintf_s(tb, _TRUNCATE, L"[inspector] card-text key=%ls summary=\"%ls\" caption=\"%ls\"\n",
                 key, summary ? summary : L"", caption ? caption : L"");
    Editor_InspectorTraceFrameLine(tb);
}

// Test trace: a panel button's client rect, keyed by its label, written when it changes.
static void InspectorTraceButton(const wchar_t* label, const D2D1_RECT_F& r)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[192];
    _snwprintf_s(tb, _TRUNCATE,
        L"[glazeline] inspector-button label=\"%ls\" x=%d y=%d w=%d h=%d\n",
        label, (int)r.left, (int)r.top,
        (int)(r.right - r.left), (int)(r.bottom - r.top));
    static std::unordered_map<std::wstring, std::wstring> s_last;
    std::wstring& last = s_last[label];
    if (last == tb) return;
    last = tb;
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
// changes. The panel's Clay pass gives the content height before anything paints, and the
// offset clamps against it in the same frame (RenderInspectorPanel).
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

// ─── The SIZE card's note (format 2 step 5) ────────────────────────────────────────────
// When a typed size is not kept as typed (under the 24 px minimum, or more than the room
// there is), the card says what it did, in one plain line under the rows: "Set to 24 px:
// nothing can be smaller than 24 px." It stays while the same item is selected and its size
// on that axis is still the value the note names; any other selection, an Undo or a new
// size hides it. A refused change (the kept value is the one already there) changes nothing
// in the file and still says why.
struct InspectorSizeNote {
    int             profileIdx = -1;
    int             selectIdx  = -1;
    EditorChromeSel chrome     = EditorChromeSel::None;
    bool            axisW      = true;
    float           value      = 0.0f;   // the size the note names, on axisW
    std::wstring    text;
};
static InspectorSizeNote s_sizeNote;
static constexpr float kSizeNoteSamePx = 0.5f;   // the item still has the size the note names

static void InspectorSetSizeNote(bool axisW, float value, const std::wstring& text)
{
    s_sizeNote.profileIdx = g_activeProfileIdx;
    s_sizeNote.selectIdx  = g_editorSelectIdx;
    s_sizeNote.chrome     = g_editorChromeSel;
    s_sizeNote.axisW      = axisW;
    s_sizeNote.value      = value;
    s_sizeNote.text       = text;
    if (Editor_InspectorTraceEnabled()) {
        wchar_t tb[320];
        _snwprintf_s(tb, _TRUNCATE, L"[inspector] size-note axis=%ls value=%d text=\"%ls\"\n",
                     axisW ? L"width" : L"height", (int)std::lround(value), text.c_str());
        Editor_InspectorTrace(tb);
    }
}
static void InspectorClearSizeNote() { s_sizeNote.text.clear(); }

// The note for the current selection, given its sizes now ("" when none applies).
static std::wstring InspectorSizeNoteFor(float nowW, float nowH, bool fillW, bool fillH)
{
    const InspectorSizeNote& n = s_sizeNote;
    if (n.text.empty() || n.profileIdx != g_activeProfileIdx || n.selectIdx != g_editorSelectIdx ||
        n.chrome != g_editorChromeSel)
        return std::wstring();
    if (n.axisW ? fillW : fillH) return std::wstring();
    if (std::fabs((n.axisW ? nowW : nowH) - n.value) > kSizeNoteSamePx) return std::wstring();
    return n.text;
}

// Why a typed size was not kept as typed. Min: under the minimum. Inside: less than what the
// items inside need. Rest: more than the room the other items leave. Across: more than the
// container is wide or tall. Largest: past the largest strip.
enum class SizeClampWhy { None, Min, Inside, Rest, Across, Largest };

// Rounds a typed size to whole pixels and keeps it within [lo, hi] (hi wins when lo > hi).
static float InspectorClampTypedSize(float typed, float lo, float hi, SizeClampWhy loWhy,
                                     SizeClampWhy hiWhy, SizeClampWhy& why)
{
    float v = std::round(typed);
    why = SizeClampWhy::None;
    if (v < lo) {
        v = std::round(lo);
        why = (lo <= LayoutCompile::kMinItemPx) ? SizeClampWhy::Min : loWhy;
    }
    if (hi > 0.0f && v > std::floor(hi)) { v = std::floor(hi); why = hiWhy; }
    return v;
}

// The note's text. `where`: "strip" or "container" (Across only); `inside`: whose items
// (Inside only): "on the strip" or "inside".
static std::wstring InspectorSizeNoteText(SizeClampWhy why, float v, bool axisW,
                                          const wchar_t* where, const wchar_t* inside)
{
    wchar_t b[192];
    const int px = (int)std::lround(v);
    switch (why) {
        case SizeClampWhy::Min:
            _snwprintf_s(b, _TRUNCATE, L"Set to %d px: nothing can be smaller than %d px.", px,
                         (int)LayoutCompile::kMinItemPx);
            break;
        case SizeClampWhy::Inside:
            _snwprintf_s(b, _TRUNCATE, L"Set to %d px: the items %ls need that much.", px, inside);
            break;
        case SizeClampWhy::Rest:
            _snwprintf_s(b, _TRUNCATE, L"Stopped at %d px: the other items need the rest.", px);
            break;
        case SizeClampWhy::Across:
            _snwprintf_s(b, _TRUNCATE, L"Stopped at %d px: the %ls is only that %ls.", px, where,
                         axisW ? L"wide" : L"tall");
            break;
        case SizeClampWhy::Largest:
            _snwprintf_s(b, _TRUNCATE, L"Stopped at %d px, the largest a strip can be.", px);
            break;
        default:
            return std::wstring();
    }
    return b;
}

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

// The speed a zone actually scrolls at, in the renderer's order (ResolveZoneAnimation): a
// per-role animation override, then the zone's own scroll_speed, then the global default.
static float InspectorEffectiveScrollSpeed(const ZoneConfig& z)
{
    float speed = z.scrollSpeed > 0.0f ? z.scrollSpeed : g_cfg.animation.scroll.speed;
    const auto& overrides = ActiveAnimationOverrides();
    if (auto it = overrides.find(z.role); it != overrides.end() && it->second.scrollSpeed > 0.0f)
        speed = it->second.scrollSpeed;
    return speed;
}

// F33-3/4: resolve the effects-map lookup key for a zone (id preferred,
// role fallback). Returns the first non-empty of (id, role); empty wstring
// means "no usable key" (defensive — shouldn't happen post-validation).
//
// The renderer resolves each effect by role first, then id (ResolveZoneEffect), per map, so
// an existing entry is edited where the renderer reads it: with `map` given, that map's
// entry under the role, else under the id (the cards look entries up the same way). With
// no entry there: under the role if any region has one there, else under the id if one
// exists there; a zone with no entry at all gets a new one under its id (else role).
enum class InspectorEffectMap : uint8_t { Any, Background, Overlay, Shadow, Fade };
static std::wstring InspectorEffectKeyFor(const DisplayProfile& pp, const ZoneConfig& z,
                                          InspectorEffectMap map = InspectorEffectMap::Any) {
    if (pp.effects) {
        const EffectsConfig& e = *pp.effects;
        auto inMap = [&](const std::wstring& k) -> bool {
            if (k.empty()) return false;
            switch (map) {
                case InspectorEffectMap::Background: return e.regionBackgrounds.count(k) > 0;
                case InspectorEffectMap::Overlay:    return e.regionOverlays.count(k) > 0;
                case InspectorEffectMap::Shadow:     return e.regionShadows.count(k) > 0;
                case InspectorEffectMap::Fade:       return e.regionFades.count(k) > 0;
                default:                             return false;
            }
        };
        if (inMap(z.role)) return z.role;
        if (inMap(z.id))   return z.id;
        auto has = [&](const std::wstring& k) {
            return !k.empty() && (e.regionBackgrounds.count(k) || e.regionOverlays.count(k) ||
                                  e.regionShadows.count(k) || e.regionFades.count(k));
        };
        if (has(z.role)) return z.role;
        if (has(z.id))   return z.id;
    }
    if (!z.id.empty())   return z.id;
    if (!z.role.empty()) return z.role;
    return {};
}

// The map an effects field or gradient region edits.
static InspectorEffectMap InspectorEffectMapOf(InspectorFieldId f) {
    switch (f) {
        case InspectorFieldId::BackgroundEnabled: return InspectorEffectMap::Background;
        case InspectorFieldId::OverlayEnabled:
        case InspectorFieldId::OverlayOpacity:    return InspectorEffectMap::Overlay;
        case InspectorFieldId::ShadowEnabled:
        case InspectorFieldId::ShadowSide:
        case InspectorFieldId::ShadowWidth:
        case InspectorFieldId::ShadowAlpha:       return InspectorEffectMap::Shadow;
        case InspectorFieldId::FadeEnabled:
        case InspectorFieldId::FadeSide:
        case InspectorFieldId::FadeCardWidth:     return InspectorEffectMap::Fade;
        default:                                  return InspectorEffectMap::Any;
    }
}
static InspectorEffectMap InspectorEffectMapOf(InspectorEffectsRegion r) {
    return r == InspectorEffectsRegion::Background ? InspectorEffectMap::Background
         : r == InspectorEffectsRegion::Overlay    ? InspectorEffectMap::Overlay
                                                   : InspectorEffectMap::Any;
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
static void InspectorOpenBrandTextColor(HWND hwnd, const D2D1_RECT_F& anchor);
static void InspectorOpenClockTextColor(HWND hwnd, const D2D1_RECT_F& anchor);
static void InspectorAskApplyToAll(HWND hwnd, bool brand);
static void InspectorCommitWidgetChoice(HWND hwnd, InspectorFieldId field, int profileIdx,
                                        const std::wstring& zoneId, int cmd);
static void InspectorWidgetEditEnd(HWND hwnd, int profileIdx, const std::wstring& zoneId,
                                   bool mutated, bool fonts);
static void InspectorCommitFadeSide(HWND hwnd, int profileIdx, const std::wstring& zoneId,
                                    int cmd);
static void InspectorCommitBgFade(HWND hwnd, InspectorFieldId field, int profileIdx,
                                  const std::wstring& zoneId, int cmd);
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
// An item's size kind on one axis (2c steps 5 and 8; every item since format 2 step 5):
// Fill takes the space the parent leaves it, Fixed keeps a number of pixels. These two
// controls (Width, Height) are the only place a kind changes; canvas drags and typed numbers
// never change it. In the file a Fixed size is a number, Fill is "fill" or { "fill": n }:
//   along the container (a Row child's width, a Column child's height)
//                 Fill shares the leftover by its share n.
//   across it (a Row child's height, a Column child's width), or in a grid
//                 Fill takes the whole extent (or its cells); Fixed is cut to it.
// Switching keeps a zone or container where it is: Fixed freezes the size it has now; going
// to Fill along the container gets the share that gives it that size (pixels per share from
// a Fill sibling, as a drag does), or 1 when it is the only Fill item. The strip
// (InspectorCommitStripKind) and the brand and clock (InspectorCommitWidgetKind) have their
// own rules. cmd 1 = Fill, 2 = Fixed. The selection is the item shown in the inspector, so
// the selected rect (or widget) is the target.
static constexpr float kSizeKindFlexDecimals = 1000.0f;   // flex kept to 3 decimals
static constexpr float kSizeKindMinFlex      = 0.001f;

// Whether a child's size on one axis is Fill (see InspectorCommitSizeKind).
static bool InspectorAxisIsFill(const LayoutChild& lc, LayoutType /*parentType*/, bool axisW) {
    return (axisW ? lc.w : lc.h).IsFill();
}

// The strip's Width / Height kind: Fill is the window size (written "fill"; 0 in memory),
// Fixed keeps the size it has now. The runtime window follows, as for a typed size.
static void InspectorCommitStripKind(HWND hwnd, DisplayProfile& pp, int profileIdx, bool toFill,
                                     bool axisW, InspectorFieldId fid, const wchar_t* branch)
{
    float& stored = axisW ? pp.containerWidth : pp.containerHeight;
    if ((stored <= 0.0f) == toFill) {
        InspectorTraceCommitExplicit(fid, branch, profileIdx, true, false, true);
        return;
    }
    const float now = std::round(axisW ? ArtboardWidth() : ResolveWindowHeight());
    Editor_Undo_Begin(profileIdx);
    stored = toFill ? 0.0f : std::max(LayoutCompile::kMinItemPx, now);
    g_windowHeight = ResolveWindowHeight();
    Editor_ApplyWindowSize(hwnd);
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, std::wstring{});
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommitExplicit(fid, branch, profileIdx, true, true, false);
}

static bool InspectorIsWidgetKey(const std::wstring& key);

// The brand's or clock's Width / Height kind. Height: Fill spans the strip (painted from its
// top down to the first ticker row, as always), Fixed keeps the height it has now. Width
// stays Fixed for now: a Fill width would need the strip's drawing to size the logo and the
// clock from the compiled item, so the card dims the Fill segment (no hit) and says so in a
// line under the Width row that always shows; a Fill width that reaches here changes nothing.
static void InspectorCommitWidgetKind(HWND hwnd, int profileIdx, const std::wstring& key,
                                      bool toFill, bool axisW, InspectorFieldId fid,
                                      const wchar_t* branch)
{
    DisplayProfile& pp = g_cfg.profiles[(size_t)profileIdx];
    const bool clock = key == kChromeKeyClock;
    const EditorChromeSel which = clock ? EditorChromeSel::Clock : EditorChromeSel::Brand;
    LayoutChild* item = FindStripWidget(pp, clock ? StripWidget::Clock : StripWidget::Brand);
    if (!item) {
        InspectorTraceCommitExplicit(fid, branch, profileIdx, false, false, false);
        return;
    }
    AxisSize& axis = axisW ? item->w : item->h;
    if (axis.IsFill() == toFill) {
        InspectorTraceCommitExplicit(fid, branch, profileIdx, true, false, true);
        return;
    }
    const D2D1_RECT_F cr = Editor_ChromeRect(which);
    if (axisW && toFill) {
        InspectorTraceCommitExplicit(fid, branch, profileIdx, false, false, false);
        return;
    }
    const float now = std::round(axisW ? cr.right - cr.left : cr.bottom - cr.top);
    Editor_Undo_Begin(profileIdx);
    axis = toFill ? AxisSize::Fill() : AxisSize::Fixed(std::max(LayoutCompile::kMinItemPx, now));
    InspectorWidgetEditEnd(hwnd, profileIdx, key, /*mutated=*/true, /*fonts=*/axisW);
    InspectorTraceCommitExplicit(fid, branch, profileIdx, true, true, false);
}

static void InspectorCommitSizeKind(HWND hwnd, int profileIdx, int cmd, bool axisW,
                                    const std::wstring& key) {
    const InspectorFieldId fid = axisW ? InspectorFieldId::WidthKind
                                       : InspectorFieldId::HeightKind;
    const wchar_t* branch = axisW ? L"width-kind" : L"height-kind";
    if (profileIdx < 0 || profileIdx >= (int)g_cfg.profiles.size()) return;
    if (Editor_RefuseReadOnly(profileIdx, branch)) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)profileIdx];
    const bool toFill = cmd == 1;
    if (cmd != 1 && cmd != 2) return;
    if (InspectorIsWidgetKey(key)) {
        InspectorCommitWidgetKind(hwnd, profileIdx, key, toFill, axisW, fid, branch);
        return;
    }
    const int idx = g_editorSelectIdx;
    if (idx < 0 || idx >= (int)pp.debugRects.size()) return;
    const LayoutDebugRect& sd = pp.debugRects[(size_t)idx];
    if (sd.isContainer && !sd.editChild) {   // the strip
        InspectorCommitStripKind(hwnd, pp, profileIdx, toFill, axisW, fid, branch);
        return;
    }
    LayoutChild* lc = sd.editChild;
    ProfileLayout* parent = sd.editParent;
    const LayoutType pt = parent ? parent->type : LayoutType::Unset;
    if (!lc || !parent || (cmd != 1 && cmd != 2) ||
        (pt != LayoutType::Row && pt != LayoutType::Column && pt != LayoutType::Grid)) {
        InspectorTraceCommitExplicit(fid, branch, profileIdx, false, false, false);
        return;
    }
    const bool mainAxis = (pt == LayoutType::Row && axisW) ||
                          (pt == LayoutType::Column && !axisW);
    if (InspectorAxisIsFill(*lc, pt, axisW) == toFill) {
        InspectorTraceCommitExplicit(fid, branch, profileIdx, true, false, true);
        return;
    }
    const float now = std::round(axisW ? sd.outerW : sd.outerH);
    // Pixels per flex unit, from a Fill sibling (same parent) before the change.
    float unit = 0.0f;
    if (mainAxis && toFill) {
        for (const LayoutDebugRect& o : pp.debugRects) {
            if (&o == &sd || o.parentIdx != sd.parentIdx || !o.editChild) continue;
            const LayoutChild& oc = *o.editChild;
            const AxisSize& om = MainSize(oc, pt);
            if (om.IsFill() && om.value > 0.0f) {
                unit = (axisW ? o.outerW : o.outerH) / om.value;
                break;
            }
        }
    }
    Editor_Undo_Begin(profileIdx);
    AxisSize& axis = axisW ? lc->w : lc->h;
    if (mainAxis && toFill) {
        axis = AxisSize::Fill(unit > 0.0f
            ? std::max(kSizeKindMinFlex,
                       std::round(now / unit * kSizeKindFlexDecimals) / kSizeKindFlexDecimals)
            : 1.0f);
    } else {
        axis = toFill ? AxisSize::Fill() : AxisSize::Fixed(now);
    }
    const std::wstring zoneId = sd.zoneId;   // sd is rebuilt by the pipeline
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommitExplicit(fid, branch, profileIdx, true, true, false);
}

static bool InspectorClipboardSet(HWND hwnd, const std::wstring& s);
static void InspectorCommitDropdown(HWND hwnd, InspectorFieldId field, int profileIdx,
                                    const std::wstring& zoneId, int cmd);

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
                case InspectorWidgetKind::ChromeButton: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    if (captured.field == InspectorFieldId::LogoReplace) Editor_Logo_Replace(hwnd);
                    if (captured.field == InspectorFieldId::LogoRemove)  Editor_Logo_Remove(hwnd);
                    if (captured.field == InspectorFieldId::ClearStrip)  Editor_ClearStrip(hwnd);
                    if (captured.field == InspectorFieldId::MakeLastFill)
                        Editor_Size_MakeLastFill(hwnd, g_editorSelectIdx);
                    if (captured.field == InspectorFieldId::ClearMargin) {
                        // The selected zone or container, or the selected brand or clock.
                        LayoutChild* item = nullptr;
                        if (DisplayProfile* cp = Editor_ActiveProfileMut()) {
                            if (g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)cp->debugRects.size())
                                item = cp->debugRects[(size_t)g_editorSelectIdx].editChild;
                            else if (g_editorChromeSel != EditorChromeSel::None)
                                item = FindStripWidget(*cp, g_editorChromeSel == EditorChromeSel::Brand
                                                                ? StripWidget::Brand : StripWidget::Clock);
                        }
                        if (item) Editor_ClearMargin(hwnd, item, ItemSide::Left, /*allSides=*/true);
                    }
                    if (captured.field == InspectorFieldId::BrandTextColor)
                        InspectorOpenBrandTextColor(hwnd, captured.rect);
                    if (captured.field == InspectorFieldId::ClockTextColor)
                        InspectorOpenClockTextColor(hwnd, captured.rect);
                    if (captured.field == InspectorFieldId::BrandApplyAll)
                        InspectorAskApplyToAll(hwnd, /*brand=*/true);
                    if (captured.field == InspectorFieldId::ClockApplyAll)
                        InspectorAskApplyToAll(hwnd, /*brand=*/false);
                    if (captured.field == InspectorFieldId::SourceCopy &&
                        captured.profileIdx >= 0 &&
                        captured.profileIdx < (int)g_cfg.profiles.size())
                    {
                        const std::wstring text = SerializeZoneSource(
                            g_cfg.profiles[(size_t)captured.profileIdx], g_editorSelectIdx);
                        const bool placed = InspectorClipboardSet(hwnd, text);
                        if (Editor_InspectorTraceEnabled()) {
                            wchar_t tb[96];
                            _snwprintf_s(tb, _TRUNCATE,
                                         L"[inspector] source-copy chars=%u ok=%d\n",
                                         (unsigned)text.size(), placed ? 1 : 0);
                            Editor_InspectorTrace(tb);
                        }
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return true;
                }
                case InspectorWidgetKind::Segment: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    if (captured.field == InspectorFieldId::WidthKind ||
                        captured.field == InspectorFieldId::HeightKind)
                        InspectorCommitSizeKind(hwnd, captured.profileIdx, captured.gradAux,
                                                captured.field == InspectorFieldId::WidthKind,
                                                captured.zoneId);
                    else if (captured.field == InspectorFieldId::WidgetSide ||
                             captured.field == InspectorFieldId::ClockHours ||
                             captured.field == InspectorFieldId::ClockSeconds)
                        InspectorCommitWidgetChoice(hwnd, captured.field, captured.profileIdx,
                                                    captured.zoneId, captured.gradAux);
                    else if (captured.field == InspectorFieldId::FadeSide)
                        InspectorCommitFadeSide(hwnd, captured.profileIdx, captured.zoneId,
                                                captured.gradAux);
                    else if (captured.field == InspectorFieldId::ContainerDirection)
                        Editor_SetContainerDirection(hwnd, g_editorSelectIdx,
                                                     captured.gradAux == 2 ? LayoutType::Column
                                                                           : LayoutType::Row);
                    else if (captured.field == InspectorFieldId::ContainerGapQuick)
                        Editor_SetContainerGap(hwnd, g_editorSelectIdx, captured.gradAux);
                    else if (captured.field == InspectorFieldId::ContainerPadQuick)
                        Editor_SetContainerPadding(hwnd, g_editorSelectIdx, captured.gradAux);
                    else if (captured.field == InspectorFieldId::BgFadeEdge ||
                             captured.field == InspectorFieldId::BgFadeWidthQuick)
                        InspectorCommitBgFade(hwnd, captured.field, captured.profileIdx,
                                              captured.zoneId, captured.gradAux);
                    else
                        InspectorCommitDropdown(hwnd, captured.field, captured.profileIdx,
                                                captured.zoneId, captured.gradAux);
                    return true;
                }
                case InspectorWidgetKind::Slider: {
                    if (s_edit.field != InspectorFieldId::None) {
                        Editor_Inspector_FlushOnFocusChange(hwnd);
                    }
                    InspectorSliderArm(hwnd, captured, px);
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
        if (InspectorSliderMove(hwnd, px)) return true;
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
    if (InspectorSliderUp(hwnd)) return true;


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
    InspectorSliderCaptureLost();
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
           f == InspectorFieldId::SyncGroup ||  // "(new...)" Text edit path
           f == InspectorFieldId::BrandText;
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
    if (!Editor_OpenClipboard(hwnd)) return false;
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
// MOVEABLE allocation pattern Win32 expects. Returns whether the text was placed; opening
// the clipboard is retried briefly (Editor_OpenClipboard). Allocates n+1 wchar_t for the
// trailing NUL.
static bool InspectorClipboardSet(HWND hwnd, const std::wstring& s)
{
    if (!Editor_OpenClipboard(hwnd)) return false;
    bool placed = false;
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
            if (SetClipboardData(CF_UNICODETEXT, hMem)) {
                placed = true;
            } else {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
    return placed;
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

// Brand / clock Text color: this layout's brand.color / clock.color (the brand or clock item's
// "color"); without one the layout shows colors.json's. The picker previews on the strip while
// it is open. Choosing a color is a draft change like any other: one undo step, "Not saved"
// until the layout is saved. Choosing the color already shown sets nothing, so an untouched
// layout never gains the key. Cancel puts it back. colors.json is never written.
// `traceName` names the trace lines ("brand-text-color").
// Sets layout idx's brand or clock text color (`set` false: none, colors.json's shows) and
// what the strip draws.
static void InspectorSetTextColor(int idx, bool brand, const ColorSpec& color, bool set)
{
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& p = g_cfg.profiles[(size_t)idx];
    if (brand) { p.brandChrome.color = color; p.brandChrome.colorSet = set; }
    else       { p.clockChrome.color = color; p.clockChrome.colorSet = set; }
    ResolveActiveWidgetTextColors();
}
static void InspectorOpenTextColor(HWND hwnd, const D2D1_RECT_F& anchor, bool brand,
                                   const wchar_t* traceName)
{
    const int idx = g_activeProfileIdx;
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    if (Editor_RefuseReadOnly(idx, traceName)) return;
    const DisplayProfile& p = g_cfg.profiles[(size_t)idx];
    const ColorSpec before    = brand ? p.brandChrome.color    : p.clockChrome.color;
    const bool      beforeSet = brand ? p.brandChrome.colorSet : p.clockChrome.colorSet;
    const ColorSpec shown     = brand ? BrandTextColorFor(p.brandChrome)
                                      : ClockTextColorFor(p.clockChrome);
    const std::wstring name = traceName;
    auto trace = [name](const wchar_t* what, const std::wstring& value) {
        if (!Editor_InspectorTraceEnabled()) return;
        const std::wstring line = L"[inspector] " + name + L" " + std::wstring(what) +
                                  L" value=\"" + value + L"\"\n";
        Editor_InspectorTrace(line.c_str());
    };
    trace(L"open", EmitColorSpecValue(shown));
    Editor_ColorPicker_Show(
        hwnd, anchor, shown, /*initiallyInherit=*/false,
        [hwnd, idx, brand, before, beforeSet, shown, trace](ColorSpec chosen, bool /*wantsInherit*/) {
            // The preview is put back first, so the undo step starts from the layout as it was.
            InspectorSetTextColor(idx, brand, before, beforeSet);
            const std::wstring value = EmitColorSpecValue(chosen);
            if (value != EmitColorSpecValue(shown)) {
                Editor_Undo_Begin(idx);
                InspectorSetTextColor(idx, brand, chosen, true);
                Editor_Undo_Commit(idx, std::wstring{});
                trace(L"draft", value);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        },
        [hwnd, idx, brand](ColorSpec live) {
            InspectorSetTextColor(idx, brand, live, true);
            InvalidateRect(hwnd, nullptr, FALSE);
        },
        [hwnd, idx, brand, before, beforeSet]() {
            InspectorSetTextColor(idx, brand, before, beforeSet);
            InvalidateRect(hwnd, nullptr, FALSE);
        });
}
static void InspectorOpenBrandTextColor(HWND hwnd, const D2D1_RECT_F& anchor)
{
    InspectorOpenTextColor(hwnd, anchor, /*brand=*/true, L"brand-text-color");
}
static void InspectorOpenClockTextColor(HWND hwnd, const D2D1_RECT_F& anchor)
{
    InspectorOpenTextColor(hwnd, anchor, /*brand=*/false, L"clock-text-color");
}

// ─── Apply to all layouts (brand / clock text color) ───────────────────────
// Writes the active layout's brand (or clock) text color, as it shows, into every other
// layout that has the brand (or clock) on its strip and shows a different color: the item's
// "color" key, the same key the Text color well writes. colors.json is never written. One
// undo step (Editor_Undo_BeginMany / CommitMany) covers every layout it changed, and the
// layouts are drafts ("Not saved") until saved like any other edit. A read-only layout, and
// one whose file changed on disk since the editor read it (Persist_FileChangedOnDisk), is
// left out and named.

namespace {
struct ApplyAllPlan {
    std::vector<int>          change;     // the layouts that will get the color
    std::vector<std::wstring> onDisk;     // differ, but their file changed on disk
    std::vector<std::wstring> readOnly;   // differ, but read-only
};

// Joins names as "A", "A and B" or "A, B and C".
std::wstring JoinNames(const std::vector<std::wstring>& names)
{
    std::wstring out;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i > 0) out += (i + 1 == names.size()) ? L" and " : L", ";
        out += names[i];
    }
    return out;
}

// The color the active layout's brand (or clock) shows, as text.
std::wstring ShownTextColor(const DisplayProfile& p, bool brand)
{
    return EmitColorSpecValue(brand ? BrandTextColorFor(p.brandChrome)
                                    : ClockTextColorFor(p.clockChrome));
}

// What Apply to all layouts would do now. `checkDisk` reads each candidate's file time, so
// the inspector's drawing leaves it off and the click turns it on.
ApplyAllPlan PlanApplyToAll(bool brand, bool checkDisk)
{
    ApplyAllPlan plan;
    const int active = g_activeProfileIdx;
    if (active < 0 || active >= (int)g_cfg.profiles.size()) return plan;
    const WidgetKind kind = brand ? WidgetKind::Brand : WidgetKind::Clock;
    const std::wstring color = ShownTextColor(g_cfg.profiles[(size_t)active], brand);
    for (int i = 0; i < (int)g_cfg.profiles.size(); ++i) {
        if (i == active) continue;
        const DisplayProfile& p = g_cfg.profiles[(size_t)i];
        // A layout without the brand (or clock) on its strip shows no such color and keeps
        // no entry for it in its file.
        if (!Editor_Widget_IsOnStrip(p, kind)) continue;
        if (ShownTextColor(p, brand) == color) continue;
        if (IsLayoutReadOnly(p))                            plan.readOnly.push_back(p.name);
        else if (checkDisk && Persist_FileChangedOnDisk(i)) plan.onDisk.push_back(p.name);
        else                                                plan.change.push_back(i);
    }
    return plan;
}

void TraceApplyAll(const std::wstring& line)
{
    if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(line.c_str());
}

// Sets the color in every planned layout as one undo step, and says what happened on the
// status line.
void ApplyToAll(HWND hwnd, bool brand)
{
    const int active = g_activeProfileIdx;
    if (active < 0 || active >= (int)g_cfg.profiles.size()) return;
    const ApplyAllPlan plan = PlanApplyToAll(brand, /*checkDisk=*/true);
    const DisplayProfile& src = g_cfg.profiles[(size_t)active];
    const ColorSpec color = brand ? BrandTextColorFor(src.brandChrome)
                                  : ClockTextColorFor(src.clockChrome);
    std::vector<std::wstring> names;
    if (!plan.change.empty()) {
        Editor_Undo_BeginMany(plan.change);
        for (int i : plan.change) {
            DisplayProfile& p = g_cfg.profiles[(size_t)i];
            if (brand) { p.brandChrome.color = color; p.brandChrome.colorSet = true; }
            else       { p.clockChrome.color = color; p.clockChrome.colorSet = true; }
            names.push_back(p.name);
        }
        Editor_Undo_CommitMany();
    }
    std::wstring note;
    if (!names.empty())
        note = std::wstring(brand ? L"Brand" : L"Clock") + L" text color changed in " +
               std::to_wstring(names.size()) + (names.size() == 1 ? L" layout: " : L" layouts: ") +
               JoinNames(names) + L".";
    if (!plan.onDisk.empty()) {
        if (!note.empty()) note += L" ";
        note += JoinNames(plan.onDisk) + (plan.onDisk.size() == 1 ? L" changed on disk and was left out."
                                                                  : L" changed on disk and were left out.");
    }
    if (!note.empty()) Editor_Widget_SetStripNote(g_cfg.profiles[(size_t)active], note.c_str());
    TraceApplyAll(std::wstring(L"[inspector] apply-all done which=") + (brand ? L"brand" : L"clock") +
                  L" changed=" + std::to_wstring(names.size()) + L" names=\"" + JoinNames(names) +
                  L"\" skipped=\"" + JoinNames(plan.onDisk) + L"\"\n");
    InvalidateRect(hwnd, nullptr, FALSE);
}
}  // namespace

// The button's words and whether it can be pressed: "Apply to all layouts (3)", or, with
// nothing to change, why not.
static std::wstring InspectorApplyAllLabel(bool brand, bool* enabled)
{
    const ApplyAllPlan plan = PlanApplyToAll(brand, /*checkDisk=*/false);
    *enabled = !plan.change.empty();
    if (*enabled) return L"Apply to all layouts (" + std::to_wstring(plan.change.size()) + L")";
    if (!plan.readOnly.empty()) return L"The other layouts are read-only";
    return L"All layouts already use this color";
}

// The Text card's Apply to all layouts pill on `row`: as wide as its words plus s16 each side
// (at most the row). Dimmed, and saying why, when there is nothing to change.
static void InspectorDrawApplyAllPill(const D2D1_RECT_F& row, bool brand, const EditorTheme& th,
                                      float fade)
{
    bool enabled = false;
    const std::wstring label = InspectorApplyAllLabel(brand, &enabled);
    const float pillH = EditorSize::controlHeight;
    const float padX  = EditorSpacing::s16;
    float textW = 0.0f;
    IDWriteTextLayout* tl = nullptr;
    if (g_dw && g_fmtPillCenter &&
        SUCCEEDED(g_dw->CreateTextLayout(label.c_str(), (UINT32)label.size(), g_fmtPillCenter,
                                         row.right - row.left, pillH, &tl)) && tl) {
        DWRITE_TEXT_METRICS m{};
        tl->GetMetrics(&m);
        textW = m.width;
        tl->Release();
    }
    const float w = std::min(row.right - row.left, std::ceil(textW) + 2.0f * padX);
    const D2D1_RECT_F r = {row.left, row.top, row.left + w, row.top + pillH};
    PillBackgroundSpec spec = { r, Editor_PillRadius(r), PillVariant::Glass,
                                /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
    const PillBackgroundState st = { 0.0f, false, !enabled, fade };
    Editor_PillButton_DrawBackground(spec, st, th);
    g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, st, th));
    g_rt->DrawTextW(label.c_str(), (UINT32)label.size(), g_fmtPillCenter, r, g_dynBrush);
    if (enabled) {
        s_fieldHits.push_back({ r, brand ? InspectorFieldId::BrandApplyAll : InspectorFieldId::ClockApplyAll,
                                InspectorWidgetKind::ChromeButton, g_activeProfileIdx,
                                brand ? kChromeKeyBrand : kChromeKeyClock, std::wstring{} });
    }
    if (Editor_InspectorTraceEnabled()) {
        wchar_t tb[256];
        _snwprintf_s(tb, _TRUNCATE,
            L"[inspector] apply-all button which=%ls enabled=%d label=\"%ls\" x=%d y=%d w=%d h=%d\n",
            brand ? L"brand" : L"clock", enabled ? 1 : 0, label.c_str(), (int)r.left, (int)r.top,
            (int)(r.right - r.left), (int)(r.bottom - r.top));
        static std::wstring s_last[2];
        std::wstring& last = s_last[brand ? 0 : 1];
        if (last != tb) { last = tb; Editor_InspectorTrace(tb); }
    }
}

// Apply to all layouts: a confirmation that names the count and the layouts, and any left
// out; Change applies (ApplyToAll), Cancel changes nothing.
static void InspectorAskApplyToAll(HWND hwnd, bool brand)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"apply-all")) return;
    const ApplyAllPlan plan = PlanApplyToAll(brand, /*checkDisk=*/true);
    const EditorTheme& th = *g_editorTheme;
    std::vector<std::wstring> names;
    for (int i : plan.change) names.push_back(g_cfg.profiles[(size_t)i].name);
    const wchar_t* what = brand ? L"brand" : L"clock";
    std::vector<ModalBodyLine> body;
    std::wstring lead;
    if (!names.empty()) {
        lead = std::wstring(L"Change ") + what + L" text color in " + std::to_wstring(names.size()) +
               (names.size() == 1 ? L" layout:" : L" layouts:");
        body.push_back({lead, th.textPrimary, false});
        for (const auto& n : names) body.push_back({L"• " + n, th.textPrimary, true});
    } else {
        lead = std::wstring(L"No layout can take the ") + what + L" text color now.";
        body.push_back({lead, th.textPrimary, false});
    }
    std::wstring diskLine, roLine;
    if (!plan.onDisk.empty())
        diskLine = JoinNames(plan.onDisk) + L" changed on disk and will be left out.";
    if (!plan.readOnly.empty())
        roLine = JoinNames(plan.readOnly) + L" can't be changed (read-only) and will be left out.";
    if (!diskLine.empty()) body.push_back({diskLine, th.textMuted, false});
    if (!roLine.empty())   body.push_back({roLine, th.textMuted, false});
    if (!names.empty())
        body.push_back({L"Nothing is written until you save.", th.textMuted, false,
                        /*spaceBefore=*/true});
    TraceApplyAll(std::wstring(L"[inspector] apply-all confirm which=") + what +
                  L" count=" + std::to_wstring(names.size()) + L" names=\"" + JoinNames(names) +
                  L"\" lead=\"" + lead + L"\" disk=\"" + diskLine + L"\"\n");
    // No close tween: applying changes layouts, which must not happen inside a paint.
    std::vector<ModalPill> pills;
    if (!names.empty()) {
        pills.push_back({L"Change", /*isPrimary=*/true,  /*playCloseOut=*/false});
        pills.push_back({L"Cancel", /*isPrimary=*/false, /*playCloseOut=*/false});
    } else {
        pills.push_back({L"OK", /*isPrimary=*/true, /*playCloseOut=*/false});
    }
    const int cancelIdx = (int)pills.size() - 1;
    const bool canApply = !names.empty();
    Editor_ShowModal_Generic(hwnd, L"Apply to all layouts?", std::move(body), std::move(pills),
                             /*initialFocusIdx=*/0, cancelIdx,
                             [hwnd, brand, canApply](int choice) {
        if (canApply && choice == 0) { ApplyToAll(hwnd, brand); return; }
        TraceApplyAll(std::wstring(L"[inspector] apply-all cancel which=") +
                      (brand ? L"brand" : L"clock") + L"\n");
    });
}

static bool InspectorIsWidgetKey(const std::wstring& key)
{
    return key == kChromeKeyBrand || key == kChromeKeyClock;
}

// The target of an effects edit: the zone with this id, or the brand / clock
// (kChromeKeyBrand / kChromeKeyClock), whose effects live under effects.regions.brand /
// .clock. Each stand-in has role and id equal to its key, so InspectorEffectKeyFor gives
// that key. A zone wins if one has that id.
static ZoneConfig* InspectorEffectTargetMut(DisplayProfile& pp, const std::wstring& zoneId)
{
    if (ZoneConfig* z = InspectorFindZoneConfigMut(pp, zoneId)) return z;
    if (zoneId == kChromeKeyBrand) {
        static ZoneConfig s_brand;
        s_brand.role = kChromeKeyBrand;
        s_brand.id   = kChromeKeyBrand;
        return &s_brand;
    }
    if (zoneId == kChromeKeyClock) {
        static ZoneConfig s_clock;
        s_clock.role = kChromeKeyClock;
        s_clock.id   = kChromeKeyClock;
        return &s_clock;
    }
    return nullptr;
}

// The brand / clock shadow as the strip draws it: effects.regions.<key>.shadow when the
// layout has one, else the values carried over from the older keys (LayoutCompile).
static LayoutCompile::WidgetShadow InspectorWidgetShadow(const DisplayProfile& pp,
                                                         const std::wstring& key)
{
    const EffectsConfig& fx = pp.effects ? *pp.effects : g_cfg.effects;
    return key == kChromeKeyClock ? LayoutCompile::ResolveClockShadow(pp, fx)
                                  : LayoutCompile::ResolveBrandShadow(pp, fx);
}

// The widget's effects.regions.<key>.shadow entry, made on the first change from the values
// the card shows (InspectorWidgetShadow), so the first edit changes only what was edited.
// The side is not used for widgets; a new entry gets the side facing the content (the
// brand at the left end casts to the right).
static RegionShadow* InspectorWidgetShadowEnsure(DisplayProfile& pp, const std::wstring& key,
                                                 bool* created)
{
    const LayoutCompile::WidgetShadow shown = InspectorWidgetShadow(pp, key);
    EffectsConfig* fx = InspectorEnsureEffects(pp);
    auto it = fx->regionShadows.find(key);
    if (it != fx->regionShadows.end() && it->second.explicitConfig) return &it->second;
    const WidgetSide end = (key == kChromeKeyClock) ? pp.clockChrome.side : pp.brandChrome.side;
    RegionShadow rs;
    rs.explicitConfig = true;
    rs.enabled        = shown.enabled;
    rs.width          = shown.width;
    rs.alpha          = shown.alpha;
    rs.side           = (end == WidgetSide::Left) ? ShadowSide::Right : ShadowSide::Left;
    fx->regionShadows[key] = rs;
    if (created) *created = true;
    return &fx->regionShadows[key];
}

// The brand / clock fade as the strip draws it: effects.regions.<key>.fade when the layout
// has one, else what the older keys carry over (the clock's clock_chrome.fade_width).
static LayoutCompile::WidgetFade InspectorWidgetFade(const DisplayProfile& pp,
                                                     const std::wstring& key)
{
    const EffectsConfig& fx = pp.effects ? *pp.effects : g_cfg.effects;
    return key == kChromeKeyClock ? LayoutCompile::ResolveClockFade(pp, fx)
                                  : LayoutCompile::ResolveBrandFade(pp, fx);
}

// The widget's effects.regions.<key>.fade entry, made on the first change from the values
// the card shows (InspectorWidgetFade), as InspectorWidgetShadowEnsure. No side: a widget's
// fade always runs toward its inner edge.
static RegionFade* InspectorWidgetFadeEnsure(DisplayProfile& pp, const std::wstring& key,
                                             bool* created)
{
    const LayoutCompile::WidgetFade shown = InspectorWidgetFade(pp, key);
    EffectsConfig* fx = InspectorEnsureEffects(pp);
    auto it = fx->regionFades.find(key);
    if (it != fx->regionFades.end() && it->second.explicitConfig) return &it->second;
    RegionFade rf;
    rf.explicitConfig = true;
    rf.enabled        = shown.enabled;
    rf.width          = shown.width > 0.0f ? shown.width : kDefaultFadeWidth;
    fx->regionFades[key] = rf;
    if (created) *created = true;
    return &fx->regionFades[key];
}

// The side of a widget its shadow and fade run from: the edge facing the content (a
// widget at the left end of the strip faces right).
static bool InspectorWidgetFacesRight(const DisplayProfile& pp, const std::wstring& key)
{
    const WidgetSide end = (key == kChromeKeyClock) ? pp.clockChrome.side : pp.brandChrome.side;
    return end == WidgetSide::Left;
}

// A new brand background starts as the brand's color from colors.json, so turning it on
// changes nothing on screen until it is edited; a new clock background starts as
// colors.json clock.background (which the strip never paints on its own). A solid color
// becomes two equal stops, at the angle new backgrounds use (top to bottom).
static ColorSpec InspectorWidgetStartGradient(const std::wstring& key)
{
    constexpr float kStartAngleDeg = 180.0f;
    const ColorSpec& from = (key == kChromeKeyClock) ? g_clockBg : g_brandBg;
    if (from.isGradient && from.gradStops.size() >= 2) return from;
    ColorSpec cs = from;
    cs.isGradient = true;
    cs.gradAngle  = kStartAngleDeg;
    cs.gradStops  = { {0.0f, from.solid}, {1.0f, from.solid} };
    return cs;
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
        const std::wstring key = InspectorEffectKeyFor(pp, *zc, InspectorEffectMap::Shadow);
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
        //   1=Default, 2=Light, 3=Regular, 4=Medium, 5=Bold, 6=Black.
        // currentValue is the display-label string ("Light", "Bold", etc. or "Default")
        // published by the render path — compare against it for the checked-state marker.
        const wchar_t* cur = fh.currentValue.c_str();
        items.push_back({PopupItemKind::Action, L"Default", 1,
                         wcscmp(cur, L"Default") == 0, false, false, {}});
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
    } else if (fh.field == InspectorFieldId::ClockTextWeight) {
        // The clock's weights (kClockWeights); cmd = index + 1. currentValue is the label.
        for (int i = 0; i < kClockWeightCount; ++i) {
            items.push_back({PopupItemKind::Action, kClockWeights[i].label, i + 1,
                             fh.currentValue == kClockWeights[i].label, false, false, {}});
        }
    } else if (fh.field == InspectorFieldId::FontItalic) {
        // Tri-state italic. cmd encoding for the commit branch:
        //   1=(inherit), 2=Regular, 3=Italic.
        const wchar_t* cur = fh.currentValue.c_str();
        items.push_back({PopupItemKind::Action, L"Default", 1,
                         wcscmp(cur, L"Default") == 0, false, false, {}});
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
        items.push_back({PopupItemKind::Action, L"Default", 1,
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
                         if (capturedField == InspectorFieldId::ClockTextWeight)
                             InspectorCommitWidgetChoice(hwnd, capturedField, capturedProfile,
                                                         capturedZoneId, cmd);
                         else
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
    items.push_back({PopupItemKind::Action, L"None", 1,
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
    items.push_back({PopupItemKind::Action, L"New group…", newCmd,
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

// What an effect starts with when its switch creates it: the shipped Ticker layout's
// values (assets/profiles/ticker.json). Its headlines background (four stops) and overlay
// (black from the top, clear by 60%, at 98%); it has no zone shadow, so a shadow starts
// like its brand edge shadow (right, 12 px, alpha 0.95; brand_chrome.shadow_width and
// the brand shadow's alpha in render_d2d.cpp).
static constexpr const wchar_t* kNewBackgroundGradient =
    L"linear(180,#292929 0%,#070707 35%,#191919 80%,#000000 100%)";
static constexpr const wchar_t* kNewOverlayGradient =
    L"linear(180,#000000 0%,#00000000 60%,#00000000 100%)";
static constexpr float kNewOverlayOpacity = 0.98f;
static constexpr float kNewShadowWidthPx  = 12.0f;
static constexpr float kNewShadowAlpha    = 0.95f;

// The brand / clock Shadow card's switch: turns the shadow the strip draws off or on. The
// first change writes effects.regions.<key>.shadow from the values shown, so turning it
// off and on again gives back the same fade. One undo step.
static void InspectorToggleWidgetShadow(HWND hwnd, const InspectorFieldHit& fh)
{
    DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];
    const bool wasOn = InspectorWidgetShadow(pp, fh.zoneId).enabled;
    const EditorChromeSel which = (fh.zoneId == kChromeKeyClock) ? EditorChromeSel::Clock
                                                                 : EditorChromeSel::Brand;
    Editor_Undo_Begin(fh.profileIdx);
    bool created = false;
    RegionShadow* rs = InspectorWidgetShadowEnsure(pp, fh.zoneId, &created);
    rs->enabled = !wasOn;
    if (rs->enabled && rs->width <= 0.0f) rs->width = kNewShadowWidthPx;
    if (rs->enabled && rs->alpha <= 0.0f) rs->alpha = kNewShadowAlpha;
    if (created) InspectorTraceOverrideCreated(fh.field, fh.profileIdx, fh.zoneId, L"shadow");
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(fh.profileIdx, std::wstring{});
    g_editorChromeSel = which;
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommitExplicit(fh.field, L"effects-toggle", fh.profileIdx,
                                 /*committed*/true, /*mutated*/true, /*noop*/false);
}

// The brand / clock Fade card's switch, as the Shadow card's above: the first change writes
// effects.regions.<key>.fade from the values shown; off writes enabled false and keeps the
// width. One undo step.
static void InspectorToggleWidgetFade(HWND hwnd, const InspectorFieldHit& fh)
{
    DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];
    const bool wasOn = InspectorWidgetFade(pp, fh.zoneId).enabled;
    Editor_Undo_Begin(fh.profileIdx);
    bool created = false;
    RegionFade* rf = InspectorWidgetFadeEnsure(pp, fh.zoneId, &created);
    rf->enabled = !wasOn;
    if (rf->enabled && rf->width <= 0.0f) rf->width = kDefaultFadeWidth;
    if (created) InspectorTraceOverrideCreated(fh.field, fh.profileIdx, fh.zoneId, L"fade");
    InspectorWidgetEditEnd(hwnd, fh.profileIdx, fh.zoneId, /*mutated*/true, /*fonts*/false);
    InspectorTraceCommitExplicit(fh.field, L"effects-toggle", fh.profileIdx,
                                 /*committed*/true, /*mutated*/true, /*noop*/false);
}

// F33-4: a card's header switch (BackgroundEnabled / OverlayEnabled / ShadowEnabled).
// Flips enabled on the zone's entry. A zone with no entry shows the switch off, so the
// switch creates one that is on (backgrounds and overlays with a starting gradient,
// shadows with RegionShadow's defaults), allocating p.effects if needed. Traces the Q3
// contract: committed=1 mutated=1 on a change, committed=1 noop=1 otherwise.
static void InspectorToggleEffectsEnabled(HWND hwnd,
                                           const InspectorFieldHit& fh)
{
    if (fh.profileIdx < 0 ||
        fh.profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& pp = g_cfg.profiles[(size_t)fh.profileIdx];
    if (fh.field == InspectorFieldId::ShadowEnabled && InspectorIsWidgetKey(fh.zoneId) &&
        !InspectorFindZoneConfigMut(pp, fh.zoneId)) {
        InspectorToggleWidgetShadow(hwnd, fh);
        return;
    }
    if (fh.field == InspectorFieldId::FadeEnabled && InspectorIsWidgetKey(fh.zoneId) &&
        !InspectorFindZoneConfigMut(pp, fh.zoneId)) {
        InspectorToggleWidgetFade(hwnd, fh);
        return;
    }
    ZoneConfig* zc = InspectorEffectTargetMut(pp, fh.zoneId);
    if (!zc) return;

    const std::wstring key = InspectorEffectKeyFor(pp, *zc, InspectorEffectMapOf(fh.field));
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
                // No background in the file draws none, and the card's switch shows it
                // off, so turning it on creates one that is on, with a starting gradient.
                RegionBackground rb;
                rb.explicitConfig = true;
                rb.enabled        = true;
                rb.gradient       = (key == kChromeKeyBrand ||
                                     (key == kChromeKeyClock && !InspectorFindZoneConfigMut(pp, key)))
                                        ? InspectorWidgetStartGradient(key)
                                        : ParseColorSpec(kNewBackgroundGradient);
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
                RegionOverlay ro;   // as the background above
                ro.explicitConfig = true;
                ro.enabled        = true;
                ro.gradient       = ParseColorSpec(kNewOverlayGradient);
                ro.opacity        = kNewOverlayOpacity;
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
                // No shadow in the file draws none, and the header switch shows it off,
                // so turning it on creates one that is on, starting as the Ticker's.
                RegionShadow rs;
                rs.explicitConfig = true;
                rs.enabled        = true;
                rs.side           = ShadowSide::Right;
                rs.width          = kNewShadowWidthPx;
                rs.alpha          = kNewShadowAlpha;
                fx->regionShadows[key] = rs;
                createdOverride = true;
            } else {
                it->second.enabled        = !it->second.enabled;
                it->second.explicitConfig = true;
            }
            mutated = true;
            break;
        }
        case InspectorFieldId::FadeEnabled: {
            kind = L"fade";
            EffectsConfig* fx = InspectorEnsureEffects(pp);
            auto it = fx->regionFades.find(key);
            if (it == fx->regionFades.end()) {
                // As the shadow above: the switch creates one that is on, at the right
                // edge and the default width, with the side written out.
                RegionFade rf;
                rf.explicitConfig = true;
                rf.enabled        = true;
                rf.side           = FadeSide::Right;
                rf.sideSet        = true;
                rf.width          = kDefaultFadeWidth;
                fx->regionFades[key] = rf;
                createdOverride = true;
            } else {
                it->second.enabled        = !it->second.enabled;
                it->second.explicitConfig = true;
                if (it->second.enabled && it->second.width <= 0.0f)
                    it->second.width = kDefaultFadeWidth;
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
    ZoneConfig* zc = InspectorEffectTargetMut(pp, fh.zoneId);
    if (!zc) return;
    const std::wstring key = InspectorEffectKeyFor(pp, *zc, InspectorEffectMapOf(fh.gradRegion));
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
                ZoneConfig* z = InspectorEffectTargetMut(p, zoneId);
                if (!z) return;
                const std::wstring k = InspectorEffectKeyFor(p, *z, InspectorEffectMapOf(region));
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
    ZoneConfig* zc = InspectorEffectTargetMut(pp, fh.zoneId);
    if (!zc) return;
    const std::wstring key = InspectorEffectKeyFor(pp, *zc, InspectorEffectMapOf(fh.gradRegion));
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
    ZoneConfig* zc = InspectorEffectTargetMut(pp, s_gradDrag.zoneId);
    if (!zc) return true;
    const std::wstring key = InspectorEffectKeyFor(pp, *zc,
                                                   InspectorEffectMapOf(s_gradDrag.region));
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

// ─── Sliders ───────────────────────────────────────────────────────────────
// The range each slider covers. Typing is limited the same way (owner, 2026-12-15); a value
// past it already in the file still loads, with the knob at the end. A drag writes whole
// pixels or whole percent.
static constexpr float kShadowWidthSliderMaxPx = 64.0f;   // widest edge shadow a drag sets
static constexpr float kWidgetGapMaxPx         = 256.0f;  // widest brand / clock gap typed
static constexpr float kContainerSpacingMaxPx  = 256.0f;  // widest container gap / padding typed
// Widest fade a drag sets: room above the 96 px default and the clock's carried-over 140.
static constexpr float kFadeWidthSliderMaxPx   = 256.0f;
// Widest edge fade typed on a brand / clock background (the fade stays inside the widget,
// which the renderer also limits to its width).
static constexpr float kBgFadeWidthMaxPx       = 256.0f;

static float InspectorSliderMax(InspectorFieldId f)
{
    if (f == InspectorFieldId::ShadowWidth)   return kShadowWidthSliderMaxPx;
    if (f == InspectorFieldId::FadeCardWidth) return kFadeWidthSliderMaxPx;
    return 1.0f;
}

// Slider position 0..1 to the stored value: whole pixels for the widths, whole percent for
// Strength and Opacity (0..1).
static float InspectorSliderValueFrom01(InspectorFieldId f, float v01)
{
    v01 = std::clamp(v01, 0.0f, 1.0f);
    if (f == InspectorFieldId::ShadowWidth || f == InspectorFieldId::FadeCardWidth)
        return std::round(v01 * InspectorSliderMax(f));
    return std::round(v01 * 100.0f) / 100.0f;
}

// Writes a slider value into the zone's shadow (Width, Strength) or overlay (Opacity),
// creating the entry if the zone has none (a slider is only shown while its effect is on,
// so it normally exists). Returns true if the stored value changed.
static bool InspectorSliderApply(HWND hwnd, float px)
{
    if (s_sliderDrag.profileIdx < 0 ||
        s_sliderDrag.profileIdx >= (int)g_cfg.profiles.size()) return false;
    DisplayProfile& pp = g_cfg.profiles[(size_t)s_sliderDrag.profileIdx];
    ZoneConfig* zc = InspectorEffectTargetMut(pp, s_sliderDrag.zoneId);
    if (!zc) return false;
    const std::wstring key = InspectorEffectKeyFor(pp, *zc,
                                                   InspectorEffectMapOf(s_sliderDrag.field));
    if (key.empty()) return false;
    const float v = InspectorSliderValueFrom01(
        s_sliderDrag.field, Editor_SliderValueAt(s_sliderDrag.track, px));

    EffectsConfig* fx = InspectorEnsureEffects(pp);
    float* slot = nullptr;
    bool*  explicitFlag = nullptr;
    bool   widgetCreated = false;   // a widget entry made now is a change even at the same value
    if (s_sliderDrag.field == InspectorFieldId::OverlayOpacity) {
        auto it = fx->regionOverlays.find(key);
        if (it == fx->regionOverlays.end()) {
            RegionOverlay ro;
            ro.explicitConfig = true;
            it = fx->regionOverlays.emplace(key, ro).first;
            InspectorTraceOverrideCreated(s_sliderDrag.field, s_sliderDrag.profileIdx,
                                          s_sliderDrag.zoneId, L"overlay");
        }
        slot = &it->second.opacity;
        explicitFlag = &it->second.explicitConfig;
    } else if (s_sliderDrag.field == InspectorFieldId::FadeCardWidth) {
        RegionFade* rf = nullptr;
        if (InspectorIsWidgetKey(s_sliderDrag.zoneId) &&
            !InspectorFindZoneConfigMut(pp, s_sliderDrag.zoneId)) {
            // The brand / clock fade: made from the shown values on the first change.
            rf = InspectorWidgetFadeEnsure(pp, s_sliderDrag.zoneId, &widgetCreated);
        } else {
            auto it = fx->regionFades.find(key);
            if (it == fx->regionFades.end()) {
                RegionFade nf;
                nf.explicitConfig = true;
                nf.sideSet        = true;
                it = fx->regionFades.emplace(key, nf).first;
                widgetCreated = true;   // a new entry is a change even at the same width
            }
            rf = &it->second;
        }
        if (widgetCreated)
            InspectorTraceOverrideCreated(s_sliderDrag.field, s_sliderDrag.profileIdx,
                                          s_sliderDrag.zoneId, L"fade");
        slot = &rf->width;
        explicitFlag = &rf->explicitConfig;
    } else if (InspectorIsWidgetKey(s_sliderDrag.zoneId) &&
               !InspectorFindZoneConfigMut(pp, s_sliderDrag.zoneId)) {
        // The brand / clock shadow: made from the shown values on the first change.
        RegionShadow* rs = InspectorWidgetShadowEnsure(pp, s_sliderDrag.zoneId, &widgetCreated);
        if (widgetCreated)
            InspectorTraceOverrideCreated(s_sliderDrag.field, s_sliderDrag.profileIdx,
                                          s_sliderDrag.zoneId, L"shadow");
        slot = (s_sliderDrag.field == InspectorFieldId::ShadowWidth) ? &rs->width : &rs->alpha;
        explicitFlag = &rs->explicitConfig;
    } else {
        auto it = fx->regionShadows.find(key);
        if (it == fx->regionShadows.end()) {
            RegionShadow rs;
            rs.explicitConfig = true;
            it = fx->regionShadows.emplace(key, rs).first;
            InspectorTraceOverrideCreated(s_sliderDrag.field, s_sliderDrag.profileIdx,
                                          s_sliderDrag.zoneId, L"shadow");
        }
        slot = (s_sliderDrag.field == InspectorFieldId::ShadowWidth) ? &it->second.width
                                                                     : &it->second.alpha;
        explicitFlag = &it->second.explicitConfig;
    }
    if (*slot == v && !widgetCreated) return false;
    *slot = v;
    *explicitFlag = true;
    ApplyFullLayoutPipeline();
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

static void InspectorSliderArm(HWND hwnd, const InspectorFieldHit& fh, float px)
{
    if (fh.profileIdx < 0 || fh.profileIdx >= (int)g_cfg.profiles.size()) return;
    s_sliderDrag            = {};
    s_sliderDrag.active     = true;
    s_sliderDrag.field      = fh.field;
    s_sliderDrag.profileIdx = fh.profileIdx;
    s_sliderDrag.zoneId     = fh.zoneId;
    s_sliderDrag.track      = fh.rect;
    Editor_Undo_Begin(fh.profileIdx);
    s_sliderDrag.changed = InspectorSliderApply(hwnd, px);
    SetCapture(hwnd);
}

static bool InspectorSliderMove(HWND hwnd, float px)
{
    if (!s_sliderDrag.active) return false;
    if (InspectorSliderApply(hwnd, px)) s_sliderDrag.changed = true;
    return true;
}

static void InspectorSliderFinish()
{
    const InspectorSliderDrag d = s_sliderDrag;
    s_sliderDrag = {};
    if (d.changed) Editor_Undo_Commit(d.profileIdx, d.zoneId);
    else           Editor_Undo_Abort();
    InspectorTraceCommitExplicit(d.field, L"slider", d.profileIdx,
                                 /*committed*/true, /*mutated*/d.changed,
                                 /*noop*/!d.changed);
}

static bool InspectorSliderUp(HWND hwnd)
{
    if (!s_sliderDrag.active) return false;
    InspectorSliderFinish();
    if (GetCapture() == hwnd) ReleaseCapture();
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

static void InspectorSliderCaptureLost()
{
    if (s_sliderDrag.active) InspectorSliderFinish();
}

// Largest value each numeric field accepts. Bigger input is clamped, so a slip
// of the keyboard can't produce a window or font too large to work with.
static float InspectorFieldMax(InspectorFieldId f)
{
    switch (f) {
        // Shadow Strength is typed in percent (the file keeps alpha 0..1); Width up to the
        // slider's end. Typing is limited the same way the sliders are.
        case InspectorFieldId::ShadowAlpha:    return 100.0f;
        case InspectorFieldId::ShadowWidth:    return kShadowWidthSliderMaxPx;
        case InspectorFieldId::FadeCardWidth:  return kFadeWidthSliderMaxPx;
        case InspectorFieldId::BgFadeWidth:    return kBgFadeWidthMaxPx;
        case InspectorFieldId::OverlayOpacity: return 100.0f;   // percent, as Strength
        case InspectorFieldId::FontSize:
        case InspectorFieldId::ClockTextSize:  return 400.0f;
        case InspectorFieldId::WidgetGap:      return kWidgetGapMaxPx;
        case InspectorFieldId::ContainerGap:
        case InspectorFieldId::ContainerPadding: return kContainerSpacingMaxPx;
        case InspectorFieldId::FadeWidth:      return 1000.0f;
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

// Typed brand / clock width. Same rules as the canvas drag (Editor_Chrome_OnLButtonUp):
// whole pixels within [kEditorMinZonePx, strip width - the other chrome's width -
// kEditorMinZonePx], one undo step, nothing stored when the width doesn't change, and the
// logo reloaded because it is rasterized at the brand width.
static bool InspectorCommitChromeWidth(HWND hwnd)
{
    const EditorChromeSel which = (s_edit.zoneId == kChromeKeyClock) ? EditorChromeSel::Clock
                                                                      : EditorChromeSel::Brand;
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float typed = 0.0f;
    if (!InspectorParseNumber(s_edit.buffer, typed)) {
        InspectorTraceCommit(s_edit.field, L"parse-failed", false, false, false);
        return false;
    }
    // Editor_ChromeRect reads the active profile; an edit pinned to another one is stale.
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || s_edit.profileIdx != g_activeProfileIdx || !Editor_ChromeResizable(which)) {
        InspectorTraceCommit(s_edit.field, L"chrome-width", false, false, false);
        return false;
    }
    const D2D1_RECT_F cur = Editor_ChromeRect(which);
    // At least the minimum; at most the strip less everything else on it at its smallest.
    const float maxW = Editor_Size_WidgetMaxWidth(*p, which == EditorChromeSel::Brand
                                                          ? StripWidget::Brand : StripWidget::Clock);
    SizeClampWhy why = SizeClampWhy::None;
    const float w = InspectorClampTypedSize(typed, kEditorMinZonePx, maxW, SizeClampWhy::Min,
                                            SizeClampWhy::Rest, why);
    s_edit.buffer = InspectorNumberText(w);   // show the value that was kept
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;
    if (why != SizeClampWhy::None)
        InspectorSetSizeNote(true, w, InspectorSizeNoteText(why, w, true, L"strip", L"on the strip"));
    constexpr float kSameWidthPx = 0.5f;   // same "really changed" test as the drag
    if (std::fabs(w - (cur.right - cur.left)) < kSameWidthPx) {
        InspectorTraceCommit(s_edit.field, L"chrome-width", true, false, true);
        return true;
    }
    const int profileIdx = s_edit.profileIdx;
    Editor_Undo_Begin(profileIdx);
    if (LayoutChild* item = FindStripWidget(*p, which == EditorChromeSel::Brand ? StripWidget::Brand
                                                                                : StripWidget::Clock))
        item->w = AxisSize::Fixed(w);
    ApplyFullLayoutPipeline();
    Editor_RefreshAfterEdit(hwnd);   // the logo is rasterized at the brand width; the window keeps its size
    Editor_Undo_Commit(profileIdx, std::wstring{});
    g_editorChromeSel = which;   // the rebuild leaves zone selection empty
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommit(s_edit.field, L"chrome-width", true, true, false);
    return true;
}

// Typed brand / clock height (shown while its Height is Fixed): whole pixels, at least the
// minimum, at most the strip's height inside its padding. One undo step.
static bool InspectorCommitChromeHeight(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float typed = 0.0f;
    DisplayProfile* p = Editor_ActiveProfileMut();
    const bool clock = s_edit.zoneId == kChromeKeyClock;
    LayoutChild* item = p ? FindStripWidget(*p, clock ? StripWidget::Clock : StripWidget::Brand) : nullptr;
    if (!InspectorParseNumber(s_edit.buffer, typed) || !item || s_edit.profileIdx != g_activeProfileIdx) {
        InspectorTraceCommit(s_edit.field, L"chrome-height", false, false, false);
        return false;
    }
    const float maxH = ResolveWindowHeight() - (float)(p->strip.padTop + p->strip.padBottom);
    SizeClampWhy why = SizeClampWhy::None;
    const float h = InspectorClampTypedSize(typed, kEditorMinZonePx, maxH, SizeClampWhy::Min,
                                            SizeClampWhy::Across, why);
    s_edit.buffer = InspectorNumberText(h);
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;
    if (why != SizeClampWhy::None)
        InspectorSetSizeNote(false, h, InspectorSizeNoteText(why, h, false, L"strip", L"on the strip"));
    if (item->h == AxisSize::Fixed(h)) {
        InspectorTraceCommit(s_edit.field, L"chrome-height", true, false, true);
        return true;
    }
    const int profileIdx = s_edit.profileIdx;
    Editor_Undo_Begin(profileIdx);
    item->h = AxisSize::Fixed(h);
    InspectorWidgetEditEnd(hwnd, profileIdx, s_edit.zoneId, /*mutated=*/true, /*fonts=*/false);
    InspectorTraceCommit(s_edit.field, L"chrome-height", true, true, false);
    return true;
}

// Typed share of a Fill item along its container ({"fill": n}; 1 is written "fill"). Kept to
// three decimals, more than 0. One undo step.
static constexpr float kFillWeightDecimals = 1000.0f;
static constexpr float kFillWeightMin      = 0.001f;
static bool InspectorCommitFillWeight(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    DisplayProfile& pp = g_cfg.profiles[(size_t)s_edit.profileIdx];
    const int idx = s_edit.zoneId.empty() ? g_editorSelectIdx
                                          : InspectorResolveRectIdx(pp, s_edit.zoneId);
    float typed = 0.0f;
    const bool parsed = InspectorParseNumber(s_edit.buffer, typed);
    const float w = std::round(typed * kFillWeightDecimals) / kFillWeightDecimals;
    if (!parsed || w < kFillWeightMin || idx < 0 || idx >= (int)pp.debugRects.size() ||
        !pp.debugRects[(size_t)idx].editChild || !pp.debugRects[(size_t)idx].editParent) {
        InspectorTraceCommit(s_edit.field, L"fill-weight", false, false, false);
        InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
        return false;
    }
    const LayoutDebugRect& sd = pp.debugRects[(size_t)idx];
    AxisSize& m = MainSize(*sd.editChild, sd.editParent->type);
    s_edit.buffer = InspectorNumberText(w);
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;
    if (!IsLinearLayout(sd.editParent->type) || !m.IsFill() || m.value == w) {
        InspectorTraceCommit(s_edit.field, L"fill-weight", true, false, true);
        return true;
    }
    const std::wstring zoneId = s_edit.zoneId;
    Editor_Undo_Begin(s_edit.profileIdx);
    m = AxisSize::Fill(w);
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(s_edit.profileIdx, zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommit(s_edit.field, L"fill-weight", true, true, false);
    return true;
}

// ─── Brand / clock panel commits ───────────────────────────────────────────
// Each is one undo step on the active layout. A key absent from the file is set only when the
// value really changes (choosing what is already shown changes nothing), so untouched
// layouts save as they were.

static constexpr float kClockTextMinPx = 6.0f;   // smallest clock text a typed size keeps

static EditorChromeSel InspectorWidgetOf(const std::wstring& zoneId)
{
    return zoneId == kChromeKeyClock ? EditorChromeSel::Clock : EditorChromeSel::Brand;
}

// Ends a widget edit begun with Editor_Undo_Begin: recompile, rebuild the strip's text
// formats when the clock's text changed, push the undo step, keep the widget selected.
static void InspectorWidgetEditEnd(HWND hwnd, int profileIdx, const std::wstring& zoneId,
                                   bool mutated, bool fonts)
{
    if (!mutated) { Editor_Undo_Abort(); return; }
    ApplyFullLayoutPipeline();
    if (fonts) Editor_RefreshAfterEdit(hwnd);   // the window keeps its size
    Editor_Undo_Commit(profileIdx, std::wstring{});
    g_editorChromeSel = InspectorWidgetOf(zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Side, 12 / 24 hour, Seconds and Weight: a click on a choice (or the Weight menu).
static void InspectorCommitWidgetChoice(HWND hwnd, InspectorFieldId field, int profileIdx,
                                        const std::wstring& zoneId, int cmd)
{
    if (cmd <= 0 || profileIdx < 0 || profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& p = g_cfg.profiles[(size_t)profileIdx];
    const bool isClock = (zoneId == kChromeKeyClock);
    Editor_Undo_Begin(profileIdx);
    bool mutated = false;
    bool fonts   = false;
    switch (field) {
        case InspectorFieldId::WidgetSide: {
            const WidgetSide want = (cmd == 2) ? WidgetSide::Right : WidgetSide::Left;
            WidgetSide& side = isClock ? p.clockChrome.side : p.brandChrome.side;
            if (side != want) {
                side = want;
                Editor_Widget_MoveToSide(p, isClock ? StripWidget::Clock : StripWidget::Brand);
                mutated = true;
            }
            break;
        }
        case InspectorFieldId::ClockHours: {
            const int want = (cmd == 24) ? 24 : 12;
            if (p.clockChrome.hours != want) {
                p.clockChrome.hours = want; p.clockChrome.hoursSet = true; mutated = true;
            }
            break;
        }
        case InspectorFieldId::ClockSeconds: {
            const bool want = (cmd == 2);
            if (p.clockChrome.seconds != want) {
                p.clockChrome.seconds = want; p.clockChrome.secondsSet = true; mutated = true;
            }
            break;
        }
        case InspectorFieldId::ClockTextWeight: {
            if (cmd > kClockWeightCount) break;
            const DWRITE_FONT_WEIGHT want = kClockWeights[cmd - 1].weight;
            if (p.typography.clock.weight != want) {
                p.typography.clock.weight = want; mutated = true; fonts = true;
            }
            break;
        }
        default: break;
    }
    InspectorWidgetEditEnd(hwnd, profileIdx, zoneId, mutated, fonts);
    InspectorTraceCommitExplicit(field, L"widget", profileIdx,
                                 /*committed*/true, mutated, /*noop*/!mutated);
}

// Typed Gap (brand.margin_right / clock.margin_left) and clock text Size
// (typography.roles.clock.size): whole pixels.
static bool InspectorCommitWidgetNumber(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float typed = 0.0f;
    if (!InspectorParseNumber(s_edit.buffer, typed) || typed < 0.0f) {
        InspectorTraceCommit(s_edit.field, L"parse-failed", false, false, false);
        InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
        return false;
    }
    DisplayProfile& p = g_cfg.profiles[(size_t)s_edit.profileIdx];
    const bool isClock = (s_edit.zoneId == kChromeKeyClock);
    const bool isSize  = (s_edit.field == InspectorFieldId::ClockTextSize);
    const float minV   = isSize ? kClockTextMinPx : 0.0f;
    const float v = std::round(std::clamp(typed, minV, InspectorFieldMax(s_edit.field)));
    s_edit.buffer = InspectorNumberText(v);   // show the value that was kept
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;

    const int profileIdx = s_edit.profileIdx;
    Editor_Undo_Begin(profileIdx);
    bool mutated = false;
    if (isSize) {
        if (p.typography.clock.size != v) { p.typography.clock.size = v; mutated = true; }
    } else if (isClock) {
        if (EffectiveClockGap(p) != v) { p.clockGap = v; p.hasClockGap = true; mutated = true; }
    } else {
        if (EffectiveBrandGap(p) != v) { p.brandGap = v; p.hasBrandGap = true; mutated = true; }
    }
    InspectorWidgetEditEnd(hwnd, profileIdx, s_edit.zoneId, mutated, isSize);
    InspectorTraceCommit(s_edit.field, L"widget", true, mutated, !mutated);
    return true;
}

// Typed Shadow Width (pixels) / Strength (percent) on the brand or clock card.
static bool InspectorCommitWidgetShadowNum(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float typed = 0.0f;
    if (!InspectorParseNumber(s_edit.buffer, typed) || typed < 0.0f) {
        InspectorTraceCommit(s_edit.field, L"parse-failed", false, false, false);
        InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
        return false;
    }
    DisplayProfile& p = g_cfg.profiles[(size_t)s_edit.profileIdx];
    const bool isWidth = (s_edit.field == InspectorFieldId::ShadowWidth);
    const float shownV = std::round(std::min(typed, InspectorFieldMax(s_edit.field)));
    const float v      = isWidth ? shownV : shownV / 100.0f;
    s_edit.buffer = InspectorNumberText(shownV);
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;

    const LayoutCompile::WidgetShadow shown = InspectorWidgetShadow(p, s_edit.zoneId);
    if ((isWidth ? shown.width : shown.alpha) == v) {
        InspectorTraceCommit(s_edit.field, L"widget-shadow", true, false, true);
        return true;
    }
    const int profileIdx = s_edit.profileIdx;
    Editor_Undo_Begin(profileIdx);
    bool created = false;
    RegionShadow* rs = InspectorWidgetShadowEnsure(p, s_edit.zoneId, &created);
    if (isWidth) rs->width = v;
    else         rs->alpha = v;
    if (created) InspectorTraceOverrideCreated(s_edit.field, profileIdx, s_edit.zoneId, L"shadow");
    InspectorWidgetEditEnd(hwnd, profileIdx, s_edit.zoneId, /*mutated*/true, /*fonts*/false);
    InspectorTraceCommit(s_edit.field, L"widget-shadow", true, true, false);
    return true;
}

// Parses a typed effect number (whole units, at most the field's maximum) and shows the kept
// value in the field. False (with a flash) when it isn't a number.
static bool InspectorTakeTypedEffectNumber(HWND hwnd, float* out)
{
    float typed = 0.0f;
    if (!InspectorParseNumber(s_edit.buffer, typed) || typed < 0.0f) {
        InspectorTraceCommit(s_edit.field, L"parse-failed", false, false, false);
        InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
        return false;
    }
    *out = std::round(std::min(typed, InspectorFieldMax(s_edit.field)));
    s_edit.buffer = InspectorNumberText(*out);
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;
    return true;
}

// Typed Fade width, on a zone, the brand or the clock. A zone with no fade gets one (on, at
// the right edge); the brand / clock entry is made from the shown values. One undo step.
static bool InspectorCommitFadeWidth(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float v = 0.0f;
    if (!InspectorTakeTypedEffectNumber(hwnd, &v)) return false;
    const int profileIdx = s_edit.profileIdx;
    DisplayProfile& p = g_cfg.profiles[(size_t)profileIdx];
    const bool widget = InspectorIsWidgetKey(s_edit.zoneId) &&
                        !InspectorFindZoneConfigMut(p, s_edit.zoneId);
    if (widget) {
        if (InspectorWidgetFade(p, s_edit.zoneId).width == v) {
            InspectorTraceCommit(s_edit.field, L"fade", true, false, true);
            return true;
        }
        Editor_Undo_Begin(profileIdx);
        bool created = false;
        RegionFade* rf = InspectorWidgetFadeEnsure(p, s_edit.zoneId, &created);
        rf->width = v;
        if (created) InspectorTraceOverrideCreated(s_edit.field, profileIdx, s_edit.zoneId, L"fade");
        InspectorWidgetEditEnd(hwnd, profileIdx, s_edit.zoneId, /*mutated*/true, /*fonts*/false);
        InspectorTraceCommit(s_edit.field, L"fade", true, true, false);
        return true;
    }
    ZoneConfig* zc = InspectorFindZoneConfigMut(p, s_edit.zoneId);
    const std::wstring key = zc ? InspectorEffectKeyFor(p, *zc, InspectorEffectMap::Fade)
                                : std::wstring{};
    if (key.empty()) {
        InspectorTraceCommit(s_edit.field, L"fade", false, false, false);
        return false;
    }
    if (p.effects) {
        auto it = p.effects->regionFades.find(key);
        if (it != p.effects->regionFades.end() && it->second.width == v) {
            InspectorTraceCommit(s_edit.field, L"fade", true, false, true);
            return true;
        }
    }
    Editor_Undo_Begin(profileIdx);
    EffectsConfig* fx = InspectorEnsureEffects(p);
    auto it = fx->regionFades.find(key);
    if (it == fx->regionFades.end()) {
        RegionFade rf;
        rf.sideSet = true;
        it = fx->regionFades.emplace(key, rf).first;
        InspectorTraceOverrideCreated(s_edit.field, profileIdx, s_edit.zoneId, L"fade");
    }
    it->second.explicitConfig = true;
    it->second.width          = v;
    const std::wstring zoneId = s_edit.zoneId;
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommit(s_edit.field, L"fade", true, true, false);
    return true;
}

// Typed Opacity on the brand / clock Overlay card (percent; the file keeps 0..1). The card
// shows its body only while an overlay exists, so the entry is there. One undo step.
static bool InspectorCommitWidgetOverlayOpacity(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float pct = 0.0f;
    if (!InspectorTakeTypedEffectNumber(hwnd, &pct)) return false;
    const float v = pct / 100.0f;
    const int profileIdx = s_edit.profileIdx;
    DisplayProfile& p = g_cfg.profiles[(size_t)profileIdx];
    RegionOverlay* ro = nullptr;
    if (EffectsConfig* fx = p.effects.get()) {
        auto it = fx->regionOverlays.find(s_edit.zoneId);
        if (it != fx->regionOverlays.end()) ro = &it->second;
    }
    if (!ro) {
        InspectorTraceCommit(s_edit.field, L"effects-num", false, false, false);
        return false;
    }
    if (ro->opacity == v) {
        InspectorTraceCommit(s_edit.field, L"effects-num", true, false, true);
        return true;
    }
    Editor_Undo_Begin(profileIdx);
    ro->opacity        = v;
    ro->explicitConfig = true;
    InspectorWidgetEditEnd(hwnd, profileIdx, s_edit.zoneId, /*mutated*/true, /*fonts*/false);
    InspectorTraceCommit(s_edit.field, L"effects-num", true, true, false);
    return true;
}

// A zone Fade card's Edge choice: cmd 1 = left, 2 = right, 3 = both. A zone with no fade
// gets one (on, the default width). The side is written out. One undo step.
static void InspectorCommitFadeSide(HWND hwnd, int profileIdx, const std::wstring& zoneId,
                                    int cmd)
{
    if (cmd < 1 || cmd > 3 || profileIdx < 0 || profileIdx >= (int)g_cfg.profiles.size())
        return;
    DisplayProfile& p = g_cfg.profiles[(size_t)profileIdx];
    ZoneConfig* zc = InspectorFindZoneConfigMut(p, zoneId);
    const std::wstring key = zc ? InspectorEffectKeyFor(p, *zc, InspectorEffectMap::Fade)
                                : std::wstring{};
    if (key.empty()) {
        InspectorTraceCommitExplicit(InspectorFieldId::FadeSide, L"fade", profileIdx,
                                     false, false, false);
        return;
    }
    const FadeSide want = cmd == 1 ? FadeSide::Left : cmd == 2 ? FadeSide::Right : FadeSide::Both;
    Editor_Undo_Begin(profileIdx);
    EffectsConfig* fx = InspectorEnsureEffects(p);
    bool mutated = false;
    auto it = fx->regionFades.find(key);
    if (it == fx->regionFades.end()) {
        RegionFade rf;
        rf.explicitConfig = true;
        rf.side           = want;
        rf.sideSet        = true;
        fx->regionFades[key] = rf;
        InspectorTraceOverrideCreated(InspectorFieldId::FadeSide, profileIdx, zoneId, L"fade");
        mutated = true;
    } else if (it->second.side != want || !it->second.sideSet) {
        it->second.side           = want;
        it->second.sideSet        = true;
        it->second.explicitConfig = true;
        mutated = true;
    }
    if (!mutated) {
        Editor_Undo_Abort();
        InspectorTraceCommitExplicit(InspectorFieldId::FadeSide, L"fade", profileIdx,
                                     true, false, true);
        return;
    }
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, zoneId);
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommitExplicit(InspectorFieldId::FadeSide, L"fade", profileIdx,
                                 true, true, false);
}

// The brand's / clock's background entry (effects.regions.<key>.background), which the
// Background card's Edge fade row edits; it exists while the row shows.
static RegionBackground* InspectorWidgetBgMut(DisplayProfile& p, const std::wstring& key)
{
    if (!InspectorIsWidgetKey(key) || InspectorFindZoneConfigMut(p, key) || !p.effects)
        return nullptr;
    auto it = p.effects->regionBackgrounds.find(key);
    return it == p.effects->regionBackgrounds.end() ? nullptr : &it->second;
}

// Sets a widget background's edge fade; one undo step. A width above 0 set while the fade is
// off turns it on toward the content (the inner edge, which follows Side); turning it on with
// no width gives it the default width.
static void InspectorSetBgFade(HWND hwnd, InspectorFieldId field, int profileIdx,
                               const std::wstring& zoneId, bool setEdge, BgFadeEdge edge,
                               bool setWidth, float width)
{
    if (profileIdx < 0 || profileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& p = g_cfg.profiles[(size_t)profileIdx];
    RegionBackground* rb = InspectorWidgetBgMut(p, zoneId);
    if (!rb) {
        InspectorTraceCommitExplicit(field, L"bg-fade", profileIdx, false, false, false);
        return;
    }
    BgFadeEdge newEdge  = setEdge ? edge : rb->fadeEdge;
    float      newWidth = setWidth ? width : rb->fadeWidth;
    if (setWidth && newWidth > 0.0f && newEdge == BgFadeEdge::Off)
        newEdge = InspectorWidgetFacesRight(p, zoneId) ? BgFadeEdge::Right : BgFadeEdge::Left;
    if (setEdge && newEdge != BgFadeEdge::Off && newWidth <= 0.0f)
        newWidth = kDefaultBgFadeWidth;
    if (newEdge == rb->fadeEdge && newWidth == rb->fadeWidth) {
        InspectorTraceCommitExplicit(field, L"bg-fade", profileIdx, true, false, true);
        return;
    }
    Editor_Undo_Begin(profileIdx);
    rb->fadeEdge       = newEdge;
    rb->fadeWidth      = newWidth;
    rb->explicitConfig = true;
    InspectorWidgetEditEnd(hwnd, profileIdx, zoneId, /*mutated*/true, /*fonts*/false);
    InspectorTraceCommitExplicit(field, L"bg-fade", profileIdx, true, true, false);
}

// A click on an Edge fade choice (cmd kBgFadeCmd*) or a quick width (cmd = the pixels).
static void InspectorCommitBgFade(HWND hwnd, InspectorFieldId field, int profileIdx,
                                  const std::wstring& zoneId, int cmd)
{
    if (field == InspectorFieldId::BgFadeWidthQuick) {
        if (cmd < 0) return;
        InspectorSetBgFade(hwnd, field, profileIdx, zoneId, false, BgFadeEdge::Off, true,
                           (float)cmd);
        return;
    }
    BgFadeEdge edge;
    switch (cmd) {
        case kBgFadeCmdOff:   edge = BgFadeEdge::Off;   break;
        case kBgFadeCmdLeft:  edge = BgFadeEdge::Left;  break;
        case kBgFadeCmdRight: edge = BgFadeEdge::Right; break;
        case kBgFadeCmdBoth:  edge = BgFadeEdge::Both;  break;
        default:              return;
    }
    InspectorSetBgFade(hwnd, field, profileIdx, zoneId, true, edge, false, 0.0f);
}

// The typed Width under Edge fade: whole pixels, at most kBgFadeWidthMaxPx.
static bool InspectorCommitBgFadeWidthTyped(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float v = 0.0f;
    if (!InspectorTakeTypedEffectNumber(hwnd, &v)) return false;
    InspectorSetBgFade(hwnd, InspectorFieldId::BgFadeWidth, s_edit.profileIdx, s_edit.zoneId,
                       false, BgFadeEdge::Off, true, v);
    return true;
}

// Gradient editor typed-edit commit (Part 1). Targets the effects region's gradient
// (resolved via s_edit.gradRegion + s_edit.gradStopIdx) rather than the debugRect.
// GradAngle normalizes to [0,360); GradStopPos sets position and re-sorts the ramp;
// GradStopOpacity sets the stop alpha. Same effects-override + undo path as the click
// controls; drafty until Ctrl+S.
static bool InspectorFieldIsGradientTyped(InspectorFieldId f)
{
    return f == InspectorFieldId::GradStopPos || f == InspectorFieldId::GradStopOpacity ||
           f == InspectorFieldId::GradAngle;
}
static bool InspectorCommitGradientField(HWND hwnd, DisplayProfile& pp)
{
    ZoneConfig* zc = InspectorEffectTargetMut(pp, s_edit.zoneId);
    if (!zc) return false;
    const std::wstring key = InspectorEffectKeyFor(pp, *zc,
                                                   InspectorEffectMapOf(s_edit.gradRegion));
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

void Editor_Inspector_EditBrandText(HWND hwnd)
{
    const DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return;
    Editor_Inspector_RevealSection(L"chrome.text");
    if (s_edit.field != InspectorFieldId::None) Editor_Inspector_FlushOnFocusChange(hwnd);
    const std::wstring shown = p->brandChrome.text.empty() ? std::wstring(kDefaultBrandText)
                                                           : p->brandChrome.text;
    InspectorEnterFieldEdit(InspectorFieldId::BrandText, shown.c_str(), g_activeProfileIdx,
                            kChromeKeyBrand);
    s_edit.anchor = 0;                              // the whole text selected:
    s_edit.caret  = (int)s_edit.buffer.size();      // typing replaces it
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_Inspector_EditZoneName(HWND hwnd, const std::wstring& zoneId)
{
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return;
    const ZoneConfig* zc = InspectorFindZoneConfigMut(*p, zoneId);
    if (!zc) return;
    Editor_Inspector_RevealSection(InspectorSectionKeys::kIdentity);
    if (s_edit.field != InspectorFieldId::None) Editor_Inspector_FlushOnFocusChange(hwnd);
    InspectorEnterFieldEdit(InspectorFieldId::RoleId, zc->role.c_str(), g_activeProfileIdx,
                            zoneId);
    s_edit.anchor = 0;                              // the whole name selected:
    s_edit.caret  = (int)s_edit.buffer.size();      // typing replaces it
    if (Editor_InspectorTraceEnabled()) {
        wchar_t tb[160];
        _snwprintf_s(tb, _TRUNCATE, L"[inspector] name-ready zone=\"%ls\" name=\"%ls\" anchor=%d caret=%d\n",
                     zoneId.c_str(), s_edit.buffer.c_str(), s_edit.anchor, s_edit.caret);
        Editor_InspectorTrace(tb);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Typed brand text (brand_chrome.text). One undo step; nothing stored when it doesn't
// change. Empty, or the default text itself, stores nothing (the key stays absent). The
// layout file writes strings as they are, so quotes, backslashes and control characters
// are left out. Spaces at either end are trimmed.
static bool InspectorCommitBrandText(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || s_edit.profileIdx != g_activeProfileIdx) {
        InspectorTraceCommit(s_edit.field, L"brand-text", false, false, false);
        return false;
    }
    std::wstring t;
    for (wchar_t c : s_edit.buffer)
        if (c != L'"' && c != L'\\' && c >= L' ') t.push_back(c);
    const size_t a = t.find_first_not_of(L' ');
    t = (a == std::wstring::npos) ? std::wstring() : t.substr(a, t.find_last_not_of(L' ') - a + 1);
    if (t == kDefaultBrandText) t.clear();
    s_edit.buffer = t.empty() ? std::wstring(kDefaultBrandText) : t;   // show what was kept
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;
    if (p->brandChrome.text == t) {
        InspectorTraceCommit(s_edit.field, L"brand-text", true, false, true);
        return true;
    }
    const int profileIdx = s_edit.profileIdx;
    Editor_Undo_Begin(profileIdx);
    p->brandChrome.text = t;
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(profileIdx, std::wstring{});
    g_editorChromeSel = EditorChromeSel::Brand;   // the rebuild leaves zone selection empty
    InvalidateRect(hwnd, nullptr, FALSE);
    InspectorTraceCommit(s_edit.field, L"brand-text", true, true, false);
    return true;
}

// Typed Gap or Padding on the selected container or the strip: whole pixels, 0 up to
// kContainerSpacingMaxPx. The field stays focused, as other typed numbers do.
static bool InspectorCommitContainerSpacing(HWND hwnd)
{
    if (!s_edit.bufferDirty) {
        s_edit.primedForReplace = true;
        InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
        return true;
    }
    float typed = 0.0f;
    if (!InspectorParseNumber(s_edit.buffer, typed) || typed < 0.0f) {
        InspectorTraceCommit(s_edit.field, L"parse-failed", false, false, false);
        InspectorTriggerFieldFlash(s_edit.field, s_edit.profileIdx, s_edit.zoneId, hwnd);
        return false;
    }
    const int v = (int)std::round(std::clamp(typed, 0.0f, InspectorFieldMax(s_edit.field)));
    s_edit.buffer = InspectorNumberText((float)v);   // show the value that was kept
    s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
    s_edit.primedForReplace = true;
    s_edit.bufferDirty      = false;
    const auto version = Editor_Undo_Version();
    if (s_edit.field == InspectorFieldId::ContainerGap)
        Editor_SetContainerGap(hwnd, g_editorSelectIdx, v, /*typed=*/true);
    else
        Editor_SetContainerPadding(hwnd, g_editorSelectIdx, v, /*typed=*/true);
    const bool mutated = Editor_Undo_Version() != version;
    InspectorTraceCommit(s_edit.field, L"container", true, mutated, !mutated);
    return true;
}

static bool InspectorCommitFocusedField(HWND hwnd)
{
    if (s_edit.field == InspectorFieldId::None) return false;

    if (s_edit.profileIdx < 0 ||
        s_edit.profileIdx >= (int)g_cfg.profiles.size()) return false;
    // Brand / clock aren't layout rects, so they skip the rect resolution below.
    if (s_edit.field == InspectorFieldId::ChromeWidth) return InspectorCommitChromeWidth(hwnd);
    if (s_edit.field == InspectorFieldId::ChromeHeight) return InspectorCommitChromeHeight(hwnd);
    if (s_edit.field == InspectorFieldId::FillWeight)  return InspectorCommitFillWeight(hwnd);
    if (s_edit.field == InspectorFieldId::BrandText)   return InspectorCommitBrandText(hwnd);
    if (InspectorIsWidgetKey(s_edit.zoneId) &&
        !InspectorFindZoneConfigMut(g_cfg.profiles[(size_t)s_edit.profileIdx], s_edit.zoneId)) {
        if (s_edit.field == InspectorFieldId::WidgetGap ||
            s_edit.field == InspectorFieldId::ClockTextSize)
            return InspectorCommitWidgetNumber(hwnd);
        if (s_edit.field == InspectorFieldId::ShadowWidth ||
            s_edit.field == InspectorFieldId::ShadowAlpha)
            return InspectorCommitWidgetShadowNum(hwnd);
        if (s_edit.field == InspectorFieldId::OverlayOpacity)
            return InspectorCommitWidgetOverlayOpacity(hwnd);
        if (s_edit.field == InspectorFieldId::BgFadeWidth)
            return InspectorCommitBgFadeWidthTyped(hwnd);
    }
    // The Fade card's width: the same commit on a zone, the brand and the clock.
    if (s_edit.field == InspectorFieldId::FadeCardWidth) return InspectorCommitFadeWidth(hwnd);
    if (s_edit.field == InspectorFieldId::ContainerGap ||
        s_edit.field == InspectorFieldId::ContainerPadding) return InspectorCommitContainerSpacing(hwnd);
    DisplayProfile& pp = g_cfg.profiles[(size_t)s_edit.profileIdx];
    // The brand's and clock's Background / Overlay cards: their gradient fields have no
    // layout rect either.
    if (InspectorIsWidgetKey(s_edit.zoneId) && !InspectorFindZoneConfigMut(pp, s_edit.zoneId) &&
        InspectorFieldIsGradientTyped(s_edit.field)) {
        if (!s_edit.bufferDirty) {
            s_edit.primedForReplace = true;
            InspectorTraceCommit(s_edit.field, L"no-edit", true, false, true);
            return true;
        }
        return InspectorCommitGradientField(hwnd, pp);
    }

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

    // Gradient editor typed-edit commit (Part 1): InspectorCommitGradientField.
    if (InspectorFieldIsGradientTyped(s_edit.field)) return InspectorCommitGradientField(hwnd, pp);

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
            //   • g_contentZones (content.gzl id-override binding) — cross-file, ledgered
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
                    rekey(pp.effects->regionFades,       L"regionFades");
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
        const std::wstring key = InspectorEffectKeyFor(pp, *zc, InspectorEffectMapOf(s_edit.field));
        if (key.empty()) {
            InspectorTraceCommit(s_edit.field, L"effects-num",
                                 /*committed*/false, /*mutated*/false,
                                 /*noop*/false);
            return false;
        }

        const bool isShadowField =
            (s_edit.field == InspectorFieldId::ShadowWidth ||
             s_edit.field == InspectorFieldId::ShadowAlpha);
        // Typed like the sliders: whole pixels, whole percent (Strength's and Opacity's
        // percent become the file's 0..1).
        if (s_edit.field == InspectorFieldId::ShadowWidth) newVal = std::round(newVal);
        if (s_edit.field == InspectorFieldId::ShadowAlpha ||
            s_edit.field == InspectorFieldId::OverlayOpacity)
            newVal = std::round(newVal) / 100.0f;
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
        // Whole pixels, never less than the strip's items need (and the 24 px minimum); the
        // card says so when the typed value was not kept (format 2 step 5).
        if (s_edit.field == InspectorFieldId::SizeW || s_edit.field == InspectorFieldId::SizeH) {
            const bool axisW = s_edit.field == InspectorFieldId::SizeW;
            SizeClampWhy why = SizeClampWhy::None;
            newVal = InspectorClampTypedSize(newVal, Editor_Size_StripMin(pp, axisW), /*hi=*/0.0f,
                                             SizeClampWhy::Inside, SizeClampWhy::Largest, why);
            s_edit.buffer = InspectorNumberText(newVal);
            s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
            if (why != SizeClampWhy::None)
                InspectorSetSizeNote(axisW, newVal,
                                     InspectorSizeNoteText(why, newVal, axisW, L"strip", L"on the strip"));
        }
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

    // Typing never changes a zone's kind: a Fill axis shows no number, and a typed value
    // that reaches one anyway (focus held across a kind change) is dropped.
    if ((s_edit.field == InspectorFieldId::SizeW || s_edit.field == InspectorFieldId::SizeH) &&
        (pt == LayoutType::Row || pt == LayoutType::Column || pt == LayoutType::Grid) &&
        InspectorAxisIsFill(*lc, pt, s_edit.field == InspectorFieldId::SizeW)) {
        Editor_Undo_Abort();
        InspectorTraceCommit(s_edit.field, L"layout-child",
                             /*committed*/false, /*mutated*/false, /*noop*/false);
        return false;
    }

    // A typed width or height never overflows the space the parent leaves this zone: the
    // same limit a drag stops at (Editor_ChildSizeLimit), in whole pixels. Before, any
    // value was stored and the layout squeezed it to fit, so the file and the screen
    // disagreed with only a warning to show it.
    // Whole pixels, at least the 24 px minimum (a container: at least what its items need),
    // and the card says so when the typed value was not kept (format 2 step 5).
    if (s_edit.field == InspectorFieldId::SizeW || s_edit.field == InspectorFieldId::SizeH) {
        const bool axisW = s_edit.field == InspectorFieldId::SizeW;
        const float lim = Editor_ChildSizeLimit(pp, rectIdx, axisW);
        const bool  mainAxis = (pt == LayoutType::Row && axisW) || (pt == LayoutType::Column && !axisW);
        float lo = kEditorMinZonePx;
        if (lc->nested) lo = std::max(lo, Editor_Size_ContainerMin(pp, *lc->nested, axisW));
        SizeClampWhy why = SizeClampWhy::None;
        newVal = InspectorClampTypedSize(newVal, lo, lim, SizeClampWhy::Inside,
                                         (pt == LayoutType::Grid || !mainAxis) ? SizeClampWhy::Across
                                                                              : SizeClampWhy::Rest,
                                         why);
        s_edit.buffer = InspectorNumberText(newVal);
        s_edit.caret = s_edit.anchor = (int)s_edit.buffer.size();
        if (why != SizeClampWhy::None) {
            const bool inStrip = sd.parentIdx == 0;
            InspectorSetSizeNote(axisW, newVal,
                                 InspectorSizeNoteText(why, newVal, axisW,
                                                       pt == LayoutType::Grid ? L"grid cell"
                                                       : inStrip ? L"strip" : L"container",
                                                       L"inside"));
        }
    }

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
        const bool knownParent = pt == LayoutType::Row || pt == LayoutType::Column ||
                                 pt == LayoutType::Grid;
        if (knownParent && s_edit.field == InspectorFieldId::SizeW) {
            noOp = lc->w == AxisSize::Fixed(newVal);
        } else if (knownParent && s_edit.field == InspectorFieldId::SizeH) {
            noOp = lc->h == AxisSize::Fixed(newVal);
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
        // A typed width or height is Fixed, along the parent or across it.
        case InspectorFieldId::SizeW:
            if (pt == LayoutType::Row || pt == LayoutType::Column || pt == LayoutType::Grid) {
                lc->w   = AxisSize::Fixed(newVal);
                mutated = true;
            }
            break;
        case InspectorFieldId::SizeH:
            if (pt == LayoutType::Row || pt == LayoutType::Column || pt == LayoutType::Grid) {
                lc->h   = AxisSize::Fixed(newVal);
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
// rendering. The consumer sites (menus, Typography preset combo via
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

// ============================================================================
// Panel layout (phase 2c). The whole panel is one Clay tree (InspectorLayoutBlocks, below);
// RenderInspectorPanel paints at the rects it gives and publishes the same rects as hit
// targets. A caption row is the height DirectWrite gives the wrapped caption at the column
// width (Clay wraps word by word without DirectWrite's emergency break, so a caption is
// measured whole and handed to Clay as a fixed height).
// ============================================================================
static constexpr float kInspectorIndicatorW = 14.0f;  // header ● / ○ glyph slot
static constexpr int   kInsMaxSectionRows   = 16;

struct InsHeaderRects { D2D1_RECT_F row, title, indicator, chevron; };
struct InsRowRects    { D2D1_RECT_F row, label, value; };

// ============================================================================
// A card: a section drawn as its own glass surface inside the panel (the redesign's "card",
// GLAZELINE_REDESIGN.md section 5). One Clay column, the same shape as a section, inside a
// padded box:
//
//   open card     padding s12 all round; header row, then the body rows gapTight (s8)
//                 apart. Header row: title (with the summary slot), then a switch slot
//                 (EditorSize::switchWidth x switchHeight, and the header is that tall) or
//                 a chevron slot (kInspectorChevronW), s4 apart.
//   closed card   one header row, padding s12 left / right and s8 top / bottom, drawn as a
//                 pill (32 tall: s16 header + 2 x s8).
//
// Body rows: Field (label track + value track), Full (one control across the card), Caption
// (a label line above a Full row, or a line of text) and Split (a label that takes the rest
// of the line, then a value of fixed width at the right: the line above a slider, the one
// exception to the label-track grid the owner allowed). Each row's height is given:
// kInspectorFieldH for a field, kInsSegmentRowH for a segmented control, kInspectorHeaderH
// for a label line, EditorSize::sliderKnob for a slider.
static constexpr float kInsSegmentInset = EditorSpacing::s4;   // well edge to its pills
static constexpr float kInsSegmentRowH  = EditorSize::segmentHeight + 2.0f * kInsSegmentInset;
enum class InsCardRow : uint8_t { Field, Full, Caption, Split };
struct InsCardRowSpec {
    InsCardRow kind;
    float      h;
    float      valueW = 0.0f;   // Split rows: the value's width
};
struct InsCardLayout {
    D2D1_RECT_F    card;      // the glass surface
    D2D1_RECT_F    hit;       // header click target: the closed pill, or the open header band
    InsHeaderRects header;    // indicator unused; chevron (or the switch, when the card has
                              // a switch and no chevron) in .chevron
    D2D1_RECT_F    sw;        // the header switch, when the card has one
    InsRowRects    rows[kInsMaxSectionRows];
    float          bottom;    // card bottom
};

// One part of the panel (2c step 9). A card has a header (title, then a switch and / or a
// chevron) and, when open, its rows; a plain block is rows only, with no frame, padding or
// header (the panel title). Sections add blocks with a painter; InspectorLayoutBlocks lays
// all of them out in one pass, then each painter draws at its block's rects.
struct InsBlock {
    bool           plain            = false;
    bool           open             = true;
    bool           hasSwitch        = false;
    bool           switchAndChevron = false;
    InsCardRowSpec rows[kInsMaxSectionRows] = {};
    int            rowCount         = 0;
    std::function<void(const InsCardLayout&)> paint;
};

// The panel's one Clay tree: a viewport (the panel's inner area; it clips and scrolls its
// content by childOffset) holding a column of blocks gapStandard apart, with gapStandard
// below the last so the panel scrolled to its end keeps a margin. Every rect is copied
// out before anything paints, because painters run Clay passes of their own (the gradient
// editor's rows) that reuse Clay's tables. Returns the content height.
static float InspectorLayoutBlocks(const D2D1_RECT_F& view, float scrollY, float labelW,
                                   const std::vector<InsBlock>& blocks,
                                   std::vector<InsCardLayout>& out)
{
    const uint16_t pad     = (uint16_t)EditorSpacing::s12;
    const uint16_t gap     = (uint16_t)EditorSemantic::gapTight;
    const uint16_t slotGap = (uint16_t)EditorSpacing::s4;
    const uint32_t K       = (uint32_t)kInsMaxSectionRows;
    auto rowsShown = [](const InsBlock& B) {
        return (B.plain || B.open) ? std::clamp(B.rowCount, 0, kInsMaxSectionRows) : 0;
    };

    // The pass depends only on these inputs: the view, the scroll offset, the label track
    // and each block's shape (frame, header kind, the rows shown). The same inputs as last
    // time give the same rects, so they are kept and the pass is skipped.
    struct BlockKey {
        bool plain, open, hasSwitch, switchAndChevron;
        int  rowCount;
        InsCardRowSpec rows[kInsMaxSectionRows];
    };
    static std::vector<BlockKey> s_keyBlocks;   // reused storage
    static D2D1_RECT_F s_keyView{};
    static float s_keyScroll = 0.0f, s_keyLabelW = 0.0f, s_keyContentH = 0.0f;
    static bool  s_keyValid = false;
    static const std::vector<InsCardLayout>* s_keyOut = nullptr;   // the rects kept
    auto sameRows = [&](const BlockKey& k, const InsBlock& B) {
        const int n = rowsShown(B);
        if (k.plain != B.plain || k.open != B.open || k.hasSwitch != B.hasSwitch ||
            k.switchAndChevron != B.switchAndChevron || k.rowCount != n) return false;
        for (int i = 0; i < n; ++i)
            if (k.rows[i].kind != B.rows[i].kind || k.rows[i].h != B.rows[i].h ||
                k.rows[i].valueW != B.rows[i].valueW) return false;
        return true;
    };
    bool same = s_keyValid && &out == s_keyOut && out.size() == blocks.size() &&
                s_keyBlocks.size() == blocks.size() && s_keyScroll == scrollY &&
                s_keyLabelW == labelW && s_keyView.left == view.left &&
                s_keyView.top == view.top && s_keyView.right == view.right &&
                s_keyView.bottom == view.bottom;
    for (size_t b = 0; same && b < blocks.size(); ++b) same = sameRows(s_keyBlocks[b], blocks[b]);
    if (same) return s_keyContentH;

    Editor_Clay_Begin(view);
    CLAY({ .id = CLAY_ID("insView"),
           .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() } },
           .clip = { .vertical = true, .childOffset = { 0.0f, -scrollY } } }) {
        CLAY({ .id = CLAY_ID("insContent"),
               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() },
                           .padding = { .bottom = (uint16_t)EditorSemantic::gapStandard },
                           .childGap = (uint16_t)EditorSemantic::gapStandard,
                           .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
            for (uint32_t b = 0; b < (uint32_t)blocks.size(); ++b) {
                const InsBlock& B = blocks[b];
                const int      n    = rowsShown(B);
                const uint16_t padX = B.plain ? 0 : pad;
                const uint16_t padY = B.plain ? 0 : (B.open ? pad : (uint16_t)EditorSpacing::s8);
                CLAY({ .id = CLAY_IDI("insCard", b),
                       .layout = { .sizing = { .width = CLAY_SIZING_GROW(),
                                               .height = CLAY_SIZING_FIT() },
                                   .padding = { .left = padX, .right = padX,
                                                .top = padY, .bottom = padY },
                                   .childGap = B.plain ? (uint16_t)0 : gap,
                                   .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
                    if (!B.plain) {
                        const float headH = B.hasSwitch ? EditorSize::switchHeight
                                                        : kInspectorHeaderH;
                        CLAY({ .id = CLAY_IDI("insCardHead", b),
                               .layout = { .sizing = { .width = CLAY_SIZING_GROW(),
                                                       .height = CLAY_SIZING_FIXED(headH) },
                                           .childGap = slotGap } }) {
                            CLAY({ .id = CLAY_IDI("insCardTitle", b),
                                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(),
                                                           .height = CLAY_SIZING_GROW() } } }) {}
                            if (B.switchAndChevron) {
                                CLAY({ .id = CLAY_IDI("insCardSwitch", b),
                                       .layout = { .sizing = {
                                           .width = CLAY_SIZING_FIXED(EditorSize::switchWidth),
                                           .height = CLAY_SIZING_GROW() } } }) {}
                            }
                            const float slotW = B.hasSwitch && !B.switchAndChevron
                                                    ? EditorSize::switchWidth
                                                    : kInspectorChevronW;
                            CLAY({ .id = CLAY_IDI("insCardSlot", b),
                                   .layout = { .sizing = { .width = CLAY_SIZING_FIXED(slotW),
                                                           .height = CLAY_SIZING_GROW() } } }) {}
                        }
                    }
                    for (int i = 0; i < n; ++i) {
                        const InsCardRow k   = B.rows[i].kind;
                        const uint32_t   idx = b * K + (uint32_t)i;
                        CLAY({ .id = CLAY_IDI("insCardRow", idx),
                               .layout = { .sizing = { .width = CLAY_SIZING_GROW(),
                                                       .height = CLAY_SIZING_FIXED(B.rows[i].h) } } }) {
                            if (k == InsCardRow::Field) {
                                CLAY({ .id = CLAY_IDI("insCardLabel", idx),
                                       .layout = { .sizing = { .width = CLAY_SIZING_FIXED(labelW),
                                                               .height = CLAY_SIZING_GROW() } } }) {}
                                CLAY({ .id = CLAY_IDI("insCardValue", idx),
                                       .layout = { .sizing = { .width = CLAY_SIZING_GROW(),
                                                               .height = CLAY_SIZING_GROW() } } }) {}
                            } else if (k == InsCardRow::Split) {
                                CLAY({ .id = CLAY_IDI("insCardLabel", idx),
                                       .layout = { .sizing = { .width = CLAY_SIZING_GROW(),
                                                               .height = CLAY_SIZING_GROW() } } }) {}
                                CLAY({ .id = CLAY_IDI("insCardValue", idx),
                                       .layout = { .sizing = {
                                           .width = CLAY_SIZING_FIXED(B.rows[i].valueW),
                                           .height = CLAY_SIZING_GROW() } } }) {}
                            }
                        }
                    }
                }
            }
        }
    }
    Editor_Clay_End();

    out.assign(blocks.size(), InsCardLayout{});
    for (uint32_t b = 0; b < (uint32_t)blocks.size(); ++b) {
        const InsBlock& B = blocks[b];
        InsCardLayout&  L = out[b];
        L.card = Editor_Clay_RectByIdIndex("insCard", b);
        if (!B.plain) {
            L.header.row     = Editor_Clay_RectByIdIndex("insCardHead", b);
            L.header.title   = Editor_Clay_RectByIdIndex("insCardTitle", b);
            L.header.chevron = Editor_Clay_RectByIdIndex("insCardSlot", b);
            L.sw = B.switchAndChevron ? Editor_Clay_RectByIdIndex("insCardSwitch", b)
                 : B.hasSwitch        ? L.header.chevron : D2D1_RECT_F{};
            // Click target: the whole closed pill, or the open card's band from its top edge
            // to the header's bottom (so the padding above the title is clickable too). A
            // switch inside the header band wins over the header: field hits are tested first.
            L.hit = B.open ? D2D1_RECT_F{L.card.left, L.card.top, L.card.right,
                                         L.header.row.bottom}
                           : L.card;
        }
        const int n = rowsShown(B);
        for (int i = 0; i < n; ++i) {
            const uint32_t idx = b * K + (uint32_t)i;
            L.rows[i].row = Editor_Clay_RectByIdIndex("insCardRow", idx);
            if (B.rows[i].kind == InsCardRow::Field || B.rows[i].kind == InsCardRow::Split) {
                L.rows[i].label = Editor_Clay_RectByIdIndex("insCardLabel", idx);
                L.rows[i].value = Editor_Clay_RectByIdIndex("insCardValue", idx);
            } else {
                L.rows[i].label = L.rows[i].value = L.rows[i].row;
            }
        }
        L.bottom = L.card.bottom;
    }
    const D2D1_RECT_F c = Editor_Clay_RectById("insContent");

    s_keyBlocks.resize(blocks.size());
    for (size_t b = 0; b < blocks.size(); ++b) {
        const InsBlock& B = blocks[b];
        BlockKey& k = s_keyBlocks[b];
        k.plain = B.plain; k.open = B.open; k.hasSwitch = B.hasSwitch;
        k.switchAndChevron = B.switchAndChevron;
        k.rowCount = rowsShown(B);
        for (int i = 0; i < k.rowCount; ++i) k.rows[i] = B.rows[i];
    }
    s_keyView = view; s_keyScroll = scrollY; s_keyLabelW = labelW;
    s_keyContentH = c.bottom - c.top;
    s_keyOut = &out;
    s_keyValid = true;
    return s_keyContentH;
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

    // Base panel: the redesign's floating glass panel. Painted BEFORE the scroll clip so the
    // panel chrome is unaffected by scroll state.
    Editor_DrawGlass(outer, EditorRadius::panel, th.surfaceChrome, fade);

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

    // Content clip: the viewport the panel's Clay tree scrolls inside. Every painter draws
    // inside it; the scrollbar draws after it is popped.
    const D2D1_RECT_F contentClip = {outer.left,  innerTop,
                                      outer.right, innerBottom};
    g_rt->PushAxisAlignedClip(contentClip,
                              D2D1_ANTIALIAS_MODE_ALIASED);


    // Painters. Lambdas because they reference local theme / fade / format state; no
    // surface beyond this function. Each paints at rects it is given.
    // Read-only label + value.
    auto drawKeyValAt = [&](const D2D1_RECT_F& labelRect, const D2D1_RECT_F& valRect,
                            const wchar_t* key, const wchar_t* val) {
        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(key, (UINT32)wcslen(key), g_fmtInspectorLabel, labelRect, g_dynBrush);
        g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
        g_rt->DrawTextW(val, (UINT32)wcslen(val), g_fmtInspectorValue, valRect, g_dynBrush);
    };
    // Section-header painter (cards call it through drawCardHeader). Returns true iff the
    // section's body should render this frame (false ⇒ collapsed).
    //
    // showIndicator: render a small right-edge ● / ○ dot reflecting an enabled / disabled
    // state. Always paints regardless of collapse state.
    auto drawSectionHeaderAt = [&](const InsHeaderRects& hr,
                                   const wchar_t* key,
                                   const wchar_t* displayName,
                                   bool collapsible,
                                   bool defaultCollapsed,
                                   bool showIndicator = false,
                                   bool indicatorOn   = false,
                                   const wchar_t* summary = nullptr) -> bool {
        const bool collapsed = collapsible &&
                               InspectorIsCollapsed(key, defaultCollapsed);
        // Title and chevron are kInspectorHeaderH tall, centered in the title rect (a card
        // header is as tall as its switch). hr.row is the click target, which for a card
        // can be larger than the header itself.
        const float headerTop =
            hr.title.top + ((hr.title.bottom - hr.title.top) - kInspectorHeaderH) * 0.5f;

        // Chevron at the far right; when an indicator dot is also shown (Effects sections
        // only — Background / Overlay / Shadow), the dot sits left of the chevron. The
        // column's right edge is already gutter-aware (kInspectorScrollGutterTotal), so
        // neither glyph paints under the scrollbar track.
        //
        // Hit target: the whole header row publishes one rect to s_headerHits (further
        // down), so clicking ANYWHERE on the row toggles. The chevron is a visual
        // affordance, not the hit target.
        const float chevronLeft = hr.chevron.left;
        const float dotLeft     = hr.indicator.left;
        const float dotRight    = hr.indicator.right;
        const float textRight   = hr.title.right;
        const float headerLeft  = hr.title.left;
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
                g_rt->DrawTextLayout({headerLeft, headerTop}, hl, g_dynBrush);
                hl->Release();
            }
        }

        // Summary of a closed card ("Scroll · 120 px/s"), right-aligned in the title rect.
        if (summary && *summary && collapsed && g_dw && g_fmtInspectorLabel) {
            IDWriteTextLayout* sl = nullptr;
            if (SUCCEEDED(g_dw->CreateTextLayout(summary, (UINT32)wcslen(summary),
                                                 g_fmtInspectorLabel,
                                                 textRight - headerLeft, kInspectorHeaderH,
                                                 &sl)) && sl)
            {
                sl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                sl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                if (g_typoTnum) sl->SetTypography(g_typoTnum,
                                                  DWRITE_TEXT_RANGE{0, (UINT32)wcslen(summary)});
                g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
                g_rt->DrawTextLayout({headerLeft, headerTop}, sl, g_dynBrush);
                sl->Release();
            }
        }

        if (showIndicator) {
            const wchar_t* dot = indicatorOn ? L"●" : L"○";
            const D2D1_COLOR_F& dotCol = indicatorOn
                                          ? th.inspectorAccent
                                          : th.inspectorKey;
            g_dynBrush->SetColor(alphaScale(dotCol, fade));
            g_rt->DrawTextW(dot, 1, g_fmtInspectorValue,
                            D2D1_RECT_F{dotLeft, headerTop,
                                        dotRight, headerTop + kInspectorHeaderH},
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
                    g_rt->DrawTextLayout({chevronLeft, headerTop}, cl, g_dynBrush);
                    cl->Release();
                }
            }
        }

        if (collapsible) {
            // Generous click target: the whole header row (chevron + label), not just the
            // chevron glyph.
            const D2D1_RECT_F headerRect = hr.row;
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
                Editor_InspectorTraceFrameLine(tb);
            }
        }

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
        Editor_KeepAnimating();   // the caret breathes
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
    // vocabulary as drawEditableNumFieldAt (inset background + accent border
    // + buffer text + caret when focused), but the buffer is free-text —
    // no numeric parse at edit time. Commit-time validation lives in
    // InspectorCommitFocusedField. `displayValue` is what renders when
    // the field is NOT focused; placeholder displays at reduced alpha for
    // empty-but-defaulted values (e.g., id="" → "(inherits role)").
    //
    // currentZoneId is captured into the published hit's identity so
    // click-to-focus pins the right zone even when selection changes
    // between publish and click (defensive — selection clears on flush).
    auto drawEditableTextFieldAt = [&](const D2D1_RECT_F& labelRect,
                                       const D2D1_RECT_F& valRect,
                                       const wchar_t* keyLabel,
                                       InspectorFieldId fieldId,
                                       const std::wstring& displayValue,
                                       const wchar_t* emptyPlaceholder,
                                       const std::wstring& currentZoneId) {
        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel, labelRect, g_dynBrush);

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
    };

    // The label track of every field row.
    const float labelTrackW = cxW * kInspectorLabelColRatio;
    // 5a-4 (hoisted in 5b-4): editable Number widget. Renders the value as plain text when
    // not focused, or as an inset box with caret-at-end when focused. Disabled fields
    // render at reduced alpha; click rect is NOT published for disabled fields (clicking
    // does nothing — the adjacent rationale tells the user why).
    //
    // `currentZoneId` is the identity captured into the published hit; used by the click
    // handler's identity-pinning during focus. Geometry call sites pass `sd.zoneId`;
    // Render/Typography call sites pass the same.
    // Optional `valueSuffix` (e.g. L" px") is shown after the value when the field is not
    // being edited; the edit buffer and the published seed stay the bare number.
    auto drawEditableNumFieldAt = [&](const D2D1_RECT_F& labelRect,
                                      const D2D1_RECT_F& valRect,
                                      const wchar_t* keyLabel,
                                      InspectorFieldId fieldId,
                                      bool enabled,
                                      float currentValue,
                                      const std::wstring& currentZoneId,
                                      const wchar_t* valueSuffix = nullptr) {
        D2D1_COLOR_F keyCol = th.inspectorKey;
        if (!enabled) keyCol.a *= 0.5f;
        g_dynBrush->SetColor(alphaScale(keyCol, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel, labelRect, g_dynBrush);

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
            wchar_t shown[48];
            _snwprintf_s(shown, _TRUNCATE, L"%ls%ls", buf, valueSuffix ? valueSuffix : L"");
            const UINT32 bufLen = (UINT32)wcslen(shown);
            IDWriteTextLayout* numLayout = nullptr;
            if (g_dw && g_fmtInspectorValue && bufLen > 0 &&
                SUCCEEDED(g_dw->CreateTextLayout(
                    shown, bufLen, g_fmtInspectorValue,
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
    };
    // prefix-inside-field editable Number widget. Same focus / state / pulse / shine / tnum
    // vocabulary as drawEditableNumFieldAt, but the label glyph (X/Y/W/H) renders INSIDE the
    // lozenge as a fixed-width prefix instead of in the separate label column. The editable
    // value region starts AFTER the prefix slot.
    //
    // The caller supplies the lozenge rect (lozRect).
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
        // A field with no slot (SizeW / SizeH) gets 0 here and draws no glyph below.
        const bool  hasPrefixSlot = InspectorPrefixSlotW(fieldId) > 0.0f;
        const float kPrefixValueOffsetW = InspectorPrefixValueOffsetW(fieldId);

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
        if (iconBasename && hasPrefixSlot) {
            iconBmp = Render_LookupAssetBitmap(iconBasename);
        }
        if (!hasPrefixSlot) {
            // No slot: nothing to draw in front of the value.
        } else if (iconBmp) {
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
        // drawEditableNumFieldAt: a re-click on the focused field needs a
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
    };

    // 5b-6: render an editable nullable-number field (Typography). Tri-state visual:
    //   • unfocused + value == 0  → "(inherited)" rendered in muted key color (no inset
    //     box, no border) — communicates "falls through to role default per schema
    //     0=inherit semantic"
    //   • unfocused + value > 0   → "<n> <unit>" rendered as normal value
    //   • focused                  → input box + caret-at-end (identical to
    //     drawEditableNumFieldAt's focused state)
    // Type 0 explicitly to clear the override. Buffer commits raw value; the renderer's
    // "(inherited)" treatment kicks in automatically when value lands at 0. the optional
    // combo control: a nullable-num field with a preset-dropdown chevron at the right edge.
    // When `showPresetChevron` is true:
    //   • a chevron-down glyph renders at the right of the lozenge (same visual idiom as
    //     a menu row);
    //   • the lozenge BODY hit-rect (FocusableNullableNum, click-to-type) shrinks to
    //     exclude the chevron area;
    //   • a SECOND hit-rect publishes for the chevron region (kind Dropdown, same fieldId —
    //     the click router opens a preset popup via InspectorOpenDropdownPopup).
    // The two rects are disjoint, so the hit-test loop dispatches cleanly without an
    // ambiguity tiebreak. Callers that don't want presets omit the flag (default false) and
    // the row renders exactly as before — scroll_speed stays a pure click-to-type field;
    // font_size opts in (the TYPOGRAPHY use site).
    // `inheritedText` is what the field shows while it holds no value of its own (default
    // "(inherited)").
    auto drawEditableNullableNumFieldAt = [&](const D2D1_RECT_F& labelRect,
                                              const D2D1_RECT_F& valRect,
                                              const wchar_t* keyLabel,
                                              InspectorFieldId fieldId,
                                              float currentValue,
                                              const wchar_t* unitSuffix,
                                              const std::wstring& currentZoneId,
                                              bool showPresetChevron = false,
                                              const wchar_t* inheritedText = nullptr) {
        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(keyLabel, (UINT32)wcslen(keyLabel),
                        g_fmtInspectorLabel, labelRect, g_dynBrush);

        // Chevron geometry. kChevronSlotW carves out the right portion of
        // the value cell when the preset chevron is enabled — the lozenge
        // background still fills the full valRect (visually one widget),
        // but TEXT rendering and the click hit-rect both stop short of
        // the chevron region so the dropdown click target is unambiguous.
        constexpr float kChevronSlotW = 14.0f;
        constexpr float kChevronGlyphW = 12.0f;  // visible chevron text rect width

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
                wcscpy_s(buf, inheritedText ? inheritedText : L"(inherited)");
            } else {
                wchar_t num[32];
                InspectorFormatNumber(currentValue, num, 32);
                _snwprintf_s(buf, _TRUNCATE, L"%ls%ls", num, unitSuffix);
            }
            D2D1_COLOR_F valCol = inherited ? th.inspectorKey
                                             : th.inspectorValue;
            g_dynBrush->SetColor(alphaScale(valCol, fade));
            // Layout + g_typoTnum (mirrors drawEditableNumFieldAt's path).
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

        // chevron glyph at the right edge. Same visual language as a menu row's
        // chevron. Drawn AFTER the value text so a clipped long value never overpaints the
        // chevron. The chevron renders unconditionally (independent of focus) — the
        // dropdown affordance shouldn't disappear when the user is typing in the body.
        if (showPresetChevron) {
            DrawInspectorChevron({valRect.right - kChevronGlyphW, valRect.top,
                                  valRect.right, valRect.bottom},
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
    };
    // ── Card painters (2c step 3). Each paints at rects from InspectorLayoutBlocks. ──
    auto drawLabelAt = [&](const D2D1_RECT_F& r, const wchar_t* text) {
        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        g_rt->DrawTextW(text, (UINT32)wcslen(text), g_fmtInspectorLabel, r, g_dynBrush);
    };
    // Read-only value: plain text, no field (a value the user can't change here).
    auto drawValueAt = [&](const D2D1_RECT_F& r, const wchar_t* text) {
        g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
        g_rt->DrawTextW(text, (UINT32)wcslen(text), g_fmtInspectorValue, r, g_dynBrush);
    };
    // A menu, and it looks like one: label, then the field well with the shown value and a
    // chevron. muted = the zone has no value of its own (the shown value is the default).
    // currentValue is what the click hands the menu (it marks the checked item).
    auto drawMenuAt = [&](const D2D1_RECT_F& lr, const D2D1_RECT_F& vr, const wchar_t* label,
                          InspectorFieldId fieldId, InspectorWidgetKind kind,
                          const wchar_t* shown, bool muted, const std::wstring& currentValue,
                          const std::wstring& zoneId) {
        drawLabelAt(lr, label);
        drawFieldBackground(vr, muted ? InspectorFieldVisualState::EnabledInherited
                                      : InspectorFieldVisualState::EnabledSet,
                            /*focused*/ false);
        g_dynBrush->SetColor(alphaScale(muted ? th.inspectorKey : th.inspectorValue, fade));
        g_rt->DrawTextW(shown, (UINT32)wcslen(shown), g_fmtInspectorValue,
                        D2D1_RECT_F{vr.left + kInsFieldTextPadX, vr.top,
                                    vr.right - kInspectorChevronW, vr.bottom},
                        g_dynBrush);
        DrawInspectorChevron({vr.right - kInspectorChevronW, vr.top, vr.right, vr.bottom},
                             th, fade);
        s_fieldHits.push_back({vr, fieldId, kind, g_activeProfileIdx, zoneId, currentValue});
        InspectorTraceFieldRect(fieldId, vr, g_activeProfileIdx, zoneId);
    };
    // Text centered in a rect, for segment labels.
    auto drawCenteredAt = [&](const D2D1_RECT_F& r, const wchar_t* text,
                              const D2D1_COLOR_F& col) {
        if (!g_dw || !g_fmtInspectorValue) return;
        IDWriteTextLayout* tl = nullptr;
        if (FAILED(g_dw->CreateTextLayout(text, (UINT32)wcslen(text), g_fmtInspectorValue,
                                          r.right - r.left, r.bottom - r.top, &tl)) || !tl)
            return;
        tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        g_dynBrush->SetColor(col);
        g_rt->DrawTextLayout({r.left, r.top}, tl, g_dynBrush);
        tl->Release();
    };

    // Choices. One-of choices (kind Segment) are a segmented control: a well holding one
    // pill per choice, equal widths, inset kInsSegmentInset (s4); a click commits choice.cmd
    // through the field's dropdown commit, and the whole well is traced as the field's rect.
    // Choose-any choices (kind MultiSelectToggle, each its own on/off field) are separate
    // small toggle pills, each as wide as its word plus s12 a side, gapTight (s8) apart from
    // the left, in the tool row's toggle look. A disabled segment (Segment only) is drawn
    // dimmed, as the content panel dims a segmented control it can't use now, takes no hover
    // and publishes no hit, so a click on it does nothing.
    struct InsSegmentChoice {
        const wchar_t*      label;
        InspectorFieldId    field;
        int                 cmd;      // Segment: the dropdown commit's choice number
        bool                chosen;
        InspectorWidgetKind kind;
        bool                disabled = false;
    };
    constexpr float kInsSegmentDisabledAlpha = 0.45f;   // the content panel's kDisabledAlpha
    auto drawSegmentsAt = [&](const D2D1_RECT_F& area, const InsSegmentChoice* ch, int n,
                              const std::wstring& zoneId) {
        if (n <= 0) return;
        const bool oneOf = ch[0].kind == InspectorWidgetKind::Segment;
        const float inset = oneOf ? kInsSegmentInset : 0.0f;
        const float gap   = oneOf ? 0.0f : EditorSemantic::gapTight;
        if (oneOf) Editor_DrawSegmentWell(area, fade, th);
        const float x0 = area.left + inset;
        const float w  = (area.right - area.left - 2.0f * inset - gap * (float)(n - 1)) / (float)n;
        float pillX = x0;
        for (int i = 0; i < n; ++i) {
            float l = x0 + (w + gap) * (float)i;
            float rw = w;
            if (!oneOf) {
                // Hug the label.
                float textW = 0.0f;
                IDWriteTextLayout* tl = nullptr;
                if (g_dw && g_fmtInspectorValue &&
                    SUCCEEDED(g_dw->CreateTextLayout(ch[i].label, (UINT32)wcslen(ch[i].label),
                                                     g_fmtInspectorValue, area.right - area.left,
                                                     area.bottom - area.top, &tl)) && tl)
                {
                    DWRITE_TEXT_METRICS m{};
                    tl->GetMetrics(&m);
                    textW = m.width;
                    tl->Release();
                }
                l  = pillX;
                rw = std::min(std::ceil(textW) + 2.0f * EditorSpacing::s12, area.right - l);
                pillX = l + rw + gap;
            }
            const D2D1_RECT_F r = {l, area.top + inset, l + rw, area.bottom - inset};
            const bool hover = s_inspectorMouse.x >= r.left && s_inspectorMouse.x < r.right &&
                               s_inspectorMouse.y >= r.top  && s_inspectorMouse.y < r.bottom;
            const bool off = oneOf && ch[i].disabled;
            const float hoverT = (hover && !off) ? 1.0f : 0.0f;
            if (oneOf) {
                const float segFade = off ? fade * kInsSegmentDisabledAlpha : fade;
                Editor_DrawSegment(r, ch[i].chosen, hoverT, segFade, th);
                drawCenteredAt(r, ch[i].label,
                               Editor_SegmentLabelColor(ch[i].chosen, hoverT, segFade, th));
            } else {
                PillBackgroundSpec spec{r, 0.0f, PillVariant::Glass, false, false};
                spec.glassToggle = true;
                const PillBackgroundState st{hoverT, ch[i].chosen, false, fade};
                Editor_PillButton_DrawBackground(spec, st, th);
                drawCenteredAt(r, ch[i].label, Editor_PillButton_LabelColor(spec, st, th));
            }
            if (!off) {
                InspectorFieldHit hit{r, ch[i].field, ch[i].kind, g_activeProfileIdx, zoneId,
                                      std::wstring(ch[i].label)};
                hit.gradAux = ch[i].cmd;
                s_fieldHits.push_back(hit);
            }
            if (oneOf)
                InspectorTraceSegmentRect(ch[i].field, ch[i].label, ch[i].chosen, r, zoneId, off);
            else
                InspectorTraceFieldRect(ch[i].field, r, g_activeProfileIdx, zoneId);
        }
        if (oneOf) InspectorTraceFieldRect(ch[0].field, area, g_activeProfileIdx, zoneId);
    };

    // A slider's value on the line above it ("14 px", "95%"), right-aligned; click it to
    // type a value. While editing it is the focused field box. The hit seeds the edit with
    // the bare number (`seed`). A faint field well shows on hover, so it reads as editable.
    auto drawSliderValueAt = [&](const D2D1_RECT_F& r, InspectorFieldId fieldId,
                                 const wchar_t* text, const wchar_t* seed,
                                 const std::wstring& zoneId) {
        const bool focused = s_edit.field == fieldId &&
                             s_edit.profileIdx == g_activeProfileIdx &&
                             s_edit.zoneId == zoneId;
        if (focused) {
            drawFocusedFieldBox(r, /*hasShine*/ true);
        } else {
            const bool hover = s_inspectorMouse.x >= r.left && s_inspectorMouse.x < r.right &&
                               s_inspectorMouse.y >= r.top  && s_inspectorMouse.y < r.bottom;
            if (hover) drawFieldBackground(r, InspectorFieldVisualState::EnabledSet, false);
            if (g_dw && g_fmtInspectorValue) {
                IDWriteTextLayout* tl = nullptr;
                const UINT32 len = (UINT32)wcslen(text);
                if (SUCCEEDED(g_dw->CreateTextLayout(text, len, g_fmtInspectorValue,
                                                     r.right - r.left - kInsFieldTextPadX,
                                                     r.bottom - r.top, &tl)) && tl)
                {
                    tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    if (g_typoTnum) tl->SetTypography(g_typoTnum, DWRITE_TEXT_RANGE{0, len});
                    g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
                    g_rt->DrawTextLayout({r.left, r.top}, tl, g_dynBrush);
                    tl->Release();
                }
            }
        }
        s_fieldHits.push_back({r, fieldId, InspectorWidgetKind::FocusableNumber,
                               g_activeProfileIdx, zoneId, std::wstring(seed)});
        InspectorTraceSliderValueRect(fieldId, r, zoneId);
    };
    // The slider track, across the card on its own line. The hit is the whole row.
    auto drawSliderAt = [&](const D2D1_RECT_F& row, InspectorFieldId fieldId, float value01,
                            const std::wstring& zoneId) {
        Editor_DrawSlider(row, value01, fade, th);
        s_fieldHits.push_back({row, fieldId, InspectorWidgetKind::Slider,
                               g_activeProfileIdx, zoneId, std::wstring()});
        InspectorTraceFieldRect(fieldId, row, g_activeProfileIdx, zoneId);
    };

    // Card surface and header. A closed card is a pill; an open one has card corners. A
    // collapsible card's header toggles it (whole pill when closed, the band above the
    // body when open) and shows `summary` when closed.
    auto drawCardFrame = [&](const InsCardLayout& L, bool open) {
        Editor_DrawGlass(L.card, open ? EditorRadius::card : Editor_PillRadius(L.card),
                         th.surfaceCard, fade);
    };
    auto drawCardHeader = [&](const InsCardLayout& L, const wchar_t* key,
                              const wchar_t* title, bool collapsible,
                              bool defaultCollapsed, const wchar_t* summary) {
        InsHeaderRects hr = L.header;
        hr.row       = L.hit;
        hr.indicator = {};
        if (!s_revealKey.empty() && s_revealKey == key) {
            s_revealFound  = true;
            s_revealTop    = L.card.top + s_inspectorScrollY - innerTop;
            s_revealBottom = L.card.bottom + s_inspectorScrollY - innerTop;
        }
        drawSectionHeaderAt(hr, key, title, collapsible, defaultCollapsed,
                            /*showIndicator=*/false, /*indicatorOn=*/false, summary);
    };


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

    // Caption-tier flowing wrapped text — reference / warning copy at the caption font's
    // natural line height. A card builds the layout once, gives its height to Clay as the
    // caption row's height, draws it at the row Clay returns (drawCaptionAt), and releases
    // it in its painter. Returns nullptr on failure or empty text (no row).
    auto makeCaptionLayout = [&](const wchar_t* text) -> IDWriteTextLayout* {
        if (!g_dw || !g_fmtInspectorCaption || !text || !*text) return nullptr;
        const size_t n = wcslen(text);
        // Wrap width: a card's inner width (the column less the card's s12 padding each
        // side), so a caption never runs into the card's edge.
        const float  maxW = std::max(0.0f, cx1 - cx0 - 2.0f * EditorSpacing::s12);
        IDWriteTextLayout* layout = nullptr;
        if (FAILED(g_dw->CreateTextLayout(text, (UINT32)n,
                                           g_fmtInspectorCaption,
                                           maxW, 10000.0f, &layout))
            || !layout)
        {
            return nullptr;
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
        return layout;
    };
    auto captionHeight = [](IDWriteTextLayout* layout) -> float {
        DWRITE_TEXT_METRICS m{};
        if (layout) layout->GetMetrics(&m);
        return m.height;
    };
    auto drawCaptionAt = [&](IDWriteTextLayout* layout, const D2D1_RECT_F& rowRect,
                             const D2D1_COLOR_F& color) {
        if (!layout) return;
        g_dynBrush->SetColor(alphaScale(color, fade));
        g_rt->DrawTextLayout({rowRect.left, rowRect.top}, layout, g_dynBrush);
    };
    // Rationale captions (between fields): muted key color at 0.7 alpha.
    auto rationaleColor = [&]() -> D2D1_COLOR_F {
        D2D1_COLOR_F col = th.inspectorKey;
        col.a *= 0.7f;
        return col;
    };

    // ── The panel's blocks (2c step 9). Each part of the panel adds a block (addCard /
    //    addPlain) with its painter; InspectorLayoutBlocks then lays all of them out in one
    //    Clay tree and the painters run, in order, at their rects. Painters capture what they
    //    draw by value: the part's own locals are gone by the time they run. ──
    std::vector<InsBlock> blocks;
    blocks.reserve(24);
    auto addCard = [&](bool open, bool hasSwitch, const InsCardRowSpec* rows, int n,
                       bool switchAndChevron,
                       std::function<void(const InsCardLayout&)> paint) {
        InsBlock B;
        B.open             = open;
        B.hasSwitch        = hasSwitch;
        B.switchAndChevron = switchAndChevron;
        B.rowCount         = std::clamp(n, 0, kInsMaxSectionRows);
        for (int i = 0; i < B.rowCount; ++i) B.rows[i] = rows[i];
        B.paint = std::move(paint);
        blocks.push_back(std::move(B));
    };
    auto addPlain = [&](const InsCardRowSpec* rows, int n,
                        std::function<void(const InsCardLayout&)> paint) {
        InsBlock B;
        B.plain    = true;
        B.rowCount = std::clamp(n, 0, kInsMaxSectionRows);
        for (int i = 0; i < B.rowCount; ++i) B.rows[i] = rows[i];
        B.paint = std::move(paint);
        blocks.push_back(std::move(B));
    };

    // ── Title (2c step 7): the selection's name, with its kind beside it in label gray
    //    ("Headlines  Zone"), as the mockups' panel heading. Nothing selected: "No zone
    //    selected." with how to select under it. The TYPE badges moved to Developer view. ──
    const bool hasSel = (g_editorSelectIdx >= 0 &&
                         g_editorSelectIdx < (int)p.debugRects.size());
    // Brand or clock selected instead of a zone (the two selections are exclusive).
    const bool chromeSel = !hasSel && g_editorChromeSel != EditorChromeSel::None;
    {
        std::wstring name;
        const wchar_t* kind = L"";
        if (chromeSel) {
            name = g_editorChromeSel == EditorChromeSel::Brand ? L"Brand" : L"Clock";
        } else if (hasSel) {
            const LayoutDebugRect& t = p.debugRects[(size_t)g_editorSelectIdx];
            if (!t.isContainer) {
                name = Editor_ZonePlainName(t.zoneId);
                kind = L"Zone";
            } else {
                // Containers have no name of their own: the root is the strip, a nested one
                // a container (a grid in the test fixtures). Its kind is its direction.
                name = t.parentIdx < 0              ? std::wstring(L"Strip")
                     : t.type == LayoutType::Grid   ? std::wstring(L"Grid")
                                                    : std::wstring(L"Container");
                kind = t.type == LayoutType::Grid ? L"" : Editor_DirectionName(t.type);
            }
        } else {
            name = L"No zone selected.";
        }
        InspectorTraceTitle(name, kind);
        // A plain block: the title line (s24), then, with nothing selected, s4 and the hint.
        const bool empty = !hasSel && !chromeSel;
        InsCardRowSpec rows[3];
        int n = 0;
        rows[n++] = {InsCardRow::Full, EditorSpacing::s24};
        if (empty) {
            rows[n++] = {InsCardRow::Full, EditorSpacing::s4};
            rows[n++] = {InsCardRow::Full, kInspectorFieldH};
        }
        const bool named = hasSel || chromeSel;
        addPlain(rows, n, [=, &th](const InsCardLayout& L) {
            const D2D1_RECT_F& t = L.rows[0].row;
            const float titleH = t.bottom - t.top;
            IDWriteTextFormat* tf = InspectorTitleFormat();
            float nameW = 0.0f;
            IDWriteTextLayout* tl = nullptr;
            if (g_dw && tf &&
                SUCCEEDED(g_dw->CreateTextLayout(name.c_str(), (UINT32)name.size(), tf,
                                                 cxW, titleH, &tl)) && tl)
            {
                tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                DWRITE_TEXT_METRICS m{};
                tl->GetMetrics(&m);
                nameW = std::min(m.width, cxW);
                g_dynBrush->SetColor(alphaScale(named ? th.chromeText : th.inspectorKey, fade));
                g_rt->DrawTextLayout({t.left, t.top}, tl, g_dynBrush);
                tl->Release();
            }
            if (kind[0]) {
                const float kx = t.left + nameW + EditorSemantic::gapTight;
                if (kx < t.right) {
                    g_dynBrush->SetColor(alphaScale(th.chromeTextLabel, fade));
                    g_rt->DrawTextW(kind, (UINT32)wcslen(kind), g_fmtInspectorLabel,
                                    D2D1_RECT_F{kx, t.top, t.right, t.bottom}, g_dynBrush);
                }
            }
            if (empty) {
                static const wchar_t kHint[] = L"Click a zone on the strip, or press ] or [";
                g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
                g_rt->DrawTextW(kHint, (UINT32)wcslen(kHint), g_fmtInspectorLabel,
                                L.rows[2].row, g_dynBrush);
            }
        });
    }

    // Test trace: the active profile's logo path, whenever it changes (also after undo).
    if (Editor_InspectorTraceEnabled()) {
        static bool         s_logoTraced = false;
        static std::wstring s_lastLogo;
        const std::wstring& lp = p.brandChrome.image.path;
        if (!s_logoTraced || lp != s_lastLogo) {
            s_logoTraced = true;
            s_lastLogo   = lp;
            const std::wstring line = L"[glazeline] logo-current path=\"" + lp + L"\"\n";
            Editor_InspectorTrace(line.c_str());
        }
    }

    // ── Effect cards (Overlay / Background), shared by zones and the brand ──
    // Each card finds its entry in its own map by role, then id, as the renderer does
    // (ResolveZoneEffect); the commits resolve the same way (InspectorEffectKeyFor), and
    // the brand's under "brand" (InspectorEffectTargetMut). zoneId is the edit identity
    // the card's hits carry: a zone's id, or kChromeKeyBrand.
    auto findBgKey = [&](const ZoneConfig& z) -> const wchar_t* {
        const auto& m = ActiveEffectsConfig().regionBackgrounds;
        if (!z.role.empty() && m.find(z.role) != m.end()) return z.role.c_str();
        if (!z.id.empty() && m.find(z.id) != m.end())   return z.id.c_str();
        return nullptr;
    };

    // OVERLAY and BACKGROUND (cards, 2c step 6). OVERLAY sits above SHADOW and
    // BACKGROUND below it, as in the mockups; Overlay and Shadow stay separate cards. A
    // switch on the header turns each on or off (no "enabled" row); while it is off the
    // body is hidden, and a zone with none in the file says how to add one. While on:
    // the gradient editor (card style), and for OVERLAY an Opacity slider in percent
    // (the file keeps opacity 0..1). OVERLAY's caption says what it is.
    // Each card closes from its header (the switch stays on the header, and a closed
    // card shows a one-line summary); the state is kept (InspectorToggleCollapsed).
    // Background starts closed, Overlay and Shadow open.
    auto gradientSummary = [](const ColorSpec& g, wchar_t* out, size_t n) {
        if (!g.isGradient) { _snwprintf_s(out, n, _TRUNCATE, L"Solid"); return; }
        float a = std::fmod(g.gradAngle, 360.0f);
        if (a < 0.0f) a += 360.0f;
        _snwprintf_s(out, n, _TRUNCATE, L"%d stops · %d°",
                     (int)g.gradStops.size(), (int)std::lround(a));
    };
    auto effectCard = [&](InspectorEffectsRegion region, const wchar_t* key,
                          const wchar_t* title, const wchar_t* caption,
                          InspectorFieldId enabledField, const ColorSpec* grad,
                          bool exists, bool on, const float* opacity,
                          bool defaultCollapsed, const std::wstring& zoneId,
                          const RegionBackground* edgeFade = nullptr) {
        const bool open = !InspectorIsCollapsed(key, defaultCollapsed);
        wchar_t summary[64] = L"Off";
        if (on && grad) {
            gradientSummary(*grad, summary, 64);
            if (opacity) {
                const size_t len = wcslen(summary);
                _snwprintf_s(summary + len, 64 - len, _TRUNCATE, L" · %d%%",
                             (int)std::lround(*opacity * 100.0f));
            }
        }
        InspectorTraceCardText(key, summary, caption);
        IDWriteTextLayout* cap = (open && caption) ? makeCaptionLayout(caption) : nullptr;
        InsCardRowSpec rows[8];
        int n = 0;
        const int rCap  = cap ? n : -1;
        if (cap) rows[n++] = {InsCardRow::Caption, captionHeight(cap)};
        const int rNote = exists ? -1 : n;
        if (!exists) rows[n++] = {InsCardRow::Caption, kInspectorHeaderH};
        const bool body = on && grad;
        const int rGrad = body ? n : -1;
        if (body) rows[n++] = {InsCardRow::Full,
                               Editor_GradientEditor_MeasureSpecHeight(*grad, true)};
        const int rOpacity = (body && opacity) ? n : -1;
        if (rOpacity >= 0) {
            rows[n++] = {InsCardRow::Split, kInspectorFieldH, EditorSpacing::s64};
            rows[n++] = {InsCardRow::Full, EditorSize::sliderKnob};
        }
        // The brand's / clock's Edge fade (background.fade): Off / Left / Right / Both, and its
        // Width, typed or one of the quick values. A width set while Off turns the fade on at
        // the edge toward the content (InspectorSetBgFade).
        const BgFadeEdge fadeEdge  = edgeFade ? edgeFade->fadeEdge  : BgFadeEdge::Off;
        const float      fadeWidth = edgeFade ? edgeFade->fadeWidth : 0.0f;
        const int rEdge = (body && edgeFade) ? n : -1;
        if (rEdge >= 0) rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
        const int rFadeW = rEdge >= 0 ? n : -1;
        if (rFadeW >= 0) {
            rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
        }
        addCard(open, /*hasSwitch=*/true, rows, n, /*switchAndChevron=*/true,
                [=, &th, &p](const InsCardLayout& L) mutable {
        drawCardFrame(L, open);
        drawCardHeader(L, key, title, /*collapsible=*/true, defaultCollapsed, summary);
        const D2D1_RECT_F& sw = L.sw;
        Editor_DrawSwitch(sw, on ? 1.0f : 0.0f, fade, th);
        s_fieldHits.push_back({sw, enabledField, InspectorWidgetKind::EffectsEnabledToggle,
                               g_activeProfileIdx, zoneId, std::wstring()});
        InspectorTraceFieldRect(enabledField, sw, g_activeProfileIdx, zoneId);
        if (open && rCap >= 0) drawCaptionAt(cap, L.rows[rCap].row, th.chromeTextLabel);
        if (cap) cap->Release();
        if (open && rNote >= 0) {
            g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
            static const wchar_t kOffNote[] = L"Off. Turn on to add one.";
            g_rt->DrawTextW(kOffNote, (UINT32)wcslen(kOffNote), g_fmtInspectorLabel,
                            L.rows[rNote].row, g_dynBrush);
        }
        if (open && rGrad >= 0) {
            const int selIdx = InspectorResolveSelectedStopIdx(
                region, g_activeProfileIdx, zoneId, *grad);
            GradientEditorHitLayout geHits;
            Editor_GradientEditor_RenderCard(L.rows[rGrad].row, *grad, fade, selIdx,
                                             s_inspectorMouse, &geHits);
            InspectorPublishGradientHits(geHits, region, zoneId, *grad);
            overlayGradientFocus(region, zoneId, geHits);
        }
        if (open && rOpacity >= 0) {
            wchar_t num[32], text[48];
            const int pct = (int)std::lround(*opacity * 100.0f);
            _snwprintf_s(text, _TRUNCATE, L"%d%%", pct);
            _snwprintf_s(num, _TRUNCATE, L"%d", pct);
            drawLabelAt(L.rows[rOpacity].label, L"Opacity");
            drawSliderValueAt(L.rows[rOpacity].value, InspectorFieldId::OverlayOpacity,
                              text, num, zoneId);
            drawSliderAt(L.rows[rOpacity + 1].row, InspectorFieldId::OverlayOpacity,
                         std::clamp(*opacity, 0.0f, 1.0f), zoneId);
        }
        if (open && rEdge >= 0) {
            drawLabelAt(L.rows[rEdge].label, L"Edge fade");
            const InsSegmentChoice edges[4] = {
                {L"Off",   InspectorFieldId::BgFadeEdge, kBgFadeCmdOff,   fadeEdge == BgFadeEdge::Off,
                 InspectorWidgetKind::Segment},
                {L"Left",  InspectorFieldId::BgFadeEdge, kBgFadeCmdLeft,  fadeEdge == BgFadeEdge::Left,
                 InspectorWidgetKind::Segment},
                {L"Right", InspectorFieldId::BgFadeEdge, kBgFadeCmdRight, fadeEdge == BgFadeEdge::Right,
                 InspectorWidgetKind::Segment},
                {L"Both",  InspectorFieldId::BgFadeEdge, kBgFadeCmdBoth,  fadeEdge == BgFadeEdge::Both,
                 InspectorWidgetKind::Segment},
            };
            drawSegmentsAt(L.rows[rEdge].value, edges, 4, zoneId);
        }
        if (open && rFadeW >= 0) {
            drawEditableNumFieldAt(L.rows[rFadeW].label, L.rows[rFadeW].value, L"Width",
                                   InspectorFieldId::BgFadeWidth, true, fadeWidth, zoneId, L" px");
            InsSegmentChoice q[kBgFadeQuickCount];
            for (int i = 0; i < kBgFadeQuickCount; ++i)
                q[i] = {kBgFadeQuickLabel[i], InspectorFieldId::BgFadeWidthQuick, kBgFadeQuickPx[i],
                        fadeEdge != BgFadeEdge::Off && fadeWidth == (float)kBgFadeQuickPx[i],
                        InspectorWidgetKind::Segment};
            drawSegmentsAt(L.rows[rFadeW + 1].value, q, kBgFadeQuickCount, zoneId);
        }
        });
    };

    // ── OVERLAY, SHADOW and FADE: every zone, the brand and the clock show these three
    //    cards, in this order, built by the same three builders (owner, 2026-12-16). Each
    //    has the on/off switch on its header; while off its body is hidden, and a zone with
    //    none in the file says how to add one. The item says whose entries the cards edit:
    //    a zone's (role first, then id, as the renderer binds them) or the brand's / clock's
    //    (effects.regions.brand / .clock). A zone chooses the edge its shadow and fade run
    //    from; a widget's run from the edge facing the content, so its cards say which edge
    //    that is (it follows Side) instead of offering a choice. ──
    struct InsEffectItem {
        std::wstring      zoneId;       // the hits' edit identity: a zone's id, or "brand" / "clock"
        const ZoneConfig* zone;         // the zone; nullptr for the brand and the clock
        const wchar_t*    possessive;   // "this zone's", "the brand's", "the clock's"
        const wchar_t*    name;         // "the brand", "the clock" (widgets)
        const wchar_t*    overlayKey;   // the cards' collapse keys
        const wchar_t*    shadowKey;
        const wchar_t*    fadeKey;
    };
    // A zone's entry in one effects map, role first, then id (ResolveZoneEffect); a widget's
    // under its key.
    auto findEffect = [&](const auto& m, const InsEffectItem& it)
        -> const typename std::decay_t<decltype(m)>::mapped_type* {
        auto probe = [&](const std::wstring& k) -> const typename std::decay_t<decltype(m)>::mapped_type* {
            if (k.empty()) return nullptr;
            auto f = m.find(k);
            return f != m.end() ? &f->second : nullptr;
        };
        if (!it.zone) return probe(it.zoneId);
        if (auto* e = probe(it.zone->role)) return e;
        return probe(it.zone->id);
    };
    // The widget's edge line: which edge, and that it follows Side.
    auto widgetEdgeLine = [&](const InsEffectItem& it) -> std::wstring {
        return InspectorWidgetFacesRight(p, it.zoneId)
            ? L"Edge: right, toward the content (follows Side)."
            : L"Edge: left, toward the content (follows Side).";
    };
    auto traceEdgeLine = [&](const wchar_t* key, const std::wstring& line) {
        if (!Editor_InspectorTraceEnabled()) return;
        const std::wstring tb = L"[inspector] card-edge key=" + std::wstring(key) +
                                L" text=\"" + line + L"\"\n";
        Editor_InspectorTraceFrameLine(tb.c_str());
    };
    // The "Off. Turn on to add one." row of a zone with no entry.
    auto drawOffNoteAt = [&](const D2D1_RECT_F& r) {
        g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
        static const wchar_t kOffNote[] = L"Off. Turn on to add one.";
        g_rt->DrawTextW(kOffNote, (UINT32)wcslen(kOffNote), g_fmtInspectorLabel, r, g_dynBrush);
    };
    // A width slider's two rows: label and value ("96 px", typed on click), then the track.
    auto drawWidthSliderAt = [&](const InsCardLayout& L, int r, InspectorFieldId field,
                                 float width, const std::wstring& zoneId) {
        wchar_t num[32], text[48];
        drawLabelAt(L.rows[r].label, L"Width");
        InspectorFormatNumber(width, num, 32);
        _snwprintf_s(text, _TRUNCATE, L"%ls px", num);
        drawSliderValueAt(L.rows[r].value, field, text, num, zoneId);
        drawSliderAt(L.rows[r + 1].row, field,
                     std::clamp(width / InspectorSliderMax(field), 0.0f, 1.0f), zoneId);
    };

    // OVERLAY: a gradient over the item's own content (the gradient editor and Opacity).
    auto addOverlayCard = [&](const InsEffectItem& it) {
        const RegionOverlay* ov = findEffect(ActiveEffectsConfig().regionOverlays, it);
        const std::wstring caption =
            L"A gradient over " + std::wstring(it.possessive) + L" own content.";
        effectCard(InspectorEffectsRegion::Overlay, it.overlayKey, L"OVERLAY", caption.c_str(),
                   InspectorFieldId::OverlayEnabled, ov ? &ov->gradient : nullptr,
                   ov != nullptr, ov && ov->enabled, ov ? &ov->opacity : nullptr,
                   /*defaultCollapsed=*/false, it.zoneId);
    };

    // SHADOW: a dark fade cast from one edge onto what is beside it. A zone: Cast from (Left
    // edge / Right edge; the file has no "both"), Width, Strength. The brand / clock show
    // the shadow the strip draws (ResolveBrandShadow / ResolveClockShadow; the first change
    // writes effects.regions.<key>.shadow), the edge line, Width, Strength. File keys: side,
    // width, alpha (Strength shows alpha as a percent).
    auto addShadowCard = [&](const InsEffectItem& it) {
        const bool widget = (it.zone == nullptr);
        bool exists = true, on = false, right = true;
        float width = 0.0f, alpha = 0.0f;
        if (widget) {
            const LayoutCompile::WidgetShadow ws = InspectorWidgetShadow(p, it.zoneId);
            on = ws.enabled; width = ws.width; alpha = ws.alpha;
            right = InspectorWidgetFacesRight(p, it.zoneId);
        } else if (const RegionShadow* sh = findEffect(ActiveEffectsConfig().regionShadows, it)) {
            on = sh->enabled; width = sh->width; alpha = sh->alpha;
            right = sh->side == ShadowSide::Right;
        } else {
            exists = false;
        }
        const bool open = !InspectorIsCollapsed(it.shadowKey, /*defaultCollapsed=*/false);
        const wchar_t* edge = right ? L"right" : L"left";
        wchar_t summary[64] = L"Off";
        if (on) {
            wchar_t w[32];
            InspectorFormatNumber(width, w, 32);
            _snwprintf_s(summary, _TRUNCATE, L"%ls · %ls px · %d%%",
                         right ? L"Right edge" : L"Left edge", w,
                         (int)std::lround(alpha * 100.0f));
        }
        const std::wstring caption = exists
            ? L"A dark fade cast from " + std::wstring(it.possessive) + L" " + edge +
              L" edge onto what is beside it."
            : L"A dark fade cast from one edge of this zone onto what is beside it.";
        InspectorTraceCardText(it.shadowKey, summary, caption.c_str());
        const std::wstring edgeLine = widget ? widgetEdgeLine(it) : std::wstring();
        if (widget && on) traceEdgeLine(it.shadowKey, edgeLine);
        IDWriteTextLayout* cap  = open ? makeCaptionLayout(caption.c_str()) : nullptr;
        IDWriteTextLayout* line = (open && on && widget) ? makeCaptionLayout(edgeLine.c_str())
                                                         : nullptr;
        InsCardRowSpec rows[8];
        int n = 0;
        int rSide = -1, rLine = -1, rWidth = -1, rStrength = -1, rNote = -1;
        const int rCap = cap ? n : -1;
        if (cap) rows[n++] = {InsCardRow::Caption, captionHeight(cap)};
        if (on) {
            if (!widget) { rSide = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH}; }
            if (line)    { rLine = n; rows[n++] = {InsCardRow::Caption, captionHeight(line)}; }
            rWidth    = n; rows[n++] = {InsCardRow::Split, kInspectorFieldH, EditorSpacing::s64};
                           rows[n++] = {InsCardRow::Full, EditorSize::sliderKnob};
            rStrength = n; rows[n++] = {InsCardRow::Split, kInspectorFieldH, EditorSpacing::s64};
                           rows[n++] = {InsCardRow::Full, EditorSize::sliderKnob};
        } else if (!exists) {
            rNote = n; rows[n++] = {InsCardRow::Caption, kInspectorHeaderH};
        }
        const std::wstring zoneId = it.zoneId;
        const wchar_t* key = it.shadowKey;
        addCard(open, /*hasSwitch=*/true, rows, n, /*switchAndChevron=*/true,
                [=, &th](const InsCardLayout& L) {
            drawCardFrame(L, open);
            drawCardHeader(L, key, L"SHADOW", /*collapsible=*/true, /*defaultCollapsed=*/false,
                           summary);
            Editor_DrawSwitch(L.sw, on ? 1.0f : 0.0f, fade, th);
            s_fieldHits.push_back({L.sw, InspectorFieldId::ShadowEnabled,
                                   InspectorWidgetKind::EffectsEnabledToggle,
                                   g_activeProfileIdx, zoneId, std::wstring()});
            InspectorTraceFieldRect(InspectorFieldId::ShadowEnabled, L.sw, g_activeProfileIdx,
                                    zoneId);
            if (open && rCap >= 0) drawCaptionAt(cap, L.rows[rCap].row, th.chromeTextLabel);
            if (cap) cap->Release();
            if (open && rNote >= 0) drawOffNoteAt(L.rows[rNote].row);
            if (open && rSide >= 0) {
                drawLabelAt(L.rows[rSide].label, L"Cast from");
                // cmd numbers are the dropdown commit's: 1 = Right, 2 = Left.
                const InsSegmentChoice side[2] = {
                    {L"Left edge",  InspectorFieldId::ShadowSide, 2, !right,
                     InspectorWidgetKind::Segment},
                    {L"Right edge", InspectorFieldId::ShadowSide, 1, right,
                     InspectorWidgetKind::Segment},
                };
                drawSegmentsAt(L.rows[rSide].value, side, 2, zoneId);
            }
            if (open && rLine >= 0) drawCaptionAt(line, L.rows[rLine].row, th.inspectorKey);
            if (line) line->Release();
            if (open && on) {
                drawWidthSliderAt(L, rWidth, InspectorFieldId::ShadowWidth, width, zoneId);
                wchar_t num[32], text[48];
                drawLabelAt(L.rows[rStrength].label, L"Strength");
                const int pct = (int)std::lround(alpha * 100.0f);
                _snwprintf_s(text, _TRUNCATE, L"%d%%", pct);
                _snwprintf_s(num, _TRUNCATE, L"%d", pct);
                drawSliderValueAt(L.rows[rStrength].value, InspectorFieldId::ShadowAlpha,
                                  text, num, zoneId);
                drawSliderAt(L.rows[rStrength + 1].row, InspectorFieldId::ShadowAlpha, alpha,
                             zoneId);
            }
        });
    };

    // FADE: the content thins out to nothing toward an edge; backgrounds stay. A zone fades
    // its own text toward the edge it chooses (Left / Right / Both); the content beside the
    // brand or clock thins out before it. Width on both. effects.regions.<key>.fade {enabled,
    // side (zones), width}; the brand / clock show the fade the strip draws (ResolveBrandFade
    // / ResolveClockFade: the clock's carries over clock_chrome.fade_width) and the first
    // change writes the key.
    auto addFadeCard = [&](const InsEffectItem& it) {
        const bool widget = (it.zone == nullptr);
        bool exists = true, on = false;
        FadeSide side = FadeSide::Right;
        float width = kDefaultFadeWidth;
        if (widget) {
            const LayoutCompile::WidgetFade wf = InspectorWidgetFade(p, it.zoneId);
            on = wf.enabled; width = wf.width;
            side = InspectorWidgetFacesRight(p, it.zoneId) ? FadeSide::Right : FadeSide::Left;
        } else if (const RegionFade* rf = findEffect(ActiveEffectsConfig().regionFades, it)) {
            on = rf->enabled && rf->width > 0.0f; width = rf->width; side = rf->side;
        } else {
            exists = false;
        }
        const bool open = !InspectorIsCollapsed(it.fadeKey, /*defaultCollapsed=*/false);
        wchar_t summary[64] = L"Off";
        if (on) {
            wchar_t w[32];
            InspectorFormatNumber(width, w, 32);
            _snwprintf_s(summary, _TRUNCATE, L"%ls · %ls px",
                         side == FadeSide::Both ? L"Both edges"
                       : side == FadeSide::Left ? L"Left edge" : L"Right edge", w);
        }
        std::wstring caption;
        if (widget) {
            caption = L"The content beside " + std::wstring(it.name) +
                      L" thins out to nothing before it reaches " + it.name + L".";
        } else {
            const wchar_t* toward = !exists                 ? L"an edge"
                                  : side == FadeSide::Both  ? L"both edges"
                                  : side == FadeSide::Left  ? L"its left edge"
                                                            : L"its right edge";
            caption = L"This zone's text thins out to nothing toward " + std::wstring(toward) +
                      L". Its background stays.";
        }
        InspectorTraceCardText(it.fadeKey, summary, caption.c_str());
        const std::wstring edgeLine = widget ? widgetEdgeLine(it) : std::wstring();
        if (widget && on) traceEdgeLine(it.fadeKey, edgeLine);
        IDWriteTextLayout* cap  = open ? makeCaptionLayout(caption.c_str()) : nullptr;
        IDWriteTextLayout* line = (open && on && widget) ? makeCaptionLayout(edgeLine.c_str())
                                                         : nullptr;
        InsCardRowSpec rows[6];
        int n = 0;
        int rSide = -1, rLine = -1, rWidth = -1, rNote = -1;
        const int rCap = cap ? n : -1;
        if (cap) rows[n++] = {InsCardRow::Caption, captionHeight(cap)};
        if (on) {
            if (!widget) { rSide = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH}; }
            if (line)    { rLine = n; rows[n++] = {InsCardRow::Caption, captionHeight(line)}; }
            rWidth = n; rows[n++] = {InsCardRow::Split, kInspectorFieldH, EditorSpacing::s64};
                        rows[n++] = {InsCardRow::Full, EditorSize::sliderKnob};
        } else if (!exists) {
            rNote = n; rows[n++] = {InsCardRow::Caption, kInspectorHeaderH};
        }
        const std::wstring zoneId = it.zoneId;
        const wchar_t* key = it.fadeKey;
        addCard(open, /*hasSwitch=*/true, rows, n, /*switchAndChevron=*/true,
                [=, &th](const InsCardLayout& L) {
            drawCardFrame(L, open);
            drawCardHeader(L, key, L"FADE", /*collapsible=*/true, /*defaultCollapsed=*/false,
                           summary);
            Editor_DrawSwitch(L.sw, on ? 1.0f : 0.0f, fade, th);
            s_fieldHits.push_back({L.sw, InspectorFieldId::FadeEnabled,
                                   InspectorWidgetKind::EffectsEnabledToggle,
                                   g_activeProfileIdx, zoneId, std::wstring()});
            InspectorTraceFieldRect(InspectorFieldId::FadeEnabled, L.sw, g_activeProfileIdx,
                                    zoneId);
            if (open && rCap >= 0) drawCaptionAt(cap, L.rows[rCap].row, th.chromeTextLabel);
            if (cap) cap->Release();
            if (open && rNote >= 0) drawOffNoteAt(L.rows[rNote].row);
            if (open && rSide >= 0) {
                drawLabelAt(L.rows[rSide].label, L"Edge");
                // cmd numbers are InspectorCommitFadeSide's: 1 = left, 2 = right, 3 = both.
                const InsSegmentChoice sides[3] = {
                    {L"Left",  InspectorFieldId::FadeSide, 1, side == FadeSide::Left,
                     InspectorWidgetKind::Segment},
                    {L"Right", InspectorFieldId::FadeSide, 2, side == FadeSide::Right,
                     InspectorWidgetKind::Segment},
                    {L"Both",  InspectorFieldId::FadeSide, 3, side == FadeSide::Both,
                     InspectorWidgetKind::Segment},
                };
                drawSegmentsAt(L.rows[rSide].value, sides, 3, zoneId);
            }
            if (open && rLine >= 0) drawCaptionAt(line, L.rows[rLine].row, th.inspectorKey);
            if (line) line->Release();
            if (open && on)
                drawWidthSliderAt(L, rWidth, InspectorFieldId::FadeCardWidth, width, zoneId);
        });
    };
    auto addEffectCards = [&](const InsEffectItem& it) {
        addOverlayCard(it);
        addShadowCard(it);
        addFadeCard(it);
    };

    // ── SIZE ── (format 2 step 5, picture 21): the same card on every item, a zone, a
    // container, the strip, the brand and the clock. Rows:
    //   • Width and Height, two matching rows: the label, Fixed / Fill (a segmented well),
    //     then for Fixed the number (whole px; the kind changes only here), for Fill the size
    //     it gets now, read only. The strip's Fill is the window size.
    //     The brand's and clock's Width stays Fixed for now: its Fill segment is dimmed and
    //     a line under the Width row says so, always.
    //   • Share (a Fill item's part of the leftover, {"fill": n}): shown in Developer view, or
    //     whenever it is not 1. Then inner (Developer view, when padded) and a grid child's
    //     cell.
    //   • The note for a typed value that was not kept (InspectorSizeNoteFor), then the help
    //     line: what Fill means and the 24 px minimum.
    //   • "N px free" when every item along a container is Fixed (decision 5): on the
    //     container's card with "Make last item Fill" (the card's last row), on its items'
    //     cards with "Fill uses it" (their Fill segment is the one click back).
    // Tokens: rows and captions are the card's own (InspectorLayoutBlocks); inside a row the
    // columns are gapTight (s8) apart, the segments pad s8 around their words, the button
    // pads s16 each side.
    struct SizeCardSpec {
        std::wstring     key;                 // the hits' identity: zone id, widget key, or ""
        const wchar_t*   which      = L"zone";   // trace: zone, container, strip, brand, clock
        bool             kindShown  = true;   // Fixed / Fill segments
        bool             widthFixedOnly = false;   // brand, clock: Width's Fill is dimmed
        bool             fillW      = true;
        bool             fillH      = true;
        float            nowW       = 0.0f;   // the size it has now
        float            nowH       = 0.0f;
        InspectorFieldId numW       = InspectorFieldId::SizeW;
        InspectorFieldId numH       = InspectorFieldId::SizeH;
        bool             editable   = true;
        bool             isStrip    = false;
        bool             shareShown = false;
        float            share      = 1.0f;
        int              freePx     = 0;
        bool             freeOwn    = false;  // the free room is this container's own
        const wchar_t*   freeWhere  = L"the strip";
        std::wstring     note;
        bool             innerShown = false;
        float            innerW = 0.0f, innerH = 0.0f;
        int              gridCol = -1, gridRow = -1, colSpan = 1, rowSpan = 1;
        std::wstring     margin;              // "left 16 px, top 8 px": its Space; "" = none
    };
    auto addSizeCard = [&](const SizeCardSpec& S) {
        if (Editor_InspectorTraceEnabled()) {
            static std::wstring s_last;
            wchar_t tb[320];
            _snwprintf_s(tb, _TRUNCATE,
                L"[inspector] size-card which=%ls key=\"%ls\" w=%ls h=%ls now=%dx%d share=%g "
                L"free=%d own=%d note=\"%ls\" space=\"%ls\"\n",
                S.which, S.key.c_str(), S.fillW ? L"fill" : L"fixed", S.fillH ? L"fill" : L"fixed",
                (int)std::lround(S.nowW), (int)std::lround(S.nowH), S.share, S.freePx,
                (int)S.freeOwn, S.note.c_str(), S.margin.c_str());
            if (s_last != tb) { s_last = tb; Editor_InspectorTrace(tb); }
        }
        wchar_t w[32], h[32], summary[64];
        InspectorFormatNumber(S.nowW, w, 32);
        InspectorFormatNumber(S.nowH, h, 32);
        _snwprintf_s(summary, _TRUNCATE, L"%ls × %ls", S.fillW ? L"Fill" : w, S.fillH ? L"Fill" : h);
        const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kGeometry,
                                                /*defaultCollapsed=*/false);
        // Captions are laid out only for an open card (its painter releases them).
        static const wchar_t kFixedText[] = L"Width stays Fixed for now.";
        const bool fixedOnly = S.kindShown && S.widthFixedOnly;
        IDWriteTextLayout* fixedCap = nullptr;
        IDWriteTextLayout* freeCap  = nullptr;
        IDWriteTextLayout* noteCap  = nullptr;
        IDWriteTextLayout* cap      = nullptr;
        std::wstring freeText, capText;
        if (open) {
            if (fixedOnly) fixedCap = makeCaptionLayout(kFixedText);
            if (S.freePx > 0) {
                wchar_t fb[128];
                if (S.freeOwn)
                    _snwprintf_s(fb, _TRUNCATE, L"%d px free: every item in it is Fixed.", S.freePx);
                else
                    _snwprintf_s(fb, _TRUNCATE, L"%d px free in %ls. Fill uses it.", S.freePx,
                                 S.freeWhere);
                freeText = fb;
                freeCap = makeCaptionLayout(fb);
            }
            if (!S.note.empty()) noteCap = makeCaptionLayout(S.note.c_str());
            if (S.kindShown) {
                const bool anyFill  = S.fillW || S.fillH;
                const bool anyFixed = !S.fillW || !S.fillH;
                if (anyFill) capText = S.isStrip ? L"Fill uses the window size."
                                                 : L"Fill takes what the Fixed items leave.";
                if (anyFixed) {
                    wchar_t mb[64];
                    _snwprintf_s(mb, _TRUNCATE, L"At least %d px. Typing less sets %d.",
                                 (int)LayoutCompile::kMinItemPx, (int)LayoutCompile::kMinItemPx);
                    if (!capText.empty()) capText += L" ";
                    capText += mb;
                }
                if (S.shareShown)
                    capText += L" Share is its part of what is left, beside the other Fill items.";
                cap = makeCaptionLayout(capText.c_str());
            }
        }
        // Order: the field rows, the typed-value note, the help line, Space, then the
        // free room and "Make last item Fill" last.
        InsCardRowSpec rows[12];
        int n = 0;
        const int rW = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
        const int rFixed = fixedCap ? n : -1;
        if (fixedCap) rows[n++] = {InsCardRow::Caption, captionHeight(fixedCap)};
        const int rH = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
        const int rShare = S.shareShown ? n : -1;
        if (S.shareShown) rows[n++] = {InsCardRow::Field, kInspectorFieldH};
        const int rInner = S.innerShown ? n : -1;
        if (S.innerShown) rows[n++] = {InsCardRow::Field, kInspectorFieldH};
        const int rCell = S.gridCol >= 0 ? n : -1;
        if (S.gridCol >= 0) rows[n++] = {InsCardRow::Field, kInspectorFieldH};
        const int rNote = noteCap ? n : -1;
        if (noteCap) rows[n++] = {InsCardRow::Caption, captionHeight(noteCap)};
        const int rCap = cap ? n : -1;
        if (cap) rows[n++] = {InsCardRow::Caption, captionHeight(cap)};
        // The Space row's sides ("left 24 px, top 8 px"), wrapped only after a comma to the
        // room left of its Clear pill (the value track less the pill and gapTight); the row
        // grows by a line for each wrap.
        static const wchar_t kClearSpace[] = L"Clear";
        IDWriteTextLayout* spaceText = nullptr;
        float spaceClearW = 0.0f;
        float spaceRowH = EditorSize::controlHeight;
        if (open && !S.margin.empty() && g_dw && g_fmtInspectorValue && g_fmtPillCenter) {
            IDWriteTextLayout* cl = nullptr;
            if (SUCCEEDED(g_dw->CreateTextLayout(kClearSpace, (UINT32)wcslen(kClearSpace), g_fmtPillCenter,
                                                 cxW, EditorSize::controlHeight, &cl)) && cl) {
                DWRITE_TEXT_METRICS cm{};
                cl->GetMetrics(&cm);
                spaceClearW = std::ceil(cm.width) + 2.0f * EditorSpacing::s16;
                cl->Release();
            }
            std::wstring t = S.margin;   // a space after a comma is the only place to wrap
            for (size_t i = 0; i < t.size(); ++i)
                if (t[i] == L' ' && (i == 0 || t[i - 1] != L',')) t[i] = L' ';
            const float room = std::max(0.0f, cxW - 2.0f * EditorSpacing::s12 - labelTrackW -
                                                  spaceClearW - EditorSemantic::gapTight);
            if (SUCCEEDED(g_dw->CreateTextLayout(t.c_str(), (UINT32)t.size(), g_fmtInspectorValue,
                                                 room, 10000.0f, &spaceText)) && spaceText) {
                spaceText->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                spaceText->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                DWRITE_TEXT_METRICS sm{};
                spaceText->GetMetrics(&sm);
                spaceRowH = std::max(spaceRowH, std::ceil(sm.height));
            }
        }
        const int rSpace = spaceText ? n : -1;
        if (rSpace >= 0) rows[n++] = {InsCardRow::Field, spaceRowH};
        const int rFree = freeCap ? n : -1;
        if (freeCap) rows[n++] = {InsCardRow::Caption, captionHeight(freeCap)};
        const int rFreeBtn = (freeCap && S.freeOwn) ? n : -1;
        if (rFreeBtn >= 0) rows[n++] = {InsCardRow::Full, EditorSize::controlHeight};
        addCard(open, /*hasSwitch=*/false, rows, n, false,
                [=, &th](const InsCardLayout& L) mutable {
            drawCardFrame(L, open);
            drawCardHeader(L, InspectorSectionKeys::kGeometry, L"SIZE",
                           /*collapsible=*/true, /*defaultCollapsed=*/false, summary);
            if (!open) return;
            // The two rows share three columns of their own, so they match: the label (as
            // wide as "Height"), Fixed / Fill (two equal segments, "Fixed" plus s8 each side),
            // then the number or the size now, which takes the rest; gapTight between the
            // columns. The card's label track is too wide to leave room for both controls.
            auto textW = [&](const wchar_t* t, IDWriteTextFormat* f) -> float {
                float tw = 0.0f;
                IDWriteTextLayout* tl = nullptr;
                if (g_dw && f &&
                    SUCCEEDED(g_dw->CreateTextLayout(t, (UINT32)wcslen(t), f, cxW,
                                                     kInspectorFieldH, &tl)) && tl) {
                    DWRITE_TEXT_METRICS m{};
                    tl->GetMetrics(&m);
                    tw = std::ceil(m.width);
                    tl->Release();
                }
                return tw;
            };
            const float labelW = std::max(textW(L"Width", g_fmtInspectorLabel),
                                          textW(L"Height", g_fmtInspectorLabel));
            const float segW = std::max(textW(L"Fill", g_fmtInspectorValue),
                                        textW(L"Fixed", g_fmtInspectorValue)) +
                               2.0f * EditorSpacing::s8;
            const float kindW = 2.0f * segW + 2.0f * kInsSegmentInset;
            auto axisRow = [&](int r, const wchar_t* label, bool axisW, bool fill) {
                const D2D1_RECT_F& row = L.rows[r].row;
                const float kindL = row.left + labelW + EditorSemantic::gapTight;
                const float numL  = S.kindShown ? kindL + kindW + EditorSemantic::gapTight : kindL;
                const float fieldTop = row.top + (row.bottom - row.top - kInspectorFieldH) * 0.5f;
                drawLabelAt({row.left, row.top, kindL, row.bottom}, label);
                if (S.kindShown) {
                    const InspectorFieldId fid = axisW ? InspectorFieldId::WidthKind
                                                       : InspectorFieldId::HeightKind;
                    const bool fillOff = axisW && fixedOnly && !fill;
                    const InsSegmentChoice kind[2] = {
                        {L"Fixed", fid, 2, !fill, InspectorWidgetKind::Segment},
                        {L"Fill",  fid, 1, fill,  InspectorWidgetKind::Segment, fillOff},
                    };
                    drawSegmentsAt({kindL, row.top, kindL + kindW, row.bottom}, kind, 2, S.key);
                }
                const float now = axisW ? S.nowW : S.nowH;
                if (!fill || !S.kindShown) {
                    drawEditableNumFieldPrefix(L"", axisW ? S.numW : S.numH, S.editable, now,
                                               {numL, fieldTop, row.right, fieldTop + kInspectorFieldH},
                                               S.key, nullptr, L" px");
                    return;
                }
                // Fill: the size it gets now, read only, at the row's end.
                wchar_t nb[48], num[32];
                InspectorFormatNumber(std::round(now), num, 32);
                _snwprintf_s(nb, _TRUNCATE, L"now %ls px", num);
                IDWriteTextLayout* tl = nullptr;
                const UINT32 len = (UINT32)wcslen(nb);
                if (g_dw && g_fmtInspectorValue &&
                    SUCCEEDED(g_dw->CreateTextLayout(nb, len, g_fmtInspectorValue,
                                                     std::max(0.0f, row.right - numL),
                                                     row.bottom - row.top, &tl)) && tl) {
                    tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    if (g_typoTnum) tl->SetTypography(g_typoTnum, DWRITE_TEXT_RANGE{0, len});
                    g_dynBrush->SetColor(alphaScale(th.inspectorKey, fade));
                    g_rt->DrawTextLayout({numL, row.top}, tl, g_dynBrush);
                    tl->Release();
                }
            };
            axisRow(rW, L"Width",  true,  S.fillW);
            if (rFixed >= 0) {
                drawCaptionAt(fixedCap, L.rows[rFixed].row, rationaleColor());
                InspectorTraceSizeCaption(S.which, L"fixed", L.rows[rFixed].row, kFixedText);
                fixedCap->Release();
            }
            axisRow(rH, L"Height", false, S.fillH);
            if (rShare >= 0)
                drawEditableNumFieldAt(L.rows[rShare].label, L.rows[rShare].value, L"Share",
                                       InspectorFieldId::FillWeight, S.editable, S.share, S.key);
            if (rInner >= 0) {
                wchar_t iw[32], ih[32], buf[64];
                InspectorFormatNumber(S.innerW, iw, 32);
                InspectorFormatNumber(S.innerH, ih, 32);
                _snwprintf_s(buf, _TRUNCATE, L"%ls × %ls", iw, ih);
                drawLabelAt(L.rows[rInner].label, L"inner");
                drawValueAt(L.rows[rInner].value, buf);
            }
            if (rCell >= 0) {
                wchar_t buf[96];
                if (S.colSpan > 1 || S.rowSpan > 1)
                    _snwprintf_s(buf, _TRUNCATE, L"Column %d, row %d · %d × %d",
                                 S.gridCol + 1, S.gridRow + 1, S.colSpan, S.rowSpan);
                else
                    _snwprintf_s(buf, _TRUNCATE, L"Column %d, row %d", S.gridCol + 1, S.gridRow + 1);
                drawLabelAt(L.rows[rCell].label, L"Grid cell");
                drawValueAt(L.rows[rCell].value, buf);
            }
            if (rNote >= 0) {
                drawCaptionAt(noteCap, L.rows[rNote].row, th.inspectorValue);
                InspectorTraceSizeCaption(S.which, L"note", L.rows[rNote].row, S.note.c_str());
                noteCap->Release();
            }
            if (rCap >= 0) {
                drawCaptionAt(cap, L.rows[rCap].row, rationaleColor());
                InspectorTraceSizeCaption(S.which, L"help", L.rows[rCap].row, capText.c_str());
                cap->Release();
            }
            if (rSpace >= 0) {
                // Space (picture 21): the label, the side(s) and sizes, and Clear at the row's
                // end (a pill, s16 each side of its word, as "Make last item Fill"). Label and
                // pill sit on the first line; the sides are centered in the row.
                const InsRowRects& sr = L.rows[rSpace];
                const float lineB = sr.row.top + EditorSize::controlHeight;
                drawLabelAt({sr.label.left, sr.label.top, sr.label.right, lineB}, L"Space");
                const D2D1_RECT_F br = {sr.row.right - spaceClearW, sr.row.top, sr.row.right, lineB};
                DWRITE_TEXT_METRICS sm{};
                spaceText->GetMetrics(&sm);
                g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
                g_rt->DrawTextLayout({sr.value.left, sr.row.top + 0.5f * (spaceRowH - sm.height)},
                                     spaceText, g_dynBrush);
                spaceText->Release();
                PillBackgroundSpec spec = { br, Editor_PillRadius(br), PillVariant::Glass,
                                            /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
                const PillBackgroundState st = { 0.0f, false, false, fade };
                Editor_PillButton_DrawBackground(spec, st, th);
                g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, st, th));
                g_rt->DrawTextW(kClearSpace, (UINT32)wcslen(kClearSpace), g_fmtPillCenter, br, g_dynBrush);
                s_fieldHits.push_back({ br, InspectorFieldId::ClearMargin, InspectorWidgetKind::ChromeButton,
                                        g_activeProfileIdx, S.key, std::wstring{} });
                InspectorTraceButton(L"Clear space", br);
            }
            if (rFree >= 0) {
                drawCaptionAt(freeCap, L.rows[rFree].row, th.inspectorValue);
                InspectorTraceSizeCaption(S.which, L"free", L.rows[rFree].row, freeText.c_str());
                freeCap->Release();
            }
            if (rFreeBtn >= 0) {
                static const wchar_t kLabel[] = L"Make last item Fill";
                const D2D1_RECT_F& pr = L.rows[rFreeBtn].row;
                const D2D1_RECT_F r = {pr.left, pr.top,
                                       pr.left + textW(kLabel, g_fmtPillCenter) + 2.0f * EditorSpacing::s16,
                                       pr.top + EditorSize::controlHeight};
                PillBackgroundSpec spec = { r, Editor_PillRadius(r), PillVariant::Glass,
                                            /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
                const PillBackgroundState st = { 0.0f, false, false, fade };
                Editor_PillButton_DrawBackground(spec, st, th);
                g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, st, th));
                g_rt->DrawTextW(kLabel, (UINT32)wcslen(kLabel), g_fmtPillCenter, r, g_dynBrush);
                s_fieldHits.push_back({ r, InspectorFieldId::MakeLastFill, InspectorWidgetKind::ChromeButton,
                                        g_activeProfileIdx, std::wstring{}, std::wstring{} });
                InspectorTraceButton(kLabel, r);
            }
        });
    };

    // ── Brand / clock panel ────────────────────────────────────────────────
    // The brand, in the mockup's order: LOGO (its file, Replace logo… and Remove), TEXT (the
    // layout's brand text, and the text color, which colors.json sets for every layout),
    // SIZE (Width, Height), PLACE (Side, Gap), OVERLAY, SHADOW, FADE (addEffectCards, as a
    // zone), BACKGROUND (effects.regions.brand.background, the zone gradient editor; off = the
    // brand color from colors.json). The clock: FORMAT (12 / 24 hour, Seconds), SIZE, PLACE,
    // TEXT (Size and Weight for this layout, Text color for every layout; the font is the
    // layout's, named in one line), OVERLAY, SHADOW, FADE.
    if (chromeSel) {
        static const std::wstring kBrandKey = kChromeKeyBrand;
        static const std::wstring kClockKey = kChromeKeyClock;
        const EditorChromeSel which     = g_editorChromeSel;
        const bool            isBrand   = (which == EditorChromeSel::Brand);
        const std::wstring    chromeKey = isBrand ? kBrandKey : kClockKey;
        const D2D1_RECT_F     cr        = Editor_ChromeRect(which);
        const bool            resizable = Editor_ChromeResizable(which);

        // Test trace: what the panel shows, whenever it changes (also after undo).
        if (Editor_InspectorTraceEnabled()) {
            static std::wstring s_lastState;
            const LayoutCompile::WidgetShadow ws = InspectorWidgetShadow(p, chromeKey);
            wchar_t tb[512];
            if (isBrand) {
                _snwprintf_s(tb, _TRUNCATE,
                    L"[inspector] widget-state which=brand side=%ls side_set=%d gap=%g gap_set=%d "
                    L"width=%d shadow=%d shadow_w=%g shadow_a=%g shadow_key=%d\n",
                    p.brandChrome.side == WidgetSide::Right ? L"right" : L"left",
                    (int)(p.brandChrome.side != WidgetSide::Left), EffectiveBrandGap(p), (int)p.hasBrandGap,
                    (int)std::lround(cr.right - cr.left), (int)ws.enabled, ws.width, ws.alpha,
                    (int)ws.fromKey);
            } else {
                const ClockChromeDetails& c = p.clockChrome;
                _snwprintf_s(tb, _TRUNCATE,
                    L"[inspector] widget-state which=clock side=%ls side_set=%d gap=%g gap_set=%d "
                    L"width=%d hours=%d hours_set=%d seconds=%d seconds_set=%d size=%g weight=%d "
                    L"color=%ls shadow=%d shadow_w=%g shadow_a=%g shadow_key=%d\n",
                    c.side == WidgetSide::Left ? L"left" : L"right", (int)(c.side != WidgetSide::Right),
                    EffectiveClockGap(p), (int)p.hasClockGap,
                    (int)std::lround(cr.right - cr.left), c.hours, (int)c.hoursSet,
                    (int)c.seconds, (int)c.secondsSet, p.typography.clock.size,
                    (int)p.typography.clock.weight,
                    EmitColorSpecValue(ClockTextColorFor(p.clockChrome)).c_str(),
                    (int)ws.enabled, ws.width, ws.alpha, (int)ws.fromKey);
            }
            // Both widgets: the fade, at the end of the line.
            const LayoutCompile::WidgetFade wf = InspectorWidgetFade(p, chromeKey);
            const size_t len = wcslen(tb);
            if (len > 0 && tb[len - 1] == L'\n') {
                _snwprintf_s(tb + len - 1, _countof(tb) - (len - 1), _TRUNCATE,
                             L" fade=%d fade_w=%g fade_key=%d\n",
                             (int)wf.enabled, wf.width, (int)wf.fromKey);
            }
            if (s_lastState != tb) {
                s_lastState = tb;
                Editor_InspectorTrace(tb);
            }
        }

        // Text color: a well holding the swatch and the hex (Geist Mono), padded like a
        // field's text; the whole well opens the picker.
        auto drawColorWellAt = [&](const InsRowRects& row, const wchar_t* label,
                                   InspectorFieldId field, const ColorSpec& color,
                                   const std::wstring& key) {
            drawLabelAt(row.label, label);
            const D2D1_RECT_F vr = row.value;
            drawFieldBackground(vr, InspectorFieldVisualState::EnabledSet, false);
            const float sz  = EditorSize::swatchSize;
            const float rad = EditorRadius::swatch;
            const float sx  = vr.left + kInsFieldTextPadX;
            const float sy  = 0.5f * (vr.top + vr.bottom) - 0.5f * sz;
            const D2D1_RECT_F sw = {sx, sy, sx + sz, sy + sz};
            D2D1_COLOR_F sc = color.isGradient && !color.gradStops.empty()
                            ? color.gradStops.front().color : color.solid;
            sc.a *= fade;
            g_dynBrush->SetColor(sc);
            g_rt->FillRoundedRectangle({sw, rad, rad}, g_dynBrush);
            constexpr float kSwatchRimA = 0.18f;   // the gradient card's swatch rim
            const float h = 0.5f * EditorStroke::hairline;
            g_dynBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, kSwatchRimA * fade));
            g_rt->DrawRoundedRectangle(
                {{sw.left + h, sw.top + h, sw.right - h, sw.bottom - h}, rad - h, rad - h},
                g_dynBrush, EditorStroke::hairline);
            const std::wstring hex = EmitColorSpecValue(color);
            if (g_fmtHexMono) {
                g_dynBrush->SetColor(alphaScale(th.inspectorValue, fade));
                g_rt->DrawTextW(hex.c_str(), (UINT32)hex.size(), g_fmtHexMono,
                                D2D1_RECT_F{sw.right + EditorSemantic::gapTight, vr.top,
                                            vr.right - kInsFieldTextPadX, vr.bottom},
                                g_dynBrush);
            }
            s_fieldHits.push_back({ vr, field, InspectorWidgetKind::ChromeButton,
                                    g_activeProfileIdx, key, hex });
            InspectorTraceFieldRect(field, vr, g_activeProfileIdx, key);
        };

        // SIZE (addSizeCard): Width and Height of the widget's strip item. Width is the
        // number (it stays Fixed for now: Fill is dimmed, with a line that says so); Height is
        // Fill (the strip's) or Fixed. Not shown
        // when the widget has no item (nothing to size).
        auto addWidgetSizeCard = [&]() {
            const LayoutChild* item = FindStripWidget(p, isBrand ? StripWidget::Brand
                                                                 : StripWidget::Clock);
            if (!item) return;
            SizeCardSpec S;
            S.key       = chromeKey;
            S.which     = isBrand ? L"brand" : L"clock";
            S.kindShown = resizable;
            S.widthFixedOnly = true;
            S.editable  = resizable;
            S.fillW     = item->w.IsFill();
            S.fillH     = item->h.IsFill();
            S.nowW      = std::round(cr.right - cr.left);
            S.nowH      = std::round(cr.bottom - cr.top);
            S.numW      = InspectorFieldId::ChromeWidth;
            S.numH      = InspectorFieldId::ChromeHeight;
            S.note      = InspectorSizeNoteFor(S.nowW, S.nowH, S.fillW, S.fillH);
            S.margin    = Editor_Side_MarginText(item->margin);
            addSizeCard(S);
        };

        // PLACE: Side (which end of the strip: brand_chrome.side / clock_chrome.side) and Gap
        // (brand.margin_right / clock.margin_left; the default shows when the key is absent).
        // Width moved to the SIZE card (format 2 step 5).
        auto addPlaceCard = [&]() {
            addWidgetSizeCard();
            const WidgetSide side = isBrand ? p.brandChrome.side : p.clockChrome.side;
            const float gap = isBrand ? EffectiveBrandGap(p) : EffectiveClockGap(p);
            IDWriteTextLayout* note = makeCaptionLayout(
                L"Side is the end of the strip it sits on. Gap is the space between it and the content.");
            InsCardRowSpec rows[3];
            int n = 0;
            const int rSide = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
            const int rGap  = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            const int rNote = note ? n : -1;
            if (note) rows[n++] = {InsCardRow::Caption, captionHeight(note)};
            addCard(/*open=*/true, /*hasSwitch=*/false, rows, n, false,
                    [=, &th](const InsCardLayout& L) {
                drawCardFrame(L, /*open=*/true);
                drawCardHeader(L, L"chrome.place", L"PLACE", /*collapsible=*/false,
                               /*defaultCollapsed=*/false, nullptr);
                drawLabelAt(L.rows[rSide].label, L"Side");
                const InsSegmentChoice ends[2] = {
                    {L"Left end",  InspectorFieldId::WidgetSide, 1,
                     side == WidgetSide::Left,  InspectorWidgetKind::Segment},
                    {L"Right end", InspectorFieldId::WidgetSide, 2,
                     side == WidgetSide::Right, InspectorWidgetKind::Segment},
                };
                drawSegmentsAt(L.rows[rSide].value, ends, 2, chromeKey);
                drawEditableNumFieldAt(L.rows[rGap].label, L.rows[rGap].value, L"Gap",
                                       InspectorFieldId::WidgetGap, true, gap, chromeKey,
                                       L" px");
                if (note) {
                    drawCaptionAt(note, L.rows[rNote].row, rationaleColor());
                    note->Release();
                }
            });
        };

        // OVERLAY, SHADOW and FADE, the same cards a zone shows (addEffectCards).
        const InsEffectItem widgetItem = {
            chromeKey, nullptr,
            isBrand ? L"the brand's" : L"the clock's",
            isBrand ? L"the brand"   : L"the clock",
            isBrand ? L"chrome.brand.overlay" : L"chrome.clock.overlay",
            isBrand ? L"chrome.brand.shadow"  : L"chrome.clock.shadow",
            isBrand ? L"chrome.brand.fade"    : L"chrome.clock.fade",
        };

        if (!isBrand) {
            // FORMAT: 12-hour / 24-hour (clock_chrome.hours) and Seconds (clock_chrome.seconds).
            {
                const wchar_t* key = L"chrome.clock.format";
                const int  hours   = p.clockChrome.hours;
                const bool seconds = p.clockChrome.seconds;
                const bool open    = !InspectorIsCollapsed(key, /*defaultCollapsed=*/false);
                wchar_t summary[48];
                _snwprintf_s(summary, _TRUNCATE, L"%ls · %ls",
                             hours == 24 ? L"24-hour" : L"12-hour",
                             seconds ? L"seconds" : L"no seconds");
                InsCardRowSpec rows[2];
                int n = 0;
                if (open) {
                    rows[n++] = {InsCardRow::Field, kInsSegmentRowH};    // 12 / 24
                    rows[n++] = {InsCardRow::Field, kInspectorFieldH};   // Seconds
                }
                addCard(open, /*hasSwitch=*/false, rows, n, false,
                        [=, &th](const InsCardLayout& L) {
                    drawCardFrame(L, open);
                    drawCardHeader(L, key, L"FORMAT", /*collapsible=*/true,
                                   /*defaultCollapsed=*/false, summary);
                    if (!open) return;
                    drawLabelAt(L.rows[0].label, L"Hours");
                    const InsSegmentChoice fmt[2] = {
                        {L"12-hour", InspectorFieldId::ClockHours, 12, hours != 24,
                         InspectorWidgetKind::Segment},
                        {L"24-hour", InspectorFieldId::ClockHours, 24, hours == 24,
                         InspectorWidgetKind::Segment},
                    };
                    drawSegmentsAt(L.rows[0].value, fmt, 2, kClockKey);
                    // Seconds: a switch at the start of the control track; a click sets the
                    // other state (cmd 2 = on, 1 = off).
                    drawLabelAt(L.rows[1].label, L"Seconds");
                    const D2D1_RECT_F vr = L.rows[1].value;
                    const float sy = 0.5f * (vr.top + vr.bottom) - 0.5f * EditorSize::switchHeight;
                    const D2D1_RECT_F sw = {vr.left, sy, vr.left + EditorSize::switchWidth,
                                            sy + EditorSize::switchHeight};
                    Editor_DrawSwitch(sw, seconds ? 1.0f : 0.0f, fade, th);
                    InspectorFieldHit hit{sw, InspectorFieldId::ClockSeconds,
                                          InspectorWidgetKind::Segment, g_activeProfileIdx,
                                          kClockKey, std::wstring(seconds ? L"on" : L"off")};
                    hit.gradAux = seconds ? 1 : 2;
                    s_fieldHits.push_back(hit);
                    InspectorTraceFieldRect(InspectorFieldId::ClockSeconds, sw,
                                            g_activeProfileIdx, kClockKey);
                });
            }

            addPlaceCard();

            // TEXT: Size and Weight (typography.roles.clock) and Text color (the clock item's
            // color; colors.json clock.color when unset), all this layout's. No font picker:
            // the font is the layout's typography.family, which the brand and badges share;
            // the line says where it is set (the layout file; the editor has no control for it).
            {
                const FontRole role = p.typography.clock;
                const ColorSpec textColor = ClockTextColorFor(p.clockChrome);
                const std::wstring fontLine =
                    L"Font: " + p.typography.family +
                    L", shared with the brand and badges. To change it, edit \"family\" under"
                    L" \"typography\" in the layout file.";
                InspectorTraceCardText(L"chrome.clock.text", L"", fontLine.c_str());
                const wchar_t* noteText = L"Size, weight and text color are for this layout.";
                InspectorTraceCardText(L"chrome.clock.text", L"", noteText);
                IDWriteTextLayout* font = makeCaptionLayout(fontLine.c_str());
                IDWriteTextLayout* note = makeCaptionLayout(noteText);
                InsCardRowSpec rows[6];
                int n = 0;
                rows[n++] = {InsCardRow::Field, kInspectorFieldH};   // Size
                rows[n++] = {InsCardRow::Field, kInspectorFieldH};   // Weight
                rows[n++] = {InsCardRow::Field, kInspectorFieldH};   // Text color
                const int rApply = n;
                rows[n++] = {InsCardRow::Full, EditorSize::controlHeight};   // Apply to all layouts
                const int rFont = font ? n : -1;
                if (font) rows[n++] = {InsCardRow::Caption, captionHeight(font)};
                const int rNote = note ? n : -1;
                if (note) rows[n++] = {InsCardRow::Caption, captionHeight(note)};
                addCard(/*open=*/true, /*hasSwitch=*/false, rows, n, false,
                        [=, &th](const InsCardLayout& L) {
                    drawCardFrame(L, /*open=*/true);
                    drawCardHeader(L, L"chrome.clock.text", L"TEXT", /*collapsible=*/false,
                                   /*defaultCollapsed=*/false, nullptr);
                    drawEditableNumFieldAt(L.rows[0].label, L.rows[0].value, L"Size",
                                           InspectorFieldId::ClockTextSize, true, role.size,
                                           kClockKey, L" px");
                    const wchar_t* weight = ClockWeightLabel(role.weight);
                    drawMenuAt(L.rows[1].label, L.rows[1].value, L"Weight",
                               InspectorFieldId::ClockTextWeight, InspectorWidgetKind::Dropdown,
                               weight, /*muted=*/false, std::wstring(weight), kClockKey);
                    drawColorWellAt(L.rows[2], L"Text color", InspectorFieldId::ClockTextColor,
                                    textColor, kClockKey);
                    InspectorDrawApplyAllPill(L.rows[rApply].row, /*brand=*/false, th, fade);
                    if (font) {
                        drawCaptionAt(font, L.rows[rFont].row, rationaleColor());
                        font->Release();
                    }
                    if (note) {
                        drawCaptionAt(note, L.rows[rNote].row, rationaleColor());
                        note->Release();
                    }
                });
            }

            addEffectCards(widgetItem);

            // BACKGROUND: this layout's clock background (effects.regions.clock.background),
            // the brand's card: the zone gradient editor and Edge fade. Its text color is in
            // the TEXT card above.
            {
                const auto& m = ActiveEffectsConfig().regionBackgrounds;
                auto it = m.find(kClockKey);
                const RegionBackground* bg = (it != m.end()) ? &it->second : nullptr;
                effectCard(InspectorEffectsRegion::Background, L"chrome.clock.background",
                           L"BACKGROUND", L"For this layout only. When off, the strip shows behind the clock."
                                          L" Edge fade blends it into the strip; the time stays whole."
                                          L" The Overlay card draws over this color.",
                           InspectorFieldId::BackgroundEnabled, bg ? &bg->gradient : nullptr,
                           bg != nullptr, bg && bg->enabled, nullptr,
                           /*defaultCollapsed=*/false, kClockKey, bg);
            }
        }

        if (isBrand) {
            const std::wstring logoPath = p.brandChrome.image.path;
            IDWriteTextLayout* note = makeCaptionLayout(L"PNG or SVG, or drop a file on the brand.");
            InsCardRowSpec rows[3];
            int n = 0;
            rows[n++] = {InsCardRow::Field, kInspectorFieldH};          // File
            rows[n++] = {InsCardRow::Full,  EditorSize::controlHeight}; // the two pills
            const int rNote = note ? n : -1;
            if (note) rows[n++] = {InsCardRow::Caption, captionHeight(note)};
            addCard(/*open=*/true, /*hasSwitch=*/false, rows, n, false,
                    [=, &th](const InsCardLayout& L) {
                drawCardFrame(L, /*open=*/true);
                drawCardHeader(L, L"chrome.logo", L"LOGO", /*collapsible=*/false,
                               /*defaultCollapsed=*/false, nullptr);
                const size_t slash = logoPath.find_last_of(L"/\\");
                const wchar_t* fileName =
                    logoPath.empty() ? L"No logo"
                                     : logoPath.c_str() + (slash == std::wstring::npos ? 0 : slash + 1);
                drawKeyValAt(L.rows[0].label, L.rows[0].value, L"File", fileName);

                // Two pills on one row, each as wide as its word plus padding.
                const D2D1_RECT_F& pr = L.rows[1].row;
                const float pillH = EditorSize::controlHeight;
                const float padX  = EditorSpacing::s16;
                auto pillWidth = [&](const wchar_t* label) -> float {
                    float textW = 0.0f;
                    IDWriteTextLayout* tl = nullptr;
                    if (g_dw && g_fmtPillCenter &&
                        SUCCEEDED(g_dw->CreateTextLayout(label, (UINT32)wcslen(label),
                                                         g_fmtPillCenter, cxW, pillH, &tl)) && tl)
                    {
                        DWRITE_TEXT_METRICS m{};
                        tl->GetMetrics(&m);
                        textW = m.width;
                        tl->Release();
                    }
                    return std::ceil(textW) + 2.0f * padX;
                };
                struct LogoPill {
                    const wchar_t*   label;
                    const wchar_t*   traceLabel;   // plain ASCII for the test trace
                    InspectorFieldId field;
                    bool             primary;
                    bool             enabled;
                };
                const LogoPill pills[] = {
                    { L"Replace logo…", L"Replace logo...", InspectorFieldId::LogoReplace, true,  true },
                    { L"Remove",        L"Remove",     InspectorFieldId::LogoRemove,  false, !logoPath.empty() },
                };
                float pillX = pr.left;
                for (const LogoPill& lpill : pills) {
                    const D2D1_RECT_F r = {pillX, pr.top, pillX + pillWidth(lpill.label), pr.top + pillH};
                    PillBackgroundSpec spec = { r, Editor_PillRadius(r), PillVariant::Glass,
                                                /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
                    spec.glassPrimary = lpill.primary;
                    const PillBackgroundState st = { 0.0f, false, !lpill.enabled, fade };
                    Editor_PillButton_DrawBackground(spec, st, th);
                    g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, st, th));
                    g_rt->DrawTextW(lpill.label, (UINT32)wcslen(lpill.label), g_fmtPillCenter, r,
                                    g_dynBrush);
                    if (lpill.enabled) {
                        s_fieldHits.push_back({ r, lpill.field, InspectorWidgetKind::ChromeButton,
                                                g_activeProfileIdx, kBrandKey, std::wstring{} });
                    }
                    InspectorTraceButton(lpill.traceLabel, r);
                    pillX = r.right + EditorSemantic::gapTight;
                }
                if (note) {
                    drawCaptionAt(note, L.rows[rNote].row, rationaleColor());
                    note->Release();
                }
            });

            // TEXT: Text (brand_chrome.text; shown when there is no logo), Text color (a
            // swatch and its hex; opens the color picker; the brand item's color, this
            // layout's; colors.json brand.color when unset).
            {
                const std::wstring brandText = p.brandChrome.text;
                const bool hasLogo = !p.brandChrome.image.path.empty();
                const ColorSpec textColor = BrandTextColorFor(p.brandChrome);
                const wchar_t* noteText =
                    hasLogo ? L"The text shows when there is no logo. Text color is for this layout."
                            : L"Text color is for this layout.";
                InspectorTraceCardText(L"chrome.text", L"", noteText);
                IDWriteTextLayout* note = makeCaptionLayout(noteText);
                InsCardRowSpec rows[4];
                int n = 0;
                rows[n++] = {InsCardRow::Field, kInspectorFieldH};   // Text
                rows[n++] = {InsCardRow::Field, kInspectorFieldH};   // Text color
                const int rApply = n;
                rows[n++] = {InsCardRow::Full, EditorSize::controlHeight};   // Apply to all layouts
                const int rNote = note ? n : -1;
                if (note) rows[n++] = {InsCardRow::Caption, captionHeight(note)};
                addCard(/*open=*/true, /*hasSwitch=*/false, rows, n, false,
                        [=, &th](const InsCardLayout& L) {
                    drawCardFrame(L, /*open=*/true);
                    drawCardHeader(L, L"chrome.text", L"TEXT", /*collapsible=*/false,
                                   /*defaultCollapsed=*/false, nullptr);
                    drawEditableTextFieldAt(L.rows[0].label, L.rows[0].value, L"Text",
                                            InspectorFieldId::BrandText, brandText,
                                            kDefaultBrandText, kBrandKey);
                    drawColorWellAt(L.rows[1], L"Text color", InspectorFieldId::BrandTextColor,
                                    textColor, kBrandKey);
                    InspectorDrawApplyAllPill(L.rows[rApply].row, /*brand=*/true, th, fade);
                    if (note) {
                        drawCaptionAt(note, L.rows[rNote].row, rationaleColor());
                        note->Release();
                    }
                });
            }

            addPlaceCard();
            addEffectCards(widgetItem);

            // BACKGROUND: this layout's brand background, the zone gradient editor.
            {
                const auto& m = ActiveEffectsConfig().regionBackgrounds;
                auto it = m.find(kBrandKey);
                const RegionBackground* bg = (it != m.end()) ? &it->second : nullptr;
                effectCard(InspectorEffectsRegion::Background, L"chrome.brand.background",
                           L"BACKGROUND", L"For this layout only. When off, the brand uses the color shared by all layouts."
                                          L" Edge fade blends it into the strip; the text stays whole.",
                           InspectorFieldId::BackgroundEnabled, bg ? &bg->gradient : nullptr,
                           bg != nullptr, bg && bg->enabled, nullptr,
                           /*defaultCollapsed=*/false, kBrandKey, bg);
            }
        }
    }

    // ── The selected zone or container's cards (nothing more with nothing selected: the
    //    title says "No zone selected." and how to select). ──
    if (hasSel) {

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
    // Developer view only (2c step 7): the panel title says the kind in plain words.
    if (g_developerView) {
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

        // Flow: badges left to right at their measured widths, wrapping at the card's inner
        // width; the row is as tall as the lines it takes.
        InspectorBadgeKind kinds[kMaxBadgesPerNode];
        const int kindCount = InspectorComputeNodeBadges(g_editorSelectIdx, p.debugRects, kinds);
        float widths[kMaxBadgesPerNode] = {};
        for (int i = 0; i < kindCount; ++i) widths[i] = measureBadgeW(kinds[i]);
        const float flowW = std::max(0.0f, cxW - 2.0f * EditorSpacing::s12);   // card padding
        auto flow = [=](float x0, float y0, auto&& place) -> float {
            float bx = x0, by = y0;
            bool firstOnRow = true;
            for (int i = 0; i < kindCount; ++i) {
                const float bw = widths[i];
                if (bw <= 0.0f) continue;
                const float advance = firstOnRow ? bw : (kBadgeGap + bw);
                if (!firstOnRow && bx + advance > x0 + flowW) {
                    by += kBadgeHeight + kBadgeRowGap;
                    bx  = x0;
                    firstOnRow = true;
                }
                const float drawX = firstOnRow ? bx : (bx + kBadgeGap);
                place(drawX, by, bw, kinds[i]);
                bx = drawX + bw;
                firstOnRow = false;
            }
            return by + kBadgeHeight - y0;
        };
        const float flowH = kindCount > 0 ? flow(0.0f, 0.0f, [](float, float, float,
                                                               InspectorBadgeKind) {})
                                          : 0.0f;
        const InsCardRowSpec rows[1] = {{InsCardRow::Full, flowH}};
        addCard(/*open=*/true, /*hasSwitch=*/false, rows, kindCount > 0 ? 1 : 0, false,
                [=, &th](const InsCardLayout& L) {
            drawCardFrame(L, /*open=*/true);
            drawCardHeader(L, InspectorSectionKeys::kType, L"KIND", /*collapsible=*/false,
                           /*defaultCollapsed=*/false, nullptr);
            if (kindCount > 0)
                flow(L.rows[0].row.left, L.rows[0].row.top,
                     [&](float x, float y, float w, InspectorBadgeKind k) { drawBadge(x, y, w, k); });
        });
    }   // g_developerView

    // ── IDENTITY ── (leaf-only, OPEN by default; EDITABLE in 5b-2)
    // role + id text fields. Renaming role triggers the inline warning
    // below the field at edit time; commit-time collision check (scoped to
    // the active profile) rejects any rename that would produce a duplicate
    // effective key in p.zones.
    //
    // 2c step 7: a NAME card. "Name" is the role (what content matches against), with the
    // caption "Content with this name shows here." under it. "ID" (placeholder "Same as
    // name") shows only in Developer view. Not collapsible. Section key unchanged.
    if (zc) {
        IDWriteTextLayout* caption = makeCaptionLayout(L"Content with this name shows here.");
        InsCardRowSpec rows[3];
        int n = 0;
        const int rName = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH};
        const int rNote = caption ? n : -1;
        if (caption) rows[n++] = {InsCardRow::Caption, captionHeight(caption)};
        const int rId = g_developerView ? n : -1;
        if (g_developerView) rows[n++] = {InsCardRow::Field, kInspectorFieldH};
        addCard(/*open=*/true, /*hasSwitch=*/false, rows, n, false,
                [=, &th, &p, &sd](const InsCardLayout& L) mutable {
        drawCardFrame(L, /*open=*/true);
        drawCardHeader(L, InspectorSectionKeys::kIdentity, L"NAME",
                       /*collapsible=*/false, /*defaultCollapsed=*/false, nullptr);
        drawEditableTextFieldAt(L.rows[rName].label, L.rows[rName].value, L"Name",
                                InspectorFieldId::RoleId, zc->role, L"No name", sd.zoneId);
        if (rNote >= 0) drawCaptionAt(caption, L.rows[rNote].row, rationaleColor());
        if (rId >= 0)
            drawEditableTextFieldAt(L.rows[rId].label, L.rows[rId].value, L"ID",
                                    InspectorFieldId::ZoneId, zc->id, L"Same as name",
                                    sd.zoneId);
        if (caption) caption->Release();
        });
    }

    // ── ARRANGE ── (card; containers and the strip, format 2 step 4; open by default):
    // Direction Across / Stacked, then Gap and Padding, each a typed number with six quick
    // values under it (kArrangeQuickPx). A flip changes only the direction; every item keeps
    // its own Width and Height (Editor_SetContainerDirection). Grids keep their GRID card.
    if (sd.isContainer && sd.type != LayoutType::Grid) {
        const ProfileLayout* apl = sd.editChild ? sd.editChild->nested.get() : sd.editParent;
        if (apl) {
            static constexpr int kArrangeQuickPx[] = {0, 4, 8, 12, 16, 24};
            static constexpr const wchar_t* kArrangeQuickLabel[] = {L"0", L"4", L"8", L"12", L"16", L"24"};
            constexpr int kQuickCount = (int)(sizeof(kArrangeQuickPx) / sizeof(kArrangeQuickPx[0]));
            const int  gap     = Editor_Structure_MainGap(*apl);
            int        pad     = 0;
            const bool padSame = Editor_Structure_UniformPadding(*apl, &pad);
            const bool across  = apl->type != LayoutType::Column;
            wchar_t summary[64];
            _snwprintf_s(summary, _TRUNCATE, L"%ls · gap %d", across ? L"Across" : L"Stacked", gap);
            const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kArrange,
                                                    /*defaultCollapsed=*/false);
            InsCardRowSpec rows[5];
            int n = 0;
            const int rDir  = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
            const int rGap  = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            const int rGapQ = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
            const int rPad  = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            const int rPadQ = n; rows[n++] = {InsCardRow::Field, kInsSegmentRowH};
            addCard(open, /*hasSwitch=*/false, rows, n, false,
                    [=, &th](const InsCardLayout& L) mutable {
                drawCardFrame(L, open);
                drawCardHeader(L, InspectorSectionKeys::kArrange, L"ARRANGE",
                               /*collapsible=*/true, /*defaultCollapsed=*/false, summary);
                if (!open) return;
                const std::wstring none;
                drawLabelAt(L.rows[rDir].label, L"Direction");
                const InsSegmentChoice dir[2] = {
                    {L"Across",  InspectorFieldId::ContainerDirection, 1, across,  InspectorWidgetKind::Segment},
                    {L"Stacked", InspectorFieldId::ContainerDirection, 2, !across, InspectorWidgetKind::Segment},
                };
                drawSegmentsAt(L.rows[rDir].value, dir, 2, none);
                auto quick = [&](int r, InspectorFieldId f, int value, bool known) {
                    InsSegmentChoice q[kQuickCount];
                    for (int i = 0; i < kQuickCount; ++i)
                        q[i] = {kArrangeQuickLabel[i], f, kArrangeQuickPx[i],
                                known && value == kArrangeQuickPx[i], InspectorWidgetKind::Segment};
                    drawSegmentsAt(L.rows[r].value, q, kQuickCount, none);
                };
                drawEditableNumFieldAt(L.rows[rGap].label, L.rows[rGap].value, L"Gap",
                                       InspectorFieldId::ContainerGap, true, (float)gap, none, L" px");
                quick(rGapQ, InspectorFieldId::ContainerGapQuick, gap, true);
                drawEditableNumFieldAt(L.rows[rPad].label, L.rows[rPad].value, L"Padding",
                                       InspectorFieldId::ContainerPadding, true, (float)pad, none,
                                       L" px");
                quick(rPadQ, InspectorFieldId::ContainerPadQuick, pad, padSame);
            });
        }
    }

    // ── SIZE ── (addSizeCard; key kGeometry so the open / closed state carries over).
    // Zones, containers and the strip. A manual-coord zone (no layout entry) shows its numbers
    // alone, read only. Position is solved by the layout and never authored.
    {
        const bool isRootContainer = sd.isContainer && !sd.editChild;
        const LayoutType pt = sd.editParent ? sd.editParent->type : LayoutType::Unset;
        SizeCardSpec S;
        S.key       = sd.zoneId;
        S.which     = isRootContainer ? L"strip" : sd.isContainer ? L"container" : L"zone";
        S.isStrip   = isRootContainer;
        S.nowW      = sd.outerW;
        S.nowH      = sd.outerH;
        S.editable  = sd.editChild != nullptr || isRootContainer;
        if (isRootContainer) {
            S.kindShown = true;
            S.fillW     = p.containerWidth  <= 0.0f;
            S.fillH     = p.containerHeight <= 0.0f;
        } else {
            S.kindShown = sd.editChild &&
                (pt == LayoutType::Row || pt == LayoutType::Column || pt == LayoutType::Grid);
            S.fillW = S.kindShown && InspectorAxisIsFill(*sd.editChild, pt, true);
            S.fillH = S.kindShown && InspectorAxisIsFill(*sd.editChild, pt, false);
            if (S.kindShown && IsLinearLayout(pt) && MainIsFill(*sd.editChild, pt)) {
                S.share      = MainSize(*sd.editChild, pt).value;
                S.shareShown = g_developerView || S.share != 1.0f;
            }
        }
        // Free room: the container's own, else (an item) its container's.
        if (sd.isContainer) {
            S.freePx  = Editor_Size_FreePx(p, g_editorSelectIdx);
            S.freeOwn = S.freePx > 0;
        }
        if (!S.freeOwn && sd.parentIdx >= 0) {
            S.freePx    = Editor_Size_FreePx(p, sd.parentIdx);
            S.freeWhere = sd.parentIdx == 0 ? L"the strip" : L"its container";
        }
        S.note = InspectorSizeNoteFor(S.nowW, S.nowH, S.kindShown && S.fillW,
                                      S.kindShown && S.fillH);
        const bool padded = sd.outerX != sd.innerX || sd.outerY != sd.innerY ||
                            sd.outerW != sd.innerW || sd.outerH != sd.innerH;
        S.innerShown = g_developerView && padded;
        S.innerW     = sd.innerW;
        S.innerH     = sd.innerH;
        S.gridCol    = sd.gridCol;
        S.gridRow    = sd.gridRow;
        S.colSpan    = sd.colSpan;
        S.rowSpan    = sd.rowSpan;
        if (sd.editChild) S.margin = Editor_Side_MarginText(sd.editChild->margin);
        addSizeCard(S);
    }

    // ── GRID ── (container-only, gated on sd.type == LayoutType::Grid)
    //
    // Grid container configurator: a card (2c step 8). The 12×10 dot matrix previews on
    // hover and picks rows × columns on click. Collapsible; OPEN by default.
    if (sd.isContainer && sd.type == LayoutType::Grid) {
        constexpr float kGridHintSlotH       = 18.0f;
        constexpr int   kMatrixMaxCols = 12;
        constexpr int   kMatrixMaxRows = 10;
        constexpr float kDotSize       = 14.0f;
        constexpr float kDotGap        = 3.0f;
        constexpr float kDotRadius     = 3.0f;
        const float matrixW = kMatrixMaxCols * kDotSize + (kMatrixMaxCols - 1) * kDotGap;
        const float matrixH = kMatrixMaxRows * kDotSize + (kMatrixMaxRows - 1) * kDotGap;

        ProfileLayout* gridPL = sd.editChild ? sd.editChild->nested.get() : sd.editParent;
        const bool haveGrid = gridPL && gridPL->type == LayoutType::Grid;
        const int gRows = haveGrid ? gridPL->rows      : 0;
        const int gCols = haveGrid ? gridPL->columns   : 0;
        const int gRG   = haveGrid ? gridPL->rowGap    : 0;
        const int gCG   = haveGrid ? gridPL->columnGap : 0;

        // Draws one line of text at `at`, tabular figures, `w` wide and `h` tall.
        auto drawGridText = [&](const wchar_t* text, IDWriteTextFormat* fmt, D2D1_POINT_2F at,
                                float w, float h, const D2D1_COLOR_F& col, bool noWrap) {
            if (!g_dw || !fmt) return;
            IDWriteTextLayout* tl = nullptr;
            const UINT32 len = (UINT32)wcslen(text);
            if (FAILED(g_dw->CreateTextLayout(text, len, fmt, w, h, &tl)) || !tl) return;
            if (g_typoTnum && !noWrap) tl->SetTypography(g_typoTnum, DWRITE_TEXT_RANGE{0, len});
            if (noWrap) {
                tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                tl->SetMaxWidth(w);
                tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
            g_dynBrush->SetColor(alphaScale(col, fade));
            g_rt->DrawTextLayout(at, tl, g_dynBrush);
            tl->Release();
        };
        // The refuse hint ("Max 12 columns"), in container coral, only for this grid.
        // The two below run from the card's painter, after this block has ended: they hold
        // copies, never references to its locals.
        auto drawGridHint = [=, &th, &sd](const D2D1_RECT_F& r) {
            const bool hintMatches = s_refuseHint.active &&
                                     s_refuseHint.profileIdx == g_activeProfileIdx &&
                                     s_refuseHint.zoneId == sd.zoneId &&
                                     !s_refuseHint.text.empty();
            if (!hintMatches) return;
            drawGridText(s_refuseHint.text.c_str(), g_fmtInspectorCaption, {r.left, r.top},
                         r.right - r.left, kGridHintSlotH,
                         kBadgeStyles[(int)InspectorBadgeKind::Container].border, true);
        };
        // The dot matrix at (matrixX, matrixY); publishes s_matrixHit and its trace.
        auto drawGridMatrix = [=, &th](float matrixX, float matrixY) {
            s_matrixHit.present     = true;
            s_matrixHit.rect        = {matrixX, matrixY, matrixX + matrixW, matrixY + matrixH};
            s_matrixHit.originX     = matrixX;
            s_matrixHit.originY     = matrixY;
            s_matrixHit.dotPitchX   = kDotSize + kDotGap;
            s_matrixHit.dotPitchY   = kDotSize + kDotGap;
            s_matrixHit.maxCols     = kMatrixMaxCols;
            s_matrixHit.maxRows     = kMatrixMaxRows;
            s_matrixHit.profileIdx  = g_activeProfileIdx;
            s_matrixHit.rectIdx     = g_editorSelectIdx;
            if (Editor_InspectorTraceEnabled()) {
                wchar_t tb[256];
                swprintf_s(tb,
                    L"[inspector] matrix-rect profile=%d x=%d y=%d w=%d h=%d "
                    L"pitchX=%d pitchY=%d maxCols=%d maxRows=%d\n",
                    g_activeProfileIdx, (int)matrixX, (int)matrixY,
                    (int)matrixW, (int)matrixH,
                    (int)(kDotSize + kDotGap), (int)(kDotSize + kDotGap),
                    kMatrixMaxCols, kMatrixMaxRows);
                Editor_InspectorTraceFrameLine(tb);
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
            // SetEndPoint. Flipped vs the field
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
            if (hoverActive) Editor_KeepAnimating();   // the hover breath moves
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

        };

        // A card (2c step 8): Rows, Columns, Row gap, Column gap as form rows (the icon pills
        // keep their prefix slot, so typing, the caret and scrubbing are unchanged), the gaps
        // in words, the refuse-hint slot (always reserved, so the matrix never moves) and the
        // matrix, centered. Closed, the header reads "2 × 2 · 6 px gaps".
        const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kGrid, false);
        wchar_t summary[64], gapsText[96];
        if (gRG == gCG) _snwprintf_s(summary, _TRUNCATE, L"%d × %d · %d px gaps", gRows, gCols, gRG);
        else _snwprintf_s(summary, _TRUNCATE, L"%d × %d · %d / %d px gaps", gRows, gCols, gRG, gCG);
        _snwprintf_s(gapsText, _TRUNCATE, L"%d px between rows · %d px between columns", gRG, gCG);
        IDWriteTextLayout* gapsCap = (open && haveGrid) ? makeCaptionLayout(gapsText) : nullptr;
        enum { rRows, rCols, rRowGap, rColGap, rGaps, rHint, rMatrix, rCount };
        InsCardRowSpec rows[rCount] = {
            {InsCardRow::Field,   kInspectorFieldH},
            {InsCardRow::Field,   kInspectorFieldH},
            {InsCardRow::Field,   kInspectorFieldH},
            {InsCardRow::Field,   kInspectorFieldH},
            {InsCardRow::Caption, gapsCap ? captionHeight(gapsCap) : 0.0f},
            {InsCardRow::Full,    kGridHintSlotH},
            {InsCardRow::Full,    matrixH},
        };
        addCard(open, /*hasSwitch=*/false, rows, haveGrid ? rCount : 0, false,
                [=, &th, &p, &sd](const InsCardLayout& L) mutable {
        drawCardFrame(L, open);
        drawCardHeader(L, InspectorSectionKeys::kGrid, L"GRID", /*collapsible=*/true,
                       /*defaultCollapsed=*/false, haveGrid ? summary : nullptr);
        if (open && haveGrid) {
            auto numRow = [&](int r, const wchar_t* label, const wchar_t* glyph,
                              InspectorFieldId f, int v, const wchar_t* icon) {
                drawLabelAt(L.rows[r].label, label);
                drawEditableNumFieldPrefix(glyph, f, true, (float)v, L.rows[r].value,
                                           sd.zoneId, icon, nullptr);
            };
            numRow(rRows,   L"Rows",       L"R", InspectorFieldId::GridRows,   gRows,
                   L"rows-2.svg");
            numRow(rCols,   L"Columns",    L"C", InspectorFieldId::GridCols,   gCols,
                   L"columns-2.svg");
            numRow(rRowGap, L"Row gap",    L"r", InspectorFieldId::GridRowGap, gRG,
                   L"between-horizontal-start.svg");
            numRow(rColGap, L"Column gap", L"c", InspectorFieldId::GridColGap, gCG,
                   L"between-vertical-start.svg");
            if (gapsCap) drawCaptionAt(gapsCap, L.rows[rGaps].row, rationaleColor());
            drawGridHint(L.rows[rHint].row);
            const D2D1_RECT_F& m = L.rows[rMatrix].row;
            drawGridMatrix(m.left + std::max(0.0f, (m.right - m.left - matrixW) * 0.5f), m.top);
        }
        if (gapsCap) gapsCap->Release();
        });
    }

    // ── STRIP ── (card; the strip only, after GRID for the grid fixtures): Clear strip, which
    // empties the strip in one undo step and keeps its size (Editor_ClearStrip). Dimmed, with
    // a note, when there is nothing to clear. The strip's Width and Height are on its SIZE
    // card, as every item's are.
    if (sd.isContainer && !sd.editChild) {
        const bool canClear = !Editor_Structure_StripIsEmpty(p);
        IDWriteTextLayout* note = canClear ? nullptr : makeCaptionLayout(L"Nothing to clear yet.");
        InsCardRowSpec rows[2];
        int n = 0;
        rows[n++] = {InsCardRow::Full, EditorSize::controlHeight};
        const int rNote = note ? n : -1;
        if (note) rows[n++] = {InsCardRow::Caption, captionHeight(note)};
        addCard(/*open=*/true, /*hasSwitch=*/false, rows, n, false,
                [=, &th](const InsCardLayout& L) {
            drawCardFrame(L, /*open=*/true);
            drawCardHeader(L, L"strip", L"STRIP", /*collapsible=*/false,
                           /*defaultCollapsed=*/false, nullptr);
            static const wchar_t kLabel[] = L"Clear strip";
            const D2D1_RECT_F& pr = L.rows[0].row;
            // The label's width, measured again only when the pill format changes.
            static IDWriteTextFormat* s_measuredFmt = nullptr;
            static float              s_textW       = 0.0f;
            if (s_measuredFmt != g_fmtPillCenter) {
                s_measuredFmt = g_fmtPillCenter;
                s_textW = 0.0f;
                IDWriteTextLayout* tl = nullptr;
                if (g_dw && g_fmtPillCenter &&
                    SUCCEEDED(g_dw->CreateTextLayout(kLabel, (UINT32)wcslen(kLabel), g_fmtPillCenter,
                                                     cxW, EditorSize::controlHeight, &tl)) && tl) {
                    DWRITE_TEXT_METRICS m{};
                    tl->GetMetrics(&m);
                    s_textW = m.width;
                    tl->Release();
                }
            }
            const float textW = s_textW;
            const D2D1_RECT_F r = {pr.left, pr.top,
                                   pr.left + std::ceil(textW) + 2.0f * EditorSpacing::s16,
                                   pr.top + EditorSize::controlHeight};
            PillBackgroundSpec spec = { r, Editor_PillRadius(r), PillVariant::Glass,
                                        /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
            const PillBackgroundState st = { 0.0f, false, !canClear, fade };
            Editor_PillButton_DrawBackground(spec, st, th);
            g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, st, th));
            g_rt->DrawTextW(kLabel, (UINT32)wcslen(kLabel), g_fmtPillCenter, r, g_dynBrush);
            if (canClear)
                s_fieldHits.push_back({ r, InspectorFieldId::ClearStrip, InspectorWidgetKind::ChromeButton,
                                        g_activeProfileIdx, std::wstring{}, std::wstring{} });
            InspectorTraceButton(canClear ? L"Clear strip" : L"Clear strip (off)", r);
            if (note) {
                drawCaptionAt(note, L.rows[rNote].row, rationaleColor());
                note->Release();
            }
        });
    }

    // ── TYPE ── (leaf zones; card, 2c step 4). Font / Weight / Style / Size; file keys
    // font_family / font_weight / font_style / font_size unchanged. A field with no value of
    // the zone's own shows what the zone gets instead, the way the renderer resolves it
    // (ComputeOneZoneMetrics: the profile's typography family and carousel role), with
    // "(default)"; its menu's first item is "Default". Closed by default, summary
    // "Geist · Black · 26 px". The section key stays kTypography (kType is the badge row).
    if (zc) {
        const Typography& T = ActiveTypography();
        const std::wstring& famShown = zc->fontFamily.empty() ? T.family : zc->fontFamily;
        const DWRITE_FONT_WEIGHT wShown = (int)zc->fontWeight != 0 ? zc->fontWeight
                                                                   : T.carousel.weight;
        const bool italicShown = zc->fontItalic == 2 ||
                                 (zc->fontItalic == 0 &&
                                  T.carousel.style == DWRITE_FONT_STYLE_ITALIC);
        const float sizeShown = zc->fontSize > 0.0f ? zc->fontSize : T.carousel.size;
        wchar_t num[32];
        InspectorFormatNumber(sizeShown, num, 32);
        wchar_t summary[128];
        _snwprintf_s(summary, _TRUNCATE, L"%ls · %ls%ls · %ls px", famShown.c_str(),
                     FontWeightDisplay(wShown), italicShown ? L" italic" : L"", num);

        // Polish #6: a family found in neither the bundled collection (Geist) nor the
        // installed fonts shows dimmed with an asterisk and a hover tip; both collections
        // are checked, as the renderer's resolution does.
        bool familyMissing = false;
        if (!zc->fontFamily.empty()) {
            UINT32 dummyIdx = 0;
            BOOL existsBundled = FALSE, existsSystem = FALSE;
            if (g_fontColl)
                (void)g_fontColl->FindFamilyName(zc->fontFamily.c_str(), &dummyIdx,
                                                 &existsBundled);
            if (!existsBundled && g_sysColl)
                (void)g_sysColl->FindFamilyName(zc->fontFamily.c_str(), &dummyIdx,
                                                &existsSystem);
            familyMissing = !(existsBundled || existsSystem);
        }

        const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kTypography,
                                                /*defaultCollapsed=*/true);
        InsCardRowSpec rows[4] = {
            {InsCardRow::Field, kInspectorFieldH},   // Font
            {InsCardRow::Field, kInspectorFieldH},   // Weight
            {InsCardRow::Field, kInspectorFieldH},   // Style
            {InsCardRow::Field, kInspectorFieldH},   // Size
        };
        addCard(open, /*hasSwitch=*/false, rows, 4, false,
                [=, &th, &p, &sd, &T, &famShown](const InsCardLayout& L) mutable {
        drawCardFrame(L, open);
        drawCardHeader(L, InspectorSectionKeys::kTypography, L"TYPE",
                       /*collapsible=*/true, /*defaultCollapsed=*/true, summary);
        if (open) {
            std::wstring famText;
            if (zc->fontFamily.empty())  famText = T.family + L" (default)";
            else if (familyMissing)      famText = zc->fontFamily + L"*";  // "Roboto*"
            else                         famText = zc->fontFamily;
            drawMenuAt(L.rows[0].label, L.rows[0].value, L"Font", InspectorFieldId::FontFamily,
                       InspectorWidgetKind::FontFamilyPicker, famText.c_str(),
                       zc->fontFamily.empty() || familyMissing, zc->fontFamily, sd.zoneId);
            s_lastFontRow.missing = familyMissing;
            s_lastFontRow.rect    = L.rows[0].value;

            std::wstring wText = (int)zc->fontWeight != 0
                ? std::wstring(FontWeightDisplay(zc->fontWeight))
                : std::wstring(FontWeightDisplay(T.carousel.weight)) + L" (default)";
            drawMenuAt(L.rows[1].label, L.rows[1].value, L"Weight", InspectorFieldId::FontWeight,
                       InspectorWidgetKind::Dropdown, wText.c_str(), (int)zc->fontWeight == 0,
                       FontWeightDisplay(zc->fontWeight), sd.zoneId);

            std::wstring sText = zc->fontItalic != 0
                ? std::wstring(FontItalicDisplay(zc->fontItalic))
                : std::wstring(T.carousel.style == DWRITE_FONT_STYLE_ITALIC ? L"Italic"
                                                                             : L"Regular")
                      + L" (default)";
            drawMenuAt(L.rows[2].label, L.rows[2].value, L"Style", InspectorFieldId::FontItalic,
                       InspectorWidgetKind::Dropdown, sText.c_str(), zc->fontItalic == 0,
                       FontItalicDisplay(zc->fontItalic), sd.zoneId);

            InspectorFormatNumber(T.carousel.size, num, 32);
            wchar_t inherited[48];
            _snwprintf_s(inherited, _TRUNCATE, L"%ls px (default)", num);
            drawEditableNullableNumFieldAt(L.rows[3].label, L.rows[3].value, L"Size",
                                           InspectorFieldId::FontSize, zc->fontSize, L" px",
                                           sd.zoneId, /*showPresetChevron=*/true, inherited);
        }
        });
    }

    // ── MOTION, EDGES, SYNC ── (leaf zones; cards, 2c step 3). Plain names on screen, the
    // file keys unchanged: layout_mode -> Motion, scroll_speed -> Speed, alignment -> Align;
    // mode / edges / fade_edges / fade_width -> Edges; sync_group -> Sync with. A row the
    // zone's settings make meaningless is hidden, not greyed. Cards sit s12 (gapStandard)
    // apart. Section keys are unchanged, so saved open / closed states carry over.
    if (zc) {
        wchar_t num[32];

        // MOTION: Motion (read only; making it editable stays deferred), Speed (scrolling
        // zones only), Align. Closed by default, with "Scroll · 120 px/s" / "Still".
        {
            const bool scrolls = zc->mode == ZoneMode::Ticker;
            const float speed  = InspectorEffectiveScrollSpeed(*zc);
            wchar_t summary[64];
            if (scrolls) {
                InspectorFormatNumber(speed, num, 32);
                _snwprintf_s(summary, _TRUNCATE, L"Scroll · %ls px/s", num);
            } else {
                wcscpy_s(summary, L"Still");
            }
            const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kBehavior,
                                                    /*defaultCollapsed=*/true);
            InsCardRowSpec rows[4];
            int n = 0;
            const int rMotion = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            const int rSpeed  = scrolls ? n : -1;
            if (scrolls) rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            // Align: label line, then three equal segments across the card.
            const int rAlignLabel = n; rows[n++] = {InsCardRow::Caption, kInspectorHeaderH};
            const int rAlign      = n; rows[n++] = {InsCardRow::Full, kInsSegmentRowH};
            addCard(open, /*hasSwitch=*/false, rows, n, false,
                    [=, &th, &p, &sd](const InsCardLayout& L) mutable {
            drawCardFrame(L, open);
            drawCardHeader(L, InspectorSectionKeys::kBehavior, L"MOTION",
                           /*collapsible=*/true, /*defaultCollapsed=*/true, summary);
            if (open) {
                drawLabelAt(L.rows[rMotion].label, L"Motion");
                drawValueAt(L.rows[rMotion].value, scrolls ? L"Scroll" : L"Still");
                if (rSpeed >= 0) {
                    InspectorFormatNumber(speed, num, 32);
                    wchar_t inherited[48];
                    _snwprintf_s(inherited, _TRUNCATE, L"%ls px/s (default)", num);
                    drawEditableNullableNumFieldAt(L.rows[rSpeed].label, L.rows[rSpeed].value,
                                                   L"Speed", InspectorFieldId::ScrollSpeed,
                                                   zc->scrollSpeed, L" px/s", sd.zoneId,
                                                   /*showPresetChevron=*/false, inherited);
                }
                drawLabelAt(L.rows[rAlignLabel].row, L"Align");
                const InsSegmentChoice align[3] = {
                    {L"Left",   InspectorFieldId::AlignmentDropdown, 1,
                     zc->hAlign == TextAlign::Left,   InspectorWidgetKind::Segment},
                    {L"Center", InspectorFieldId::AlignmentDropdown, 2,
                     zc->hAlign == TextAlign::Center, InspectorWidgetKind::Segment},
                    {L"Right",  InspectorFieldId::AlignmentDropdown, 3,
                     zc->hAlign == TextAlign::Right,  InspectorWidgetKind::Segment},
                };
                drawSegmentsAt(L.rows[rAlign].row, align, 3, sd.zoneId);
            }
            });
        }

        // EDGES: whether the zone's background and overlay stay inside it or extend past
        // it; then, only when they extend, which sides, then a Taper for the extending left /
        // right sides (render.fade_edges), then its width (render.fade_width) once one is on.
        // Closed by default.
        {
            const bool extends = zc->renderMode == RenderMode::Seamless;
            const Edges& e = zc->edges;
            const bool fadeL = e.left && e.fadeLeft, fadeR = e.right && e.fadeRight;
            wchar_t summary[64] = L"Inside the zone";
            if (extends) {
                std::wstring s;
                auto add = [&](bool on, const wchar_t* side) {
                    if (!on) return;
                    s += s.empty() ? L"Extends " : L", ";
                    s += side;
                };
                add(e.left, L"left"); add(e.right, L"right");
                add(e.top, L"top");   add(e.bottom, L"bottom");
                wcscpy_s(summary, s.empty() ? L"Extend past it" : s.c_str());
            }
            const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kRender,
                                                    /*defaultCollapsed=*/true);
            InsCardRowSpec rows[6];
            int n = 0;
            const int rModeLabel = n; rows[n++] = {InsCardRow::Caption, kInspectorHeaderH};
            const int rMode      = n; rows[n++] = {InsCardRow::Full, kInsSegmentRowH};
            int rSidesLabel = -1, rSides = -1, rFade = -1, rFadeW = -1;
            if (extends) {
                rSidesLabel = n; rows[n++] = {InsCardRow::Caption, kInspectorHeaderH};
                rSides      = n; rows[n++] = {InsCardRow::Full, kInspectorFieldH};
                if (e.left || e.right) { rFade = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH}; }
                if (fadeL || fadeR)    { rFadeW = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH}; }
            }
            addCard(open, /*hasSwitch=*/false, rows, n, false,
                    [=, &th, &p, &sd, &e](const InsCardLayout& L) mutable {
            drawCardFrame(L, open);
            drawCardHeader(L, InspectorSectionKeys::kRender, L"EDGES",
                           /*collapsible=*/true, /*defaultCollapsed=*/true, summary);
            if (open) {
                drawLabelAt(L.rows[rModeLabel].row, L"Background and overlay");
                const InsSegmentChoice mode[2] = {
                    {L"Inside the zone", InspectorFieldId::RenderModeDropdown, 1,
                     !extends, InspectorWidgetKind::Segment},
                    {L"Extend past it",  InspectorFieldId::RenderModeDropdown, 2,
                     extends,  InspectorWidgetKind::Segment},
                };
                drawSegmentsAt(L.rows[rMode].row, mode, 2, sd.zoneId);
                if (rSides >= 0) {
                    drawLabelAt(L.rows[rSidesLabel].row, L"Extend to");
                    const InsSegmentChoice sides[4] = {
                        {L"Left",   InspectorFieldId::EdgesLeft,   0, e.left,
                         InspectorWidgetKind::MultiSelectToggle},
                        {L"Right",  InspectorFieldId::EdgesRight,  0, e.right,
                         InspectorWidgetKind::MultiSelectToggle},
                        {L"Top",    InspectorFieldId::EdgesTop,    0, e.top,
                         InspectorWidgetKind::MultiSelectToggle},
                        {L"Bottom", InspectorFieldId::EdgesBottom, 0, e.bottom,
                         InspectorWidgetKind::MultiSelectToggle},
                    };
                    drawSegmentsAt(L.rows[rSides].row, sides, 4, sd.zoneId);
                }
                // "Taper" on screen (render.fade_edges / render.fade_width in the file): the
                // background's taper into the extension, not the FADE card's text fade.
                auto traceLabel = [](const wchar_t* label) {
                    if (!Editor_InspectorTraceEnabled()) return;
                    wchar_t tb[128];
                    _snwprintf_s(tb, _TRUNCATE, L"[inspector] row-label card=render label=\"%ls\"\n",
                                 label);
                    Editor_InspectorTraceFrameLine(tb);
                };
                if (rFade >= 0) {
                    traceLabel(L"Taper");
                    drawLabelAt(L.rows[rFade].label, L"Taper");
                    InsSegmentChoice fades[2];
                    int nf = 0;
                    if (e.left)  fades[nf++] = {L"Left",  InspectorFieldId::FadeEdgesLeft,  0,
                                                e.fadeLeft,  InspectorWidgetKind::MultiSelectToggle};
                    if (e.right) fades[nf++] = {L"Right", InspectorFieldId::FadeEdgesRight, 0,
                                                e.fadeRight, InspectorWidgetKind::MultiSelectToggle};
                    drawSegmentsAt(L.rows[rFade].value, fades, nf, sd.zoneId);
                }
                if (rFadeW >= 0) {
                    // 0 in the file: the taper runs across the whole extension.
                    traceLabel(L"Taper width");
                    drawEditableNullableNumFieldAt(L.rows[rFadeW].label, L.rows[rFadeW].value,
                                                   L"Taper width", InspectorFieldId::FadeWidth,
                                                   e.fadeWidth, L" px", sd.zoneId,
                                                   /*showPresetChevron=*/false,
                                                   L"Whole extension");
                }
            }
            });
        }

        // SYNC: Sync with (the group; a picker, or a text field while a new name is
        // typed), then Status and, for a follower, Leader. Status is hidden when the zone
        // is not synced (Sync with already says None). README's sync_group section: the
        // first zone with a given key leads; the rest follow. Closed by default.
        {
            wchar_t status[96] = L"Not synced";
            const wchar_t* leaderText = nullptr;
            if (!zc->syncGroup.empty()) {
                const ZoneConfig* leader = InspectorFindSyncLeader(p, zc->syncGroup);
                if (!leader || leader == zc) {
                    _snwprintf_s(status, _TRUNCATE, L"Leads \"%ls\"", zc->syncGroup.c_str());
                } else {
                    _snwprintf_s(status, _TRUNCATE, L"Follows \"%ls\"", zc->syncGroup.c_str());
                    leaderText = (leader->id.empty() ? leader->role : leader->id).c_str();
                }
            }
            const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kAnimation,
                                                    /*defaultCollapsed=*/true);
            InsCardRowSpec rows[3];
            int n = 0;
            const int rWith   = n; rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            const int rStatus = zc->syncGroup.empty() ? -1 : n;
            if (rStatus >= 0) rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            const int rLeader = leaderText ? n : -1;
            if (leaderText) rows[n++] = {InsCardRow::Field, kInspectorFieldH};
            addCard(open, /*hasSwitch=*/false, rows, n, false,
                    [=, &th, &p, &sd](const InsCardLayout& L) mutable {
            drawCardFrame(L, open);
            drawCardHeader(L, InspectorSectionKeys::kAnimation, L"SYNC",
                           /*collapsible=*/true, /*defaultCollapsed=*/true, status);
            if (open) {
                const D2D1_RECT_F& lr = L.rows[rWith].label;
                const D2D1_RECT_F& vr = L.rows[rWith].value;
                const bool syncFocused = s_edit.field == InspectorFieldId::SyncGroup &&
                                         s_edit.profileIdx == g_activeProfileIdx &&
                                         s_edit.zoneId == sd.zoneId;
                if (syncFocused) {
                    drawEditableTextFieldAt(lr, vr, L"Sync with", InspectorFieldId::SyncGroup,
                                            zc->syncGroup, L"Group name", sd.zoneId);
                } else {
                    // A menu, and it looks like one: the field well with a chevron. The
                    // click opens the groups popup (None, the groups, New group...).
                    drawLabelAt(lr, L"Sync with");
                    drawFieldBackground(vr, zc->syncGroup.empty()
                                              ? InspectorFieldVisualState::EnabledInherited
                                              : InspectorFieldVisualState::EnabledSet,
                                        /*focused*/ false);
                    const wchar_t* shown = zc->syncGroup.empty() ? L"None"
                                                                 : zc->syncGroup.c_str();
                    g_dynBrush->SetColor(alphaScale(zc->syncGroup.empty() ? th.inspectorKey
                                                                          : th.inspectorValue,
                                                    fade));
                    g_rt->DrawTextW(shown, (UINT32)wcslen(shown), g_fmtInspectorValue,
                                    D2D1_RECT_F{vr.left + kInsFieldTextPadX, vr.top,
                                                vr.right - kInspectorChevronW, vr.bottom},
                                    g_dynBrush);
                    DrawInspectorChevron({vr.right - kInspectorChevronW, vr.top,
                                          vr.right, vr.bottom}, th, fade);
                    s_fieldHits.push_back({vr, InspectorFieldId::SyncGroup,
                                           InspectorWidgetKind::SyncGroupPicker,
                                           g_activeProfileIdx, sd.zoneId, zc->syncGroup});
                    InspectorTraceFieldRect(InspectorFieldId::SyncGroup, vr,
                                            g_activeProfileIdx, sd.zoneId);
                }
                if (rStatus >= 0) {
                    drawLabelAt(L.rows[rStatus].label, L"Status");
                    drawValueAt(L.rows[rStatus].value, status);
                }
                if (rLeader >= 0) {
                    drawLabelAt(L.rows[rLeader].label, L"Leader");
                    drawValueAt(L.rows[rLeader].value, leaderText);
                }
            }
            });
        }
    }

    // ── EFFECTS: OVERLAY, SHADOW, FADE (addEffectCards), then BACKGROUND ──
    if (zc) {
        addEffectCards({sd.zoneId, zc, L"this zone's", L"this zone",
                        InspectorSectionKeys::kEffectsOverlay,
                        InspectorSectionKeys::kEffectsShadow,
                        InspectorSectionKeys::kEffectsFade});
        {
            const wchar_t* bgKey = findBgKey(*zc);
            const RegionBackground* bg = bgKey
                ? &ActiveEffectsConfig().regionBackgrounds.at(bgKey) : nullptr;
            effectCard(InspectorEffectsRegion::Background,
                       InspectorSectionKeys::kEffectsBackground, L"BACKGROUND", nullptr,
                       InspectorFieldId::BackgroundEnabled, bg ? &bg->gradient : nullptr,
                       bg != nullptr, bg && bg->enabled, nullptr,
                       /*defaultCollapsed=*/true, sd.zoneId);
        }
    }

    // ── STRUCTURE ── (collapsible, COLLAPSED by default; gate: non-empty
    // rationale per A5). The compile-time rationale string answers "why does
    // this rect look like this?" — kept as the last section because it's
    // reference info, not an actionable surface.
    //
    // A card (2c step 9): sd.rationale as one caption row (a single continuous paragraph at
    // the caption font's natural line height). "Layout notes", Developer view only.
    if (g_developerView && !sd.rationale.empty()) {
        const bool open = !InspectorIsCollapsed(InspectorSectionKeys::kStructure,
                                                /*defaultCollapsed=*/true);
        IDWriteTextLayout* note = open ? makeCaptionLayout(sd.rationale.c_str()) : nullptr;
        InsCardRowSpec rows[1];
        int n = 0;
        if (note) rows[n++] = {InsCardRow::Caption, captionHeight(note)};
        addCard(open, /*hasSwitch=*/false, rows, n, false, [=, &th](const InsCardLayout& L) {
            drawCardFrame(L, open);
            drawCardHeader(L, InspectorSectionKeys::kStructure, L"LAYOUT NOTES",
                           /*collapsible=*/true, /*defaultCollapsed=*/true, nullptr);
            if (note) {
                drawCaptionAt(note, L.rows[0].row, th.inspectorValue);
                note->Release();
            }
        });
    }

    // ── SOURCE ── (2c step 7) the exact layout JSON for the selection, as the editor saves
    // it (SerializeZoneSource), in Geist Mono with quiet syntax colors, and Copy. A sunk
    // well, as the mockups draw it. Rows: "Layout JSON" with Copy, the code,
    // then "This is what the editor saves in the layout file."
    {
        const bool open = !InspectorIsCollapsed(kInspectorSourceKey, /*defaultCollapsed=*/false);
        const std::wstring summary = SummarizeZoneSource(p, g_editorSelectIdx);
        const std::wstring src = open ? SerializeZoneSource(p, g_editorSelectIdx)
                                      : std::wstring();
        const float codeW = std::max(0.0f, cxW - 2.0f * EditorSpacing::s12);   // card padding
        const float codeH = open ? Editor_SourceCode_Measure(src, codeW) : 0.0f;
        static const wchar_t kCopy[] = L"Copy";
        float copyW = 0.0f;
        {
            IDWriteTextLayout* tl = nullptr;
            if (g_dw && g_fmtPillCenter &&
                SUCCEEDED(g_dw->CreateTextLayout(kCopy, (UINT32)wcslen(kCopy), g_fmtPillCenter,
                                                 cxW, EditorSize::controlHeight, &tl)) && tl)
            {
                DWRITE_TEXT_METRICS m{};
                tl->GetMetrics(&m);
                copyW = std::ceil(m.width) + 2.0f * EditorSpacing::s16;
                tl->Release();
            }
        }
        IDWriteTextLayout* foot = open ? makeCaptionLayout(
            L"This is what the editor saves in the layout file.") : nullptr;
        InsCardRowSpec rows[3];
        int n = 0;
        const int rHead = n; rows[n++] = {InsCardRow::Split, EditorSize::controlHeight, copyW};
        const int rCode = n; rows[n++] = {InsCardRow::Full, codeH};
        const int rFoot = foot ? n : -1;
        if (foot) rows[n++] = {InsCardRow::Caption, captionHeight(foot)};
        addCard(open, /*hasSwitch=*/false, rows, n, false,
                [=, &th, &p, &sd](const InsCardLayout& L) mutable {
        // Open: a sunk well, as the mockups draw it. Closed: a pill like the other cards.
        if (open) drawFieldBackground(L.card, InspectorFieldVisualState::EnabledSet, false);
        else      drawCardFrame(L, /*open=*/false);
        drawCardHeader(L, kInspectorSourceKey, L"SOURCE", /*collapsible=*/true,
                       /*defaultCollapsed=*/false, summary.c_str());
        if (open) {
        g_dynBrush->SetColor(alphaScale(th.chromeText, fade));
        const wchar_t* headText = L"Layout JSON";
        // One line, cut with an ellipsis gapTight before Copy (a narrow panel can't fit the
        // container wording).
        {
            const D2D1_RECT_F& hr = L.rows[rHead].label;
            IDWriteTextLayout* tl = nullptr;
            if (g_dw && SUCCEEDED(g_dw->CreateTextLayout(
                    headText, (UINT32)wcslen(headText), g_fmtInspectorValue,
                    std::max(0.0f, hr.right - hr.left - EditorSemantic::gapTight),
                    hr.bottom - hr.top, &tl)) && tl) {
                tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                IDWriteInlineObject* sign = nullptr;
                if (SUCCEEDED(g_dw->CreateEllipsisTrimmingSign(tl, &sign)) && sign) {
                    const DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                    tl->SetTrimming(&trim, sign);
                    sign->Release();
                }
                g_rt->DrawTextLayout({hr.left, hr.top}, tl, g_dynBrush);
                tl->Release();
            }
        }
        {
            const D2D1_RECT_F r = L.rows[rHead].value;
            PillBackgroundSpec spec = { r, Editor_PillRadius(r), PillVariant::Glass,
                                        /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
            const PillBackgroundState st = { 0.0f, false, src.empty(), fade };
            Editor_PillButton_DrawBackground(spec, st, th);
            g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, st, th));
            g_rt->DrawTextW(kCopy, (UINT32)wcslen(kCopy), g_fmtPillCenter, r, g_dynBrush);
            if (!src.empty())
                s_fieldHits.push_back({ r, InspectorFieldId::SourceCopy,
                                        InspectorWidgetKind::ChromeButton,
                                        g_activeProfileIdx, sd.zoneId, std::wstring{} });
            InspectorTraceButton(kCopy, r);
        }
        Editor_SourceCode_Draw(src, {L.rows[rCode].row.left, L.rows[rCode].row.top}, codeW,
                               fade, th);
        if (rFoot >= 0) drawCaptionAt(foot, L.rows[rFoot].row, th.chromeTextLabel);
        }   // open
        if (foot) foot->Release();
        });
    }

    }   // hasSel

    // ── One Clay pass for the whole panel, then every painter ──
    // The content height is known before anything paints, so the scroll clamps against this
    // frame's content (a card just closed): lay out again at the clamped offset if it moved.
    const D2D1_RECT_F view = {cx0, innerTop, cx1, innerBottom};
    static std::vector<InsCardLayout> s_blockRects;   // reused across frames
    // With nothing selected the panel is one line: the offset is kept for the next
    // selection (scroll persists across selections) and the content draws unscrolled.
    const bool unscrolled = !hasSel && !chromeSel;
    float contentH = InspectorLayoutBlocks(view, unscrolled ? 0.0f : s_inspectorScrollY,
                                           labelTrackW, blocks, s_blockRects);
    if (!unscrolled) {
        const float maxScroll = std::max(0.0f, contentH - innerH);
        const float clamped   = std::clamp(s_inspectorScrollY, 0.0f, maxScroll);
        if (clamped != s_inspectorScrollY) {
            s_inspectorScrollY = clamped;
            contentH = InspectorLayoutBlocks(view, s_inspectorScrollY, labelTrackW, blocks,
                                             s_blockRects);
        }
    }
    for (size_t i = 0; i < blocks.size(); ++i)
        if (blocks[i].paint) blocks[i].paint(s_blockRects[i]);
    s_inspectorContentH = contentH;

    // A revealed card (quick bar): scroll so all of it shows, its top first. Its rects were
    // recorded as it painted; the new offset applies from the next frame.
    if (s_revealFound) {
        const float maxScroll = std::max(0.0f, s_inspectorContentH - innerH);
        float target = s_inspectorScrollY;
        if (s_revealBottom - target > innerH) target = s_revealBottom - innerH;
        if (s_revealTop < target)             target = s_revealTop;
        s_inspectorScrollY = std::clamp(target, 0.0f, maxScroll);
        s_revealKey.clear();
        s_revealFound = false;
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

// The widget panels' collapsible cards by the name the panel shows: "Overlay", "Shadow"
// and "Fade" on either widget, "Format" on the clock. Opens the card and scrolls it into
// view (RevealSection).
void Editor_Inspector_OpenWidgetCard(const wchar_t* cardName)
{
    if (!cardName) return;
    const bool clock = (g_editorChromeSel == EditorChromeSel::Clock);
    if (g_editorChromeSel == EditorChromeSel::None) return;
    if (wcscmp(cardName, L"Overlay") == 0)
        Editor_Inspector_RevealSection(clock ? L"chrome.clock.overlay" : L"chrome.brand.overlay");
    else if (wcscmp(cardName, L"Shadow") == 0)
        Editor_Inspector_RevealSection(clock ? L"chrome.clock.shadow" : L"chrome.brand.shadow");
    else if (wcscmp(cardName, L"Fade") == 0)
        Editor_Inspector_RevealSection(clock ? L"chrome.clock.fade" : L"chrome.brand.fade");
    else if (wcscmp(cardName, L"Format") == 0 && clock)
        Editor_Inspector_RevealSection(L"chrome.clock.format");
}
