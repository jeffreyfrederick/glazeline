// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor left panel (phase 2a; the strip's tree, format 2 step 4).
//
// The frame's left column in Design mode (GLAZELINE_REDESIGN.md section 6): the LAYOUT list,
// then the ADD buttons. The list is the strip's tree in order: the strip itself first
// ("Strip · 1280 × 48" with its direction beside it), then its items indented under it,
// the brand and the clock in the places they sit on the strip. Each row shows its size
// along its container: a width in an Across container, a height ("64 tall") in a Stacked
// one, or Fill. Each row starts with a small glyph for what it is (strip, zone, container
// by its direction, grid, brand, clock), drawn in code in the row's text color. The list
// reads the active profile's debugRects (the compiled layout, in tree order), so it always
// matches the canvas; clicking a row selects the same thing a canvas click does (a widget
// through Editor_SelectChrome). When every item along a container is Fixed and there is
// room left, the caption under the list says so ("The strip has 120 px free.", format 2
// step 5); the SIZE card has the way back to Fill.
//
// ADD: Zone and Container (Editor_Structure_AddPlacement decides where), plus Brand or
// Clock while that widget is off the strip (Editor_Widget_Add).
//
// Geometry comes from Clay; the panel paints its own glass. Hit rects are published every
// frame and read by editor_input through the Editor_LeftPanel_* entry points.
//
// Not yet here (later steps): the theme card and scrolling a list longer than the panel
// (rows past the bottom are cut).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_chrome.h"

#include <algorithm>
#include <cmath>
#include <dwrite_1.h>   // IDWriteTextLayout1::SetCharacterSpacing
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "editor_theme.h"
#include "editor_design_system.h"
#include "editor_pill.h"
#include "editor_surface.h"
#include "editor_constants.h"   // Editor_StepFade, Editor_EaseOutCubic
#include "editor_input.h"       // g_editorSelectIdx, g_selectedRectIdx, Editor_ActiveProfileMut
#include "editor_inspector.h"   // Editor_Inspector_FlushOnFocusChange
#include "editor_overlay.h"     // g_editorTheme, g_dynBrush
#include "editor_widgets.h"     // the widget table, Editor_Widget_Add
#include "editor_structure.h"   // Editor_Structure_StripIsEmpty
#include "../chrome/editor_clay.h"
#include "../render/render_d2d.h"

namespace {

constexpr int   kMaxRows          = 64;     // rows drawn; more are cut at the panel bottom
constexpr int   kAddButtonCount   = 2;      // Zone, Container (always shown)
// Every Add button: Zone and Container, then one per widget that is not on the strip.
constexpr int   kAddSlotCount     = kAddButtonCount + kWidgetCount;
constexpr int   kAddPerRow        = 2;      // Add buttons share a row two at a time
constexpr float kHoverFadeSec     = 0.10f;  // animation timing (strictness-rule exception)
// A hovered, unselected row shows a faint pill at this fraction of the plain pill's
// strength, as a hovered segment does.
constexpr float kRowHoverStrength = 0.5f;

struct AddButton { const wchar_t* w; const char* u8; ToolRailCmd cmd; };
const AddButton kAddButtons[kAddButtonCount] = {
    { L"Zone",      "Zone",      TRC_AddZone      },
    { L"Container", "Container", TRC_AddContainer },
};

const wchar_t kSizesCaption[] =
    L"Numbers are sizes along the container: widths in an Across container, heights in a "
    L"Stacked one.";
const wchar_t kEmptyCaption[] = L"The strip is empty.";
// The ADD caption names where Add puts a new item (Editor_Structure_AddPlacement).
const wchar_t kAddCaptionAfter[]  = L"New items go right after the selection.";
const wchar_t kAddCaptionInside[] = L"New items go inside the selected container.";
const wchar_t kAddCaptionEnd[]    = L"New items go at the end of the strip.";

// The small glyph at the left of a row, for what the row is. Drawn in code (no image
// files), in the row's own text color, so it follows the row's states. A container's glyph
// shows its direction: Across bars side by side, Stacked bars one above another. A zone is an
// area with text in it (not a square, which would read as an empty checkbox).
enum class RowIcon { None, Strip, Zone, ContainerAcross, ContainerStacked, Grid, Brand, Clock };

// The glyph's box: 12 px square (the s12 value), smaller than iconSize so the strip's row
// still fits "Strip · 960 × 320" and its direction in the panel's width.
constexpr float kIconBox         = (float)EditorSpacing::s12;
// Glyph geometry inside the box. Drawing sizes, not layout spacing.
constexpr float kIconRadius      = 2.5f;   // corner of the zone and strip outlines
constexpr float kIconZoneH       = 10.0f;  // the zone glyph: an area this tall...
constexpr float kIconTextIn      = 3.0f;   // ...with two text lines this far in from its sides,
constexpr float kIconTextShort   = 2.0f;   // the second line this much shorter (a paragraph end),
constexpr float kIconTextUp      = 1.0f;   // the first line this far above the middle,
constexpr float kIconTextDown    = 2.0f;   // the second this far below it
constexpr float kIconStripH      = 8.0f;   // the strip glyph: a wide bar this tall...
constexpr float kIconStripLineIn = 3.0f;   // ...with a line across it, this far in from each end
constexpr float kIconBarGap      = 1.5f;   // between a container glyph's three bars
constexpr int   kIconBarCount    = 3;
constexpr float kIconGridGap     = 2.0f;   // between a grid glyph's four cells
constexpr float kIconBarRadius   = 1.0f;   // corner of a bar or a grid cell
constexpr float kIconClockHandUp = 3.5f;   // the clock's hands: up to twelve...
constexpr float kIconClockHandR  = 2.5f;   // ...and right toward three
constexpr float kIconBrandTurn   = 45.0f;  // the brand glyph: a square turned to a diamond
constexpr float kIconBrandSide   = 8.0f;   // the diamond's side (its points just fit the area)

// One list row: a compiled rect (debugIdx) or a widget (widget, an index into the widget
// table). Rebuilt every frame from the profile.
enum class RowGroup { Strip, Zones, Widgets };
struct Row {
    int          debugIdx = -1;
    int          widget   = -1;
    int          level    = 0;
    RowGroup     group    = RowGroup::Zones;
    RowIcon      icon     = RowIcon::None;
    bool         isGroup  = false;   // the strip or a container: small spaced capitals
    std::wstring name, size;
    std::string  nameU8, sizeU8;
};
Row         s_rows[kMaxRows];
int         s_rowCount = 0;
D2D1_RECT_F s_rowRects[kMaxRows] = {};
RowIcon     s_rowIconDrawn[kMaxRows] = {};   // the glyph each row drew this frame (test trace)
float       s_rowHoverT[kMaxRows] = {};
int         s_hoverRow = -1;   // index into s_rows

// Add buttons this frame, in order: what each does and its rect.
struct AddSlot { const wchar_t* w; const char* u8; int button; int widget; };   // one of the two >= 0
AddSlot     s_addSlots[kAddSlotCount] = {};
int         s_addCount = 0;
D2D1_RECT_F s_addRects[kAddSlotCount] = {};
int         s_hoverAdd = -1;
float       s_addHoverT[kAddSlotCount] = {};
D2D1_RECT_F s_listClip = {0, 0, 0, 0};

// Wrapped captions, laid out again only when their text or width changes.
struct CaptionCache { std::wstring text; float width = -1.0f; IDWriteTextLayout* layout = nullptr; };
CaptionCache s_captions[3];

std::string Utf8(const std::wstring& w)
{
    if (w.empty()) return std::string(" ");
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0,
                                      nullptr, nullptr);
    std::string s((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n,
                                   nullptr, nullptr);
    return s;
}

std::string Utf8(const wchar_t* w) { return Utf8(std::wstring(w)); }

// The plain name of a rect's row: the zone's name, "Container · Across" for a container, or
// the grid's shape (grids exist only in the test fixtures).
std::wstring RowName(const LayoutDebugRect& d)
{
    if (!d.isContainer) return Editor_ZonePlainName(d.zoneId);
    if (d.type == LayoutType::Grid) {
        wchar_t b[32];
        swprintf_s(b, L"Grid %d×%d", d.columns, d.rows);
        return b;
    }
    return std::wstring(L"Container · ") + Editor_DirectionName(d.type);
}

// Tree level of a row: the number of containers above it. LayoutDebugRect::depth counts
// nested containers only (a leaf carries its container's depth), so the list walks the
// parent chain instead. The step cap guards against a malformed chain.
int RowLevel(const DisplayProfile& p, int idx)
{
    int level = 0;
    int cur = p.debugRects[(size_t)idx].parentIdx;
    const int n = (int)p.debugRects.size();
    while (cur >= 0 && cur < n && level < n) {
        ++level;
        cur = p.debugRects[(size_t)cur].parentIdx;
    }
    return level;
}

// The size shown at the right of a row, along its container: "Fill" for an item that
// shares the spare room, else its width in an Across container or "64 tall" in a Stacked
// one; both numbers in a grid.
std::wstring RowSize(const LayoutDebugRect& d)
{
    const LayoutType pt = d.editParent ? d.editParent->type : LayoutType::Unset;
    if (d.editChild && MainIsFill(*d.editChild, pt)) return L"Fill";
    wchar_t b[32];
    if (pt == LayoutType::Row)         swprintf_s(b, L"%.0f", d.outerW);
    else if (pt == LayoutType::Column) swprintf_s(b, L"%.0f tall", d.outerH);
    else                               swprintf_s(b, L"%.0f × %.0f", d.outerW, d.outerH);
    return b;
}

// The "N px free" line under the list (decision 5), when every item along a container is
// Fixed and the container is bigger: the strip's, else the selected container's, else the
// first container with room left. Empty when there is none. Under the list rather than on a
// row, where the name and the size already fill the panel's width.
std::wstring FreeLine(const DisplayProfile& p)
{
    int idx = -1, px = 0;
    auto tryIdx = [&](int i) {
        if (idx >= 0 || i < 0 || i >= (int)p.debugRects.size()) return;
        const int f = Editor_Size_FreePx(p, i);
        if (f > 0) { idx = i; px = f; }
    };
    tryIdx(0);
    if (g_editorSelectIdx > 0 && g_editorSelectIdx < (int)p.debugRects.size() &&
        p.debugRects[(size_t)g_editorSelectIdx].isContainer)
        tryIdx(g_editorSelectIdx);
    for (int i = 1; i < (int)p.debugRects.size(); ++i)
        if (p.debugRects[(size_t)i].isContainer) tryIdx(i);
    if (idx < 0) return std::wstring();
    wchar_t b[128];
    if (idx == 0) swprintf_s(b, L"The strip has %d px free.", px);
    else          swprintf_s(b, L"%ls has %d px free.", RowName(p.debugRects[(size_t)idx]).c_str(), px);
    return b;
}

// The glyph for a compiled rect's row: a zone, or a container by its direction.
RowIcon RowIconFor(const LayoutDebugRect& d)
{
    if (!d.isContainer)               return RowIcon::Zone;
    if (d.type == LayoutType::Grid)   return RowIcon::Grid;
    if (d.type == LayoutType::Column) return RowIcon::ContainerStacked;
    return RowIcon::ContainerAcross;
}

const wchar_t* IconWord(RowIcon k)
{
    switch (k) {
        case RowIcon::Strip:            return L"strip";
        case RowIcon::Zone:             return L"zone";
        case RowIcon::ContainerAcross:
        case RowIcon::ContainerStacked: return L"container";
        case RowIcon::Grid:             return L"grid";
        case RowIcon::Brand:            return L"brand";
        case RowIcon::Clock:            return L"clock";
        default:                        return L"none";
    }
}

// Paints a row's glyph centered in its kIconBox box, in the brush's current color, with
// hairline strokes on half pixels so straight lines stay crisp.
void DrawRowIcon(RowIcon kind, const D2D1_RECT_F& box)
{
    const float w  = EditorStroke::hairline;
    const float hw = 0.5f * w;
    const float cx = std::round(0.5f * (box.left + box.right));
    const float cy = std::round(0.5f * (box.top + box.bottom));
    const float half = std::round(0.5f * (box.right - box.left));   // 6 px
    // The drawing area, its edges on half pixels.
    const D2D1_RECT_F a = {cx - half + hw, cy - half + hw, cx + half - hw, cy + half - hw};
    ID2D1Brush* b = g_dynBrush;
    switch (kind) {
        case RowIcon::Zone: {
            // An area with text in it: a rounded rectangle and two short lines.
            const float zh = std::round(0.5f * kIconZoneH);
            const D2D1_RECT_F r = {a.left, cy - zh + hw, a.right, cy + zh - hw};
            g_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, kIconRadius, kIconRadius), b, w);
            const float x0 = r.left + kIconTextIn, x1 = r.right - kIconTextIn;
            const float y0 = cy - kIconTextUp + hw, y1 = cy + kIconTextDown + hw;
            g_rt->DrawLine({x0, y0}, {x1, y0}, b, w);
            g_rt->DrawLine({x0, y1}, {x1 - kIconTextShort, y1}, b, w);
            break;
        }
        case RowIcon::Strip: {
            const float sh = std::round(0.5f * kIconStripH);
            const D2D1_RECT_F r = {a.left, cy - sh + hw, a.right, cy + sh - hw};
            g_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, kIconRadius, kIconRadius), b, w);
            g_rt->DrawLine({r.left + kIconStripLineIn, cy + hw}, {r.right - kIconStripLineIn, cy + hw}, b, w);
            break;
        }
        case RowIcon::ContainerAcross:
        case RowIcon::ContainerStacked: {
            const bool across = kind == RowIcon::ContainerAcross;
            const float span = a.right - a.left;
            const float bar  = (span - kIconBarGap * (kIconBarCount - 1)) / kIconBarCount;
            for (int i = 0; i < kIconBarCount; ++i) {
                const float o = i * (bar + kIconBarGap);
                const D2D1_RECT_F r = across ? D2D1_RECT_F{a.left + o, a.top, a.left + o + bar, a.bottom}
                                             : D2D1_RECT_F{a.left, a.top + o, a.right, a.top + o + bar};
                g_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, kIconBarRadius, kIconBarRadius), b, w);
            }
            break;
        }
        case RowIcon::Grid: {
            const float cell = 0.5f * (a.right - a.left - kIconGridGap);
            for (int i = 0; i < 4; ++i) {
                const float x = a.left + (i % 2) * (cell + kIconGridGap);
                const float y = a.top  + (i / 2) * (cell + kIconGridGap);
                g_rt->DrawRoundedRectangle(D2D1::RoundedRect({x, y, x + cell, y + cell}, kIconBarRadius,
                                                             kIconBarRadius), b, w);
            }
            break;
        }
        case RowIcon::Clock: {
            const float rr = half - hw;
            g_rt->DrawEllipse(D2D1::Ellipse({cx, cy}, rr, rr), b, w);
            g_rt->DrawLine({cx + hw, cy + hw}, {cx + hw, cy + hw - kIconClockHandUp}, b, w);
            g_rt->DrawLine({cx + hw, cy + hw}, {cx + hw + kIconClockHandR, cy + hw}, b, w);
            break;
        }
        case RowIcon::Brand: {
            D2D1_MATRIX_3X2_F m;
            g_rt->GetTransform(&m);
            g_rt->SetTransform(D2D1::Matrix3x2F::Rotation(kIconBrandTurn, {cx, cy}) * m);
            const float s = 0.5f * kIconBrandSide;
            g_rt->DrawRoundedRectangle(D2D1::RoundedRect({cx - s, cy - s, cx + s, cy + s}, kIconBarRadius,
                                                         kIconBarRadius), b, w);
            g_rt->SetTransform(m);
            break;
        }
        default: break;
    }
}

void AddRow(Row r)
{
    if (s_rowCount >= kMaxRows) return;
    r.nameU8 = Utf8(r.name);
    r.sizeU8 = Utf8(r.size);
    s_rows[s_rowCount++] = std::move(r);
}

// The widget rows that sit before (start) or after (end) the strip's content item.
void AddWidgetRows(const DisplayProfile& p, bool start)
{
    const int ci = StripContentIndex(p);
    const auto& items = p.strip.children;
    for (int i = 0; i < (int)items.size(); ++i) {
        if (items[(size_t)i].widget == StripWidget::None) continue;
        if ((ci >= 0 && i < ci) != start) continue;
        for (int k = 0; k < kWidgetCount; ++k) {
            const WidgetInfo& wi = Editor_Widget_InfoAt(k);
            if (wi.item != items[(size_t)i].widget) continue;
            const D2D1_RECT_F cr = Editor_ChromeRect(Editor_Widget_Sel(wi.kind));
            if (cr.right <= cr.left) break;
            Row r;
            r.widget = k;
            r.level  = 1;
            r.group  = RowGroup::Widgets;
            r.icon   = wi.kind == WidgetKind::Brand ? RowIcon::Brand : RowIcon::Clock;
            r.name   = wi.name;
            wchar_t b[16];
            swprintf_s(b, L"%.0f", cr.right - cr.left);
            r.size   = b;
            AddRow(std::move(r));
            break;
        }
    }
}

void BuildRows(const DisplayProfile& p)
{
    s_rowCount = 0;
    if (p.debugRects.empty()) return;
    {
        const LayoutDebugRect& root = p.debugRects[0];
        Row r;
        r.debugIdx = 0;
        r.group    = RowGroup::Strip;
        r.icon     = RowIcon::Strip;
        r.isGroup  = true;
        wchar_t b[64];
        swprintf_s(b, L"Strip · %.0f × %.0f", root.outerW, root.outerH);
        r.name = b;
        r.size = Editor_DirectionName(root.type);
        AddRow(std::move(r));
    }
    AddWidgetRows(p, /*start=*/true);
    for (int i = 1; i < (int)p.debugRects.size(); ++i) {
        const LayoutDebugRect& d = p.debugRects[(size_t)i];
        Row r;
        r.debugIdx = i;
        r.level    = RowLevel(p, i);
        r.isGroup  = d.isContainer;
        r.icon     = RowIconFor(d);
        r.name     = RowName(d);
        r.size     = RowSize(d);
        AddRow(std::move(r));
    }
    AddWidgetRows(p, /*start=*/false);
}

bool RowSelected(const Row& r)
{
    if (r.widget >= 0)
        return g_editorSelectIdx < 0 &&
               g_editorChromeSel == Editor_Widget_Sel(Editor_Widget_InfoAt(r.widget).kind);
    return r.debugIdx == g_editorSelectIdx;
}

const wchar_t* GroupWord(RowGroup g)
{
    return g == RowGroup::Strip ? L"strip" : g == RowGroup::Widgets ? L"widgets" : L"zones";
}

// A wrapped caption laid out at `width` (cached until the width changes).
IDWriteTextLayout* CaptionLayout(int slot, const wchar_t* text, float width)
{
    CaptionCache& c = s_captions[slot];
    if (c.layout && c.text == text && c.width == width) return c.layout;
    if (c.layout) { c.layout->Release(); c.layout = nullptr; }
    c.text = text;
    c.width = width;
    if (g_dw && g_fmtInspectorVal && width > 0.0f &&
        SUCCEEDED(g_dw->CreateTextLayout(text, (UINT32)wcslen(text), g_fmtInspectorVal, width,
                                         10000.0f, &c.layout)) && c.layout)
    {
        c.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        c.layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        c.layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    return c.layout;
}

// Small spaced capitals for a section label, the inspector's header style: SemiBold 11
// with the same half-pixel trailing letter spacing.
constexpr float kSectionLabelTracking = 0.5f;
void DrawSectionLabel(const wchar_t* text, const D2D1_RECT_F& r, D2D1_COLOR_F c)
{
    g_dynBrush->SetColor(c);
    const UINT32 len = (UINT32)wcslen(text);
    IDWriteTextLayout* lay = nullptr;
    if (g_dw && SUCCEEDED(g_dw->CreateTextLayout(text, len, g_fmtInspectorHeader,
                                                 r.right - r.left, r.bottom - r.top, &lay)) && lay) {
        IDWriteTextLayout1* lay1 = nullptr;
        if (SUCCEEDED(lay->QueryInterface(__uuidof(IDWriteTextLayout1), (void**)&lay1)) && lay1) {
            lay1->SetCharacterSpacing(0.0f, kSectionLabelTracking, 0.0f, DWRITE_TEXT_RANGE{0, len});
            lay1->Release();
        }
        // Centered in its box: a section header's box hugs the text, a container row's
        // name box is the row's height.
        lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        g_rt->DrawTextLayout({r.left, r.top}, lay, g_dynBrush);
        lay->Release();
        return;
    }
    g_rt->DrawTextW(text, len, g_fmtInspectorHeader, r, g_dynBrush);
}

}  // namespace

void RenderLeftPanel(const DisplayProfile& p, float winW, float winH, float dt)
{
    s_rowCount = 0;
    s_addCount = 0;
    for (auto& r : s_addRects) r = {0, 0, 0, 0};
    for (auto& r : s_rowRects) r = {0, 0, 0, 0};
    for (auto& k : s_rowIconDrawn) k = RowIcon::None;
    if (!g_rt || !g_dynBrush || !g_fmtInspectorHeader || !g_fmtInspectorVal) return;
    if (g_leftPanelOpenT <= 0.001f) return;

    const D2D1_RECT_F outer = Editor_LeftPanelRect(winW, winH);
    if (outer.right - outer.left < 40.0f) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(g_leftPanelOpenT);
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    Editor_DrawGlass(outer, EditorRadius::panel, th.surfaceChrome, fade);

    BuildRows(p);
    const int n = s_rowCount;
    const bool empty = Editor_Structure_StripIsEmpty(p);
    for (int i = 0; i < kAddButtonCount; ++i)
        s_addSlots[s_addCount++] = {kAddButtons[i].w, kAddButtons[i].u8, i, -1};
    for (int k = 0; k < kWidgetCount; ++k) {
        const WidgetInfo& wi = Editor_Widget_InfoAt(k);
        if (!Editor_Widget_IsOnStrip(p, wi.kind))
            s_addSlots[s_addCount++] = {wi.name, wi.nameU8, -1, k};
    }
    static const std::string s_afterU8  = Utf8(kAddCaptionAfter);
    static const std::string s_insideU8 = Utf8(kAddCaptionInside);
    static const std::string s_endU8    = Utf8(kAddCaptionEnd);
    const wchar_t* addCaption = kAddCaptionEnd;
    const std::string* addCaptionU8 = &s_endU8;
    if (g_editorChromeSel != EditorChromeSel::None) {
        addCaption = kAddCaptionAfter; addCaptionU8 = &s_afterU8;
    } else if (g_editorSelectIdx > 0 && g_editorSelectIdx < (int)p.debugRects.size()) {
        const bool inside = p.debugRects[(size_t)g_editorSelectIdx].isContainer;
        addCaption   = inside ? kAddCaptionInside : kAddCaptionAfter;
        addCaptionU8 = inside ? &s_insideU8 : &s_afterU8;
    }
    // The list's caption: what the numbers mean, then any free room.
    static std::wstring s_listCaption;
    static std::string  s_listCaptionU8;
    if (empty) {
        s_listCaption = kEmptyCaption;
    } else {
        s_listCaption = kSizesCaption;
        const std::wstring free = FreeLine(p);
        if (!free.empty()) s_listCaption += L" " + free;
    }
    s_listCaptionU8 = Utf8(s_listCaption);
    const char* listCaptionU8 = s_listCaptionU8.c_str();
    const wchar_t* listCaption = s_listCaption.c_str();

    // ── Layout (Clay) ──────────────────────────────────────────────────────
    // Tokens: one content gutter paddingPanel (s16); sections gapSection (s16) apart; a
    // section's label, body and caption gapTight (s8) apart; rows listRowHeight tall,
    // gapInline (s4) apart, padded s8 (left, before the glyph) plus s16 per tree level and
    // s12 (right); in a row the 12 px glyph, gapTight (s4 + s4) to the name, gapInline (s4)
    // to the size; Add buttons controlHeight tall, gapTight apart.
    const uint16_t pad     = (uint16_t)EditorSemantic::paddingPanel;
    const uint16_t secGap  = (uint16_t)EditorSemantic::gapSection;
    const uint16_t tight   = (uint16_t)EditorSemantic::gapTight;
    const uint16_t rowGap  = (uint16_t)EditorSemantic::gapInline;
    const uint16_t rowPad  = (uint16_t)EditorSpacing::s12;
    const uint16_t indent  = (uint16_t)EditorSpacing::s16;
    const uint16_t rowH    = (uint16_t)EditorSize::listRowHeight;
    const uint16_t ctlH    = (uint16_t)EditorSize::controlHeight;
    const uint16_t iconSz  = (uint16_t)kIconBox;
    const uint16_t iconPad = (uint16_t)EditorSpacing::s8;
    const uint16_t iconGap = (uint16_t)EditorSpacing::s4;
    Editor_Clay_Begin(outer);
    CLAY({ .id = CLAY_ID("lpRoot"),
           .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() },
                       .padding = CLAY_PADDING_ALL(pad),
                       .childGap = secGap,
                       .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
        CLAY({ .id = CLAY_ID("lpZones"),
               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() },
                           .childGap = tight,
                           .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
            CLAY({ .id = CLAY_ID("lpZonesHead"),
                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() } } }) {
                CLAY_TEXT(CLAY_STRING("LAYOUT"),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_SECTION_LABEL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
            CLAY({ .id = CLAY_ID("lpList"),
                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() },
                               .childGap = rowGap,
                               .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
                for (int i = 0; i < n; ++i) {
                    const Row& row = s_rows[i];
                    CLAY({ .id = CLAY_IDI("lpRow", i),
                           .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIXED(rowH) },
                                       .padding = { .left  = (uint16_t)(iconPad + indent * row.level),
                                                    .right = rowPad },
                                       .childGap = rowGap,
                                       .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                        // The glyph, then gapTight to the name (rowGap plus its own s4).
                        CLAY({ .id = CLAY_IDI("lpIconSlot", i),
                               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                                           .padding = { .right = iconGap } } }) {
                            CLAY({ .id = CLAY_IDI("lpIcon", i),
                                   .layout = { .sizing = { .width = CLAY_SIZING_FIXED(iconSz), .height = CLAY_SIZING_FIXED(iconSz) } } }) {}
                        }
                        CLAY({ .id = CLAY_IDI("lpName", i),
                               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() } } }) {
                            CLAY_TEXT(Editor_Clay_Str(row.nameU8.c_str()),
                                      CLAY_TEXT_CONFIG({ .fontId = row.isGroup ? EC_FONT_SECTION_LABEL
                                                                               : EC_FONT_INSPECTOR_VAL,
                                                         .wrapMode = CLAY_TEXT_WRAP_NONE }));
                        }
                        CLAY({ .id = CLAY_IDI("lpWidth", i),
                               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_GROW() } } }) {
                            CLAY_TEXT(Editor_Clay_Str(row.sizeU8.c_str()),
                                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_INSPECTOR_VAL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                        }
                    }
                }
            }
            CLAY({ .id = CLAY_ID("lpHint"),
                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() } } }) {
                CLAY_TEXT(Editor_Clay_Str(listCaptionU8),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_INSPECTOR_VAL, .wrapMode = CLAY_TEXT_WRAP_WORDS }));
            }
        }
        CLAY({ .id = CLAY_ID("lpAdd"),
               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() },
                           .childGap = tight,
                           .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
            CLAY({ .id = CLAY_ID("lpAddHead"),
                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() } } }) {
                CLAY_TEXT(CLAY_STRING("ADD"),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_SECTION_LABEL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
            // Two buttons a row, gapTight apart both ways; a lone last button keeps half the
            // row (an empty cell beside it), so every button is the same width.
            for (int row = 0; row * kAddPerRow < s_addCount; ++row) {
                CLAY({ .id = CLAY_IDI("lpAddRow", row),
                       .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() },
                                   .childGap = tight } }) {
                    for (int c = 0; c < kAddPerRow; ++c) {
                        const int i = row * kAddPerRow + c;
                        if (i >= s_addCount) {
                            CLAY({ .id = CLAY_IDI("lpAddGap", i),
                                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIXED(ctlH) } } }) {}
                            continue;
                        }
                        CLAY({ .id = CLAY_IDI("lpAddBtn", i),
                               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIXED(ctlH) },
                                           .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } } }) {
                            CLAY_TEXT(Editor_Clay_Str(s_addSlots[i].u8),
                                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                        }
                    }
                }
            }
            CLAY({ .id = CLAY_ID("lpAddHint"),
                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() } } }) {
                CLAY_TEXT(Editor_Clay_Str(addCaptionU8->c_str()),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_INSPECTOR_VAL, .wrapMode = CLAY_TEXT_WRAP_WORDS }));
            }
        }
    }
    Editor_Clay_End();

    // ── Paint ──────────────────────────────────────────────────────────────
    const D2D1_COLOR_F labelCol = alpha(th.inspectorHeader, fade);   // same as the inspector
    DrawSectionLabel(L"LAYOUT", Editor_Clay_RectById("lpZonesHead"), labelCol);

    // Rows past the panel's content edge are cut, not drawn over the Add section.
    const D2D1_RECT_F list = Editor_Clay_RectById("lpList");
    s_listClip = {list.left, list.top, list.right,
                  std::min(list.bottom, outer.bottom - EditorSemantic::paddingPanel)};
    g_rt->PushAxisAlignedClip(s_listClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (int i = 0; i < n; ++i) {
        const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("lpRow", (uint32_t)i);
        if (r.top >= s_listClip.bottom) break;
        const Row& row = s_rows[i];
        const bool selected = RowSelected(row);
        s_rowHoverT[i] = Editor_StepFade(s_rowHoverT[i], (s_hoverRow == i) ? 1.0f : 0.0f, dt,
                                         kHoverFadeSec);
        const float hv = Editor_EaseOutCubic(s_rowHoverT[i]);
        const float radius = Editor_PillRadius(r);
        if (selected) {
            Editor_DrawGlass(r, radius, th.surfaceRowSelected, fade);
        } else if (hv > 0.0f) {
            Editor_DrawGlass(r, radius, th.surfacePill, fade * hv * kRowHoverStrength);
        }
        const D2D1_RECT_F nameR = Editor_Clay_RectByIdIndex("lpName", (uint32_t)i);
        // The strip and containers: small spaced capitals in the section-label grey
        // (brighter when selected), so groups read apart from the zones they hold. The
        // glyph takes the name's color.
        const D2D1_COLOR_F nameCol = row.isGroup
            ? alpha(selected ? th.chromeText : th.inspectorHeader, fade)
            : alpha(selected ? th.chromeText : th.chromeTextRow, fade);
        g_dynBrush->SetColor(nameCol);
        DrawRowIcon(row.icon, Editor_Clay_RectByIdIndex("lpIcon", (uint32_t)i));
        s_rowIconDrawn[i] = row.icon;
        if (row.isGroup) {
            DrawSectionLabel(row.name.c_str(), nameR, nameCol);
        } else {
            g_rt->DrawTextW(row.name.c_str(), (UINT32)row.name.size(),
                            g_fmtInspectorVal, nameR, g_dynBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        g_dynBrush->SetColor(alpha(th.chromeTextSecondary, fade));
        g_rt->DrawTextW(row.size.c_str(), (UINT32)row.size.size(),
                        g_fmtInspectorVal, Editor_Clay_RectByIdIndex("lpWidth", (uint32_t)i),
                        g_dynBrush);
        s_rowRects[i] = r;
    }
    g_rt->PopAxisAlignedClip();

    auto drawCaption = [&](int slot, const wchar_t* text, const char* id) {
        const D2D1_RECT_F r = Editor_Clay_RectById(id);
        if (r.bottom > outer.bottom - EditorSemantic::paddingPanel) return;
        IDWriteTextLayout* lay = CaptionLayout(slot, text, r.right - r.left);
        if (!lay) return;
        g_dynBrush->SetColor(alpha(th.chromeTextLabel, fade));
        g_rt->DrawTextLayout({r.left, r.top}, lay, g_dynBrush);
    };
    drawCaption(0, listCaption, "lpHint");

    // Add buttons: plain glass pills.
    DrawSectionLabel(L"ADD", Editor_Clay_RectById("lpAddHead"), labelCol);
    for (int i = 0; i < s_addCount; ++i) {
        const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("lpAddBtn", (uint32_t)i);
        if (r.bottom > outer.bottom) continue;
        s_addHoverT[i] = Editor_StepFade(s_addHoverT[i], (s_hoverAdd == i) ? 1.0f : 0.0f, dt,
                                         kHoverFadeSec);
        PillBackgroundSpec spec = { r, Editor_PillRadius(r), PillVariant::Glass,
                                    /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
        PillBackgroundState state = {Editor_EaseOutCubic(s_addHoverT[i]), false, false, fade};
        Editor_PillButton_DrawBackground(spec, state, th);
        g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, state, th));
        g_rt->DrawTextW(s_addSlots[i].w, (UINT32)wcslen(s_addSlots[i].w), g_fmtPillCenter,
                        r, g_dynBrush);
        s_addRects[i] = r;
    }
    drawCaption(1, addCaption, "lpAddHint");

    // Test trace: every list row and Add button, whenever any of them changes.
    if (Editor_InspectorTraceEnabled()) {
        static std::wstring s_lastRows;
        std::wstring all;
        wchar_t line[256];
        for (int i = 0; i < n; ++i) {
            const D2D1_RECT_F& r = s_rowRects[i];
            if (r.right <= r.left) continue;
            swprintf_s(line, L"[editor] left-row group=%ls name=\"%ls\" selected=%d x=%d y=%d w=%d h=%d size=\"%ls\" level=%d icon=%ls\n",
                       GroupWord(s_rows[i].group), s_rows[i].name.c_str(),
                       RowSelected(s_rows[i]) ? 1 : 0, (int)r.left, (int)r.top,
                       (int)(r.right - r.left), (int)(r.bottom - r.top),
                       s_rows[i].size.c_str(), s_rows[i].level, IconWord(s_rowIconDrawn[i]));
            all += line;
        }
        for (int i = 0; i < s_addCount; ++i) {
            const D2D1_RECT_F& r = s_addRects[i];
            swprintf_s(line, L"[editor] left-add label=\"%ls\" x=%d y=%d w=%d h=%d\n",
                       s_addSlots[i].w, (int)r.left, (int)r.top,
                       (int)(r.right - r.left), (int)(r.bottom - r.top));
            all += line;
        }
        if (all.empty()) all = L"[editor] left-row none\n";
        all += L"[editor] left-caption text=\"" + s_listCaption + L"\"\n";
        if (all != s_lastRows) {
            s_lastRows = all;
            Editor_InspectorTrace(all.c_str());
        }
    }
}

namespace {
bool Inside(const D2D1_RECT_F& r, float x, float y)
{
    return r.right > r.left && x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}
}  // namespace

bool Editor_LeftPanel_SetHover(float px, float py)
{
    int row = -1, add = -1;
    if (Inside(s_listClip, px, py)) {
        for (int i = 0; i < s_rowCount; ++i) {
            if (Inside(s_rowRects[i], px, py)) { row = i; break; }
        }
    }
    for (int i = 0; i < s_addCount && row < 0; ++i) {
        if (Inside(s_addRects[i], px, py)) { add = i; break; }
    }
    const bool changed = (row != s_hoverRow) || (add != s_hoverAdd);
    s_hoverRow = row;
    s_hoverAdd = add;
    return changed;
}

void Editor_LeftPanel_ClearHover()
{
    s_hoverRow = -1;
    s_hoverAdd = -1;
}

bool Editor_LeftPanel_HandleClick(HWND hwnd, float px, float py)
{
    if (Inside(s_listClip, px, py)) {
        for (int i = 0; i < s_rowCount; ++i) {
            if (!Inside(s_rowRects[i], px, py)) continue;
            const Row& row = s_rows[i];
            if (row.widget >= 0) {
                Editor_SelectChrome(hwnd, Editor_Widget_Sel(Editor_Widget_InfoAt(row.widget).kind));
                return true;
            }
            // Same selection a canvas click makes.
            Editor_Inspector_FlushOnFocusChange(hwnd);
            g_editorSelectIdx = row.debugIdx;
            g_editorSelectT   = 1.0f;
            g_editorChromeSel = EditorChromeSel::None;
            g_selectedRectIdx = g_editorSelectIdx;
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }
    for (int i = 0; i < s_addCount; ++i) {
        if (!Inside(s_addRects[i], px, py)) continue;
        if (s_addSlots[i].button >= 0)
            Editor_DispatchRailCmd(hwnd, kAddButtons[s_addSlots[i].button].cmd);
        else
            Editor_Widget_Add(hwnd, Editor_Widget_InfoAt(s_addSlots[i].widget).kind);
        return true;
    }
    return false;
}
