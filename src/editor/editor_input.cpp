// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor input implementation.
//
// canvas interaction extracted from main.cpp. Verbatim move — same statements, same
// constants, same control flow — so behavior is byte-identical across all 10 profile dumps
// and screenshot-identical for runtime and editor renders.
//
// Architectural intent:
//   • Owns canvas interaction state + math (hover / select / drag / handles / hit-testing /
//     cursor / drag-preview / commit).
//   • Reads viewport transforms via editor_viewport.h; never duplicates fit-scale or origin
//     math.
//   • Reaches chrome surfaces (toolbar, rail, inspector) through extern declarations in
//     editor_input.h — chrome rendering stays in main.cpp this slice.
//   • Mutates LayoutChild fields on commit; runs ApplyFullLayoutPipeline (declared in
//     editor_input.h, defined in main.cpp) to re-derive debugRects + zones.
//
// Single-threaded — every entry runs on the UI thread under WndProc.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>

#include <d2d1.h>

#include "editor_input.h"
#include "editor_chrome.h"     // toolbar / rail / inspector point-inside, ToolRailCmd, CMD_PROFILE_BASE, g_toolbar* / g_toolRail* arrays
#include "editor_inspector.h"  // Editor_Inspector_HandleClick
#include "editor_inspector_pickers.h"  // color picker input gates
#include "editor_font_picker.h"        // Polish #8: font picker input gates
#include "editor_content_panel.h"
#include "editor_dock_window.h"        // dock owner-modal input-pause gates
#include "editor_constants.h"  // kEditorSnapGridPx
#include "editor_persist.h"     // Persist_IsProfileDirty for dropdown labels
#include "editor_undo.h"       // Editor_Undo_Begin / _Commit / _Abort / Editor_Undo / Editor_Redo
#include "editor_modal.h"      // modal input-gate at editor entry-point level
#include "editor_popup.h"      // popup input-gate + Editor_ShowPopup
#include "editor_shell.h"      // EditorMode, g_editorMode, EditorShell, Editor_ResolveShell
#include "editor_viewport.h"   // g_rt, g_windowHeight, EditorViewport, Editor_ResolveViewport, Editor_ViewToCanvas
#include "editor_overlay.h"    // g_animTime / g_warn* not used here; kept for shared editor decls if needed
#include "../app_config.h"     // AppConfig + extern g_cfg — editor profile accessors
#include "../layout/layout_compile.h"  // AvailableLayoutRect for free-drag inverse conversion

// ─── Canvas interaction state (single source of truth) ─────────────────────
int   g_editorHoverIdx  = -1;
int   g_editorSelectIdx = -1;
float g_editorHoverT    = 0.0f;
float g_editorSelectT   = 0.0f;
// see editor_input.h for lifecycle.
bool  g_editorGrid      = false;
// see editor_input.h for lifecycle.
bool  g_editorGaps      = true;

// scrollbar interaction state. Drag axis snapshots the cursor + scroll values at
// LBUTTONDOWN; WM_MOUSEMOVE during drag translates cursor delta into scroll delta via
// overflow/(track-thumb).
EditorScrollDragAxis g_editorScrollDragAxis = EditorScrollDragAxis::None;
bool                 g_editorScrollHoverV   = false;
bool                 g_editorScrollHoverH   = false;
static float         s_scrollDragStartCursor = 0.0f;   // client px (x or y depending on axis)
static float         s_scrollDragStartScroll = 0.0f;   // g_editorScrollX or Y at drag start
static float         s_scrollDragRatio       = 1.0f;   // overflow / (trackLen - thumbLen) — cursor→scroll multiplier

// per-profile editor-view state. Each profile remembers its own zoom + scroll position
// across editor-mode toggles AND profile switches within the same process run. First entry
// of editor mode for a given profile fits canvas-in-viewport; subsequent entries restore
// that profile's snapshot.
//
// Lifecycle:
//   • Editor enter / profile-switch-into-X (in editor mode): Editor_LoadProfileViewOrFit()
//     — copy snapshot → globals, or fit-and-snapshot on first visit.
//   • Editor exit / profile-switch-out-of-X (in editor mode):
//     Editor_SaveCurrentProfileView() — copy globals → snapshot.
//
// Indexed by g_activeProfileIdx. Process-lifetime only; not persisted to disk (matches
// "save our position in this session" semantics).
struct ProfileViewState {
    float zoom        = 1.0f;
    float scrollX     = 0.0f;
    float scrollY     = 0.0f;
    bool  initialized = false;
};
static std::map<int, ProfileViewState> s_profileViews;

// canvas-pan state (MMB drag and Space+LMB drag). Source tracks which physical button
// started the pan so interleaved presses (e.g. MMB held while LMB pressed/released) don't
// end the pan early — the matching button-up site checks the source.
//   None             — no pan in flight
//   MiddleButton     — entered via WM_MBUTTONDOWN; ends on WM_MBUTTONUP
//   SpaceLeftButton  — entered via WM_LBUTTONDOWN with s_spaceHeld;
//                      ends on WM_LBUTTONUP
enum class CanvasPanSource { None, MiddleButton, SpaceLeftButton };
static CanvasPanSource s_canvasPanSource       = CanvasPanSource::None;
static POINT           s_canvasPanStartCursor  = {0, 0};
static float           s_canvasPanStartScrollX = 0.0f;
static float           s_canvasPanStartScrollY = 0.0f;
static bool            s_spaceHeld             = false;

// Start a canvas pan. Captures anchors (cursor + current scroll), grabs
// mouse capture so drag continues even if the cursor leaves the
// interior, and sets the SIZEALL cursor. Idempotent for already-active
// pan — caller checks before calling.
static void StartCanvasPan(HWND hwnd, POINT pt, CanvasPanSource src)
{
    s_canvasPanSource       = src;
    s_canvasPanStartCursor  = pt;
    s_canvasPanStartScrollX = g_editorScrollX;
    s_canvasPanStartScrollY = g_editorScrollY;
    SetCapture(hwnd);
    SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
    InvalidateRect(hwnd, nullptr, FALSE);
}

// End a canvas pan if active. Idempotent — safe to call from
// terminator sites (LBUP / MBUP / capture-changed) regardless of
// whether the pan was actually entered through that path.
static void EndCanvasPan(HWND hwnd)
{
    if (s_canvasPanSource == CanvasPanSource::None) return;
    s_canvasPanSource = CanvasPanSource::None;
    if (GetCapture() == hwnd) ReleaseCapture();
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Public accessors: render path / cursor-management consumers ask
// these instead of touching the file-scope state directly.
bool Editor_IsCanvasPanActive() { return s_canvasPanSource != CanvasPanSource::None; }
bool Editor_IsCanvasPanReady()  { return g_editorMode == EditorMode::LayoutEdit && s_spaceHeld; }

// auto-hide fade state. g_editorScrollbarsT is the 0..1 alpha multiplier consumed by
// Render. s_scrollLastInteractT marks when the user last engaged the canvas pan (wheel /
// track click / drag start); the visibility target stays true for ~1 s after to give them
// time to read the new scroll position before the bars fade back out.
float                g_editorScrollbarsT     = 0.0f;
static double        s_scrollLastInteractT   = -1e9;
static constexpr double kScrollLingerSec     = 1.0;   // visibility hold after last interact
static constexpr float  kScrollFadeInSec     = 0.15f;
static constexpr float  kScrollFadeOutSec    = 0.30f;

// Bump the "user just interacted" timestamp so the scrollbars stay visible
// during a fade-out grace window. Called from wheel handlers + track-click
// + thumb-drag start. Cheap (single double write) so call freely.
void Editor_ScrollbarsBumpInteract()
{
    s_scrollLastInteractT = g_animTime;
}

// seed scrollX/Y so the canvas appears CENTERED in the interior at the current zoom. Single
// formula works for both fits (canvasSize < avail/zoom → negative scroll) and overflow
// (positive scroll = overflow / 2) cases.
//
//   centered originX = interior.left + pad + (availW - scaledCanvasW)/2
//   == interior.left + pad - scrollX * zoom
//   ⟹ scrollX = canvasW/2 - availW / (2 * zoom)
//
// Called on editor-mode enter and profile-switch so the user sees a nice centered canvas on
// those transitions; mid-session edits to scroll/zoom from then on are user-owned.
void Editor_CenterCanvasScroll()
{
    if (!g_rt) {
        g_editorScrollX = 0.0f;
        g_editorScrollY = 0.0f;
        return;
    }
    const float winW    = g_rt->GetSize().width;   // viewport extent (live HWND)
    const float clientH = g_rt->GetSize().height;
    const EditorShell s = Editor_ResolveShell(winW, clientH);
    const float interiorW = s.interior.right  - s.interior.left;
    const float interiorH = s.interior.bottom - s.interior.top;
    const float availW = std::max(1.0f, interiorW - 2.0f * kEditorStagePadPx);
    const float availH = std::max(1.0f, interiorH - 2.0f * kEditorStagePadPx);
    const float zoom   = (g_editorUserZoom > 0.0f) ? g_editorUserZoom : 1.0f;
    // canvas dims now read from ArtboardWidth/Height(), independent of the live HWND
    // viewport. Pre-fix this was canvasW = winW (= live HWND), which over-shot the
    // centering by the 368-px chrome reserve in editor mode and left the artboard biased to
    // the left.
    const float canvasW = ArtboardWidth();
    const float canvasH = ArtboardHeight();
    g_editorScrollX = canvasW * 0.5f - availW / (2.0f * zoom);
    g_editorScrollY = canvasH * 0.5f - availH / (2.0f * zoom);
}

// shared primitive for Shift+0/1/2. Sets zoom to the given factor (clamped to the same
// [0.1, 8.0] range as Ctrl+wheel) and centers scroll on a canvas-space point (cx, cy). All
// three shortcuts route through this so the math + clamps converge.
static void Editor_SetZoomCenterOnCanvas(float newZoom, float cx, float cy)
{
    if (newZoom < 0.10f) newZoom = 0.10f;
    if (newZoom > 8.00f) newZoom = 8.00f;
    g_editorUserZoom = newZoom;
    if (!g_rt) return;
    const float winW    = g_rt->GetSize().width;
    const float clientH = g_rt->GetSize().height;
    const EditorShell s = Editor_ResolveShell(winW, clientH);
    const float availW = std::max(1.0f,
        (s.interior.right - s.interior.left) - 2.0f * kEditorStagePadPx);
    const float availH = std::max(1.0f,
        (s.interior.bottom - s.interior.top) - 2.0f * kEditorStagePadPx);
    g_editorScrollX = cx - availW / (2.0f * newZoom);
    g_editorScrollY = cy - availH / (2.0f * newZoom);
}

// Shift+0 — reset to 100% (1.0x), canvas centered. The "actual size"
// command in Photoshop / Figma / AE convention.
void Editor_ResetZoom()
{
    if (!g_rt) return;
    // center on the artboard's center, not the viewport's center.
    // Editor_SetZoomCenterOnCanvas's (cx,cy) are canvas-space coordinates; with cx =
    // ArtboardWidth() / 2 the resulting scroll positions the artboard center at the
    // interior center — visually correct regardless of HWND size.
    const float canvasW = std::max(1.0f, ArtboardWidth());
    const float canvasH = std::max(1.0f, ArtboardHeight());
    Editor_SetZoomCenterOnCanvas(1.0f, canvasW * 0.5f, canvasH * 0.5f);
}

// Shift+1 — fit the entire canvas inside the viewport's padded area,
// centered. Fit factor = min(availW/canvasW, availH/canvasH). Clamped
// to [0.1, 8.0] by Editor_SetZoomCenterOnCanvas so tiny canvases also
// zoom up (Photoshop-style "fit on screen" behaviour).
void Editor_FitCanvasInViewport()
{
    if (!g_rt) return;
    const float winW    = g_rt->GetSize().width;   // viewport extent (live HWND)
    const float clientH = g_rt->GetSize().height;
    const EditorShell s = Editor_ResolveShell(winW, clientH);
    const float availW = std::max(1.0f,
        (s.interior.right - s.interior.left) - 2.0f * kEditorStagePadPx);
    const float availH = std::max(1.0f,
        (s.interior.bottom - s.interior.top) - 2.0f * kEditorStagePadPx);
    // fit ratio is artboardArea / viewportInterior, not viewportInterior /
    // viewportInterior. With ArtboardWidth the fit factor correctly scales the (possibly
    // smaller) artboard up to the available interior; pre-fix it computed against winW (=
    // HWND) and the artboard ended up over-fitted by the 368-px chrome reserve.
    const float canvasW = std::max(1.0f, ArtboardWidth());
    const float canvasH = std::max(1.0f, ArtboardHeight());
    const float fit = std::min(availW / canvasW, availH / canvasH);
    Editor_SetZoomCenterOnCanvas(fit, canvasW * 0.5f, canvasH * 0.5f);
}

// Shift+2 — fit the selected debugRect inside the viewport, centered
// on the rect. No-op when nothing is selected (the keypress still
// consumes — feedback would be welcome but a silent no-op matches
// every other no-selection-required shortcut today).
void Editor_ZoomToSelection()
{
    if (g_editorSelectIdx < 0) return;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    const std::vector<LayoutDebugRect>& dr = pp->debugRects;
    if (g_editorSelectIdx >= (int)dr.size()) return;
    const LayoutDebugRect& r = dr[(size_t)g_editorSelectIdx];
    const float selW = std::max(1.0f, r.outerW);
    const float selH = std::max(1.0f, r.outerH);
    if (!g_rt) return;
    const float winW    = g_rt->GetSize().width;
    const float clientH = g_rt->GetSize().height;
    const EditorShell s = Editor_ResolveShell(winW, clientH);
    const float availW = std::max(1.0f,
        (s.interior.right - s.interior.left) - 2.0f * kEditorStagePadPx);
    const float availH = std::max(1.0f,
        (s.interior.bottom - s.interior.top) - 2.0f * kEditorStagePadPx);
    const float fit  = std::min(availW / selW, availH / selH);
    const float selCx = r.outerX + selW * 0.5f;
    const float selCy = r.outerY + selH * 0.5f;
    Editor_SetZoomCenterOnCanvas(fit, selCx, selCy);
}

// per-profile editor-view persistence.
//
// Editor_SaveCurrentProfileView snapshots the live zoom + scroll into
// s_profileViews[g_activeProfileIdx]. Called BEFORE we abandon the current profile's view —
// editor-mode exit and profile-switch-out (the switch site captures the OLD index, then
// mutates the global, then calls Editor_LoadProfileViewOrFit for the new index).
//
// Editor_LoadProfileViewOrFit reads from s_profileViews; if no entry exists for the active
// profile yet, it fits canvas-in-viewport (Shift+1) and snapshots the result so the next
// visit restores it. Called AFTER Editor_ApplyWindowSize at the editor-enter sites and in
// the profile-switch path (in editor mode only — runtime mode doesn't render the canvas
// through the editor transform).
void Editor_SaveCurrentProfileView()
{
    if (g_activeProfileIdx < 0) return;
    ProfileViewState& v = s_profileViews[g_activeProfileIdx];
    v.zoom        = g_editorUserZoom;
    v.scrollX     = g_editorScrollX;
    v.scrollY     = g_editorScrollY;
    v.initialized = true;
}

void Editor_LoadProfileViewOrFit()
{
    if (g_activeProfileIdx < 0) return;
    auto it = s_profileViews.find(g_activeProfileIdx);
    if (it != s_profileViews.end() && it->second.initialized) {
        g_editorUserZoom = it->second.zoom;
        g_editorScrollX  = it->second.scrollX;
        g_editorScrollY  = it->second.scrollY;
        return;
    }
    // First visit to this profile in this session — fit-to-viewport and snapshot so the
    // next visit restores rather than refits.
    Editor_FitCanvasInViewport();
    Editor_SaveCurrentProfileView();
}

// per-frame fade step. Target visibility = true when (cursor inside interior OR a thumb
// drag is in flight OR the linger window from the last interaction hasn't elapsed). Uses
// asymmetric fade rates (faster in, slower out) for the standard overlay-scrollbar feel.
void Editor_StepScrollbarsFade(HWND hwnd, float dt)
{
    if (g_editorMode != EditorMode::LayoutEdit) {
        g_editorScrollbarsT = 0.0f;
        return;
    }
    bool target = false;
    if (g_editorScrollDragAxis != EditorScrollDragAxis::None) target = true;
    if (!target && g_rt) {
        POINT cp;
        if (GetCursorPos(&cp) && ScreenToClient(hwnd, &cp)) {
            const float winW = g_rt->GetSize().width;
            const float winH = g_rt->GetSize().height;
            const EditorShell s = Editor_ResolveShell(winW, winH);
            if (cp.x >= s.interior.left && cp.x < s.interior.right &&
                cp.y >= s.interior.top  && cp.y < s.interior.bottom)
                target = true;
        }
    }
    if (!target && (g_animTime - s_scrollLastInteractT) < kScrollLingerSec)
        target = true;
    const float targetF = target ? 1.0f : 0.0f;
    const float rate = (targetF > g_editorScrollbarsT)
                         ? kScrollFadeInSec : kScrollFadeOutSec;
    const float prev = g_editorScrollbarsT;
    g_editorScrollbarsT = Editor_StepFade(g_editorScrollbarsT, targetF, dt, rate);
    if (g_editorScrollbarsT != prev) {
        // Keep the loop redrawing while the fade is mid-flight even with
        // no other input (PeekMessage idles otherwise — main.cpp's loop
        // calls Render on every idle iteration, so this Invalidate is
        // technically redundant today but keeps the fade behaviour
        // robust against future render-on-invalidate-only changes).
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

// file-scope save slots; helpers below are the only legitimate access path.
// Re-entry-without-exit is impossible (every enter site is gated by g_editorMode ==
// Runtime), so push/pop pair atomically.
static bool s_savedOverlay = false;
static bool s_savedGrid    = false;
static bool s_savedGaps    = false;

// Mirror "[glazeline] flag-<kind>: ..." to OutputDebugString and (when set) the
// GLAZELINE_TRACE_LOG sidecar.
static void EditorFlagTrace_(const wchar_t* kind, bool o, bool g, bool gp) {
    wchar_t buf[160];
    _snwprintf_s(buf, _TRUNCATE, L"[glazeline] flag-%ls: overlay=%d grid=%d gaps=%d\n",
               kind, (int)o, (int)g, (int)gp);
    OutputDebugStringW(buf);
    wchar_t path[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"GLAZELINE_TRACE_LOG", path, MAX_PATH) == 0) return;
    std::ofstream f(path, std::ios::binary | std::ios::app);
    if (!f.is_open()) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    if (n > 1) {
        std::string s((size_t)n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, buf, -1, s.data(), n, nullptr, nullptr);
        f << s;
    }
}

void Editor_PushFlagsForEditorEnter() {
    s_savedOverlay = g_debugOverlay;
    s_savedGrid    = g_editorGrid;
    s_savedGaps    = g_editorGaps;
    g_debugOverlay = true;
    g_editorGrid   = true;
    g_editorGaps   = true;
    EditorFlagTrace_(L"push-saved", s_savedOverlay, s_savedGrid, s_savedGaps);
}

void Editor_PopFlagsForEditorExit() {
    g_debugOverlay = s_savedOverlay;
    g_editorGrid   = s_savedGrid;
    g_editorGaps   = s_savedGaps;
    EditorFlagTrace_(L"pop-restored", g_debugOverlay, g_editorGrid, g_editorGaps);
}

EditorDragKind g_editorDragKind   = EditorDragKind::None;
EditorHandle   g_editorDragHandle = EditorHandle::None;
POINT          g_editorDragStart  = {0, 0};
int            g_editorDragRectIdx = -1;
float          g_editorDragStartOuterX = 0.0f;
float          g_editorDragStartOuterY = 0.0f;
float          g_editorDragStartOuterW = 0.0f;
float          g_editorDragStartOuterH = 0.0f;
float          g_editorDragStartSize   = 0.0f;
float          g_editorDragStartWidth  = 0.0f;
float          g_editorDragStartHeight = 0.0f;
bool           g_editorDragStartHadSize   = false;
bool           g_editorDragStartHadWidth  = false;
bool           g_editorDragStartHadHeight = false;
float          g_editorDragStartParentInnerW = 0.0f;
float          g_editorDragStartParentInnerH = 0.0f;
float          g_editorDragStartSlotAvailW   = 0.0f;
float          g_editorDragStartSlotAvailH   = 0.0f;
float          g_editorDragStartPrevSiblingMajorSize = 0.0f;

float g_editorPreviewX = 0.0f;
float g_editorPreviewY = 0.0f;
float g_editorPreviewW = 0.0f;
float g_editorPreviewH = 0.0f;

// menu bar open-cmd state. -1 when no menu dropdown is open; 14/15/16/17 when
// File/Edit/View/Help is open. Set by Editor_OpenMenuBarDropdown; cleared by the popup's
// onChoice callback (Item click or natural dismiss via Esc / click-outside). The
// sticky-menu switch path (cursor hovers a different menu pill while a dropdown is open)
// calls Editor_Popup_DismissImmediate (which does NOT fire onChoice) and then directly
// resets the state via Editor_OpenMenuBarDropdown — the onChoice-clear and the
// direct-overwrite paths cover the two ways the dropdown identity can change without
// racing.
static int s_openMenuBarCmd = -1;

// g_editorDirty was deleted. It used to be a single global "did any edit ever happen this
// session" latch (set in Editor_CommitDrag, never cleared) which was both the wrong shape
// (per-session not per-profile) and never load-bearing for save semantics. The toolbar /
// banner / status dirty signals now derive per-profile from
// Persist_IsProfileDirty(g_activeProfileIdx) and the aggregate Persist_DirtyCount().
// Editor_CommitDrag stops touching the flag; the dirty state is computed on demand from
// g_cfg vs g_cfgCanonical.

// GLAZELINE_HOVER_TRACE — env-gated trace, mirrors GLAZELINE_POPUP_TRACE shape.
namespace {
    bool         s_htEnabled = false, s_htProbed = false;
    std::wstring s_htPath;
    void HoverTraceProbe() {
        if (s_htProbed) return;
        s_htProbed = true;
        wchar_t b[8] = {};
        DWORD n = GetEnvironmentVariableW(L"GLAZELINE_HOVER_TRACE", b, 8);
        s_htEnabled = (n > 0 && b[0] == L'1');
        if (!s_htEnabled) return;
        wchar_t p[MAX_PATH] = {};
        DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_TRACE_LOG", p, MAX_PATH);
        if (pl > 0 && pl < MAX_PATH) s_htPath = p;
    }
}
bool Editor_HoverTraceEnabled() { HoverTraceProbe(); return s_htEnabled; }
void Editor_HoverTrace(const wchar_t* line) {
    HoverTraceProbe();
    if (!s_htEnabled) return;
    OutputDebugStringW(line);
    if (s_htPath.empty()) return;
    std::ofstream f(s_htPath, std::ios::binary | std::ios::app);
    if (!f.is_open()) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return;
    std::string buf((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, buf.data(), n, nullptr, nullptr);
    f << buf;
}

// ─── GLAZELINE_DRAG_TRACE ────────────────────────────
// Verbatim mirror of the GLAZELINE_HOVER_TRACE machinery above. Env-gated trace; cost when
// unset is one GetEnvironmentVariableW at first event, cached static bool, zero per-frame
// thereafter.
namespace {
    bool         s_dtEnabled = false, s_dtProbed = false;
    std::wstring s_dtPath;
    void DragTraceProbe() {
        if (s_dtProbed) return;
        s_dtProbed = true;
        wchar_t b[8] = {};
        DWORD n = GetEnvironmentVariableW(L"GLAZELINE_DRAG_TRACE", b, 8);
        s_dtEnabled = (n > 0 && b[0] == L'1');
        if (!s_dtEnabled) return;
        wchar_t p[MAX_PATH] = {};
        DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_TRACE_LOG", p, MAX_PATH);
        if (pl > 0 && pl < MAX_PATH) s_dtPath = p;
    }
}
bool Editor_DragTraceEnabled() { DragTraceProbe(); return s_dtEnabled; }
void Editor_DragTrace(const wchar_t* line) {
    DragTraceProbe();
    if (!s_dtEnabled) return;
    OutputDebugStringW(line);
    if (s_dtPath.empty()) return;
    std::ofstream f(s_dtPath, std::ios::binary | std::ios::app);
    if (!f.is_open()) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return;
    std::string buf((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, buf.data(), n, nullptr, nullptr);
    f << buf;
}

// ─── GLAZELINE_RESIZE_SNAP_TRACE ─────────────────────
// Verbatim mirror of GLAZELINE_DRAG_TRACE / GLAZELINE_HOVER_TRACE machinery. Emits one line
// per Editor_UpdateDragPreview call from the tail of the snap-eval block — captures
// post-clamp/snap preview state for the V4-V9 headless harness. Env-gated; zero per-frame
// cost when GLAZELINE_RESIZE_SNAP_TRACE is unset (one GetEnvironmentVariableW at first
// access, cached bool).
namespace {
    bool         s_rstEnabled = false, s_rstProbed = false;
    std::wstring s_rstPath;
    void ResizeSnapTraceProbe() {
        if (s_rstProbed) return;
        s_rstProbed = true;
        wchar_t b[8] = {};
        DWORD n = GetEnvironmentVariableW(L"GLAZELINE_RESIZE_SNAP_TRACE", b, 8);
        s_rstEnabled = (n > 0 && b[0] == L'1');
        if (!s_rstEnabled) return;
        wchar_t p[MAX_PATH] = {};
        DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_TRACE_LOG", p, MAX_PATH);
        if (pl > 0 && pl < MAX_PATH) s_rstPath = p;
    }
}
bool Editor_ResizeSnapTraceEnabled() { ResizeSnapTraceProbe(); return s_rstEnabled; }
void Editor_ResizeSnapTrace(const wchar_t* line) {
    ResizeSnapTraceProbe();
    if (!s_rstEnabled) return;
    OutputDebugStringW(line);
    if (s_rstPath.empty()) return;
    std::ofstream f(s_rstPath, std::ios::binary | std::ios::app);
    if (!f.is_open()) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return;
    std::string buf((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, buf.data(), n, nullptr, nullptr);
    f << buf;
}

// ─── drag-state singletons + tween primitive ─────────
// File-static; no extern access path. Tests reach the state machine through the
// GLAZELINE_DRAG_TRACE sidecar. State semantics + identity-key rationale documented in
// editor_input.h.
//
// Threshold of 5 px is the customary delta below which the gesture is disambiguated as a
// click. Divided by viewport effectiveScale at compare time so the screen-pixel target
// stays constant regardless of fit-shrink.
static constexpr float kEditorDragThresholdPx = 5.0f;
// Tween duration matches the "snappy in" feel of Editor_StepFade at
// EditorTiming::editorSelectFadeSec (0.18). 200 ms is the user-stated reflow tempo for iOS
// Springboard / Notion / Trello-style rearrangement — close enough to the editor's
// hover/select fade rhythm that the eye reads the same vocabulary across both interactions.
static constexpr float kZoneTweenDurationSec = 0.20f;
// Epsilon for "current matches target" (in pixels). Half a pixel is below
// perceptual threshold at 1× and below sub-pixel rounding at any practical
// fit-scale; using a constant rather than a scale-derived value keeps the
// completion deterministic across recompiles.
static constexpr float kZoneTweenEpsilonPx = 0.5f;

// V15-3.1 — ghost snap-back animation duration. Matches kZoneTweenDurationSec by design
// (D1): the user perceives snap-back ghost flight and post-cancel sibling reflow as one
// coherent return-to-stable-state rhythm, not two competing animations. Separate constant
// kept distinct so future V15 polish can tune snap-back alone without disturbing the tween
// reflow cadence (or vice versa).
static constexpr float kSnapBackDurationSec  = 0.20f;

// V15-3.1 (revised) — rejection-flash duration. Defaults-flipped vs 100ms (too brief, risk
// of user missing the signal) and 250ms (drags the rejection beat too long). Total
// rejection animation = 150ms flash + 200ms snap-back = 350ms; non-rejection cancels (ESC /
// capture-lost / etc.) remain 200ms snap-back only. Sequential beats per D3 — flash holds
// cursor-anchored, snap-back follows.
static constexpr float kFlashDurationSec     = 0.15f;

// V15-4a — cross-container hit-test result vocabulary. Forward-declared here (above the
// EditorDragMode struct that consumes RejectionReason as a field-default) so the anonymous
// namespace below can reference them. Full doc + struct definitions at file scope below
// alongside CrossContainerDest (see "V15-4a — 3-state result" comment). Dormant in 6b-a (no
// predicate sets it); 6b-b activates the set site inside Editor_FindCrossContainerDest for
// container drags whose dest is the dragged container itself or any descendant. Trace
// switch carries the case unconditionally so the format is stable across the 6b-a/6b-b
// boundary.
enum class CrossContainerResult : unsigned char { Valid, Rejected, NoHit };
enum class RejectionReason      : unsigned char { NonSibling, MixedGrid, MinSize, CyclicDrop };

namespace {
    struct EditorDragCandidate {
        bool          active     = false;
        int           rectIdx    = -1;     // idx into active profile's debugRects at LBDOWN
        POINT         downClient = {0, 0}; // for the threshold-cross compare
        D2D1_POINT_2F downCanvas = {0, 0}; // canvas-space pin (fit-shrink correction)
    };
    struct EditorDragMode {
        bool           active          = false;
        LayoutChild*   zone            = nullptr;   // snapshot from threshold-cross;
                                                    // becomes stale after the FIRST children[]
                                                    // erase+insert (the contents at this
                                                    // address move).
        std::wstring   zoneId;                      // stable
                                                    // identity key. zoneId data field
                                                    // travels with the LayoutChild on
                                                    // vector reorder, so identity-by-
                                                    // zoneId survives mutation in a
                                                    // way that identity-by-address
                                                    // cannot. Empty when a container
                                                    // or root was grabbed → reorder
                                                    // logic gates off explicitly.
        D2D1_POINT_2F  cursorCanvas    = {0, 0};
        D2D1_RECT_F    anchorOuterRect = {0, 0, 0, 0}; // snapshot ESC restore
        // reorder-within-container state. Pinned at drag-mode entry; the ProfileLayout
        // pointer is stable across children[] reorder (ProfileLayout owns the vector;
        // reordering moves elements within it, not the container itself).
        ProfileLayout* parentContainer    = nullptr;
        ProfileLayout* originalParent     = nullptr;
        int            originalSlotIdx    = -1;
        int            prospectiveSlotIdx = -1;
        // parentOuterCanvas REMOVED in favor of live-lookup. Pre-Slice-6 this snapshot was
        // captured at threshold-cross and used by the grace-exit check. The fix is to look
        // up parentContainer's debug rect per WM_MOUSEMOVE via
        // Editor_LookupParentOuterCanvas (file-static helper). Used by the
        // reorder-applicability gate and the midpoint-scan skip predicate to support
        // container drag-reorder without giving containers a tween-primitive entry.
        bool           isContainerDrag    = false;
        // a — Pattern-15-durable container identity. Heap pointer to the dragged
        // container's ProfileLayout, captured at threshold-cross from
        // d.editChild->nested.get(). The unique_ptr's POINTEE address is invariant across
        // std::move(LayoutChild) — only ownership transfers; the heap allocation stays put.
        // g_cfg owns the tree; recompile rebuilds debugRects but not the ProfileLayout
        // objects. Survives within-parent reorder, cross-container hop, autoGrow, and
        // recompile alike. Container-drag analogue of zoneId for leaves (P15 family grows 1
        // → 2: zoneId + draggedContainerPtr).
        //
        // 6b-a writes only. 6b-b adds read sites: cyclic-drop predicate in
        // Editor_FindCrossContainerDest (source identity for self/descendant gate),
        // container ghost render (subtree root for translate), snap-back target lookup
        // (find compiled outerRect for the dragged container), recursive min-size predicate
        // (container being squeezed-tested against dest's predicted incoming dims). Field
        // stays nullptr for leaf drags and free-drags; EditorDragMode{} reset clears it
        // back at every cancel/commit.
        ProfileLayout* draggedContainerPtr = nullptr;
        // same-cell-identity suppression for Grid drag-reorder. Identity (zoneId for
        // leaves, pointer-string for nested containers) of the cell whose containment
        // triggered the last prospective mutation; empty when no current target. Breaks the
        // oscillation when cursor stays inside a colSpan>1 cell whose post-swap compiled
        // rect still contains the cursor at a different editChildIdx. Index-keyed
        // comparison flips across the auto-flow re-pack; identity-keyed comparison survives
        // it.
        std::wstring   lastTargetIdentity;
        // V15-1 — preview-time grid auto-grow snapshot. When a cross-container destination
        // is a full pure-auto Grid, Editor_FindCrossContainerDest grows the destination's
        // ProfileLayout::rows or .columns BEFORE the erase+insert primitive runs, then
        // captures the pre-grow values here so Editor_CancelDrag (Shape C'') can un-grow on
        // revert. R-extra (i) sticky discipline: once didAutoGrow flips true, subsequent
        // qualifying full-Grid candidates are skipped — the leaf stays in autoGrowParent
        // until LBUP commits or a cancel reason fires. autoGrowAxis ∈ {L'R', L'C', 0}:
        // cancel/commit trace appends "grew axis=R from=N to=M" so consumers can
        // distinguish a grown reshape from a same-shape reshape.
        bool           didAutoGrow         = false;
        ProfileLayout* autoGrowParent      = nullptr;
        int            autoGrowOrigRows    = 0;
        int            autoGrowOrigColumns = 0;
        wchar_t        autoGrowAxis        = 0;
        // V15-3 — Shape C''' reauthor snapshot. Captured at every cross-container commit
        // (editor_input.cpp: ~2247) BEFORE Editor_ReauthorLeafForDestContainer mutates the
        // moved leaf. Restored by Editor_CancelDrag (Shape C''') after the Shape C'
        // inverse-erase+insert moves the leaf back to originalParent. Mirror of Shape C''
        // un-grow: every cross-container move snapshots; cancel inverts. All 8 cancel
        // reasons inherit via Editor_CancelDrag convergence.
        //
        // didReauthor gates the restore branch (stays false for within-parent reorder;
        // ensures cancel of a non-reauthored drag never accidentally re-zeros leaf fields).
        // Pre-author fields mirror exactly the 15 fields the helper clears / sets — align
        // is preserved by reauthor, so no snapshot.
        bool   didReauthor           = false;
        float  preAuthorSize         = 0.0f;
        float  preAuthorFlex         = 0.0f;
        float  preAuthorWidth        = 0.0f;
        float  preAuthorHeight       = 0.0f;
        bool   preAuthorHasSize      = false;
        bool   preAuthorHasFlex      = false;
        bool   preAuthorHasWidth     = false;
        bool   preAuthorHasHeight    = false;
        int    preAuthorColSpan      = 1;
        int    preAuthorRowSpan      = 1;
        bool   preAuthorHasCol       = false;
        bool   preAuthorHasRow       = false;
        int    preAuthorCol          = 0;
        int    preAuthorRow          = 0;
        // V15-3.1 — ghost snap-back animation state. Armed at Editor_CancelDrag for any
        // rejection path during an active Reposition leaf drag (gate: active &&
        // !isContainerDrag && !isFreeDrag && !zoneId.empty()). During the snap-back window,
        // Editor_TryGetGhostRectForZoneId returns the interpolated rect between
        // snapBackStartRect (cursor-anchored at cancel moment) and snapBackTargetRect
        // (post-restore source slot's compiled rect) via Editor_EaseOutCubic over
        // kSnapBackDurationSec. Editor_AdvanceZoneTweens clears s_dragMode when elapsed >=
        // duration; the leaf has already been moved back to source by Shape C'/C''/C''' and
        // the recompile ran during arm, so teardown is a simple state wipe.
        bool        snapBackActive     = false;
        D2D1_RECT_F snapBackStartRect  = {0, 0, 0, 0};
        D2D1_RECT_F snapBackTargetRect = {0, 0, 0, 0};
        float       snapBackStartT     = 0.0f;
        // V15-3.1 (revised) — rejection-flash state. Armed at Editor_CancelDrag when reason
        // == "drop-rejected" AND the ghost was visible (same predicate as snap-back).
        // During flashActive, Editor_TryGetGhostRectForZoneId returns the cursor-anchored
        // rect held STATIC (D3 sequential beats); the ghost render path queries
        // Editor_DragGhostIsFlashing and paints in kEditorRejectionFlashColor instead of
        // the normal 0.75 alpha. After kFlashDurationSec elapses, Editor_AdvanceZoneTweens
        // transitions flashActive=false → snapBackActive=true (resets snapBackStartT to the
        // transition moment so the snap-back's full 200ms plays). On non-rejection cancels
        // (ESC / capture-lost / etc.), flashActive stays false and snapBackActive is set
        // directly at arm time — flash beat is rejection-specific per D4.
        bool        flashActive        = false;
        float       flashStartT        = 0.0f;
        // V15-4a — LBUP rejection-fire arm reads this field to detect "release while
        // hovering over a rejected drop target." V15-4b adds the WM_MOUSEMOVE setter that
        // ACTIVATES the arm. V15-4b — companion rejReason carries the rejection class for
        // Editor_CancelDrag's trace suffix when the LBUP arm fires. Set alongside
        // hoverRejectedContainer in the WM_MOUSEMOVE Rejected branch; default value
        // untouched by the grace-exit NoHit path, so the suffix conditional gate
        // (hoverRejectedContainer != null) suppresses the suffix correctly for grace-exit
        // cancels.
        ProfileLayout*  hoverRejectedContainer = nullptr;
        RejectionReason hoverRejectedReason    = RejectionReason::NonSibling;
        // True when last MM tick landed in NoHit territory (cursor outside
        // every qualifying container, e.g., transit over a leaf zone or
        // empty space between containers). Persist semantic — MM doesn't
        // cancel; LBUP in this state fires drop-rejected.
        bool            inNoHitTransit         = false;
        // V15-2.2 — ghost thumbnail fields RETIRED. V15-2's ghostHasContent / ghostLabel /
        // ghostLayout (cached IDWriteTextLayout) and V15-2.1's ghostSwatchColor
        // (parent-depth-palette color) were both wrong abstractions per V15 user feedback
        // ("clone image of the zone itself"). Ghost rect is computed on-demand from
        // cursorCanvas + the zone's natural rect (passed in); no captured state needed.
        // Resize handles + reorder cover the surviving drag gestures.
    };
    struct ZoneTweenState {
        // identity key re-keyed from LayoutChild* to std::wstring zoneId. Containers
        // excluded from the primitive.
        std::wstring  zoneId;
        D2D1_RECT_F   currentOuterRect = {0, 0, 0, 0};
        D2D1_RECT_F   targetOuterRect  = {0, 0, 0, 0};
        D2D1_RECT_F   startOuterRect   = {0, 0, 0, 0};  // snapshot at retarget for parametric lerp
        float         tweenStartT      = 0.0f;
        bool          animating        = false;
    };

    EditorDragCandidate         s_dragCandidate;
    EditorDragMode              s_dragMode;
    std::vector<ZoneTweenState> s_zoneTweens;

    // Active-tween count, kept in sync with the per-entry `animating` flag. Bumped on every
    // false→true transition; decremented on every true→false transition; reset on
    // tween-vector clear. Backs Editor_AnyZoneTweenActive(), which is the outer fast-out
    // for the content-side preview-render parity hook (see
    // Editor_TryGetTweenedRectForZoneId header doc).
    int                         s_anyTweenActiveCount = 0;

    // dirty-flicker suppression cache. Seeded at drag-mode entry with the active profile's
    // pre-drag Persist_IsProfileDirty result; consumed by Editor_DragCachedDirtyForProfile
    // while drag is in flight; torn down on drag-end / cancel / commit. -1 idx means "no
    // suppression in effect" (matches no-drag state).
    int  s_dragPreDirtyProfileIdx = -1;
    bool s_dragPreDirty           = false;
}

// Centralized cancel — used by ESC, capture-lost, recompile-invalidation,
// below-threshold-up, grace-exit, editor-exit, and profile-vanished paths. Reason string
// mirrors the audit-recommended taxonomy so trace assertions can grep on a small closed
// set.
//
// converged revert. Pre-Slice-7 only the grace-exit path restored ProfileLayout::children;
// ESC, capture-lost, and the other callers left the layout committed to the last
// prospective recompile.
//
// Optional trailing params (cursorCanvasX/Y/zoneIdForTrace) are populated by the grace-exit
// caller for its enriched trace; ESC, capture-lost, and every other caller leave them at
// defaults and the trace suppresses the cursor=…/zone='…' suffix accordingly. The 6b-a
// helper is defined below alongside Editor_LookupParentOuterCanvas (line ~1385);
// Editor_CancelDrag below this comment needs to call it for the container-path snap-back
// target lookup, which precedes the definition by file order.
static D2D1_RECT_F Editor_LookupContainerOuterCanvas(ProfileLayout* target);

// `static` dropped + header decl added in editor_input.h so main.cpp's profile-switch
// dispatch can call this directly (A4: profile-switch-mid-drag cancel hook). Default
// trailing params keep every other caller's invocation site untouched; only `reason` is
// required.
void Editor_CancelDrag(const wchar_t* reason,
                       float cursorCanvasX,
                       float cursorCanvasY,
                       const wchar_t* zoneIdForTrace)
{
    // single chokepoint for undo abort. Every cancel reason (esc / capture-lost /
    // drop-rejected / recompile-invalidated / profile-vanished / profile-switch /
    // editor-exit / below-threshold-up / grace-exit / undo-redo) routes through here;
    // discarding the pending pre-snapshot here covers them all without per-reason wiring.
    // same shape as the revert mutation that lives below.
    //
    // Called BEFORE the early-return guard because the abort is idempotent: when there's no
    // pending pre, this is a cheap no-op walk. Conversely, some pathways (Resize via ESC's
    // "g_editorDragKind = None" line) need the abort to fire even though
    // s_dragMode/s_dragCandidate are both inactive — the Begin happened on a separate state
    // machine, but the single pending slot is shared.
    Editor_Undo_Abort();
    if (!s_dragCandidate.active && !s_dragMode.active) return;

    // Snapshot revert metadata BEFORE any state clear — trace + erase+insert both need
    // them, and the s_dragMode wipe below would zero them out.
    //
    // Shape C' extension. Pre-Slice-6 (Shape C) used a single `parent` pointer because
    // every reorder stayed within one container. Capture both:
    //   currentParent  — where the child currently lives (s_dragMode
    //                    .parentContainer; may have been updated by the
    //                    cross-container hit-test).
    //   originalParent — where the child started (snapshot at threshold-
    //                    cross; restoration target on revert).
    // Equal in the within-parent-reorder case → Shape C behavior preserved
    // byte-identically. Different in the cross-parent case → Shape C' fires (erase from
    // currentParent[currIdx], insert into originalParent[origIdx]).
    const bool      wasModeActive   = s_dragMode.active;
    ProfileLayout*  currentParent   = s_dragMode.parentContainer;
    ProfileLayout*  originalParent  = s_dragMode.originalParent
                                    ? s_dragMode.originalParent
                                    : currentParent;  // pre-Slice-6 compat
    const int       origIdx         = s_dragMode.originalSlotIdx;
    const int       currIdx         = s_dragMode.prospectiveSlotIdx;
    const bool      crossParent     = (currentParent && originalParent &&
                                       currentParent != originalParent);
    // Same-parent revert requires slot != original; cross-parent revert
    // fires whenever the parents differ regardless of slot (the move itself
    // is the mutation to revert).
    const bool willRevert =
        wasModeActive && currentParent && originalParent &&
        currIdx >= 0 && currIdx < (int)currentParent->children.size() &&
        origIdx >= 0 && origIdx <= (int)originalParent->children.size() &&
        (crossParent || currIdx != origIdx);

    // B: free-drag revert snapshot retired with the absolute layout type. The reorder
    // revert (willRevert above) is the surviving cancel-path mutation.

    if (Editor_DragTraceEnabled()) {
        // unified trace format. New shape (single site):
        //   drag: cancel reason=R candidate=C mode=M[ revert slot=I->J]
        //         [ cursor=(x,y) zone='Z']
        // Conditional suffixes:
        //   • " revert slot=I->J" only when willRevert.
        //   • " cursor=(x,y) zone='Z'" only when the caller passed a zoneId (grace-exit
        //     does; ESC / capture-lost / others don't).
        // B: free-drag revert suffix retired with the absolute layout type; only the
        // reorder revert suffix survives. Harness build/slice30_5_1_drag_capture.ps1
        // patched to match in the same commit; no other parsers reference the old formats.
        wchar_t revertSuffix[128] = L"";
        if (willRevert) {
            // cross-parent revert format. Adds the container=A->B prefix when currentParent
            // != originalParent so trace consumers can distinguish a within-parent reorder
            // revert from a cross-container revert. A is currentParent (where the child
            // landed mid-drag), B is originalParent (restoration target).
            if (crossParent)
                swprintf_s(revertSuffix,
                    L" revert container=%p->%p slot=%d->%d",
                    (void*)currentParent, (void*)originalParent,
                    currIdx, origIdx);
            else
                swprintf_s(revertSuffix, L" revert slot=%d->%d", currIdx, origIdx);
            // V15-1 — append grew suffix when the revert also un-grows a destination Grid.
            // Suffix shape " grew axis=R from=N to=M" matches the commit-reshape
            // counterpart below. from/to read pre-vs-post values off autoGrowParent (still
            // mutated at this point; the un-grow primitive runs LATER inside the willRevert
            // mutation block).
            if (s_dragMode.didAutoGrow && s_dragMode.autoGrowParent) {
                const int growFrom = (s_dragMode.autoGrowAxis == L'R')
                    ? s_dragMode.autoGrowOrigRows
                    : s_dragMode.autoGrowOrigColumns;
                const int growTo = (s_dragMode.autoGrowAxis == L'R')
                    ? s_dragMode.autoGrowParent->rows
                    : s_dragMode.autoGrowParent->columns;
                wchar_t growBuf[80];
                swprintf_s(growBuf, L" grew axis=%lc from=%d to=%d",
                           s_dragMode.autoGrowAxis, growFrom, growTo);
                wcscat_s(revertSuffix,
                         sizeof(revertSuffix) / sizeof(wchar_t), growBuf);
            }
        }
        wchar_t cursorSuffix[128] = L"";
        if (zoneIdForTrace)
            _snwprintf_s(cursorSuffix, _TRUNCATE, L" cursor=(%.1f,%.1f) zone='%ls'",
                       cursorCanvasX, cursorCanvasY, zoneIdForTrace);
        // V15-4b — rejReason= suffix. Fires only when the LBUP arm triggered the cancel
        // (hoverRejectedContainer was non-null at entry); grace-exit NoHit cancels leave
        // the field null and emit the pre-V15-4b format unchanged. Distinguishes the three
        // rejection classes (NonSibling / MixedGrid / MinSize) for harness consumers; the
        // cancel-arm semantics (flash + snap-back) remain identical to V15-3.1 grace-exit
        // cancel.
        wchar_t rejReasonSuffix[48] = L"";
        if (s_dragMode.hoverRejectedContainer != nullptr &&
            reason && std::wstring(reason) == L"drop-rejected") {
            const wchar_t* rejName = L"";
            switch (s_dragMode.hoverRejectedReason) {
                case RejectionReason::NonSibling: rejName = L"NonSibling"; break;
                case RejectionReason::MixedGrid:  rejName = L"MixedGrid";  break;
                case RejectionReason::MinSize:    rejName = L"MinSize";    break;
                // a — CyclicDrop case carried unconditionally for trace-format stability
                // across the 6b-a/6b-b boundary. The enum value is never PRODUCED in 6b-a
                // (no predicate sets it), so this branch is unreachable until 6b-b
                // activates the cyclic-drop predicate inside Editor_FindCrossContainerDest.
                case RejectionReason::CyclicDrop: rejName = L"CyclicDrop"; break;
            }
            _snwprintf_s(rejReasonSuffix, _TRUNCATE, L" rejReason=%ls", rejName);
        }
        wchar_t tb[384];
        _snwprintf_s(tb, _TRUNCATE,
            L"[glazeline] drag: cancel reason=%ls candidate=%d mode=%d%ls%ls%ls\n",
            reason, s_dragCandidate.active ? 1 : 0, wasModeActive ? 1 : 0,
            revertSuffix, rejReasonSuffix, cursorSuffix);
        Editor_DragTrace(tb);
    }

    // Ordering deliberate — see editor_input.cpp (grace path origin); revert children
    // first, clear s_dragMode second, ApplyFullLayoutPipeline third, so the dragged zone is
    // re-included in Editor_RetargetTweensAfterRecompile. Caller does InvalidateRect on
    // return.
    //
    // Shape D free-drag revert (audit §3, §B.5): restore the dragged zone's authored x/y
    // from the threshold-cross snapshot. Mutually exclusive with willRevert (a drag is
    // either reorder or free-drag). Same revert-then-clear-then-recompile ordering
    // invariant — the post-revert recompile picks up the restored ZoneConfig values and
    // propagates through RebuildRuntimeZones / RecomputeCanvas / metrics / shape exactly as
    // a normal ApplyFullLayoutPipeline would.
    if (willRevert) {
        // Shape C' cross-parent revert primitive. Erase from currentParent at currIdx,
        // insert into originalParent at origIdx. When currentParent == originalParent this
        // is the Shape C single-vector erase+insert byte-identically (the audit's "Step 2
        // ships before cross-container hit-test" sequence keeps single-parent regression
        // coverage as the first verification gate).
        LayoutChild moved = std::move(currentParent->children[(size_t)currIdx]);
        currentParent->children.erase(currentParent->children.begin() + currIdx);
        originalParent->children.insert(originalParent->children.begin() + origIdx,
                                        std::move(moved));
        // V15-1 — Shape C'' un-grow primitive. didAutoGrow can only fire when a
        // cross-container move grew the destination's rows/columns; revert restores the
        // pre-grow values captured at grow time. autoGrowParent is a ProfileLayout pointer
        // with the same lifetime as originalParent/currentParent.
        if (s_dragMode.didAutoGrow && s_dragMode.autoGrowParent) {
            s_dragMode.autoGrowParent->rows    = s_dragMode.autoGrowOrigRows;
            s_dragMode.autoGrowParent->columns = s_dragMode.autoGrowOrigColumns;
        }
        // V15-3 — Shape C''' reauthor revert primitive. didReauthor flips true only when a
        // cross-container commit ran Editor_ReauthorLeafForDestContainer on the moved leaf;
        // the pre-author field values were snapshot at that point. Within-parent reorders
        // leave didReauthor false → branch skipped.
        if (s_dragMode.didReauthor &&
            origIdx >= 0 &&
            origIdx < (int)originalParent->children.size())
        {
            LayoutChild& leaf = originalParent->children[(size_t)origIdx];
            leaf.size      = s_dragMode.preAuthorSize;
            leaf.flex      = s_dragMode.preAuthorFlex;
            leaf.width     = s_dragMode.preAuthorWidth;
            leaf.height    = s_dragMode.preAuthorHeight;
            leaf.hasSize   = s_dragMode.preAuthorHasSize;
            leaf.hasFlex   = s_dragMode.preAuthorHasFlex;
            leaf.hasWidth  = s_dragMode.preAuthorHasWidth;
            leaf.hasHeight = s_dragMode.preAuthorHasHeight;
            leaf.colSpan   = s_dragMode.preAuthorColSpan;
            leaf.rowSpan   = s_dragMode.preAuthorRowSpan;
            leaf.hasCol    = s_dragMode.preAuthorHasCol;
            leaf.hasRow    = s_dragMode.preAuthorHasRow;
            leaf.col       = s_dragMode.preAuthorCol;
            leaf.row       = s_dragMode.preAuthorRow;
            // zoneId, nested, align unchanged across reauthor — no restore needed.
        }
    }
    // B: free-drag-revert branch retired with the absolute layout type.

    // V15-3.1 — snap-back arm decision. Determined BEFORE the s_dragMode clear because the
    // gate reads the still-live drag state; the actual snap-back arm runs AFTER
    // ApplyFullLayoutPipeline so the source-slot target rect can be read from the
    // post-restore debugRects.
    //
    //   wasModeActive       — drag-mode was past threshold-cross (ghost
    //                          was visible to the user)
    //   !isFreeDrag         — manual-coord free-drag has its own anchor
    //                          model
    //   leaf OR container    — !zoneId.empty() for leaves; 6b-b extends
    //                          to containers via isContainerDrag +
    //                          draggedContainerPtr (Pattern-15-durable
    //                          identity carries through the s_dragMode
    //                          reset via captured snapshot below).
    // Below-threshold-up cancels skip naturally — wasModeActive is false (the threshold was
    // never crossed, so s_dragMode.active never flipped true). Same exclusion shape as the
    // V15-2.2 ghost-was-visible gate.
    const bool shouldSnapBack =
        wasModeActive &&
        ((!s_dragMode.isContainerDrag && !s_dragMode.zoneId.empty()) ||
         (s_dragMode.isContainerDrag && s_dragMode.draggedContainerPtr));
    const D2D1_POINT_2F snapBackCursorPos = s_dragMode.cursorCanvas;
    const std::wstring  snapBackZoneId    = s_dragMode.zoneId;
    // b — container-path snap-back captures.
    const bool snapBackIsContainer        = s_dragMode.isContainerDrag;
    ProfileLayout* snapBackContainerPtr   = s_dragMode.draggedContainerPtr;

    s_dragCandidate           = EditorDragCandidate{};
    s_dragMode                = EditorDragMode{};
    s_dragPreDirtyProfileIdx  = -1;
    s_dragPreDirty            = false;
    if (wasModeActive) ApplyFullLayoutPipeline();

    // V15-3.1 — snap-back arm (rejection path). Runs AFTER ApplyFullLayoutPipeline so
    // debugRects reflects the post-Shape-C/C'/C''/C''' state — the dragged leaf is at
    // originalParent->children[originalSlotIdx], compiled at the source slot's natural
    // rect. Lookup is zoneId-keyed so it survives any sibling reordering inside the
    // original parent.
    //
    // Re-arms a minimal s_dragMode (active=true + zoneId + cursorCanvas + snap-back fields)
    // so the existing ghost / placeholder accessors continue to gate true during the
    // animation window. Other drag state (originalSlotIdx, prospectiveSlotIdx, didReauthor,
    // etc.) stays at default-constructed values — they're not consulted by any accessor
    // that fires during snap-back, and snap-back teardown in Editor_AdvanceZoneTweens does
    // a wholesale clear at animation end.
    if (shouldSnapBack) {
        DisplayProfile* p = Editor_ActiveProfileMut();
        if (p) {
            D2D1_RECT_F targetRect{0, 0, 0, 0};
            bool found = false;
            // b — container-path target lookup. For container drags, find debugRect via
            // editChild->nested == draggedContainerPtr (or editParent for root). Mirrors
            // leaf path but keyed by Pattern-15 container identity rather than zoneId. Uses
            // Editor_LookupContainerOuterCanvas (6b-a helper now active for its second
            // canonical caller).
            if (snapBackIsContainer && snapBackContainerPtr) {
                targetRect = Editor_LookupContainerOuterCanvas(snapBackContainerPtr);
                found = (targetRect.right > targetRect.left &&
                         targetRect.bottom > targetRect.top);
            } else {
                for (const auto& d : p->debugRects) {
                    if (!d.isContainer && d.zoneId == snapBackZoneId) {
                        targetRect = D2D1_RECT_F{
                            d.outerX, d.outerY,
                            d.outerX + d.outerW,
                            d.outerY + d.outerH
                        };
                        found = true;
                        break;
                    }
                }
            }
            if (found) {
                const float w = targetRect.right - targetRect.left;
                const float h = targetRect.bottom - targetRect.top;
                const D2D1_RECT_F startRect{
                    snapBackCursorPos.x - w * 0.5f,
                    snapBackCursorPos.y - h * 0.5f,
                    snapBackCursorPos.x + w * 0.5f,
                    snapBackCursorPos.y + h * 0.5f
                };
                s_dragMode.active             = true;
                // b — re-arm Pattern-15 identity unconditionally. Container/leaf are
                // mutually exclusive (container zoneId is empty by threshold-cross setter;
                // leaf draggedContainerPtr is nullptr), so blanket writes produce the
                // correct gating state for whichever path armed the snap-back.
                s_dragMode.zoneId              = snapBackZoneId;
                s_dragMode.isContainerDrag     = snapBackIsContainer;
                s_dragMode.draggedContainerPtr = snapBackContainerPtr;
                s_dragMode.cursorCanvas       = snapBackCursorPos;
                s_dragMode.anchorOuterRect    = startRect;
                // V15-3.1 (revised) — rejection-flash arm. Reason "drop-rejected" → flash
                // precedes snap-back (D4); state machine in Editor_AdvanceZoneTweens
                // transitions flash → snap-back after kFlashDurationSec. Every other reason
                // → snap-back fires directly. Both paths populate the snap-back rect pair
                // so the transition is data-ready when flash ends. std::wstring comparison
                // instead of wcscmp — avoids the <cwchar> include dependency; reason is a
                // short literal so the temporary wstring allocation is negligible on a
                // per-cancel path (no per-frame cost).
                const bool isRejection =
                    reason && std::wstring(reason) == L"drop-rejected";
                s_dragMode.snapBackStartRect  = startRect;
                s_dragMode.snapBackTargetRect = targetRect;
                if (isRejection) {
                    s_dragMode.flashActive  = true;
                    s_dragMode.flashStartT  = (float)g_animTime;
                    // snapBackActive stays false; per-frame transition
                    // will set it + reset snapBackStartT when flash ends.
                } else {
                    s_dragMode.snapBackActive = true;
                    s_dragMode.snapBackStartT = (float)g_animTime;
                }
            }
        }
    }
}

// dirty-flicker suppression query. Toolbar / status-strip / dropdown all call
// Persist_IsProfileDirty every UI render; during drag, the canonical zones[] mutates per
// midpoint-cross. Returning the pre-drag cached value during drag keeps the * indicator
// stable in the chrome while still letting Persist_IsProfileDirty compute correctly for
// other profiles. See header doc for the contract.
bool Editor_DragCachedDirtyForProfile(int profileIdx, bool& cachedOut)
{
    if (!s_dragMode.active) return false;
    if (s_dragPreDirtyProfileIdx < 0 || profileIdx != s_dragPreDirtyProfileIdx) return false;
    cachedOut = s_dragPreDirty;
    return true;
}

void Editor_AllocateTweensForEditorEnter()
{
    s_zoneTweens.clear();
    s_anyTweenActiveCount = 0;  // counter zeroed alongside vector clear
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) {
        if (Editor_DragTraceEnabled()) {
            Editor_DragTrace(L"[glazeline] drag: tween-alloc count=0 (no active profile)\n");
        }
        return;
    }
    const auto& dr = pp->debugRects;
    s_zoneTweens.reserve(dr.size());
    int allocCount = 0;
    for (const auto& d : dr) {
        // filter to LEAVES only. Containers excluded. Root is implicitly excluded by
        // zoneId.empty() (root is a container; LayoutDebugRect for root emits with
        // editChild == nullptr AND zoneId empty).
        if (d.isContainer || d.zoneId.empty()) continue;
        ZoneTweenState z;
        z.zoneId           = d.zoneId;
        z.currentOuterRect = Editor_DebugRectBounds(d);
        z.targetOuterRect  = z.currentOuterRect;
        z.tweenStartT      = 0.0f;
        z.animating        = false;
        s_zoneTweens.push_back(z);
        ++allocCount;
    }
    if (Editor_DragTraceEnabled()) {
        wchar_t tb[96];
        swprintf_s(tb, L"[glazeline] drag: tween-alloc count=%d\n", allocCount);
        Editor_DragTrace(tb);
    }
}

void Editor_FreeTweensForEditorExit()
{
    if (Editor_DragTraceEnabled()) {
        Editor_DragTrace(L"[glazeline] drag: tween-free (editor-exit)\n");
    }
    s_zoneTweens.clear();
    s_anyTweenActiveCount = 0;  // counter zeroed alongside vector clear
    Editor_CancelDrag(L"editor-exit");
}

void Editor_RetargetTweensAfterRecompile()
{
    // Editor-mode-only: in runtime mode the tween vector is freed at
    // editor-exit, so the pass is a no-op. (Don't early-exit on empty
    // s_zoneTweens — the env-hook bootstrap path allocates BEFORE the
    // first recompile, so the first retarget pass is also the initial
    // population. The "new zone" branch below handles both cases.)
    if (g_editorMode != EditorMode::LayoutEdit) return;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    const auto& dr = pp->debugRects;

    // env-hook bootstrap gate. When the env-hook path (GLAZELINE_EDITOR_MODE=1) takes over,
    // Editor_AllocateTweensForEditorEnter fires BEFORE the first ApplyFullLayoutPipeline —
    // pp->debugRects is empty at allocate-time, so the tween vector starts empty.
    const bool firstPopulation = s_zoneTweens.empty();

    // Mark every cached tween as "not seen yet"; entries that match a rebuilt debugRect get
    // refreshed below, the survivors with seen=false are dropped (zones removed from the
    // new layout — reorder territory, or a profile switch).
    std::vector<bool> seen(s_zoneTweens.size(), false);

    // g_animTime is in scope via editor_overlay.h. Stamping retargets with
    // the same monotonic counter that Editor_AdvanceZoneTweens measures
    // elapsed against keeps the parametric tween coherent across recompiles.
    const float now = (float)g_animTime;

    for (const auto& d : dr) {
        // same leaf-only filter as allocate. Containers and root excluded by
        // zoneId.empty(); the tween primitive is a leaf-zone concern under the new keying.
        if (d.isContainer || d.zoneId.empty()) continue;
        // dragged-zone retarget skip. While a reorder drag is in flight, the dragged zone's
        // tween entry stays pinned at the anchor (where the user grabbed it). Other zones
        // reflow around it via their own retargets, producing the Springboard-style
        // "siblings make room" motion. On drop/cancel s_dragMode clears before the next
        // retarget, so the dragged zone re-enters this loop and tweens from anchor to its
        // final compiled position (the "settle" motion on commit) or stays put (cancel —
        // current already equals the original-slot compiled position).
        //
        // identity match is zoneId-keyed.
        //
        // CAREFUL: must mark seen[] true here, otherwise the drop-pass below will tear down
        // the dragged zone's tween entry mid-drag (because its debugRect was skipped).
        // seen[] is index-keyed into the tween vector, not identity-keyed — survivess
        // re-keying.
        if (s_dragMode.active && !s_dragMode.zoneId.empty() &&
            d.zoneId == s_dragMode.zoneId) {
            for (size_t i = 0; i < s_zoneTweens.size(); ++i) {
                if (s_zoneTweens[i].zoneId == d.zoneId) { seen[i] = true; break; }
            }
            continue;
        }
        const D2D1_RECT_F newTarget = Editor_DebugRectBounds(d);
        int hit = -1;
        for (size_t i = 0; i < s_zoneTweens.size(); ++i) {
            if (s_zoneTweens[i].zoneId == d.zoneId) { hit = (int)i; break; }
        }
        if (hit >= 0) {
            seen[(size_t)hit] = true;
            ZoneTweenState& z = s_zoneTweens[(size_t)hit];
            const float dl = z.currentOuterRect.left   - newTarget.left;
            const float dt_ = z.currentOuterRect.top    - newTarget.top;
            const float dr_ = z.currentOuterRect.right  - newTarget.right;
            const float db = z.currentOuterRect.bottom - newTarget.bottom;
            const bool changed = (fabsf(dl) > kZoneTweenEpsilonPx ||
                                  fabsf(dt_) > kZoneTweenEpsilonPx ||
                                  fabsf(dr_) > kZoneTweenEpsilonPx ||
                                  fabsf(db) > kZoneTweenEpsilonPx);
            z.targetOuterRect = newTarget;
            if (changed) {
                // bump active count only on the false→true edge. Mid-tween retarget (was
                // already animating) keeps the count unchanged: the entry stays "active,"
                // just with a new target.
                if (!z.animating) ++s_anyTweenActiveCount;
                z.startOuterRect = z.currentOuterRect;  // freeze interpolation origin
                z.animating      = true;
                z.tweenStartT    = now;
                if (Editor_DragTraceEnabled()) {
                    wchar_t tb[256];
                    _snwprintf_s(tb, _TRUNCATE,
                        L"[glazeline] drag: tween-retarget zone='%ls' "
                        L"from=(%.1f,%.1f,%.1f,%.1f) to=(%.1f,%.1f,%.1f,%.1f)\n",
                        z.zoneId.c_str(),
                        z.currentOuterRect.left, z.currentOuterRect.top,
                        z.currentOuterRect.right, z.currentOuterRect.bottom,
                        newTarget.left, newTarget.top,
                        newTarget.right, newTarget.bottom);
                    Editor_DragTrace(tb);
                }
            }
        } else {
            // new zone (profile switch, env-hook bootstrap, or future add). Two seedings
            // depending on bootstrap state:
            //   • firstPopulation → snap (current = target, animating = false).
            //     Editor-entry semantics: zones appear at their compiled positions on the
            //     first editor-mode frame, no animation.
            //   • else → bloom-from-target-center (current = zero-rect at target's center,
            //     animating = true). Zones materialize over kZoneTweenDurationSec,
            //     expanding outward to full size. Reads as a cinematic "instruments
            //     arriving" cue, consistent across profile switch and any future add-zone
            //     flow.
            ZoneTweenState z;
            z.zoneId          = d.zoneId;
            z.targetOuterRect = newTarget;
            if (firstPopulation) {
                z.currentOuterRect = newTarget;
                z.startOuterRect   = newTarget;
                z.animating        = false;
            } else {
                const float cx = (newTarget.left + newTarget.right ) * 0.5f;
                const float cy = (newTarget.top  + newTarget.bottom) * 0.5f;
                z.currentOuterRect = D2D1_RECT_F{cx, cy, cx, cy};
                z.startOuterRect   = z.currentOuterRect;
                z.animating        = true;
                z.tweenStartT      = now;
                // new entry begins in the animating state, so the edge here is
                // unconditional false→true (the just-default-constructed entry above had
                // animating=false).
                ++s_anyTweenActiveCount;
            }
            s_zoneTweens.push_back(z);
            seen.push_back(true);  // keep index alignment for the drop pass below
        }
    }

    // Drop entries whose zoneId is no longer in the rebuilt debugRects. If an in-flight
    // drag's zoneId is among the dropped, cancel the drag. identity match is zoneId-keyed.
    for (size_t i = s_zoneTweens.size(); i-- > 0; ) {
        if (!seen[i]) {
            const std::wstring& gone = s_zoneTweens[i].zoneId;
            if (s_dragMode.active && !s_dragMode.zoneId.empty() &&
                s_dragMode.zoneId == gone) {
                Editor_CancelDrag(L"recompile-invalidated");
            }
            // decrement on drop of an animating entry (the true→false edge for the active
            // count; the per-entry flag disappears with the erase).
            if (s_zoneTweens[i].animating) --s_anyTweenActiveCount;
            s_zoneTweens.erase(s_zoneTweens.begin() + (ptrdiff_t)i);
        }
    }

    // The drag-candidate state is idx-keyed (debugRect[i] index — torn down
    // here unconditionally because indices are invalidated by every recompile).
    if (s_dragCandidate.active && !s_dragMode.active) {
        Editor_CancelDrag(L"recompile-invalidated");
    }
}

void Editor_AdvanceZoneTweens(float dt)
{
    if (g_editorMode != EditorMode::LayoutEdit) return;
    // V15-3.1 — snap-back teardown check. Hoisted ABOVE the s_zoneTweens.empty() early-exit
    // because snap-back can be in flight even when no zone tweens are pending (e.g., on ESC
    // cancel from a static scene with no concurrent reflow). Runs every editor frame for
    // ~200ms after a rejection cancel; the per-frame cadence is supplied by main.cpp's
    // PeekMessage idle-render loop (paint fires every iteration when no messages are
    // pending) so no new tick infrastructure is needed (P21 framework pay-down — existing
    // render driver carries snap-back animation without additional cost).
    //
    // V15-3.1 (revised) — rejection-flash → snap-back state transition. The two-beat
    // animation runs as a sequential state machine driven entirely by g_animTime
    // elapsed-time checks (Arm 4 design): flash → snap-back → cleared. Branch order
    // matters: flash-transition runs BEFORE snap-back-teardown so a single tick can fire
    // BOTH transitions if frame pacing skips beyond kFlashDurationSec mid-flash (degenerate
    // edge — shouldn't occur at 165fps target with 150ms+200ms windows, but the ordering is
    // belt-and-suspenders).
    if (s_dragMode.flashActive) {
        const float elapsedFl = (float)g_animTime - s_dragMode.flashStartT;
        if (elapsedFl >= kFlashDurationSec) {
            // Flash beat complete. Transition to snap-back without any gap — the
            // snap-back's first frame paints in the same render pass that clears
            // flashActive, so the user sees a single seamless handoff from "red tint at
            // cursor" to "ghost flying back to source." snap-back start/target rects are
            // already populated (arm time); we only need to pivot the active flag and reset
            // the snap-back clock.
            s_dragMode.flashActive    = false;
            s_dragMode.snapBackActive = true;
            s_dragMode.snapBackStartT = (float)g_animTime;
            if (Editor_DragTraceEnabled()) {
                Editor_DragTrace(L"[glazeline] drag: flash complete\n");
            }
        }
    }
    if (s_dragMode.snapBackActive) {
        const float elapsedSb = (float)g_animTime - s_dragMode.snapBackStartT;
        if (elapsedSb >= kSnapBackDurationSec) {
            // Animation complete. Leaf has been at source slot since
            // Shape C'/C''/C''' restore + ApplyFullLayoutPipeline ran
            // at arm time; teardown is a state wipe only. Trace and
            // pre-dirty cache mirror the Editor_CancelDrag teardown
            // signature so any harness asserting on cancel-cleanup
            // sees identical post-state regardless of snap-back path.
            if (Editor_DragTraceEnabled()) {
                Editor_DragTrace(L"[glazeline] drag: snap-back complete\n");
            }
            s_dragMode               = EditorDragMode{};
            s_dragPreDirtyProfileIdx = -1;
            s_dragPreDirty           = false;
        }
    }
    if (s_zoneTweens.empty()) return;
    (void)dt;  // not used directly — interpolation is parametric on g_animTime
    const float now = (float)g_animTime;
    for (ZoneTweenState& z : s_zoneTweens) {
        if (!z.animating) continue;
        const float elapsed = now - z.tweenStartT;
        const float t = (kZoneTweenDurationSec > 0.0f)
            ? std::min(1.0f, std::max(0.0f, elapsed / kZoneTweenDurationSec))
            : 1.0f;
        const float e = Editor_EaseOutCubic(t);
        // Parametric lerp from the frozen start (captured at retarget) to the current
        // target.
        D2D1_RECT_F&       c = z.currentOuterRect;
        const D2D1_RECT_F& s = z.startOuterRect;
        const D2D1_RECT_F& g = z.targetOuterRect;
        c.left   = s.left   + (g.left   - s.left  ) * e;
        c.top    = s.top    + (g.top    - s.top   ) * e;
        c.right  = s.right  + (g.right  - s.right ) * e;
        c.bottom = s.bottom + (g.bottom - s.bottom) * e;
        const bool done =
            fabsf(c.left   - g.left)   <= kZoneTweenEpsilonPx &&
            fabsf(c.top    - g.top)    <= kZoneTweenEpsilonPx &&
            fabsf(c.right  - g.right)  <= kZoneTweenEpsilonPx &&
            fabsf(c.bottom - g.bottom) <= kZoneTweenEpsilonPx;
        if (done) {
            c = g;
            z.animating = false;
            // true→false edge: the outer `if (!z.animating) continue;` at the top of the
            // loop guarantees we reach this line only when the entry was animating, so the
            // decrement is unconditional.
            --s_anyTweenActiveCount;
            if (Editor_DragTraceEnabled()) {
                wchar_t tb[160];
                _snwprintf_s(tb, _TRUNCATE,
                    L"[glazeline] drag: tween-complete zone='%ls' rect=(%.1f,%.1f,%.1f,%.1f)\n",
                    z.zoneId.c_str(), g.left, g.top, g.right, g.bottom);
                Editor_DragTrace(tb);
            }
        }
    }
}

// ─── Pure hit-test / handle helpers ────────────────────────────────────────

D2D1_RECT_F Editor_DebugRectBounds(const LayoutDebugRect& d)
{
    return D2D1_RECT_F{d.outerX, d.outerY,
                       d.outerX + d.outerW, d.outerY + d.outerH};
}

// file-static helper. Live-lookup of a ProfileLayout's outer canvas rect from the active
// profile's debugRects. Walks debugRects matching root-or-nested container shape:
//   • Root container: editChild == nullptr, editParent == pc.
//   • Nested container: editChild != nullptr, editChild->nested.get() == pc.
// O(N) per WM_MOUSEMOVE where N is debugRect count (~10-30 per profile); negligible cost
// relative to the rest of the drag-handling work in the same tick. Returns zero-rect on
// miss; callers treat zero-rect as "parent not yet in debugRects" (transient between
// recompile + first post-recompile WM_MOUSEMOVE).
static D2D1_RECT_F Editor_LookupParentOuterCanvas(ProfileLayout* pc)
{
    if (!pc) return D2D1_RECT_F{0, 0, 0, 0};
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return D2D1_RECT_F{0, 0, 0, 0};
    for (const auto& d : p->debugRects) {
        if (d.editChild == nullptr && d.editParent == pc)
            return Editor_DebugRectBounds(d);
        if (d.editChild && d.editChild->nested.get() == pc)
            return Editor_DebugRectBounds(d);
    }
    return D2D1_RECT_F{0, 0, 0, 0};
}

// a — dormant container-drag helpers. Three static functions sized for 6b-b activation;
// 6b-a ships them as dead-code per the plumbing-slice precedent (V15-4a established).
// [[maybe_unused]] suppresses the unused-static warning until 6b-b wires them in.
//
//   Editor_IsContainerInSubtree
//     DFS over ProfileLayout::children::nested. Returns true iff `needle`
//     is `haystack` itself or any descendant container. 6b-b activates
//     from Editor_FindCrossContainerDest's candidate loop as the cyclic-
//     drop gate (a container cannot be dropped into itself or any of its
//     descendants — creates a tree cycle).
//
//   Editor_LookupContainerOuterCanvas
//     Mirrors Editor_LookupParentOuterCanvas (above), keyed differently —
//     walks debugRects for the entry whose nested ProfileLayout equals
//     `target`, or whose editParent equals `target` (the root container
//     case). 6b-b activates from the container ghost render (source rect
//     for the translate vector) and from the snap-back arm's target
//     lookup (post-restore source slot's compiled outerRect).
//
//   Editor_ZoneIsDescendantOfContainer
//     Walks the debugRects parentIdx chain upward from the leaf entry
//     with matching zoneId. Returns true iff any ancestor's editChild
//     ::nested or editParent equals `root`. 6b-b activates from the
//     container ghost render branch's descendant filter (selects which
//     of g_zones to translate-render at the cursor anchor).
static bool Editor_IsContainerInSubtree(const ProfileLayout* needle,
                                        const ProfileLayout* haystack)
{
    if (!needle || !haystack) return false;
    // Iterative DFS via explicit stack so 6b-a dormancy grep returns ONLY
    // the signature site (no self-recursive call site). Typical container
    // subtrees are 2-4 levels deep with < 20 nodes total, so a small
    // reserved capacity dominates the runtime cost.
    std::vector<const ProfileLayout*> stack;
    stack.reserve(16);
    stack.push_back(haystack);
    while (!stack.empty()) {
        const ProfileLayout* cur = stack.back();
        stack.pop_back();
        if (cur == needle) return true;
        for (const auto& ch : cur->children) {
            if (ch.nested) stack.push_back(ch.nested.get());
        }
    }
    return false;
}

static D2D1_RECT_F Editor_LookupContainerOuterCanvas(ProfileLayout* target)
{
    if (!target) return D2D1_RECT_F{0, 0, 0, 0};
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return D2D1_RECT_F{0, 0, 0, 0};
    for (const auto& d : p->debugRects) {
        if (d.editChild && d.editChild->nested.get() == target)
            return Editor_DebugRectBounds(d);
        // Root container case: editChild is null, editParent points to
        // the profile's ProfileLayout root.
        if (d.editChild == nullptr && d.editParent == target)
            return Editor_DebugRectBounds(d);
    }
    return D2D1_RECT_F{0, 0, 0, 0};
}

bool Editor_ZoneIsDescendantOfContainer(const std::wstring& zoneId,
                                        const ProfileLayout* root)
{
    if (zoneId.empty() || !root) return false;
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return false;
    const auto& dr = p->debugRects;
    int idx = -1;
    for (int i = 0; i < (int)dr.size(); ++i) {
        if (!dr[(size_t)i].isContainer && dr[(size_t)i].zoneId == zoneId) {
            idx = i;
            break;
        }
    }
    if (idx < 0) return false;
    // Walk parentIdx chain upward. Each ancestor entry is a container;
    // a match on editChild->nested (nested-container case) or editParent
    // (root case) confirms descent. Loop terminates at parentIdx < 0
    // (root has no parent index) regardless of match.
    int cur = dr[(size_t)idx].parentIdx;
    while (cur >= 0 && cur < (int)dr.size()) {
        const auto& a = dr[(size_t)cur];
        const ProfileLayout* anc = (a.editChild && a.editChild->nested)
                                    ? a.editChild->nested.get()
                                    : a.editParent;
        if (anc == root) return true;
        cur = a.parentIdx;
    }
    return false;
}

// V15-1 — pure-auto Grid predicate. A Grid is "pure-auto" iff no child has hasCol authored
// (hasCol/hasRow are paired by parse-time validation, so checking hasCol suffices).
// Children may still carry colSpan/rowSpan > 1 — span alone does NOT make a Grid mixed
// (Padded Dashboard's ep_e is the canonical case).
static bool Editor_GridIsPureAuto(const ProfileLayout* pl)
{
    if (!pl || pl->type != LayoutType::Grid) return false;
    for (const auto& ch : pl->children) if (ch.hasCol) return false;
    return true;
}

// V15-3 — Flag A reauthor primitive.
//
//   Cleared unconditionally:
//     size, hasSize, flex, hasFlex
//     width, hasWidth, height, hasHeight
//     col, hasCol, row, hasRow
//     colSpan ← 1, rowSpan ← 1
//   Set per dest type AFTER clear:
//     Grid:       leave at (0, false)          (cell sizing takes over)
//   Preserved (semantic intent travels):
//     zoneId, nested, align
//
// User-edit override path: after V15-3 commits, the user can resize the leaf via the
// existing resize-handle path (mutates size / width / height back to explicit pixels).
//
// Idempotent for same-type-to-same-type (Column→Column / Row→Row / Grid→Grid): a
// Column-authored leaf coming from one Column has flex=1 already, so the clear-then-set
// produces an identical leaf; V13 multi-hop verification exercises this path.
//
// Helper sits between Editor_GridIsPureAuto and CrossContainerDest because it's invoked
// from the same WM_MOUSEMOVE cross-container pathway and references no types those don't
// already require.
static void Editor_ReauthorLeafForDestContainer(LayoutChild& leaf,
                                                LayoutType destType)
{
    // Clear sizing fields wholesale — single source of truth for
    // "this leaf has no dest-type-specific authoring anymore."
    leaf.size      = 0.0f;
    leaf.flex      = 0.0f;
    leaf.hasSize   = false;
    leaf.hasFlex   = false;
    leaf.width     = 0.0f;
    leaf.height    = 0.0f;
    leaf.hasWidth  = false;
    leaf.hasHeight = false;
    leaf.col       = 0;
    leaf.row       = 0;
    leaf.hasCol    = false;
    leaf.hasRow    = false;
    leaf.colSpan   = 1;
    leaf.rowSpan   = 1;
    // zoneId, nested, align deliberately untouched. Align is cross-container user intent
    // (Start/Center/End reads semantically the same regardless of dest type).

    // Per-destination default.
    if (destType == LayoutType::Column || destType == LayoutType::Row) {
        leaf.flex    = 1.0f;
        leaf.hasFlex = true;
    }
}

// V15-4a — 3-state result for the cross-container hit-test. Valid → caller commits via
// existing reauthor + erase+insert + reflow branch. Rejected → caller persists drag-mode +
// sets hover-rejection state (V15-4b) and the LBUP arm fires drop-rejected when release
// lands on the rejected target. NoHit → caller collapses to drop-rejected cancel (cursor is
// outside every container; same semantic as today's "return false" path). RejectionReason
// carries the failure class so the LBUP cancel emits a trace suffix distinguishing
// NonSibling / MixedGrid / MinSize; ignored when result != Rejected.
//
// Enums forward-declared above the anonymous namespace (above line 295) so EditorDragMode
// can use RejectionReason as a field default; this is the canonical site for the doc-block.
//
// V15-1 — destination descriptor returned by Editor_FindCrossContainerDest. Replaces the
// pre-V15-1 two-out-pointer signature so the function can also communicate "this
// destination was grown during qualification" back to the caller. didAutoGrow + origRows +
// origColumns + growAxis are populated when wouldOverflow fired and the dest's rows/columns
// were mutated; the caller mirrors them into s_dragMode for the Editor_CancelDrag Shape C''
// un-grow primitive. V15-4a — extended with result + rejReason so the caller can
// distinguish Valid (commit) from Rejected/NoHit (cancel) and later (V15-4b)
// Rejected-from-NoHit for hover feedback.
struct CrossContainerDest {
    ProfileLayout* dest         = nullptr;
    int            destDbgIdx   = -1;
    bool           didAutoGrow  = false;
    int            origRows     = 0;
    int            origColumns  = 0;
    wchar_t        growAxis     = 0;   // L'R' / L'C' / 0
    CrossContainerResult result    = CrossContainerResult::NoHit;
    RejectionReason      rejReason = RejectionReason::NonSibling;
};

// b — R-D-3 recursive container-fit predicate. Speculatively compiles `container` against
// an (availW × availH) outer rect using CompileLinear-style squeeze math. Returns false iff
// any LEAF descendant's major dim falls below kMinLeafReadableHeightPx. R-D-3 shape:
// Column/Row recursive (inner content checked); Grid sub-containers conservative-pass
// (assume children fit) per the ratifier's LOC trade. Mirrors PredictMinSizeOk's
// CompileLinear math but operates on the dragged container's OWN children, not dest's, with
// `availW/H` as the predicted compiled outer rect.
//
// Padding deliberately not subtracted: a padded container is treated as if its full outer
// dim is available to children. The resulting false-negative (drops allowed where padded
// interior produces sub-threshold leaves) is in spirit with R-D-3's "trade a few
// corner-case rejections for ~15 LOC saved" framing.
//
// Recursion: each child with `nested` non-null recurses with its predicted (childW,
// childH). Depth bounded by tree depth (~2-4 in production). Iterative DFS would save the
// self-call; kept recursive because the predicate's logic flows naturally with the call
// stack and depth is bounded.
static bool Editor_PredictContainerFitsAt(const ProfileLayout* container,
                                          float availW, float availH)
{
    if (!container) return true;
    if (container->type == LayoutType::Grid ||
        container->type == LayoutType::Unset)
        return true;
    const bool axisIsX = (container->type == LayoutType::Row);
    const float majorLen = axisIsX ? availW : availH;
    const float crossLen = axisIsX ? availH : availW;
    if (majorLen <= 0.0f || crossLen <= 0.0f) return false;
    float sumFixed = 0.0f, sumFlex = 0.0f;
    for (const auto& ch : container->children) {
        if (ch.hasSize) sumFixed += ch.size;
        if (ch.hasFlex) sumFlex  += ch.flex;
    }
    const int   n        = (int)container->children.size();
    // Row containers consume columnGap; Column containers consume rowGap. axisIsX captured
    // immediately above. Legacy single-gap data has rowGap==columnGap, so this is
    // byte-identical pre-split.
    const int   axisGap  = axisIsX ? container->columnGap : container->rowGap;
    const float totalGap = (float)(axisGap * std::max(0, n - 1));
    float aFlex = std::max(0.0f, majorLen - sumFixed - totalGap);
    float squeezeRatio = 1.0f;
    if (sumFixed + totalGap > majorLen + 0.5f) {
        const float availForFixed = std::max(0.0f, majorLen - totalGap);
        squeezeRatio = (sumFixed > 0.0f) ? availForFixed / sumFixed : 1.0f;
        aFlex = 0.0f;
    }
    for (const auto& ch : container->children) {
        float major = 0.0f;
        if      (ch.hasSize)                    major = ch.size * squeezeRatio;
        else if (ch.hasFlex && sumFlex > 0.0f)  major = (ch.flex / sumFlex) * aFlex;
        if (ch.nested) {
            const float childW = axisIsX ? major : crossLen;
            const float childH = axisIsX ? crossLen : major;
            if (!Editor_PredictContainerFitsAt(ch.nested.get(), childW, childH))
                return false;
        } else if (major < kMinLeafReadableHeightPx) {
            return false;
        }
    }
    return true;
}

// V15-4a — Column/Row min-size predicate. Replicates the CompileLinear squeeze math
// (layout_compile.cpp) on a speculative post-drop child list (existing dest->children +
// incoming reauthored leaf at flex=1, matching Editor_ReauthorLeafForDestContainer).
// Returns true iff every resulting child major dimension stays at or above
// kMinLeafReadableHeightPx. Threshold applied uniformly to Column (major=height) and Row
// (major=width) per V15-4 Flag 4 ratification. Permissive on unexpected inputs (null
// pointers, non-linear dest type) — V15-4a is a refactor; defensive false-positives are
// acceptable (drops at least as many as today), defensive false-negatives are not.
//
// b — `draggedContainer` parameter (nullable). When non-null AND the existing flat-children
// + incoming-leaf checks pass, additionally invokes Editor_PredictContainerFitsAt on the
// dragged container at the predicted incoming geometry (R-D-3). Leaf drags pass nullptr and
// behave byte-identically to V15-4a.
static bool Editor_PredictMinSizeOk(const ProfileLayout* dest,
                                    const LayoutDebugRect& destRect,
                                    const ProfileLayout* sourceParent,
                                    int sourceSlotIdx,
                                    const ProfileLayout* draggedContainer = nullptr)
{
    if (!dest || !sourceParent) return true;
    if (dest->type != LayoutType::Column && dest->type != LayoutType::Row) return true;
    if (sourceSlotIdx < 0 ||
        sourceSlotIdx >= (int)sourceParent->children.size()) return true;
    const bool axisIsX = (dest->type == LayoutType::Row);
    const float majorLen = axisIsX ? destRect.innerW : destRect.innerH;
    float sumFixed = 0.0f, sumFlex = 0.0f;
    for (const auto& ch : dest->children) {
        if (ch.hasSize) sumFixed += ch.size;
        if (ch.hasFlex) sumFlex  += ch.flex;
    }
    sumFlex += 1.0f;  // incoming reauthored leaf (Column/Row → flex=1)
    const int   n        = (int)dest->children.size() + 1;
    // axisIsX captured above; Row → columnGap, Column → rowGap.
    const int   axisGap  = axisIsX ? dest->columnGap : dest->rowGap;
    const float totalGap = (float)(axisGap * std::max(0, n - 1));
    float aFlex = std::max(0.0f, majorLen - sumFixed - totalGap);
    float squeezeRatio = 1.0f;
    if (sumFixed + totalGap > majorLen + 0.5f) {
        const float availForFixed = std::max(0.0f, majorLen - totalGap);
        squeezeRatio = (sumFixed > 0.0f) ? availForFixed / sumFixed : 1.0f;
        aFlex = 0.0f;
    }
    for (const auto& ch : dest->children) {
        float major = 0.0f;
        if      (ch.hasSize)                    major = ch.size * squeezeRatio;
        else if (ch.hasFlex && sumFlex > 0.0f)  major = (ch.flex / sumFlex) * aFlex;
        if (major < kMinLeafReadableHeightPx) return false;
    }
    const float incoming = (sumFlex > 0.0f) ? (1.0f / sumFlex) * aFlex : 0.0f;
    if (incoming < kMinLeafReadableHeightPx) return false;
    // b — R-D-3 container fit recursion.
    if (draggedContainer) {
        const float crossLen = axisIsX ? destRect.innerH : destRect.innerW;
        const float occW = axisIsX ? incoming : crossLen;
        const float occH = axisIsX ? crossLen : incoming;
        if (!Editor_PredictContainerFitsAt(draggedContainer, occW, occH))
            return false;
    }
    return true;
}

// V15-4a — Grid post-grow min-size predicate (Flag 3 conservative gate). Computes
// uniform-cell dimensions for the proposed post-grow Grid (postRows × postColumns) and
// rejects when either axis would produce sub-threshold cells. V15-1 grow proceeds only when
// both dims clear; sub-threshold predicted growth becomes a Rejected.MinSize candidate at
// the caller. Audit predicts zero canonical profiles trigger this — the gate exists for
// small-window degenerate cases.
static bool Editor_PredictGridGrowMinSizeOk(const ProfileLayout* dest,
                                            const LayoutDebugRect& destRect,
                                            int postRows, int postColumns)
{
    if (!dest || postRows <= 0 || postColumns <= 0) return true;
    // Grid uses both gaps. Horizontal pool consumes columnGap between columns; vertical
    // pool consumes rowGap between rows.
    const float gapW  = (float)(dest->columnGap * std::max(0, postColumns - 1));
    const float gapH  = (float)(dest->rowGap    * std::max(0, postRows    - 1));
    const float cellW = (destRect.innerW - gapW) / (float)postColumns;
    const float cellH = (destRect.innerH - gapH) / (float)postRows;
    return cellW >= kMinLeafReadableHeightPx &&
           cellH >= kMinLeafReadableHeightPx;
}

// file-static helper. Cross-container drop-target enumeration. Given the current cursor
// position (canvas coords), find a sibling container of s_dragMode.parentContainer (i.e., a
// peer container under the same grandparent) whose outer rect contains the cursor.
//
// V15-4a — return shape pivoted from bool to 3-state. Writes out.result = Valid / Rejected
// / NoHit. Rejected carries rejReason ∈ {NonSibling, MixedGrid, MinSize}. Caller
// distinguishes Valid (commit) from Rejected/NoHit (cancel in V15-4a; persist + feedback in
// V15-4b). Enumeration extended to all containers cursor is inside (drops the pre-V15-4a
// parentIdx == grandIdx filter) so non-sibling containers surface as Rejected.NonSibling
// instead of silent NoHit. V15-4a behavior is preserved because the caller collapses
// Rejected and NoHit to the same drop-rejected cancel.
//
// Selection rule: a Valid hit returns immediately. Otherwise the last Rejected candidate
// encountered in the loop wins (most-recent cursor-containing container; matches the user's
// likely intent when V15-4b surfaces hover feedback). NoHit only when the cursor is inside
// zero containers other than source-parent.
static void Editor_FindCrossContainerDest(D2D1_POINT_2F cursor,
                                          CrossContainerDest& out)
{
    out = CrossContainerDest{};  // result = NoHit by default
    if (!s_dragMode.parentContainer) return;
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return;
    const auto& dr = p->debugRects;

    int currentIdx = -1;
    for (int i = 0; i < (int)dr.size(); ++i) {
        const auto& d = dr[(size_t)i];
        if ((d.editChild == nullptr && d.editParent == s_dragMode.parentContainer) ||
            (d.editChild && d.editChild->nested.get() == s_dragMode.parentContainer))
        { currentIdx = i; break; }
    }
    if (currentIdx < 0) return;
    // V15-4a — grandIdx may be -1 (root parent has no grandparent). Loop below still
    // iterates; the sibling check folds grandIdx<0 into the NonSibling classification so
    // root-parent drags produce Rejected .NonSibling for every other container (pre-V15-4a
    // returned NoHit immediately; V15-4a's caller collapses Rejected→cancel, preserving
    // behavior).
    const int grandIdx = dr[(size_t)currentIdx].parentIdx;

    bool haveRejected = false;
    CrossContainerDest rejected;
    auto markRejected = [&](ProfileLayout* dest, int dbgIdx, RejectionReason r) {
        rejected = CrossContainerDest{};
        rejected.dest       = dest;
        rejected.destDbgIdx = dbgIdx;
        rejected.result     = CrossContainerResult::Rejected;
        rejected.rejReason  = r;
        haveRejected = true;
    };

    for (int i = 0; i < (int)dr.size(); ++i) {
        if (i == currentIdx) continue;
        const auto& d = dr[(size_t)i];
        if (!d.isContainer) continue;
        if (cursor.x < d.outerX || cursor.x >= d.outerX + d.outerW) continue;
        if (cursor.y < d.outerY || cursor.y >= d.outerY + d.outerH) continue;
        ProfileLayout* dest = (d.editChild && d.editChild->nested)
                              ? d.editChild->nested.get()
                              : nullptr;
        if (!dest) continue;

        // b — cyclic-drop gate. Container dragged into itself OR any of its descendants is
        // a structural impossibility (creates a tree cycle). Runs BEFORE the NonSibling
        // check so the descendant case is attributed to CyclicDrop (more specific) rather
        // than NonSibling (cursor over a descendant is non-sibling by tree structure, but
        // the user-mental-model class is "you can't drop a container into itself"). Leaf
        // drags skip this gate trivially via the draggedContainerPtr null check.
        if (s_dragMode.isContainerDrag && s_dragMode.draggedContainerPtr &&
            Editor_IsContainerInSubtree(dest, s_dragMode.draggedContainerPtr))
        {
            markRejected(dest, i, RejectionReason::CyclicDrop);
            continue;
        }

        // V15-4a — sibling-only enforcement demoted from enumeration filter to
        // Rejected.NonSibling. Behavior preserved at caller (Rejected collapses to cancel).
        if (grandIdx < 0 || d.parentIdx != grandIdx) {
            markRejected(dest, i, RejectionReason::NonSibling);
            continue;
        }
        // V15-1 3j-ii mixed-Grid lockout demoted to Rejected.MixedGrid.
        if (dest->type == LayoutType::Grid && !Editor_GridIsPureAuto(dest)) {
            markRejected(dest, i, RejectionReason::MixedGrid);
            continue;
        }
        // V15-1 capacity gate (Grid) preserved; V15-4a Step 5 inserts post-grow min-size
        // gate ahead of the row/column mutation. Span-aware: used += colSpan*rowSpan per
        // existing child; incoming reads the dragged leaf's spans from source parent.
        // R-extra (i) sticky: when wouldOverflow AND s_dragMode.didAutoGrow, skip this
        // candidate (gesture's one allotted grow already spent).
        CrossContainerDest cand;
        cand.dest       = dest;
        cand.destDbgIdx = i;
        if (dest->type == LayoutType::Grid &&
            s_dragMode.parentContainer &&
            s_dragMode.prospectiveSlotIdx >= 0 &&
            s_dragMode.prospectiveSlotIdx <
                (int)s_dragMode.parentContainer->children.size())
        {
            const LayoutChild& incoming =
                s_dragMode.parentContainer->children
                    [(size_t)s_dragMode.prospectiveSlotIdx];
            int used = 0;
            for (const auto& ch : dest->children)
                used += ch.colSpan * ch.rowSpan;
            const int capacity      = dest->rows * dest->columns;
            const int incomingCells = incoming.colSpan * incoming.rowSpan;
            if (used + incomingCells > capacity) {
                if (s_dragMode.didAutoGrow) continue;
                wchar_t axis = L'R';
                if      (dest->rows == 1 && dest->columns > 1) axis = L'C';
                else if (dest->columns == 1 && dest->rows > 1) axis = L'R';
                const int amount = std::max(1,
                    (axis == L'R') ? incoming.rowSpan : incoming.colSpan);
                const int postR = (axis == L'R') ? dest->rows + amount : dest->rows;
                const int postC = (axis == L'R') ? dest->columns       : dest->columns + amount;
                if (!Editor_PredictGridGrowMinSizeOk(dest, d, postR, postC)) {
                    markRejected(dest, i, RejectionReason::MinSize);
                    continue;
                }
                cand.origRows    = dest->rows;
                cand.origColumns = dest->columns;
                cand.growAxis    = axis;
                if (axis == L'R') dest->rows    += amount;
                else              dest->columns += amount;
                cand.didAutoGrow = true;
            }
        }

        // b — Grid container-fit conservative-pass. Per R-D-3 ratification, container drops
        // into Grid dest rely on the shallow PredictGridGrowMinSizeOk cell-dim gate above
        // (cell ≥ 24 px); no recursive descent into the dragged container's content for
        // Grid dest. Trade-off: drops allowed where the cell fits the container but
        // interior leaves squeeze < 24 px in the dragged Col/Row's compiled cell. Edge
        // case; acceptable per the ratifier's LOC trade. Col/Row dest's PredictMinSizeOk
        // below DOES recurse via the new draggedContainer param (R-D-3 active arm).

        // V15-4a — Column/Row min-size predicate. Speculative squeeze math;
        // Rejected.MinSize when any post-drop child would fall below
        // kMinLeafReadableHeightPx in the major axis.
        if ((dest->type == LayoutType::Column || dest->type == LayoutType::Row) &&
            !Editor_PredictMinSizeOk(dest, d,
                                     s_dragMode.parentContainer,
                                     s_dragMode.prospectiveSlotIdx,
                                     s_dragMode.isContainerDrag
                                         ? s_dragMode.draggedContainerPtr
                                         : nullptr))
        {
            markRejected(dest, i, RejectionReason::MinSize);
            continue;
        }

        cand.result = CrossContainerResult::Valid;
        out = cand;
        return;
    }

    if (haveRejected) out = rejected;
    // else: out stays at default-constructed NoHit
}

// cursor (client px) → authored-canvas coordinate helper. Free-drag was its only caller;
// resize handles on row/column/grid children compute their own coordinate mapping inline.

D2D1_RECT_F Editor_TweenedRectFor(const LayoutDebugRect& d)
{
    // lookup re-keyed to zoneId. Containers and root are excluded from the tween vector
    // (allocate/retarget filter on !isContainer && !zoneId.empty()); for those, fall
    // through to compiled bounds directly.
    if (d.isContainer || d.zoneId.empty()) return Editor_DebugRectBounds(d);
    for (const ZoneTweenState& z : s_zoneTweens) {
        if (z.zoneId != d.zoneId) continue;
        if (!z.animating) return Editor_DebugRectBounds(d);  // settled
        return z.currentOuterRect;                            // mid-tween
    }
    return Editor_DebugRectBounds(d);                         // not registered
}

// Content-side counterpart to Editor_TweenedRectFor. Differs in two ways:
//   1. Keyed by zoneId directly (content render iterates g_zones[]; it has a Zone& in
//      scope, not a LayoutDebugRect — converting Zone → LayoutDebugRect first would require
//      a second O(N) lookup that this entry point avoids).
//   2. Different fall-through contract: returns false (without writing `out`) for
//      unregistered / settled zones. The caller leaves naturalRects[i] at its
//      ZoneActualRect(...) value in that case, so the pre-3f compiled-position path runs
//      verbatim outside the tween window — preserving byte-identical settled rendering.
// Chrome continues to use Editor_TweenedRectFor; both paths read the same s_zoneTweens
// table but enter via different entry points (LayoutDebugRect-keyed vs zoneId-keyed). The
// two helpers stay structurally distinct on purpose: their fall-through contracts differ,
// and the duplication is one line of `for` loop (the lookup itself).
bool Editor_TryGetTweenedRectForZoneId(const std::wstring& zoneId,
                                       D2D1_RECT_F& out)
{
    if (zoneId.empty()) return false;
    for (const ZoneTweenState& z : s_zoneTweens) {
        if (z.zoneId != zoneId) continue;
        if (!z.animating) return false;  // settled → caller keeps naturalRects[i]
        out = z.currentOuterRect;        // mid-tween → substitute
        return true;
    }
    return false;                        // unregistered → caller keeps naturalRects[i]
}

// fast-out predicate (counter-backed, O(1)). See header doc for the counter-sync invariant:
// bumped/decremented at every false⇄true transition of the per-entry animating flag, reset
// on tween-vector clear. The counter and the per-entry flags flip together at the same call
// sites, so the two cannot drift.
bool Editor_AnyZoneTweenActive()
{
    return s_anyTweenActiveCount > 0;
}

// Second canonical instance. See header doc-block on editor_input.h for the architectural
// rationale. Four-condition gate: mode, kind, rectIdx range, zoneId match. Any miss returns
// false with `out` untouched, so the caller's naturalRects[i] stays at ZoneActualRect(...)
// — preserves byte-identical settled rendering for every non-resize frame and every
// non-dragged zone. Trace surface piggy-backs on GLAZELINE_RESIZE_SNAP_TRACE (same
// conceptual channel: in-flight resize preview state); the V4-V7 harness asserts the
// resize-parity-substituted line appears during a drag.
bool Editor_TryGetResizePreviewRectForZoneId(const std::wstring& zoneId,
                                              D2D1_RECT_F& out)
{
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    if (g_editorDragKind != EditorDragKind::Resize) return false;
    if (zoneId.empty()) return false;
    const DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return false;
    if (g_editorDragRectIdx < 0 ||
        g_editorDragRectIdx >= (int)p->debugRects.size()) return false;
    if (p->debugRects[(size_t)g_editorDragRectIdx].zoneId != zoneId) return false;
    out = D2D1_RECT_F{
        g_editorPreviewX,
        g_editorPreviewY,
        g_editorPreviewX + g_editorPreviewW,
        g_editorPreviewY + g_editorPreviewH
    };
    if (Editor_ResizeSnapTraceEnabled()) {
        wchar_t tb[256];
        _snwprintf_s(tb, _TRUNCATE,
            L"[glazeline] resize-parity zone='%ls' preview=(%.2f,%.2f,%.2f,%.2f)\n",
            zoneId.c_str(), out.left, out.top, out.right, out.bottom);
        Editor_ResizeSnapTrace(tb);
    }
    return true;
}

// drag-time visual-affordance accessor. The dragged zone gets two render treatments per
// frame: phantom outline at the pre-drag anchor, and a 0.30-alpha dim layer wrapping its
// content render. Both surfaces read from s_dragMode.anchorOuterRect; this accessor is the
// single gate the Render zone loop uses to learn (a) whether any zone in the current
// iteration is the dragged one and (b) where its anchor lives. Container drags
// (s_dragMode.zoneId empty) intentionally fall through — the phantom + dim affordance is
// leaf-only, matching the tween primitive's leaf-only scope. Runtime mode trivially returns
// false because s_dragMode.active is never set outside editor input handlers.
bool Editor_GetActiveDragAnchorForZoneId(const std::wstring& zoneId,
                                         D2D1_RECT_F& out)
{
    if (!s_dragMode.active) return false;
    if (zoneId.empty() || s_dragMode.zoneId != zoneId) return false;
    out = s_dragMode.anchorOuterRect;
    return true;
}

// recompile-postlude selection-restore accessor. Container drags (empty zoneId) and runtime
// mode (active==false) intentionally fall through to false; only leaf-zone drags need the
// restore (containers don't get selection halos in the current chrome).
bool Editor_GetActiveDragZoneIdForSelectionRestore(std::wstring& out)
{
    if (!s_dragMode.active) return false;
    if (s_dragMode.zoneId.empty()) return false;
    out = s_dragMode.zoneId;
    return true;
}

// drag-affordance predicates. Three thin accessors on s_dragMode that externalize just
// enough state for the halo render path (main.cpp) and hover-suppression gate
// (editor_input.cpp:OnMouseMove) to drive the chrome-side destination-affordance. Kept
// narrow on purpose — the file-static s_dragMode is the single source of truth for drag
// state; these wrappers expose only what's needed without leaking the struct shape.
//
// Single-predicate unification (Editor_DragHasProspectiveMutation): every reorder code path
// in OnMouseMove maintains the prospectiveSlotIdx mutation invariant uniformly — Row/Column
// midpoint walk, Grid auto-flow containment, container drag-reorder, identity-suppression
// (early-returns BEFORE the prospective mutation, so the predicate stays
// false-positive-clean), pre-first-midpoint-cross (initialized equal at drag entry, line
// 1257-1258), and cancel-on-exit (resets via default-constructed EditorDragMode{}). One
// predicate reads coherent state across six distinct entry points.
bool Editor_IsDragActive()
{
    return s_dragMode.active;
}

bool Editor_DragHasProspectiveMutation()
{
    if (!s_dragMode.active) return false;
    // V15-3.1 — snap-back placeholder visibility (D5). During the snap-back window the leaf
    // has been moved back to its source slot by Shape C', and the ghost flies from cursor
    // toward that slot. The placeholder pulse renders at the source slot as an "incoming
    // target" affordance — same arrival cue the user sees during forward drag. Prospective
    // / original slot indices read equal post-Shape-C' (because the leaf is back at
    // origin), so the pre-V15-3.1 predicate would suppress the halo. Returning true
    // unconditionally during snap-back rearms the placeholder; Editor_IsActiveDragZone
    // keeps the rect-source branch focused on the dragged zone's compiled rect (= source
    // slot). Cleared automatically when snap-back teardown wipes s_dragMode in
    // Editor_AdvanceZoneTweens.
    if (s_dragMode.flashActive || s_dragMode.snapBackActive) return true;
    return s_dragMode.prospectiveSlotIdx != s_dragMode.originalSlotIdx;
}

bool Editor_IsActiveDragZone(const std::wstring& zoneId)
{
    // Empty zoneId guard: container drags (isContainerDrag==true) carry an empty
    // s_dragMode.zoneId tween-primitive contract; an empty-id LayoutDebugRect (also
    // containers) must not collide on a string-equal match. The halo cluster only renders
    // for leaf selections in the current chrome anyway, so the guard is
    // belt-and-suspenders.
    return s_dragMode.active && !zoneId.empty() && s_dragMode.zoneId == zoneId;
}

// V15-3.1 (revised) — rejection-flash render gate. Single-state predicate consumed by the
// ghost render path to switch from the normal ghost color to kEditorRejectionFlashColor
// during the 150ms flash beat. Decoupled from the geometry accessor
// (Editor_TryGetGhostRectForZoneId) per the audit Arm 3 (b) call — accessor returns
// geometry only; color is queried separately. Stays false during snap-back interpolation
// (snap-back animates position, not color, per D4) and during active drag.
bool Editor_DragGhostIsFlashing()
{
    return s_dragMode.active && s_dragMode.flashActive;
}

bool Editor_IsHoverRejectionActive()
{
    return s_dragMode.active &&
           (s_dragMode.hoverRejectedContainer != nullptr ||
            s_dragMode.inNoHitTransit);
}

int Editor_GetHoverTintDebugRectIdx(const std::vector<LayoutDebugRect>& dr)
{
    if (!s_dragMode.active) return -1;
    // (1) Explicit Rejected container — match the V15-4b setter target.
    if (s_dragMode.hoverRejectedContainer) {
        for (int i = 0; i < (int)dr.size(); ++i) {
            const auto& d = dr[(size_t)i];
            if (!d.isContainer) continue;
            ProfileLayout* dc = (d.editChild && d.editChild->nested)
                                ? d.editChild->nested.get()
                                : d.editParent;
            if (dc == s_dragMode.hoverRejectedContainer) return i;
        }
    }
    // (2) NoHit transit — fall back to whatever debugRect cursor is over
    // (deepest, non-root, non-dragged). Lets leaves like ks_panel tint red so the user sees
    // the rejection signal during transit.
    if (s_dragMode.inNoHitTransit) {
        const float cx = s_dragMode.cursorCanvas.x;
        const float cy = s_dragMode.cursorCanvas.y;
        int deepIdx = -1;
        int deepDepth = -1;
        for (int i = 0; i < (int)dr.size(); ++i) {
            const auto& d = dr[(size_t)i];
            if (d.editChild == nullptr) continue;            // skip root
            if (!s_dragMode.zoneId.empty() &&
                d.zoneId == s_dragMode.zoneId) continue;     // skip dragged
            if (cx < d.outerX || cx > d.outerX + d.outerW) continue;
            if (cy < d.outerY || cy > d.outerY + d.outerH) continue;
            if (d.depth > deepDepth) { deepDepth = d.depth; deepIdx = i; }
        }
        return deepIdx;
    }
    return -1;
}

// V15-4b — pointer-identity match against s_dragMode.hoverRejectedContainer. Same
// dual-shape lookup as Editor_LookupParentOuterCanvas: nested containers resolve via
// editChild->nested; root container resolves via editParent (its editChild is null).
// Returns false for non-container debugRects and when no drag is hovering a rejected
// target.
bool Editor_IsHoverRejectedContainer(const LayoutDebugRect& d)
{
    if (!s_dragMode.active) return false;
    if (!s_dragMode.hoverRejectedContainer) return false;
    if (!d.isContainer) return false;
    ProfileLayout* dc = (d.editChild && d.editChild->nested)
                        ? d.editChild->nested.get()
                        : d.editParent;
    return dc == s_dragMode.hoverRejectedContainer;
}

// Four gate conjuncts: active drag, leaf (not container), non-free-drag, zoneId match
// against the dragged zone. Resize is implicitly excluded (Resize never satisfies
// s_dragMode.active — EditorDragKind::Resize takes a separate code path).
//
// Ghost rect computation: cursor-centered, same dimensions as the passed-in natural rect.
// Centered means cursor is at the rect's midpoint (origin = cursor - size/2), so the cursor
// visually "holds" the middle of the dragged zone. Caller threads the natural rect through;
// no g_zones dependency inside the accessor.
bool Editor_TryGetGhostRectForZoneId(const std::wstring& zoneId,
                                     const D2D1_RECT_F& natural,
                                     D2D1_RECT_F& outGhostRect)
{
    if (!s_dragMode.active) return false;
    if (s_dragMode.isContainerDrag) return false;
    if (zoneId.empty() || s_dragMode.zoneId != zoneId) return false;
    // V15-3.1 (revised) — flash branch. Per D3 sequential beats: during the 150ms flash,
    // the ghost holds its cursor-anchored rect STATIC (no motion); only the render color
    // changes via Editor_DragGhostIsFlashing. After the flash ends,
    // Editor_AdvanceZoneTweens transitions flashActive=false → snapBackActive=true and the
    // snap-back branch below takes over for the spatial animation. The start rect is the
    // same value captured in snap-back arm (cursor-anchored at cancel moment with
    // source-slot dimensions), so flash + snap-back compose seamlessly — snap-back's first
    // frame is pixel-identical to flash's last frame, just with color reverting from
    // rejection-red back to the ghost's normal tone.
    if (s_dragMode.flashActive) {
        outGhostRect = s_dragMode.snapBackStartRect;
        return true;
    }
    // V15-3.1 — snap-back interpolation branch. When snap-back is armed, return the eased
    // lerp between the start rect (cursor-anchored at cancel moment) and the target rect
    // (post-restore source-slot compiled rect). Both rects were captured at
    // Editor_CancelDrag arm time so subsequent cursor movement during the animation doesn't
    // drift the start anchor. After elapsed >= duration, the lerp parameter clamps to 1.0
    // (last frame at target); Editor_AdvanceZoneTweens then wipes s_dragMode in the same
    // render pass, so this branch fires for at most one frame at the destination before the
    // gate above (s_dragMode.active) goes false.
    if (s_dragMode.snapBackActive) {
        const float elapsed = (float)g_animTime - s_dragMode.snapBackStartT;
        const float t = (kSnapBackDurationSec > 0.0f)
            ? std::min(1.0f, std::max(0.0f, elapsed / kSnapBackDurationSec))
            : 1.0f;
        const float e = Editor_EaseOutCubic(t);
        const D2D1_RECT_F& s = s_dragMode.snapBackStartRect;
        const D2D1_RECT_F& g = s_dragMode.snapBackTargetRect;
        outGhostRect.left   = s.left   + (g.left   - s.left  ) * e;
        outGhostRect.top    = s.top    + (g.top    - s.top   ) * e;
        outGhostRect.right  = s.right  + (g.right  - s.right ) * e;
        outGhostRect.bottom = s.bottom + (g.bottom - s.bottom) * e;
        return true;
    }
    const float w = natural.right - natural.left;
    const float h = natural.bottom - natural.top;
    outGhostRect.left   = s_dragMode.cursorCanvas.x - w * 0.5f;
    outGhostRect.top    = s_dragMode.cursorCanvas.y - h * 0.5f;
    outGhostRect.right  = outGhostRect.left + w;
    outGhostRect.bottom = outGhostRect.top + h;
    return true;
}

// b — container ghost geometry accessor. Mirrors Editor_TryGetGhostRectForZoneId's flash +
// snap-back composition but keyed by isContainerDrag instead of zoneId. Returns the src
// rect (compiled source-container outer rect) alongside the ghost rect so the caller in
// main.cpp can build the D2D translate matrix. The src rect derives from
// Editor_LookupContainerOuterCanvas (6b-a helper activated; Pattern-10 paired-extraction's
// second call site).
bool Editor_TryGetContainerGhostInfo(EditorContainerGhostInfo& out)
{
    if (!s_dragMode.active) return false;
    if (!s_dragMode.isContainerDrag || !s_dragMode.draggedContainerPtr) return false;
    const D2D1_RECT_F src =
        Editor_LookupContainerOuterCanvas(s_dragMode.draggedContainerPtr);
    if (src.right <= src.left || src.bottom <= src.top) return false;
    out.srcRect          = src;
    // anchor stays fixed at the pre-drag rect captured at threshold-cross (editor_input.cpp
    // sets s_dragMode.anchorOuterRect = Editor_DebugRectBounds(d) for both leaf and
    // container drags). The renderer reads this to paint the "you started here" phantom +
    // dim affordance.
    out.anchorRect       = s_dragMode.anchorOuterRect;
    out.draggedContainer = s_dragMode.draggedContainerPtr;
    const float w = src.right - src.left;
    const float h = src.bottom - src.top;
    if (s_dragMode.flashActive) {
        out.ghostRect = s_dragMode.snapBackStartRect;
        return true;
    }
    if (s_dragMode.snapBackActive) {
        const float elapsed = (float)g_animTime - s_dragMode.snapBackStartT;
        const float t = (kSnapBackDurationSec > 0.0f)
            ? std::min(1.0f, std::max(0.0f, elapsed / kSnapBackDurationSec))
            : 1.0f;
        const float e = Editor_EaseOutCubic(t);
        const D2D1_RECT_F& s = s_dragMode.snapBackStartRect;
        const D2D1_RECT_F& g = s_dragMode.snapBackTargetRect;
        out.ghostRect.left   = s.left   + (g.left   - s.left  ) * e;
        out.ghostRect.top    = s.top    + (g.top    - s.top   ) * e;
        out.ghostRect.right  = s.right  + (g.right  - s.right ) * e;
        out.ghostRect.bottom = s.bottom + (g.bottom - s.bottom) * e;
        return true;
    }
    out.ghostRect.left   = s_dragMode.cursorCanvas.x - w * 0.5f;
    out.ghostRect.top    = s_dragMode.cursorCanvas.y - h * 0.5f;
    out.ghostRect.right  = out.ghostRect.left + w;
    out.ghostRect.bottom = out.ghostRect.top + h;
    return true;
}

void Editor_HandleCenter(const D2D1_RECT_F& r, EditorHandle h,
                         float& cx, float& cy)
{
    const float mx = 0.5f * (r.left + r.right);
    const float my = 0.5f * (r.top  + r.bottom);
    switch (h) {
        case EditorHandle::NW: cx = r.left;  cy = r.top;    break;
        case EditorHandle::N:  cx = mx;      cy = r.top;    break;
        case EditorHandle::NE: cx = r.right; cy = r.top;    break;
        case EditorHandle::E:  cx = r.right; cy = my;       break;
        case EditorHandle::SE: cx = r.right; cy = r.bottom; break;
        case EditorHandle::S:  cx = mx;      cy = r.bottom; break;
        case EditorHandle::SW: cx = r.left;  cy = r.bottom; break;
        case EditorHandle::W:  cx = r.left;  cy = my;       break;
        default:               cx = mx;      cy = my;       break;
    }
}

bool Editor_HandleVisibleForParent(EditorHandle h, LayoutType pt, LayoutAlign align,
                                   int childIdx)
{
    // Main-axis LEADING edge — anchored by the solver's sequential placement. Column ⇒ top
    // (N family); Row ⇒ left (W family). Implementable only when a previous sibling exists
    // (childIdx ≥ 1).
    const bool mainLeading =
        (pt == LayoutType::Column &&
         (h == EditorHandle::N || h == EditorHandle::NW || h == EditorHandle::NE)) ||
        (pt == LayoutType::Row &&
         (h == EditorHandle::W || h == EditorHandle::NW || h == EditorHandle::SW));
    if (mainLeading && childIdx < 1) return false;

    // Cross-axis ALIGNMENT-ANCHORED edge — depends on lc->align. align=Center on Row/Column
    // has no fixed anchor (preview-vs-commit asymmetry remains); skip the hide branches and
    // leave all non-main-leading handles visible. Issue 3b: Grid+align=Center DOES have a
    // defined commit (lc->width/height shrinks toward cell center via ApplyCrossAxis), but
    // the N/W/S/E preview promises "edge follows cursor", and the commit doesn't honor that
    // — the leaf re-centers in its cell. Corners (NW/NE/SW/SE) stay visible — they drive
    // the orthogonal width+height pair and their commit is "shrink toward center" on both
    // axes simultaneously, which reads as the user expects (the rect just gets smaller, no
    // edge promise).
    if (align == LayoutAlign::Start) {
        if (pt == LayoutType::Column &&
            (h == EditorHandle::W || h == EditorHandle::SW)) return false;
        if (pt == LayoutType::Row &&
            (h == EditorHandle::N || h == EditorHandle::NE)) return false;
        if (pt == LayoutType::Grid &&
            (h == EditorHandle::N  || h == EditorHandle::NE || h == EditorHandle::NW ||
             h == EditorHandle::W  || h == EditorHandle::SW)) return false;
    } else if (align == LayoutAlign::End) {
        if (pt == LayoutType::Column &&
            (h == EditorHandle::E || h == EditorHandle::SE)) return false;
        if (pt == LayoutType::Row &&
            (h == EditorHandle::S || h == EditorHandle::SE)) return false;
        if (pt == LayoutType::Grid &&
            (h == EditorHandle::S  || h == EditorHandle::SE || h == EditorHandle::SW ||
             h == EditorHandle::E  || h == EditorHandle::NE)) return false;
    } else if (align == LayoutAlign::Center && pt == LayoutType::Grid) {
        if (h == EditorHandle::N || h == EditorHandle::S ||
            h == EditorHandle::E || h == EditorHandle::W) return false;
    }
    return true;
}

EditorHandle Editor_HandleAt(const D2D1_RECT_F& r, float px, float py,
                             float effectiveScale,
                             LayoutType parentType,
                             LayoutAlign childAlign,
                             int childIdx)
{
    const float s    = (effectiveScale > 0.0f) ? effectiveScale : 1.0f;
    const float tol  = kEditorHandleHit / s;
    const EditorHandle order[8] = {
        EditorHandle::NW, EditorHandle::NE, EditorHandle::SE, EditorHandle::SW,
        EditorHandle::N,  EditorHandle::E,  EditorHandle::S,  EditorHandle::W,
    };
    for (EditorHandle h : order) {
        // hidden handles are not hit-testable. Critical safety — otherwise the user can
        // grab an invisible handle at the last-known visible position and trigger the
        // broken commit path. visibility now slot-aware (main-leading family enabled at
        // slot ≥ 1 for split-pane); childIdx threaded through.
        if (!Editor_HandleVisibleForParent(h, parentType, childAlign, childIdx)) continue;
        float cx, cy;
        Editor_HandleCenter(r, h, cx, cy);
        if (fabsf(px - cx) <= tol &&
            fabsf(py - cy) <= tol) {
            return h;
        }
    }
    return EditorHandle::None;
}

LPCWSTR Editor_HandleCursor(EditorHandle h)
{
    switch (h) {
        case EditorHandle::NW: case EditorHandle::SE: return IDC_SIZENWSE;
        case EditorHandle::NE: case EditorHandle::SW: return IDC_SIZENESW;
        case EditorHandle::N:  case EditorHandle::S:  return IDC_SIZENS;
        case EditorHandle::E:  case EditorHandle::W:  return IDC_SIZEWE;
        default: return IDC_ARROW;
    }
}

int FindDeepestRectAt(const std::vector<LayoutDebugRect>& rects,
                      float px, float py)
{
    int picked = -1;
    int pickedDepth = -1;
    for (int i = (int)rects.size() - 1; i >= 0; --i) {
        const auto& d = rects[(size_t)i];
        const float x0 = d.outerX, y0 = d.outerY;
        const float x1 = d.outerX + d.outerW, y1 = d.outerY + d.outerH;
        if (px >= x0 && px < x1 && py >= y0 && py < y1) {
            if (d.depth > pickedDepth) { picked = i; pickedDepth = d.depth; }
        }
    }
    return picked;
}

// ─── Drag commit / preview ─────────────────────────────────────────────────

bool Editor_CommitDrag(HWND hwnd)
{
    // Begin was called at LBDOWN-on-handle (in LBUTTONDOWN); every early-bail guard below
    // means "drag started but commit can't land" → abort the pending pre-snapshot so the
    // next gesture's Begin starts clean. The first guard (kind != Resize) is the only one
    // where Begin was NEVER called, but Editor_Undo_Abort is idempotent so calling it
    // unconditionally costs nothing and keeps the bail-discipline mechanical and
    // grep-uniform.
    if (g_editorDragKind != EditorDragKind::Resize) { Editor_Undo_Abort(); return false; }
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) { Editor_Undo_Abort(); return false; }
    if (g_editorDragRectIdx < 0) { Editor_Undo_Abort(); return false; }
    DisplayProfile& p = *pp;
    if (g_editorDragRectIdx >= (int)p.debugRects.size()) { Editor_Undo_Abort(); return false; }
    LayoutDebugRect& src = p.debugRects[(size_t)g_editorDragRectIdx];
    LayoutChild* lc = src.editChild;
    ProfileLayout* parent = src.editParent;
    if (!lc || !parent) { Editor_Undo_Abort(); return false; }  // root container — no edit target.

    const float newW = std::max(0.0f, g_editorPreviewW);
    const float newH = std::max(0.0f, g_editorPreviewH);

    // Parent layout type determines which axis is "main" (size/flex).
    // Grid: both axes are cross — set width AND height independently.
    const LayoutType pt = parent->type;
    const EditorHandle h = g_editorDragHandle;
    const bool wChanged = (h == EditorHandle::E || h == EditorHandle::W ||
                           h == EditorHandle::NE || h == EditorHandle::SE ||
                           h == EditorHandle::NW || h == EditorHandle::SW);
    const bool hChanged = (h == EditorHandle::N || h == EditorHandle::S ||
                           h == EditorHandle::NE || h == EditorHandle::SE ||
                           h == EditorHandle::NW || h == EditorHandle::SW);

    // Item 1d — split-pane commit for main-axis-leading handles (N family on Column, W
    // family on Row) at slot ≥ 1. All OTHER slots in parent->children are byte-pinned per
    // the solver invariant (audit §1.1) — Σsize unchanged, aFlex unchanged for flex
    // siblings.
    const int  childIdx = src.editChildIdx;
    const bool isNFamily = (h == EditorHandle::N || h == EditorHandle::NE ||
                            h == EditorHandle::NW);
    const bool isWFamily = (h == EditorHandle::W || h == EditorHandle::NW ||
                            h == EditorHandle::SW);
    const bool splitColumn = (pt == LayoutType::Column && isNFamily &&
                              childIdx >= 1 &&
                              childIdx < (int)parent->children.size() &&
                              g_editorDragStartPrevSiblingMajorSize > 0.0f);
    const bool splitRow    = (pt == LayoutType::Row && isWFamily &&
                              childIdx >= 1 &&
                              childIdx < (int)parent->children.size() &&
                              g_editorDragStartPrevSiblingMajorSize > 0.0f);

    if (pt == LayoutType::Row) {
        if (wChanged) {
            if (splitRow) {
                const float delta = g_editorDragStartOuterW - newW;
                LayoutChild& prev = parent->children[(size_t)(childIdx - 1)];
                prev.size    = std::max(0.0f,
                    g_editorDragStartPrevSiblingMajorSize + delta);
                prev.hasSize = true;
                prev.flex    = 0.0f;
                prev.hasFlex = false;
            }
            lc->size    = newW;
            lc->hasSize = true;
            lc->flex    = 0.0f;
            lc->hasFlex = false;
        }
        if (hChanged) {
            lc->height    = newH;
            lc->hasHeight = true;
        }
    } else if (pt == LayoutType::Column) {
        if (hChanged) {
            if (splitColumn) {
                const float delta = g_editorDragStartOuterH - newH;
                LayoutChild& prev = parent->children[(size_t)(childIdx - 1)];
                prev.size    = std::max(0.0f,
                    g_editorDragStartPrevSiblingMajorSize + delta);
                prev.hasSize = true;
                prev.flex    = 0.0f;
                prev.hasFlex = false;
            }
            lc->size    = newH;
            lc->hasSize = true;
            lc->flex    = 0.0f;
            lc->hasFlex = false;
        }
        if (wChanged) {
            lc->width    = newW;
            lc->hasWidth = true;
        }
    } else if (pt == LayoutType::Grid) {
        if (wChanged) { lc->width  = newW; lc->hasWidth  = true; }
        if (hChanged) { lc->height = newH; lc->hasHeight = true; }
    }
    // B: absolute resize-commit branch retired with the layout type.

    // g_editorDirty deleted. Dirty signal is now derived from the per-profile diff in
    // editor_persist.cpp at read time — the mutation above is what makes the profile
    // diverge from canonical, and every read (toolbar badge, status pip, banner, on-close
    // prompt) walks the diff fresh. No latch to set here.

    // Remember the editChild so we can re-find the selection after rebuild.
    const LayoutChild* keepSel = lc;

    // capture zoneId BEFORE the pipeline rebuilds debugRects, and commit the (pre, post)
    // pair onto the undo stack. The pre-snapshot was captured at LBDOWN-on-handle
    // (Editor_Undo_Begin); current g_cfg is the post-state (lc->size/width/height already
    // mutated above, plus potentially the previous sibling for split-pane). Commit's
    // internal diff drops the entry if the gesture turned out to be a no-op.
    const std::wstring selZoneIdForUndo = src.zoneId;
    Editor_Undo_Commit(g_activeProfileIdx, selZoneIdForUndo);

    // Drag state reset BEFORE pipeline run — the pipeline clears
    // g_editorSelectIdx etc. anyway, so this is just precautionary.
    g_editorDragKind   = EditorDragKind::None;
    g_editorDragHandle = EditorHandle::None;
    g_editorDragRectIdx = -1;

    ApplyFullLayoutPipeline();

    // Restore selection by editChild pointer match.
    if (DisplayProfile* after = Editor_ActiveProfileMut()) {
        const auto& dr = after->debugRects;
        for (int i = 0; i < (int)dr.size(); ++i) {
            if (dr[(size_t)i].editChild == keepSel) {
                g_editorSelectIdx = i;
                // Skip the fade-in animation on re-select; the user already
                // had this rect selected — no need to flash.
                g_editorSelectT = 1.0f;
                break;
            }
        }
    }

    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

void Editor_UpdateDragPreview(POINT clientPt)
{
    if (g_editorDragKind != EditorDragKind::Resize) return;
    // mouse deltas are in client-pixel space, but the resize operates in canvas space. With
    // fit-scale<1.0 (Stacked 10 inside a ~998-px interior compresses to ~0.54×) a one-pixel
    // screen drag corresponds to (1/scale) canvas units — divide deltas by the viewport's
    // effectiveScale so the handle tracks the cursor exactly at any fit-scale. Runtime mode
    // / 1:1 editor → scale==1.0 → identity.
    float effScale = 1.0f;
    if (g_rt) {
        const float winW = g_rt->GetSize().width;
        const EditorViewport vp = Editor_ResolveViewport(winW);
        if (vp.effectiveScale > 0.0f) effScale = vp.effectiveScale;
    }
    const float dx = (float)(clientPt.x - g_editorDragStart.x) / effScale;
    const float dy = (float)(clientPt.y - g_editorDragStart.y) / effScale;
    float x = g_editorDragStartOuterX;
    float y = g_editorDragStartOuterY;
    float w = g_editorDragStartOuterW;
    float h = g_editorDragStartOuterH;
    const EditorHandle hd = g_editorDragHandle;

    // Item 1c — split-pane preview floor. For N/W family on slot ≥ 1, the commit co-mutates
    // the previous sibling's main-axis size. Preview must clamp the main-axis cursor delta
    // so the prev sibling can't shrink past 24 px — otherwise preview promises growth the
    // commit can't deliver (prev floors at 24, dragged stops growing). Sentinel 0 ⇒ no
    // prev-sibling clamp (slot 0 N/W is gated hidden, so this path never engages there).
    // The clamp binds only in the GROW-DRAGGED direction:
    //   • N family on Column: cursor UP (dy < 0) shrinks prev. Clamp dy ≥ -(prev − 24).
    //   • W family on Row:    cursor LEFT (dx < 0) shrinks prev. Clamp dx ≥ -(prev − 24).
    // The opposite direction (cursor DOWN on N / RIGHT on W) grows prev and is bounded only
    // by the dragged child's own 24-px floor, applied below.
    float dx_eff = dx;
    float dy_eff = dy;
    if (g_editorDragStartPrevSiblingMajorSize > 0.0f) {
        const float floor_minus = -(g_editorDragStartPrevSiblingMajorSize - 24.0f);
        if (hd == EditorHandle::N || hd == EditorHandle::NE || hd == EditorHandle::NW) {
            dy_eff = std::max(dy, floor_minus);
        }
        if (hd == EditorHandle::W || hd == EditorHandle::NW || hd == EditorHandle::SW) {
            dx_eff = std::max(dx, floor_minus);
        }
    }

    // East/West edges adjust width + x; North/South adjust height + y. Anchor-opposite math
    // (W/N back-derive x/y from startDim − newDim) preserves the trailing-edge anchor when
    // the floor binds. Properties/inspector editing (future slice) bypasses this floor.
    if (hd == EditorHandle::E  || hd == EditorHandle::NE || hd == EditorHandle::SE) {
        w = std::max(24.0f, g_editorDragStartOuterW + dx);
    }
    if (hd == EditorHandle::W  || hd == EditorHandle::NW || hd == EditorHandle::SW) {
        const float newW = std::max(24.0f, g_editorDragStartOuterW - dx_eff);
        x = g_editorDragStartOuterX + (g_editorDragStartOuterW - newW);
        w = newW;
    }
    if (hd == EditorHandle::S  || hd == EditorHandle::SE || hd == EditorHandle::SW) {
        h = std::max(24.0f, g_editorDragStartOuterH + dy);
    }
    if (hd == EditorHandle::N  || hd == EditorHandle::NE || hd == EditorHandle::NW) {
        const float newH = std::max(24.0f, g_editorDragStartOuterH - dy_eff);
        y = g_editorDragStartOuterY + (g_editorDragStartOuterH - newH);
        h = newH;
    }

    // Clamp the cross-axis preview dimension to the parent's interior captured at drag-mode
    // entry, so the ghost shows the final committed result rather than promising
    // width/height the solver will silently clamp at LBUP. Applies only on the GROW
    // direction — shrink doesn't overflow avail. Clamps both axes generically; the per-axis
    // "do we have a clamp source" check (innerW/innerH > 0) means parents that don't need a
    // cross-axis clamp on a given axis (e.g. Column main-axis Y, Row main-axis X) get no
    // spurious clamp because the corresponding inner-dim source is the SAME parent inner —
    // clamping main-axis grow to parent inner is also honest (flex sibling absorbs grow but
    // visible result is bounded by parent inner). Main-axis-leading handles are hidden
    // anyway, so the S / E generic clamp here is the load-bearing case.
    if (g_editorDragStartParentInnerW > 0.0f && w > g_editorDragStartParentInnerW) {
        w = g_editorDragStartParentInnerW;
    }
    if (g_editorDragStartParentInnerH > 0.0f && h > g_editorDragStartParentInnerH) {
        h = g_editorDragStartParentInnerH;
    }
    // main-axis preview clamp. Tighter than 3b's parentInner clamp above on the main axis:
    // accounts for sibling fixed sizes + gap allocation. Column → clamps h; Row → clamps w.
    // Grid leaves both 0 (cross-axis only; 3b's clamp suffices). Sentinel 0 ⇒ no main-axis
    // clamp at this drag site.
    if (g_editorDragStartSlotAvailW > 0.0f && w > g_editorDragStartSlotAvailW) {
        w = g_editorDragStartSlotAvailW;
    }
    if (g_editorDragStartSlotAvailH > 0.0f && h > g_editorDragStartSlotAvailH) {
        h = g_editorDragStartSlotAvailH;
    }

    // neighbor-edge resize-snap. After every existing clamp has settled the preview rect,
    // evaluate same-container siblings + parent interior as snap candidates on the active
    // drag axis. When the closest candidate sits within kEditorResizeSnapPx (6 canvas-px)
    // of the active edge, snap to it; recompute anchor-opposite via the same offset math
    // the existing 24-px floor block above uses.
    //
    // Suppression hierarchy:
    //   • automatic: hidden handles can't enter the Resize state machine in the first
    //     place.
    //   • automatic: the parent-inner clamp has already pinned the preview rect inside
    //     parent.inner. Out-of-range candidates fall outside kEditorResizeSnapPx and are
    //     rejected.
    //   • automatic via slotAvail clamp and dy_eff/dx_eff prev-sibling clamp.
    //   • + Center     — explicit early-out: any align=Center child (Row+/Column+/Grid+)
    //     skips snap entirely. Conservative; over-suppresses Row/Col+Center main-axis as a
    //     side effect of the parent Center-symmetry deferred halt.
    //   • each apply-snap branch checks newDim ≥ 24; target rejected if it would push below
    //     floor.
    //   • edgeSnapEngaged gates the grid-snap line below so the two snap systems never
    //     fight; commit consumes whatever preview produces ((b) — preview clamps the
    //     commit; the commit has no snap-aware code).
    //
    // Per-frame recompute. No file-static or global state. Walk size scales with
    // siblings-in-container (typical ≤ 16); cheap on every WM_MOUSEMOVE.
    bool edgeSnapEngaged = false;
    {
        DisplayProfile* ppS = Editor_ActiveProfileMut();
        if (ppS && g_editorDragRectIdx >= 0 &&
            g_editorDragRectIdx < (int)ppS->debugRects.size())
        {
            const auto& drS = ppS->debugRects;
            const LayoutDebugRect& sdS = drS[(size_t)g_editorDragRectIdx];
            const LayoutChild* lcS = sdS.editChild;
            if (lcS && lcS->align != LayoutAlign::Center) {
                const bool snapW = (hd == EditorHandle::W  || hd == EditorHandle::NW || hd == EditorHandle::SW);
                const bool snapE = (hd == EditorHandle::E  || hd == EditorHandle::NE || hd == EditorHandle::SE);
                const bool snapN = (hd == EditorHandle::N  || hd == EditorHandle::NE || hd == EditorHandle::NW);
                const bool snapS = (hd == EditorHandle::S  || hd == EditorHandle::SE || hd == EditorHandle::SW);
                float bxD = kEditorResizeSnapPx + 1.0f, bxT = 0.0f; bool haveX = false;
                float byD = kEditorResizeSnapPx + 1.0f, byT = 0.0f; bool haveY = false;
                auto consider = [](float cand, float edge,
                                   float& bestD, float& bestT, bool& have) {
                    const float d = std::fabs(cand - edge);
                    if (d < bestD) { bestD = d; bestT = cand; have = true; }
                };
                const float aL = x, aR = x + w, aT = y, aB = y + h;
                for (const auto& kr : drS) {
                    if (kr.parentIdx != sdS.parentIdx) continue;
                    if (kr.editChildIdx == sdS.editChildIdx) continue;
                    const float kL = kr.outerX, kR = kr.outerX + kr.outerW;
                    const float kT = kr.outerY, kB = kr.outerY + kr.outerH;
                    if (snapW) { consider(kL, aL, bxD, bxT, haveX); consider(kR, aL, bxD, bxT, haveX); }
                    if (snapE) { consider(kL, aR, bxD, bxT, haveX); consider(kR, aR, bxD, bxT, haveX); }
                    if (snapN) { consider(kT, aT, byD, byT, haveY); consider(kB, aT, byD, byT, haveY); }
                    if (snapS) { consider(kT, aB, byD, byT, haveY); consider(kB, aB, byD, byT, haveY); }
                }
                if (sdS.parentIdx >= 0 && sdS.parentIdx < (int)drS.size()) {
                    const auto& pdrS = drS[(size_t)sdS.parentIdx];
                    const float pL = pdrS.innerX, pR = pdrS.innerX + pdrS.innerW;
                    const float pT_ = pdrS.innerY, pB = pdrS.innerY + pdrS.innerH;
                    if (snapW) { consider(pL, aL, bxD, bxT, haveX); consider(pR, aL, bxD, bxT, haveX); }
                    if (snapE) { consider(pL, aR, bxD, bxT, haveX); consider(pR, aR, bxD, bxT, haveX); }
                    if (snapN) { consider(pT_, aT, byD, byT, haveY); consider(pB, aT, byD, byT, haveY); }
                    if (snapS) { consider(pT_, aB, byD, byT, haveY); consider(pB, aB, byD, byT, haveY); }
                }
                // Apply-snap gates. prevOk: when prev exists, the commit will set prev.size
                // = startPrev + (startOuter - newDim); require prev_after ≥ 24, i.e.,
                // newDim ≤ startOuter + startPrev - 24. Without this gate a snap candidate
                // inside kEditorResizeSnapPx of the post-dx_eff-clamp leading edge could
                // push prev below floor.
                const float prevMajor = g_editorDragStartPrevSiblingMajorSize;
                if (haveX && bxD <= kEditorResizeSnapPx) {
                    if (snapE) {
                        const float nw = bxT - x;
                        if (nw >= 24.0f) { w = nw; edgeSnapEngaged = true; }
                    } else if (snapW) {
                        const float nw = aR - bxT;
                        const bool prevOk = (prevMajor <= 0.0f) ||
                            (nw <= g_editorDragStartOuterW + prevMajor - 24.0f);
                        if (nw >= 24.0f && prevOk) { x = bxT; w = nw; edgeSnapEngaged = true; }
                    }
                }
                if (haveY && byD <= kEditorResizeSnapPx) {
                    if (snapS) {
                        const float nh = byT - y;
                        if (nh >= 24.0f) { h = nh; edgeSnapEngaged = true; }
                    } else if (snapN) {
                        const float nh = aB - byT;
                        const bool prevOk = (prevMajor <= 0.0f) ||
                            (nh <= g_editorDragStartOuterH + prevMajor - 24.0f);
                        if (nh >= 24.0f && prevOk) { y = byT; h = nh; edgeSnapEngaged = true; }
                    }
                }
                if (Editor_ResizeSnapTraceEnabled()) {
                    wchar_t tb[256];
                    swprintf_s(tb,
                        L"[glazeline] resize-snap: hd=%d engaged=%d "
                        L"x=%.1f y=%.1f w=%.1f h=%.1f "
                        L"bestX=(%.1f,%.2f) bestY=(%.1f,%.2f)\n",
                        (int)hd, edgeSnapEngaged ? 1 : 0, x, y, w, h,
                        haveX ? bxT : -1.0f, haveX ? bxD : -1.0f,
                        haveY ? byT : -1.0f, haveY ? byD : -1.0f);
                    Editor_ResizeSnapTrace(tb);
                }
            }
        }
    }

    // Default: 1 px precision (the cursor's pixel motion → exact pixel delta on the dragged
    // edge). Hold Shift to opt INTO 8 px grid snap — Figma / Photoshop / pixel-design-tool
    // convention where pixel precision is the default and snapping is a held-modifier
    // action. grid-snap also gated off when edge-snap engaged this frame: the two snap
    // systems must never fight or the snapped edge would quantize away from the neighbor
    // target.
    if (!edgeSnapEngaged && (GetKeyState(VK_SHIFT) & 0x8000)) {
        auto snap = [](float v) { return std::round(v / kEditorSnapGridPx) * kEditorSnapGridPx; };
        x = snap(x); y = snap(y); w = snap(w); h = snap(h);
    } else {
        // Pixel-precision rounding — quantize sub-pixel deltas (from the
        // effectiveScale division in the dx/dy computation above) to the
        // nearest whole pixel so a single cursor pixel maps to exactly
        // one zone pixel without sub-pixel drift accumulating across a
        // long drag.
        x = std::round(x); y = std::round(y);
        w = std::round(w); h = std::round(h);
    }

    g_editorPreviewX = x;
    g_editorPreviewY = y;
    g_editorPreviewW = w;
    g_editorPreviewH = h;
}

// ─── WndProc entry points ──────────────────────────────────────────────────

bool Editor_OnKeyDown(HWND hwnd, WPARAM wParam)
{
    // dock owner-modal input-pause gate.
    //
    // Paired with EnableWindow(mainHwnd, FALSE) at Open(). EnableWindow is the primary
    // pause — Win32 suppresses mouse + keyboard input to a disabled HWND at the OS level —
    // but it does NOT cover captured input: if a SetCapture-holder (drag-select, scrollbar
    // drag, etc.) existed at the moment of dock open, captured WM_MOUSE* messages keep
    // routing to that HWND regardless of enable state. The gates at the top of each
    // Editor_On* entry point close that bypass. The pair is defense in depth — either layer
    // alone covers the dominant case; both together cover every edge.
    //
    // Other Editor_On* entry points get the same gate as their first statement (see
    // Editor_OnKeyDown gate comment).
    if (Editor_DockWindow_IsOpen()) return true;
    // modal gate. While the unsaved-changes modal is up it owns all keyboard input — F3 /
    // Esc-deselect / [/]/\\ cycling are all suppressed until the user picks Save / Discard
    // / Cancel.
    if (Editor_Modal_IsActive()) return Editor_Modal_OnKeyDown(hwnd, wParam);
    // popup gate. While a popup is up its keyboard nav (↑/↓/Enter/Esc/→/←) owns the input.
    // Mirror the modal pattern — gates run in modal-first / popup-second / editor-third
    // order so a modal opened from inside a popup callback (right-click → Close) still wins
    // as soon as the popup tears down.
    if (Editor_Popup_IsActive()) return Editor_Popup_OnKeyDown(hwnd, wParam);
    // picker-third gate. Chain modal-first / popup-second / picker-third / editor-fourth —
    // keeps the floating-surface family input-gating consistent.
    if (Editor_ColorPicker_IsActive()) {
        if (Editor_ColorPicker_OnKeyDown(hwnd, wParam)) return true;
    }
    // Polish #8: font-picker fourth-gate. Same pattern.
    if (Editor_FontPicker_IsActive()) {
        if (Editor_FontPicker_OnKeyDown(hwnd, wParam)) return true;
    }
    // content-panel fifth-gate RETIRED. Content edit is now dock-hosted; the dock's WndProc
    // forwards content keys directly and is unreachable while main is disabled. F3 blocking
    // while the dock is open lives at the F3 keybind site (Editor_DockWindow_IsOpen check,
    // see the F3 handler below). Space-pan ready state. While VK_SPACE is held in editor
    // mode and no inspector field has focus, the cursor shows the grab affordance and an
    // LMB click+drag pans the canvas. Pressing Space inside an inspector field should still
    // type a space character, so the inspector-focus gate stays first. Gated on editor mode
    // so runtime keyboard handling is unchanged.
    if (wParam == VK_SPACE) {
        if (Editor_Inspector_HasFocus())                  return false;
        if (g_editorMode != EditorMode::LayoutEdit)       return false;
        if (!s_spaceHeld) {
            s_spaceHeld = true;
            SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    // keyboard zoom shortcuts.
    //   Shift+0 — actual size (1.0x), centered.
    //   Shift+1 — fit canvas in viewport.
    //   Shift+2 — zoom to selection (no-op when nothing selected).
    // Gated on editor mode + !inspector-focus so typing '!'/'@'/')' into a field still
    // works. The keys consume WM_KEYDOWN but the matching WM_CHAR isn't typed anywhere (no
    // consumer outside the inspector), so the side-effect is just the zoom command.
    if (g_editorMode == EditorMode::LayoutEdit &&
        !Editor_Inspector_HasFocus() &&
        (GetKeyState(VK_SHIFT) & 0x8000))
    {
        if (wParam == '0') {
            Editor_ResetZoom();
            Editor_ScrollbarsBumpInteract();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        if (wParam == '1') {
            Editor_FitCanvasInViewport();
            Editor_ScrollbarsBumpInteract();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        if (wParam == '2') {
            Editor_ZoomToSelection();
            Editor_ScrollbarsBumpInteract();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }
    // Ctrl+C / Ctrl+V — node clipboard keybinds. Field-edit text clipboard wins via the
    // main.cpp early-return: when the inspector has focus, Editor_Inspector_HandleKey
    // consumes Ctrl+C/V first (editor_inspector.cpp) and the editor router never sees them.
    // When no field is being typed in, these arms fire — same isolation pattern VK_DELETE
    // uses for node-delete vs char-delete.
    //
    // Ctrl+C only operates on leaves (container refusal in Editor_CopySelected); lifts the
    // container refusal. Ctrl+V is no-op-with-trace when the clipboard slot is empty
    // (Editor_PasteFromClipboard self-gates).
    if (g_editorMode == EditorMode::LayoutEdit && wParam == 'C' &&
        (GetKeyState(VK_CONTROL) & 0x8000) &&
        g_editorSelectIdx >= 0)
    {
        Editor_DispatchMenuCmd(hwnd, 34);  // Copy
        return true;
    }
    // Ctrl+X — cut. Same field-edit isolation as Ctrl+C/V via the main.cpp early-return:
    // when the inspector has focus, Editor_Inspector_HandleKey consumes Ctrl+X for text-cut
    // at editor_inspector.cpp before the editor router runs. Reaching this site means no
    // field is being typed in.
    if (g_editorMode == EditorMode::LayoutEdit && wParam == 'X' &&
        (GetKeyState(VK_CONTROL) & 0x8000) &&
        g_editorSelectIdx >= 0)
    {
        Editor_DispatchMenuCmd(hwnd, 33);  // Cut
        return true;
    }
    if (g_editorMode == EditorMode::LayoutEdit && wParam == 'V' &&
        (GetKeyState(VK_CONTROL) & 0x8000))
    {
        Editor_DispatchMenuCmd(hwnd, 35);  // Paste
        return true;
    }
    // VK_DELETE — node-delete keybind. Routes the same Editor_DeleteSelected handler the
    // Edit menu cmd-32 path and the tool-rail TRC_Delete button use. Gated on layout-edit
    // mode + non-empty selection.
    if (wParam == VK_DELETE &&
        g_editorMode == EditorMode::LayoutEdit &&
        g_editorSelectIdx >= 0)
    {
        Editor_DeleteSelected(hwnd);
        return true;
    }
    // F3 toggles the layout editor mode. Forces overlay on when entering (editor visuals
    // are layered on the overlay path). Esc while in editor mode cancels the current
    // selection without leaving the mode.
    if (wParam == VK_F3) {
        Editor_DispatchMenuCmd(hwnd, 8);
        return true;
    }
    if (wParam == VK_ESCAPE && g_editorMode == EditorMode::LayoutEdit) {
        // Esc: drop selection / cancel any in-flight drag.
        Editor_Inspector_OnCaptureLost();
        g_editorSelectIdx  = -1;
        g_editorSelectT    = 0.0f;
        g_editorDragKind   = EditorDragKind::None;
        g_editorDragHandle = EditorHandle::None;
        // also cancel any drag-candidate / drag-mode.
        Editor_CancelDrag(L"esc");
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    // Ctrl+Z / Ctrl+Shift+Z drive undo / redo against the active profile's per-profile
    // stack. Editor-mode only — the gestures that produced the entries are editor-only, and
    // Ctrl+Z in runtime would be either confusing (which profile?) or no-op (no edits to
    // undo). Mirrors Figma / Linear: an in-flight drag is canceled before the undo applies,
    // so Ctrl+Z mid-drag reads as "abort this gesture AND undo the prior commit" — the
    // user's expected mental model. Ctrl+Y redoes as well, as elsewhere on Windows.
    if (g_editorMode == EditorMode::LayoutEdit && (wParam == 'Z' || wParam == 'Y') &&
        (GetKeyState(VK_CONTROL) & 0x8000))
    {
        const bool shift = wParam == 'Y' || (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        Editor_Inspector_OnCaptureLost();
        // F44 fix flush typed-but-not-committed edit before Undo/Redo touches the
        // per-profile stack. Without this the typed digit would be lost (pre-F44 auto-flush
        // handled this implicitly; post-fix each disruptive command flushes explicitly).
        if (Editor_Inspector_HasFocus()) {
            Editor_Inspector_FlushOnFocusChange(hwnd);
        }
        // Cancel any in-flight drag first. Mirrors ESC's two-machine cleanup
        // (s_dragMode-class via Editor_CancelDrag; Resize-class via direct
        // g_editorDragKind zeroing). Editor_CancelDrag's chokepoint runs
        // Editor_Undo_Abort, so a half-finished gesture's pending pre is
        // dropped before we touch the stack — matches "one gesture, one
        // commit" granularity.
        if (g_editorDragKind != EditorDragKind::None) {
            // explicit abort for the Resize machine — same shape as the WM_CAPTURECHANGED
            // branch above; Editor_CancelDrag immediately below only chokepoints the
            // s_dragMode machine.
            Editor_Undo_Abort();
            g_editorDragKind   = EditorDragKind::None;
            g_editorDragHandle = EditorHandle::None;
            g_editorDragRectIdx = -1;
        }
        Editor_CancelDrag(L"undo-redo");
        if (shift) Editor_Redo(hwnd);
        else       Editor_Undo(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    // ']' / '[' / '\' cycle the selected debug rect while the overlay is on. No-op when
    // overlay off OR no active profile OR active profile has no debug rects. Selection
    // resets on every recompile (CompileProfileLayout).
    if (g_debugOverlay && (wParam == VK_OEM_4 || wParam == VK_OEM_6 || wParam == VK_OEM_5)) {
        // F44 fix flush typed-but-not-committed edit BEFORE selection cycles to a different
        // zone. The user's typed value is their intent; committing it on an attempted
        // cycling key preserves the intent regardless of whether the cycle ultimately
        // changes selection (e.g. n==0 case below).
        if (Editor_Inspector_HasFocus()) {
            Editor_Inspector_FlushOnFocusChange(hwnd);
        }
        if (DisplayProfile* p = Editor_ActiveProfileMut()) {
            const auto& dr = p->debugRects;
            const int n = (int)dr.size();
            if (n > 0) {
                if (wParam == VK_OEM_6)        // ']' → advance
                    g_selectedRectIdx = (g_selectedRectIdx < 0) ? 0
                                      : (g_selectedRectIdx + 1) % n;
                else if (wParam == VK_OEM_4)   // '[' → retreat
                    g_selectedRectIdx = (g_selectedRectIdx <= 0) ? (n - 1)
                                      : (g_selectedRectIdx - 1);
                else                            // '\' → clear
                    g_selectedRectIdx = -1;
                // keyboard cycling drives the editor selection too when editor mode is on.
                // Otherwise users entering editor mode would only have click-to-select, and
                // the inspector would never light up from ] / [.
                if (g_editorMode == EditorMode::LayoutEdit) {
                    g_editorSelectIdx = g_selectedRectIdx;
                    // Skip fade-in animation on keyboard cycling — the
                    // user expects instant feedback per keypress.
                    g_editorSelectT = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return true;
            }
        }
    }
    return false;
}

// VK_SPACE release tracks the space-pan ready state. If a space+LMB pan is in flight when
// Space is released, the pan continues until LMB up — releasing space mid-drag doesn't
// cancel (matches Photoshop / Illustrator). Other keys fall through; the WndProc dispatch
// returns false so DefWindowProc gets WM_KEYUP for its normal processing.
bool Editor_OnKeyUp(HWND hwnd, WPARAM wParam)
{
    if (Editor_DockWindow_IsOpen()) return true;   // see Editor_OnKeyDown gate comment
    if (wParam == VK_SPACE) {
        if (s_spaceHeld) {
            s_spaceHeld = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    return false;
}

// The key-up never arrives once another window has the keyboard.
void Editor_OnFocusLost(HWND hwnd)
{
    if (!s_spaceHeld) return;
    s_spaceHeld = false;
    InvalidateRect(hwnd, nullptr, FALSE);
}

bool Editor_OnMouseMove(HWND hwnd, LPARAM lParam)
{
    if (Editor_DockWindow_IsOpen()) return true;   // see Editor_OnKeyDown gate comment
    // modal gate. Modal needs winW/winH for hit-test — grabbed once and forwarded.
    if (Editor_Modal_IsActive()) {
        RECT rcM; GetClientRect(hwnd, &rcM);
        return Editor_Modal_OnMouseMove(hwnd, lParam,
                                        (float)(rcM.right - rcM.left),
                                        (float)(rcM.bottom - rcM.top));
    }
    // menu bar pre-gate (hover-while-open). Cursor moving over a DIFFERENT menu bar pill
    // while a dropdown is open swaps the dropdown without an extra click. Standard desktop
    // menu bar behavior. Fires BEFORE the popup gate so we get a chance to
    // dismiss-and-replace before the popup handler processes the hover for its own internal
    // state.
    if (s_openMenuBarCmd != -1 && Editor_Popup_IsActive()) {
        POINT ptMb = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        for (int i = 0; i < g_toolbarPillCount; ++i) {
            const D2D1_RECT_F& r = g_toolbarPills[i].r;
            const int c = g_toolbarPills[i].cmd;
            if (c >= 14 && c <= 17 && c != s_openMenuBarCmd &&
                ptMb.x >= r.left && ptMb.x <= r.right &&
                ptMb.y >= r.top  && ptMb.y <= r.bottom)
            {
                Editor_Popup_DismissImmediate();
                Editor_OpenMenuBarDropdown(hwnd, r, c);
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        }
        // Cursor not over a different menu pill → fall through to popup
        // gate; popup handles its own panel-interior hover state.
    }
    // popup gate. Popup hover updates feed the submenu-arm timer + the highlight visual;
    // same per-frame winW/winH thread as the modal.
    if (Editor_Popup_IsActive()) {
        RECT rcP; GetClientRect(hwnd, &rcP);
        return Editor_Popup_OnMouseMove(hwnd, lParam,
                                        (float)(rcP.right - rcP.left),
                                        (float)(rcP.bottom - rcP.top));
    }
    // picker-third gate.
    if (Editor_ColorPicker_IsActive()) {
        RECT rcCP; GetClientRect(hwnd, &rcCP);
        if (Editor_ColorPicker_OnMouseMove(hwnd, lParam,
                                            (float)(rcCP.right - rcCP.left),
                                            (float)(rcCP.bottom - rcCP.top)))
            return true;
    }
    // Polish #8: font-picker fourth-gate.
    if (Editor_FontPicker_IsActive()) {
        RECT rcFP; GetClientRect(hwnd, &rcFP);
        if (Editor_FontPicker_OnMouseMove(hwnd, lParam,
                                           (float)(rcFP.right - rcFP.left),
                                           (float)(rcFP.bottom - rcFP.top)))
            return true;
    }
    // content-panel fifth-gate RETIRED (dock-hosted). inspector drag-select gate. When a
    // field-drag is in flight, the inspector owns mouse-move and the canvas handlers below
    // don't run. The drag-select holds SetCapture(hwnd) so this path fires even when the
    // cursor leaves the inspector entirely. Returns false when no drag-select is active —
    // runtime mode + no-drag-select cases fall through to today's canvas paths
    // byte-identically.
    if (Editor_Inspector_HandleMouseMove(hwnd, lParam)) return true;
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return false;
    POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};

    // canvas pan in flight (MMB or Space+LMB). Cursor delta on screen → scroll delta in
    // canvas units via `screen_delta / zoom`. Negated so the canvas tracks the cursor (drag
    // right = canvas moves right = scroll decreases). Bumps the scrollbar visibility
    // timestamp so the bars fade in while panning.
    if (s_canvasPanSource != CanvasPanSource::None) {
        const float zoom = (g_editorUserZoom > 0.0f) ? g_editorUserZoom : 1.0f;
        g_editorScrollX = s_canvasPanStartScrollX -
                          (float)(pt.x - s_canvasPanStartCursor.x) / zoom;
        g_editorScrollY = s_canvasPanStartScrollY -
                          (float)(pt.y - s_canvasPanStartCursor.y) / zoom;
        SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
        Editor_ScrollbarsBumpInteract();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    // Space held but no drag yet — show the grab affordance cursor and
    // consume the move so canvas hover / handle hit-tests don't fire.
    if (s_spaceHeld) {
        SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
        return true;
    }

    // scrollbar drag + hover. Drag in flight: convert cursor delta on the drag axis to
    // scroll delta via the cached overflow/slack ratio. Otherwise refresh hover state on
    // each move so the thumb colour matches whether the cursor is on it.
    if (g_editorScrollDragAxis != EditorScrollDragAxis::None) {
        if (g_editorScrollDragAxis == EditorScrollDragAxis::Vertical) {
            const float delta = (float)pt.y - s_scrollDragStartCursor;
            g_editorScrollY = s_scrollDragStartScroll + delta * s_scrollDragRatio;
        } else {
            const float delta = (float)pt.x - s_scrollDragStartCursor;
            g_editorScrollX = s_scrollDragStartScroll + delta * s_scrollDragRatio;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (g_rt) {
        const float winW = g_rt->GetSize().width;
        const EditorViewport vp = Editor_ResolveViewport(winW);
        const EditorScrollbars sb = Editor_ResolveScrollbars(vp);
        const float px = (float)pt.x;
        const float py = (float)pt.y;
        const bool prevV = g_editorScrollHoverV;
        const bool prevH = g_editorScrollHoverH;
        g_editorScrollHoverV = sb.hasV &&
            px >= sb.vThumb.left && px < sb.vThumb.right &&
            py >= sb.vThumb.top  && py < sb.vThumb.bottom;
        g_editorScrollHoverH = sb.hasH &&
            px >= sb.hThumb.left && px < sb.hThumb.right &&
            py >= sb.hThumb.top  && py < sb.hThumb.bottom;
        if (g_editorScrollHoverV != prevV || g_editorScrollHoverH != prevH) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (g_editorScrollHoverV || g_editorScrollHoverH) {
            SetCursor(LoadCursor(nullptr, IDC_ARROW));
            return true;  // consume so canvas hover / selection don't fire
        }
    }

    if (g_editorDragKind == EditorDragKind::Resize) {
        Editor_UpdateDragPreview(pt);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // drag-candidate threshold check. When LBDOWN armed a candidate on a zone body, every
    // WM_MOUSEMOVE compares the canvas-space delta against (5 px / effectiveScale).
    if (s_dragCandidate.active || s_dragMode.active) {
        float effScale = 1.0f;
        {
            RECT rcMS; GetClientRect(hwnd, &rcMS);
            const EditorViewport _vpMS = Editor_ResolveViewport(
                (float)(rcMS.right - rcMS.left));
            if (_vpMS.effectiveScale > 0.0f) effScale = _vpMS.effectiveScale;
        }
        const float thr = kEditorDragThresholdPx / effScale;
        const D2D1_POINT_2F nowCanvas = Editor_ViewToCanvas((float)pt.x, (float)pt.y);
        if (s_dragCandidate.active && !s_dragMode.active) {
            const float dxC = fabsf(nowCanvas.x - s_dragCandidate.downCanvas.x);
            const float dyC = fabsf(nowCanvas.y - s_dragCandidate.downCanvas.y);
            if ((dxC + dyC) > thr) {
                DisplayProfile* pp2 = Editor_ActiveProfileMut();
                if (pp2 &&
                    s_dragCandidate.rectIdx >= 0 &&
                    s_dragCandidate.rectIdx < (int)pp2->debugRects.size())
                {
                    const auto& d = pp2->debugRects[(size_t)s_dragCandidate.rectIdx];
                    s_dragMode.zone            = d.editChild;  // may be null (root)
                    // pin zoneId as the stable identity key (the pointer above goes stale
                    // after the first children[] erase+insert). Empty for container/root
                    // grabs; the reorder-applicability gate keys off this.
                    s_dragMode.zoneId          = d.isContainer ? std::wstring() : d.zoneId;
                    s_dragMode.isContainerDrag = d.isContainer;
                    // a — pin Pattern-15-durable container identity. Set for container
                    // drags; nullptr otherwise. The unique_ptr pointee survives every
                    // LayoutChild move (cross-container, within-parent reorder, autoGrow),
                    // so this pointer is stable for the drag's lifetime. 6b-a writes only;
                    // 6b-b adds read sites.
                    s_dragMode.draggedContainerPtr =
                        (d.isContainer && d.editChild)
                            ? d.editChild->nested.get()
                            : nullptr;
                    s_dragMode.cursorCanvas    = nowCanvas;
                    s_dragMode.anchorOuterRect = Editor_DebugRectBounds(d);
                    // pin parent-container state for the reorder hit-test. parentContainer
                    // is the authoring tree node whose children[] we'll mutate;
                    // parentOuterCanvas is cached so the grace-margin check doesn't re-walk
                    // debugRects per WM_MOUSEMOVE. Root grab (zone==null) and any case
                    // where parentIdx<0 leave parentOuterCanvas at the default zero-rect,
                    // which the fall-through gate in the prospective-slot block will catch.
                    s_dragMode.parentContainer    = d.editParent;
                    // originalParent snapshot at threshold-cross for cross-parent revert.
                    // Equal to parentContainer at arm time; diverges when a cross-container
                    // move updates parentContainer to a sibling. Shape C' revert restores
                    // to originalParent.
                    s_dragMode.originalParent     = d.editParent;
                    s_dragMode.originalSlotIdx    = d.editChildIdx;
                    s_dragMode.prospectiveSlotIdx = d.editChildIdx;
                    // V15-2.2 — V15-2/V15-2.1 ghost content capture RETIRED. The new tier-6
                    // ghost path (Editor_TryGetGhostRectForZoneId) computes the ghost rect
                    // on-demand from cursorCanvas + the natural rect at render time; no
                    // per-gesture pre-capture needed. parentOuterCanvas snapshot dropped.
                    // Grace-exit check now lives-looks up parentContainer's debug rect each
                    // WM_MOUSEMOVE (Editor_LookupParentOuterCanvas) so the predicate tracks
                    // the dragged child's CURRENT parent, not the source parent (which
                    // would be stale after any cross-container move). Row/column/grid
                    // children use resize handles; coordinate-based repositioning dies with
                    // the absolute container that was its only host. Drag-to-reorder is the
                    // surviving drag gesture. Seed the dirty-flicker suppression cache
                    // BEFORE flipping active=true. Persist_IsProfileDirty itself
                    // short-circuits on s_dragMode.active, so calling it here observes the
                    // un-suppressed (real) dirty state, which is what we cache.
                    s_dragPreDirtyProfileIdx = g_activeProfileIdx;
                    s_dragPreDirty           = Persist_IsProfileDirty(g_activeProfileIdx);
                    // capture pre-snapshot for undo. One drag gesture = one undo entry;
                    // LBUP-side commit consumes the snapshot, Editor_CancelDrag's
                    // top-of-function abort discards it on any cancel path.
                    Editor_Undo_Begin(g_activeProfileIdx);
                    s_dragMode.active        = true;
                    if (Editor_DragTraceEnabled()) {
                        wchar_t tb[256];
                        swprintf_s(tb,
                            L"[glazeline] drag: mode-entered zone=%d "
                            L"origin=(%d,%d) cursor=(%d,%d) editChild=%p "
                            L"anchor=(%.1f,%.1f,%.1f,%.1f)\n",
                            s_dragCandidate.rectIdx,
                            (int)s_dragCandidate.downClient.x,
                            (int)s_dragCandidate.downClient.y,
                            (int)pt.x, (int)pt.y,
                            (void*)s_dragMode.zone,
                            s_dragMode.anchorOuterRect.left,
                            s_dragMode.anchorOuterRect.top,
                            s_dragMode.anchorOuterRect.right,
                            s_dragMode.anchorOuterRect.bottom);
                        Editor_DragTrace(tb);
                    }
                } else {
                    // Profile vanished between LBDOWN and the threshold-cross;
                    // bail.
                    Editor_CancelDrag(L"profile-vanished");
                }
            }
        }
        if (s_dragMode.active) {
            s_dragMode.cursorCanvas = nowCanvas;
            if (Editor_DragTraceEnabled()) {
                wchar_t tb[160];
                swprintf_s(tb,
                    L"[glazeline] drag: move cursor=(%d,%d) canvas=(%.1f,%.1f) "
                    L"zone=%p\n",
                    (int)pt.x, (int)pt.y,
                    nowCanvas.x, nowCanvas.y,
                    (void*)s_dragMode.zone);
                Editor_DragTrace(tb);
            }

            // B: free-drag preview retired with the absolute layout type. Drag now resolves
            // only to reorder (the gate below) or no-op fall-through.

            // ─── / 3a / 3d / 3j-i: prospective reorder ──
            // Fall-through gate. Reorder engages for:
            //   • Row / Column parents.
            //   • Grid parents whose every child is auto-flow — no hasCol anywhere in
            //     parentContainer->children.
            // Manual-coord profiles (parent type == None) ares territory; root grab has no
            // children-vector to reorder within (parentContainer null for root).
            //
            // gate switched from pointer-null check to zoneId.empty(). Empty zoneId means a
            // container was grabbed (its LayoutChild has nested instead of a zoneId). O(n)
            // on grid child count, evaluated per WM_MOUSEMOVE during drag; n is small (4-12
            // typical) so no caching is needed. Audit §1: no isAutoFlow flag exists on
            // LayoutChild — auto-flow is inferred from !hasCol.
            const LayoutType _parentType = s_dragMode.parentContainer
                ? s_dragMode.parentContainer->type
                : LayoutType::Unset;
            // V15-1 — predicate extracted to Editor_GridIsPureAuto. Behavior byte-identical
            // to the pre-V15-1 inlined loop.
            const bool gridIsAutoOnly =
                (_parentType == LayoutType::Grid) &&
                Editor_GridIsPureAuto(s_dragMode.parentContainer);
            const bool reorderApplicable =
                (s_dragMode.isContainerDrag || !s_dragMode.zoneId.empty()) &&
                s_dragMode.parentContainer != nullptr &&
                (_parentType == LayoutType::Row ||
                 _parentType == LayoutType::Column ||
                 (_parentType == LayoutType::Grid && gridIsAutoOnly));
            if (!reorderApplicable) return true;

            // Container-exit grace hit-test. Grace is in SCREEN px → divide by effScale to
            // land in canvas units (mirrors the threshold convention above). On exit:
            // revert zones[] back to original order, reapply, clear drag state.
            const float grace = kDragCancelGracePx / effScale;
            // parentOuterCanvas live-lookup. Pre-Slice-6 grace-exit read
            // s_dragMode.parentOuterCanvas (snapshot at threshold-cross); after a
            // cross-container move updates parentContainer to a sibling, the snapshot would
            // point to the SOURCE parent and grace-exit would compare against the wrong
            // rect. Look up parentContainer's debug rect fresh each WM_MOUSEMOVE so grace
            // tracks the CURRENT parent. O(N) cost per move (N ≈ 10-30) — negligible vs the
            // rest of the drag handler. Zero-rect on miss makes inGrace trivially false
            // (cursor outside [-grace, +grace] band) and the cross-container branch below
            // picks up the slack.
            const D2D1_RECT_F po =
                Editor_LookupParentOuterCanvas(s_dragMode.parentContainer);
            const bool inGrace =
                nowCanvas.x >= po.left   - grace && nowCanvas.x <= po.right  + grace &&
                nowCanvas.y >= po.top    - grace && nowCanvas.y <= po.bottom + grace;
            // V15-4b — clear hover-rejection state at the top of each MM tick; the Rejected
            // branch below re-sets when the new cursor position lands on a rejected
            // container. Ensures cursor transitions back into source-parent grace, onto
            // Valid targets, or into NoHit territory all clear the tint cleanly. The
            // `_wasHoverRej` capture drives the inGrace=true repaint gate below — without
            // it, the within-parent reorder branch could exit without triggering a paint
            // when the only state change was "tint disappears."
            const bool _wasHoverRej = (s_dragMode.hoverRejectedContainer != nullptr);
            s_dragMode.hoverRejectedContainer = nullptr;
            s_dragMode.hoverRejectedReason    = RejectionReason::NonSibling;
            s_dragMode.inNoHitTransit         = false;
            // V15-4b — out-of-bounds auto-cancel. Cursor far outside the canvas = drag is
            // abandoned. 100px grace beyond canvas edge tolerates the chrome / inspector
            // areas around the canvas without spuriously cancelling. Layout-managed leaf
            // drags only; container/free drags handle their own bounds.
            if (!s_dragMode.isContainerDrag && !s_dragMode.zoneId.empty()) {
                const float oobGrace  = 100.0f;
                const float canvasExtW = g_rt ? g_rt->GetSize().width : 0.0f;
                const float canvasExtH = g_windowHeight;
                const bool outOfBounds =
                    nowCanvas.x < -oobGrace || nowCanvas.x > canvasExtW + oobGrace ||
                    nowCanvas.y < -oobGrace || nowCanvas.y > canvasExtH + oobGrace;
                if (outOfBounds) {
                    Editor_CancelDrag(L"drop-rejected",
                                      nowCanvas.x, nowCanvas.y,
                                      s_dragMode.zoneId.c_str());
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return true;
                }
            }
            if (!inGrace) {
                // cross-container hit-test (sibling-only). Before cancelling on grace exit,
                // check whether cursor entered a peer container under the same grandparent.
                // Gates:
                //   • Layout-managed LEAF drags only — container drags (isContainerDrag)
                //     deferred to; free-drag (isFreeDrag) is mutually exclusive with
                //     cross-container by profile-type discriminator.
                //   • Non-empty zoneId — defensive; container leaves are filtered by
                //     isContainerDrag above, but the zoneId.empty() check is the canonical
                //     leaf predicate.
                //   • Editor_FindCrossContainerDest returns false for root-parent drags
                //     (grandparent doesn't exist) — no peers to cross to.
                // On hit: erase from currentParent at prospectiveSlotIdx, append to
                // destParent's children (subsequent WM_MOUSEMOVE within destParent refines
                // the slot via the existing midpoint-scan).
                //
                // b — !isContainerDrag gate LIFTED. Container drags now engage the
                // cross-container pipeline (single code path with leaf drags per pre-bake
                // C1). Cyclic-drop predicate inside Editor_FindCrossContainerDest rejects
                // self/descendant targets; R-D-3 recursive min-size checks descendants fit;
                // reauthor at the container LayoutChild level only (children's authoring
                // preserved per pre-bake C2).
                if (!s_dragMode.zoneId.empty() ||
                    (s_dragMode.isContainerDrag && s_dragMode.draggedContainerPtr))
                {
                    CrossContainerDest dst;
                    Editor_FindCrossContainerDest(nowCanvas, dst);
                    // V15-4b — Rejected branch handled inline below (persist drag-mode, set
                    // hover state, no cancel); NoHit alone falls through to the
                    // drop-rejected cancel below. Valid commits via the existing reauthor +
                    // erase+insert branch.
                    if (dst.result == CrossContainerResult::Rejected && dst.dest) {
                        s_dragMode.hoverRejectedContainer = dst.dest;
                        s_dragMode.hoverRejectedReason    = dst.rejReason;
                        // Repaint trigger: always invalidate when we land
                        // on a rejected container (covers both first-entry
                        // and same-container-still cases; the visual is
                        // continuous so InvalidateRect at every Rejected
                        // tick keeps the pulse animating during a
                        // stationary hover).
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return true;
                    }
                    if (dst.result == CrossContainerResult::Valid && dst.dest)
                    {
                        ProfileLayout* src = s_dragMode.parentContainer;
                        const int from = s_dragMode.prospectiveSlotIdx;
                        if (src && from >= 0 &&
                            from < (int)src->children.size())
                        {
                            LayoutChild moved =
                                std::move(src->children[(size_t)from]);
                            // V15-3 — Shape C''' snapshot. Capture pre-author field values
                            // off `moved` BEFORE the reauthor helper mutates them. The
                            // snapshot is keyed by didReauthor (stays false for
                            // within-parent reorder); Editor_CancelDrag's willRevert block
                            // restores onto the leaf at originalParent->children[origIdx]
                            // after Shape C' un-moves the leaf. Capture happens at most
                            // once per gesture: each cross-container hop overwrites the
                            // prior snapshot since the leaf's pre-hop state is what we want
                            // to restore (the absolute pre-drag authoring is irrelevant —
                            // Shape C''' restores the LAST-HOP state, which composed with
                            // the originalParent move restores the full original).
                            // ANNOTATION: multi-hop gestures (V13) walk through several
                            // dest types. Each hop captures the post-prior-hop fields, so
                            // canceling at hop N restores hop N-1's state. The
                            // pure-original-restore alternative requires a separate "first
                            // capture sticky" flag (deferred — not justified for V15-3's
                            // expected one-hop dominant case).
                            s_dragMode.didReauthor        = true;
                            s_dragMode.preAuthorSize      = moved.size;
                            s_dragMode.preAuthorFlex      = moved.flex;
                            s_dragMode.preAuthorWidth     = moved.width;
                            s_dragMode.preAuthorHeight    = moved.height;
                            s_dragMode.preAuthorHasSize   = moved.hasSize;
                            s_dragMode.preAuthorHasFlex   = moved.hasFlex;
                            s_dragMode.preAuthorHasWidth  = moved.hasWidth;
                            s_dragMode.preAuthorHasHeight = moved.hasHeight;
                            s_dragMode.preAuthorColSpan   = moved.colSpan;
                            s_dragMode.preAuthorRowSpan   = moved.rowSpan;
                            s_dragMode.preAuthorHasCol    = moved.hasCol;
                            s_dragMode.preAuthorHasRow    = moved.hasRow;
                            s_dragMode.preAuthorCol       = moved.col;
                            s_dragMode.preAuthorRow       = moved.row;
                            // Sequenced AFTER snapshot, BEFORE push_back so the
                            // destination's recompile (via the ApplyFullLayoutPipeline at
                            // the bottom of this branch) sees the reauthored values.
                            Editor_ReauthorLeafForDestContainer(moved,
                                                                dst.dest->type);
                            src->children.erase(src->children.begin() + from);
                            const int to = (int)dst.dest->children.size();
                            dst.dest->children.push_back(std::move(moved));
                            s_dragMode.parentContainer    = dst.dest;
                            s_dragMode.prospectiveSlotIdx = to;
                            s_dragMode.lastTargetIdentity.clear();
                            // V15-1 — mirror the grow snapshot from the destination
                            // descriptor into s_dragMode so Editor_CancelDrag Shape C''
                            // un-grow has the pre-grow values to restore. Capture happens
                            // at most once per gesture (sticky-grow predicate in
                            // Editor_FindCrossContainerDest rejects second-grow targets via
                            // R-extra (i)).
                            if (dst.didAutoGrow) {
                                s_dragMode.didAutoGrow         = true;
                                s_dragMode.autoGrowParent      = dst.dest;
                                s_dragMode.autoGrowOrigRows    = dst.origRows;
                                s_dragMode.autoGrowOrigColumns = dst.origColumns;
                                s_dragMode.autoGrowAxis        = dst.growAxis;
                            }
                            if (Editor_DragTraceEnabled()) {
                                wchar_t growBuf[80] = L"";
                                if (dst.didAutoGrow) {
                                    const int growTo = (dst.growAxis == L'R')
                                        ? dst.dest->rows : dst.dest->columns;
                                    const int growFrom = (dst.growAxis == L'R')
                                        ? dst.origRows : dst.origColumns;
                                    swprintf_s(growBuf,
                                        L" grew axis=%lc from=%d to=%d",
                                        dst.growAxis, growFrom, growTo);
                                }
                                wchar_t tb[320];
                                _snwprintf_s(tb, _TRUNCATE,
                                    L"[glazeline] drag: cross-container "
                                    L"src=%p dest=%p slot=%d->%d zone='%ls'%ls\n",
                                    (void*)src, (void*)dst.dest, from, to,
                                    s_dragMode.zoneId.c_str(), growBuf);
                                Editor_DragTrace(tb);
                            }
                            ApplyFullLayoutPipeline();
                            InvalidateRect(hwnd, nullptr, FALSE);
                            return true;
                        }
                    }
                    // V15-4b — NoHit persist. Cursor is outside source-parent grace but
                    // isn't over any qualifying container (transit over a leaf zone, gap
                    // between containers, etc.). Don't cancel — drag continues; the cancel
                    // only fires at LBUP in this state (or on ESC). User can drag through
                    // transit zones without losing the gesture.
                    s_dragMode.inNoHitTransit = true;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return true;
                }
                // converged on Editor_CancelDrag. Pre-Slice-7 this branch inlined the
                // revert + state-clear + recompile + invalidate sequence; that primitive
                // now lives in Editor_CancelDrag (editor_input.cpp) so ESC and capture-lost
                // callers produce byte-identical post-cancel layout state.
                //
                // V15-3.1 (revised) — reason renamed from "cursor-outside-grace" to
                // "drop-rejected" per the ratifier's semantic-correctness adjustment. The
                // technical fire site stays here (WM_MOUSEMOVE detects the grace-zone exit)
                // but the user's mental model is rejection: "I dragged outside what would
                // accept the drop." The "lbup-rejected" name in the spec was semantically
                // misleading (timing implication) and was collapsed to "drop-rejected" —
                // single rename, no new LBUP path, no MM-vs-LBUP split. drop-rejected is
                // the sole reason that triggers the flash beat in Editor_CancelDrag's
                // snap-back arm; every other cancel reason engages snap-back-only.
                Editor_CancelDrag(L"drop-rejected",
                                  nowCanvas.x, nowCanvas.y,
                                  s_dragMode.zoneId.c_str());
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }

            // V15-4b — inGrace=true repaint trigger. When cursor returns to source-parent
            // grace from a rejected container, the clear-at-top above cleared
            // hoverRejectedContainer but the within-parent reorder branch below only
            // invalidates when a mutation fires; without this trigger, the tint can persist
            // on screen for one frame past the cursor-out transition.
            if (_wasHoverRej) InvalidateRect(hwnd, nullptr, FALSE);

            // Hit-test. Build the kids[] list of debugRects whose parentIdx
            // points at the dragged zone's parent debugRect, then derive the
            // prospective slot by parent-type-specific scan:
            //   • Row / Column → sort kids by main-axis (X for Row, Y for
            //     Column), walk midpoints to pick the prospective slot in
            //     [0..N]. Audit §2: replaces gap-region intersection — works
            //     cleanly for gap=0 containers and matches Springboard /
            //     Trello / Notion drop-target semantics.
            //   • Grid (3j-i) → cell-rect containment. No main axis; drop
            //     target is the cell whose compiled outer rect contains the
            //     cursor. First non-self containing kid wins (cells don't
            //     overlap so containment is unique). Cursor in cell gap,
            //     outside any cell, or only over the dragged cell itself →
            //     no prospective mutation. Audit §3.
            DisplayProfile* ppm = Editor_ActiveProfileMut();
            if (!ppm) return true;
            const auto& drm = ppm->debugRects;
            // Find parent's idx in debugRects to scope the kids[] scan.
            int parentDbgIdx = -1;
            for (int i = 0; i < (int)drm.size(); ++i) {
                if (drm[(size_t)i].editChild == nullptr &&
                    drm[(size_t)i].editParent == s_dragMode.parentContainer)
                { parentDbgIdx = i; break; }
                // Nested container: editChild != null, but its `nested` is
                // the parentContainer we're looking for.
                if (drm[(size_t)i].editChild &&
                    drm[(size_t)i].editChild->nested.get() == s_dragMode.parentContainer)
                { parentDbgIdx = i; break; }
            }
            if (parentDbgIdx < 0) return true;
            const bool isGrid = (s_dragMode.parentContainer->type == LayoutType::Grid);
            const bool isRow  = (s_dragMode.parentContainer->type == LayoutType::Row);
            std::vector<int> kids;
            for (int i = 0; i < (int)drm.size(); ++i) {
                if (drm[(size_t)i].parentIdx == parentDbgIdx) kids.push_back(i);
            }
            // Row / Column needs main-axis sort for the midpoint walk; Grid
            // doesn't (containment is unique, order-independent).
            if (!isGrid) {
                std::sort(kids.begin(), kids.end(), [&](int a, int b) {
                    return isRow
                        ? drm[(size_t)a].outerX < drm[(size_t)b].outerX
                        : drm[(size_t)a].outerY < drm[(size_t)b].outerY;
                });
            }
            // Skip the dragged zone itself in the scan: counting its own midpoint produces
            // oscillation in linear; matching its own rect is a no-op for Grid. With the
            // dragged zone excluded, linear slot count is [0..N-1] over N-1 visible
            // siblings, which is exactly the legal insert range when dropping the dragged
            // zone back in. Audit §2 / §3.
            //
            // skip matches by zoneId. Pre-fix, pointer-comparison `drm[idx].editChild ==
            // s_dragMode.zone` started matching the WRONG zone after std::vector reorder
            // (the address s_dragMode.zone pointed to held different data post-mutation),
            // producing the oscillation 0↔1 in the 3a capture.
            int newSlot = isGrid ? s_dragMode.prospectiveSlotIdx : 0;
            // drm index of the Grid kid whose containment won this hit-test (-1 if cursor
            // in a gap or only over self). Used by the identity-suppression block below.
            // Row/Column branch leaves it at -1 — identity suppression is Grid-only
            // (Row/Column midpoint walks produce monotone slot changes that don't
            // oscillate).
            int gridWinningIdx = -1;
            if (isGrid) {
                // Grid cell containment. First non-self containing kid wins; default =
                // current prospective (no change when cursor is in a gap or only over
                // self).
                for (int idx : kids) {
                    const auto& kr = drm[(size_t)idx];
                    const bool isMe = s_dragMode.isContainerDrag
                        ? (kr.editChildIdx == s_dragMode.prospectiveSlotIdx)
                        : (kr.zoneId == s_dragMode.zoneId);
                    if (isMe) continue;
                    if (nowCanvas.x >= kr.outerX &&
                        nowCanvas.x <  kr.outerX + kr.outerW &&
                        nowCanvas.y >= kr.outerY &&
                        nowCanvas.y <  kr.outerY + kr.outerH)
                    {
                        newSlot        = kr.editChildIdx;
                        gridWinningIdx = idx;
                        break;
                    }
                }
            } else {
                const float cursorMain = isRow ? nowCanvas.x : nowCanvas.y;
                for (int idx : kids) {
                    const auto& kr = drm[(size_t)idx];
                    const bool isMe = s_dragMode.isContainerDrag
                        ? (kr.editChildIdx == s_dragMode.prospectiveSlotIdx)
                        : (kr.zoneId == s_dragMode.zoneId);
                    if (isMe) continue;
                    const float mid = isRow
                        ? kr.outerX + 0.5f * kr.outerW
                        : kr.outerY + 0.5f * kr.outerH;
                    if (cursorMain >= mid) ++newSlot;
                }
            }
            const int n = (int)s_dragMode.parentContainer->children.size();
            if (newSlot >= n) newSlot = n - 1;
            if (newSlot < 0)  newSlot = 0;

            // same-cell-identity suppression (Grid only). When the dragged 1×1 sits inside
            // a colSpan>1 cell whose post-swap compiled rect still contains the cursor,
            // editChildIdx flips across the auto-flow re-pack — index comparison oscillates
            // every WM_MOUSEMOVE. Identity comparison (zoneId for leaves; pointer-string
            // for nested containers) is invariant across the reorder. When cursor in gap,
            // clear the tracker so the next legitimate entry re-arms.
            if (isGrid) {
                if (gridWinningIdx < 0) {
                    s_dragMode.lastTargetIdentity.clear();
                } else {
                    const auto& kr = drm[(size_t)gridWinningIdx];
                    std::wstring tid = kr.zoneId.empty()
                        ? (L"#" + std::to_wstring((uintptr_t)kr.editChild))
                        : kr.zoneId;
                    if (newSlot != s_dragMode.prospectiveSlotIdx &&
                        tid == s_dragMode.lastTargetIdentity) {
                        if (Editor_DragTraceEnabled()) {
                            wchar_t tb[192];
                            _snwprintf_s(tb, _TRUNCATE,
                                L"[glazeline] drag: prospective-cell-"
                                L"suppress identity='%ls' ("
                                L"oscillation guard)\n", tid.c_str());
                            Editor_DragTrace(tb);
                        }
                        return true;
                    }
                    s_dragMode.lastTargetIdentity = std::move(tid);
                }
            }

            if (newSlot != s_dragMode.prospectiveSlotIdx) {
                ProfileLayout* parent = s_dragMode.parentContainer;
                const int from = s_dragMode.prospectiveSlotIdx;
                const int to   = newSlot;
                if (from >= 0 && from < (int)parent->children.size() &&
                    to   >= 0 && to   < (int)parent->children.size())
                {
                    LayoutChild moved = std::move(parent->children[(size_t)from]);
                    parent->children.erase(parent->children.begin() + from);
                    parent->children.insert(parent->children.begin() + to,
                                            std::move(moved));
                    s_dragMode.prospectiveSlotIdx = to;
                    if (Editor_DragTraceEnabled()) {
                        wchar_t tb[192];
                        // Grid emits a distinct event name so traces can be filtered by
                        // parent type. The mutation primitive is identical (erase + insert
                        // in parent->children); only the affordance and hit-test differ.
                        const wchar_t* fmt = isGrid
                            ? L"[glazeline] drag: prospective-cell-change "
                              L"from=%d to=%d zone='%ls'\n"
                            : L"[glazeline] drag: prospective-slot-change "
                              L"from=%d to=%d zone='%ls'\n";
                        _snwprintf_s(tb, _TRUNCATE, fmt, from, to, s_dragMode.zoneId.c_str());
                        Editor_DragTrace(tb);
                    }
                    ApplyFullLayoutPipeline();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
        }
    }

    // when cursor sits over the inspector panel OR the toolbar, suppress canvas hover
    // hit-testing and force the default arrow cursor. Each surface owns its own hover state
    // below.
    {
        RECT rcCli; GetClientRect(hwnd, &rcCli);
        const float winW = (float)(rcCli.right - rcCli.left);
        const float winH = (float)(rcCli.bottom - rcCli.top);

        // Toolbar hover: pills + profile selector. Per-pill rects come
        // from the rendered layout (g_toolbarPills / g_toolbarProfileRect).
        // Repaint when hover changes so the smoothed fade-T animates.
        const bool inToolbar = Editor_PointInsideToolbar(winW, winH,
                                                          (float)pt.x, (float)pt.y);
        int newPillHover = -1;
        int newProfileHover = 0;
        if (inToolbar) {
            for (int i = 0; i < g_toolbarPillCount; ++i) {
                const D2D1_RECT_F& r = g_toolbarPills[i].r;
                if (g_toolbarPills[i].cmd > 0 &&
                    pt.x >= r.left && pt.x <= r.right &&
                    pt.y >= r.top  && pt.y <= r.bottom) {
                    newPillHover = i; break;
                }
            }
            if (newPillHover < 0) {
                const D2D1_RECT_F& pr = g_toolbarProfileRect;
                if (pt.x >= pr.left && pt.x <= pr.right &&
                    pt.y >= pr.top  && pt.y <= pr.bottom) {
                    newProfileHover = 1;
                }
            }
        }
        const bool toolbarHoverChanged = (newPillHover != g_toolbarHoverPill) ||
                                          (newProfileHover != g_toolbarHoverProfile);
        g_toolbarHoverPill = newPillHover;
        g_toolbarHoverProfile = newProfileHover;
        if (toolbarHoverChanged) InvalidateRect(hwnd, nullptr, FALSE);

        // Tool rail hover. Per-button rects come from the rendered
        // layout (g_toolRailHits). Mirrors the toolbar's hover model.
        const bool inRail = Editor_PointInsideToolRail(winW, winH,
                                                        (float)pt.x, (float)pt.y);
        int newRailHover = -1;
        if (inRail) {
            for (int i = 0; i < g_toolRailHitCount; ++i) {
                const D2D1_RECT_F& r = g_toolRailHits[i].r;
                if (pt.x >= r.left && pt.x <= r.right &&
                    pt.y >= r.top  && pt.y <= r.bottom) {
                    newRailHover = g_toolRailHits[i].slot; break;
                }
            }
        }
        if (newRailHover != g_toolRailHoverBtn) {
            g_toolRailHoverBtn = newRailHover;
            InvalidateRect(hwnd, nullptr, FALSE);
        }

        if (inToolbar || inRail ||
            Editor_PointInsideInspector(winW, winH,
                                         (float)pt.x, (float)pt.y))
        {
            SetCursor(LoadCursor(nullptr, IDC_ARROW));
            if (g_editorHoverIdx != -1) {
                if (Editor_HoverTraceEnabled()) {
                    wchar_t tb[160];
                    swprintf_s(tb,
                        L"[glazeline] hover-clear-chrome: prev=%d (cursor entered chrome)\n",
                        g_editorHoverIdx);
                    Editor_HoverTrace(tb);
                }
                g_editorHoverIdx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return true;
        }
        // Cursor not in toolbar / rail: clear those hover states.
        if (g_toolbarHoverPill != -1 || g_toolbarHoverProfile != 0) {
            g_toolbarHoverPill = -1;
            g_toolbarHoverProfile = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (g_toolRailHoverBtn != -1) {
            g_toolRailHoverBtn = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    const auto& dr = pp->debugRects;

    // Cursor + handle-aware hover: if a rect is selected, check whether the cursor is over
    // one of its 8 handles. Handle wins over rect hover (so the user knows they can
    // resize).
    //
    // debugRects live in canvas-space (their outerX/Y are measured against the layout's own
    // coordinate system). the canvas renders through a Scale·Translate transform in editor
    // mode (fit-to-stage shrinks oversized canvases). Editor_ViewToCanvas() inverts that
    // transform (subtract origin, divide by effectiveScale) so hit-tests land on the
    // visually correct rect at any fit-scale. Runtime mode is identity (origin (0,0), scale
    // 1.0).
    const D2D1_POINT_2F _ccmove = Editor_ViewToCanvas((float)pt.x, (float)pt.y);
    const float cx = _ccmove.x;
    const float cy = _ccmove.y;

    // gate hover hit-tests to the shell's interior viewport. The canvas is clipped to that
    // rect, so any debug rect whose visually-clipped portion lies under chrome should NOT
    // hover-highlight — the user can't see it. Handles only show for the currently-selected
    // rect AND only when the cursor is inside the interior viewport.
    RECT rcMoveCli; GetClientRect(hwnd, &rcMoveCli);
    const EditorShell _shellMove = Editor_ResolveShell(
        (float)(rcMoveCli.right - rcMoveCli.left),
        (float)(rcMoveCli.bottom - rcMoveCli.top));
    const bool inInterior = !_shellMove.active ||
        ((float)pt.x >= _shellMove.interior.left   &&
         (float)pt.x <= _shellMove.interior.right  &&
         (float)pt.y >= _shellMove.interior.top    &&
         (float)pt.y <= _shellMove.interior.bottom);

    EditorHandle hoverHandle = EditorHandle::None;
    if (inInterior &&
        g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)dr.size()) {
        const auto& sdHover = dr[(size_t)g_editorSelectIdx];
        const D2D1_RECT_F r = Editor_DebugRectBounds(sdHover);
        const EditorViewport _vpHover = Editor_ResolveViewport(
            (float)(rcMoveCli.right - rcMoveCli.left));
        // parent type + child align drive the visibility gate inside Editor_HandleAt. Root
        // container (editChild==nullptr) ⇒ no handles to hit-test anyway; the gate returns
        // None for every handle when parent stays LayoutType::Unset. childIdx threaded
        // through so main-leading handles become hit-testable at slot ≥ 1 (split-pane
        // enabled).
        const LayoutType  ptHov = sdHover.editParent ? sdHover.editParent->type : LayoutType::Unset;
        const LayoutAlign alHov = sdHover.editChild  ? sdHover.editChild->align : LayoutAlign::Start;
        hoverHandle = Editor_HandleAt(r, cx, cy, _vpHover.effectiveScale, ptHov, alHov,
                                      sdHover.editChildIdx);
    }
    SetCursor(LoadCursor(nullptr, Editor_HandleCursor(hoverHandle)));

    const int picked = inInterior ? FindDeepestRectAt(dr, cx, cy) : -1;
    // suppress hover when the deepest containing rect IS the root container. Its outline IS
    // the canvas perimeter, so gap-transit fallbacks to root produce a 1.5 px blink at the
    // layout border. Only hover is suppressed; click-select (Editor_OnLButtonDown) +
    // Shift+click inspect (main.cpp) keep the unconstrained FindDeepestRectAt result.
    int newHover = picked;
    if (newHover >= 0 && newHover < (int)dr.size() &&
        dr[(size_t)newHover].isContainer && dr[(size_t)newHover].depth == 0) {
        newHover = -1;
    }
    // hover-ghost suppression during drag. While a drag is active, the selection halo at
    // the destination (per the rect-source branch in main.cpp's RenderEditorChrome) IS the
    // hover affordance — a stray 1.5px hover outline on a transient sibling (cursor between
    // dragged zone and the next midpoint, or briefly over a sibling before the next
    // prospective swap fires) reads as visual noise. Input-side gate keeps the suppression
    // localized: hover hit-test still runs (cursor + handle resolution at line 1700 stays
    // accurate), only the index commit + render is suppressed. Setting newHover = -1 here
    // routes through the existing change-detect at the if() below — if g_editorHoverIdx was
    // already -1, no invalidate fires; otherwise one invalidate clears the
    // previously-rendered hover ghost.
    if (s_dragMode.active) newHover = -1;
    if (Editor_HoverTraceEnabled()) {
        int dp = -1, ct = -1;
        if (picked >= 0 && picked < (int)dr.size()) {
            dp = dr[(size_t)picked].depth; ct = dr[(size_t)picked].isContainer ? 1 : 0;
        }
        wchar_t tb[256];
        swprintf_s(tb, L"[glazeline] hover-move: mouse=(%d,%d) canvas=(%.1f,%.1f) inInterior=%d picked=%d depth=%d container=%d (idx prev=%d new=%d)\n",
            (int)pt.x, (int)pt.y, cx, cy, inInterior ? 1 : 0, picked, dp, ct, g_editorHoverIdx, newHover);
        Editor_HoverTrace(tb);
    }
    if (newHover != g_editorHoverIdx) {
        g_editorHoverIdx = newHover;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    // Request a WM_MOUSELEAVE so we can clear hover when the cursor
    // exits the window. Re-issue every WM_MOUSEMOVE — Windows arms
    // tracking once per call, no harm in re-arming.
    TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
    TrackMouseEvent(&tme);
    return true;
}

bool Editor_OnMouseLeave(HWND hwnd)
{
    if (g_editorMode == EditorMode::LayoutEdit && g_editorHoverIdx != -1) {
        if (Editor_HoverTraceEnabled()) {
            wchar_t tb[120];
            swprintf_s(tb,
                L"[glazeline] hover-clear-leave: prev=%d (WM_MOUSELEAVE)\n",
                g_editorHoverIdx);
            Editor_HoverTrace(tb);
        }
        g_editorHoverIdx = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

bool Editor_OnLButtonDown(HWND hwnd, LPARAM lParam)
{
    if (Editor_DockWindow_IsOpen()) return true;   // see Editor_OnKeyDown gate comment
    // modal gate. Click on a pill → fire; click outside the panel → Cancel. Either way, the
    // modal swallows the message.
    if (Editor_Modal_IsActive()) {
        RECT rcM; GetClientRect(hwnd, &rcM);
        return Editor_Modal_OnLButtonDown(hwnd, lParam,
                                          (float)(rcM.right - rcM.left),
                                          (float)(rcM.bottom - rcM.top));
    }
    // menu bar pre-gate (click-while-open). When a menu bar dropdown is open AND the click
    // lands on a menu bar pill, route through the menu-bar primitive directly instead of
    // through the popup gate's click-outside-dismisses path. Without this pre-gate the
    // popup gate's outside-click dismiss would consume the click, leaving the user to click
    // a second time to actually switch / reopen — two clicks for what Windows / macOS /
    // Linear / VS Code all do in one. Same-pill click toggles closed; different-pill click
    // switches dropdowns. Clicks elsewhere fall through to the popup gate's normal
    // handling.
    if (s_openMenuBarCmd != -1 && Editor_Popup_IsActive()) {
        POINT ptMb = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        for (int i = 0; i < g_toolbarPillCount; ++i) {
            const D2D1_RECT_F& r = g_toolbarPills[i].r;
            const int c = g_toolbarPills[i].cmd;
            if (c >= 14 && c <= 17 &&
                ptMb.x >= r.left && ptMb.x <= r.right &&
                ptMb.y >= r.top  && ptMb.y <= r.bottom)
            {
                Editor_Popup_DismissImmediate();
                if (c == s_openMenuBarCmd) {
                    // Toggle close — same pill clicked. Dismiss does not
                    // fire onChoice, so clear the state directly.
                    s_openMenuBarCmd = -1;
                } else {
                    Editor_OpenMenuBarDropdown(hwnd, r, c);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        }
        // Click outside any menu pill → fall through to the popup gate;
        // popup handles click-on-item / click-outside-dismiss normally.
    }
    // popup gate. Click on a row arms it; click on a submenu-parent opens the submenu;
    // click outside both panels dismisses the popup with cmd=0.
    if (Editor_Popup_IsActive()) {
        RECT rcP; GetClientRect(hwnd, &rcP);
        return Editor_Popup_OnLButtonDown(hwnd, lParam,
                                          (float)(rcP.right - rcP.left),
                                          (float)(rcP.bottom - rcP.top));
    }
    // picker-third gate.
    if (Editor_ColorPicker_IsActive()) {
        RECT rcCP; GetClientRect(hwnd, &rcCP);
        if (Editor_ColorPicker_OnLButtonDown(hwnd, lParam,
                                              (float)(rcCP.right - rcCP.left),
                                              (float)(rcCP.bottom - rcCP.top)))
            return true;
    }
    // Polish #8: font-picker fourth-gate.
    if (Editor_FontPicker_IsActive()) {
        RECT rcFP; GetClientRect(hwnd, &rcFP);
        if (Editor_FontPicker_OnLButtonDown(hwnd, lParam,
                                             (float)(rcFP.right - rcFP.left),
                                             (float)(rcFP.bottom - rcFP.top)))
            return true;
    }
    // content-panel fifth-gate RETIRED (dock-hosted).
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return false;
    POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
    // Space+LMB canvas pan. While spacebar is held, the LMB is reassigned to pan instead of
    // selection. Gated on cursor-over-interior so chrome clicks (which still happen at the
    // toolbar / inspector / rail) aren't hijacked. Already-active pan (e.g. from MMB)
    // ignores the new LMB press and stays in the original pan source.
    if (s_spaceHeld && g_rt) {
        const float winW    = g_rt->GetSize().width;
        const float clientH = g_rt->GetSize().height;
        const EditorShell s = Editor_ResolveShell(winW, clientH);
        if (pt.x >= s.interior.left && pt.x < s.interior.right &&
            pt.y >= s.interior.top  && pt.y < s.interior.bottom) {
            if (s_canvasPanSource == CanvasPanSource::None) {
                StartCanvasPan(hwnd, pt, CanvasPanSource::SpaceLeftButton);
            }
            return true;
        }
        // Cursor outside interior with space held: swallow the click so
        // accidental LMB on chrome doesn't fire while the user has
        // explicitly entered pan-mode.
        return true;
    }
    // Q2 auto-flush. Any click OUTSIDE the inspector while a field is focused
    // commits-when-valid / cancels-when-invalid before the click proceeds. Clicks INSIDE
    // the inspector route through Editor_Inspector_HandleClick below, which handles
    // in-panel flush (different field / section-toggle) itself.
    {
        RECT rcWin; GetClientRect(hwnd, &rcWin);
        const float winW = (float)(rcWin.right - rcWin.left);
        const float winH = (float)(rcWin.bottom - rcWin.top);
        if (Editor_Inspector_HasFocus() &&
            !Editor_PointInsideInspector(winW, winH,
                                          (float)pt.x, (float)pt.y))
        {
            Editor_Inspector_FlushOnFocusChange(hwnd);
        }
    }
    // scrollbar thumb hit-test. Click on V or H thumb starts a pan drag — snapshot cursor +
    // scroll values and cache the overflow / slack ratio so WM_MOUSEMOVE converts cursor
    // delta to scroll delta with a single multiply. SetCapture ensures drag tracks even
    // when the cursor leaves the interior; release happens at LBUTTONUP / capture-changed.
    //
    // clicks on the TRACK (track region but not on the thumb glyph) page-step by ±availSize
    // in the click direction. Single-step, no auto-repeat — modern overlay-scrollbar
    // convention.
    if (g_rt) {
        const float winW = g_rt->GetSize().width;
        const EditorViewport vp = Editor_ResolveViewport(winW);
        const EditorScrollbars sb = Editor_ResolveScrollbars(vp);
        const float px = (float)pt.x;
        const float py = (float)pt.y;
        const D2D1_RECT_F& ir = vp.viewportRect;
        // zoom-aware "visible canvas portion" math. availInCanvasUnits = screenAvail /
        // scale; overflow = canvas - that.
        const float zoom = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
        // Vertical thumb hit?
        if (sb.hasV && px >= sb.vThumb.left && px < sb.vThumb.right &&
                       py >= sb.vThumb.top  && py < sb.vThumb.bottom)
        {
            const float interiorH = ir.bottom - ir.top;
            const float availH    = std::max(1.0f, interiorH - 2.0f * kEditorStagePadPx);
            const float canvasH   = (vp.contentH > 0.0f) ? vp.contentH : 1.0f;
            const float overflowY = std::max(0.0f, canvasH - availH / zoom);
            const float vTrackLen = std::max(1.0f,
                (sb.hasH ? ir.bottom - kEditorScrollbarPx : ir.bottom) - ir.top);
            const float thumbH    = sb.vThumb.bottom - sb.vThumb.top;
            const float slack     = std::max(1.0f, vTrackLen - thumbH);
            // snap scroll into the absolute drag range before snapshotting the anchor.
            // Without this, a user who just panned past overflow via MMB then grabs the
            // thumb starts with `startScroll > overflow`; the delta-based drag math would
            // take extra pixels of movement to bring the thumb visually off the edge.
            if (g_editorScrollY < 0.0f)        g_editorScrollY = 0.0f;
            if (g_editorScrollY > overflowY)   g_editorScrollY = overflowY;
            g_editorScrollDragAxis  = EditorScrollDragAxis::Vertical;
            s_scrollDragStartCursor = py;
            s_scrollDragStartScroll = g_editorScrollY;
            s_scrollDragRatio       = overflowY / slack;
            Editor_ScrollbarsBumpInteract();
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        // Horizontal thumb hit?
        if (sb.hasH && px >= sb.hThumb.left && px < sb.hThumb.right &&
                       py >= sb.hThumb.top  && py < sb.hThumb.bottom)
        {
            const float interiorW = ir.right - ir.left;
            const float availW    = std::max(1.0f, interiorW - 2.0f * kEditorStagePadPx);
            const float canvasW   = (vp.contentW > 0.0f) ? vp.contentW : 1.0f;
            const float overflowX = std::max(0.0f, canvasW - availW / zoom);
            const float hTrackLen = std::max(1.0f,
                (sb.hasV ? ir.right - kEditorScrollbarPx : ir.right) - ir.left);
            const float thumbW    = sb.hThumb.right - sb.hThumb.left;
            const float slack     = std::max(1.0f, hTrackLen - thumbW);
            if (g_editorScrollX < 0.0f)        g_editorScrollX = 0.0f;
            if (g_editorScrollX > overflowX)   g_editorScrollX = overflowX;
            g_editorScrollDragAxis  = EditorScrollDragAxis::Horizontal;
            s_scrollDragStartCursor = px;
            s_scrollDragStartScroll = g_editorScrollX;
            s_scrollDragRatio       = overflowX / slack;
            Editor_ScrollbarsBumpInteract();
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        // Vertical track (above or below thumb) — page-step by visible
        // canvas portion (= availH/zoom). Smaller steps at higher zoom
        // keep the "one page" semantic consistent with what's on screen.
        if (sb.hasV && px >= ir.right - kEditorScrollbarPx && px < ir.right) {
            const float vTrackBot = sb.hasH ? ir.bottom - kEditorScrollbarPx : ir.bottom;
            if (py >= ir.top && py < vTrackBot) {
                const float interiorH = ir.bottom - ir.top;
                const float pageH     = std::max(1.0f, (interiorH - 2.0f * kEditorStagePadPx) / zoom);
                if (py < sb.vThumb.top)         g_editorScrollY -= pageH;
                else if (py >= sb.vThumb.bottom) g_editorScrollY += pageH;
                Editor_ScrollbarsBumpInteract();
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        }
        // Horizontal track (left or right of thumb) — page-step.
        if (sb.hasH && py >= ir.bottom - kEditorScrollbarPx && py < ir.bottom) {
            const float hTrackR = sb.hasV ? ir.right - kEditorScrollbarPx : ir.right;
            if (px >= ir.left && px < hTrackR) {
                const float interiorW = ir.right - ir.left;
                const float pageW     = std::max(1.0f, (interiorW - 2.0f * kEditorStagePadPx) / zoom);
                if (px < sb.hThumb.left)        g_editorScrollX -= pageW;
                else if (px >= sb.hThumb.right) g_editorScrollX += pageW;
                Editor_ScrollbarsBumpInteract();
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        }
    }
    // clicks inside the inspector OR toolbar are consumed before falling through to
    // debug-rect selection. Toolbar pills + profile selector trigger their menu commands.
    {
        RECT rcCli; GetClientRect(hwnd, &rcCli);
        const float winW = (float)(rcCli.right - rcCli.left);
        const float winH = (float)(rcCli.bottom - rcCli.top);
        if (Editor_PointInsideToolbar(winW, winH,
                                      (float)pt.x, (float)pt.y))
        {
            // Pill click → dispatch its command.
            for (int i = 0; i < g_toolbarPillCount; ++i) {
                const D2D1_RECT_F& r = g_toolbarPills[i].r;
                if (g_toolbarPills[i].cmd > 0 &&
                    pt.x >= r.left && pt.x <= r.right &&
                    pt.y >= r.top  && pt.y <= r.bottom) {
                    const int pillCmd = g_toolbarPills[i].cmd;
                    // menu bar pills (File / Edit / View / Help) intercept here BEFORE the
                    // dispatcher and route through Editor_OpenMenuBarDropdown.
                    if (pillCmd >= 14 && pillCmd <= 17) {
                        Editor_OpenMenuBarDropdown(hwnd, r, pillCmd);
                        return true;
                    }
                    Editor_DispatchMenuCmd(hwnd, pillCmd);
                    return true;
                }
            }
            // Profile dropdown click → open the custom Direct2D popup anchored to the
            // chip's bottom edge. CMD ids are unchanged (CMD_PROFILE_BASE + i) — only the
            // visual surface moved.
            {
                const D2D1_RECT_F& pr = g_toolbarProfileRect;
                if (pt.x >= pr.left && pt.x <= pr.right &&
                    pt.y >= pr.top  && pt.y <= pr.bottom) {
                    std::vector<PopupItem> items;
                    const int nProfiles = Editor_ProfileCount();
                    items.reserve((size_t)nProfiles);
                    for (int i = 0; i < nProfiles; ++i) {
                        const wchar_t* nm = Editor_ProfileName(i);
                        std::wstring label = nm ? nm : L"";
                        // append " *" to dirty profile names so the dropdown surfaces
                        // unsaved state without opening each profile.
                        if (Persist_IsProfileDirty(i)) label += L" *";
                        PopupItem it;
                        it.kind    = PopupItemKind::Action;
                        it.label   = std::move(label);
                        it.cmd     = CMD_PROFILE_BASE + i;
                        it.checked = (i == g_activeProfileIdx);
                        items.push_back(std::move(it));
                    }
                    // Anchor below the chip with a 4 px gap (matches the pre-slice
                    // TrackPopupMenuEx site's +4 px y-offset).
                    const D2D1_RECT_F anchor = {pr.left, pr.top,
                                                pr.right, pr.bottom + 4.0f};
                    Editor_ShowPopup(hwnd, anchor, PopupAnchor::BelowRect,
                                     std::move(items),
                                     [hwnd](int cmd) {
                                         if (cmd > 0) Editor_DispatchMenuCmd(hwnd, cmd);
                                     });
                    return true;
                }
            }
            // Click in toolbar gutter (between pills) — just consume.
            return true;
        }
        if (Editor_PointInsideToolRail(winW, winH,
                                        (float)pt.x, (float)pt.y))
        {
            // Rail button click → dispatch via rail-specific dispatcher.
            for (int i = 0; i < g_toolRailHitCount; ++i) {
                const D2D1_RECT_F& r = g_toolRailHits[i].r;
                if (pt.x >= r.left && pt.x <= r.right &&
                    pt.y >= r.top  && pt.y <= r.bottom) {
                    const int slot = g_toolRailHits[i].slot;
                    if (slot >= 0 && slot < kToolRailButtonCount) {
                        Editor_DispatchRailCmd(hwnd,
                            g_toolRailLayout[slot].cmd);
                    }
                    return true;
                }
            }
            return true;  // consume rail-area clicks even outside buttons
        }
        if (Editor_PointInsideInspector(winW, winH,
                                        (float)pt.x, (float)pt.y)) {
            // section-header click toggles collapse BEFORE the panel-swallow consumes the
            // event. Headers publish their hit rects each render; the helper walks them and
            // returns true iff a header rect contained the point. field click + section
            // toggle BOTH route through the helper, which handles Q2 auto-flush of any
            // in-flight edit before publishing new focus.
            if (Editor_Inspector_HandleClick(hwnd, winW, winH,
                                             (float)pt.x, (float)pt.y))
            {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return true;
        }
        // status-strip Save button. The strip itself is chrome (HTCAPTION → drag) but the
        // Save button rect is reclassified by WM_NCHITTEST so this click lands here.
        // Dispatch to cmd 9 (save-active-profile).
        {
            const D2D1_RECT_F& sr = g_statusSaveBtnRect;
            if (sr.right > sr.left &&
                pt.x >= sr.left && pt.x <= sr.right &&
                pt.y >= sr.top  && pt.y <= sr.bottom) {
                Editor_DispatchMenuCmd(hwnd, 9);
                return true;
            }
        }
    }

    // Container tab hit-test. Inserts BEFORE the shell-interior outside
    // check below because the root tab anchors in the stage pad above
    // the canvas (negative-Y in canvas space; above shell.interior.top
    // in client space); without this ordering the shell check at the
    // next block would swallow above-canvas clicks. Nested-container
    // tabs sit inside the canvas, so the shell check would pass them
    // through — but they MUST run before FindDeepestRectAt below
    // (otherwise a tab over a leaf body would lose the depth race).
    //
    // Editor_TryGetTabHit walks every container tab published by
    // RenderEditorRectTabs (root + nested). Returns false when no tab
    // is under the point — fall-through preserves existing behavior
    // for every non-tab scenario. Leaves don't publish (their body
    // click already selects them via the depth race), so a tab hit
    // is always a container; the inspector picks up the new selection
    // via its existing debugRects[g_editorSelectIdx] read.
    //
    // g_editorSelectT = 1.0f skips the fade-in animation, matching the
    // keyboard-cycling instant-feedback pattern at editor_input.cpp
    // around the ']'/'['/'\' branch — a discrete user input deserves
    // immediate visual response.
    {
        int tabIdx = -1;
        const D2D1_POINT_2F cp = Editor_ViewToCanvas((float)pt.x, (float)pt.y);
        if (Editor_TryGetTabHit(cp.x, cp.y, tabIdx) && tabIdx >= 0 &&
            tabIdx < (int)pp->debugRects.size()) {
            const auto& d = pp->debugRects[(size_t)tabIdx];
            // Trace emit BEFORE the mutation so the new state is
            // logged alongside the old. Reuses the HOVER channel
            // (canvas-selection events all live there).
            if (Editor_HoverTraceEnabled()) {
                wchar_t tb[192];
                swprintf_s(tb,
                    L"[glazeline] tab-select idx=%d prev=%d depth=%d "
                    L"isContainer=%d parentIdx=%d\n",
                    tabIdx, g_editorSelectIdx, d.depth,
                    d.isContainer ? 1 : 0, d.parentIdx);
                Editor_HoverTrace(tb);
            }
            g_editorSelectIdx = tabIdx;
            g_selectedRectIdx = tabIdx;
            g_editorSelectT   = 1.0f;
            // arm s_dragCandidate at the tab hit so the existing threshold-cross machinery
            // (editor_input.cpp– 3459) promotes a >5px move into
            // s_dragMode.isContainerDrag. Without this arm, tab-click is select-only and
            // containers can never enter the drag pipeline (body-click loses the depth race
            // to leaves; tab is the natural mouse target for containers).
            //
            // Root-refusal: d.editChild == nullptr identifies the root ProfileLayout (root
            // has no LayoutChild — see scene_types.h: 322–324). Root has no parent to move
            // within or reparent into; arming would choke downstream
            // (Editor_FindCrossContainerDest's grandparent lookup, cancel-revert
            // primitives, etc. all assume a non-null editChild). The leaf-drag arm site at
            // the bottom of this handler accepts any FindDeepestRectAt hit without a root
            // check because leaves trivially have a non-null editChild — root never appears
            // there. For the tab branch we add the explicit gate.
            //
            // Click vs drag disambiguation reuses the standard pattern: sub-threshold LBUP
            // cancels the candidate via "below-threshold-up" (no mutation, selection
            // persists); supra-threshold MOUSEMOVE promotes via the threshold-cross block,
            // where isContainerDrag = d.isContainer and draggedContainerPtr =
            // d.editChild->nested.get() are set.
            if (d.editChild != nullptr) {
                SetCapture(hwnd);   // keep the drag alive outside the window
                s_dragCandidate.active     = true;
                s_dragCandidate.rectIdx    = tabIdx;
                s_dragCandidate.downClient = pt;
                s_dragCandidate.downCanvas = cp;
                if (Editor_DragTraceEnabled()) {
                    wchar_t tb[224];
                    swprintf_s(tb,
                        L"[glazeline] drag: candidate-begin zone=%d depth=%d "
                        L"container=1 origin=(%d,%d) canvas=(%.1f,%.1f) "
                        L"editChild=%p via=tab\n",
                        tabIdx, d.depth,
                        (int)pt.x, (int)pt.y, cp.x, cp.y,
                        (void*)d.editChild);
                    Editor_DragTrace(tb);
                }
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }

    const auto& dr = pp->debugRects;

    // clicks outside the interior viewport (the chrome strips, not consumed by
    // toolbar/rail/inspector) are swallowed without re-entering canvas hit-testing — they
    // target stage backdrop, not authored content. Selection is preserved.
    {
        RECT rcCli2; GetClientRect(hwnd, &rcCli2);
        const EditorShell shell = Editor_ResolveShell(
            (float)(rcCli2.right - rcCli2.left),
            (float)(rcCli2.bottom - rcCli2.top));
        if (shell.active) {
            const D2D1_RECT_F iv = shell.interior;
            if ((float)pt.x < iv.left  || (float)pt.x > iv.right ||
                (float)pt.y < iv.top   || (float)pt.y > iv.bottom)
            {
                return true;
            }
        }
    }

    // convert client-pixel mouse coords to canvas-space before hit-testing canvas content
    // (debug rects + handles). Editor_ViewToCanvas() inverts the Scale·Translate transform,
    // so clicks on a fit-shrunk canvas land on the correct rect at any effective scale.
    const D2D1_POINT_2F _ccdown = Editor_ViewToCanvas((float)pt.x, (float)pt.y);
    const float cxDown = _ccdown.x;
    const float cyDown = _ccdown.y;

    // Handle wins: if the cursor is over a handle of the selected rect,
    // start a resize drag.
    if (g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)dr.size()) {
        const auto& sd = dr[(size_t)g_editorSelectIdx];
        const D2D1_RECT_F r = Editor_DebugRectBounds(sd);
        // pass effectiveScale so the screen-pixel hit zone stays constant regardless of
        // viewport fit-scale. pass parent type + child align so the hit-test skips hidden
        // handles. Without this gate the user can grab an invisible handle at its
        // last-known position and trigger the broken commit path (the very thing the
        // visibility hide protects against).
        RECT rcDown; GetClientRect(hwnd, &rcDown);
        const EditorViewport _vpDown = Editor_ResolveViewport(
            (float)(rcDown.right - rcDown.left));
        const LayoutType  ptDn = sd.editParent ? sd.editParent->type : LayoutType::Unset;
        const LayoutAlign alDn = sd.editChild  ? sd.editChild->align : LayoutAlign::Start;
        // childIdx gates main-leading hit-test (split-pane enabled at slot ≥ 1).
        EditorHandle h = Editor_HandleAt(r, cxDown, cyDown, _vpDown.effectiveScale, ptDn, alDn,
                                         sd.editChildIdx);
        if (h != EditorHandle::None && sd.editChild != nullptr) {
            g_editorDragKind         = EditorDragKind::Resize;
            g_editorDragHandle       = h;
            g_editorDragStart        = pt;
            g_editorDragRectIdx      = g_editorSelectIdx;
            // capture pre-snapshot for undo. Resize is a separate drag machine from
            // s_dragMode (handle-grab vs body-drag); each gets its own Begin. Commit fires
            // inside Editor_CommitDrag after the mutation lands; the early-bail guards
            // there abort the pending snapshot via Editor_Undo_Abort.
            Editor_Undo_Begin(g_activeProfileIdx);
            g_editorDragStartOuterX  = sd.outerX;
            g_editorDragStartOuterY  = sd.outerY;
            g_editorDragStartOuterW  = sd.outerW;
            g_editorDragStartOuterH  = sd.outerH;
            g_editorDragStartSize    = sd.editChild->size;
            g_editorDragStartWidth   = sd.editChild->width;
            g_editorDragStartHeight  = sd.editChild->height;
            g_editorDragStartHadSize    = sd.editChild->hasSize;
            g_editorDragStartHadWidth   = sd.editChild->hasWidth;
            g_editorDragStartHadHeight  = sd.editChild->hasHeight;
            // capture parent's interior cross-axis dim for the preview-side clamp.
            // parentIdx may be -1 (root container); guarded in preview. ALSO capture the
            // main-axis slot-available budget (parent.innerMain − sumOtherFixed −
            // totalGap). 3b's clamp was correct cross-axis but too permissive on main —
            // ignoring sibling fixed sizes lets a drag push lc->size past what the solver
            // can absorb, producing visible overflow past the parent's far edge.
            if (sd.parentIdx >= 0 && sd.parentIdx < (int)dr.size() &&
                sd.editParent && sd.editChild) {
                const auto& pdr = dr[(size_t)sd.parentIdx];
                g_editorDragStartParentInnerW = pdr.innerW;
                g_editorDragStartParentInnerH = pdr.innerH;
                const bool isColumn = sd.editParent->type == LayoutType::Column;
                const bool isRow    = sd.editParent->type == LayoutType::Row;
                const bool leadingEdge =
                    (isColumn && (h == EditorHandle::N || h == EditorHandle::NE || h == EditorHandle::NW)) ||
                    (isRow    && (h == EditorHandle::W || h == EditorHandle::NW || h == EditorHandle::SW));
                float sumOtherFixed = 0.0f;
                for (const auto& ch : sd.editParent->children) {
                    if (&ch == sd.editChild) continue;
                    // Dragging the edge shared with the previous sibling moves
                    // space between the two, so that sibling isn't fixed here.
                    if (leadingEdge && sd.editChildIdx >= 1 &&
                        &ch == &sd.editParent->children[(size_t)sd.editChildIdx - 1]) {
                        sumOtherFixed += 24.0f;   // its minimum size
                        continue;
                    }
                    if (ch.hasSize) sumOtherFixed += ch.size;
                }
                const int nKids   = (int)sd.editParent->children.size();
                // Row stride is columnGap; Column stride is rowGap.
                const LayoutType pt = sd.editParent->type;
                const int axisGap = (pt == LayoutType::Row)    ? sd.editParent->columnGap :
                                    (pt == LayoutType::Column) ? sd.editParent->rowGap    : 0;
                const float tGap  = (nKids > 0)
                    ? (float)(axisGap * (nKids - 1)) : 0.0f;
                if (pt == LayoutType::Column) {
                    g_editorDragStartSlotAvailH =
                        std::max(0.0f, pdr.innerH - sumOtherFixed - tGap);
                    g_editorDragStartSlotAvailW = 0.0f;
                } else if (pt == LayoutType::Row) {
                    g_editorDragStartSlotAvailW =
                        std::max(0.0f, pdr.innerW - sumOtherFixed - tGap);
                    g_editorDragStartSlotAvailH = 0.0f;
                } else {
                    g_editorDragStartSlotAvailW = 0.0f;
                    g_editorDragStartSlotAvailH = 0.0f;
                }
                // Item 1b — previous sibling's compiled main-axis size for the split-pane
                // preview floor. Source = the sibling's outerH (Column) or outerW (Row)
                // from debugRects, located by (same parent, slotIdx − 1). Falls back to 0
                // for slot 0 (no previous sibling — N/W family is gated hidden anyway) and
                // for Grid/manual parents (no main axis).
                g_editorDragStartPrevSiblingMajorSize = 0.0f;
                if (sd.editChildIdx >= 1 &&
                    (pt == LayoutType::Column || pt == LayoutType::Row)) {
                    for (const auto& kr : dr) {
                        if (kr.parentIdx == sd.parentIdx &&
                            kr.editChildIdx == sd.editChildIdx - 1) {
                            g_editorDragStartPrevSiblingMajorSize =
                                (pt == LayoutType::Column) ? kr.outerH : kr.outerW;
                            break;
                        }
                    }
                }
            } else {
                g_editorDragStartParentInnerW = 0.0f;
                g_editorDragStartParentInnerH = 0.0f;
                g_editorDragStartSlotAvailW   = 0.0f;
                g_editorDragStartSlotAvailH   = 0.0f;
                g_editorDragStartPrevSiblingMajorSize = 0.0f;
            }
            g_editorPreviewX = sd.outerX;
            g_editorPreviewY = sd.outerY;
            g_editorPreviewW = sd.outerW;
            g_editorPreviewH = sd.outerH;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }

    // Otherwise: select the deepest rect under the cursor (or clear if none).
    int hit = FindDeepestRectAt(dr, cxDown, cyDown);
    // register a drag-candidate when LBDOWN lands on a zone body. Mutually exclusive with
    // the handle-resize path above (which returns); a cursor-on-handle LBDOWN never reaches
    // here. Mutually exclusive with empty-canvas LBDOWN (hit < 0). The candidate is purely
    // additive — the existing click-select branch below runs unchanged, preserving
    // LBDOWN-commit semantics.
    if (hit >= 0) {
        SetCapture(hwnd);   // keep the drag alive outside the window
        s_dragCandidate.active     = true;
        s_dragCandidate.rectIdx    = hit;
        s_dragCandidate.downClient = pt;
        s_dragCandidate.downCanvas = D2D1::Point2F(cxDown, cyDown);
        if (Editor_DragTraceEnabled()) {
            const auto& dd = dr[(size_t)hit];
            wchar_t tb[224];
            swprintf_s(tb,
                L"[glazeline] drag: candidate-begin zone=%d depth=%d "
                L"container=%d origin=(%d,%d) canvas=(%.1f,%.1f) editChild=%p\n",
                hit, dd.depth, dd.isContainer ? 1 : 0,
                (int)pt.x, (int)pt.y, cxDown, cyDown,
                (void*)dd.editChild);
            Editor_DragTrace(tb);
        }
    }
    if (hit != g_editorSelectIdx) {
        if (Editor_HoverTraceEnabled()) {
            int dp = -1, ct = -1;
            if (hit >= 0 && hit < (int)dr.size()) {
                dp = dr[(size_t)hit].depth; ct = dr[(size_t)hit].isContainer ? 1 : 0;
            }
            wchar_t tb[160];
            swprintf_s(tb,
                L"[glazeline] hover-select: prev=%d new=%d depth=%d container=%d (click)\n",
                g_editorSelectIdx, hit, dp, ct);
            Editor_HoverTrace(tb);
        }
        g_editorSelectIdx = hit;
        if (hit < 0) g_editorSelectT = 0.0f;  // fade-out path
    }
    // Mirror to the legacy selection index so the existing inspector panel (path, dims,
    // rationale) renders for the editor selection too — no duplicate panel.
    g_selectedRectIdx = g_editorSelectIdx;
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_OnLButtonUp(HWND hwnd, LPARAM lParam)
{
    if (Editor_DockWindow_IsOpen()) return true;   // see Editor_OnKeyDown gate comment
    // modal gate. Modal swallows button-up to match the button-down it consumed. lParam is
    // now threaded through — the modal's arm-then-commit semantics need the mouseup coords
    // to hit-test "did the mouseup land on the same pill the mousedown armed?". Without
    // this thread the harness commits never fire (lParam=0 always reads outside any pill
    // rect).
    if (Editor_Modal_IsActive()) {
        RECT rcM; GetClientRect(hwnd, &rcM);
        return Editor_Modal_OnLButtonUp(hwnd, lParam,
                                        (float)(rcM.right - rcM.left),
                                        (float)(rcM.bottom - rcM.top));
    }
    // popup gate. Mouseup commits an armed item or disarms cleanly when the cursor drifted
    // off the armed row.
    if (Editor_Popup_IsActive()) {
        RECT rcP; GetClientRect(hwnd, &rcP);
        return Editor_Popup_OnLButtonUp(hwnd, lParam,
                                        (float)(rcP.right - rcP.left),
                                        (float)(rcP.bottom - rcP.top));
    }
    // picker-third gate.
    if (Editor_ColorPicker_IsActive()) {
        RECT rcCP; GetClientRect(hwnd, &rcCP);
        if (Editor_ColorPicker_OnLButtonUp(hwnd, lParam,
                                            (float)(rcCP.right - rcCP.left),
                                            (float)(rcCP.bottom - rcCP.top)))
            return true;
    }
    // Polish #8: font-picker fourth-gate.
    if (Editor_FontPicker_IsActive()) {
        RECT rcFP; GetClientRect(hwnd, &rcFP);
        if (Editor_FontPicker_OnLButtonUp(hwnd, lParam,
                                           (float)(rcFP.right - rcFP.left),
                                           (float)(rcFP.bottom - rcFP.top)))
            return true;
    }
    // content-panel fifth-gate RETIRED (dock-hosted). inspector drag-select terminator.
    // Mirror of the mouse-move dispatch above; ends the drag and releases capture. Must run
    // BEFORE the canvas-pan / scrollbar / drag-mode end paths so a drag-select release
    // doesn't fall into any of those.
    if (Editor_Inspector_HandleMouseUp(hwnd)) return true;
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    // end a Space+LMB pan. MMB-source pans wait for WM_MBUTTONUP — different button-up
    // handles each. Cleared BEFORE the scrollbar / body-drag / click-select machinery so a
    // pan release doesn't fall into selection.
    if (s_canvasPanSource == CanvasPanSource::SpaceLeftButton) {
        EndCanvasPan(hwnd);
        return true;
    }
    // scrollbar drag terminator. Clearing axis + releasing capture before the body-drag /
    // click-select machinery so a thumb-released LBUTTONUP doesn't fall into selection.
    if (g_editorScrollDragAxis != EditorScrollDragAxis::None) {
        g_editorScrollDragAxis = EditorScrollDragAxis::None;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    // drag-end. If drag-mode was entered, emit end-mouseup and reset. If only the candidate
    // was armed (below-threshold gesture), emit the cancel trace and fall through to the
    // existing click-select path (which already committed at LBDOWN per pre-Slice-1
    // semantics — no extra work here). The two paths are mutually exclusive (drag-mode
    // entry requires candidate first; mode entry never clears candidate.active back to
    // false until reset).
    if (s_dragMode.active) {
        // V15-4a — LBUP rejection-fire arm. V15-4b activates the arm: fires drop-rejected
        // when LBUP lands on a hover-rejected container (hoverRejectedContainer set) OR in
        // NoHit transit (cursor was outside every valid target). MM-NoHit persists during
        // drag — only at LBUP does NoHit commit-attempt become a rejection.
        if (s_dragMode.hoverRejectedContainer != nullptr ||
            s_dragMode.inNoHitTransit) {
            Editor_CancelDrag(L"drop-rejected",
                              s_dragMode.cursorCanvas.x,
                              s_dragMode.cursorCanvas.y,
                              s_dragMode.zoneId.c_str());
            if (GetCapture() == hwnd) ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        POINT _ptUp = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        // B: free-drag commit retired with the absolute layout type. Reorder commit (below)
        // is the surviving LBUP commit path. commit semantics. The prospective recompiles
        // during the drag already mutated parent->children to the current
        // prospectiveSlotIdx position — commit is just clearing drag state.
        // Persist_IsProfileDirty resumes computing fresh against the mutated zones[] (the
        // suppression cache tears down with s_dragMode). Fall-through cases (manual / Grid
        // / root) leave originalSlotIdx unchanged so the trace line reports no-op
        // slot=I->I.
        if (Editor_DragTraceEnabled()) {
            wchar_t tb[320];
            // Grid emits a distinct event name so traces can be filtered by parent type.
            // originalIdx/newIdx for Grid mirror originalSlot/newSlot semantically — both
            // are indices into parent->children; the mutation primitive is the same erase +
            // insert.
            //
            // third commit shape: commit-reshape fires when originalParent !=
            // parentContainer (cross-container reshape happened during the gesture). Trace
            // includes container=A->B suffix so consumers can distinguish a within-parent
            // reorder (same A, same B) from a cross-parent reshape (A != B). Mutually
            // exclusive with the grid-reorder format by construction — a cross-container
            // reshape ends in destParent which may itself be any layout type; the
            // grid-vs-row/column distinction is orthogonal to cross-container and the
            // commit-reshape trace covers both.
            const bool _isReshape = s_dragMode.originalParent &&
                s_dragMode.parentContainer &&
                s_dragMode.originalParent != s_dragMode.parentContainer;
            const bool _isGridCommit = s_dragMode.parentContainer &&
                s_dragMode.parentContainer->type == LayoutType::Grid;
            if (_isReshape) {
                // V15-1 — grew suffix mirrors the cancel-trace shape so commit and revert
                // traces are structurally symmetric. Empty when no grow fired.
                wchar_t growBuf[80] = L"";
                if (s_dragMode.didAutoGrow && s_dragMode.autoGrowParent) {
                    const int growFrom = (s_dragMode.autoGrowAxis == L'R')
                        ? s_dragMode.autoGrowOrigRows
                        : s_dragMode.autoGrowOrigColumns;
                    const int growTo = (s_dragMode.autoGrowAxis == L'R')
                        ? s_dragMode.autoGrowParent->rows
                        : s_dragMode.autoGrowParent->columns;
                    swprintf_s(growBuf, L" grew axis=%lc from=%d to=%d",
                               s_dragMode.autoGrowAxis, growFrom, growTo);
                }
                _snwprintf_s(tb, _TRUNCATE,
                    L"[glazeline] drag: commit-reshape cursor=(%d,%d) "
                    L"zone='%ls' container=%p->%p originalSlot=%d newSlot=%d%ls\n",
                    (int)_ptUp.x, (int)_ptUp.y, s_dragMode.zoneId.c_str(),
                    (void*)s_dragMode.originalParent,
                    (void*)s_dragMode.parentContainer,
                    s_dragMode.originalSlotIdx, s_dragMode.prospectiveSlotIdx,
                    growBuf);
            } else {
                const wchar_t* fmt = _isGridCommit
                    ? L"[glazeline] drag: commit-grid-reorder cursor=(%d,%d) "
                      L"zone='%ls' originalIdx=%d newIdx=%d\n"
                    : L"[glazeline] drag: commit-reorder cursor=(%d,%d) "
                      L"zone='%ls' originalSlot=%d newSlot=%d\n";
                _snwprintf_s(tb, _TRUNCATE, fmt,
                    (int)_ptUp.x, (int)_ptUp.y, s_dragMode.zoneId.c_str(),
                    s_dragMode.originalSlotIdx, s_dragMode.prospectiveSlotIdx);
            }
            Editor_DragTrace(tb);
        }
        // push undo entry for the layout-managed gesture (within-container reorder /
        // cross-container reshape / container drag). The prospective mutations during
        // WM_MOUSEMOVE already wrote parent->children to the final state; current g_cfg is
        // therefore the post-state. Pre was snapshotted at drag-mode entry. zoneId is empty
        // for container drags — Undo_Commit accepts an empty selZone and clears selection
        // on restore, matching the existing post-recompile invalidation contract for
        // container debugRects.
        Editor_Undo_Commit(g_activeProfileIdx, s_dragMode.zoneId);
        s_dragCandidate           = EditorDragCandidate{};
        s_dragMode                = EditorDragMode{};
        s_dragPreDirtyProfileIdx  = -1;
        s_dragPreDirty            = false;
    } else if (s_dragCandidate.active) {
        Editor_CancelDrag(L"below-threshold-up");
    }
    if (g_editorDragKind == EditorDragKind::Resize) {
        Editor_CommitDrag(hwnd);
        // Mirror selection to legacy idx after the rebuild.
        g_selectedRectIdx = g_editorSelectIdx;
    }
    if (GetCapture() == hwnd) ReleaseCapture();
    return true;
}

// middle-button canvas pan. MMB is the standard grab-and-drag pan gesture in CAD /
// Photoshop / Figma. Gated on cursor-over-interior so MMB clicks on the toolbar / inspector
// / rail fall through to whatever those surfaces want (currently nothing — MMB is unused
// outside the canvas). No interior overflow check: pan works even when the canvas fits,
// since the user can shift it freely in the (now non-clamping) fits case.
bool Editor_OnMButtonDown(HWND hwnd, LPARAM lParam)
{
    if (Editor_DockWindow_IsOpen()) return true;   // see Editor_OnKeyDown gate comment
    if (Editor_Modal_IsActive()) return true;   // swallow
    if (Editor_Popup_IsActive()) return false;
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    if (!g_rt) return false;
    if (s_canvasPanSource != CanvasPanSource::None) return false;  // already panning
    POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
    const float winW    = g_rt->GetSize().width;
    const float clientH = g_rt->GetSize().height;
    const EditorShell s = Editor_ResolveShell(winW, clientH);
    if (pt.x < s.interior.left || pt.x >= s.interior.right ||
        pt.y < s.interior.top  || pt.y >= s.interior.bottom) {
        return false;
    }
    StartCanvasPan(hwnd, pt, CanvasPanSource::MiddleButton);
    return true;
}

// MMB release ends a pan ONLY if the pan was started via MMB. Pans
// started via Space+LMB end on LMB up — interleaved presses don't
// terminate the wrong gesture.
bool Editor_OnMButtonUp(HWND hwnd, LPARAM lParam)
{
    (void)lParam;
    if (Editor_DockWindow_IsOpen()) return true;   // see Editor_OnKeyDown gate comment
    if (s_canvasPanSource == CanvasPanSource::MiddleButton) {
        EndCanvasPan(hwnd);
        return true;
    }
    return false;
}

bool Editor_OnCaptureChanged(HWND hwnd)
{
    // inspector drag-select cleanup on capture loss. Mirror of the other capture-loss
    // bailouts below; clears dragSelecting so subsequent mouse-moves stop driving a
    // now-dead drag. Partial selection (caret/anchor at the moment of capture loss)
    // preserved as the user's intent.
    Editor_Inspector_OnCaptureLost();
    // scrollbar drag bails on capture loss too. Cheap to do unconditionally — the redraw at
    // the end of this handler picks up the thumb-color reversion.
    if (g_editorScrollDragAxis != EditorScrollDragAxis::None) {
        g_editorScrollDragAxis = EditorScrollDragAxis::None;
    }
    // canvas pan also bails on capture loss (alt-tab, focus loss, foreign capture grab).
    // The pan is purely visual state — no recompile or persistence; clearing the source is
    // enough.
    if (s_canvasPanSource != CanvasPanSource::None) {
        s_canvasPanSource = CanvasPanSource::None;
    }
    // Lost capture (alt-tab, focus loss) — kill any in-flight drag without
    // committing. Preview rect disappears; underlying layout is unchanged.
    if (g_editorDragKind != EditorDragKind::None) {
        // Resize uses a separate state machine from s_dragMode (handle-grab vs body-drag).
        // This branch cleans up Resize WITHOUT routing through Editor_CancelDrag (which is
        // s_dragMode-specific), so the undo-abort chokepoint there doesn't fire — abort the
        // pending pre-snapshot explicitly here.
        Editor_Undo_Abort();
        g_editorDragKind   = EditorDragKind::None;
        g_editorDragHandle = EditorHandle::None;
        g_editorDragRectIdx = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    // cancel any drag-candidate / drag-mode on capture loss. WM_CAPTURECHANGED fires on
    // Alt+Tab, focus loss, foreign capture grabs — any of which leave the gesture
    // half-finished. Editor_CancelDrag now reverts ProfileLayout:: children on mode-active
    // cancels. Add an InvalidateRect so the post-revert recompile redraws even when the
    // Resize branch above didn't already invalidate (s_dragMode-only path).
    if (s_dragCandidate.active || s_dragMode.active) {
        const bool wasMode = s_dragMode.active;
        Editor_CancelDrag(L"capture-lost");
        if (wasMode) InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

// WM_MOUSEWHEEL forwarder. Currently the editor canvas doesn't react to the wheel — the
// only consumer is the popup overflow scroll. Modal swallows the wheel silently to match
// its "block-everything-else" contract; popup forwards to its own scroll handler when
// active. Modal-first / popup-second order mirrors the other input gates above.
bool Editor_OnMouseWheel(HWND hwnd, WPARAM wParam, LPARAM lParam)
{
    if (Editor_DockWindow_IsOpen()) return true;   // see Editor_OnKeyDown gate comment
    if (Editor_Modal_IsActive()) return true;  // swallow
    if (Editor_Popup_IsActive()) {
        return Editor_Popup_OnMouseWheel(hwnd, wParam, lParam);
    }
    // Polish #8: font-picker wheel gate. Wheel scrolls the list.
    if (Editor_FontPicker_IsActive()) {
        return Editor_FontPicker_OnMouseWheel(hwnd, wParam, lParam);
    }
    // wheel swallow while the dock is open. The dock-owner-modal pause disables main's
    // input, but wheel events still fire here when the cursor hovers main; swallow so
    // canvas-pan / inspector-scroll don't react while the user is editing in the dock.
    if (Editor_DockWindow_IsOpen()) return true;
    // F34a: inspector content scroll. WM_MOUSEWHEEL lParam is SCREEN coords; convert to
    // client + check cursor-over-inspector inside the forwarder. Only fires in editor mode
    // (the inspector only renders there).
    if (g_editorMode == EditorMode::LayoutEdit) {
        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        ScreenToClient(hwnd, &pt);
        RECT rc; GetClientRect(hwnd, &rc);
        const int delta = (short)HIWORD(wParam);
        if (Editor_Inspector_OnMouseWheel(hwnd, delta,
                                          (float)(rc.right - rc.left),
                                          (float)(rc.bottom - rc.top),
                                          (float)pt.x, (float)pt.y))
            return true;
        // canvas pan via mouse wheel. Wheel scrolls the canvas inside the interior; Shift
        // swaps to horizontal. Gated on cursor-over-interior so toolbar / inspector / rail
        // wheel events aren't hijacked. Writes are unclamped — the next
        // Editor_ResolveViewport heals out-of-range values (single source-of-truth clamp).
        //
        // Shift detection uses MK_SHIFT in wParam, not GetKeyState — wParam's modifier bits
        // are the canonical source for wheel events and don't race with key-state polling.
        // Drivers that remap Shift+wheel → WM_MOUSEHWHEEL deliver the event to
        // Editor_OnMouseHWheel below instead.
        //
        // Ctrl+wheel zooms around cursor. The canvas point under (px, py) stays under the
        // cursor after the zoom (Figma / AE convention) — we capture it BEFORE the zoom,
        // then solve for scroll afterwards.
        if (g_rt) {
            const float clientW = (float)(rc.right - rc.left);
            const float clientH = (float)(rc.bottom - rc.top);
            const EditorShell s = Editor_ResolveShell(clientW, clientH);
            const float px = (float)pt.x;
            const float py = (float)pt.y;
            if (px >= s.interior.left && px < s.interior.right &&
                py >= s.interior.top  && py < s.interior.bottom)
            {
                const float notches = (float)delta / (float)WHEEL_DELTA;
                const bool ctrl  = (LOWORD(wParam) & MK_CONTROL) != 0;
                const bool shift = (LOWORD(wParam) & MK_SHIFT)   != 0;
                if (ctrl) {
                    const EditorViewport vpBefore = Editor_ResolveViewport(clientW);
                    const D2D1_POINT_2F cp = Editor_ViewToCanvas({px, py}, vpBefore);
                    constexpr float kZoomBase = 1.15f;
                    constexpr float kZoomMin  = 0.10f;
                    constexpr float kZoomMax  = 8.00f;
                    float newZoom = g_editorUserZoom * std::pow(kZoomBase, notches);
                    if (newZoom < kZoomMin) newZoom = kZoomMin;
                    if (newZoom > kZoomMax) newZoom = kZoomMax;
                    if (newZoom != g_editorUserZoom) {
                        g_editorUserZoom = newZoom;
                        // Anchor math (overflow case):
                        //   px = cp.x * newZoom + (interior.left + pad - scrollX * newZoom)
                        //   ⟹ scrollX = cp.x + (interior.left + pad - px) / newZoom
                        // Fits case auto-centres at next resolve; the
                        // cursor's canvas point may diverge from (px, py)
                        // when the canvas collapses inside the viewport.
                        const float pad = kEditorStagePadPx;
                        g_editorScrollX = cp.x + (s.interior.left + pad - px) / newZoom;
                        g_editorScrollY = cp.y + (s.interior.top  + pad - py) / newZoom;
                    }
                    Editor_ScrollbarsBumpInteract();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return true;
                }
                constexpr float kWheelStepPx = 50.0f;  // canvas-px per notch
                if (shift) g_editorScrollX -= notches * kWheelStepPx;
                else       g_editorScrollY -= notches * kWheelStepPx;
                Editor_ScrollbarsBumpInteract();
                InvalidateRect(hwnd, nullptr, FALSE);
                return true;
            }
        }
    }
    return false;  // let the router fall through
}

// horizontal wheel — tilt-wheel mice, trackpad two-finger horizontal scroll, and (commonly)
// mouse drivers that remap Shift+vertical-wheel into WM_MOUSEHWHEEL. Same
// cursor-over-interior gate as the vertical handler. Direction convention matches Windows:
// positive delta = wheel tilted RIGHT / swipe right → user wants to see content TO THE
// RIGHT → g_editorScrollX increases.
bool Editor_OnMouseHWheel(HWND hwnd, WPARAM wParam, LPARAM lParam)
{
    if (Editor_Modal_IsActive()) return true;
    if (Editor_Popup_IsActive()) return false;  // popup has no h-wheel handler today
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    if (!g_rt) return false;
    POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
    ScreenToClient(hwnd, &pt);
    RECT rc; GetClientRect(hwnd, &rc);
    const float clientW = (float)(rc.right - rc.left);
    const float clientH = (float)(rc.bottom - rc.top);
    const EditorShell s = Editor_ResolveShell(clientW, clientH);
    const float px = (float)pt.x;
    const float py = (float)pt.y;
    if (px < s.interior.left || px >= s.interior.right ||
        py < s.interior.top  || py >= s.interior.bottom) {
        return false;
    }
    // Ctrl is reserved for zoom (driven from WM_MOUSEWHEEL only — Ctrl+h-wheel would zoom
    // unevenly in cases where the driver sends BOTH messages for one physical action).
    // Swallow but don't pan.
    if (LOWORD(wParam) & MK_CONTROL) return true;
    constexpr float kWheelStepPx = 50.0f;
    const int delta = (short)HIWORD(wParam);
    const float notches = (float)delta / (float)WHEEL_DELTA;
    g_editorScrollX += notches * kWheelStepPx;
    Editor_ScrollbarsBumpInteract();
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

// ─── Active-profile accessors ─────────────────────────
// Bridges editor input handling to g_cfg.profiles[] + g_activeProfileIdx. Bodies moved from
// main.cpp alongside the config_parse extraction — see config_parse.h's slice ledger.
// Cross-TU consumer: editor_chrome.cpp also reaches Editor_ActiveProfileMut through this
// header — same access pattern, same external linkage.
DisplayProfile* Editor_ActiveProfileMut()
{
    if (g_activeProfileIdx < 0 ||
        g_activeProfileIdx >= (int)g_cfg.profiles.size()) return nullptr;
    return &g_cfg.profiles[(size_t)g_activeProfileIdx];
}
int Editor_ProfileCount()
{
    return (int)g_cfg.profiles.size();
}
const wchar_t* Editor_ProfileName(int idx)
{
    if (idx < 0 || idx >= (int)g_cfg.profiles.size()) return nullptr;
    return g_cfg.profiles[(size_t)idx].name.c_str();
}

// ─── Add-Zone action ───────────────────────────────────────────────────────
// Generator + handler for the new-zone surface (menu + tool-rail + future keyboard
// accelerator). Uniqueness is enforced against the active profile's zones[].id namespace
// via a linear-scan suffix increment — the same namespace the post-parse validator
// (config_parse.cpp) checks for duplicate leaf references. Generated ids survive a Save →
// re-parse round trip because the validator is the only authority over uniqueness and the
// generator produces values that satisfy it by construction.

std::wstring Editor_MakeUniqueZoneId(const DisplayProfile& p)
{
    // Linear scan + suffix increment. Caps at 9999 because a profile that
    // accumulated four-digit auto-IDs is far beyond any practical authoring
    // scope; the cap is a defensive bound, not a designed limit.
    for (int i = 1; i <= 9999; ++i) {
        wchar_t buf[32];
        swprintf_s(buf, L"new_zone_%d", i);
        const std::wstring candidate = buf;
        bool collision = false;
        for (const auto& z : p.zones) {
            if (z.id == candidate) { collision = true; break; }
        }
        if (!collision) return candidate;
    }
    // Pathological fallback — should never fire in normal authoring. The
    // generator returns a name that's still unique-by-construction via the
    // pointer-encoded suffix, in case 9999 collisions somehow occurred.
    wchar_t fallback[64];
    swprintf_s(fallback, L"new_zone_%p", (const void*)&p);
    return fallback;
}

// Extends Editor_MakeUniqueZoneId to mint N collision-free ids in one pass. Each candidate
// is checked against profile.zones[].id AND against the in-flight result vector — without
// the second check, count > 1 would return [new_zone_1, new_zone_1, ...] because none of
// the in-flight ids are in profile.zones[] yet.
std::vector<std::wstring> Editor_MakeUniqueZoneIds(
    const DisplayProfile& p, int count,
    const std::vector<std::wstring>& preferredIds)
{
    std::vector<std::wstring> out;
    if (count <= 0) return out;
    out.reserve((size_t)count);
    int suffix = 1;

    // For each output slot:
    //   1. If preferredIds[i] is provided + non-empty, try it. If free (not in p.zones[]
    //      AND not in the in-flight out vector), use it.
    //   2. Otherwise mint a fresh "new_zone_N" (same loop Copy/Paste path used). The suffix
    //      counter is shared across output slots — first slot that needs a fresh id starts
    //      at new_zone_1; subsequent slots continue from wherever suffix landed.
    //
    // Cut+Paste passes preferredIds=oldIds — restores zone identity when the originals are
    // free (post-delete). A second paste from the same cut slot finds the
    // (now-pasted-from-first) ids in p.zones[] and falls through to fresh generation per
    // the "if free, else regenerate" rule the audit spec'd.
    for (int i = 0; i < count; ++i) {
        std::wstring chosen;
        if (i < (int)preferredIds.size() && !preferredIds[i].empty()) {
            const std::wstring& pref = preferredIds[i];
            bool collision = false;
            for (const auto& z : p.zones) {
                if (z.id == pref) { collision = true; break; }
            }
            if (!collision) {
                for (const auto& r : out) {
                    if (r == pref) { collision = true; break; }
                }
            }
            if (!collision) chosen = pref;
        }
        if (chosen.empty()) {
            while (suffix <= 9999) {
                wchar_t buf[32];
                swprintf_s(buf, L"new_zone_%d", suffix++);
                const std::wstring candidate = buf;
                bool collision = false;
                for (const auto& z : p.zones) {
                    if (z.id == candidate) { collision = true; break; }
                }
                if (!collision) {
                    for (const auto& r : out) {
                        if (r == candidate) { collision = true; break; }
                    }
                }
                if (!collision) { chosen = candidate; break; }
            }
        }
        if (chosen.empty()) {
            // Pathological fallback — should never fire in normal
            // authoring. Pointer-encoded suffix is unique-by-construction.
            wchar_t buf[64];
            swprintf_s(buf, L"new_zone_%p_%d", (const void*)&p, i);
            chosen = buf;
        }
        out.push_back(std::move(chosen));
    }
    return out;
}

// Resolve the target ProfileLayout for an "add" action against the current
// selection. Three cases per the audit:
//   • selected container → its nested ProfileLayout (or editParent for root)
//   • selected leaf      → the leaf's parent ProfileLayout (editParent)
//   • nothing selected   → the profile's root ProfileLayout
// Returns nullptr only if the active profile has no root (defensive — every
// loaded profile has a root after compile).
static ProfileLayout* Editor_ResolveAddTargetContainer(DisplayProfile& p)
{
    if (g_editorSelectIdx >= 0 &&
        g_editorSelectIdx < (int)p.debugRects.size())
    {
        const LayoutDebugRect& d = p.debugRects[(size_t)g_editorSelectIdx];
        if (d.isContainer) {
            // Root container: editChild is null, editParent points to the
            // profile's ProfileLayout (which is the root). Nested container:
            // editChild->nested is the container's own ProfileLayout.
            if (d.editChild && d.editChild->nested)
                return d.editChild->nested.get();
            return d.editParent;
        }
        // Leaf — append as sibling, i.e., into the leaf's parent.
        if (d.editParent) return d.editParent;
    }
    // Nothing selected (or selection is stale): fall back to root.
    return &p.layout;
}

void Editor_AddZoneIntoSelected(HWND hwnd)
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    ProfileLayout* target = Editor_ResolveAddTargetContainer(p);
    if (!target) return;

    // Inspector flush before structural mutation. Same convention every
    // disruptive cmd handler follows (cmd 9 Save / cmd 12 Undo): a typed
    // but uncommitted inspector edit gets committed-or-canceled at its
    // current site before the structural change kicks in.
    if (Editor_Inspector_HasFocus()) {
        Editor_Inspector_FlushOnFocusChange(hwnd);
    }
    Editor_CancelDrag(L"add-zone");

    const std::wstring newId = Editor_MakeUniqueZoneId(p);

    // Memento Begin BEFORE the mutation. Symmetric with the drag flow (editor_input.cpp
    // calls Begin at threshold-cross; this site is the action equivalent — Begin at action
    // start, Commit after ApplyFullLayoutPipeline lands).
    Editor_Undo_Begin(g_activeProfileIdx);

    // Append the ZoneConfig. Role defaults to id so a Save→re-parse keeps role and id
    // aligned (parser falls back role↔id when either is empty at config_parse.cpp; setting
    // both prevents that fallback from substituting unexpected values).
    ZoneConfig zc;
    zc.id          = newId;
    zc.role        = newId;
    zc.mode        = ZoneMode::Static;
    zc.hAlign      = TextAlign::Left;
    // All other ZoneConfig fields use their defaults (scrollSpeed=0,
    // fontSize=0, syncGroup="", renderMode=Bounded, edges{}).
    p.zones.push_back(std::move(zc));

    // Grid auto-grow — mirrors the DnD cross-container primitive at editor_input.cpp. A
    // Grid at capacity needs one extra row (or column for single-row layouts) before the
    // push_back so the new cell has somewhere to land; without this, the layout solver
    // places the overflowed child at cell=(0,rows) which renders past the grid's outer rect
    // and visually appears OUTSIDE the artboard. The DnD path uses this for cross-container
    // drops into Grid dests; Add Zone follows the same shape.
    //
    // Axis selection matches DnD: default to growing ROWS, except a 1xN single-row grid
    // grows COLUMNS instead (preserves the "single horizontal strip" aesthetic). N x 1
    // single-column grids grow rows (the default).
    //
    // No min-size rejection here — DnD's PredictGridGrowMinSizeOk gates whether the grow
    // would squeeze existing cells below kMinLeafReadableHeightPx and ABORTS the drop.
    if (target->type == LayoutType::Grid) {
        int used = 0;
        for (const auto& ch : target->children) {
            used += std::max(1, ch.colSpan) * std::max(1, ch.rowSpan);
        }
        const int capacity = std::max(1, target->rows) *
                             std::max(1, target->columns);
        const int incoming = 1;  // new zone is 1x1
        if (used + incoming > capacity) {
            const bool singleRow =
                (target->rows == 1 && target->columns >= 1);
            if (singleRow) target->columns += 1;
            else           target->rows    += 1;
        }
    }

    // Append the LayoutChild that references the new zone. The reauthor helper isn't called
    // directly because it's keyed to a particular dest type; setting flex=1 explicitly here
    // matches its Row/Column branch and is harmless under Grid (Grid ignores leaf flex).
    LayoutChild lc;
    lc.zoneId   = newId;
    lc.flex     = 1.0f;
    lc.hasFlex  = true;
    target->children.push_back(std::move(lc));

    ApplyFullLayoutPipeline();

    // Selection: scan rebuilt debugRects for the new zone by id. The
    // LayoutChild pointer is stable but debugRects rebuilt, so id is the
    // identity to follow. g_editorSelectT = 1.0f skips the fade-in (same
    // discrete-input convention as the tab-click handler at :4621).
    g_editorSelectIdx = -1;
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        if (p.debugRects[(size_t)i].zoneId == newId) {
            g_editorSelectIdx = i; break;
        }
    }
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;

    // Commit the memento. selectionZoneId = newId so Ctrl+Z restores the
    // pre-add state AND clears the selection (the pre-add clone has no
    // rect matching this id; Editor_Undo's selection-restore path falls
    // through to "no match → clear selection," matching the existing
    // contract for ids that vanish on revert).
    Editor_Undo_Commit(g_activeProfileIdx, newId);

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[256];
        _snwprintf_s(tb, _TRUNCATE,
            L"[glazeline] add-zone id='%ls' parent=%p selectIdx=%d\n",
            newId.c_str(), (void*)target, g_editorSelectIdx);
        Editor_HoverTrace(tb);
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_AddContainerIntoSelected(HWND hwnd)
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    ProfileLayout* target = Editor_ResolveAddTargetContainer(p);
    if (!target) return;

    if (Editor_Inspector_HasFocus()) {
        Editor_Inspector_FlushOnFocusChange(hwnd);
    }
    Editor_CancelDrag(L"add-container");

    Editor_Undo_Begin(g_activeProfileIdx);

    // Grid auto-grow — same primitive Add Zone uses. A container added into a full Grid
    // needs an extra row (or column for single-row layouts) before push_back, else the
    // solver places the overflowed cell past the grid's outer rect. Identical math to
    // Editor_AddZoneIntoSelected; kept as inline duplication rather than extracted because
    // (a) it's 14 lines, (b) the DnD path's version already lives at editor_input.cpp with
    // a different signature (returns descriptor for the drag-rejection pipeline), and (c)
    // factoring three sites into one helper would add an indirection that obscures
    // grep-discovery without saving meaningful code. Trade-off accepted: single-rhythm
    // vocabulary through identical inline math beats clever centralization for a three-site
    // pattern.
    if (target->type == LayoutType::Grid) {
        int used = 0;
        for (const auto& ch : target->children) {
            used += std::max(1, ch.colSpan) * std::max(1, ch.rowSpan);
        }
        const int capacity = std::max(1, target->rows) *
                             std::max(1, target->columns);
        const int incoming = 1;
        if (used + incoming > capacity) {
            const bool singleRow =
                (target->rows == 1 && target->columns >= 1);
            if (singleRow) target->columns += 1;
            else           target->rows    += 1;
        }
    }

    // Construct the container LayoutChild. zoneId stays empty — containers have no zone
    // identity. nested is a fresh ProfileLayout owned via unique_ptr per the LayoutChild
    // contract at scene_types.h. Defaults match the audit's container-template
    // recommendation: Row (permissive single-axis, easy to flip via inspector), gap=4
    // (modest), empty children vector (audit-confirmed valid intermediate state — validator
    // only checks leaf-id resolution, zero leaves = no validation fires). hadBlock=true so
    // the diagnostic surface treats this as an authored container (not the "no
    // profile_layout key" sentinel ProfileLayout::hadBlock=false documents).
    LayoutChild lc;
    lc.zoneId  = std::wstring{};
    lc.flex    = 1.0f;
    lc.hasFlex = true;
    lc.nested  = std::make_unique<ProfileLayout>();
    lc.nested->type       = LayoutType::Row;
    // Both gaps to 4 (matches the pre-split default).
    lc.nested->rowGap     = 4;
    lc.nested->columnGap  = 4;
    lc.nested->hadBlock   = true;
    lc.nested->validateOk = true;
    // Capture the LayoutChild's destination address BEFORE push_back so
    // the post-recompile debugRects scan has a stable pointer to match
    // against. push_back returns void, so we have to read the address
    // back from children.back() after the move. Vector reallocation
    // would invalidate this — but the address we want is the address
    // of the new element WITHIN children[], which is what the back-
    // pointer mechanism in LayoutDebugRect::editChild stores.
    target->children.push_back(std::move(lc));
    const LayoutChild* newChildPtr = &target->children.back();

    ApplyFullLayoutPipeline();

    // Selection by pointer identity. ApplyFullLayoutPipeline rebuilt debugRects; the
    // LayoutChild pointer is stable because it lives in target->children (unique_ptr-owned
    // vector, not touched by the rebuild — only debugRects rebuild). Scan for the rect
    // whose editChild == newChildPtr.
    g_editorSelectIdx = -1;
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        if (p.debugRects[(size_t)i].editChild == newChildPtr) {
            g_editorSelectIdx = i; break;
        }
    }
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;

    // selectionZoneId empty — containers have no zone id, matching
    // the DnD container drag's Editor_Undo_Commit contract. Ctrl+Z
    // clears the selection naturally because the pre-add clone has
    // no rect with this editChild ptr; the empty-zoneId restore
    // path falls through to "no match → clear selection."
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[256];
        swprintf_s(tb,
            L"[glazeline] add-container parent=%p newChild=%p selectIdx=%d\n",
            (void*)target, (const void*)newChildPtr, g_editorSelectIdx);
        Editor_HoverTrace(tb);
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

// Subtree walk — collects every leaf's zoneId in the given ProfileLayout's tree (and
// recursively, every nested container's). Used by Editor_DeleteSelected to identify which
// zones[] ZoneConfig entries become orphaned when a container is removed.
static void Editor_CollectSubtreeZoneIds(const ProfileLayout* root,
                                          std::vector<std::wstring>& out)
{
    if (!root) return;
    std::vector<const ProfileLayout*> stack;
    stack.reserve(16);
    stack.push_back(root);
    while (!stack.empty()) {
        const ProfileLayout* cur = stack.back();
        stack.pop_back();
        for (const auto& ch : cur->children) {
            if (ch.nested) {
                stack.push_back(ch.nested.get());
            } else if (!ch.zoneId.empty()) {
                out.push_back(ch.zoneId);
            }
        }
    }
}

// Walk a LayoutChild's subtree and rewrite every LEAF zoneId by the (oldIds → newIds) map.
// Used by Editor_PasteFromClipboard's id-remap pass to keep the clone's layout-side
// references aligned with the rewritten ZoneConfig ids (by-construction closed mapping).
//
// Three structural cases handled uniformly:
//   • root is a leaf (no nested): treat as a 1-node tree; rewrite root.zoneId.
//   • root is a container with leaf children: rewrite each child's zoneId.
//   • root is a container with nested containers: iterative DFS through the subtree,
//     rewriting every leaf encountered.
// Single primitive subsumess leaf-only case (oldIds.size==1) ands container case
// (oldIds.size==N for a populated subtree; N=0 trivially for an empty container — the inner
// loop just finds no leaves and exits).
//
// Stack-based DFS mirrors Editor_CollectSubtreeZoneIds + Editor_IsContainer- InSubtree.
static void Editor_RewriteLeafZoneIdsInSubtree(
    LayoutChild&                      root,
    const std::vector<std::wstring>&  oldIds,
    const std::vector<std::wstring>&  newIds)
{
    auto remap = [&](std::wstring& z) {
        for (size_t i = 0; i < oldIds.size(); ++i) {
            if (oldIds[i] == z) { z = newIds[i]; return; }
        }
        // Not in map — leaves outside the clipboard's captured zones
        // shouldn't exist for a well-formed slot. Defensive: leave id
        // unchanged. Caller's validator catches any post-paste
        // inconsistency via the closed-mapping check.
    };
    if (!root.nested) {
        if (!root.zoneId.empty()) remap(root.zoneId);
        return;
    }
    std::vector<ProfileLayout*> stack;
    stack.reserve(16);
    stack.push_back(root.nested.get());
    while (!stack.empty()) {
        ProfileLayout* cur = stack.back();
        stack.pop_back();
        for (auto& ch : cur->children) {
            if (ch.nested) {
                stack.push_back(ch.nested.get());
            } else if (!ch.zoneId.empty()) {
                remap(ch.zoneId);
            }
        }
    }
}

// Run the actual delete mutation, given a pre-resolved target.
//
// The caller is responsible for inspector flush + drag cancel BEFORE either calling this
// directly (empty case) OR showing the modal whose callback invokes this (populated case).
// Identity captured at the caller's gate site is passed in by value — the modal callback is
// async (fires after the 260ms close-out tween), and re-resolving the selection in the
// callback would be brittle if the user could mutate state during the tween (modals gate
// input so they can't, but passing-by-value keeps the contract explicit).
static void Editor_PerformDeleteMutation(
    HWND                              hwnd,
    LayoutChild*                      lc,
    ProfileLayout*                    parent,
    int                               childIdx,
    bool                              isLeaf,
    bool                              wasPopulated,
    std::wstring                      deletedZoneId,
    ProfileLayout*                    parentPL)
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    // Defensive re-validation. The modal-callback path executes async; if
    // any external state shift invalidated the captured pointers between
    // gate-site capture and now (modals gate input so this shouldn't
    // happen, but the guard is cheap and explicit), bail without
    // mutating.
    if (!lc || !parent || childIdx < 0 ||
        childIdx >= (int)parent->children.size() ||
        &parent->children[(size_t)childIdx] != lc)
    {
        Editor_Undo_Abort();
        return;
    }

    Editor_Undo_Begin(g_activeProfileIdx);

    // Collect every zoneId whose ZoneConfig needs to be removed from
    // p.zones[] BEFORE the LayoutChild erase (the erase destroys the
    // subtree pointers we need to walk for containers).
    //
    // CORRECTNESS, not just hygiene: the validator at config_parse.cpp:
    // 1124-1130 enforces the reverse direction — "zone X not referenced
    // by profile_layout (closed mapping required)." A container delete
    // that leaves descendant ZoneConfigs in zones[] turns the profile
    // FAILED on the next Save → re-parse cycle (Persist_SaveProfile
    // re-parses immediately per the editor_persist.h docblock).
    //
    // Leaf delete → one id (the leaf's own).
    // Container delete → every leaf id in the container's subtree
    //   (iterative DFS via Editor_CollectSubtreeZoneIds).
    std::vector<std::wstring> orphanedZoneIds;
    if (isLeaf) {
        orphanedZoneIds.push_back(deletedZoneId);
    } else if (lc->nested) {
        Editor_CollectSubtreeZoneIds(lc->nested.get(), orphanedZoneIds);
    }

    // Erase the LayoutChild. For containers this triggers the
    // unique_ptr<ProfileLayout> destructor cascade, recursively
    // freeing the whole subtree.
    parent->children.erase(parent->children.begin() + childIdx);

    // Remove orphaned ZoneConfigs from p.zones[].
    if (!orphanedZoneIds.empty()) {
        auto& zones = p.zones;
        zones.erase(
            std::remove_if(zones.begin(), zones.end(),
                [&](const ZoneConfig& z) {
                    for (const auto& id : orphanedZoneIds) {
                        if (z.id == id) return true;
                    }
                    return false;
                }),
            zones.end());
    }

    ApplyFullLayoutPipeline();

    // Parent re-selection — zoom out one level. Pointer-identity scan
    // in rebuilt debugRects. Dual identity match:
    //   • Non-root parent: editChild->nested.get() == parentPL
    //   • Root parent: editChild == nullptr && editParent == parentPL
    g_editorSelectIdx = -1;
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        const auto& d = p.debugRects[(size_t)i];
        if (d.editChild && d.editChild->nested &&
            d.editChild->nested.get() == parentPL) {
            g_editorSelectIdx = i; break;
        }
        if (d.editChild == nullptr && d.editParent == parentPL) {
            g_editorSelectIdx = i; break;
        }
    }
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;

    Editor_Undo_Commit(g_activeProfileIdx, deletedZoneId);

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[256];
        _snwprintf_s(tb, _TRUNCATE,
            L"[glazeline] delete kind=%ls id='%ls' wasPopulated=%d "
            L"parentSelectIdx=%d\n",
            isLeaf ? L"leaf" : L"container",
            deletedZoneId.c_str(),
            wasPopulated ? 1 : 0,
            g_editorSelectIdx);
        Editor_HoverTrace(tb);
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_DeleteSelected(HWND hwnd)
{
    // Finish typing and drop any drag first: both can rebuild the rects that
    // the selection below points into.
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Editor_CancelDrag(L"delete-selected");

    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;

    if (g_editorSelectIdx < 0 ||
        g_editorSelectIdx >= (int)p.debugRects.size()) return;

    const LayoutDebugRect& sd = p.debugRects[(size_t)g_editorSelectIdx];

    // Root refusal — silent no-op with trace emit (same gate Add Zone /
    // Add Container use for root tab refusal).
    if (sd.editChild == nullptr) {
        if (Editor_HoverTraceEnabled()) {
            Editor_HoverTrace(
                L"[glazeline] delete-refused reason=root selectIdx=root\n");
        }
        return;
    }
    LayoutChild* lc = sd.editChild;
    ProfileLayout* parent = sd.editParent;
    const int childIdx = sd.editChildIdx;
    if (!parent || childIdx < 0 ||
        childIdx >= (int)parent->children.size())
    {
        return;  // Defensive — shouldn't happen for a non-root debugRect.
    }

    // Capture identity BEFORE any mutation OR modal show. For the
    // populated-container path, this identity rides the modal callback's
    // closure by value (modal is async — callback fires after the 260ms
    // close-out tween). Modals gate input so external mutation during the
    // tween isn't possible, but passing by value makes the contract
    // explicit and matches how the audit framed the data flow.
    const bool         isLeaf        = !sd.isContainer;
    const std::wstring deletedZoneId = isLeaf ? sd.zoneId : std::wstring{};
    ProfileLayout* const parentPL    = parent;
    const bool isPopulatedContainer =
        sd.isContainer && lc->nested && !lc->nested->children.empty();

    if (isPopulatedContainer) {
        // gate populated-container deletes behind the Editor_ShowModal_DeleteConfirm
        // prompt.
        //
        // Container name for the message — containers have no zoneId, so the message uses
        // the container's LAYOUT TYPE keyword ("row" / "column" / "grid") as the readable
        // identifier. Same identifier the tab labels surface in the canvas. Direct-children
        // count per the audit decision (clearer mental model than full-descendant count).
        std::wstring nameStr;
        switch (lc->nested->type) {
            case LayoutType::Row:    nameStr = L"row";    break;
            case LayoutType::Column: nameStr = L"column"; break;
            case LayoutType::Grid:   nameStr = L"grid";   break;
            default:                  nameStr = L"container"; break;
        }
        const int childCount = (int)lc->nested->children.size();

        if (Editor_HoverTraceEnabled()) {
            wchar_t tb[192];
            _snwprintf_s(tb, _TRUNCATE,
                L"[glazeline] modal: delete-confirm container='%ls' "
                L"childCount=%d\n",
                nameStr.c_str(), childCount);
            Editor_HoverTrace(tb);
        }

        Editor_ShowModal_DeleteConfirm(hwnd, nameStr, childCount,
            [hwnd, lc, parent, childIdx, isLeaf, isPopulatedContainer,
             deletedZoneId, parentPL](bool confirmed)
            {
                if (Editor_HoverTraceEnabled()) {
                    Editor_HoverTrace(
                        confirmed
                            ? L"[glazeline] modal: delete-confirm result=Delete\n"
                            : L"[glazeline] modal: delete-confirm result=Cancel\n");
                }
                if (!confirmed) return;  // Cancel / dismiss — no mutation.
                Editor_PerformDeleteMutation(hwnd, lc, parent, childIdx,
                                              isLeaf, isPopulatedContainer,
                                              deletedZoneId, parentPL);
            });
        return;
    }

    // Empty / leaf path — no modal; direct mutation.
    Editor_PerformDeleteMutation(hwnd, lc, parent, childIdx,
                                  isLeaf, isPopulatedContainer,
                                  deletedZoneId, parentPL);
}

// ─── Clipboard (Cut / Copy / Paste) ────────────────────────────────────────
//
// Internal in-memory slot — session-scoped, single-instance, no system
// clipboard / serialization. Copy populates via deep clone (detached from
// the source profile); Paste deep-clones from slot with id-regen and
// inserts. Cross-profile paste works incidentally because id-regen mints
// against the destination profile (not a designed feature; doesn't break).
//
// Slot holds BOTH the cloned LayoutChild (the subtree, via the existing
// unique_ptr<ProfileLayout> nested ownership) AND the ZoneConfigs for
// every leaf descendant. This is the load-bearing pairing for the
// closed-mapping invariant: paste must insert both halves with consistent
// ids, so the slot must carry both.

namespace {

struct ClipboardSlot {
    LayoutChild              node;
    std::vector<ZoneConfig>  zones;
    bool                     active = false;
    // wasCut: true iff the slot was populated by Editor_CutSelected
    // (rather than Editor_CopySelected). Paste reads this to decide
    // whether to PREFER the original ids (cut: yes — try original,
    // fall through to fresh if taken) or always mint fresh (copy).
    // Cut+Paste roundtrip preserves zone identity when the cut left
    // the original ids free; the second paste from the same cut slot
    // finds them taken (first paste reused them) and regenerates.
    bool                     wasCut = false;
};

ClipboardSlot s_clipboard;

}  // anonymous namespace

bool Editor_ClipboardIsActive() {
    return s_clipboard.active;
}

void Editor_CopySelected(HWND hwnd)
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    if (g_editorSelectIdx < 0 ||
        g_editorSelectIdx >= (int)p.debugRects.size()) return;
    const LayoutDebugRect& sd = p.debugRects[(size_t)g_editorSelectIdx];

    // Root refusal — same gate Add/Delete use.
    if (sd.editChild == nullptr) {
        if (Editor_HoverTraceEnabled()) {
            Editor_HoverTrace(
                L"[glazeline] copy-refused reason=root\n");
        }
        return;
    }
    LayoutChild* lc = sd.editChild;
    if (!lc) return;

    // Deep-clone the LayoutChild via the publicized Persist primitive.
    // For a leaf, the clone is field-by-field (no nested ProfileLayout).
    // For a container, Persist_CloneLayoutChild's recursion walks
    // nested->children, cloning each child's LayoutChild → recursing
    // through nested unique_ptrs to clone the WHOLE subtree (single
    // primitive, three consumers: undo, baseline, clipboard).
    s_clipboard.node = Persist_CloneLayoutChild(*lc);

    // Capture the matching ZoneConfigs from the active profile's zones[]. Two cases:
    //   • Leaf: exactly one ZoneConfig (zones[].id == lc->zoneId by the validator's
    //     closed-mapping invariant).
    //   • Container: every leaf zoneId in the subtree (via Editor_CollectSubtreeZoneIds —
    //     same iterative DFS helpers subtree zones[] cleanup uses). Pair each id with its
    //     ZoneConfig in p.zones[].
    // Empty container is a valid intermediate state — zero leaves, zero ZoneConfigs. The
    // slot's active flag still flips true (signaling "Copy populated the slot"); paste
    // handles empty zones gracefully (newIds is empty, remap is no-op).
    s_clipboard.zones.clear();
    std::vector<std::wstring> subtreeLeafIds;
    if (sd.isContainer) {
        if (lc->nested) {
            Editor_CollectSubtreeZoneIds(lc->nested.get(), subtreeLeafIds);
        }
    } else {
        if (!lc->zoneId.empty()) subtreeLeafIds.push_back(lc->zoneId);
    }
    s_clipboard.zones.reserve(subtreeLeafIds.size());
    for (const auto& id : subtreeLeafIds) {
        for (const auto& z : p.zones) {
            if (z.id == id) {
                s_clipboard.zones.push_back(z);  // ZoneConfig is a value type
                break;
            }
        }
    }
    // active=true unconditionally now — Copy populated the slot. An empty container has
    // zero zones but is still pasteable (the subtree-walk handles N=0 trivially).
    s_clipboard.active = true;
    // Copy clears wasCut — only Editor_CutSelected sets it back to
    // true after the copy step. Without this clear, a Cut followed
    // by a Copy of something else would inherit the prior gesture's
    // wasCut state and incorrectly prefer the original-ids path.
    s_clipboard.wasCut = false;

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[192];
        if (sd.isContainer) {
            // Container identifier matchess convention (layout-type keyword as the readable
            // name).
            const wchar_t* nameStr = L"container";
            if (lc->nested) {
                switch (lc->nested->type) {
                    case LayoutType::Row:    nameStr = L"row";    break;
                    case LayoutType::Column: nameStr = L"column"; break;
                    case LayoutType::Grid:   nameStr = L"grid";   break;
                    default: break;
                }
            }
            _snwprintf_s(tb, _TRUNCATE,
                L"[glazeline] copy id='%ls' kind=container zonesInSlot=%d\n",
                nameStr, (int)s_clipboard.zones.size());
        } else {
            _snwprintf_s(tb, _TRUNCATE,
                L"[glazeline] copy id='%ls' kind=leaf zonesInSlot=%d\n",
                lc->zoneId.c_str(), (int)s_clipboard.zones.size());
        }
        Editor_HoverTrace(tb);
    }
    // Copy doesn't mutate the active profile; no Invalidate needed.
}

void Editor_PasteFromClipboard(HWND hwnd)
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    // Generalized empty-clipboard gate. The sole gate is now active (= "Copy populated the
    // slot").
    if (!s_clipboard.active) {
        if (Editor_HoverTraceEnabled()) {
            Editor_HoverTrace(
                L"[glazeline] paste-noop reason=empty-clipboard\n");
        }
        return;
    }

    // Resolve target via Add's resolver — same mental model as Add Zone /
    // Add Container. Selected container → inside it; selected leaf →
    // sibling; nothing → root.
    ProfileLayout* target = Editor_ResolveAddTargetContainer(p);
    if (!target) return;

    if (Editor_Inspector_HasFocus()) {
        Editor_Inspector_FlushOnFocusChange(hwnd);
    }
    Editor_CancelDrag(L"paste");

    // Deep-clone the slot's contents. The clone is what gets mutated by
    // the id-remap pass below; the slot itself is preserved unchanged so
    // a second paste produces another fresh copy (each paste mints a new
    // unique-against-current id set).
    LayoutChild              cloneNode  = Persist_CloneLayoutChild(s_clipboard.node);
    std::vector<ZoneConfig>  cloneZones = s_clipboard.zones;  // value-copy

    // Build the old→new id map. exactly one id to remap.
    //
    // if the slot was populated by Cut, pass oldIds as preferredIds — the generator tries
    // each original first, falling through to fresh "new_zone_N" only when an original
    // collides with the current profile (e.g., second paste from the same cut slot, where
    // the first paste already reused the originals).
    std::vector<std::wstring> oldIds;
    oldIds.reserve(cloneZones.size());
    for (const auto& z : cloneZones) oldIds.push_back(z.id);
    const std::vector<std::wstring> preferredIds =
        s_clipboard.wasCut ? oldIds : std::vector<std::wstring>{};
    const std::vector<std::wstring> newIds =
        Editor_MakeUniqueZoneIds(p, (int)oldIds.size(), preferredIds);

    auto remapOf = [&](const std::wstring& oldId) -> std::wstring {
        for (size_t i = 0; i < oldIds.size(); ++i) {
            if (oldIds[i] == oldId) return newIds[i];
        }
        return oldId;  // not in map — shouldn't happen for well-formed slot
    };

    // Apply the map to BOTH halves of the clone — by-construction closed mapping. The
    // cloned LayoutChild's leaf zoneId fields point at the new ids; the cloned ZoneConfigs'
    // ids match.
    //
    // generalization: walk the cloned subtree and rewrite EVERY leaf's zoneId (not just the
    // LayoutChild root's). For a leaf, the walker treats it as a 1-node tree and rewrites
    // the root directly; for a container, it iterates nested.children recursively. Single
    // primitive (Editor_RewriteLeafZoneIdsInSubtree), two callers' worth of behavior. The
    // ZoneConfig loop below is unchanged — vector iteration applies the same map to all N
    // entries trivially.
    Editor_RewriteLeafZoneIdsInSubtree(cloneNode, oldIds, newIds);
    for (auto& zc : cloneZones) zc.id = remapOf(zc.id);
    // role is INTENTIONALLY NOT remapped. Content binding at render_layout.cpp matches
    // src.role == pz.role; the role is the content-binding key while id is the layout
    // identity. Paste DUPLICATES a zone whose role carries its content binding —
    // overwriting role would orphan the cloned zone from its content ("no content match
    // (rendered empty)" diagnostic at render_layout.cpp, the blank-paste bug). This matches
    // the Cut+Paste roundtrip contract too: cut + paste restores the exact zone — id
    // preferred-then-remapped, role preserved verbatim, so content rendering follows
    // automatically.
    //
    // Add Zone's path STILL sets role=id (correct there — Add Zone creates a NEW zone with
    // no prior content binding, so the synthetic role and id are intentionally equal).
    // Paste's path (this site) preserves the SOURCE role across the clone.

    Editor_Undo_Begin(g_activeProfileIdx);

    // Grid auto-grow — fourth caller of the inlined primitive (Add Zone,
    // Add Container, DnD cross-container being the others). One extra
    // child slot needed for the pasted leaf.
    if (target->type == LayoutType::Grid) {
        int used = 0;
        for (const auto& ch : target->children) {
            used += std::max(1, ch.colSpan) * std::max(1, ch.rowSpan);
        }
        const int capacity = std::max(1, target->rows) *
                             std::max(1, target->columns);
        const int incoming = 1;
        if (used + incoming > capacity) {
            const bool singleRow =
                (target->rows == 1 && target->columns >= 1);
            if (singleRow) target->columns += 1;
            else           target->rows    += 1;
        }
    }

    // Insert the cloned ZoneConfigs into p.zones[] BEFORE the LayoutChild
    // (so the post-ApplyFullLayoutPipeline validator sees the closed
    // mapping when it runs — the leaf's zoneId is already resolvable).
    // Order between p.zones[] and target->children doesn't actually
    // affect correctness (the validator runs after both mutations), but
    // keeping zones-first matches the dump's "zones" section appearing
    // before the layout tree.
    for (auto& zc : cloneZones) p.zones.push_back(std::move(zc));

    target->children.push_back(std::move(cloneNode));
    const LayoutChild* newChildPtr = &target->children.back();
    const std::wstring newLeafId   = newIds.empty() ? std::wstring{} : newIds[0];

    ApplyFullLayoutPipeline();

    // Selection by pointer-identity (same primitive Add Container uses).
    g_editorSelectIdx = -1;
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        if (p.debugRects[(size_t)i].editChild == newChildPtr) {
            g_editorSelectIdx = i; break;
        }
    }
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;

    // Pass the new leaf's id to Undo_Commit — Ctrl+Z restores the
    // pre-paste state (new leaf gone, new ZoneConfig gone). The id-scan
    // inside ApplyProfileAndRestoreSelection won't find newLeafId in the
    // restored tree → selection clears, matching Add Zone's contract.
    Editor_Undo_Commit(g_activeProfileIdx, newLeafId);

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[256];
        // Two trace shapes — leaf preserves the existing copy_paste_zone gate's regex
        // (oldId/newId fields); container reports zoneCount because no single id is
        // load-bearing for the harness. Both share kind=, selectIdx= for cross-case
        // parsing.
        if (s_clipboard.node.nested) {
            swprintf_s(tb,
                L"[glazeline] paste kind=container zoneCount=%d "
                L"selectIdx=%d\n",
                (int)newIds.size(), g_editorSelectIdx);
        } else {
            _snwprintf_s(tb, _TRUNCATE,
                L"[glazeline] paste kind=leaf oldId='%ls' newId='%ls' "
                L"selectIdx=%d\n",
                oldIds.empty() ? L"" : oldIds[0].c_str(),
                newLeafId.c_str(), g_editorSelectIdx);
        }
        Editor_HoverTrace(tb);
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_CutSelected(HWND hwnd)
{
    // Finish typing and drop any drag first: both can rebuild the rects that
    // the selection below points into.
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Editor_CancelDrag(L"cut-selected");

    // Resolve selection + capture identity BEFORE Editor_CopySelected mutates the
    // clipboard. The captured identity rides through to Editor_PerformDeleteMutation below
    // — same data flow Editor_Delete- Selected's empty/leaf branch uses.
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    if (g_editorSelectIdx < 0 ||
        g_editorSelectIdx >= (int)p.debugRects.size()) return;
    const LayoutDebugRect& sd = p.debugRects[(size_t)g_editorSelectIdx];

    // Root refusal — same gate Copy / Delete use. Silent no-op + trace.
    if (sd.editChild == nullptr) {
        if (Editor_HoverTraceEnabled()) {
            Editor_HoverTrace(
                L"[glazeline] cut-refused reason=root\n");
        }
        return;
    }
    LayoutChild* lc = sd.editChild;
    ProfileLayout* parent = sd.editParent;
    const int childIdx = sd.editChildIdx;
    if (!parent || childIdx < 0 ||
        childIdx >= (int)parent->children.size())
    {
        return;  // Defensive — shouldn't happen for a non-root debugRect.
    }

    const bool         isLeaf        = !sd.isContainer;
    const std::wstring deletedZoneId = isLeaf ? sd.zoneId : std::wstring{};
    ProfileLayout* const parentPL    = parent;
    const bool isPopulatedContainer =
        sd.isContainer && lc->nested && !lc->nested->children.empty();

    // Gesture-boundary trace BEFORE the copy/delete sub-traces fire.
    // Harness can grep this single line to verify the cut gesture
    // ran (versus needing to correlate adjacent copy + delete
    // traces that might appear from unrelated activity).
    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[192];
        _snwprintf_s(tb, _TRUNCATE,
            L"[glazeline] cut kind=%ls id='%ls' wasPopulated=%d\n",
            isLeaf ? L"leaf" : L"container",
            deletedZoneId.c_str(),
            isPopulatedContainer ? 1 : 0);
        Editor_HoverTrace(tb);
    }

    // Step 1: copy. Editor_CopySelected populates s_clipboard via deep
    // clone + zone collection; no profile mutation. Its root-refusal
    // gate is redundant with the one above (silently no-ops if hit).
    Editor_CopySelected(hwnd);
    // Mark the slot as a cut-source AFTER Editor_CopySelected has
    // cleared the flag (Copy always resets wasCut=false). The
    // post-copy set makes the next Paste prefer the original ids —
    // restoring identity on the cut roundtrip when the originals
    // are free (which they are immediately after the delete step
    // below; a second paste from the same slot finds them taken
    // and regenerates per the Editor_MakeUniqueZoneIds spec).
    s_clipboard.wasCut = true;

    // Step 2: delete WITHOUT modal. Editor_DeleteSelected would route
    // populated containers through Editor_ShowModal_DeleteConfirm; cut
    // skips the modal entirely (move-like gesture; clipboard is the
    // safety). Call Editor_PerformDeleteMutation directly with the
    // pre-resolved identity — same primitive Delete's empty/leaf
    // branch uses.
    Editor_PerformDeleteMutation(hwnd, lc, parent, childIdx,
                                  isLeaf, isPopulatedContainer,
                                  deletedZoneId, parentPL);
}

// ─── Menu bar ─────────────────────────────────────────
// Two access points: a getter for the renderer's active-item highlight, and an opener that
// both the click handler and the hover-switch handler route through. Single-source-of-truth
// for "menu A dropdown opens with these items anchored here" — adding new menu items later
// means changing one items vector, not coordinating two call sites.

int Editor_GetOpenMenuBarCmd() {
    return s_openMenuBarCmd;
}

void Editor_OpenMenuBarDropdown(HWND hwnd, D2D1_RECT_F pillRect, int cmd) {
    // Build the dropdown's PopupItem list per menu. Each branch produces the same PopupItem
    // shape the profile chip dropdown uses; the post-Slice-4 follow-up is filling these in
    // as real menus arrive. Unhandled menus fall through to the "(no items yet)"
    // placeholder so future additions don't crash; sub-menus that DO have items light up
    // immediately.
    std::vector<PopupItem> items;
    const auto add = [&](const wchar_t* label, int itemCmd, bool enabled = true, bool checked = false) {
        PopupItem it;
        it.label    = label;
        it.cmd      = itemCmd;
        it.disabled = !enabled;
        it.checked  = checked;
        items.push_back(std::move(it));
    };
    const auto separator = [&] {
        PopupItem it;
        it.kind = PopupItemKind::Separator;
        items.push_back(std::move(it));
    };
    const bool hasSelection = g_editorSelectIdx >= 0;
    switch (cmd) {
        case 14:   // File
            add(L"Save (Ctrl+S)", 9, Persist_IsProfileDirty(g_activeProfileIdx));
            add(L"Save all", 40, Persist_DirtyCount() > 0);
            separator();
            add(L"Open assets folder", 41);
            separator();
            add(L"Close editor (F3)", 8);
            add(L"Quit", 1);
            break;
        case 15:   // Edit
            add(L"Undo (Ctrl+Z)", 12, Editor_Undo_CanUndo(g_activeProfileIdx));
            add(L"Redo (Ctrl+Y)", 13, Editor_Undo_CanRedo(g_activeProfileIdx));
            separator();
            add(L"Cut (Ctrl+X)", 33, hasSelection);
            add(L"Copy (Ctrl+C)", 34, hasSelection);
            add(L"Paste (Ctrl+V)", 35, Editor_ClipboardIsActive());
            add(L"Delete (Del)", 32, hasSelection);
            separator();
            add(L"Add zone", 30);
            add(L"Add container", 31);
            break;
        case 16:   // View
            add(L"Overlay (F2)", 4, true, g_debugOverlay);
            add(L"Grid", 10, true, g_editorGrid);
            add(L"Gaps", 11, true, g_editorGaps);
            separator();
            add(L"Take snapshot", 6);
            add(L"Compare with snapshot", 7, !g_snapshotPinned.empty(), g_snapshotShow);
            separator();
            add(L"Fit to window (Shift+1)", 42);
            add(L"Actual size (Shift+0)", 43);
            add(L"Zoom to selection (Shift+2)", 44, hasSelection);
            break;
        default:   // Help
            add(L"Keyboard shortcuts", 45);
            add(L"Project page", 46);
            separator();
            add(L"About Glazeline", 47);
            break;
    }

    const D2D1_RECT_F anchor = {pillRect.left, pillRect.top,
                                pillRect.right, pillRect.bottom + 4.0f};
    s_openMenuBarCmd = cmd;
    // While the popup is open, WM_MOUSEMOVE is forwarded to the popup gate
    // and the toolbar's own hover state stops updating — g_toolbarHoverPill
    // freezes at whichever pill was hovered at click time. If we leave it
    // pointing at the just-clicked menu pill, the hover highlight re-
    // engages the moment the popup closes (target stays at 1.0 via the
    // stale hoverPill==slot path). Clear it here so isActive becomes the
    // sole driver of the open-menu highlight while the popup is up, and
    // the post-close render starts from a clean hover slate.
    g_toolbarHoverPill = -1;
    Editor_ShowPopup(hwnd, anchor, PopupAnchor::BelowRect, std::move(items),
                     [hwnd](int chosenCmd) {
                         // onChoice fires on item click (chosenCmd > 0) AND
                         // natural dismiss (Esc / click-outside, chosenCmd == 0).
                         // Either way, the dropdown is gone — clear the
                         // open-cmd state so the next menu interaction
                         // starts from a clean slate. The hover-switch path
                         // uses Editor_Popup_DismissImmediate which does NOT
                         // fire onChoice, so it manages s_openMenuBarCmd
                         // directly (overwriting via the next
                         // Editor_OpenMenuBarDropdown).
                         s_openMenuBarCmd = -1;
                         if (chosenCmd > 0) Editor_DispatchMenuCmd(hwnd, chosenCmd);
                     });
}

// ─── Canvas double-click → dock-hosted content edit ────────
//
// Editor mode only. Resolves the deepest debugRect under the click via FindDeepestRectAt
// (same path layout-edit hover/select uses), filters to leafs, captures the rect's
// view-space extent as the warp source. Attaches the content edit state to the panel TU,
// then opens the dock with the descriptor wiring this attachment's lifecycle:
//   onApply         → ContentPanel_CommitEdits  (OK pill / Enter)
//   onCloseDecision → ContentPanel_RollbackEdits (Cancel/Esc/X/WM_CLOSE
//                       AND defensive WM_DESTROY tail; idempotent via
//                       s_dirty)
//   onClosed        → Editor_ContentPanel_DetachFromDock (idempotent
//                       via s_contentEditAttached)
//
// Amendment C — drop-on-busy: Editor_DockWindow_IsOpen check BEFORE AttachToDock. Without
// it, repeated dblclks during a close-warp would seed the panel's state, then onClosed
// would clear it before the new Open completed — a churn that would briefly desync the dock
// title vs. the staged content. The dropping is silent (no flash, no user-visible fail);
// the dock is already up doing something, the user can finish it first.
bool Editor_OnLButtonDblClk(HWND hwnd, float px, float py) {
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    if (Editor_DockWindow_IsOpen()) return false;   // Amendment C
    if (Editor_Modal_IsActive() || Editor_Popup_IsActive() ||
        Editor_ColorPicker_IsActive() || Editor_FontPicker_IsActive()) return false;
    {
        RECT rc; GetClientRect(hwnd, &rc);
        const D2D1_RECT_F in = Editor_ResolveShell((float)rc.right, (float)rc.bottom).interior;
        if (px < in.left || px >= in.right || py < in.top || py >= in.bottom) return false;
    }
    if (g_activeProfileIdx < 0 ||
        g_activeProfileIdx >= (int)g_cfg.profiles.size()) return false;
    const DisplayProfile& p = g_cfg.profiles[(size_t)g_activeProfileIdx];
    if (p.debugRects.empty()) return false;

    // Mouse → canvas hit-test.
    const D2D1_POINT_2F canvas = Editor_ViewToCanvas(px, py);
    const int picked = FindDeepestRectAt(p.debugRects, canvas.x, canvas.y);
    if (picked < 0) return false;
    const LayoutDebugRect& d = p.debugRects[(size_t)picked];
    if (d.isContainer || d.zoneId.empty()) return false;  // leaf-only filter

    // Convert the leaf's canvas-space outer rect → view (window pixel)
    // coords for the warp source. The viewport mapping is identity in
    // runtime mode; in editor mode we apply the same scale + translate
    // the Render() path uses (forward direction = canvas * scale +
    // contentOrigin).
    RECT cr; GetClientRect(hwnd, &cr);
    const float winW = (float)(cr.right - cr.left);
    const EditorViewport vp = Editor_ResolveViewport(winW);
    const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    const float vx0 = d.outerX * s + vp.contentOrigin.x;
    const float vy0 = d.outerY * s + vp.contentOrigin.y;
    const float vx1 = (d.outerX + d.outerW) * s + vp.contentOrigin.x;
    const float vy1 = (d.outerY + d.outerH) * s + vp.contentOrigin.y;
    const D2D1_RECT_F sourceRect = { vx0, vy0, vx1, vy1 };

    // PIN — Attach BEFORE Open so DockOnOpenStart's CaptureDockWarp Bitmap renders the
    // attached content into the warp bitmap. Render DockInto reads
    // Editor_ContentPanel_IsAttached() and calls the RenderInto path which uses
    // s_zoneSnapshot seeded by AttachToDock.
    //
    // BUG-4 AMENDMENT — Attach RETURNS BOOL. On false (zone unresolvable between this click
    // and attach — vanished or unbound to content), bail clean: no dock open, no crash. The
    // alternative used to be Attach forcing s_contentEditAttached=true with stale state,
    // then RenderInto's defensive Close → Apply FullLayoutPipeline INSIDE the warp's sub-RT
    // BeginDraw → corrupt bitmap → main's EndDraw crash. Returning false here lets the
    // dblclk become a pure no-op for the unresolvable case.
    if (!Editor_ContentPanel_AttachToDock(d.zoneId)) {
        return false;
    }

    DockWindowDescriptor desc;
    desc.title           = L"Edit content — " + d.zoneId;
    desc.sourceRect      = sourceRect;
    desc.onApply         = [] { return ContentPanel_CommitEdits(); };
    desc.onCloseDecision = [] { ContentPanel_RollbackEdits(); };
    desc.onClosed        = [] { Editor_ContentPanel_DetachFromDock(); };
    Editor_DockWindow_Open(hwnd, desc);
    return true;
}
