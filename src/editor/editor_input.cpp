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
#include <map>
#include <string>

#include <d2d1.h>

#include "editor_input.h"
#include "editor_chrome.h"     // toolbar / rail / inspector point-inside, ToolRailCmd, CMD_PROFILE_BASE, g_toolbar* / g_toolRail* arrays
#include "editor_inspector.h"  // Editor_Inspector_HandleClick
#include "editor_inspector_pickers.h"  // color picker input gates
#include "editor_font_picker.h"        // Polish #8: font picker input gates
#include "editor_content_mode.h"
#include "editor_content_panel.h"
#include "editor_constants.h"  // kEditorSnapGridPx
#include "editor_persist.h"     // Persist_IsProfileDirty for dropdown labels
#include "editor_undo.h"       // Editor_Undo_Begin / _Commit / _Abort / Editor_Undo / Editor_Redo
#include "editor_widgets.h"    // Editor_Widget_Delete
#include "editor_structure.h"  // Add placement, delete cleanup
#include "editor_modal.h"      // modal input-gate at editor entry-point level
#include "editor_popup.h"      // popup input-gate + Editor_ShowPopup
#include "editor_shell.h"      // EditorMode, g_editorMode, EditorShell, Editor_ResolveShell
#include "editor_viewport.h"   // g_rt, g_windowHeight, EditorViewport, Editor_ResolveViewport, Editor_ViewToCanvas
#include "editor_overlay.h"    // g_animTime / g_warn* not used here; kept for shared editor decls if needed
#include "../app_config.h"     // AppConfig + extern g_cfg — editor profile accessors
#include "../layout/layout_compile.h"  // compile types
#include "../render/render_layout.h"   // EffectiveBrandRect / EffectiveClockRect, ArtboardWidth, g_zoneDrawnRects

void RefreshActiveProfileResourcesKeepWindow();  // main.cpp — the same, window untouched
extern std::vector<Zone> g_zones;                // main.cpp — runtime zones (zone-drawn trace)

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

// Auto fit (2b): until the user zooms or pans, the strip sits centered in the canvas at
// 100%, scaled down only when it is wider or taller than the space (never up). Re-run
// every frame so a window resize or a new strip size keeps it right. A zoom or scroll
// value that differs from what auto fit last wrote means the user took over; auto fit
// then stays off for this profile until it is turned back on (editor enter with no saved
// manual view, or Editor_SetAutoFit).
static bool  s_autoFit       = true;
static bool  s_autoWritten   = false;
static float s_autoZoom = 1.0f, s_autoScrollX = 0.0f, s_autoScrollY = 0.0f;
static std::map<int, bool> s_profileAutoFit;   // per profile, beside s_profileViews

static bool NoAutoFitForTests()
{
    static const bool s_off = GetEnvironmentVariableW(L"GLAZELINE_TEST_NO_AUTOFIT", nullptr, 0) > 0;
    return s_off;
}

void Editor_SetAutoFit(bool on)
{
    s_autoFit     = on;
    s_autoWritten = false;
}

void Editor_StepAutoFit()
{
    // Runs at the start of every frame, so the test sync is stepped here too (it self-gates
    // and costs one compare when no script is waiting).
    Editor_TestSync_Step();
    if (g_editorMode != EditorMode::LayoutEdit || !g_rt) return;
    // Test hook: GLAZELINE_TEST_NO_AUTOFIT keeps the old placement (100%, top left) that
    // older scripts click by fixed screen positions.
    if (NoAutoFitForTests()) return;
    if (s_autoWritten && (g_editorUserZoom != s_autoZoom ||
                          g_editorScrollX  != s_autoScrollX ||
                          g_editorScrollY  != s_autoScrollY)) {
        s_autoFit = false;
        s_autoWritten = false;
    }
    if (!s_autoFit) return;
    const float winW    = g_rt->GetSize().width;
    const float clientH = g_rt->GetSize().height;
    const EditorShell s = Editor_ResolveShell(winW, clientH);
    const float availW = std::max(1.0f, (s.interior.right - s.interior.left) - 2.0f * kEditorStagePadPx);
    const float availH = std::max(1.0f, (s.interior.bottom - s.interior.top) - 2.0f * kEditorStagePadPx);
    const float canvasW = std::max(1.0f, ArtboardWidth());
    const float canvasH = std::max(1.0f, ArtboardHeight());
    const float zoom = std::min(1.0f, std::min(availW / canvasW, availH / canvasH));
    Editor_SetZoomCenterOnCanvas(zoom, canvasW * 0.5f, canvasH * 0.5f);
    s_autoZoom    = g_editorUserZoom;
    s_autoScrollX = g_editorScrollX;
    s_autoScrollY = g_editorScrollY;
    s_autoWritten = true;
}

bool Editor_AutoFitOn() { return s_autoFit; }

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
    s_profileAutoFit[g_activeProfileIdx] = s_autoFit;
}

void Editor_LoadProfileViewOrFit()
{
    if (g_activeProfileIdx < 0) return;
    // Auto fit unless the user had set their own view for this profile.
    auto af = s_profileAutoFit.find(g_activeProfileIdx);
    Editor_SetAutoFit(af == s_profileAutoFit.end() || af->second);
    if (s_autoFit && !NoAutoFitForTests()) { Editor_StepAutoFit(); return; }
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
    Editor_TraceAppend(buf);
}

void Editor_PushFlagsForEditorEnter() {
    s_savedOverlay = g_debugOverlay;
    s_savedGrid    = g_editorGrid;
    s_savedGaps    = g_editorGaps;
    // Labels (g_debugOverlay, the engine's labels on every zone) starts off: the selection tag says what
    // is selected. It keeps whatever the strip had (F2 / GLAZELINE_DEBUG_OVERLAY).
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
// Sides (format 2 step 6): what the dragged handle's edge on each axis does, planned at the
// press (Editor_Side_Plan: the space it moves, its limits). An axis the handle doesn't move,
// or one that takes whole grid cells (below), has no plan (ok = false).
static SideDrag s_planX, s_planY;
// Whether the preview follows the plan on that axis (false while a grid edge takes cells).
static bool s_planXLive = false, s_planYLive = false;
// Grid spans (2b, option 5): a grid child's right / bottom edge dragged past its cells
// takes whole cells (colSpan / rowSpan). Track = one cell's size plus its gap; the max
// span is the most cells that still leave every child of the grid placed inside it.
struct GridSpanAxis {
    bool  on = false;         // the child is in a grid and this axis's edge can take cells
    float track = 0.0f;       // one cell, canvas px
    float gap = 0.0f;
    int   startSpan = 1, maxSpan = 1, previewSpan = 1;
    float Extent(int s) const { return (float)s * track + (float)(s - 1) * gap; }
};
static GridSpanAxis s_spanX, s_spanY;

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
    Editor_TraceAppend(line);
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
    Editor_TraceAppend(line);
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
    Editor_TraceAppend(line);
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
        // (container being size-tested against dest's predicted incoming dims). Field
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
        AxisSize preAuthorW;
        AxisSize preAuthorH;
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
        // Where the item will land (picture 28), found on every move by
        // Editor_FindDropLanding. Nothing is moved before release, so debugRects and the
        // tree pointers stay as they were at threshold-cross until then.
        int            draggedIdx  = -1;        // debugRects index of the dragged item
        std::wstring   label;                   // its name, for the pill under the pointer
        bool           landFound   = false;     // the pointer is over a container
        bool           landOk      = false;     // ... that can take the item there
        ProfileLayout* landParent  = nullptr;
        int            landIndex   = -1;        // insert before this child (as children are now)
        int            landDestIdx = -1;        // debugRects index of that container
        bool           landIsBox   = false;     // empty container: the marker is its inside
        D2D1_RECT_F    landMarker  = {0, 0, 0, 0};
        const wchar_t* landReason  = nullptr;   // why not, in plain words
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

// Dragging the brand or the clock (defined with them, at the end of this file).
static void WidgetDrag_Arm(HWND hwnd, EditorChromeSel which, POINT pt);
static bool WidgetDrag_OnMouseMove(HWND hwnd, POINT pt);
static bool WidgetDrag_OnLButtonUp(HWND hwnd);
static bool WidgetDrag_Moved();
static void WidgetDrag_Cancel();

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
            leaf.w         = s_dragMode.preAuthorW;
            leaf.h         = s_dragMode.preAuthorH;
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

    // Nothing moves during a drag (the landing is only shown), so a cancel is a state wipe:
    // no revert, no rebuild, and the selection stays.
    s_dragCandidate           = EditorDragCandidate{};
    s_dragMode                = EditorDragMode{};
    s_dragPreDirtyProfileIdx  = -1;
    s_dragPreDirty            = false;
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
                if (s_dragMode.flashActive || s_dragMode.snapBackActive) {
                    // Only the snap-back animation is left, and its zone is gone: end it as
                    // its last frame does. Cancelling would re-run the layout from inside
                    // this loop and drop the pending undo step of the edit in progress.
                    s_dragMode               = EditorDragMode{};
                    s_dragPreDirtyProfileIdx = -1;
                    s_dragPreDirty           = false;
                } else {
                    // The cancel re-runs the layout, and this pass with it, which drops
                    // every stale entry. i and seen[] no longer match the vector.
                    Editor_CancelDrag(L"recompile-invalidated");
                    return;
                }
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
//     width and height ← Fill (weight 1): flex 1 along a Row / Column, the full cross
//                         extent, the whole cell in a Grid
//     col, hasCol, row, hasRow
//     colSpan ← 1, rowSpan ← 1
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
                                                LayoutType /*destType*/)
{
    // Clear sizing fields wholesale — single source of truth for
    // "this leaf has no dest-type-specific authoring anymore."
    leaf.w         = AxisSize::Fill();
    leaf.h         = AxisSize::Fill();
    leaf.col       = 0;
    leaf.row       = 0;
    leaf.hasCol    = false;
    leaf.hasRow    = false;
    leaf.colSpan   = 1;
    leaf.rowSpan   = 1;
    // zoneId, nested, align deliberately untouched. Align is cross-container user intent
    // (Start/Center/End reads semantically the same regardless of dest type).
}

// b — R-D-3 recursive container-fit predicate. Speculatively compiles `container` against
// an (availW × availH) outer rect using CompileLinear's sizing math. Returns false iff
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
        const AxisSize& m = MainSize(ch, container->type);
        if (m.IsFixed()) sumFixed += m.value;
        else             sumFlex  += m.value;
    }
    const int   n        = (int)container->children.size();
    // Row containers consume columnGap; Column containers consume rowGap. axisIsX captured
    // immediately above. Legacy single-gap data has rowGap==columnGap, so this is
    // byte-identical pre-split.
    const int   axisGap  = axisIsX ? container->columnGap : container->rowGap;
    const float totalGap = (float)(axisGap * std::max(0, n - 1));
    float aFlex = std::max(0.0f, majorLen - sumFixed - totalGap);
    // Fixed sizes never shrink (CompileLinear): an overflowing container leaves Fill 0.
    if (sumFixed + totalGap > majorLen + 0.5f) aFlex = 0.0f;
    for (const auto& ch : container->children) {
        const AxisSize& m = MainSize(ch, container->type);
        float major = 0.0f;
        if      (m.IsFixed())     major = m.value;
        else if (sumFlex > 0.0f)  major = (m.value / sumFlex) * aFlex;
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

// ─── Where a dragged item lands (format 2 step 4, picture 28) ───────────────
// Any zone or container can go into any container, the strip included. The landing is the
// deepest container under the pointer (the dragged item and everything inside it don't
// count); within kDropEdgeBandPx of a nested container's side along its parent's direction
// it is the parent instead, just before or after that container, so the space beside a
// container that fills its parent can still be reached. Inside, the place is picked by the
// middles of the items already there. The item keeps its own Width and Height. Refused:
// a grid whose places are written in the file, or one it doesn't already sit in, and a
// place where an item would end up under the minimum (kMinLeafReadableHeightPx) when it
// wasn't before.
static constexpr float kDropEdgeBandPx = 12.0f;   // screen px; a hit tolerance, like kEditorHandleHit
static const wchar_t kDropRefuseRoom[] = L"There isn't room for it there.";
static const wchar_t kDropRefuseGrid[] =
    L"This grid's places are set in the layout file, so it can't take items by dragging.";

// Whether `item` fits in `dest` (Across or Stacked): no Fill item ends up under the minimum
// unless one already was, and a container's own items still fit at its new size unless
// they already didn't. Mirrors CompileLinear's sizing (Fixed exact, Fill shares the rest).
static bool Editor_DropLeavesRoom(const ProfileLayout* dest, const LayoutDebugRect& destRect,
                                  const LayoutChild& item, bool sameParent, int srcIdx,
                                  const LayoutDebugRect& itemRect)
{
    if (dest->type != LayoutType::Row && dest->type != LayoutType::Column) return true;
    const bool  axisIsX  = (dest->type == LayoutType::Row);
    const float majorLen = axisIsX ? destRect.innerW : destRect.innerH;
    const float crossLen = axisIsX ? destRect.innerH : destRect.innerW;
    const int   axisGap  = axisIsX ? dest->columnGap : dest->rowGap;
    auto leftover = [&](float sumFixed, int n) {
        return std::max(0.0f, majorLen - sumFixed - (float)(axisGap * std::max(0, n - 1)));
    };
    constexpr float kNoFill = 1.0e9f;   // "no Fill item": nothing to fall under the minimum
    float fixedB = 0.0f, flexB = 0.0f, minWB = kNoFill;
    int   nB = 0;
    for (int i = 0; i < (int)dest->children.size(); ++i) {
        if (sameParent && i == srcIdx) continue;
        const AxisSize& m = MainSize(dest->children[(size_t)i], dest->type);
        if (m.IsFixed()) fixedB += m.value;
        else { flexB += m.value; minWB = std::min(minWB, m.value); }
        ++nB;
    }
    const AxisSize& im = MainSize(item, dest->type);
    const float fixedA = fixedB + (im.IsFixed() ? im.value : 0.0f);
    const float flexA  = flexB  + (im.IsFixed() ? 0.0f : im.value);
    const float minWA  = im.IsFixed() ? minWB : std::min(minWB, im.value);
    const float before = flexB > 0.0f ? minWB / flexB * leftover(fixedB, nB) : kNoFill;
    const float after  = flexA > 0.0f ? minWA / flexA * leftover(fixedA, nB + 1) : kNoFill;
    if (after < kMinLeafReadableHeightPx && after < before) return false;
    if (item.nested && !sameParent) {
        const float major = im.IsFixed() ? im.value
                          : (flexA > 0.0f ? im.value / flexA * leftover(fixedA, nB + 1) : 0.0f);
        const bool fitsNow   = Editor_PredictContainerFitsAt(item.nested.get(),
                                                             itemRect.outerW, itemRect.outerH);
        const bool fitsThere = Editor_PredictContainerFitsAt(item.nested.get(),
                                                             axisIsX ? major : crossLen,
                                                             axisIsX ? crossLen : major);
        if (fitsNow && !fitsThere) return false;
    }
    return true;
}

// Fills s_dragMode.land* for the pointer at canvas point `c`. `edgeBand` is in canvas units.
static void Editor_FindDropLanding(const DisplayProfile& p, D2D1_POINT_2F c, float edgeBand)
{
    EditorDragMode& m = s_dragMode;
    m.landFound = false;  m.landOk = false;   m.landParent = nullptr; m.landIndex  = -1;
    m.landDestIdx = -1;   m.landIsBox = false; m.landMarker = {0, 0, 0, 0}; m.landReason = nullptr;
    const auto&    dr     = p.debugRects;
    const int      dragIdx = m.draggedIdx;
    ProfileLayout* src    = m.originalParent;
    const int      srcIdx = m.originalSlotIdx;
    if (dragIdx < 0 || dragIdx >= (int)dr.size() || !src ||
        srcIdx < 0 || srcIdx >= (int)src->children.size()) return;
    auto inDragged = [&](int i) {
        for (int k = i; k >= 0 && k < (int)dr.size(); k = dr[(size_t)k].parentIdx)
            if (k == dragIdx) return true;
        return false;
    };
    auto contains = [&](const LayoutDebugRect& d) {
        return c.x >= d.outerX && c.x < d.outerX + d.outerW &&
               c.y >= d.outerY && c.y < d.outerY + d.outerH;
    };
    int best = -1;
    for (int i = 0; i < (int)dr.size(); ++i) {
        const LayoutDebugRect& d = dr[(size_t)i];
        if (!d.isContainer || d.widget != StripWidget::None || inDragged(i) || !contains(d)) continue;
        if (best < 0 || d.depth > dr[(size_t)best].depth) best = i;
    }
    if (best < 0) return;
    m.landFound = true;

    // Beside a nested container, along its parent's direction: the parent takes it.
    int destIdx = best, forced = -1;
    {
        const LayoutDebugRect& b = dr[(size_t)best];
        if (b.editChild && b.parentIdx >= 0 && b.parentIdx < (int)dr.size()) {
            const LayoutDebugRect& par = dr[(size_t)b.parentIdx];
            if (par.type == LayoutType::Row || par.type == LayoutType::Column) {
                const bool  x    = par.type == LayoutType::Row;
                const float lo   = x ? b.outerX : b.outerY;
                const float hi   = lo + (x ? b.outerW : b.outerH);
                const float v    = x ? c.x : c.y;
                const float band = std::min(edgeBand, 0.25f * (hi - lo));
                if (v < lo + band)       { destIdx = b.parentIdx; forced = b.editChildIdx; }
                else if (v >= hi - band) { destIdx = b.parentIdx; forced = b.editChildIdx + 1; }
            }
        }
    }
    const LayoutDebugRect& dd = dr[(size_t)destIdx];
    ProfileLayout* dest = (dd.editChild && dd.editChild->nested) ? dd.editChild->nested.get()
                                                                 : dd.editParent;
    if (!dest) { m.landFound = false; return; }
    m.landParent  = dest;
    m.landDestIdx = destIdx;

    // The items there, in order: all of them for the marker's place, and without the
    // dragged one for the middles.
    std::vector<int> all;
    all.reserve(dest->children.size());
    for (int i = 0; i < (int)dr.size(); ++i)
        if (dr[(size_t)i].parentIdx == destIdx && dr[(size_t)i].editChild) all.push_back(i);
    std::sort(all.begin(), all.end(), [&](int a, int b) {
        return dr[(size_t)a].editChildIdx < dr[(size_t)b].editChildIdx;
    });
    const D2D1_RECT_F inner = {dd.innerX, dd.innerY, dd.innerX + dd.innerW, dd.innerY + dd.innerH};

    if (dest->type == LayoutType::Grid) {
        if (dest != src || !Editor_GridIsPureAuto(dest)) { m.landReason = kDropRefuseGrid; return; }
        m.landIndex  = (int)dest->children.size();
        m.landIsBox  = true;
        m.landMarker = inner;
        for (int k : all) {
            if (k == dragIdx || !contains(dr[(size_t)k])) continue;
            m.landIndex  = dr[(size_t)k].editChildIdx;
            m.landMarker = Editor_DebugRectBounds(dr[(size_t)k]);
            break;
        }
        m.landOk = true;
        return;
    }

    const bool across = dest->type != LayoutType::Column;
    auto lo = [&](int i) { const auto& d = dr[(size_t)i]; return across ? d.outerX : d.outerY; };
    auto hi = [&](int i) { const auto& d = dr[(size_t)i]; return across ? d.outerX + d.outerW : d.outerY + d.outerH; };
    if (forced >= 0) {
        m.landIndex = forced;
    } else {
        const float v = across ? c.x : c.y;
        m.landIndex = (int)dest->children.size();
        for (int i : all) {
            if (i == dragIdx) continue;
            if (v < 0.5f * (lo(i) + hi(i))) { m.landIndex = dr[(size_t)i].editChildIdx; break; }
        }
    }
    // Back in its own place: the marker is that place.
    if (dest == src && (m.landIndex == srcIdx || m.landIndex == srcIdx + 1)) {
        m.landIsBox  = true;
        m.landMarker = Editor_DebugRectBounds(dr[(size_t)dragIdx]);
        m.landOk     = true;
        return;
    }
    // The bar sits in the gap before child landIndex (the end when there is none).
    int j = 0;
    while (j < (int)all.size() && dr[(size_t)all[(size_t)j]].editChildIdx < m.landIndex) ++j;
    if (all.empty()) {
        m.landIsBox  = true;
        m.landMarker = inner;
    } else {
        const float gap     = (float)(across ? dest->columnGap : dest->rowGap);
        const float innerLo = across ? inner.left : inner.top;
        const float innerHi = across ? inner.right : inner.bottom;
        float pos;
        if (j == 0)                    pos = std::max(innerLo, lo(all[0]) - 0.5f * gap);
        else if (j == (int)all.size()) pos = std::min(innerHi, hi(all.back()) + 0.5f * gap);
        else                           pos = 0.5f * (hi(all[(size_t)j - 1]) + lo(all[(size_t)j]));
        m.landMarker = across ? D2D1_RECT_F{pos, inner.top, pos, inner.bottom}
                              : D2D1_RECT_F{inner.left, pos, inner.right, pos};
    }
    if (!Editor_DropLeavesRoom(dest, dd, src->children[(size_t)srcIdx], dest == src, srcIdx,
                               dr[(size_t)dragIdx])) {
        m.landReason = kDropRefuseRoom;
        return;
    }
    m.landOk = true;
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
    // Nothing moves during a drag, so the content stays drawn in its place; the editor
    // dims it there (RenderDropLanding).
    (void)zoneId; (void)out;
    return false;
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
    // A refused landing is shown by the editor (RenderDropLanding) and the status line.
    (void)dr;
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
    // The dragged item is shown by its name in a pill under the pointer (RenderDropLanding),
    // not by a copy of its content.
    (void)zoneId; (void)natural; (void)outGhostRect;
    return false;
}

// b — container ghost geometry accessor. Mirrors Editor_TryGetGhostRectForZoneId's flash +
// snap-back composition but keyed by isContainerDrag instead of zoneId. Returns the src
// rect (compiled source-container outer rect) alongside the ghost rect so the caller in
// main.cpp can build the D2D translate matrix. The src rect derives from
// Editor_LookupContainerOuterCanvas (6b-a helper activated; Pattern-10 paired-extraction's
// second call site).
bool Editor_TryGetContainerGhostInfo(EditorContainerGhostInfo& out)
{
    // As above: a dragged container is shown by its name, and its zones stay drawn.
    (void)out;
    return false;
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

EditorHandle Editor_HandleAt(const D2D1_RECT_F& r, float px, float py,
                             float effectiveScale,
                             const DisplayProfile* profile,
                             int rectIdx)
{
    const float s    = (effectiveScale > 0.0f) ? effectiveScale : 1.0f;
    const float tol  = kEditorHandleHit / s;
    const EditorHandle order[8] = {
        EditorHandle::NW, EditorHandle::NE, EditorHandle::SE, EditorHandle::SW,
        EditorHandle::N,  EditorHandle::E,  EditorHandle::S,  EditorHandle::W,
    };
    for (EditorHandle h : order) {
        // An edge that can't move has no handle to grab.
        if (profile && !Editor_HandleChangesAmount(h, *profile, rectIdx)) continue;
        float cx, cy;
        Editor_HandleCenter(r, h, cx, cy);
        if (fabsf(px - cx) <= tol &&
            fabsf(py - cy) <= tol) {
            return h;
        }
    }
    // An edge can be grabbed anywhere along it, not only at its middle handle. Near a
    // corner the closer edge wins, so a short strip's side is not lost to its top.
    const EditorHandle edges[4] = { EditorHandle::N, EditorHandle::E, EditorHandle::S, EditorHandle::W };
    const bool alongX = (px >= r.left && px <= r.right);
    const bool alongY = (py >= r.top  && py <= r.bottom);
    EditorHandle best = EditorHandle::None;
    float bestDist = tol;
    for (EditorHandle h : edges) {
        if (profile && !Editor_HandleChangesAmount(h, *profile, rectIdx)) continue;
        float dist = tol + 1.0f;
        if      (h == EditorHandle::N && alongX) dist = fabsf(py - r.top);
        else if (h == EditorHandle::S && alongX) dist = fabsf(py - r.bottom);
        else if (h == EditorHandle::W && alongY) dist = fabsf(px - r.left);
        else if (h == EditorHandle::E && alongY) dist = fabsf(px - r.right);
        if (dist <= bestDist) { best = h; bestDist = dist; }
    }
    return best;
}

// Which handle the pointer is near, so only that one is drawn. Set on every mouse move in
// the layout editor; kept while a drag holds the mouse, cleared when the mouse leaves.
namespace {
EditorHandle s_hoverZoneHandle = EditorHandle::None;
int          s_hoverWidgetSide = 0;
int          s_hoverStripAxis = 0;
}  // namespace
EditorHandle Editor_HoveredZoneHandle()   { return s_hoverZoneHandle; }
int          Editor_HoveredWidgetSide()   { return s_hoverWidgetSide; }
int          Editor_HoveredStripAxis()    { return s_hoverStripAxis; }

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

namespace {
// Cell size of a grid child along one axis: its span of the parent's uniform tracks, the
// same arithmetic CompileGrid uses (track = (inner - (n-1)*gap) / n).
// Would every child of grid `pl` land inside it if child `childIdx` spanned cs × rs cells?
// Mirrors CompileGrid's placement: explicit (col,row) children take their cells first in
// order, auto-placed ones scan row-major from a cursor; any child that goes past the grid
// or onto a taken cell means no.
bool GridSpansFit(const ProfileLayout& pl, int childIdx, int cs, int rs)
{
    const int cols = pl.columns, rows = pl.rows;
    if (cols <= 0 || rows <= 0) return false;
    std::vector<char> occ((size_t)(cols * rows), 0);
    auto freeAt = [&](int c, int r, int w, int h) {
        if (c < 0 || r < 0 || c + w > cols || r + h > rows) return false;
        for (int y = r; y < r + h; ++y)
            for (int x = c; x < c + w; ++x)
                if (occ[(size_t)(y * cols + x)]) return false;
        return true;
    };
    auto mark = [&](int c, int r, int w, int h) {
        for (int y = r; y < r + h; ++y)
            for (int x = c; x < c + w; ++x) occ[(size_t)(y * cols + x)] = 1;
    };
    int curC = 0, curR = 0;
    for (int i = 0; i < (int)pl.children.size(); ++i) {
        const LayoutChild& ch = pl.children[(size_t)i];
        const int w = (i == childIdx) ? cs : std::max(1, ch.colSpan);
        const int h = (i == childIdx) ? rs : std::max(1, ch.rowSpan);
        if (ch.hasCol && ch.hasRow) {
            if (!freeAt(ch.col, ch.row, w, h)) return false;
            mark(ch.col, ch.row, w, h);
            continue;
        }
        int c = curC, r = curR;
        bool found = false;
        while (r < rows && !found) {
            if (freeAt(c, r, w, h)) { found = true; break; }
            if (++c >= cols) { c = 0; ++r; }
        }
        if (!found) return false;
        mark(c, r, w, h);
        curC = c + w; curR = r;
        if (curC >= cols) { curC = 0; ++curR; }
    }
    return true;
}

float GridCellExtent(const LayoutDebugRect& parent, const LayoutDebugRect& child, bool axisX)
{
    const int   n    = axisX ? parent.columns : parent.rows;
    const float gap  = (float)(axisX ? parent.columnGap : parent.rowGap);
    const float in   = axisX ? parent.innerW : parent.innerH;
    const int   span = std::max(1, axisX ? child.colSpan : child.rowSpan);
    if (n <= 0) return 0.0f;
    const float track = (in - (float)(n - 1) * gap) / (float)n;
    return std::max(0.0f, (float)span * track + (float)(span - 1) * gap);
}

// Can a grid child's right (axisX) or bottom edge take or give back a cell?
bool GridSpanCanChange(const ProfileLayout& gl, const LayoutChild& gc, int childIdx, bool axisX)
{
    if (gl.columns <= 0 || gl.rows <= 0) return false;
    const int cs = std::max(1, gc.colSpan), rs = std::max(1, gc.rowSpan);
    const int span = axisX ? cs : rs;
    const int most = axisX ? gl.columns : gl.rows;
    if (span > 1) return true;
    return span < most && (axisX ? GridSpansFit(gl, childIdx, cs + 1, rs)
                                 : GridSpansFit(gl, childIdx, cs, rs + 1));
}

// The side a handle moves on one axis (false: it doesn't move that axis).
bool HandleSideOn(EditorHandle h, bool axisX, ItemSide& side)
{
    const bool famE = (h == EditorHandle::E || h == EditorHandle::NE || h == EditorHandle::SE);
    const bool famW = (h == EditorHandle::W || h == EditorHandle::NW || h == EditorHandle::SW);
    const bool famS = (h == EditorHandle::S || h == EditorHandle::SE || h == EditorHandle::SW);
    const bool famN = (h == EditorHandle::N || h == EditorHandle::NE || h == EditorHandle::NW);
    if (axisX) {
        if (famE) { side = ItemSide::Right; return true; }
        if (famW) { side = ItemSide::Left;  return true; }
        return false;
    }
    if (famS) { side = ItemSide::Bottom; return true; }
    if (famN) { side = ItemSide::Top;    return true; }
    return false;
}

// A grid child's Fill right / bottom edge takes or gives back whole cells (its span) rather
// than turning Fixed, as before format 2 step 6.
bool EdgeTakesCells(const DisplayProfile& p, int rectIdx, bool axisX, bool trailing)
{
    const auto& dr = p.debugRects;
    if (rectIdx < 0 || rectIdx >= (int)dr.size() || !trailing) return false;
    const LayoutDebugRect& sd = dr[(size_t)rectIdx];
    if (!sd.editChild || !sd.editParent || sd.editParent->type != LayoutType::Grid) return false;
    if ((axisX ? sd.editChild->w : sd.editChild->h).IsFixed()) return false;
    return GridSpanCanChange(*sd.editParent, *sd.editChild, sd.editChildIdx, axisX);
}

// The plan for dragging one side of debug rect `rectIdx` (ok = false: it can't move).
SideDrag PlanSide(const DisplayProfile& p, int rectIdx, ItemSide side)
{
    SideDrag d;
    if (rectIdx < 0 || rectIdx >= (int)p.debugRects.size()) return d;
    LayoutChild* c = p.debugRects[(size_t)rectIdx].editChild;
    if (c) Editor_Side_Plan(p, c, side, d);
    return d;
}

bool AxisEdgeCanMove(const DisplayProfile& p, int rectIdx, EditorHandle h, bool axisX)
{
    ItemSide side;
    if (!HandleSideOn(h, axisX, side)) return true;   // this axis doesn't move
    const bool trailing = side == ItemSide::Right || side == ItemSide::Bottom;
    if (EdgeTakesCells(p, rectIdx, axisX, trailing)) return true;
    return PlanSide(p, rectIdx, side).ok;
}
}  // namespace

bool Editor_HandleChangesAmount(EditorHandle h, const DisplayProfile& p, int rectIdx)
{
    // Sides only (picture 24): a corner would also move the side across the container
    // whenever the pointer comes near an end of a short edge, as on a 48 px strip.
    if (h == EditorHandle::None || h == EditorHandle::NE || h == EditorHandle::NW ||
        h == EditorHandle::SE || h == EditorHandle::SW)
        return false;
    return AxisEdgeCanMove(p, rectIdx, h, true) && AxisEdgeCanMove(p, rectIdx, h, false);
}

// Test trace (GLAZELINE_INSPECTOR_TRACE): every compiled rect's place on screen and what
// its file says about its size, re-emitted only when something changed. Scripts find
// handles from the client rect and check resize results from the authored values.
//   zone-rect idx=I zone="id" parent=P slot=S main=flex:1.000|size:100|auto
//             cw=W ch=H x=X y=Y w=W h=H      (cw/ch: authored cross width/height or -)
void Editor_TraceZoneRects(const DisplayProfile& p)
{
    if (!Editor_InspectorTraceEnabled() || !g_rt) return;
    static std::wstring s_last;
    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    std::wstring all;
    wchar_t line[320];
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        const LayoutDebugRect& d = p.debugRects[(size_t)i];
        wchar_t mainK[32] = L"root", cw[16] = L"-", ch[16] = L"-";
        if (const LayoutChild* c = d.editChild) {
            const LayoutType pt = d.editParent ? d.editParent->type : LayoutType::Unset;
            if (MainIsFill(*c, pt))       swprintf_s(mainK, L"flex:%.3f", MainSize(*c, pt).value);
            else if (MainIsFixed(*c, pt)) swprintf_s(mainK, L"size:%.0f", MainSize(*c, pt).value);
            else                          wcscpy_s(mainK, L"auto");
            if (CrossWidthFixed(*c, pt))  swprintf_s(cw, L"%.0f", c->w.value);
            if (CrossHeightFixed(*c, pt)) swprintf_s(ch, L"%.0f", c->h.value);
        }
        swprintf_s(line,
            L"[glazeline] zone-rect idx=%d zone=\"%ls\" parent=%d slot=%d main=%ls cw=%ls ch=%ls "
            L"x=%d y=%d w=%d h=%d span=%dx%d mg=%g,%g,%g,%g\n",
            i, d.zoneId.c_str(), d.parentIdx, d.editChildIdx, mainK, cw, ch,
            (int)std::lround(vp.contentOrigin.x + d.outerX * s),
            (int)std::lround(vp.contentOrigin.y + d.outerY * s),
            (int)std::lround(d.outerW * s), (int)std::lround(d.outerH * s),
            d.editChild ? std::max(1, d.editChild->colSpan) : 1,
            d.editChild ? std::max(1, d.editChild->rowSpan) : 1,
            d.editChild ? d.editChild->margin.left : 0.0f, d.editChild ? d.editChild->margin.top : 0.0f,
            d.editChild ? d.editChild->margin.right : 0.0f, d.editChild ? d.editChild->margin.bottom : 0.0f);
        all += line;
        // Where the renderer drew the same leaf last frame, in the same transform.
        if (!d.isContainer && !d.zoneId.empty()) {
            for (size_t zi = 0; zi < g_zones.size() && zi < g_zoneDrawnRects.size() &&
                                zi < g_zoneVisibleRects.size(); ++zi) {
                if (g_zones[zi].id != d.zoneId) continue;
                const D2D1_RECT_F& r = g_zoneDrawnRects[zi];
                const D2D1_RECT_F& v = g_zoneVisibleRects[zi];
                swprintf_s(line, L"[glazeline] zone-drawn idx=%d zone=\"%ls\" x=%d y=%d w=%d h=%d vis_x=%d vis_w=%d\n",
                           i, d.zoneId.c_str(),
                           (int)std::lround(vp.contentOrigin.x + r.left * s),
                           (int)std::lround(vp.contentOrigin.y + r.top * s),
                           (int)std::lround((r.right - r.left) * s),
                           (int)std::lround((r.bottom - r.top) * s),
                           (int)std::lround(vp.contentOrigin.x + v.left * s),
                           (int)std::lround((v.right - v.left) * s));
                all += line;
                break;
            }
        }
    }
    // The strip's size and the saved keys behind it (0 = inherit).
    swprintf_s(line, L"[glazeline] strip-size w=%.0f h=%.0f stored_w=%.0f stored_h=%.0f root_selected=%d "
                     L"view=%d,%d,%d,%d zoom=%.3f overlay=%d\n",
               ArtboardWidth(), ArtboardHeight(), p.containerWidth, p.containerHeight,
               Editor_RootSelected() ? 1 : 0,
               (int)vp.viewportRect.left, (int)vp.viewportRect.top,
               (int)(vp.viewportRect.right - vp.viewportRect.left),
               (int)(vp.viewportRect.bottom - vp.viewportRect.top), s, g_debugOverlay ? 1 : 0);
    all += line;
    // A widget's stored width: its strip item's, else the width it comes back with (0 = the
    // template's).
    auto storedW = [&](bool brand) {
        const float onStrip = LayoutCompile::StripWidgetWidth(p, brand ? StripWidget::Brand : StripWidget::Clock);
        if (onStrip > 0.0f) return onStrip;
        return brand ? p.parkedBrandW : p.parkedClockW;
    };
    // Brand and clock, with the stored width and the selection.
    for (EditorChromeSel which : {EditorChromeSel::Brand, EditorChromeSel::Clock}) {
        const D2D1_RECT_F r = Editor_ChromeRect(which);
        const bool brand = (which == EditorChromeSel::Brand);
        const LayoutChild* wi = FindStripWidget(p, brand ? StripWidget::Brand : StripWidget::Clock);
        const LayoutMargin wm = wi ? wi->margin : LayoutMargin{};
        swprintf_s(line,
            L"[glazeline] chrome-rect which=%ls stored=%.0f selected=%d x=%d y=%d w=%d h=%d mg=%g,%g,%g,%g\n",
            brand ? L"brand" : L"clock", storedW(brand),
            (g_editorChromeSel == which && g_editorSelectIdx < 0) ? 1 : 0,
            (int)std::lround(vp.contentOrigin.x + r.left * s),
            (int)std::lround(vp.contentOrigin.y + r.top * s),
            (int)std::lround((r.right - r.left) * s), (int)std::lround((r.bottom - r.top) * s),
            wm.left, wm.top, wm.right, wm.bottom);
        all += line;
    }
    // Each widget's settings that Delete and Add must keep: on the strip or not, the stored
    // width, and the brand's text and logo path.
    for (int k = 0; k < kWidgetCount; ++k) {
        const WidgetInfo& wi = Editor_Widget_InfoAt(k);
        const bool brand = (wi.kind == WidgetKind::Brand);
        std::wstring ws = L"[glazeline] widget-strip which=";
        ws += wi.traceKey;
        swprintf_s(line, L" on_strip=%d stored=%.0f", Editor_Widget_IsOnStrip(p, wi.kind) ? 1 : 0,
                   storedW(brand));
        ws += line;
        ws += L" text=\"" + (brand ? p.brandChrome.text : std::wstring{}) + L"\"";
        ws += L" logo=\"" + (brand ? p.brandChrome.image.path : std::wstring{}) + L"\"\n";
        all += ws;
    }
    if (all == s_last) return;
    s_last = all;
    size_t start = 0;
    while (start < all.size()) {
        const size_t end = all.find(L'\n', start);
        const std::wstring one = all.substr(start, end - start + 1);
        Editor_InspectorTrace(one.c_str());
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
}

float Editor_ChildSizeLimit(const DisplayProfile& p, int rectIdx, bool axisX)
{
    const auto& dr = p.debugRects;
    if (rectIdx < 0 || rectIdx >= (int)dr.size()) return 0.0f;
    const LayoutDebugRect& sd = dr[(size_t)rectIdx];
    if (!sd.editChild || !sd.editParent) return 0.0f;
    if (sd.parentIdx < 0 || sd.parentIdx >= (int)dr.size()) return 0.0f;
    const LayoutDebugRect& pdr = dr[(size_t)sd.parentIdx];
    const LayoutType pt = sd.editParent->type;

    if (pt == LayoutType::Grid) return GridCellExtent(pdr, sd, axisX);

    const bool isRow = (pt == LayoutType::Row), isCol = (pt == LayoutType::Column);
    if (!isRow && !isCol) return 0.0f;
    const bool mainAxis = (isRow && axisX) || (isCol && !axisX);
    const float inner = axisX ? pdr.innerW : pdr.innerH;
    if (!mainAxis) return inner;

    // Each other item at its smallest: a Fixed one keeps its size, a Fill one keeps the
    // minimum, or what a Fill container's items need (Editor_Size_ItemMin).
    float others = 0.0f;
    for (const auto& ch : sd.editParent->children) {
        if (&ch == sd.editChild) continue;
        others += Editor_Size_ItemMin(p, ch, axisX);
    }
    const int n   = (int)sd.editParent->children.size();
    const int gap = isRow ? sd.editParent->columnGap : sd.editParent->rowGap;
    const float gaps = (n > 0) ? (float)(gap * (n - 1)) : 0.0f;
    return std::max(kEditorMinZonePx, inner - others - gaps);
}

bool Editor_CommitDrag(HWND hwnd)
{
    // Begin was called at LBDOWN-on-handle (in LBUTTONDOWN); every early-bail guard below
    // means "drag started but commit can't land" → abort the pending pre-snapshot so the
    // next gesture's Begin starts clean. Editor_Undo_Abort is idempotent.
    if (g_editorDragKind != EditorDragKind::Resize) { Editor_Undo_Abort(); return false; }
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) { Editor_Undo_Abort(); return false; }
    if (g_editorDragRectIdx < 0) { Editor_Undo_Abort(); return false; }
    DisplayProfile& p = *pp;
    if (g_editorDragRectIdx >= (int)p.debugRects.size()) { Editor_Undo_Abort(); return false; }
    LayoutDebugRect& src = p.debugRects[(size_t)g_editorDragRectIdx];
    LayoutChild* lc = src.editChild;
    if (!lc || !src.editParent) { Editor_Undo_Abort(); return false; }  // root container — no edit target.

    // Only an axis the pointer really moved is written. A click on a handle, or a drag that
    // comes back to where it started, changes nothing and leaves no undo step.
    constexpr float kMovedPx = 0.5f;   // under half a pixel rounds back to the start size
    auto edgeOf = [](const SideDrag& d, float pos, float size) { return d.trailing ? pos + size : pos; };
    const float edgeX = edgeOf(s_planX, g_editorPreviewX, g_editorPreviewW);
    const float edgeY = edgeOf(s_planY, g_editorPreviewY, g_editorPreviewH);
    const bool xMoved = s_planX.ok && s_planXLive && std::fabs(edgeX - s_planX.start) >= kMovedPx;
    const bool yMoved = s_planY.ok && s_planYLive && std::fabs(edgeY - s_planY.start) >= kMovedPx;
    const bool spanW  = s_spanX.on && s_spanX.previewSpan != s_spanX.startSpan;
    const bool spanH  = s_spanY.on && s_spanY.previewSpan != s_spanY.startSpan;
    if (!xMoved && !yMoved && !spanW && !spanH) {
        Editor_Undo_Abort();
        g_editorDragKind    = EditorDragKind::None;
        g_editorDragHandle  = EditorHandle::None;
        g_editorDragRectIdx = -1;
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        return false;
    }

    // Each moved side follows its plan (Editor_Side_Apply): the edge lands where the preview
    // showed it and every other edge stays put. A grid child's Fill right / bottom edge takes
    // whole cells and stays Fill.
    if (spanW) lc->colSpan = s_spanX.previewSpan;
    if (spanH) lc->rowSpan = s_spanY.previewSpan;
    if (xMoved) Editor_Side_Apply(s_planX, edgeX);
    if (yMoved) Editor_Side_Apply(s_planY, edgeY);

    // Remember the editChild so we can re-find the selection after rebuild.
    const LayoutChild* keepSel = lc;

    // Capture zoneId BEFORE the pipeline rebuilds debugRects.
    const std::wstring selZoneIdForUndo = src.zoneId;

    g_editorDragKind   = EditorDragKind::None;
    g_editorDragHandle = EditorHandle::None;
    g_editorDragRectIdx = -1;
    s_planX = SideDrag{};
    s_planY = SideDrag{};
    s_planXLive = s_planYLive = false;

    // The brand and clock keep their edges too (Editor_Side_KeepWidgetHeights), then the
    // (pre, post) pair goes on the undo stack (pre-snapshot taken at the press).
    const EditorWidgetRects widgetsBefore = Editor_Side_WidgetRects();
    ApplyFullLayoutPipeline();
    if (Editor_Side_KeepWidgetHeights(p, widgetsBefore)) ApplyFullLayoutPipeline();
    Editor_Undo_Commit(g_activeProfileIdx, selZoneIdForUndo);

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

    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

void Editor_UpdateDragPreview(POINT clientPt)
{
    if (g_editorDragKind != EditorDragKind::Resize) return;
    // Mouse deltas are in client pixels; the resize works in canvas space, so divide by the
    // viewport's scale and the edge tracks the cursor exactly at any zoom.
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

    const DisplayProfile* pp = Editor_ActiveProfileMut();
    const LayoutDebugRect* sd =
        (pp && g_editorDragRectIdx >= 0 && g_editorDragRectIdx < (int)pp->debugRects.size())
            ? &pp->debugRects[(size_t)g_editorDragRectIdx] : nullptr;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    // The moved edge: the pointer, snapped to a nearby edge of a sibling (not the neighbor
    // across a shared side, which moves with it) or of the container (and, in a grid, the
    // item's cells) within kEditorResizeSnapPx; else, with Shift held, to the 8 px grid.
    // Then held to the plan's limits (the 24 px minimum on both sides, the space there is),
    // so a snap never lands past them.
    bool  engagedX = false, engagedY = false;
    float bestX = -1.0f, bestY = -1.0f;
    auto moveEdge = [&](const SideDrag& d, float delta, bool& engaged, float& best) {
        const float e = d.start + delta;
        float bestD = kEditorResizeSnapPx + 1.0f, target = e;
        auto consider = [&](float cand) {
            const float dd = std::fabs(cand - e);
            if (dd < bestD) { bestD = dd; target = cand; }
        };
        if (sd && pp) {
            for (const auto& kr : pp->debugRects) {
                if (kr.parentIdx != sd->parentIdx || &kr == sd) continue;
                if (d.nb && kr.editChild == d.nb) continue;
                const float lead = d.axisX ? kr.outerX : kr.outerY;
                consider(lead);
                consider(lead + (d.axisX ? kr.outerW : kr.outerH));
            }
            if (sd->parentIdx >= 0 && sd->parentIdx < (int)pp->debugRects.size()) {
                const LayoutDebugRect& pr = pp->debugRects[(size_t)sd->parentIdx];
                consider(d.axisX ? pr.innerX : pr.innerY);
                consider(d.axisX ? pr.innerX + pr.innerW : pr.innerY + pr.innerH);
            }
            if (d.kind == SideDrag::Kind::Cross) { consider(d.c0); consider(d.c1); }
        }
        float out = e;
        if (bestD <= kEditorResizeSnapPx) { out = target; engaged = true; best = target; }
        else if (shift) out = std::round(e / kEditorSnapGridPx) * kEditorSnapGridPx;
        return Editor_Side_Clamp(d, out);
    };
    if (s_planX.ok) {
        const float e = moveEdge(s_planX, dx, engagedX, bestX);
        if (s_planX.trailing) { x = s_planX.a; w = e - s_planX.a; }
        else                  { x = e;         w = s_planX.b - e; }
    }
    if (s_planY.ok) {
        const float e = moveEdge(s_planY, dy, engagedY, bestY);
        if (s_planY.trailing) { y = s_planY.a; h = e - s_planY.a; }
        else                  { y = e;         h = s_planY.b - e; }
    }

    // In a grid, a Fill right / bottom edge taken past half of the next cell takes that cell
    // (and back); the preview snaps to whole cells, up to the most the grid can hold.
    auto spanFor = [](GridSpanAxis& ax, float pointerExtent) {
        if (!ax.on || ax.track <= 0.0f) return false;
        const float step = ax.track + ax.gap;
        int s = (int)std::floor((pointerExtent - ax.Extent(ax.startSpan)) / step + 0.5f)
                + ax.startSpan;
        // Shrinking: a cell is given back once the edge passes the middle of it.
        if (s < ax.startSpan)
            s = (int)std::floor((pointerExtent + ax.gap) / step + 0.5f);
        ax.previewSpan = std::clamp(s, 1, ax.maxSpan);
        return ax.previewSpan != ax.startSpan;
    };
    // Short of that, the edge follows its plan: inside its cells it turns Fixed like any side.
    s_planXLive = s_planX.ok;
    s_planYLive = s_planY.ok;
    if (spanFor(s_spanX, g_editorDragStartOuterW + dx)) {
        x = g_editorDragStartOuterX;
        w = std::round(s_spanX.Extent(s_spanX.previewSpan));
        s_planXLive = false;
    }
    if (spanFor(s_spanY, g_editorDragStartOuterH + dy)) {
        y = g_editorDragStartOuterY;
        h = std::round(s_spanY.Extent(s_spanY.previewSpan));
        s_planYLive = false;
    }

    if (Editor_ResizeSnapTraceEnabled()) {
        wchar_t tb[256];
        swprintf_s(tb,
            L"[glazeline] resize-snap: hd=%d engaged=%d x=%.1f y=%.1f w=%.1f h=%.1f "
            L"bestX=(%.1f) bestY=(%.1f)\n",
            (int)g_editorDragHandle, (engagedX || engagedY) ? 1 : 0, x, y, w, h, bestX, bestY);
        Editor_ResizeSnapTrace(tb);
    }

    g_editorPreviewX = x;
    g_editorPreviewY = y;
    g_editorPreviewW = w;
    g_editorPreviewH = h;
}

// ─── WndProc entry points ──────────────────────────────────────────────────

bool Editor_OnKeyDown(HWND hwnd, WPARAM wParam)
{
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
    // Space-pan ready state. While VK_SPACE is held in editor mode and no inspector field
    // has focus, the cursor shows the grab affordance and an LMB click+drag pans the canvas. Pressing Space inside an inspector field should still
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
    // mode + non-empty selection (a zone, or the brand or clock).
    if (wParam == VK_DELETE &&
        g_editorMode == EditorMode::LayoutEdit &&
        (g_editorSelectIdx >= 0 || g_editorChromeSel != EditorChromeSel::None))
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
    // Esc with the Space popover open closes just the popover.
    if (g_editorMode == EditorMode::LayoutEdit && Editor_SpaceBefore_OnKeyDown(hwnd, wParam)) return true;
    if (wParam == VK_ESCAPE && g_editorMode == EditorMode::LayoutEdit) {
        // Esc: drop selection / cancel any in-flight drag.
        Editor_Inspector_OnCaptureLost();
        g_editorSelectIdx  = -1;
        g_editorSelectT    = 0.0f;
        g_editorChromeSel  = EditorChromeSel::None;
        g_editorDragKind   = EditorDragKind::None;
        g_editorDragHandle = EditorHandle::None;
        // also cancel any drag-candidate / drag-mode.
        Editor_CancelDrag(L"esc");
        WidgetDrag_Cancel();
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
    // In the editor these step the selection whether or not Overlay is on (it starts off).
    if ((g_debugOverlay || g_editorMode == EditorMode::LayoutEdit) &&
        (wParam == VK_OEM_4 || wParam == VK_OEM_6 || wParam == VK_OEM_5)) {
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
    // Test sync: a script's F24 key-up (self-gated on GLAZELINE_INSPECTOR_TRACE).
    if (wParam == VK_F24 && Editor_InspectorTraceEnabled()) {
        Editor_TestSync_Request();
        return true;
    }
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
    // inspector drag-select gate. When a field-drag is in flight, the inspector owns
    // mouse-move and the canvas handlers below don't run. The drag-select holds SetCapture(hwnd) so this path fires even when the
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

    if (Editor_SideDragMove(hwnd, pt)) return true;
    if (WidgetDrag_OnMouseMove(hwnd, pt)) return true;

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
                    s_dragMode.draggedIdx         = s_dragCandidate.rectIdx;
                    if (d.isContainer) {
                        s_dragMode.label = L"Container";
                        if (d.type == LayoutType::Row || d.type == LayoutType::Column) {
                            s_dragMode.label += L" \u00B7 ";
                            s_dragMode.label += Editor_DirectionName(d.type);
                        }
                    } else {
                        s_dragMode.label = Editor_ZonePlainName(d.zoneId);
                    }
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

            // Where it lands (picture 28). Nothing moves until the button is released: each
            // move finds the landing (Editor_FindDropLanding) and the editor draws it
            // (RenderDropLanding). Trace on every change of the landing.
            DisplayProfile* ppm = Editor_ActiveProfileMut();
            if (!ppm) return true;
            const bool           wasFound  = s_dragMode.landFound;
            const bool           wasOk     = s_dragMode.landOk;
            ProfileLayout* const wasParent = s_dragMode.landParent;
            const int            wasIndex  = s_dragMode.landIndex;
            Editor_FindDropLanding(*ppm, nowCanvas, kDropEdgeBandPx / effScale);
            if (Editor_DragTraceEnabled() &&
                (wasFound != s_dragMode.landFound || wasOk != s_dragMode.landOk ||
                 wasParent != s_dragMode.landParent || wasIndex != s_dragMode.landIndex)) {
                const D2D1_RECT_F& mk = s_dragMode.landMarker;
                wchar_t tb[384];
                _snwprintf_s(tb, _TRUNCATE,
                    L"[glazeline] drag: landing found=%d ok=%d dest=%d parent=%p index=%d "
                    L"box=%d marker=(%.1f,%.1f,%.1f,%.1f) reason=\"%ls\"\n",
                    s_dragMode.landFound ? 1 : 0, s_dragMode.landOk ? 1 : 0,
                    s_dragMode.landDestIdx, (void*)s_dragMode.landParent, s_dragMode.landIndex,
                    s_dragMode.landIsBox ? 1 : 0, mk.left, mk.top, mk.right, mk.bottom,
                    s_dragMode.landReason ? s_dragMode.landReason : L"");
                Editor_DragTrace(tb);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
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
        // The pill list holds the top bar's controls and the tool row's view toggles.
        const bool inToolbar = Editor_PointInsideToolbar(winW, winH,
                                                          (float)pt.x, (float)pt.y);
        const bool inRail = Editor_PointInsideToolRail(winW, winH,
                                                        (float)pt.x, (float)pt.y);
        int newPillHover = -1;
        int newProfileHover = 0;
        if (inToolbar || inRail) {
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

        // Tool row hover. Per-button rects come from the rendered
        // layout (g_toolRailHits). Mirrors the toolbar's hover model.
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

        // Left panel hover: zone rows and Add buttons.
        const bool inLeft = Editor_PointInsideLeftPanel(winW, winH,
                                                         (float)pt.x, (float)pt.y);
        if (inLeft) {
            if (Editor_LeftPanel_SetHover((float)pt.x, (float)pt.y))
                InvalidateRect(hwnd, nullptr, FALSE);
        } else if (Editor_LeftPanel_SetHover(-1.0f, -1.0f)) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }

        // Quick bar hover. The bar sits over the canvas, so it counts as chrome below.
        if (Editor_QuickBar_SetHover((float)pt.x, (float)pt.y))
            InvalidateRect(hwnd, nullptr, FALSE);
        const bool inQuickBar = Editor_QuickBar_Inside((float)pt.x, (float)pt.y);

        if (inToolbar || inRail || inLeft || inQuickBar ||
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
    // Inside a brand or clock the widget wins over the strip's and zones' handles (as a
    // click does), so no resize cursor shows there. A Space band that shows wins over every
    // handle: a click there opens its popover. A side keeps its grab inside the item
    // (kEditorHandleHit, at least kEditorSideGrabMin across).
    const bool hoverInWidget = Editor_WidgetAt(cx, cy) != EditorChromeSel::None;
    const bool onBand = inInterior && Editor_SpaceBefore_BandAt(*pp, cx, cy);
    if (inInterior && !hoverInWidget && !onBand &&
        g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)dr.size()) {
        const auto& sdHover = dr[(size_t)g_editorSelectIdx];
        const D2D1_RECT_F r = Editor_ShownRect(*pp, g_editorSelectIdx, Editor_DebugRectBounds(sdHover));
        const EditorViewport _vpHover = Editor_ResolveViewport(
            (float)(rcMoveCli.right - rcMoveCli.left));
        hoverHandle = Editor_HandleAt(r, cx, cy, _vpHover.effectiveScale, pp, g_editorSelectIdx);
    }
    // The strip's handles sit outside it, so no widget covers them.
    const int stripAxisHover   = (inInterior && !onBand) ? Editor_Strip_HandleUnder(cx, cy) : 0;
    const int widgetSideHover  = (inInterior && !onBand && stripAxisHover == 0) ? Editor_Chrome_HandleUnder(cx, cy) : 0;
    const bool widgetSideAcross = widgetSideHover == 1 + (int)ItemSide::Left ||
                                  widgetSideHover == 1 + (int)ItemSide::Right;
    SetCursor(LoadCursor(nullptr,
        (stripAxisHover == 1 || stripAxisHover == 3) ? IDC_SIZEWE :
        (stripAxisHover == 2 || stripAxisHover == 4) ? IDC_SIZENS :
        widgetSideHover != 0 ? (widgetSideAcross ? IDC_SIZEWE : IDC_SIZENS)
                             : Editor_HandleCursor(hoverHandle)));
    // Only the handle under the pointer is drawn; redraw when that changes.
    if (hoverHandle != s_hoverZoneHandle || widgetSideHover != s_hoverWidgetSide ||
        stripAxisHover != s_hoverStripAxis) {
        s_hoverZoneHandle = hoverHandle;
        s_hoverWidgetSide = widgetSideHover;
        s_hoverStripAxis  = stripAxisHover;
        if (Editor_InspectorTraceEnabled()) {   // test trace: which handle is shown
            wchar_t line[96];
            swprintf_s(line, L"[editor] handle-hover zone=%d widget=%d strip=%d\n",
                       (int)hoverHandle, widgetSideHover, stripAxisHover);
            Editor_InspectorTrace(line);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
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
    // A Space band under the pointer: brighter, outlined, clickable (after the hover above:
    // a hovered item shows its bands).
    if (Editor_SpaceBefore_OnMouseMove(*pp, inInterior, cx, cy)) InvalidateRect(hwnd, nullptr, FALSE);

    // Request a WM_MOUSELEAVE so we can clear hover when the cursor
    // exits the window. Re-issue every WM_MOUSEMOVE — Windows arms
    // tracking once per call, no harm in re-arming.
    TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
    TrackMouseEvent(&tme);
    return true;
}

bool Editor_OnMouseLeave(HWND hwnd)
{
    Editor_LeftPanel_ClearHover();
    if (s_hoverZoneHandle != EditorHandle::None || s_hoverWidgetSide != 0 || s_hoverStripAxis != 0) {
        s_hoverZoneHandle = EditorHandle::None;
        s_hoverWidgetSide = 0;
        s_hoverStripAxis  = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (Editor_SpaceBefore_ClearHover()) InvalidateRect(hwnd, nullptr, FALSE);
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

// ─── What a click selects ───────────────────────────────────────────────────
// A click selects what is drawn on top at the point. A second click on the same spot
// selects the next thing underneath, and after the last one comes back to the top. The
// stack at a point, top first: the clock or brand (drawn over the zones they cover), then
// the deepest zone, then each container out to the whole strip.
//
// The step to the next item happens on button-up, and only when the press did not become
// a drag: pressing a selected zone again to drag it still drags that zone.
struct ClickPick {
    EditorChromeSel chrome;    // Brand / Clock, or None for a layout rect
    int             rectIdx;   // index into debugRects when chrome is None
};
static constexpr int   kClickStackMax = 32;
static constexpr float kSameSpotPx    = 4.0f;   // a repeat click lands this close (screen px)
static POINT     s_lastClickPt   = {-100000, -100000};
static bool      s_cyclePending  = false;
static ClickPick s_cycleNext     = {EditorChromeSel::None, -1};

static int BuildClickStack(const std::vector<LayoutDebugRect>& dr, float cx, float cy,
                           ClickPick* out)
{
    int n = 0;
    const EditorChromeSel widget = Editor_WidgetAt(cx, cy);
    if (widget != EditorChromeSel::None) out[n++] = {widget, -1};
    for (int i = FindDeepestRectAt(dr, cx, cy);
         i >= 0 && i < (int)dr.size() && n < kClickStackMax;
         i = dr[(size_t)i].parentIdx)
        out[n++] = {EditorChromeSel::None, i};
    return n;
}

// Position of the current selection in a click stack, or -1.
static int ClickStackIndexOfSelection(const ClickPick* stack, int n)
{
    for (int i = 0; i < n; ++i) {
        if (stack[i].chrome != EditorChromeSel::None) {
            if (g_editorChromeSel == stack[i].chrome && g_editorSelectIdx < 0) return i;
        } else if (g_editorChromeSel == EditorChromeSel::None &&
                   g_editorSelectIdx == stack[i].rectIdx) {
            return i;
        }
    }
    return -1;
}

static void SelectClickPick(HWND hwnd, const ClickPick& pick)
{
    if (pick.chrome != EditorChromeSel::None) {
        Editor_SelectChrome(hwnd, pick.chrome);
        return;
    }
    const DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || pick.rectIdx < 0 || pick.rectIdx >= (int)p->debugRects.size()) return;
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    g_editorChromeSel = EditorChromeSel::None;
    g_editorSelectIdx = pick.rectIdx;
    g_selectedRectIdx = pick.rectIdx;
    InvalidateRect(hwnd, nullptr, FALSE);
}

bool Editor_PressResizeHandle(HWND hwnd, POINT pt, float cxDown, float cyDown, float scale)
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return false;
    const auto& dr = pp->debugRects;

    // The selected brand's or clock's own resize handle wins first. Inside a brand or clock
    // the widget wins over the strip's and a zone's handles, so a click there always
    // selects it, on either end, in every layout.
    if (Editor_Chrome_OnLButtonDownHandle(hwnd, pt, cxDown, cyDown)) return true;
    const bool inWidget = Editor_WidgetAt(cxDown, cyDown) != EditorChromeSel::None;
    if (!inWidget && Editor_Strip_OnLButtonDownHandle(hwnd, pt, cxDown, cyDown)) return true;

    // Handle wins: if the cursor is over a handle of the selected rect, start a resize drag.
    if (!inWidget && g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)dr.size()) {
        const auto& sd = dr[(size_t)g_editorSelectIdx];
        // Handles sit on the part that shows (a zone cut off by overflow: its visible part).
        const D2D1_RECT_F r = Editor_ShownRect(*pp, g_editorSelectIdx, Editor_DebugRectBounds(sd));
        // The viewport's scale keeps the hit zone the same size on screen.
        EditorHandle h = Editor_HandleAt(r, cxDown, cyDown, scale, pp, g_editorSelectIdx);
        if (h != EditorHandle::None && sd.editChild != nullptr) {
            g_editorDragKind         = EditorDragKind::Resize;
            g_editorDragHandle       = h;
            g_editorDragStart        = pt;
            g_editorDragRectIdx      = g_editorSelectIdx;
            // Pre-snapshot for undo; Editor_CommitDrag commits it or aborts it.
            Editor_Undo_Begin(g_activeProfileIdx);
            g_editorDragStartOuterX  = sd.outerX;
            g_editorDragStartOuterY  = sd.outerY;
            g_editorDragStartOuterW  = sd.outerW;
            g_editorDragStartOuterH  = sd.outerH;
            // Each axis the handle moves: whole grid cells for a grid child's Fill right /
            // bottom edge, else the side's plan.
            s_planX = SideDrag{};
            s_planY = SideDrag{};
            s_spanX = GridSpanAxis{};
            s_spanY = GridSpanAxis{};
            for (int axis = 0; axis < 2; ++axis) {
                const bool axisX = axis == 0;
                ItemSide side;
                if (!HandleSideOn(h, axisX, side)) continue;
                const bool trailing = side == ItemSide::Right || side == ItemSide::Bottom;
                if (EdgeTakesCells(*pp, g_editorSelectIdx, axisX, trailing)) {
                    const ProfileLayout&   gl = *sd.editParent;
                    const LayoutDebugRect& gp = dr[(size_t)sd.parentIdx];
                    const int cs0 = std::max(1, sd.editChild->colSpan);
                    const int rs0 = std::max(1, sd.editChild->rowSpan);
                    GridSpanAxis& ax = axisX ? s_spanX : s_spanY;
                    const int tracks = axisX ? gl.columns : gl.rows;
                    ax.on        = true;
                    ax.gap       = (float)(axisX ? gp.columnGap : gp.rowGap);
                    ax.track     = ((axisX ? gp.innerW : gp.innerH) - (float)(tracks - 1) * ax.gap) /
                                   (float)tracks;
                    ax.startSpan = ax.maxSpan = ax.previewSpan = axisX ? cs0 : rs0;
                    while (ax.maxSpan < tracks &&
                           (axisX ? GridSpansFit(gl, sd.editChildIdx, ax.maxSpan + 1, rs0)
                                  : GridSpansFit(gl, sd.editChildIdx, cs0, ax.maxSpan + 1)))
                        ++ax.maxSpan;
                }
                (axisX ? s_planX : s_planY) = PlanSide(*pp, g_editorSelectIdx, side);
            }
            g_editorPreviewX = sd.outerX;
            g_editorPreviewY = sd.outerY;
            g_editorPreviewW = sd.outerW;
            g_editorPreviewH = sd.outerH;
            if (hwnd) {
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return true;
        }
    }
    return false;
}

bool Editor_SideDragMove(HWND hwnd, POINT pt)
{
    if (g_editorDragKind == EditorDragKind::Resize) {
        Editor_UpdateDragPreview(pt);
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (Editor_Chrome_OnMouseMove(hwnd, pt)) {
        if (hwnd) SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
        return true;
    }
    return Editor_Strip_OnMouseMove(hwnd, pt);
}

void Editor_SideDragEnd(HWND hwnd)
{
    if (g_editorDragKind == EditorDragKind::Resize) {
        Editor_CommitDrag(hwnd);
        // Mirror selection to legacy idx after the rebuild.
        g_selectedRectIdx = g_editorSelectIdx;
    }
    Editor_Chrome_OnLButtonUp(hwnd);
    Editor_Strip_OnLButtonUp(hwnd);
}

bool Editor_OnLButtonDown(HWND hwnd, LPARAM lParam)
{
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
        const bool inToolbar = Editor_PointInsideToolbar(winW, winH,
                                                          (float)pt.x, (float)pt.y);
        const bool inToolRow = Editor_PointInsideToolRail(winW, winH,
                                                          (float)pt.x, (float)pt.y);
        if (inToolbar || inToolRow)
        {
            // Pill click → dispatch its command. The list holds the top bar's controls and
            // the tool row's view toggles.
            for (int i = 0; i < g_toolbarPillCount; ++i) {
                const D2D1_RECT_F& r = g_toolbarPills[i].r;
                if (g_toolbarPills[i].cmd > 0 &&
                    pt.x >= r.left && pt.x <= r.right &&
                    pt.y >= r.top  && pt.y <= r.bottom) {
                    const int pillCmd = g_toolbarPills[i].cmd;
                    // menu bar pills (File / Edit / View / Help) intercept here BEFORE the
                    // dispatcher and route through Editor_OpenMenuBarDropdown.
                    if (pillCmd >= kToolbarCmdMenuFirst && pillCmd <= kToolbarCmdMenuLast) {
                        Editor_OpenMenuBarDropdown(hwnd, r, pillCmd);
                        return true;
                    }
                    // Zoom pill: the three zoom choices the View menu and Shift+0/1/2 offer.
                    if (pillCmd == kToolbarCmdZoomMenu) {
                        // Same words as the View menu's zoom items.
                        std::vector<PopupItem> items;
                        const bool hasSel = g_editorSelectIdx >= 0;
                        const struct { const wchar_t* label; int cmd; bool on; } zoomItems[] = {
                            { L"Fit to window (Shift+1)",     42, true   },
                            { L"Actual size (Shift+0)",       43, true   },
                            { L"Zoom to selection (Shift+2)", 44, hasSel },
                        };
                        for (const auto& z : zoomItems) {
                            PopupItem it;
                            it.kind     = PopupItemKind::Action;
                            it.label    = z.label;
                            it.cmd      = z.cmd;
                            it.disabled = !z.on;
                            items.push_back(std::move(it));
                        }
                        const D2D1_RECT_F anchor = {r.left, r.top, r.right,
                                                    r.bottom + EditorSemantic::gapInline};
                        Editor_ShowPopup(hwnd, anchor, PopupAnchor::BelowRect,
                                         std::move(items),
                                         [hwnd](int cmd) {
                                             if (cmd > 0) Editor_DispatchMenuCmd(hwnd, cmd);
                                         });
                        return true;
                    }
                    Editor_DispatchMenuCmd(hwnd, pillCmd);
                    return true;
                }
            }
        }
        if (inToolbar)
        {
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
        if (inToolRow)
        {
            // Tool click → dispatch via the tool row's dispatcher.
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
            return true;  // consume tool-row clicks even outside buttons
        }
        if (Editor_PointInsideLeftPanel(winW, winH, (float)pt.x, (float)pt.y)) {
            Editor_LeftPanel_HandleClick(hwnd, (float)pt.x, (float)pt.y);
            return true;  // consume left-panel clicks even outside its controls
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
    }

    // Quick bar above the selected zone: before every canvas hit, so a click on it never
    // selects or drags the zone under it.
    if (Editor_QuickBar_HandleClick(hwnd, (float)pt.x, (float)pt.y)) return true;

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

    // The open Space popover takes its own clicks first (a click elsewhere closes it), then a
    // Space band that shows opens its popover, before any handle.
    if (Editor_SpaceBefore_OnPopClick(hwnd, pt)) return true;
    if (Editor_SpaceBefore_OnBandClick(hwnd, cxDown, cyDown)) return true;

    // A press on a resize handle (the selected brand's or clock's, the strip's, the selected
    // rect's) starts that resize.
    {
        RECT rcDown; GetClientRect(hwnd, &rcDown);
        const EditorViewport _vpDown = Editor_ResolveViewport((float)(rcDown.right - rcDown.left));
        if (Editor_PressResizeHandle(hwnd, pt, cxDown, cyDown, _vpDown.effectiveScale)) return true;
    }

    // What the click selects: the top of the stack at the point (brand / clock, then the
    // deepest zone, then its containers). A repeat click on the same spot keeps the
    // current selection for this press, so it can still start a drag, and queues the next
    // item down for button-up.
    ClickPick stack[kClickStackMax];
    const int  nStack   = BuildClickStack(dr, cxDown, cyDown, stack);
    const bool sameSpot = std::abs(pt.x - s_lastClickPt.x) <= kSameSpotPx &&
                          std::abs(pt.y - s_lastClickPt.y) <= kSameSpotPx;
    s_lastClickPt  = pt;
    s_cyclePending = false;
    const int cur  = ClickStackIndexOfSelection(stack, nStack);
    ClickPick pick = nStack > 0 ? stack[0] : ClickPick{EditorChromeSel::None, -1};
    if (sameSpot && cur >= 0 && nStack > 1) {
        pick           = stack[cur];
        s_cyclePending = true;
        s_cycleNext    = stack[(cur + 1) % nStack];
    }
    if (pick.chrome != EditorChromeSel::None) {
        if (g_editorChromeSel != pick.chrome || g_editorSelectIdx >= 0)
            Editor_SelectChrome(hwnd, pick.chrome);
        WidgetDrag_Arm(hwnd, pick.chrome, pt);
        return true;
    }
    g_editorChromeSel = EditorChromeSel::None;

    int hit = pick.rectIdx;
    // The strip itself (root, no editChild) has no parent to move within: never a drag.
    const bool draggable = hit >= 0 && hit < (int)dr.size() && dr[(size_t)hit].editChild;
    // register a drag-candidate when LBDOWN lands on a zone body. Mutually exclusive with
    // the handle-resize path above (which returns); a cursor-on-handle LBDOWN never reaches
    // here. Mutually exclusive with empty-canvas LBDOWN (hit < 0). The candidate is purely
    // additive — the existing click-select branch below runs unchanged, preserving
    // LBDOWN-commit semantics.
    if (draggable) {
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
    // inspector drag-select terminator.
    // Mirror of the mouse-move dispatch above; ends the drag and releases capture. Must run
    // BEFORE the canvas-pan / scrollbar / drag-mode end paths so a drag-select release
    // doesn't fall into any of those.
    if (Editor_Inspector_HandleMouseUp(hwnd)) return true;
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    // A repeat click queued the next item down (see "What a click selects"). It applies at
    // the end of this handler, unless the press became a drag.
    const bool cyclePending = s_cyclePending;
    s_cyclePending = false;
    const bool pressDragged = s_dragMode.active || WidgetDrag_Moved() ||
                              g_editorDragKind == EditorDragKind::Resize ||
                              Editor_ChromeDragActive() || Editor_StripDragAxis() != 0;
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
        // Release: move the item to where the marker showed, as one Undo step (the
        // snapshot was taken at threshold-cross). No landing, or one that can't take it,
        // cancels; so does a drop back in its own place.
        POINT _ptUp = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        ProfileLayout* src  = s_dragMode.originalParent;
        ProfileLayout* dest = s_dragMode.landParent;
        const int      from = s_dragMode.originalSlotIdx;
        int            to   = s_dragMode.landIndex;
        if (dest == src && to > from) --to;   // the item leaves its old place first
        const bool canMove = s_dragMode.landOk && src && dest && from >= 0 &&
                             from < (int)src->children.size() && to >= 0;
        if (!canMove || (dest == src && to == from)) {
            Editor_CancelDrag(!canMove ? (s_dragMode.landFound ? L"drop-rejected" : L"no-landing")
                                       : L"same-place",
                              s_dragMode.cursorCanvas.x, s_dragMode.cursorCanvas.y,
                              s_dragMode.zoneId.c_str());
            if (GetCapture() == hwnd) ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        LayoutChild moved = std::move(src->children[(size_t)from]);
        src->children.erase(src->children.begin() + from);
        if (dest->type != LayoutType::Grid) {
            // A grid place means nothing outside a grid; Width and Height stay as they were.
            moved.hasCol = moved.hasRow = false;
            moved.col = moved.row = 0;
            moved.colSpan = moved.rowSpan = 1;
        }
        to = std::min(to, (int)dest->children.size());
        dest->children.insert(dest->children.begin() + to, std::move(moved));
        const std::wstring   movedZone      = s_dragMode.zoneId;
        ProfileLayout* const movedContainer = s_dragMode.draggedContainerPtr;
        if (Editor_DragTraceEnabled()) {
            wchar_t tb[320];
            if (src != dest)
                _snwprintf_s(tb, _TRUNCATE,
                    L"[glazeline] drag: commit-reshape cursor=(%d,%d) "
                    L"zone='%ls' container=%p->%p originalSlot=%d newSlot=%d\n",
                    (int)_ptUp.x, (int)_ptUp.y, movedZone.c_str(), (void*)src, (void*)dest,
                    from, to);
            else
                _snwprintf_s(tb, _TRUNCATE,
                    dest->type == LayoutType::Grid
                        ? L"[glazeline] drag: commit-grid-reorder cursor=(%d,%d) "
                          L"zone='%ls' originalIdx=%d newIdx=%d\n"
                        : L"[glazeline] drag: commit-reorder cursor=(%d,%d) "
                          L"zone='%ls' originalSlot=%d newSlot=%d\n",
                    (int)_ptUp.x, (int)_ptUp.y, movedZone.c_str(), from, to);
            Editor_DragTrace(tb);
        }
        s_dragCandidate           = EditorDragCandidate{};
        s_dragMode                = EditorDragMode{};
        s_dragPreDirtyProfileIdx  = -1;
        s_dragPreDirty            = false;
        ApplyFullLayoutPipeline();
        // The moved item stays selected.
        if (DisplayProfile* pu = Editor_ActiveProfileMut()) {
            for (int i = 0; i < (int)pu->debugRects.size(); ++i) {
                const LayoutDebugRect& d = pu->debugRects[(size_t)i];
                const bool match = !movedZone.empty()
                    ? (!d.isContainer && d.zoneId == movedZone)
                    : (d.editChild && d.editChild->nested.get() == movedContainer);
                if (!match) continue;
                g_editorSelectIdx = i;
                g_selectedRectIdx = i;
                g_editorSelectT   = 1.0f;
                break;
            }
        }
        Editor_Undo_Commit(g_activeProfileIdx, movedZone);
    } else if (s_dragCandidate.active) {
        Editor_CancelDrag(L"below-threshold-up");
    }
    // A widget move and a resize never run at once, so their ends don't depend on order.
    Editor_SideDragEnd(hwnd);
    WidgetDrag_OnLButtonUp(hwnd);
    if (GetCapture() == hwnd) ReleaseCapture();
    if (cyclePending && !pressDragged) SelectClickPick(hwnd, s_cycleNext);
    return true;
}

// middle-button canvas pan. MMB is the standard grab-and-drag pan gesture in CAD /
// Photoshop / Figma. Gated on cursor-over-interior so MMB clicks on the toolbar / inspector
// / rail fall through to whatever those surfaces want (currently nothing — MMB is unused
// outside the canvas). No interior overflow check: pan works even when the canvas fits,
// since the user can shift it freely in the (now non-clamping) fits case.
bool Editor_OnMButtonDown(HWND hwnd, LPARAM lParam)
{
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
    if (Editor_Modal_IsActive()) return true;  // swallow
    if (Editor_Popup_IsActive()) {
        return Editor_Popup_OnMouseWheel(hwnd, wParam, lParam);
    }
    // Polish #8: font-picker wheel gate. Wheel scrolls the list.
    if (Editor_FontPicker_IsActive()) {
        return Editor_FontPicker_OnMouseWheel(hwnd, wParam, lParam);
    }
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

std::wstring Editor_MakeNewZoneName(const DisplayProfile& p)
{
    // Caps at kMaxZoneNumber: a profile with that many zones is far beyond any practical
    // layout; the cap is a defensive bound, not a designed limit.
    constexpr int kMaxZoneNumber = 9999;
    auto used = [&](const std::wstring& s) {
        for (const auto& z : p.zones)
            if (z.id == s || z.role == s) return true;
        return false;
    };
    for (int i = 1; i <= kMaxZoneNumber; ++i) {
        wchar_t name[32];
        swprintf_s(name, L"zone %d", i);
        if (!used(name)) return name;
    }
    // Pathological fallback: unique by the pointer-encoded suffix.
    wchar_t fallback[64];
    swprintf_s(fallback, L"zone %p", (const void*)&p);
    return fallback;
}

// Extends the single-id generator to mint N collision-free ids in one pass. Each candidate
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

// Add Zone and Add Container put the new item where Editor_Structure_AddPlacement says:
// inside the selected container, right after the selected zone, container or widget, else
// at the end of the strip. Nothing is ever wrapped in a new container.
void Editor_AddZoneIntoSelected(HWND hwnd)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"add-zone")) return;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;

    // A typed but uncommitted inspector edit is committed or canceled first, and any drag
    // dropped: both can rebuild the rects the selection points into.
    if (Editor_Inspector_HasFocus()) {
        Editor_Inspector_FlushOnFocusChange(hwnd);
    }
    Editor_CancelDrag(L"add-zone");

    const AddPlacement at = Editor_Structure_AddPlacement(p);
    if (!at.parent) return;
    // Id and name the same, as the parser fills one from the other.
    const std::wstring newId = Editor_MakeNewZoneName(p);

    Editor_Undo_Begin(g_activeProfileIdx);

    ZoneConfig zc;
    zc.id          = newId;
    zc.role        = newId;
    zc.mode        = ZoneMode::Static;
    zc.hAlign      = TextAlign::Left;
    p.zones.push_back(std::move(zc));

    // Width and height Fill (weight 1): flex 1 in a container, the whole cell in a grid.
    LayoutChild lc;
    lc.zoneId = newId;
    Editor_Structure_Insert(at, std::move(lc));

    ApplyFullLayoutPipeline();

    // The new zone is the selection (found by id: the rects were rebuilt).
    g_editorSelectIdx = -1;
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        if (p.debugRects[(size_t)i].zoneId == newId) {
            g_editorSelectIdx = i; break;
        }
    }
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;
    g_editorChromeSel = EditorChromeSel::None;

    Editor_Undo_Commit(g_activeProfileIdx, newId);

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[256];
        _snwprintf_s(tb, _TRUNCATE,
            L"[glazeline] add-zone id='%ls' parent=%p selectIdx=%d index=%d\n",
            newId.c_str(), (void*)at.parent, g_editorSelectIdx, at.index);
        Editor_HoverTrace(tb);
    }

    // Ready to be named: the Name field focused, the name selected. Focus alone is no edit,
    // so Undo still takes the Add back in one step.
    if (g_editorSelectIdx >= 0) Editor_Inspector_EditZoneName(hwnd, newId);

    InvalidateRect(hwnd, nullptr, FALSE);
}

void Editor_AddContainerIntoSelected(HWND hwnd)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"add-container")) return;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;

    if (Editor_Inspector_HasFocus()) {
        Editor_Inspector_FlushOnFocusChange(hwnd);
    }
    Editor_CancelDrag(L"add-container");

    const AddPlacement at = Editor_Structure_AddPlacement(p);
    if (!at.parent) return;

    Editor_Undo_Begin(g_activeProfileIdx);

    // An empty container (a valid state: it shows "Empty container" with its own Add
    // buttons), Fill both ways, running the opposite way to its parent, gap
    // kNewContainerGapPx. hadBlock marks it as authored.
    constexpr int kNewContainerGapPx = 4;
    LayoutChild lc;
    lc.nested = std::make_unique<ProfileLayout>();
    lc.nested->type       = Editor_Structure_NewContainerType(*at.parent);
    lc.nested->rowGap     = kNewContainerGapPx;
    lc.nested->columnGap  = kNewContainerGapPx;
    lc.nested->hadBlock   = true;
    lc.nested->validateOk = true;
    // The child's address in its parent is what the rebuilt rects point back to.
    const LayoutChild* newChildPtr = Editor_Structure_Insert(at, std::move(lc));

    ApplyFullLayoutPipeline();

    g_editorSelectIdx = -1;
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        if (p.debugRects[(size_t)i].editChild == newChildPtr) {
            g_editorSelectIdx = i; break;
        }
    }
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;
    g_editorChromeSel = EditorChromeSel::None;

    // A container has no zone id: Undo finds no match and clears the selection.
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[256];
        swprintf_s(tb,
            L"[glazeline] add-container parent=%p newChild=%p selectIdx=%d index=%d\n",
            (void*)at.parent, (const void*)newChildPtr, g_editorSelectIdx, at.index);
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

    // Remove orphaned ZoneConfigs from p.zones[], then everything filed under them: their
    // effects.regions entries and animation overrides (unless a remaining zone shares the
    // key). Their slides in the content file stay: other layouts may use the same role.
    if (!orphanedZoneIds.empty()) {
        auto& zones = p.zones;
        std::vector<ZoneConfig> removed;
        auto isOrphan = [&](const ZoneConfig& z) {
            for (const auto& id : orphanedZoneIds) {
                if (z.id == id) return true;
            }
            return false;
        };
        for (const ZoneConfig& z : zones)
            if (isOrphan(z)) removed.push_back(z);
        zones.erase(std::remove_if(zones.begin(), zones.end(), isOrphan), zones.end());
        Editor_Structure_ForgetZones(p, removed);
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
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"delete")) return;
    // Finish typing and drop any drag first: both can rebuild the rects that
    // the selection below points into.
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Editor_CancelDrag(L"delete-selected");

    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;

    // A selected brand or clock is deleted like a zone: one undo step, settings kept.
    WidgetKind widget;
    if (g_editorSelectIdx < 0 && Editor_Widget_FromSel(g_editorChromeSel, &widget)) {
        Editor_Widget_Delete(hwnd, widget);
        return;
    }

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

    // No prompt, even for a container with items (decision 7): the delete takes the whole
    // subtree with it and one Undo brings it all back.
    const bool         isLeaf        = !sd.isContainer;
    const std::wstring deletedZoneId = isLeaf ? sd.zoneId : std::wstring{};
    ProfileLayout* const parentPL    = parent;
    const bool isPopulatedContainer =
        sd.isContainer && lc->nested && !lc->nested->children.empty();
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
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"paste")) return;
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

    // Where it goes: Add's placement (inside the selected container, right after the
    // selected item, else at the end of the strip).
    const AddPlacement at = Editor_Structure_AddPlacement(p);
    ProfileLayout* target = at.parent;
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

    // Insert the cloned ZoneConfigs into p.zones[] BEFORE the LayoutChild
    // (so the post-ApplyFullLayoutPipeline validator sees the closed
    // mapping when it runs — the leaf's zoneId is already resolvable).
    // Order between p.zones[] and target->children doesn't actually
    // affect correctness (the validator runs after both mutations), but
    // keeping zones-first matches the dump's "zones" section appearing
    // before the layout tree.
    for (auto& zc : cloneZones) p.zones.push_back(std::move(zc));

    const LayoutChild* newChildPtr = Editor_Structure_Insert(at, std::move(cloneNode));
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

// ─── Move left / Move right / Duplicate (tool row, phase 2b) ──────────────

// The selected rect's parent container and its slot there, or false for the root, no
// selection, or a stale index.
static bool SelectedSlot(DisplayProfile& p, ProfileLayout*& parent, int& slot)
{
    if (g_editorSelectIdx < 0 || g_editorSelectIdx >= (int)p.debugRects.size()) return false;
    const LayoutDebugRect& sd = p.debugRects[(size_t)g_editorSelectIdx];
    if (!sd.editChild || !sd.editParent) return false;
    parent = sd.editParent;
    slot   = sd.editChildIdx;
    return slot >= 0 && slot < (int)parent->children.size();
}

// Reselect the child now at (parent, slot) after a rebuild.
static void SelectSlotAfterRebuild(DisplayProfile& p, const ProfileLayout* parent, int slot)
{
    g_editorSelectIdx = -1;
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        const LayoutDebugRect& d = p.debugRects[(size_t)i];
        if (d.editParent == parent && d.editChildIdx == slot) { g_editorSelectIdx = i; break; }
    }
    g_selectedRectIdx = g_editorSelectIdx;
    g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;
}

bool Editor_CanMoveSelected(int dir)
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    ProfileLayout* parent = nullptr; int slot = -1;
    if (!pp || !SelectedSlot(*pp, parent, slot)) return false;
    const int to = slot + (dir < 0 ? -1 : 1);
    return to >= 0 && to < (int)parent->children.size();
}

bool Editor_SelectedMovesVertically()
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    ProfileLayout* parent = nullptr; int slot = -1;
    return pp && SelectedSlot(*pp, parent, slot) && parent->type == LayoutType::Column;
}

bool Editor_CanDuplicateSelected()
{
    DisplayProfile* pp = Editor_ActiveProfileMut();
    ProfileLayout* parent = nullptr; int slot = -1;
    return pp && SelectedSlot(*pp, parent, slot);
}

bool Editor_CanDeleteSelected()
{
    if (g_editorSelectIdx < 0 && g_editorChromeSel != EditorChromeSel::None) return true;
    return Editor_CanDuplicateSelected();
}

// The part of a layout rect that shows. A leaf zone: the visible rect the renderer drew it
// at this frame, when r is where it was drawn. Otherwise r cut at the inner edge of every
// container above it (the root's inner edge is the band between the brand and clock),
// which is where the renderer cuts a zone that overflows.
D2D1_RECT_F Editor_ShownRect(const DisplayProfile& p, int idx, D2D1_RECT_F r)
{
    if (idx < 0 || idx >= (int)p.debugRects.size()) return r;
    const LayoutDebugRect& d = p.debugRects[(size_t)idx];
    constexpr float kSameRectPx = 0.5f;   // "drawn where r is": within half a pixel
    if (!d.isContainer && !d.zoneId.empty()) {
        for (size_t zi = 0; zi < g_zones.size() && zi < g_zoneDrawnRects.size() &&
                            zi < g_zoneVisibleRects.size(); ++zi) {
            if (g_zones[zi].id != d.zoneId) continue;
            const D2D1_RECT_F& dw = g_zoneDrawnRects[zi];
            if (std::fabs(dw.left - r.left) <= kSameRectPx && std::fabs(dw.top - r.top) <= kSameRectPx &&
                std::fabs(dw.right - r.right) <= kSameRectPx &&
                std::fabs(dw.bottom - r.bottom) <= kSameRectPx)
                return g_zoneVisibleRects[zi];
            break;
        }
    }
    int steps = 0;
    const int n = (int)p.debugRects.size();
    for (int j = d.parentIdx; j >= 0 && j < n && steps < n; j = p.debugRects[(size_t)j].parentIdx, ++steps) {
        const LayoutDebugRect& c = p.debugRects[(size_t)j];
        r.left   = std::max(r.left,   c.innerX);
        r.top    = std::max(r.top,    c.innerY);
        r.right  = std::min(r.right,  c.innerX + c.innerW);
        r.bottom = std::min(r.bottom, c.innerY + c.innerH);
    }
    if (r.right < r.left) r.right = r.left;
    if (r.bottom < r.top) r.bottom = r.top;
    return r;
}

// Move the selection one place earlier (dir < 0) or later among its siblings: the same
// reorder a drag makes, as one undo step. Selection follows the moved child.
void Editor_MoveSelected(HWND hwnd, int dir)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"move")) return;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    // Flush and cancel first: either can re-run the layout and change the selection.
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Editor_CancelDrag(L"move");
    ProfileLayout* parent = nullptr; int slot = -1;
    if (!SelectedSlot(p, parent, slot)) return;
    const int to = slot + (dir < 0 ? -1 : 1);
    if (to < 0 || to >= (int)parent->children.size()) return;

    const std::wstring zoneId = p.debugRects[(size_t)g_editorSelectIdx].zoneId;

    Editor_Undo_Begin(g_activeProfileIdx);
    std::swap(parent->children[(size_t)slot], parent->children[(size_t)to]);
    ApplyFullLayoutPipeline();
    SelectSlotAfterRebuild(p, parent, to);
    Editor_Undo_Commit(g_activeProfileIdx, zoneId);

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[160];
        _snwprintf_s(tb, _TRUNCATE, L"[glazeline] move-selected id='%ls' from=%d to=%d\n",
                     zoneId.c_str(), slot, to);
        Editor_HoverTrace(tb);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Duplicate the selection (a zone, or a group with everything in it) right after itself
// in the same parent, with fresh ids; the copy keeps its roles, so it shows the same
// content. Leaves the clipboard alone. One undo step; the copy becomes the selection.
void Editor_DuplicateSelected(HWND hwnd)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"duplicate")) return;
    DisplayProfile* pp = Editor_ActiveProfileMut();
    if (!pp) return;
    DisplayProfile& p = *pp;
    // Flush and cancel first: either can re-run the layout and change the selection.
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Editor_CancelDrag(L"duplicate");
    ProfileLayout* parent = nullptr; int slot = -1;
    if (!SelectedSlot(p, parent, slot)) return;

    const LayoutDebugRect& sd = p.debugRects[(size_t)g_editorSelectIdx];
    LayoutChild clone = Persist_CloneLayoutChild(*sd.editChild);
    std::vector<std::wstring> oldIds;
    if (sd.isContainer) {
        if (sd.editChild->nested) Editor_CollectSubtreeZoneIds(sd.editChild->nested.get(), oldIds);
    } else if (!sd.editChild->zoneId.empty()) {
        oldIds.push_back(sd.editChild->zoneId);
    }
    std::vector<ZoneConfig> zones;
    for (const auto& id : oldIds) {
        for (const auto& z : p.zones) if (z.id == id) { zones.push_back(z); break; }
    }
    const std::vector<std::wstring> newIds =
        Editor_MakeUniqueZoneIds(p, (int)oldIds.size(), std::vector<std::wstring>{});
    Editor_RewriteLeafZoneIdsInSubtree(clone, oldIds, newIds);
    for (auto& zc : zones) {
        for (size_t i = 0; i < oldIds.size(); ++i) if (zc.id == oldIds[i]) { zc.id = newIds[i]; break; }
    }

    Editor_Undo_Begin(g_activeProfileIdx);
    // A full grid grows by a row (a single-row grid by a column), as Paste does.
    if (parent->type == LayoutType::Grid) {
        int used = 0;
        for (const auto& ch : parent->children)
            used += std::max(1, ch.colSpan) * std::max(1, ch.rowSpan);
        const int need = std::max(1, clone.colSpan) * std::max(1, clone.rowSpan);
        if (used + need > std::max(1, parent->rows) * std::max(1, parent->columns)) {
            if (parent->rows == 1 && parent->columns >= 1) parent->columns += 1;
            else                                           parent->rows    += 1;
        }
    }
    for (auto& zc : zones) p.zones.push_back(std::move(zc));
    parent->children.insert(parent->children.begin() + (slot + 1), std::move(clone));
    const std::wstring newLeafId = newIds.empty() ? std::wstring{} : newIds[0];
    ApplyFullLayoutPipeline();
    SelectSlotAfterRebuild(p, parent, slot + 1);
    Editor_Undo_Commit(g_activeProfileIdx, newLeafId);

    if (Editor_HoverTraceEnabled()) {
        wchar_t tb[192];
        _snwprintf_s(tb, _TRUNCATE, L"[glazeline] duplicate-selected from=%d newId='%ls' count=%d\n",
                     slot, newLeafId.c_str(), (int)newIds.size());
        Editor_HoverTrace(tb);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// ─── Strip handles ──────────────────────────────────────────────────────────
// With the whole strip (the root) selected, its left and right edges write container_width
// and its top and bottom edges container_height: the same keys and the same commit path as
// the root's W / H fields in the inspector. The handles and their grab areas sit just
// outside the strip, so nothing on it (the clock) covers them. A left or top drag keeps
// the opposite edge where it is on screen: the view scrolls by the change. The strip never
// gets smaller than its items at their smallest (Editor_Size_StripMin, the typed size's
// rule). A click with no movement changes nothing; one undo step per drag.

bool Editor_ApplyWindowSize(HWND hwnd);   // main.cpp

static constexpr float kEditorMaxStripPx = 16384.0f;   // the largest Direct2D target side
static int   s_stripDragAxis  = 0;    // 0 none, 1 right, 2 bottom, 3 left, 4 top
static POINT s_stripDragStart = {0, 0};
static float s_stripDragStartV = 0.0f;
static float s_stripPreviewV   = 0.0f;
static float s_stripMinV       = 0.0f;

static bool StripAxisIsWidth(int axis) { return axis == 1 || axis == 3; }

bool Editor_RootSelected()
{
    const DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || g_editorSelectIdx < 0 || g_editorSelectIdx >= (int)p->debugRects.size()) return false;
    const LayoutDebugRect& d = p->debugRects[(size_t)g_editorSelectIdx];
    return d.isContainer && !d.editChild && d.parentIdx < 0;
}

static float CanvasScaleNow()
{
    if (!g_rt) return 1.0f;
    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    return (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
}

int Editor_Strip_HandleUnder(float cx, float cy)
{
    if (!Editor_RootSelected()) return 0;
    const float tol = kEditorHandleHit / CanvasScaleNow();
    const float w = ArtboardWidth(), h = ArtboardHeight();
    // The band just outside each edge, along its whole length.
    const bool alongY = cy >= 0.0f && cy <= h;
    const bool alongX = cx >= 0.0f && cx <= w;
    if (alongY && cx >= w && cx <= w + tol) return 1;
    if (alongX && cy >= h && cy <= h + tol) return 2;
    if (alongY && cx <= 0.0f && cx >= -tol) return 3;
    if (alongX && cy <= 0.0f && cy >= -tol) return 4;
    return 0;
}

int   Editor_StripDragAxis()      { return s_stripDragAxis; }
float Editor_StripPreviewValue()  { return s_stripPreviewV; }

D2D1_RECT_F Editor_StripPreviewRect()
{
    const float w = ArtboardWidth(), h = ArtboardHeight(), v = s_stripPreviewV;
    switch (s_stripDragAxis) {
        case 1:  return {0.0f, 0.0f, v, h};
        case 2:  return {0.0f, 0.0f, w, v};
        case 3:  return {w - v, 0.0f, w, h};
        case 4:  return {0.0f, h - v, w, h};
        default: return {0.0f, 0.0f, w, h};
    }
}

bool Editor_Strip_OnLButtonDownHandle(HWND hwnd, POINT pt, float cx, float cy)
{
    const int axis = Editor_Strip_HandleUnder(cx, cy);
    if (axis == 0) return false;
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"strip-resize")) return true;
    const DisplayProfile* p = Editor_ActiveProfileMut();
    s_stripDragAxis   = axis;
    s_stripDragStart  = pt;
    s_stripDragStartV = StripAxisIsWidth(axis) ? ArtboardWidth() : ArtboardHeight();
    s_stripPreviewV   = s_stripDragStartV;
    s_stripMinV       = p ? Editor_Size_StripMin(*p, StripAxisIsWidth(axis), StripWidget::None)
                          : kEditorMinZonePx;
    Editor_Undo_Begin(g_activeProfileIdx);
    if (hwnd) SetCapture(hwnd);
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_Strip_OnMouseMove(HWND hwnd, POINT pt)
{
    if (s_stripDragAxis == 0) return false;
    const float s = CanvasScaleNow();
    const bool  width = StripAxisIsWidth(s_stripDragAxis);
    const float d = width ? (float)(pt.x - s_stripDragStart.x) / s
                          : (float)(pt.y - s_stripDragStart.y) / s;
    // Right and bottom grow with the pointer; left and top grow against it.
    const float v = (s_stripDragAxis <= 2) ? s_stripDragStartV + d : s_stripDragStartV - d;
    // Never below what is on the strip; a strip already smaller than that can't shrink.
    const float lo = std::min(s_stripDragStartV, std::ceil(s_stripMinV));
    s_stripPreviewV = std::round(std::clamp(v, lo, kEditorMaxStripPx));
    if (hwnd) SetCursor(LoadCursor(nullptr, width ? IDC_SIZEWE : IDC_SIZENS));
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_Strip_OnLButtonUp(HWND hwnd)
{
    if (s_stripDragAxis == 0) return false;
    const int axis = s_stripDragAxis;
    s_stripDragAxis = 0;
    if (hwnd && GetCapture() == hwnd) ReleaseCapture();
    DisplayProfile* p = Editor_ActiveProfileMut();
    constexpr float kMovedPx = 0.5f;   // same "really moved" test as zone resizes
    if (!p || std::fabs(s_stripPreviewV - s_stripDragStartV) < kMovedPx) {
        Editor_Undo_Abort();
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (StripAxisIsWidth(axis)) p->containerWidth  = s_stripPreviewV;
    else                        p->containerHeight = s_stripPreviewV;
    // The left / top edge moved: scroll by the change so the right / bottom edge stays put.
    const float grew = s_stripPreviewV - s_stripDragStartV;
    if (axis == 3) g_editorScrollX += grew;
    if (axis == 4) g_editorScrollY += grew;
    g_windowHeight = ResolveWindowHeight();
    Editor_ApplyWindowSize(hwnd);
    ApplyFullLayoutPipeline();
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});
    // Keep the strip selected (the root is always rect 0).
    if (!p->debugRects.empty()) { g_editorSelectIdx = 0; g_selectedRectIdx = 0; }
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

// ─── Brand and clock on the canvas ──────────────────────────────────────────
// Every side drags as any item's (Editor_Side_Plan): the inner edge moves the space between
// the widget and its neighbor, the outer, top and bottom edges its size or a margin. The
// width is written Fixed. Sides are 1 + ItemSide here (0 = none).

EditorChromeSel g_editorChromeSel = EditorChromeSel::None;
static EditorChromeSel s_chromeDrag       = EditorChromeSel::None;  // being resized
static int             s_chromeDragSide   = 0;
static POINT           s_chromeDragStart  = {0, 0};
static SideDrag        s_chromePlan;
static D2D1_RECT_F     s_chromeStartRect  = {0, 0, 0, 0};
static D2D1_RECT_F     s_chromePreview    = {0, 0, 0, 0};
static float           s_chromeEdge       = 0.0f;

D2D1_RECT_F Editor_ChromeRect(EditorChromeSel which)
{
    D2D1_RECT_F r = {0, 0, 0, 0};
    if (which == EditorChromeSel::Brand) r = EffectiveBrandRect();
    if (which == EditorChromeSel::Clock) r = EffectiveClockRect();
    if (r.right - r.left <= 0.0f || r.bottom - r.top <= 0.0f) return {0, 0, 0, 0};
    return r;
}

static StripWidget WidgetOf(EditorChromeSel which)
{
    return which == EditorChromeSel::Brand ? StripWidget::Brand : StripWidget::Clock;
}

bool Editor_ChromeResizable(EditorChromeSel which)
{
    const DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || which == EditorChromeSel::None) return false;
    const D2D1_RECT_F r = Editor_ChromeRect(which);
    if (r.right <= r.left) return false;
    return FindStripWidget(*p, WidgetOf(which)) != nullptr;
}

bool        Editor_ChromeDragActive()  { return s_chromeDrag != EditorChromeSel::None; }
D2D1_RECT_F Editor_ChromePreviewRect() { return s_chromePreview; }
int         Editor_ChromeDragSide()    { return s_chromeDrag != EditorChromeSel::None ? s_chromeDragSide : 0; }

static SideDrag PlanWidgetSide(EditorChromeSel which, int side)
{
    SideDrag d;
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p || side < 1 || side > 4 || which == EditorChromeSel::None) return d;
    if (LayoutChild* item = FindStripWidget(*p, WidgetOf(which)))
        Editor_Side_Plan(*p, item, (ItemSide)(side - 1), d);
    return d;
}

bool Editor_Chrome_SideCanMove(EditorChromeSel which, int side)
{
    return Editor_ChromeResizable(which) && PlanWidgetSide(which, side).ok;
}

void Editor_SelectChrome(HWND hwnd, EditorChromeSel which)
{
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    g_editorSelectIdx = -1;
    g_selectedRectIdx = -1;
    g_editorChromeSel = which;
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
}

bool Editor_ChromeAtRightEnd(EditorChromeSel which)
{
    const D2D1_RECT_F r = Editor_ChromeRect(which);
    if (r.right <= r.left) return which == EditorChromeSel::Clock;
    return 0.5f * (r.left + r.right) > 0.5f * ArtboardWidth();
}

EditorChromeSel Editor_WidgetAt(float cx, float cy)
{
    for (EditorChromeSel which : {EditorChromeSel::Clock, EditorChromeSel::Brand}) {
        const D2D1_RECT_F r = Editor_ChromeRect(which);
        if (r.right > r.left && cx >= r.left && cx < r.right && cy >= r.top && cy < r.bottom)
            return which;
    }
    return EditorChromeSel::None;
}

int Editor_Chrome_HandleUnder(float cx, float cy)
{
    if (!Editor_ChromeResizable(g_editorChromeSel)) return 0;
    const float tol = kEditorHandleHit / CanvasScaleNow();
    const D2D1_RECT_F r = Editor_ChromeRect(g_editorChromeSel);
    const bool alongY = cy >= r.top && cy <= r.bottom;
    const bool alongX = cx >= r.left && cx <= r.right;
    // Nearest edge first, so a narrow widget's sides don't shadow each other.
    struct Cand { int side; float dist; bool along; };
    Cand c[4] = {
        {1 + (int)ItemSide::Left,   std::fabs(cx - r.left),   alongY},
        {1 + (int)ItemSide::Top,    std::fabs(cy - r.top),    alongX},
        {1 + (int)ItemSide::Right,  std::fabs(cx - r.right),  alongY},
        {1 + (int)ItemSide::Bottom, std::fabs(cy - r.bottom), alongX},
    };
    std::sort(std::begin(c), std::end(c), [](const Cand& a, const Cand& b) { return a.dist < b.dist; });
    for (const Cand& k : c) {
        if (!k.along || k.dist > tol) continue;
        if (Editor_Chrome_SideCanMove(g_editorChromeSel, k.side)) return k.side;
    }
    return 0;
}

bool Editor_Chrome_OnLButtonDownHandle(HWND hwnd, POINT pt, float cx, float cy)
{
    const int side = Editor_Chrome_HandleUnder(cx, cy);
    if (side == 0) return false;
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"widget-resize")) return true;
    s_chromePlan = PlanWidgetSide(g_editorChromeSel, side);
    if (!s_chromePlan.ok) return false;
    s_chromeDrag      = g_editorChromeSel;
    s_chromeDragSide  = side;
    s_chromeDragStart = pt;
    s_chromeStartRect = Editor_ChromeRect(g_editorChromeSel);
    s_chromePreview   = s_chromeStartRect;
    s_chromeEdge      = s_chromePlan.start;
    Editor_Undo_Begin(g_activeProfileIdx);
    if (hwnd) SetCapture(hwnd);
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_Chrome_OnLButtonDownBody(HWND hwnd, float cx, float cy)
{
    // They never overlap, and both sit above the zones on the strip, so they win the click.
    const EditorChromeSel which = Editor_WidgetAt(cx, cy);
    if (which == EditorChromeSel::None) return false;
    Editor_SelectChrome(hwnd, which);
    return true;
}

bool Editor_Chrome_OnMouseMove(HWND hwnd, POINT pt)
{
    if (s_chromeDrag == EditorChromeSel::None) return false;
    const float s = CanvasScaleNow();
    const float d = s_chromePlan.axisX ? (float)(pt.x - s_chromeDragStart.x) / s
                                       : (float)(pt.y - s_chromeDragStart.y) / s;
    s_chromeEdge = Editor_Side_Clamp(s_chromePlan, s_chromePlan.start + d);
    D2D1_RECT_F r = s_chromeStartRect;
    switch ((ItemSide)(s_chromeDragSide - 1)) {
        case ItemSide::Left:   r.left   = s_chromeEdge; break;
        case ItemSide::Right:  r.right  = s_chromeEdge; break;
        case ItemSide::Top:    r.top    = s_chromeEdge; break;
        case ItemSide::Bottom: r.bottom = s_chromeEdge; break;
    }
    s_chromePreview = r;
    if (hwnd) SetCursor(LoadCursor(nullptr, s_chromePlan.axisX ? IDC_SIZEWE : IDC_SIZENS));
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

void Editor_RefreshAfterEdit(HWND hwnd)
{
    const float stripH = g_windowHeight;
    RefreshActiveProfileResourcesKeepWindow();
    if (g_windowHeight != stripH) Editor_ApplyWindowSize(hwnd);   // the strip's own height changed
}

bool Editor_Chrome_OnLButtonUp(HWND hwnd)
{
    if (s_chromeDrag == EditorChromeSel::None) return false;
    const EditorChromeSel which = s_chromeDrag;
    s_chromeDrag = EditorChromeSel::None;
    if (hwnd && GetCapture() == hwnd) ReleaseCapture();
    DisplayProfile* p = Editor_ActiveProfileMut();
    constexpr float kMovedPx = 0.5f;   // same "really moved" test as zone resizes
    if (!p || std::fabs(s_chromeEdge - s_chromePlan.start) < kMovedPx) {
        Editor_Undo_Abort();
        s_chromePlan = SideDrag{};
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    Editor_Side_Apply(s_chromePlan, s_chromeEdge);
    s_chromePlan = SideDrag{};
    ApplyFullLayoutPipeline();
    // The logo is rasterized at the brand width; the strip and window keep their size.
    Editor_RefreshAfterEdit(hwnd);
    Editor_Undo_Commit(g_activeProfileIdx, std::wstring{});
    g_editorChromeSel = which;             // the rebuild leaves zone selection empty
    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

void Editor_CutSelected(HWND hwnd)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"cut")) return;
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
    // Content mode: the same menus over the content file (its View menu is disabled).
    if (Editor_ContentMode_IsActive() && (cmd == 14 || cmd == 15)) {
        const bool contentDirty = Editor_ContentPanel_HasUnsavedChanges();
        if (cmd == 14) {
            add(L"Save (Ctrl+S)", 9, contentDirty || Persist_IsProfileDirty(g_activeProfileIdx));
            add(L"Save all", 40, contentDirty || Persist_DirtyCount() > 0);
            add(L"Discard changes", kCmdContentDiscard, Editor_ContentPanel_HasSessionChanges());
            Editor_ContentMode_TraceFileMenu();
            separator();
            add(L"Open assets folder", 41);
            separator();
            add(L"Close editor (F3)", 8);
            add(L"Quit", 1);
        } else {
            add(L"Undo (Ctrl+Z)", 12, Editor_ContentPanel_CanUndo());
            add(L"Redo (Ctrl+Y)", 13, Editor_ContentPanel_CanRedo());
            separator();
            add(L"Delete item (Del)", 32, Editor_ContentPanel_HasSelection());
        }
        cmd = -cmd;   // handled: skip the Design menus below
    }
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
            separator();   // apart from the rest: it empties the whole strip
            add(L"Clear strip", kCmdClearStrip,
                g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size() &&
                !Editor_Structure_StripIsEmpty(g_cfg.profiles[(size_t)g_activeProfileIdx]));
            break;
        case 16:   // View
            add(L"Labels (F2)", 4, true, g_debugOverlay);
            add(L"Grid", 10, true, g_editorGrid);
            add(L"Gaps", 11, true, g_editorGaps);
            add(L"Developer view", kCmdDeveloperView, true, g_developerView);
            if (g_developerView) {   // snapshot and diff are developer tools
                separator();
                add(L"Take snapshot", 6);
                add(L"Compare with snapshot", 7, !g_snapshotPinned.empty(), g_snapshotShow);
            }
            separator();
            add(L"Fit to window (Shift+1)", 42);
            add(L"Actual size (Shift+0)", 43);
            add(L"Zoom to selection (Shift+2)", 44, hasSelection);
            break;
        case -14:
        case -15:
            cmd = -cmd;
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

// ─── Canvas double-click → Content mode ───────────────────
//
// Editor mode only. A double-click on a leaf zone selects it and enters Content mode with
// that zone, the same entry the quick bar's Edit content uses.
bool Editor_OnLButtonDblClk(HWND hwnd, float px, float py) {
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    if (Editor_Modal_IsActive() || Editor_Popup_IsActive() ||
        Editor_ColorPicker_IsActive() || Editor_FontPicker_IsActive()) return false;
    if (Editor_QuickBar_Inside(px, py)) return false;   // the bar's second click is a click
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
    // The brand or clock is what shows there: no zone content to open. The widget stays
    // selected and the editor stays in Design (the second click does not step down the
    // click stack).
    {
        ClickPick top[kClickStackMax];
        if (BuildClickStack(p.debugRects, canvas.x, canvas.y, top) > 0 &&
            top[0].chrome != EditorChromeSel::None) {
            s_cyclePending = false;
            if (g_editorChromeSel != top[0].chrome || g_editorSelectIdx >= 0)
                Editor_SelectChrome(hwnd, top[0].chrome);
            return true;
        }
    }
    const int picked = FindDeepestRectAt(p.debugRects, canvas.x, canvas.y);
    if (picked < 0) return false;
    const LayoutDebugRect& d = p.debugRects[(size_t)picked];
    if (d.isContainer || d.zoneId.empty()) return false;  // leaf-only filter
    // The zone being opened is the selection (the double-click's first click may have
    // stepped the selection down the click stack).
    SelectClickPick(hwnd, ClickPick{EditorChromeSel::None, picked});
    return Editor_ContentMode_Enter(hwnd);
}

// ─── Dragging the brand or the clock ───────────────────────────────────────
// For now they sit only at the strip's ends (format 2 step 4 keeps that limit), so a drag
// shows the widget's name under the pointer and, away from its own place, says so on the
// status line; releasing changes nothing.
static const wchar_t kWidgetEndsOnly[] =
    L"For now the brand and the clock can only sit at the start or the end of the strip.";
static EditorChromeSel s_widgetDrag       = EditorChromeSel::None;   // pressed
static bool            s_widgetDragMoved  = false;                   // past the threshold
static POINT           s_widgetDragDown   = {0, 0};
static D2D1_POINT_2F   s_widgetDragCursor = {0, 0};                  // canvas

static bool WidgetDrag_Moved() { return s_widgetDrag != EditorChromeSel::None && s_widgetDragMoved; }
static void WidgetDrag_Cancel() { s_widgetDrag = EditorChromeSel::None; s_widgetDragMoved = false; }

static void WidgetDrag_Arm(HWND hwnd, EditorChromeSel which, POINT pt)
{
    s_widgetDrag      = which;
    s_widgetDragMoved = false;
    s_widgetDragDown  = pt;
    SetCapture(hwnd);
}

static bool WidgetDrag_OverOwnPlace()
{
    const D2D1_RECT_F r = Editor_ChromeRect(s_widgetDrag);
    return s_widgetDragCursor.x >= r.left && s_widgetDragCursor.x < r.right &&
           s_widgetDragCursor.y >= r.top  && s_widgetDragCursor.y < r.bottom;
}

static bool WidgetDrag_OnMouseMove(HWND hwnd, POINT pt)
{
    if (s_widgetDrag == EditorChromeSel::None) return false;
    if (!s_widgetDragMoved) {
        const int moved = std::abs(pt.x - s_widgetDragDown.x) + std::abs(pt.y - s_widgetDragDown.y);
        if ((float)moved <= kEditorDragThresholdPx) return true;
        s_widgetDragMoved = true;
        if (Editor_DragTraceEnabled()) {
            wchar_t tb[96];
            swprintf_s(tb, L"[glazeline] drag: widget-begin widget=%ls\n",
                       s_widgetDrag == EditorChromeSel::Brand ? L"brand" : L"clock");
            Editor_DragTrace(tb);
        }
    }
    s_widgetDragCursor = Editor_ViewToCanvas((float)pt.x, (float)pt.y);
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

static bool WidgetDrag_OnLButtonUp(HWND hwnd)
{
    if (s_widgetDrag == EditorChromeSel::None) return false;
    if (s_widgetDragMoved && Editor_DragTraceEnabled()) {
        wchar_t tb[128];
        swprintf_s(tb, L"[glazeline] drag: widget-%ls widget=%ls\n",
                   WidgetDrag_OverOwnPlace() ? L"same-place" : L"refused",
                   s_widgetDrag == EditorChromeSel::Brand ? L"brand" : L"clock");
        Editor_DragTrace(tb);
    }
    WidgetDrag_Cancel();
    if (GetCapture() == hwnd) ReleaseCapture();
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_GetDropVisual(EditorDropVisual& out)
{
    out = EditorDropVisual{};
    if (g_editorMode != EditorMode::LayoutEdit) return false;
    if (WidgetDrag_Moved()) {
        out.active   = true;
        out.oldPlace = Editor_ChromeRect(s_widgetDrag);
        out.cursor   = s_widgetDragCursor;
        out.label    = s_widgetDrag == EditorChromeSel::Brand ? L"Brand" : L"Clock";
        return true;
    }
    if (!s_dragMode.active || s_dragMode.flashActive || s_dragMode.snapBackActive) return false;
    out.active      = true;
    out.ok          = s_dragMode.landOk;
    out.markerIsBox = s_dragMode.landIsBox;
    out.marker      = s_dragMode.landMarker;
    out.destIdx     = s_dragMode.landOk ? s_dragMode.landDestIdx : -1;
    out.oldPlace    = s_dragMode.anchorOuterRect;
    out.cursor      = s_dragMode.cursorCanvas;
    out.label       = s_dragMode.label.c_str();
    return true;
}

const wchar_t* Editor_DragRefusalText()
{
    if (WidgetDrag_Moved()) return WidgetDrag_OverOwnPlace() ? nullptr : kWidgetEndsOnly;
    if (s_dragMode.active && s_dragMode.landFound && !s_dragMode.landOk) return s_dragMode.landReason;
    return nullptr;
}
