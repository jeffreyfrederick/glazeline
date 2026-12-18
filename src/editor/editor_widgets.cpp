// Glazeline — widgets (see editor_widgets.h).

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_widgets.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <memory>
#include <string>

#include "../app_config.h"     // g_cfg.layout: the template's widths, g_cfg.effects
#include "../config/config_parse.h"   // ParseColorSpec

#include "editor_input.h"      // EditorChromeSel, Editor_ActiveProfileMut, Editor_SelectChrome
#include "editor_inspector.h"  // Editor_Inspector_*, Editor_InspectorTrace
#include "editor_logo.h"       // Editor_Logo_Replace
#include "editor_undo.h"


namespace {

const WidgetPill kBrandPills[] = {
    { L"Replace logo", "Replace logo", WidgetAction::ReplaceLogo, true  },
    { L"Edit text",    "Edit text",    WidgetAction::EditText,    false },
    { L"Colors",       "Colors",       WidgetAction::Colors,      false },
    { L"Shadow",       "Shadow",       WidgetAction::Shadow,      false },
};
const WidgetPill kClockPills[] = {
    { L"Format", "Format", WidgetAction::Format, true  },
    { L"Colors", "Colors", WidgetAction::Colors, false },
    { L"Shadow", "Shadow", WidgetAction::Shadow, false },
};

const WidgetInfo kWidgets[kWidgetCount] = {
    { WidgetKind::Brand, L"Brand", "Brand", L"Brand · widget", L"brand", WidgetSide::Left,
      kBrandPills, (int)(sizeof(kBrandPills) / sizeof(kBrandPills[0])), StripWidget::Brand },
    { WidgetKind::Clock, L"Clock", "Clock", L"Clock · widget", L"clock", WidgetSide::Right,
      kClockPills, (int)(sizeof(kClockPills) / sizeof(kClockPills[0])), StripWidget::Clock },
};

void TraceWidget(const wchar_t* what, WidgetKind w)
{
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t line[96];
    swprintf_s(line, L"[editor] widget-%ls which=%ls\n", what, Editor_Widget_Info(w).traceKey);
    Editor_InspectorTrace(line);
}

// Finish typing and drop any drag: both can rebuild the rects the selection points into.
void SettleInput(HWND hwnd, const wchar_t* reason)
{
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Editor_CancelDrag(reason);
}

// Puts a widget item at the end of the strip its side names: the brand outermost when both
// share an end.
void InsertAtSide(DisplayProfile& p, LayoutChild&& c)
{
    const bool brand = c.widget == StripWidget::Brand;
    auto& items = p.strip.children;
    const int ci = StripContentIndex(p);
    const bool left = (brand ? p.brandChrome.side : p.clockChrome.side) == WidgetSide::Left;
    size_t at;
    if (left) {
        at = (!brand && !items.empty() && items.front().widget == StripWidget::Brand && ci > 0) ? 1 : 0;
    } else {
        at = items.size();
        if (!brand && !items.empty() && items.back().widget == StripWidget::Brand &&
            ci >= 0 && ci < (int)items.size() - 1)
            at = items.size() - 1;
    }
    items.insert(items.begin() + (std::ptrdiff_t)at, std::move(c));
}

// The look Add gives a widget, as the shipped layouts (assets/profiles/ticker.json) have it:
// the brand casts a 12 px shadow onto what is beside it; the clock fades what is beside it
// over 96 px and has a dark overlay at its top, at 30% so a clock background color still shows.
constexpr float   kAddedBrandShadowWidth    = 12.0f;
constexpr float   kAddedBrandShadowAlpha    = 0.95f;
constexpr float   kAddedClockFadeWidth      = kDefaultFadeWidth;
constexpr wchar_t kAddedClockOverlayGradient[] = L"linear(180,#000000 0%,#00000000 60%,#00000000 100%)";
constexpr float   kAddedClockOverlayOpacity = 0.3f;

// Writes that look as real keys (so its cards show it on and it can be switched off), each
// only where the layout has no key of its own: a widget taken off and put back in the same
// session keeps what it had.
void GiveStandardLook(DisplayProfile& p, StripWidget w)
{
    if (!p.effects) p.effects = std::make_unique<EffectsConfig>(g_cfg.effects);
    EffectsConfig& fx = *p.effects;
    if (w == StripWidget::Brand) {
        RegionShadow& sh = fx.regionShadows[L"brand"];
        if (sh.explicitConfig) return;
        sh = RegionShadow{};
        sh.explicitConfig = true;
        sh.enabled        = true;
        sh.width          = kAddedBrandShadowWidth;
        sh.alpha          = kAddedBrandShadowAlpha;
        // The side facing the content (not used for drawing; kept as the shipped files have it).
        sh.side = (p.brandChrome.side == WidgetSide::Left) ? ShadowSide::Right : ShadowSide::Left;
        return;
    }
    RegionFade& fd = fx.regionFades[L"clock"];
    if (!fd.explicitConfig) {
        fd = RegionFade{};
        fd.explicitConfig = true;
        fd.enabled        = true;
        fd.width          = kAddedClockFadeWidth;
    }
    RegionOverlay& ov = fx.regionOverlays[L"clock"];
    if (!ov.explicitConfig) {
        ov = RegionOverlay{};
        ov.explicitConfig = true;
        ov.enabled        = true;
        ov.gradient       = ParseColorSpec(kAddedClockOverlayGradient);
        ov.opacity        = kAddedClockOverlayOpacity;
    }
}

// The status line's note after Add changed the strip itself (Editor_Widget_StripNote). It
// shows until the layout's history changes (Editor_Undo_Version): the next edit, Undo or
// Redo.
std::wstring       s_stripNote;
std::wstring       s_stripNoteProfile;
unsigned long long s_stripNoteVersion = 0;

void SetStripNote(const DisplayProfile& p, WidgetKind w, bool turned, bool padded)
{
    s_stripNote.clear();
    if (!turned && !padded) return;
    const wchar_t* who = (w == WidgetKind::Clock) ? L"the clock" : L"the brand";
    s_stripNote = turned && padded ? L"The strip now runs across and its padding moved in around the layout, so "
                : turned           ? L"The strip now runs across so "
                                   : L"The strip's padding moved in around the layout so ";
    s_stripNote += who;
    s_stripNote += L" can sit at its end.";
    s_stripNoteProfile = p.name;
    s_stripNoteVersion = Editor_Undo_Version();
}

}  // namespace

void Editor_Widget_MoveToSide(DisplayProfile& p, StripWidget w)
{
    auto& items = p.strip.children;
    for (auto it = items.begin(); it != items.end(); ++it) {
        if (it->widget != w) continue;
        LayoutChild c = std::move(*it);
        items.erase(it);
        c.margin.left = c.margin.right = 0.0f;   // a margin that held it in place at the old end
        InsertAtSide(p, std::move(c));
        return;
    }
}

const WidgetInfo& Editor_Widget_Info(WidgetKind w)
{
    return kWidgets[w == WidgetKind::Clock ? 1 : 0];
}

const WidgetInfo& Editor_Widget_InfoAt(int i)
{
    return kWidgets[(i <= 0) ? 0 : (i >= kWidgetCount ? kWidgetCount - 1 : i)];
}

EditorChromeSel Editor_Widget_Sel(WidgetKind w)
{
    return (w == WidgetKind::Clock) ? EditorChromeSel::Clock : EditorChromeSel::Brand;
}

bool Editor_Widget_FromSel(EditorChromeSel s, WidgetKind* out)
{
    if (s == EditorChromeSel::None) return false;
    if (out) *out = (s == EditorChromeSel::Clock) ? WidgetKind::Clock : WidgetKind::Brand;
    return true;
}

bool Editor_Widget_IsOnStrip(const DisplayProfile& p, WidgetKind w)
{
    return FindStripWidget(p, Editor_Widget_Info(w).item) != nullptr;
}

void Editor_Widget_Delete(HWND hwnd, WidgetKind w)
{
    SettleInput(hwnd, L"widget-delete");
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || !Editor_Widget_IsOnStrip(*p, w)) return;
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"widget-delete")) return;
    // The step's "before" selection is the widget, so Undo selects it again.
    g_editorSelectIdx = -1;
    g_selectedRectIdx = -1;
    g_editorChromeSel = Editor_Widget_Sel(w);
    Editor_Undo_Begin(g_activeProfileIdx);
    // Its item leaves the strip and its settings and effects go with it (decision 6: Undo is
    // the net). Its width is kept for Add; the logo file is never deleted.
    const StripWidget item = Editor_Widget_Info(w).item;
    Editor_Widget_Forget(*p, w);
    auto& items = p->strip.children;
    for (auto it = items.begin(); it != items.end(); ++it) {
        if (it->widget != item) continue;
        const float width = it->w.IsFixed() ? it->w.value : 0.0f;
        (item == StripWidget::Brand ? p->parkedBrandW : p->parkedClockW) = width;
        items.erase(it);
        break;
    }
    ApplyFullLayoutPipeline();
    g_editorChromeSel = EditorChromeSel::None;
    g_editorSelectIdx = -1;
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});
    TraceWidget(L"delete", w);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_Widget_Forget(DisplayProfile& p, WidgetKind w)
{
    const bool brand = Editor_Widget_Info(w).item == StripWidget::Brand;
    if (brand) {
        const WidgetSide side = p.brandChrome.side;
        p.brandChrome = BrandChromeDetails{};
        p.brandChrome.side = side;   // where it comes back, not a setting
        p.hasBrandGap = false;
        p.brandGap    = 0.0f;
    } else {
        const WidgetSide side = p.clockChrome.side;
        p.clockChrome = ClockChromeDetails{};
        p.clockChrome.side = side;
        p.hasClockGap = false;
        p.clockGap    = 0.0f;
    }
    // Its effects, unless a zone files its own under the same name.
    const std::wstring key = brand ? L"brand" : L"clock";
    for (const ZoneConfig& z : p.zones)
        if (z.id == key || z.role == key) return;
    if (p.effects) {
        EffectsConfig& fx = *p.effects;
        fx.regionBackgrounds.erase(key);
        fx.regionOverlays.erase(key);
        fx.regionShadows.erase(key);
        fx.regionFades.erase(key);
        fx.transitions.erase(brand ? L"brand_to_main" : L"main_to_clock");
    }
}

void Editor_Widget_Add(HWND hwnd, WidgetKind w)
{
    SettleInput(hwnd, L"widget-add");
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return;
    if (Editor_Widget_IsOnStrip(*p, w)) {
        Editor_SelectChrome(hwnd, Editor_Widget_Sel(w));
        return;
    }
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"widget-add")) return;
    Editor_Undo_Begin(g_activeProfileIdx);
    // Back at the end it sits on (brand outside when both share an end), at the width it
    // left with, else the template's.
    const bool brand = Editor_Widget_Info(w).item == StripWidget::Brand;
    const float parked = brand ? p->parkedBrandW : p->parkedClockW;
    const float templateW = brand ? g_cfg.layout.brand.width : g_cfg.layout.clock.width;
    LayoutChild c;
    c.widget = Editor_Widget_Info(w).item;
    c.w      = AxisSize::Fixed(std::round(std::max(0.0f, parked > 0.0f ? parked : templateW)));
    c.h      = AxisSize::Fill();
    // The brand and clock sit at the ends of an across strip. A strip without them that is
    // stacked, or has a gap or padding (the layout's own), hands those to the layout's root
    // and becomes a plain across strip, as a format 1 layout is laid out. The status line
    // says what changed (one undo step with the Add).
    ProfileLayout& S = p->strip;
    const bool widgets = FindStripWidget(*p, StripWidget::Brand) || FindStripWidget(*p, StripWidget::Clock);
    const bool turned  = !widgets && S.type != LayoutType::Row;
    const bool padded  = !widgets && (S.padLeft || S.padRight || S.padTop || S.padBottom);
    if (!widgets && (S.type != LayoutType::Row || S.rowGap || S.columnGap ||
                     S.padLeft || S.padRight || S.padTop || S.padBottom)) {
        ProfileLayout& L = p->layout;
        L.padLeft += S.padLeft; L.padRight += S.padRight; L.padTop += S.padTop; L.padBottom += S.padBottom;
        S.type   = LayoutType::Row;
        S.rowGap = S.columnGap = 0;
        S.padLeft = S.padRight = S.padTop = S.padBottom = 0;
    }
    InsertAtSide(*p, std::move(c));
    GiveStandardLook(*p, Editor_Widget_Info(w).item);
    ApplyFullLayoutPipeline();
    Editor_RefreshAfterEdit(hwnd);   // the logo is rasterized at the brand width; the window keeps its size
    g_editorSelectIdx = -1;
    g_selectedRectIdx = -1;
    g_editorChromeSel = Editor_Widget_Sel(w);
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});
    SetStripNote(*p, w, turned, padded);
    TraceWidget(L"add", w);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_Widget_SetStripNote(const DisplayProfile& p, const wchar_t* text)
{
    s_stripNote        = text ? text : L"";
    s_stripNoteProfile = p.name;
    s_stripNoteVersion = Editor_Undo_Version();
}

const wchar_t* Editor_Widget_StripNote(const DisplayProfile& p)
{
    if (s_stripNote.empty() || p.name != s_stripNoteProfile ||
        Editor_Undo_Version() != s_stripNoteVersion) return nullptr;
    return s_stripNote.c_str();
}

void Editor_Widget_RunAction(HWND hwnd, WidgetKind w, WidgetAction a)
{
    const EditorChromeSel sel = Editor_Widget_Sel(w);
    if (g_editorChromeSel != sel || g_editorSelectIdx >= 0) Editor_SelectChrome(hwnd, sel);
    switch (a) {
        case WidgetAction::ReplaceLogo: Editor_Logo_Replace(hwnd);                  break;
        case WidgetAction::EditText:    Editor_Inspector_EditBrandText(hwnd);       break;
        // The widget's own background (this layout); its text color is in the TEXT card.
        case WidgetAction::Colors:
            Editor_Inspector_RevealSection(w == WidgetKind::Clock ? L"chrome.clock.background"
                                                                  : L"chrome.brand.background");
            break;
        case WidgetAction::Format:      Editor_Inspector_OpenWidgetCard(L"Format"); break;
        case WidgetAction::Shadow:      Editor_Inspector_OpenWidgetCard(L"Shadow"); break;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}
