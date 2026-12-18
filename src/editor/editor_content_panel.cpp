// ────────────────────────────────────────────────────────────────────────────
// Glazeline — content editor panel (implementation).
//
// Edits the slides of one content zone in Content mode, over the main window's three
// columns (see "Content mode" below): zones and slide cards, the real strip with item pills
// and the item editor, the slide's motion, the shared settings and its markup.
//
// Three rules keep the edit model simple:
//   1. One selection. s_sel holds the selected element and the text caret;
//      render, mouse and keyboard all read it.
//   2. Every mutation goes through Edit(), which snapshots the zone's groups
//      before and after. Undo and redo restore snapshots, so there is no
//      per-operation inverse to keep correct.
//   3. "Dirty" means "differs from the backup taken before the first edit" and
//      is recomputed after every edit, undo and redo.
//
// The content worker is paused for the whole session, so the zone index and
// the undo history can never refer to content that was reloaded underneath.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>
#include <commdlg.h>

#include "editor_content_panel.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "../scene_types.h"
#include "../app_config.h"
#include "../chrome/editor_clay.h"
#include "../content/content_save.h"
#include "../content/variable_registry.h"
#include "../markup/markup_serialize.h"
#include "../render/render_assets.h"
#include "../render/render_brushes.h"
#include "../render/render_d2d.h"
#include "../render/render_layout.h"
#include "editor_constants.h"
#include "editor_content_mode.h"
#include "editor_controls.h"
#include "editor_design_system.h"
#include "editor_field.h"
#include "editor_inspector_pickers.h"
#include "editor_persist.h"
#include "editor_pill.h"
#include "editor_popup.h"
#include "editor_scrollbar.h"
#include "editor_source_card.h"
#include "editor_surface.h"
#include "editor_theme.h"
#include "editor_undo.h"

extern const EditorTheme*  g_editorTheme;
extern bool                Editor_InspectorTraceEnabled();
extern void                Editor_InspectorTrace(const wchar_t* line);
extern std::vector<Zone>   g_zones;          // runtime zones (what is rendered)
extern std::vector<Zone>   g_contentZones;   // parsed content (what is edited)
extern std::wstring        g_contentPath;
extern std::map<std::wstring, BadgeStyle> g_badgeStyles;
extern IDWriteTextFormat*  g_fmtInspectorVal;
extern float               g_windowHeight;   // the strip's height
extern ColorSpec           g_colText;        // the text color for text with none of its own

static int ContentZoneIndexFor(const Zone& z);

namespace {

// ─── Constants ────────────────────────────────────────────────────────────

constexpr float  kChipH          = EditorSize::controlHeight - EditorSpacing::s4;
constexpr float  kChipMaxTextW   = EditorSpacing::s64 * 4.0f;   // longer labels get an ellipsis
constexpr float  kHeaderSwatchCornerR = 3.0f;
constexpr float  kDragThresholdSq     = 25.0f;                  // 5 px
constexpr float  kWheelPxPerDelta     = 0.4f;
constexpr float  kTextLayoutMaxW      = 100000.0f;              // single line; the field scrolls
constexpr float  kDisabledAlpha       = 0.45f;                  // a control that can't be used now
constexpr size_t kUndoDepth           = 100;

// Layout tokens — all from the spacing scale or derived from it.
namespace ECT {
    constexpr float labelGap     = EditorSpacing::s16;
    constexpr float colGap       = EditorSpacing::s8;
    constexpr float labelTrackW  = EditorSpacing::s64;
    constexpr float sizeTrackW   = EditorSpacing::s64 + EditorSpacing::s24;   // 88
    constexpr float weightTrackW = EditorSpacing::s64 + EditorSpacing::s48;   // 112
}

// ─── Session state ────────────────────────────────────────────────────────

struct Selection {
    int  elem   = -1;      // selected element, -1 = none
    bool text   = false;   // keyboard input goes to the element's text
    int  caret  = 0;       // UTF-16 offset into the element's text
    int  anchor = 0;       // other end of the text selection
};

struct Snapshot {
    std::vector<CarouselGroup> groups;
    int       group = 0;
    int       slide = 0;
    Selection sel;
};

// `layout`: a Timing change. It lives on the layout's own undo stack (editor_undo), so this
// entry only keeps its place in Content mode's order; undo and redo step that stack.
struct UndoEntry { Snapshot before, after; bool layout = false; };

bool                   s_attached        = false;
bool                   s_deferredClose   = false;
bool                   s_deferredReapply = false;
std::wstring           s_zoneId;
Zone                   s_zoneSnapshot;          // last rendered runtime zone
int                    s_zoneIdx   = -1;        // into g_contentZones
bool                   s_freshZone = false;     // the zone was created by this session
int                    s_groupIdx  = 0;
int                    s_slideIdx  = 0;
Selection              s_sel;
bool                   s_dirty      = false;
bool                   s_haveBackup = false;
Zone                   s_backup;
FILETIME               s_openedMtime = {};
std::vector<UndoEntry> s_undo, s_redo;

// Color picker session.
Element                s_colorBefore;
bool                   s_colorActive = false;

// Chip drag. Selection happens on release so a press never reflows the strip.
int   s_dragChip = -1, s_dropSlot = -1;
bool  s_dragActive = false;
float s_dragStartX = 0, s_dragStartY = 0, s_dragCurX = 0, s_dragCurY = 0;
float s_dragGrabDX = 0, s_dragGrabDY = 0, s_dragChipW = 0, s_dragChipH = 0;

// Text field.
bool  s_textDrag     = false;
float s_textScrollX  = 0.0f;

// Panel scroll and hover.
float                 s_scrollY = 0.0f;
Scrollbar::DragState  s_scrollDrag;
bool                  s_scrollHover = false;
bool                  s_revealForm  = false;   // scroll the form into view on next paint

// ─── Lookup ───────────────────────────────────────────────────────────────

const Zone* FindZoneById(const std::wstring& id) {
    for (const auto& z : g_zones) if (z.id == id) return &z;
    return nullptr;
}

Zone* EditedZone() {
    if (s_zoneIdx < 0 || s_zoneIdx >= (int)g_contentZones.size()) return nullptr;
    return &g_contentZones[(size_t)s_zoneIdx];
}

template <class Groups>
auto SlideAt(Groups& groups) -> decltype(&groups[0].slides[0]) {
    if (s_groupIdx < 0 || s_groupIdx >= (int)groups.size()) return nullptr;
    auto& slides = groups[(size_t)s_groupIdx].slides;
    if (s_slideIdx < 0 || s_slideIdx >= (int)slides.size()) return nullptr;
    return &slides[(size_t)s_slideIdx];
}

Slide* EditedSlide() {
    Zone* z = EditedZone();
    return z ? SlideAt(z->groups) : nullptr;
}

// The same slide in the runtime zone, whose elements are shaped for drawing.
// An empty placeholder keeps "+ Add" reachable when the zone has no content.
const Slide& PanelSlide(const Zone& z) {
    static const Slide kEmpty;
    const Slide* s = SlideAt(z.groups);
    return s ? *s : kEmpty;
}

Element* ElementAt(int idx) {
    Slide* s = EditedSlide();
    if (!s || idx < 0 || idx >= (int)s->elements.size()) return nullptr;
    return &s->elements[(size_t)idx];
}

int SlideCount(const Zone& z) {
    int n = 0;
    for (const auto& g : z.groups) n += (int)g.slides.size();
    return n;
}

int SlideOrdinal(const Zone& z) {
    int n = 0;
    for (int i = 0; i < s_groupIdx && i < (int)z.groups.size(); ++i) n += (int)z.groups[(size_t)i].slides.size();
    return n + s_slideIdx;
}

void ClampSlide(const Zone& z) {
    s_groupIdx = std::clamp(s_groupIdx, 0, std::max(0, (int)z.groups.size() - 1));
    const int n = z.groups.empty() ? 0 : (int)z.groups[(size_t)s_groupIdx].slides.size();
    s_slideIdx = std::clamp(s_slideIdx, 0, std::max(0, n - 1));
}

bool PointInRect(D2D1_POINT_2F p, const D2D1_RECT_F& r) {
    return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
}

// The window showing the panel (the main window, in Content mode). The panel works in its
// client coordinates.
HWND s_hostHwnd = nullptr;

HWND HostHwnd() { return s_hostHwnd; }

void InvalidateHost() {
    if (HWND h = HostHwnd()) InvalidateRect(h, nullptr, FALSE);
}

// ─── Editable text ────────────────────────────────────────────────────────
// Text and badges own one string. A line is edited as the concatenation of its
// text runs, so each run keeps its own formatting.

std::wstring GetText(const Element& e) {
    if (e.type != ElemType::Inline) return e.text;
    std::wstring out;
    for (const auto& c : e.children) if (c.type == ElemType::Text) out += c.text;
    return out;
}

void ReplaceText(Element& e, int from, int to, const std::wstring& with) {
    if (e.type != ElemType::Inline) {
        e.text.replace((size_t)from, (size_t)(to - from), with);
        return;
    }
    Element* target   = nullptr;   // the run containing `from`
    int      targetAt = 0;
    int      base     = 0;
    for (auto& c : e.children) {
        if (c.type != ElemType::Text) continue;
        const int len = (int)c.text.size();
        if (!target && from <= base + len) { target = &c; targetAt = from - base; }
        const int a = std::max(from, base) - base;
        const int b = std::min(to, base + len) - base;
        if (b > a) c.text.erase((size_t)a, (size_t)(b - a));
        base += len;
    }
    if (with.empty()) return;
    if (target) { target->text.insert((size_t)targetAt, with); return; }
    Element run{};
    run.type = ElemType::Text;
    run.text = with;
    e.children.push_back(std::move(run));
}

// Caret stops never split a surrogate pair, a combining mark, a variation
// selector, a skin-tone modifier or a joined emoji.
bool ExtendsPrevious(const std::wstring& t, int i) {
    const wchar_t c = t[(size_t)i];
    if (IS_LOW_SURROGATE(c)) return i > 0 && IS_HIGH_SURROGATE(t[(size_t)i - 1]);
    if ((c >= 0x0300 && c <= 0x036F) || (c >= 0xFE00 && c <= 0xFE0F) ||
        c == 0x200D || c == 0x20E3) return true;
    if (c == 0xD83C && i + 1 < (int)t.size() &&
        t[(size_t)i + 1] >= 0xDFFB && t[(size_t)i + 1] <= 0xDFFF) return true;
    return i > 0 && t[(size_t)i - 1] == 0x200D;
}

int NextStop(const std::wstring& t, int i) {
    if (i >= (int)t.size()) return (int)t.size();
    ++i;
    while (i < (int)t.size() && ExtendsPrevious(t, i)) ++i;
    return i;
}

int PrevStop(const std::wstring& t, int i) {
    if (i <= 0) return 0;
    --i;
    while (i > 0 && ExtendsPrevious(t, i)) --i;
    return i;
}

int SnapToStop(const std::wstring& t, int i) {
    i = std::clamp(i, 0, (int)t.size());
    while (i > 0 && i < (int)t.size() && ExtendsPrevious(t, i)) --i;
    return i;
}

int NextWord(const std::wstring& t, int i) {
    const int n = (int)t.size();
    while (i < n && !iswspace(t[(size_t)i])) ++i;
    while (i < n &&  iswspace(t[(size_t)i])) ++i;
    return i;
}

int PrevWord(const std::wstring& t, int i) {
    while (i > 0 &&  iswspace(t[(size_t)i - 1])) --i;
    while (i > 0 && !iswspace(t[(size_t)i - 1])) --i;
    return i;
}

// ─── Selection ────────────────────────────────────────────────────────────

void ClearSelection() { s_sel = {}; s_textScrollX = 0.0f; }

void SelectElement(int idx) {
    const Element* e = ElementAt(idx);
    if (!e) { ClearSelection(); return; }
    s_sel.elem  = idx;
    s_sel.text  = e->type == ElemType::Text || e->type == ElemType::Inline;
    s_sel.caret = s_sel.anchor = (int)GetText(*e).size();
    s_textScrollX = 0.0f;
    s_revealForm  = true;
}

// ─── Edit / undo ──────────────────────────────────────────────────────────

Snapshot Take(const Zone& z) { return { z.groups, s_groupIdx, s_slideIdx, s_sel }; }

void TraceEdit(const wchar_t* what, const wchar_t* tail = L"") {
    if (!Editor_InspectorTraceEnabled()) return;
    const Element* e = ElementAt(s_sel.elem);
    const std::wstring line = std::wstring(L"[content] ") + what +
        L" sel=" + std::to_wstring(s_sel.elem) + L" caret=" + std::to_wstring(s_sel.caret) +
        L" dirty=" + (s_dirty ? L"1" : L"0") +
        L" undo=" + std::to_wstring(s_undo.size()) + L" redo=" + std::to_wstring(s_redo.size()) +
        L" text=\"" + (e ? GetText(*e) : std::wstring()) + L"\"" + tail + L"\n";
    Editor_InspectorTrace(line.c_str());
}

void AfterChange(const wchar_t* what) {
    if (const Zone* z = EditedZone())
        s_dirty = s_haveBackup && !ZonesContentEqual({ *z }, { s_backup });
    ApplyFullLayoutPipeline();
    InvalidateHost();
    TraceEdit(what);
}

void BackUpOnce() {
    const Zone* z = EditedZone();
    if (s_haveBackup || !z) return;
    s_backup     = *z;
    s_haveBackup = true;
}

void Edit(const wchar_t* what, const std::function<void(Zone&)>& mutate) {
    Zone* z = EditedZone();
    if (!z) return;
    BackUpOnce();
    UndoEntry u;
    u.before = Take(*z);
    mutate(*z);
    ClampSlide(*z);
    u.after = Take(*z);
    s_undo.push_back(std::move(u));
    if (s_undo.size() > kUndoDepth) s_undo.erase(s_undo.begin());
    s_redo.clear();
    AfterChange(what);
}

void EditElement(const wchar_t* what, const std::function<void(Element&)>& mutate) {
    if (!ElementAt(s_sel.elem)) return;
    Edit(what, [&](Zone&) { if (Element* e = ElementAt(s_sel.elem)) mutate(*e); });
}

// ─── Timing this session ──────────────────────────────────────────────────
// Timing edits the active layout's animation_overrides. What it changed since Content mode
// opened, or since the layout was last saved, is Content mode's to save or put back. Layout
// changes made before in Design are not: putting Timing back restores only the map as it was.

struct TimingBase {
    int                                       profile = -1;
    bool                                      hadMap  = false;
    std::map<std::wstring, AnimationOverride> map;
    unsigned long long                        undoMark = 0;   // layout steps after it are Timing's
};
TimingBase s_timingBase;

void TakeTimingBase() {
    s_timingBase = {};
    const int idx = g_activeProfileIdx;
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    const DisplayProfile& p = g_cfg.profiles[(size_t)idx];
    s_timingBase.profile  = idx;
    s_timingBase.hadMap   = p.animationOverrides != nullptr;
    if (p.animationOverrides) s_timingBase.map = *p.animationOverrides;
    s_timingBase.undoMark = Editor_Undo_Mark();
}

// Before Timing changes the layout: a saved layout is the new starting point.
void TimingBaseIfSaved() {
    if (!Persist_IsProfileDirty(g_activeProfileIdx)) TakeTimingBase();
}

bool SameOverride(const AnimationOverride& a, const AnimationOverride& b) {
    return a.scrollSpeed == b.scrollSpeed && a.scrollDelay == b.scrollDelay &&
           a.hold == b.hold && a.transition == b.transition;
}

bool TimingChanged() {
    const int idx = g_activeProfileIdx;
    if (!s_attached || idx != s_timingBase.profile || idx < 0 || idx >= (int)g_cfg.profiles.size()) return false;
    if (!Persist_IsProfileDirty(idx)) return false;
    const auto* m = g_cfg.profiles[(size_t)idx].animationOverrides.get();
    if ((m != nullptr) != s_timingBase.hadMap) return true;
    if (!m) return false;
    if (m->size() != s_timingBase.map.size()) return true;
    for (const auto& [role, ov] : *m) {
        const auto it = s_timingBase.map.find(role);
        if (it == s_timingBase.map.end() || !SameOverride(ov, it->second)) return true;
    }
    return false;
}

// Put Timing's changes back, and drop their layout undo steps. True when something changed.
bool RestoreTiming() {
    if (!TimingChanged()) return false;
    const int idx = s_timingBase.profile;
    DisplayProfile& p = g_cfg.profiles[(size_t)idx];
    p.animationOverrides = s_timingBase.hadMap
        ? std::make_unique<std::map<std::wstring, AnimationOverride>>(s_timingBase.map) : nullptr;
    Editor_Undo_DropSince(idx, s_timingBase.undoMark);
    ApplyFullLayoutPipeline();
    return true;
}

void Restore(const Snapshot& s) {
    Zone* z = EditedZone();
    if (!z) return;
    z->groups  = s.groups;
    s_groupIdx = s.group;
    s_slideIdx = s.slide;
    s_sel      = s.sel;
    ClampSlide(*z);
}

// A Timing entry steps the layout's stack. If that history is gone (the layout's changes
// were discarded), the entry is dropped and the next one is used.
void Undo() {
    while (!s_undo.empty()) {
        UndoEntry u = std::move(s_undo.back());
        s_undo.pop_back();
        if (!u.layout) Restore(u.before);
        else {
            TimingBaseIfSaved();
            if (!Editor_Undo(HostHwnd())) continue;
        }
        s_redo.push_back(std::move(u));
        AfterChange(L"undo");
        return;
    }
}

void Redo() {
    while (!s_redo.empty()) {
        UndoEntry u = std::move(s_redo.back());
        s_redo.pop_back();
        if (!u.layout) Restore(u.after);
        else {
            TimingBaseIfSaved();
            if (!Editor_Redo(HostHwnd())) continue;
        }
        s_undo.push_back(std::move(u));
        AfterChange(L"redo");
        return;
    }
}

// ─── Text editing ─────────────────────────────────────────────────────────

void ReplaceRange(int from, int to, const std::wstring& with) {
    if (from == to && with.empty()) return;
    EditElement(L"text", [&](Element& e) {
        const int n = (int)GetText(e).size();
        const int a = std::clamp(std::min(from, to), 0, n);
        const int b = std::clamp(std::max(from, to), 0, n);
        ReplaceText(e, a, b, with);
        s_sel.caret = s_sel.anchor = a + (int)with.size();
    });
}

void InsertText(const std::wstring& t) { ReplaceRange(s_sel.anchor, s_sel.caret, t); }

void MoveCaret(int to, bool extend) {
    s_sel.caret = to;
    if (!extend) s_sel.anchor = to;
}

void CopyToClipboard(HWND hwnd, const std::wstring& t) {
    if (t.empty() || !Editor_OpenClipboard(hwnd)) return;
    EmptyClipboard();
    const size_t bytes = (t.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* p = GlobalLock(mem)) {
            memcpy(p, t.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

// Pasted text lands on one line: tabs and line breaks become single spaces.
std::wstring ReadClipboard(HWND hwnd) {
    std::wstring out;
    if (!Editor_OpenClipboard(hwnd)) return out;
    if (HANDLE mem = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* p = (const wchar_t*)GlobalLock(mem)) {
            const wchar_t* end = p + GlobalSize(mem) / sizeof(wchar_t);
            for (; p < end && *p; ++p) {
                if (*p >= 0x20 && *p != 0x7F) out += *p;
                else if (!out.empty() && out.back() != L' ') out += L' ';
            }
            GlobalUnlock(mem);
        }
    }
    CloseClipboard();
    return out;
}

// ─── Elements and slides ──────────────────────────────────────────────────

void AddElement(Element e) {
    Edit(L"add", [&](Zone& z) {
        if (z.groups.empty()) z.groups.emplace_back();
        ClampSlide(z);
        auto& slides = z.groups[(size_t)s_groupIdx].slides;
        if (slides.empty()) slides.emplace_back();
        ClampSlide(z);
        Slide* s = EditedSlide();
        s->elements.push_back(std::move(e));
        SelectElement((int)s->elements.size() - 1);
        s_sel.anchor = 0;   // new text starts selected, ready to be typed over
    });
}

void DeleteElement(int idx) {
    if (!ElementAt(idx)) return;
    Edit(L"delete", [&](Zone&) {
        Slide* s = EditedSlide();
        s->elements.erase(s->elements.begin() + idx);
        ClearSelection();
        if (!s->elements.empty()) {
            SelectElement(std::min(idx, (int)s->elements.size() - 1));
            s_sel.text = false;   // the next Delete removes the highlighted chip
        }
    });
}

void MoveElement(int from, int to) {
    const Slide* cur = EditedSlide();
    const int n = cur ? (int)cur->elements.size() : 0;
    if (from == to || from < 0 || from >= n || to < 0 || to >= n) return;
    Edit(L"reorder", [&](Zone&) {
        auto& v = EditedSlide()->elements;
        Element e = std::move(v[(size_t)from]);
        v.erase(v.begin() + from);
        v.insert(v.begin() + to, std::move(e));
        SelectElement(to);
    });
}

Element MakeText(const wchar_t* t) {
    Element e{};
    e.type = ElemType::Text;
    e.text = t;
    return e;
}

void AddSlide() {
    Edit(L"add-slide", [&](Zone& z) {
        if (z.groups.empty()) z.groups.emplace_back();
        ClampSlide(z);
        Slide fresh;
        if (const Slide* cur = EditedSlide()) fresh.mode = cur->mode;
        fresh.elements.push_back(MakeText(L"New slide"));
        auto& slides = z.groups[(size_t)s_groupIdx].slides;
        s_slideIdx = slides.empty() ? 0 : s_slideIdx + 1;
        slides.insert(slides.begin() + s_slideIdx, std::move(fresh));
        SelectElement(0);
        s_sel.anchor = 0;
    });
}

void DeleteSlide() {
    if (!EditedSlide()) return;
    Edit(L"delete-slide", [&](Zone& z) {
        auto& slides = z.groups[(size_t)s_groupIdx].slides;
        slides.erase(slides.begin() + s_slideIdx);
        if (slides.empty()) z.groups.erase(z.groups.begin() + s_groupIdx);
        ClearSelection();
    });
}

// Empty text, lines, slides and groups have no meaning in the file. Drop them
// before saving so what is on screen is exactly what a reload produces.
void PruneEmpty(Zone& z) {
    for (auto& g : z.groups) {
        for (auto& s : g.slides) {
            for (auto& e : s.elements)
                std::erase_if(e.children, [](const Element& c) { return c.type == ElemType::Text && c.text.empty(); });
            std::erase_if(s.elements, [](const Element& e) {
                return (e.type == ElemType::Text && e.text.empty()) ||
                       (e.type == ElemType::Inline && e.children.empty());
            });
        }
        std::erase_if(g.slides, [](const Slide& s) { return s.elements.empty(); });
    }
    std::erase_if(z.groups, [](const CarouselGroup& g) { return g.slides.empty(); });
}

// ─── Drawing helpers ──────────────────────────────────────────────────────


// Make a single-line layout for chip labels / header summary. Uses
// g_fmtInspectorVal (NO_WRAP). Caller owns the layout.
Microsoft::WRL::ComPtr<IDWriteTextLayout> MakeChipLayout(
    const std::wstring& text, float maxW, float maxH)
{
    Microsoft::WRL::ComPtr<IDWriteTextLayout> out;
    if (!g_dw || !g_fmtInspectorVal || text.empty()) return out;
    IDWriteTextLayout* raw = nullptr;
    if (FAILED(g_dw->CreateTextLayout(text.c_str(), (UINT32)text.size(),
                                       g_fmtInspectorVal, maxW, maxH, &raw))) return out;
    out.Attach(raw);
    return out;
}

void DrawHeaderColorSwatch(const D2D1_RECT_F& rect, const ColorSpec& cs,
                            bool authored, bool violation) {
    D2D1_ROUNDED_RECT rr = { rect, kHeaderSwatchCornerR, kHeaderSwatchCornerR };
    const EditorTheme& th = *g_editorTheme;

    if (violation) {
        // State 4: violation-striped.
        // Muted fill background.
        D2D1_COLOR_F bg = th.textMuted; bg.a *= 0.20f;
        g_dynBrush->SetColor(bg);
        g_rt->FillRoundedRectangle(rr, g_dynBrush);
        // Diagonal stripes — 3 lines at 45°, mid-muted stroke. Push a
        // clip on the rounded swatch so stripes don't bleed past the
        // rounded corners.
        D2D1_COLOR_F stripe = th.textMuted; stripe.a *= 0.55f;
        g_dynBrush->SetColor(stripe);
        g_rt->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        const float step = 4.0f;                    // diagonal spacing
        // Draw lines whose endpoint X spans [-h, w+h] to cover the full
        // diagonal range (so stripes fully traverse the swatch).
        for (float x = -h; x < w + h; x += step) {
            D2D1_POINT_2F p0 = { rect.left + x,     rect.bottom };
            D2D1_POINT_2F p1 = { rect.left + x + h, rect.top    };
            g_rt->DrawLine(p0, p1, g_dynBrush, 1.0f);
        }
        g_rt->PopAxisAlignedClip();
        // Outline.
        D2D1_COLOR_F border = th.textMuted; border.a *= 0.45f;
        g_dynBrush->SetColor(border);
        g_rt->DrawRoundedRectangle(rr, g_dynBrush, 1.0f);
        return;
    }

    if (!authored) {
        // State 1: inherit-hollow — outline only.
        D2D1_COLOR_F border = th.textMuted; border.a *= 0.45f;
        g_dynBrush->SetColor(border);
        g_rt->DrawRoundedRectangle(rr, g_dynBrush, 1.0f);
        return;
    }

    // Border (subtle outline so swatch is readable against any panel tone).
    g_dynBrush->SetColor({0.0f, 0.0f, 0.0f, 0.40f});
    g_rt->DrawRoundedRectangle(rr, g_dynBrush, 0.75f);
    if (cs.isGradient && cs.gradStops.size() >= 2) {
        // State 3: real gradient (replaces prior two-band approximation that read as "split
        // swatch" on subtle gradients). CsBrush RAII handles MakeGradBrush + Release.
        CsBrush cb(cs, rect);
        g_rt->FillRoundedRectangle(rr, cb);
        // Re-stroke outline to keep the rounded edge crisp over the
        // gradient (some gradients touch the edge).
        g_dynBrush->SetColor({0.0f, 0.0f, 0.0f, 0.40f});
        g_rt->DrawRoundedRectangle(rr, g_dynBrush, 0.75f);
    } else {
        // State 2: solid.
        g_dynBrush->SetColor(cs.solid);
        g_rt->FillRoundedRectangle(rr, g_dynBrush);
    }
}

void DrawEditDropdown(const D2D1_RECT_F& r, const std::wstring& value, bool muted) {
    const EditorTheme& th = *g_editorTheme;
    // The real inspector field treatment: base fill + vertical depth gradient +
    // perimeter stroke + top-edge highlight (shared Editor_Field_DrawBackground).
    Editor_Field_DrawBackground(r, InspectorFieldVisualState::EnabledSet, /*focused=*/false, /*fade=*/1.0f);
    // Text inset: s8 left padding + s24 right clearance for the chevron.
    auto lay = MakeChipLayout(value.empty() ? L" " : value,
                              (r.right - r.left) - (EditorSpacing::s8 + EditorSpacing::s24),
                              r.bottom - r.top);
    if (lay) {
        lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        D2D1_COLOR_F tc = th.textPrimary;
        if (muted) { tc = th.textMuted; tc.a *= 0.9f; }
        g_dynBrush->SetColor(tc);
        g_rt->DrawTextLayout({ r.left + EditorSpacing::s8, r.top }, lay.Get(), g_dynBrush);
    }
    const float chx = r.right - EditorSpacing::s12, chy = (r.top + r.bottom) * 0.5f;
    D2D1_COLOR_F ch = th.textMuted; ch.a *= 0.8f;
    g_dynBrush->SetColor(ch);
    g_rt->DrawLine({ chx - 4.0f, chy - 2.0f }, { chx, chy + 2.5f }, g_dynBrush, 1.2f);
    g_rt->DrawLine({ chx, chy + 2.5f }, { chx + 4.0f, chy - 2.0f }, g_dynBrush, 1.2f);
}

const wchar_t* WeightName(DWRITE_FONT_WEIGHT w) {
    switch (w) {
        case DWRITE_FONT_WEIGHT_THIN:       return L"Thin";
        case DWRITE_FONT_WEIGHT_LIGHT:      return L"Light";
        case DWRITE_FONT_WEIGHT_MEDIUM:     return L"Medium";
        case DWRITE_FONT_WEIGHT_SEMI_BOLD:  return L"SemiBold";
        case DWRITE_FONT_WEIGHT_BOLD:       return L"Bold";
        case DWRITE_FONT_WEIGHT_EXTRA_BOLD: return L"ExtraBold";
        case DWRITE_FONT_WEIGHT_BLACK:      return L"Black";
        default:                            return L"Regular";
    }
}

// ─── Chip strip ───────────────────────────────────────────────────────────

std::wstring SegmentChipLabel(const Element& e) {
    switch (e.type) {
        case ElemType::Variable: return L"@" + e.tokenId;
        case ElemType::Badge:    return !e.text.empty() ? e.text : (L"#" + e.badgeType);
        case ElemType::Asset: {
            std::wstring s = e.assetSrc;
            const size_t slash = s.find_last_of(L"/\\");
            if (slash != std::wstring::npos) s = s.substr(slash + 1);
            return s.empty() ? L"[asset]" : s;
        }
        case ElemType::Space:    return L"space";
        case ElemType::Inline: {
            std::wstring acc;
            for (const auto& c : e.children)
                if (c.type == ElemType::Text) acc += c.text;
            return acc.empty() ? L"line" : acc;
        }
        case ElemType::Text:
        default:                 return e.text;
    }
}

struct ChipBox { int elemIdx; D2D1_RECT_F rect; };   // an item and where it is drawn

// ─── Item editor layout ───────────────────────────────────────────────────
// The items and the selected item's editor, placed by BuildMiddle. Render and hit-test
// share it.

struct PanelLayout {
    D2D1_RECT_F chipArea{};
    bool        hasForm = false, hasText = false, hasFont = false, hasColor = false,
                hasEffect = false, hasToken = false, hasWidth = false;
    D2D1_RECT_F formHeader{}, delItem{};
    D2D1_RECT_F textLabel{}, textField{};
    D2D1_RECT_F fontLabel{}, fontFamily{}, fontSize{}, fontWeight{};
    D2D1_RECT_F colorLabel{}, colorSwatch{};
    D2D1_RECT_F choiceLabel{}, choice{};     // effect, variable or width dropdown
};

// ─── Text field ───────────────────────────────────────────────────────────

D2D1_RECT_F TextInner(const PanelLayout& L) {
    return { L.textField.left + EditorSpacing::s8, L.textField.top,
             L.textField.right - EditorSpacing::s8, L.textField.bottom };
}

Microsoft::WRL::ComPtr<IDWriteTextLayout> MakeFieldLayout(const std::wstring& t, float h) {
    auto lay = MakeChipLayout(t.empty() ? L" " : t, kTextLayoutMaxW, h);
    if (lay) lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    return lay;
}

float CaretX(IDWriteTextLayout* lay, int offset, DWRITE_HIT_TEST_METRICS* out = nullptr) {
    float x = 0.0f, y = 0.0f;
    DWRITE_HIT_TEST_METRICS m{};
    lay->HitTestTextPosition((UINT32)offset, FALSE, &x, &y, &m);
    if (out) *out = m;
    return x;
}

int CaretFromPoint(const PanelLayout& L, const Element& e, float px) {
    const std::wstring t = GetText(e);
    const D2D1_RECT_F inner = TextInner(L);
    auto lay = MakeFieldLayout(t, inner.bottom - inner.top);
    if (!lay || t.empty()) return 0;
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    lay->HitTestPoint(px - inner.left + s_textScrollX, (inner.bottom - inner.top) * 0.5f, &trailing, &inside, &m);
    return SnapToStop(t, (int)m.textPosition + (trailing ? (int)m.length : 0));
}

void DrawTextField(const PanelLayout& L, const Element& e) {
    const EditorTheme& th = *g_editorTheme;
    Editor_Field_DrawBackground(L.textField, InspectorFieldVisualState::EnabledSet, s_sel.text, 1.0f);
    const D2D1_RECT_F inner = TextInner(L);
    const std::wstring t = GetText(e);
    auto lay = MakeFieldLayout(t, inner.bottom - inner.top);
    if (!lay) return;

    const int caret  = std::clamp(s_sel.caret,  0, (int)t.size());
    const int anchor = std::clamp(s_sel.anchor, 0, (int)t.size());
    DWRITE_HIT_TEST_METRICS cm{};
    const float caretX = CaretX(lay.Get(), caret, &cm);

    // Keep the caret in view; never scroll past the end of the text.
    DWRITE_TEXT_METRICS tm{};
    lay->GetMetrics(&tm);
    const float w = inner.right - inner.left;
    if (s_sel.text) {
        if (caretX - s_textScrollX > w - EditorStroke::medium) s_textScrollX = caretX - w + EditorStroke::medium;
        if (caretX < s_textScrollX) s_textScrollX = caretX;
    }
    s_textScrollX = std::clamp(s_textScrollX, 0.0f,
                               std::max(0.0f, tm.widthIncludingTrailingWhitespace - w + EditorStroke::medium));

    g_rt->PushAxisAlignedClip(inner, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const float x0 = inner.left - s_textScrollX;
    const float top = inner.top + cm.top, bottom = top + cm.height;
    if (s_sel.text && caret != anchor) {
        const float a = CaretX(lay.Get(), std::min(caret, anchor));
        const float b = CaretX(lay.Get(), std::max(caret, anchor));
        D2D1_COLOR_F hl = th.selection;
        hl.a *= 0.35f;
        g_dynBrush->SetColor(hl);
        g_rt->FillRectangle({ x0 + a, top, x0 + b, bottom }, g_dynBrush);
    }
    g_dynBrush->SetColor(th.textPrimary);
    if (!t.empty()) g_rt->DrawTextLayout({ x0, inner.top }, lay.Get(), g_dynBrush);
    if (s_sel.text)
        g_rt->FillRectangle({ x0 + caretX, top, x0 + caretX + EditorStroke::thin, bottom }, g_dynBrush);
    g_rt->PopAxisAlignedClip();
}

// ─── Panel render ─────────────────────────────────────────────────────────

std::wstring Px(float v) { return std::to_wstring((int)std::lround(v)) + L"px"; }

const wchar_t* TypeName(ElemType t) {
    switch (t) {
        case ElemType::Badge:    return L"Badge";
        case ElemType::Asset:    return L"Image";
        case ElemType::Inline:   return L"Line";
        case ElemType::Variable: return L"Variable";
        case ElemType::Space:    return L"Space";
        default:                 return L"Text";
    }
}

// ─── Popups ───────────────────────────────────────────────────────────────

PopupItem Choice(const std::wstring& label, int cmd, bool checked) {
    PopupItem it;
    it.label   = label;
    it.cmd     = cmd;
    it.checked = checked;
    return it;
}

// `pick` receives the chosen command minus one, i.e. a zero-based index.
void ShowMenu(const D2D1_RECT_F& anchor, std::vector<PopupItem> items, std::function<void(int)> pick) {
    HWND host = HostHwnd();
    if (!host || Editor_Popup_IsActive()) return;
    Editor_ShowPopup(host, anchor, PopupAnchor::BelowRect, std::move(items),
                     [pick](int cmd) { if (cmd > 0) pick(cmd - 1); InvalidateHost(); });
}

template <class T> using Options = std::vector<std::pair<std::wstring, T>>;

// A dropdown over a list of values. Picking the current value does nothing.
template <class T>
void ShowChoices(const D2D1_RECT_F& anchor, const wchar_t* what, Options<T> opts, T current,
                 std::function<void(Element&, const T&)> apply) {
    std::vector<PopupItem> items;
    for (size_t i = 0; i < opts.size(); ++i)
        items.push_back(Choice(opts[i].first, (int)i + 1, opts[i].second == current));
    ShowMenu(anchor, std::move(items), [=](int i) {
        if (i >= (int)opts.size() || opts[(size_t)i].second == current) return;
        EditElement(what, [&](Element& e) { apply(e, opts[(size_t)i].second); });
    });
}

// Standard sizes plus the current value when it isn't one of them.
Options<float> PixelOptions(std::initializer_list<float> sizes, float current, bool inherit) {
    Options<float> out;
    if (inherit) out.push_back({ L"Same as zone", 0.0f });
    bool listed = inherit && current == 0.0f;
    for (float s : sizes) {
        if (!listed && current < s) out.push_back({ Px(current), current });
        listed = listed || current <= s;
        out.push_back({ Px(s), s });
    }
    if (!listed) out.push_back({ Px(current), current });
    return out;
}

void OpenChoice(const PanelLayout& L, const Element& e) {
    if (L.hasEffect) {
        ShowChoices<EffectType>(L.choice, L"effect",
            { { L"None", EffectType::None }, { L"Breathing", EffectType::Breathing } }, e.effect.type,
            [](Element& el, const EffectType& t) {
                const auto& d = g_cfg.animation.breathing;
                el.effect.type     = t;
                el.effect.speed    = d.speed;
                el.effect.minAlpha = d.minAlpha;
                el.effect.maxAlpha = d.maxAlpha;
            });
    } else if (L.hasToken) {
        Options<std::wstring> opts;
        for (const auto& t : VariableTokens()) opts.push_back({ L"@" + t, t });
        if (!opts.empty())
            ShowChoices<std::wstring>(L.choice, L"token", opts, e.tokenId,
                [](Element& el, const std::wstring& t) { el.tokenId = t; });
    } else if (e.type == ElemType::Asset) {
        ShowChoices<float>(L.choice, L"width", PixelOptions({ 16, 24, 32, 48, 64, 96, 128 }, e.assetWidth, false), e.assetWidth,
            [](Element& el, const float& w) {
                if (el.assetWidth > 0.0f) el.assetHeight *= w / el.assetWidth;   // keep the aspect ratio
                el.assetWidth = w;
            });
    } else {
        ShowChoices<float>(L.choice, L"width", PixelOptions({ 8, 16, 24, 32, 48, 64, 96, 128 }, e.spaceWidth, false), e.spaceWidth,
            [](Element& el, const float& w) { el.spaceWidth = w; });
    }
}

void ApplyColor(Element& e, const ColorSpec& c, bool inherit) {
    if (e.type == ElemType::Badge) {
        if (!inherit) e.style.bg = c;
        return;
    }
    e.hasTextColor = !inherit;
    if (!inherit) e.textColor = c;
    // A line's color covers every run, so it replaces the per-run colors.
    for (auto& child : e.children) child.hasTextColor = false;
}

void OpenColor(const D2D1_RECT_F& anchor) {
    const Element* el = ElementAt(s_sel.elem);
    HWND host = HostHwnd();
    if (!host || !el || s_colorActive) return;
    BackUpOnce();   // the live preview writes to the element before any commit
    const bool badge = el->type == ElemType::Badge;
    s_colorBefore = *el;
    s_colorActive = true;
    Editor_ColorPicker_Show(host, anchor, badge ? el->style.bg : el->textColor,
        !badge && !el->hasTextColor,
        [](ColorSpec c, bool inherit) {
            if (!s_colorActive) return;
            s_colorActive = false;
            if (Element* e = ElementAt(s_sel.elem)) *e = s_colorBefore;
            EditElement(L"color", [&](Element& e) { ApplyColor(e, c, inherit); });
        },
        [](ColorSpec c) {   // live preview: one re-layout per frame, not per mouse move
            if (Element* e = ElementAt(s_sel.elem)) ApplyColor(*e, c, false);
            s_deferredReapply = true;
        },
        [] {
            if (!s_colorActive) return;
            s_colorActive = false;
            if (Element* e = ElementAt(s_sel.elem)) *e = s_colorBefore;
            AfterChange(L"color-cancel");
        });
}

// Ask for an image. Files from elsewhere are copied into assets/images so the
// content stays self-contained.
void AddImage() {
    wchar_t file[MAX_PATH] = {};
    OPENFILENAMEW of{};
    of.lStructSize     = sizeof(of);
    of.hwndOwner       = HostHwnd();
    of.lpstrFilter     = L"Images\0*.png;*.svg;*.jpg;*.jpeg;*.bmp\0";
    of.lpstrFile       = file;
    of.nMaxFile        = MAX_PATH;
    of.lpstrTitle      = L"Add image";
    of.Flags           = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&of)) return;

    const std::wstring path = file;
    std::wstring name = path.substr(path.find_last_of(L"\\/") + 1);
    if (!Asset_IsSameFile(name, path)) {
        const size_t dot = std::min(name.find_last_of(L'.'), name.size());
        const std::wstring stem = name.substr(0, dot), ext = name.substr(dot);
        for (int i = 2; !Asset_ResolvePath(name).empty(); ++i) name = stem + L"-" + std::to_wstring(i) + ext;
        CreateDirectoryW(g_assetsImageDir.c_str(), nullptr);
        if (!CopyFileW(path.c_str(), (g_assetsImageDir + name).c_str(), TRUE)) {
            MessageBoxW(of.hwndOwner, (L"Couldn't copy the image into\n" + g_assetsImageDir).c_str(),
                        L"Glazeline", MB_ICONWARNING);
            return;
        }
    }
    Element e{};
    e.type         = ElemType::Asset;
    e.assetSrc     = name;
    e.assetWidth   = e.assetHeight = EditorSpacing::s32;
    e.assetMarginR = EditorSpacing::s8;
    AddElement(std::move(e));
}

bool FileMtime(const std::wstring& path, FILETIME& out) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return false;
    out = d.ftLastWriteTime;
    return true;
}

// ─── Content mode: the panel across the main window's three columns ───────
// Left: the zones with content and the chosen zone's slides. Middle: the real strip at
// actual size (main.cpp draws it into `strip`), the slide's items, the selected item's
// editor. Right: how the slide moves, the settings shared by every zone, and the slide's
// markup. One Clay layout per column, read back by id; render and input share it.

namespace HCT {
    constexpr float sideGutter    = EditorSemantic::paddingPanel;    // s16, as the Design panels
    constexpr float midGutter     = EditorSemantic::paddingWindow;   // s24
    constexpr float cardPad       = EditorSpacing::s16;
    constexpr float slideCardPad  = EditorSpacing::s8;
    constexpr float sectionGap    = EditorSemantic::gapSection;      // s16
    constexpr float tight         = EditorSemantic::gapTight;        // s8
    constexpr float rowGap        = EditorSpacing::s12;
    constexpr float inlineGap     = EditorSemantic::gapInline;       // s4
    constexpr float ctlH          = EditorSize::controlHeight;
    constexpr float captionH      = EditorSpacing::s16;
    constexpr float rowH          = EditorSize::listRowHeight;
    constexpr float slidePreviewH = EditorSpacing::s48;
    constexpr float stripMaxH     = EditorSpacing::s64 * 3.0f;       // taller strips show a band around the zone
    constexpr float labelTrackW   = EditorSpacing::s64 * 2.0f + EditorSpacing::s16;   // 144: "Space between items"
    constexpr float buttonW       = EditorSpacing::s64 + EditorSpacing::s32;   // 96
    constexpr float fontTrackW    = EditorSpacing::s64 * 2.0f;       // 128: Size and Weight fit "Same as zone"
    constexpr float codePad       = EditorSpacing::s12;
    constexpr float pillPadX      = EditorSpacing::s12;              // item pills
    constexpr float iconInset     = EditorSpacing::s4;               // icon inside its pill
    constexpr float warnMarkW     = EditorSpacing::s12;              // warning triangle, fits the caption line
}

// The strip's own background color (the color system's near-black), behind slide previews.
constexpr D2D1_COLOR_F kStripBg = { 0x0D / 255.0f, 0x0F / 255.0f, 0x14 / 255.0f, 1.0f };
// The smallest a slide preview gets: the zone at least this tall in its card, so the words
// stay readable. A slide longer than that fades out at the card's right edge.
constexpr float kPreviewMinZoneH = EditorSpacing::s16;
constexpr float kPreviewFadeW    = EditorSpacing::s24;
// How much the rest of the strip is darkened around the edited zone (editor overlay only).
constexpr float kNeighborDimAlpha = 0.6f;

enum class AddKind { Text, Badge, Icon, Value, Space };
struct AddButton { AddKind kind; const wchar_t* w; const char* u8; };
constexpr AddButton kAddButtons[] = {
    { AddKind::Text,  L"+ Text",  "+ Text"  },
    { AddKind::Badge, L"+ Badge", "+ Badge" },
    { AddKind::Icon,  L"+ Icon",  "+ Icon"  },
    { AddKind::Value, L"+ Value", "+ Value" },
    { AddKind::Space, L"+ Space", "+ Space" },
};
constexpr int kAddCount = (int)(sizeof(kAddButtons) / sizeof(kAddButtons[0]));

struct HostedZoneRow   { std::wstring id, name; int slides = 0; D2D1_RECT_F rect{}; };
struct HostedSlideCard { int group = 0, slide = 0; D2D1_RECT_F card{}, preview{}, label{}; };

struct HostedLayout {
    D2D1_RECT_F left{}, middle{}, right{};
    // Left column.
    D2D1_RECT_F zonesCap{}, slidesCap{}, addSlide{};
    std::vector<HostedZoneRow>   zones;
    std::vector<HostedSlideCard> slides;
    float leftH = 0.0f;
    // Middle column.
    D2D1_RECT_F previewCard{}, previewTitle{}, pause{}, restart{}, strip{}, stripNote{};
    D2D1_RECT_F stripWarn{};                      // "wider than its zone", only when slideWide
    D2D1_RECT_F stripWarnMark{}, stripWarnText{}; // its warning mark and its words
    bool        slideWide = false;                // a still slide wider than its zone on the strip
    float       slideW = 0.0f, zoneW = 0.0f;      // the two widths compared
    D2D1_RECT_F itemsCard{}, addBtn[kAddCount]{};
    D2D1_RECT_F formCard{}, dupItem{}, effectWell{}, effectSeg[2]{};
    D2D1_RECT_F fontCaps[3]{}, colorNote{};
    bool        badgeType = false;   // the choice row is the badge's Type
    PanelLayout form;   // chipArea and the item editor's controls
    float midH = 0.0f;
    // Right column.
    D2D1_RECT_F slideTitle{}, delSlide{};
    D2D1_RECT_F motionCard{}, motionCap{}, modeCap{}, modeWell{}, modeSeg[2]{};
    D2D1_RECT_F speedLabel{}, speedVal{}, gapLabel{}, gapVal{}, motionNote{}, openMotion{};
    bool        still = false;       // a still slide: no speed or spacing
    D2D1_RECT_F timingCard{}, timingCap{}, holdLabel{}, holdVal{}, transLabel{}, transVal{}, timingNote{};
    bool        holdSet = false, transSet = false;   // the role has its own value (else the shared one)
    std::wstring alsoW;              // the other zones with this role, "" for none
    D2D1_RECT_F textCard{}, textCap{}, caseLabel{}, caseVal{}, caseNote{};
    D2D1_RECT_F markupCard{}, markupCap{}, copy{}, code{}, markupNote{};
    float rightH = 0.0f;
    // Words shown, kept with the layout so render and the Clay text agree.
    std::wstring speedW, gapW, holdW, transW, caseW, motionNoteW, timingNoteW, caseNoteW, markupW;
};

D2D1_RECT_F s_hostLeft{}, s_hostMiddle{}, s_hostRight{};   // the three columns, client coords
float       s_leftScrollY  = 0.0f;
float       s_rightScrollY = 0.0f;
bool        s_paused       = false;   // the strip holds still on the edited slide
bool        s_restart      = false;   // the strip starts the slide over on the next frame
int         s_hostHover    = 0;       // HostHit code under the cursor
HostedLayout s_hl;                     // built by the backdrop pass, drawn by the content pass
D2D1_RECT_F s_zoneOnStrip{};           // the edited zone on the strip, client coords

constexpr wchar_t kMotionNote[] = L"Set in the layout, for this zone.";
constexpr wchar_t kCaseNote[]   = L"Applies to all text. Badges are always in capitals.";
constexpr wchar_t kWideNote[]   = L"This slide is wider than its zone.";
constexpr wchar_t kWherePath[]  = L"profiles/_template.json";
constexpr wchar_t kMarkupNote[] = L"This is what the editor saves in content.gzl. Edit the file by "
                                  L"hand and the strip updates the same way.";

bool Hosted() { return s_hostHwnd != nullptr; }

std::wstring ZoneTitle(const std::wstring& id) {
    std::wstring s = id;
    if (!s.empty()) s[0] = (wchar_t)towupper(s[0]);
    return s;
}

std::wstring Num(float v) {
    wchar_t b[32];
    if (std::fabs(v - std::round(v)) < 0.005f) swprintf_s(b, L"%.0f", v);
    else                                       swprintf_s(b, L"%.2g", v);
    return b;
}

// A file path that wraps as one word. DirectWrite may break after '/' and around '_';
// a word joiner (U+2060, drawn as nothing) between the characters forbids it.
std::wstring Unbreakable(const std::wstring& s) {
    constexpr wchar_t kWordJoiner = L'\x2060';
    std::wstring out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i) out += kWordJoiner;
        out += s[i];
    }
    return out;
}

// Where the shared timing and capitals settings live.
std::wstring WhereNote() {
    return L"Change it in " + Unbreakable(kWherePath) + L", under animation.";
}

// Height of `text` wrapped at `width` in `fmt`.
float WrappedHeight(const std::wstring& text, IDWriteTextFormat* fmt, float width) {
    if (!g_dw || !fmt || text.empty() || width <= 0.0f) return 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, width, 1.0e6f, &lay)))
        return 0.0f;
    lay->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    DWRITE_TEXT_METRICS m{};
    lay->GetMetrics(&m);
    return std::ceil(m.height);
}

void DrawWrapped(const std::wstring& text, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, D2D1_COLOR_F c) {
    if (!g_dw || !fmt || text.empty()) return;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, r.right - r.left,
                                      r.bottom - r.top, &lay))) return;
    lay->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    g_dynBrush->SetColor(c);
    g_rt->DrawTextLayout({ r.left, r.top }, lay.Get(), g_dynBrush);
}

// Small spaced capitals, the Design panels' section label style.
void DrawCaption(const std::wstring& text, const D2D1_RECT_F& r, D2D1_COLOR_F c) {
    if (!g_dw || !g_fmtInspectorHeader || text.empty()) return;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), g_fmtInspectorHeader,
                                      r.right - r.left, r.bottom - r.top, &lay))) return;
    Microsoft::WRL::ComPtr<IDWriteTextLayout1> lay1;
    constexpr float kTracking = 0.5f;
    if (SUCCEEDED(lay.As(&lay1)))
        lay1->SetCharacterSpacing(0.0f, kTracking, 0.0f, DWRITE_TEXT_RANGE{ 0, (UINT32)text.size() });
    lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    g_dynBrush->SetColor(c);
    g_rt->DrawTextLayout({ r.left, r.top }, lay.Get(), g_dynBrush);
}

// One line, vertically centered, ellipsized to `width` (the layout box starts at x, y).
void DrawLineAt(const std::wstring& text, IDWriteTextFormat* fmt, float x, float y, float width, float height,
                D2D1_COLOR_F c, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (!g_dw || !fmt || text.empty() || width <= 0.0f) return;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, width, height, &lay))) return;
    static Microsoft::WRL::ComPtr<IDWriteInlineObject> s_sign;
    if (!s_sign) g_dw->CreateEllipsisTrimmingSign(fmt, &s_sign);
    const DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    lay->SetTrimming(&trim, s_sign.Get());
    lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    lay->SetTextAlignment(align);
    g_dynBrush->SetColor(c);
    g_rt->DrawTextLayout({ x, y }, lay.Get(), g_dynBrush);
}

// One line, vertically centered, ellipsized to the rect.
void DrawLine(const std::wstring& text, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, D2D1_COLOR_F c,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    DrawLineAt(text, fmt, r.left, r.top, r.right - r.left, r.bottom - r.top, c, align);
}

// A warning triangle with the "!" cut out, in a 1 x 1 box. Built once; the alternate fill
// mode makes the bar and dot holes.
ID2D1PathGeometry* WarnMarkGeometry() {
    static Microsoft::WRL::ComPtr<ID2D1PathGeometry> s_geo;
    if (s_geo || !g_factory) return s_geo.Get();
    constexpr float kTriH    = 0.866f;                  // height of an equilateral triangle of side 1
    constexpr float kTop     = (1.0f - kTriH) * 0.5f;   // centered in the box
    constexpr float kMid     = 0.5f;
    constexpr float kBarHalf = 0.08f;                   // the "!" bar, half its width
    constexpr float kBarTop  = 0.36f, kBarBottom = 0.66f;
    constexpr float kDotY    = 0.79f, kDotR = 0.08f;    // the "!" dot
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(g_factory->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) return nullptr;
    sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
    const auto poly = [&](std::initializer_list<D2D1_POINT_2F> pts) {
        sink->BeginFigure(*pts.begin(), D2D1_FIGURE_BEGIN_FILLED);
        for (auto it = pts.begin() + 1; it != pts.end(); ++it) sink->AddLine(*it);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    };
    poly({ { kMid, kTop }, { 1.0f, kTop + kTriH }, { 0.0f, kTop + kTriH } });
    poly({ { kMid - kBarHalf, kBarTop }, { kMid + kBarHalf, kBarTop },
           { kMid + kBarHalf, kBarBottom }, { kMid - kBarHalf, kBarBottom } });
    sink->BeginFigure({ kMid - kDotR, kDotY }, D2D1_FIGURE_BEGIN_FILLED);
    for (const float x : { kMid + kDotR, kMid - kDotR })
        sink->AddArc({ { x, kDotY }, { kDotR, kDotR }, 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL });
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return nullptr;
    s_geo = geo;
    return s_geo.Get();
}

// The warning mark, as wide as `r` and centered in it.
void DrawWarnMark(const D2D1_RECT_F& r, D2D1_COLOR_F c) {
    ID2D1PathGeometry* geo = WarnMarkGeometry();
    if (!geo || r.right <= r.left) return;
    const float s = r.right - r.left;
    const float y = (r.top + r.bottom - s) * 0.5f;
    D2D1_MATRIX_3X2_F old;
    g_rt->GetTransform(&old);
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(r.left, y) * old);
    g_dynBrush->SetColor(c);
    g_rt->FillGeometry(geo, g_dynBrush);
    g_rt->SetTransform(old);
}

PillBackgroundSpec GlassPill(const D2D1_RECT_F& r, bool primary = false) {
    PillBackgroundSpec spec{ r, Editor_PillRadius(r), PillVariant::Glass,
                             /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
    spec.glassPrimary = primary;
    return spec;
}

void DrawPillButton(const D2D1_RECT_F& r, const wchar_t* label, bool enabled, bool hovered,
                    float fade, bool primary = false) {
    const EditorTheme& th = *g_editorTheme;
    const PillBackgroundSpec  spec  = GlassPill(r, primary);
    const PillBackgroundState state = { hovered && enabled ? 1.0f : 0.0f, primary, !enabled, fade };
    Editor_PillButton_DrawBackground(spec, state, th);
    g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, state, th));
    g_rt->DrawTextW(label, (UINT32)wcslen(label), g_fmtPillCenter, r, g_dynBrush);
}

void DrawSegments(const D2D1_RECT_F& well, const D2D1_RECT_F* segs, const wchar_t* const* labels,
                  int n, int chosen, int hoverIdx, float fade) {
    const EditorTheme& th = *g_editorTheme;
    Editor_DrawSegmentWell(well, fade, th);
    for (int i = 0; i < n; ++i) {
        const float hv = (i == hoverIdx && i != chosen) ? 1.0f : 0.0f;
        Editor_DrawSegment(segs[i], i == chosen, hv, fade, th);
        g_dynBrush->SetColor(Editor_SegmentLabelColor(i == chosen, hv, fade, th));
        g_rt->DrawTextW(labels[i], (UINT32)wcslen(labels[i]), g_fmtPillCenter, segs[i], g_dynBrush);
    }
}

// ─── Item pills: each item drawn as itself ────────────────────────────────

float ItemTextWidth(const std::wstring& s, IDWriteTextFormat* fmt) {
    if (!g_dw || !fmt || s.empty()) return 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt, kTextLayoutMaxW, kChipH, &lay)))
        return 0.0f;
    DWRITE_TEXT_METRICS m{};
    lay->GetMetrics(&m);
    return std::ceil(std::min(m.widthIncludingTrailingWhitespace, kChipMaxTextW));   // whole pixels, never short
}

std::wstring BadgeLabel(const Element& e) {
    std::wstring s = e.text.empty() ? e.badgeType : e.text;
    for (auto& c : s) c = (wchar_t)towupper(c);   // badges always show in capitals
    return s;
}

std::wstring ItemPillText(const Element& e) {
    switch (e.type) {
        case ElemType::Badge:    return BadgeLabel(e);
        case ElemType::Variable: return L"@" + e.tokenId;
        case ElemType::Space:    return L"Space";
        default:                 return SegmentChipLabel(e);
    }
}

float ItemPillWidth(const Element& e) {
    if (e.type == ElemType::Asset) return kChipH;   // the icon, in a round pill
    IDWriteTextFormat* fmt = e.type == ElemType::Badge ? g_fmtPillCenter : g_fmtInspectorVal;
    return std::max(kChipH, ItemTextWidth(ItemPillText(e), fmt) + 2.0f * HCT::pillPadX);
}

void DrawItemPill(const Element& e, const D2D1_RECT_F& r, bool selected, float alphaK) {
    const EditorTheme& th = *g_editorTheme;
    if (e.type == ElemType::Badge) {
        // The badge's own fill and text color, in a pill like the badge on the strip.
        const float rad = Editor_PillRadius(r);
        const D2D1_ROUNDED_RECT rr = { r, rad, rad };
        if (e.style.bg.isGradient && e.style.bg.gradStops.size() >= 2) {
            CsBrush cb(e.style.bg, r);
            g_rt->FillRoundedRectangle(rr, cb);
        } else {
            D2D1_COLOR_F f = e.style.bg.solid;
            f.a *= alphaK;
            g_dynBrush->SetColor(f);
            g_rt->FillRoundedRectangle(rr, g_dynBrush);
        }
        D2D1_COLOR_F tc = e.style.color;
        tc.a *= alphaK;
        DrawLine(BadgeLabel(e), g_fmtPillCenter, r, tc, DWRITE_TEXT_ALIGNMENT_CENTER);
        if (selected) {   // a ring just outside the badge, so its own colors stay as they are
            const float o = EditorStroke::medium;
            g_dynBrush->SetColor(th.chromeText);
            g_rt->DrawRoundedRectangle({ { r.left - o, r.top - o, r.right + o, r.bottom + o }, rad + o, rad + o },
                                       g_dynBrush, EditorStroke::medium);
        }
        return;
    }

    // Everything else sits on a glass pill; the selected item is the white pill.
    const PillBackgroundSpec  spec  = GlassPill(r, selected);
    const PillBackgroundState state = { 0.0f, selected, false, alphaK };
    Editor_PillButton_DrawBackground(spec, state, th);

    if (e.type == ElemType::Asset) {
        const D2D1_RECT_F box = { r.left + HCT::iconInset, r.top + HCT::iconInset,
                                  r.right - HCT::iconInset, r.bottom - HCT::iconInset };
        if (ID2D1Bitmap* bmp = Render_LookupAssetBitmap(e.assetCacheKey)) {
            const D2D1_SIZE_F sz = bmp->GetSize();
            const float k = std::min((box.right - box.left) / std::max(1.0f, sz.width),
                                     (box.bottom - box.top) / std::max(1.0f, sz.height));
            const float w = sz.width * k, h = sz.height * k;
            const float cx = (box.left + box.right) * 0.5f, cy = (box.top + box.bottom) * 0.5f;
            g_rt->DrawBitmap(bmp, { cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f }, alphaK);
        } else {
            DrawLine(L"?", g_fmtPillCenter, r, Editor_PillButton_LabelColor(spec, state, th),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        return;
    }

    D2D1_COLOR_F tc = Editor_PillButton_LabelColor(spec, state, th);
    if (!selected) {
        if (e.type == ElemType::Variable)     tc = th.chromeTextCode;
        else if (e.type == ElemType::Space)   tc = th.chromeTextSecondary;
        else if (e.hasTextColor && !e.textColor.isGradient) tc = e.textColor.solid;   // its own color
        tc.a *= alphaK;
    }
    // The text box is the width ItemPillWidth measured, centered, not the pill minus its
    // padding: that difference can come out a hair short and trim the text to an ellipsis.
    const std::wstring text = ItemPillText(e);
    const float tw = ItemTextWidth(text, g_fmtInspectorVal);
    DrawLineAt(text, g_fmtInspectorVal, (r.left + r.right - tw) * 0.5f, r.top, tw, r.bottom - r.top, tc,
               DWRITE_TEXT_ALIGNMENT_CENTER);
}

// Content mode's item strip: pills sized to each item, wrapping, under the caption.
std::vector<ChipBox> LayoutItemPills(const Slide& slide, const D2D1_RECT_F& area) {
    constexpr float kCapH   = EditorSpacing::s16;
    constexpr float kCapGap = EditorSpacing::s8;
    constexpr float kGap    = EditorSpacing::s8;
    std::vector<ChipBox> out;
    float x = area.left, y = area.top + kCapH + kCapGap;
    for (int i = 0; i < (int)slide.elements.size(); ++i) {
        const float w = ItemPillWidth(slide.elements[(size_t)i]);
        if (x + w > area.right && x > area.left) { x = area.left; y += kChipH + kGap; }
        out.push_back({ i, { x, y, x + w, y + kChipH } });
        x += w + kGap;
    }
    return out;
}

float ItemPillsHeight(const Slide& slide, float width) {
    float h = EditorSpacing::s16 + EditorSpacing::s8 + kChipH;   // caption, gap, one row
    for (const auto& b : LayoutItemPills(slide, { 0.0f, 0.0f, width, 0.0f })) h = std::max(h, b.rect.bottom);
    return h;
}

void RenderItemPills(const Slide& slide, const D2D1_RECT_F& area, int selIdx, float fade) {
    const EditorTheme& th = *g_editorTheme;
    D2D1_COLOR_F cap = th.chromeTextSecondary;
    cap.a *= fade;
    DrawCaption(slide.elements.empty() ? L"ITEMS" : L"ITEMS · DRAG TO REORDER",
                { area.left, area.top, area.right, area.top + EditorSpacing::s16 }, cap);
    const std::vector<ChipBox> boxes = LayoutItemPills(slide, area);
    if (boxes.empty()) {
        D2D1_COLOR_F muted = th.chromeTextSecondary;
        muted.a *= fade;
        DrawLine(L"No items yet. Add one below.", g_fmtInspectorVal,
                 { area.left, area.top + EditorSpacing::s24, area.right, area.bottom }, muted);
    }
    for (const auto& b : boxes) {
        const float k = (s_dragActive && b.elemIdx == s_dragChip) ? 0.4f : fade;
        DrawItemPill(slide.elements[(size_t)b.elemIdx], b.rect, b.elemIdx == selIdx, k);
    }
    if (s_dragActive && s_dropSlot >= 0 && !boxes.empty()) {
        const ChipBox& ref = s_dropSlot < (int)boxes.size() ? boxes[(size_t)s_dropSlot] : boxes.back();
        const float ix = s_dropSlot < (int)boxes.size() ? ref.rect.left - EditorSpacing::s4
                                                        : ref.rect.right + EditorSpacing::s4;
        g_dynBrush->SetColor(th.chromeText);
        g_rt->FillRectangle({ ix - 1.0f, ref.rect.top, ix + 1.0f, ref.rect.bottom }, g_dynBrush);
    }
}

// ─── Timing ───────────────────────────────────────────────────────────────
// "Time on each slide" and "Time to change" are the layout's animation_overrides for the
// zone's role. A change is a layout edit: it makes the layout unsaved and goes on the
// layout's undo stack, with a marker in Content mode's own history (see UndoEntry).

enum class TimingField { None, Hold, Transition };

// Typing limits, in seconds. The renderer ignores values <= 0 (they mean "shared"), so a
// field can't hold 0: clearing it is how the shared time comes back.
constexpr float  kHoldMinS       = 0.5f;
constexpr float  kHoldMaxS       = 3600.0f;
constexpr float  kTransitionMinS = 0.05f;
constexpr float  kTransitionMaxS = 10.0f;
constexpr size_t kTimingMaxChars = 7;                    // "3600.00"
constexpr float  kTimingUnitW    = EditorSpacing::s16;   // the "s" at the field's right
constexpr float  kTimingSelAlpha = 0.35f;                // selected digits, as the item text field

TimingField  s_timingEdit = TimingField::None;   // the field being typed in
std::wstring s_timingBuf;
int          s_timingCaret = 0, s_timingAnchor = 0;

// Seconds as typed: up to two decimals, no trailing zeros ("20", "0.45", "12.5").
std::wstring TimingNum(float v) {
    wchar_t b[32];
    swprintf_s(b, L"%.2f", v);
    std::wstring s = b;
    while (!s.empty() && s.back() == L'0') s.pop_back();
    if (!s.empty() && s.back() == L'.') s.pop_back();
    return s;
}

// The role's own value for a field, or -1 when it uses the shared one.
float RoleTiming(const std::wstring& role, TimingField f) {
    const auto& ov = ActiveAnimationOverrides();
    const auto it = ov.find(role);
    if (it == ov.end()) return -1.0f;
    const float v = f == TimingField::Hold ? it->second.hold : it->second.transition;
    return v > 0.0f ? v : -1.0f;
}

float SharedTiming(TimingField f) {
    return f == TimingField::Hold ? g_cfg.animation.carousel.hold : g_cfg.animation.carousel.transition;
}

// A copy, not a reference: a layout run rebuilds g_zones, so a reference into the zone
// would dangle across SetRoleTiming's ApplyFullLayoutPipeline.
std::wstring EditedRole() {
    const Zone* z = FindZoneById(s_zoneId);
    return z ? z->role : std::wstring();
}

void TraceTimingSet(const std::wstring& role) {
    if (!Editor_InspectorTraceEnabled()) return;
    const float h = RoleTiming(role, TimingField::Hold), t = RoleTiming(role, TimingField::Transition);
    const std::wstring line = L"[content] timing-set role=" + role +
        L" hold=" + (h > 0.0f ? TimingNum(h) : std::wstring(L"-")) +
        L" transition=" + (t > 0.0f ? TimingNum(t) : std::wstring(L"-")) +
        L" layoutDirty=" + (Persist_IsProfileDirty(g_activeProfileIdx) ? L"1" : L"0") +
        L" undo=" + std::to_wstring(s_undo.size()) + L"\n";
    Editor_InspectorTrace(line.c_str());
}

// Set (v > 0) or clear (v <= 0) the role's field in the active layout, as one undo step.
// The role is taken by value: it is used after the layout run, which rebuilds g_zones.
void SetRoleTiming(const std::wstring role, TimingField f, float v) {
    const int idx = g_activeProfileIdx;
    if (role.empty() || f == TimingField::None || idx < 0 || idx >= (int)g_cfg.profiles.size()) return;
    const float cur = RoleTiming(role, f);
    if (v <= 0.0f ? cur <= 0.0f : std::fabs(cur - v) < 0.001f) return;   // nothing changes

    TimingBaseIfSaved();
    Editor_Undo_Begin(idx);
    DisplayProfile& p = g_cfg.profiles[(size_t)idx];
    // A layout without its own map uses the shared one: start from a copy, so the other
    // roles keep what they had.
    if (!p.animationOverrides)
        p.animationOverrides = std::make_unique<std::map<std::wstring, AnimationOverride>>(g_cfg.animation.zones);
    auto& m = *p.animationOverrides;
    AnimationOverride& ov = m[role];
    (f == TimingField::Hold ? ov.hold : ov.transition) = v > 0.0f ? v : -1.0f;
    // Nothing left for the role: drop its entry. An empty map stays ({} in the file).
    if (ov.scrollSpeed < 0.0f && ov.scrollDelay < 0.0f && ov.hold < 0.0f && ov.transition < 0.0f) m.erase(role);
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(idx, s_zoneId);

    UndoEntry u;
    u.layout = true;
    s_undo.push_back(std::move(u));
    if (s_undo.size() > kUndoDepth) s_undo.erase(s_undo.begin());
    s_redo.clear();
    InvalidateHost();
    TraceTimingSet(role);
}

void CancelTimingEdit() {
    s_timingEdit = TimingField::None;
    s_timingBuf.clear();
    s_timingCaret = s_timingAnchor = 0;
}

// Write what was typed. Empty clears the role's value; a number outside the limits is
// brought inside them; anything that isn't a number leaves the value as it was.
void CommitTimingEdit() {
    const TimingField f = s_timingEdit;
    if (f == TimingField::None) return;
    const std::wstring buf = s_timingBuf;
    CancelTimingEdit();
    float v = -1.0f;
    if (!buf.empty()) {
        wchar_t* end = nullptr;
        v = wcstof(buf.c_str(), &end);
        if (end == buf.c_str()) { InvalidateHost(); return; }
        v = f == TimingField::Hold ? std::clamp(v, kHoldMinS, kHoldMaxS)
                                   : std::clamp(v, kTransitionMinS, kTransitionMaxS);
    }
    SetRoleTiming(EditedRole(), f, v);
    InvalidateHost();
}

// Focus a field with its text selected, so typing replaces it.
void BeginTimingEdit(TimingField f) {
    if (s_timingEdit == f) return;
    CommitTimingEdit();
    const float v = RoleTiming(EditedRole(), f);
    s_timingEdit   = f;
    s_timingBuf    = v > 0.0f ? TimingNum(v) : std::wstring();
    s_timingAnchor = 0;
    s_timingCaret  = (int)s_timingBuf.size();
    s_sel.text = s_textDrag = false;   // keys come here, not to the item's text
    InvalidateHost();
}

void TimingReplace(const std::wstring& with) {
    const int lo = std::min(s_timingCaret, s_timingAnchor), hi = std::max(s_timingCaret, s_timingAnchor);
    std::wstring next = s_timingBuf;
    next.replace((size_t)lo, (size_t)(hi - lo), with);
    if (next.size() > kTimingMaxChars) return;
    s_timingBuf   = next;
    s_timingCaret = s_timingAnchor = lo + (int)with.size();
}

// Keys while a Timing field has the focus. Always handled.
void TimingKey(WPARAM key, bool ctrl, bool shift) {
    const int n  = (int)s_timingBuf.size();
    const int lo = std::min(s_timingCaret, s_timingAnchor), hi = std::max(s_timingCaret, s_timingAnchor);
    const auto move = [&](int to) {
        s_timingCaret = std::clamp(to, 0, n);
        if (!shift) s_timingAnchor = s_timingCaret;
    };
    switch (key) {
        case VK_RETURN: CommitTimingEdit(); break;
        case VK_ESCAPE: CancelTimingEdit(); break;
        case VK_TAB: {   // to the other field
            const TimingField other = s_timingEdit == TimingField::Hold ? TimingField::Transition : TimingField::Hold;
            CommitTimingEdit();
            BeginTimingEdit(other);
            break;
        }
        case VK_LEFT:  move(lo != hi && !shift ? lo : s_timingCaret - 1); break;
        case VK_RIGHT: move(lo != hi && !shift ? hi : s_timingCaret + 1); break;
        case VK_HOME:  move(0); break;
        case VK_END:   move(n); break;
        case VK_BACK:
            if (lo == hi && lo > 0) s_timingAnchor = lo - 1;
            TimingReplace(L"");
            break;
        case VK_DELETE:
            if (lo == hi && hi < n) s_timingAnchor = hi + 1;
            TimingReplace(L"");
            break;
        case 'A': if (ctrl) { s_timingAnchor = 0; s_timingCaret = n; } break;
        case 'Z': if (ctrl) CancelTimingEdit(); break;   // undo the typing, nothing else
    }
    InvalidateHost();
}

// Characters while a Timing field has the focus: digits and one decimal point.
void TimingChar(wchar_t ch) {
    if (ch == L',') ch = L'.';
    if (ch == L'.') {
        const int lo = std::min(s_timingCaret, s_timingAnchor), hi = std::max(s_timingCaret, s_timingAnchor);
        const std::wstring rest = s_timingBuf.substr(0, (size_t)lo) + s_timingBuf.substr((size_t)hi);
        if (rest.find(L'.') != std::wstring::npos) return;
    } else if (ch < L'0' || ch > L'9') {
        return;
    }
    TimingReplace(std::wstring(1, ch));
    InvalidateHost();
}

// The other zones of the active layout with the same role, as the editor names them.
std::vector<std::wstring> ZonesSharingRole(const Zone& zone) {
    std::vector<std::wstring> out;
    if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size()) return out;
    for (const auto& d : g_cfg.profiles[(size_t)g_activeProfileIdx].debugRects) {
        if (d.isContainer || d.zoneId.empty() || d.zoneId == zone.id) continue;
        const Zone* z = FindZoneById(d.zoneId);
        if (!z || z->role != zone.role) continue;
        const std::wstring name = ZoneTitle(d.zoneId);
        if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    }
    return out;
}

std::wstring JoinNames(const std::vector<std::wstring>& names) {
    std::wstring s;
    for (size_t i = 0; i < names.size(); ++i) s += (i ? L", " : L"") + names[i];
    return s;
}

// A Timing field: the role's value, or the shared value dimmed when it has none, and "s".
void DrawTimingField(const D2D1_RECT_F& r, TimingField f, const std::wstring& shown, bool set, float fade) {
    const EditorTheme& th = *g_editorTheme;
    const auto A = [fade](D2D1_COLOR_F c) { c.a *= fade; return c; };
    const bool focused = s_timingEdit == f;
    Editor_Field_DrawBackground(r, set || focused ? InspectorFieldVisualState::EnabledSet
                                                  : InspectorFieldVisualState::EnabledInherited, focused, fade);
    const D2D1_RECT_F inner = { r.left + EditorSpacing::s12, r.top, r.right - EditorSpacing::s12, r.bottom };
    DrawLine(L"s", g_fmtInspectorVal, inner, A(th.chromeTextSecondary), DWRITE_TEXT_ALIGNMENT_TRAILING);
    const D2D1_RECT_F num = { inner.left, inner.top, inner.right - kTimingUnitW, inner.bottom };
    if (!focused) {   // the role's value, or the shared one dimmed
        DrawLine(shown, g_fmtInspectorVal, num, A(set ? th.chromeText : th.chromeTextSecondary));
        return;
    }
    if (s_timingBuf.empty())   // what an empty field falls back to
        DrawLine(TimingNum(SharedTiming(f)), g_fmtInspectorVal, num, A(th.chromeTextSecondary));
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
    const std::wstring& t = s_timingBuf;
    if (!g_dw || FAILED(g_dw->CreateTextLayout(t.empty() ? L" " : t.c_str(), t.empty() ? 1u : (UINT32)t.size(),
                                               g_fmtInspectorVal, kTextLayoutMaxW, r.bottom - r.top, &lay)))
        return;
    lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const auto xAt = [&lay, &t](int i) {
        float x = 0.0f, y = 0.0f;
        DWRITE_HIT_TEST_METRICS m{};
        lay->HitTestTextPosition((UINT32)std::clamp(i, 0, (int)t.size()), FALSE, &x, &y, &m);
        return t.empty() ? 0.0f : x;
    };
    DWRITE_HIT_TEST_METRICS cm{};
    { float x = 0.0f, y = 0.0f; lay->HitTestTextPosition(0, FALSE, &x, &y, &cm); }
    const float top = r.top + cm.top, bottom = top + cm.height;
    g_rt->PushAxisAlignedClip(num, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (s_timingCaret != s_timingAnchor) {
        D2D1_COLOR_F hl = th.selection;
        hl.a *= kTimingSelAlpha * fade;
        g_dynBrush->SetColor(hl);
        g_rt->FillRectangle({ num.left + xAt(std::min(s_timingCaret, s_timingAnchor)), top,
                              num.left + xAt(std::max(s_timingCaret, s_timingAnchor)), bottom }, g_dynBrush);
    }
    g_dynBrush->SetColor(A(th.chromeText));
    if (!t.empty()) g_rt->DrawTextLayout({ num.left, r.top }, lay.Get(), g_dynBrush);
    const float cx = num.left + xAt(s_timingCaret);
    g_rt->FillRectangle({ cx, top, cx + EditorStroke::thin, bottom }, g_dynBrush);
    g_rt->PopAxisAlignedClip();
}

// ─── Content mode layout ──────────────────────────────────────────────────

// The zone's scroll speed as the strip uses it: the layout's override for its role, else
// the zone's own speed, else the default.
float EffectiveSpeed(const Zone& z) {
    float speed = z.scrollSpeed > 0.0f ? z.scrollSpeed : g_cfg.animation.scroll.speed;
    const auto& ov = ActiveAnimationOverrides();
    if (auto it = ov.find(z.role); it != ov.end() && it->second.scrollSpeed > 0.0f) speed = it->second.scrollSpeed;
    return speed;
}

// The leaf zones of the layout, in strip order: those with content, and the one edited.
std::vector<HostedZoneRow> ZonesWithContent() {
    std::vector<HostedZoneRow> out;
    if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size()) return out;
    for (const auto& d : g_cfg.profiles[(size_t)g_activeProfileIdx].debugRects) {
        if (d.isContainer || d.zoneId.empty()) continue;
        const Zone* z = FindZoneById(d.zoneId);
        if (!z) continue;
        const int idx = d.zoneId == s_zoneId ? s_zoneIdx : ContentZoneIndexFor(*z);
        if (idx < 0 || idx >= (int)g_contentZones.size()) continue;
        const int n = SlideCount(g_contentZones[(size_t)idx]);
        if (n == 0 && d.zoneId != s_zoneId) continue;
        bool dup = false;
        for (const auto& r : out) dup = dup || r.id == d.zoneId;
        if (!dup) out.push_back({ d.zoneId, ZoneTitle(d.zoneId), n, {} });
    }
    return out;
}

#define HP_GROW     CLAY_SIZING_GROW()
#define HP_FIT      CLAY_SIZING_FIT()
#define HP_FIX(v)   CLAY_SIZING_FIXED(v)
#define HP_BOX(cid, w, h) \
    CLAY({ .id = cid, .layout = { .sizing = { .width = w, .height = h } } })
#define HP_ROW(cid, h, gap) \
    CLAY({ .id = cid, .layout = { .sizing = { .width = HP_GROW, .height = h }, .childGap = (uint16_t)(gap), \
           .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .layoutDirection = CLAY_LEFT_TO_RIGHT } })
#define HP_COL(cid, pad, gap) \
    CLAY({ .id = cid, .layout = { .sizing = { .width = HP_GROW, .height = HP_FIT }, \
           .padding = CLAY_PADDING_ALL((uint16_t)(pad)), .childGap = (uint16_t)(gap), \
           .layoutDirection = CLAY_TOP_TO_BOTTOM } })
#define HP_BUTTON(cid, text) \
    CLAY({ .id = cid, .layout = { .sizing = { .width = HP_FIT, .height = HP_FIX(HCT::ctlH) }, \
           .padding = { .left = (uint16_t)EditorSpacing::s16, .right = (uint16_t)EditorSpacing::s16 }, \
           .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) { \
        CLAY_TEXT(CLAY_STRING(text), CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE })); }

D2D1_RECT_F Shift(D2D1_RECT_F r, float dy) { r.top -= dy; r.bottom -= dy; return r; }

void BuildLeft(HostedLayout& L, const Zone& zone) {
    L.zones = ZonesWithContent();
    L.slides.clear();
    for (int g = 0; g < (int)zone.groups.size(); ++g)
        for (int s = 0; s < (int)zone.groups[(size_t)g].slides.size(); ++s)
            L.slides.push_back({ g, s });

    Editor_Clay_Begin(L.left);
    HP_COL(CLAY_ID("hlRoot"), HCT::sideGutter, HCT::sectionGap) {
        HP_COL(CLAY_ID("hlZones"), 0, HCT::tight) {
            HP_BOX(CLAY_ID("hlZonesCap"), HP_GROW, HP_FIX(HCT::captionH)) {}
            for (int i = 0; i < (int)L.zones.size(); ++i)
                HP_BOX(CLAY_IDI("hlZone", i), HP_GROW, HP_FIX(HCT::rowH)) {}
        }
        HP_COL(CLAY_ID("hlSlides"), 0, HCT::tight) {
            HP_BOX(CLAY_ID("hlSlidesCap"), HP_GROW, HP_FIX(HCT::captionH)) {}
            for (int k = 0; k < (int)L.slides.size(); ++k) {
                HP_COL(CLAY_IDI("hlCard", k), HCT::slideCardPad, HCT::tight) {
                    HP_BOX(CLAY_IDI("hlPrev", k),  HP_GROW, HP_FIX(HCT::slidePreviewH)) {}
                    HP_BOX(CLAY_IDI("hlLabel", k), HP_GROW, HP_FIX(HCT::captionH)) {}
                }
            }
            HP_BOX(CLAY_ID("hlAddSlide"), HP_GROW, HP_FIX(HCT::ctlH)) {}
        }
    }
    Editor_Clay_End();

    const D2D1_RECT_F root = Editor_Clay_RectById("hlRoot");
    L.leftH = root.bottom - root.top;
    s_leftScrollY = std::clamp(s_leftScrollY, 0.0f, std::max(0.0f, L.leftH - (L.left.bottom - L.left.top)));
    const float dy = s_leftScrollY;
    L.zonesCap  = Shift(Editor_Clay_RectById("hlZonesCap"), dy);
    L.slidesCap = Shift(Editor_Clay_RectById("hlSlidesCap"), dy);
    L.addSlide  = Shift(Editor_Clay_RectById("hlAddSlide"), dy);
    for (int i = 0; i < (int)L.zones.size(); ++i)
        L.zones[(size_t)i].rect = Shift(Editor_Clay_RectByIdIndex("hlZone", (uint32_t)i), dy);
    for (int k = 0; k < (int)L.slides.size(); ++k) {
        L.slides[(size_t)k].card    = Shift(Editor_Clay_RectByIdIndex("hlCard", (uint32_t)k), dy);
        L.slides[(size_t)k].preview = Shift(Editor_Clay_RectByIdIndex("hlPrev", (uint32_t)k), dy);
        L.slides[(size_t)k].label   = Shift(Editor_Clay_RectByIdIndex("hlLabel", (uint32_t)k), dy);
    }
}

// Where Render() in main.cpp draws the zone: its compiled rect. The renderer clips the
// zone's slides to this rect.
D2D1_RECT_F ZoneDrawnRect(const Zone& z) {
    return ZoneActualRect(z);
}

// A still slide never scrolls, so whatever is wider than its zone is cut off on the strip.
// The slide's width is the one RenderZone lays a still slide out at: the measured element
// slots (slotWidth less the loop gap) plus the zone's gap between items. A scrolling slide
// that is wider simply scrolls, so it is never flagged.
void MeasureSlideWidth(HostedLayout& L, const Zone& zone, const Slide& slide) {
    const int n = (int)slide.elements.size();
    const float items = std::max(0.0f, slide.slotWidth - g_cfg.animation.loopGap);
    L.slideW = n > 0 ? items + std::max(0.0f, zone.itemGap) * (float)(n - 1) : 0.0f;
    const D2D1_RECT_F drawn = ZoneDrawnRect(zone);
    L.zoneW = drawn.right - drawn.left;
    L.slideWide = slide.mode == ItemMode::Static && n > 0 && L.slideW > L.zoneW;
}

void BuildMiddle(HostedLayout& L, const Slide& slide) {
    const float innerW = (L.middle.right - L.middle.left) - 2.0f * (HCT::midGutter + HCT::cardPad);
    const float chipsH = ItemPillsHeight(slide, innerW);
    const float stripH = std::min(g_windowHeight, HCT::stripMaxH);
    const float noteH  = HCT::captionH;

    PanelLayout& F = L.form;
    F = PanelLayout{};
    if (s_sel.elem >= 0 && s_sel.elem < (int)slide.elements.size()) {
        const ElemType t = slide.elements[(size_t)s_sel.elem].type;
        const bool styled = t == ElemType::Text || t == ElemType::Inline;
        F.hasForm   = true;
        F.hasText   = styled || t == ElemType::Badge;
        F.hasFont   = styled;
        F.hasColor  = styled || t == ElemType::Badge;
        F.hasEffect = styled;
        F.hasToken  = t == ElemType::Variable;
        F.hasWidth  = t == ElemType::Asset || t == ElemType::Space;
        L.badgeType = t == ElemType::Badge;
    }
    const bool hasChoice = F.hasEffect || F.hasToken || F.hasWidth || L.badgeType;
    L.markupW = SerializeSlide(slide);
    const float codeW = innerW - 2.0f * HCT::codePad;
    const float codeH = Editor_SourceCode_Measure(L.markupW, codeW, CodeLanguage::Markup) + 2.0f * HCT::codePad;
    const float kNoteH = WrappedHeight(kMarkupNote, g_fmtInspectorVal, innerW);
    const float choiceW  = ECT::sizeTrackW + ECT::colGap + ECT::weightTrackW;

    Editor_Clay_Begin(L.middle);
    HP_COL(CLAY_ID("hmRoot"), HCT::midGutter, HCT::sectionGap) {
        HP_COL(CLAY_ID("hmPreview"), HCT::cardPad, HCT::tight) {
            HP_ROW(CLAY_ID("hmPrevHead"), HP_FIX(HCT::ctlH), HCT::tight) {
                HP_BOX(CLAY_ID("hmPrevTitle"), HP_GROW, HP_GROW) {}
                HP_BOX(CLAY_ID("hmPause"),   HP_FIX(HCT::buttonW), HP_GROW) {}
                HP_BOX(CLAY_ID("hmRestart"), HP_FIX(HCT::buttonW), HP_GROW) {}
            }
            HP_BOX(CLAY_ID("hmStrip"), HP_GROW, HP_FIX(stripH)) {}
            HP_BOX(CLAY_ID("hmStripNote"), HP_GROW, HP_FIX(noteH)) {}
            if (L.slideWide) {
                HP_ROW(CLAY_ID("hmStripWarn"), HP_FIX(noteH), HCT::inlineGap) {
                    HP_BOX(CLAY_ID("hmWarnMark"), HP_FIX(HCT::warnMarkW), HP_GROW) {}
                    HP_BOX(CLAY_ID("hmWarnText"), HP_GROW, HP_GROW) {}
                }
            }
        }
        HP_COL(CLAY_ID("hmItems"), HCT::cardPad, HCT::rowGap) {
            HP_BOX(CLAY_ID("hmChips"), HP_GROW, HP_FIX(chipsH)) {}
            HP_ROW(CLAY_ID("hmAddRow"), HP_FIX(HCT::ctlH), HCT::tight) {
                for (int i = 0; i < kAddCount; ++i) {
                    CLAY({ .id = CLAY_IDI("hmAdd", i),
                           .layout = { .sizing = { .width = HP_FIT, .height = HP_FIX(HCT::ctlH) },
                                       .padding = { .left = (uint16_t)EditorSpacing::s16,
                                                    .right = (uint16_t)EditorSpacing::s16 },
                                       .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                        CLAY_TEXT(Editor_Clay_Str(kAddButtons[i].u8),
                                  CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                    }
                }
            }
        }
        if (F.hasForm) {
            HP_COL(CLAY_ID("hmForm"), HCT::cardPad, HCT::rowGap) {
                HP_ROW(CLAY_ID("hmFormHead"), HP_FIX(HCT::ctlH), HCT::tight) {
                    HP_BOX(CLAY_ID("hmFormTitle"), HP_GROW, HP_GROW) {}
                    HP_BOX(CLAY_ID("hmDup"), HP_FIX(HCT::buttonW), HP_GROW) {}
                    HP_BOX(CLAY_ID("hmDel"), HP_FIX(HCT::buttonW), HP_GROW) {}
                }
                if (F.hasText) {
                    HP_ROW(CLAY_ID("hmTextRow"), HP_FIX(HCT::ctlH), ECT::labelGap) {
                        HP_BOX(CLAY_ID("hmTextLabel"), HP_FIX(ECT::labelTrackW), HP_GROW) {}
                        HP_BOX(CLAY_ID("hmTextField"), HP_GROW, HP_GROW) {}
                    }
                }
                if (F.hasFont) {
                    HP_ROW(CLAY_ID("hmFontCapsRow"), HP_FIX(HCT::captionH), ECT::labelGap) {
                        HP_BOX(CLAY_ID("hmFontCapsPad"), HP_FIX(ECT::labelTrackW), HP_GROW) {}
                        HP_ROW(CLAY_ID("hmFontCaps"), HP_GROW, ECT::colGap) {
                            HP_BOX(CLAY_ID("hmFontCap0"), HP_GROW, HP_GROW) {}
                            HP_BOX(CLAY_ID("hmFontCap1"), HP_FIX(HCT::fontTrackW), HP_GROW) {}
                            HP_BOX(CLAY_ID("hmFontCap2"), HP_FIX(HCT::fontTrackW), HP_GROW) {}
                        }
                    }
                    HP_ROW(CLAY_ID("hmFontRow"), HP_FIX(HCT::ctlH), ECT::labelGap) {
                        HP_BOX(CLAY_ID("hmFontLabel"), HP_FIX(ECT::labelTrackW), HP_GROW) {}
                        HP_ROW(CLAY_ID("hmFontCtl"), HP_GROW, ECT::colGap) {
                            HP_BOX(CLAY_ID("hmFontFamily"), HP_GROW, HP_GROW) {}
                            HP_BOX(CLAY_ID("hmFontSize"),   HP_FIX(HCT::fontTrackW), HP_GROW) {}
                            HP_BOX(CLAY_ID("hmFontWeight"), HP_FIX(HCT::fontTrackW), HP_GROW) {}
                        }
                    }
                }
                if (F.hasColor) {
                    HP_ROW(CLAY_ID("hmColorRow"), HP_FIX(HCT::ctlH), ECT::labelGap) {
                        HP_BOX(CLAY_ID("hmColorLabel"),  HP_FIX(ECT::labelTrackW), HP_GROW) {}
                        HP_ROW(CLAY_ID("hmColorCtl"), HP_GROW, HCT::tight) {
                            HP_BOX(CLAY_ID("hmColorSwatch"), HP_FIX(HCT::ctlH), HP_GROW) {}
                            HP_BOX(CLAY_ID("hmColorNote"),   HP_GROW,           HP_GROW) {}
                        }
                    }
                }
                if (hasChoice) {
                    HP_ROW(CLAY_ID("hmChoiceRow"), HP_FIX(HCT::ctlH), ECT::labelGap) {
                        HP_BOX(CLAY_ID("hmChoiceLabel"), HP_FIX(ECT::labelTrackW), HP_GROW) {}
                        CLAY({ .id = CLAY_ID("hmChoice"),
                               .layout = { .sizing = { .width = HP_FIX(choiceW), .height = HP_GROW },
                                           .padding = CLAY_PADDING_ALL((uint16_t)HCT::inlineGap),
                                           .childGap = (uint16_t)HCT::inlineGap } }) {
                            HP_BOX(CLAY_ID("hmSeg0"), HP_GROW, HP_GROW) {}
                            HP_BOX(CLAY_ID("hmSeg1"), HP_GROW, HP_GROW) {}
                        }
                    }
                }
            }
        }
        HP_COL(CLAY_ID("hmMarkup"), HCT::cardPad, HCT::tight) {
            HP_ROW(CLAY_ID("hmMarkupHead"), HP_FIX(HCT::ctlH), HCT::tight) {
                HP_BOX(CLAY_ID("hmMarkupCap"), HP_GROW, HP_GROW) {}
                HP_BUTTON(CLAY_ID("hmCopy"), "Copy")
            }
            HP_BOX(CLAY_ID("hmCode"), HP_GROW, HP_FIX(codeH)) {}
            HP_BOX(CLAY_ID("hmMarkupNote"), HP_GROW, HP_FIX(kNoteH)) {}
        }
    }
    Editor_Clay_End();

    const D2D1_RECT_F root = Editor_Clay_RectById("hmRoot");
    L.midH = root.bottom - root.top;
    s_scrollY = std::clamp(s_scrollY, 0.0f, std::max(0.0f, L.midH - (L.middle.bottom - L.middle.top)));
    if (s_revealForm) {   // a new selection scrolls its editor into view
        s_revealForm = false;
        if (F.hasForm) {
            const D2D1_RECT_F fc = Editor_Clay_RectById("hmForm");
            const float over = fc.bottom + HCT::midGutter - s_scrollY - L.middle.bottom;
            if (over > 0.0f) s_scrollY += over;
        }
    }
    const float dy = s_scrollY;
    const auto R = [dy](const char* id) { return Shift(Editor_Clay_RectById(id), dy); };
    L.previewCard  = R("hmPreview");
    L.previewTitle = R("hmPrevTitle");
    L.pause        = R("hmPause");
    L.restart      = R("hmRestart");
    L.strip        = R("hmStrip");
    L.stripNote    = R("hmStripNote");
    if (L.slideWide) {
        L.stripWarn     = R("hmStripWarn");
        L.stripWarnMark = R("hmWarnMark");
        L.stripWarnText = R("hmWarnText");
    }
    L.itemsCard    = R("hmItems");
    F.chipArea     = R("hmChips");
    for (int i = 0; i < kAddCount; ++i) L.addBtn[i] = Shift(Editor_Clay_RectByIdIndex("hmAdd", (uint32_t)i), dy);
    if (F.hasForm) {
        L.formCard   = R("hmForm");
        F.formHeader = R("hmFormTitle");
        L.dupItem    = R("hmDup");
        F.delItem    = R("hmDel");
    }
    if (F.hasText)  { F.textLabel = R("hmTextLabel"); F.textField = R("hmTextField"); }
    if (F.hasFont)  { F.fontLabel = R("hmFontLabel"); F.fontFamily = R("hmFontFamily");
                      F.fontSize  = R("hmFontSize");  F.fontWeight = R("hmFontWeight");
                      L.fontCaps[0] = R("hmFontCap0"); L.fontCaps[1] = R("hmFontCap1"); L.fontCaps[2] = R("hmFontCap2"); }
    if (F.hasColor) { F.colorLabel = R("hmColorLabel"); F.colorSwatch = R("hmColorSwatch");
                      L.colorNote = R("hmColorNote"); }
    L.markupCard = R("hmMarkup"); L.markupCap = R("hmMarkupCap"); L.copy = R("hmCopy");
    L.code       = R("hmCode");   L.markupNote = R("hmMarkupNote");
    if (hasChoice)  { F.choiceLabel = R("hmChoiceLabel"); F.choice = R("hmChoice");
                      L.effectWell = F.choice; L.effectSeg[0] = R("hmSeg0"); L.effectSeg[1] = R("hmSeg1"); }
}

void BuildRight(HostedLayout& L, const Zone& zone, const Slide& slide) {
    const float cardInner = (L.right.right - L.right.left) - 2.0f * (HCT::sideGutter + HCT::cardPad);
    L.speedW = Num(EffectiveSpeed(zone)) + L" px/s";   // the Design Motion card's words
    L.gapW   = Num(zone.itemGap) + L" px";
    // Timing: the role's own value, else the shared one (drawn dimmed, as a placeholder).
    const float hold = RoleTiming(zone.role, TimingField::Hold);
    const float trans = RoleTiming(zone.role, TimingField::Transition);
    L.holdSet  = hold > 0.0f;
    L.transSet = trans > 0.0f;
    L.holdW  = TimingNum(L.holdSet ? hold : SharedTiming(TimingField::Hold));
    L.transW = TimingNum(L.transSet ? trans : SharedTiming(TimingField::Transition));
    L.caseW  = g_cfg.animation.uppercaseText ? L"All capitals" : L"As typed";
    L.motionNoteW = kMotionNote;
    // The values belong to the role, so every zone with it changes together.
    L.alsoW = JoinNames(ZonesSharingRole(zone));
    L.timingNoteW = (L.alsoW.empty() ? std::wstring(L"Only this zone.") : L"Also applies to: " + L.alsoW + L".") +
                    L" Leave a field empty to use the shared time.";
    L.caseNoteW = std::wstring(kCaseNote) + L" " + WhereNote();
    L.still = slide.mode == ItemMode::Static;
    const float mNoteH = WrappedHeight(L.motionNoteW, g_fmtInspectorVal, cardInner);
    const float tNoteH = WrappedHeight(L.timingNoteW, g_fmtInspectorVal, cardInner);
    const float cNoteH = WrappedHeight(L.caseNoteW,   g_fmtInspectorVal, cardInner);

    Editor_Clay_Begin(L.right);
    HP_COL(CLAY_ID("hrRoot"), HCT::sideGutter, HCT::sectionGap) {
        HP_ROW(CLAY_ID("hrHead"), HP_FIX(HCT::ctlH), HCT::tight) {
            HP_BOX(CLAY_ID("hrTitle"), HP_GROW, HP_GROW) {}
            HP_BUTTON(CLAY_ID("hrDelSlide"), "Delete slide")
        }
        HP_COL(CLAY_ID("hrMotion"), HCT::cardPad, HCT::tight) {
            HP_BOX(CLAY_ID("hrMotionCap"), HP_GROW, HP_FIX(HCT::captionH)) {}
            HP_BOX(CLAY_ID("hrModeCap"),   HP_GROW, HP_FIX(HCT::captionH)) {}
            CLAY({ .id = CLAY_ID("hrModeWell"),
                   .layout = { .sizing = { .width = HP_GROW, .height = HP_FIX(HCT::ctlH) },
                               .padding = CLAY_PADDING_ALL((uint16_t)HCT::inlineGap),
                               .childGap = (uint16_t)HCT::inlineGap } }) {
                HP_BOX(CLAY_ID("hrMode0"), HP_GROW, HP_GROW) {}
                HP_BOX(CLAY_ID("hrMode1"), HP_GROW, HP_GROW) {}
            }
            if (!L.still) {   // a still slide doesn't move: no speed or spacing
                HP_ROW(CLAY_ID("hrSpeedRow"), HP_FIX(HCT::ctlH), HCT::tight) {
                    HP_BOX(CLAY_ID("hrSpeedLabel"), HP_FIX(HCT::labelTrackW), HP_GROW) {}
                    HP_BOX(CLAY_ID("hrSpeedVal"),   HP_GROW, HP_GROW) {}
                }
                HP_ROW(CLAY_ID("hrGapRow"), HP_FIX(HCT::ctlH), HCT::tight) {
                    HP_BOX(CLAY_ID("hrGapLabel"), HP_FIX(HCT::labelTrackW), HP_GROW) {}
                    HP_BOX(CLAY_ID("hrGapVal"),   HP_GROW, HP_GROW) {}
                }
                HP_BOX(CLAY_ID("hrMotionNote"), HP_GROW, HP_FIX(mNoteH)) {}
            }
            HP_BOX(CLAY_ID("hrOpenMotion"), HP_GROW, HP_FIX(HCT::ctlH)) {}
        }
        HP_COL(CLAY_ID("hrTiming"), HCT::cardPad, HCT::tight) {
            HP_BOX(CLAY_ID("hrTimingCap"), HP_GROW, HP_FIX(HCT::captionH)) {}
            HP_ROW(CLAY_ID("hrHoldRow"), HP_FIX(HCT::ctlH), HCT::tight) {
                HP_BOX(CLAY_ID("hrHoldLabel"), HP_FIX(HCT::labelTrackW), HP_GROW) {}
                HP_BOX(CLAY_ID("hrHoldVal"),   HP_GROW, HP_GROW) {}
            }
            HP_ROW(CLAY_ID("hrTransRow"), HP_FIX(HCT::ctlH), HCT::tight) {
                HP_BOX(CLAY_ID("hrTransLabel"), HP_FIX(HCT::labelTrackW), HP_GROW) {}
                HP_BOX(CLAY_ID("hrTransVal"),   HP_GROW, HP_GROW) {}
            }
            HP_BOX(CLAY_ID("hrTimingNote"), HP_GROW, HP_FIX(tNoteH)) {}
        }
        HP_COL(CLAY_ID("hrText"), HCT::cardPad, HCT::tight) {
            HP_BOX(CLAY_ID("hrTextCap"), HP_GROW, HP_FIX(HCT::captionH)) {}
            HP_ROW(CLAY_ID("hrCaseRow"), HP_FIX(HCT::ctlH), HCT::tight) {
                HP_BOX(CLAY_ID("hrCaseLabel"), HP_FIX(HCT::labelTrackW), HP_GROW) {}
                HP_BOX(CLAY_ID("hrCaseVal"),   HP_GROW, HP_GROW) {}
            }
            HP_BOX(CLAY_ID("hrCaseNote"), HP_GROW, HP_FIX(cNoteH)) {}
        }
    }
    Editor_Clay_End();

    const D2D1_RECT_F root = Editor_Clay_RectById("hrRoot");
    L.rightH = root.bottom - root.top;
    s_rightScrollY = std::clamp(s_rightScrollY, 0.0f, std::max(0.0f, L.rightH - (L.right.bottom - L.right.top)));
    const float dy = s_rightScrollY;
    const auto R = [dy](const char* id) { return Shift(Editor_Clay_RectById(id), dy); };
    L.slideTitle = R("hrTitle");      L.delSlide   = R("hrDelSlide");
    L.motionCard = R("hrMotion");     L.motionCap  = R("hrMotionCap");
    L.modeCap    = R("hrModeCap");    L.modeWell   = R("hrModeWell");
    L.modeSeg[0] = R("hrMode0");      L.modeSeg[1] = R("hrMode1");
    if (!L.still) {
        L.speedLabel = R("hrSpeedLabel"); L.speedVal = R("hrSpeedVal");
        L.gapLabel   = R("hrGapLabel");   L.gapVal   = R("hrGapVal");
        L.motionNote = R("hrMotionNote");
    }
    L.openMotion = R("hrOpenMotion");
    L.timingCard = R("hrTiming");     L.timingCap  = R("hrTimingCap");
    L.holdLabel  = R("hrHoldLabel");  L.holdVal    = R("hrHoldVal");
    L.transLabel = R("hrTransLabel"); L.transVal   = R("hrTransVal");
    L.timingNote = R("hrTimingNote");
    L.textCard   = R("hrText");       L.textCap    = R("hrTextCap");
    L.caseLabel  = R("hrCaseLabel");  L.caseVal    = R("hrCaseVal");
    L.caseNote   = R("hrCaseNote");
}

#undef HP_GROW
#undef HP_FIT
#undef HP_FIX
#undef HP_BOX
#undef HP_ROW
#undef HP_COL
#undef HP_BUTTON

HostedLayout BuildHosted(const Zone& zone) {
    HostedLayout L;
    L.left = s_hostLeft; L.middle = s_hostMiddle; L.right = s_hostRight;
    const Slide& slide = PanelSlide(zone);
    BuildLeft(L, zone);
    MeasureSlideWidth(L, zone, slide);
    BuildMiddle(L, slide);
    BuildRight(L, zone, slide);
    return L;
}

// ─── Content mode hit codes ───────────────────────────────────────────────

enum HostHit {
    HhNone = 0, HhPause, HhRestart, HhAddSlide, HhDelSlide, HhOpenMotion, HhCopy, HhDup, HhDelItem,
    HhHold, HhTransition,           // the Timing fields
    HhAdd0 = 20,                    // + kAddButtons index
    HhMode0 = 40, HhMode1,          // Scrolling, Still
    HhEffect0 = 50, HhEffect1,      // None, Pulse
    HhZone0 = 100,                  // + zone row index
    HhSlide0 = 1000,                // + slide card index
};

int HostHitAt(const HostedLayout& L, D2D1_POINT_2F p) {
    if (PointInRect(p, L.left)) {
        for (int i = 0; i < (int)L.zones.size(); ++i) if (PointInRect(p, L.zones[(size_t)i].rect)) return HhZone0 + i;
        for (int k = 0; k < (int)L.slides.size(); ++k) if (PointInRect(p, L.slides[(size_t)k].card)) return HhSlide0 + k;
        if (PointInRect(p, L.addSlide)) return HhAddSlide;
        return HhNone;
    }
    if (PointInRect(p, L.right)) {
        if (PointInRect(p, L.delSlide))   return HhDelSlide;
        if (PointInRect(p, L.modeSeg[0])) return HhMode0;
        if (PointInRect(p, L.modeSeg[1])) return HhMode1;
        if (PointInRect(p, L.openMotion)) return HhOpenMotion;
        if (PointInRect(p, L.holdVal))    return HhHold;
        if (PointInRect(p, L.transVal))   return HhTransition;
        return HhNone;
    }
    if (!PointInRect(p, L.middle)) return HhNone;
    if (PointInRect(p, L.pause))   return HhPause;
    if (PointInRect(p, L.restart)) return HhRestart;
    if (PointInRect(p, L.copy))    return HhCopy;
    for (int i = 0; i < kAddCount; ++i) if (PointInRect(p, L.addBtn[i])) return HhAdd0 + i;
    if (L.form.hasForm) {
        if (PointInRect(p, L.dupItem))      return HhDup;
        if (PointInRect(p, L.form.delItem)) return HhDelItem;
        if (L.form.hasEffect) {
            if (PointInRect(p, L.effectSeg[0])) return HhEffect0;
            if (PointInRect(p, L.effectSeg[1])) return HhEffect1;
        }
    }
    return HhNone;
}

// ─── Content mode render ──────────────────────────────────────────────────

// Glass first, before the strip is drawn into its card; everything else after it.
void RenderHostedBackdrop(const HostedLayout& L, float fade) {
    const EditorTheme& th = *g_editorTheme;
    Editor_DrawGlass(L.left, EditorRadius::panel, th.surfaceChrome, fade);
    Editor_DrawGlass(L.right, EditorRadius::panel, th.surfaceChrome, fade);
    Editor_DrawFloatingGlass(L.middle, EditorRadius::panel, th.surfaceChrome, th.chromeWindowBg, fade);

    g_rt->PushAxisAlignedClip(L.middle, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    Editor_DrawGlass(L.previewCard, EditorRadius::card, th.surfaceCard, fade);
    Editor_DrawGlass(L.itemsCard, EditorRadius::card, th.surfaceCard, fade);
    if (L.form.hasForm) Editor_DrawGlass(L.formCard, EditorRadius::card, th.surfaceCard, fade);
    Editor_DrawGlass(L.markupCard, EditorRadius::card, th.surfaceCard, fade);
    Editor_DrawWell(L.code, EditorRadius::md, th.surfaceWell, fade);
    // Behind the strip, where the canvas is narrower or shorter than the band.
    g_dynBrush->SetColor({ kStripBg.r, kStripBg.g, kStripBg.b, kStripBg.a * fade });
    g_rt->FillRectangle(L.strip, g_dynBrush);
    g_rt->PopAxisAlignedClip();

    g_rt->PushAxisAlignedClip(L.left, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (const auto& c : L.slides) {
        const bool chosen = c.group == s_groupIdx && c.slide == s_slideIdx;
        Editor_DrawGlass(c.card, EditorRadius::card, chosen ? th.surfaceRowSelected : th.surfaceCard, fade);
    }
    g_rt->PopAxisAlignedClip();

    g_rt->PushAxisAlignedClip(L.right, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (const D2D1_RECT_F* c : { &L.motionCard, &L.timingCard, &L.textCard })
        Editor_DrawGlass(*c, EditorRadius::card, th.surfaceCard, fade);
    g_rt->PopAxisAlignedClip();
}

// A slide card's preview: the slide drawn by the renderer, scaled down so the whole slide
// fits the card's width (never past actual size, never so small the zone is shorter than
// kPreviewMinZoneH). A slide still too long at that size fades out at the right edge.
void DrawSlidePreview(const Zone& zone, const Slide& s, const D2D1_RECT_F& r, float fade) {
    const float itemH = zone.metrics.itemHeight > 0.0f ? zone.metrics.itemHeight : zone.height;
    if (itemH <= 0.0f) return;
    const D2D1_RECT_F inner = { r.left + EditorSpacing::s8, r.top, r.right - EditorSpacing::s8, r.bottom };
    const float innerW = inner.right - inner.left, innerH = inner.bottom - inner.top;
    if (innerW <= 0.0f || innerH <= 0.0f) return;
    const float slideW = std::max(0.0f, s.slotWidth - g_cfg.animation.loopGap);
    const float kH     = std::min(1.0f, innerH / itemH);
    const float kFloor = std::min(kH, kPreviewMinZoneH / itemH);
    const float k      = slideW > 1.0f ? std::min(kH, std::max(innerW / slideW, kFloor)) : kH;
    // In the scaled space the rect is exactly the slide's width, so it starts at the left
    // (RenderSlideInto centers in its rect), and the card's height, so it is centered.
    const float w = slideW > 1.0f ? slideW : innerW / k;
    D2D1_MATRIX_3X2_F old;
    g_rt->GetTransform(&old);
    g_rt->PushAxisAlignedClip(inner, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(k, k) * D2D1::Matrix3x2F::Translation(inner.left, inner.top) * old);
    RenderSlideInto(zone, s, { 0.0f, 0.0f, w, innerH / k });
    g_rt->SetTransform(old);
    g_rt->PopAxisAlignedClip();

    if (w * k <= innerW + 0.5f) return;
    // Fade into the card's strip color over the last kPreviewFadeW of the preview.
    static Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> s_fade;
    if (!s_fade) {
        const D2D1_GRADIENT_STOP stops[2] = { { 0.0f, { kStripBg.r, kStripBg.g, kStripBg.b, 0.0f } },
                                              { 1.0f, kStripBg } };
        Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> coll;
        if (FAILED(g_rt->CreateGradientStopCollection(stops, 2, &coll)) ||
            FAILED(g_rt->CreateLinearGradientBrush({}, coll.Get(), &s_fade))) return;
    }
    const D2D1_RECT_F band = { r.right - kPreviewFadeW, r.top, r.right, r.bottom };
    s_fade->SetStartPoint({ band.left, band.top });
    s_fade->SetEndPoint({ band.right, band.top });
    s_fade->SetOpacity(fade);
    g_rt->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    g_rt->FillRectangle(band, s_fade.Get());
    g_rt->PopAxisAlignedClip();
}

// A slide card's words: the slide's text in order, values as {name}; badges, icons and
// spaces are skipped.
std::wstring SlideSummary(const Slide& s) {
    std::wstring out;
    const auto put = [&out](const std::wstring& t) {
        for (wchar_t c : t) {
            const bool space = c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
            if (space && (out.empty() || out.back() == L' ')) continue;
            out += space ? L' ' : c;
        }
    };
    const auto word = [&](const std::wstring& t) {
        if (!out.empty() && out.back() != L' ' && !t.empty() && t.front() != L' ') out += L' ';
        put(t);
    };
    for (const auto& e : s.elements) {
        if (e.type == ElemType::Text)     word(e.text);
        else if (e.type == ElemType::Variable) word(L"{" + e.tokenId + L"}");
        else if (e.type == ElemType::Inline) {
            std::wstring line;
            for (const auto& c : e.children)
                line += c.type == ElemType::Variable ? L"{" + c.tokenId + L"}" : c.type == ElemType::Text ? c.text : L"";
            word(line);
        }
    }
    while (!out.empty() && out.back() == L' ') out.pop_back();
    if (!out.empty()) return out;
    for (const auto& e : s.elements) if (e.type == ElemType::Badge) return BadgeLabel(e);
    return s.elements.empty() ? L"Empty" : L"Picture only";
}

void RenderHostedLeft(const HostedLayout& L, const Zone& zone, float fade) {
    const EditorTheme& th = *g_editorTheme;
    const auto A = [fade](D2D1_COLOR_F c) { c.a *= fade; return c; };
    g_rt->PushAxisAlignedClip(L.left, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    DrawCaption(L"ZONES WITH CONTENT", L.zonesCap, A(th.chromeTextSecondary));
    for (int i = 0; i < (int)L.zones.size(); ++i) {
        const HostedZoneRow& z = L.zones[(size_t)i];
        const bool chosen = z.id == s_zoneId;
        if (chosen)
            Editor_DrawGlass(z.rect, Editor_PillRadius(z.rect), th.surfaceRowSelected, fade);
        else if (s_hostHover == HhZone0 + i)
            Editor_DrawGlass(z.rect, Editor_PillRadius(z.rect), th.surfacePill, fade);
        const D2D1_RECT_F inner = { z.rect.left + EditorSpacing::s12, z.rect.top,
                                    z.rect.right - EditorSpacing::s12, z.rect.bottom };
        DrawLine(z.name, g_fmtInspectorVal, inner, A(chosen ? th.chromeText : th.chromeTextSecondary));
        const std::wstring n = std::to_wstring(z.slides) + (z.slides == 1 ? L" slide" : L" slides");
        DrawLine(n, g_fmtInspectorVal, inner, A(th.chromeTextSecondary), DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    DrawCaption(L"SLIDES IN " + std::wstring(ZoneTitle(s_zoneId)), L.slidesCap, A(th.chromeTextSecondary));
    int ordinal = 0;
    for (const auto& c : L.slides) {
        ++ordinal;
        const Slide& s = zone.groups[(size_t)c.group].slides[(size_t)c.slide];
        const D2D1_ROUNDED_RECT pr = { c.preview, EditorRadius::sm, EditorRadius::sm };
        g_dynBrush->SetColor(A(kStripBg));
        g_rt->FillRoundedRectangle(pr, g_dynBrush);
        if (!s.elements.empty()) DrawSlidePreview(zone, s, c.preview, fade);
        const bool chosen = c.group == s_groupIdx && c.slide == s_slideIdx;
        DrawLine(std::to_wstring(ordinal) + L"  ·  " + SlideSummary(s), g_fmtInspectorVal, c.label,
                 A(chosen ? th.chromeText : th.chromeTextSecondary));
    }
    DrawPillButton(L.addSlide, L"+ Add slide", true, s_hostHover == HhAddSlide, fade);
    g_rt->PopAxisAlignedClip();
}

// A badge type as words: "new_release" -> "New release".
std::wstring BadgeTypeName(const std::wstring& type) {
    if (type.empty()) return L"None";
    std::wstring s = type;
    for (auto& c : s) if (c == L'_') c = L' ';
    s[0] = (wchar_t)towupper(s[0]);
    return s;
}

void RenderHostedForm(const HostedLayout& L, const Element& e, float fade) {
    const EditorTheme& th = *g_editorTheme;
    const PanelLayout& F = L.form;
    D2D1_COLOR_F muted = th.chromeTextSecondary;
    muted.a *= fade;
    DrawLine(L"Selected item  ·  " + std::wstring(TypeName(e.type)), g_fmtModalTitle, F.formHeader,
             { th.chromeText.r, th.chromeText.g, th.chromeText.b, th.chromeText.a * fade });
    DrawPillButton(L.dupItem, L"Duplicate", true, s_hostHover == HhDup, fade);
    DrawPillButton(F.delItem, L"Delete", true, s_hostHover == HhDelItem, fade);
    if (F.hasText) {
        DrawLine(L"Text", g_fmtInspectorVal, F.textLabel, muted);
        DrawTextField(F, e);
    }
    if (F.hasFont) {
        DrawLine(L"Font", g_fmtInspectorVal, F.fontLabel, muted);
        static const wchar_t* const kFontCaps[3] = { L"Family", L"Size", L"Weight" };
        for (int i = 0; i < 3; ++i) DrawLine(kFontCaps[i], g_fmtInspectorVal, L.fontCaps[i], muted);
        DrawEditDropdown(F.fontFamily, e.fontFamily.empty() ? L"Same as zone" : e.fontFamily, e.fontFamily.empty());
        DrawEditDropdown(F.fontSize, e.fontSize == 0.0f ? L"Same as zone" : Px(e.fontSize), e.fontSize == 0.0f);
        const bool inheritW = e.fontWeight == (DWRITE_FONT_WEIGHT)0;
        DrawEditDropdown(F.fontWeight, inheritW ? L"Same as zone" : WeightName(e.fontWeight), inheritW);
    }
    if (F.hasColor) {
        const bool badge = e.type == ElemType::Badge;
        DrawLine(badge ? L"Fill" : L"Color", g_fmtInspectorVal, F.colorLabel, muted);
        bool mixed = false;
        for (const auto& c : e.children) mixed |= c.hasTextColor;
        // Text with no color of its own shows the color it really has on the strip.
        const bool own = badge || e.hasTextColor;
        DrawHeaderColorSwatch(F.colorSwatch, badge ? e.style.bg : own ? e.textColor : g_colText, true, mixed);
        if (!own && !mixed) DrawLine(L"Same as zone", g_fmtInspectorVal, L.colorNote, muted);
    }
    if (F.hasEffect) {
        DrawLine(L"Effect", g_fmtInspectorVal, F.choiceLabel, muted);
        static const wchar_t* const kEffects[2] = { L"None", L"Pulse" };
        const int hover = s_hostHover == HhEffect0 ? 0 : s_hostHover == HhEffect1 ? 1 : -1;
        DrawSegments(L.effectWell, L.effectSeg, kEffects, 2,
                     e.effect.type == EffectType::Breathing ? 1 : 0, hover, fade);
    } else if (L.badgeType) {
        DrawLine(L"Type", g_fmtInspectorVal, F.choiceLabel, muted);
        DrawEditDropdown(F.choice, BadgeTypeName(e.badgeType), false);
    } else if (F.hasToken) {
        DrawLine(L"Value", g_fmtInspectorVal, F.choiceLabel, muted);
        DrawEditDropdown(F.choice, L"@" + e.tokenId, false);
    } else if (F.hasWidth) {
        DrawLine(L"Width", g_fmtInspectorVal, F.choiceLabel, muted);
        DrawEditDropdown(F.choice, Px(e.type == ElemType::Asset ? e.assetWidth : e.spaceWidth), false);
    }
}

// The rest of the strip, around the edited zone, darkened (drawn over the canvas, inside the
// middle column's clip). Also redrawn alone on frames that redraw only the strip
// (Editor_ContentPanel_RenderStripDim).
void DrawNeighborDim(const HostedLayout& L, float fade) {
    const EditorTheme& th = *g_editorTheme;
    D2D1_RECT_F st = L.strip;
    st.top = std::max(st.top, L.middle.top);
    st.bottom = std::min(st.bottom, L.middle.bottom);
    const D2D1_RECT_F z = { std::clamp(s_zoneOnStrip.left, st.left, st.right), std::clamp(s_zoneOnStrip.top, st.top, st.bottom),
                            std::clamp(s_zoneOnStrip.right, st.left, st.right), std::clamp(s_zoneOnStrip.bottom, st.top, st.bottom) };
    D2D1_COLOR_F dim = th.chromeWindowBg;
    dim.a = kNeighborDimAlpha * fade;
    g_dynBrush->SetColor(dim);
    for (const D2D1_RECT_F& d : { D2D1_RECT_F{ st.left, st.top, st.right, z.top },
                                  D2D1_RECT_F{ st.left, z.bottom, st.right, st.bottom },
                                  D2D1_RECT_F{ st.left, z.top, z.left, z.bottom },
                                  D2D1_RECT_F{ z.right, z.top, st.right, z.bottom } })
        if (d.right > d.left && d.bottom > d.top) g_rt->FillRectangle(d, g_dynBrush);
}

void RenderHostedMiddle(const HostedLayout& L, const Zone& zone, float fade) {
    const EditorTheme& th = *g_editorTheme;
    const auto A = [fade](D2D1_COLOR_F c) { c.a *= fade; return c; };
    const Slide& slide = PanelSlide(zone);
    g_rt->PushAxisAlignedClip(L.middle, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    const int count = SlideCount(zone), at = SlideOrdinal(zone);

    DrawNeighborDim(L, fade);

    const std::wstring title = ZoneTitle(s_zoneId) + L"  ·  " +
        (count ? L"Slide " + std::to_wstring(at + 1) : std::wstring(L"No slides"));
    DrawLine(title, g_fmtModalTitle, L.previewTitle, A(th.chromeText));
    {   // "Preview at actual size", after the title.
        Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
        if (g_dw && SUCCEEDED(g_dw->CreateTextLayout(title.c_str(), (UINT32)title.size(), g_fmtModalTitle,
                                                     kTextLayoutMaxW, HCT::ctlH, &lay))) {
            DWRITE_TEXT_METRICS m{};
            lay->GetMetrics(&m);
            const float x = L.previewTitle.left + m.widthIncludingTrailingWhitespace + EditorSpacing::s12;
            DrawLine(L"Preview at actual size", g_fmtInspectorVal,
                     { x, L.previewTitle.top, L.previewTitle.right, L.previewTitle.bottom }, A(th.chromeTextSecondary));
        }
    }
    DrawPillButton(L.pause, s_paused ? L"Play" : L"Pause", count > 0, s_hostHover == HhPause, fade);
    DrawPillButton(L.restart, L"Restart", count > 0, s_hostHover == HhRestart, fade);
    DrawLine(L"Shown with this zone's overlay and shadow, as on the strip.", g_fmtInspectorVal, L.stripNote,
             A(th.chromeTextSecondary));
    if (L.slideWide) {
        DrawWarnMark(L.stripWarnMark, A(th.chromeTextWarn));
        DrawLine(kWideNote, g_fmtInspectorVal, L.stripWarnText, A(th.chromeTextWarn));
    }

    RenderItemPills(slide, L.form.chipArea, s_sel.elem, fade);
    for (int i = 0; i < kAddCount; ++i)
        DrawPillButton(L.addBtn[i], kAddButtons[i].w, true, s_hostHover == HhAdd0 + i, fade);

    if (L.form.hasForm) RenderHostedForm(L, slide.elements[(size_t)s_sel.elem], fade);

    DrawCaption(L"MARKUP FOR THIS SLIDE", L.markupCap, A(th.chromeTextSecondary));
    DrawPillButton(L.copy, L"Copy", count > 0, s_hostHover == HhCopy, fade);
    g_rt->PushAxisAlignedClip(L.code, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    Editor_SourceCode_Draw(L.markupW, { L.code.left + HCT::codePad, L.code.top + HCT::codePad },
                           (L.code.right - L.code.left) - 2.0f * HCT::codePad, fade, th, CodeLanguage::Markup);
    g_rt->PopAxisAlignedClip();
    DrawWrapped(kMarkupNote, g_fmtInspectorVal, L.markupNote, A(th.chromeTextSecondary));

    if (L.midH > (L.middle.bottom - L.middle.top) + 0.5f) {
        Scrollbar::Params sp;
        sp.panelRect = L.middle; sp.contentH = L.midH; sp.scrollY = s_scrollY;
        Scrollbar::Draw(Scrollbar::Compute(sp), sp, s_scrollHover, s_scrollDrag.active);
    }

    // The held item follows the cursor while it is dragged.
    if (s_dragActive && s_dragChip >= 0 && s_dragChip < (int)slide.elements.size()) {
        const float gx = s_dragCurX - s_dragGrabDX, gy = s_dragCurY - s_dragGrabDY;
        DrawItemPill(slide.elements[(size_t)s_dragChip], { gx, gy, gx + s_dragChipW, gy + s_dragChipH },
                     true, fade);
    }
    g_rt->PopAxisAlignedClip();
}

void RenderHostedRight(const HostedLayout& L, const Zone& zone, float fade) {
    const EditorTheme& th = *g_editorTheme;
    const auto A = [fade](D2D1_COLOR_F c) { c.a *= fade; return c; };
    const Slide* slide = EditedSlide();
    const int count = SlideCount(zone), at = SlideOrdinal(zone);
    g_rt->PushAxisAlignedClip(L.right, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    DrawLine(count ? L"Slide " + std::to_wstring(at + 1) : std::wstring(L"No slides"), g_fmtModalTitle,
             L.slideTitle, A(th.chromeText));
    DrawPillButton(L.delSlide, L"Delete slide", count > 0, s_hostHover == HhDelSlide, fade);

    DrawCaption(L"MOTION", L.motionCap, A(th.chromeTextSecondary));
    DrawLine(L"How this slide moves", g_fmtInspectorVal, L.modeCap, A(th.chromeTextSecondary));
    static const wchar_t* const kModes[2] = { L"Scrolling", L"Still" };
    const int hover = s_hostHover == HhMode0 ? 0 : s_hostHover == HhMode1 ? 1 : -1;
    DrawSegments(L.modeWell, L.modeSeg, kModes, 2, slide && slide->mode == ItemMode::Static ? 1 : 0, hover,
                 slide ? fade : fade * kDisabledAlpha);
    const D2D1_COLOR_F label = A(th.chromeTextSecondary), value = A(th.chromeText);
    if (!L.still) {
        DrawLine(L"Speed", g_fmtInspectorVal, L.speedLabel, label);
        DrawLine(L.speedW, g_fmtInspectorVal, L.speedVal, value, DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawLine(L"Space between items", g_fmtInspectorVal, L.gapLabel, label);
        DrawLine(L.gapW, g_fmtInspectorVal, L.gapVal, value, DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawWrapped(L.motionNoteW, g_fmtInspectorVal, L.motionNote, label);
    }
    DrawPillButton(L.openMotion, L"Open Motion in Design", true, s_hostHover == HhOpenMotion, fade);

    DrawCaption(L"TIMING", L.timingCap, label);
    DrawLine(L"Time on each slide", g_fmtInspectorVal, L.holdLabel, label);
    DrawTimingField(L.holdVal, TimingField::Hold, L.holdW, L.holdSet, fade);
    DrawLine(L"Time to change", g_fmtInspectorVal, L.transLabel, label);
    DrawTimingField(L.transVal, TimingField::Transition, L.transW, L.transSet, fade);
    DrawWrapped(L.timingNoteW, g_fmtInspectorVal, L.timingNote, label);

    DrawCaption(L"TEXT", L.textCap, label);
    DrawLine(L"Capitals", g_fmtInspectorVal, L.caseLabel, label);
    DrawLine(L.caseW, g_fmtInspectorVal, L.caseVal, value, DWRITE_TEXT_ALIGNMENT_TRAILING);
    DrawWrapped(L.caseNoteW, g_fmtInspectorVal, L.caseNote, label);
    g_rt->PopAxisAlignedClip();
}

// Publish the controls' centers so the interaction tests can click them.
void TraceHosted(const HostedLayout& L, const Slide& slide) {
    if (!Editor_InspectorTraceEnabled()) return;
    static std::wstring s_last;
    std::wstring line = L"[content] hosted";
    const auto add = [&line](const std::wstring& name, const D2D1_RECT_F& r) {
        if (r.right <= r.left) return;
        line += L" " + name + L"=" + std::to_wstring((int)((r.left + r.right) * 0.5f)) + L"," +
                std::to_wstring((int)((r.top + r.bottom) * 0.5f));
    };
    for (size_t i = 0; i < L.zones.size(); ++i) add(L"zone:" + L.zones[i].id, L.zones[i].rect);
    for (size_t k = 0; k < L.slides.size(); ++k) add(L"slide" + std::to_wstring(k), L.slides[k].card);
    add(L"add-slide", L.addSlide); add(L"del-slide", L.delSlide);
    add(L"pause", L.pause); add(L"restart", L.restart); add(L"strip", L.strip); add(L"strip-warn", L.stripWarn);
    for (int i = 0; i < kAddCount; ++i) add(L"add" + std::to_wstring(i), L.addBtn[i]);
    for (const auto& b : LayoutItemPills(slide, L.form.chipArea)) add(L"chip" + std::to_wstring(b.elemIdx), b.rect);
    if (L.form.hasForm) { add(L"dup", L.dupItem); add(L"del-item", L.form.delItem); }
    if (L.form.hasText) add(L"text", L.form.textField);
    if (L.form.hasColor) add(L"color", L.form.colorSwatch);
    if (L.form.hasEffect) { add(L"effect0", L.effectSeg[0]); add(L"effect1", L.effectSeg[1]); }
    if (L.badgeType) add(L"badge-type", L.form.choice);
    add(L"speed", L.speedVal);
    add(L"hold", L.holdVal); add(L"transition", L.transVal);
    add(L"mode0", L.modeSeg[0]); add(L"mode1", L.modeSeg[1]);
    add(L"open-motion", L.openMotion); add(L"copy", L.copy); add(L"code", L.code);
    if (!L.slides.empty() && s_zoneSnapshot.id == s_zoneId) {   // the first slide card's words
        const HostedSlideCard& c = L.slides.front();
        line += L" label0=\"" + SlideSummary(s_zoneSnapshot.groups[(size_t)c.group].slides[(size_t)c.slide]) + L"\"";
    }
    line += L" sel=" + std::to_wstring(s_sel.elem) + L" slide=" + std::to_wstring(s_groupIdx) + L"." +
            std::to_wstring(s_slideIdx) + L" paused=" + (s_paused ? L"1" : L"0") + L"\n";
    if (line != s_last) {
        s_last = line;
        Editor_InspectorTrace(line.c_str());
    }

    // The Timing card as shown: values, whether the role sets them, the zones sharing it.
    static std::wstring s_lastTiming;
    const wchar_t* editing = s_timingEdit == TimingField::Hold ? L"hold"
                           : s_timingEdit == TimingField::Transition ? L"transition" : L"none";
    const std::wstring timing = L"[content] timing role=" + EditedRole() + L" hold=" + L.holdW +
        L" transition=" + L.transW + L" holdSet=" + (L.holdSet ? L"1" : L"0") +
        L" transSet=" + (L.transSet ? L"1" : L"0") + L" also=\"" + L.alsoW + L"\" editing=" + editing +
        L" text=\"" + s_timingBuf + L"\"\n";
    if (timing == s_lastTiming) return;
    s_lastTiming = timing;
    Editor_InspectorTrace(timing.c_str());
}

// The edited slide's width against its zone's, on change, for the tests.
void TraceSlideWidth(const HostedLayout& L) {
    if (!Editor_InspectorTraceEnabled()) return;
    static wchar_t s_last[160];
    wchar_t m[160];
    _snwprintf_s(m, _TRUNCATE, L"[content] slide-width %ls slide=%d.%d slide-wide=%d slide-w=%.2f zone-w=%.2f\n",
                 s_zoneId.c_str(), s_groupIdx, s_slideIdx, L.slideWide ? 1 : 0, L.slideW, L.zoneW);
    if (wcscmp(m, s_last) == 0) return;
    wcscpy_s(s_last, m);
    Editor_InspectorTrace(m);
}

// ─── Content mode actions ─────────────────────────────────────────────────

void SelectSlide(int group, int slide) {
    if (group == s_groupIdx && slide == s_slideIdx) return;
    s_groupIdx = group;
    s_slideIdx = slide;
    ClearSelection();
    s_restart = true;
    TraceEdit(L"slide");
}

void DuplicateElement(int idx) {
    if (!ElementAt(idx)) return;
    Edit(L"duplicate", [&](Zone&) {
        auto& v = EditedSlide()->elements;
        v.insert(v.begin() + idx + 1, v[(size_t)idx]);
        SelectElement(idx + 1);
        s_sel.text = false;
    });
}

void SetSlideMode(ItemMode m) {
    const Slide* s = EditedSlide();
    if (!s || s->mode == m) return;
    Edit(L"mode", [&](Zone&) { if (Slide* sl = EditedSlide()) sl->mode = m; });
}

void SetEffect(EffectType t) {
    const Element* e = ElementAt(s_sel.elem);
    if (!e || e->effect.type == t) return;
    EditElement(L"effect", [&](Element& el) {
        const auto& d = g_cfg.animation.breathing;
        el.effect.type     = t;
        el.effect.speed    = d.speed;
        el.effect.minAlpha = d.minAlpha;
        el.effect.maxAlpha = d.maxAlpha;
    });
}

void OpenBadgeMenu(const D2D1_RECT_F& anchor) {
    std::vector<Element> badges;
    std::vector<PopupItem> items;
    for (const auto& entry : g_badgeStyles) {
        Element e{};
        e.type      = ElemType::Badge;
        e.badgeType = entry.first;
        e.style     = entry.second;
        e.text      = L"NEW";
        badges.push_back(e);
        items.push_back(Choice(entry.first, (int)badges.size(), false));
    }
    if (items.empty()) return;
    ShowMenu(anchor, std::move(items), [badges](int i) { if (i < (int)badges.size()) AddElement(badges[(size_t)i]); });
}

// The selected badge's Type: the badge styles in colors.json. Choosing one takes its colors.
void OpenBadgeTypeMenu(const D2D1_RECT_F& anchor, const Element& e) {
    std::vector<std::wstring> types;
    std::vector<PopupItem> items;
    for (const auto& entry : g_badgeStyles) {
        types.push_back(entry.first);
        items.push_back(Choice(BadgeTypeName(entry.first), (int)types.size(), entry.first == e.badgeType));
    }
    if (items.empty()) return;
    const std::wstring current = e.badgeType;
    ShowMenu(anchor, std::move(items), [types, current](int i) {
        if (i >= (int)types.size() || types[(size_t)i] == current) return;
        const std::wstring t = types[(size_t)i];
        EditElement(L"badge-type", [&](Element& el) {
            el.badgeType = t;
            if (auto it = g_badgeStyles.find(t); it != g_badgeStyles.end()) el.style = it->second;
        });
    });
}

void OpenValueMenu(const D2D1_RECT_F& anchor) {
    const std::vector<std::wstring> tokens = VariableTokens();
    std::vector<PopupItem> items;
    for (size_t i = 0; i < tokens.size(); ++i) items.push_back(Choice(L"@" + tokens[i], (int)i + 1, false));
    if (items.empty()) {
        PopupItem none = Choice(L"No values yet (values.gzl is empty)", 1, false);
        none.disabled = true;
        items.push_back(none);
    }
    ShowMenu(anchor, std::move(items), [tokens](int i) {
        if (i >= (int)tokens.size()) return;
        Element e{};
        e.type    = ElemType::Variable;
        e.tokenId = tokens[(size_t)i];
        AddElement(e);
    });
}

void RunAdd(AddKind k, const D2D1_RECT_F& anchor) {
    switch (k) {
        case AddKind::Text:  AddElement(MakeText(L"text")); break;
        case AddKind::Badge: OpenBadgeMenu(anchor); break;
        case AddKind::Icon:  AddImage(); break;
        case AddKind::Value: OpenValueMenu(anchor); break;
        case AddKind::Space: {
            Element e{};
            e.type       = ElemType::Space;
            e.spaceWidth = EditorSpacing::s24;
            AddElement(std::move(e));
            break;
        }
    }
}

// The item editor's controls: text field, font, color and dropdowns.
bool FormClick(const PanelLayout& L, D2D1_POINT_2F p) {
    const Element* e = L.hasForm ? ElementAt(s_sel.elem) : nullptr;
    if (!e) return false;
    if (PointInRect(p, L.textField)) {
        const bool extend = s_sel.text && (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        s_sel.text = s_textDrag = true;
        MoveCaret(CaretFromPoint(L, *e, p.x), extend);
        return true;
    }
    if (PointInRect(p, L.fontFamily)) {
        ShowChoices<std::wstring>(L.fontFamily, L"family",
            { { L"Same as zone", L"" }, { L"Geist", L"Geist" }, { L"Geist Mono", L"Geist Mono" } },
            e->fontFamily, [](Element& el, const std::wstring& f) { el.fontFamily = f; });
        return true;
    }
    if (PointInRect(p, L.fontSize)) {
        ShowChoices<float>(L.fontSize, L"size", PixelOptions({ 14, 18, 22, 26, 32, 40, 48, 64 }, e->fontSize, true),
            e->fontSize, [](Element& el, const float& s) { el.fontSize = s; });
        return true;
    }
    if (PointInRect(p, L.fontWeight)) {
        Options<DWRITE_FONT_WEIGHT> opts = { { L"Same as zone", (DWRITE_FONT_WEIGHT)0 } };
        for (DWRITE_FONT_WEIGHT w : { DWRITE_FONT_WEIGHT_LIGHT, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_MEDIUM,
                                      DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_WEIGHT_BLACK })
            opts.push_back({ WeightName(w), w });
        ShowChoices<DWRITE_FONT_WEIGHT>(L.fontWeight, L"weight", opts, e->fontWeight,
            [](Element& el, const DWRITE_FONT_WEIGHT& w) { el.fontWeight = w; });
        return true;
    }
    if (PointInRect(p, L.colorSwatch)) { OpenColor(L.colorSwatch); return true; }
    if (!L.hasEffect && PointInRect(p, L.choice)) { OpenChoice(L, *e); return true; }
    return false;
}

// Begin pressing an item: selection happens on release, so a press never reflows the strip.
void PressItem(const ChipBox& b, D2D1_POINT_2F p) {
    s_dragChip   = b.elemIdx;
    s_dragActive = false;
    s_dropSlot   = -1;
    s_dragStartX = s_dragCurX = p.x;
    s_dragStartY = s_dragCurY = p.y;
    s_dragGrabDX = p.x - b.rect.left;
    s_dragGrabDY = p.y - b.rect.top;
    s_dragChipW  = b.rect.right - b.rect.left;
    s_dragChipH  = b.rect.bottom - b.rect.top;
}

// A drag in progress: follow the cursor, the drop slot is before or after the nearest item.
void DragItem(const std::vector<ChipBox>& boxes, D2D1_POINT_2F p) {
    s_dragCurX = p.x;
    s_dragCurY = p.y;
    if (!s_dragActive) {
        const float dx = p.x - s_dragStartX, dy = p.y - s_dragStartY;
        if (dx * dx + dy * dy < kDragThresholdSq) return;
        s_dragActive = true;
    }
    float best = FLT_MAX;
    for (const auto& b : boxes) {
        if (b.elemIdx < 0) continue;
        const float cx = (b.rect.left + b.rect.right) * 0.5f, cy = (b.rect.top + b.rect.bottom) * 0.5f;
        const float d  = (p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy);
        if (d < best) {
            best = d;
            s_dropSlot = p.x < cx ? b.elemIdx : b.elemIdx + 1;
        }
    }
}

// Drop any item, text or scrollbar drag.
void CancelDrag() {
    s_dragChip = s_dropSlot = -1;
    s_dragActive = s_textDrag = false;
    Scrollbar::EndDrag(s_scrollDrag);
}

void ResetSession() {
    s_sel = {};
    s_dirty = s_haveBackup = s_colorActive = false;
    s_backup = Zone{};
    s_undo.clear();
    s_redo.clear();
    s_dragChip = s_dropSlot = -1;
    s_dragActive = s_textDrag = false;
    s_textScrollX = s_scrollY = 0.0f;
    s_scrollDrag = {};
    s_scrollHover = s_revealForm = s_deferredReapply = false;
    s_leftScrollY = s_rightScrollY = 0.0f;
    s_paused = false;
    s_restart = true;
    s_hostHover = HhNone;
    CancelTimingEdit();
}

}  // namespace

// ─── Session lifecycle ────────────────────────────────────────────────────

// The content file's zone that feeds layout zone `z`, the same way the runtime binds them:
// an explicit id match first, then the role. -1 when nothing is authored for it.
static int ContentZoneIndexFor(const Zone& z) {
    for (size_t i = 0; i < g_contentZones.size(); ++i) {
        const Zone& c = g_contentZones[i];
        if (!z.id.empty() && c.id == z.id && c.id != c.role) return (int)i;
    }
    for (size_t i = 0; i < g_contentZones.size(); ++i)
        if (g_contentZones[i].role == z.role) return (int)i;
    return -1;
}

bool Editor_ContentPanel_ZoneHasContent(const std::wstring& zoneId) {
    const Zone* z = FindZoneById(zoneId);
    if (!z) return false;
    const int idx = ContentZoneIndexFor(*z);
    return idx >= 0 && !g_contentZones[(size_t)idx].groups.empty();
}

bool Editor_ContentPanel_Attach(const std::wstring& zoneId) {
    const Zone* z = FindZoneById(zoneId);
    if (!z) return false;

    int idx = ContentZoneIndexFor(*z);

    ResetSession();   // reloads keep running until the first unsaved edit (Content mode)
    s_freshZone = idx < 0;
    s_zoneId       = zoneId;
    s_zoneSnapshot = *z;
    s_groupIdx     = z->groupIdx;
    s_slideIdx     = z->itemIdx;
    if (idx < 0) {
        // Nothing is authored for this zone yet: start it empty so it can be
        // filled in from here. Only written if something is added.
        Zone fresh;
        fresh.role = fresh.id = z->role.empty() ? z->id : z->role;
        g_contentZones.push_back(std::move(fresh));
        idx = (int)g_contentZones.size() - 1;
    }
    s_zoneIdx = idx;
    ClampSlide(g_contentZones[(size_t)idx]);
    s_openedMtime = {};
    FileMtime(g_contentPath, s_openedMtime);
    TakeTimingBase();
    s_attached = true;
    return true;
}

void Editor_ContentPanel_Detach() {
    if (!s_attached) return;
    s_attached = false;
    ResetSession();
    s_timingBase = {};   // Timing changes not settled by now stay with the layout
    const Zone* z = EditedZone();
    if (s_freshZone && z && z->groups.empty()) g_contentZones.erase(g_contentZones.begin() + s_zoneIdx);
    s_zoneId.clear();
    s_zoneSnapshot = Zone{};
    s_zoneIdx      = -1;
    s_hostHwnd     = nullptr;
    Content_ResumeWorker();
}

void Editor_ContentPanel_SetHost(HWND host) { s_hostHwnd = host; }

bool ContentPanel_CommitEdits() {
    if (!s_dirty) return true;
    HWND host = HostHwnd();

    FILETIME now = {};
    if (FileMtime(g_contentPath, now) && CompareFileTime(&now, &s_openedMtime) != 0 &&
        MessageBoxW(host, L"The content file was changed by another program while you were editing.\n\n"
                          L"Replace it with your version? The other version is kept as content.gzl.bak.",
                    L"Glazeline", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES)
        return false;

    if (Zone* z = EditedZone()) {
        PruneEmpty(*z);
        ClampSlide(*z);
        ClearSelection();
    }
    if (!Content_Save(g_contentPath.c_str(), g_contentZones)) {
        AfterChange(L"save-failed");
        MessageBoxW(host, (L"Couldn't save your changes to\n" + g_contentPath +
                           L"\n\nCheck that the file isn't read-only or open in another program, then try again.").c_str(),
                    L"Glazeline", MB_ICONERROR);
        return false;
    }
    ApplyFullLayoutPipeline();
    s_dirty = false;
    FileMtime(g_contentPath, s_openedMtime);   // the next save compares against our own write
    if (Zone* z = EditedZone()) { s_backup = *z; s_haveBackup = true; }   // Don't save returns here now
    TraceEdit(L"saved");
    return true;
}

namespace {

// The zone back to its backup. True when it changed; layout is not re-run here.
bool RollbackZone() {
    Zone* z = EditedZone();
    if (!s_dirty || !s_haveBackup || !z) return false;
    *z = s_backup;
    s_dirty = false;
    return true;
}

}  // namespace

// Runs from an input handler, never inside BeginDraw.
void ContentPanel_RollbackEdits() {
    const bool content = RollbackZone();
    const bool layout  = RestoreTiming();   // re-runs layout when it restores
    if (!content && !layout) return;
    if (content && !layout) ApplyFullLayoutPipeline();
    TraceEdit(L"rolled-back", layout ? L" layoutRestored=1" : L" layoutRestored=0");
}

void ContentPanel_RollbackContent() {
    if (!RollbackZone()) return;
    ApplyFullLayoutPipeline();
    TraceEdit(L"rolled-back", L" layoutRestored=0");
}

bool Editor_ContentPanel_HoldsReloads() {
    return s_attached && (s_dirty || s_colorActive || Editor_ContentPanel_IsDragging());
}

bool Editor_ContentPanel_FileChangedSinceLoad() {
    FILETIME now = {};
    return s_attached && FileMtime(g_contentPath, now) && CompareFileTime(&now, &s_openedMtime) != 0;
}

// Runs at frame start, before drawing. The reload already re-ran layout.
void Editor_ContentPanel_ContentReloaded() {
    if (!s_attached) return;
    const Zone* lz = FindZoneById(s_zoneId);
    if (!lz) { s_deferredClose = true; return; }
    const bool own = !Editor_ContentPanel_FileChangedSinceLoad();
    int idx = ContentZoneIndexFor(*lz);
    s_freshZone = idx < 0;
    if (idx < 0) {   // still nothing authored for it: the same empty zone as on opening
        Zone fresh;
        fresh.role = fresh.id = lz->role.empty() ? lz->id : lz->role;
        g_contentZones.push_back(std::move(fresh));
        idx = (int)g_contentZones.size() - 1;
    }
    s_zoneIdx = idx;
    Zone& z = g_contentZones[(size_t)idx];
    ClampSlide(z);
    if (const Element* e = ElementAt(s_sel.elem)) {
        const int len = (int)GetText(*e).size();
        s_sel.caret  = std::clamp(s_sel.caret, 0, len);
        s_sel.anchor = std::clamp(s_sel.anchor, 0, len);
    } else {
        ClearSelection();
    }
    s_backup     = z;
    s_haveBackup = true;
    s_dirty      = false;
    if (!own) {
        s_undo.clear();
        s_redo.clear();
        FileMtime(g_contentPath, s_openedMtime);   // the save check compares against this version
    }
    InvalidateHost();
    if (!Editor_InspectorTraceEnabled()) return;
    const Slide*   slide = EditedSlide();
    const Element* first = (slide && !slide->elements.empty()) ? &slide->elements.front() : nullptr;
    const std::wstring line = std::wstring(L"[content] reloaded own=") + (own ? L"1" : L"0") +
        L" slides=" + std::to_wstring(SlideCount(z)) +
        L" items=" + std::to_wstring(slide ? (int)slide->elements.size() : 0) +
        L" sel=" + std::to_wstring(s_sel.elem) + L" undo=" + std::to_wstring(s_undo.size()) +
        L" first=\"" + (first ? GetText(*first) : std::wstring()) + L"\"\n";
    Editor_InspectorTrace(line.c_str());
}

void Editor_ContentPanel_DiscardEdits() {
    if (!s_attached) return;
    CancelTimingEdit();
    const bool content = RollbackZone();
    const bool layout  = RestoreTiming();
    if (content && !layout) ApplyFullLayoutPipeline();
    s_undo.clear();
    s_redo.clear();
    CancelDrag();
    ClearSelection();
    if (const Zone* z = EditedZone()) ClampSlide(*z);
    InvalidateHost();
    TraceEdit(L"discarded", layout ? L" layoutRestored=1" : L" layoutRestored=0");
}

bool Editor_ContentPanel_IsAttached() { return s_attached; }

bool Editor_ContentPanel_HasUnsavedChanges() { return s_attached && s_dirty; }

bool Editor_ContentPanel_TimingChanged() { return TimingChanged(); }

bool Editor_ContentPanel_HasSessionChanges() {
    return Editor_ContentPanel_HasUnsavedChanges() || TimingChanged();
}

bool Editor_ContentPanel_IsDragging() {
    return s_attached && (s_dragChip >= 0 || s_scrollDrag.active || s_textDrag);
}

void Editor_ContentPanel_TestCommand_Undo() { if (s_attached) Undo(); }
void Editor_ContentPanel_TestCommand_Redo() { if (s_attached) Redo(); }

bool Editor_ContentPanel_ConsumeDeferredClose() {
    const bool due = s_deferredClose;
    s_deferredClose = false;
    return due;
}

bool Editor_ContentPanel_ConsumeDeferredReapply() {
    if (!s_deferredReapply) return false;
    s_deferredReapply = false;
    ApplyFullLayoutPipeline();
    return true;
}

// ─── Keyboard ─────────────────────────────────────────────────────────────

bool Editor_ContentPanel_OnKeyDown(HWND hwnd, WPARAM key) {
    if (!s_attached) return false;
    const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;

    if (s_timingEdit != TimingField::None) { TimingKey(key, ctrl, shift); return true; }
    if (ctrl && key == 'Z') { if (shift) Redo(); else Undo(); return true; }
    if (ctrl && key == 'Y') { Redo(); return true; }

    const Slide* slide = EditedSlide();
    const int n = slide ? (int)slide->elements.size() : 0;
    if (n == 0) return true;
    if (key == VK_TAB) {
        const int from = s_sel.elem < 0 ? (shift ? 0 : -1) : s_sel.elem;
        SelectElement((from + (shift ? n - 1 : 1)) % n);
        return true;
    }
    const Element* e = ElementAt(s_sel.elem);
    if (!e) return true;

    if (!s_sel.text) {
        switch (key) {
            case VK_BACK:
            case VK_DELETE: DeleteElement(s_sel.elem); break;
            case VK_LEFT:   if (s_sel.elem > 0)     { SelectElement(s_sel.elem - 1); s_sel.text = false; } break;
            case VK_RIGHT:  if (s_sel.elem + 1 < n) { SelectElement(s_sel.elem + 1); s_sel.text = false; } break;
        }
        return true;
    }

    const std::wstring t = GetText(*e);
    const int  c  = std::clamp(s_sel.caret, 0, (int)t.size());
    const int  lo = std::min(s_sel.anchor, c), hi = std::max(s_sel.anchor, c);
    const bool range    = lo != hi;
    const bool collapse = range && !shift && !ctrl;
    const int  prev = ctrl ? PrevWord(t, c) : PrevStop(t, c);
    const int  next = ctrl ? NextWord(t, c) : NextStop(t, c);
    const std::wstring picked = t.substr((size_t)lo, (size_t)(hi - lo));
    switch (key) {
        case VK_LEFT:   MoveCaret(collapse ? lo : prev, shift); break;
        case VK_RIGHT:  MoveCaret(collapse ? hi : next, shift); break;
        case VK_HOME:   MoveCaret(0, shift); break;
        case VK_END:    MoveCaret((int)t.size(), shift); break;
        case VK_BACK:   ReplaceRange(range ? lo : prev, range ? hi : c, L""); break;
        case VK_DELETE: ReplaceRange(range ? lo : c, range ? hi : next, L""); break;
        case 'A': if (ctrl) { s_sel.anchor = 0; s_sel.caret = (int)t.size(); } break;
        case 'C': if (ctrl) CopyToClipboard(hwnd, picked); break;
        case 'X': if (ctrl && range) { CopyToClipboard(hwnd, picked); ReplaceRange(lo, hi, L""); } break;
        case 'V': if (ctrl) { const std::wstring p = ReadClipboard(hwnd); if (!p.empty()) InsertText(p); } break;
    }
    return true;
}

bool Editor_ContentPanel_OnChar(HWND, wchar_t ch) {
    if (!s_attached) return false;
    static wchar_t s_high = 0;   // emoji arrive as two WM_CHAR messages
    const wchar_t high = s_high;
    s_high = 0;
    if (s_timingEdit != TimingField::None) { TimingChar(ch); return true; }
    if (!s_sel.text || !ElementAt(s_sel.elem) || ch < 0x20 || ch == 0x7F) return true;
    if (IS_HIGH_SURROGATE(ch)) { s_high = ch; return true; }
    if (IS_LOW_SURROGATE(ch)) {
        if (high) InsertText({ high, ch });
        return true;
    }
    InsertText({ ch });
    return true;
}

// ─── Content mode (public) ────────────────────────────────────────────────

void Editor_ContentPanel_SetColumns(const D2D1_RECT_F& left, const D2D1_RECT_F& middle, const D2D1_RECT_F& right) {
    s_hostLeft   = left;
    s_hostMiddle = middle;
    s_hostRight  = right;
}

D2D1_RECT_F Editor_ContentPanel_RenderBackdrop(float fade, D2D1_RECT_F* strip) {
    if (!s_attached || !Hosted() || !g_rt || !g_dynBrush) return {};
    const Zone* z = FindZoneById(s_zoneId);
    if (!z) {
        s_deferredClose = true;   // closing re-runs layout, which isn't allowed while drawing
        return {};
    }
    s_zoneSnapshot = *z;
    s_hl = BuildHosted(s_zoneSnapshot);
    TraceSlideWidth(s_hl);
    RenderHostedBackdrop(s_hl, fade);
    // The strip shows only where its card is inside the middle column.
    if (strip) *strip = s_hl.strip;
    D2D1_RECT_F clip = s_hl.strip;
    clip.top    = std::max(clip.top, s_hl.middle.top);
    clip.bottom = std::min(clip.bottom, s_hl.middle.bottom);
    return clip.bottom > clip.top ? clip : D2D1_RECT_F{};
}

// The bright hole is the rect Render() in main.cpp draws the zone at (ZoneActualRect, the
// compiled rect), so a neighbor's text never shows bright inside it.
void Editor_ContentPanel_SetZoneOnStrip(const D2D1_RECT_F& r) {
    s_zoneOnStrip = r;
    const Zone* z = FindZoneById(s_zoneId);
    if (!z) return;
    const D2D1_RECT_F drawn = ZoneDrawnRect(*z);
    // `r` is the compiled rect placed on the strip, so its offset is the canvas origin.
    const float ox = r.left - z->x, oy = r.top - z->y;
    // Whole pixels, as the renderer's aliased zone clip keeps them.
    s_zoneOnStrip = { std::round(drawn.left + ox), std::round(drawn.top + oy),
                      std::round(drawn.right + ox), std::round(drawn.bottom + oy) };
    if (!Editor_InspectorTraceEnabled()) return;
    static std::wstring s_last;
    wchar_t m[192];
    _snwprintf_s(m, _TRUNCATE, L"[content] zone-on-strip %ls compiled=%.2f..%.2f drawn=%.2f..%.2f\n",
                 s_zoneId.c_str(), z->x, z->x + z->width, drawn.left, drawn.right);
    if (s_last == m) return;
    s_last = m;
    Editor_InspectorTrace(m);
}

std::vector<std::wstring> Editor_ContentPanel_Breadcrumb() {
    std::vector<std::wstring> out;
    if (!s_attached) return out;
    out.push_back(ZoneTitle(s_zoneId));
    const Zone* z = FindZoneById(s_zoneId);
    if (!z || !EditedSlide()) return out;
    out.push_back(L"Slide " + std::to_wstring(SlideOrdinal(*z) + 1));
    if (const Element* e = ElementAt(s_sel.elem)) out.push_back(TypeName(e->type));
    return out;
}

void Editor_ContentPanel_RenderColumns(float fade) {
    if (!s_attached || !Hosted() || !g_rt || !g_dynBrush || s_zoneSnapshot.id.empty()) return;
    const Zone& z = s_zoneSnapshot;
    RenderHostedLeft(s_hl, z, fade);
    RenderHostedMiddle(s_hl, z, fade);
    RenderHostedRight(s_hl, z, fade);
    TraceHosted(s_hl, PanelSlide(z));
}

void Editor_ContentPanel_RenderStripDim(float fade) {
    if (!s_attached || !Hosted() || !g_rt || !g_dynBrush || s_zoneSnapshot.id.empty()) return;
    g_rt->PushAxisAlignedClip(s_hl.middle, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    DrawNeighborDim(s_hl, fade);
    g_rt->PopAxisAlignedClip();
}

bool Editor_ContentPanel_StripPin(std::wstring& zoneId, int& group, int& slide, bool& paused) {
    if (!s_attached || !Hosted() || !EditedSlide()) return false;
    zoneId = s_zoneId;
    group  = s_groupIdx;
    slide  = s_slideIdx;
    paused = s_paused;
    return true;
}

bool Editor_ContentPanel_ConsumeRestart() {
    const bool due = s_restart;
    s_restart = false;
    return due;
}

std::wstring Editor_ContentPanel_ZoneId() { return s_attached ? s_zoneId : std::wstring(); }

bool Editor_ContentPanel_CanUndo() { return s_attached && !s_undo.empty(); }
bool Editor_ContentPanel_CanRedo() { return s_attached && !s_redo.empty(); }
void Editor_ContentPanel_Undo()    { if (s_attached) Undo(); }
void Editor_ContentPanel_Redo()    { if (s_attached) Redo(); }
bool Editor_ContentPanel_HasSelection() { return s_attached && ElementAt(s_sel.elem) != nullptr; }
void Editor_ContentPanel_CommitTiming() { if (s_attached) CommitTimingEdit(); }
void Editor_ContentPanel_DeleteSelected() { if (s_attached) DeleteElement(s_sel.elem); }

bool Editor_ContentPanel_HostedLButtonDown(HWND hwnd, float x, float y) {
    if (!s_attached) return false;
    const D2D1_POINT_2F p = { x, y };
    if (!PointInRect(p, s_hostLeft) && !PointInRect(p, s_hostMiddle) && !PointInRect(p, s_hostRight)) return false;
    const Zone* z = FindZoneById(s_zoneId);
    if (!z) return true;
    const HostedLayout L = BuildHosted(*z);
    const Slide* slide = &PanelSlide(*z);

    if (PointInRect(p, L.middle) && L.midH > (L.middle.bottom - L.middle.top) + 0.5f) {
        Scrollbar::Params sp;
        sp.panelRect = L.middle; sp.contentH = L.midH; sp.scrollY = s_scrollY;
        const Scrollbar::Geometry g = Scrollbar::Compute(sp);
        if (Scrollbar::HitThumb(g, p.x, p.y)) { Scrollbar::BeginDrag(s_scrollDrag, g, p.y, s_scrollY); return true; }
        if (const int page = Scrollbar::HitTrackPage(g, p.x, p.y)) {
            s_scrollY += (float)page * Scrollbar::PageStep(g);
            return true;
        }
    }

    const int hit = HostHitAt(L, p);
    // A click anywhere but the field being typed in writes what was typed.
    const TimingField onField = hit == HhHold ? TimingField::Hold : hit == HhTransition ? TimingField::Transition
                                                                                        : TimingField::None;
    if (s_timingEdit != TimingField::None && s_timingEdit != onField) {
        CommitTimingEdit();
        // The commit may run the layout, which rebuilds g_zones: find the slide again.
        z = FindZoneById(s_zoneId);
        if (!z) return true;
        slide = &PanelSlide(*z);
    }
    if (onField != TimingField::None) { BeginTimingEdit(onField); return true; }
    if (hit >= HhSlide0) {
        const HostedSlideCard& c = L.slides[(size_t)(hit - HhSlide0)];
        SelectSlide(c.group, c.slide);
        return true;
    }
    if (hit >= HhZone0) {
        const std::wstring id = L.zones[(size_t)(hit - HhZone0)].id;
        if (id != s_zoneId) Editor_ContentMode_SwitchZone(hwnd, id);
        return true;
    }
    if (hit >= HhAdd0 && hit < HhAdd0 + kAddCount) {
        RunAdd(kAddButtons[hit - HhAdd0].kind, L.addBtn[hit - HhAdd0]);
        return true;
    }
    switch (hit) {
        case HhPause:      if (EditedSlide()) { s_paused = !s_paused; TraceEdit(s_paused ? L"pause" : L"play"); } return true;
        case HhRestart:    if (EditedSlide()) { s_restart = true; TraceEdit(L"restart"); } return true;
        case HhAddSlide:   AddSlide(); s_restart = true; return true;
        case HhDelSlide:   DeleteSlide(); s_restart = true; return true;
        case HhDup:        DuplicateElement(s_sel.elem); return true;
        case HhDelItem:    DeleteElement(s_sel.elem); return true;
        case HhMode0:      SetSlideMode(ItemMode::Ticker); return true;
        case HhMode1:      SetSlideMode(ItemMode::Static); return true;
        case HhEffect0:    SetEffect(EffectType::None); return true;
        case HhEffect1:    SetEffect(EffectType::Breathing); return true;
        case HhCopy:
            if (const Slide* s = EditedSlide()) {
                CopyToClipboard(hwnd, SerializeSlide(*s));
                TraceEdit(L"copied");
            }
            return true;
        case HhOpenMotion: Editor_ContentMode_OpenMotion(hwnd, s_zoneId); return true;
        default: break;
    }
    if (!PointInRect(p, L.middle)) return true;

    if (L.badgeType && PointInRect(p, L.form.choice)) {
        if (const Element* e = ElementAt(s_sel.elem)) OpenBadgeTypeMenu(L.form.choice, *e);
        return true;
    }
    if (FormClick(L.form, p)) return true;
    for (const auto& b : LayoutItemPills(*slide, L.form.chipArea)) {
        if (!PointInRect(p, b.rect)) continue;
        PressItem(b, p);
        return true;
    }
    if (PointInRect(p, L.itemsCard)) ClearSelection();   // empty space among the items
    return true;
}

bool Editor_ContentPanel_HostedLButtonUp(HWND, float, float) {
    if (!s_attached) return false;
    if (s_textDrag)          { s_textDrag = false; return true; }
    if (s_scrollDrag.active) { Scrollbar::EndDrag(s_scrollDrag); return true; }
    if (s_dragChip < 0) return false;

    const int  from  = s_dragChip, slot = s_dropSlot;
    const bool moved = s_dragActive && slot >= 0;
    CancelDrag();
    // Removing the dragged item shifts every later slot left by one.
    const int to = slot > from ? slot - 1 : slot;
    if (moved && to != from) MoveElement(from, to);
    else                     SelectElement(from);
    return true;
}

bool Editor_ContentPanel_HostedMouseMove(HWND, float x, float y) {
    if (!s_attached) return false;
    const D2D1_POINT_2F p = { x, y };
    const bool inside = PointInRect(p, s_hostLeft) || PointInRect(p, s_hostMiddle) || PointInRect(p, s_hostRight);
    if (!inside && s_dragChip < 0 && !s_textDrag && !s_scrollDrag.active) {
        const bool changed = s_hostHover != HhNone;
        s_hostHover = HhNone;
        return changed;
    }
    const Zone* z = FindZoneById(s_zoneId);
    if (!z) return false;
    const HostedLayout L = BuildHosted(*z);
    if (s_textDrag) {
        if (const Element* e = ElementAt(s_sel.elem)) MoveCaret(CaretFromPoint(L.form, *e, p.x), true);
        return true;
    }
    if (s_scrollDrag.active) {
        s_scrollY = std::clamp(Scrollbar::UpdateDrag(s_scrollDrag, p.y), 0.0f,
                               std::max(0.0f, L.midH - (L.middle.bottom - L.middle.top)));
        return true;
    }
    if (s_dragChip >= 0) {
        DragItem(LayoutItemPills(PanelSlide(*z), L.form.chipArea), p);
        return true;
    }
    bool overThumb = false;
    if (PointInRect(p, L.middle) && L.midH > (L.middle.bottom - L.middle.top) + 0.5f) {
        Scrollbar::Params sp;
        sp.panelRect = L.middle; sp.contentH = L.midH; sp.scrollY = s_scrollY;
        overThumb = Scrollbar::HitThumb(Scrollbar::Compute(sp), p.x, p.y);
    }
    const int hit = HostHitAt(L, p);
    const bool changed = hit != s_hostHover || overThumb != s_scrollHover;
    s_hostHover   = hit;
    s_scrollHover = overThumb;
    return changed;
}

bool Editor_ContentPanel_HostedMouseWheel(float x, float y, WPARAM wParam) {
    if (!s_attached) return false;
    const D2D1_POINT_2F p = { x, y };
    const float d = (float)GET_WHEEL_DELTA_WPARAM(wParam) * kWheelPxPerDelta;
    if (PointInRect(p, s_hostLeft))   { s_leftScrollY  = std::max(0.0f, s_leftScrollY - d);  return true; }
    if (PointInRect(p, s_hostRight))  { s_rightScrollY = std::max(0.0f, s_rightScrollY - d); return true; }
    if (PointInRect(p, s_hostMiddle)) { s_scrollY      = std::max(0.0f, s_scrollY - d);      return true; }
    return false;   // the upper bounds are clamped on the next paint
}
