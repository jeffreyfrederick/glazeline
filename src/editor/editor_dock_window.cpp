// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor dock window implementation.
//
// History:
//   3.1 — mechanical HWND skeleton (GDI stand-in paint, non-movable).
//   3.2 — per-dock ID2D1HwndRenderTarget (replaces the GDI fill).
//   3.3a — titlebar mechanical: HTCAPTION drag, three NC buttons as
//          HTCLIENT islands, double-click toggle, minimize-the-app
//          hand-off, work-area maximize model, WM_GETMINMAXINFO clamp.
//   3.3b — titlebar visual: UNIFIED FLAT
//          SURFACE #09090B (zinc-950) covering body + titlebar
//          as one region (no separate titlebar fill or hairline edge —
//          spec's glassPanel + floatingPanelEdge titlebar
//          surface there's no boundary to mark). DWM rounded window
//          corners (Win11+, no-op fallback). CENTERED title in
//          g_fmtInspectorVal / textPrimary with symmetric ellipsis
//          trimming. Three traffic-light-style circles right-flush
//          (close → maximize → minimize, close staying in the corner),
//          diameter 12, SolidLerp paint (solidBase = toolbarPillBg so
//          circles read at rest; close-red hover override). Group-hover
//          glyph reveal — a single s_groupGlyphT fades ALL three glyphs
//          in together while any button hit rect is hovered (macOS
//          signature). Press visuals are SolidLerp's BOOST darken; no
//          dip. Hit rects are 24x24 Fitts-compensation squares centered
//          on the circles; close extends to the top-right corner when
//          at-work-area (preserves 3.3a's corner-slam close).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_dock_window.h"
#include "editor_shell.h"          // EditorMode, g_editorMode — load-bearing gate at Open()
#include "editor_design_system.h"  // EditorSize / EditorSpacing / EditorSemantic / EditorStroke / EditorTiming
#include "editor_theme.h"          // EditorTheme — glassPanel / textPrimary / textMuted / toolbarPillHoverBg / floatingPanelEdge
#include "editor_pill.h"           // Editor_PillButton_DrawBackground (SolidLerp variant — cache-safe under c1)
#include "editor_constants.h"      // Editor_StepFade, Editor_EaseOutCubic
#include "editor_floating_panel.h" // Editor_DrawCloseGlyph (promoted in p1)
#include "editor_chrome.h"          // DrawFloatingPanelShadow — c2 warp drop-shadow at the lerped rect
#include "editor_warp_modal.h"      // warp state machine + WarpHandles
#include "editor_popup.h"           // U3d — dock-hosted popup forwarding (Editor_Popup_*)
#include "editor_inspector_pickers.h"  // U3c-2 — dock-hosted picker forwarding (Editor_ColorPicker_*)
#include "editor_content_panel.h"   // Editor_ContentPanel_IsActive (singleton-warp guard at Open)
#include "editor_window_chrome.h"   // Editor_ClampPosToWorkArea (restore-persisted-rect path)
#include "../app_config.h"         // g_cfg.window.resizeBorder — shared edge-margin token (mirrors main.cpp)
#include "../config/config_parse.h" // UserSettings shape + SaveUserSettings
#include "../render/render_d2d.h"  // g_factory, g_dw, g_fmtInspectorVal, RenderContext, SetActiveRenderContext, g_renderMain, g_renderActive
#include "../chrome/editor_clay.h"    // Clay layout calculator (supersedes Chrome_WalkStack)

#include <algorithm>  // std::max for the strip pill min-width floor
#include <cmath>      // fabsf for DockAnimAtRest epsilon checks

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>   // DwmSetWindowAttribute — rounded window corners (Win11+; no-op fallback)
#include <wrl/client.h>  // ComPtr for warp bitmap lifetime

// Win11 SDK headers define these; older SDKs don't. Defensive defines so
// the build stays portable. Numeric values are stable per
// MSDN/learn.microsoft.com — DWMWA_WINDOW_CORNER_PREFERENCE = 33,
// DWMWCP_ROUND = 2. On a pre-Win11 OS DwmSetWindowAttribute silently
// returns E_INVALIDARG; the call is a no-op fallback by design.
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#  define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#  define DWMWCP_ROUND 2
#endif
#ifndef DWMWCP_DONOTROUND
#  define DWMWCP_DONOTROUND 1
#endif

// DWM rounded-corner preference tracks the dock's maximize state. The remaining cause is
// the corner-rounding cutouts themselves.
//
// Policy: DWMWCP_DONOTROUND when at work-area, DWMWCP_ROUND otherwise. Every maximize-state
// transition site (the Step 1 audit's six entries: ToggleDockMaximize both directions,
// titlebar dblclk + traffic-light button route via toggle, drag-to-restore, WM_EXITSIZEMOVE
// atWA derivation, and the initial Open with persisted maximized) calls this helper.
// Setting the same preference twice is harmless — prefer calling on every transition over
// clever dedup.
static void DockApplyCornerPreference(HWND hwnd, bool atWorkArea) {
    DWORD pref = atWorkArea ? DWMWCP_DONOTROUND : DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE,
                          &pref, sizeof(pref));
}

// Local externs — canonical declarations live in editor_overlay.h, but pulling that header
// would drag overlay-domain decls into a chrome TU. Same posture editor_content_panel.cpp
// uses for the same two externs.
extern const EditorTheme* g_editorTheme;
extern double             g_animTime;

// settings I/O. g_settings + g_settingsPath are defined in main.cpp (process-wide
// UserSettings + the resolved settings.json path). The dock's persistence sites (Open
// restore, ToggleDockMaximize toggle, WM_EXITSIZEMOVE sizemove handler) mutate
// g_settings.dock + call SaveUserSettings — same shape main's own write sites at main.cpp
// use for editor.viewport / window.position.
extern UserSettings g_settings;
extern std::wstring g_settingsPath;

// ─── File-local state ─────────────────────────────────────────────────────
namespace {

// Lazy class registration follows the editor_popup.cpp pattern (RegisterClassExW +
// ERROR_CLASS_ALREADY_EXISTS tolerance, gated by a bool so a Close+Open cycle within a
// single process doesn't re-register).
constexpr wchar_t kDockWndClass[] = L"GlazelineDock";

HWND                  s_dockHwnd    = nullptr;
HWND                  s_mainHwnd    = nullptr;  // captured at Open for Close-time EnableWindow
bool                  s_classReg    = false;
DockWindowDescriptor  s_desc;                   // copied at Open; cleared at Close

// per-dock render context. Owns its own rtHwnd + dynBrush (the c1 RenderContext ownership
// rule: peers own their own members; the canonical g_renderMain holds non-owning views into
// main's globals). Lifetime: created in Open AFTER CreateWindowExW succeeds and BEFORE
// EnableWindow(main, FALSE) — that ordering extends the 3.1 Open rule (no input-pause until
// the new surface is fully constructed) to cover the D2D device too. Torn down by
// ReleaseDockContext, called from Close BEFORE DestroyWindow and defensively from
// WM_DESTROY (idempotent).
RenderContext         s_dockCtx;

// titlebar buttons (HTCLIENT islands in the HTCAPTION strip).
enum class DockButton { None, Minimize, Maximize, Close };
DockButton            s_pressedButton = DockButton::None;

// bottom-strip pills (Cancel + OK).
enum class StripButton { None = -1, Cancel = 0, OK = 1 };
int                   s_hoverStripBtn   = -1;
StripButton           s_pressedStripBtn = StripButton::None;
float                 s_stripHoverT[2]  = { 0.0f, 0.0f };
float                 s_stripPressT[2]  = { 0.0f, 0.0f };

// Cached label widths. Measured once via IDWriteTextLayout on first paint (g_dw +
// g_fmtPillCenter are session-static, so cached widths stay valid for the process
// lifetime).
struct DockStripLabelMetrics {
    float widthCancel = 0.0f;
    float widthOK     = 0.0f;
    bool  measured    = false;
};
DockStripLabelMetrics s_stripLabelMetrics;

// work-area maximize model (no SW_MAXIMIZE; mirrors main's pattern at main.cpp). Pre-max
// rect is captured the first time the dock is "maximized" (snapped to work area) so a
// second toggle can restore it. Reset on tear-down doesn't matter — re-open establishes a
// fresh capture on first ToggleDockMaximize.
RECT                  s_dockPreMaxRect    = {};
bool                  s_dockHasPreMaxRect = false;

// per-button hover + press fade state. Indexed by (int)DockButton - 1 (None is excluded;
// 0=Min, 1=Max, 2=Close). Stepped by Editor_StepFade on each WM_TIMER tick toward their
// per-tick targets derived from s_hoverBtn and s_pressedButton.
float                 s_hoverT[3]       = { 0.0f, 0.0f, 0.0f };
float                 s_pressT[3]       = { 0.0f, 0.0f, 0.0f };

// group-hover glyph reveal. Single fade value; target = 1 while ANY button is hovered
// (s_hoverBtn != -1), 0 otherwise. Fades all three glyphs in together at hoverFadeSec —
// macOS traffic-light signature. Eased + applied to glyph alpha at paint time.
float                 s_groupGlyphT     = 0.0f;

int                   s_hoverBtn        = -1;
bool                  s_mouseTracking   = false;
bool                  s_animTimerActive = false;
double                s_lastAnimSample  = 0.0;

// Per-HWND timer ID — no collision with main.cpp's DRAG_RENDER_TIMER_ID=1
// because timer IDs are scoped per window. Value chosen distinct anyway
// for grep-discoverability.
constexpr UINT_PTR    kDockAnimTimerId  = 0xD0CC;  // "Dock Anim"

// unified dock surface promoted from WM_PAINT block-scope to file scope so RenderDockInto +
// the warp capture share the same constant. Value is zinc-950, distinct from
// canvasBg's neutral- 950 #0A0A0A (see WM_PAINT doc-comment at the call site for history).
constexpr D2D1_COLOR_F kDockSurface = Hex(0x09090B);

// warp bitmap snapshot (under MAIN's CompatibleRT). The dock surface is captured into this
// bitmap at warp open-start (and re-captured at close-start under the current dock rect),
// then DrawBitmap'd into main's RT at the lerped rect each frame during Opening / Closing.
// Released in onOpenComplete / onCloseComplete and defensively in WM_DESTROY. SAME-DEVICE
// sub-RT pattern via g_rtHwnd->CreateCompatibleRenderTarget — mirrors the panel's
// CaptureWarpBitmap at editor_content_panel.cpp.
Microsoft::WRL::ComPtr<ID2D1Bitmap>             s_warpBitmap;
Microsoft::WRL::ComPtr<ID2D1BitmapRenderTarget> s_warpBitmapRT;

// consumer-disambiguation flag. The warp module's state alone can't distinguish "panel is
// consumer" from "dock is consumer" (singleton warp shared across both). True between
// Editor_DockWindow_ Open's Editor_Warp_Start call and DockOnCloseComplete's body. Read by
// Editor_DockWindow_RenderWarp to gate the bitmap blit, and by guards that need to know
// "this dock instance owns the warp." (The other half of disambiguation is s_dockHwnd !=
// nullptr — together they cover both warp-anim phases and the dock's live Open phase.)
bool                  s_dockIsWarpConsumer = false;

// coordinate spaces. CreateWindowExW takes SCREEN coords; the warp module renders into
// main's RT in main-CLIENT coords. We compute both at Open (screen → CreateWindowEx, client
// → warp module). At close time the dest is re-pinned via GetWindowRect(s_dockHwnd) →
// ScreenToClient so the close-animation source matches the dock's CURRENT position (user
// may have moved / resized between Open and Close). The warp module is the single source of
// truth for dest rect post-Open; query via Editor_Warp_GetDestRect when needed.

LRESULT CALLBACK DockWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

// forward decls. The warp helpers (RenderDockInto + DockOnCloseComplete) are defined high
// in the file so they sit close to the warp state, but they call painters / context helpers
// defined further down. Forward declarations keep the call order intact without reshuffling
// well-tested code blocks.
void DrawDockTitlebarButtons(float clientW, const EditorTheme& th);
void DrawDockTitlebarTitle  (float clientW, const EditorTheme& th);
void DrawDockBottomStrip    (float clientW, float clientH, const EditorTheme& th);
void ReleaseDockContext();

// Mirrors main.cpp — promote at third caller. The work-area equality is the dock's
// "maximized in spirit" predicate (we don't use SW_MAXIMIZE / IsZoomed; same reasoning as
// main's doc-comment — WS_POPUP without WS_THICKFRAME doesn't carry the system SC_MAXIMIZE
// path, so we reimplement toggling manually).
bool DockIsAtWorkArea(HWND hwnd, RECT* outWork) {
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return false;
    RECT cur; GetWindowRect(hwnd, &cur);
    if (outWork) *outWork = mi.rcWork;
    return cur.left == mi.rcWork.left && cur.top == mi.rcWork.top &&
           cur.right == mi.rcWork.right && cur.bottom == mi.rcWork.bottom;
}

// Port of main.cpp. Captures pre-max rect on first maximize; restores via that captured
// rect on the second toggle. "Currently maximized" is rect equality with monitor work area
// (DockIsAtWorkArea), so a manual drag/resize after maximizing re-arms the gesture.
//
// persists g_settings.dock at every toggle (cheap; see SaveUserSettings at
// config_parse.cpp). PINNED INVARIANT: dock.position/size ALWAYS hold the WINDOWED rect:
//   • Restore branch: rewrites position/size from s_dockPreMaxRect (the restored windowed
//     rect) and clears the flag.
//   • Maximize branch: writes the flag ONLY — position/size left intact so the on-disk
//     persisted state continues to describe the windowed rect (s_dockPreMaxRect carries the
//     in-memory copy via the same GetWindowRect snapshot). This makes 3.6b's reopen seeding
//     correct by construction: persisted position/size IS the trustworthy pre-max rect to
//     seed s_dockPreMaxRect from on restart.
void ToggleDockMaximize(HWND hwnd) {
    RECT work;
    const bool atWorkArea = DockIsAtWorkArea(hwnd, &work);
    if (atWorkArea && s_dockHasPreMaxRect) {
        SetWindowPos(hwnd, nullptr,
            s_dockPreMaxRect.left, s_dockPreMaxRect.top,
            s_dockPreMaxRect.right - s_dockPreMaxRect.left,
            s_dockPreMaxRect.bottom - s_dockPreMaxRect.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        DockApplyCornerPreference(hwnd, /*atWorkArea*/ false);
        // Restore branch — rewrite position/size to the restored
        // windowed rect (the pinned invariant's rect-on-restore site).
        g_settings.dock.position.x  = s_dockPreMaxRect.left;
        g_settings.dock.position.y  = s_dockPreMaxRect.top;
        g_settings.dock.size.width  = s_dockPreMaxRect.right  - s_dockPreMaxRect.left;
        g_settings.dock.size.height = s_dockPreMaxRect.bottom - s_dockPreMaxRect.top;
        g_settings.dock.maximized   = false;
    } else {
        GetWindowRect(hwnd, &s_dockPreMaxRect);
        s_dockHasPreMaxRect = true;
        SetWindowPos(hwnd, nullptr,
            work.left, work.top,
            work.right - work.left, work.bottom - work.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        DockApplyCornerPreference(hwnd, /*atWorkArea*/ true);
        // Maximize branch — FLAG ONLY. position/size left as-is so the
        // persisted state continues to describe the windowed rect.
        g_settings.dock.maximized = true;
    }
    SaveUserSettings(g_settingsPath.c_str(), g_settings);
}

// traffic-light circle geometry (supersedes 3.3a's 48x36 rects + the ncButtonWidth/Height
// tokens, now orphaned at editor_design_system.h).
//
// Layout: three circles right-flush in the titlebar strip. Close stays in the corner
// position (rightmost — preserves 3.3a's corner-slam close), then maximize, then minimize
// going left. Circle diameter 12, gap 8 between circle edges, right inset 12 from window
// edge. cy vertically centered in the 40px strip.
//
// Hit rects are GENEROUS 24x24 invisible squares centered on each circle — Fitts
// compensation for the 12px visual targets. Adjacent hit rects overlap by 4px on each side
// (center-to-center is 20, half-rect is 12); HitTestDockButton iterates close → maximize →
// minimize so the rightward-closer button wins for an overlap region. At-work-area, the
// rightmost (close) hit rect extends to the top-right corner pixel — stock-Windows
// corner-slam-closes-the-maximized-window behavior.
constexpr int kCircleDiameter   = 12;
constexpr int kCircleRadius     =  6;
constexpr int kCircleGap        = (int)EditorSpacing::s8;   // 8 — token-sourced
constexpr int kCircleRightInset = (int)EditorSpacing::s12;  // 12 — token-sourced
constexpr int kHitRectExtent    = 12;   // 24x24 hit rect = 12 half-extent (dock-local;
                                         // Fitts compensation for 12px visual targets —
                                         // no design-system token at this scale)
constexpr int kButtonGroupWidth = 3 * kCircleDiameter + 2 * kCircleGap;  // 52

struct DockCircleCenter {
    int cx;
    int cy;
};

struct DockCircleCenters {
    DockCircleCenter close;
    DockCircleCenter maximize;
    DockCircleCenter minimize;
};

DockCircleCenters ComputeDockCircleCenters(int clientW) {
    const int cy = (int)(EditorSize::titlebarHeight * 0.5f);   // 20
    // Close is rightmost; its center sits one radius in from the right inset.
    const int closeCx = clientW - kCircleRightInset - kCircleRadius;
    const int step    = kCircleDiameter + kCircleGap;          // 20
    DockCircleCenters c;
    c.close    = { closeCx,            cy };
    c.maximize = { closeCx - 1 * step, cy };
    c.minimize = { closeCx - 2 * step, cy };
    return c;
}

struct DockHitRects {
    RECT close;
    RECT maximize;
    RECT minimize;
};

DockHitRects ComputeDockHitRects(int clientW, bool extendCloseToCorner) {
    const DockCircleCenters c = ComputeDockCircleCenters(clientW);
    auto squareAround = [](int cx, int cy) -> RECT {
        return { cx - kHitRectExtent, cy - kHitRectExtent,
                 cx + kHitRectExtent, cy + kHitRectExtent };
    };
    DockHitRects h;
    h.close    = squareAround(c.close.cx,    c.close.cy);
    h.maximize = squareAround(c.maximize.cx, c.maximize.cy);
    h.minimize = squareAround(c.minimize.cx, c.minimize.cy);
    // Corner-slam extension: when at-work-area, the close hit rect
    // stretches to the top-right corner pixel so a slam into (clientW,
    // 0) closes the maximized dock — the Fitts'-law behavior stock
    // Windows provides for maximized title-bar close buttons.
    if (extendCloseToCorner) {
        h.close.top   = 0;
        h.close.right = clientW;
    }
    return h;
}

inline bool PtInRect_(int x, int y, const RECT& r) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

DockButton HitTestDockButton(int clientX, int clientY, int clientW,
                              bool extendCloseToCorner)
{
    const DockHitRects h = ComputeDockHitRects(clientW, extendCloseToCorner);
    // Order matters in the overlap region: rightward-closer button wins.
    if (PtInRect_(clientX, clientY, h.close))    return DockButton::Close;
    if (PtInRect_(clientX, clientY, h.maximize)) return DockButton::Maximize;
    if (PtInRect_(clientX, clientY, h.minimize)) return DockButton::Minimize;
    return DockButton::None;
}

// ─── bottom strip geometry ────────────────────────────────────
//
// Token-derived: strip band = bottom EditorSize::footerStrip (48) of the client; right
// inset = EditorSemantic::marginEdge (12); inter-pill gap = EditorSemantic::gapTight (8);
// pill pad-X = EditorSpacing::s16 (16) — all foundation tokens. Dock-local values: pill
// height (28) + radius (14, pillH/2 true-pill convention) + min-width floor (64).
//
// PILL HEIGHT — dock-local 28, NOT EditorSize::controlHeight (32). When N>1 dock-style
// strips materialize, promote to a footerStripPillH foundation token.
//
// Layout: OK rightmost at marginEdge from the right edge; Cancel left of OK separated by
// gapTight. Both pills are HTCLIENT in the strip band.
constexpr float kStripPillH     = 28.0f;                         // dock-local; see note above
constexpr float kStripPillRad   = kStripPillH * 0.5f;            // 14
// window-edge breathing follows the WINDOW-content convention (paddingWindow = 24), not the
// panel-to-content marginEdge (12): Cancel/OK are window-level affordances and read cramped
// at 12 from the frame. Inter-pill gap bumped to gapStandard (12) to match the looser
// margin.
constexpr float kStripRightInset = EditorSemantic::paddingWindow; // 24
constexpr float kStripPillGap   = EditorSemantic::gapStandard;    // 12
constexpr float kStripPillPadX  = EditorSpacing::s16;            // 16
constexpr float kStripPillMinW  = 64.0f;
// 1px label depression on press — matches modal's caller-owned content
// positioning convention (the SolidLerp primitive owns bg darken; the
// label translation stays caller-side because it's content not chassis).
constexpr float kStripPressDepressPx = 1.0f;

struct DockStripRects {
    D2D1_RECT_F cancel;
    D2D1_RECT_F ok;
};

// Measure-once-per-label using the shared session-static g_fmtPillCenter
// format. Caches widthIncludingTrailingWhitespace into the file-static
// s_stripLabelMetrics. No-op after the first successful measure. Returns
// true iff measurements are available (false only when DWrite resources
// are still being warmed at very early paint — caller bails on false).
bool EnsureStripLabelMetrics() {
    if (s_stripLabelMetrics.measured) return true;
    if (!g_dw || !g_fmtPillCenter)    return false;
    auto measure = [](const wchar_t* s, float& out) -> bool {
        IDWriteTextLayout* layout = nullptr;
        // Generous box — pills are short so we don't care about wrap;
        // SetWordWrapping NO_WRAP on the layout is implicit via fmt
        // (g_fmtPillCenter is created without a word-wrap override, but
        // the box width is large enough to not matter).
        if (FAILED(g_dw->CreateTextLayout(s, (UINT32)wcslen(s),
                g_fmtPillCenter, 1024.0f, kStripPillH, &layout)) || !layout)
        {
            return false;
        }
        DWRITE_TEXT_METRICS tm{};
        const HRESULT hr = layout->GetMetrics(&tm);
        layout->Release();
        if (FAILED(hr)) return false;
        out = tm.widthIncludingTrailingWhitespace;
        return true;
    };
    float w0 = 0.0f, w1 = 0.0f;
    if (!measure(L"Cancel", w0)) return false;
    if (!measure(L"OK",     w1)) return false;
    s_stripLabelMetrics.widthCancel = w0;
    s_stripLabelMetrics.widthOK     = w1;
    s_stripLabelMetrics.measured    = true;
    return true;
}

DockStripRects ComputeDockStripRects(int clientW, int clientH) {
    const float stripTop = (float)clientH - EditorSize::footerStrip;   // 48 band
    const float pillTop  = stripTop + (EditorSize::footerStrip - kStripPillH) * 0.5f;
    const float pillBot  = pillTop + kStripPillH;
    // Width derivations. EnsureStripLabelMetrics MUST have succeeded for
    // these to be accurate; callers gate on the measure-once return.
    const float wOK     = std::max(kStripPillMinW,
        s_stripLabelMetrics.widthOK     + 2.0f * kStripPillPadX);
    const float wCancel = std::max(kStripPillMinW,
        s_stripLabelMetrics.widthCancel + 2.0f * kStripPillPadX);
    const float okRight    = (float)clientW - kStripRightInset;
    const float okLeft     = okRight - wOK;
    const float cancelRight = okLeft - kStripPillGap;
    const float cancelLeft  = cancelRight - wCancel;
    DockStripRects r;
    r.ok     = { okLeft,     pillTop, okRight,     pillBot };
    r.cancel = { cancelLeft, pillTop, cancelRight, pillBot };
    return r;
}

StripButton HitTestStripButton(int clientX, int clientY, int clientW, int clientH) {
    if (!s_stripLabelMetrics.measured) return StripButton::None;
    const DockStripRects r = ComputeDockStripRects(clientW, clientH);
    auto inRect = [&](const D2D1_RECT_F& rc) {
        return (float)clientX >= rc.left && (float)clientX < rc.right &&
               (float)clientY >= rc.top  && (float)clientY < rc.bottom;
    };
    // OK is rightmost; no overlap with Cancel by construction (gapTight
    // between rects). Order is irrelevant for correctness; check OK first
    // because it's the affirmative path.
    if (inRect(r.ok))     return StripButton::OK;
    if (inRect(r.cancel)) return StripButton::Cancel;
    return StripButton::None;
}

// ─── cross-window warp surface ─────────────────────────────
//
// Render the dock's composed body (unified surface + titlebar buttons + title + bottom
// strip) under whatever g_rt currently points at. WM_PAINT calls this under the dock's
// RenderContext; CaptureDockWarpBitmap calls this under MAIN's RenderContext (via a
// same-device sub-RT swap of g_rt to a CompatibleRT created on g_rtHwnd) so the captured
// bitmap renders in main's RT during the warp animation.
//
// HARD RULE (c1 cache-safety) honored — Clear + the three painters use only g_dynBrush
// SetColor + Draw primitives + shared device-independent DWrite formats + PillButton
// SolidLerp variant. No GetCachedSolidBrush / MakeGradBrush / MakeAlphaRampBrush touches.
//
// Anim state during capture: at rest (all hover/press T values 0, pressedButton/StripBtn
// None, hoverBtn -1). Verified at audit (see editor_dock_window.cpp's 3.5 c2 pre-flight).
// DockIsAtWorkArea reads s_dockHwnd — caller must guarantee s_dockHwnd is valid; the dock
// can be HIDDEN (GetWindowRect works on hidden windows). Dock Relay B1 — client-two chrome
// adoption.
//
// THREE-SITES → ONE COLLAPSE: the dock's content-area rect was previously hand-summed at
// three independent sites (RenderDockInto's contentRect /
// WM_LBUTTONDOWN-MOUSEMOVE-LBUTTONUP click translation / editor_content_panel.cpp's
// popup/picker anchor reverse-shift). Each site re-derived the same offsets — Bug-5 class.
// Now: BuildDockStack Spec is the single source. RenderDockInto rebuilds the layout per
// paint, caches the contentViewport NamedRect, and click-translation callers read via
// Editor_DockWindow_GetContentViewportRect().
//
// Layout shape:
//   Outer VStack (frameLabel = "dock-client"):
//     paddingMain  = 0           // titlebar / footer own their inner
//     paddingCross = marginEdge  // the ONE site for left/right inset
//     gap          = 0           // sections sit flush
//     children:
//       "titlebar"        Fixed  titlebarHeight (40)
//       "contentViewport" Fill   weight=1.0     ← the inset well
//       "footer"          Fixed  footerStrip    (48)
//
// Inset-well outline is rendered at the contentViewport's rect. Scrollbar reservation
// inside the viewport is a B2 concern; this slice draws an empty reserved strip at the
// viewport's right edge when GLAZELINE_DOCK_RUNTIME_DEBUG is set (off by default for B1).
static bool                 s_dockLayoutValid = false;
// The contentViewport rect (from the chrome walk) is the WELL rect (where the inset-well
// outline draws); the rect handed to Editor_ContentPanel_RenderInto AND returned by
// Editor_DockWindow_GetContentViewportRect is INSET from the well by kDockContentInsetPx on
// all four sides so windows have breathing room from the outline. Render and click sites
// consume the same inset rect — Bug-5 class stays closed.
constexpr float kDockContentInsetPx = EditorSemantic::marginEdge;  // 12
static D2D1_RECT_F s_dockContentInsetRect{};

void RenderDockInto(float clientW, float clientH) {
    // Unified surface — covers entire client (body + titlebar).
    g_rt->Clear(kDockSurface);

    const EditorTheme& th = *g_editorTheme;

    // Clay walk for the dock's outer structure: a column with a 12 px cross inset
    // (left/right) and a 12 px gap above/below the Fill viewport (collapses the three
    // hand-summed sites the prior StackSpec replaced). wellRect (the content viewport) is
    // the well-outline anchor AND the content-panel render rect; computed once here,
    // function-scoped so the attached-content block below reads the same rect.
    D2D1_RECT_F wellRect{};
    {
        Editor_Clay_Begin(D2D1_RECT_F{ 0.0f, 0.0f, clientW, clientH });
        CLAY({ .id = CLAY_ID("dockCol"),
               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                       .height = CLAY_SIZING_GROW() },
                           .padding = { .left  = (uint16_t)EditorSemantic::marginEdge,
                                        .right = (uint16_t)EditorSemantic::marginEdge },
                           .childGap = (uint16_t)EditorSemantic::marginEdge,
                           .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
            CLAY({ .id = CLAY_ID("dockTitlebar"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_FIXED((float)EditorSize::titlebarHeight) } } }) {}
            CLAY({ .id = CLAY_ID("dockViewport"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_GROW() } } }) {}
            CLAY({ .id = CLAY_ID("dockFooter"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_FIXED((float)EditorSize::footerStrip) } } }) {}
        }
        Editor_Clay_End();
        wellRect          = Editor_Clay_RectById("dockViewport");
        s_dockLayoutValid = true;
    }

    DrawDockTitlebarButtons(clientW, th);
    DrawDockTitlebarTitle(clientW, th);
    DrawDockBottomStrip(clientW, clientH, th);

    // content-area paint. Sits between titlebar bottom and footer-strip top. Self-no-ops
    // when no content is attached, so the unattached Ctrl+Shift+D harness path leaves the
    // band empty (just the kDockSurface flat color). When attached, the panel TU's
    // RenderInto handles its own clip + walk; we just supply the rect.
    if (Editor_ContentPanel_IsAttached()) {
        // wellRect (computed above from the Clay walk) is the content
        // viewport; the inset-well outline draws at its edge.
        // s_dockContentInsetRect is wellRect inset by kDockContentInsetPx on
        // all four sides — the content panel renders INTO the inset rect
        // (breathing room from the outline) and the click-translation getter
        // returns the same inset rect, so both consumers read one source.

        // Two-tone stroke at the viewport edge: a darker line at the inside (the "well"
        // shadow) plus a lighter highlight just outside (the lip catching ambient light). 1
        // px each, no fill (the panel paints its own background). Outline draws at the WELL
        // edge, NOT the inset content edge — windows live further inside.
        {
            // Inner (shadow) — darker than the dock surface, low alpha.
            D2D1_COLOR_F shadow = { 0.0f, 0.0f, 0.0f, 0.35f };
            g_dynBrush->SetColor(shadow);
            g_rt->DrawRectangle(wellRect, g_dynBrush, 1.0f);
            // Outer (highlight) — lighter, even lower alpha; offset by
            // -1 px so it catches the top/left lip without overlapping
            // the shadow. Visual: well reads as recessed under the
            // titlebar / above the footer.
            const D2D1_RECT_F lip = {wellRect.left  - 1.0f,
                                      wellRect.top   - 1.0f,
                                      wellRect.right + 1.0f,
                                      wellRect.bottom + 1.0f};
            D2D1_COLOR_F highlight = { 1.0f, 1.0f, 1.0f, 0.06f };
            g_dynBrush->SetColor(highlight);
            g_rt->DrawRectangle(lip, g_dynBrush, 1.0f);
        }

        // Inset for content: kDockContentInsetPx on all four sides.
        s_dockContentInsetRect = {
            wellRect.left   + kDockContentInsetPx,
            wellRect.top    + kDockContentInsetPx,
            wellRect.right  - kDockContentInsetPx,
            wellRect.bottom - kDockContentInsetPx,
        };
        Editor_ContentPanel_RenderInto(s_dockContentInsetRect);
    }
}

D2D1_RECT_F Editor_DockWindow_GetContentViewportRect() {
    if (!s_dockLayoutValid) return D2D1_RECT_F{0,0,0,0};
    // Returns the INSET content rect — the rect the content panel
    // actually renders into AND receives clicks for. The chrome walk's
    // contentViewport rect (the well rect) is dock-internal; only the
    // outline draw consumes it.
    return s_dockContentInsetRect;
}

bool Editor_DockWindow_HasLayoutCache() {
    return s_dockLayoutValid;
}

// Capture the dock's current composed body into a CompatibleRT bitmap on main's HwndRT
// (g_rtHwnd — NOT the dock's). Same-device sub-RT pattern, mirrors
// editor_content_panel.cpp's CaptureWarpBitmap — see the render_d2d.h contract (a) for why
// we use single-pointer g_rt swap instead of SetActiveRenderContext here (same device, so
// g_dynBrush + every cached brush stay valid; only g_rt needs to point at the bitmap).
//
// Reads the dest dims from Editor_Warp_GetDestRect. Caller is expected to have either
// just-started the warp (open) or just-pinned the dest to the current dock rect (close —
// see DockOnCloseStart).
void CaptureDockWarpBitmap() {
    s_warpBitmap.Reset();
    s_warpBitmapRT.Reset();
    if (!g_rtHwnd) return;

    const D2D1_RECT_F destRect = Editor_Warp_GetDestRect();
    const float dw = destRect.right - destRect.left;
    const float dh = destRect.bottom - destRect.top;
    if (dw <= 0.0f || dh <= 0.0f) return;

    D2D1_SIZE_F sz = { dw, dh };
    ID2D1BitmapRenderTarget* brt = nullptr;
    if (FAILED(g_rtHwnd->CreateCompatibleRenderTarget(&sz, nullptr, nullptr,
                D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &brt)) || !brt) return;
    s_warpBitmapRT.Attach(brt);

    // Swap g_rt to the bitmap target for the duration of the render. Same-device sub-RT —
    // g_dynBrush + cached brushes stay valid; only g_rt repoints. See render_d2d.h contract
    // (a).
    ID2D1RenderTarget* savedRt = g_rt;
    g_rt = s_warpBitmapRT.Get();
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    g_rt->Clear({0.0f, 0.0f, 0.0f, 0.0f});

    RenderDockInto(dw, dh);

    // BUG-4 AMENDMENT — VALIDATE the sub-RT's EndDraw HRESULT. Pre-amendment we ignored the
    // result; a bad command queued during RenderDockInto's content branch (e.g., DrawBitmap
    // with a stale resource if Apply re-entered via the old defensive Close) returned a
    // failure HRESULT here. We'd then call GetBitmap on a corrupt RT and Attach a poisoned
    // bitmap, which main's RenderWarp later DrawBitmap'd into main's RT — and main's
    // EndDraw flushed the bad command → crash. Now: on EndDraw failure we drop bitmap + RT
    // and report the warp's skip path (caller's onOpenStart sees no bitmap → renders
    // nothing during the open animation; dock still opens at T=1 — degraded but
    // crash-free).
    HRESULT endHr = g_rt->EndDraw();
    g_rt = savedRt;
    if (FAILED(endHr)) {
        s_warpBitmap.Reset();
        s_warpBitmapRT.Reset();
        return;
    }

    ID2D1Bitmap* bmp = nullptr;
    if (SUCCEEDED(s_warpBitmapRT->GetBitmap(&bmp)) && bmp) {
        s_warpBitmap.Attach(bmp);
    }
}

// Convert a screen-space RECT to main-client-space D2D1_RECT_F (top-left
// + bottom-right both converted via ScreenToClient).
D2D1_RECT_F ScreenRectToClientD2D(HWND mainHwnd, const RECT& screenR) {
    POINT tl = { screenR.left,  screenR.top    };
    POINT br = { screenR.right, screenR.bottom };
    ScreenToClient(mainHwnd, &tl);
    ScreenToClient(mainHwnd, &br);
    return D2D1_RECT_F{ (float)tl.x, (float)tl.y, (float)br.x, (float)br.y };
}

// Open-time fit: does the dest rect (in main-client coords) lie fully
// inside main's client area? Returns true when the warp is renderable
// (in-main-RT path); false when the warp would clip and we must fall
// back to the skipWarp instant path.
bool DockFitCheckOpen(HWND mainHwnd, const D2D1_RECT_F& destClientRect) {
    RECT mc; GetClientRect(mainHwnd, &mc);
    return destClientRect.left   >= (float)mc.left   &&
           destClientRect.top    >= (float)mc.top    &&
           destClientRect.right  <= (float)mc.right  &&
           destClientRect.bottom <= (float)mc.bottom;
}

// Close-time fit: does the dock's CURRENT window rect (the close-source, after any
// user-driven move / resize) lie fully inside main's client area? Same predicate as
// DockFitCheckOpen, applied to the live dock rect — load-bearing per Q2 (never read a stale
// open-time stored rect).
bool DockFitCheckClose(HWND mainHwnd, HWND dockHwnd) {
    if (!mainHwnd || !dockHwnd) return false;
    RECT wr; GetWindowRect(dockHwnd, &wr);
    const D2D1_RECT_F clientRect = ScreenRectToClientD2D(mainHwnd, wr);
    return DockFitCheckOpen(mainHwnd, clientRect);
}

// Close-complete teardown — fires from the warp module when T reaches 0 (normal close),
// inside RequestClose under skipWarp=true, or inside ForceInactive (close-time fit-fail
// fallback). Body is the canonical close-ordering rule, now SPLIT between Start and
// Complete after the focus-blip fix:
//
//   Start (DockOnCloseStart, fires at warp begin):
//     S1. Pin dest rect / CaptureDockWarpBitmap / Invalidate main.
//     S2. EnableWindow(main, TRUE) — re-enable owner.
//     S3. SetActiveWindow(main)    — main owns focus BEFORE the dock
//                                    hides, so SW_HIDE doesn't trigger
//                                    a system focus reshuffle to the
//                                    next app behind. Pairs with the
//                                    dock-visible⇔main-disabled
//                                    invariant; see Start banner.
//     S4. ShowWindow(dock, SW_HIDE).
//
//   Complete (DockOnCloseComplete, fires at warp T=0 OR immediately
//   from ForceInactive):
//     C1. ReleaseDockContext     — D2D tear-down before DestroyWindow.
//     C2. DestroyWindow(dock)      — tear down.
//     C3. fire onClosed.
//
// SkipWarp (ForceInactive) collapses Start + Complete into one synchronous beat — both
// still fire in the right order; the focus blip never reproduces on that path because
// there's no T-stepping gap between dock hide and main re-enable. The fit-fail unwind at
// Editor_DockWindow_Open:1357-1363 also runs the full sequence atomically.
//
// PRE-SHAPED FALLBACK (do not build now): this body runs INSIDE main's BeginDraw scope when
// invoked via StepAnim's T=0 trigger from main.cpp. If the spot-check shows ANY close-time
// instability (flicker, re-entrancy weirdness, device errors), the escape hatch is to defer
// this body via PostMessage(mainHwnd, WM_USER+n, ...) — the recipient WndProc would run
// this teardown OUTSIDE the active BeginDraw. Currently the synchronous path works (mirrors
// how onCloseStart's CaptureDockWarpBitmap and the panel's CaptureWarpBitmap also run
// inside main's BeginDraw via the same StepAnim hook, and those have been clean in c1).
// Documented here so the next person finds the escape hatch immediately if a regression
// surfaces.
void DockOnCloseComplete() {
    HWND dock = s_dockHwnd;
    HWND main = s_mainHwnd;
    // Amendment A — TEARDOWN hook (renamed onClose → onClosed for timing
    // clarity). Snapshot via std::move so the WM_DESTROY defensive tail
    // sees s_desc.onClosed empty and bails (defensive single-fire in the
    // canonical path).
    auto cb   = std::move(s_desc.onClosed);

    s_warpBitmap.Reset();
    s_warpBitmapRT.Reset();
    s_dockIsWarpConsumer = false;

    // Focus-blip fix the canonical warp close path runs EnableWindow(main, TRUE) +
    // SetActiveWindow(main) at DockOnClose Start, BEFORE the dock hides — so main owns
    // focus during the ~300ms warp animation and Windows doesn't activate the next eligible
    // window in the meantime. But Editor_Warp_ForceInactive (skipWarp close path /
    // close-time fit-fail fallback) fires ONLY onCloseComplete, skipping onCloseStart — so
    // the re-enable would never run on that branch. Belt-and-suspenders: an idempotent
    // IsWindowEnabled-guarded re-enable HERE catches the ForceInactive path without
    // double-firing on the canonical warp path (Start already re-enabled; IsWindowEnabled
    // returns true; skip).
    if (main && !IsWindowEnabled(main)) {
        EnableWindow(main, TRUE);
        SetActiveWindow(main);
    }
    if (dock) {
        ReleaseDockContext();
        DestroyWindow(dock);
        // s_dockHwnd is cleared inside WM_DESTROY (single source of truth).
    }
    s_mainHwnd = nullptr;
    s_desc     = {};

    if (cb) cb();
}

// Open-start callback. Fires from Editor_Warp_Start. For the warp path
// (state Opening) we capture the dock's body into a bitmap on main's
// CompatibleRT so the next main frame paints it at the lerped rect. For
// the skipWarp path (state Open at callback time), nothing to do —
// onOpenComplete handles the immediate ShowWindow.
void DockOnOpenStart() {
    if (Editor_Warp_GetState() == WarpState::Opening) {
        CaptureDockWarpBitmap();
    }
    // skipWarp path: state == Open at this point; no capture needed.
}

// Open-complete callback. Fires from StepAnim at T=1 (warp path) or
// inside Editor_Warp_Start under skipWarp=true (instant path). Either
// way, show the dock + release the captured bitmap so live render
// takes over.
//
// HANDOFF ORDERING (load-bearing for warp path):
//   1. ShowWindow(dock, SW_SHOW)
//   2. UpdateWindow(dock)  — force synchronous first dock paint so the
//      transition is captured-bitmap → live-dock-pixels at the same z
//      position. Without UpdateWindow, the dock's first paint is
//      deferred to the next WM_PAINT pump and main's bitmap-release
//      would briefly expose the dock's empty area.
//   3. s_warpBitmap.Reset() / s_warpBitmapRT.Reset()
void DockOnOpenComplete() {
    if (s_dockHwnd) {
        ShowWindow(s_dockHwnd, SW_SHOW);
        UpdateWindow(s_dockHwnd);
    }
    s_warpBitmap.Reset();
    s_warpBitmapRT.Reset();
}

// Close-start callback. Fires from Editor_Warp_RequestClose. For the warp path (state
// Closing), execute the INVERTED close handoff:
//   1. Pin dest rect to the dock's CURRENT window rect (in main-client coords). User may
//      have moved / resized the dock since Open.
//   2. CaptureDockWarpBitmap — captures dock visual into main's CompatibleRT (sized to
//      current dock rect).
//   3. InvalidateRect(mainHwnd) + UpdateWindow(mainHwnd) — main paints synchronously WITH
//      the warp bitmap at T=1=destRect, covering the dock-position pixels. ⚠️ Side-effect:
//      this synchronous main paint ticks Editor_Warp_StepAnim via main.cpp, which
//      decrements T by one main-frame's dt (typically <16ms / warpCloseSec ≈ 5%). The first
//      warp frame paints at T ≈ 0.95 instead of 1.0 — a small visible mismatch from the
//      dock's exact position. Spot-check gate; mitigation if visible = skip the synchronous
//      UpdateWindow and accept the one-frame gap, OR defer ShowWindow(SW_HIDE) via
//      PostMessage.
//   4. ShowWindow(dock, SW_HIDE) — dock vanishes; main's painted bitmap remains at
//      destRect.
// For the skipWarp path (state Open at callback time), nothing to do — onCloseComplete
// handles destroy directly.
void DockOnCloseStart() {
    if (Editor_Warp_GetState() != WarpState::Closing) return;
    if (!s_dockHwnd || !s_mainHwnd) return;

    // 1. Pin dest to current dock rect (defeat-stale).
    RECT wr; GetWindowRect(s_dockHwnd, &wr);
    Editor_Warp_SetDestRect(ScreenRectToClientD2D(s_mainHwnd, wr));

    // 2. Capture under the pinned dest size.
    CaptureDockWarpBitmap();

    // 3. Force synchronous main paint at T=1 (or near-1).
    InvalidateRect(s_mainHwnd, nullptr, FALSE);
    UpdateWindow(s_mainHwnd);

    // 4. Re-enable + activate main BEFORE the dock hides — the focus-blip
    //    fix. The owner-modal pause runs from Open through warp Start;
    //    if we left EnableWindow(main, TRUE) at warp completion (DockOn
    //    CloseComplete fires at T=0, ~300ms later via StepAnim), then
    //    between SW_HIDE here and EnableWindow there, main is DISABLED
    //    and dock is HIDDEN — Windows cannot activate a disabled top-
    //    level window, so it activates the next eligible window (the
    //    app behind ours). User sees a ~300ms focus flash on that other
    //    app. Re-enabling + SetActiveWindow BEFORE the hide hands focus
    //    to main while the dock still exists, so SW_HIDE doesn't trigger
    //    a system focus reshuffle.
    //
    //    INVARIANT: dock visible ⇔ main disabled.
    //    Open path pairs ShowWindow(dock, SW_SHOW) (T=1, DockOnOpen
    //    Complete) with EnableWindow(main, FALSE) at Editor_DockWindow_
    //    Open (synchronous before Editor_Warp_Start). Close path now
    //    pairs ShowWindow(dock, SW_HIDE) (here, T from current value)
    //    with EnableWindow(main, TRUE) (here, immediately before SW_
    //    HIDE). If a future feature adds "abort the close warp and
    //    re-show the dock" (no such path exists today; Editor_Warp_
    //    RequestClose drops if state==Closing), it MUST re-disable main
    //    when re-showing the dock to preserve the invariant.
    EnableWindow(s_mainHwnd, TRUE);
    SetActiveWindow(s_mainHwnd);

    // 5. Hide dock — bitmap remains visible underneath.
    ShowWindow(s_dockHwnd, SW_HIDE);
}

WarpHandles DockWarpHandles() {
    WarpHandles h;
    h.onOpenStart              = [] { DockOnOpenStart();     };
    h.onOpenComplete           = [] { DockOnOpenComplete();  };
    h.onCloseStart             = [] { DockOnCloseStart();    };
    h.onCloseComplete          = [] { DockOnCloseComplete(); };
    h.reverseOnMidFlightClose  = true;   // smooth reverse
    return h;
}

// Tear-down for s_dockCtx. Idempotent. LOAD-BEARING ORDERING:
//   1) If s_dockCtx is the active context, repoint the globals at
//      g_renderMain FIRST — they must never linger pointing at an RT
//      we're about to release.
//   2) Release dynBrush (matched to rtHwnd's device).
//   3) Release rtHwnd.
//   4) Zero the struct members.
void ReleaseDockContext() {
    if (g_renderActive == &s_dockCtx) {
        SetActiveRenderContext(g_renderMain);
    }
    // release the dock context's per-RT asset bitmaps BEFORE its rtBase (the device the
    // bitmaps were uploaded to). Empty today (dock content rendering arrives at c2+);
    // load-bearing once dock-hosted surfaces start reading Render_LookupAssetBitmap, which
    // lazy-uploads into this map on first frame in dock context.
    ReleaseAssetBitmapsFor(s_dockCtx);
    // Per-context brush caches (text + gradient). Released here for the
    // same lifetime reason — cached brushes are bound to s_dockCtx.rtBase
    // and must release before that pointer drops. Empty today (no dock-
    // hosted gradient brushes route through MakeGradBrush yet); pair-by-
    // construction with the population path so future dock-content code
    // paths get cleanup for free.
    ReleaseBrushCachesFor(s_dockCtx);
    if (s_dockCtx.dynBrush) { s_dockCtx.dynBrush->Release(); s_dockCtx.dynBrush = nullptr; }
    if (s_dockCtx.rtHwnd)   { s_dockCtx.rtHwnd->Release();   s_dockCtx.rtHwnd   = nullptr; }
    s_dockCtx.rtBase = nullptr;
}

// Create the dock's D2D resources. Returns true on success, false on any
// failure (caller treats failure as open-failure → destroy the HWND).
bool CreateDockContext(HWND dockHwnd, int clientW, int clientH) {
    if (!g_factory) return false;
    ID2D1HwndRenderTarget* rt = nullptr;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
    props.dpiX = props.dpiY = 96.0f;   // one unit is one pixel, as in the main window
    if (FAILED(g_factory->CreateHwndRenderTarget(
            props,
            D2D1::HwndRenderTargetProperties(
                dockHwnd, D2D1::SizeU((UINT32)clientW, (UINT32)clientH)),
            &rt)) || !rt) {
        return false;
    }
    ID2D1SolidColorBrush* brush = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1.0f), &brush)) || !brush) {
        rt->Release();
        return false;
    }
    s_dockCtx.rtHwnd   = rt;
    s_dockCtx.rtBase   = rt;
    s_dockCtx.dynBrush = brush;
    return true;
}

bool EnsureClass() {
    if (s_classReg) return true;
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    // CS_DBLCLKS enables WM_NCLBUTTONDBLCLK on the HTCAPTION strip (the
    // double-click-titlebar-to-maximize gesture). Without it Windows treats the second
    // click as another WM_NCLBUTTONDOWN. Same flag main sets on the editor class at
    // main.cpp for the same reason.
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = DockWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kDockWndClass;
    if (RegisterClassExW(&wc) == 0 &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    s_classReg = true;
    return true;
}

// transient anim-timer lifecycle. The dock has no per-frame idle render today; fades are
// driven by a 16ms WM_TIMER while any of the six T values is mid-fade, killed at rest.
// Read-only consumption of g_animTime for dt — the dock NEVER ticks the clock (main's
// render path owns the tick at main.cpp).
void DockStartAnimTimerIfNeeded(HWND hwnd) {
    if (s_animTimerActive) return;
    s_lastAnimSample = g_animTime;     // R5: prevent first-tick dt snap
    SetTimer(hwnd, kDockAnimTimerId, 16, nullptr);
    s_animTimerActive = true;
}

void DockStopAnimTimer(HWND hwnd) {
    if (!s_animTimerActive) return;
    KillTimer(hwnd, kDockAnimTimerId);
    s_animTimerActive = false;
}

// Returns true iff every fade value sits within epsilon of its computed
// target. Used by the timer handler to detect rest and KillTimer.
bool DockAnimAtRest() {
    constexpr float kEps = 0.001f;
    for (int i = 0; i < 3; ++i) {
        const float hTarget = (s_hoverBtn == i) ? 1.0f : 0.0f;
        const float pTarget =
            ((int)s_pressedButton - 1 == i) ? 1.0f : 0.0f;
        if (fabsf(s_hoverT[i] - hTarget) > kEps) return false;
        if (fabsf(s_pressT[i] - pTarget) > kEps) return false;
    }
    const float gTarget = (s_hoverBtn != -1) ? 1.0f : 0.0f;
    if (fabsf(s_groupGlyphT - gTarget) > kEps) return false;
    // strip fades.
    for (int i = 0; i < 2; ++i) {
        const float hTarget = (s_hoverStripBtn == i) ? 1.0f : 0.0f;
        const float pTarget =
            ((int)s_pressedStripBtn == i) ? 1.0f : 0.0f;
        if (fabsf(s_stripHoverT[i] - hTarget) > kEps) return false;
        if (fabsf(s_stripPressT[i] - pTarget) > kEps) return false;
    }
    // EFFECT-LIVENESS amendment — content-effect liveness gate. While
    // the attached edited slide contains a time-varying effect
    // (breathing alpha today; Pulse / Glow reserved), the timer keeps
    // ticking even after chrome fades settle, so the dock keeps
    // invalidating each tick and the breathing alpha advances.
    // Without this, a None→Breathing commit would paint ONE frame
    // (via the popup callback's InvalidateDockIfHosted + the deferred-
    // reapply drain) and freeze — the breathing alpha stuck at
    // whatever g_animTime was at that paint. The kick at WM_PAINT
    // TAIL (above) starts the timer; this keeps it alive.
    if (Editor_ContentPanel_HasLiveTimeVaryingEffect()) return false;
    return true;
}

// paint helpers. Both called from WM_PAINT between BeginDraw and EndDraw; both consume the
// active RenderContext via g_dynBrush + g_rt + g_dw (all device-context-aware via the c1
// repoint). The historical c1 hard rule against GetCachedSolidBrush / MakeGradBrush /
// MakeAlphaRampBrush is DISSOLVED by the per-context brush-cache migration — those helpers
// now route through g_renderActive's caches and are safe in any context. The body still
// keeps to g_dynBrush + DrawXxx for simplicity, but adding a cached-brush call here is no
// longer a cross-device hazard.

void DrawDockTitlebarButtons(float clientW, const EditorTheme& th) {
    const DockCircleCenters c = ComputeDockCircleCenters((int)clientW);
    // Group-hover glyph alpha — eased so reveal feels paced, not abrupt.
    // All three glyphs share this multiplier; legibility is gated on
    // hovering ANY button in the group, not just the one whose glyph is
    // being drawn (macOS signature).
    const float gT = Editor_EaseOutCubic(s_groupGlyphT);

    // Per-circle paint shared body — variant via DockButton enum.
    auto paint = [&](DockButton btn, DockCircleCenter center) {
        const int idx = (int)btn - 1;
        const float hT = Editor_EaseOutCubic(s_hoverT[idx]);
        const float pT = Editor_EaseOutCubic(s_pressT[idx]);

        // Hover target bg color — close gets the spec'd red; others get
        // the neutral pill hover bg.
        const D2D1_COLOR_F hoverTarget = (btn == DockButton::Close)
            ? D2D1::ColorF(0.90f, 0.20f, 0.20f, 0.90f)
            : th.toolbarPillHoverBg;

        // Circle bounding box. PillButton at radius=kCircleRadius with a
        // square rect of side kCircleDiameter renders a perfect circle.
        const float halfD = (float)kCircleRadius;
        const D2D1_RECT_F rcF = {
            (float)center.cx - halfD, (float)center.cy - halfD,
            (float)center.cx + halfD, (float)center.cy + halfD };

        // PillButton SolidLerp — radius = circle radius (6) gives the
        // traffic-light shape. solidBase = th.toolbarPillBg so the
        // circles read at rest (muted, macOS-inactive feel) rather than
        // disappearing into the titlebar. SolidLerp uses g_dynBrush +
        // FillRoundedRectangle only — minimal and explicit. The c1-era
        // Gradient-variant prohibition is dissolved by construction:
        // MakeAlphaRampBrush now routes through the active context's
        // gradBrushCache, so dock paint's gradient brushes land in
        // s_dockCtx and release with the dock — no cross-device hazard.
        PillBackgroundSpec spec{};
        spec.rect             = rcF;
        spec.radius           = halfD;
        spec.variant          = PillVariant::SolidLerp;
        spec.zeroAlphaIdle    = false;
        spec.paintActiveStroke = false;
        spec.solidBase        = th.toolbarPillBg;
        spec.solidHoverTarget = hoverTarget;

        PillBackgroundState state{};
        state.hoverT     = hT;
        state.pressT     = pT;
        state.fade       = 1.0f;
        state.isActive   = false;
        state.isDisabled = false;

        Editor_PillButton_DrawBackground(spec, state, th);

        // Glyph paint. NO press dip — SolidLerp's BOOST darken already
        // signals press. Group-hover gate: glyph alpha multiplied by gT
        // so all three reveal in lockstep when any button is hovered.
        if (gT <= 0.0f) return;
        const float cx = (float)center.cx;
        const float cy = (float)center.cy;

        // Base glyph color: textPrimary over neutral hover fill (the
        // muted-but-legible macOS feel). Close lerps to white as ITS
        // hoverT rises — legibility on the red close-hover fill.
        D2D1_COLOR_F glyph = th.textPrimary;
        if (btn == DockButton::Close && hT > 0.0f) {
            const float k = hT;
            glyph.r = glyph.r + (1.0f - glyph.r) * k;
            glyph.g = glyph.g + (1.0f - glyph.g) * k;
            glyph.b = glyph.b + (1.0f - glyph.b) * k;
        }
        glyph.a *= gT;   // group-hover reveal
        g_dynBrush->SetColor(glyph);

        // Glyph extent 3.0 = ~6px figures inside the 12px circles.
        // EditorStroke::hairline (1.0) — thin (1.5) reads too heavy at
        // this glyph size; doc-comment why (this is an explicit choice,
        // not a defaulting). Both are foundation tokens.
        constexpr float kGlyphHalf = 3.0f;
        const float stroke = EditorStroke::hairline;
        switch (btn) {
            case DockButton::Minimize:
                // Horizontal bar centered, 6px wide.
                g_rt->DrawLine({cx - kGlyphHalf, cy},
                               {cx + kGlyphHalf, cy},
                               g_dynBrush, stroke);
                break;
            case DockButton::Maximize:
                if (DockIsAtWorkArea(s_dockHwnd, nullptr)) {
                    // Restore — offset double-rect (smaller, matches the
                    // ~6px figure size).
                    g_rt->DrawRectangle(
                        {cx - 3.0f, cy - 2.0f, cx + 2.0f, cy + 3.0f},
                        g_dynBrush, stroke);
                    g_rt->DrawRectangle(
                        {cx - 2.0f, cy - 3.0f, cx + 3.0f, cy + 2.0f},
                        g_dynBrush, stroke);
                } else {
                    // Maximize — single rect outline.
                    g_rt->DrawRectangle(
                        {cx - kGlyphHalf, cy - kGlyphHalf,
                         cx + kGlyphHalf, cy + kGlyphHalf},
                        g_dynBrush, stroke);
                }
                break;
            case DockButton::Close:
                Editor_DrawCloseGlyph({cx, cy}, kGlyphHalf, stroke);
                break;
            default:
                break;
        }
    };

    paint(DockButton::Minimize, c.minimize);
    paint(DockButton::Maximize, c.maximize);
    paint(DockButton::Close,    c.close);
}

void DrawDockTitlebarTitle(float clientW, const EditorTheme& th) {
    if (s_desc.title.empty() || !g_dw || !g_fmtInspectorVal) return;

    // SYMMETRIC CENTERING: title sits in a central band that mirrors the
    // button-group's right-edge reservation on the left side. This keeps
    // the title centered in the WINDOW even though only the right side
    // has buttons — the title's available band is clientW minus an equal
    // reservation on each side, and the title is then center-aligned
    // within that band.
    //
    // Reservation per side = kButtonGroupWidth + kCircleRightInset
    //                      = 52 + 12 = 64.
    const float reserve = (float)(kButtonGroupWidth + kCircleRightInset);
    const float maxW    = clientW - 2.0f * reserve;
    if (maxW <= 0.0f) return;

    IDWriteTextLayout* layout = nullptr;
    if (FAILED(g_dw->CreateTextLayout(
            s_desc.title.c_str(), (UINT32)s_desc.title.size(),
            g_fmtInspectorVal, maxW, EditorSize::titlebarHeight, &layout))
        || !layout)
    {
        return;
    }
    // Single-line, vertically + horizontally centered. Ellipsis trimming
    // via DWrite-native SetTrimming + CreateEllipsisTrimmingSign.
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    IDWriteInlineObject* sign = nullptr;
    if (SUCCEEDED(g_dw->CreateEllipsisTrimmingSign(layout, &sign)) && sign) {
        DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        layout->SetTrimming(&trim, sign);
        sign->Release();
    }

    g_dynBrush->SetColor(th.textPrimary);
    g_rt->DrawTextLayout({reserve, 0.0f}, layout, g_dynBrush);
    layout->Release();
}

// bottom-strip Cancel + OK pills.
//
// HARD RULE (c1) honored: PillButton SolidLerp variant — cache-safe (g_dynBrush +
// FillRoundedRectangle only); g_dynBrush + SetColor for labels; g_fmtPillCenter is
// device-independent. No GetCachedSolidBrush / MakeGradBrush / MakeAlphaRampBrush touches.
// The Gradient sibling variant is explicitly forbidden — never resolved here.
//
// A primary lerping toward a dark neutral hover would look wrong, but th.toolbarPillHoverBg
// is a WHITE-translucent {1,1,1,0.10} — it brightens both light and dark substrates
// correctly.
void DrawDockBottomStrip(float clientW, float clientH, const EditorTheme& th) {
    if (!EnsureStripLabelMetrics()) return;
    const DockStripRects r = ComputeDockStripRects((int)clientW, (int)clientH);

    auto paintPill = [&](StripButton btn, const D2D1_RECT_F& rc,
                          const wchar_t* label, float labelW)
    {
        const int idx = (int)btn;   // 0 = Cancel, 1 = OK
        const float hT = Editor_EaseOutCubic(s_stripHoverT[idx]);
        const float pT = Editor_EaseOutCubic(s_stripPressT[idx]);

        // Caller-side primary-vs-neutral solidBase selection — modal
        // parity (the SolidLerp primitive stays palette-neutral).
        const bool   isPrimary  = (btn == StripButton::OK);
        const D2D1_COLOR_F base = isPrimary ? th.primaryFill   : th.toolbarPillBg;
        const D2D1_COLOR_F txt  = isPrimary ? th.primaryText   : th.toolbarPillText;

        PillBackgroundSpec spec{};
        spec.rect              = rc;
        spec.radius            = kStripPillRad;
        spec.variant           = PillVariant::SolidLerp;
        spec.zeroAlphaIdle     = false;
        spec.paintActiveStroke = false;
        spec.solidBase         = base;
        spec.solidHoverTarget  = th.toolbarPillHoverBg;

        PillBackgroundState state{};
        state.hoverT     = hT;
        state.pressT     = pT;
        state.fade       = 1.0f;
        state.isActive   = false;
        state.isDisabled = false;

        Editor_PillButton_DrawBackground(spec, state, th);

        // Label — centered in the pill rect, +1px depression on press
        // (caller-side content positioning; modal parity). DrawTextW
        // through g_fmtPillCenter — device-independent format, c1-safe.
        const float depressY = kStripPressDepressPx * pT;
        const float lblW = labelW;
        const float pillW = rc.right - rc.left;
        const float lblX  = rc.left + (pillW - lblW) * 0.5f;
        const D2D1_RECT_F lblRect = {
            lblX,
            rc.top    + depressY,
            lblX + lblW,
            rc.bottom + depressY,
        };
        g_dynBrush->SetColor(txt);
        g_rt->DrawTextW(label, (UINT32)wcslen(label), g_fmtPillCenter,
                        lblRect, g_dynBrush);
        // FOCUS RING — intentionally omitted. The dock has no focus model
        // yet (no Tab traversal, no kbd-driven focus state). A ring will
        // arrive when real focus traversal lands; until then a static
        // ring would mislead (suggests focus is meaningful).
    };

    paintPill(StripButton::Cancel, r.cancel, L"Cancel",
              s_stripLabelMetrics.widthCancel);
    paintPill(StripButton::OK,     r.ok,     L"OK",
              s_stripLabelMetrics.widthOK);
}

// OK commit. onApply fires synchronously BEFORE Close so the content host can run any
// commit work from a live-dock context (state persist / validate / mutate). Close then runs
// through the canonical EnableWindow / activation / DestroyWindow ordering, fires onClose,
// and resets s_desc. Snapshot onApply first because Close clears s_desc.
void DockCommitOK() {
    auto applyCb = s_desc.onApply;   // copy, not move — onApply is safe to call
    if (applyCb && !applyCb()) return;   // not saved — keep the dock open
    Editor_DockWindow_Close();
}

// Center an LxW rect over the owner's window-rect, clamped to the nearest
// monitor's work area. Used for the dock's default 720x520 placement.
RECT ComputeCenteredOverOwner(HWND owner, int w, int h) {
    RECT or_ = {};
    GetWindowRect(owner, &or_);
    const int ox = (or_.left + or_.right)  / 2 - w / 2;
    const int oy = (or_.top  + or_.bottom) / 2 - h / 2;

    // Clamp to nearest-monitor work area so a centered dock can't land
    // entirely off-screen if the owner straddles a corner.
    HMONITOR mon = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    int x = ox, y = oy;
    if (GetMonitorInfoW(mon, &mi)) {
        if (x + w > mi.rcWork.right)  x = mi.rcWork.right  - w;
        if (y + h > mi.rcWork.bottom) y = mi.rcWork.bottom - h;
        if (x < mi.rcWork.left)       x = mi.rcWork.left;
        if (y < mi.rcWork.top)        y = mi.rcWork.top;
    }
    return RECT{ x, y, x + w, y + h };
}

} // namespace

// ─── Public API ───────────────────────────────────────────────────────────

void Editor_DockWindow_Open(HWND mainHwnd, const DockWindowDescriptor& desc) {
    // Drop-on-double-show — matches the modal / popup / picker /
    // content-panel convention.
    if (s_dockHwnd) return;

    // singleton-warp guards RETIRED. The panel-as-modal (the 3.5 c2 collision target) no
    // longer exists: content edit is now dock-hosted, and any future second dock-class
    // consumer (Preferences) won't conflict because `s_dockHwnd != nullptr` above already
    // drops-on-double-show. The warp-state guard from 3.5 c2 is also obsolete because the
    // warp module's singleton state only ever has the dock as consumer post-flip.

    // Load-bearing g_editorMode gate. The Ctrl+Shift+D keybind in main.cpp
    // checks too; this layer covers any future programmatic caller.
    if (g_editorMode != EditorMode::LayoutEdit) return;

    if (!mainHwnd) return;
    if (!EnsureClass()) return;

    s_mainHwnd = mainHwnd;
    s_desc     = desc;

    constexpr int kDefaultW = 720;
    // 720 shows the preview and a full text form without scrolling. A shorter
    // main window gets a shorter dock, so the open animation still fits inside.
    constexpr int kDefaultH = 720, kMinDefaultH = 520;
    RECT owner = {};
    GetClientRect(mainHwnd, &owner);
    const int defaultH = std::clamp((int)(owner.bottom - 2 * EditorSpacing::s24), kMinDefaultH, kDefaultH);

    // restore persisted geometry. First-run sentinel: dock.size==(0,0) → centered default
    // size (matches main.cpp: 800-802's editor-viewport sentinel pattern). Else: persisted
    // rect, clamped to the nearest monitor's work area so a stale value (monitor
    // disconnected, hand-edited settings.json, etc.) can't strand the dock off-screen.
    const bool isFirstRun =
        g_settings.dock.size.width  == 0 &&
        g_settings.dock.size.height == 0;
    RECT windowedRect;
    if (isFirstRun) {
        windowedRect = ComputeCenteredOverOwner(mainHwnd, kDefaultW, defaultH);
    } else {
        int wx = g_settings.dock.position.x;
        int wy = g_settings.dock.position.y;
        int ww = g_settings.dock.size.width;
        int wh = g_settings.dock.size.height;
        Editor_ClampPosToWorkArea(wx, wy, ww, wh);
        windowedRect = { wx, wy, wx + ww, wy + wh };
    }

    // The first user double-click then routes through the restore branch of
    // ToggleDockMaximize and lands at the persisted windowed rect — same as if maximize had
    // just been toggled in this session.
    //
    // Warp interaction: the dest is work area when maximized, which almost certainly fails
    // DockFitCheckOpen (work area > main client for any normal layout) → skipWarp engages
    // via the 3.5 c2 fallback path → instant open. Zero new code in the fit check; a
    // maximized dock is too large to warp meaningfully anyway.
    RECT screenRect;
    if (!isFirstRun && g_settings.dock.maximized) {
        s_dockPreMaxRect    = windowedRect;
        s_dockHasPreMaxRect = true;
        HMONITOR hMon = MonitorFromRect(&windowedRect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi)) {
            screenRect = mi.rcWork;
        } else {
            // Defensive: monitor lookup failed (no monitors? — vanishingly
            // rare). Open windowed at the clamped rect instead of crashing.
            screenRect = windowedRect;
        }
    } else {
        screenRect = windowedRect;
    }

    const D2D1_RECT_F destClientRect = ScreenRectToClientD2D(mainHwnd, screenRect);

    // fit check. The in-main-RT warp only works when dest fits inside main's client area
    // (warp visuals render into main's RT; geometry beyond main's client gets clipped). If
    // dest escapes, fall through to the skipWarp instant path. Doc-commented limitation
    // (overlay upgrade if escape-main-client warp ever needed).
    const bool fitsOpen = DockFitCheckOpen(mainHwnd, destClientRect);
    const bool skipWarp = desc.skipWarp || !fitsOpen;

    // CreateWindowExW returns with the dock HIDDEN (no WS_VISIBLE in style).
    //   1) Create dock HIDDEN
    //   2) CreateDockContext (dock's own HwndRT — for live render after handoff; the warp
    //      itself uses main's CompatibleRT)
    //   3) DwmSetWindowAttribute (rounded corners)
    //   4) EnableWindow(main, FALSE) — owner-modal pause; main keeps painting via
    //      WM_PAINT/WM_TIMER (3.1 cited at the .h:30-32) so the warp animation in main's RT
    //      keeps ticking.
    //   5) Editor_Warp_Start — fires DockOnOpenStart which captures the dock visual into a
    //      CompatibleRT bitmap on main's HwndRT. ShowWindow(dock, SW_SHOW) deferred to
    //      onOpenComplete (T=1 for warp path, immediately for skipWarp path).
    HWND dock = CreateWindowExW(
        0,
        kDockWndClass,
        s_desc.title.c_str(),
        WS_POPUP,
        screenRect.left, screenRect.top,
        screenRect.right - screenRect.left, screenRect.bottom - screenRect.top,
        mainHwnd,
        nullptr,
        GetModuleHandleW(nullptr),
        nullptr);
    if (!dock) {
        s_mainHwnd = nullptr;
        s_desc     = {};
        return;
    }
    s_dockHwnd = dock;

    // BUG 1 FIX (latent since 3.6b persistence; exposed by 3.8 c2 content).
    // Pass the ACTUAL window dims, not kDefaultW/H. Rationale:
    //   ShowWindow on a window CREATED at its current size fires NO
    //   WM_SIZE — the rect didn't change — so the RT-Resize hook at
    //   WM_SIZE never runs. If we create the HwndRT at the default
    //   720x520 but the window is at (say) 900x600 from persistence,
    //   D2D will stretch the 720x520 backbuffer to the 900x600 client
    //   on every WM_PAINT — visible as blurred / pixelated content
    //   (text shows worst; the empty Ctrl+Shift+D harness hid it
    //   because titlebar circles + footer pills are small + low
    //   contrast, easy to miss). The RT must be BORN at the real
    //   size; pass screenRect dims.
    const int createdW = screenRect.right  - screenRect.left;
    const int createdH = screenRect.bottom - screenRect.top;
    if (!CreateDockContext(dock, createdW, createdH)) {
        DestroyWindow(dock);
        s_mainHwnd = nullptr;
        s_desc     = {};
        return;
    }

    // initial corner preference. Persisted-maximized opens create the window directly at
    // work-area (screenRect = mi.rcWork via the branch); first-paint must already show
    // squared corners or the user sees a brief flash of rounded corners at the screen edge.
    // Windowed opens use rounded corners as the floating-panel chrome convention.
    const bool openingAtWorkArea =
        (!isFirstRun && g_settings.dock.maximized);
    DockApplyCornerPreference(dock, openingAtWorkArea);

    EnableWindow(mainHwnd, FALSE);

    // mark the dock as the active warp consumer BEFORE Start. DockOnOpenStart's
    // CaptureDockWarpBitmap calls RenderDockInto which reads s_dockHwnd via
    // DockIsAtWorkArea — the HWND exists by this point (just-created, hidden). The flag
    // drives Editor_Dock Window_RenderWarp's gate so the bitmap-blit path only fires for
    // this consumer.
    s_dockIsWarpConsumer = true;
    if (!Editor_Warp_Start(DockWarpHandles(),
                            desc.sourceRect, destClientRect, skipWarp))
    {
        // Defensive: warp Start refused (warp is non-Inactive). The
        // guards at top of this function should have caught this, but
        // if some path reaches here, unwind cleanly.
        s_dockIsWarpConsumer = false;
        ReleaseDockContext();
        EnableWindow(mainHwnd, TRUE);
        SetActiveWindow(mainHwnd);
        DestroyWindow(dock);
        s_mainHwnd = nullptr;
        s_desc     = {};
        return;
    }
    // Warp Start fired DockOnOpenStart synchronously above. For the
    // skipWarp path, it also fired DockOnOpenComplete back-to-back
    // (ShowWindow(dock, SW_SHOW) + UpdateWindow(dock)) — dock is live.
    // For the warp path, DockOnOpenComplete fires later from StepAnim
    // at T=1.
}

void Editor_DockWindow_Close() {
    // the close path routes through Editor_Warp_Request Close (normal reverse animation) OR
    // Editor_Warp_ForceInactive (close-time fit fail OR direct teardown). Either way the
    // teardown body fires from DockOnCloseComplete — the 3.1 close-ordering rule
    // (EnableWindow TRUE → SetActiveWindow → ReleaseContext → Destroy) is preserved
    // verbatim inside that callback.
    if (!s_dockHwnd) return;

    // Drop-on-double-close — Editor_Warp_RequestClose has its own
    // Inactive/Closing guards, but checking here too keeps state changes
    // localized to "first close request wins."
    const WarpState ws = Editor_Warp_GetState();
    if (ws == WarpState::Inactive || ws == WarpState::Closing) {
        // Either the warp module has already torn down (Inactive — dock's
        // own DockOnCloseComplete fired), or it's mid-close. Defensive
        // path: nothing to do.
        return;
    }

    // Amendment A — fire DECISION hook in INPUT context BEFORE
    // Editor_Warp_RequestClose. The content-host wires this to
    // ContentPanel_RollbackEdits, which calls ApplyFullLayoutPipeline +
    // Content_ResumeWorker — both safe HERE (we're inside a keyboard /
    // click / WM_CLOSE handler, NOT inside main's BeginDraw). Firing
    // these from StepAnim's onCloseComplete would re-enter the renderer
    // mid-frame. Rollback is idempotent (self-gates on s_dirty) so the
    // WM_DESTROY defensive tail's re-fire is safe.
    if (s_desc.onCloseDecision) s_desc.onCloseDecision();

    // Close-time fit check: did the user drag the dock past main's edge?
    // If so, the reverse warp would clip — fall back to ForceInactive
    // (skip animation; fire DockOnCloseComplete directly for clean
    // teardown).
    if (!DockFitCheckClose(s_mainHwnd, s_dockHwnd)) {
        Editor_Warp_ForceInactive();
        return;
    }

    Editor_Warp_RequestClose();
}

bool Editor_DockWindow_IsOpen() {
    return s_dockHwnd != nullptr;
}

HWND Editor_DockWindow_GetHwnd() {
    return s_dockHwnd;
}

// paint the warp bitmap at the lerped rect inside main's RT. Called from main.cpp:Render()
// AFTER Editor_ContentPanel_Render so the dock's warp z-orders above
// panel/picker/popup/modal (matches the floating-surface stacking rule). Self-no-ops unless
// the dock is the active warp consumer in Opening or Closing — same disambiguation idea as
// Editor_ContentPanel_Render's WarpState gates, plus the s_dockIsWarpConsumer flag (the
// singleton-warp / two-consumers fix).
//
// The bitmap was captured under MAIN's CompatibleRT in DockOnOpenStart / DockOnCloseStart,
// so DrawBitmap renders pixels that are already in main's device — no cross-device
// transfer.
void Editor_DockWindow_RenderWarp(float /*winW*/, float /*winH*/) {
    if (!s_dockIsWarpConsumer) return;
    const WarpState ws = Editor_Warp_GetState();
    if (ws != WarpState::Opening && ws != WarpState::Closing) return;
    if (!g_rt || !g_dynBrush) return;
    if (!s_warpBitmap) return;

    const float fade = Editor_EaseOutCubic(Editor_Warp_GetT());
    const D2D1_RECT_F srcRect = Editor_Warp_GetSourceRect();
    const D2D1_RECT_F dstRect = Editor_Warp_GetDestRect();
    const D2D1_RECT_F irect   = Editor_LerpRect(srcRect, dstRect, fade);

    // Drop shadow at the interpolated rect — matches the panel's warp shadow at
    // editor_content_panel.cpp for visual cohesion. The panel's kPanelCornerRadius (6.0f)
    // is panel-specific; the dock uses a slightly larger radius to match DWM's
    // rounded-corner look. No design-system token for this scale yet — file-local literal
    // until N>1 dock-style consumers materialize.
    constexpr float kDockWarpCornerRadius = 8.0f;
    DrawFloatingPanelShadow(irect, kDockWarpCornerRadius, fade);
    g_rt->DrawBitmap(s_warpBitmap.Get(), irect, fade,
                     D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

// ─── WndProc ──────────────────────────────────────────────────────────────
//
// Mirrors the borderless-popup defensive set the main WndProc installs at main.cpp — same
// return values, same rationale (suppress non-client paint + activation flash on a
// WS_POPUP-based top-level).

namespace {

LRESULT CALLBACK DockWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCCALCSIZE:
        // Borderless: client rect == window rect.
        if (wParam == TRUE) return 0;
        break;
    case WM_NCPAINT:
        // Suppress any system non-client paint (DWM/USER theme/DPI paths).
        return 0;
    case WM_NCACTIVATE:
        // Suppress the activation flash on focus transitions (same fix the main WndProc
        // applies at main.cpp).
        return TRUE;
    case WM_ERASEBKGND:
        // WM_PAINT clears via FillRect every paint, so the GDI background
        // erase would only briefly overwrite our pixels with system colors
        // — the classic flash source on borderless windows. Return non-zero
        // to claim "background is handled."
        return 1;
    case WM_NCHITTEST: {
        // Hit-test ordering:
        //   1. Button rects (HTCLIENT islands) ALWAYS WIN — including when at-work-area, so
        //      the corner-most button (close, at the top-right) claims the corner pixel for
        //      the Fitts'-law "corner-slam closes the maximized window" behavior the stock
        //      Windows titlebar provides.
        //   2. Edge resize zones — SKIPPED ENTIRELY when at-work-area (D2 amendment,). A
        //      maximized window has no edges to resize from, and crucially: skipping edges
        //      lets the top-right button rect claim the corner instead of HTTOPRIGHT.
        //   3. Titlebar non-button area → HTCAPTION (drag region). WM_NCLBUTTONDOWN below
        //      swallows HTCAPTION when at-work-area to suppress the drag-while-maximized
        //      loop.
        //   4. HTCLIENT otherwise.
        //
        // Edge classification (when not at-work-area) mirrors main.cpp: same
        // g_cfg.window.resizeBorder edge-margin token, same corner-priority ordering.
        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        RECT rc; GetWindowRect(hwnd, &rc);
        const int clientW = rc.right - rc.left;
        POINT ptClient = pt;
        ScreenToClient(hwnd, &ptClient);
        const bool inTitlebarBand =
            (ptClient.y >= 0 && ptClient.y < (int)EditorSize::titlebarHeight);

        // 1. Buttons first (HTCLIENT islands). At-work-area extends the
        //    close hit rect to the top-right corner — Fitts'-law corner-
        //    slam-closes-the-maximized-window behavior.
        const bool atWA = DockIsAtWorkArea(hwnd, nullptr);
        if (HitTestDockButton(ptClient.x, ptClient.y, clientW, atWA)
            != DockButton::None)
        {
            return HTCLIENT;
        }

        // 2. Edge / corner resize zones — only when NOT at-work-area.
        if (!atWA) {
            const int rb = g_cfg.window.resizeBorder;
            const bool inLeft   = pt.x >= rc.left   && pt.x <  rc.left  + rb;
            const bool inRight  = pt.x >= rc.right  - rb && pt.x <  rc.right;
            const bool inTop    = pt.y >= rc.top    && pt.y <  rc.top    + rb;
            const bool inBottom = pt.y >= rc.bottom - rb && pt.y <  rc.bottom;
            if (inTop    && inLeft)  return HTTOPLEFT;
            if (inTop    && inRight) return HTTOPRIGHT;
            if (inBottom && inLeft)  return HTBOTTOMLEFT;
            if (inBottom && inRight) return HTBOTTOMRIGHT;
            if (inLeft)              return HTLEFT;
            if (inRight)             return HTRIGHT;
            if (inTop)               return HTTOP;
            if (inBottom)            return HTBOTTOM;
        }

        // 3. Titlebar non-button area → drag region.
        if (inTitlebarBand) return HTCAPTION;

        // 4. Default body.
        return HTCLIENT;
    }
    case WM_NCLBUTTONDOWN: {
        // Edge / corner resize codes forward to SC_SIZE manually (we dropped
        // WS_THICKFRAME). Mirrors main.cpp for the eight resize codes. HTCAPTION drag is
        // owned by DefWindowProc's default handler when not at-work-area.
        WPARAM cmd = 0;
        if      (wParam == HTLEFT)        cmd = SC_SIZE | WMSZ_LEFT;
        else if (wParam == HTRIGHT)       cmd = SC_SIZE | WMSZ_RIGHT;
        else if (wParam == HTTOP)         cmd = SC_SIZE | WMSZ_TOP;
        else if (wParam == HTBOTTOM)      cmd = SC_SIZE | WMSZ_BOTTOM;
        else if (wParam == HTTOPLEFT)     cmd = SC_SIZE | WMSZ_TOPLEFT;
        else if (wParam == HTTOPRIGHT)    cmd = SC_SIZE | WMSZ_TOPRIGHT;
        else if (wParam == HTBOTTOMLEFT)  cmd = SC_SIZE | WMSZ_BOTTOMLEFT;
        else if (wParam == HTBOTTOMRIGHT) cmd = SC_SIZE | WMSZ_BOTTOMRIGHT;
        if (cmd) {
            SendMessageW(hwnd, WM_SYSCOMMAND, cmd, lParam);
            return 0;
        }
        // HTCAPTION-while-maximized drag-to-restore. CLOSES the 3.3a deferral comment that
        // lived at this exact site:
        //   "Drag-to-restore-under-cursor (port of main.cpp-...) is
        //    deferred to (pairs with persistence — both
        //    touch geometry state)."
        // The persistence half landed in 3.6b's WM_EXITSIZEMOVE handler, which absorbs the
        // post-drag-restore state automatically: when DefWindowProc's HTCAPTION drag loop
        // terminates, EXITSIZEMOVE reads the (now-windowed) rect and persists
        // position+size+ maximized=false. No new persistence write needed in this handler.
        //
        // Pattern (mirrors main.cpp):
        //   • DragDetect captures the mouse and returns TRUE only after the cursor moves
        //     past SM_CXDRAG / SM_CYDRAG. Pure click (no drag motion) returns FALSE → no-op
        //     (window stays maximized — matches every titlebar in the OS).
        //   • On TRUE: call the promoted Editor_RestoreFromMaximizedUnder Cursor (3.6a)
        //     with the ORIGINAL click position. Then synthesize a fresh WM_NCLBUTTONDOWN
        //     HTCAPTION at the CURRENT cursor pos so DefWindowProc's drag loop reads the
        //     restored rect on entry and tracks delta from there.
        //   • Static s_synthesizingDockMaxDragHandoff guard prevents the synthesized
        //     message from re-entering this same branch.
        //
        // Note (3.3a still-true rationale): swallowing WM_NCLBUTTONDOWN does NOT suppress
        // WM_NCLBUTTONDBLCLK — USER32 synthesizes the dblclk from the hit-code + CS_DBLCLKS
        // independently. Double-click-restore (the case below) continues to work in
        // parallel with this drag-to-restore path.
        static bool s_synthesizingDockMaxDragHandoff = false;
        if (wParam == HTCAPTION && s_dockHasPreMaxRect &&
            !s_synthesizingDockMaxDragHandoff &&
            DockIsAtWorkArea(hwnd, nullptr))
        {
            POINT clickPt = { (int)(short)LOWORD(lParam),
                              (int)(short)HIWORD(lParam) };
            if (DragDetect(hwnd, clickPt)) {
                // Pin the restore math to the ORIGINAL click position —
                // the cursor was guaranteed to be in the chrome strip
                // there (the hit-test said HTCAPTION). After ~4-5 px of
                // drag motion the current cursor may have wandered just
                // below the strip; using clickPt keeps the cursor
                // visually inside the chrome after restore.
                Editor_RestoreFromMaximizedUnderCursor(
                    hwnd, s_dockPreMaxRect, clickPt.x, clickPt.y);
                DockApplyCornerPreference(hwnd, /*atWorkArea*/ false);
                // Hand off: re-enter WM_NCLBUTTONDOWN at the cursor's
                // CURRENT position so DefWindowProc tracks drag delta
                // from there. DragDetect already released capture; the
                // ReleaseCapture call is belt-and-suspenders.
                POINT curPt; GetCursorPos(&curPt);
                s_synthesizingDockMaxDragHandoff = true;
                ReleaseCapture();
                SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION,
                             MAKELPARAM(curPt.x, curPt.y));
                s_synthesizingDockMaxDragHandoff = false;
            }
            // Drag handled above; pure click is a no-op. Either way
            // consume the original message so DefWindowProc does not
            // also start a drag against the (still-maximized) rect.
            return 0;
        }
        break;
    }
    case WM_NCLBUTTONDBLCLK:
        // Double-click titlebar → toggle work-area maximize. Both
        // directions: when not at-work-area it captures the pre-max rect
        // and snaps to work area; when at-work-area it restores the
        // captured rect. ToggleDockMaximize handles both.
        if (wParam == HTCAPTION) {
            ToggleDockMaximize(hwnd);
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        // Alt-Tab, a system dialog, etc. took the mouse mid-drag.
        if ((HWND)lParam != hwnd && Editor_ContentPanel_IsDragging()) {
            Editor_ContentPanel_CancelDrag();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDBLCLK:   // the second click of a fast pair is still a click
    case WM_LBUTTONDOWN: {
        // NC-button press arm (HTCLIENT islands). No SetCapture — leaving
        // the rect mid-press cancels naturally via WM_LBUTTONUP-outside.
        // 3.4: strip pills follow the same 3.3b posture (no SetCapture).
        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        RECT rc; GetClientRect(hwnd, &rc);
        // U3d — POPUP-FIRST gate. When a dock-hosted popup is active, forward clicks to its
        // handler with DOCK-CLIENT dims (NOT content-local). The popup module hit-tests
        // against its own panel rects in dock-client space — a click in dock-client outside
        // the panel(s) dismisses with cmd=0; a click inside arms / commits via the existing
        // item-hit machinery. Mirror of editor_input.cpp's main-side gate. POPUP-HOVER
        // STARVATION FIX (meta-pattern 7) — native popups self-paint via
        // UpdateLayeredWindow (driven from main's per-frame Editor_Popup_Render at
        // main.cpp); they do NOT need the invoker to invalidate. The pre-fix
        // InvalidateRect(dock) queued a WM_PAINT per mouse event, which kept main's
        // PeekMessage idle-render loop (main.cpp) starved — the `else { Render(hwnd); }`
        // branch never fires while the queue has pending messages, so popup hover froze
        // even though the popup was state-tracking correctly. Dock chrome doesn't react to
        // popup-gated input → nothing to repaint.
        if (Editor_Popup_IsActive()) {
            if (Editor_Popup_OnLButtonDown(hwnd, lParam,
                                            (float)(rc.right - rc.left),
                                            (float)(rc.bottom - rc.top)))
            {
                return 0;
            }
        }
        // U3c-2 — picker gate parallels the popup gate (same meta-pattern 7 contract:
        // native picker self-paints via ULW, invoker does NOT invalidate). EXCLUSIVITY
        // INVARIANT: popup-active and picker-active are mutually exclusive in practice —
        // both are floating-surface singletons with drop-on-double-show, and the only way
        // to spawn one is from the other's WndProc, which dismisses the originator. The
        // popup gate runs first; the picker gate runs only when popup is inactive.
        // Doc-comment-only invariant (no runtime assert — verified by code inspection).
        if (Editor_ColorPicker_IsActive()) {
            if (Editor_ColorPicker_OnLButtonDown(hwnd, lParam,
                                                  (float)(rc.right - rc.left),
                                                  (float)(rc.bottom - rc.top)))
            {
                return 0;
            }
        }
        const bool atWA = DockIsAtWorkArea(hwnd, nullptr);
        const DockButton b = HitTestDockButton(pt.x, pt.y, rc.right - rc.left, atWA);
        if (b != DockButton::None) {
            s_pressedButton = b;
            DockStartAnimTimerIfNeeded(hwnd);
            return 0;
        }
        const StripButton sb = HitTestStripButton(pt.x, pt.y,
                                                   rc.right - rc.left,
                                                   rc.bottom - rc.top);
        if (sb != StripButton::None) {
            s_pressedStripBtn = sb;
            DockStartAnimTimerIfNeeded(hwnd);
            return 0;
        }
        // content-area hit (between titlebar bottom and footer-strip top). Translate to
        // content-LOCAL coords by subtracting titlebarHeight + marginEdge from y AND
        // marginEdge Dock Relay B1 — viewport rect from chrome runtime. THREE-SITES → ONE:
        // the previously hand-summed margin/titlebar/footer math has been replaced by a
        // single RectByName call. Behavior unchanged: clicks outside the viewport fall
        // through to dock chrome / DefWindowProc.
        if (Editor_ContentPanel_IsAttached() &&
            Editor_DockWindow_HasLayoutCache())
        {
            const D2D1_RECT_F vp = Editor_DockWindow_GetContentViewportRect();
            if ((float)pt.x >= vp.left  && (float)pt.x < vp.right &&
                (float)pt.y >= vp.top   && (float)pt.y < vp.bottom)
            {
                const int contentW = (int)(vp.right  - vp.left);
                const int contentH = (int)(vp.bottom - vp.top);
                const LPARAM contentLP = MAKELPARAM(pt.x - (int)vp.left,
                                                     pt.y - (int)vp.top);
                if (Editor_ContentPanel_OnLButtonDown(hwnd, contentLP,
                                                        (float)contentW,
                                                        (float)contentH))
                {
                    // hold capture across a chip drag so moves keep arriving even when the
                    // cursor leaves the content viewport.
                    if (Editor_ContentPanel_IsDragging()) SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
        }
        break;
    }
    case WM_MOUSEMOVE: {
        // Hit-track for hover fades. NC button rects + strip pill rects;
        // any region outside both clears the corresponding hover index to
        // -1. The two hit-tests run in sequence (NC first, strip second);
        // they cover disjoint client bands so only one can match per
        // event, but updating both indices keeps state consistent if a
        // future change introduces overlap.
        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        RECT rc; GetClientRect(hwnd, &rc);
        // U3d — POPUP-FIRST gate. Hover/focus tracking inside the popup (arrow-nav
        // effective via mouse-hover, scrollbar drag) needs mouse-move events in dock-client
        // coords. Mirror of editor_input.cpp's popup gate. POPUP-HOVER STARVATION FIX — see
        // WM_LBUTTONDOWN site above for the rule. WM_MOUSEMOVE was the worst offender:
        // fires per pixel of cursor motion (~125-1000 Hz from real mouse hardware), and the
        // pre-fix InvalidateRect flooded the queue → main's PeekMessage loop never returned
        // FALSE → Render starved → Editor_Popup_Render never called → popup hover frozen.
        // The popup module already tracks s_hoverIdx changes; main's next frame (now
        // reachable) renders the fresh state.
        if (Editor_Popup_IsActive()) {
            if (Editor_Popup_OnMouseMove(hwnd, lParam,
                                          (float)(rc.right - rc.left),
                                          (float)(rc.bottom - rc.top)))
            {
                return 0;
            }
        }
        // U3c-2 — picker gate (parallel to popup; same exclusivity).
        if (Editor_ColorPicker_IsActive()) {
            if (Editor_ColorPicker_OnMouseMove(hwnd, lParam,
                                                (float)(rc.right - rc.left),
                                                (float)(rc.bottom - rc.top)))
            {
                return 0;
            }
        }
        const bool atWA = DockIsAtWorkArea(hwnd, nullptr);
        const DockButton b = HitTestDockButton(pt.x, pt.y, rc.right - rc.left, atWA);
        const int newHover = (b == DockButton::None) ? -1 : ((int)b - 1);
        const StripButton sb = HitTestStripButton(pt.x, pt.y,
                                                   rc.right - rc.left,
                                                   rc.bottom - rc.top);
        const int newHoverStrip = (int)sb;   // -1 / 0 / 1
        bool changed = false;
        if (newHover != s_hoverBtn) {
            s_hoverBtn = newHover;
            changed = true;
        }
        if (newHoverStrip != s_hoverStripBtn) {
            s_hoverStripBtn = newHoverStrip;
            changed = true;
        }
        if (changed) DockStartAnimTimerIfNeeded(hwnd);
        // Arm WM_MOUSELEAVE once per cursor-re-entry into the dock client
        // area so we can clear hover state when the cursor leaves.
        if (!s_mouseTracking) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            s_mouseTracking = true;
        }
        // Dock Relay B1 — viewport rect from chrome runtime (THREE-SITES → ONE).
        if (Editor_ContentPanel_IsAttached() &&
            Editor_DockWindow_HasLayoutCache())
        {
            const D2D1_RECT_F vp = Editor_DockWindow_GetContentViewportRect();
            const bool dragging = Editor_ContentPanel_IsDragging();
            const bool inVp = ((float)pt.x >= vp.left && (float)pt.x < vp.right &&
                               (float)pt.y >= vp.top  && (float)pt.y < vp.bottom);
            // During a chip drag, forward moves even outside the viewport (we hold
            // capture) so the ghost + drop slot track the whole gesture.
            if (dragging || inVp)
            {
                const int contentW = (int)(vp.right  - vp.left);
                const int contentH = (int)(vp.bottom - vp.top);
                const LPARAM contentLP = MAKELPARAM(pt.x - (int)vp.left,
                                                     pt.y - (int)vp.top);
                if (Editor_ContentPanel_OnMouseMove(hwnd, contentLP,
                                                      (float)contentW,
                                                      (float)contentH))
                {
                    InvalidateRect(hwnd, nullptr, FALSE);   // live drag feedback
                }
            }
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        // Cursor left the dock client area — clear NC + strip hover; arm-
        // once flag resets so the next WM_MOUSEMOVE re-arms TrackMouseEvent.
        s_mouseTracking = false;
        if (s_hoverBtn != -1 || s_hoverStripBtn != -1) {
            s_hoverBtn      = -1;
            s_hoverStripBtn = -1;
            DockStartAnimTimerIfNeeded(hwnd);
        }
        return 0;
    case WM_TIMER: {
        if (wParam != kDockAnimTimerId) break;
        // Read-only g_animTime sampling for dt — main's render path is the only ticker
        // (main.cpp). dt is the wall-clock interval since the last tick; first tick uses
        // s_lastAnimSample initialized at SetTimer time so dt is bounded (R5).
        const float dt = (float)(g_animTime - s_lastAnimSample);
        s_lastAnimSample = g_animTime;
        for (int i = 0; i < 3; ++i) {
            const float hTarget = (s_hoverBtn == i) ? 1.0f : 0.0f;
            const float pTarget =
                ((int)s_pressedButton - 1 == i) ? 1.0f : 0.0f;
            s_hoverT[i] = Editor_StepFade(s_hoverT[i], hTarget, dt,
                                          EditorTiming::hoverFadeSec);
            s_pressT[i] = Editor_StepFade(s_pressT[i], pTarget, dt,
                                          EditorTiming::pressFadeSec);
        }
        // Group-hover glyph reveal — target 1 while any button hovered.
        const float gTarget = (s_hoverBtn != -1) ? 1.0f : 0.0f;
        s_groupGlyphT = Editor_StepFade(s_groupGlyphT, gTarget, dt,
                                        EditorTiming::hoverFadeSec);
        // strip pill fades. Cancel = idx 0, OK = idx 1.
        for (int i = 0; i < 2; ++i) {
            const float hTarget = (s_hoverStripBtn == i) ? 1.0f : 0.0f;
            const float pTarget =
                ((int)s_pressedStripBtn == i) ? 1.0f : 0.0f;
            s_stripHoverT[i] = Editor_StepFade(s_stripHoverT[i], hTarget, dt,
                                               EditorTiming::hoverFadeSec);
            s_stripPressT[i] = Editor_StepFade(s_stripPressT[i], pTarget, dt,
                                               EditorTiming::pressFadeSec);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        if (DockAnimAtRest()) {
            DockStopAnimTimer(hwnd);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        // NC-button + strip-pill commit: up-in-same-rect-as-down → action;
        // up-outside → cancel. The two paths are mutually exclusive in
        // practice (only one can be armed at a time — disjoint hit-test
        // bands), but the check order tolerates either.
        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        RECT rc; GetClientRect(hwnd, &rc);
        const int clientW = rc.right  - rc.left;
        const int clientH = rc.bottom - rc.top;
        // U3d — POPUP-FIRST gate. The popup module's WM_LBUTTONUP path commits item picks
        // (the click DOWN-UP pair on a focusable row). Mirror of editor_input.cpp.
        // POPUP-HOVER STARVATION FIX — see WM_LBUTTONDOWN site above. A successful
        // LBUTTONUP that commits an item routes through FireChoice → onChoice callback →
        // RequestDeferredReapply + InvalidateDockIfHosted (already in place). The
        // mouse-event invalidate here was redundant. A click-outside dismissal routes
        // through StartDismissTween → eventual onCancel which also calls
        // InvalidateDockIfHosted. Either way the dock gets invalidated through the SEMANTIC
        // path, not the mouse path.
        if (Editor_Popup_IsActive()) {
            if (Editor_Popup_OnLButtonUp(hwnd, lParam,
                                          (float)clientW, (float)clientH))
            {
                return 0;
            }
        }
        // U3c-2 — picker gate (parallel to popup; same exclusivity).
        if (Editor_ColorPicker_IsActive()) {
            if (Editor_ColorPicker_OnLButtonUp(hwnd, lParam,
                                                (float)clientW, (float)clientH))
            {
                return 0;
            }
        }

        if (s_pressedButton != DockButton::None) {
            const bool atWA = DockIsAtWorkArea(hwnd, nullptr);
            const DockButton b = HitTestDockButton(pt.x, pt.y, clientW, atWA);
            const DockButton armed = s_pressedButton;
            s_pressedButton = DockButton::None;
            if (b != armed) return 0;
            switch (armed) {
                case DockButton::Close:
                    Editor_DockWindow_Close();
                    return 0;
                case DockButton::Maximize:
                    ToggleDockMaximize(hwnd);
                    return 0;
                case DockButton::Minimize:
                    // Minimize THE APP per the locked decision: minimize main, owned dock
                    // auto-hides with the owner; restoring main from taskbar brings both
                    // back. D4 verification at spot-check confirms focus lands on the dock
                    // post-restore (main is still disabled, so Win32 should skip past it).
                    // If red, the shaped WM_ACTIVATE forwarder in main becomes a follow-up.
                    if (s_mainHwnd) ShowWindow(s_mainHwnd, SW_MINIMIZE);
                    return 0;
                default:
                    break;
            }
            return 0;
        }
        if (s_pressedStripBtn != StripButton::None) {
            const StripButton sb = HitTestStripButton(pt.x, pt.y,
                                                      clientW, clientH);
            const StripButton armed = s_pressedStripBtn;
            s_pressedStripBtn = StripButton::None;
            if (sb != armed) return 0;
            // ARMED ACTION: Cancel just closes; OK runs the apply hook
            // then closes (DockCommitOK).
            if (armed == StripButton::Cancel) {
                Editor_DockWindow_Close();
            } else if (armed == StripButton::OK) {
                DockCommitOK();
            }
            return 0;
        }
        // Dock Relay B1 — viewport rect from chrome runtime (THREE-SITES → ONE).
        if (Editor_ContentPanel_IsAttached() &&
            Editor_DockWindow_HasLayoutCache())
        {
            const D2D1_RECT_F vp = Editor_DockWindow_GetContentViewportRect();
            const bool dragging = Editor_ContentPanel_IsDragging();
            const bool inVp = ((float)pt.x >= vp.left && (float)pt.x < vp.right &&
                               (float)pt.y >= vp.top  && (float)pt.y < vp.bottom);
            // Forward the up even when it lands outside the viewport so a drag
            // still commits. Capture is released after the panel has finished:
            // losing it earlier would look like an interrupted drag.
            if (dragging || inVp)
            {
                const int contentW = (int)(vp.right  - vp.left);
                const int contentH = (int)(vp.bottom - vp.top);
                const LPARAM contentLP = MAKELPARAM(pt.x - (int)vp.left,
                                                     pt.y - (int)vp.top);
                const bool consumed = Editor_ContentPanel_OnLButtonUp(
                    hwnd, contentLP, (float)contentW, (float)contentH);
                if (GetCapture() == hwnd) ReleaseCapture();
                if (consumed)
                {
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
        }
        break;
    }
    case WM_GETMINMAXINFO: {
        // Token-derived minimum track size:
        //   minWidth  = 2 * (buttonGroupWidth + circleRightInset)
        //                + 4 * gapStandard
        //             = 2 * (52 + 12) + 48
        //             = 128 + 48 = 176 (rounded; actual arithmetic below).
        // The 2× factor mirrors the button-group reservation on the LEFT side so the
        // centered title stays symmetric. The 4*gapStandard is a sane title remnant —
        // enough for "Glazeline — Dock" or its ellipsis. minHeight stays at 88 (titlebar +
        // 48 body). Tight by design; 3.4 (body slice) revisits.
        MINMAXINFO* mmi = (MINMAXINFO*)lParam;
        mmi->ptMinTrackSize.x = 2 * (kButtonGroupWidth + kCircleRightInset)
                                + 4 * (int)EditorSemantic::gapStandard;
        mmi->ptMinTrackSize.y = (int)EditorSize::titlebarHeight +
                                4 * (int)EditorSemantic::gapStandard;
        return 0;
    }
    case WM_PAINT: {
        // composed titlebar paint via the dock's own RenderContext. Paint order
        // (post-amendment):
        //   1. Clear to unified surface #09090B (covers body + titlebar as one flat
        //      region).
        //   2. Three traffic-light circles + glyphs (DrawDockTitlebar Buttons) + centered
        //      title (DrawDockTitlebarTitle).
        // No separate titlebar fill, no boundary hairline — spec's glassPanel +
        // floatingPanelEdge titlebar elements are retired in this slice.
        //
        // c1 hard rule (HISTORICAL — dissolved by the per-context brush cache migration on
        // used to forbid GetCachedSolidBrush / MakeGradBrush / MakeAlphaRampBrush in dock
        // paint because the caches were main-context-only. The caches are now
        // per-RenderContext (textBrushCache + gradBrushCache + gradBrushCacheOrder are
        // s_dockCtx members), helpers route through g_renderActive — dock paint that calls
        // these helpers populates s_dockCtx's caches and releases them via
        // ReleaseBrushCachesFor on dock close. The body below still uses g_dynBrush +
        // DrawXxx for simplicity and clarity; future dock surfaces that want gradient
        // brushes can use them without the cross-device hazard.
        //
        // Defensive: a paint before CreateDockContext (or after ReleaseDockContext but
        // before WM_DESTROY) would land here with s_dockCtx.rtBase null. ValidateRect +
        // bail so the system doesn't redispatch.
        if (!s_dockCtx.rtBase) {
            RECT r; GetClientRect(hwnd, &r);
            if (!CreateDockContext(hwnd, r.right, r.bottom)) { ValidateRect(hwnd, nullptr); return 0; }
        }
        RECT rc; GetClientRect(hwnd, &rc);
        const float clientW = (float)(rc.right - rc.left);

        // UNIFIED SURFACE. kDockSurface is zinc-950 #09090B (distinct from
        // canvasBg's neutral-950 #0A0A0A; slight blue tint reads as "cooler surface"
        // against the neutral-toned content). No existing theme token matches this value;
        // canvasBg is the closest neighbor at #0A0A0A (editor_ theme.cpp). Promote to an
        // EditorTheme token if N grows past dock-only.

        // EFFECT-LIVENESS amendment — Pin 1 drain (sibling of the dock-close drain
        // post-EndDraw below). Runs at WM_PAINT HEAD, BEFORE BeginDraw — popup callbacks
        // (animation-chip preview / commit / cancel) queue a g_contentZones → g_zones
        // bridge by setting s_deferredReapply; the consumer calls ReapplyContent (safe
        // outside BeginDraw). The invalidate-triggered paint that follows reads fresh
        // g_zones via FindZoneById → s_zoneSnapshot at editor_content_panel.cpp — no need
        // to bump invalidate here, the paint already consumes the work. Return ignored; the
        // paint proceeds either way.
        (void)Editor_ContentPanel_ConsumeDeferredReapply();

        // RenderContext nesting per render_d2d.h contract (b): save
        // g_renderActive and restore THAT (never hardcode g_renderMain).
        RenderContext* prev = g_renderActive;
        SetActiveRenderContext(s_dockCtx);
        g_rt->BeginDraw();

        // paint body extracted to RenderDockInto so the warp capture under MAIN's
        // CompatibleRT shares the same code path. Doc-commented at the helper.
        const float clientH = (float)(rc.bottom - rc.top);
        RenderDockInto(clientW, clientH);

        HRESULT hr = g_rt->EndDraw();
        SetActiveRenderContext(*prev);

        // BUG-4 AMENDMENT — Pin 1 drain. After the dock's EndDraw (which closed the active
        // BeginDraw scope), drain the content panel's deferred-dock-close flag. RenderInto
        // can set it from inside the dock's body paint when the attached zone vanishes
        // mid-edit; firing Editor_DockWindow_Close from inside BeginDraw would re-enter
        // ApplyFullLayoutPipeline → corrupt bitmap → crash. Drain OUTSIDE BeginDraw makes
        // it safe. The mirror site in main.cpp Render covers the case where the queued
        // deferred close came from the warp-capture path.
        if (Editor_ContentPanel_ConsumeDeferredDockClose()) {
            Editor_DockWindow_Close();
            return 0;
        }

        // EFFECT-LIVENESS amendment — animation-timer kick. The dock has
        // no per-frame idle render; the existing 16ms WM_TIMER lives only
        // for traffic-light hover/press fades (DockAnimAtRest at :937
        // gates KillTimer on chrome rest). A time-varying content effect
        // (breathing alpha) needs continuous frames or it freezes one
        // tick in. So:
        //   1. DockAnimAtRest is extended to return false while a live
        //      time-varying effect exists — once running, the timer
        //      stays alive past chrome rest. (See :937.)
        //   2. Here at WM_PAINT TAIL we KICK the timer when the
        //      predicate turns true. A stopped timer doesn't restart
        //      itself; if the predicate flips true between two paints
        //      with chrome already at rest (the typical case for a
        //      None→Breathing commit), nothing else would start it.
        //      DockStartAnimTimerIfNeeded is idempotent (gated by
        //      s_animTimerActive), so calling it on every paint where
        //      the predicate is true is cheap.
        if (Editor_ContentPanel_HasLiveTimeVaryingEffect()) {
            DockStartAnimTimerIfNeeded(hwnd);
        }

        if (hr == D2DERR_RECREATE_TARGET) {
            // Device lost: rebuild this window's target and keep the edit open.
            ReleaseDockContext();
            CreateDockContext(hwnd, rc.right, rc.bottom);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        ValidateRect(hwnd, nullptr);
        return 0;
    }
    case WM_ENTERSIZEMOVE:
    case WM_MOVE:
        // U3d — dismiss any active dock-hosted popup when the dock starts to move/resize OR
        // programmatically moves (e.g., ToggleDockMaximize fires WM_MOVE via SetWindowPos).
        // The popup's screen position is anchored at show time to a dock-client rect;
        // without dismiss the popup floats orphaned at its stale screen coord while the
        // dock slides under it. DismissImmediate fires onCancel (live-preview callers
        // revert the staged candidate). Programmatic moves intend dismissal too — the
        // maximize toggle changes the canvas of anchored work, so a stale popup is wrong
        // regardless.
        if (Editor_Popup_IsActive()) {
            Editor_Popup_DismissImmediate();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        // U3c-2 — picker dismiss-on-move/resize (mirror of popup above; same
        // anchored-to-dock-client rationale).
        if (Editor_ColorPicker_IsActive()) {
            Editor_ColorPicker_DismissImmediate();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;
    case WM_MOUSEWHEEL: {
        // U3d — forward to popup for list-scroll when active. WM_MOUSEWHEEL's lParam is
        // SCREEN coords (OS convention); the popup's handler already expects this and
        // ScreenToClient-converts internally (mirrors editor_input.cpp's main-side
        // handler). Defer to default when popup is not active (dock doesn't scroll body
        // content via wheel today; content keyboard navigation covers it). POPUP-HOVER
        // STARVATION FIX — see WM_LBUTTONDOWN site above. Wheel events alter popup scroll
        // position (s_scrollY); the popup module's render reads that on the next main
        // frame. No dock-side visual to update.
        if (Editor_Popup_IsActive()) {
            Editor_Popup_OnMouseWheel(hwnd, wParam, lParam);
            return 0;
        }
        // U3c-2 — picker gate. Picker today has no scroll content, but the gate is mounted
        // for parallel with popup. Picker's OnMouseWheel forwarder doesn't exist — picker
        // has no scrollable surface (no palette overflow, no nested table). Just absorb so
        // the dock body doesn't process the wheel.
        if (Editor_ColorPicker_IsActive()) {
            return 0;
        }
        // content panel scrolls its column on the wheel.
        if (Editor_ContentPanel_IsAttached()) {
            if (Editor_ContentPanel_OnMouseWheel(hwnd, wParam)) {
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        break;
    }
    case WM_EXITSIZEMOVE: {
        // persist dock geometry after a drag/resize. Mirrors main.cpp for the editor
        // viewport persistence shape.
        //
        // PINNED INVARIANT — dock.position/size ALWAYS hold the WINDOWED rect (see
        // DockSettings doc-comment in config_parse.h). Reached from sizemove only:
        //   • Pre-3.6c: edges dead at-work-area + HTCAPTION-while-maximized swallowed → no
        //     sizemove can start while maximized → atWA branch unreachable except via the
        //     degenerate case below.
        //   • Post-3.6c (drag-to-restore): a drag from the maximized chrome un-maximizes
        //     the window mid-drag (the drag's first SetWindowPos in
        //     Editor_RestoreFromMaximizedUnder Cursor moves the window OFF the work-area
        //     rect). By the time WM_EXITSIZEMOVE fires the dock is windowed; atWA reads
        //     false; the windowed branch writes the restored rect + maximized=false.
        //
        // Degenerate case (accepted, doc-commented): user manually pixel-perfect-resizes a
        // windowed dock to land EXACTLY at work-area dimensions. atWA reads true without a
        // prior toggle. Handler flips maximized=true while leaving position/size untouched
        // (invariant preserved). Dock then behaves as maximized; s_dockPreMaxRect carries
        // whatever was last seeded (or none, if first-ever interaction). Recoverable:
        // drag-restore or windowed-resize reestablishes a useful pre-max rect. Vanishingly
        // rare in practice.
        RECT wr; GetWindowRect(hwnd, &wr);
        const bool atWA = DockIsAtWorkArea(hwnd, nullptr);
        if (!atWA) {
            g_settings.dock.position.x  = wr.left;
            g_settings.dock.position.y  = wr.top;
            g_settings.dock.size.width  = wr.right  - wr.left;
            g_settings.dock.size.height = wr.bottom - wr.top;
            g_settings.dock.maximized   = false;
        } else {
            // Degenerate path — flag-only update (invariant: never
            // overwrite position/size with at-WA dimensions).
            g_settings.dock.maximized = true;
        }
        DockApplyCornerPreference(hwnd, atWA);
        SaveUserSettings(g_settingsPath.c_str(), g_settings);
        return 0;
    }
    case WM_SIZE: {
        // Mirrors main.cpp. The invalidate forces a repaint at the new size so the dock
        // body tracks the drag (without it, the resized HwndRT shows stale content until
        // the next external invalidation source).
        if (s_dockCtx.rtHwnd) {
            s_dockCtx.rtHwnd->Resize(
                D2D1::SizeU((UINT32)LOWORD(lParam), (UINT32)HIWORD(lParam)));
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_KEYDOWN:
        // Amendment B — KEY ORDER load-bearing. Handle dock semantics (Esc/Enter) FIRST,
        // THEN forward remaining keys to content edit. Reversed order would let content's
        // unbound-key swallow (returns true for everything not arrows / Bksp / Del /
        // Ctrl-Z|Y) shadow Esc and Enter, breaking the dock's commit/cancel surface.
        //
        // U3d AMENDMENT — POPUP-FIRST gate BEFORE Amendment B. When a dock-hosted popup is
        // active, Esc/Enter mean popup-cancel and popup-commit, NOT dock-cancel and
        // content-OK. Forwarding them to dock-semantic handling would close the dock
        // instead of dismissing the popup (Esc) or commit the content edit instead of
        // picking the focused item (Enter). The popup module's OnKeyDown handles arrows /
        // Esc / Enter / Page* / etc. for all popup states (main panel + submenu); we route
        // the entire key event there when the popup is active. On popup teardown (next
        // keypress lands here without the popup gate matching), Amendment B semantics
        // resume.
        if (Editor_Popup_IsActive()) {
            if (Editor_Popup_OnKeyDown(hwnd, wParam)) return 0;
            // Popup module didn't consume — fall through. (Today it
            // consumes nearly every key; defensive fall-through is for
            // future popups that explicitly opt out.)
        }
        // U3c-2 — picker gate (parallel to popup). VK_ESCAPE also routes through the
        // picker's onCancel-firing dismiss path before the dock's Esc →
        // Editor_DockWindow_Close.
        if (Editor_ColorPicker_IsActive()) {
            if (Editor_ColorPicker_OnKeyDown(hwnd, wParam)) return 0;
        }
        //
        // Esc = Cancel semantics (close without onApply). Enter = OK
        // semantics (3.4 — runs onApply if set, then closes through the
        // canonical Close path).
        if (wParam == VK_ESCAPE) {
            Editor_DockWindow_Close();
            return 0;
        }
        if (wParam == VK_RETURN) {
            DockCommitOK();
            return 0;
        }
        // forward content-edit keys (arrows / Bksp / Del / Ctrl+Z|Y). Content panel
        // swallows unbound keys by design — by this point Esc/Enter are already claimed, so
        // the swallow is correct. Gate on attachment so the unattached harness path
        // (Ctrl+Shift+D) falls through to DefWindowProc.
        //
        // BUG 2 FIX — EVENT-DRIVEN REPAINT RULE: the dock's WM_PAINT is invalidate-driven
        // (no continuous render loop, unlike main's pre-c2 surface which the panel relied
        // on). Every content mutation path here must request its own repaint, or typed /
        // navigated / undone edits stay invisible until some other event invalidates (a
        // click consumed at WM_LBUTTONDOWN, a resize, the anim timer). Doc-commented at
        // both WM_KEYDOWN and WM_CHAR sites; same rule applies to any future
        // content-forward case added here.
        if (Editor_ContentPanel_IsAttached() &&
            Editor_ContentPanel_OnKeyDown(hwnd, wParam))
        {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        break;
    case WM_CHAR:
        // forward text input to content edit when attached. Filter on attachment so
        // unattached harness path no-ops. BUG 2 FIX — see WM_KEYDOWN above for the
        // event-driven repaint rule. Typed chars are the most visible failure mode (each
        // keystroke is silently lost-to-redraw until any other event invalidates) so the
        // fix is the same shape: invalidate on consume.
        //
        // U3c-2 oversight pickup — picker gate parallels the WM_KEYDOWN gate above. Without
        // this, hex-digit typing inside the dock-hosted picker hex field would route to
        // content-panel text input instead of Editor_ColorPicker_OnChar. Real-user impact:
        // typing a color hex into a dock-hosted picker would type into the focused text
        // body. Picker takes precedence when active.
        if (Editor_ColorPicker_IsActive()) {
            if (Editor_ColorPicker_OnChar(hwnd, (wchar_t)wParam)) {
                return 0;
            }
        }
        if (Editor_ContentPanel_IsAttached() &&
            Editor_ContentPanel_OnChar(hwnd, (wchar_t)wParam))
        {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        break;
    case WM_CLOSE:
        // Route the system close (X-button in 3.3b, Alt+F4, system menu) through the
        // canonical Close path so the EnableWindow / activation ordering above is enforced
        // for every close source.
        Editor_DockWindow_Close();
        return 0;
    case WM_DESTROY:
        // Amendment A — DEFENSIVE TAIL: fire both close hooks' bodies in case a destroy
        // path bypassed Editor_DockWindow_Close (assertion failure, programmatic
        // DestroyWindow). The canonical path snapshots s_desc.onClosed via std::move in
        // DockOnCloseComplete BEFORE DestroyWindow, so the call below sees an empty
        // function and bails — single-fire preserved. onCloseDecision is NOT std::moved by
        // the canonical path (it's called directly in Editor_DockWindow_Close), so the
        // defensive re-fire here is idempotent via the host's self-gate
        // (ContentPanel_RollbackEdits gates on s_dirty=false after the first call).
        if (s_desc.onCloseDecision) s_desc.onCloseDecision();
        if (s_desc.onClosed)        s_desc.onClosed();
        // U3d — dismiss any dock-hosted popup whose owner is being destroyed. Windows
        // auto-destroys owned popup HWNDs, but the popup module's s_active flag stays TRUE
        // without this — the next IsActive() check would falsely route inputs to popup
        // handlers, dereferencing a destroyed HWND. DismissImmediate fires onCancel cleanly
        // (live-preview reverts the stash). Idempotent — no-op when popup wasn't active.
        if (Editor_Popup_IsActive()) {
            Editor_Popup_DismissImmediate();
        }
        // U3c-2 — picker dismiss on destroy (mirror of popup; same host-going-away
        // rationale).
        if (Editor_ColorPicker_IsActive()) {
            Editor_ColorPicker_DismissImmediate();
        }

        // Defensive re-enable: if a destroy path bypassed Close (assertion
        // failure, programmatic DestroyWindow from outside, etc.) the main
        // HWND could still be disabled. Idempotent — EnableWindow(TRUE) on
        // an already-enabled window is a harmless no-op.
        if (s_mainHwnd && !IsWindowEnabled(s_mainHwnd)) {
            EnableWindow(s_mainHwnd, TRUE);
            SetActiveWindow(s_mainHwnd);
        }
        // defensive anim-timer kill. Idempotent — KillTimer on an unregistered ID is a
        // no-op. Also reset per-button state so a re-Open starts from a clean rest. 3.4:
        // strip state too.
        DockStopAnimTimer(hwnd);
        s_hoverBtn        = -1;
        s_mouseTracking   = false;
        s_groupGlyphT     = 0.0f;
        for (int i = 0; i < 3; ++i) { s_hoverT[i]      = 0.0f; s_pressT[i]      = 0.0f; }
        s_hoverStripBtn   = -1;
        s_pressedStripBtn = StripButton::None;
        for (int i = 0; i < 2; ++i) { s_stripHoverT[i] = 0.0f; s_stripPressT[i] = 0.0f; }
        // defensive D2D tear-down. Mirrors the EnableWindow defense above — if a destroy
        // path bypassed Close, the RT + brush would leak. Idempotent.
        ReleaseDockContext();
        // defensive warp-bitmap tear-down + consumer-flag clear. Idempotent — both no-ops
        // if already released.
        s_warpBitmap.Reset();
        s_warpBitmapRT.Reset();
        s_dockIsWarpConsumer = false;
        s_dockHwnd = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace
