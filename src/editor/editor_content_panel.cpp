// ────────────────────────────────────────────────────────────────────────────
// Glazeline — content editor panel (implementation).
//
// Hosted inside the dock window. Edits the slides of one content zone:
//
//   PREVIEW   the slide, rendered by the broadcast renderer itself
//   SLIDE     previous / next, scrolling mode, add, delete
//   CONTENT   one chip per element; click to select, drag to reorder, + Add
//   form      the selected element's text, font, color, effect, or size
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
#include "editor_design_system.h"
#include "editor_dock_window.h"
#include "editor_field.h"
#include "editor_inspector_pickers.h"
#include "editor_popup.h"
#include "editor_scrollbar.h"
#include "editor_theme.h"

extern const EditorTheme*  g_editorTheme;
extern bool                Editor_InspectorTraceEnabled();
extern void                Editor_InspectorTrace(const wchar_t* line);
extern double              g_animTime;
extern std::vector<Zone>   g_zones;          // runtime zones (what is rendered)
extern std::vector<Zone>   g_contentZones;   // parsed content (what is edited)
extern std::wstring        g_contentPath;
extern std::map<std::wstring, BadgeStyle> g_badgeStyles;
extern IDWriteTextFormat*  g_fmtInspectorVal;

namespace {

// ─── Constants ────────────────────────────────────────────────────────────

constexpr float  kChipH          = EditorSize::controlHeight - EditorSpacing::s4;
constexpr float  kChipPaddingX   = EditorSpacing::s12;
constexpr float  kChipCornerR    = kChipH * 0.5f;
constexpr float  kChipHandleW    = EditorSpacing::s24;          // grip gutter
constexpr float  kChipMaxTextW   = EditorSpacing::s64 * 4.0f;   // longer labels get an ellipsis
constexpr float  kHeaderSwatchCornerR = 3.0f;
constexpr float  kDragThresholdSq     = 25.0f;                  // 5 px
constexpr float  kWheelPxPerDelta     = 0.4f;
constexpr float  kTextLayoutMaxW      = 100000.0f;              // single line; the field scrolls
constexpr size_t kUndoDepth           = 100;

// Drag ghost breathing.
constexpr float kGhostPulseRate     = 5.0f;
constexpr float kGhostPulseAlphaMin = 0.30f;
constexpr float kGhostPulseAlphaMax = 1.00f;

constexpr D2D1_COLOR_F kChipFillVariable = { 0xCC/255.0f, 0xE0/255.0f, 0x33/255.0f, 0.32f };
constexpr D2D1_COLOR_F kChipTextVariable = { 0xE8/255.0f, 0xF4/255.0f, 0x6E/255.0f, 1.0f  };
constexpr D2D1_COLOR_F kChipFillBadge    = { 0xA0/255.0f, 0x6A/255.0f, 0xFF/255.0f, 0.32f };
constexpr D2D1_COLOR_F kChipTextBadge    = { 0xE6/255.0f, 0xD9/255.0f, 0xFF/255.0f, 1.0f  };
constexpr D2D1_COLOR_F kChipFillAsset    = { 0x33/255.0f, 0xBF/255.0f, 0xC4/255.0f, 0.32f };
constexpr D2D1_COLOR_F kChipTextAsset    = { 0x9F/255.0f, 0xEC/255.0f, 0xF0/255.0f, 1.0f  };

// Layout tokens — all from the spacing scale or derived from it.
namespace ECT {
    constexpr float gutter       = EditorSpacing::s32;
    constexpr float sectionGap   = EditorSpacing::s24;
    constexpr float rowGap       = EditorSpacing::s16;
    constexpr float labelGap     = EditorSpacing::s16;
    constexpr float colGap       = EditorSpacing::s8;
    constexpr float controlH     = EditorSize::controlHeight;
    constexpr float labelTrackW  = EditorSpacing::s64;
    constexpr float captionH     = EditorSpacing::s16;
    constexpr float previewCellH = EditorSpacing::s32 * 3.0f;
    constexpr float sizeTrackW   = EditorSpacing::s64 + EditorSpacing::s24;   // 88
    constexpr float weightTrackW = EditorSpacing::s64 + EditorSpacing::s48;   // 112
    constexpr float scrollGutter = EditorSpacing::s12;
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

struct UndoEntry { Snapshot before, after; };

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
int                   s_hoverBtn    = 0;       // Button id under the cursor

enum Button { BtnNone, BtnPrev, BtnNext, BtnAddSlide, BtnDelSlide, BtnDelItem };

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

void InvalidateDock() {
    if (HWND d = Editor_DockWindow_GetHwnd()) InvalidateRect(d, nullptr, FALSE);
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

void TraceEdit(const wchar_t* what) {
    if (!Editor_InspectorTraceEnabled()) return;
    const Element* e = ElementAt(s_sel.elem);
    const std::wstring line = std::wstring(L"[content] ") + what +
        L" sel=" + std::to_wstring(s_sel.elem) + L" caret=" + std::to_wstring(s_sel.caret) +
        L" dirty=" + (s_dirty ? L"1" : L"0") +
        L" undo=" + std::to_wstring(s_undo.size()) + L" redo=" + std::to_wstring(s_redo.size()) +
        L" text=\"" + (e ? GetText(*e) : std::wstring()) + L"\"\n";
    Editor_InspectorTrace(line.c_str());
}

void AfterChange(const wchar_t* what) {
    if (const Zone* z = EditedZone())
        s_dirty = s_haveBackup && !ZonesContentEqual({ *z }, { s_backup });
    ApplyFullLayoutPipeline();
    InvalidateDock();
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

void Restore(const Snapshot& s) {
    Zone* z = EditedZone();
    if (!z) return;
    z->groups  = s.groups;
    s_groupIdx = s.group;
    s_slideIdx = s.slide;
    s_sel      = s.sel;
    ClampSlide(*z);
}

void Undo() {
    if (s_undo.empty()) return;
    UndoEntry u = std::move(s_undo.back());
    s_undo.pop_back();
    Restore(u.before);
    s_redo.push_back(std::move(u));
    AfterChange(L"undo");
}

void Redo() {
    if (s_redo.empty()) return;
    UndoEntry u = std::move(s_redo.back());
    s_redo.pop_back();
    Restore(u.after);
    s_undo.push_back(std::move(u));
    AfterChange(L"redo");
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
    if (t.empty() || !OpenClipboard(hwnd)) return;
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
    if (!OpenClipboard(hwnd)) return out;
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

void StepSlide(int dir) {
    const Zone* z = EditedZone();
    if (!z) return;
    int g = s_groupIdx, s = s_slideIdx + dir;
    while (g >= 0 && g < (int)z->groups.size()) {
        const int n = (int)z->groups[(size_t)g].slides.size();
        if (s >= 0 && s < n) {
            s_groupIdx = g;
            s_slideIdx = s;
            ClearSelection();
            return;
        }
        g += dir;
        if (g < 0 || g >= (int)z->groups.size()) return;
        s = dir > 0 ? 0 : (int)z->groups[(size_t)g].slides.size() - 1;
    }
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

void DrawEllipsized(IDWriteTextLayout* layout, D2D1_POINT_2F at, float maxW) {
    static Microsoft::WRL::ComPtr<IDWriteInlineObject> s_sign;
    if (!s_sign) g_dw->CreateEllipsisTrimmingSign(g_fmtInspectorVal, &s_sign);
    const DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    layout->SetMaxWidth(maxW);
    layout->SetTrimming(&trim, s_sign.Get());
    g_rt->DrawTextLayout(at, layout, g_dynBrush);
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
        // swatch" on subtle gradients). CsBrush RAII handles MakeGradBrush + Release; safe
        // in dock context post the per-context brush-cache slice (e1eb663).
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

void DrawButton(const D2D1_RECT_F& r, const wchar_t* text, bool enabled, bool hovered) {
    const EditorTheme& th = *g_editorTheme;
    Editor_Field_DrawBackground(r, enabled ? InspectorFieldVisualState::EnabledSet
                                           : InspectorFieldVisualState::Disabled, false, 1.0f);
    if (enabled && hovered) {
        g_dynBrush->SetColor({ 1.0f, 1.0f, 1.0f, 0.08f });
        g_rt->FillRoundedRectangle({ r, EditorRadius::sm, EditorRadius::sm }, g_dynBrush);
    }
    auto lay = MakeChipLayout(text, r.right - r.left, r.bottom - r.top);
    if (!lay) return;
    lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    D2D1_COLOR_F c = enabled ? th.textPrimary : th.textMuted;
    if (!enabled) c.a *= 0.5f;
    g_dynBrush->SetColor(c);
    g_rt->DrawTextLayout({ r.left, r.top }, lay.Get(), g_dynBrush);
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

void SegmentChipColors(const Element& e, D2D1_COLOR_F& fill, D2D1_COLOR_F& txt) {
    switch (e.type) {
        case ElemType::Variable: fill = kChipFillVariable; txt = kChipTextVariable; break;
        case ElemType::Badge:    fill = kChipFillBadge;    txt = kChipTextBadge;    break;
        case ElemType::Asset:    fill = kChipFillAsset;    txt = kChipTextAsset;    break;
        default:                 fill = { 1.0f, 1.0f, 1.0f, 0.10f };   // text / inline: neutral
                                 txt  = g_editorTheme->textPrimary;    break;
    }
}

struct ChipBox { int elemIdx; D2D1_RECT_F rect; };   // elemIdx -2 = "+ Add"

std::vector<ChipBox> LayoutChipStrip(const Slide& slide, const D2D1_RECT_F& area) {
    // `area` is already gutter-inset by the column, so the strip adds no padding
    // of its own. Caption + inter-chip/row gaps are tokens.
    constexpr float kCapH   = EditorSpacing::s16;   // "CONTENT" caption row
    constexpr float kCapGap = EditorSpacing::s8;
    constexpr float kGap    = EditorSpacing::s8;     // inter-chip gap
    constexpr float kRowGap = EditorSpacing::s8;     // inter-row gap on wrap
    std::vector<ChipBox> out;
    const float x0 = area.left;
    const float x1 = area.right;
    float x = x0;
    float y = area.top + kCapH + kCapGap;
    for (int i = 0; i < (int)slide.elements.size(); ++i) {
        const std::wstring label = SegmentChipLabel(slide.elements[(size_t)i]);
        float tw = 24.0f;
        auto layout = MakeChipLayout(label, 480.0f, kChipH);
        if (layout) { DWRITE_TEXT_METRICS tm{}; layout->GetMetrics(&tm); tw = std::min(tm.width, kChipMaxTextW); }
        // Width = grip handle + text + right padding.
        const float w = kChipHandleW + tw + kChipPaddingX;
        if (x + w > x1 && x > x0) { x = x0; y += kChipH + kRowGap; }   // wrap
        out.push_back({ i, { x, y, x + w, y + kChipH } });
        x += w + kGap;
    }
    // "+ Add" affordance (elemIdx == -2 sentinel), trailing the segment chips.
    {
        const float aw = EditorSpacing::s64;   // 64
        if (x + aw > x1 && x > x0) { x = x0; y += kChipH + kRowGap; }
        out.push_back({ -2, { x, y, x + aw, y + kChipH } });
    }
    return out;
}

void RenderChipStrip(const Slide& slide, const D2D1_RECT_F& area, int selIdx) {
    const EditorTheme& th = *g_editorTheme;
    // Caption — flush to the gutter edge (area.left), aligning with the chips
    // below and the PREVIEW / edit-form sections (the column owns the gutter).
    D2D1_COLOR_F capC = th.textMuted; capC.a *= 0.85f;
    const D2D1_RECT_F cap = { area.left, area.top, area.right, area.top + EditorSpacing::s16 };
    g_dynBrush->SetColor(capC);
    g_rt->DrawText(L"CONTENT", 7, g_fmtInspectorVal, cap, g_dynBrush);

    // Clip to the chip area so rows that wrap past it don't bleed into the edit
    // panel below (the area shrinks when a segment is selected).
    g_rt->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const std::vector<ChipBox> boxes = LayoutChipStrip(slide, area);
    for (const auto& b : boxes) {
        // "+ Add" affordance — dashed-feel outline chip, no grip, appends a text
        // segment on click.
        if (b.elemIdx == -2) {
            D2D1_ROUNDED_RECT arr = { b.rect, kChipCornerR, kChipCornerR };
            D2D1_COLOR_F addEdge = th.textMuted; addEdge.a *= 0.55f;
            g_dynBrush->SetColor(addEdge);
            g_rt->DrawRoundedRectangle(arr, g_dynBrush, 1.0f);
            auto al = MakeChipLayout(L"+ Add", b.rect.right - b.rect.left, b.rect.bottom - b.rect.top);
            if (al) {
                al->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                al->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                g_dynBrush->SetColor(th.textMuted);
                g_rt->DrawTextLayout({ b.rect.left, b.rect.top }, al.Get(), g_dynBrush);
            }
            continue;
        }

        const Element& e = slide.elements[(size_t)b.elemIdx];
        D2D1_COLOR_F fill, txt;
        SegmentChipColors(e, fill, txt);
        // Dim the chip currently being dragged.
        if (s_dragActive && b.elemIdx == s_dragChip) { fill.a *= 0.4f; txt.a *= 0.5f; }

        // Chip body (fill + recessed-lozenge stroke).
        D2D1_ROUNDED_RECT rr = { b.rect, kChipCornerR, kChipCornerR };
        g_dynBrush->SetColor(fill);
        g_rt->FillRoundedRectangle(rr, g_dynBrush);
        Editor_Field_DrawStroke(b.rect, InspectorFieldVisualState::EnabledSet,
                                false, 1.0f, kChipCornerR);

        // Drag-handle grip: a 2x3 dot grid at the chip's left, signalling that every chip
        // is draggable (reorder lands).
        {
            const float cyc = (b.rect.top + b.rect.bottom) * 0.5f;
            const float gx  = b.rect.left + 9.0f;
            D2D1_COLOR_F grip = txt; grip.a *= 0.55f;
            g_dynBrush->SetColor(grip);
            for (int col = 0; col < 2; ++col)
                for (int row = 0; row < 3; ++row) {
                    const float dx = gx + col * 4.0f;
                    const float dy = cyc - 4.0f + row * 4.0f;
                    g_rt->FillEllipse({ { dx, dy }, 1.3f, 1.3f }, g_dynBrush);
                }
        }

        // Label — vertically centered (paragraph-center within the chip height),
        // offset past the grip gutter.
        const std::wstring label = SegmentChipLabel(e);
        auto layout = MakeChipLayout(label, b.rect.right - b.rect.left - kChipHandleW,
                                            b.rect.bottom - b.rect.top);
        if (layout) {
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            g_dynBrush->SetColor(txt);
            DrawEllipsized(layout.Get(), { b.rect.left + kChipHandleW, b.rect.top }, kChipMaxTextW);
        }

        if (b.elemIdx == selIdx) {
            g_dynBrush->SetColor(th.selection);            // static cyan selection ring
            g_rt->DrawRoundedRectangle(rr, g_dynBrush, 2.0f);
        }
    }

    // Drop indicator — a vertical insertion bar at the slot under the cursor
    // during an active drag.
    if (s_dragActive && s_dropSlot >= 0) {
        std::vector<const ChipBox*> elems;
        for (const auto& b : boxes) if (b.elemIdx >= 0) elems.push_back(&b);
        if (!elems.empty()) {
            float ix, iy0, iy1;
            if (s_dropSlot <= 0) {
                ix = elems.front()->rect.left - 5.0f;
                iy0 = elems.front()->rect.top; iy1 = elems.front()->rect.bottom;
            } else if (s_dropSlot >= (int)elems.size()) {
                ix = elems.back()->rect.right + 5.0f;
                iy0 = elems.back()->rect.top; iy1 = elems.back()->rect.bottom;
            } else {
                const ChipBox* r = elems[(size_t)s_dropSlot];
                ix = r->rect.left - 5.0f; iy0 = r->rect.top; iy1 = r->rect.bottom;
            }
            g_dynBrush->SetColor(th.selection);
            g_rt->FillRectangle({ ix - 1.0f, iy0, ix + 1.0f, iy1 }, g_dynBrush);
        }
    }
    g_rt->PopAxisAlignedClip();
}

// ─── Panel layout ─────────────────────────────────────────────────────────
// One Clay tree, read back by id. Render and hit-test share the result.

struct PanelLayout {
    D2D1_RECT_F previewCaption{}, previewCell{};
    D2D1_RECT_F prev{}, slideLabel{}, next{}, mode{}, addSlide{}, delSlide{};
    D2D1_RECT_F chipArea{};
    bool        hasForm = false, hasText = false, hasFont = false, hasColor = false,
                hasEffect = false, hasToken = false, hasWidth = false;
    D2D1_RECT_F formHeader{}, delItem{};
    D2D1_RECT_F textLabel{}, textField{};
    D2D1_RECT_F fontLabel{}, fontFamily{}, fontSize{}, fontWeight{};
    D2D1_RECT_F colorLabel{}, colorSwatch{};
    D2D1_RECT_F choiceLabel{}, choice{};     // effect, variable or width dropdown
    float contentH = 0.0f, viewportH = 0.0f, scrollY = 0.0f;
};

// Children only differ in size, direction and gap, so one macro covers the tree.
#define CP_GROW     CLAY_SIZING_GROW()
#define CP_FIT      CLAY_SIZING_FIT()
#define CP_FIX(v)   CLAY_SIZING_FIXED(v)
#define CP_BOX(name, w, h) \
    CLAY({ .id = CLAY_ID(name), .layout = { .sizing = { .width = w, .height = h } } })
#define CP_STACK(name, w, h, gap, dir) \
    CLAY({ .id = CLAY_ID(name), .layout = { .sizing = { .width = w, .height = h }, \
           .childGap = (uint16_t)(gap), .layoutDirection = dir } })

PanelLayout BuildPanelLayout(const D2D1_RECT_F& contentR, const Slide& slide) {
    PanelLayout L{};
    const D2D1_RECT_F outer = { contentR.left, contentR.top,
                                contentR.right - ECT::scrollGutter, contentR.bottom };
    const float innerW = (outer.right - outer.left) - 2.0f * ECT::gutter;

    float chipsH = 0.0f;
    for (const auto& b : LayoutChipStrip(slide, { 0.0f, 0.0f, innerW, 0.0f }))
        chipsH = std::max(chipsH, b.rect.bottom);

    if (s_sel.elem >= 0 && s_sel.elem < (int)slide.elements.size()) {
        const ElemType t = slide.elements[(size_t)s_sel.elem].type;
        const bool styled = t == ElemType::Text || t == ElemType::Inline;
        L.hasForm   = true;
        L.hasText   = styled || t == ElemType::Badge;
        L.hasFont   = styled;
        L.hasColor  = styled || t == ElemType::Badge;
        L.hasEffect = styled;
        L.hasToken  = t == ElemType::Variable;
        L.hasWidth  = t == ElemType::Asset || t == ElemType::Space;
    }
    const bool hasChoice = L.hasEffect || L.hasToken || L.hasWidth;

    Editor_Clay_Begin(outer);
    CLAY({ .id = CLAY_ID("cpCol"),
           .layout = { .sizing = { .width = CP_GROW, .height = CP_FIT },
                       .padding = CLAY_PADDING_ALL((uint16_t)ECT::gutter),
                       .childGap = (uint16_t)ECT::sectionGap,
                       .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
        CP_STACK("cpPreview", CP_GROW, CP_FIT, ECT::colGap, CLAY_TOP_TO_BOTTOM) {
            CP_BOX("cpPreviewCaption", CP_GROW, CP_FIX(ECT::captionH)) {}
            CP_BOX("cpPreviewCell",    CP_GROW, CP_FIX(ECT::previewCellH)) {}
        }
        CP_STACK("cpSlideRow", CP_GROW, CP_FIX(ECT::controlH), ECT::colGap, CLAY_LEFT_TO_RIGHT) {
            CP_BOX("cpPrev",       CP_FIX(ECT::controlH),     CP_GROW) {}
            CP_BOX("cpSlideLabel", CP_FIX(ECT::sizeTrackW),   CP_GROW) {}
            CP_BOX("cpNext",       CP_FIX(ECT::controlH),     CP_GROW) {}
            CP_BOX("cpSlideGap",   CP_GROW,                   CP_GROW) {}
            CP_BOX("cpMode",       CP_FIX(ECT::weightTrackW), CP_GROW) {}
            CP_BOX("cpAddSlide",   CP_FIX(ECT::sizeTrackW),   CP_GROW) {}
            CP_BOX("cpDelSlide",   CP_FIX(ECT::weightTrackW), CP_GROW) {}
        }
        CP_BOX("cpContent", CP_GROW, CP_FIX(chipsH)) {}
        if (L.hasForm) {
            CP_STACK("cpForm", CP_GROW, CP_FIT, ECT::rowGap, CLAY_TOP_TO_BOTTOM) {
                CP_STACK("cpHeadRow", CP_GROW, CP_FIX(ECT::controlH), ECT::colGap, CLAY_LEFT_TO_RIGHT) {
                    CP_BOX("cpHeader",  CP_GROW, CP_GROW) {}
                    CP_BOX("cpDelItem", CP_FIX(ECT::weightTrackW), CP_GROW) {}
                }
                if (L.hasText) {
                    CP_STACK("cpTextRow", CP_GROW, CP_FIX(ECT::controlH), ECT::labelGap, CLAY_LEFT_TO_RIGHT) {
                        CP_BOX("cpTextLabel", CP_FIX(ECT::labelTrackW), CP_GROW) {}
                        CP_BOX("cpTextField", CP_GROW, CP_GROW) {}
                    }
                }
                if (L.hasFont) {
                    CP_STACK("cpFontRow", CP_GROW, CP_FIX(ECT::controlH), ECT::labelGap, CLAY_LEFT_TO_RIGHT) {
                        CP_BOX("cpFontLabel", CP_FIX(ECT::labelTrackW), CP_GROW) {}
                        CP_STACK("cpFontCtl", CP_GROW, CP_GROW, ECT::colGap, CLAY_LEFT_TO_RIGHT) {
                            CP_BOX("cpFontFamily", CP_GROW, CP_GROW) {}
                            CP_BOX("cpFontSize",   CP_FIX(ECT::sizeTrackW),   CP_GROW) {}
                            CP_BOX("cpFontWeight", CP_FIX(ECT::weightTrackW), CP_GROW) {}
                        }
                    }
                }
                if (L.hasColor) {
                    CP_STACK("cpColorRow", CP_GROW, CP_FIX(ECT::controlH), ECT::labelGap, CLAY_LEFT_TO_RIGHT) {
                        CP_BOX("cpColorLabel",  CP_FIX(ECT::labelTrackW), CP_GROW) {}
                        CP_BOX("cpColorSwatch", CP_FIX(ECT::controlH),    CP_GROW) {}
                    }
                }
                if (hasChoice) {
                    CP_STACK("cpChoiceRow", CP_GROW, CP_FIX(ECT::controlH), ECT::labelGap, CLAY_LEFT_TO_RIGHT) {
                        CP_BOX("cpChoiceLabel", CP_FIX(ECT::labelTrackW), CP_GROW) {}
                        CP_BOX("cpChoice", CP_FIX(ECT::sizeTrackW + ECT::colGap + ECT::weightTrackW), CP_GROW) {}
                    }
                }
            }
        }
    }
    Editor_Clay_End();

    const D2D1_RECT_F col = Editor_Clay_RectById("cpCol");
    L.contentH  = col.bottom - col.top;
    L.viewportH = contentR.bottom - contentR.top;
    L.scrollY   = std::clamp(s_scrollY, 0.0f, std::max(0.0f, L.contentH - L.viewportH));

    const auto rect = [&](const char* id) {
        D2D1_RECT_F r = Editor_Clay_RectById(id);
        r.top    -= L.scrollY;
        r.bottom -= L.scrollY;
        return r;
    };
    L.previewCaption = rect("cpPreviewCaption");
    L.previewCell    = rect("cpPreviewCell");
    L.prev = rect("cpPrev"); L.slideLabel = rect("cpSlideLabel"); L.next = rect("cpNext");
    L.mode = rect("cpMode"); L.addSlide   = rect("cpAddSlide");   L.delSlide = rect("cpDelSlide");
    L.chipArea = rect("cpContent");
    if (L.hasForm)  { L.formHeader  = rect("cpHeader");      L.delItem     = rect("cpDelItem"); }
    if (L.hasText)  { L.textLabel   = rect("cpTextLabel");   L.textField   = rect("cpTextField"); }
    if (L.hasFont)  { L.fontLabel   = rect("cpFontLabel");   L.fontFamily  = rect("cpFontFamily");
                      L.fontSize    = rect("cpFontSize");    L.fontWeight  = rect("cpFontWeight"); }
    if (L.hasColor) { L.colorLabel  = rect("cpColorLabel");  L.colorSwatch = rect("cpColorSwatch"); }
    if (hasChoice)  { L.choiceLabel = rect("cpChoiceLabel"); L.choice      = rect("cpChoice"); }
    return L;
}

#undef CP_GROW
#undef CP_FIT
#undef CP_FIX
#undef CP_BOX
#undef CP_STACK

int ButtonAt(const PanelLayout& L, D2D1_POINT_2F p) {
    if (PointInRect(p, L.prev))     return BtnPrev;
    if (PointInRect(p, L.next))     return BtnNext;
    if (PointInRect(p, L.addSlide)) return BtnAddSlide;
    if (PointInRect(p, L.delSlide)) return BtnDelSlide;
    if (L.hasForm && PointInRect(p, L.delItem)) return BtnDelItem;
    return BtnNone;
}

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

void RenderForm(const PanelLayout& L, const Element& e) {
    const EditorTheme& th = *g_editorTheme;
    D2D1_COLOR_F muted = th.textMuted;
    muted.a *= 0.85f;
    const auto label = [&](const std::wstring& s, const D2D1_RECT_F& r, const D2D1_COLOR_F& c) {
        auto lay = MakeChipLayout(s, r.right - r.left, r.bottom - r.top);
        if (!lay) return;
        lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        g_dynBrush->SetColor(c);
        DrawEllipsized(lay.Get(), { r.left, r.top }, r.right - r.left);
    };

    label(std::wstring(TypeName(e.type)) + L"  ·  " + SegmentChipLabel(e), L.formHeader, th.textPrimary);
    DrawButton(L.delItem, L"Delete item", true, s_hoverBtn == BtnDelItem);

    if (L.hasText) {
        label(L"Text", L.textLabel, muted);
        DrawTextField(L, e);
    }
    if (L.hasFont) {
        label(L"Font", L.fontLabel, muted);
        DrawEditDropdown(L.fontFamily, e.fontFamily.empty() ? L"Inherit" : e.fontFamily, e.fontFamily.empty());
        DrawEditDropdown(L.fontSize, e.fontSize == 0.0f ? L"Inherit" : Px(e.fontSize), e.fontSize == 0.0f);
        const bool inheritW = e.fontWeight == (DWRITE_FONT_WEIGHT)0;
        DrawEditDropdown(L.fontWeight, inheritW ? L"Inherit" : WeightName(e.fontWeight), inheritW);
    }
    if (L.hasColor) {
        const bool badge = e.type == ElemType::Badge;
        label(badge ? L"Fill" : L"Color", L.colorLabel, muted);
        bool mixed = false;
        for (const auto& c : e.children) mixed |= c.hasTextColor;
        DrawHeaderColorSwatch(L.colorSwatch, badge ? e.style.bg : e.textColor, badge || e.hasTextColor, mixed);
    }
    if (L.hasEffect) {
        label(L"Effect", L.choiceLabel, muted);
        DrawEditDropdown(L.choice, e.effect.type == EffectType::Breathing ? L"Breathing" : L"None", false);
    } else if (L.hasToken) {
        label(L"Value", L.choiceLabel, muted);
        DrawEditDropdown(L.choice, L"@" + e.tokenId, false);
    } else if (L.hasWidth) {
        label(L"Width", L.choiceLabel, muted);
        DrawEditDropdown(L.choice, Px(e.type == ElemType::Asset ? e.assetWidth : e.spaceWidth), false);
    }
}

// Publish the control rects so the interaction tests can click them.
void TraceLayout(const PanelLayout& L, const Slide& slide) {
    if (!Editor_InspectorTraceEnabled()) return;
    static std::wstring s_last;
    std::wstring line = L"[content] layout";
    const auto add = [&line](const wchar_t* name, const D2D1_RECT_F& r) {
        line += std::wstring(L" ") + name + L"=" +
                std::to_wstring((int)((r.left + r.right) * 0.5f)) + L"," +
                std::to_wstring((int)((r.top + r.bottom) * 0.5f));
    };
    add(L"prev", L.prev); add(L"next", L.next); add(L"mode", L.mode);
    add(L"add-slide", L.addSlide); add(L"del-slide", L.delSlide);
    if (L.hasForm)  add(L"del-item", L.delItem);
    if (L.hasText)  add(L"text", L.textField);
    if (L.hasFont)  { add(L"size", L.fontSize); add(L"weight", L.fontWeight); }
    if (L.hasColor) add(L"color", L.colorSwatch);
    if (L.hasEffect || L.hasToken || L.hasWidth) add(L"choice", L.choice);
    for (const auto& b : LayoutChipStrip(slide, L.chipArea))
        add(b.elemIdx == -2 ? L"add" : (L"chip" + std::to_wstring(b.elemIdx)).c_str(), b.rect);
    line += L"\n";
    if (line == s_last) return;
    s_last = line;
    Editor_InspectorTrace(line.c_str());
}

void RenderPanel(const D2D1_RECT_F& contentR, const Zone& zone) {
    g_rt->PushAxisAlignedClip(contentR, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const EditorTheme& th = *g_editorTheme;
    const Slide* slide = &PanelSlide(zone);

    PanelLayout L = BuildPanelLayout(contentR, *slide);
    if (s_revealForm) {
        s_revealForm = false;
        if (L.hasForm && L.contentH > L.viewportH) {
            s_scrollY = L.contentH - L.viewportH;
            L = BuildPanelLayout(contentR, *slide);
        }
    }
    s_scrollY = L.scrollY;
    TraceLayout(L, *slide);

    D2D1_COLOR_F caption = th.textMuted;
    caption.a *= 0.85f;
    g_dynBrush->SetColor(caption);
    g_rt->DrawText(L"PREVIEW", 7, g_fmtInspectorVal, L.previewCaption, g_dynBrush);
    const D2D1_ROUNDED_RECT cell = { L.previewCell, EditorRadius::md, EditorRadius::md };
    g_dynBrush->SetColor(D2D1::ColorF(0.051f, 0.059f, 0.078f, 1.0f));   // broadcast background
    g_rt->FillRoundedRectangle(cell, g_dynBrush);
    D2D1_COLOR_F edge = th.textMuted;
    edge.a *= 0.18f;
    g_dynBrush->SetColor(edge);
    g_rt->DrawRoundedRectangle(cell, g_dynBrush, 1.0f);
    if (!slide->elements.empty())
        RenderSlideInto(zone, *slide, { L.previewCell.left + EditorSpacing::s16, L.previewCell.top + EditorSpacing::s8,
                                        L.previewCell.right - EditorSpacing::s16, L.previewCell.bottom - EditorSpacing::s8 });

    const int count = SlideCount(zone), at = SlideOrdinal(zone);
    DrawButton(L.prev, L"‹", at > 0, s_hoverBtn == BtnPrev);
    DrawButton(L.next, L"›", at + 1 < count, s_hoverBtn == BtnNext);
    const std::wstring where = count ? std::to_wstring(at + 1) + L" of " + std::to_wstring(count)
                                     : std::wstring(L"No slides");
    if (auto lay = MakeChipLayout(where, L.slideLabel.right - L.slideLabel.left, L.slideLabel.bottom - L.slideLabel.top)) {
        lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        g_dynBrush->SetColor(th.textPrimary);
        g_rt->DrawTextLayout({ L.slideLabel.left, L.slideLabel.top }, lay.Get(), g_dynBrush);
    }
    DrawEditDropdown(L.mode, slide->mode == ItemMode::Static ? L"Still" : L"Scrolling", count == 0);
    DrawButton(L.addSlide, L"+ Slide", true, s_hoverBtn == BtnAddSlide);
    DrawButton(L.delSlide, L"Delete slide", count > 0, s_hoverBtn == BtnDelSlide);

    RenderChipStrip(*slide, L.chipArea, s_sel.elem);
    if (L.hasForm) RenderForm(L, slide->elements[(size_t)s_sel.elem]);

    if (L.contentH > L.viewportH + 0.5f) {
        Scrollbar::Params sp;
        sp.panelRect = contentR; sp.contentH = L.contentH; sp.scrollY = L.scrollY;
        Scrollbar::Draw(Scrollbar::Compute(sp), sp, s_scrollHover, s_scrollDrag.active);
    }

        // Drag ghost — a floating, elevated copy of the held chip tracking the
        // cursor (drawn last, outside the chip-area clip, so it floats freely).
        if (s_dragActive && s_dragChip >= 0 && s_dragChip < (int)slide->elements.size()) {
            const EditorTheme& th = *g_editorTheme;
            const Element& e = slide->elements[(size_t)s_dragChip];
            D2D1_COLOR_F fill, txt; SegmentChipColors(e, fill, txt);
            const float gx = s_dragCurX - s_dragGrabDX;
            const float gy = s_dragCurY - s_dragGrabDY;
            const D2D1_RECT_F gr = { gx, gy, gx + s_dragChipW, gy + s_dragChipH };
            // Breathe — one opacity factor `ga` modulates the WHOLE ghost so it
            // fades in and out of transparency on a cosine.
            const float u  = 0.5f * (1.0f + std::cos((float)g_animTime * kGhostPulseRate));
            const float ga = kGhostPulseAlphaMin + u * (kGhostPulseAlphaMax - kGhostPulseAlphaMin);
            // Soft drop shadow for elevation.
            D2D1_ROUNDED_RECT sh = { { gr.left + 1.0f, gr.top + 3.0f, gr.right + 1.0f, gr.bottom + 3.0f },
                                     kChipCornerR, kChipCornerR };
            g_dynBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.35f * ga));
            g_rt->FillRoundedRectangle(sh, g_dynBrush);
            // Body.
            D2D1_ROUNDED_RECT rr = { gr, kChipCornerR, kChipCornerR };
            D2D1_COLOR_F body = fill; body.a = std::min(1.0f, fill.a + 0.55f) * ga;
            g_dynBrush->SetColor(body);
            g_rt->FillRoundedRectangle(rr, g_dynBrush);
            // Ring (static, fades with the chip).
            D2D1_COLOR_F ring = th.selection; ring.a *= ga;
            g_dynBrush->SetColor(ring);
            g_rt->DrawRoundedRectangle(rr, g_dynBrush, 1.5f);
            // Label (fades with the chip).
            auto layout = MakeChipLayout(SegmentChipLabel(e), s_dragChipW - kChipHandleW, s_dragChipH);
            if (layout) {
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                D2D1_COLOR_F tcol = txt; tcol.a *= ga;
                g_dynBrush->SetColor(tcol);
                g_rt->DrawTextLayout({ gr.left + kChipHandleW, gr.top }, layout.Get(), g_dynBrush);
            }
        }
    g_rt->PopAxisAlignedClip();
}

// ─── Popups ───────────────────────────────────────────────────────────────

D2D1_RECT_F AnchorToDock(const D2D1_RECT_F& r) {
    const float x = EditorSemantic::marginEdge;
    const float y = EditorSize::titlebarHeight + EditorSemantic::marginEdge;
    return { r.left + x, r.top + y, r.right + x, r.bottom + y };
}

PopupItem Choice(const std::wstring& label, int cmd, bool checked) {
    PopupItem it;
    it.label   = label;
    it.cmd     = cmd;
    it.checked = checked;
    return it;
}

// `pick` receives the chosen command minus one, i.e. a zero-based index.
void ShowMenu(const D2D1_RECT_F& anchor, std::vector<PopupItem> items, std::function<void(int)> pick) {
    HWND dock = Editor_DockWindow_GetHwnd();
    if (!dock || Editor_Popup_IsActive()) return;
    Editor_ShowPopup(dock, AnchorToDock(anchor), PopupAnchor::BelowRect, std::move(items),
                     [pick](int cmd) { if (cmd > 0) pick(cmd - 1); InvalidateDock(); });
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
    if (inherit) out.push_back({ L"Inherit", 0.0f });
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
    HWND dock = Editor_DockWindow_GetHwnd();
    if (!dock || !el || s_colorActive) return;
    BackUpOnce();   // the live preview writes to the element before any commit
    const bool badge = el->type == ElemType::Badge;
    s_colorBefore = *el;
    s_colorActive = true;
    Editor_ColorPicker_Show(dock, AnchorToDock(anchor), badge ? el->style.bg : el->textColor,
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
    of.hwndOwner       = Editor_DockWindow_GetHwnd();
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

void OpenAddMenu(const D2D1_RECT_F& anchor) {
    std::vector<std::function<void()>> actions;
    std::vector<PopupItem> items;
    const auto add = [&](std::vector<PopupItem>& to, const std::wstring& label, std::function<void()> f) {
        actions.push_back(std::move(f));
        to.push_back(Choice(label, (int)actions.size(), false));
    };
    const auto submenu = [](const wchar_t* label) {
        PopupItem it;
        it.kind  = PopupItemKind::Submenu;
        it.label = label;
        return it;
    };

    add(items, L"Text", [] { AddElement(MakeText(L"text")); });
    PopupItem badges = submenu(L"Badge");
    for (const auto& entry : g_badgeStyles) {
        Element e{};
        e.type      = ElemType::Badge;
        e.badgeType = entry.first;
        e.style     = entry.second;
        e.text      = L"NEW";
        add(badges.submenu, entry.first, [e] { AddElement(e); });
    }
    if (!badges.submenu.empty()) items.push_back(std::move(badges));
    PopupItem vars = submenu(L"Variable");
    for (const auto& t : VariableTokens()) {
        Element e{};
        e.type    = ElemType::Variable;
        e.tokenId = t;
        add(vars.submenu, L"@" + t, [e] { AddElement(e); });
    }
    if (!vars.submenu.empty()) items.push_back(std::move(vars));
    add(items, L"Image…", [] { AddImage(); });
    add(items, L"Space", [] {
        Element e{};
        e.type       = ElemType::Space;
        e.spaceWidth = EditorSpacing::s24;
        AddElement(std::move(e));
    });
    ShowMenu(anchor, std::move(items), [actions](int i) { if (i < (int)actions.size()) actions[(size_t)i](); });
}

void OpenModeMenu(const D2D1_RECT_F& anchor) {
    const Slide* s = EditedSlide();
    if (!s) return;
    const bool still = s->mode == ItemMode::Static;
    ShowMenu(anchor, { Choice(L"Scrolling", 1, !still), Choice(L"Still", 2, still) }, [still](int i) {
        if ((i == 1) == still) return;
        Edit(L"mode", [&](Zone&) {
            if (Slide* sl = EditedSlide()) sl->mode = i == 1 ? ItemMode::Static : ItemMode::Ticker;
        });
    });
}

bool FileMtime(const std::wstring& path, FILETIME& out) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return false;
    out = d.ftLastWriteTime;
    return true;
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
    s_hoverBtn = BtnNone;
}

}  // namespace

// ─── Session lifecycle ────────────────────────────────────────────────────

bool Editor_ContentPanel_AttachToDock(const std::wstring& zoneId) {
    const Zone* z = FindZoneById(zoneId);
    if (!z) return false;

    // Bind to the content zone the same way the runtime does: an explicit id
    // match first, then the role.
    int idx = -1;
    for (size_t i = 0; i < g_contentZones.size() && idx < 0; ++i) {
        const Zone& c = g_contentZones[i];
        if (!z->id.empty() && c.id == z->id && c.id != c.role) idx = (int)i;
    }
    for (size_t i = 0; i < g_contentZones.size() && idx < 0; ++i)
        if (g_contentZones[i].role == z->role) idx = (int)i;

    ResetSession();
    Content_PauseWorker();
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
    s_attached = true;
    return true;
}

void Editor_ContentPanel_DetachFromDock() {
    if (!s_attached) return;
    s_attached = false;
    ResetSession();
    const Zone* z = EditedZone();
    if (s_freshZone && z && z->groups.empty()) g_contentZones.erase(g_contentZones.begin() + s_zoneIdx);
    s_zoneId.clear();
    s_zoneSnapshot = Zone{};
    s_zoneIdx      = -1;
    Content_ResumeWorker();
}

bool ContentPanel_CommitEdits() {
    if (!s_dirty) return true;
    HWND dock = Editor_DockWindow_GetHwnd();

    FILETIME now = {};
    if (FileMtime(g_contentPath, now) && CompareFileTime(&now, &s_openedMtime) != 0 &&
        MessageBoxW(dock, L"The content file was changed by another program while you were editing.\n\n"
                          L"Replace it with your version? The other version is kept as content.scl.bak.",
                    L"Glazeline", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES)
        return false;

    if (Zone* z = EditedZone()) {
        PruneEmpty(*z);
        ClampSlide(*z);
        ClearSelection();
    }
    if (!Content_Save(g_contentPath.c_str(), g_contentZones)) {
        AfterChange(L"save-failed");
        MessageBoxW(dock, (L"Couldn't save your changes to\n" + g_contentPath +
                           L"\n\nCheck that the file isn't read-only or open in another program, then try again.").c_str(),
                    L"Glazeline", MB_ICONERROR);
        return false;
    }
    ApplyFullLayoutPipeline();
    s_dirty = false;
    TraceEdit(L"saved");
    return true;
}

// Runs from an input handler, never inside BeginDraw.
void ContentPanel_RollbackEdits() {
    Zone* z = EditedZone();
    if (!s_dirty || !s_haveBackup || !z) return;
    *z = s_backup;
    s_dirty = false;
    ApplyFullLayoutPipeline();
    TraceEdit(L"rolled-back");
}

bool Editor_ContentPanel_IsAttached() { return s_attached; }

bool Editor_ContentPanel_HasUnsavedChanges() { return s_attached && s_dirty; }

bool Editor_ContentPanel_IsDragging() {
    return s_attached && (s_dragChip >= 0 || s_scrollDrag.active || s_textDrag);
}

void Editor_ContentPanel_CancelDrag() {
    s_dragChip = s_dropSlot = -1;
    s_dragActive = s_textDrag = false;
    Scrollbar::EndDrag(s_scrollDrag);
}

void Editor_ContentPanel_TestCommand_Undo() { if (s_attached) Undo(); }
void Editor_ContentPanel_TestCommand_Redo() { if (s_attached) Redo(); }

void Editor_ContentPanel_RenderInto(D2D1_RECT_F contentRect) {
    if (!s_attached || !g_rt || !g_dynBrush) return;
    if (const Zone* z = FindZoneById(s_zoneId)) {
        s_zoneSnapshot = *z;
    } else if (s_zoneSnapshot.id.empty()) {
        s_deferredClose = true;   // closing re-runs layout, which isn't allowed while drawing
        return;
    }
    RenderPanel(contentRect, s_zoneSnapshot);
}

bool Editor_ContentPanel_ConsumeDeferredDockClose() {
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

// Keeps the dock's animation timer running while something on it moves.
bool Editor_ContentPanel_HasLiveTimeVaryingEffect() {
    if (!s_attached) return false;
    if (s_dragChip >= 0 || s_sel.text) return true;
    const Zone* z = FindZoneById(s_zoneId);
    if (!z) return false;
    for (const auto& e : PanelSlide(*z).elements) {
        if (e.effect.type != EffectType::None) return true;
        for (const auto& c : e.children) if (c.effect.type != EffectType::None) return true;
    }
    return false;
}

// ─── Keyboard ─────────────────────────────────────────────────────────────
// The dock claims Esc (cancel) and Enter (save) before forwarding keys.

bool Editor_ContentPanel_OnKeyDown(HWND hwnd, WPARAM key) {
    if (!s_attached) return false;
    const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;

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
    if (!s_sel.text || !ElementAt(s_sel.elem) || ch < 0x20 || ch == 0x7F) return true;
    if (IS_HIGH_SURROGATE(ch)) { s_high = ch; return true; }
    if (IS_LOW_SURROGATE(ch)) {
        if (high) InsertText({ high, ch });
        return true;
    }
    InsertText({ ch });
    return true;
}

// ─── Mouse (content-local coordinates) ────────────────────────────────────

bool Editor_ContentPanel_OnLButtonDown(HWND, LPARAM lParam, float winW, float winH) {
    if (!s_attached) return false;
    const D2D1_POINT_2F p = { (float)(short)LOWORD(lParam), (float)(short)HIWORD(lParam) };
    const Zone* z = FindZoneById(s_zoneId);
    if (!z) return true;
    const Slide& slide = PanelSlide(*z);
    const D2D1_RECT_F contentR = { 0.0f, 0.0f, winW, winH };
    const PanelLayout L = BuildPanelLayout(contentR, slide);

    if (L.contentH > L.viewportH + 0.5f) {
        Scrollbar::Params sp;
        sp.panelRect = contentR; sp.contentH = L.contentH; sp.scrollY = L.scrollY;
        const Scrollbar::Geometry g = Scrollbar::Compute(sp);
        if (Scrollbar::HitThumb(g, p.x, p.y)) {
            Scrollbar::BeginDrag(s_scrollDrag, g, p.y, L.scrollY);
            return true;
        }
        if (const int page = Scrollbar::HitTrackPage(g, p.x, p.y)) {
            s_scrollY = std::clamp(L.scrollY + (float)page * Scrollbar::PageStep(g), 0.0f, L.contentH - L.viewportH);
            return true;
        }
    }

    switch (ButtonAt(L, p)) {
        case BtnPrev:     StepSlide(-1);             return true;
        case BtnNext:     StepSlide(+1);             return true;
        case BtnAddSlide: AddSlide();                return true;
        case BtnDelSlide: DeleteSlide();             return true;
        case BtnDelItem:  DeleteElement(s_sel.elem); return true;
        default: break;
    }
    if (PointInRect(p, L.mode)) { OpenModeMenu(L.mode); return true; }

    if (const Element* e = L.hasForm ? ElementAt(s_sel.elem) : nullptr) {
        if (PointInRect(p, L.textField)) {
            const bool extend = s_sel.text && (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            s_sel.text = s_textDrag = true;
            MoveCaret(CaretFromPoint(L, *e, p.x), extend);
            return true;
        }
        if (PointInRect(p, L.fontFamily)) {
            ShowChoices<std::wstring>(L.fontFamily, L"family",
                { { L"Inherit", L"" }, { L"Geist", L"Geist" }, { L"Geist Mono", L"Geist Mono" } },
                e->fontFamily, [](Element& el, const std::wstring& f) { el.fontFamily = f; });
            return true;
        }
        if (PointInRect(p, L.fontSize)) {
            ShowChoices<float>(L.fontSize, L"size", PixelOptions({ 14, 18, 22, 26, 32, 40, 48, 64 }, e->fontSize, true),
                e->fontSize, [](Element& el, const float& s) { el.fontSize = s; });
            return true;
        }
        if (PointInRect(p, L.fontWeight)) {
            Options<DWRITE_FONT_WEIGHT> opts = { { L"Inherit", (DWRITE_FONT_WEIGHT)0 } };
            for (DWRITE_FONT_WEIGHT w : { DWRITE_FONT_WEIGHT_LIGHT, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_MEDIUM,
                                          DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_WEIGHT_BLACK })
                opts.push_back({ WeightName(w), w });
            ShowChoices<DWRITE_FONT_WEIGHT>(L.fontWeight, L"weight", opts, e->fontWeight,
                [](Element& el, const DWRITE_FONT_WEIGHT& w) { el.fontWeight = w; });
            return true;
        }
        if (PointInRect(p, L.colorSwatch)) { OpenColor(L.colorSwatch); return true; }
        if (PointInRect(p, L.choice))      { OpenChoice(L, *e);        return true; }
    }

    for (const auto& b : LayoutChipStrip(slide, L.chipArea)) {
        if (!PointInRect(p, b.rect)) continue;
        if (b.elemIdx == -2) { OpenAddMenu(b.rect); return true; }
        s_dragChip   = b.elemIdx;
        s_dragActive = false;
        s_dropSlot   = -1;
        s_dragStartX = s_dragCurX = p.x;
        s_dragStartY = s_dragCurY = p.y;
        s_dragGrabDX = p.x - b.rect.left;
        s_dragGrabDY = p.y - b.rect.top;
        s_dragChipW  = b.rect.right - b.rect.left;
        s_dragChipH  = b.rect.bottom - b.rect.top;
        return true;
    }
    if (p.y < L.chipArea.bottom) ClearSelection();   // empty space above the form
    return true;
}

bool Editor_ContentPanel_OnLButtonUp(HWND, LPARAM, float, float) {
    if (!s_attached) return false;
    if (s_textDrag)          { s_textDrag = false; return true; }
    if (s_scrollDrag.active) { Scrollbar::EndDrag(s_scrollDrag); return true; }
    if (s_dragChip < 0) return false;

    const int  from  = s_dragChip, slot = s_dropSlot;
    const bool moved = s_dragActive && slot >= 0;
    Editor_ContentPanel_CancelDrag();
    // Removing the dragged chip shifts every later slot left by one.
    const int to = slot > from ? slot - 1 : slot;
    if (moved && to != from) MoveElement(from, to);
    else                     SelectElement(from);
    return true;
}

bool Editor_ContentPanel_OnMouseMove(HWND, LPARAM lParam, float winW, float winH) {
    if (!s_attached) return false;
    const D2D1_POINT_2F p = { (float)(short)LOWORD(lParam), (float)(short)HIWORD(lParam) };
    const Zone* z = FindZoneById(s_zoneId);
    if (!z) return false;
    const Slide& slide = PanelSlide(*z);
    const D2D1_RECT_F contentR = { 0.0f, 0.0f, winW, winH };
    const PanelLayout L = BuildPanelLayout(contentR, slide);

    if (s_textDrag) {
        if (const Element* e = ElementAt(s_sel.elem)) MoveCaret(CaretFromPoint(L, *e, p.x), true);
        return true;
    }
    if (s_scrollDrag.active) {
        s_scrollY = std::clamp(Scrollbar::UpdateDrag(s_scrollDrag, p.y), 0.0f, std::max(0.0f, L.contentH - L.viewportH));
        return true;
    }
    if (s_dragChip < 0) {
        bool overThumb = false;
        if (L.contentH > L.viewportH + 0.5f) {
            Scrollbar::Params sp;
            sp.panelRect = contentR; sp.contentH = L.contentH; sp.scrollY = L.scrollY;
            overThumb = Scrollbar::HitThumb(Scrollbar::Compute(sp), p.x, p.y);
        }
        const int  btn     = ButtonAt(L, p);
        const bool changed = overThumb != s_scrollHover || btn != s_hoverBtn;
        s_scrollHover = overThumb;
        s_hoverBtn    = btn;
        return changed;
    }

    s_dragCurX = p.x;
    s_dragCurY = p.y;
    if (!s_dragActive) {
        const float dx = p.x - s_dragStartX, dy = p.y - s_dragStartY;
        if (dx * dx + dy * dy < kDragThresholdSq) return false;
        s_dragActive = true;
    }
    // Nearest chip wins; insert before or after it by which half the cursor is in.
    float best = FLT_MAX;
    for (const auto& b : LayoutChipStrip(slide, L.chipArea)) {
        if (b.elemIdx < 0) continue;
        const float cx = (b.rect.left + b.rect.right) * 0.5f, cy = (b.rect.top + b.rect.bottom) * 0.5f;
        const float d  = (p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy);
        if (d < best) {
            best = d;
            s_dropSlot = p.x < cx ? b.elemIdx : b.elemIdx + 1;
        }
    }
    return true;
}

bool Editor_ContentPanel_OnMouseWheel(HWND, WPARAM wParam) {
    if (!s_attached) return false;
    s_scrollY = std::max(0.0f, s_scrollY - (float)GET_WHEEL_DELTA_WPARAM(wParam) * kWheelPxPerDelta);
    return true;   // the upper bound is clamped on the next paint
}
