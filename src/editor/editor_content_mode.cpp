// Content mode. See editor_content_mode.h.
#include "editor_content_mode.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <string>
#include <vector>

#include "../app_config.h"
#include "../content/content_save.h"
#include "../scene_types.h"
#include "editor_chrome.h"
#include "editor_content_panel.h"
#include "editor_design_system.h"
#include "editor_font_picker.h"
#include "editor_input.h"
#include "editor_inspector.h"
#include "editor_inspector_pickers.h"
#include "editor_modal.h"
#include "editor_overlay.h"
#include "editor_persist.h"
#include "editor_popup.h"
#include "editor_shell.h"
#include "editor_surface.h"
#include "editor_theme.h"

extern std::vector<Zone> g_zones;
extern std::atomic<bool> g_contentWorkerPaused;
extern std::atomic<bool> g_contentRecheck;
extern std::condition_variable g_workerCv;
extern bool Editor_InspectorTraceEnabled();
extern void Editor_InspectorTrace(const wchar_t* line);

EditorView g_editorView = EditorView::Design;

namespace {

std::wstring s_zoneId;          // the zone shown, for the trace
bool         s_captured = false; // we hold mouse capture for a panel drag
bool         s_held     = false; // reloads of the content file are on hold for unsaved edits

void TraceMode(const wchar_t* mode) {
    if (!Editor_InspectorTraceEnabled()) return;
    wchar_t tb[160];
    swprintf_s(tb, L"[editor] mode=%ls zone=\"%ls\"\n", mode, s_zoneId.c_str());
    Editor_InspectorTrace(tb);
}

void TraceContent(const wchar_t* line) {
    if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(line);
}

// The zone to show: the selected zone, else the first zone with content, else the first
// zone. Empty when the layout has none.
std::wstring PickZone() {
    if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size()) return {};
    const DisplayProfile& p = g_cfg.profiles[(size_t)g_activeProfileIdx];
    auto leaf = [&](int i) -> const LayoutDebugRect* {
        if (i < 0 || i >= (int)p.debugRects.size()) return nullptr;
        const LayoutDebugRect& d = p.debugRects[(size_t)i];
        return (d.isContainer || d.zoneId.empty()) ? nullptr : &d;
    };
    if (g_editorChromeSel == EditorChromeSel::None)
        if (const LayoutDebugRect* d = leaf(g_editorSelectIdx)) return d->zoneId;
    for (int i = 0; i < (int)p.debugRects.size(); ++i)
        if (const LayoutDebugRect* d = leaf(i))
            if (Editor_ContentPanel_ZoneHasContent(d->zoneId)) return d->zoneId;
    for (int i = 0; i < (int)p.debugRects.size(); ++i)
        if (const LayoutDebugRect* d = leaf(i)) return d->zoneId;
    return {};
}

void Close(HWND hwnd) {
    if (s_captured) { s_captured = false; ReleaseCapture(); }
    Editor_ContentPanel_Detach();
    g_editorView = EditorView::Design;
    TraceMode(L"Design");
    s_zoneId.clear();
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Something else owns input right now (a modal, menu or picker over the window).
bool OverlayOwnsInput() {
    return Editor_Modal_IsActive() || Editor_Popup_IsActive() ||
           Editor_ColorPicker_IsActive() || Editor_FontPicker_IsActive();
}

float ClientW(HWND hwnd) { RECT r; GetClientRect(hwnd, &r); return (float)(r.right - r.left); }
float ClientH(HWND hwnd) { RECT r; GetClientRect(hwnd, &r); return (float)(r.bottom - r.top); }

}  // namespace

bool Editor_ContentMode_Enter(HWND hwnd) {
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    if (Editor_ContentMode_IsActive()) return true;
    Editor_Inspector_FlushOnFocusChange(hwnd);
    const std::wstring zoneId = PickZone();
    if (zoneId.empty() || !Editor_ContentPanel_Attach(zoneId)) return false;
    Editor_ContentPanel_SetHost(hwnd);
    s_zoneId = zoneId;
    g_editorView = EditorView::Content;
    TraceMode(L"Content");
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

namespace {

// Settle everything changed in Content mode (content edits, and Timing's changes to the
// layout), then run `next`: at once when there are none, else after Save / Don't save (not
// on Cancel, nor when saving fails). One prompt covers both.
void AskThen(HWND hwnd, std::function<void()> next) {
    const bool content = Editor_ContentPanel_HasUnsavedChanges();
    const bool timing  = Editor_ContentPanel_TimingChanged();
    if (!content && !timing) { next(); return; }
    const EditorTheme& th = *g_editorTheme;
    const wchar_t* what = content && timing ? L"Your content and Timing changes are not saved yet."
                        : content           ? L"Your content changes are not saved yet."
                                            : L"Your Timing changes are not saved yet.";
    std::vector<ModalBodyLine> body = { { what, th.textMuted, false } };
    if (timing)
        body.push_back({ L"Timing is saved with the layout.", th.textMuted, false });
    // Every pill fires at once (no close tween): saving and discarding re-run layout, which
    // must not happen inside a paint.
    std::vector<ModalPill> pills = {
        { L"Save",       true,  false },
        { L"Don't save", false, false },
        { L"Cancel",     false, false },
    };
    TraceContent(content && timing ? L"[content] leave-prompt content=1 timing=1\n"
                 : content         ? L"[content] leave-prompt content=1 timing=0\n"
                                   : L"[content] leave-prompt content=0 timing=1\n");
    Editor_ShowModal_Generic(hwnd, L"Save changes?", std::move(body), std::move(pills),
                             0, 2, [hwnd, next](int choice) {
        if (choice == 0) {
            if (!ContentPanel_CommitEdits()) return;   // not written: stay, edits kept
            if (Editor_ContentPanel_TimingChanged()) {
                Editor_DispatchMenuCmd(hwnd, 9);       // the layout's Save (reports a failure)
                if (Persist_IsProfileDirty(g_activeProfileIdx)) return;   // not written: stay
            }
        } else if (choice == 1) {
            ContentPanel_RollbackEdits();              // the content and Timing
        } else {
            return;
        }
        next();
    });
}

// File > Discard changes. Cancel has the focus, so a reflexive Enter keeps the edits.
void AskDiscard(HWND hwnd) {
    if (!Editor_ContentPanel_HasSessionChanges()) return;
    const EditorTheme& th = *g_editorTheme;
    std::vector<ModalBodyLine> body = {
        { L"Your edits since the last save will be lost.", th.textMuted, false },
    };
    // No close tween: discarding re-runs layout, which must not happen inside a paint.
    std::vector<ModalPill> pills = {
        { L"Discard", true,  false },
        { L"Cancel",  false, false },
    };
    Editor_ShowModal_Generic(hwnd, L"Discard changes?", std::move(body), std::move(pills),
                             1, 1, [hwnd](int choice) {
        if (choice != 0) return;
        Editor_ContentPanel_DiscardEdits();
        InvalidateRect(hwnd, nullptr, FALSE);
    });
}

}  // namespace

void Editor_ContentMode_Leave(HWND hwnd, std::function<void()> then) {
    if (!Editor_ContentMode_IsActive()) { if (then) then(); return; }
    Editor_ContentPanel_CommitTiming();   // typed Timing first, so the prompt covers it
    AskThen(hwnd, [hwnd, then] {
        Close(hwnd);
        if (then) then();
    });
}

void Editor_ContentMode_SwitchZone(HWND hwnd, const std::wstring& zoneId) {
    if (!Editor_ContentMode_IsActive() || zoneId == s_zoneId) return;
    Editor_ContentPanel_CommitTiming();
    AskThen(hwnd, [hwnd, zoneId] {
        Editor_ContentPanel_Detach();
        if (!Editor_ContentPanel_Attach(zoneId)) {   // gone meanwhile: leave the mode
            Close(hwnd);
            return;
        }
        Editor_ContentPanel_SetHost(hwnd);
        s_zoneId = zoneId;
        TraceMode(L"Content");
        InvalidateRect(hwnd, nullptr, FALSE);
    });
}

void Editor_ContentMode_OpenMotion(HWND hwnd, const std::wstring& zoneId) {
    Editor_ContentMode_Leave(hwnd, [hwnd, zoneId] {
        if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size()) return;
        const auto& dr = g_cfg.profiles[(size_t)g_activeProfileIdx].debugRects;
        for (int i = 0; i < (int)dr.size(); ++i) {
            if (dr[(size_t)i].isContainer || dr[(size_t)i].zoneId != zoneId) continue;
            g_editorChromeSel = EditorChromeSel::None;
            g_editorSelectIdx = g_selectedRectIdx = i;
            g_editorSelectT   = 1.0f;
            break;
        }
        Editor_Inspector_RevealSection(InspectorSectionKeys::kBehavior);
        InvalidateRect(hwnd, nullptr, FALSE);
    });
}

bool Editor_ContentMode_OnCommand(HWND hwnd, int cmd) {
    if (!Editor_ContentMode_IsActive()) return false;
    Editor_ContentPanel_CommitTiming();   // typed Timing first, so a save includes it
    switch (cmd) {
        case 9:   // Save: the content, then the layout when Timing (or Design) changed it
            if (!ContentPanel_CommitEdits()) return true;
            return !Persist_IsProfileDirty(g_activeProfileIdx);   // false: the layout's Save runs next
        case kCmdContentDiscard: AskDiscard(hwnd);   return true;
        case 12: Editor_ContentPanel_Undo();          return true;
        case 13: Editor_ContentPanel_Redo();          return true;
        case 32: Editor_ContentPanel_DeleteSelected(); return true;  // Delete
        case 40: ContentPanel_CommitEdits();          return false;   // Save all: the layouts too
        case 8:  // Close editor: leave Content mode first (asking if needed), then close.
            Editor_ContentMode_Leave(hwnd, [hwnd] { Editor_DispatchMenuCmd(hwnd, 8); });
            return true;
        default: return false;
    }
}

void Editor_ContentMode_Drop(HWND hwnd) {
    if (!Editor_ContentMode_IsActive()) return;
    ContentPanel_RollbackContent();   // Timing changes stay as unsaved layout changes
    Close(hwnd);
}

void Editor_ContentMode_TraceFileMenu() {
    if (!Editor_InspectorTraceEnabled() || !Editor_ContentMode_IsActive()) return;
    wchar_t tb[96];
    swprintf_s(tb, L"[content] file-menu discard=%d\n", Editor_ContentPanel_HasSessionChanges() ? 1 : 0);
    Editor_InspectorTrace(tb);
}

// Runs at frame start, outside any paint.
void Editor_ContentMode_BeforeReload() {
    if (!Editor_ContentPanel_IsAttached()) { s_held = false; return; }   // closing resumed them
    const bool hold   = Editor_ContentPanel_HoldsReloads();
    const bool paused = g_contentWorkerPaused.load(std::memory_order_acquire);
    if (hold && !paused) Content_PauseWorker();
    if (!hold && paused) Content_ResumeWorker();
    if (hold == s_held) return;
    s_held = hold;
    // Edits saved or discarded: if the file changed meanwhile, read it again, even if the
    // reader already saw that file time before it was held.
    if (!hold && Editor_ContentPanel_FileChangedSinceLoad()) {
        g_contentRecheck.store(true, std::memory_order_release);
        g_workerCv.notify_all();
    }
    TraceContent(hold ? L"[content] reloads=held\n" : L"[content] reloads=live\n");
}

void Editor_ContentMode_AfterReload() {
    Editor_ContentPanel_ContentReloaded();   // no-op without an open session
}

D2D1_RECT_F Editor_ContentMode_HostRect(float winW, float winH) {
    const EditorShell s = Editor_ResolveShell(winW, winH);
    return { s.toolRowSlot.left, s.toolRowSlot.top, s.interior.right, s.interior.bottom };
}

namespace {

// The three columns: the left panel's slot, the middle (tool row and canvas), the
// inspector's slot. Each column keeps its own single gutter.
void SetColumns(float winW, float winH) {
    const EditorShell s = Editor_ResolveShell(winW, winH);
    Editor_ContentPanel_SetColumns(s.leftPanelSlot, Editor_ContentMode_HostRect(winW, winH),
                                   s.inspectorSlot);
}

// Where the edited zone sits on the canvas.
bool ZoneRect(const std::wstring& id, D2D1_RECT_F& r) {
    for (const Zone& z : g_zones)
        if (z.id == id) { r = { z.x, z.y, z.x + z.width, z.y + z.height }; return true; }
    return false;
}

// One axis of the strip's placement in its band: centered when the canvas is smaller; else
// the zone centered, or its start at the band's start when the zone is the bigger one (a
// ticker's text starts at the zone's left), kept inside the canvas.
float CanvasOffset(float bandLen, float canvasLen, float zoneLo, float zoneHi) {
    if (canvasLen <= bandLen) return -(bandLen - canvasLen) * 0.5f;
    const float want = (zoneHi - zoneLo >= bandLen) ? zoneLo : (zoneLo + zoneHi) * 0.5f - bandLen * 0.5f;
    return std::clamp(want, 0.0f, canvasLen - bandLen);
}

}  // namespace

bool Editor_ContentMode_RenderBackdrop(float winW, float winH, float fade, float canvasW,
                                       float canvasH, D2D1_RECT_F& stripClip,
                                       D2D1_POINT_2F& canvasOrigin) {
    if (!Editor_ContentMode_IsActive() || !g_editorTheme) return false;
    SetColumns(winW, winH);
    D2D1_RECT_F strip{};
    const D2D1_RECT_F clip = Editor_ContentPanel_RenderBackdrop(fade, &strip);
    if (clip.right <= clip.left || clip.bottom <= clip.top) return false;
    D2D1_RECT_F zr{};
    if (!ZoneRect(s_zoneId, zr)) return false;
    stripClip    = clip;
    canvasOrigin = { strip.left - CanvasOffset(strip.right - strip.left, canvasW, zr.left, zr.right),
                     strip.top  - CanvasOffset(strip.bottom - strip.top, canvasH, zr.top, zr.bottom) };
    Editor_ContentPanel_SetZoneOnStrip({ zr.left + canvasOrigin.x, zr.top + canvasOrigin.y,
                                         zr.right + canvasOrigin.x, zr.bottom + canvasOrigin.y });
    return true;
}

void Editor_ContentMode_Render(float winW, float winH, float fade) {
    if (!Editor_ContentMode_IsActive() || !g_editorTheme) return;
    SetColumns(winW, winH);
    Editor_ContentPanel_RenderColumns(fade);
}

bool Editor_ContentMode_StripPaused(const std::wstring& zoneId) {
    if (!Editor_ContentMode_IsActive()) return false;
    std::wstring id;
    int g = 0, sl = 0;
    bool paused = false;
    return Editor_ContentPanel_StripPin(id, g, sl, paused) && paused && id == zoneId;
}

// The strip stays on the slide being edited: no slide changes, and choosing another slide
// (or Restart) starts it from the beginning.
void Editor_ContentMode_HoldStrip(std::vector<Zone>& zones) {
    if (!Editor_ContentMode_IsActive()) return;
    std::wstring id;
    int g = 0, sl = 0;
    bool paused = false;
    if (!Editor_ContentPanel_StripPin(id, g, sl, paused)) return;
    const bool restart = Editor_ContentPanel_ConsumeRestart();
    for (Zone& z : zones) {
        if (z.id != id) continue;
        if (g >= (int)z.groups.size() || sl >= (int)z.groups[(size_t)g].slides.size()) return;
        if (z.groupIdx != g || z.itemIdx != sl || restart) {
            z.groupIdx = g;
            z.itemIdx  = sl;
            z.carouselScrollX = z.itemHoldT = 0.0f;
        }
        z.itemAnimT = z.carouselAnimT = 0.0f;
        return;
    }
}

bool Editor_ContentMode_OnLButtonDown(HWND hwnd, LPARAM lParam) {
    if (!Editor_ContentMode_IsActive() || OverlayOwnsInput()) return false;
    const float x = (float)(short)LOWORD(lParam), y = (float)(short)HIWORD(lParam);
    const float w = ClientW(hwnd), h = ClientH(hwnd);
    if (Editor_PointInsideToolbar(w, h, x, y)) return false;   // the top bar works as usual
    SetColumns(w, h);
    if (Editor_ContentPanel_HostedLButtonDown(hwnd, x, y) && Editor_ContentPanel_IsDragging()) {
        SetCapture(hwnd);
        s_captured = true;
    }
    return true;
}

bool Editor_ContentMode_OnLButtonUp(HWND hwnd, LPARAM lParam) {
    if (!Editor_ContentMode_IsActive() || OverlayOwnsInput()) return false;
    const float x = (float)(short)LOWORD(lParam), y = (float)(short)HIWORD(lParam);
    SetColumns(ClientW(hwnd), ClientH(hwnd));
    const bool used = Editor_ContentPanel_HostedLButtonUp(hwnd, x, y);
    if (s_captured) { s_captured = false; ReleaseCapture(); }
    return used || !Editor_PointInsideToolbar(ClientW(hwnd), ClientH(hwnd), x, y);
}

bool Editor_ContentMode_OnMouseMove(HWND hwnd, LPARAM lParam) {
    if (!Editor_ContentMode_IsActive() || OverlayOwnsInput()) return false;
    const float x = (float)(short)LOWORD(lParam), y = (float)(short)HIWORD(lParam);
    SetColumns(ClientW(hwnd), ClientH(hwnd));
    const bool dragging = Editor_ContentPanel_IsDragging();
    const bool changed  = Editor_ContentPanel_HostedMouseMove(hwnd, x, y);
    if (changed) InvalidateRect(hwnd, nullptr, FALSE);
    // Outside the columns (the top bar) the editor's own hover runs as usual.
    return dragging || !Editor_PointInsideToolbar(ClientW(hwnd), ClientH(hwnd), x, y);
}

bool Editor_ContentMode_OnMouseWheel(HWND hwnd, WPARAM wParam, LPARAM lParam) {
    if (!Editor_ContentMode_IsActive() || OverlayOwnsInput()) return false;
    POINT pt = { (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam) };   // screen
    ScreenToClient(hwnd, &pt);
    SetColumns(ClientW(hwnd), ClientH(hwnd));
    Editor_ContentPanel_HostedMouseWheel((float)pt.x, (float)pt.y, wParam);
    return true;
}

bool Editor_ContentMode_OnKeyDown(HWND hwnd, WPARAM key) {
    if (!Editor_ContentMode_IsActive() || OverlayOwnsInput()) return false;
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (key == VK_F3) {
        // Leave the editor: close Content mode first (asking if needed), then F3 as usual.
        Editor_ContentMode_Leave(hwnd, [hwnd] { Editor_OnKeyDown(hwnd, VK_F3); });
        return true;
    }
    if (ctrl && key == 'S') {
        Editor_DispatchMenuCmd(hwnd, 9);   // Save, as File > Save
        return true;
    }
    Editor_ContentPanel_OnKeyDown(hwnd, key);
    return true;
}

bool Editor_ContentMode_OnChar(HWND hwnd, wchar_t ch) {
    if (!Editor_ContentMode_IsActive() || OverlayOwnsInput()) return false;
    Editor_ContentPanel_OnChar(hwnd, ch);
    return true;
}
