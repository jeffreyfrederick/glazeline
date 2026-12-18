// ────────────────────────────────────────────────────────────────────────────
// Glazeline — font picker (Polish #8) implementation. See editor_font_picker.h for the
// architectural rationale.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_font_picker.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

#include "editor_chrome.h"             // Editor_InspectorRect (anchor geometry)
#include "editor_constants.h"          // Editor_StepFade, Editor_EaseOutCubic
#include "editor_design_system.h"      // EditorRadius / EditorSize / EditorSemantic / EditorTiming
#include "editor_field.h"              // Editor_Field_DrawBackground (search input composes the field helper)
#include "editor_floating_panel.h"     // Editor_DrawCloseGlyph, EditorRadius
#include "editor_theme.h"              // EditorTheme
#include "editor_surface.h"       // Editor_DrawFloatingGlass — glass style panel
#include "editor_overlay.h"            // g_editorTheme extern, g_animTime
#include "editor_scrollbar.h"          // shared scrollbar primitive
#include "../render/render_d2d.h"      // g_rt, g_dynBrush, g_fmtInspectorVal, g_dw, g_sysColl, g_fontColl
#include "../render/render_text.h"     // MakeFmt — per-family preview format factory

extern bool Editor_InspectorTraceEnabled();
extern void Editor_InspectorTrace(const wchar_t* line);

// ─── Tunables ──────────────────────────────────────────────────────────────
// Fixed panel width. The height hugs the content: search row, the pinned "(inherit)" row
// and separator, then a scrolling list of at most kPickerVisibleRows whole rows. Every
// family row is kPickerItemRowH and the wheel scrolls by whole rows, so the list never
// shows a row cut in half at rest.

static constexpr float kPickerPanelW         = 380.0f;
static constexpr int   kPickerVisibleRows    = 10;
// "(inherit)" and the separator under it stay put above the scrolling list.
static constexpr int   kPickerHeaderItems    = 2;
static constexpr float kPickerPanelPad       = 8.0f;    // inset on all four sides
// Search-row container height. STRICTNESS-RULE EXCEPTION: the value 32.0 coincides with
// EditorSpacing::s32 and EditorSize::controlHeight, but the semantic here is "search row
// inside a font picker" — not the controlHeight semantic ("a button-height control").
// Numeric coincidence, not semantic equivalence. Promoting to the foundation token would
// couple two unrelated design decisions; kept file-local with this documentation.
static constexpr float kPickerSearchRowH     = 32.0f;   // matches the popup search row height
// Breathing space between the bottom of the search input and the top of the list area.
// Without it, the (inherit) row sits visually flush against the search lozenge — reads as
// "are these the same widget?". The gap signals "search input above, list below."
//
// STRICTNESS-RULE EXCEPTION: off the 8pt grid (s4/s8/s12 are the nearest neighbors).
// Single-consumer geometric tuning, documented intent, established before the design-system
// audit. Held file-local rather than rounded to s8 or s12 — rounding would be a value
// change, not a rename, and the user-validated 10px breath isn't justified to perturb
// without cause.
static constexpr float kPickerSearchListGap  = 10.0f;
// search-input lozenge geometry is now composed from the shared field-family helper
// (Editor_Field_DrawBackground), which owns corner radius (kInsFieldCornerRadius=7.5),
// stroke width (kInsFieldStrokeWidth=1.0), base fill, and gradient overlay. Height +
// interior text pad source from the foundation tokens directly.
//
// caret CADENCE (rate + floor) sources EditorTiming::caretBlinkRate (4.5 rad/s) and
// caretBlinkFloor (0.25) directly; kPickerSearchCaretBlinkRate retired. Caret BAR WIDTH
// stays local — geometry reconciliation (this 1.0 vs field/hex-row's 2.0) is deferred;
// cadence regime is what 2.9 canonicalizes.
static constexpr float kPickerSearchCaretW   = 1.0f;

static constexpr float kPickerItemRowH       = 32.0f;
static constexpr float kPickerItemTextPadX   = 12.0f;   // breathing room from panel edge to row text
// per-family preview rendering. Each family row's name renders in its OWN typeface (e.g.
// "Arial" in Arial, "Comic Sans MS" in Comic Sans MS). 14pt Regular for the preview so the
// typeface's natural strokes show without the Medium/SemiBold the UI font uses (heavier
// weights obscure the distinguishing character of the typeface).
static constexpr float kPickerPreviewSize    = 14.0f;
static constexpr float kPickerSepLineH       = 1.0f;
static constexpr float kPickerSepRowH        = 9.0f;    // separator-row total visual height
// kPickerCornerRadius file-local constexpr removed; font picker is a SUBSTANTIVE floating
// surface (long-dwell typeface browsing), so its panel paint at Editor_FontPicker_Render
// reads EditorRadius::lg directly from the design-system foundation (value preserved at
// 12). Same classification as the modal — see editor_floating_panel.h.
static constexpr float kPickerAnchorGap      = 6.0f;    // gap between picker right edge and inspector left
static constexpr float kPickerScreenMargin   = 8.0f;    // keep panel off screen edges
// kPickerOpenSec / kPickerCloseSec retired; now source EditorTiming::popupOpenSec /
// popupCloseSec (same values 0.16 / 0.12). Picker entry/exit shares the popup family's
// micro-interaction tempo by design.

// kPickerSearchBaseFill / kPickerSearchGradTop / kPickerSearchGradBot removed; the search
// input now composes Editor_Field_DrawBackground which owns the inspector field's #161616
// base + #141414@.5 → #666666@.5 gradient directly (single source of truth in
// editor_field.h). Closes the deferred "When drawFieldBackground extracts to a shared
// module … migrate" follow-up.
//
// kPickerPanelEdge file-local constexpr removed; the edge color now lives in
// EditorTheme::floatingPanelEdge. (Despite its k*Picker* name, this token was the FONT
// picker's edge — the color picker has no named edge token and intentionally paints no edge
// at all.)

// Inherit-row sentinel index. The picker prepends an "(inherit)" entry +
// separator to whatever families[] the caller passed. s_visible[] holds
// the visible item kinds + their families-array index (or sentinel for
// inherit/separator/no-match). Two sentinel cmds: kInheritIdx is the
// "(inherit)" pseudo-item; kSeparatorIdx is the separator between inherit
// and the family list (non-selectable, non-filterable).
namespace {

enum class PickerItemKind { Inherit, Separator, Family, NoMatch };
struct PickerItem {
    PickerItemKind kind;
    int            familyIdx;   // valid only when kind == Family (index into s_families)
};

// ─── State ─────────────────────────────────────────────────────────────────
bool                                 s_active        = false;
bool                                 s_closing       = false;
float                                s_openT         = 0.0f;

std::vector<std::wstring>            s_families;            // immutable for the picker's lifetime
// per-family preview format cache. Built once on picker-open, parallel-indexed to
// s_families. Entry is non-null if MakeFmt resolved the family against g_sysColl (the
// picker's families ARE the system collection — guaranteed to be there), null only on rare
// DirectWrite failures (corrupt fonts, missing variants). Null entries fall back to the UI
// font (g_fmtInspectorVal) at render time.
//
// Lifecycle: built in BuildFamilyFormats() (called from Editor_ShowFontPicker), released in
// ReleaseFamilyFormats() (called from TearDown()). One-time cost on open; ~300
// CreateTextFormat calls is sub-millisecond. Only ~12 layouts are alive per frame (the
// visible rows) so the cache itself doesn't drive per-frame work.
std::vector<IDWriteTextFormat*>      s_familyFormats;
std::wstring                         s_currentFamily;       // pre-seeded selection
std::function<void(std::wstring)>    s_onPick;
D2D1_RECT_F                          s_anchorRect    = {0,0,0,0};

// Visible-items projection. Rebuilt by RebuildVisible() on open + on every
// search-buffer mutation. Holds the (inherit) row, separator, and either
// the filtered family entries OR a single NoMatch sentinel.
std::vector<PickerItem>              s_visible;

// Per-frame computed.
D2D1_RECT_F                          s_panelRect     = {0,0,0,0};
float                                s_headerTop     = 0.0f;  // y of the pinned "(inherit)" row
float                                s_listAreaTop   = 0.0f;  // y where the scrolling list begins (under the pinned rows)
float                                s_listAreaH     = 0.0f;  // visible scrolling list height (whole rows)
float                                s_contentH      = 0.0f;  // scrolling list content height (pinned rows excluded)

// Search input.
std::wstring                         s_searchBuffer;
int                                  s_searchCaret   = 0;     // UTF-16 code-unit index

// List interaction. focusIdx / hoverIdx / pressedIdx index into s_visible
// (the filtered/projected list), NOT into s_families. The currently-
// selected family's position is mapped into s_visible by RebuildVisible
// on filter changes.
int                                  s_focusIdx      = -1;
int                                  s_hoverIdx      = -1;
int                                  s_pressedIdx    = -1;
// completion — per-visible-row press-fade T value. Parallel to s_visible (resized in
// RebuildVisible to match), driven by Editor_StepFade in Editor_FontPicker_StepAnim,
// consumed in the row render path (EditorTiming::rowPress* FLOOR formula, shared with popup
// rows). Cleared in TearDown.
std::vector<float>                   s_itemPressT;
float                                s_scrollY       = 0.0f;
double                               s_scrollLastT   = -1.0;  // for the scrollbar fade-out hold

// Scrollbar interaction.
Scrollbar::DragState                 s_sbDrag;
bool                                 s_sbHover       = false;

// One-shot: scroll the pre-seeded focus into view on the first frame
// after viewport dimensions are known.
bool                                 s_needsInitialFocusScroll = false;

} // namespace

// ─── Helpers ───────────────────────────────────────────────────────────────

namespace {

// build the per-family preview-format cache. Called from Editor_ShowFontPicker right after
// s_families is populated. Each entry is created with the SYSTEM collection (g_sysColl)
// since picker families come from CachedSystemFamilies's enumeration of g_sysColl. MakeFmt
// internally falls back to Segoe UI if CreateTextFormat fails for the family — for the
// picker's purpose we leave entries null in that case so the render path picks the UI font
// instead of Segoe (which would mis-represent the family).
//
// Cost: ~300 CreateTextFormat calls on a typical Windows install. Each call resolves a
// family in g_sysColl and stores the configuration — no glyph rasterization happens here.
// Sub-millisecond in practice; if it ever shows up in frame_perf the next step is lazy
// creation in DrawListItems on first-render-of-row.
// True for a symbol font (Wingdings, Webdings, Symbol and the like). Those map letters to
// pictures, so their own name is unreadable in them; the row shows it in the editor font.
bool IsSymbolFamily(const std::wstring& family) {
    UINT32 index = 0;
    BOOL   exists = FALSE;
    if (FAILED(g_sysColl->FindFamilyName(family.c_str(), &index, &exists)) || !exists)
        return false;
    IDWriteFontFamily* fam = nullptr;
    if (FAILED(g_sysColl->GetFontFamily(index, &fam)) || !fam) return false;
    IDWriteFont* font = nullptr;
    bool symbol = false;
    if (SUCCEEDED(fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL,
                                            DWRITE_FONT_STYLE_NORMAL, &font)) && font) {
        symbol = font->IsSymbolFont() != FALSE;
        font->Release();
    }
    fam->Release();
    return symbol;
}

void BuildFamilyFormats() {
    s_familyFormats.assign(s_families.size(), nullptr);
    if (!g_dw || !g_sysColl) return;
    for (size_t i = 0; i < s_families.size(); ++i) {
        if (IsSymbolFamily(s_families[i])) continue;   // null = editor font
        IDWriteTextFormat* fmt = MakeFmt(
            s_families[i].c_str(), g_sysColl,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            kPickerPreviewSize,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        // MakeFmt's Segoe fallback fires when the family doesn't resolve;
        // we'd rather show the UI font than Segoe (which would silently
        // misrepresent every unresolved family). Detect by checking the
        // returned format's family name — but that's a separate API call
        // per format. Simpler: trust g_sysColl enumeration; if MakeFmt
        // succeeded against the enumerated family, the format is correct.
        // The rare CreateTextFormat failure leaves fmt == nullptr.
        s_familyFormats[i] = fmt;
    }
}

void ReleaseFamilyFormats() {
    for (IDWriteTextFormat* fmt : s_familyFormats) {
        if (fmt) fmt->Release();
    }
    s_familyFormats.clear();
}

// Case-fold for substring comparison. towlower handles ASCII (the bulk of
// font family names); locale-specific case-folding is out of scope here
// — same trade-off as the popup's filter.
std::wstring LowerCopy(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) out.push_back((wchar_t)towlower(c));
    return out;
}

bool LabelMatches(const std::wstring& labelLower,
                  const std::wstring& needleLower)
{
    if (needleLower.empty()) return true;
    return labelLower.find(needleLower) != std::wstring::npos;
}

// True iff item at s_visible[i] is keyboard-navigable (skipped by ↑/↓
// and Enter). Separator + NoMatch sentinel are not selectable.
bool IsVisibleSelectable(int i) {
    if (i < 0 || i >= (int)s_visible.size()) return false;
    const PickerItem& it = s_visible[(size_t)i];
    return it.kind == PickerItemKind::Inherit || it.kind == PickerItemKind::Family;
}

// Logical Y (list-area-local, pre-scroll) of visible row at index i.
float VisibleItemLogicalTop(int i) {
    float y = 0.0f;
    for (int p = 0; p < i && p < (int)s_visible.size(); ++p) {
        const PickerItem& it = s_visible[(size_t)p];
        y += (it.kind == PickerItemKind::Separator) ? kPickerSepRowH
                                                     : kPickerItemRowH;
    }
    return y;
}

float VisibleItemHeight(int i) {
    if (i < 0 || i >= (int)s_visible.size()) return 0.0f;
    return (s_visible[(size_t)i].kind == PickerItemKind::Separator)
               ? kPickerSepRowH
               : kPickerItemRowH;
}

// Height of the pinned rows above the scrolling list.
float HeaderHeight() {
    return VisibleItemLogicalTop(kPickerHeaderItems);
}

bool IsHeaderItem(int i) { return i >= 0 && i < kPickerHeaderItems; }

// Scrolling list content height: every row after the pinned ones.
float VisibleContentHeight() {
    float h = 0.0f;
    for (int i = kPickerHeaderItems; i < (int)s_visible.size(); ++i) {
        h += VisibleItemHeight(i);
    }
    return h;
}

// Top of row i within the scrolling list, before scroll. Pinned rows have none.
float ScrollLogicalTop(int i) {
    return VisibleItemLogicalTop(i) - HeaderHeight();
}

float ClampScroll(float scrollY, float contentH, float viewportH) {
    const float maxScroll = std::max(0.0f, contentH - viewportH);
    if (scrollY < 0.0f)        return 0.0f;
    if (scrollY > maxScroll)   return maxScroll;
    return scrollY;
}

void ScrollIntoView(int visibleIdx, float& scrollY, float viewportH, float contentH) {
    if (visibleIdx < 0 || visibleIdx >= (int)s_visible.size()) return;
    if (IsHeaderItem(visibleIdx)) return;   // pinned rows are always in view
    const float top = ScrollLogicalTop(visibleIdx);
    const float bot = top + VisibleItemHeight(visibleIdx);
    if (top < scrollY) {
        scrollY = top;
    } else if (bot > scrollY + viewportH) {
        scrollY = bot - viewportH;
    }
    scrollY = ClampScroll(scrollY, contentH, viewportH);
}

// Rebuild s_visible from s_families + s_searchBuffer. (Inherit) is ALWAYS
// pinned at the top regardless of filter — it's the clear-override action,
// not a font family. Separator follows. Then filtered families.
//
// Adjusts s_focusIdx to point at the previously-focused family (mapped
// into the new s_visible) if still visible; otherwise to the first
// selectable visible item. Clamps s_scrollY.
//
// Pre-seed integration: if s_currentFamily is non-empty and matches a
// family in the filtered list, focus lands there; if empty, focus lands
// on (inherit). This means the "currently selected" highlight is always
// visible when the user opens the picker (matching the no-search popup
// version's behavior).
//
// Stored s_focusFamily: the FAMILY NAME currently focused (-1 sentinel
// when (inherit) is focused). Held across filter changes so refocusing
// after a filter doesn't lose the user's intent if their item drops out
// then comes back.
static std::wstring s_focusFamily;   // the family name s_focusIdx points at; empty = inherit; sentinel "/" = nothing
static bool         s_focusOnInherit = false;

void RebuildVisible() {
    s_visible.clear();

    // (Inherit) row + separator are ALWAYS first.
    s_visible.push_back({PickerItemKind::Inherit, -1});
    s_visible.push_back({PickerItemKind::Separator, -1});

    if (s_searchBuffer.empty()) {
        s_visible.reserve(s_visible.size() + s_families.size());
        for (int i = 0; i < (int)s_families.size(); ++i) {
            s_visible.push_back({PickerItemKind::Family, i});
        }
    } else {
        const std::wstring needle = LowerCopy(s_searchBuffer);
        for (int i = 0; i < (int)s_families.size(); ++i) {
            if (LabelMatches(LowerCopy(s_families[(size_t)i]), needle)) {
                s_visible.push_back({PickerItemKind::Family, i});
            }
        }
        // Empty-results sentinel — non-selectable; same visual footprint
        // as a regular row so the panel doesn't collapse to nothing.
        if (s_visible.size() == 2) {
            s_visible.push_back({PickerItemKind::NoMatch, -1});
        }
    }

    // Re-find the focused-family's index in the new visible list. If the
    // focus was on (inherit), the (inherit) row's index is 0. If the
    // focus was on a family, walk s_visible looking for that family.
    int newFocusIdx = -1;
    if (s_focusOnInherit) {
        newFocusIdx = 0;
    } else if (!s_focusFamily.empty()) {
        for (int i = 0; i < (int)s_visible.size(); ++i) {
            const PickerItem& it = s_visible[(size_t)i];
            if (it.kind == PickerItemKind::Family &&
                s_families[(size_t)it.familyIdx] == s_focusFamily)
            {
                newFocusIdx = i;
                break;
            }
        }
    }
    if (newFocusIdx < 0) {
        // First selectable in s_visible (typically the (inherit) row,
        // unless the search hid it — but (inherit) is always pinned).
        for (int i = 0; i < (int)s_visible.size(); ++i) {
            if (IsVisibleSelectable(i)) { newFocusIdx = i; break; }
        }
    }
    s_focusIdx = newFocusIdx;
    if (s_focusIdx >= 0 && s_focusIdx < (int)s_visible.size()) {
        const PickerItem& fi = s_visible[(size_t)s_focusIdx];
        s_focusOnInherit = (fi.kind == PickerItemKind::Inherit);
        if (fi.kind == PickerItemKind::Family) {
            s_focusFamily = s_families[(size_t)fi.familyIdx];
        } else if (fi.kind == PickerItemKind::Inherit) {
            s_focusFamily.clear();
        }
    } else {
        s_focusOnInherit = false;
        s_focusFamily.clear();
    }
    // completion — keep per-row press-fade vector sized to the visible list. Search
    // rebuilds reshape s_visible; sizing here covers every entry point (Show, type,
    // backspace, etc.). New entries default to 0 (not pressed); existing T values are
    // preserved for entries that survived the rebuild.
    s_itemPressT.resize(s_visible.size(), 0.0f);
}

int AdvanceFocus(int curIdx, int dir) {
    const int n = (int)s_visible.size();
    if (n == 0) return -1;
    int idx = (curIdx < 0) ? (dir > 0 ? -1 : n) : curIdx;
    for (int step = 0; step < n; ++step) {
        idx = (idx + dir + n) % n;
        if (IsVisibleSelectable(idx)) return idx;
    }
    return curIdx;
}

// Commit + dismiss. Mirrors the modal/popup synchronous-dismiss ordering:
// capture the choice into a local, tear down state, then fire the callback.
// Cancel paths (Esc / click-outside / dim-backdrop) do NOT call this —
// they call StartDismiss(/*pickedFamilyValid=*/false) instead.
void TearDown() {
    s_active        = false;
    s_closing       = false;
    s_openT         = 0.0f;
    s_visible.clear();
    // release the per-family preview formats BEFORE clearing s_families. The formats are
    // independent of s_families memory (they were created with a copy of the family name at
    // MakeFmt time), so the order is purely for tidiness — release-then-clear.
    ReleaseFamilyFormats();
    s_families.clear();
    s_currentFamily.clear();
    s_searchBuffer.clear();
    s_searchCaret   = 0;
    s_focusIdx      = -1;
    s_hoverIdx      = -1;
    s_pressedIdx    = -1;
    s_itemPressT.clear();
    s_focusFamily.clear();
    s_focusOnInherit = false;
    s_scrollY       = 0.0f;
    s_scrollLastT   = -1.0;
    s_sbDrag.active = false;
    s_sbHover       = false;
    s_needsInitialFocusScroll = false;
    s_panelRect     = {0,0,0,0};
}

void FireChoiceAndDismiss(std::wstring pickedFamily) {
    // Three-step ordering — mirrors editor_modal / editor_popup. The user callback may
    // legitimately open another floating surface; clearing s_active first means
    // Editor_FontPicker_IsActive() returns false during the callback.
    //
    // CRITICAL: pickedFamily is taken by VALUE, not by reference. Callers typically pass an
    // element of s_families (e.g. `s_families[fi.familyIdx]`); TearDown() below clears
    // s_families, destroying the string the reference would have pointed at. The by-value
    // copy survives.
    auto cb = std::move(s_onPick);  // move out of state
    TearDown();
    if (cb) cb(std::move(pickedFamily));
}

// Cancel = no callback fired. Start the close-out tween so the panel fades
// rather than vanishes.
void StartDismissNoFire() {
    if (!s_active || s_closing) return;
    s_closing = true;
    s_onPick = nullptr;  // ensure no callback fires when the tween completes
}

// Commit the currently focused item. Returns true if a commit fired (item
// was selectable); false if the focus pointed at a non-selectable row
// (separator / no-match sentinel — no-op, the picker stays open).
bool CommitFocused() {
    if (s_focusIdx < 0 || s_focusIdx >= (int)s_visible.size()) return false;
    const PickerItem& it = s_visible[(size_t)s_focusIdx];
    if (it.kind == PickerItemKind::Inherit) {
        FireChoiceAndDismiss(L"");
        return true;
    }
    if (it.kind == PickerItemKind::Family) {
        FireChoiceAndDismiss(s_families[(size_t)it.familyIdx]);
        return true;
    }
    return false;  // separator / no-match
}

// ─── Geometry ──────────────────────────────────────────────────────────────

// Compute s_panelRect from the anchor + window dimensions. Anchored-
// prominent left of the inspector: the panel's RIGHT edge sits at
// inspectorRect.left - kPickerAnchorGap. Vertical anchor is the
// anchorRect.top (the font_family row top in the inspector), clamped
// so the panel stays fully on-screen.
//
// Auto-flip horizontally if there isn't room to the left of the inspector
// (e.g. tiny window or some future layout). Auto-clamp vertically to keep
// the panel within [margin, winH - margin].
void ComputePanelRect(float winW, float winH) {
    const float pickerW = kPickerPanelW;
    // Hug the content: the list shows whole rows, up to kPickerVisibleRows.
    s_contentH = VisibleContentHeight();
    s_listAreaH = std::min(s_contentH, (float)kPickerVisibleRows * kPickerItemRowH);
    const float pickerH = kPickerPanelPad + kPickerSearchRowH + kPickerSearchListGap
                        + HeaderHeight() + s_listAreaH + kPickerPanelPad;

    const D2D1_RECT_F inspectorR = Editor_InspectorRect(winW, winH);

    // Horizontal — prefer just-left-of-inspector.
    float right = inspectorR.left - kPickerAnchorGap;
    float left  = right - pickerW;
    // If left would clip the screen edge, slide right (overlap inspector
    // slightly is acceptable — the dim backdrop shows the relationship).
    if (left < kPickerScreenMargin) {
        // Try right-of-inspector flip.
        const float rightAlt = inspectorR.right + kPickerAnchorGap + pickerW;
        if (rightAlt <= winW - kPickerScreenMargin) {
            left  = inspectorR.right + kPickerAnchorGap;
            right = left + pickerW;
        } else {
            // Neither side fits — clamp to left margin and overlap.
            left  = kPickerScreenMargin;
            right = left + pickerW;
            if (right > winW - kPickerScreenMargin) {
                right = winW - kPickerScreenMargin;
            }
        }
    }

    // Vertical — anchor at the inspector row's top, clamp to screen.
    float top = s_anchorRect.top;
    if (top + pickerH > winH - kPickerScreenMargin) {
        top = winH - kPickerScreenMargin - pickerH;
    }
    if (top < kPickerScreenMargin) top = kPickerScreenMargin;

    s_panelRect = {left, top, right, top + pickerH};

    // List area dimensions (used by hit-test + render). kPickerSearchListGap
    // sits between the search row and the list to visually separate the
    // two widgets.
    s_headerTop   = s_panelRect.top + kPickerPanelPad
                    + kPickerSearchRowH + kPickerSearchListGap;
    s_listAreaTop = s_headerTop + HeaderHeight();
    s_scrollY     = ClampScroll(s_scrollY, s_contentH, s_listAreaH);

    // Consume the one-shot initial-focus-scroll AFTER s_listAreaH is known.
    if (s_needsInitialFocusScroll && s_focusIdx >= 0) {
        ScrollIntoView(s_focusIdx, s_scrollY, s_listAreaH, s_contentH);
        s_needsInitialFocusScroll = false;
    }
}

// Compute screen rect of a visible row.
D2D1_RECT_F VisibleItemScreenRect(int i) {
    const float top    = IsHeaderItem(i)
                           ? s_headerTop + VisibleItemLogicalTop(i)
                           : s_listAreaTop + ScrollLogicalTop(i) - s_scrollY;
    const float bottom = top + VisibleItemHeight(i);
    return {s_panelRect.left  + kPickerPanelPad,
            top,
            s_panelRect.right - kPickerPanelPad,
            bottom};
}

// ─── Render ────────────────────────────────────────────────────────────────

// Recessed-lozenge search input — composes the shared field-family vocabulary
// (Editor_Field_DrawBackground). Policy: EnabledInherited (no SHINE — search is a filter,
// not a committed value), focused=false (no focus pulse, always-on look),
// strokeOverride=th.fieldFocusEdge (the glass focus edge, for the "always-focused" appearance).
// Caret blink via cosine ramp on g_animTime; floored alpha so the caret never fully
// disappears.
void DrawSearchInput(const D2D1_RECT_F& rowRect, const EditorTheme& th, float fade) {
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    // Lozenge geometry — height from the foundation field token; horizontal
    // span = full row width. Same formula as before (4.0f vertical breath
    // top+bottom in a 32-px row holding a 24-px field).
    const float lozLeft   = rowRect.left;
    const float lozRight  = rowRect.right;
    const float lozTop    = rowRect.top + 0.5f * ((rowRect.bottom - rowRect.top) - EditorSize::fieldHeight);
    const float lozBottom = lozTop + EditorSize::fieldHeight;

    Editor_Field_DrawBackground({lozLeft, lozTop, lozRight, lozBottom},
                                 InspectorFieldVisualState::EnabledInherited,
                                 /*focused=*/false, fade,
                                 &th.fieldFocusEdge);

    // Text + caret.
    const float interiorL = lozLeft  + EditorSemantic::paddingControl;
    const float interiorR = lozRight - EditorSemantic::paddingControl;
    const D2D1_RECT_F clipRect = {lozLeft + 1.0f, lozTop + 1.0f,
                                   lozRight - 1.0f, lozBottom - 1.0f};
    g_rt->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    Editor_KeepAnimating();   // the caret blinks
    const float blink  = 0.5f * (1.0f + cosf((float)g_animTime * EditorTiming::caretBlinkRate));
    const float caretA = std::max(EditorTiming::caretBlinkFloor, blink);
    D2D1_COLOR_F caretCol = th.textPrimary;
    caretCol.a *= caretA;

    if (s_searchBuffer.empty()) {
        // Placeholder ghost text.
        D2D1_COLOR_F ph = th.textMuted;
        ph.a *= 0.7f;
        g_dynBrush->SetColor(alpha(ph, fade));
        const D2D1_RECT_F textRect = {interiorL, lozTop, interiorR, lozBottom};
        g_rt->DrawTextW(L"Search…", 7, g_fmtInspectorVal, textRect, g_dynBrush);
        // Caret at start of empty buffer.
        g_dynBrush->SetColor(alpha(caretCol, fade));
        g_rt->FillRectangle({interiorL, lozTop + 4.0f,
                             interiorL + kPickerSearchCaretW, lozBottom - 4.0f},
                            g_dynBrush);
    } else {
        // Real buffer — measure caret via IDWriteTextLayout.
        IDWriteTextLayout* layout = nullptr;
        if (g_dw && g_fmtInspectorVal &&
            SUCCEEDED(g_dw->CreateTextLayout(
                s_searchBuffer.c_str(), (UINT32)s_searchBuffer.size(),
                g_fmtInspectorVal, 10000.0f, lozBottom - lozTop, &layout))
            && layout)
        {
            g_dynBrush->SetColor(alpha(th.textPrimary, fade));
            g_rt->DrawTextLayout({interiorL, lozTop}, layout, g_dynBrush,
                                 D2D1_DRAW_TEXT_OPTIONS_NONE);
            FLOAT caretX = 0.0f, caretY = 0.0f;
            DWRITE_HIT_TEST_METRICS hitM{};
            layout->HitTestTextPosition((UINT32)s_searchCaret, FALSE,
                                         &caretX, &caretY, &hitM);
            layout->Release();
            g_dynBrush->SetColor(alpha(caretCol, fade));
            const float cx = interiorL + caretX;
            g_rt->FillRectangle({cx, lozTop + 4.0f,
                                 cx + kPickerSearchCaretW, lozBottom - 4.0f},
                                g_dynBrush);
        }
    }

    g_rt->PopAxisAlignedClip();
    (void)interiorR;
}

// Render the visible list (filtered families + inherit + separator +
// optional NoMatch). Clipped to the list-area rect so rows scrolling out
// of view don't bleed past the panel.
void DrawListItems(const EditorTheme& th, float fade) {
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    // Scrolling list clip. The pinned rows draw after it, unclipped by the scroll.
    const D2D1_RECT_F clipRect = {s_panelRect.left  + kPickerPanelPad,
                                   s_listAreaTop,
                                   s_panelRect.right - kPickerPanelPad,
                                   s_listAreaTop    + s_listAreaH};

    auto drawRow = [&](int i) {
        const PickerItem& it = s_visible[(size_t)i];
        const D2D1_RECT_F r  = VisibleItemScreenRect(i);

        if (it.kind == PickerItemKind::Separator) {
            const float midY = (r.top + r.bottom) * 0.5f;
            g_dynBrush->SetColor(alpha(th.inspectorSeparator, fade));
            g_rt->FillRectangle({r.left + 4.0f, midY - kPickerSepLineH * 0.5f,
                                 r.right - 4.0f, midY + kPickerSepLineH * 0.5f},
                                g_dynBrush);
            return;
        }

        if (it.kind == PickerItemKind::NoMatch) {
            D2D1_COLOR_F muted = th.textMuted;
            g_dynBrush->SetColor(alpha(muted, fade));
            const D2D1_RECT_F lr = {r.left + kPickerItemTextPadX, r.top,
                                     r.right - kPickerItemTextPadX, r.bottom};
            g_rt->DrawTextW(L"No matching fonts", 17, g_fmtInspectorVal,
                            lr, g_dynBrush);
            return;
        }

        // Inherit / Family rows.
        const bool isFocused = (s_focusIdx == i);
        const bool isHovered = (s_hoverIdx == i);
        const float pressT = (i < (int)s_itemPressT.size())
                               ? s_itemPressT[(size_t)i] : 0.0f;
        const bool isCurrent =
            (it.kind == PickerItemKind::Inherit && s_currentFamily.empty()) ||
            (it.kind == PickerItemKind::Family &&
             s_families[(size_t)it.familyIdx] == s_currentFamily);

        // Row background — combined hover/focus highlight.
        float highlightT = 0.0f;
        if (isFocused) highlightT = std::max(highlightT, 1.0f);
        if (isHovered) highlightT = std::max(highlightT, 0.85f);
        // Glass style: the highlighted row is raised glass, as in the mockups' lists.
        if (highlightT > 0.0f) {
            Editor_DrawGlass(r, EditorRadius::lg, th.surfaceRowSelected, fade * highlightT);
        }
        // completion — animated press-darken via the shared FLOOR family
        // (EditorTiming::rowPress*); replaces the flat Solid(0x000000, 0.15) snap with
        // popup-equivalent breath. See editor_design_system.h's row-press-darken block for
        // the formula rationale + FLOOR-vs-BOOST divergence from modal pills.
        if (pressT > 0.0f) {
            const float k = EditorTiming::rowPressDarkenK * pressT;
            const float darkAlphaFloor =
                  EditorTiming::rowPressAlphaFloorBase
                + EditorTiming::rowPressAlphaFloorSlope * pressT;
            D2D1_COLOR_F bg = th.toolbarPillHoverBg;
            bg.r *= (1.0f - k);
            bg.g *= (1.0f - k);
            bg.b *= (1.0f - k);
            bg.a = std::max(bg.a, darkAlphaFloor);
            g_dynBrush->SetColor(alpha(bg, fade));
            g_rt->FillRoundedRectangle({r, EditorRadius::lg, EditorRadius::lg}, g_dynBrush);
        }

        // Checked-state accent bar — left edge marks the currently-set family.
        if (isCurrent) {
            const D2D1_RECT_F bar = {r.left + 2.0f, r.top + 4.0f,
                                      r.left + 5.0f, r.bottom - 4.0f};
            g_dynBrush->SetColor(alpha(th.inspectorAccent, fade));
            g_rt->FillRectangle(bar, g_dynBrush);
        }

        // Label.
        const wchar_t* label = (it.kind == PickerItemKind::Inherit)
                                  ? L"Default"
                                  : s_families[(size_t)it.familyIdx].c_str();
        D2D1_COLOR_F textCol = (it.kind == PickerItemKind::Inherit)
                                  ? th.inspectorKey      // muted — meta-action
                                  : th.textPrimary;
        g_dynBrush->SetColor(alpha(textCol, fade));
        // Label-rect depression on press — matches popup row's depression
        // (kModalPillPressDepressPx family; same 1.0 px Y dip at full press).
        const float depressY = pressT * EditorTiming::rowPressDepressPx;
        const D2D1_RECT_F lr = {r.left + kPickerItemTextPadX, r.top + depressY,
                                 r.right - kPickerItemTextPadX, r.bottom + depressY};
        // Family rows render their NAME IN THEIR OWN FONT. The per-family format cache
        // (s_familyFormats) is indexed parallel to s_families; entry can be null on rare
        // DirectWrite failures — fall back to the UI font in that case so the row still
        // reads (showing Segoe via MakeFmt's internal fallback would silently misrepresent
        // the family). The (inherit) row keeps the UI font — it's a meta-action, not a font
        // name.
        IDWriteTextFormat* fmt = g_fmtInspectorVal;
        if (it.kind == PickerItemKind::Family) {
            IDWriteTextFormat* perFamily = s_familyFormats[(size_t)it.familyIdx];
            if (perFamily) fmt = perFamily;
        }
        g_rt->DrawTextW(label, (UINT32)wcslen(label), fmt, lr, g_dynBrush);
    };

    g_rt->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (int i = kPickerHeaderItems; i < (int)s_visible.size(); ++i) {
        const D2D1_RECT_F r = VisibleItemScreenRect(i);
        // Cull rows fully outside the list area.
        if (r.bottom < clipRect.top || r.top > clipRect.bottom) continue;
        drawRow(i);
    }
    g_rt->PopAxisAlignedClip();

    for (int i = 0; i < kPickerHeaderItems && i < (int)s_visible.size(); ++i) drawRow(i);
}

Scrollbar::Params MakeScrollbarParams(float fade) {
    Scrollbar::Params p;
    // The scrollbar's "panel" is the list-area rect (not the full picker
    // panel) — only the list portion scrolls.
    p.panelRect        = {s_panelRect.left + kPickerPanelPad, s_listAreaTop,
                          s_panelRect.right - kPickerPanelPad,
                          s_listAreaTop + s_listAreaH};
    p.contentH         = s_contentH;
    p.scrollY          = s_scrollY;
    p.trackInsetTop    = 4.0f;
    p.trackInsetBottom = 4.0f;
    p.trackInsetRight  = 2.0f;
    p.trackW           = 4.0f;
    p.minThumbPx       = 24.0f;
    p.trackCol         = {1.0f, 1.0f, 1.0f, 0.06f};
    p.thumbColIdle     = {1.0f, 1.0f, 1.0f, 0.28f};
    p.thumbColHover    = {1.0f, 1.0f, 1.0f, 0.45f};
    p.thumbColDrag     = {1.0f, 1.0f, 1.0f, 0.70f};
    p.fade             = fade;
    return p;
}

// ─── Hit-testing ───────────────────────────────────────────────────────────

bool InPanel(float px, float py) {
    return px >= s_panelRect.left && px <= s_panelRect.right &&
           py >= s_panelRect.top  && py <= s_panelRect.bottom;
}

// Returns the visible-list index hit by the point, -1 if no hit (outside
// list area or on a separator / no-match sentinel).
int HitListRow(float px, float py) {
    if (px < s_panelRect.left + kPickerPanelPad ||
        px > s_panelRect.right - kPickerPanelPad) return -1;
    if (py < s_headerTop || py > s_listAreaTop + s_listAreaH) return -1;
    const bool inList = py >= s_listAreaTop;
    for (int i = 0; i < (int)s_visible.size(); ++i) {
        // A scrolled row under the pinned rows is hidden there; only pinned rows hit above the list.
        if (IsHeaderItem(i) == inList) continue;
        const D2D1_RECT_F r = VisibleItemScreenRect(i);
        if (r.right <= r.left || r.bottom <= r.top) continue;
        if (px >= r.left && px <= r.right &&
            py >= r.top  && py <= r.bottom) return i;
    }
    return -1;
}

}  // namespace

// ─── Public API ────────────────────────────────────────────────────────────

void Editor_ShowFontPicker(HWND                              hwnd,
                           D2D1_RECT_F                       anchorRect,
                           std::vector<std::wstring>         families,
                           std::wstring                      currentFamily,
                           std::function<void(std::wstring)> onPick)
{
    if (s_active) {
        OutputDebugStringW(L"[glazeline] font-picker: ShowFontPicker called "
                           L"while already active — drop\n");
        return;
    }

    s_active        = true;
    s_closing       = false;
    s_openT         = 0.0f;
    s_families      = std::move(families);
    // build per-family preview-format cache up front. Released in TearDown(). One-time cost
    // on open, ~300 IDWriteTextFormat instantiations.
    BuildFamilyFormats();
    s_currentFamily = std::move(currentFamily);
    s_onPick        = std::move(onPick);
    s_anchorRect    = anchorRect;
    s_searchBuffer.clear();
    s_searchCaret   = 0;
    s_scrollY       = 0.0f;
    s_scrollLastT   = g_animTime;
    s_focusIdx      = -1;
    s_hoverIdx      = -1;
    s_pressedIdx    = -1;
    s_sbDrag.active = false;
    s_sbHover       = false;

    // Pre-seed focus to the currently-selected family if present, else to
    // (inherit). RebuildVisible reads s_focusOnInherit / s_focusFamily.
    if (s_currentFamily.empty()) {
        s_focusOnInherit = true;
        s_focusFamily.clear();
    } else {
        s_focusOnInherit = false;
        s_focusFamily = s_currentFamily;
    }
    RebuildVisible();
    s_needsInitialFocusScroll = true;  // first ComputePanelRect call scrolls

    InvalidateRect(hwnd, nullptr, FALSE);
}

bool Editor_FontPicker_IsActive() {
    return s_active;
}

void Editor_FontPicker_StepAnim(float dt) {
    if (!s_active && s_openT <= 0.0f) return;
    const float target = s_closing ? 0.0f : 1.0f;
    const float sec    = s_closing ? EditorTiming::popupCloseSec : EditorTiming::popupOpenSec;
    s_openT = Editor_StepFade(s_openT, target, dt, sec);

    // completion — per-row press fade. Same target formula as popup (drag-off cancels:
    // pressedIdx == i && hoverIdx == i). Defensive resize keeps the vector aligned with
    // s_visible if a search rebuild reshaped the list since the last frame.
    if (s_itemPressT.size() != s_visible.size()) {
        s_itemPressT.resize(s_visible.size(), 0.0f);
    }
    for (size_t i = 0; i < s_itemPressT.size(); ++i) {
        const float pT = (!s_closing && s_pressedIdx == (int)i &&
                          s_hoverIdx == (int)i) ? 1.0f : 0.0f;
        s_itemPressT[i] = Editor_StepFade(s_itemPressT[i], pT, dt,
                                          EditorTiming::pressFadeSec);
    }

    if (s_closing && s_openT <= 0.001f) {
        // Tween complete — clear residual state.
        TearDown();
        // Test trace: the close tween is over (once: TearDown leaves the picker inactive).
        if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(L"[picker] closed which=font\n");
    }
}

void Editor_FontPicker_Render(float winW, float winH) {
    if (!g_rt || !g_dynBrush) return;
    if (s_openT <= 0.001f && !s_active) return;
    if (!g_fmtInspectorVal) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(s_openT);
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    // No dim backdrop. The picker reads as a lighter floating surface (closer to the
    // popup-menu vocabulary) rather than the modal's "editor paused — full attention here"
    // emphasis. Click-outside-dismiss still works against the panel rect; the user just
    // sees the editor underneath instead of a darkened background.

    ComputePanelRect(winW, winH);

    // Glass style: floating glass panel over an opaque black base.
    Editor_DrawFloatingGlass(s_panelRect, EditorRadius::panel, th.surfacePanel,
                             th.chromeWindowBg, fade);

    // Apply scissor to the panel rect so anything drawn out-of-bounds
    // doesn't bleed (defensive — the scrollbar + lozenge clip themselves).
    g_rt->PushAxisAlignedClip(s_panelRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // Search input.
    const D2D1_RECT_F searchRow = {
        s_panelRect.left  + kPickerPanelPad,
        s_panelRect.top   + kPickerPanelPad,
        s_panelRect.right - kPickerPanelPad,
        s_panelRect.top   + kPickerPanelPad + kPickerSearchRowH
    };
    DrawSearchInput(searchRow, th, fade);

    // List items + scrollbar.
    DrawListItems(th, fade);

    // Scrollbar overlay — only visible when content overflows. Brief peek
    // at picker-open (s_scrollLastT set to g_animTime in ShowFontPicker)
    // so the user notices scrollability; fades out after.
    constexpr double kSbHoldSec = 0.8;
    constexpr double kSbFadeSec = 0.4;
    float sbFade = 0.0f;
    if (s_sbDrag.active) {
        sbFade = 1.0f;
    } else if (s_scrollLastT >= 0.0) {
        const double elapsed = g_animTime - s_scrollLastT;
        if (elapsed < 0.0) sbFade = 1.0f;
        else if (elapsed < kSbHoldSec) sbFade = 1.0f;
        else if (elapsed < kSbHoldSec + kSbFadeSec) {
            sbFade = 1.0f - (float)((elapsed - kSbHoldSec) / kSbFadeSec);
        }
    }
    const Scrollbar::Params sbP = MakeScrollbarParams(fade * sbFade);
    const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
    Scrollbar::Draw(sbG, sbP, s_sbHover, s_sbDrag.active);

    g_rt->PopAxisAlignedClip();
}

bool Editor_FontPicker_OnKeyDown(HWND hwnd, WPARAM wParam) {
    if (!s_active) return false;
    if (s_closing) return true;  // swallow during close-out

    switch (wParam) {
    case VK_ESCAPE:
        StartDismissNoFire();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;

    case VK_RETURN: {
        if (!CommitFocused()) {
            // Focused item not selectable (no-match / separator) — no-op.
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    case VK_UP:
        s_focusIdx = AdvanceFocus(s_focusIdx, -1);
        if (s_focusIdx >= 0) {
            const PickerItem& fi = s_visible[(size_t)s_focusIdx];
            s_focusOnInherit = (fi.kind == PickerItemKind::Inherit);
            s_focusFamily = (fi.kind == PickerItemKind::Family)
                              ? s_families[(size_t)fi.familyIdx]
                              : std::wstring();
        }
        ScrollIntoView(s_focusIdx, s_scrollY, s_listAreaH, s_contentH);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;

    case VK_DOWN:
        s_focusIdx = AdvanceFocus(s_focusIdx, +1);
        if (s_focusIdx >= 0) {
            const PickerItem& fi = s_visible[(size_t)s_focusIdx];
            s_focusOnInherit = (fi.kind == PickerItemKind::Inherit);
            s_focusFamily = (fi.kind == PickerItemKind::Family)
                              ? s_families[(size_t)fi.familyIdx]
                              : std::wstring();
        }
        ScrollIntoView(s_focusIdx, s_scrollY, s_listAreaH, s_contentH);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;

    case VK_HOME:
        if (s_searchCaret != 0) {
            s_searchCaret = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    case VK_END:
        if (s_searchCaret != (int)s_searchBuffer.size()) {
            s_searchCaret = (int)s_searchBuffer.size();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;

    case VK_LEFT:
        if (s_searchCaret > 0) {
            s_searchCaret--;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    case VK_RIGHT:
        if (s_searchCaret < (int)s_searchBuffer.size()) {
            s_searchCaret++;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;

    case VK_BACK:
        if (s_searchCaret > 0) {
            s_searchBuffer.erase((size_t)s_searchCaret - 1, 1);
            s_searchCaret--;
            RebuildVisible();
            s_scrollY = ClampScroll(s_scrollY, VisibleContentHeight(),
                                     s_listAreaH);
            ScrollIntoView(s_focusIdx, s_scrollY, s_listAreaH,
                            VisibleContentHeight());
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;

    case VK_DELETE:
        if (s_searchCaret < (int)s_searchBuffer.size()) {
            s_searchBuffer.erase((size_t)s_searchCaret, 1);
            RebuildVisible();
            s_scrollY = ClampScroll(s_scrollY, VisibleContentHeight(),
                                     s_listAreaH);
            ScrollIntoView(s_focusIdx, s_scrollY, s_listAreaH,
                            VisibleContentHeight());
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;

    case VK_SPACE:
        // Spotlight convention: VK_SPACE is a printable char, NOT a commit.
        // WM_CHAR will insert the space into the buffer; we swallow the
        // keydown here so it doesn't reach a commit branch.
        return true;
    }
    // Eat all other keys while the picker is up.
    return true;
}

bool Editor_FontPicker_OnChar(HWND hwnd, wchar_t ch) {
    if (!s_active || s_closing) return false;
    // Reject control characters (newline, tab, escape, backspace, etc. —
    // those route via WM_KEYDOWN and are NOT buffer characters).
    if (ch < 0x20 || ch == 0x7F) return false;

    s_searchBuffer.insert((size_t)s_searchCaret, 1, ch);
    s_searchCaret++;
    RebuildVisible();
    s_scrollY = ClampScroll(s_scrollY, VisibleContentHeight(), s_listAreaH);
    ScrollIntoView(s_focusIdx, s_scrollY, s_listAreaH, VisibleContentHeight());
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_FontPicker_OnLButtonDown(HWND hwnd, LPARAM lParam,
                                     float winW, float winH)
{
    if (!s_active) return false;
    if (s_closing) return true;
    (void)winW; (void)winH;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);

    // Scrollbar thumb / track interaction.
    if (InPanel(px, py)) {
        const Scrollbar::Params sbP = MakeScrollbarParams(1.0f);
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        if (Scrollbar::HitThumb(sbG, px, py)) {
            Scrollbar::BeginDrag(s_sbDrag, sbG, py, s_scrollY);
            s_scrollLastT = g_animTime;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        const int trackDir = Scrollbar::HitTrackPage(sbG, px, py);
        if (trackDir != 0) {
            const float step = Scrollbar::PageStep(sbG);
            s_scrollY += (float)trackDir * step;
            s_scrollY = std::clamp(s_scrollY, 0.0f, sbG.overflow);
            s_scrollLastT = g_animTime;
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }

    // Row click.
    const int hit = HitListRow(px, py);
    if (hit >= 0 && IsVisibleSelectable(hit)) {
        s_focusIdx   = hit;
        s_pressedIdx = hit;
        const PickerItem& fi = s_visible[(size_t)hit];
        s_focusOnInherit = (fi.kind == PickerItemKind::Inherit);
        s_focusFamily = (fi.kind == PickerItemKind::Family)
                          ? s_families[(size_t)fi.familyIdx]
                          : std::wstring();
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Click inside panel but not on a selectable row → swallow (no
    // dismiss; keeps the picker focused even if the user clicks the
    // search row chrome).
    if (InPanel(px, py)) {
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Click outside panel → dismiss with no callback.
    StartDismissNoFire();
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_FontPicker_OnLButtonUp(HWND hwnd, LPARAM lParam,
                                   float winW, float winH)
{
    if (!s_active) return false;
    if (s_closing) return true;
    (void)winW; (void)winH;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);

    // End scrollbar drag.
    if (s_sbDrag.active) {
        Scrollbar::EndDrag(s_sbDrag);
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Row commit on press+release-over-same-row.
    if (s_pressedIdx >= 0) {
        const int hit = HitListRow(px, py);
        const int idx = s_pressedIdx;
        s_pressedIdx = -1;
        ReleaseCapture();
        if (hit == idx && IsVisibleSelectable(idx)) {
            CommitFocused();
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    return true;
}

bool Editor_FontPicker_OnMouseMove(HWND hwnd, LPARAM lParam,
                                   float winW, float winH)
{
    if (!s_active) return false;
    (void)winW; (void)winH;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);

    // Scrollbar drag updates scrollY.
    if (s_sbDrag.active) {
        const Scrollbar::Params sbP = MakeScrollbarParams(1.0f);
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        s_scrollY = Scrollbar::UpdateDrag(s_sbDrag, py);
        s_scrollY = std::clamp(s_scrollY, 0.0f, sbG.overflow);
        s_scrollLastT = g_animTime;
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Scrollbar hover tint.
    bool newSbHover = false;
    if (InPanel(px, py)) {
        const Scrollbar::Params sbP = MakeScrollbarParams(1.0f);
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        if (Scrollbar::HitThumb(sbG, px, py)) newSbHover = true;
    }
    if (newSbHover != s_sbHover) {
        s_sbHover = newSbHover;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    // Row hover.
    const int newHover = HitListRow(px, py);
    if (newHover != s_hoverIdx) {
        s_hoverIdx = newHover;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

bool Editor_FontPicker_OnMouseWheel(HWND hwnd, WPARAM wParam, LPARAM lParam) {
    if (!s_active || s_closing) return false;
    const int delta = (short)HIWORD(wParam);
    // lParam carries SCREEN coords; convert to client to check cursor-in-list.
    POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
    ScreenToClient(hwnd, &pt);
    if (pt.x < s_panelRect.left || pt.x > s_panelRect.right ||
        pt.y < s_panelRect.top  || pt.y > s_panelRect.bottom)
    {
        // Outside the picker — swallow so the wheel doesn't pan the canvas
        // underneath.
        return true;
    }
    // Scroll the list. WHEEL_DELTA = 120 per notch; 3 rows per notch is a
    // comfortable speed for browsing.
    const float notches = (float)delta / (float)WHEEL_DELTA;
    s_scrollY -= notches * (kPickerItemRowH * 3.0f);
    s_scrollY = ClampScroll(s_scrollY, s_contentH, s_listAreaH);
    s_scrollLastT = g_animTime;
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}
