// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor structure (see editor_structure.h).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_structure.h"

#include <algorithm>
#include <cwchar>

#include "editor_input.h"      // selection globals, Editor_ChromeAtRightEnd, ApplyFullLayoutPipeline
#include "editor_inspector.h"  // Editor_Inspector_*, Editor_InspectorTrace
#include "editor_undo.h"
#include "editor_widgets.h"
#include "../layout/layout_compile.h"   // LayoutCompile::kMinItemPx
#include "../render/render_layout.h"    // ArtboardWidth (the strip's width now)

namespace {

// Finish typing and drop any drag: both can rebuild the rects the selection points into.
void SettleInput(HWND hwnd, const wchar_t* reason)
{
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Editor_CancelDrag(reason);
}

void Trace(const wchar_t* line)
{
    if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(line);
}

const wchar_t* DirectionWord(LayoutType t)
{
    return t == LayoutType::Column ? L"stacked" : t == LayoutType::Grid ? L"grid" : L"across";
}

bool HasWidgets(const DisplayProfile& p)
{
    return FindStripWidget(p, StripWidget::Brand) || FindStripWidget(p, StripWidget::Clock);
}

const wchar_t kNoStackWithWidgets[] =
    L"The strip can't be stacked while the brand or clock is on it. "
    L"For now they can only sit at its ends.";

// With no widget, the strip's own direction and gap follow the root's, as a reload of the
// saved file would set them (LoadStripFormat2 gives the root the strip's direction and gap).
void SyncStripWithRoot(DisplayProfile& p, int debugIdx)
{
    if (debugIdx != 0 || HasWidgets(p)) return;
    p.strip.type      = p.layout.type;
    p.strip.rowGap    = p.layout.rowGap;
    p.strip.columnGap = p.layout.columnGap;
}

bool KeyInUse(const DisplayProfile& p, const std::wstring& key)
{
    if (key.empty()) return true;
    for (const ZoneConfig& z : p.zones)
        if (z.id == key || z.role == key) return true;
    if (key == L"brand" && FindStripWidget(p, StripWidget::Brand)) return true;
    if (key == L"clock" && FindStripWidget(p, StripWidget::Clock)) return true;
    return false;
}

void ForgetKey(DisplayProfile& p, const std::wstring& key)
{
    if (KeyInUse(p, key)) return;
    if (p.effects) {
        EffectsConfig& fx = *p.effects;
        fx.regionBackgrounds.erase(key);
        fx.regionOverlays.erase(key);
        fx.regionShadows.erase(key);
        fx.regionFades.erase(key);
        fx.transitions.erase(key);
    }
    if (p.animationOverrides) p.animationOverrides->erase(key);
}

// Runs one edit of the container at debugIdx as an undo step and keeps it selected.
template <typename Edit>
void EditContainer(HWND hwnd, int debugIdx, const wchar_t* what, bool typed, Edit edit)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, what)) return;
    if (typed) Editor_CancelDrag(what);
    else       SettleInput(hwnd, what);
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return;
    ProfileLayout* pl = Editor_Structure_ContainerOf(*p, debugIdx);
    if (!pl || pl->type == LayoutType::Grid) return;
    Editor_Undo_Begin(g_activeProfileIdx);
    if (!edit(*pl)) { Editor_Undo_Abort(); return; }
    SyncStripWithRoot(*p, debugIdx);
    ApplyFullLayoutPipeline();
    // The tree is unchanged, so the container keeps its index.
    g_editorSelectIdx = debugIdx;
    g_selectedRectIdx = debugIdx;
    g_editorChromeSel = EditorChromeSel::None;
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});
    InvalidateRect(hwnd, nullptr, FALSE);
}

}  // namespace

AddPlacement Editor_Structure_AddPlacement(DisplayProfile& p)
{
    AddPlacement end{&p.layout, (int)p.layout.children.size()};
    if (g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)p.debugRects.size()) {
        const LayoutDebugRect& d = p.debugRects[(size_t)g_editorSelectIdx];
        if (d.isContainer) {
            ProfileLayout* pl = Editor_Structure_ContainerOf(p, g_editorSelectIdx);
            if (pl) return {pl, (int)pl->children.size()};
        } else if (d.editParent && d.editChildIdx >= 0 &&
                   d.editChildIdx < (int)d.editParent->children.size()) {
            return {d.editParent, d.editChildIdx + 1};
        }
        return end;
    }
    // A widget: the zones beside it are the start or the end of the strip's content.
    if (g_editorChromeSel != EditorChromeSel::None && !Editor_ChromeAtRightEnd(g_editorChromeSel))
        return {&p.layout, 0};
    return end;
}

LayoutChild* Editor_Structure_Insert(const AddPlacement& at, LayoutChild&& c)
{
    ProfileLayout* t = at.parent;
    if (!t) return nullptr;
    if (t->type == LayoutType::Grid) {
        int used = 0;
        for (const auto& ch : t->children)
            used += std::max(1, ch.colSpan) * std::max(1, ch.rowSpan);
        const int capacity = std::max(1, t->rows) * std::max(1, t->columns);
        if (used + 1 > capacity) {
            if (t->rows == 1 && t->columns >= 1) t->columns += 1;
            else                                 t->rows    += 1;
        }
    }
    const int idx = std::clamp(at.index, 0, (int)t->children.size());
    auto it = t->children.insert(t->children.begin() + idx, std::move(c));
    return &*it;
}

LayoutType Editor_Structure_NewContainerType(const ProfileLayout& parent)
{
    return parent.type == LayoutType::Row ? LayoutType::Column : LayoutType::Row;
}

ProfileLayout* Editor_Structure_ContainerOf(DisplayProfile& p, int debugIdx)
{
    if (debugIdx < 0 || debugIdx >= (int)p.debugRects.size()) return nullptr;
    const LayoutDebugRect& d = p.debugRects[(size_t)debugIdx];
    if (!d.isContainer) return nullptr;
    if (d.editChild) return d.editChild->nested.get();
    return d.editParent;   // the root
}

int Editor_Structure_MainGap(const ProfileLayout& pl)
{
    return pl.type == LayoutType::Column ? pl.rowGap : pl.columnGap;
}

bool Editor_Structure_UniformPadding(const ProfileLayout& pl, int* out)
{
    const bool same = pl.padLeft == pl.padRight && pl.padLeft == pl.padTop &&
                      pl.padLeft == pl.padBottom;
    if (out) *out = (int)pl.padLeft;
    return same;
}

void Editor_SetContainerDirection(HWND hwnd, int debugIdx, LayoutType type)
{
    if (type != LayoutType::Row && type != LayoutType::Column) return;
    // The brand and clock only sit at the ends of an across strip for now: on a stacked one
    // they are drawn the height of its first item. Refused, with the reason on the status
    // line, until widgets can sit anywhere.
    if (debugIdx == 0 && type == LayoutType::Column) {
        const DisplayProfile* p = Editor_ActiveProfileMut();
        if (p && HasWidgets(*p)) {
            Editor_Widget_SetStripNote(*p, kNoStackWithWidgets);
            Trace(L"[glazeline] container-direction refused reason=widgets\n");
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
    }
    EditContainer(hwnd, debugIdx, L"container-direction", false, [&](ProfileLayout& pl) {
        if (pl.type == type) return false;
        // Only the direction changes: the gap between items stays, and every item keeps its
        // own Width and Height.
        const int gap = Editor_Structure_MainGap(pl);
        pl.type      = type;
        pl.rowGap    = gap;
        pl.columnGap = gap;
        return true;
    });
    wchar_t line[96];
    swprintf_s(line, L"[editor] container-direction idx=%d dir=%ls\n", debugIdx, DirectionWord(type));
    Trace(line);
}

void Editor_SetContainerGap(HWND hwnd, int debugIdx, int px, bool typed)
{
    if (px < 0) return;
    EditContainer(hwnd, debugIdx, L"container-gap", typed, [&](ProfileLayout& pl) {
        if (pl.rowGap == px && pl.columnGap == px) return false;
        pl.rowGap    = px;
        pl.columnGap = px;
        return true;
    });
    wchar_t line[96];
    swprintf_s(line, L"[editor] container-gap idx=%d px=%d\n", debugIdx, px);
    Trace(line);
}

void Editor_SetContainerPadding(HWND hwnd, int debugIdx, int px, bool typed)
{
    if (px < 0) return;
    EditContainer(hwnd, debugIdx, L"container-padding", typed, [&](ProfileLayout& pl) {
        int cur = 0;
        if (Editor_Structure_UniformPadding(pl, &cur) && cur == px) return false;
        pl.padLeft = pl.padRight = pl.padTop = pl.padBottom = px;
        return true;
    });
    wchar_t line[96];
    swprintf_s(line, L"[editor] container-padding idx=%d px=%d\n", debugIdx, px);
    Trace(line);
}

bool Editor_Structure_StripIsEmpty(const DisplayProfile& p)
{
    return p.layout.children.empty() && p.zones.empty() && !HasWidgets(p);
}

void Editor_ClearStrip(HWND hwnd)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"clear-strip")) return;
    SettleInput(hwnd, L"clear-strip");
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    if (Editor_Structure_StripIsEmpty(p)) {
        Trace(L"[editor] clear-strip nothing\n");
        return;
    }
    const int zoneCount = (int)p.zones.size();
    int widgetCount = 0;
    Editor_Undo_Begin(g_activeProfileIdx);
    // The widgets first: each takes its settings and effects (Editor_Widget_Delete's rule),
    // keeping the width it would come back with.
    for (int k = 0; k < kWidgetCount; ++k) {
        const WidgetInfo& wi = Editor_Widget_InfoAt(k);
        auto& items = p.strip.children;
        for (auto it = items.begin(); it != items.end(); ++it) {
            if (it->widget != wi.item) continue;
            const float width = it->w.IsFixed() ? it->w.value : 0.0f;
            (wi.item == StripWidget::Brand ? p.parkedBrandW : p.parkedClockW) = width;
            items.erase(it);
            ++widgetCount;
            break;
        }
        Editor_Widget_Forget(p, wi.kind);
    }
    // Then every zone and container, and everything filed under them. With nothing left on
    // the strip, no effects entry or animation override belongs to anything.
    p.layout.children.clear();
    p.zones.clear();
    if (p.effects) {
        EffectsConfig& fx = *p.effects;
        fx.regionBackgrounds.clear();
        fx.regionOverlays.clear();
        fx.regionShadows.clear();
        fx.regionFades.clear();
        fx.transitions.clear();
    }
    if (p.animationOverrides) p.animationOverrides->clear();
    ApplyFullLayoutPipeline();
    // The strip stays selected: its panel is where the next step starts.
    g_editorSelectIdx = p.debugRects.empty() ? -1 : 0;
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = 1.0f;
    g_editorChromeSel = EditorChromeSel::None;
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});
    wchar_t line[96];
    swprintf_s(line, L"[editor] clear-strip zones=%d widgets=%d\n", zoneCount, widgetCount);
    Trace(line);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_Structure_ForgetZones(DisplayProfile& p, const std::vector<ZoneConfig>& removed)
{
    for (const ZoneConfig& z : removed) {
        ForgetKey(p, z.id);
        if (z.role != z.id) ForgetKey(p, z.role);
    }
}

// ─── Sizes ──────────────────────────────────────────────────────────────────

namespace {

float MarginOn(const LayoutChild& c, bool axisW)
{
    return axisW ? c.margin.left + c.margin.right : c.margin.top + c.margin.bottom;
}

float PaddingOn(const ProfileLayout& pl, bool axisW)
{
    return axisW ? (float)(pl.padLeft + pl.padRight) : (float)(pl.padTop + pl.padBottom);
}

// What a list of items needs along one axis inside a container of type `t` (no padding).
// `itemMin` gives one item's need. Along the direction the needs add up with the gaps;
// across it the largest need wins.
template <typename ItemMin>
float ItemsMin(const ProfileLayout& pl, bool axisW, ItemMin itemMin)
{
    const auto& items = pl.children;
    if (items.empty()) return 0.0f;
    if (pl.type == LayoutType::Grid) {
        const int   tracks = std::max(1, axisW ? pl.columns : pl.rows);
        const int   gap    = axisW ? pl.columnGap : pl.rowGap;
        return (float)tracks * LayoutCompile::kMinItemPx + (float)(gap * (tracks - 1));
    }
    const bool along = (pl.type == LayoutType::Row) == axisW;
    float need = 0.0f;
    for (const LayoutChild& c : items) {
        const float m = itemMin(c);
        need = along ? need + m : std::max(need, m);
    }
    if (along) need += (float)(Editor_Structure_MainGap(pl) * ((int)items.size() - 1));
    return need;
}

}  // namespace

float Editor_Size_ItemMin(const DisplayProfile& p, const LayoutChild& c, bool axisW)
{
    const AxisSize& a = axisW ? c.w : c.h;
    float own = LayoutCompile::kMinItemPx;
    if (a.IsFixed())     own = a.value;
    else if (c.nested)   own = std::max(LayoutCompile::kMinItemPx,
                                        Editor_Size_ContainerMin(p, *c.nested, axisW));
    else if (c.stripContent)   // the layout's own items, inside the strip; nothing when empty
        own = Editor_Size_ContainerMin(p, p.layout, axisW);
    return own + MarginOn(c, axisW);
}

float Editor_Size_ContainerMin(const DisplayProfile& p, const ProfileLayout& pl, bool axisW)
{
    return PaddingOn(pl, axisW) +
           ItemsMin(pl, axisW, [&](const LayoutChild& c) { return Editor_Size_ItemMin(p, c, axisW); });
}

float Editor_Size_StripMin(const DisplayProfile& p, bool axisW, StripWidget except)
{
    const float need = PaddingOn(p.strip, axisW) +
        ItemsMin(p.strip, axisW, [&](const LayoutChild& c) {
            if (except != StripWidget::None && c.widget == except) return 0.0f;
            return Editor_Size_ItemMin(p, c, axisW);
        });
    return std::max(LayoutCompile::kMinItemPx, need);
}

float Editor_Size_WidgetMaxWidth(const DisplayProfile& p, StripWidget w)
{
    return std::max(LayoutCompile::kMinItemPx,
                    ArtboardWidth() - Editor_Size_StripMin(p, /*axisW=*/true, w));
}

int Editor_Size_FreePx(const DisplayProfile& p, int debugIdx)
{
    if (debugIdx < 0 || debugIdx >= (int)p.debugRects.size()) return 0;
    const LayoutDebugRect& d = p.debugRects[(size_t)debugIdx];
    if (!d.isContainer) return 0;
    const ProfileLayout* pl = d.editChild ? d.editChild->nested.get() : d.editParent;
    if (!pl || !IsLinearLayout(pl->type) || pl->children.empty()) return 0;
    const bool across = pl->type == LayoutType::Row;
    float used = 0.0f;
    for (const LayoutChild& c : pl->children) {
        const AxisSize& m = MainSize(c, pl->type);
        if (!m.IsFixed()) return 0;
        used += m.value + MarginOn(c, across);
    }
    used += (float)(Editor_Structure_MainGap(*pl) * ((int)pl->children.size() - 1));
    const float free = (across ? d.innerW : d.innerH) - used;
    return free >= 1.0f ? (int)std::floor(free) : 0;
}

void Editor_Size_MakeLastFill(HWND hwnd, int debugIdx)
{
    EditContainer(hwnd, debugIdx, L"make-last-fill", false, [&](ProfileLayout& pl) {
        if (!IsLinearLayout(pl.type) || pl.children.empty()) return false;
        AxisSize& m = MainSize(pl.children.back(), pl.type);
        if (m.IsFill()) return false;
        m = AxisSize::Fill();
        return true;
    });
    wchar_t line[96];
    swprintf_s(line, L"[editor] make-last-fill idx=%d\n", debugIdx);
    Trace(line);
}

// ─── Sides (format 2 step 6) ─────────────────────────────────────────────────

namespace {

constexpr float kShareDecimals = 1000.0f;   // a Fill share is kept to 3 decimals: under 1 px

bool SideIsX(ItemSide s)        { return s == ItemSide::Left || s == ItemSide::Right; }
bool SideIsTrailing(ItemSide s) { return s == ItemSide::Right || s == ItemSide::Bottom; }

float& MarginRef(LayoutChild& c, bool axisX, bool trailing)
{
    if (axisX) return trailing ? c.margin.right : c.margin.left;
    return trailing ? c.margin.bottom : c.margin.top;
}

AxisSize& SizeOn(LayoutChild& c, bool axisX) { return axisX ? c.w : c.h; }
const AxisSize& SizeOn(const LayoutChild& c, bool axisX) { return axisX ? c.w : c.h; }

float Lead(const LayoutDebugRect& d, bool axisX)   { return axisX ? d.outerX : d.outerY; }
float Extent(const LayoutDebugRect& d, bool axisX) { return axisX ? d.outerW : d.outerH; }
float InnerLead(const LayoutDebugRect& d, bool axisX) { return axisX ? d.innerX : d.innerY; }
float InnerEnd(const LayoutDebugRect& d, bool axisX)
{
    return axisX ? d.innerX + d.innerW : d.innerY + d.innerH;
}

int FindRecord(const std::vector<LayoutDebugRect>& rs, const LayoutChild* item)
{
    if (!item) return -1;
    for (int i = 0; i < (int)rs.size(); ++i)
        if (rs[(size_t)i].editChild == item) return i;
    return -1;
}

// The smallest the item can be along one axis: the minimum, or what a container's items need.
float SmallestOf(const DisplayProfile& p, const LayoutChild& c, bool axisX)
{
    float m = LayoutCompile::kMinItemPx;
    if (c.nested)            m = std::max(m, Editor_Size_ContainerMin(p, *c.nested, axisX));
    else if (c.stripContent) m = std::max(m, Editor_Size_ContainerMin(p, p.layout, axisX));
    return m;
}

// The side's margin is the one the item's alignment across its container keeps.
bool AlignedTo(LayoutAlign a, bool trailing)
{
    return a == LayoutAlign::Center || (a == LayoutAlign::Start) != trailing;
}

}  // namespace

bool Editor_Side_Plan(const DisplayProfile& p, LayoutChild* item, ItemSide side, SideDrag& out)
{
    out = SideDrag{};
    const std::vector<LayoutDebugRect>& rs = p.stripRects;
    const int ri = FindRecord(rs, item);
    if (ri < 0 || item->stripContent) return false;
    const int par = rs[(size_t)ri].parentIdx;
    if (par < 0 || par >= (int)rs.size()) return false;
    const LayoutDebugRect& self = rs[(size_t)ri];
    const LayoutDebugRect& P    = rs[(size_t)par];
    const bool axisX    = SideIsX(side);
    const bool trailing = SideIsTrailing(side);
    out.item     = item;
    out.axisX    = axisX;
    out.trailing = trailing;
    out.a        = std::round(Lead(self, axisX));
    out.b        = std::round(Lead(self, axisX) + Extent(self, axisX));
    out.start    = trailing ? out.b : out.a;
    const float smallest = SmallestOf(p, *item, axisX);

    const bool linear = P.type == LayoutType::Row || P.type == LayoutType::Column;
    const bool main   = linear && ((P.type == LayoutType::Row) == axisX);
    if (!main) {
        // Across the container (or in a grid cell): the extent it sits in.
        out.kind = SideDrag::Kind::Cross;
        if (P.type == LayoutType::Grid) {
            const int   n    = std::max(1, axisX ? P.columns : P.rows);
            const float gap  = (float)(axisX ? P.columnGap : P.rowGap);
            const float in   = axisX ? P.innerW : P.innerH;
            const float trk  = (in - (float)(n - 1) * gap) / (float)n;
            const int   cell = std::max(0, axisX ? self.gridCol : self.gridRow);
            const int   span = std::max(1, axisX ? self.colSpan : self.rowSpan);
            out.c0 = InnerLead(P, axisX) + (float)cell * (trk + gap);
            out.c1 = out.c0 + (float)span * trk + (float)(span - 1) * gap;
        } else if (linear) {
            out.c0 = InnerLead(P, axisX);
            out.c1 = InnerEnd(P, axisX);
        } else {
            return false;
        }
        out.c0 = std::round(out.c0);
        out.c1 = std::round(out.c1);
        if (trailing) { out.lo = out.a + smallest; out.hi = std::max(out.b, out.c1); }
        else          { out.lo = std::min(out.a, out.c0); out.hi = out.b - smallest; }
        out.ok = out.hi > out.lo;
        return out.ok;
    }

    // Along the container: the items beside it, in order (a joined root's items sit beside
    // the brand and clock here).
    std::vector<int> sib;
    for (int i = 0; i < (int)rs.size(); ++i)
        if (rs[(size_t)i].parentIdx == par && rs[(size_t)i].editChild) sib.push_back(i);
    int k = -1;
    for (int i = 0; i < (int)sib.size(); ++i) if (sib[(size_t)i] == ri) k = i;
    if (k < 0) return false;
    const int nk = trailing ? k + 1 : k - 1;
    const bool hasNb = nk >= 0 && nk < (int)sib.size();
    LayoutChild* nb = hasNb ? rs[(size_t)sib[(size_t)nk]].editChild : nullptr;

    float& selfM = MarginRef(*item, axisX, trailing);
    float* nbM   = nb ? &MarginRef(*nb, axisX, !trailing) : nullptr;
    if (selfM > 0.0f)           out.margin = &selfM;
    else if (nbM && *nbM > 0.0f) out.margin = nbM;
    else if (!nb)               out.margin = &selfM;

    if (out.margin) {
        out.kind        = SideDrag::Kind::Space;
        out.marginStart = *out.margin;
        if (!trailing) {
            out.lo = out.a - out.marginStart;
            out.hi = out.b - smallest;
        } else {
            if (!nb) {
                bool otherFill = false;
                for (int j : sib) {
                    if (j == ri) continue;
                    const AxisSize& s = SizeOn(*rs[(size_t)j].editChild, axisX);
                    if (s.IsFill() && s.value > 0.0f) otherFill = true;
                }
                out.freeMode  = !otherFill;
                if (out.freeMode)
                    out.freeAfter = std::max(0.0f, std::floor(InnerEnd(P, axisX) - (out.b + out.marginStart)));
            }
            out.lo = out.a + smallest;
            out.hi = out.b + out.marginStart + out.freeAfter;
        }
        out.ok = out.hi > out.lo;
        return out.ok;
    }

    // Shared with the neighbor.
    out.kind = SideDrag::Kind::Shared;
    const LayoutDebugRect& nr = rs[(size_t)sib[(size_t)nk]];
    out.nb     = nb;
    out.nbSize = std::round(Extent(nr, axisX));
    const float nbRoom = out.nbSize - SmallestOf(p, *nb, axisX);
    if (SizeOn(*nb, axisX).IsFill()) {
        // Its Fill siblings in the container it lives in, the dragged item aside (it becomes
        // Fixed): alone, it takes the rest; else its share is set from px per share.
        const ProfileLayout* owner = nr.editParent;
        int fills = 0;
        if (owner)
            for (const LayoutChild& c : owner->children)
                if (&c != item && SizeOn(c, axisX).IsFill() && SizeOn(c, axisX).value > 0.0f) ++fills;
        out.nbOnlyFill = fills <= 1;
        if (!out.nbOnlyFill) {
            for (int j : sib) {
                const LayoutDebugRect& o = rs[(size_t)j];
                if (j == ri || o.editParent != owner) continue;
                const AxisSize& s = SizeOn(*o.editChild, axisX);
                if (s.IsFill() && s.value > 0.0f && Extent(o, axisX) > 0.0f) {
                    out.unit = Extent(o, axisX) / s.value;
                    break;
                }
            }
            if (out.unit <= 0.0f) return false;
        }
    }
    if (trailing) { out.lo = out.a + smallest;          out.hi = out.b + std::max(0.0f, nbRoom); }
    else          { out.lo = out.a - std::max(0.0f, nbRoom); out.hi = out.b - smallest; }
    out.ok = out.hi > out.lo;
    return out.ok;
}

float Editor_Side_Clamp(const SideDrag& d, float edge)
{
    if (!d.ok) return d.start;
    return std::clamp(std::round(edge), d.lo, d.hi);
}

void Editor_Side_Apply(const SideDrag& d, float edge)
{
    if (!d.ok || !d.item) return;
    const float e    = Editor_Side_Clamp(d, edge);
    LayoutChild& c   = *d.item;
    const float newA = d.trailing ? d.a : e;
    const float newB = d.trailing ? e : d.b;
    SizeOn(c, d.axisX) = AxisSize::Fixed(newB - newA);
    switch (d.kind) {
        case SideDrag::Kind::Shared: {
            const float nbNew = d.trailing ? d.nbSize - (e - d.b) : d.nbSize + (e - d.a);
            AxisSize& ns = SizeOn(*d.nb, d.axisX);
            if (ns.IsFixed())
                ns.value = nbNew;
            else if (!d.nbOnlyFill && d.unit > 0.0f)
                ns.value = std::max(1.0f / kShareDecimals,
                                    std::round(nbNew / d.unit * kShareDecimals) / kShareDecimals);
            break;
        }
        case SideDrag::Kind::Space:
            if (!d.trailing)
                *d.margin = d.marginStart + (e - d.a);
            else if (d.freeMode)
                *d.margin = d.marginStart - std::max(0.0f, e - d.b - d.freeAfter);
            else
                *d.margin = d.marginStart + (d.b - e);
            *d.margin = std::max(0.0f, *d.margin);
            break;
        case SideDrag::Kind::Cross: {
            float& before = MarginRef(c, d.axisX, false);
            float& after  = MarginRef(c, d.axisX, true);
            const float roomBefore = std::max(0.0f, std::round(newA - d.c0));
            const float roomAfter  = std::max(0.0f, std::round(d.c1 - newB));
            if (c.align == LayoutAlign::Start) {
                before = roomBefore;
                after  = std::min(after, roomAfter);
            } else if (c.align == LayoutAlign::End) {
                after  = roomAfter;
                before = std::min(before, roomBefore);
            } else {
                before = roomBefore;
                after  = roomAfter;
            }
            break;
        }
    }
}

void Editor_Side_MarginBands(const DisplayProfile& p, std::vector<MarginBand>& out)
{
    out.clear();
    const std::vector<LayoutDebugRect>& rs = p.stripRects;
    for (const LayoutDebugRect& d : rs) {
        if (!d.editChild || d.editChild->margin == LayoutMargin{}) continue;
        if (d.parentIdx < 0 || d.parentIdx >= (int)rs.size()) continue;
        const LayoutDebugRect& P = rs[(size_t)d.parentIdx];
        const LayoutMargin& m = d.editChild->margin;
        const float L = d.outerX, T = d.outerY, R = d.outerX + d.outerW, B = d.outerY + d.outerH;
        const float pl = P.innerX, pt = P.innerY, pr = P.innerX + P.innerW, pb = P.innerY + P.innerH;
        auto add = [&](ItemSide s, float px, float l, float t, float r, float b) {
            if (px <= 0.0f || r <= l || b <= t) return;
            out.push_back({d.editChild, s, px, l, t, r, b});
        };
        if (P.type == LayoutType::Row) {
            add(ItemSide::Left,   m.left,   L - m.left, pt, L, pb);
            add(ItemSide::Right,  m.right,  R, pt, R + m.right, pb);
            add(ItemSide::Top,    m.top,    L, pt, R, pt + m.top);
            add(ItemSide::Bottom, m.bottom, L, pb - m.bottom, R, pb);
        } else if (P.type == LayoutType::Column) {
            add(ItemSide::Top,    m.top,    pl, T - m.top, pr, T);
            add(ItemSide::Bottom, m.bottom, pl, B, pr, B + m.bottom);
            add(ItemSide::Left,   m.left,   pl, T, pl + m.left, B);
            add(ItemSide::Right,  m.right,  pr - m.right, T, pr, B);
        } else {
            add(ItemSide::Left,   m.left,   L - m.left, T, L, B);
            add(ItemSide::Right,  m.right,  R, T, R + m.right, B);
            add(ItemSide::Top,    m.top,    L, T - m.top, R, T);
            add(ItemSide::Bottom, m.bottom, L, B, R, B + m.bottom);
        }
    }
}

std::wstring Editor_Side_MarginText(const LayoutMargin& m)
{
    std::wstring s;
    const struct { const wchar_t* word; float v; } sides[4] = {
        {L"left", m.left}, {L"top", m.top}, {L"right", m.right}, {L"bottom", m.bottom}};
    for (const auto& sd : sides) {
        if (sd.v <= 0.0f) continue;
        wchar_t b[48];
        swprintf_s(b, L"%ls%ls %g px", s.empty() ? L"" : L", ", sd.word, sd.v);
        s += b;
    }
    return s;
}

std::wstring Editor_Side_ItemName(const LayoutChild& c)
{
    if (!c.zoneId.empty())               return c.zoneId;
    if (c.widget == StripWidget::Brand)  return L"brand";
    if (c.widget == StripWidget::Clock)  return L"clock";
    return c.nested ? L"container" : L"content";
}

EditorWidgetRects Editor_Side_WidgetRects()
{
    return {EffectiveBrandRect(), EffectiveClockRect()};
}

bool Editor_Side_KeepWidgetHeights(DisplayProfile& p, const EditorWidgetRects& before)
{
    // A brand or clock with no height of its own is painted as tall as the topmost ticker
    // zone. When an edit changes that zone's height but not the strip's, the widget is given
    // the height it had, so its edges stay where they were.
    constexpr float kSamePx = 0.5f;   // under half a pixel is the same edge
    const EditorWidgetRects now = Editor_Side_WidgetRects();
    bool changed = false;
    auto keep = [&](StripWidget w, const D2D1_RECT_F& was, const D2D1_RECT_F& is) {
        LayoutChild* item = FindStripWidget(p, w);
        if (!item || item->h.IsFixed() || item->margin.top > 0.0f || item->margin.bottom > 0.0f) return;
        if (was.bottom <= was.top || is.bottom <= is.top) return;
        if (std::fabs(was.top - is.top) < kSamePx && std::fabs(was.bottom - is.bottom) < kSamePx) return;
        item->h = AxisSize::Fixed(std::round(was.bottom - was.top));
        changed = true;
    };
    keep(StripWidget::Brand, before.brand, now.brand);
    keep(StripWidget::Clock, before.clock, now.clock);
    return changed;
}

bool Editor_ClearMargin(HWND hwnd, LayoutChild* item, ItemSide side, bool allSides)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"clear-margin")) return false;
    SettleInput(hwnd, L"clear-margin");
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || !item) return false;
    const int ri = FindRecord(p->stripRects, item);
    if (ri < 0) return false;
    const int par = p->stripRects[(size_t)ri].parentIdx;
    const LayoutType pt = (par >= 0) ? p->stripRects[(size_t)par].type : LayoutType::Unset;
    Editor_Undo_Begin(g_activeProfileIdx);
    std::wstring cleared;
    for (ItemSide s : {ItemSide::Left, ItemSide::Top, ItemSide::Right, ItemSide::Bottom}) {
        if (!allSides && s != side) continue;
        const bool axisX = SideIsX(s), trailing = SideIsTrailing(s);
        float& m = MarginRef(*item, axisX, trailing);
        if (m <= 0.0f) continue;
        const bool main = IsLinearLayout(pt) && ((pt == LayoutType::Row) == axisX);
        AxisSize& sz = SizeOn(*item, axisX);
        if (sz.IsFixed() && (main || AlignedTo(item->align, trailing))) sz.value += m;
        m = 0.0f;
        static const wchar_t* kWords[4] = {L"left", L"top", L"right", L"bottom"};
        if (!cleared.empty()) cleared += L",";
        cleared += kWords[(int)s];
    }
    if (cleared.empty()) { Editor_Undo_Abort(); return false; }
    const std::wstring name = Editor_Side_ItemName(*item);
    const StripWidget  widget = item->widget;
    const EditorWidgetRects widgetsBefore = Editor_Side_WidgetRects();
    ApplyFullLayoutPipeline();
    if (Editor_Side_KeepWidgetHeights(*p, widgetsBefore)) ApplyFullLayoutPipeline();
    std::wstring selZone;
    if (widget != StripWidget::None) {
        g_editorSelectIdx = -1;
        g_selectedRectIdx = -1;
        g_editorChromeSel = widget == StripWidget::Brand ? EditorChromeSel::Brand
                                                         : EditorChromeSel::Clock;
    } else {
        for (int i = 0; i < (int)p->debugRects.size(); ++i) {
            if (p->debugRects[(size_t)i].editChild != item) continue;
            g_editorSelectIdx = i;
            g_selectedRectIdx = i;
            g_editorChromeSel = EditorChromeSel::None;
            selZone = p->debugRects[(size_t)i].zoneId;
            break;
        }
    }
    Editor_Undo_Commit(g_activeProfileIdx, selZone);
    wchar_t line[160];
    swprintf_s(line, L"[editor] margin-clear item=\"%ls\" sides=%ls\n", name.c_str(), cleared.c_str());
    Trace(line);
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}
