// ────────────────────────────────────────────────────────────────────────────────
// Glazeline — configurable real-time rendering surface for a borderless Win32 strip.
//
// Rendering pipeline (top of frame → bottom):
//   1. Master surface bg  (g_bgBrush, full window) — fallback fill for un-painted areas
//   2. Per-zone bg        — explicit-only; ticker zones extend across the chrome row
//   3. Zone content       — text/badges/inline/asset, through its fade mask when it fades
//   4. Brand chrome       — red panel + logo + brand overlay, then the brand and clock shadows
//   5. Clock text         — drawn over the master surface
//   6. Per-region overlay — readability/depth gradient over content (zones/clock)
//   7. Transition strips  — optional thin overlap blends at named boundaries
//   8. Seam compositor    — optional full-window polish layer
//
// Ownership boundaries:
//   • Layout       — defined by profiles + zones. Geometric only.
//   • Typography   — defined by typography roles + per-zone font_size override. INDEPENDENT
//     from layout (badge height = text height + padding, not zone-derived).
//   • Compositor   — bg per region (local rect), overlay per region (local rect),
//     transitions per named boundary, seam layer global.
//   • Animation    — per-zone state (group/item slide carousel + scroll). No coupling.
//   • Hot reload   — content.json watched on a worker thread; snapshots adopted on the
//     render thread between frames.
//
// Coordinate spaces:
//   • Canvas (design)  — zones declared in 0..1 normalized space.
//   • Window (actual)  — derived via sx = mapW / canvasW, sy = winH / canvasH.
//   • All vertical alignment is ZONE-relative; nothing is anchored to a fixed row height.
//
// ────────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>
#include <d2d1.h>
#include <d2d1_1.h>
#include <d2d1_3.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <chrono>
#include <string>
#include <vector>
#include <map>
#include <fstream>
#include <sstream>
#include <optional>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <ctime>
#include <cmath>
#include <algorithm>
#include <functional>     // GLAZELINE_DRAFT_PROBE recursive lambda
#include <regex>

#include "scene_types.h"
#include "app_config.h"
#include "config/config_parse.h"
#include "markup/markup_compile.h"
#include "markup/markup_serialize.h"     // ExtractHeaderText / SerializeZones / ZonesContentEqual
#include "content/variable_registry.h"   // SeedVariableValues / ApplyValuesSnapshot
#include "content/content_save.h"        // Content_PauseWorker / Content_ResumeWorker / Content_Save
#include "render/frame_perf.h"
#include "render/render_d2d.h"
#include "render/render_brushes.h"
#include "render/render_text.h"
#include "render/render_assets.h"
#include "render/render_layout.h"
#include "layout/layout_compile.h"
#include "res/resource.h"                // IDI_GLAZELINE — the window's icon
#include "version.h"                     // GLAZELINE_VERSION_STRING — the About box
#include "editor/editor_theme.h"
#include "editor/editor_constants.h"
#include "editor/editor_design_system.h"  // EditorTiming / EditorStroke (overlay migrations)
#include "editor/editor_side_script.h"   // --side-drag-script test run
#include "editor/editor_shell.h"
#include "editor/editor_viewport.h"
#include "editor/editor_overlay.h"
#include "editor/editor_chrome.h"
#include "editor/editor_structure.h"  // Editor_ClearStrip
#include "editor/editor_inspector.h"  // RenderInspectorPanel
#include "editor/editor_inspector_pickers.h"  // color picker
#include "editor/editor_input.h"
#include "editor/editor_logo.h"     // Editor_Logo_OnDropFile (logo dropped on the brand)
#include "editor/editor_source_card.h"  // Editor_SourceCode_ReleaseDeviceResources
#include "editor/editor_persist.h"  // dirty/save/discard + baseline snapshot + D2D close-path
#include "editor/editor_undo.h"     // toolbar Undo/Redo dispatch
#include "editor/editor_modal.h"    // unsaved-changes modal (Direct2D, replaces MessageBoxW)
#include "editor/editor_popup.h"    // popup menu (Direct2D, replaces TrackPopupMenuEx)
#include "editor/editor_font_picker.h"  // Polish #8: font picker (replaces popup for font_family)
#include "editor/editor_content_mode.h"  // Content mode (top bar mode switch)
#include "editor/editor_content_panel.h" // content edit attach/detach/render-into (panel-as-modal retired)
#include "editor/editor_window_chrome.h" // Editor_RestoreFromMaximizedUnderCursor (promoted at N=2)

#pragma comment(lib, "d2d1")
#pragma comment(lib, "d3d11")
#pragma comment(lib, "dwrite")
#pragma comment(lib, "windowscodecs")
#pragma comment(lib, "ole32")

// WM_TIMER id used to drive Render() during the Win32 modal move/resize loop, where
// the message pump is owned by DefWindowProc and our PeekMessage idle path doesn't run.
static constexpr UINT_PTR DRAG_RENDER_TIMER_ID = 1;

// ─── Fixed colors ────────────────────────────────────────────────────────────
static const D2D1_COLOR_F COL_BG    = {0.051f, 0.059f, 0.078f, 1.0f}; // #0D0F14
static const D2D1_COLOR_F COL_WHITE = {1.000f, 1.000f, 1.000f, 1.0f};

// ─── Config model ────────────────────────────────────────────────────────────
// AppConfig + nested config types (PaddingLR / PointXY / BrandImage / BrandLayout /
// ClockLayout / BadgeSpacing / Spacing / LayoutConfig / FontRole / Typography / ScrollAnim
// / CarouselAnim / BreathingDefaults / AnimationOverride / AnimationConfig /
// BadgeTextShadow / TransitionBlend / RegionBackground / RegionOverlay / ShadowSide /
// RegionShadow / EffectsConfig / WindowDefaults / WindowConfig / AppConfig) moved to
// src/app_config.h — config is now the published surface upstream of layout_runtime, render
// path, editor chrome, init, and window-handling. main.cpp includes app_config.h near the
// top of this file. LoadAppConfig + the 30+ JLoad / Load* parser helpers stay in main.cpp
// (a future config-cluster slice may relocate them; the header is already the published
// surface, so migration is mechanical).
//
// ColorSpec moved to scene_types.h.

// ItemMode (was here in main.cpp prior to) moved to scene_types.h with the other
// content/runtime types (Slide consumes it; Slide moved alongside).
//
// ZoneMode / RenderMode / Edges / ZoneConfig moved to scene_types.h.
//
// LayoutType / LayoutAlign / LayoutChild / LayoutDebugRect / ProfileLayout / DisplayProfile
// moved to scene_types.h. The header preserves field order, defaults, and the LayoutChild ↔
// ProfileLayout ↔ unique_ptr ownership chain byte-for-byte.

// Singleton populated by LoadAppConfig at startup.
AppConfig g_cfg;

// UserSettings + sub-structs (WinPos / WinSize / WindowSettings) moved to
// src/config/config_parse.h alongside the LoadUserSettings / SaveUserSettings parser
// cluster. main.cpp reaches the types through the config_parse.h include above. `static`
// dropped on the definition so editor_persist.cpp reaches the writer surface via extern —
// same pattern as g_cfg (above, line 128) and g_colBg / g_clockBg.
UserSettings g_settings;
std::wstring g_settingsPath;  // resolved at startup; reused by every save call
std::wstring g_profilesDir;   // resolved at startup; per-profile file dir

// Index into g_cfg.profiles. Updated on profile switch (right-click menu) and re-resolved
// from g_settings.profile at startup. -1 (or any out-of-range) means "no active profile" —
// in that case g_zones mirrors g_contentZones one-for-one (content-authority mode).
int g_activeProfileIdx = -1;

// Effective window height. The window is locked to this value via WM_GETMINMAXINFO so that
// resize-by-edge can't make it taller or shorter than the profile expects. Profile
// switching updates this and physically resizes the HWND. Item layout (badge size, text
// layout height, asset y-centering) is ZONE-relative — it derives from each zone's resolved
// actual height, so a profile can resize zones independently and content auto-recenters in
// each. external linkage so editor_viewport.h's inline impls can reach this from any TU
// that includes it.
float g_windowHeight = 0.0f;

// editor-mode canvas scroll position, in canvas pixels. (scrollX, scrollY) is the
// canvas-space offset between the canvas's top-left and the interior's top-left padded
// edge. Range: [0, overflowX/Y] where overflow = max(0, canvasSize - availSize). When
// canvas fits its axis the extent is 0 and the canvas centers; when it overflows the user
// can scroll via wheel / scrollbar drag. Reset to center on editor-mode entry + profile
// switch. Editor_ResolveViewport clamps every read, so out-of-range values self-heal — no
// need for callers to clamp after mutating g_windowHeight or the window dims.
float g_editorScrollX = 0.0f;
float g_editorScrollY = 0.0f;

// editor-mode canvas zoom factor. 1.0 = 100% (the authored size); range [0.1, 8.0]. Updated
// by Ctrl+wheel with cursor-anchored math so the canvas point under the cursor stays under
// it across the zoom (Figma/AE convention). Render reads it via
// EditorViewport.effectiveScale; hit-tests + drag-preview already divide by effectiveScale,
// so they reactivate automatically at non-identity zoom.
float g_editorUserZoom = 1.0f;

// ToDWriteAlign moved to src/render/render_d2d.h.

// ─── Data model ──────────────────────────────────────────────────────────────
// BadgeStyle / EffectType / Effect / ElemType / Element / Slide / CarouselGroup /
// ZoneMetrics / Zone / ContentSnapshot moved to scene_types.h
// (parked-pending-content-cluster runtime types — see parking note in scene_types.h's
// header docblock). Behavior is byte-identical; field order, defaults, and
// ComPtr<IDWriteTextLayout> / ComPtr<IDWriteTextFormat> member ownership are preserved
// verbatim.

// ─── Globals ─────────────────────────────────────────────────────────────────
// D2D / DirectWrite / WIC handle definitions, the solid + gradient brushes they back, the
// long-lived format brushes, and the per-color text-brush cache moved to
// src/render/render_d2d.{h,cpp}. main.cpp reaches every one of them through #include
// "render/render_d2d.h" (in the include block at the top of this file). InitD2D / Cleanup
// BODIES remain here — only the storage moved.

// Edge-snap drag state: previous cursor-natural rect, used to detect approach vs. retreat
static bool g_prevMoveValid = false;
static RECT g_prevMoveNat   = {};
static bool g_snapEnabled   = true;  // toggled via right-click menu
static bool g_alwaysOnTop   = false; // toggled via right-click menu

// Layout debug overlay. Visualization-only — never mutates layout state, never participates
// in compile. Toggle sources (any one enables):
//   • GLAZELINE_DEBUG_OVERLAY=1 env var at startup
//   • F2 key (runtime toggle, no persistence)
//   • right-click "Debug overlay" menu entry (runtime toggle)
bool g_debugOverlay  = false;
// g_fmtDebug / g_fmtInspectorHead / g_fmtInspectorVal / g_fmtGlyphCenter / g_fmtPillCenter
// definitions moved to src/render/render_d2d.{h,cpp}. index into the active profile's
// debugRects for the currently-selected rect; -1 = no selection. Cycled through via ']' /
// '[' (advance / retreat) and cleared via '\' while the overlay is on. Side-panel
// breadcrumb + highlight render only when this is in range. Reset on every recompile so
// resize / hot-reload / profile-switch don't dangle a stale index.
int g_selectedRectIdx = -1;

// sandbox mode was removed once the in-app editor covered the same authoring workflow at a
// higher quality level. Config-file mtime polling, the GLAZELINE_LAYOUT_SANDBOX env var,
// the right-click "Layout sandbox mode" item, the toolbar "Sandbox" pill, and the
// status-strip SANDBOX chip all came out together. The editor's resize-handle + inspector
// flow is now the single way to iterate on layout — there's no second "watch-and-reload"
// pipeline to confuse authors with. g_configPath is retained because LoadAppConfig records
// it for diagnostic logs.
static std::wstring g_configPath;             // resolved at startup; used only for log breadcrumbs

// Snapshot diff. One pinned slot — the "before" state. When g_snapshotShow is true and
// g_snapshotPinned is non-empty, the overlay renders pinned rects as dashed amber outlines
// on top of current rects so the author sees what moved between two compiles. Useful
// workflow:
// 1) pin current state, 2) make layout changes via the editor handles,
// 3) toggle "show diff" — instant before/after comparison.
//
// Capture is shallow: zone id → rect, derived from the active profile's zones[] at pin
// time. Profile-name and a label follow along for the header. The map key is the zone id so
// a config edit that renames a zone surfaces as "removed" (pinned id) + "added" (new id)
// cleanly.
//
// SnapshotEntry definition moved to editor/editor_overlay.h alongside the snapshot-diff
// render path. External linkage on the three snapshot globals so editor_overlay.cpp can
// read them.
std::map<std::wstring, SnapshotEntry> g_snapshotPinned;
std::wstring                          g_snapshotLabel;       // "<profile> @ HH:MM:SS"
bool                                  g_snapshotShow = false;

// ─── layout editor mode ───────────────────────────────────────────
// The renderer has two top-level modes: Runtime (normal display) and LayoutEdit
// (interactive editing — selection, hover, resize handles, drag). Editor mode is layered ON
// TOP of the existing debug overlay path so all editor visuals share the same retained
// debugRect data — there is no parallel scene structure. Toggle: F3 keypress OR right-click
// menu entry.
//
// Edits mutate the in-memory ProfileLayout tree directly (via back-pointers captured during
// compile) and re-run ApplyFullLayoutPipeline. Disk writeback is intentionally deferred to
// a later phase — operators can copy resolved values from the inspector panel for now.
// Banner makes this status explicit.
//
// Cost when off (g_editorMode == Runtime): one bool check at the top of the editor input
// handlers and the editor render pass. Zero allocations, zero extra layout work. Mode does
// NOT force the overlay on by itself; if the user has the overlay off, they see no editor
// chrome.
//
// EditorMode and the extern decl for g_editorMode moved to editor/editor_shell.h; storage
// stays here (external linkage now, no longer file-scope static, so cross-TU readers see
// the same instance).
EditorMode g_editorMode = EditorMode::Runtime;

// Canvas-interaction state (hover/select indices + smoothed fades, drag state machine,
// drag-preview rect, dirty pip) moved to editor/editor_input. EditorDragKind / EditorHandle
// enums + the externs for the state globals are declared in editor_input.h; storage lives
// in editor_input.cpp. main.cpp still reads + writes them through the externs (the
// inspector / chrome / overlay render paths and the reset hook below all consume the same
// single source of truth).

// EditorTheme + kEditorThemeDark moved to editor/editor_theme.{h,cpp}. Depth palette +
// selection visuals + banner geometry moved to editor/editor_overlay.h.

// Active theme. Defined as a pointer so a future switch is a single reseat, not a struct
// copy in the hot path.
//
// kEditorThemeDark itself is defined in editor_theme.cpp; the address is still a constant
// expression (extern const with static storage duration), so this initialization remains
// constant-initialized. external linkage so editor_overlay.cpp can dereference.
const EditorTheme* g_editorTheme = &kEditorThemeDark;

// Editor motion / interaction timings live in editor/editor_constants.h.

// Editor shell — EditorMode, EditorShell struct, kEditorShell* reserves, and
// Editor_ResolveShell moved to editor/editor_shell.h.

// EditorViewport struct + kEditorViewport*/kEditorStage* constants + EditorViewportHeight +
// Editor_ResolveViewport + both Editor_ViewToCanvas overloads moved to
// editor/editor_viewport.h.

// Selection-styling + banner-geometry constants moved to editor/editor_overlay.h.
//
// external linkage so editor_overlay.h's extern decl can reach this from any TU that
// includes the header.
float g_lastBannerBottomY = -1.0f;

// Inspector / status strip / toolbar / tool rail chrome — constants, state, rendering,
// hit-tests, and dispatchers moved to src/editor/editor_chrome.{h,cpp}. main.cpp now
// reaches the chrome surface via #include "editor/editor_chrome.h" (added with the other
// editor/* includes) and the per-frame fade stepping in Render advances g_inspectorOpenT /
// g_statusStripOpenT / g_toolbarOpenT / g_toolRailOpenT through the same Editor_StepFade
// calls — just against externs declared in editor_chrome.h.

// Color specs loaded from colors.json; defaults match original hardcoded values. g_colBg /
// g_clockBg dropped `static` so render_d2d.cpp's RebuildBgBrushes can extern them in
// (background gradient brushes are sized from these). g_brandBg / g_brandText / g_clockText
// / g_colText also dropped `static`. LoadColors moved to config_parse.cpp and writes all
// six from there; main.cpp's render path is the only reader. Externs declared in
// config_parse.h for the four 12a drops; render_d2d.cpp keeps its own local extern decl for
// g_colBg / g_clockBg from the 9d Shape A precedent.
ColorSpec g_colBg;
ColorSpec g_clockBg;
ColorSpec g_brandBg;
ColorSpec g_brandText;   // the active layout's (ResolveActiveWidgetTextColors)
ColorSpec g_clockText;   // the same
ColorSpec g_colText;

// Content cache — pure content data with base positions, written by ApplyContentSnapshot
// and read on every profile-driven rebuild. KEEPING THIS SEPARATE from g_zones is what
// makes profile switching cheap and structural: switching profiles re-derives g_zones from
// this cache without touching content.json or rebuilding text layouts. Layouts are
// COM-refcounted (Microsoft::WRL::ComPtr), so zones in g_zones share the same
// IDWriteTextLayout instances as the cache — copying is cheap.
//
// dropped `static`. ApplyContentSnapshot + RebuildRuntimeZones now live in
// render_layout.cpp and reach this through an extern declaration.
std::vector<Zone> g_contentZones;

// Live runtime zones — what the renderer actually iterates. Derived from the active profile
// (when one exists) joined with g_contentZones by zone id. When no profile is active,
// equals g_contentZones (legacy single-zone behavior preserved). Per-zone scroll/animation
// state is preserved across rebuilds by id match, so editing content or switching profiles
// doesn't reset visible scroll position for unchanged zones.
//
// dropped `static`. Render path in main.cpp reads it directly; render_layout.cpp writes it
// (RebuildRuntimeZones / ComputeAllZoneMetrics / ShapeAllZonesAndFinalize) through an
// extern declaration.
std::vector<Zone> g_zones;

static std::chrono::steady_clock::time_point g_lastTime;

// Monotonically advancing animation clock in seconds. Driven by the same dt as the carousel
// scroll, so all render-only effects (breathing, future fades) share a single time source.
// Double-precision keeps sin() phase accurate for multi-day uptime.
double g_animTime = 0.0;

// ─── Strip capture (GLAZELINE_CAPTURE_DIR) ───────────────────────────────────
// Draws the strip, and nothing else, into an offscreen bitmap, writes numbered PNGs and exits.
// No window is shown: a hidden one carries the usual start-up, and the render target is a WIC
// bitmap instead of the window. Each frame steps the strip's clock by exactly 1/fps from
// t = 0, so no frame is dropped or repeated, and everything timed (scroll, slides, effects,
// the clock text) follows that clock. Settings:
//   GLAZELINE_CAPTURE_DIR      where frame_00000.png ... and capture.txt go (turns it on)
//   GLAZELINE_CAPTURE_FRAMES   frames to write (default 1)
//   GLAZELINE_CAPTURE_START    strip seconds to run before the first written frame (default 0)
//   GLAZELINE_CAPTURE_FPS      frames per strip second (default 60)
//   GLAZELINE_CAPTURE_SCALE    bitmap pixels per layout unit (default 2)
//   GLAZELINE_CAPTURE_PROFILE  layout name (default: the usual choice)
//   GLAZELINE_CAPTURE_EDITOR   1: draw the whole editor window (Design) instead of the strip
//   GLAZELINE_CAPTURE_SIZE     editor capture: the window's size in layout units, WxH
//                              (default kCaptureEditorW x kCaptureEditorH)
//                              (a height below the editor's own minimum is refused: exit 2,
//                              and capture.txt names the minimum)
//   GLAZELINE_CAPTURE_SELECT   editor capture: the id of the zone to select
//   GLAZELINE_CAPTURE_POINTER  editor capture: a pretend pointer at x,y in the window, in
//                              layout units, so what shows near a pointer (a side handle)
//                              is drawn; no cursor is drawn
// An editor capture keeps the editor on, draws every frame whole (no kept picture), and
// starts writing after kCaptureEditorStartSec unless GLAZELINE_CAPTURE_START says otherwise,
// so the panels' opening and the selection have settled on the stepped clock.
// Files come from the usual data folder (GLAZELINE_DATA_DIR), read once: the reload workers
// do not run. The clock shows kCaptureClockStartSec (9:41:00) plus the strip time, so a
// capture is the same on every run. capture.txt lists each frame's time and each zone's
// slide and scroll position.
struct CaptureState {
    bool                active = false;
    bool                editor = false;        // GLAZELINE_CAPTURE_EDITOR
    int                 editorW = 0, editorH = 0;
    std::wstring        select;                // zone id to select (editor capture)
    bool                selected = false;      // the selection has been made
    bool                pointer = false;       // GLAZELINE_CAPTURE_POINTER was given
    int                 pointerX = 0, pointerY = 0;
    std::wstring        dir;                   // ends in a backslash
    int                 frames = 1;
    int                 skip   = 0;            // frames drawn before the first written one
    double              fps    = 60.0;
    float               scale  = 2.0f;
    std::wstring        profile;
    int                 frame  = 0;            // frame being drawn, counted from t = 0
    IWICImagingFactory* wic    = nullptr;
    IWICBitmap*         bitmap = nullptr;      // the render target's pixels
};
static CaptureState g_capture;
static constexpr int    kCaptureClockStartSec  = 9 * 3600 + 41 * 60;   // 9:41:00
static constexpr float  kLayoutDpi             = 96.0f;               // one layout unit per pixel
static constexpr int    kCaptureEditorW        = 1600;                // editor capture window
static constexpr int    kCaptureEditorH        = 900;
static constexpr double kCaptureEditorStartSec = 1.0;                 // panels open in 0.24 s or less

// ─── Editor redraw on demand ─────────────────────────────────────────────────
// The broadcast strip (runtime mode) draws continuously, as it always has. The editor draws
// only when something changed or something on screen moves, and otherwise waits for input:
//   • any window message in editor mode keeps frames coming for kEditorSettleSec, so tweens
//     started by input (hover, press, scrollbar fades, tooltips, snap-back) play out;
//   • anything drawn this frame that moves on its own calls Editor_KeepAnimating() (the
//     strip's scroll, slide changes and effects, a focused field's pulse and caret, fades
//     still on their way, drags and zone tweens, the fps readout);
//   • a frame every kEditorTickMs, on the wall clock's half seconds, for the clock and for
//     the status line's twice-a-second content check;
//   • the content and values workers post kWakeMsg when they publish a new file.
static constexpr double kEditorSettleSec   = 2.0;          // longest input tween is 1.2 s
static constexpr int    kEditorTickMs      = 500;          // the clock's minute lands on one
static constexpr UINT   kWakeMsg           = WM_APP + 16;  // a worker published a snapshot
static std::chrono::steady_clock::time_point g_editorFramesUntil{};
static std::chrono::steady_clock::time_point g_editorNextTick{};
static bool              g_editorKeepAnimating = false;    // set while drawing a frame
static bool              g_inRender            = false;
static uint64_t          g_frameIndex          = 0;
static std::atomic<HWND> g_wakeHwnd{nullptr};

uint64_t Editor_FrameIndex() { return g_frameIndex; }

// ─── Retained editor chrome ──────────────────────────────────────────────────
// A frame that draws the whole editor window (top bar, tool row, panels, inspector, status
// line, glass, shadows, text) copies the finished picture into g_chromeCache before it is
// presented. While nothing outside the strip changes, the next frames start from that
// picture and redraw only the strip region (g_chromeStripRect, whole pixels): in that
// region they draw everything a full frame draws there, in the same order (the stage
// behind the strip, the live canvas, then the overlays on top of it: hover, selection,
// handles, guides, scrollbars, hairlines, tag and quick bar; in Content mode the dim over
// the neighbor zones). Nothing else touches that region, so both kinds of frame give the
// same pixels. The tag and quick bar get the region and skip what cannot reach it (they sit
// beside the layout, so usually only their shadows are drawn). The broadcast strip outside
// the editor never uses the cache.
//
// A frame draws the whole window when any of these holds:
//   • a window message arrived less than kEditorSettleSec ago (input, timers, resizes, a
//     worker's wake, test commands). This covers every InvalidateRect site and every tween
//     input starts, without a flag of their own;
//   • Editor_ChromeDirty() was called (WM_PAINT, a tooltip on screen, a content problem
//     that came or went, Content mode's deferred work after a frame);
//   • editor code asked to keep animating during the last frame (Editor_KeepAnimating:
//     fades, carets, pulses, tweens, drags, the fps readout). The strip's own motion is
//     not editor code (KeepStripMoving);
//   • a modal, menu or picker is open;
//   • the window size, viewport (zoom, scroll), mode, profile or selection differs from the
//     cached picture's (ChromeKey);
//   • the strip region is not inside the canvas viewport, or in Content mode the strip's
//     background is not opaque or does not cover its card;
//   • GLAZELINE_CHROME_CACHE=0, which turns the cache off (tests compare the two).
static ID2D1Bitmap* g_chromeCache       = nullptr;   // the last full frame, client size
static bool         g_chromeCacheValid  = false;
static bool         g_chromeDirty       = true;      // the next frame draws the whole window
static bool         g_chromeAnimating   = false;     // editor code asked for a next frame
static std::chrono::steady_clock::time_point g_chromeSettleUntil{};
static D2D1_RECT_F  g_chromeStripRect{};             // what a strip frame redraws (client px)
// Content mode: where the strip goes and the canvas origin, from the last full frame.
static D2D1_RECT_F   g_chromeContentClip{};
static D2D1_POINT_2F g_chromeContentOrigin{};
static bool          g_chromeContentShown = false;
static int           g_statFullFrames     = 0;       // for GLAZELINE_FRAME_STATS

// What the cached picture was drawn for. A strip frame needs all of it unchanged.
struct ChromeKey {
    D2D1_SIZE_U   pixels{};
    D2D1_RECT_F   viewport{};
    D2D1_POINT_2F origin{};
    float         scale = 0.0f;
    bool          contentMode = false;
    int           profile = -1, select = -1, hover = -1, chromeSel = 0;
    bool          overlay = false, grid = false, gaps = false;
    bool operator==(const ChromeKey& o) const {
        return pixels.width == o.pixels.width && pixels.height == o.pixels.height &&
               viewport.left == o.viewport.left && viewport.top == o.viewport.top &&
               viewport.right == o.viewport.right && viewport.bottom == o.viewport.bottom &&
               origin.x == o.origin.x && origin.y == o.origin.y && scale == o.scale &&
               contentMode == o.contentMode && profile == o.profile && select == o.select &&
               hover == o.hover && chromeSel == o.chromeSel && overlay == o.overlay &&
               grid == o.grid && gaps == o.gaps;
    }
};
static ChromeKey g_chromeKey;

void Editor_KeepAnimating() { g_editorKeepAnimating = true; g_chromeAnimating = true; }
void Editor_ChromeDirty()   { g_chromeDirty = true; }

// The strip moves on its own: keep frames coming, but the chrome may stay cached.
static void KeepStripMoving() { g_editorKeepAnimating = true; }

// GLAZELINE_CHROME_CACHE=0 turns the cache off; every editor frame draws the whole window.
static bool ChromeCacheEnabled()
{
    if (g_capture.editor) return false;   // an editor capture draws every frame whole
    static int s_on = -1;
    if (s_on < 0) {
        wchar_t b[8] = {};
        const DWORD n = GetEnvironmentVariableW(L"GLAZELINE_CHROME_CACHE", b, 8);
        s_on = (n > 0 && b[0] == L'0') ? 0 : 1;
    }
    return s_on == 1;
}

static void ReleaseChromeCache()
{
    if (g_chromeCache) { g_chromeCache->Release(); g_chromeCache = nullptr; }
    g_chromeCacheValid = false;
}

// Is every pixel of this color spec opaque?
static bool ColorSpecOpaque(const ColorSpec& c)
{
    if (!c.isGradient) return c.solid.a >= 1.0f;
    for (const D2D1_GRADIENT_STOP& s : c.gradStops) if (s.color.a < 1.0f) return false;
    return !c.gradStops.empty();
}

// Outward to whole pixels.
static D2D1_RECT_F SnapOut(const D2D1_RECT_F& r)
{
    return { std::floor(r.left), std::floor(r.top), std::ceil(r.right), std::ceil(r.bottom) };
}

static bool RectInside(const D2D1_RECT_F& in, const D2D1_RECT_F& out)
{
    return in.left >= out.left && in.top >= out.top && in.right <= out.right && in.bottom <= out.bottom;
}

// Test trace, at the end of each editor frame: "[editor] input animation done" once each time
// the editor goes quiet. Quiet is what a strip frame needs of time and motion: the last window
// message is more than kEditorSettleSec old (every tween input starts, and anything that
// waits on the clock without asking for frames, such as the scrollbars' linger, is over by
// then) and no editor code asked to keep animating while drawing this frame. Written once,
// when quiet follows a frame that was not; then not again until a message or a tween breaks
// the quiet. Not an inspector-channel line, so it does not hold up the test sync.
static void TraceInputAnimationDone()
{
    static bool s_quiet = false;
    if (g_editorMode != EditorMode::LayoutEdit) { s_quiet = false; return; }
    if (!Editor_InspectorTraceEnabled()) return;
    const bool quiet = !g_chromeAnimating &&
                       std::chrono::steady_clock::now() >= g_chromeSettleUntil;
    if (quiet && !s_quiet) Editor_TraceAppend(L"[editor] input animation done\n");
    s_quiet = quiet;
}

// Frames keep coming for a while after input (see kEditorSettleSec).
static void EditorRequestFrames()
{
    g_editorFramesUntil = std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(kEditorSettleSec));
}

// A worker thread published a snapshot: wake the UI thread so the next frame picks it up.
static void WakeRenderThread()
{
    if (HWND h = g_wakeHwnd.load(std::memory_order_acquire)) PostMessageW(h, kWakeMsg, 0, 0);
}

// Milliseconds until the wall clock's next half second, at least 1.
static int MsToNextWallTick()
{
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    const ULONGLONG ms = ((((ULONGLONG)ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000ull;
    return kEditorTickMs - (int)(ms % (ULONGLONG)kEditorTickMs);
}

// Does the editor need a frame now?
static bool EditorWantsFrame()
{
    if (!g_rt || g_editorKeepAnimating) return true;   // no target: keep trying to rebuild it
    const auto now = std::chrono::steady_clock::now();
    return now < g_editorFramesUntil || now >= g_editorNextTick;
}

// Sleep until a message, a worker's wake or the next tick. Nothing moved while asleep, so
// the animation clock catches up with the wall here, before any message is handled: input
// that stamps g_animTime (a flash, a scrollbar linger) reads the time it really is, and the
// next frame's dt covers only the moment since waking, so nothing jumps.
static void EditorWaitForWork()
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        g_editorNextTick - std::chrono::steady_clock::now()).count() + 1;
    const DWORD ms = (DWORD)std::clamp<long long>(left, 1, kEditorTickMs);
    MsgWaitForMultipleObjectsEx(0, nullptr, ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    const auto now = std::chrono::steady_clock::now();
    g_animTime += std::chrono::duration<double>(now - g_lastTime).count();
    g_lastTime = now;
}

// GLAZELINE_FRAME_STATS=1: once a second, "[glazeline] frames n=<drawn in the last second>
// total=<n> waits=<n>" to the debugger and the GLAZELINE_TRACE_LOG file. Off by default.
static int g_statWaits = 0;
static void EmitFrameStats()
{
    static int  s_on = -1;
    if (s_on < 0) {
        wchar_t b[8] = {};
        const DWORD n = GetEnvironmentVariableW(L"GLAZELINE_FRAME_STATS", b, 8);
        s_on = (n > 0 && b[0] == L'1') ? 1 : 0;
    }
    if (!s_on) return;
    static auto     s_since = std::chrono::steady_clock::now();
    static uint64_t s_first = g_frameIndex;
    const auto now = std::chrono::steady_clock::now();
    if (now - s_since < std::chrono::seconds(1)) return;
    wchar_t line[160];
    swprintf_s(line, L"[glazeline] frames n=%llu total=%llu waits=%d full=%d\n",
               (unsigned long long)(g_frameIndex - s_first), (unsigned long long)g_frameIndex,
               g_statWaits, g_statFullFrames);
    OutputDebugStringW(line);
    Editor_TraceAppend(line);
    s_since = now;
    s_first = g_frameIndex;
    g_statWaits = 0;
    g_statFullFrames = 0;
}

// Does this zone move on its own? Conservative: any slide change still to come, a ticker
// slide wider than its zone, or an effect on the slide showing. A held zone (Content mode)
// stands still except for its effects.
static bool ElementsHaveEffect(const std::vector<Element>& els)
{
    for (const Element& e : els) {
        if (e.effect.type != EffectType::None) return true;
        if (!e.children.empty() && ElementsHaveEffect(e.children)) return true;
    }
    return false;
}
static bool ZoneMovesOnItsOwn(const Zone& z, float zoneW, bool held)
{
    if (z.groups.empty()) return false;
    const auto& slides = z.groups[(size_t)z.groupIdx % z.groups.size()].slides;
    const bool effect = !slides.empty() &&
        ElementsHaveEffect(slides[(size_t)z.itemIdx % slides.size()].elements);
    if (held || effect) return effect;
    if (z.carouselAnimT > 0.0f || z.itemAnimT > 0.0f || z.groups.size() > 1) return true;
    if (slides.size() > 1) return true;
    if (slides.empty()) return false;
    const Slide& s = slides[0];
    const float contentW = std::max(0.0f, s.slotWidth - g_cfg.animation.loopGap);
    // Same speed UpdateZone scrolls at (ResolveZoneAnimation): a zero speed never moves.
    float speed = z.scrollSpeed > 0.0f ? z.scrollSpeed : g_cfg.animation.scroll.speed;
    const auto& overrides = ActiveAnimationOverrides();
    if (auto it = overrides.find(z.role); it != overrides.end() && it->second.scrollSpeed > 0.0f)
        speed = it->second.scrollSpeed;
    return s.mode == ItemMode::Ticker && contentW > zoneW && speed > 0.0f;
}

// content.json hot-reload state. g_textColors dropped `static`. LoadColors (now in
// config_parse.cpp) writes it via the extern declared in config_parse.h. g_badgeStyles is
// also read by the content editor, which lists the badge types in its Add menu.
std::map<std::wstring, BadgeStyle>            g_badgeStyles;  // resolved at startup; worker reads, never modified after init
std::map<std::wstring, D2D1_COLOR_F>          g_textColors;   // named palette for text-element "color"; resolved at startup, worker reads, never modified after init

// dropped `static` on g_contentPath — ApplyContentSnapshot (now in render_layout.cpp) reads
// it for the .perf.log side-file path.
std::wstring                                  g_contentPath;  // resolved at startup; worker reads, never modified after init

// top-of-file comment block captured verbatim from content.gzl at initial parse. Re-emitted
// at the start of Content_Save's serialized output so the test-fixture banner (and any
// author-added header documentation) survives an editor round-trip.
std::wstring                                  g_contentHeader;

// worker pause flag. The editor sets this on first-dirty and clears it on Cancel /
// successful Save. ContentWorkerProc checks the flag at the top of each poll cycle
// (skip-cycle when set); TickContentReload checks it at frame top (skip-pickup when set) —
// the load-bearing race-1 fix from E3's audit (without the TickContentReload guard, a
// snapshot the worker publishes between flag-set and the worker's next cycle check would
// still apply on next frame, overwriting editor mutations). Content_PauseWorker /
// Content_ResumeWorker drain g_pendingSnap symmetrically — races 2 and 3 from the audit.
std::atomic<bool>                             g_contentWorkerPaused{false};
// Set by Content mode when the file may hold a change it never picked up: the worker reads
// the file again on its next poll even when the file time looks known.
std::atomic<bool>                             g_contentRecheck{false};

// Worker thread: builds snapshots off the render thread; render only does an atomic pickup.
static std::thread                  g_workerThread;
static std::atomic<bool>            g_workerRun{false};
static std::mutex                   g_workerCvMu;
// dropped `static` on g_workerCv — Content_ResumeWorker (content_save.cpp) notifies it to
// wake the worker promptly after the editor's save.
std::condition_variable             g_workerCv;
// g_pendingMu / g_pendingSnap dropped `static` — TickContentReload (now in
// render_layout.cpp) consumes the pending snapshot via these.
std::mutex                          g_pendingMu;
std::optional<ContentSnapshot>      g_pendingSnap;  // worker writes, render takes
static constexpr int                CONTENT_POLL_MS = 400;  // worker mtime poll cadence

// values worker — parallel ContentWorkerProc-shaped thread polling assets/values.gzl,
// publishing a token→value map snapshot for the render thread to apply. The values worker
// never needs pause/resume — the editor's domain is content.gzl, not values.gzl.
std::wstring                                                g_valuesPath;
static std::thread                                          g_valuesWorkerThread;
static std::atomic<bool>                                    g_valuesWorkerRun{false};
static std::mutex                                           g_valuesWorkerCvMu;
static std::condition_variable                              g_valuesWorkerCv;
std::mutex                                                  g_valuesPendingMu;
std::optional<std::map<std::wstring, std::wstring>>         g_valuesPendingSnap;

// Deferred-destruction queue: old g_zones vectors handed off here on swap so the heavy work
// of destructing wstrings/sub-vectors happens on the worker thread, not in render.
//
// g_trashMu / g_trash dropped `static` — RebuildRuntimeZones (now in render_layout.cpp)
// hands off the prior g_zones snapshot via these.
std::mutex                     g_trashMu;
std::vector<std::vector<Zone>> g_trash;

// ─── Asset image cache + SVG rasterizer ──────────────────────────────────────
// Two-tier asset cache, format-agnostic:
//   • g_wicCache     — CPU-side WIC bitmap (decoded PNG, or rasterized SVG). Written by
//     whichever thread first sees the asset (worker for hot-reload, render for initial
//     brand/asset load). Mutex-guarded.
//   • g_assetBitmaps — GPU-side D2D bitmap, created lazily from a g_wicCache entry on the
//     render thread the first frame an asset is drawn.
// Cache key (Element::assetCacheKey, set in PostProcessGroups):
//   • raster (.png) → basename            — single cache entry, scaled at draw time
//   • vector (.svg) → "basename@WxH"      — pixel-perfect raster per target size
// Cache survives content reloads; entries persist for the lifetime of the app.
//
// the SVG rasterizer device stack (g_factory1 / g_d3d11 / g_d2dDev / g_d2dCtx5 + g_svgMu)
// lives in src/render/render_assets.cpp. EnsureAssetLoaded / RasterizeSvg / LoadRasterImage
// / IsSvgBasename / ComputeAssetKey / InitSvgRasterizer / ShutdownSvgRasterizer are
// declared in render/render_assets.h (included near the top of this file). Worker keeps its
// own WIC factory because the render-thread WIC factory is in an STA.
static IWICImagingFactory*                          g_workerWic   = nullptr;
std::mutex                                          g_assetMu;
std::map<std::wstring, IWICBitmapSource*>           g_wicCache;
// g_assetBitmaps moved to RenderContext::assetBitmaps (closes render_d2d.h forward-flag (d)
// for bitmaps). Eager InitD2D inserts go into g_renderMain.assetBitmaps; lazy uploads route
// via Render_LookupAssetBitmap which targets g_renderActive's cache.
std::wstring                                        g_assetsImageDir; // absolute path with trailing slash; resolved at startup

// LoadFontCollection moved to src/render/render_text.cpp (text/DirectWrite helpers
// cluster). main.cpp reaches it through the declaration in render/render_text.h (added to
// the project-local include block near the top of this file).

// ─── Color / gradient helpers ────────────────────────────────────────────────
// ParseHexColor + ParseColorSpec moved to src/config/config_parse.{h,cpp}.

// FramePerf struct + g_fp + PerfNow / PerfFreq / PerfUs all moved to
// src/render/frame_perf.{h,cpp}. main.cpp reaches g_fp through the extern decl in
// render/frame_perf.h (added to the project-local includes near the top of this file).

// One-shot env override: GLAZELINE_PERF=1 → emit every frame (regardless of timing).
// GLAZELINE_PERF=N (>= 2) → emit one frame in every N. Unset → use the default
// gating (slow frame OR periodic).
int g_perfEvery = 0;               // GLAZELINE_PERF: 0 = off, 1 = every frame, N = one frame in N
static bool g_perfInited = false;
static void InitPerfFromEnv() {
    if (g_perfInited) return;
    g_perfInited = true;
    wchar_t buf[16] = {};
    DWORD n = GetEnvironmentVariableW(L"GLAZELINE_PERF", buf, 16);
    if (n > 0 && n < 16) {
        int v = _wtoi(buf);
        if (v > 0) g_perfEvery = v;
    }
}

// ─── Gradient brush cache + factories + CsBrush RAII ──────────────────────
// MakeGradBrush / MakeAlphaRampBrush, the shared gradient-brush cache, and the CsBrush RAII
// wrapper moved to src/render/render_brushes.{h,cpp}. Every consumer (region bg, badge bg,
// text gradient, drop shadow, fade strip) reaches them through "render/render_brushes.h"
// (added to main.cpp's project-local includes).

// RebuildBgBrushes moved to src/render/render_d2d.{h,cpp}. Both brushes still span the FULL
// window height — the seam-color-match contract that drove this design (clock brush 100%
// stop must equal bg brush sample at the same y, or a horizontal seam appears at
// clock-bottom) is preserved verbatim. main.cpp reaches the symbol through render_d2d.h.

// GetCachedSolidBrush moved to src/render/render_layout.cpp (anonymous-ns sibling of
// DrawTextSegment, the sole consumer; callee-sweep find from the 12c audit). Per-context
// migration — the cache itself is now RenderContext::textBrushCache; Cleanup() releases
// main's via ReleaseBrushCachesFor(g_renderMain), peer contexts release their own.

// ─── config parser cluster relocated ──────────────────
// Everything from the JSON utilities, config field loaders, layout parser/validator,
// LoadAppConfig, profile validation reporting, dump-mode writer, user-settings I/O, and the
// colors.json loader moved to src/config/config_parse.{h,cpp}. See config_parse.h's slice
// ledger for the exact function list. Reached via #include "config/config_parse.h" near the
// top of this file.
//
// the content parser (ParseJElement / ParseCarousels) + every M* parser primitive + every
// MCompile* per-tag compiler + MParseMarkup + CompileGzlToZones + MReportDiags +
// ParseGzlZones + ParseZones moved to src/markup/markup_compile.{h,cpp}. main.cpp reaches
// the cluster through the single published symbol ParseZones (declared in markup_compile.h,
// included near the top of this file). The cluster reads g_textColors (extern in
// config_parse.h) and g_cfg.animation.breathing.* (extern in app_config.h) directly; reads
// g_contentPath via a local extern in markup_compile.cpp.
//
// Editor profile enumeration accessors (Editor_ActiveProfileMut / ProfileCount /
// ProfileName) moved to src/editor/editor_input.cpp in the same slice (decls already in
// editor_input.h).

// IsSvgBasename / ComputeAssetKey / LoadRasterImage / PreprocessSvgForD2D / ParseSvgViewBox
// / RasterizeSvg / InitSvgRasterizer / EnsureAssetLoaded moved to
// src/render/render_assets.{h,cpp} (asset helpers + SVG rasterizer cluster). main.cpp
// reaches the public surface through the declarations in render/render_assets.h (included
// up top). The SVG rasterizer device-stack file-statics (g_factory1 / g_d3d11 / g_d2dDev /
// g_d2dCtx5 + g_svgMu) are now anonymous-namespace-local inside render_assets.cpp; Cleanup
// releases them via ShutdownSvgRasterizer.

// ─── markup compile cluster relocated ──────────────
// Every M* parser primitive, every MCompile* per-tag compiler, MParseMarkup,
// CompileGzlToZones, MReportDiags, ParseGzlZones, the JSON content parser (ParseJElement /
// ParseCarousels), and the ParseZones dispatcher moved to
// src/markup/markup_compile.{h,cpp}. See markup_compile.h's slice ledger for the exact
// symbol list and the JSON/markup parity preservation argument. main.cpp reaches the
// cluster via the single published symbol ParseZones (BuildContentSnapshot at the call site
// below; worker-publish path at WinMain). Cross-TU reads land on already-published
// surfaces:
//   • J* / JLoad* / ParseHexColor / ParseColorSpec via config_parse.h
//   • g_textColors via the extern in config_parse.h
//   • g_cfg.animation.breathing.* via the extern in app_config.h
//   • g_contentPath via a local extern in markup_compile.cpp (matches precedent at
//     render_layout.cpp)
// g_badgeStyles stays file-static here — passed by const& parameter through the entire
// markup-cluster call chain; no cross-TU read needed.

// Width measurement lives in PostProcessGroups: every cachedWidth is read directly from the
// IDWriteTextLayout instance that DrawTextLayout will render. Any standalone MeasureText
// helper would risk a second source of truth (different layout instance → metric drift) —
// not added by design.

// ElementSlot / ResolveElementSlot / MeasureItemWidth / ComputeItemID / the four
// PostProcess*Element helpers / PostProcessGroups all moved to
// src/render/render_layout.cpp. ElementSlot + ResolveElementSlot are header-published in
// render/render_layout.h — the inter-cluster contract between layout-time slot resolution
// and main.cpp's render-time consumers (DrawItem + DrawBadgeSlot / DrawAssetSlot /
// DrawTextSlot / DrawInlineSlot). The 10a-era PostProcessGroups extern is gone; the entire
// cascade is now file-local in render_layout.cpp.

// ─── content.json hot-reload ─────────────────────────────────────────────────
// WriteAtomic (atomic write helper) was retired — flagged in 12a as having zero callers,
// confirmed dead inventory, and removed alongside the FadeLayer cluster as the phase's only
// retirements.

// ShapeInstrumentation struct + g_shapeInst, the per-apply layout shape cache
// (ShapeCacheEntry + g_shapeLayoutCache + g_shapeKeyCount), HashShapeKey,
// BeginApplyShapeCache, EndApplyShapeCache, and ShapePersistentLayout all moved to
// src/render/render_text.cpp. main.cpp reaches them through render/render_text.h (cache
// state is anonymous-namespace-local in the new TU; the instrumentation singleton stays
// header-extern so the per-apply perf log can read its counters). ResetShapeStats() wraps
// both the g_shapeInst reset and the dedupe-tracking map clear so the latter can stay
// private.

// Per-element-type post-process helpers (PostProcessAssetElement / PostProcessTextElement /
// PostProcessInlineElement / PostProcessBadgeElement) + the PostProcessGroups dispatcher +
// ComputeItemID (FNV-1a item identity hash) + MeasureItemWidth (per-item slot accumulator)
// all moved to src/render/render_layout.cpp as anonymous-namespace helpers. ElementSlot +
// ResolveElementSlot were promoted to render/render_layout.h — the inter-cluster contract
// between layout-time slot resolution and main.cpp's render-time consumers (DrawItem + the
// per-type DrawXxxSlot helpers).

// Build a snapshot from disk: read → parse → strict validate → post-process.
// nullopt on ANY failure (file missing, malformed, partial mid-write, empty after parse).
// The worker never publishes a snapshot that doesn't
// pass these gates. PostProcessGroups runs per-zone — each zone gets its own measured tape.
static std::optional<ContentSnapshot> BuildContentSnapshot(
    const wchar_t* path, const std::map<std::wstring, BadgeStyle>& styles,
    IWICImagingFactory* wicForAssets)
{
    auto zones = ParseZones(path, styles);

    // No zones at all means a missing, broken or half-written file: keep what is
    // on screen. A zone without slides is fine — it is simply empty.
    if (zones.empty()) return std::nullopt;

    // Shaping is deferred to the render thread because per-zone formats (created in
    // ComputeAllZoneMetrics) depend on the active profile, which the worker doesn't track.
    // Worker hands off raw zones; render thread shapes them after metrics resolve.
    (void)wicForAssets;
    return ContentSnapshot{ std::move(zones) };
}

// ActiveProfileZones moved to render_layout.cpp (file-local). ResolveWindowHeight moved to
// render_layout.cpp; header-declared in render_layout.h so WinMain + WM_COMMAND callers
// still see it by name.

// Total HWND client height. In editor mode the HWND is g_windowHeight + the editor chrome
// reserve so the toolbar / inspector / status strip / tool rail have a dedicated band below
// the canvas to dock into. In runtime mode (production) the client height is exactly
// g_windowHeight — the live broadcast surface. Called by SetWindowPos sites,
// WM_GETMINMAXINFO, and the editor chrome layout helpers so every consumer reads a single
// canonical value. HWND height in editor mode now reserves the top + bottom shell strips
// around the interior viewport. The interior is itself at least kEditorViewportMinHeightPx
// so small profiles (Profile 3 at 40px) get framing room. Runtime mode is unchanged.
static float EffectiveClientHeight()
{
    if (g_editorMode == EditorMode::LayoutEdit) {
        return kEditorShellTopReservePx
             + EditorViewportHeight()
             + kEditorShellBottomReservePx;
    }
    return g_windowHeight;
}

// Horizontal symmetry partner. The root container IS the window's interior
// content area; in runtime mode HWND width == artboard width, in editor mode
// HWND width = artboard width + left rail + right inspector reserves.
// ArtboardWidth() reads the active profile's containerWidth (with a runtime_
// window.width inherit-default), so this resolver is just "artboardW +
// reserves-if-editor". Mirror of EffectiveClientHeight on the height axis.
static float EffectiveClientWidth()
{
    const float artboardW = ArtboardWidth();
    if (g_editorMode == EditorMode::LayoutEdit) {
        return artboardW
             + kEditorShellLeftReservePx
             + kEditorShellRightReservePx;
    }
    return artboardW;
}

// Resize the HWND to whatever EffectiveClientHeight()/EffectiveClientWidth() currently
// want. Called from every site that flips g_editorMode or mutates the artboard dims
// (g_windowHeight via containerHeight commit, pp.containerWidth via the size.w commit,
// profile switch). Returns true if a resize actually happened (caller may want to
// InvalidateRect after).
//
// the editor window is now vertically resizable, so EffectiveClientHeight() is the MINIMUM
// in editor mode (chrome reserves + min interior viewport), not a hard target. Branch on
// mode:
//   • Runtime mode: height is locked to the profile's canvas — force exact match.
//   • Editor mode: user owns the height — only grow if curH is below the minimum, never
//     shrink. Entering editor mode from runtime always crosses the "below minimum"
//     threshold so the window grows to fit the chrome on entry; profile switches
//     mid-session preserve a user-grown height.
//
// Width is symmetric with height in editor-mode framing (HWND = container + rail +
// inspector reserves) but is NOT user-growable: there is no min/grow asymmetry — the HWND
// width tracks the container width exactly in both modes, adjusted by the horizontal chrome
// reserve when in editor mode.
bool Editor_ApplyWindowSize(HWND hwnd)
{
    if (!hwnd || g_capture.editor) return false;   // an editor capture keeps its set size
    RECT wr; GetWindowRect(hwnd, &wr);
    const int wantH = (int)EffectiveClientHeight();
    const int wantW = (int)EffectiveClientWidth();
    const int curH  = wr.bottom - wr.top;
    const int curW  = wr.right  - wr.left;
    int newH, newW;
    if (g_editorMode == EditorMode::LayoutEdit) {
        // editor-mode HWND target is
        //   max(EffectiveClient*(), g_settings.editor.viewport.size.*)
        // with grow-only entry semantics (preserve curH/curW if already grown beyond the
        // target). EffectiveClient*() is the FLOOR (chrome reserves + artboard wrap);
        // editor.viewport.size.* is the user's last-saved grown viewport size; max(floor,
        // saved) is the target.
        //
        // grow-only: when curH < target we grow to target (entry-from-runtime case);
        // otherwise preserve curH (user has grown the window in this session, don't shrink
        // under them on a mid-session apply call like profile switch or inspector commit).
        // Width gains the symmetric grow-only branch in this slice — pre-fix width snapped
        // to EffectiveClientWidth on every apply, which would have undone any user-grown
        // editor width. Never open larger than the monitor; the canvas scales to fit.
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        const int workW = mi.rcWork.right - mi.rcWork.left;
        const int workH = mi.rcWork.bottom - mi.rcWork.top;
        const int savedH  = g_settings.editor.viewport.size.height;
        const int targetH = std::min(workH, (savedH > wantH) ? savedH : wantH);
        newH = (curH < targetH) ? targetH : curH;

        const int savedW  = g_settings.editor.viewport.size.width;
        const int targetW = std::min(workW, (savedW > wantW) ? savedW : wantW);
        newW = (curW < targetW) ? targetW : curW;
    } else {
        // Runtime: HWND is locked to artboard dims exactly. wantW/wantH are the exact
        // target.
        newH = wantH;
        newW = (wantW > 0) ? wantW : curW;  // pre-load (settings absent) → keep current
    }
    if (curH == newH && curW == newW) return false;
    SetWindowPos(hwnd, nullptr, 0, 0,
                 newW, newH,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    return true;
}

// PROFILE/CANVAS — ClampPosToWorkArea lives in editor_window_chrome (see its header); the
// call sites below use Editor_ClampPosToWorkArea.

// PROFILE/CANVAS — complete the write-only handoff for editor.viewport.position.
// Editor_ApplyWindowSize above uses SWP_NOMOVE for ALL three of its callers because the
// mid-session paths (profile switch, inspector commit) must not teleport the window. The
// Runtime→LayoutEdit transition is the one path where position needs restoring from the
// persisted value, so a fresh launch + F3 lands where the editor was last seen. Separate
// helper rather than a branch inside Editor_ApplyWindowSize so the SWP_NOMOVE invariant is
// preserved for everyone else.
//
// Wired into BOTH F3-enter sites — Editor_DispatchMenuCmd cmd=8 in main.cpp and the F3
// keybind handler in editor_input.cpp — and called AFTER Editor_ApplyWindowSize so the live
// window size feeds the clamp math.
//
// When no editor session has been saved yet the window keeps its place. Either way it is
// clamped to the nearest monitor's work area.
bool Editor_ApplyWindowPositionOnEnter(HWND hwnd)
{
    if (!hwnd) return false;
    // First time in the editor: stay near the strip, but fully on screen.
    const bool saved = g_settings.editor.viewport.size.width  != 0 ||
                       g_settings.editor.viewport.size.height != 0;
    RECT cur; GetWindowRect(hwnd, &cur);
    const int w = cur.right  - cur.left;
    const int h = cur.bottom - cur.top;
    int x = saved ? g_settings.editor.viewport.position.x : cur.left;
    int y = saved ? g_settings.editor.viewport.position.y : cur.top;
    Editor_ClampPosToWorkArea(x, y, w, h);
    if (x == cur.left && y == cur.top) return false;
    SetWindowPos(hwnd, nullptr, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    return true;
}

// EffectiveBrandWidth / EffectiveClockWidth / PrimaryTickerRowHeight / EffectiveBrandHeight
// / EffectiveClockHeight moved to render_layout.cpp. PrimaryTickerRowHeight stays
// file-local; the four public resolvers are declared in render_layout.h so main.cpp's
// Render() + chrome compositor still see them by name.
//
// CarryForwardZoneState moved to render_layout.cpp (file-local) — called only by
// RebuildRuntimeZones, which also moved.

// ResolveZoneEffect moved to render_layout.h as an inline template (Render's applyOccluders
// + bg + late-fade + overlay + shadow loops are foreign consumers). Single source of truth
// for zone-identity → effect-config binding stays unchanged.

// RunSyncPass moved to src/render/render_layout.cpp (header-declared via render_layout.h —
// main.cpp's Render() per-frame loop calls it). RebuildRuntimeZones moved to
// src/render/render_layout.cpp (file-local).
//
// MakeFmt moved to src/render/render_text.cpp. The inline forward declaration that used to
// live here is no longer needed — render/render_text.h is included near the top of this
// file, so MakeFmt is visible everywhere it's called (InitD2D below).

// ComputeAllZoneMetrics / RecomputeCanvas / ShapeAllZonesAndFinalize / ApplyContentSnapshot
// all moved to src/render/render_layout.cpp (file-local in the new TU). TickContentReload
// moved alongside and is header-declared via render_layout.h so main.cpp's Render() can
// still call it. ElementSlot + ResolveElementSlot were promoted to render/render_layout.h
// (DrawItem's foreign-consumer contract).

// Worker thread: polls mtime on its own cadence, builds snapshots, publishes to the pending
// slot. DirectWrite's shared factory + immutable text formats are thread-safe, so MeasureText
// can run here without coordination. Only the published snapshot crosses the boundary.
//
// COM is initialized MTA on this thread (the render thread runs STA) and a dedicated WIC
// factory is created here so asset PNG decoding can happen during snapshot build with the
// correct apartment affinity — no cross-apartment marshalling.
static void ContentWorkerProc()
{
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool comInited = SUCCEEDED(comHr);
    if (comInited) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&g_workerWic))))
            g_workerWic = nullptr;
    }

    FILETIME knownMtime = {};
    if (!g_contentPath.empty()) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(g_contentPath.c_str(), GetFileExInfoStandard, &fad))
            knownMtime = fad.ftLastWriteTime;
    }

    auto drainTrash = []() {
        // Move the queue out under the lock; destruction happens after the lock is released.
        std::vector<std::vector<Zone>> dead;
        {
            std::lock_guard<std::mutex> lk(g_trashMu);
            dead.swap(g_trash);
        }
        // 'dead' goes out of scope here → recursive destructors run on this (worker) thread.
    };

    while (g_workerRun.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lk(g_workerCvMu);
            g_workerCv.wait_for(lk, std::chrono::milliseconds(CONTENT_POLL_MS),
                                [] { return !g_workerRun.load(std::memory_order_acquire); });
        }
        if (!g_workerRun.load(std::memory_order_acquire)) break;

        // Drain any old g_groups vectors handed off by render-thread swaps since last tick.
        drainTrash();

        // pause guard. While the editor owns content.gzl (between first-dirty and
        // Save/Cancel), the worker stops parsing and publishing — the editor's in-memory
        // state is authoritative. The wait_for above still fires so shutdown via
        // g_workerRun remains responsive even when paused. TickContentReload has its own
        // paused-skip on the render side; both belt-and-suspenders.
        if (g_contentWorkerPaused.load(std::memory_order_acquire)) continue;

        if (g_contentPath.empty()) continue;
        if (g_contentRecheck.exchange(false, std::memory_order_acq_rel)) knownMtime = {};

        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(g_contentPath.c_str(), GetFileExInfoStandard, &fad)) continue;
        if (CompareFileTime(&fad.ftLastWriteTime, &knownMtime) == 0) continue;

        // Record mtime regardless of build outcome → a malformed save doesn't retry-storm.
        knownMtime = fad.ftLastWriteTime;
        auto snap = BuildContentSnapshot(g_contentPath.c_str(), g_badgeStyles, g_workerWic);
        if (!snap) continue;

        // Publish; latest snapshot wins if render hasn't picked up the previous one yet.
        {
            std::lock_guard<std::mutex> lk(g_pendingMu);
            g_pendingSnap = std::move(snap);
        }
        WakeRenderThread();
    }

    // Final trash drain on shutdown so we don't leak old vectors into static teardown.
    drainTrash();

    if (g_workerWic) { g_workerWic->Release(); g_workerWic = nullptr; }
    if (comInited) CoUninitialize();
}

static void StartContentWorker()
{
    if (g_workerThread.joinable()) return;
    g_workerRun.store(true, std::memory_order_release);
    g_workerThread = std::thread(ContentWorkerProc);
}

static void StopContentWorker()
{
    if (!g_workerThread.joinable()) return;
    g_workerRun.store(false, std::memory_order_release);
    g_workerCv.notify_all();
    g_workerThread.join();
}

// values-side worker — duplicated shape from ContentWorkerProc above. Differences from the
// content worker (all simpler):
//   • No COM / WIC initialization — values are pure text; no asset decoding.
//   • No trash drain — the values snapshot is a flat map; old maps destruct trivially on
//     swap, on whichever thread does the swap.
//   • Snapshot type is std::map<wstring,wstring> not ContentSnapshot.
//   • Empty-parse is published (not dropped) — an author deleting every <variable> from
//     values.gzl should clear the registry, not leave stale bindings. ParseValuesGzl
//     returns an empty map for "no <variable>"; publishing it makes ResolveVariable return
//     nullptr for every token until something is added back.
static void ValuesWorkerProc()
{
    FILETIME knownMtime = {};
    if (!g_valuesPath.empty()) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(g_valuesPath.c_str(), GetFileExInfoStandard, &fad))
            knownMtime = fad.ftLastWriteTime;
    }

    while (g_valuesWorkerRun.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lk(g_valuesWorkerCvMu);
            g_valuesWorkerCv.wait_for(lk, std::chrono::milliseconds(CONTENT_POLL_MS),
                                      [] { return !g_valuesWorkerRun.load(std::memory_order_acquire); });
        }
        if (!g_valuesWorkerRun.load(std::memory_order_acquire)) break;

        if (g_valuesPath.empty()) continue;

        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(g_valuesPath.c_str(), GetFileExInfoStandard, &fad)) continue;
        if (CompareFileTime(&fad.ftLastWriteTime, &knownMtime) == 0) continue;

        // Record mtime regardless of parse outcome → a malformed save doesn't retry-storm.
        knownMtime = fad.ftLastWriteTime;
        auto snap = ParseValuesGzl(g_valuesPath.c_str());

        // Publish; latest snapshot wins if render hasn't picked up the previous one yet.
        {
            std::lock_guard<std::mutex> lk(g_valuesPendingMu);
            g_valuesPendingSnap = std::move(snap);
        }
        WakeRenderThread();
    }
}

static void StartValuesWorker()
{
    if (g_valuesWorkerThread.joinable()) return;
    g_valuesWorkerRun.store(true, std::memory_order_release);
    g_valuesWorkerThread = std::thread(ValuesWorkerProc);
}

static void StopValuesWorker()
{
    if (!g_valuesWorkerThread.joinable()) return;
    g_valuesWorkerRun.store(false, std::memory_order_release);
    g_valuesWorkerCv.notify_all();
    g_valuesWorkerThread.join();
}

// ─── Text format helper ──────────────────────────────────────────────────────
// MakeFmt moved to src/render/render_text.cpp (text/DirectWrite helpers cluster).
// Header-declared in render/render_text.h.

// EaseInOut moved to render_layout.cpp (anonymous-ns; sole consumer is RenderZone's
// group/item-cycle easing).

// ─── Init ────────────────────────────────────────────────────────────────────
// App-lifecycle orchestrator. Brand shadow + clock fade are populated AFTER the
// invalidation so their cache entries persist into steady-state; reordering them before the
// invalidation wipes those entries and shifts gradBr 5 → 3.
//
// Extracting the D2D-init portions into render_d2d.cpp was attempted (audit and rejected as
// structurally not viable: every line classifies cleanly into D2D-init vs orchestration,
// but no single helper can preserve the load-bearing order. InitD2D + Cleanup are
// designated permanent app-lifecycle orchestrators in main.cpp.
// ─── Where files live ────────────────────────────────────────────────────

// Fonts, icons, images and colors: `assets` next to the exe (a release
// download) or one level up (a build from source). Ends in a backslash.
static const std::wstring& AssetsDir()
{
    static const std::wstring dir = [] {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (wchar_t* sl = wcsrchr(exe, L'\\')) *(sl + 1) = L'\0';
        const std::wstring beside = std::wstring(exe) + L"assets";
        if (GetFileAttributesW(beside.c_str()) != INVALID_FILE_ATTRIBUTES) return beside + L"\\";
        return std::wstring(exe) + L"..\\assets\\";
    }();
    return dir;
}

// Config, settings, profiles and content. The same folder unless
// GLAZELINE_DATA_DIR points elsewhere, which the tests use.
static const std::wstring& DataDir()
{
    static const std::wstring dir = [] {
        wchar_t env[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(L"GLAZELINE_DATA_DIR", env, MAX_PATH);
        return n > 0 && n < MAX_PATH ? std::wstring(env) + L"\\" : AssetsDir();
    }();
    return dir;
}

// colors.json: in the assets folder, or where GLAZELINE_COLORS_PATH points (tests, so a
// test that changes it never touches the shipped file). Read at startup and when content
// reloads; written by the editor's brand Text color.
const std::wstring& ColorsJsonPath()
{
    static const std::wstring path = [] {
        wchar_t env[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(L"GLAZELINE_COLORS_PATH", env, MAX_PATH);
        return n > 0 && n < MAX_PATH ? std::wstring(env) : AssetsDir() + L"colors.json";
    }();
    return path;
}

// ─── Render target and per-profile resources ─────────────────────────────

// Strip capture: the main target is a WIC bitmap the strip's size (an editor capture: the
// window's client size) times the scale. Its DPI is the scale times 96, so layout units stay
// what they are and every draw lands at the scale.
// Software rendering, so the same frame gives the same pixels on every run. Text is
// grayscale: ClearType needs an opaque target and its color fringes are tuned to one screen.
static bool CreateCaptureTarget(HWND hwnd)
{
    RECT rc{};
    if (g_capture.editor) GetClientRect(hwnd, &rc);
    const float unitsW = g_capture.editor ? (float)rc.right  : ArtboardWidth();
    const float unitsH = g_capture.editor ? (float)rc.bottom : g_windowHeight;
    const UINT w = (UINT)std::lround(unitsW * g_capture.scale);
    const UINT h = (UINT)std::lround(unitsH * g_capture.scale);
    if (w == 0 || h == 0) return false;
    if (!g_capture.wic &&
        FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&g_capture.wic))))
        return false;
    if (FAILED(g_capture.wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA,
                                           WICBitmapCacheOnLoad, &g_capture.bitmap)))
        return false;
    const float dpi = kLayoutDpi * g_capture.scale;
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    if (FAILED(g_factory->CreateWicBitmapRenderTarget(g_capture.bitmap, props, &g_rt)))
        return false;
    g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
}

// Create the window's render target and the brushes every pass shares. The
// target is fixed at 96 DPI so one layout unit is always one pixel: layout,
// hit-testing and window sizes all use the same numbers at any display scale.
static bool CreateMainTarget(HWND hwnd)
{
    if (g_capture.active) {
        if (!CreateCaptureTarget(hwnd)) return false;
    } else {
        RECT rc; GetClientRect(hwnd, &rc);
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
        props.dpiX = props.dpiY = 96.0f;
        if (FAILED(g_factory->CreateHwndRenderTarget(
                props, D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(rc.right, rc.bottom)), &g_rtHwnd)))
            return false;
        g_rt = g_rtHwnd;
    }
    if (FAILED(g_rt->CreateSolidColorBrush(COL_WHITE, &g_wBrush)) ||
        FAILED(g_rt->CreateSolidColorBrush(COL_BG, &g_dynBrush)))
        return false;

    // Non-owning views; release stays with ReleaseMainTarget.
    g_renderMain.rtHwnd   = g_rtHwnd;
    g_renderMain.rtBase   = g_rt;
    g_renderMain.dynBrush = g_dynBrush;
    SetActiveRenderContext(g_renderMain);
    return true;
}

// Load the active profile's brand image, if it names one that exists. Without
// an image Render draws the brand text instead.
static void LoadBrandBitmap()
{
    if (g_brandBitmap) { g_brandBitmap->Release(); g_brandBitmap = nullptr; }
    const std::wstring& rel = ActiveBrandChrome().image.path;
    if (!g_wic || !g_rt || rel.empty()) return;

    const std::wstring path = AssetsDir() + L"..\\" + rel;   // paths start with "assets/"
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return;

    // SVGs are rasterized at the size they are drawn.
    const float w = ActiveBrandChrome().image.width > 0.0f ? ActiveBrandChrome().image.width
                                                           : EffectiveBrandWidth();
    IWICBitmapSource* src = IsSvgBasename(rel) ? RasterizeSvg(path.c_str(), w, g_windowHeight, g_wic)
                                               : LoadRasterImage(path.c_str(), g_wic);
    if (!src) return;
    g_rt->CreateBitmapFromWicBitmap(src, nullptr, &g_brandBitmap);
    src->Release();
}

// Everything on the target that depends on colors or the active profile.
static bool BuildMainTargetResources()
{
    RebuildBgBrushes();
    if (!g_zoneFadeLayer) g_rt->CreateLayer(nullptr, &g_zoneFadeLayer);
    LoadBrandBitmap();
    return g_bgBrush != nullptr;
}

static void ReleaseMainTarget()
{
    auto SR = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    SR(g_wBrush); SR(g_dynBrush); SR(g_bgBrush); SR(g_clockBgBrush);
    SR(g_zoneFadeLayer); SR(g_brandBitmap);
    ReleaseChromeCache();
    ReleaseBrushCachesFor(g_renderMain);
    ReleaseAssetBitmapsFor(g_renderMain);
    Editor_SourceCode_ReleaseDeviceResources();
    Editor_Chrome_ReleaseDeviceResources();
    SR(g_rt);
    g_rtHwnd = nullptr;
    g_renderMain.rtHwnd = nullptr;
    g_renderMain.rtBase = nullptr;
    g_renderMain.dynBrush = nullptr;
}

// Text formats for the brand, clock and default content, from the active profile.
static Microsoft::WRL::ComPtr<IDWriteTextLayout> g_brandTextLayout;   // see DrawBrandText

static bool RebuildProfileFonts()
{
    const Typography& T = (g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size())
                              ? g_cfg.profiles[(size_t)g_activeProfileIdx].typography
                              : g_cfg.typography;
    const wchar_t* family = g_fontColl ? T.family.c_str() : L"Segoe UI";
    const auto make = [&](IDWriteTextFormat*& fmt, const FontRole& f, DWRITE_TEXT_ALIGNMENT align) {
        if (IDWriteTextFormat* fresh = MakeFmt(family, g_fontColl, f.weight, f.style, f.size,
                                               align, DWRITE_PARAGRAPH_ALIGNMENT_CENTER)) {
            if (fmt) fmt->Release();
            fmt = fresh;
        }
    };
    make(g_fmtBrand,    T.brand,    ToDWriteAlign(ActiveBrandChrome().alignment));
    make(g_fmtBadge,    T.badge,    DWRITE_TEXT_ALIGNMENT_CENTER);
    make(g_fmtClock,    T.clock,    ToDWriteAlign(ActiveClockChrome().alignment));
    make(g_fmtCarousel, T.carousel, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_brandTextLayout.Reset();
    return g_fmtBrand && g_fmtBadge && g_fmtClock && g_fmtCarousel;
}

// Brand text (the layout's brand_chrome.text, else kDefaultBrandText), shrunk to fit its
// panel when it would otherwise be cut off. The layout is cached until the panel size,
// the text or the font changes; the text is compared each frame, copied only on a change.
static void DrawBrandText(const D2D1_RECT_F& r, ID2D1Brush* brush)
{
    static float s_w = 0.0f, s_h = 0.0f;
    static std::wstring s_text;
    const float w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0.0f || h <= 0.0f) return;
    const std::wstring& authored = ActiveBrandChrome().text;
    const wchar_t* text = authored.empty() ? kDefaultBrandText : authored.c_str();
    if (!g_brandTextLayout || w != s_w || h != s_h || s_text != text) {
        s_w = w; s_h = h;
        s_text = text;
        const UINT32 kLen = (UINT32)s_text.size();
        g_brandTextLayout.Reset();
        if (FAILED(g_dw->CreateTextLayout(s_text.c_str(), kLen, g_fmtBrand, w, h, &g_brandTextLayout))) return;
        g_brandTextLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TEXT_METRICS m{};
        g_brandTextLayout->GetMetrics(&m);
        if (m.width > w)
            g_brandTextLayout->SetFontSize(std::floor(g_fmtBrand->GetFontSize() * w / m.width), { 0, kLen });
    }
    g_rt->DrawTextLayout({ r.left, r.top }, g_brandTextLayout.Get(), brush);
}

// Bring everything outside the layout tree in line with the active profile:
// brand / clock text colors, canvas size, window size, brushes, fonts and brand image. Called when the
// profile is switched and by edits that change the brand or the strip.
void RefreshActiveProfileResources(HWND hwnd)
{
    ResolveActiveWidgetTextColors();
    g_windowHeight = ResolveWindowHeight();
    Editor_ApplyWindowSize(hwnd);
    RebuildProfileFonts();
    if (g_rt) BuildMainTargetResources();
}

// The same without touching the window. Undo and redo use it: they size the window
// themselves, and only when the step being undone or redone changed it. So do edits to the
// brand, the clock and the logo (Editor_RefreshAfterEdit) and Discard, which may also run
// before DirectWrite is up (the slice3 test harness at startup).
void RefreshActiveProfileResourcesKeepWindow()
{
    ResolveActiveWidgetTextColors();
    g_windowHeight = ResolveWindowHeight();
    if (g_dw) RebuildProfileFonts();
    if (g_rt) BuildMainTargetResources();
}

// The start-up step that failed, set by InitD2D just before it returns false. WM_CREATE
// turns it into the error box (StartupFailureText).
enum class StartupStep { None, Graphics, WindowTarget, Text, Fonts, Background };
static StartupStep g_startupFailed = StartupStep::None;

// Test only: GLAZELINE_TEST_FAIL_INIT=graphics | target | text makes that step of InitD2D
// fail without trying it, so the error box can be tested for steps no data can break. Unset,
// it does nothing. Read once.
static bool TestFailInit(const wchar_t* step)
{
    static wchar_t s_fail[16] = {};
    static bool s_read = false;
    if (!s_read) {
        s_read = true;
        const DWORD n = GetEnvironmentVariableW(L"GLAZELINE_TEST_FAIL_INIT", s_fail, 16);
        if (n == 0 || n >= 16) s_fail[0] = L'\0';
    }
    return s_fail[0] && wcscmp(s_fail, step) == 0;
}

// The error box's text for the failed step, in plain words, with what to try.
static std::wstring StartupFailureText()
{
    const bool haveLayout = g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size();
    const std::wstring layout = haveLayout
        ? L"the layout \"" + g_cfg.profiles[(size_t)g_activeProfileIdx].name + L"\""
        : std::wstring(L"the layout");
    std::wstring why;
    switch (g_startupFailed) {
    case StartupStep::Graphics:
        why = L"It could not set up Windows graphics (Direct2D). Updating the graphics driver "
              L"or restarting Windows may help.";
        break;
    case StartupStep::WindowTarget:
        why = L"It could not set up drawing in its window. Updating the graphics driver "
              L"or restarting Windows may help.";
        break;
    case StartupStep::Text:
        why = L"It could not set up Windows text drawing (DirectWrite). Restarting Windows may help.";
        break;
    case StartupStep::Fonts:
        why = L"It could not load the fonts for " + layout + L". Check the layout's font "
              L"settings: every font size must be greater than zero.";
        break;
    case StartupStep::Background:
        why = (g_windowHeight <= 0.0f)
            ? L"It could not draw the strip's background because " + layout + L" has no "
              L"height. Give the layout a height greater than zero."
            : std::wstring(L"It could not use the background colors in colors.json. Check the "
                           L"background colors there.");
        break;
    default:
        why = L"Its graphics could not be set up.";
        break;
    }
    return L"Glazeline could not start.\n\n" + why;
}

static bool InitD2D(HWND hwnd)
{
    if (TestFailInit(L"graphics") ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_factory))) {
        g_startupFailed = StartupStep::Graphics;
        return false;
    }
    if (TestFailInit(L"target") || !CreateMainTarget(hwnd)) {
        g_startupFailed = StartupStep::WindowTarget;
        return false;
    }
    if (TestFailInit(L"text") ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory), (IUnknown**)&g_dw))) {
        g_startupFailed = StartupStep::Text;
        return false;
    }
    // WIC for PNG decoding. Failure is non-fatal — we just won't be able to load PNG logos.
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&g_wic));

    // Shared SVG rasterizer (D3D11 + D2D 1.1 multi-threaded factory). Set up before brand
    // logo / asset loading so any .svg referenced at startup gets rasterized in the same
    // pass as PNGs. Failure leaves g_d2dCtx5 null, which makes RasterizeSvg a no-op — SVG
    // assets will silently fall through to the empty-spacer path without breaking layout.
    InitSvgRasterizer();

    wchar_t exeDir[MAX_PATH];
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    if (wchar_t* sl = wcsrchr(exeDir, L'\\')) *(sl + 1) = L'\0';

    wchar_t fontDir[MAX_PATH]; wcscpy_s(fontDir, AssetsDir().c_str()); wcscat_s(fontDir, L"fonts\\");
    g_fontColl       = LoadFontCollection(g_dw, fontDir);
    g_fontCollEditor = LoadFontCollectionEditor(g_dw, fontDir);
    // Font-family: snapshot the machine's installed font collection once at startup.
    // Read-only after this; per-zone family resolution in ComputeAllZoneMetrics queries it
    // via FindFamilyName. Null-tolerated.
    g_dw->GetSystemFontCollection(&g_sysColl, FALSE);

    // Editor/dev chrome family. Decoupled from content typography so per-profile
    // typography.family changes can't bleed into editor surfaces. Falls back to Segoe UI
    // only if the editor collection failed to load entirely (asset directory missing).
    const wchar_t* editorFamily = g_fontCollEditor ? L"Geist" : L"Segoe UI";
    IDWriteFontCollection* editorColl = g_fontCollEditor;

    if (!RebuildProfileFonts()) {
        g_startupFailed = StartupStep::Fonts;
        return false;
    }

    // debug-overlay label format. Tiny, leading-aligned, paragraph-top. Not gated on
    // g_debugOverlay — creating it once is ~free and lets the toggle flip without re-init.
    // editor/dev chrome — Geist.
    g_fmtDebug = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, 11.0f,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    // Inspector typography. Two-tier hierarchy: tiny bold for SECTION HEADERS,
    // slightly-larger medium for values.
    g_fmtInspectorHead = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                 DWRITE_FONT_STYLE_NORMAL, 10.0f,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g_fmtInspectorVal  = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_MEDIUM,
                                 DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g_fmtGlyphCenter   = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_MEDIUM,
                                 DWRITE_FONT_STYLE_NORMAL, 14.0f,
                                 DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    // 13px Medium, centered both axes — for pills/chips.
    g_fmtPillCenter    = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_MEDIUM,
                                 DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                 DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    // modal title — Bold 13pt, matching the body's 13pt so the title and body read as a
    // unified weight hierarchy rather than a size-mismatched header. Geist-Bold is in
    // g_fontCollEditor (loaded alongside Regular/Medium/SemiBold/ExtraBold in
    // LoadFontCollectionEditor).
    g_fmtModalTitle    = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_BOLD,
                                 DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // ─── Design-system type scale (foundation slice) ──────────────────────
    // Weight hierarchy: SemiBold headers / Regular labels / Medium values. 11/13/13/11
    // sizes (header / label / value / caption). Header gets uppercase + letterspacing
    // applied at draw time (CreateTextLayout + SetCharacterSpacing) because
    // IDWriteTextFormat carries no transform. All four anchored to ~13 body; Caption (11)
    // matches Header size for visual rhythm at the secondary tier.
    g_fmtInspectorHeader  = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                    DWRITE_FONT_STYLE_NORMAL, 11.0f,
                                    DWRITE_TEXT_ALIGNMENT_LEADING,
                                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g_fmtInspectorLabel   = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_NORMAL,
                                    DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                    DWRITE_TEXT_ALIGNMENT_LEADING,
                                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    // Value tier: SemiBold (was Medium) — heavier value digits read
    // strongly against the Regular labels in the same row, reinforcing
    // the "value is the data, label is the tag" hierarchy. Tabular
    // figures (g_typoTnum) still apply at the layout sites; weight is
    // independent of the tnum advance width.
    g_fmtInspectorValue   = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                    DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                    DWRITE_TEXT_ALIGNMENT_LEADING,
                                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g_fmtInspectorCaption = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_MEDIUM,
                                    DWRITE_FONT_STYLE_NORMAL, 11.0f,
                                    DWRITE_TEXT_ALIGNMENT_LEADING,
                                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    // in-field prefix labels (W/H/X/Y/ROLE/ID) render at ExtraBold weight to read as
    // heavy-but-quiet tags against the value (paired with the dim th.inspectorKey color at
    // draw time). 13 pt matches the Label tier size so the prefix slot's vertical center
    // aligns with the field's value glyphs. LEADING + CENTER format defaults; callers
    // right-align within the slot via per-call IDWriteTextLayout SetTextAlignment.
    g_fmtInspectorPrefix  = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_EXTRA_BOLD,
                                    DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                    DWRITE_TEXT_ALIGNMENT_LEADING,
                                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);


    // Hex-mono format; renamed from g_fmtPickerHexMono at the gradient-stop list addition —
    // N=2 promotion). SemiBold 13 Geist Mono for fixed-width hex displays. Spec-matched to
    // g_fmtInspectorValue so the swap is metric-for-metric except for the fixed-width glyph
    // cell. Family literal "Geist Mono" — resolved by the editor collection's family-name
    // lookup (render_text.cpp's LoadFontCollectionEditor registers the five Mono weights).
    // MakeFmt falls back to Segoe UI on lookup failure (e.g., if a .ttf is missing); silent
    // — surfaces as a proportional hex display instead of mono, but semantics intact.
    g_fmtHexMono          = MakeFmt(L"Geist Mono", editorColl, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                     DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                     DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // Geist Mono Regular 12px for the inspector's source card. Wraps long lines instead of
    // clipping them (MakeFmt's default is NO_WRAP).
    constexpr float kCodeMonoSize = 12.0f;
    g_fmtCodeMono         = MakeFmt(L"Geist Mono", editorColl, DWRITE_FONT_WEIGHT_REGULAR,
                                     DWRITE_FONT_STYLE_NORMAL, kCodeMonoSize,
                                     DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    if (g_fmtCodeMono) g_fmtCodeMono->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);

    // Geist Medium 13px (matches the editor's body-tier readability target). MakeFmt sets
    // NO_WRAP by default; we override to EMERGENCY_BREAK (wraps at natural break points;
    // breaks long unbreakable runs at character boundaries) and UNIFORM line spacing at
    // 18px so wrapped body lines sit on a predictable rhythm. Format is built once at
    // startup and released alongside the other inspector fmts at Cleanup.
    g_fmtContentPanelBody = MakeFmt(editorFamily, editorColl, DWRITE_FONT_WEIGHT_MEDIUM,
                                    DWRITE_FONT_STYLE_NORMAL, 13.0f,
                                    DWRITE_TEXT_ALIGNMENT_LEADING,
                                    DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    if (g_fmtContentPanelBody) {
        g_fmtContentPanelBody->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        g_fmtContentPanelBody->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM,
                                               18.0f /*lineHeight*/,
                                               14.0f /*baseline*/);
    }

    // OpenType "tnum" — tabular figures, locked into the Value tier. Applied per-layout
    // (DirectWrite's typography is layout-level, not format-level) in every numeric value
    // draw site so stacked digit columns advance uniformly regardless of glyph. Silently
    // degrades to proportional figures if the active font lacks the feature — Geist ships
    // with tnum, so the lookup hits.
    if (g_dw) {
        if (SUCCEEDED(g_dw->CreateTypography(&g_typoTnum)) && g_typoTnum) {
            DWRITE_FONT_FEATURE f{};
            f.nameTag   = DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES;
            f.parameter = 1;
            g_typoTnum->AddFontFeature(f);
        }
    }

    // Load colors first so background brushes are built from colors.json values
    g_badgeStyles = LoadColors(ColorsJsonPath().c_str());
    ResolveActiveWidgetTextColors();   // the active layout's brand / clock text colors

    if (!BuildMainTargetResources()) {
        g_startupFailed = StartupStep::Background;
        return false;
    }

    // pre-warm the editor-chrome icon cache. Eight Lucide SVGs from assets/icons/ are
    // rasterized white (via the currentColor → #FFFFFF substitution in PreprocessSvgForD2D
    // Step 4) and pre-uploaded to g_assetBitmaps under their basename keys, so the editor's
    // first frame has icons ready with no first-render stutter or empty slots.
    //
    // State theming (active / idle / hover / placeholder-dim) happens at draw time via
    // DrawBitmap's opacity parameter — ONE neutral-white cache entry per icon (audit
    // decision: g_rt is D2D 1.0 HwndRenderTarget and cannot tint at draw, but the cool-warm
    // hue separation between railBtnIdle and railBtnActiveText is below the perceptual
    // threshold at 16–18 px on a dark panel). Per-color caching is preserved as a
    // documented future capability path: rasterize per (basename, target color) and use a
    // composite key — adds ~25 LOC and ~3× the cache entries, only worth it if hue
    // precision ever becomes load-bearing.
    //
    // Pre-loading on the render thread keeps the editor chrome render functions simple —
    // pure cache lookup, no lazy WIC→GPU upload, no WIC factory plumbing into
    // editor_chrome.cpp. Cost: 8 SVG rasterizations × ~72×72 px GPU bitmaps ≈ 165 KB GPU
    // memory, one-shot at startup. Survives content reloads and profile switches.
    if (g_wic && g_rt) {
        wchar_t iconsDir[MAX_PATH];
        wcscpy_s(iconsDir, AssetsDir().c_str());
        wcscat_s(iconsDir, L"icons\\");

        struct ChromeIcon { const wchar_t* basename; float displayPx; };
        static const ChromeIcon kChromeIcons[] = {
            // Tool rail (18 px)
            { L"mouse-pointer.svg",       18.0f },  // Select
            { L"arrow-up.svg",            18.0f },  // Cycle Prev
            { L"arrow-down.svg",          18.0f },  // Cycle Next
            { L"x.svg",                   18.0f },  // Clear selection
            { L"plus.svg",                18.0f },  // Add zone
            { L"container.svg",           18.0f },  // Add container
            { L"trash-2.svg",             18.0f },  // Delete
            // Toolbar profile chevron (12 px)
            { L"chevron-down.svg",        12.0f },
            // toolbar undo / redo icon buttons (16 px). Larger than the chevron (which is
            // an affordance, not the primary content) so the button reads as a real action
            // target.
            { L"undo.svg",                16.0f },
            { L"redo.svg",                16.0f },
            // Inspector GRID pill prefixes (16 px) — rendered
            // left-aligned in the 20-px prefix slot of the four
            // R/C/r/c pills. Sized to match the visual weight of the
            // ExtraBold text glyph they replace; left-anchored so
            // the perceived gap between prefix mark and value digit
            // matches the X/Y/W/H text-prefix rows.
            //   • rows-2 / columns-2 → R/C counts (top row).
            //   • between-horizontal-start / between-vertical-start
            //     → r/c gaps (bottom row). Glyph reads as "the
            //     spacing between two stacked / side-by-side blocks"
            //     — semantically gap-specific, distinct from the
            //     count icons.
            // Single neutral-white cache entry per basename; the
            // inspector applies a dim opacity at draw time so the
            // icon reads at the same tone as the inspectorKey
            // prefix-text color.
            { L"rows-2.svg",                       16.0f },
            { L"columns-2.svg",                    16.0f },
            { L"between-horizontal-start.svg",     16.0f },
            { L"between-vertical-start.svg",       16.0f },
        };

        for (const auto& ic : kChromeIcons) {
            wchar_t full[MAX_PATH];
            wcscpy_s(full, iconsDir);
            wcscat_s(full, ic.basename);
            DWORD attr = GetFileAttributesW(full);
            if (attr == INVALID_FILE_ATTRIBUTES ||
                (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                // Missing — rail / chevron fall back to the legacy Unicode
                // glyph at render time so the chrome stays visually intact.
                continue;
            }
            IWICBitmapSource* wicSrc =
                RasterizeSvg(full, ic.displayPx, ic.displayPx, g_wic);
            if (!wicSrc) continue;

            ID2D1Bitmap* gpu = nullptr;
            if (SUCCEEDED(g_rt->CreateBitmapFromWicBitmap(wicSrc, nullptr, &gpu))
                && gpu)
            {
                // eager seed of main's per-context cache. InitD2D runs before any peer
                // context exists; g_render Active == &g_renderMain by construction, so
                // naming the target explicitly here makes the eager-vs-lazy distinction
                // grep-evident.
                g_renderMain.assetBitmaps[ic.basename] = gpu;
            }
            // Also seed the WIC cache so any future EnsureAssetLoaded with
            // the same basename is idempotent. The lock is defensive — at
            // this point in InitD2D no other thread should touch the cache,
            // but g_wicCache is shared with the worker (hot reload).
            {
                std::lock_guard<std::mutex> lk(g_assetMu);
                auto [it, inserted] = g_wicCache.emplace(ic.basename, wicSrc);
                if (!inserted) wicSrc->Release();  // race-defensive
            }
        }
    }

    // Resolve the content source. Markup (.gzl) wins over JSON if both exist —
    // simplest non-ambiguous precedence, and aligns with the migration direction.
    // Resolved once at startup; the hot-reload watcher polls whichever file we
    // chose. Authors who add a content.gzl mid-session restart the app.
    wchar_t contentPathGzl[MAX_PATH];  wcscpy_s(contentPathGzl, DataDir().c_str()); wcscat_s(contentPathGzl, L"content.gzl");
    wchar_t contentPathJson[MAX_PATH]; wcscpy_s(contentPathJson, DataDir().c_str()); wcscat_s(contentPathJson, L"content.json");
    DWORD gzlAttrs = GetFileAttributesW(contentPathGzl);
    if (gzlAttrs != INVALID_FILE_ATTRIBUTES && !(gzlAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        g_contentPath = contentPathGzl;
    } else {
        g_contentPath = contentPathJson;
    }

    // values.gzl — runtime-mutable token→value source. Always assets/values.gzl (no JSON
    // fallback; this is a new format that ships markup-only). Worker poll target is this
    // path; the values worker gracefully no-ops if the file is absent (GetFileAttributesEx
    // returns FALSE → poll cycle continues).
    {
        wchar_t valuesPath[MAX_PATH];
        wcscpy_s(valuesPath, DataDir().c_str());
        wcscat_s(valuesPath, L"values.gzl");
        g_valuesPath = valuesPath;
    }

    // Asset elements (type:"asset") resolve src against this dir, then assets\icons\. Trailing backslash so the
    // helper can simply concatenate basename. Resolved here so both render-thread initial
    // load and worker-thread hot-reload see the same path.
    {
        wchar_t imageDir[MAX_PATH];
        wcscpy_s(imageDir, AssetsDir().c_str());
        wcscat_s(imageDir, L"images\\");
        g_assetsImageDir = imageDir;
    }

    // Parse content into the CACHE (g_contentZones), not directly into g_zones. The runtime
    // zone list is derived from this cache by RebuildRuntimeZones, factoring in the active
    // profile. capture the top-of-file comment block BEFORE the parse so Content_Save's
    // serialized output preserves it across editor round-trips. The parser discards
    // comments via MSkipWSAndComments; without this side-channel, the test-fixture banner
    // would be lost on the first save.
    //
    // BINARY mode is load-bearing: text-mode ifstream on Windows strips CR before LF, so a
    // CRLF-terminated header would land in memory as LF-only and the round-trip would emit
    // a mixed-newline file (LF header + CRLF zone body). content.gzl uses CRLF; preserve
    // it.
    {
        std::ifstream cf(g_contentPath.c_str(), std::ios::binary);
        if (cf.is_open()) {
            std::string raw((std::istreambuf_iterator<char>(cf)),
                             std::istreambuf_iterator<char>());
            int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), (int)raw.size(),
                                            nullptr, 0);
            if (wlen > 0) {
                std::wstring wsrc((size_t)wlen, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), (int)raw.size(),
                                     &wsrc[0], wlen);
                g_contentHeader = ExtractHeaderText(wsrc);
            }
        }
    }
    g_contentZones = ParseZones(g_contentPath.c_str(), g_badgeStyles);

    // Fallback when the content source is missing/empty: synthesize a single default zone with
    // two built-in groups so the app still renders something useful out of the box.
    if (g_contentZones.empty()) {
        Zone def;
        def.id     = L"main";
        def.x      = def.baseX      = 0.0f;
        def.y      = def.baseY      = 0.0f;
        def.width  = def.baseWidth  = 1.0f;
        def.height = def.baseHeight = 1.0f;
        {
            CarouselGroup grp;
            Slide ci;
            Element e; e.type = ElemType::Text; e.text = L"WELCOME TO GLAZELINE!";
            ci.elements.push_back(e);
            grp.slides.push_back(std::move(ci));
            def.groups.push_back(std::move(grp));
        }
        {
            CarouselGroup grp;
            Slide ci;
            BadgeStyle as; as.bg.solid = {0.831f, 0.329f, 0.0f, 1.0f};
            Element b; b.type = ElemType::Badge; b.text = L"ALERT"; b.style = as;
            // Welcome message names the actual resolved content path so the
            // hint matches reality whether the user is on .gzl or .json.
            std::wstring filename = L"assets/content.json";
            size_t sep = g_contentPath.find_last_of(L"/\\");
            std::wstring base = (sep == std::wstring::npos) ? g_contentPath
                                                            : g_contentPath.substr(sep + 1);
            if (!base.empty()) filename = L"assets/" + base;
            Element t; t.type = ElemType::Text; t.text = L"ADD ITEMS TO " + filename;
            ci.elements.push_back(b); ci.elements.push_back(t);
            grp.slides.push_back(std::move(ci));
            def.groups.push_back(std::move(grp));
        }
        g_contentZones.push_back(std::move(def));
    }

    // LOAD-BEARING: sync-seed the variable values registry from values.gzl BEFORE the first
    // ApplyFullLayoutPipeline. The pipeline's shape pass calls ResolveVariable on every
    // Variable element; without this seed the registry is empty → every Variable falls
    // through to the "@tokenId" fallback for the first ~400ms until the values worker's
    // first poll cycle lands. SeedVariableValues swaps the registry without running the
    // pipeline (which the explicit call below does next). E2 analog to E1's keepalive-cache
    // trap — an init-order discipline that's load-bearing for first-frame correctness.
    SeedVariableValues(ParseValuesGzl(g_valuesPath.c_str()));

    // Initial-load shaping happens on the render thread (single shaping codepath shared with
    // hot reload and profile switch). The pipeline helper runs the same 5-call sequence
    // every other reapply site uses (see ApplyFullLayoutPipeline).
    ApplyFullLayoutPipeline();
    g_lastTime = std::chrono::steady_clock::now();

    // All shared resources are now ready; safe to start the background reload workers.
    // A capture draws the files as they were at start, so nothing lands mid-capture.
    if (!g_capture.active) {
        StartContentWorker();
        StartValuesWorker();
    }
    return true;
}

// ─── Cleanup ─────────────────────────────────────────────────────────────────
// App-lifecycle orchestrator (sibling to InitD2D). Cleanup classifies cleanly on its own —
// orchestration prefix (StopContentWorker + pendingSnap / zones / contentZones / trash
// drops) followed by a single D2D-teardown block that could absorb into a hypothetical
// ShutdownD2DGraphics helper. BUT Cleanup stays paired with InitD2D: splitting Cleanup
// alone would publish a half-helper without its Init sibling, and InitD2D itself is not
// viable to extract (see banner above).
//
// (audit considered and rejected the joint move. InitD2D + Cleanup are designated permanent
// app-lifecycle orchestrators in main.cpp.
static void Cleanup()
{
    // Join the workers BEFORE releasing DirectWrite/D2D — content worker may be
    // mid-build using g_dw/g_fmts; values worker has no D2D dependency but joining
    // both here keeps shutdown ordering trivially symmetric with start-up.
    StopContentWorker();
    StopValuesWorker();

    // Drop all Zone containers explicitly so the IDWriteTextLayout objects they own
    // get Released NOW, while their parent factories are still alive. Static destruction of
    // these globals would otherwise run after Cleanup releases g_dw → use-after-free.
    g_pendingSnap.reset();
    g_zones.clear();
    g_zones.shrink_to_fit();
    g_contentZones.clear();
    g_contentZones.shrink_to_fit();
    {
        std::lock_guard<std::mutex> lk(g_trashMu);
        g_trash.clear();
    }

    auto SR = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    SR(g_fmtBrand); SR(g_fmtBadge); SR(g_fmtClock); SR(g_fmtCarousel); SR(g_fmtDebug);
    SR(g_fmtInspectorHead); SR(g_fmtInspectorVal); SR(g_fmtGlyphCenter); SR(g_fmtPillCenter);
    SR(g_fmtModalTitle);
    SR(g_fmtInspectorHeader); SR(g_fmtInspectorLabel); SR(g_fmtInspectorValue); SR(g_fmtInspectorCaption); SR(g_fmtInspectorPrefix);
    SR(g_fmtHexMono);         // Hex-mono format (picker + gradient-stop list)
    Editor_Inspector_ReleaseFormats();   // inspector panel title format
    SR(g_fmtContentPanelBody);
    SR(g_fmtCodeMono);        // Source card mono format
    SR(g_typoTnum);
    SR(g_wic);
    g_brandTextLayout.Reset();

    // Layout cache should already be empty (drained at the end of every
    // ShapeAllZonesAndFinalize), but defensively release in case shutdown
    // raced an in-flight apply that didn't reach EndApplyShapeCache.
    EndApplyShapeCache();

    ReleaseMainTarget();

    // WIC sources may have been written by either thread; the workers are joined above.
    {
        std::lock_guard<std::mutex> lk(g_assetMu);
        for (auto& kv : g_wicCache) if (kv.second) kv.second->Release();
        g_wicCache.clear();
    }

    // SVG rasterizer stack. Order matters: context → device → factory → D3D. Implementation
    // lives in render_assets.cpp.
    ShutdownSvgRasterizer();

    SR(g_sysColl);
    SR(g_fontColl); SR(g_fontCollEditor); SR(g_dw); SR(g_factory);
}

// ─── per-frame render leaves relocated ──────────────
// The following helpers moved to src/render/render_layout.{h,cpp}:
//
//   File-local in render_layout.cpp (anonymous namespace):
//     • GetCachedSolidBrush        text-color cache (callee-sweep find; sole consumer is
//       DrawTextSegment)
//     • EaseInOut                  animation curve (RenderZone consumer)
//     • ComputeEffectAlpha         Breathing-effect alpha dispatch
//     • DrawTextSegment            single text run
//     • DrawBadgeSlot              per-element-type leaf renderers DrawAssetSlot
//       DrawTextSlot DrawInlineSlot
//     • DrawItem                   per-slide element walk + viewport culling
//     • FadeLayer / Push / Pop /   DEAD CODE (verified by repo-wide grep: PaintFadedSolidBg
//       zero callers, zero function-pointer literals, no GetProcAddress/dlsym).
//
//   Header-published (render_layout.h):
//     • ResolveZoneEffect          template, inline — Render()'s applyOccluders + bg +
//       late-fade + overlay + shadow loops consume.
//     • ZoneActualRect             a zone's drawn rect (its compiled rect).
//     • SnappedZoneRight / Left    inline; pixel-snap rule for join columns
//       (1-pixel-flicker SSOT).
//     • UpdateZone                 per-frame zone state advance.
//     • RenderZone                 per-zone draw inside its effective rect.
//
// Render() in main.cpp continues to orchestrate the per-frame sequence (TickContentReload →
// UpdateZone × N → RunSyncPass → per-zone bg+content interleaved → clock chrome → late fade
// strips → per-region overlays → drop shadows → brand chrome → transitions). Only the
// leaves moved.
//
// 12c published surface is tighter than the framing audit anticipated: DrawItem /
// DrawXxxSlot / DrawTextSegment / ComputeEffectAlpha / EaseInOut / GetCachedSolidBrush stay
// file-local — RenderZone is the only render-cluster public entry that calls into the
// per-element render cascade.

// ─── Frame render ────────────────────────────────────────────────────────────
// PerfNow / PerfFreq / PerfUs (sub-microsecond QPC wrappers) moved to
// src/render/frame_perf.h as header-inline. Reachable from any TU that includes
// "render/frame_perf.h".

// DrawEditorPanel + DrawLabelChip moved to editor/editor_chrome.cpp; overlay + chrome reach
// them through editor/editor_chrome.h.

// ─── layout debug overlay ──────────────────────────────────────────
// Pure visualization layer. Reads p.debugRects (populated as a side-output of
// CompileLayoutNode); writes no state. Drawn between the main content/chrome and EndDraw so
// it appears on top of everything.
//
// Forward decl: RenderEditorChrome (selection halo + brackets + handles + drag preview) is
// defined alongside the editor helpers near WndProc; Render (above) calls it through this
// prototype. Inspector / status strip / toolbar / tool rail render entry points come via
// editor/editor_chrome.h.
static void RenderEditorChrome(const DisplayProfile& p, float winW, float winH, float dt);

// RenderLayoutDebugOverlay moved to editor/editor_overlay.cpp. Its forward declaration
// lives in editor/editor_overlay.h alongside the constants + externs the function needs;
// this is the only main.cpp surface the move leaves behind.

// First launch only: how to reach the menu and the editor. Shown over the strip
// for a few seconds, gone for good once the editor has been opened.
static bool g_firstRun = false;

static void RenderFirstRunHint(float w, float h)
{
    static const double start = g_animTime;
    constexpr double kShowFor = 12.0, kFade = 0.4;   // seconds
    const double t = g_animTime - start;
    if (!g_firstRun || t >= kShowFor || !g_fmtPillCenter) return;
    const float fade = (float)std::clamp(std::min(t, kShowFor - t) / kFade, 0.0, 1.0);

    static constexpr wchar_t kText[] = L"Right-click for options  ·  F3 to edit";
    constexpr float kWidth = 320.0f, kHeight = 24.0f;
    const D2D1_RECT_F r = { (w - kWidth) * 0.5f, (h - kHeight) * 0.5f,
                            (w + kWidth) * 0.5f, (h + kHeight) * 0.5f };
    g_dynBrush->SetColor(D2D1::ColorF(0.05f, 0.06f, 0.08f, 0.94f * fade));
    g_rt->FillRoundedRectangle({ r, kHeight * 0.5f, kHeight * 0.5f }, g_dynBrush);
    g_dynBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, fade));
    g_rt->DrawTextW(kText, (UINT32)std::size(kText) - 1, g_fmtPillCenter, r, g_dynBrush);
}

// ─── Clock text ──────────────────────────────────────────────────────────────
// clock_chrome.hours (12 | 24) and clock_chrome.seconds. 12 h drops the hour's leading zero
// ("9:41 PM", "9:41:07 PM"); 24 h keeps it ("09:41", "21:41:07"). With seconds on, the
// editor's half-second wall tick (kEditorTickMs) already lands a frame on every second, and
// the broadcast strip draws every frame, so no extra redraw is needed.
static constexpr size_t kClockTextCap   = 32;
static constexpr int    kClockHours24   = 24;
static const wchar_t* FormatClockText(const struct tm& tm, const ClockChromeDetails& cc,
                                      wchar_t (&buf)[kClockTextCap])
{
    const bool h24 = cc.hours == kClockHours24;
    const wchar_t* fmt = h24 ? (cc.seconds ? L"%H:%M:%S"    : L"%H:%M")
                             : (cc.seconds ? L"%I:%M:%S %p" : L"%I:%M %p");
    if (wcsftime(buf, kClockTextCap, fmt, &tm) == 0) buf[0] = L'\0';
    return (!h24 && buf[0] == L'0') ? buf + 1 : buf;
}

extern bool Editor_InspectorTraceEnabled();

// Test trace: "[glazeline] clock-text text="9:41 PM"" each time the clock's text changes.
static void TraceClockText(const wchar_t* text)
{
    if (!Editor_InspectorTraceEnabled()) return;
    static wchar_t s_last[kClockTextCap] = {};
    if (wcscmp(s_last, text) == 0) return;
    wcscpy_s(s_last, text);
    wchar_t line[kClockTextCap + 40];
    swprintf_s(line, L"[glazeline] clock-text text=\"%ls\"\n", text);
    Editor_InspectorTrace(line);
}

// Test trace: the brand and clock a frame draws (canvas pixels: left, top, width, height), for the
// first kWidgetProbeFrames frames after startup and after each layout switch, and for any
// frame drawn while the active layout's strip has not compiled (once until it has).
//   frame-widgets n=N layout="name" compiled=C compiled_w=CW artboard_w=AW brand=X,Y,W,H clock=X,Y,W,H
// compiled_w is the width the strip was compiled against; it must equal artboard_w.
static void TraceFrameWidgets(const D2D1_RECT_F& brand, const D2D1_RECT_F& clock, float artboardW)
{
    if (!Editor_InspectorTraceEnabled()) return;
    constexpr int kWidgetProbeFrames = 5;
    constexpr int kNoFrameYet = -2;   // g_activeProfileIdx is -1 with no layout, never -2
    static int  s_layout = kNoFrameYet;
    static int  s_frames = 0;
    static bool s_toldUncompiled = false;
    if (g_activeProfileIdx != s_layout) { s_layout = g_activeProfileIdx; s_frames = 0; s_toldUncompiled = false; }
    const DisplayProfile* p = (g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size())
                                  ? &g_cfg.profiles[(size_t)g_activeProfileIdx] : nullptr;
    const bool compiled = !p || p->widgets.valid;
    if (compiled) s_toldUncompiled = false;
    const bool probing = s_frames < kWidgetProbeFrames;
    if (!probing && (compiled || s_toldUncompiled)) return;
    if (probing) ++s_frames;   // n stops at kWidgetProbeFrames (a later uncompiled frame repeats it)
    if (!compiled) s_toldUncompiled = true;
    wchar_t line[320];
    swprintf_s(line, L"[glazeline] frame-widgets n=%d layout=\"%ls\" compiled=%d compiled_w=%d artboard_w=%d "
                     L"brand=%d,%d,%d,%d clock=%d,%d,%d,%d\n",
               s_frames, p ? p->name.c_str() : L"", compiled ? 1 : 0,
               p ? (int)std::lround(p->widgets.stripW) : (int)std::lround(artboardW),
               (int)std::lround(artboardW),
               (int)std::lround(brand.left), (int)std::lround(brand.top),
               (int)std::lround(brand.right - brand.left), (int)std::lround(brand.bottom - brand.top),
               (int)std::lround(clock.left), (int)std::lround(clock.top),
               (int)std::lround(clock.right - clock.left), (int)std::lround(clock.bottom - clock.top));
    Editor_InspectorTrace(line);
}

// Test trace, re-emitted only when something changed: where each zone's content comes to
// rest (its effective rect: the widget gap, the widget fades and shadow and its own fade
// taken off) and the band
// between the widgets, in canvas pixels.
//   zone-rest zone="id" left=L right=R band_left=BL band_right=BR
static void TraceZoneRest(const std::vector<Zone>& zones, const std::vector<D2D1_RECT_F>& rest,
                          float bandL, float bandR)
{
    if (!Editor_InspectorTraceEnabled()) return;
    static std::wstring s_last;
    std::wstring all;
    wchar_t line[256];
    for (size_t i = 0; i < zones.size() && i < rest.size(); ++i) {
        swprintf_s(line, L"[glazeline] zone-rest zone=\"%ls\" left=%d right=%d band_left=%d band_right=%d\n",
                   zones[i].id.c_str(), (int)std::lround(rest[i].left), (int)std::lround(rest[i].right),
                   (int)std::lround(bandL), (int)std::lround(bandR));
        all += line;
    }
    if (all == s_last) return;
    s_last = all;
    size_t start = 0;
    while (start < all.size()) {
        const size_t end = all.find(L'\n', start);
        Editor_InspectorTrace(all.substr(start, end - start + 1).c_str());
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
}

// ─── Retained editor chrome: frame choice and the cached picture ────────────────
static ChromeKey MakeChromeKey(const EditorViewport& vp, bool contentMode)
{
    ChromeKey k;
    if (g_rt) k.pixels = g_rt->GetPixelSize();
    k.viewport    = vp.viewportRect;
    k.origin      = vp.contentOrigin;
    k.scale       = vp.effectiveScale;
    k.contentMode = contentMode;
    k.profile     = g_activeProfileIdx;
    k.select      = g_editorSelectIdx;
    k.hover       = g_editorHoverIdx;
    k.chromeSel   = (int)g_editorChromeSel;
    k.overlay     = g_debugOverlay;
    k.grid        = g_editorGrid;
    k.gaps        = g_editorGaps;
    return k;
}

// Has the content file's problem (shown on the status line) changed since the cached
// picture? Checked twice a second, like the status line itself.
static bool ContentProblemChanged()
{
    static constexpr double kPollSec = 0.45;   // a little under the editor's half-second tick
    static double       s_nextPoll = 0.0;
    static std::wstring s_seen;
    if (g_animTime < s_nextPoll) return false;
    s_nextPoll = g_animTime + kPollSec;
    std::wstring now = ContentProblem();
    if (now == s_seen) return false;
    s_seen.swap(now);
    return true;
}

// May this frame start from the cached picture and redraw only the strip region? A full
// frame consumes the dirty flag; drawing may set it again for the next frame.
static bool ChromeStripFrameAllowed(const ChromeKey& key, bool chromeAnimatedLastFrame)
{
    if (g_editorMode != EditorMode::LayoutEdit) { g_chromeCacheValid = false; return false; }
    const bool problemChanged = ContentProblemChanged();
    const bool ok = ChromeCacheEnabled() && g_chromeCacheValid && g_chromeCache &&
                    !g_chromeDirty && !problemChanged &&
                    !chromeAnimatedLastFrame && !g_chromeAnimating &&
                    std::chrono::steady_clock::now() >= g_chromeSettleUntil &&
                    !Editor_Modal_IsActive() && !Editor_Popup_IsActive() &&
                    !Editor_ColorPicker_IsActive() && !Editor_FontPicker_IsActive() &&
                    key == g_chromeKey &&
                    g_chromeStripRect.right > g_chromeStripRect.left &&
                    g_chromeStripRect.bottom > g_chromeStripRect.top;
    if (!ok) g_chromeDirty = false;
    return ok;
}

// The strip region of the frame just drawn, or an empty rect when strip frames can't
// reproduce it exactly. Every pixel in it must be painted over by something opaque that a
// strip frame draws first, and nothing a strip frame skips may touch it.
static D2D1_RECT_F ChromeStripRect(const EditorViewport& vp, float artboardW, bool contentMode)
{
    const D2D1_RECT_F none{};
    if (contentMode) {
        // The strip's card. The strip's background is drawn first there; it must be opaque
        // and cover every pixel of the card, and the card must lie on whole pixels so the
        // neighbor dim (drawn again on top) lands exactly where the canvas was drawn.
        if (!g_chromeContentShown || !ColorSpecOpaque(g_colBg)) return none;
        const D2D1_RECT_F r = g_chromeContentClip;
        if (!(SnapOut(r).left == r.left && SnapOut(r).top == r.top &&
              SnapOut(r).right == r.right && SnapOut(r).bottom == r.bottom)) return none;
        const D2D1_POINT_2F o = g_chromeContentOrigin;
        if (!RectInside(r, {o.x, o.y, o.x + artboardW, o.y + g_windowHeight})) return none;
        return r;
    }
    // Design: the canvas on screen, out to whole pixels, inside the canvas viewport (the
    // panels and their shadows stay outside it). The window fill drawn first is opaque.
    if (!g_editorTheme || g_editorTheme->chromeWindowBg.a < 1.0f) return none;
    const float s = vp.effectiveScale;
    D2D1_RECT_F r = SnapOut({vp.contentOrigin.x, vp.contentOrigin.y,
                             vp.contentOrigin.x + artboardW * s,
                             vp.contentOrigin.y + g_windowHeight * s});
    const D2D1_RECT_F& v = vp.viewportRect;
    if (SnapOut(v).left != v.left || SnapOut(v).top != v.top ||
        SnapOut(v).right != v.right || SnapOut(v).bottom != v.bottom) return none;
    r.left   = std::max(r.left,   v.left);
    r.top    = std::max(r.top,    v.top);
    r.right  = std::min(r.right,  v.right);
    r.bottom = std::min(r.bottom, v.bottom);
    if (r.right <= r.left || r.bottom <= r.top) return none;
    return r;
}

// End of a full editor frame: copy the finished picture into the cache. Called with every
// clip and layer popped (CopyFromRenderTarget requires it).
static void StoreChromeCache(const ChromeKey& key, const EditorViewport& vp, float artboardW,
                             bool contentMode)
{
    if (g_editorMode != EditorMode::LayoutEdit || !ChromeCacheEnabled() || !g_rt) {
        g_chromeCacheValid = false;
        return;
    }
    const D2D1_SIZE_U px = g_rt->GetPixelSize();
    if (g_chromeCache) {
        const D2D1_SIZE_U have = g_chromeCache->GetPixelSize();
        if (have.width != px.width || have.height != px.height) ReleaseChromeCache();
    }
    if (!g_chromeCache) {
        float dpiX = 0.0f, dpiY = 0.0f;
        g_rt->GetDpi(&dpiX, &dpiY);
        const D2D1_BITMAP_PROPERTIES props =
            D2D1::BitmapProperties(g_rt->GetPixelFormat(), dpiX, dpiY);
        if (FAILED(g_rt->CreateBitmap(px, props, &g_chromeCache))) {
            g_chromeCache = nullptr;
            g_chromeCacheValid = false;
            return;
        }
    }
    g_chromeCacheValid = SUCCEEDED(g_chromeCache->CopyFromRenderTarget(nullptr, g_rt, nullptr));
    g_chromeKey        = key;
    g_chromeStripRect  = ChromeStripRect(vp, artboardW, contentMode);
}

// The editor's panels, drawn over the canvas and its overlays: inspector, status line, top
// bar, tool row, left panel, and Content mode's columns. Frames that redraw only the strip
// skip this (see "Retained editor chrome").
static void RenderEditorPanels(float viewportW, float clientH, float dt)
{
    // inspector — right-docked translucent control surface. Drawn AFTER the editor chrome
    // so its panel sits above the canvas-side outlines but the editor's handles + drag
    // preview still read on top. Render whenever the slide tween is non-zero so exits
    // animate out.
    if (g_inspectorOpenT > 0.0f && !Editor_ContentMode_IsActive() &&
        g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        // Pass full client height (canvas + chrome reserve) so the inspector
        // can dock into the reserve area instead of overlaying the canvas.
        RenderInspectorPanel(g_cfg.profiles[g_activeProfileIdx], viewportW, clientH);
        Editor_Inspector_ApplyPendingFocus();
    }
    // Status strip — bottom-docked. Slides in alongside the inspector. Self no-ops when the
    // slide tween is zero.
    if (g_statusStripOpenT > 0.0f &&
        g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderStatusStrip(g_cfg.profiles[g_activeProfileIdx], viewportW, clientH);
    }
    // toolbar — top-docked. Slides in alongside the other surfaces. Replaces the editor
    // banner (drawn by RenderEditorChrome) visually because the toolbar carries the same
    // badge + dirty pip.
    if (g_toolbarOpenT > 0.0f &&
        g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderToolbar(g_cfg.profiles[g_activeProfileIdx], viewportW, clientH, dt);
    }
    // Tool row — above the canvas in the middle column. Drawn after the top bar: both
    // publish into the shared pill hit list, top bar first.
    if (g_toolRailOpenT > 0.0f && !Editor_ContentMode_IsActive() &&
        g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderToolRail(g_cfg.profiles[g_activeProfileIdx], viewportW, clientH, dt);
    }
    // Left panel — the frame's left column.
    if (g_leftPanelOpenT > 0.0f && !Editor_ContentMode_IsActive() &&
        g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderLeftPanel(g_cfg.profiles[g_activeProfileIdx], viewportW, clientH, dt);
        Editor_TraceZoneRects(g_cfg.profiles[g_activeProfileIdx]);
    }
    // Content mode: the columns' contents, over the glass drawn before the strip.
    if (Editor_ContentMode_IsActive())
        Editor_ContentMode_Render(viewportW, clientH, Editor_EaseOutCubic(g_leftPanelOpenT));
}

static void Render(HWND hwnd)
{
    InitPerfFromEnv();

    // After a device loss there is no target. Build a new one; if the GPU isn't
    // back yet, wait a moment and let the next frame try again.
    if (!g_rt) {
        ShutdownSvgRasterizer();
        InitSvgRasterizer();
        if (!CreateMainTarget(hwnd) || !BuildMainTargetResources()) {
            ReleaseMainTarget();
            Sleep(100);
            return;
        }
    }
    // Reset per-frame perf counters. Cheap (POD memset).
    g_fp = FramePerf{};
    // Whatever this frame draws that moves on its own asks for the next one.
    ++g_frameIndex;
    g_editorKeepAnimating = false;
    const bool chromeAnimatedLastFrame = g_chromeAnimating;
    g_chromeAnimating = false;
    g_inRender = true;
    struct FrameEnd {
        ~FrameEnd() {
            g_inRender = false;
            TraceInputAnimationDone();
            if (g_editorMode == EditorMode::LayoutEdit)
                g_editorNextTick = std::chrono::steady_clock::now() +
                                   std::chrono::milliseconds(MsToNextWallTick());
            EmitFrameStats();
        }
    } frameEnd;

    // Editor: keep the strip centered and fitted until the user zooms or pans.
    Editor_StepAutoFit();

    // Frame-timing instrumentation: capture wall-clock time at frame entry. Only
    // emitted when a frame exceeds 33ms (a dropped frame at 30fps), rate-limited
    // to once per 500ms so a sustained slow scene doesn't flood the log. Used to
    // catch render-pass scaling issues separate from apply-pass scaling.
    auto frameT0 = std::chrono::steady_clock::now();

    // Hot-reload: poll content.json mtime and swap snapshot atomically. Runs BEFORE any
    // animation/state mutation so the same frame sees consistent data end-to-end.
    // Content mode holds reloads only while it has unsaved edits; a reload swaps in a new
    // content vector, and Content mode then rebuilds its view of the file.
    Editor_ContentMode_BeforeReload();
    const Zone* contentBefore = g_contentZones.data();
    TickContentReload();
    if (g_contentZones.data() != contentBefore) {
        Editor_ContentMode_AfterReload();
        Editor_ChromeDirty();   // the panels list the content (Content mode's slides)
    }
    // values-side counterpart. Sequence-dependent on TickContentReload — a same-frame
    // content+values double-publish applies content first against current values, then
    // values re-shape against new values (idempotent end-state).
    TickValuesReload();

    float dt;
    if (g_capture.active) {
        // Strip capture: one exact step per frame from t = 0 (the first frame does not move),
        // with no clamp, so a frame is never dropped or repeated.
        dt = g_capture.frame > 0 ? (float)(1.0 / g_capture.fps) : 0.0f;
        g_animTime = (double)g_capture.frame / g_capture.fps;
    } else {
        auto now = std::chrono::steady_clock::now();
        dt = std::chrono::duration<float>(now - g_lastTime).count();
        g_lastTime = now;
        if (dt > g_cfg.animation.maxDeltaTime) dt = g_cfg.animation.maxDeltaTime;
        g_animTime += (double)dt;
    }

    // Carousel area: the strip between the brand panel and the clock. The layout compiler
    // already placed every zone inside it (the strip's content item), so zones are drawn at
    // their compiled rects with no mapping. carouselW can be 0 on extreme resizes — guard
    // accordingly. Brand and clock widths are profile-aware so a layout that wants a wider
    // clock or narrower brand reshapes the carousel area accordingly.
    //
    // width is split into two distinct values:
    //   • artboardW (the authored canvas extent — what the layout compiles against, what
    //     the canvas fill paints, what chrome/zones/seamless edges anchor to). Sourced from
    //     ArtboardWidth() so it's HWND-independent and editor-resize-immune.
    //   • viewportW (the live HWND extent — what the editor stage fill paints over and what
    //     the shell UI (toolbar / inspector / rail / status / modal / popup / picker) lays
    //     itself out against). Sourced from g_rt->GetSize().width.
    // Runtime mode: artboardW == viewportW by construction, so the runtime render path is
    // bit-identical to pre-fix. Editor mode: artboardW = container width; viewportW =
    // container + 368 chrome reserves — the renderer finally paints the artboard at its
    // authored width instead of the inflated container+368.
    const float artboardW = ArtboardWidth();
    const float viewportW = g_rt->GetSize().width;
    // The brand and clock are items of the compiled strip (EffectiveBrandRect /
    // EffectiveClockRect look them up); brandW/clockW are 0 for a hidden one.
    const D2D1_RECT_F brandRect = EffectiveBrandRect();
    const D2D1_RECT_F clockRect = EffectiveClockRect();
    TraceFrameWidgets(brandRect, clockRect, artboardW);
    float brandW     = brandRect.right - brandRect.left;
    float clockW     = clockRect.right - clockRect.left;
    // Everything beside the widgets comes from their neighbors in the compiled strip: the
    // band is the content item's span (whole pixels, no gap), and a widget's inner edge is
    // the side the content item is on (brandOnLeft: the content is on the brand's right).
    const StripBand stripBand = EffectiveStripBand();
    const bool  brandOnLeft = stripBand.brandFacesRight;
    const bool  clockOnLeft = stripBand.clockFacesRight;
    const float brandInnerX = brandOnLeft ? brandRect.right : brandRect.left;
    const float clockInnerX = clockOnLeft ? clockRect.right : clockRect.left;
    float bandL = stripBand.left, bandR = stripBand.right;
    float carouselX  = bandL;
    float carouselW  = std::max(0.0f, bandR - bandL);
    // The widget whose inner edge is the band's edge on each end (the inner one when both
    // share an end): content resting there keeps that widget's gap.
    enum class BandWidget { None, Brand, Clock };
    auto bandWidgetAt = [&](bool leftEnd) {
        const bool clockHere = clockW > 0.0f && clockOnLeft == leftEnd;
        const bool brandHere = brandW > 0.0f && brandOnLeft == leftEnd;
        if (clockHere && (!brandHere || std::fabs(clockInnerX - (leftEnd ? bandL : bandR)) < 0.5f))
            return BandWidget::Clock;
        return brandHere ? BandWidget::Brand : BandWidget::None;
    };
    const BandWidget leftWidget  = bandWidgetAt(true);
    const BandWidget rightWidget = bandWidgetAt(false);
    // A ticker beside the brand at the band's left edge may scroll on under it (the brand
    // paints over it); content never runs under the clock, which has no panel.
    const float brandEdgeX = (leftWidget == BandWidget::Brand) ? bandL : -FLT_MAX;
    // No zone draws over or under the brand or clock: content, background and overlay
    // past this band are cut at the widget edge (a Fixed zone that overflows its row).
    const float availL = carouselX;
    const float availR = carouselX + carouselW;
    auto clipToAvail = [availL, availR](D2D1_RECT_F r) {
        r.left  = std::max(r.left,  availL);
        r.right = std::min(r.right, availR);
        if (r.right < r.left) r.right = r.left;
        return r;
    };
    // The band, then the zone's own clip when it overflows a container (layout compiler).
    auto clipZone = [&clipToAvail](const Zone& z, D2D1_RECT_F r) {
        r = clipToAvail(r);
        if (z.clipped) {
            r.left   = std::max(r.left,   z.clipLeft);
            r.right  = std::min(r.right,  z.clipRight);
            r.top    = std::max(r.top,    z.clipTop);
            r.bottom = std::min(r.bottom, z.clipBottom);
            if (r.right < r.left) r.right = r.left;
            if (r.bottom < r.top) r.bottom = r.top;
        }
        return r;
    };

    // Per-zone natural rects, populated up front so every later pass — including
    // applyOccluders, the per-zone bg/content/overlay/shadow loops — reads the SAME
    // canonical array. Splitting population from application also lets applyOccluders read
    // naturalRects[j] for j > myIdx (which the previous interleaved version couldn't, since
    // naturalRects[j] wasn't yet populated when applyOccluders ran for zone i).
    //
    // In editor mode, when at least one leaf zone is mid-tween (drag-reorder reflow,
    // profile-switch bloom), substitute that zone's naturalRects[i] with the tween's
    // currentOuterRect. Every downstream pass (occluder, UpdateZone, paintZoneBg,
    // RenderZone, late-fade, overlay, shadow) reads naturalRects[i] downstream and inherits
    // tween-awareness for free — the migration-leverage win is that naturalRects[i] is
    // already the SSOT for compiled zone position, so the new responsibility lives at the
    // existing SSOT instead of being threaded through every per-element render site.
    //
    // Vs tiers 1–5: tiers 1–5 are preview-COMMIT parity — what the user sees during a drag
    // must equal what the commit produces.
    //
    // Two-level gating: outer (editor-mode + any-active) is a counter-backed O(1) fast-out
    // — runtime mode and editor-idle skip the per-zone loop body entirely. Inner
    // (Editor_TryGetTweenedRectForZoneId returns true only for animating entries) is the
    // per-zone settled-vs-animating gate — settled zones fall through to ZoneActualRect
    // verbatim, so byte-identity holds for everything outside the tween window. Dump
    // pipeline (config_parse.cpp DumpProfileToStream) doesn't run Render() and doesn't
    // enter editor mode, so dumps are structurally untouched.
    int64_t passT0 = PerfNow();
    std::vector<D2D1_RECT_F> naturalRects (g_zones.size());
    g_fp.vecAllocsApprox += 1;
    const bool anyTween = (g_editorMode == EditorMode::LayoutEdit) &&
                          Editor_AnyZoneTweenActive();
    // (preview-render parity), second canonical instance.
    // Content/bg/late-fade/overlay/shadow read naturalRects[i] = ZoneActualRect (compiled
    // state), which lags until LBUP commit — producing visible content overflow past the
    // preview ghost during a shrink-resize. The resize-preview substitution puts the
    // dragged zone's naturalRects[i] at the live preview rect; every downstream pass
    // (occluder, paintZoneBg, RenderZone+PushAxisAlignedClip, late fade, overlay, shadow)
    // inherits tier-6 parity for free.
    //
    // Mutual exclusion: tween-substitution fires when at least one zone is mid-tween
    // (active drag-reorder OR profile-switch bloom); resize-substitution fires when
    // g_editorDragKind == Resize. The two drag kinds are mutex by construction (the
    // candidate→mode state machine arms either Reorder or Resize at LBDOWN, never both).
    for (size_t i = 0; i < g_zones.size(); ++i) {
        naturalRects[i] = ZoneActualRect(g_zones[i]);
        if (anyTween) {
            D2D1_RECT_F t;
            if (Editor_TryGetTweenedRectForZoneId(g_zones[i].id, t)) {
                naturalRects[i] = t;
            }
        }
        D2D1_RECT_F rPreview;
        if (Editor_TryGetResizePreviewRectForZoneId(g_zones[i].id, rPreview)) {
            naturalRects[i] = rPreview;
        }
    }
    g_fp.totalZones = (int)g_zones.size();
    // Publish the drawn rects for the editor's trace (no allocation unless the count changed).
    if (g_zoneDrawnRects.size() != naturalRects.size()) g_zoneDrawnRects.resize(naturalRects.size());
    std::copy(naturalRects.begin(), naturalRects.end(), g_zoneDrawnRects.begin());
    if (g_zoneVisibleRects.size() != naturalRects.size()) g_zoneVisibleRects.resize(naturalRects.size());
    for (size_t i = 0; i < naturalRects.size(); ++i)
        g_zoneVisibleRects[i] = clipZone(g_zones[i], naturalRects[i]);


    // Effective per-zone rects: a zone's natural rect, pushed in at the left/right by
    // any LATER-declared zone that occludes it (paints its bg over this zone's content).
    // The effective rect is what the user actually SEES of this zone — wrap timing and
    // alignment should be computed against THIS, not the natural rect, so a tape doesn't
    // scroll "under" a sidebar that's masking part of it.
    auto applyOccluders = [&](size_t myIdx) -> D2D1_RECT_F {
        D2D1_RECT_F r = naturalRects[myIdx];
        for (size_t j = myIdx + 1; j < g_zones.size(); ++j) {
            // Cheap vertical-overlap rejection FIRST. ResolveZoneEffect is a
            // map lookup (~0.1 us); the rect compare is a couple of FP loads
            // and a branch. At tiny_50 (50 zones in 10x5 grid), each outer
            // iteration overlaps with ~5 zones in its own row — the rect
            // check rejects the other ~20 inner candidates without paying
            // the map lookup. Order swap: ~80% reduction in map lookups
            // for grid-style layouts; identical work for layouts where most
            // zones overlap vertically.
            const D2D1_RECT_F& ot = naturalRects[j];
            if (ot.bottom <= r.top || ot.top >= r.bottom) continue;
            const Zone& other = g_zones[j];
            if (!ResolveZoneEffect(ActiveEffectsConfig().regionBackgrounds, other)) continue;

            float fadeR = (other.renderMode == RenderMode::Seamless &&
                           other.edges.fadeRight && other.edges.right &&
                           other.edges.fadeWidth > 0.0f)
                          ? other.edges.fadeWidth : 0.0f;
            float fadeL = (other.renderMode == RenderMode::Seamless &&
                           other.edges.fadeLeft && other.edges.left &&
                           other.edges.fadeWidth > 0.0f)
                          ? other.edges.fadeWidth : 0.0f;

            if (ot.left <= r.left + 0.5f && ot.right > r.left && ot.right < r.right) {
                r.left = std::max(r.left, ot.right + fadeR);
            }
            if (ot.right >= r.right - 0.5f && ot.left < r.right && ot.left > r.left) {
                r.right = std::min(r.right, ot.left - fadeL);
            }
        }
        return r;
    };

    std::vector<D2D1_RECT_F> effectiveRects(g_zones.size());
    g_fp.vecAllocsApprox += 1;
    // Widget shadows (effects.regions.brand/clock.shadow, else carried over from the older
    // keys): an eased black fade from the widget's inner edge out over the content beside it.
    const LayoutCompile::WidgetShadow brandShadow = ActiveBrandShadow();
    const LayoutCompile::WidgetShadow clockShadow = ActiveClockShadow();
    // Widget fades (effects.regions.brand/clock.fade; the clock's carried over from
    // clock_chrome.fade_width): the content beside the widget thins out to nothing at its
    // inner edge, over the fade's width. Its background is untouched.
    const LayoutCompile::WidgetFade brandFade = ActiveBrandFade();
    const LayoutCompile::WidgetFade clockFade = ActiveClockFade();
    const float brandFadeW = (brandW > 0.0f && brandFade.enabled) ? brandFade.width : 0.0f;
    const float clockFadeW = (clockW > 0.0f && clockFade.enabled) ? clockFade.width : 0.0f;
    // Content cannot be read where it fades to nothing at the clock (its fade, or its shadow,
    // which may be fully dark there), nor in the brand's fade. The larger of the two is
    // reserved. A brand shadow alone is not reserved (it stops short of black by default).
    const float clockShadeW = (clockW > 0.0f && clockShadow.enabled)
                            ? std::max(clockShadow.width, clockFadeW) : clockFadeW;
    const float clockShadeEnd = clockOnLeft ? clockInnerX + clockShadeW : clockInnerX - clockShadeW;
    const float brandShadeW = (brandFadeW > 0.0f && brandShadow.enabled)
                            ? std::max(brandShadow.width, brandFadeW) : brandFadeW;
    const float brandShadeEnd = brandOnLeft ? brandInnerX + brandShadeW : brandInnerX - brandShadeW;
    const float brandGap = ActiveBrandGap();
    const float clockGap = ActiveClockGap();
    auto widgetRect = [&](BandWidget w) { return (w == BandWidget::Brand) ? brandRect : clockRect; };
    auto widgetGap  = [&](BandWidget w) { return (w == BandWidget::Brand) ? brandGap : clockGap; };
    auto sharesRows = [](const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
        return a.top < b.bottom && b.top < a.bottom;
    };
    // The narrowest rest a zone's own fade leaves: a zone with no clear width between its
    // fade bands keeps one pixel, as RenderZone draws nothing in a zero-width rect.
    constexpr float kZoneFadeMinRestW = 1.0f;
    for (size_t i = 0; i < g_zones.size(); ++i) {
        effectiveRects[i] = clipZone(g_zones[i], applyOccluders(i));
        D2D1_RECT_F& rest = effectiveRects[i];
        // Gap: content in a zone that meets a widget comes to rest the widget's gap away from
        // it. Only the rest position moves (alignment start, a ticker's start before it
        // scrolls); the clip stays at the band edge, so moving content still slides to the
        // widget's edge, under its shadow.
        if (leftWidget != BandWidget::None && rest.left <= bandL + 0.5f &&
            sharesRows(rest, widgetRect(leftWidget)))
            rest.left = std::min(rest.right, rest.left + widgetGap(leftWidget));
        if (rightWidget != BandWidget::None && rest.right >= bandR - 0.5f &&
            sharesRows(rest, widgetRect(rightWidget)))
            rest.right = std::max(rest.left, rest.right - widgetGap(rightWidget));
        // Reserve the clock's fade (or shadow) and the brand's fade: content inside them
        // thins to nothing at the widget and reads as cut off. Narrowing the effective rect
        // to the far end makes wrap/scroll math trigger on the clear width, so text that
        // would sit half-faded scrolls instead. The clip rect is unchanged, so content still
        // scrolls through it.
        if (clockShadeW > 0.0f && sharesRows(rest, clockRect)) {
            if (!clockOnLeft && rest.right > clockShadeEnd && rest.left < clockShadeEnd) rest.right = clockShadeEnd;
            if ( clockOnLeft && rest.left  < clockShadeEnd && rest.right > clockShadeEnd) rest.left  = clockShadeEnd;
        }
        if (brandShadeW > 0.0f && sharesRows(rest, brandRect)) {
            if (!brandOnLeft && rest.right > brandShadeEnd && rest.left < brandShadeEnd) rest.right = brandShadeEnd;
            if ( brandOnLeft && rest.left  < brandShadeEnd && rest.right > brandShadeEnd) rest.left  = brandShadeEnd;
        }
        // Reserve the zone's own fade the same way. Its band is measured from the zone's
        // visible rect (where the render pass puts its ramps), so where it meets a widget's
        // band on the same edge the two overlap: each edge keeps the farther end (the
        // larger reservation), never the sum. When the bands leave no clear width, the
        // rest rect shrinks to a sliver where the two meet (least faded), so the zone still
        // draws and its ticker content scrolls through.
        if (const RegionFade* zf = LayoutCompile::FindZoneFade(ActiveEffectsConfig(),
                                                               g_zones[i].role, g_zones[i].id)) {
            const D2D1_RECT_F& vis = g_zoneVisibleRects[i];
            float l = rest.left, r = rest.right;
            if (zf->side != FadeSide::Right) l = std::max(l, vis.left  + zf->width);
            if (zf->side != FadeSide::Left)  r = std::min(r, vis.right - zf->width);
            if (r - l < kZoneFadeMinRestW) {
                const float mid = std::clamp(0.5f * (l + r), rest.left, rest.right);
                l = std::max(rest.left,  mid - 0.5f * kZoneFadeMinRestW);
                r = std::min(rest.right, l + kZoneFadeMinRestW);
                l = std::max(rest.left,  r - kZoneFadeMinRestW);
            }
            rest.left = l; rest.right = r;
        }
        // Visibility classification: a zone whose effective rect collapsed to
        // zero (fully occluded by later zones) is invisible from this frame's
        // POV; everything else is potentially visible. Used in the perf emit
        // to expose total-vs-visible cost shape.
        const D2D1_RECT_F& er = effectiveRects[i];
        if (er.right - er.left <= 0.5f || er.bottom - er.top <= 0.5f)
            ++g_fp.occludedFully;
        else
            ++g_fp.visibleZones;
    }
    g_fp.usOcclude = PerfUs(passT0);
    TraceZoneRest(g_zones, effectiveRects, bandL, bandR);

    // Per-zone update pass: advance scroll/cycle state using each zone's EFFECTIVE width
    // (= visible width after occluders). Tape wrap timing tracks what the user sees.
    passT0 = PerfNow();
    // Content mode holds the edited zone on the slide being edited (and still while paused).
    for (size_t i = 0; i < g_zones.size(); ++i) {
        const bool held = Editor_ContentMode_StripPaused(g_zones[i].id);
        UpdateZone(g_zones[i], held ? 0.0f : dt, effectiveRects[i].right - effectiveRects[i].left);
    }
    // Editor: a strip that moves keeps frames coming; so do drags and zone tweens.
    if (g_editorMode == EditorMode::LayoutEdit) {
        for (size_t i = 0; i < g_zones.size() && !g_editorKeepAnimating; ++i) {
            if (ZoneMovesOnItsOwn(g_zones[i], effectiveRects[i].right - effectiveRects[i].left,
                                  Editor_ContentMode_StripPaused(g_zones[i].id)))
                KeepStripMoving();
        }
        if (anyTween || Editor_IsDragActive() || Editor_IsCanvasPanActive() ||
            Editor_ChromeDragActive() || Editor_StripDragAxis() != 0 || g_developerView)
            Editor_KeepAnimating();
    }
    g_fp.usUpdate = PerfUs(passT0);

    passT0 = PerfNow();
    RunSyncPass();
    Editor_ContentMode_HoldStrip(g_zones);
    g_fp.usSync = PerfUs(passT0);

    // Element/group cardinality (used in perf emit). One-time linear scan; no
    // allocations. Cost: O(total zones × groups × slides) but each slide is a
    // pointer-chase, no map lookups.
    for (const auto& z : g_zones) {
        g_fp.totalGroups += (int)z.groups.size();
        for (const auto& g : z.groups) {
            g_fp.totalSlides += (int)g.slides.size();
            for (const auto& s : g.slides) g_fp.totalElems += (int)s.elements.size();
        }
    }

    // ─── Region-based compositor ─────────────────────────────────────────────────
    // Three concerns, one schema, no fallbacks:
    //
    //   BACKGROUND  — effects.regions.<id>.background. Local fill in the region's rect.
    //                 Brand and clock are first-class regions; their bg overrides the
    //                 colors.json chrome bg when set.
    //   OVERLAY     — effects.regions.<id>.overlay. Local readability/depth layer painted
    //                 OVER the region's content. Explicit-only — no global synthesis.
    //   TRANSITION  — effects.transitions.<name>. Thin overlap strip at a named region
    //                 boundary. Smoothing only — keep opacity ≤ 0.25.
    //
    // No global_shadow. No surface.shadow. No fallback synthesis. A region with no overlay
    // entry simply gets no overlay. A region with no background entry inherits whatever
    // is underneath (chrome / extension / fallback fill).
    //
    // g_bgBrush is a fallback fill for un-painted areas.
    //
    // Render order:
    //   1. Fallback fill (g_bgBrush)
    //   2. Per-zone bg + content interleaved in declared order (later zones occlude earlier)
    //   3. Clock chrome (region bg + time text)
    //   4. Late faded-extension bg paint (over content/chrome, before overlays)
    //   5. Per-region overlays (zones / brand / clock — explicit only). Zone overlays
    //      do NOT extend into chrome regions (dest.right ≤ artboardW-clockW), and earlier-
    //      declared zones are rect-subtracted by later zones' natural rects so every
    //      visible area gets at most ONE zone overlay.
    //   6. Per-zone drop shadows (effects.regions.<id>.shadow) — horizontal alpha
    //      gradient cast outside the zone on its declared side.
    //   7. Brand chrome (red panel + logo + brand overlay), then the brand and clock shadows — LAST so brand sits
    //      on top of every overlay. Otherwise overlays from zones whose dest covers
    //      [0, brandW] would darken the brand panel.
    //   8. Transition blend strips at named boundaries

    g_rt->BeginDraw();
    // The capture bitmap keeps the last frame: start each one from nothing.
    if (g_capture.active) g_rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // editor shell frame. In editor mode the canvas content lives INSIDE the shell's
    // interior viewport — toolbar above, status below, rail left, inspector right. The
    // stage fill covers the entire HWND client area; the viewport panel paints a slightly
    // brighter rectangle where the canvas draws. pure-translate model. The canvas renders
    // at 1:1 (no fit-shrink). contentOrigin centers the canvas when its size is ≤
    // available, or pins to interior+pad shifted by panOffset (= clamped g_editorScrollX/Y)
    // when the canvas overflows. The Scale multiplier below stays in the matrix at identity
    // (effectiveScale = 1.0) — the field + composition stay wired so a future zoom slice
    // reactivates them without reshaping render. The push-clip on shell.interior keeps
    // overflowing canvas content inside the framed surface (no bleed under chrome). Runtime
    // mode (editor OFF) does NONE of this: Editor_ResolveViewport returns identity (origin
    // (0,0), effectiveScale 1.0), the if-blocks below are skipped, and production output is
    // bit-identical to pre-28.1c. Editor_ResolveViewport still receives the live HWND width
    // (viewportW). For this slice the call signature is unchanged; downstream effects
    // (scrollbar thumb ratios, center-canvas math) inherit the same minor inconsistencies
    // they had pre-fix. Visible artifact: scrollbar thumb proportions and
    // center-canvas-on-F3-enter are computed against a wider canvas than what's actually
    // painted.
    const EditorViewport _vp = Editor_ResolveViewport(viewportW);
    const float _clientH = g_rt->GetSize().height;
    const bool _contentMode = g_editorMode == EditorMode::LayoutEdit && Editor_ContentMode_IsActive();
    // Retained editor chrome: start from the cached picture and redraw only the strip region,
    // or draw the whole window (and keep it at the end of the frame).
    const ChromeKey _chromeKey = MakeChromeKey(_vp, _contentMode);
    const bool _stripFrame = ChromeStripFrameAllowed(_chromeKey, chromeAnimatedLastFrame);
    if (_stripFrame) {
        const D2D1_SIZE_F sz = g_rt->GetSize();
        g_rt->DrawBitmap(g_chromeCache, {0.0f, 0.0f, sz.width, sz.height}, 1.0f,
                         D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr);
        g_rt->PushAxisAlignedClip(g_chromeStripRect, D2D1_ANTIALIAS_MODE_ALIASED);
    } else if (g_editorMode == EditorMode::LayoutEdit) {
        ++g_statFullFrames;
    }
    if (g_editorMode == EditorMode::LayoutEdit) {
        // Editor stage fill paints over the ENTIRE HWND client area (the
        // four reserve strips + the framed interior) so the shell reads
        // as one continuous backdrop. Consumes viewportW (live HWND).
        // Glass style: pure black window, the canvas a step off black (theme.stageMid)
        // until the canvas rework draws the stage's gradient.
        g_dynBrush->SetColor(g_editorTheme->chromeWindowBg);
        g_rt->FillRectangle({0.0f, 0.0f, viewportW, _clientH}, g_dynBrush);
        g_dynBrush->SetColor(g_editorTheme->stageMid);
        g_rt->FillRectangle(_vp.viewportRect, g_dynBrush);
    }
    D2D1_MATRIX_3X2_F _savedTx;
    g_rt->GetTransform(&_savedTx);
    bool _editorClipped = false;
    // Content mode: its glass goes down first, then the canvas is drawn at actual size into
    // the strip's card, with the edited zone in view. Nothing else of the canvas shows.
    // A strip frame keeps the glass from the cached picture and reuses its placement.
    D2D1_RECT_F   _stripClip{};
    D2D1_POINT_2F _stripOrigin{};
    bool          _stripShown = false;
    if (_contentMode && _stripFrame) {
        _stripShown  = g_chromeContentShown;
        _stripClip   = g_chromeContentClip;
        _stripOrigin = g_chromeContentOrigin;
    } else if (_contentMode) {
        _stripShown = Editor_ContentMode_RenderBackdrop(viewportW, _clientH, Editor_EaseOutCubic(g_leftPanelOpenT),
                                                        artboardW, g_windowHeight, _stripClip, _stripOrigin);
        g_chromeContentShown  = _stripShown;
        g_chromeContentClip   = _stripClip;
        g_chromeContentOrigin = _stripOrigin;
    }
    if (_contentMode) {
        g_rt->PushAxisAlignedClip(_stripShown ? _stripClip : D2D1_RECT_F{0, 0, 0, 0},
                                  D2D1_ANTIALIAS_MODE_ALIASED);
        _editorClipped = true;
        g_rt->SetTransform(D2D1::Matrix3x2F::Translation(_stripOrigin.x, _stripOrigin.y));
    } else if (g_editorMode == EditorMode::LayoutEdit) {
        g_rt->PushAxisAlignedClip(_vp.viewportRect,
                                  D2D1_ANTIALIAS_MODE_ALIASED);
        _editorClipped = true;
        // Row-vector matrix order: P · (Scale · Translate) — apply scale
        // first (around canvas origin (0,0)), then translate the scaled
        // canvas to contentOrigin (already computed against the scaled
        // dimensions in Editor_ResolveViewport).
        g_rt->SetTransform(
            D2D1::Matrix3x2F::Scale(_vp.effectiveScale, _vp.effectiveScale) *
            D2D1::Matrix3x2F::Translation(_vp.contentOrigin.x,
                                          _vp.contentOrigin.y));
    }

    // 1. Master surface background: the strip's own background (colors.json
    // "column.background") in every mode, so the editor's canvas shows what the strip shows
    // where no zone covers it (an empty layout, gaps, padding). In Design the opaque window
    // fill drawn above lies under it, which the kept picture relies on (ChromeStripRect).
    // The dump pipeline is geometry-only and does not read it.
    g_rt->FillRectangle({0.0f, 0.0f, artboardW, g_windowHeight}, g_bgBrush);

    // 2. Per-zone bg + content, interleaved in DECLARED ORDER. A zone's bg paints OVER
    // the previous zones' content, so a static zone declared AFTER a ticker zone (e.g., an
    // "alerts" sidebar overlapping "main") naturally masks main's scrolling content inside
    // alerts' rect. With separate bg-only and content-only passes, all zone bgs would land
    // first and main's content would scroll through alerts uncovered — fine for
    // non-overlapping layouts, broken for overlay sidebars.
    //
    // Fade (zone, brand, clock) wraps only a zone's content, never its background; see the
    // fade mask at the RenderZone call. Drag ghosts draw without it.

    // A seamless zone's background reaches on under the clock (it has no panel of its own)
    // to the strip's end, but stops at the brand's inner edge.
    const float seamlessL = (brandW > 0.0f &&  brandOnLeft) ? brandInnerX : 0.0f;
    const float seamlessR = (brandW > 0.0f && !brandOnLeft) ? brandInnerX : artboardW;

    // A stretched (seamless) edge never covers another zone: each side's limit is pulled
    // in to the near edge of the closest other zone beside it on that side (sharing rows
    // for left / right, columns for top / bottom). Without this a zone moved beside a
    // stretched one is painted over, background and text. No allocation; seamless zones
    // only.
    constexpr float kSeamlessEdgeEpsPx = 0.5f;   // "beside it": within half a pixel of the edge
    struct SeamlessLimits { float left, top, right, bottom; };
    auto seamlessStopAtZones = [&](const Zone& z, const D2D1_RECT_F& natural, SeamlessLimits lim) {
        for (size_t j = 0; j < g_zones.size() && j < naturalRects.size(); ++j) {
            if (&g_zones[j] == &z) continue;
            const D2D1_RECT_F& o = naturalRects[j];
            if (o.right <= o.left || o.bottom <= o.top) continue;
            const bool rowsOverlap = o.top  < natural.bottom && o.bottom > natural.top;
            const bool colsOverlap = o.left < natural.right  && o.right  > natural.left;
            if (rowsOverlap) {
                if (o.left  >= natural.right - kSeamlessEdgeEpsPx) lim.right  = std::min(lim.right,  o.left);
                if (o.right <= natural.left  + kSeamlessEdgeEpsPx) lim.left   = std::max(lim.left,   o.right);
            }
            if (colsOverlap) {
                if (o.top    >= natural.bottom - kSeamlessEdgeEpsPx) lim.bottom = std::min(lim.bottom, o.top);
                if (o.bottom <= natural.top    + kSeamlessEdgeEpsPx) lim.top    = std::max(lim.top,    o.bottom);
            }
        }
        return lim;
    };

    auto paintZoneBg = [&](const Zone& z, const D2D1_RECT_F& natural) {
        const RegionBackground* rbp = ResolveZoneEffect(ActiveEffectsConfig().regionBackgrounds, z);
        if (!rbp || !rbp->enabled) return;
        const RegionBackground& rb = *rbp;

        D2D1_RECT_F dest = natural;
        if (dest.right <= dest.left || dest.bottom <= dest.top) return;

        // Snap the bg's right/left edge to integer pixels on any side that has a
        // late-painted neighbor (a fade strip, OR a drop shadow). Both of those
        // late-paint passes start at the zone's natural edge; if that edge sits
        // on a fractional pixel (e.g. 386.74), the bg's antialiased edge and the
        // late-paint's antialiased edge cover complementary subpixel fractions
        // of the same column and leave a thin transparent gap where the
        // underlying content (main, scrolling) shows through — visible as a
        // blinking 1-pixel line. Snapping the join to an integer column
        // eliminates the subpixel mismatch.
        bool snapR = false, snapL = false;
        if (const RegionShadow* rsp = ResolveZoneEffect(ActiveEffectsConfig().regionShadows, z);
            rsp && rsp->enabled && rsp->width > 0.0f) {
            if (rsp->side == ShadowSide::Right) snapR = true;
            if (rsp->side == ShadowSide::Left)  snapL = true;
        }
        if (z.renderMode == RenderMode::Seamless) {
            bool fadeL = z.edges.fadeLeft  && z.edges.left;
            bool fadeR = z.edges.fadeRight && z.edges.right;
            if (fadeR || snapR) dest.right = SnappedZoneRight(natural);
            if (fadeL || snapL) dest.left  = SnappedZoneLeft (natural);
            const SeamlessLimits lim = seamlessStopAtZones(z, natural,
                {seamlessL, 0.0f, seamlessR, g_windowHeight});
            if (z.edges.left  && !fadeL && dest.left   > lim.left)       dest.left   = lim.left;
            if (z.edges.right && !fadeR && dest.right  < lim.right)      dest.right  = lim.right;
            if (z.edges.top              && dest.top    > lim.top)       dest.top    = lim.top;
            if (z.edges.bottom           && dest.bottom < lim.bottom)    dest.bottom = lim.bottom;
        } else {
            if (snapR) dest.right = SnappedZoneRight(natural);
            if (snapL) dest.left  = SnappedZoneLeft (natural);
        }

        CsBrush cb(rb.gradient, dest);
        g_rt->FillRectangle(dest, cb);
    };

    passT0 = PerfNow();
    int64_t bgT0 = passT0;
    int64_t contentTotal = 0;
    // hoist the container ghost-info lookup outside the per-zone loop. Used by the per-zone
    // descendant gate below to suppress double-render (descendant zones render at their
    // natural position via this loop AND at the cursor-anchored ghost position via the
    // container ghost branch later in this function — without suppression they paint
    // twice). Single accessor call per frame; no-drag fast-path returns false.
    EditorContainerGhostInfo s2_containerGi{};
    const bool s2_containerDragActive =
        (g_editorMode == EditorMode::LayoutEdit) &&
        Editor_TryGetContainerGhostInfo(s2_containerGi);
    for (size_t i = 0; i < g_zones.size(); ++i) {
        Zone& z = g_zones[i];
        const D2D1_RECT_F& r = effectiveRects[i];

        // ── descendant suppression. ──────────────
        // When a container drag is active, the dragged container's descendant zones get
        // rendered TWICE by the post-loop container ghost branch (translate transform +
        // 0.75 opacity layer wrapping a per-descendant paintZoneBg + RenderZone). If we
        // ALSO render them here at their natural position, the user sees the children at
        // the destination natural rect AND at the cursor — a double-image. Skip the
        // natural-position render entirely for container descendants; the container's
        // anchor-dim post-loop pass below paints the source-rect affordance for the whole
        // container, and the destination-pulse paints at the resolved post-mutation rect,
        // so the destination signal is still present without per-leaf placeholder pulses.
        if (s2_containerDragActive &&
            Editor_ZoneIsDescendantOfContainer(z.id, s2_containerGi.draggedContainer))
        {
            continue;
        }

        // ── drag-time visual affordances. ──────────
        // Two surfaces, both at 0.30 alpha: a chrome-only phantom outline at the pre-drag
        // anchor (drawn first, no layer — communicates "from here") + a 0.30-alpha layer
        // wrapping ONLY the content render (paintZoneBg + RenderZone). The dim layer
        // deliberately excludes RenderEditorChrome — the selection halo / hover ghost /
        // handles render LATER in RenderEditorChrome at full opacity and must NOT be
        // wrapped here, else the halo's own ~0.55 alpha would compound with the 0.30 dim
        // and read as perceptually absent. Runtime mode:
        // Editor_GetActiveDragAnchorForZoneId returns false (s_dragMode never active),
        // zoneIsDragged is always false, and both blocks fall through with one bool
        // comparison.
        D2D1_RECT_F dragAnchor;
        const bool zoneIsDragged =
            (g_editorMode == EditorMode::LayoutEdit) &&
            Editor_GetActiveDragAnchorForZoneId(z.id, dragAnchor);
        // (anchor-dim + phantom-outline render moved to post-loop pass below — see "drag
        // anchor-dim post-loop pass" comment. The in-loop placement was order-dependent on
        // whichever sibling ended up in the anchor slot, intermittently masked by sibling
        // render. zoneIsDragged stays in scope here because the V15-2.2 placeholder branch
        // below still consumes it.)

        // V15-2.2 — dragged-zone placeholder treatment (C4). The dragged zone's content is
        // no longer rendered at its compiled dest rect; instead an outline-only dim
        // placeholder marks the slot where the zone will land. Full content renders at the
        // cursor-anchored ghost rect in the post-iteration ghost phase below. This replaces
        // the pre-V15-2.2 destination bright overlay (kEditorDragPhantomFillAlpha 0.20
        // WHITE fill on top of the zone's normal render — now retired). Continue skips
        // paintZoneBg + RenderZone + per-zone bookkeeping; the dragged zone has no content
        // cost at this position.
        if (zoneIsDragged && g_dynBrush) {
            // V15-2.3 — alpha pulse highlight (P1). Range tuned for fill semantics: 0.20 →
            // 0.60. Floor matches the legacy static destination signal (visible baseline);
            // peak is bright-half opacity for the attention beat. WHITE only — color
            // tinting reserved for V15-4 invalid-target rejection. g_animTime is the
            // canonical animation clock (precedent: selection halo pulse at main.cpp).
            constexpr float kPulseFloor    = 0.20f;
            constexpr float kPulseAmp      = 0.20f;
            constexpr double kPulsePeriod  = 1.4;
            constexpr double kPulseRate    = 6.28318530717958647692 / kPulsePeriod;
            const float pulseAlpha = kPulseFloor +
                kPulseAmp * ((float)std::sin(g_animTime * kPulseRate) + 1.0f);
            g_dynBrush->SetColor({1.0f, 1.0f, 1.0f, pulseAlpha});
            g_rt->FillRectangle(naturalRects[i], g_dynBrush);
            continue;
        }

        int64_t bgZoneT0 = PerfNow();
        const D2D1_RECT_F visibleRect = clipZone(g_zones[i], naturalRects[i]);
        paintZoneBg(z, visibleRect);
        int64_t bgZoneUs = PerfUs(bgZoneT0);

        int64_t cT0 = PerfNow();
        // Fade: only the content goes through the zone's fade mask (its own Fade, times the
        // brand's and clock's where it shares their rows); the background above stays whole.
        ID2D1LinearGradientBrush* fadeMask = nullptr;
        D2D1_RECT_F fadeBounds = visibleRect;
        if (fadeBounds.left <= brandEdgeX + 0.5f) fadeBounds.left = 0.0f;   // ticker under the brand
        {
            FadeRamp ramps[kMaxFadeRamps];
            unsigned rampCount = 0;
            if (const RegionFade* zf = LayoutCompile::FindZoneFade(ActiveEffectsConfig(), z.role, z.id)) {
                if (zf->side != FadeSide::Right)
                    ramps[rampCount++] = {visibleRect.left + zf->width, visibleRect.left};
                if (zf->side != FadeSide::Left)
                    ramps[rampCount++] = {visibleRect.right - zf->width, visibleRect.right};
            }
            if (brandFadeW > 0.0f && sharesRows(visibleRect, brandRect))
                ramps[rampCount++] = {brandOnLeft ? brandInnerX + brandFadeW : brandInnerX - brandFadeW, brandInnerX};
            if (clockFadeW > 0.0f && sharesRows(visibleRect, clockRect))
                ramps[rampCount++] = {clockOnLeft ? clockInnerX + clockFadeW : clockInnerX - clockFadeW, clockInnerX};
            if (rampCount > 0 && g_zoneFadeLayer)
                fadeMask = MakeFadeMaskBrush(fadeBounds.left, fadeBounds.right, ramps, rampCount);
        }
        if (fadeMask) {
            D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
                fadeBounds, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                D2D1::IdentityMatrix(), 1.0f, fadeMask, D2D1_LAYER_OPTIONS_NONE);
            g_rt->PushLayer(&lp, g_zoneFadeLayer);
            ++g_fp.layersPushed;
        }
        RenderZone(z, r, visibleRect, brandEdgeX);
        if (fadeMask) {
            g_rt->PopLayer();
            fadeMask->Release();
        }
        contentTotal += PerfUs(cT0);
        g_fp.usBg += bgZoneUs;
    }
    g_fp.usContent = contentTotal;
    // usBg is the per-zone bg paint accumulated above (excludes content).
    // No additional bookkeeping here.

    // Drag anchor-dim post-loop pass. Paints the BLACK fill + WHITE phantom
    // outline at the dragged zone's pre-drag anchor rect AFTER every sibling
    // has rendered, so the sibling that now occupies the anchor slot can't
    // mask the overlay (the in-loop placement was iteration-order-dependent).
    if (g_editorMode == EditorMode::LayoutEdit && g_dynBrush) {
        std::wstring draggedId;
        D2D1_RECT_F dragAnchor;
        if (Editor_GetActiveDragZoneIdForSelectionRestore(draggedId) &&
            Editor_GetActiveDragAnchorForZoneId(draggedId, dragAnchor))
        {
            g_dynBrush->SetColor({0.0f, 0.0f, 0.0f, kEditorDragDimAlpha});
            g_rt->FillRectangle(dragAnchor, g_dynBrush);
            g_dynBrush->SetColor({1.0f, 1.0f, 1.0f, kEditorDragPhantomAlpha});
            g_rt->DrawRectangle(dragAnchor, g_dynBrush, kEditorDragPhantomStroke);
        }
    }

    // container anchor-dim + destination-pulse post-loop pass. Mirrors the leaf anchor-dim
    // pass directly above but operates on container drags (the leaf accessor returns false
    // for containers, so the previous block falls through). Three visual surfaces, matching
    // the leaf model:
    //   1. Anchor (pre-drag rect) — BLACK fill + WHITE phantom outline. Communicates "the
    //      container started here."
    //   2. Destination (current resolved outer rect) — WHITE pulse fill at the same
    //      kPulseFloor/kPulseAmp rhythm as the leaf destination pulse (main.cpp).
    //      Communicates "this is the slot it will land in." When no mid-drag reorder has
    //      occurred, destination == anchor and the pulse renders under the phantom outline
    //      (same overlap behavior as leaf drags).
    //   3. Ghost (cursor-anchored) — already painted by the container ghost branch later in
    //      this function (line ~2073). Unchanged.
    // Descendant zones were suppressed in the main loop above, so the anchor + destination
    // painted here never compete with double-rendered children. Reuses s2_containerGi
    // (hoisted before the main zone loop) for both anchor and destination rects.
    if (s2_containerDragActive && g_dynBrush) {
        // Anchor (pre-drag) — black dim + white phantom outline.
        g_dynBrush->SetColor({0.0f, 0.0f, 0.0f, kEditorDragDimAlpha});
        g_rt->FillRectangle(s2_containerGi.anchorRect, g_dynBrush);
        g_dynBrush->SetColor({1.0f, 1.0f, 1.0f, kEditorDragPhantomAlpha});
        g_rt->DrawRectangle(s2_containerGi.anchorRect, g_dynBrush,
                            kEditorDragPhantomStroke);

        // Destination (current resolved outer rect = post-mutation slot) — white pulse.
        // Same rhythm constants as the leaf destination pulse for visual parity.
        constexpr float kPulseFloor    = 0.20f;
        constexpr float kPulseAmp      = 0.20f;
        constexpr double kPulsePeriod  = 1.4;
        constexpr double kPulseRate    = 6.28318530717958647692 / kPulsePeriod;
        const float pulseAlpha = kPulseFloor +
            kPulseAmp * ((float)std::sin(g_animTime * kPulseRate) + 1.0f);
        g_dynBrush->SetColor({1.0f, 1.0f, 1.0f, pulseAlpha});
        g_rt->FillRectangle(s2_containerGi.srcRect, g_dynBrush);
    }

    // V15-4b — hover-rejection tint pass. Paints kEditorRejectionFlashColor at
    // pulse-modulated alpha on whichever debugRect Editor_GetHoverTintDebugRectIdx selects
    // (Rejected container OR deepest cursor-containing rect during NoHit transit). Renders
    // BETWEEN zone bg/content and the ghost phase below so child zones inside the tinted
    // rect remain visible through the translucency, and the ghost stays on top.
    if (g_editorMode == EditorMode::LayoutEdit && Editor_IsDragActive() &&
        g_dynBrush && g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        const auto& dr = g_cfg.profiles[g_activeProfileIdx].debugRects;
        const int tintIdx = Editor_GetHoverTintDebugRectIdx(dr);
        if (tintIdx >= 0 && tintIdx < (int)dr.size()) {
            const auto& d = dr[(size_t)tintIdx];
            const float pulseAlpha = kRejectPulseFloor + kRejectPulseAmp *
                ((float)std::sin(g_animTime * kRejectPulseRate) + 1.0f);
            D2D1_COLOR_F c = kEditorRejectionFlashColor;
            c.a = pulseAlpha;
            g_dynBrush->SetColor(c);
            const D2D1_RECT_F r = {d.outerX, d.outerY,
                                   d.outerX + d.outerW,
                                   d.outerY + d.outerH};
            g_rt->FillRectangle(r, g_dynBrush);
        }
    }

    // V15-2.2 — full-content ghost clone. Renders the dragged zone's actual content at the
    // cursor position with reduced opacity and a subtle drop shadow. The placeholder pass
    // above suppressed the dragged zone's normal render at its compiled dest rect; this
    // phase completes the affordance. Runs only when a Reposition leaf drag is active
    // (accessor's G5 gate); cost when dormant is one bool check + g_zones.size() accessor
    // calls that short-circuit on the first conjunct miss.
    if (g_editorMode == EditorMode::LayoutEdit && Editor_IsDragActive()) {
        for (size_t i = 0; i < g_zones.size(); ++i) {
            Zone& z = g_zones[i];
            D2D1_RECT_F ghostRect;
            if (!Editor_TryGetGhostRectForZoneId(z.id, naturalRects[i],
                                                  ghostRect))
                continue;
            // C6 — subtle drop shadow (retained from V15-2.1 polish).
            const D2D1_ROUNDED_RECT shadowRr = {
                D2D1::RectF(ghostRect.left + 3.0f, ghostRect.top + 3.0f,
                            ghostRect.right + 3.0f, ghostRect.bottom + 3.0f),
                4.0f, 4.0f
            };
            g_dynBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.35f));
            g_rt->FillRoundedRectangle(shadowRr, g_dynBrush);
            // C3 — reduced-opacity layer wrapping the full content render. Passing nullptr
            // as the layer pointer auto-allocates per D2D semantics; the ghost phase fires at
            // most once per frame so a temporary is appropriate.
            D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
                D2D1::InfiniteRect(), nullptr,
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                D2D1::IdentityMatrix(), kEditorDragGhostOpacity,
                nullptr, D2D1_LAYER_OPTIONS_NONE);
            g_rt->PushLayer(&lp, nullptr);
            ++g_fp.layersPushed;
            paintZoneBg(z, ghostRect);
            RenderZone(z, ghostRect, ghostRect, brandEdgeX);
            g_rt->PopLayer();
            // Ghost thumbnail outline — 2px white rounded stroke. Drawn
            // OUTSIDE the opacity layer at full alpha so the edge stays
            // crisp regardless of kEditorDragGhostOpacity tuning. Before
            // the flash overlay below so the flash paints over it during
            // post-rejection beats.
            g_dynBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            const D2D1_ROUNDED_RECT outlineRr = { ghostRect, 4.0f, 4.0f };
            g_rt->DrawRoundedRectangle(outlineRr, g_dynBrush, 2.0f);
            // V15-4b — hover-rejection ghost overlay. Mirrors the destination-area pulse on
            // the ghost so both surfaces signal red simultaneously while hovering a
            // rejected target. Same pulse rhythm as the container tint.
            if (Editor_IsHoverRejectionActive()) {
                const float pulseAlpha = kRejectPulseFloor + kRejectPulseAmp *
                    ((float)std::sin(g_animTime * kRejectPulseRate) + 1.0f);
                D2D1_COLOR_F c = kEditorRejectionFlashColor;
                c.a = pulseAlpha;
                g_dynBrush->SetColor(c);
                g_rt->FillRoundedRectangle(outlineRr, g_dynBrush);
            }
            // V15-3.1 (revised) — rejection-flash color overlay. Painted AFTER the
            // 0.75-opacity content layer pops so the rectangle paints at the constant's
            // declared alpha (0.75) over the rendered ghost rather than getting
            // double-multiplied by the layer opacity. Cleared automatically when
            // Editor_AdvanceZoneTweens transitions flash → snap-back and clears
            // flashActive. Single-call addition; zero cost when flashActive is false (the
            // predicate gates on a single bool).
            if (Editor_DragGhostIsFlashing()) {
                g_dynBrush->SetColor(kEditorRejectionFlashColor);
                const D2D1_ROUNDED_RECT flashRr = {
                    ghostRect, 4.0f, 4.0f
                };
                g_rt->FillRoundedRectangle(flashRr, g_dynBrush);
            }
            break;  // at most one dragged zone per gesture
        }
    }

    // b — container ghost render branch. Pattern-17 anti-invocation: this is a SEPARATE
    // render surface from the leaf ghost above (subtree-translate render, not per-zone
    // substitution), so tier-6 cluster stays at 3. The accessor handles flash + snap-back
    // interpolation internally; render path is pure consumer.
    //
    // Composition: D2D translate transform offsets the dragged container's subtree from its
    // compiled source rect to the cursor-anchored ghost rect. paintZoneBg + RenderZone draw
    // each descendant leaf at its NATURAL compiled position; the transform handles offset.
    // Layer pushes 0.75 opacity uniformly over the whole subtree. Outline + overlays paint
    // AFTER the transform pop at full alpha so the perimeter and rejection feedback stay
    // crisp.
    if (g_editorMode == EditorMode::LayoutEdit && Editor_IsDragActive()) {
        EditorContainerGhostInfo gi{};
        if (Editor_TryGetContainerGhostInfo(gi)) {
            const D2D1_RECT_F& ghost = gi.ghostRect;
            const D2D1_RECT_F& src   = gi.srcRect;
            const D2D1_ROUNDED_RECT shadowRr = {
                D2D1::RectF(ghost.left + 3.0f, ghost.top + 3.0f,
                            ghost.right + 3.0f, ghost.bottom + 3.0f),
                4.0f, 4.0f
            };
            g_dynBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.35f));
            g_rt->FillRoundedRectangle(shadowRr, g_dynBrush);
            D2D1_MATRIX_3X2_F savedTx;
            g_rt->GetTransform(&savedTx);
            const D2D1_MATRIX_3X2_F translate = D2D1::Matrix3x2F::Translation(
                ghost.left - src.left, ghost.top - src.top);
            g_rt->SetTransform(translate * savedTx);
            D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
                D2D1::InfiniteRect(), nullptr,
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                D2D1::IdentityMatrix(), kEditorDragGhostOpacity,
                nullptr, D2D1_LAYER_OPTIONS_NONE);
            g_rt->PushLayer(&lp, nullptr);
            ++g_fp.layersPushed;
            for (size_t i = 0; i < g_zones.size(); ++i) {
                Zone& z = g_zones[i];
                if (!Editor_ZoneIsDescendantOfContainer(z.id, gi.draggedContainer))
                    continue;
                paintZoneBg(z, naturalRects[i]);
                RenderZone(z, naturalRects[i], naturalRects[i], brandEdgeX);
            }
            g_rt->PopLayer();
            g_rt->SetTransform(savedTx);
            // Outline + overlays in canvas coords (post-transform-pop) so
            // they paint at the ghost's actual screen position.
            g_dynBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            const D2D1_ROUNDED_RECT outlineRr = { ghost, 4.0f, 4.0f };
            g_rt->DrawRoundedRectangle(outlineRr, g_dynBrush, 2.0f);
            if (Editor_IsHoverRejectionActive()) {
                const float pulseAlpha = kRejectPulseFloor + kRejectPulseAmp *
                    ((float)std::sin(g_animTime * kRejectPulseRate) + 1.0f);
                D2D1_COLOR_F c = kEditorRejectionFlashColor;
                c.a = pulseAlpha;
                g_dynBrush->SetColor(c);
                g_rt->FillRoundedRectangle(outlineRr, g_dynBrush);
            }
            if (Editor_DragGhostIsFlashing()) {
                g_dynBrush->SetColor(kEditorRejectionFlashColor);
                g_rt->FillRoundedRectangle(outlineRr, g_dynBrush);
            }
        }
    }

    // A widget's own background (brand panel, clock), filled over r. With an edge fade
    // (effects.regions.<key>.background.fade) it goes through an opacity mask that is whole
    // `fadeWidth` px in from each chosen edge and nothing at the edge, eased as every fade
    // (MakeFadeMaskBrush, cached), in the main target's fade layer, which no zone holds at
    // this point. Only the fill is masked: the text and logo drawn after it stay whole.
    auto fillWidgetBg = [&](const ColorSpec& spec, const RegionBackground* rb,
                            const D2D1_RECT_F& r) {
        ID2D1LinearGradientBrush* mask = nullptr;
        const float rw = r.right - r.left;
        if (rb && rb->enabled && rb->fadeEdge != BgFadeEdge::Off && rb->fadeWidth > 0.0f &&
            rw > 0.0f && g_zoneFadeLayer) {
            const float w = std::min(rb->fadeWidth, rw);
            FadeRamp ramps[2];
            unsigned n = 0;
            if (rb->fadeEdge != BgFadeEdge::Right) ramps[n++] = {r.left + w,  r.left};
            if (rb->fadeEdge != BgFadeEdge::Left)  ramps[n++] = {r.right - w, r.right};
            mask = MakeFadeMaskBrush(r.left, r.right, ramps, n);
        }
        if (mask) {
            D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
                r, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                D2D1::IdentityMatrix(), 1.0f, mask, D2D1_LAYER_OPTIONS_NONE);
            g_rt->PushLayer(&lp, g_zoneFadeLayer);
            ++g_fp.layersPushed;
        }
        {
            CsBrush cb(spec, r);
            g_rt->FillRectangle(r, cb);
        }
        if (mask) {
            g_rt->PopLayer();
            mask->Release();
        }
    };

    // Clock chrome: optional bg paint (effects.regions.clock.background) before the
    // time text. By default no bg paints — the underlying chrome-row bg shows through.
    // Set effects.regions.clock.background.gradient to override.
    {
        auto ckIt = ActiveEffectsConfig().regionBackgrounds.find(L"clock");
        if (ckIt != ActiveEffectsConfig().regionBackgrounds.end() && ckIt->second.enabled &&
            clockW > 0.0f) {
            fillWidgetBg(ckIt->second.gradient, &ckIt->second, clockRect);
        }
    }

    // Clock time text.
    if (clockW > 0.0f) {
        struct tm tm = {};
        if (g_capture.active) {
            // Strip capture: a fixed start plus the strip time, the same on every run.
            const int s = kCaptureClockStartSec + (int)(g_capture.frame / g_capture.fps);
            tm.tm_hour = (s / 3600) % 24;
            tm.tm_min  = (s / 60) % 60;
            tm.tm_sec  = s % 60;
            tm.tm_mday = 1;
        } else {
            time_t tt = time(nullptr);
            localtime_s(&tm, &tt);
        }
        wchar_t clockBuf[kClockTextCap];
        const wchar_t* clockStr = FormatClockText(tm, ActiveClockChrome(), clockBuf);
        TraceClockText(clockStr);
        D2D1_RECT_F clockR = {clockRect.left + ActiveClockChrome().padding.left, clockRect.top, clockRect.right - ActiveClockChrome().padding.right, clockRect.bottom};
        CsBrush cb(g_clockText, clockR);
        g_rt->DrawTextW(clockStr, (UINT32)wcslen(clockStr), g_fmtClock, clockR, cb);
    }

    // 7. Late faded-extension bg paint — paints OVER content/chrome in the faded
    // extension strips of seamless zones, BEFORE per-region overlays so that the overlay's
    // darkening still applies on top of the fade strip (otherwise the fade strip would
    // visually skip the readability darkening that the rest of the zone receives, looking
    // too bright). The zone's natural rect (and any non-faded extensions) was painted
    // earlier under content; this pass paints the faded strips on top so the
    // alpha-modulated bg color masks neighboring content (this is what makes a zone's fade
    // actually obscure neighbor text as it tapers).
    //
    // Solid bg → single horizontal alpha-gradient brush, one FillRectangle. Gradient bg →
    // D2D opacity-mask layer combining vertical color gradient with
    //   horizontal alpha gradient (smooth 2D blend, no slice banding).
    passT0 = PerfNow();
    for (size_t i = 0; i < g_zones.size(); ++i) {
        const Zone& z = g_zones[i];
        if (z.renderMode != RenderMode::Seamless) continue;
        if (!z.edges.fadeLeft && !z.edges.fadeRight) continue;

        const RegionBackground* rbp = ResolveZoneEffect(ActiveEffectsConfig().regionBackgrounds, z);
        if (!rbp || !rbp->enabled) continue;
        const RegionBackground& rb = *rbp;

        bool isSolid = !rb.gradient.isGradient || rb.gradient.gradStops.size() < 2;
        const D2D1_RECT_F natural = clipZone(g_zones[i], naturalRects[i]);

        auto paintSolidStrip = [&](float l, float t, float r, float b, float aLeft, float aRight) {
            if (r <= l + 0.5f) return;
            const D2D1_COLOR_F& c = rb.gradient.solid;
            // Strips always run 1 -> 0 or 0 -> 1: the eased fade starts at the opaque end.
            const bool opaqueLeft = aLeft >= aRight;
            ID2D1LinearGradientBrush* brush = MakeFadeBrush(
                {opaqueLeft ? l : r, 0.0f}, {opaqueLeft ? r : l, 0.0f},
                {c.r, c.g, c.b, c.a * (opaqueLeft ? aLeft : aRight)});
            if (!brush) return;
            g_rt->FillRectangle({l, t, r, b}, brush);
            brush->Release();
            ++g_fp.fadeStripsPainted;
        };

        auto paintGradStrip = [&](float l, float t, float r, float b, float aLeft, float aRight) {
            if (r <= l + 0.5f) return;
            // Combine vertical color gradient (the bg) with horizontal alpha gradient (the
            // fade) via a D2D opacity-mask layer. PushLayer composites the layer with the
            // mask brush per-pixel, so the result is a smooth 2D blend (no slice banding).
            // Layer + mask brush refs both stay alive until PopLayer; D2D doesn't AddRef
            // the opacity brush.
            const bool opaqueLeft = aLeft >= aRight;
            ID2D1LinearGradientBrush* mask = MakeFadeBrush(
                {opaqueLeft ? l : r, 0.0f}, {opaqueLeft ? r : l, 0.0f},
                {1.0f, 1.0f, 1.0f, opaqueLeft ? aLeft : aRight});
            if (!mask) return;

            ID2D1Layer* layer = nullptr;
            if (FAILED(g_rt->CreateLayer(nullptr, &layer)) || !layer) {
                mask->Release();
                return;
            }

            D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
                {l, t, r, b}, nullptr,
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(),
                1.0f, mask, D2D1_LAYER_OPTIONS_NONE);
            g_rt->PushLayer(&lp, layer);
            ++g_fp.layersPushed;

            ID2D1LinearGradientBrush* bgBrush = MakeGradBrush(rb.gradient, {l, t, r, b});
            if (bgBrush) {
                g_rt->FillRectangle({l, t, r, b}, bgBrush);
                bgBrush->Release();
            }

            g_rt->PopLayer();
            layer->Release();
            mask->Release();
            ++g_fp.fadeStripsPainted;
        };

        auto paintStrip = [&](float l, float t, float r, float b, float aLeft, float aRight) {
            if (isSolid) paintSolidStrip(l, t, r, b, aLeft, aRight);
            else         paintGradStrip (l, t, r, b, aLeft, aRight);
        };

        // Fade strip starts/ends at the SAME integer pixel as the bg fill's snapped
        // boundary (paintZoneBg above). SnappedZoneRight/Left is the shared rule.
        if (z.edges.fadeRight && z.edges.right) {
            float stripL = SnappedZoneRight(natural);
            float stripR = (z.edges.fadeWidth > 0.0f)
                          ? std::min(artboardW, stripL + z.edges.fadeWidth)
                          : artboardW;
            paintStrip(stripL, natural.top, stripR, natural.bottom, 1.0f, 0.0f);
        }
        if (z.edges.fadeLeft && z.edges.left) {
            float stripR = SnappedZoneLeft(natural);
            float stripL = (z.edges.fadeWidth > 0.0f)
                          ? std::max(availL, stripR - z.edges.fadeWidth)
                          : availL;
            paintStrip(stripL, natural.top, stripR, natural.bottom, 0.0f, 1.0f);
        }
    }
    g_fp.usLateFade = PerfUs(passT0);

    // 8. Per-region OVERLAYS — readability/depth layers painted OVER content.
    // Single source: effects.regions.<id>.overlay. Explicit-only — no fallback synthesis.
    // A region with no entry gets no overlay.
    auto paintOverlay = [&](const RegionOverlay& ro, D2D1_RECT_F brushRect, D2D1_RECT_F destRect) {
        if (!ro.enabled) return;
        if (ro.opacity <= 0.0f) return;
        if (!ro.gradient.isGradient || ro.gradient.gradStops.size() < 2) return;
        destRect.left  -= ro.bleedLeft;
        destRect.right += ro.bleedRight;
        if (destRect.right <= destRect.left || destRect.bottom <= destRect.top) return;
        if (brushRect.right <= brushRect.left || brushRect.bottom <= brushRect.top) return;

        ColorSpec mod = ro.gradient;
        for (auto& st : mod.gradStops) st.color.a *= ro.opacity;

        ID2D1LinearGradientBrush* gb = MakeGradBrush(mod, brushRect);
        if (gb) {
            g_rt->FillRectangle(destRect, gb);
            gb->Release();
        }
    };

    passT0 = PerfNow();

    // Axis-aligned rect subtraction: writes parts of `a` not covered by `b`
    // into `out` (up to four sub-rectangles: top / bottom / left / right
    // strips). Used below to ensure overlapping zones don't double-darken
    // their shared area — the LATER zone in declared order "wins" the
    // overlap, and earlier zones paint only the residual.
    //
    // Output vector is APPENDED to (caller clears once per outer iteration);
    // this lets the segmentation loop reuse a single scratch vector across
    // all rectSubtract calls in a frame instead of allocating a fresh
    // std::vector each time. At 50 zones with overlay this cuts ~2500
    // small-vector heap allocations per frame down to a handful of vector
    // capacity grows that amortize across the run.
    auto rectSubtract = [](D2D1_RECT_F a, D2D1_RECT_F b, std::vector<D2D1_RECT_F>& out) {
        ++g_fp.rectSubtractCalls;
        if (b.right <= a.left || b.left >= a.right || b.bottom <= a.top || b.top >= a.bottom) {
            out.push_back(a);
            return;
        }
        float xL = std::max(a.left,   b.left);
        float xR = std::min(a.right,  b.right);
        float yT = std::max(a.top,    b.top);
        float yB = std::min(a.bottom, b.bottom);
        if (a.top    < yT) out.push_back({a.left, a.top, a.right, yT      });
        if (a.bottom > yB) out.push_back({a.left, yB,    a.right, a.bottom});
        if (a.left   < xL) out.push_back({a.left, yT,    xL,      yB      });
        if (a.right  > xR) out.push_back({xR,     yT,    a.right, yB      });
    };

    // Scratch buffers reused by the segmentation loop; cleared at each
    // outer-zone iteration. Marked static so capacity persists across
    // frames — the first few frames warm up to a stable size, after which
    // .clear() / .push_back() / .swap() are O(1) heap-allocation-free.
    // Render() is single-threaded (drives off the message pump), so static
    // is safe.
    static std::vector<D2D1_RECT_F> s_segs;
    static std::vector<D2D1_RECT_F> s_next;

    // Per-zone overlays. Each zone paints ONE overlay over its visible area:
    //   • dest extends to chrome boundary on NON-faded directional edges only (faded edges
    //     = sidebar-style; the bg's fade strip handles the visual blend, and extending
    //     overlay there would double-darken the neighbor).
    //   • dest is clipped against later zones' natural rects so overlapping zones (e.g. an
    //     alerts sidebar overlapping main in User View) don't compound overlays. The
    //     later-declared zone owns the overlap; earlier zones paint the residual segments
    //     only. Result: every visible area gets exactly one zone overlay, no
    //     double-darkening.
    for (size_t i = 0; i < g_zones.size(); ++i) {
        const Zone& z = g_zones[i];
        const RegionOverlay* ovp = ResolveZoneEffect(ActiveEffectsConfig().regionOverlays, z);
        if (!ovp) continue;

        const D2D1_RECT_F natural = clipZone(g_zones[i], naturalRects[i]);
        D2D1_RECT_F dest = natural;
        if (z.renderMode == RenderMode::Seamless) {
            bool fadeL = z.edges.fadeLeft  && z.edges.left;
            bool fadeR = z.edges.fadeRight && z.edges.right;
            const SeamlessLimits lim = seamlessStopAtZones(z, natural,
                {availL, 0.0f, availR, g_windowHeight});
            if (z.edges.left   && !fadeL && dest.left   > lim.left)          dest.left   = lim.left;
            if (z.edges.right  && !fadeR && dest.right  < lim.right)         dest.right  = lim.right;
            if (z.edges.top              && dest.top    > lim.top)           dest.top    = lim.top;
            if (z.edges.bottom           && dest.bottom < lim.bottom)        dest.bottom = lim.bottom;
        }

        // Brush sampling rect: when the zone declares both horizontal edges, share the
        // chrome-row sampling space so adjacent regions sample the same gradient at the
        // same y. Otherwise sample against this zone's dest.
        bool spanChromeRow = z.renderMode == RenderMode::Seamless && z.edges.left && z.edges.right;
        D2D1_RECT_F brushRect = spanChromeRow
                                ? D2D1_RECT_F{availL, dest.top, artboardW, dest.bottom}
                                : dest;

        s_segs.clear();
        s_segs.push_back(dest);
        for (size_t j = i + 1; j < g_zones.size(); ++j) {
            // Bounds-skip FIRST (cheaper than the map lookup): if the later
            // zone's natural rect doesn't overlap the original `dest` (the
            // segmentation only carves dest into smaller pieces — never grows
            // beyond it), it can't affect any current segment. This
            // eliminates the rebuild cost in the common case where N zones
            // don't pairwise overlap (e.g. a grid of independent zones each
            // with their own overlay). At 50 grid-laid zones this drops
            // rectSubtract calls from ~1225 (every i,j>i pair) to roughly
            // the count of actually overlapping pairs, AND drops map
            // lookups by the same factor (lookup runs only when geometry
            // already says "yes, potential collision").
            const D2D1_RECT_F& other = naturalRects[j];
            if (other.right  <= dest.left || other.left >= dest.right ||
                other.bottom <= dest.top  || other.top  >= dest.bottom)
                continue;
            if (!ResolveZoneEffect(ActiveEffectsConfig().regionOverlays, g_zones[j])) continue;
            s_next.clear();
            for (const auto& seg : s_segs) rectSubtract(seg, other, s_next);
            s_segs.swap(s_next);
            if (s_segs.empty()) break;
        }

        for (const auto& seg : s_segs) {
            paintOverlay(*ovp, brushRect, seg);
            ++g_fp.overlaySegments;
        }
    }

    // The brand overlay paints with the brand panel, over its logo or text (see below).

    // Clock overlay — sampled against the chrome-row rect (same as adjacent ticker zones),
    // rendered into clock's own rect. No legacy fallback — explicit-only.
    {
        auto it = ActiveEffectsConfig().regionOverlays.find(L"clock");
        if (it != ActiveEffectsConfig().regionOverlays.end()) {
            // clockRect is the EffectiveClockRect computed above; brushRect spans
            // band-left..window-right for gradient sampling continuity with adjacent
            // ticker zones.
            D2D1_RECT_F brushRect = {availL, 0.0f, artboardW, clockRect.bottom - clockRect.top};
            paintOverlay(it->second, brushRect, clockRect);
        }
    }
    g_fp.usOverlay = PerfUs(passT0);

    // Per-zone drop shadows — horizontal alpha gradient cast outside the zone on its
    // declared side. Generalized version of the brand drop shadow: every zone can opt
    // in via effects.regions.<id>.shadow. Painted AFTER overlays so the shadow reads
    // as depth on top of the neighboring region's content+overlay; brand chrome
    // still wins z-order because it paints last.
    passT0 = PerfNow();
    for (size_t i = 0; i < g_zones.size(); ++i) {
        const Zone& z = g_zones[i];
        const RegionShadow* rsp = ResolveZoneEffect(ActiveEffectsConfig().regionShadows, z);
        if (!rsp || !rsp->enabled || rsp->width <= 0.0f) continue;
        const RegionShadow& rs = *rsp;

        // Shadow's join edge uses the SAME snap rule as paintZoneBg / fade strip
        // (SnappedZoneRight / SnappedZoneLeft). Bg ends at that column, shadow
        // starts at that column — no subpixel mismatch, no 1-pixel flicker.
        const D2D1_RECT_F nat = clipZone(z, naturalRects[i]);
        D2D1_POINT_2F p0, p1;
        D2D1_RECT_F sr;
        if (rs.side == ShadowSide::Right) {
            float edge = SnappedZoneRight(nat);
            sr = { edge,             nat.top, edge + rs.width, nat.bottom };
            p0 = { edge,             0.0f };           // dark at zone edge
            p1 = { edge + rs.width,  0.0f };           // transparent at far edge
        } else {
            float edge = SnappedZoneLeft(nat);
            sr = { edge - rs.width,  nat.top, edge,            nat.bottom };
            p0 = { edge,             0.0f };           // dark at zone edge
            p1 = { edge - rs.width,  0.0f };           // transparent at far edge
        }
        sr = clipToAvail(sr);   // a shadow never darkens the brand or clock
        if (sr.right <= sr.left || sr.bottom <= sr.top) continue;

        ID2D1LinearGradientBrush* brush = MakeFadeBrush(p0, p1, {0.0f, 0.0f, 0.0f, rs.alpha});
        if (!brush) continue;
        g_rt->FillRectangle(sr, brush);
        brush->Release();
        ++g_fp.shadowsPainted;
    }
    g_fp.usShadow = PerfUs(passT0);

    passT0 = PerfNow();

    // Brand chrome — painted LAST so it sits on top of everything (zone bg, content,
    // clock chrome, late fade strips, per-region overlays). Without this ordering the
    // brand panel gets darkened by any zone overlay that extends across its area
    // (e.g. an alerts sidebar with edges:["right"] paints overlay across [0, artboardW]),
    // which the user reads as an unwanted "drop shadow" on brand. The brand drop
    // shadow gradient cast to the RIGHT of the panel is preserved — it's a depth
    // cue, not a darkening of brand itself.
    {
        // brand chrome paint reads from EffectiveBrandRect (resolved once at the top of
        // Render). When chrome.present, this is the declared chrome.brand rect; otherwise
        // the canonical implicit (0,0,brandW,brandH). brandH derives from the rect so a
        // shorter-than-window chrome.brand renders at the declared height.
        const float brandH = brandRect.bottom - brandRect.top;
        const D2D1_RECT_F brandR = brandRect;
        g_rt->PushAxisAlignedClip(brandR, D2D1_ANTIALIAS_MODE_ALIASED);

        const ColorSpec* brandBgSpec = &g_brandBg;
        const RegionBackground* brandBg = nullptr;
        auto brbgIt = ActiveEffectsConfig().regionBackgrounds.find(L"brand");
        if (brbgIt != ActiveEffectsConfig().regionBackgrounds.end() && brbgIt->second.enabled) {
            brandBgSpec = &brbgIt->second.gradient;
            brandBg     = &brbgIt->second;
        }
        fillWidgetBg(*brandBgSpec, brandBg, brandR);

        if (g_brandBitmap) {
            D2D1_SIZE_F bs = g_brandBitmap->GetSize();
            float imgW = ActiveBrandChrome().image.width > 0.0f
                         ? ActiveBrandChrome().image.width
                         : brandW;
            float imgH = imgW * (bs.height / bs.width);
            if (imgH > brandH) {
                float k = brandH / imgH;
                imgW *= k;
                imgH *= k;
            }
            float x = brandR.left;
            switch (ActiveBrandChrome().image.alignment) {
                case TextAlign::Center: x = brandR.left + (brandW - imgW) * 0.5f; break;
                case TextAlign::Right:  x = brandR.left +  brandW - imgW;         break;
                case TextAlign::Left:
                default:                                                          break;
            }
            float y = brandR.top + (brandH - imgH) * 0.5f;
            D2D1_RECT_F dest = {x, y, x + imgW, y + imgH};
            g_rt->DrawBitmap(g_brandBitmap, dest, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            D2D1_RECT_F brandTR = {brandR.left + ActiveBrandChrome().padding.left,
                                   brandR.top,
                                   brandR.right - ActiveBrandChrome().padding.right,
                                   brandR.bottom};
            CsBrush cb(g_brandText, brandTR);
            DrawBrandText(brandTR, cb);
        }

        // Brand overlay (explicit-only): over the panel's logo or text, inside the brand's
        // clip, so it reads on the brand instead of being hidden under the opaque panel.
        auto brovIt = ActiveEffectsConfig().regionOverlays.find(L"brand");
        if (brovIt != ActiveEffectsConfig().regionOverlays.end())
            paintOverlay(brovIt->second, brandR, brandR);

        g_rt->PopAxisAlignedClip();
    }

    // Widget shadows: each widget casts an eased black fade from its inner edge (a whole
    // pixel, EffectiveBrandRect / EffectiveClockRect) out over the content beside it, at the
    // shadow's strength at the edge and nothing at its width. The clock's is off unless its
    // key is set. Off (enabled false or width 0) draws nothing.
    auto paintWidgetShadow = [&](const D2D1_RECT_F& w, bool onLeft,
                                 const LayoutCompile::WidgetShadow& s) {
        if (w.right <= w.left || !s.enabled || s.width <= 0.0f || s.alpha <= 0.0f) return;
        const float edge = onLeft ? w.right : w.left;
        const float farX  = onLeft ? edge + s.width : edge - s.width;
        D2D1_RECT_F sr = {std::min(edge, farX), w.top, std::max(edge, farX), w.bottom};
        sr.left  = std::max(sr.left,  0.0f);
        sr.right = std::min(sr.right, artboardW);
        if (sr.right <= sr.left) return;
        if (ID2D1LinearGradientBrush* shadow =
                MakeFadeBrush({edge, 0.0f}, {farX, 0.0f}, {0.0f, 0.0f, 0.0f, s.alpha})) {
            g_rt->FillRectangle(sr, shadow);
            shadow->Release();
        }
    };
    paintWidgetShadow(clockRect, clockOnLeft, clockShadow);
    paintWidgetShadow(brandRect, brandOnLeft, brandShadow);
    g_fp.usBrand = PerfUs(passT0);

    passT0 = PerfNow();

    // 9. Transition blends — thin OVERLAP strips that SMOOTH the seam between two regions'
    // existing overlays. They are NOT additional shadow layers; per-region overlays own all
    // darkness/contrast. Strips anchor at the geometric boundary and bleed INTO each adjacent
    // region so they overlap the terminating alpha ramps of the regions' overlays, blending
    // them at LOW opacity. Heavy gradients here will compound with the overlays underneath
    // and reintroduce the seam they're meant to hide — keep opacity ≈0.10–0.25.
    auto paintTransition = [&](const std::wstring& key, float anchorX, float top, float bottom) {
        auto it = ActiveEffectsConfig().transitions.find(key);
        if (it == ActiveEffectsConfig().transitions.end()) return;
        const TransitionBlend& tb = it->second;
        if (!tb.explicitConfig || !tb.enabled) return;
        if (tb.opacity <= 0.0f) return;
        if (!tb.gradient.isGradient || tb.gradient.gradStops.size() < 2) return;

        float bL = (tb.bleedLeft  >= 0.0f) ? tb.bleedLeft  : tb.width * 0.5f;
        float bR = (tb.bleedRight >= 0.0f) ? tb.bleedRight : tb.width * 0.5f;
        if (bL <= 0.0f && bR <= 0.0f) return;

        D2D1_RECT_F r = {anchorX - bL, top, anchorX + bR, bottom};
        if (r.right <= r.left || r.bottom <= r.top) return;

        ColorSpec mod = tb.gradient;
        for (auto& st : mod.gradStops) st.color.a *= tb.opacity;

        ID2D1LinearGradientBrush* gb = MakeGradBrush(mod, r);
        if (gb) {
            g_rt->FillRectangle(r, gb);
            gb->Release();
        }
    };

    // brand_to_main: anchor at the brand's inner edge (its right edge on the left end, the
    // default; the strip is not mirrored for a brand on the right). With the brand on the
    // left, bleed_left eats back into the brand panel; bleed_right reaches into the
    // main zone, overlapping main's overlay alpha ramp. anchors derive from chrome rects so
    // chrome-active profiles get transition strips at the declared chrome boundary.
    if (brandW > 0.0f) paintTransition(L"brand_to_main", brandInnerX, brandRect.top, brandRect.bottom);

    // main_to_clock: anchor at the clock's inner edge (its left edge on the right end, the
    // default). With the clock on the right, bleed_left reaches back into main,
    // overlapping main's trailing fade; bleed_right reaches into the clock panel,
    // overlapping clock's overlay leading edge.
    if (clockW > 0.0f) paintTransition(L"main_to_clock", clockInnerX, clockRect.top, clockRect.bottom);
    g_fp.usTrans = PerfUs(passT0);

    // editor grid-cell guides. Drawn BEFORE the debug overlay so the depth-tinted container
    // outlines paint on top — preserves the pre-Slice-12 z-stack when both Overlay and Grid
    // are on. Editor-mode gate is load-bearing: runtime mode has no Grid pill, so the
    // toggle's initial-false default never bootstraps in runtime, but the explicit gate
    // makes the constraint impossible to violate from a future code path that reuses
    // g_editorGrid in a non-editor context.
    if (g_editorMode == EditorMode::LayoutEdit && !_contentMode && g_editorGrid &&
        g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderEditorGridGuides(g_cfg.profiles[g_activeProfileIdx], artboardW, g_windowHeight);
    }

    // editor sibling-gap guides. Same z-order intent as the Grid pass above (paint under
    // the depth-tinted overlay), same editor-mode + active-profile gate. The two passes
    // drive independent toolbar pills; both can be on or off in any combination. With both
    // on, Grid covers cell structure inside Grid containers, Gaps covers sibling separation
    // inside Row/Column containers — see RenderEditorGapGuides for the explicit Grid-skip
    // rationale.
    if (g_editorMode == EditorMode::LayoutEdit && !_contentMode && g_editorGaps &&
        g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderEditorGapGuides(g_cfg.profiles[g_activeProfileIdx], artboardW, g_windowHeight);
    }

    // Layout debug overlay — drawn on top of everything so authoring boundaries (zones,
    // padding, grid cells) are visually inspectable while the renderer continues to paint
    // its normal content underneath. Toggle is a single `if` inside
    // RenderLayoutDebugOverlay; cost is zero when off.
    if (g_debugOverlay && !_contentMode && g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderLayoutDebugOverlay(g_cfg.profiles[g_activeProfileIdx], artboardW, g_windowHeight);
    }

    // client area is g_windowHeight (production canvas) + an optional editor chrome reserve
    // below. Resolve the actual client height from the render target so the editor chrome
    // can dock into the reserve.
    const float clientH = _clientH;

    // Editor chrome — drawn AFTER the debug overlay so handles and selection halos sit on
    // top of the rect outlines. Selection halos + hover ghost + drag preview ghost are in
    // CANVAS space (they read debugRect outerX/Y) so they MUST render under the same
    // translate transform as the canvas pipeline. RenderEditorChrome also draws the editor
    // banner in canvas-relative coordinates so it lands inside the viewport. Internal
    // early-return when editor mode is off, so runtime-mode cost stays at one bool test.
    if (g_editorMode == EditorMode::LayoutEdit && !_contentMode &&
        g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderEditorChrome(g_cfg.profiles[g_activeProfileIdx], artboardW, g_windowHeight, dt);
    }

    // unified rect-identification tabs. Drawn AFTER RenderEditorChrome so the Figma-style
    // top-right tabs sit on top of the selection halo / brackets / resize handles. Toggle
    // gating: OR of the two existing visualization pills (Overlay / Grid) — either shows
    // tabs. Reviewer override of the audit's recommendation to gate on g_editorGrid alone;
    // the user's "one toggle, not two visual concepts" applied to the new tab system not
    // getting its own dedicated pill, not to collapsing the existing Overlay-alone
    // identification workflow. Backward-compat: Overlay-alone still surfaces tabs;
    // Grid-alone adds tabs + cell separators together.
    if (g_editorMode == EditorMode::LayoutEdit && !_contentMode &&
        g_debugOverlay &&   // the zone name tabs are Overlay's; the selection tag names the selection
        g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
    {
        RenderEditorRectTabs(g_cfg.profiles[g_activeProfileIdx], artboardW, g_windowHeight);
    }

    // V15-2.2 — RenderDragAffordanceGhost retired (V15-2 label-card / V15-2.1 swatch
    // ghost). Replaced by the inline ghost phase inside the zone loop above: full-fidelity
    // zone-content clone at cursor via Editor_TryGetGhostRectForZoneId (tier 6 third
    // canonical instance).

    // pop the translate transform AND the interior clip — everything below renders in
    // CLIENT-PIXEL space (hairlines, toolbar, inspector, rail, status). The pop is
    // unconditional inside the if() so runtime mode pays nothing.
    if (g_editorMode == EditorMode::LayoutEdit) {
        g_rt->SetTransform(_savedTx);
        if (_editorClipped) g_rt->PopAxisAlignedClip();
    }

    // scrollbars. Painted AFTER the canvas clip pops (so the thumbs sit on top of any
    // canvas content that bled to the edge) but BEFORE the hairlines (so the 1-px frame
    // doesn't drop a line through the middle of a thumb). Pill-shaped thumbs, colour chosen
    // from hover/drag globals owned by editor_input.cpp. alpha multiplied by
    // g_editorScrollbarsT (the auto-hide fade). The whole block early-outs when the fade is
    // fully off so we don't pay the rounded-rect fills during idle frames.
    //
    // MIGRATION TARGET: this is the third (and only remaining) ad-hoc scrollbar render site
    // after the popup + inspector were migrated to src/editor/editor_scrollbar.h. Drag +
    // page-step + hover-tint already work here so the migration isn't urgent — but
    // consolidation isn't complete until this surface routes through the shared primitive
    // too. The primitive's Params shape was designed to absorb this surface (custom colors
    // via kEditorScrollThumbIdle/Hover/Drag, two-axis variant when the horizontal scrollbar
    // joins). Touch this when the canvas viewport scrollbar is next opened — don't leave "2
    // shared, 1 orphan" permanent.
    if (g_editorMode == EditorMode::LayoutEdit && !Editor_ContentMode_IsActive() &&
        g_editorScrollbarsT > 0.001f) {
        const EditorScrollbars _sb = Editor_ResolveScrollbars(_vp);
        const float _r = kEditorScrollbarPx * 0.5f;
        const float _vis = g_editorScrollbarsT;
        if (_sb.hasV) {
            D2D1_COLOR_F c = kEditorScrollThumbIdle;
            if      (g_editorScrollDragAxis == EditorScrollDragAxis::Vertical) c = kEditorScrollThumbDrag;
            else if (g_editorScrollHoverV)                                     c = kEditorScrollThumbHover;
            c.a *= _vis;
            g_dynBrush->SetColor(c);
            g_rt->FillRoundedRectangle({_sb.vThumb, _r, _r}, g_dynBrush);
        }
        if (_sb.hasH) {
            D2D1_COLOR_F c = kEditorScrollThumbIdle;
            if      (g_editorScrollDragAxis == EditorScrollDragAxis::Horizontal) c = kEditorScrollThumbDrag;
            else if (g_editorScrollHoverH)                                       c = kEditorScrollThumbHover;
            c.a *= _vis;
            g_dynBrush->SetColor(c);
            g_rt->FillRoundedRectangle({_sb.hThumb, _r, _r}, g_dynBrush);
        }
    }

    // hairline edges around all four sides of the interior viewport — drawn after canvas
    // content so they read as the "frame" containing the design surface. Glass style: the
    // stage's faint border (theme.stageBorder); the stage's own gradient comes with the
    // canvas rework. Content mode covers the canvas, so none of this shows there.
    if (g_editorMode == EditorMode::LayoutEdit && !Editor_ContentMode_IsActive()) {
        g_dynBrush->SetColor(g_editorTheme->stageBorder);
        const D2D1_RECT_F vr = _vp.viewportRect;
        const float s = kEditorViewportEdgeStroke;
        g_rt->FillRectangle({vr.left,  vr.top,        vr.right, vr.top    + s}, g_dynBrush);
        g_rt->FillRectangle({vr.left,  vr.bottom - s, vr.right, vr.bottom    }, g_dynBrush);
        g_rt->FillRectangle({vr.left,      vr.top, vr.left  + s, vr.bottom}, g_dynBrush);
        g_rt->FillRectangle({vr.right - s, vr.top, vr.right,     vr.bottom}, g_dynBrush);
        if (g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size())
        {
            // A strip frame redraws only the strip region; what cannot reach it is skipped.
            const D2D1_RECT_F* redrawOnly = _stripFrame ? &g_chromeStripRect : nullptr;
            RenderEmptyHints(g_cfg.profiles[g_activeProfileIdx], redrawOnly);
            RenderDropLanding(g_cfg.profiles[g_activeProfileIdx]);
            RenderSelectionTag(g_cfg.profiles[g_activeProfileIdx]);
            RenderQuickBar(g_cfg.profiles[g_activeProfileIdx], dt, redrawOnly);
            RenderSpaceBeforePop(g_cfg.profiles[g_activeProfileIdx]);
            PaintSelectionTag(redrawOnly);
            RenderReadOnlyBanner(g_cfg.profiles[g_activeProfileIdx], redrawOnly);
        }
    }

    // advance the editor panels' open animation in lockstep with editor mode. Entering the
    // editor fades them in. Leaving it turns them off at once: the window is already the
    // strip, and a fade-out would draw the panels over it, laid out for the strip's size.
    // At 0 every panel renderer self-no-ops.
    if (g_editorMode == EditorMode::Runtime) {
        g_inspectorOpenT   = 0.0f;
        g_statusStripOpenT = 0.0f;
        g_toolbarOpenT     = 0.0f;
        g_toolRailOpenT    = 0.0f;
        g_leftPanelOpenT   = 0.0f;
    } else {
        const float invTarget = 1.0f;   // fully open
        g_inspectorOpenT = Editor_StepFade(g_inspectorOpenT, invTarget, dt,
                                           kInspectorOpenSec);
        g_statusStripOpenT = Editor_StepFade(g_statusStripOpenT, invTarget, dt,
                                             kStatusStripOpenSec);
        g_toolbarOpenT = Editor_StepFade(g_toolbarOpenT, invTarget, dt,
                                         kToolbarOpenSec);
        g_toolRailOpenT = Editor_StepFade(g_toolRailOpenT, invTarget, dt,
                                          kToolRailOpenSec);
        g_leftPanelOpenT = Editor_StepFade(g_leftPanelOpenT, invTarget, dt,
                                           kLeftPanelOpenSec);
    }
    // scrollbar auto-hide fade. Owned by editor_input.cpp — reads cursor pos, drag state,
    // and the linger timestamp; writes g_editorScrollbarsT which the scrollbar paint block
    // below consumes as an alpha multiplier.
    Editor_StepScrollbarsFade(hwnd, dt);

    // smoothed FPS sample. 500ms window keeps the displayed number steady; cost is one
    // increment + one elapsed compare per frame.
    {
        ++g_fpsFrameCount;
        const double elapsed = g_animTime - g_fpsLastSampleT;
        if (elapsed >= 0.5) {
            g_fpsDisplay = (float)((double)g_fpsFrameCount / elapsed);
            g_fpsFrameCount = 0;
            g_fpsLastSampleT = g_animTime;
        }
    }
    // A strip frame stops here: the panels never reach the strip region, and the cached
    // picture already holds them. In Content mode only the dim over the neighbor zones lies
    // over the strip.
    if (!_stripFrame)       RenderEditorPanels(viewportW, clientH, dt);
    else if (_contentMode)  Editor_ContentPanel_RenderStripDim(Editor_EaseOutCubic(g_leftPanelOpenT));
    if (g_editorMode == EditorMode::Runtime) RenderFirstRunHint(viewportW, clientH);
    // unsaved-changes modal. Lives above ALL chrome so the dim overlay and panel are
    // unambiguously the foreground surface. Self-no-ops when no modal is active (openT
    // settles at 0 and the renderer early-returns). Panel rect is recomputed every frame
    // from (viewportW, clientH) so dragging the window keeps the modal centered.
    // A strip frame only happens while all four of these are closed and settled.
    Editor_Modal_StepAnim(dt);
    if (!_stripFrame) Editor_Modal_Render(viewportW, clientH);
    // popup menu. Lives ABOVE the modal in z-order for determinism, though in practice the
    // modal blocks the popup so they never overlap. Self-no-ops when no popup is active.
    Editor_Popup_StepAnim(dt);
    if (!_stripFrame) Editor_Popup_Render(viewportW, clientH);
    // color / gradient picker. Lives ABOVE the popup in z-order. Self-no-ops when no picker
    // is active.
    Editor_ColorPicker_StepAnim(dt);
    if (!_stripFrame) Editor_ColorPicker_Render(viewportW, clientH);
    // Polish #8 — font picker. Lives ABOVE the color picker in z-order; in practice they
    // don't co-render (the font picker is its own dim-backdrop surface launched from the
    // inspector's font_family row, distinct from any color-swatch source). Self-no-ops when
    // not active.
    Editor_FontPicker_StepAnim(dt);
    if (!_stripFrame) Editor_FontPicker_Render(viewportW, clientH);

    // Retained editor chrome: a strip frame drops its clip; a full editor frame becomes the
    // cached picture (all clips and layers are popped by now).
    if (_stripFrame) g_rt->PopAxisAlignedClip();
    else             StoreChromeCache(_chromeKey, _vp, artboardW, _contentMode);

    passT0 = PerfNow();
    HRESULT hr = g_rt->EndDraw();
    g_fp.usEnd = PerfUs(passT0);

    // Content mode's deferred work, drained here because main's BeginDraw scope has closed:
    // the edited zone went away during drawing (leave the mode), and popup callbacks that
    // changed content (re-run layout).
    if (Editor_ContentPanel_ConsumeDeferredClose() && Editor_ContentMode_IsActive()) {
        Editor_ContentMode_Drop(hwnd);
        Editor_ChromeDirty();
    }
    if (Editor_ContentPanel_ConsumeDeferredReapply()) Editor_ChromeDirty();

    // The GPU went away (driver update, sleep, remote desktop). Drop everything
    // bound to it; the next frame builds a new target.
    if (hr == D2DERR_RECREATE_TARGET) ReleaseMainTarget();

    // Frame timing log, for profiling only: GLAZELINE_PERF=N writes one frame in
    // every N to content.gzl.perf.log, with per-pass times and draw counters.
    if (g_perfEvery <= 0) return;
    static int s_perfFrameMod = 0;
    const double frameMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - frameT0).count();
    const bool emit = (s_perfFrameMod++ % g_perfEvery) == 0;

    // Frame-pacing variance — rolling window of the last RING_SZ frames.
    // Captures the user's "I care about pacing consistency" axis: stable
    // 6ms is fine; oscillating 4-12ms is not. We surface stddev (ms) and
    // the worst delta-from-median across the window. Bookkeeping is two
    // 64-bit reads + one write per frame; the stddev pass runs only on
    // emit (rare relative to frame rate).
    constexpr int RING_SZ = 60;
    static double s_ring[RING_SZ] = {};
    static int    s_ringPos       = 0;
    static int    s_ringFilled    = 0;
    s_ring[s_ringPos] = frameMs;
    s_ringPos = (s_ringPos + 1) % RING_SZ;
    if (s_ringFilled < RING_SZ) ++s_ringFilled;

    if (emit && !g_contentPath.empty()) {
        // Compute pacing stats over the rolling window. n samples sorted only
        // for the median; mean+stddev are single-pass.
        double mean = 0.0, m2 = 0.0;
        for (int i = 0; i < s_ringFilled; ++i) mean += s_ring[i];
        mean /= (s_ringFilled > 0 ? s_ringFilled : 1);
        double maxFrame = 0.0, minFrame = 1e9;
        for (int i = 0; i < s_ringFilled; ++i) {
            double d = s_ring[i] - mean;
            m2 += d * d;
            if (s_ring[i] > maxFrame) maxFrame = s_ring[i];
            if (s_ring[i] < minFrame) minFrame = s_ring[i];
        }
        double stddev = (s_ringFilled > 1) ? std::sqrt(m2 / (double)(s_ringFilled - 1)) : 0.0;
        double spread = (s_ringFilled > 0) ? (maxFrame - minFrame) : 0.0;

        std::wstring perfPath = g_contentPath + L".perf.log";
        std::ofstream f(perfPath.c_str(), std::ios::binary | std::ios::app);
        if (f.is_open()) {
            char line[896];
            sprintf_s(line,
                "frame: zones=%d vis=%d occ=%d groups=%d slides=%d elems=%d "
                "total=%.2fms "
                "occlude=%lldus update=%lldus sync=%lldus bg=%lldus content=%lldus "
                "lfade=%lldus overlay=%lldus shadow=%lldus brand=%lldus trans=%lldus end=%lldus "
                "gradBr=%d alphaBr=%d brSolid=%d layers=%d "
                "rectSub=%d ovSeg=%d fadeStrip=%d shadow=%d vecAlloc=%d "
                "usGradBr=%lldus usAlphaBr=%lldus usGradStops=%lldus usGradOnly=%lldus "
                "gradHit=%d gradMiss=%d "
                "pacing_n=%d pacing_mean=%.2fms pacing_std=%.2fms pacing_min=%.2fms pacing_max=%.2fms pacing_spread=%.2fms\n",
                g_fp.totalZones, g_fp.visibleZones, g_fp.occludedFully,
                g_fp.totalGroups, g_fp.totalSlides, g_fp.totalElems,
                frameMs,
                (long long)g_fp.usOcclude, (long long)g_fp.usUpdate, (long long)g_fp.usSync,
                (long long)g_fp.usBg,      (long long)g_fp.usContent,(long long)g_fp.usLateFade,
                (long long)g_fp.usOverlay, (long long)g_fp.usShadow, (long long)g_fp.usBrand,
                (long long)g_fp.usTrans,   (long long)g_fp.usEnd,
                g_fp.gradBrushAllocs, g_fp.alphaBrushAllocs, g_fp.gradBrushNullSolid, g_fp.layersPushed,
                g_fp.rectSubtractCalls, g_fp.overlaySegments, g_fp.fadeStripsPainted,
                g_fp.shadowsPainted, g_fp.vecAllocsApprox,
                (long long)g_fp.usGradBrush, (long long)g_fp.usAlphaBrush,
                (long long)g_fp.usGradStops, (long long)g_fp.usGradOnly,
                g_fp.gradBrushCacheHits, g_fp.gradBrushCacheMisses,
                s_ringFilled, mean, stddev, minFrame, maxFrame, spread);
            f << line;
        }
    }
}

// CMD_PROFILE_BASE moved to editor/editor_input.h so the toolbar-profile dropdown path in
// editor_input.cpp uses the same constant. Definition lives there as a static constexpr
// (each TU gets its own internal-linkage copy with the same value — no ODR concern).

// Forward decl — definition lives next to WinMain where it's grouped with
// the other window-creation concerns. Called here (profile-switch funnel)
// and from WinMain (initial title after CreateWindowExW).
static void UpdateWindowTitle(HWND hwnd);

// The About box's text. Also written by --about-out (WinMain), so a test can read it.
static std::wstring AboutText()
{
    return L"Glazeline\n\nVersion " GLAZELINE_VERSION_STRING
           L"\n\nA smooth, configurable news ticker for Windows.";
}

// Dispatcher for the right-click menu / toolbar pill clicks. Pulled out of
// WM_NCRBUTTONUP so the toolbar can drive the same behavior without copy-
// pasting the handlers. Cmd == 0 is a no-op (no menu selection / disabled
// pill). PostQuitMessage / profile-switch / settings persistence are part
// of the dispatch — callers don't need to reproduce them.
static void ReportSaveFailure(HWND hwnd)
{
    std::wstring names;
    for (const auto& n : Persist_DirtyProfileNames()) names += L"\n    " + n;
    MessageBoxW(hwnd, (L"These profiles could not be saved:\n" + names +
                       L"\n\nYour changes are still open. Check that the files in assets\\profiles "
                       L"aren't read-only and that the disk isn't full, then save again.").c_str(),
                L"Glazeline", MB_ICONERROR);
}

void Editor_DispatchMenuCmd(HWND hwnd, int cmd)
{
    if (cmd == 0) return;
    if (Editor_ContentMode_OnCommand(hwnd, cmd)) return;   // Content mode's own save, undo, delete
    // route Close through WM_CLOSE instead of PostQuitMessage(0). The latter posts WM_QUIT
    // directly and bypasses the WM_CLOSE prompt arm, so right-click → Close lost the
    // unsaved-changes prompt that Alt+F4 / SC_CLOSE keep. SendMessageW here reenters
    // WndProc synchronously — the arm fires, Cancel works, Save/Discard run, fall-through
    // hits WM_DESTROY which runs Cleanup and posts WM_QUIT. Same close semantics as every
    // other path.
    if      (cmd == 1) SendMessageW(hwnd, WM_CLOSE, 0, 0);
    else if (cmd == 2) {
        g_snapEnabled = !g_snapEnabled;
        g_settings.window.snapEnabled = g_snapEnabled;
        SaveUserSettings(g_settingsPath.c_str(), g_settings);
    }
    else if (cmd == 3) {
        g_alwaysOnTop = !g_alwaysOnTop;
        SetWindowPos(hwnd, g_alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
                     0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        g_settings.window.alwaysOnTop = g_alwaysOnTop;
        SaveUserSettings(g_settingsPath.c_str(), g_settings);
    }
    else if (cmd == 4) {
        g_debugOverlay = !g_debugOverlay;
    }
    // Grid toolbar pill. Editor-mode-only visual layer toggle for the per-Grid-container
    // cell separators rendered by RenderEditorGridGuides. Non-persistent (mirrors
    // g_debugOverlay).
    else if (cmd == 10) {
        g_editorGrid = !g_editorGrid;
    }
    // Gaps toolbar pill. Editor-mode-only visual layer toggle for the per-Row/Column
    // sibling-gap separators rendered by RenderEditorGapGuides. Independent of g_editorGrid
    // — orthogonal visual layers. Non-persistent (mirrors g_debugOverlay / g_editorGrid).
    else if (cmd == 11) {
        g_editorGaps = !g_editorGaps;
    }
    // Developer view: engine detail (ids, flex and pixel math, snapshot and diff, fps).
    // Non-persistent.
    // The top bar's mode switch.
    else if (cmd == kCmdModeContent) {
        Editor_ContentMode_Enter(hwnd);
    }
    else if (cmd == kCmdModeDesign) {
        Editor_ContentMode_Leave(hwnd, nullptr);
    }
    else if (cmd == kCmdClearStrip) {
        if (g_editorMode == EditorMode::LayoutEdit) Editor_ClearStrip(hwnd);
    }
    else if (cmd == kCmdDeveloperView) {
        g_developerView = !g_developerView;
        // The diff is a developer tool: leaving Developer view hides it (its toggle goes too).
        if (!g_developerView) g_snapshotShow = false;
        wchar_t dbg[64];
        swprintf_s(dbg, L"[glazeline] developer-view on=%d\n", (int)g_developerView);
        Editor_InspectorTrace(dbg);
    }
    else if (cmd == 6) {
        g_snapshotPinned.clear();
        g_snapshotLabel.clear();
        if (g_activeProfileIdx >= 0 &&
            g_activeProfileIdx < (int)g_cfg.profiles.size())
        {
            const auto& p = g_cfg.profiles[g_activeProfileIdx];
            for (const auto& z : p.zones) {
                g_snapshotPinned[z.id] = SnapshotEntry{
                    z.x, z.y, z.width, z.height
                };
            }
            SYSTEMTIME st; GetLocalTime(&st);
            wchar_t lbl[160];
            _snwprintf_s(lbl, _TRUNCATE, L"%ls @ %02d:%02d:%02d",
                       p.name.c_str(), st.wHour, st.wMinute, st.wSecond);
            g_snapshotLabel = lbl;
            g_debugOverlay = true;
            g_snapshotShow = true;
            wchar_t dbg[256];
            _snwprintf_s(dbg, _TRUNCATE, L"[glazeline] snapshot: pinned %zu zones from '%ls'\n",
                       g_snapshotPinned.size(), p.name.c_str());
            OutputDebugStringW(dbg);
        }
    }
    else if (cmd == 7) {
        if (!g_snapshotPinned.empty()) {
            g_snapshotShow = !g_snapshotShow;
            if (g_snapshotShow) g_debugOverlay = true;
        }
    }
    else if (cmd == 8) {
        // F3-via-menu auto-flush mirrors the F3 keybind handler in editor_input.cpp.
        if (g_editorMode == EditorMode::LayoutEdit) {
            Editor_Inspector_FlushOnFocusChange(hwnd);
        }
        g_firstRun = false;
        static POINT s_stripPos = {};   // where the strip was docked
        if (g_editorMode == EditorMode::Runtime) {
            RECT strip; GetWindowRect(hwnd, &strip);
            s_stripPos = { strip.left, strip.top };
            g_editorMode = EditorMode::LayoutEdit;
            // capture pre-editor flag state + force-true.
            Editor_PushFlagsForEditorEnter();
            // allocate the per-zone tween array.
            Editor_AllocateTweensForEditorEnter();
            Editor_ApplyWindowSize(hwnd);
            // PROFILE/CANVAS — restore the persisted editor-window POSITION
            // on the Runtime→LayoutEdit edge. Sibling of Editor_ApplyWindowSize
            // (not folded in) because that helper's mid-session callers
            // require SWP_NOMOVE; this enter-only helper completes the
            // persist→reload round-trip and clamps against the nearest
            // monitor's work area.
            Editor_ApplyWindowPositionOnEnter(hwnd);
            // load the active profile's saved view (or fit-to-canvas on first visit). Must
            // run AFTER Editor_ApplyWindowSize so the fit math reads the editor-mode HWND
            // interior through Editor_ResolveShell.
            Editor_LoadProfileViewOrFit();
            OutputDebugStringW(L"[glazeline] editor mode: ON (via menu/toolbar)\n");
        } else {
            // snapshot the active profile's view before leaving editor mode so the next
            // enter restores exactly where the user was.
            Editor_SaveCurrentProfileView();
            g_editorMode = EditorMode::Runtime;
            // restore pre-editor flag state.
            Editor_PopFlagsForEditorExit();
            // free the per-zone tween array + cancel drag.
            Editor_FreeTweensForEditorExit();
            g_editorHoverIdx  = -1;
            g_editorSelectIdx = -1;
        g_editorChromeSel = EditorChromeSel::None;
            g_editorDragKind  = EditorDragKind::None;
            Editor_ApplyWindowSize(hwnd);
            SetWindowPos(hwnd, nullptr, s_stripPos.x, s_stripPos.y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            OutputDebugStringW(L"[glazeline] editor mode: OFF (via menu/toolbar)\n");
        }
    }
    // save the active profile's section-level overrides to settings.json. Invoked by the
    // status-strip Save button and the Ctrl+S keyboard accelerator. No-op when no profile
    // is active.
    else if (cmd == 9) {
        // F44 fix flush typed-but-not-committed edit BEFORE saving so the user's in-flight
        // value lands on disk. The cmd-convergence pattern: flush goes inside this cmd
        // branch so every Save entry path (Ctrl+S keyboard / status-strip button /
        // right-click menu / toolbar / future File→Save) shares one flush site. Future cmd=
        // handlers that disrupt focus should add their flush here too — main.cpp's
        // WM_KEYDOWN no longer auto-flushes on unhandled key.
        if (Editor_Inspector_HasFocus()) {
            Editor_Inspector_FlushOnFocusChange(hwnd);
        }
        if (g_activeProfileIdx >= 0 &&
            g_activeProfileIdx < (int)g_cfg.profiles.size())
        {
            if (!Persist_SaveProfile(g_activeProfileIdx)) ReportSaveFailure(hwnd);
        }
    }
    // toolbar Undo / Redo buttons. Mirrors the Ctrl+Z / Ctrl+Shift+Z keybinding in
    // Editor_OnKeyDown — cancel any in-flight drag first (both state machines), then
    // dispatch. The disabled-state gate in the toolbar render already prevents the click
    // when nothing is undoable / redoable (cmd is published as -1, which the click dispatch
    // in editor_input.cpp suppresses), but Editor_Undo / Editor_Redo also self-guard
    // against empty stacks so this dispatch path stays safe under any future entry point.
    else if (cmd == 12 || cmd == 13) {
        // F44 fix flush typed-but-not-committed edit BEFORE Undo/Redo touches the
        // per-profile stack. Toolbar Undo/Redo pills + future right-click menu entries
        // route here; the Ctrl+Z / Ctrl+Y keybind path in editor_input.cpp also flushes
        // explicitly at its handler. Both entry paths share one flush-semantic at their
        // respective sites — cmd-convergence for command-side, key-handler-local for
        // keybind-side.
        if (Editor_Inspector_HasFocus()) {
            Editor_Inspector_FlushOnFocusChange(hwnd);
        }
        if (g_editorMode == EditorMode::LayoutEdit) {
            if (g_editorDragKind != EditorDragKind::None) {
                Editor_Undo_Abort();
                g_editorDragKind   = EditorDragKind::None;
                g_editorDragHandle = EditorHandle::None;
                g_editorDragRectIdx = -1;
            }
            Editor_CancelDrag(L"undo-redo");
        }
        if (cmd == 12) Editor_Undo(hwnd);
        else           Editor_Redo(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    // Add Zone — routes the Edit menu item, the tool-rail TRC_AddZone
    // button (via Editor_DispatchRailCmd's cmd-30 emit), and any future
    // keyboard accelerator through one site. Editor-mode-only — the
    // dispatch is meaningless in runtime mode (no profile to mutate
    // visibly). Editor_AddZoneIntoSelected self-guards on
    // Editor_ActiveProfileMut() and flushes the inspector + cancels any
    // drag at its top, so the dispatch site stays thin.
    else if (cmd == 30) {
        if (g_editorMode == EditorMode::LayoutEdit) {
            Editor_AddZoneIntoSelected(hwnd);
        }
    }
    // Add Container — cmd 31. Mirror of cmd 30 (Add Zone); routes the
    // Edit menu item + tool-rail TRC_AddContainer button + future
    // keyboard accelerator through one site. Same editor-mode-only
    // gate; Editor_AddContainerIntoSelected self-guards on
    // Editor_ActiveProfileMut and flushes the inspector + cancels
    // any drag at its top.
    else if (cmd == 31) {
        if (g_editorMode == EditorMode::LayoutEdit) {
            Editor_AddContainerIntoSelected(hwnd);
        }
    }
    // Delete — cmd 32. Same shape as cmd 30 / cmd 31; routes the Edit
    // menu "Delete" item, the tool-rail TRC_Delete button, and the
    // VK_DELETE keybind through one site. Editor_DeleteSelected
    // self-guards on active profile + selection + root refusal,
    // and flushes the inspector + cancels any drag at its top.
    else if (cmd == 32) {
        if (g_editorMode == EditorMode::LayoutEdit) {
            Editor_DeleteSelected(hwnd);
        }
    }
    // Cut — cmd 33. Routes Edit menu + Ctrl+X through one site.
    // Editor_CutSelected self-guards on active profile + root refusal
    // + handles inspector flush / drag cancel between the composed
    // copy + delete steps. No confirm modal (move-like; clipboard is
    // the safety).
    else if (cmd == 33) {
        if (g_editorMode == EditorMode::LayoutEdit) {
            Editor_CutSelected(hwnd);
        }
    }
    // Copy — cmd 34. Routes Edit menu + Ctrl+C through one site. Editor_CopySelected
    // self-guards on active profile + root refusal + container refusal. No mutation; safe
    // to run unconditionally when in editor mode.
    else if (cmd == 34) {
        if (g_editorMode == EditorMode::LayoutEdit) {
            Editor_CopySelected(hwnd);
        }
    }
    // Paste — cmd 35. Routes Edit menu + Ctrl+V through one site.
    // Editor_PasteFromClipboard self-guards on clipboard.active +
    // resolves target via Add's resolver + handles grid auto-grow + id-
    // regen + memento undo. Empty clipboard is a no-op with trace emit.
    else if (cmd == 35) {
        if (g_editorMode == EditorMode::LayoutEdit) {
            Editor_PasteFromClipboard(hwnd);
        }
    }
    else if (cmd == 40) {   // Save all
        Editor_Inspector_FlushOnFocusChange(hwnd);
        Persist_SaveAll();
        if (Persist_DirtyCount() > 0) ReportSaveFailure(hwnd);
    }
    else if (cmd == 41) {   // Open assets folder
        const std::wstring dir = g_contentPath.substr(0, g_contentPath.find_last_of(L"\\/"));
        ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    else if (cmd >= 42 && cmd <= 44) {
        if (g_editorMode == EditorMode::LayoutEdit) {
            if      (cmd == 42) Editor_FitCanvasInViewport();
            else if (cmd == 43) Editor_ResetZoom();
            else                Editor_ZoomToSelection();
            Editor_ScrollbarsBumpInteract();
        }
    }
    else if (cmd == 45) {
        MessageBoxW(hwnd,
            L"F3\tOpen or close the editor\n"
            L"F2\tShow or hide the zone labels\n"
            L"Ctrl+S\tSave the layout\n"
            L"Ctrl+Z / Ctrl+Y\tUndo / redo\n"
            L"Ctrl+X / C / V\tCut / copy / paste\n"
            L"Del\tDelete the selection\n"
            L"[  ]  \\\tPrevious zone / next zone / clear\n"
            L"Space + drag\tPan the canvas\n"
            L"Shift+1 / 0 / 2\tFit / actual size / zoom to selection\n"
            L"Tab\tNext field in the inspector\n"
            L"Up / Down\tStep a number (Shift: by 10)\n"
            L"Double-click\tEdit a zone's content",
            L"Keyboard shortcuts", MB_OK);
    }
    else if (cmd == 46) {
        ShellExecuteW(hwnd, L"open", L"https://github.com/jeffreyfrederick/glazeline",
                      nullptr, nullptr, SW_SHOWNORMAL);
    }
    else if (cmd == 48) {
        MessageBoxW(hwnd, (ContentProblem() + L"\n\nFix it in " + g_contentPath +
                           L" and save; the strip updates by itself.").c_str(),
                    L"Content problem", MB_ICONWARNING);
    }
    else if (cmd == 47) {
        MessageBoxW(hwnd, AboutText().c_str(), L"About Glazeline", MB_OK);
    }
    else if (cmd >= CMD_PROFILE_BASE && cmd < CMD_PROFILE_BASE + (int)g_cfg.profiles.size()) {
        // Atomic profile switch — same pipeline used by every reapply hook.
        int newIdx = cmd - CMD_PROFILE_BASE;
        if (newIdx != g_activeProfileIdx) {
            // profile-switch auto-flush. The Q2 rule applies whether the inspector targets
            // the leaving profile or not — flushing before the switch keeps the editor
            // state machine deterministic.
            Editor_Inspector_FlushOnFocusChange(hwnd);
            // cancel any in-flight drag BEFORE the switch. The downstream
            // ApplyFullLayoutPipeline → retarget pass cancels via
            // reason=recompile-invalidated only when the dragged zoneId is absent from the
            // new profile's debugRects; same-zoneId-across-profiles would leave s_dragMode
            // active with stale parentContainer / freeDragTarget pointers into the OLD
            // profile's storage. Explicit cancel closes that gap symmetrically
            // (layout-managed reorder AND manual-coord free-drag) and distinguishes in
            // trace via reason=profile-switch.
            if (g_editorMode == EditorMode::LayoutEdit) {
                Editor_CancelDrag(L"profile-switch");
            }
            // snapshot the OLD profile's view BEFORE flipping g_activeProfileIdx. Only
            // relevant in editor mode — in runtime the globals haven't been touched by the
            // user (canvas isn't editable), so there's nothing fresh to capture. The
            // matching load happens after the window-size pipeline below settles.
            if (g_editorMode == EditorMode::LayoutEdit) {
                Editor_SaveCurrentProfileView();
            }
            g_activeProfileIdx = newIdx;
            g_editorChromeSel  = EditorChromeSel::None;
            UpdateWindowTitle(hwnd);
            wchar_t dbg[256];
            _snwprintf_s(dbg, _TRUNCATE, L"[glazeline] active profile -> '%ls'\n",
                       g_cfg.profiles[g_activeProfileIdx].name.c_str());
            OutputDebugStringW(dbg);

            RefreshActiveProfileResources(hwnd);
            // load the NEW profile's view (or fit on first visit). Runs only in editor mode
            // — runtime mode doesn't render the canvas through the editor transform, so the
            // globals can stay stale until the user re-enters editor.
            if (g_editorMode == EditorMode::LayoutEdit) {
                Editor_LoadProfileViewOrFit();
            }
            ApplyFullLayoutPipeline();

            swprintf_s(dbg, L"[glazeline] runtime zones rebuilt: %d zone(s) @ height %d\n",
                       (int)g_zones.size(), (int)g_windowHeight);
            OutputDebugStringW(dbg);
            g_settings.profile = g_cfg.profiles[g_activeProfileIdx].name;
            SaveUserSettings(g_settingsPath.c_str(), g_settings);
        }
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// ─── layout editor (rendering side) ──────────────────────────────
//
// Mouse interaction + drag commit/preview + canvas hit-testing moved to
// src/editor/editor_input.cpp. main.cpp's editor surface in this region is now limited to
// RENDERING (inspector panel, editor chrome, drag-preview ghost, banner) and the chrome
// dispatchers that the editor input module routes commands through.
//
// Coordinate space: client-area pixels throughout. debugRects already live in window-pixel
// space (CompileProfileLayout compiles against winW × winH), so a client-space mouse point
// hit-tests directly against rect bounds.
//
// kEditorHandleHit / kEditorHandleSize / Editor_DebugRectBounds / Editor_HandleCenter /
// Editor_HandleAt / Editor_HandleCursor / Editor_CommitDrag / Editor_UpdateDragPreview all
// live in editor_input now; the renderer reaches the handle-geometry helpers via the
// externs declared in editor_input.h.

// ─── editor chrome cluster ─────────────────────────────────────
//
// Inspector / status strip / toolbar / tool rail — every render function, every rect /
// point-inside helper, every open-T global, and the rail dispatcher
// (Editor_DispatchRailCmd) moved to src/editor/editor_chrome.{h,cpp}. main.cpp's Render
// reaches the renderers through the function decls in editor_chrome.h; the per-frame fade
// stepping in Render advances g_inspectorOpenT / g_statusStripOpenT / g_toolbarOpenT /
// g_toolRailOpenT through Editor_StepFade against the same externs.
//
// What stays here: RenderEditorChrome (selection halo + brackets + handles + drag preview —
// canvas overlay, not chrome), Editor_DispatchMenuCmd (app-level dispatcher with deep
// settings/snapshot/profile entanglement), and LayoutTypeStr / LayoutErrorFixHint /
// ExtractErrorZoneId (general LayoutType + overlay-banner helpers).

// Editor chrome rendered on top of the existing debug overlay. Pre-conditions:
// editor mode is on; an active profile exists; g_rt + g_fmtDebug + g_dynBrush
// are valid (caller verified). dt is consumed for fade-in stepping.
static void RenderEditorChrome(const DisplayProfile& p, float winW, float winH, float dt)
{
    if (g_editorMode != EditorMode::LayoutEdit) return;
    if (!g_rt || !g_dynBrush || !g_fmtDebug) return;

    // Advance fade-in values. Symmetric on rising / falling edge.
    const float hoverTarget  = (g_editorHoverIdx  >= 0) ? 1.0f : 0.0f;
    const float selectTarget = (g_editorSelectIdx >= 0 ||
                                g_editorChromeSel != EditorChromeSel::None) ? 1.0f : 0.0f;
    const float hoverWas  = g_editorHoverT;
    const float selectWas = g_editorSelectT;
    g_editorHoverT  = Editor_StepFade(g_editorHoverT,  hoverTarget,  dt, EditorTiming::editorHoverFadeSec);
    g_editorSelectT = Editor_StepFade(g_editorSelectT, selectTarget, dt, EditorTiming::editorSelectFadeSec);
    // Test trace: a glow fade just reached its target (once per fade; a value set straight to
    // its target never faded and writes nothing). Not an inspector-channel line, so it does
    // not hold up the test sync.
    const bool hoverDone  = hoverWas  != hoverTarget  && g_editorHoverT  == hoverTarget;
    const bool selectDone = selectWas != selectTarget && g_editorSelectT == selectTarget;
    if ((hoverDone || selectDone) && Editor_InspectorTraceEnabled()) {
        if (hoverDone)
            Editor_TraceAppend(hoverTarget > 0.0f ? L"[editor] glow done which=hover t=1\n"
                                                  : L"[editor] glow done which=hover t=0\n");
        if (selectDone)
            Editor_TraceAppend(selectTarget > 0.0f ? L"[editor] glow done which=select t=1\n"
                                                   : L"[editor] glow done which=select t=0\n");
    }

    // advance the per-zone tween primitive alongside the existing fades. Tween state is
    // keyed by LayoutChild* so it survives recompiles; Editor_RetargetTweensAfterRecompile
    // (called from render_layout.cpp:CompileActiveProfileLayoutForWindow after every
    // recompile) updates targets without snapping currents.
    Editor_AdvanceZoneTweens(dt);

    const float hoverEase  = Editor_EaseOutCubic(g_editorHoverT);
    const float selectEase = Editor_EaseOutCubic(g_editorSelectT);

    // hover / selection colors flow through the active theme. Hover alpha is multiplied by
    // its eased fade so the ghost grows in softly; the selection frame fades in with selectEase.
    const EditorTheme& th = *g_editorTheme;
    D2D1_COLOR_F kHoverCol  = th.hover;
    kHoverCol.a *= hoverEase;

    // ── Hover ghost: 1.5px soft cyan outline. ────────────────────────────
    // outline-style chrome (hover ghost, glow halo, contrast carve, main outline, inner
    // ring, corner brackets) shrinks visually ONLY at zoom > 1 — sqrt falloff so the
    // strokes dampen out of the way at high zoom. At zoom ≤ 1 they stay at the authored
    // screen-pixel thickness (no growth at zoom-out — those outlines would already read as
    // "thick" when the canvas is shrunk into a small interior). Handles and other filled
    // affordances stay at constant screen size via handleZInv so they remain grabbable.
    //   handleZInv  = 1/zoom                       (constant screen)
    //   outlineZInv = 1/zoom              if zoom ≤ 1 (constant screen)
    //                 1/(zoom·sqrt(zoom)) if zoom > 1 (shrinks: visual =
    //                                                  base/sqrt(zoom),
    //                                                  50% at zoom=4)
    const float _selZoom    = std::max(0.001f, g_editorUserZoom);
    const float handleZInv  = 1.0f / _selZoom;
    const float outlineZInv = (_selZoom > 1.0f)
                                ? (1.0f / (_selZoom * std::sqrt(_selZoom)))
                                : handleZInv;

    // ── Strip hairline: one screen pixel just outside the strip's edges. ──
    // Drawn first so hover and selection paint over it. Inflated by half the stroke so the
    // line sits wholly outside the strip and never covers its outermost pixels.
    {
        const float sw   = EditorStroke::hairline * handleZInv;
        const float half = 0.5f * sw;
        g_dynBrush->SetColor(th.stripHairline);
        g_rt->DrawRectangle({-half, -half, ArtboardWidth() + half, ArtboardHeight() + half},
                            g_dynBrush, sw);
    }

    if (g_editorHoverIdx >= 0 &&
        g_editorHoverIdx < (int)p.debugRects.size() &&
        g_editorHoverIdx != g_editorSelectIdx) {
        const auto& d = p.debugRects[(size_t)g_editorHoverIdx];
        // use tweened rect for chrome rendering so the hover ghost tracks the zone through
        // reflow animations (resize / profile-switch bloom). Hit-test still observes
        // compiled bounds.
        // On the part that shows, the stroke wholly inside it, so the ghost never lies over
        // a neighbor zone or a widget.
        const float hsw = EditorStroke::thin * outlineZInv;
        D2D1_RECT_F r = Editor_ShownRect(p, g_editorHoverIdx, Editor_TweenedRectFor(d));
        r = {r.left + 0.5f * hsw, r.top + 0.5f * hsw, r.right - 0.5f * hsw, r.bottom - 0.5f * hsw};
        g_dynBrush->SetColor(kHoverCol);
        if (r.right > r.left && r.bottom > r.top) g_rt->DrawRectangle(r, g_dynBrush, hsw);
        if (Editor_HoverTraceEnabled()) {
            static unsigned long long s_hoverFrame = 0;
            ++s_hoverFrame;
            wchar_t tb[256];
            swprintf_s(tb,
                L"[glazeline] hover-render: frame=%llu idx=%d depth=%d container=%d "
                L"rect=(%.1f,%.1f,%.1f,%.1f) hoverT=%.3f\n",
                s_hoverFrame, g_editorHoverIdx, d.depth, d.isContainer ? 1 : 0,
                r.left, r.top, r.right, r.bottom, g_editorHoverT);
            Editor_HoverTrace(tb);
        }
    } else if (g_editorHoverIdx >= 0 && g_editorHoverIdx == g_editorSelectIdx &&
               Editor_HoverTraceEnabled()) {
        wchar_t tb[120];
        swprintf_s(tb,
            L"[glazeline] hover-render-skip: idx=%d (== selectIdx)\n",
            g_editorHoverIdx);
        Editor_HoverTrace(tb);
    }

    // The selection frame: a 1 px white line plus the soft glow (the mockup's selected zone),
    // drawn in device pixels so it stays one pixel at every zoom. Shared by zones and the
    // selected brand or clock. The glow is a halo on all four sides.
    auto drawSelectionFrame = [&](const D2D1_RECT_F& r) {
        Editor_DrawSelectionFrame(r, selectEase);
    };

    // ── Selection: the frame + 8 handles. ─────────────────────────────────
    // no-prospective halo absence. When a drag is in flight but no committable destination
    // is active (cursor sits in the dragged zone's own slot region, in a Grid gap, or
    // before the first midpoint cross), the halo is suppressed — honest empty state.
    // Phantom outline at anchor + dragged-zone content dim remain as the drag affordance.
    if (g_editorSelectIdx >= 0 &&
        g_editorSelectIdx < (int)p.debugRects.size() &&
        !(Editor_IsDragActive() && !Editor_DragHasProspectiveMutation())) {
        const auto& d = p.debugRects[(size_t)g_editorSelectIdx];
        // tweened rect — all selection chrome (outline, glow halo, carving stroke, inner
        // ring, corner brackets, 8 handles) animates as one composed surface because every
        // sub-render reads `r`. Handle hit-test (in editor_input.cpp) keeps using compiled
        // bounds so clicking targets the real interactive zone, not the mid-animation
        // visual position.
        //
        // rect-source branch for the dragged zone. While drag is active, the dragged zone's
        // tween entry is pinned at anchor, so Editor_TweenedRectFor(d) for the dragged zone
        // returns the anchor — the wrong source for a destination affordance. Non-dragged
        // zones continue through the tween path so their reflow animation drives the halo
        // when selected mid-tween outside a drag.
        D2D1_RECT_F r;
        if (Editor_IsActiveDragZone(d.zoneId)) {
            r = Editor_DebugRectBounds(d);   // destination: prospective compiled position
        } else {
            r = Editor_TweenedRectFor(d);    // default: tween-current (or anchor for dragged-idle)
        }
        // Frame and handles sit on what is drawn: a zone cut off by overflow, its visible part.
        r = Editor_ShownRect(p, g_editorSelectIdx, r);

        drawSelectionFrame(r);


        // The side handle near the pointer (picture 24's pill, Editor_DrawSideHandle), drawn
        // last so it sits on top of the outline, wholly inside the selected zone so it never
        // covers a neighbor's content; its grab area (kEditorHandleHit) still reaches across
        // the edge. Not for the root container (no editChild; the strip's own handles are
        // drawn by Editor_DrawSideChrome). A side that can't move has none
        // (Editor_HandleChangesAmount, which gates Editor_HandleAt's hit-test too).
        if (d.editChild && d.editParent) {
            const EditorHandle h = Editor_HoveredZoneHandle();
            ItemSide side = ItemSide::Left;
            bool onSide = true;
            switch (h) {
                case EditorHandle::W: side = ItemSide::Left;   break;
                case EditorHandle::N: side = ItemSide::Top;    break;
                case EditorHandle::E: side = ItemSide::Right;  break;
                case EditorHandle::S: side = ItemSide::Bottom; break;
                default:              onSide = false;          break;
            }
            if (onSide && Editor_HandleChangesAmount(h, p, g_editorSelectIdx))
                Editor_DrawSideHandle(r, side, /*outside=*/false, selectEase);
        }
    }

    // ── Space bands, the selected strip's and widget's sides (editor_chrome.cpp). ──
    Editor_DrawSideChrome(p, selectEase, handleZInv);

    // ── Drag preview ghost. ──────────────────────────────────────────────
    if (g_editorDragKind == EditorDragKind::Resize) {
        const D2D1_RECT_F gr = {g_editorPreviewX, g_editorPreviewY,
                                g_editorPreviewX + g_editorPreviewW,
                                g_editorPreviewY + g_editorPreviewH};
        // Drag preview: fill + outline. Render order matches the pre-Phase-28 sites —
        // outline first, then fill — so the fill alpha sits beneath the edge stroke (no
        // edge bleed-through).
        DrawEditorPanel(gr, th.dragFill, th.dragEdge, /*radius=*/0.0f, /*strokeW=*/2.0f);
        // Its live size shows in the name tag's place, outside the strip (RenderSelectionTag).
    }

    // ── Editor banner (top-center, dodging the error banner when present). ─: suppressed
    // when the toolbar is on — the toolbar carries the same ●/○ dirty pip + EDITOR badge,
    // so showing both is visual duplication. The toolbar pulls in its open tween; when
    // sliding out we skip the banner for both states to avoid a flicker mid-transition.
    if (g_toolbarOpenT < 0.001f)
    {
        // dirty signal is aggregate (any profile dirty) so the fallback banner agrees with
        // the toolbar's Draft badge when both happen to be visible during the tween.
        const bool anyDirty = Persist_DirtyCount() > 0;
        wchar_t banner[160];
        if (anyDirty) {
            swprintf_s(banner,
                L"● EDITOR — F3 exit · Esc deselect · drag handles to resize · in-memory only");
        } else {
            swprintf_s(banner,
                L"○ EDITOR — F3 exit · Esc deselect · drag handles to resize · in-memory only");
        }
        const int bl = (int)wcslen(banner);
        const float bw = std::min(winW - 12.0f, (float)bl * 7.0f + 28.0f);
        const float bh = 20.0f;
        const float bx = (winW - bw) * 0.5f;
        // dodge math now reads g_lastBannerBottomY published by the error/warning banner
        // block in RenderLayoutDebugOverlay. That value is -1 when no banner drew this
        // frame; otherwise it's the banner's exact bottom edge. This replaces the previous
        // magic 232px ceiling (which assumed worst-case stacked height and broke when the
        // banner grew past it).
        const float byTopAnchor = 4.0f;
        const float by = (g_lastBannerBottomY > 0.0f)
                           ? std::min(winH - bh - 4.0f,
                                      g_lastBannerBottomY + kEditorBannerPadV)
                           : byTopAnchor;

        const D2D1_RECT_F br = {bx, by, bx + bw, by + bh};
        // Dirty pip → orange edge; clean → cyan edge. Both are accessibility
        // signals — banner content also leads with ●/○ so a color-blind author
        // sees the state without needing to discriminate cyan from orange.
        const D2D1_COLOR_F& edge = anyDirty ? th.dirtyPip : th.cleanPip;
        DrawEditorPanel(br, th.bannerPanel, edge,
                        /*radius=*/kEditorPanelRadius, /*strokeW=*/1.0f);
        g_dynBrush->SetColor(th.textPrimary);
        g_rt->DrawTextW(banner, (UINT32)bl, g_fmtDebug,
                        D2D1_RECT_F{bx + 10.0f, by + 2.0f, bx + bw - 4.0f, by + bh},
                        g_dynBrush);
    }
}

// Pre-maximize geometry — captured when the user maximizes via double-click,
// reused both to restore the rect on a second double-click AND to restore the
// rect when the user drags a maximized window (the "un-maximize on drag"
// gesture every desktop titlebar has). File-scope so both handlers
// (ToggleEditorMaximize + RestoreFromMaximizedUnderCursor) share the state.
static RECT g_editorPreMaxRect = {};
static bool g_editorHasPreMaxRect = false;

// Helper: does the window currently match the monitor work area (= "maximized"
// in our borderless-window sense)? Returning the work area too lets callers
// avoid querying MonitorFromWindow twice.
static bool EditorWindowIsAtWorkArea(HWND hwnd, RECT* outWork) {
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return false;
    RECT cur; GetWindowRect(hwnd, &cur);
    if (outWork) *outWork = mi.rcWork;
    return cur.left == mi.rcWork.left && cur.top == mi.rcWork.top &&
           cur.right == mi.rcWork.right && cur.bottom == mi.rcWork.bottom;
}

// Caption double-click → maximize/restore (editor mode only).
//
// Standard titlebar gesture, reimplemented because we are a WS_POPUP borderless
// window and DefWindowProc's SC_MAXIMIZE path is gated on WS_THICKFRAME-style
// frames. We size to the monitor work area on maximize (so the taskbar stays
// visible) and back to the captured pre-maximize rect on restore. "Is currently
// maximized" is derived from rect equality with the work area — a manual drag
// or resize after maximizing therefore re-arms the gesture (next double-click
// maximizes again rather than restoring to a stale rect).
//
// Runtime mode is height-locked by WM_GETMINMAXINFO and the editor strips
// don't exist there, so this is editor-only.
static void ToggleEditorMaximize(HWND hwnd) {
    RECT work;
    const bool atWorkArea = EditorWindowIsAtWorkArea(hwnd, &work);

    if (atWorkArea && g_editorHasPreMaxRect) {
        SetWindowPos(hwnd, nullptr,
            g_editorPreMaxRect.left, g_editorPreMaxRect.top,
            g_editorPreMaxRect.right - g_editorPreMaxRect.left,
            g_editorPreMaxRect.bottom - g_editorPreMaxRect.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        GetWindowRect(hwnd, &g_editorPreMaxRect);
        g_editorHasPreMaxRect = true;
        SetWindowPos(hwnd, nullptr,
            work.left, work.top,
            work.right - work.left, work.bottom - work.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

// Caption drag while maximized — math + SetWindowPos live in editor_window_chrome.cpp.
// Caller-side guard on g_editorHasPreMaxRect stays at the
// WM_NCLBUTTONDOWN HTCAPTION call site below.

// ─── Window procedure ────────────────────────────────────────────────────────
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // Editor: any message (input, timers, resizes, a worker's wake, a test command) may
    // change what is on screen, anywhere in the window: frames keep coming and draw the
    // whole window for a while (see "Retained editor chrome"). Messages sent from inside
    // Render come from drawing itself. WM_PAINT draws its own frame, a full one: an
    // InvalidateRect made while drawing asks for it.
    if (g_editorMode == EditorMode::LayoutEdit && !g_inRender) {
        if (msg == WM_PAINT) {
            Editor_ChromeDirty();
        } else {
            EditorRequestFrames();
            g_chromeSettleUntil = g_editorFramesUntil;
        }
    }
    switch (msg) {
    case kWakeMsg:
        return 0;   // a worker published a snapshot; the next frame picks it up
    case WM_CREATE:
        g_wakeHwnd.store(hwnd, std::memory_order_release);
        if (!InitD2D(hwnd)) {
            // The window isn't shown yet, so the box has no owner: it comes to the front on
            // its own. The same text goes to the debugger and the trace log first.
            const std::wstring text = StartupFailureText();
            std::wstring line = L"[glazeline] startup failed: ";
            for (const wchar_t c : text) {   // one line: each run of line breaks becomes a space
                if (c != L'\n') line += c;
                else if (line.back() != L' ') line += L' ';
            }
            line += L'\n';
            OutputDebugStringW(line.c_str());
            Editor_TraceAppend(line.c_str());
            if (!g_capture.active)   // a capture reports through its exit code
                MessageBoxW(nullptr, text.c_str(), L"Glazeline",
                            MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
            return -1;
        }
        DragAcceptFiles(hwnd, TRUE);   // an image dropped on the brand in the editor sets the logo
        return 0;
    case WM_DROPFILES: {
        // Editor only: an image file dropped on the brand becomes its logo (copied into
        // assets/images). Anything else is ignored.
        HDROP drop = (HDROP)wParam;
        POINT dp{};
        DragQueryPoint(drop, &dp);
        wchar_t path[MAX_PATH] = {};
        const bool got = DragQueryFileW(drop, 0, path, MAX_PATH) > 0;
        DragFinish(drop);
        if (got && g_editorMode == EditorMode::LayoutEdit && g_rt) {
            const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
            const D2D1_POINT_2F c = Editor_ViewToCanvas({(float)dp.x, (float)dp.y}, vp);
            const D2D1_RECT_F br = Editor_ChromeRect(EditorChromeSel::Brand);
            if (c.x >= br.left && c.x < br.right && c.y >= br.top && c.y < br.bottom)
                Editor_Logo_OnDropFile(hwnd, path);
        }
        return 0;
    }
    case WM_PAINT:
        Render(hwnd); ValidateRect(hwnd, nullptr); return 0;
    case WM_KEYDOWN:
        // F2 toggles Labels (g_debugOverlay). Runtime-only; no persistence. Always handled
        // regardless of inspector focus — visualization toggles are global to the editor.
        if (wParam == VK_F2) {
            g_debugOverlay = !g_debugOverlay;
            wchar_t dbg[64];
            _snwprintf_s(dbg, _TRUNCATE, L"[glazeline] debug overlay: %ls\n",
                       g_debugOverlay ? L"on" : L"off");
            OutputDebugStringW(dbg);
            return 0;
        }
        // /5a-6: when an inspector field is focused, first try to handle the key as an
        // inspector-internal command (Enter / Esc / Backspace / arrows / Home / End /
        // Delete).
        //
        // F44 fix the pre-fix auto-flush on any unhandled key was load-bearing wrong. Digit
        // WM_KEYDOWNs fall through to the default case in HandleKey (which returns false),
        // and the auto-flush fired BEFORE WM_CHAR could route the digit into s_edit.buffer
        // — flushing an empty/stale buffer, cancelling the edit, dropping the digit. Latent
        // since 5a-5.
        //
        // Replaced by explicit flushes at each command handler (cmd=9 save, cmd=12/13
        // undo/redo, F3-keybind, Ctrl+Z-keybind, bracket-cycling). Convention going
        // forward: any new command handler that disrupts focus state adds its own
        // FlushOnFocusChange. The cmd-convergence is the load-bearing boundary — flushes go
        // inside cmd= handlers in Editor_DispatchMenuCmd so toolbar / right-click-menu /
        // status-strip / keyboard entry points all share one flush site per command.
        // Content mode takes the keyboard (its own save, undo and text editing).
        if (Editor_ContentMode_OnKeyDown(hwnd, wParam)) return 0;
        if (Editor_Inspector_HasFocus()) {
            if (Editor_Inspector_HandleKey(hwnd, wParam)) return 0;
        }
        // Ctrl+S → save the active profile's overrides. Routed through
        // Editor_DispatchMenuCmd(cmd=9) so the status-strip Save button and the keyboard
        // accelerator share one entry point. Not while a prompt is up: the prompt's choice
        // may hold pointers into the layout, which a save replaces.
        if (wParam == 'S' && (GetKeyState(VK_CONTROL) & 0x8000) && !Editor_Modal_IsActive()) {
            Editor_DispatchMenuCmd(hwnd, 9);
            return 0;
        }
        // F3 mode toggle / Esc deselect / ] [ \ selection cycling all routed through
        // editor_input. Returns true when the key was an editor command; falls through to
        // DefWindowProcW otherwise.
        if (Editor_OnKeyDown(hwnd, wParam)) return 0;
        break;
    // ─── PART 1b — WM_APP test-command hook (env-gated) ──────────────────
    // F42 harness can drive Ctrl+Z/Y via PostMessage WM_APP+N instead of SendInput.
    // SendInput requires foreground-window acquisition (fragile under test-machine
    // activation races) AND sprays input into whatever window is foreground at the moment;
    // PostMessage targets a specific HWND and is order-deterministic.
    //
    // GATING: env var GLAZELINE_INSPECTOR_TRACE (the same flag scenarios already set for
    // trace logging). When unset (production users), the WM_APP cases self-no-op so the
    // hook is invisible. When set, the WM_APP message routes to the corresponding internal
    // entry point. Self-gates on context (e.g. WM_APP+1 only does undo when the content
    // panel is attached).
    case WM_APP + 1:   // Undo
    case WM_APP + 2: { // Redo
        extern bool Editor_InspectorTraceEnabled();
        if (!Editor_InspectorTraceEnabled()) return 0;
        if (msg == WM_APP + 1) Editor_ContentPanel_TestCommand_Undo();
        else                    Editor_ContentPanel_TestCommand_Redo();
        return 0;
    }
    case WM_APP + 4:   // Simulate a GPU reset
        if (Editor_InspectorTraceEnabled()) ReleaseMainTarget();
        return 0;
    case WM_KEYUP:
        // spacebar release clears the space-pan ready state. Other keys aren't tracked at
        // WM_KEYUP today.
        if (Editor_OnKeyUp(hwnd, wParam)) return 0;
        break;
    case WM_CHAR:
        // picker WM_CHAR gate — picker hex field accepts typed input when active. Checked
        // BEFORE inspector field focus so the picker can take precedence when both could
        // theoretically be active (picker is modal-ish over the inspector).
        if (Editor_ColorPicker_IsActive()) {
            if (Editor_ColorPicker_OnChar(hwnd, (wchar_t)wParam)) return 0;
        }
        // Polish #8: font-picker WM_CHAR gate. Printable chars route into the picker's
        // search buffer. Sits AFTER the color picker (modal-first / popup-second /
        // color-picker-third / font-picker-fourth / inspector-fifth) and BEFORE the
        // inspector so a font picker launched from the inspector wins keystrokes even
        // though an inspector field might be conceptually focused.
        if (Editor_FontPicker_IsActive()) {
            if (Editor_FontPicker_OnChar(hwnd, (wchar_t)wParam)) return 0;
        }
        // Content mode takes typed characters first; otherwise they route to the focused
        // inspector field. WM_CHAR is only consumed when a
        // field is focused; runtime mode (and editor mode with no focus) leaves the message
        // for DefWindowProcW.
        if (Editor_ContentMode_OnChar(hwnd, (wchar_t)wParam)) return 0;
        if (Editor_Inspector_HasFocus()) {
            if (Editor_Inspector_HandleChar(hwnd, (wchar_t)wParam)) return 0;
        }
        break;
    // ── client-area mouse handling (editor mode only) ─────────────
    // These cases only fire when WM_NCHITTEST returns HTCLIENT, which it does exclusively
    // in editor mode (see the HTCLIENT/HTCAPTION split in WM_NCHITTEST). When editor mode
    // is off, this entire block is dead code at runtime — the system never delivers these
    // messages because every client click is reclassified as a caption click.
    //
    // each editor message routes to a dedicated entry point in editor_input.cpp. The entry
    // points return true when the editor handled the message; runtime mode returns false so
    // the router can fall through to its legacy defaults.
    case WM_MOUSEMOVE:
        if (Editor_ContentMode_OnMouseMove(hwnd, lParam)) return 0;
        if (Editor_OnMouseMove(hwnd, lParam)) return 0;
        break;
    case WM_MOUSELEAVE:
        Editor_OnMouseLeave(hwnd);
        return 0;
    case WM_LBUTTONDOWN:
        if (Editor_ContentMode_OnLButtonDown(hwnd, lParam)) return 0;
        if (Editor_OnLButtonDown(hwnd, lParam)) return 0;
        break;
    case WM_LBUTTONDBLCLK: {
        // double-click on a focused inspector field → select all. Windows emits
        // WM_LBUTTONDBLCLK in place of the 2nd WM_LBUTTONDOWN of a double-click pair
        // (CS_DBLCLKS is set on the editor class). The 1st click went through HandleClick;
        // this 2nd click intercepts BEFORE any canvas handling — no existing canvas
        // LBUTTONDBLCLK handler today (DefWindowProc silently absorbed it), so the dispatch
        // is purely additive. On non-field-hit, falls through to break + DefWindowProcW
        // (same as before).
        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        // Content mode: no zone opens from here; the second click is a click.
        if (Editor_ContentMode_IsActive())
            return SendMessageW(hwnd, WM_LBUTTONDOWN, wParam, lParam);
        // Dispatched BEFORE the inspector double-click (canvas-first matches the
        // WM_LBUTTONDOWN editor-first pattern; the two regions don't overlap, so dispatch
        // order is consistency-driven rather than a conflict resolution).
        if (Editor_OnLButtonDblClk(hwnd, (float)pt.x, (float)pt.y)) return 0;
        if (Editor_Inspector_HandleDoubleClick(hwnd, (float)pt.x,
                                                (float)pt.y))
            return 0;
        // Anywhere else in the editor, two quick clicks are two clicks.
        if (g_editorMode == EditorMode::LayoutEdit)
            return SendMessageW(hwnd, WM_LBUTTONDOWN, wParam, lParam);
        break;
    }
    case WM_KILLFOCUS:
        Editor_OnFocusLost(hwnd);
        break;
    case WM_LBUTTONUP:
        if (Editor_ContentMode_OnLButtonUp(hwnd, lParam)) return 0;
        if (Editor_OnLButtonUp(hwnd, lParam)) return 0;
        break;
    case WM_MBUTTONDOWN:
        // middle-button canvas pan (grab-and-drag).
        if (Editor_OnMButtonDown(hwnd, lParam)) return 0;
        break;
    case WM_MBUTTONUP:
        if (Editor_OnMButtonUp(hwnd, lParam)) return 0;
        break;
    case WM_MOUSEWHEEL:
        // only the popup overflow scroll consumes the wheel today. Editor_OnMouseWheel
        // returns false when no popup is active, so the runtime/editor canvas is unaffected
        // (the wheel falls through to DefWindowProcW which is a no-op for borderless
        // windows without a scrollbar).
        if (Editor_ContentMode_OnMouseWheel(hwnd, wParam, lParam)) return 0;
        if (Editor_OnMouseWheel(hwnd, wParam, lParam)) return 0;
        break;
    case WM_MOUSEHWHEEL:
        // horizontal wheel — tilt-wheel mice, trackpad two-finger horizontal scroll, and
        // many mouse drivers remap Shift+vertical-wheel to this message. Without this case
        // the message would fall to DefWindowProc and be dropped.
        if (Editor_OnMouseHWheel(hwnd, wParam, lParam)) return 0;
        break;
    case WM_CAPTURECHANGED:
        Editor_OnCaptureChanged(hwnd);
        return 0;
    case WM_RBUTTONDOWN:
        // Forward client-area right-clicks to the NC handler so a single site owns popup
        // show +s re-anchor branch. Two gate terms, both routing-driven:
        //   • Editor mode: WM_NCHITTEST returns HTCLIENT for the canvas (line 2945), so the
        //     OS sends WM_RBUTTONDOWN for body right-clicks. Without this forward, the
        //     popup would only open via the resize-border slivers (HTLEFT/HTRIGHT →
        //     WM_NCRBUTTONUP).
        //   • Popup already active (any mode): WM_NCHITTEST's popup-active override (line
        //     2892) flips the body to HTCLIENT once a popup is up.
        if (g_editorMode == EditorMode::LayoutEdit || Editor_Popup_IsActive()) {
            POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
            ClientToScreen(hwnd, &pt);
            SendMessageW(hwnd, WM_NCRBUTTONUP, HTCLIENT,
                         MAKELPARAM(pt.x, pt.y));
            return 0;
        }
        break;
    case WM_SETCURSOR:
        // in editor mode, defeat DefWindowProc's "reload class cursor" behavior so
        // WM_MOUSEMOVE's SetCursor sticks. Returning TRUE tells the system the cursor is
        // already correct.
        if (g_editorMode == EditorMode::LayoutEdit &&
            LOWORD(lParam) == HTCLIENT) {
            return TRUE;
        }
        break;
    case WM_SIZE: {
        if (g_rtHwnd) g_rtHwnd->Resize(D2D1::SizeU(LOWORD(lParam), HIWORD(lParam)));
        // layout-recompile is branched by mode.
        //
        //   Runtime mode: KEEP the recompile. With width + height locked
        //     WM_SIZE in runtime can only
        //     fire from legitimate writers (Editor_ApplyWindowSize on
        //     profile switch / F3 toggle / inspector commit, all of which
        //     have their own recompile path on the runtime side OR rely
        //     on this one). Cost is zero in steady state because the
        //     locks prevent reaching here from drag. Kept as defense-in-
        //     depth against an unforeseen path that resizes the runtime
        //     HWND without going through Editor_ApplyWindowSize.
        //
        //   Editor mode: DROP the recompile. ArtboardWidth() is HWND-
        //     independent post — editor-window drag changes
        //     viewport, never the artboard. Recompiling per drag tick
        //     was wholly redundant. Repaint is still required so the
        //     viewport frame around the unchanged artboard tracks the
        //     drag — InvalidateRect handles that.
        //
        // Recompile pathways that legitimately need to fire:
        //   • Profile switch  — explicit ApplyFullLayoutPipeline() at the WM_COMMAND
        //     handler (~main.cpp). The new profile may have different containerWidth /
        //     containerHeight than the previous one.
        //   • F3 enter/exit   — ArtboardWidth reads per-profile containerWidth; the value
        //     doesn't change across the F3 toggle, so no recompile is needed at the toggle.
        //   • Inspector Size{W,H} — explicit ApplyFullLayoutPipeline() in the inspector
        //     commit tail so the change takes effect immediately (G.5 live-apply gate).
        //   • Editor drag-release — WM_EXITSIZEMOVE in editor mode writes editor.viewport.*
        //     only; nothing about the artboard changes, so no recompile.
        //
        // The None-layout gate that originally lived here was a Phase-21 carry-over from
        // when manual-coord profiles used normalized 0..1 zone coords that scaled
        // implicitly via the renderer's per-frame multiply.
        if (g_editorMode != EditorMode::LayoutEdit) {
            if (g_activeProfileIdx >= 0 &&
                g_activeProfileIdx < (int)g_cfg.profiles.size() &&
                g_cfg.profiles[g_activeProfileIdx].layout.validateOk)
            {
                ApplyFullLayoutPipeline();
            }
        } else {
            // Editor mode: viewport changed, artboard didn't. Repaint
            // the surrounding shell + interior frame; do not recompile.
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_ERASEBKGND:
        // Direct2D clears the entire surface every frame, so the GDI erase pass would only
        // overwrite our pixels with system colors — the classic source of activation flash on
        // borderless windows. Returning non-zero tells the system "background is handled".
        return 1;
    case WM_NCCALCSIZE:
        // Borderless: treat the entire window rect as client area (no system frame painted).
        // Returning 0 for wParam==TRUE is the canonical "no non-client area" answer; the
        // wParam==FALSE branch falls through to DefWindowProc which is a no-op without
        // WS_THICKFRAME / WS_CAPTION (window rect == client rect).
        if (wParam == TRUE) return 0;
        break;
    case WM_NCPAINT:
        // Defensive: even with WM_NCCALCSIZE returning 0, DWM/USER can issue a non-client
        // paint on theme/DPI changes. Returning 0 short-circuits any such path so the frame
        // is never drawn by anyone but us.
        return 0;
    case WM_NCACTIVATE:
        // The classic activation flash. DefWindowProc paints the active/inactive title bar
        // here on focus changes, alt-tab, and clicking in/out — even when there is no
        // visible non-client area, because the cached frame state is invalidated on
        // WM_ACTIVATE. Returning TRUE without calling DefWindowProc tells the system "frame
        // is already drawn", suppressing the redraw entirely. This is THE fix for the flash.
        return TRUE;
    case WM_GETMINMAXINFO: {
        // Height policy:
        //   • Runtime mode: lock height to EffectiveClientHeight() (the profile's canvas
        //     height). The runtime surface is a broadcast strip — its size is a profile
        //     decision, not a user gesture.
        //   • Editor mode: EffectiveClientHeight() is the MINIMUM (chrome reserves + min
        //     interior viewport). No max bound — the user can grow the editor window as
        //     tall as the monitor allows.
        // Width minimum is shared by both modes.
        //
        // Width policy:
        //   • Runtime mode: lock width to EffectiveClientWidth() (= artboard width —
        //     runtime HWND width tracks the persisted container width verbatim, no chrome
        //     reserves). The runtime surface is a broadcast surface; size is the
        //     artboard's, not the viewer's. Mirrors the height lock above so neither axis
        //     is an uncontrolled artboard writer.
        //   • Editor mode: width FREE — the editor viewport is independently resizable.
        //     Locking width in editor mode would lock the viewport about to decouple from
        //     the artboard — exactly wrong.
        MINMAXINFO* mmi = (MINMAXINFO*)lParam;
        const int wantH = (int)EffectiveClientHeight();
        const int wantW = (int)EffectiveClientWidth();
        mmi->ptMinTrackSize.x = g_cfg.window.minWidth;
        mmi->ptMinTrackSize.y = wantH;
        if (g_editorMode != EditorMode::LayoutEdit) {
            mmi->ptMaxTrackSize.y = wantH;
            mmi->ptMaxTrackSize.x = wantW;
        }
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        RECT rc; GetWindowRect(hwnd, &rc);
        const int rb = g_cfg.window.resizeBorder;
        // horizontal resize is editor-mode-only, mirroring vEnabled gate. Runtime mode is
        // now width-locked by WM_GETMINMAXINFO (same slice), so the resize cursor would
        // invite a drag that the OS can't perform. Gating here keeps the cursor crisp +
        // suppresses any HTLEFT/HTRIGHT forwarding to SC_SIZE that would no-op on the
        // locked HWND.
        const bool hEnabled = (g_editorMode == EditorMode::LayoutEdit);
        const bool inLeft   = hEnabled && pt.x >= rc.left   && pt.x <  rc.left  + rb;
        const bool inRight  = hEnabled && pt.x >= rc.right  - rb && pt.x <  rc.right;
        // vertical resize is editor-mode-only. Runtime mode is height-locked by
        // WM_GETMINMAXINFO, so inviting a vertical drag there would just produce a "stuck"
        // cursor with no motion.
        const bool vEnabled = (g_editorMode == EditorMode::LayoutEdit);
        const bool inTop    = vEnabled && pt.y >= rc.top    && pt.y <  rc.top    + rb;
        const bool inBottom = vEnabled && pt.y >= rc.bottom - rb && pt.y <  rc.bottom;
        if (inTop    && inLeft)  return HTTOPLEFT;
        if (inTop    && inRight) return HTTOPRIGHT;
        if (inBottom && inLeft)  return HTBOTTOMLEFT;
        if (inBottom && inRight) return HTBOTTOMRIGHT;
        if (inLeft)              return HTLEFT;
        if (inRight)             return HTRIGHT;
        if (inTop)               return HTTOP;
        if (inBottom)            return HTBOTTOM;
        // while the unsaved-changes modal is up, the whole body routes to HTCLIENT so the
        // modal can receive mouse clicks + hover regardless of editor mode. Without this,
        // runtime-mode close (Alt+F4 / right-click → Close) would show the modal but leave
        // the canvas as one big HTCAPTION drag surface — the user could only dismiss with
        // the keyboard. Reverts to legacy HTCAPTION/HTCLIENT routing as soon as the modal
        // closes.
        if (Editor_Modal_IsActive()) return HTCLIENT;
        // same routing for the popup. Without this, a right-click menu opened over the
        // toolbar/status strip would route mouse moves to HTCAPTION drag instead of
        // HTCLIENT, so the popup couldn't track hover/pressed state. Reverts to legacy NC
        // routing as soon as the popup dismisses.
        if (Editor_Popup_IsActive()) return HTCLIENT;
        // in editor mode, route most of the body to HTCLIENT so the editor's
        // WM_LBUTTONDOWN/MOVE/UP/MOUSEMOVE handlers fire. When editor mode is off, the
        // whole body stays HTCAPTION (legacy drag UX).
        //
        // Drag ergonomics: the window can be grabbed from the top bar's band (the bar and
        // the gap around it) and from the status line, MINUS any control on them. The left
        // panel, tool row, canvas and inspector stay HTCLIENT so the editor's mouse
        // handlers own selection, drag and hover there.
        if (g_editorMode == EditorMode::LayoutEdit) {
            const float cx = (float)(pt.x - rc.left);
            const float cy = (float)(pt.y - rc.top);
            const float clientH = (float)(rc.bottom - rc.top);
            const float winW = (float)(rc.right - rc.left);
            const EditorShell shell = Editor_ResolveShell(winW, clientH);
            const bool inTopSlot    = cy < shell.toolbarSlot.bottom + EditorSemantic::gapFrame;
            const bool inBottomSlot = cx >= shell.statusSlot.left && cx <= shell.statusSlot.right &&
                                      cy >= shell.statusSlot.top;
            if (inTopSlot || inBottomSlot) {
                // Defer to HTCLIENT (so editor handlers fire) if the click
                // lands on a toolbar pill or the profile selector chip.
                for (int i = 0; i < g_toolbarPillCount; ++i) {
                    const D2D1_RECT_F& r = g_toolbarPills[i].r;
                    if (cx >= r.left && cx <= r.right &&
                        cy >= r.top  && cy <= r.bottom) {
                        return HTCLIENT;
                    }
                }
                const D2D1_RECT_F& pr = g_toolbarProfileRect;
                if (pr.right > pr.left && pr.bottom > pr.top &&
                    cx >= pr.left && cx <= pr.right &&
                    cy >= pr.top  && cy <= pr.bottom) {
                    return HTCLIENT;
                }
                return HTCAPTION;
            }
            // Inside the canvas viewport area: HTCLIENT so editor click
            // handlers run. (Side reserves carry the tool rail / inspector,
            // which manage their own clicks via PointInside helpers and
            // expect HTCLIENT.)
            (void)winW;
            return HTCLIENT;
        }
        return HTCAPTION;
    }
    case WM_NCLBUTTONDOWN: {
        // DefWindowProc only enters the modal sizing loop on WS_THICKFRAME windows. Since
        // we dropped WS_THICKFRAME (it owns a non-client frame and triggers activation
        // flashes), we forward the click to SC_SIZE manually so edge / corner drag still
        // resizes. HTCAPTION is handled by DefWindowProc unconditionally — it does NOT need
        // this path. vertical + corner codes added for editor-mode resize.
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
        // Drag-while-maximized → restore under the cursor, then hand off to
        // DefWindowProc's HTCAPTION drag loop. Matches the standard Windows
        // titlebar gesture: grabbing a maximized window's chrome un-maximizes
        // mid-drag and the cursor stays at the same proportional spot in the
        // restored window.
        //
        // Click vs. drag: we MUST disambiguate, because the chrome strip is
        // also where a "no-op click" lands (empty toolbar / status gutter) —
        // restoring on every WM_NCLBUTTONDOWN would un-maximize on a bare
        // click, which is wrong. DragDetect() captures the mouse and only
        // returns TRUE once the cursor moves past SM_CXDRAG/SM_CYDRAG; if
        // the user just clicks-and-releases, it returns FALSE and we treat
        // the gesture as a no-op (the window stays maximized).
        //
        // Re-entry: when DragDetect returns TRUE, we synthesize a fresh
        // WM_NCLBUTTONDOWN against the restored rect so DefWindowProc's
        // drag loop starts cleanly. The static guard prevents infinite
        // recursion into this same branch on the synthesized message.
        static bool s_synthesizingMaxDragHandoff = false;
        if (wParam == HTCAPTION && g_editorMode == EditorMode::LayoutEdit &&
            g_editorHasPreMaxRect && !s_synthesizingMaxDragHandoff &&
            EditorWindowIsAtWorkArea(hwnd, nullptr))
        {
            POINT clickPt = { (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam) };
            if (DragDetect(hwnd, clickPt)) {
                // Pin the restore math to the ORIGINAL click position — the
                // cursor was guaranteed to be in the chrome strip there (the
                // hit-test said HTCAPTION). After ~4–5 px of drag motion the
                // current cursor may have wandered just below the strip;
                // using clickPt keeps the cursor visually inside the chrome
                // after restore.
                Editor_RestoreFromMaximizedUnderCursor(
                    hwnd, g_editorPreMaxRect, clickPt.x, clickPt.y);
                // Hand off: re-enter WM_NCLBUTTONDOWN at the cursor's
                // CURRENT position so DefWindowProc tracks drag delta from
                // there. DragDetect already released capture; the call is
                // belt-and-suspenders.
                POINT curPt; GetCursorPos(&curPt);
                s_synthesizingMaxDragHandoff = true;
                ReleaseCapture();
                SendMessage(hwnd, WM_NCLBUTTONDOWN, HTCAPTION,
                            MAKELPARAM(curPt.x, curPt.y));
                s_synthesizingMaxDragHandoff = false;
            }
            // Drag handled above; pure click is a no-op. Either way consume
            // the original message so DefWindowProc does not also start a
            // drag against the (still-maximized) rect.
            return 0;
        }
        // Shift+click on the body (HTCAPTION area) when the overlay is on → inspect the
        // layout rect under the cursor. We intercept and consume the event so DefWindowProc
        // doesn't enter its drag loop. Regular left-click still drags (DefWindowProc path)
        // so the no-titlebar drag UX is preserved.
        if (wParam == HTCAPTION && g_debugOverlay &&
            (GetKeyState(VK_SHIFT) & 0x8000) &&
            g_activeProfileIdx >= 0 &&
            g_activeProfileIdx < (int)g_cfg.profiles.size())
        {
            const auto& dr = g_cfg.profiles[g_activeProfileIdx].debugRects;
            if (!dr.empty()) {
                POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
                ScreenToClient(hwnd, &pt);
                // deepest-rect hit-test is now shared with editor mode. Helper walks
                // reverse-order (compile is parent-first) so nested children win over their
                // parents on tie. shift back into canvas-space via the inverse viewport
                // transform (origin + scale) so Shift+click on a fit-shrunk canvas still
                // picks the visually correct rect.
                const D2D1_POINT_2F _ccSh = Editor_ViewToCanvas((float)pt.x, (float)pt.y);
                int picked = FindDeepestRectAt(dr, _ccSh.x, _ccSh.y);
                if (picked >= 0) {
                    if (Editor_HoverTraceEnabled()) {
                        const auto& d = dr[(size_t)picked];
                        wchar_t tb[160];
                        swprintf_s(tb,
                            L"[glazeline] hover-shift-inspect: picked=%d depth=%d container=%d\n",
                            picked, d.depth, d.isContainer ? 1 : 0);
                        Editor_HoverTrace(tb);
                    }
                    g_selectedRectIdx = picked;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;  // consumed — no drag for this Shift+click
        }
        break;
    }
    case WM_NCLBUTTONDBLCLK: {
        // Double-click on the editor's drag strip (HTCAPTION) toggles maximize/
        // restore — same gesture as a standard titlebar. Scoped to editor mode
        // because runtime mode locks height (WM_GETMINMAXINFO) and routes the
        // entire body to HTCAPTION, so a stray double-click on the broadcast
        // strip shouldn't reshape the window. Persist the resulting geometry
        // so a close-immediately-after-maximize survives a relaunch (mirrors
        // the WM_EXITSIZEMOVE save).
        if (wParam == HTCAPTION && g_editorMode == EditorMode::LayoutEdit) {
            ToggleEditorMaximize(hwnd);
            RECT wr; GetWindowRect(hwnd, &wr);
            // maximize in editor mode is a viewport gesture, not an artboard gesture.
            // Writes editor.viewport.* (mirroring WM_EXITSIZEMOVE's editor branch), NOT
            // window.*. The artboard width stays where the inspector last set it.
            g_settings.editor.viewport.position.x  = wr.left;
            g_settings.editor.viewport.position.y  = wr.top;
            g_settings.editor.viewport.size.width  = wr.right  - wr.left;
            g_settings.editor.viewport.size.height = wr.bottom - wr.top;
            SaveUserSettings(g_settingsPath.c_str(), g_settings);
            return 0;
        }
        break;
    }
    case WM_ENTERSIZEMOVE:
        g_prevMoveValid = false;
        // Drive Render via WM_TIMER for the duration of the modal loop so the ticker keeps animating.
        SetTimer(hwnd, DRAG_RENDER_TIMER_ID, 16, nullptr);
        return 0;
    case WM_EXITSIZEMOVE: {
        KillTimer(hwnd, DRAG_RENDER_TIMER_ID);
        // Persist final window geometry after a move/resize completes.
        // Writes are mode-split:
        //
        //   Runtime mode: writes window.position only. The runtime HWND is
        //     width+height-locked to the active profile's artboard, so resize
        //     is impossible; WM_EXITSIZEMOVE in runtime fires only from a
        //     MOVE gesture so the position update is the only state change.
        //
        //   Editor mode: writes editor.viewport.{position, size}. Does NOT
        //     touch the artboard — artboard dims live in the profile
        //     (containerWidth / containerHeight), mutated only via the
        //     deliberate inspector commit (drafty, Ctrl+S persists).
        //     Editor-window drag is pure viewport user-state.
        RECT wr; GetWindowRect(hwnd, &wr);
        if (g_editorMode == EditorMode::LayoutEdit) {
            g_settings.editor.viewport.position.x   = wr.left;
            g_settings.editor.viewport.position.y   = wr.top;
            g_settings.editor.viewport.size.width   = wr.right  - wr.left;
            g_settings.editor.viewport.size.height  = wr.bottom - wr.top;
        } else {
            g_settings.window.position.x = wr.left;
            g_settings.window.position.y = wr.top;
        }
        SaveUserSettings(g_settingsPath.c_str(), g_settings);
        return 0;
    }
    case WM_TIMER:
        if (wParam == DRAG_RENDER_TIMER_ID) Render(hwnd);
        // Inspector flash decay timer. Kills its own SetTimer + invalidates so the
        // rejection-flash visual clears at exactly the 300 ms mark in steady editor mode
        // (no other input firing).
        else if (wParam == kInspectorFlashTimerId)
            Editor_Inspector_OnFlashTimer(hwnd);
        // GRID polish: refuse-hint linger timer (~2.5 s). Same self-killing pattern as the
        // flash above — clears the hint state and invalidates so the coral text disappears
        // at the documented duration even when nothing else is firing.
        else if (wParam == kInspectorRefuseHintTimerId)
            Editor_Inspector_OnRefuseHintTimer(hwnd);
        return 0;
    case WM_MOVING: {
        // Directional snap: an edge only snaps when the cursor is APPROACHING it (its natural
        // distance to the work-area edge is decreasing). As soon as the cursor moves away,
        // snap releases and the window follows the cursor — no stickiness, but snap can
        // re-engage as many times as the user re-approaches an edge during the same drag.
        RECT* rc = (RECT*)lParam;
        RECT natural = *rc;  // cursor-based natural position, captured BEFORE we modify rc
        HMONITOR mon = MonitorFromRect(rc, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {sizeof(mi)};
        if (g_snapEnabled && GetMonitorInfoW(mon, &mi)) {
            const RECT& wa = mi.rcWork;
            int w = rc->right  - rc->left;
            int h = rc->bottom - rc->top;
            auto closer = [&](LONG prev, LONG curr, LONG target) {
                return !g_prevMoveValid || abs((int)(curr - target)) < abs((int)(prev - target));
            };
            bool approachL = closer(g_prevMoveNat.left,   natural.left,   wa.left);
            bool approachR = closer(g_prevMoveNat.right,  natural.right,  wa.right);
            bool approachT = closer(g_prevMoveNat.top,    natural.top,    wa.top);
            bool approachB = closer(g_prevMoveNat.bottom, natural.bottom, wa.bottom);
            if      (approachL && abs((int)(rc->left  - wa.left))  < g_cfg.window.snapDistance) { rc->left  = wa.left;  rc->right  = rc->left + w;  }
            else if (approachR && abs((int)(rc->right - wa.right)) < g_cfg.window.snapDistance) { rc->right = wa.right; rc->left   = rc->right - w; }
            if      (approachT && abs((int)(rc->top    - wa.top))    < g_cfg.window.snapDistance) { rc->top    = wa.top;    rc->bottom = rc->top + h;    }
            else if (approachB && abs((int)(rc->bottom - wa.bottom)) < g_cfg.window.snapDistance) { rc->bottom = wa.bottom; rc->top    = rc->bottom - h; }
        }
        g_prevMoveNat   = natural;
        g_prevMoveValid = true;
        return TRUE;
    }
    case WM_NCRBUTTONUP: {
        // Menu command-id layout: 1..9 reserved for static items (Close, Snap,
        // Always-on-top). Profiles use CMD_PROFILE_BASE + index — file-scope so the toolbar
        // and menu agree on the same ID range. dispatch logic moved to
        // Editor_DispatchMenuCmd so both surfaces route through one path.
        //
        // replaced TrackPopupMenuEx with Editor_ShowPopup (custom Direct2D popup). Cmd ids
        // unchanged.
        if (Editor_Modal_IsActive()) return 0;

        POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
        // WM_NCRBUTTONUP delivers SCREEN coords (NC-message convention).
        // The popup renders in client space, so convert before anchoring.
        ScreenToClient(hwnd, &pt);

        // re-anchor branch. Right-click inside the popup's own panels is a no-op (OS
        // convention); outside dismisses synchronously and falls through to the fresh-show
        // path below.
        if (Editor_Popup_IsActive()) {
            if (Editor_Popup_HitTestsPanel(pt.x, pt.y)) return 0;
            Editor_Popup_DismissImmediate();
        }

        std::vector<PopupItem> items;
        items.reserve(10);

        // Profiles submenu (only when at least one profile exists).
        if (!g_cfg.profiles.empty()) {
            PopupItem profilesParent;
            profilesParent.kind  = PopupItemKind::Submenu;
            profilesParent.label = L"Profiles";
            profilesParent.submenu.reserve(g_cfg.profiles.size());
            for (size_t i = 0; i < g_cfg.profiles.size(); ++i) {
                std::wstring label = g_cfg.profiles[i].name;
                // append " *" when dirty.
                if (Persist_IsProfileDirty((int)i)) label += L" *";
                PopupItem entry;
                entry.kind    = PopupItemKind::Action;
                entry.label   = std::move(label);
                entry.cmd     = CMD_PROFILE_BASE + (int)i;
                entry.checked = ((int)i == g_activeProfileIdx);
                profilesParent.submenu.push_back(std::move(entry));
            }
            items.push_back(std::move(profilesParent));
            PopupItem sep; sep.kind = PopupItemKind::Separator;
            items.push_back(std::move(sep));
        }

        // pushAction grew an `isPersistent` arg. Items whose toggled state is persisted to
        // settings.json (Always-on-top, Snap-to-edges) pass true so the popup renders their
        // checked-state accent in gold — signals that flipping the item outlives the
        // session. Session-only toggles (Debug overlay, Show snapshot diff, Layout editor)
        // keep the cyan accent.
        auto pushAction = [&](const wchar_t* lbl, int cmd, bool checked,
                              bool isPersistent = false,
                              bool disabled = false) {
            PopupItem it;
            it.kind               = PopupItemKind::Action;
            it.label              = lbl;
            it.cmd                = cmd;
            it.checked            = checked;
            it.disabled           = disabled;
            it.isPersistentToggle = isPersistent;
            items.push_back(std::move(it));
        };

        pushAction(L"Always on top",         3, g_alwaysOnTop, /*isPersistent=*/true);
        pushAction(L"Snap to edges",         2, g_snapEnabled, /*isPersistent=*/true);
        pushAction(L"Labels (F2)",           4, g_debugOverlay);
        pushAction(L"Edit layout (F3)",      8, g_editorMode == EditorMode::LayoutEdit);
        pushAction(L"Open assets folder",   41, /*checked=*/false);
        if (!ContentProblem().empty())
            pushAction(L"Content problem…", 48, /*checked=*/false);

        {
            PopupItem sep; sep.kind = PopupItemKind::Separator;
            items.push_back(std::move(sep));
        }
        // relabel "Close" → "Quit (Alt+F4)". Distinguishes "quit the entire program" from
        // "close the editor" (which doesn't exist as a separate action). Dispatch unchanged
        // — cmd=1 still routes through Editor_DispatchMenuCmd → WM_CLOSE.
        pushAction(L"Quit (Alt+F4)",         1, /*checked=*/false);

        // Anchor at the cursor. Degenerate rect — AtPoint mode reads
        // .left / .top as the cursor coords.
        const D2D1_RECT_F anchor = {(float)pt.x, (float)pt.y,
                                     (float)pt.x, (float)pt.y};
        Editor_ShowPopup(hwnd, anchor, PopupAnchor::AtPoint,
                         std::move(items),
                         [hwnd](int cmd) {
                             if (cmd > 0) Editor_DispatchMenuCmd(hwnd, cmd);
                         });
        return 0;
    }
    case WM_COMMAND: {
        // External WM_COMMAND entrypoint (TrackPopupMenuEx with TPM_RETURNCMD
        // bypasses this path — TrackPopup returns the cmd id and the caller
        // dispatches manually). This branch exists so scripted tooling /
        // accessibility / harness code can send a profile-switch or mode-
        // toggle the same way the right-click menu does. wParam low word is
        // the command id; high word is the notification (ignored).
        const int cmd = (int)LOWORD(wParam);
        if (cmd > 0) {
            Editor_DispatchMenuCmd(hwnd, cmd);
            return 0;
        }
        break;
    }
    case WM_CLOSE: {
        // on-close prompt. When any profile has unsaved editor-driven mutations (per
        // Persist_DirtyCount), intercept WM_CLOSE and ask the user:
        //   • Yes  → save every dirty profile, then close
        //   • No   → discard in-memory edits (revert g_cfg.profiles[i] from canonical +
        //     last-saved-override), then close
        //   • Cancel → suppress close; stay open with drafts intact
        // No dirty profiles → fall through to default close path (existing WM_DESTROY arm
        // runs the defensive final save).
        //
        // GLAZELINE_WMCLOSE_TRACE=1 emits a structured per-step OutputDebugStringW trace of
        // this arm. Zero cost when unset (one GetEnvironmentVariableW probe per WM_CLOSE,
        // which fires at most once per session). Permanent diagnostic affordance — leave on
        // for any future "prompt didn't fire" reproduction so the trace pinpoints which
        // step diverged.
        //
        // GLAZELINE_WMCLOSE_TRACE_LOG=<path>, when set ALONGSIDE the trace env var, mirrors
        // the trace to a sidecar log file (append mode).
        bool wmcloseTrace = false;
        {
            wchar_t b[8] = {};
            DWORD n = GetEnvironmentVariableW(L"GLAZELINE_WMCLOSE_TRACE", b, 8);
            wmcloseTrace = (n > 0 && b[0] == L'1');
        }
        std::ofstream wmcloseLog;
        if (wmcloseTrace) {
            wchar_t pathBuf[MAX_PATH] = {};
            DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_WMCLOSE_TRACE_LOG",
                                                pathBuf, MAX_PATH);
            if (pl > 0 && pl < MAX_PATH) {
                wmcloseLog.open(pathBuf, std::ios::binary | std::ios::app);
            }
        }
        auto trace = [&](const wchar_t* line) {
            if (!wmcloseTrace) return;
            OutputDebugStringW(line);
            if (wmcloseLog.is_open()) wmcloseLog << Utf8FromW(line);
        };

        // Content mode closes first, asking about unsaved content; then the close goes on.
        if (Editor_ContentMode_IsActive()) {
            Editor_ContentMode_Leave(hwnd, [hwnd] { PostMessageW(hwnd, WM_CLOSE, 0, 0); });
            return 0;
        }
        // A value still being typed counts as a change.
        if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);

        const int dirty = Persist_DirtyCount();
        {
            wchar_t buf[200];
            swprintf_s(buf,
                L"[glazeline] WM_CLOSE: entry — Persist_DirtyCount=%d hwnd=0x%p editorMode=%d\n",
                dirty, (void*)hwnd, (int)g_editorMode);
            trace(buf);
        }
        if (dirty > 0 && g_editorMode != EditorMode::LayoutEdit) {
            // The strip is too thin to draw the editor's own dialog in.
            const int c = MessageBoxW(hwnd, L"You have unsaved layout changes. Save them before quitting?",
                                      L"Glazeline", MB_ICONWARNING | MB_YESNOCANCEL);
            if (c == IDCANCEL) return 0;
            if (c == IDYES) Persist_SaveAll();
            else            Persist_DiscardAll();
            if (Persist_DirtyCount() > 0) { ReportSaveFailure(hwnd); return 0; }
            break;
        }
        if (dirty > 0) {
            // custom Direct2D modal replaces the legacy MessageBoxW. Async-callback shape —
            // the modal is set up here and ShowModal returns immediately; the user's
            // eventual choice (Save / Discard / Cancel) fires the supplied callback. We
            // return 0 from this WM_CLOSE to suppress the immediate close; the callback
            // re-enters the close path via SendMessage(WM_CLOSE) (Save / Discard cases) so
            // the trace + WM_DESTROY arm still run exactly once per actual close.
            //
            // The Save/Discard re-entry path now sees dirty==0 (the callback mutated g_cfg
            // + g_settings before sending), so the second WM_CLOSE falls through to
            // DefWindowProcW → WM_DESTROY without re-showing the prompt. Loop-prevention by
            // state, not by flag.
            {
                wchar_t buf[200];
                swprintf_s(buf,
                    L"[glazeline] WM_CLOSE: dirty>0, calling "
                    L"Editor_ShowModal_UnsavedChanges (parent=0x%p)\n",
                    (void*)hwnd);
                trace(buf);
            }
            Editor_ShowModal_UnsavedChanges(hwnd, [hwnd](UnsavedChoice c) {
                // Re-evaluate the trace env var inside the callback — by the time this
                // fires the original WM_CLOSE's local ofstream is gone. Re-probe + re-open
                // the same file sink (append mode) so the GLAZELINE_WMCLOSE_TRACE file
                // captures the full open→choose→close arc in one log.
                bool callbackTrace = false;
                {
                    wchar_t b[8] = {};
                    DWORD n = GetEnvironmentVariableW(L"GLAZELINE_WMCLOSE_TRACE",
                                                      b, 8);
                    callbackTrace = (n > 0 && b[0] == L'1');
                }
                std::ofstream cbLog;
                if (callbackTrace) {
                    wchar_t pathBuf[MAX_PATH] = {};
                    DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_WMCLOSE_TRACE_LOG",
                                                        pathBuf, MAX_PATH);
                    if (pl > 0 && pl < MAX_PATH) {
                        cbLog.open(pathBuf, std::ios::binary | std::ios::app);
                    }
                }
                auto cbTrace = [&](const wchar_t* line) {
                    if (!callbackTrace) return;
                    OutputDebugStringW(line);
                    if (cbLog.is_open()) cbLog << Utf8FromW(line);
                };
                if (c == UnsavedChoice::SaveAll) {
                    cbTrace(L"[glazeline] WM_CLOSE: callback=SaveAll → "
                            L"Persist_SaveAll + WM_CLOSE re-entry\n");
                    Persist_SaveAll();
                    if (Persist_DirtyCount() > 0) ReportSaveFailure(hwnd);   // stay open
                    else SendMessageW(hwnd, WM_CLOSE, 0, 0);
                } else if (c == UnsavedChoice::DiscardAll) {
                    cbTrace(L"[glazeline] WM_CLOSE: callback=DiscardAll → "
                            L"Persist_DiscardAll + WM_CLOSE re-entry\n");
                    Persist_DiscardAll();
                    SendMessageW(hwnd, WM_CLOSE, 0, 0);
                } else {
                    cbTrace(L"[glazeline] WM_CLOSE: callback=Cancel → "
                            L"drafts intact, window stays open\n");
                    // Cancel — nothing to do; the WM_CLOSE that opened the
                    // modal already returned 0, so the window is still up.
                }
            });
            trace(L"[glazeline] WM_CLOSE: modal opened → return 0 (suppress close)\n");
            return 0;
        } else {
            trace(L"[glazeline] WM_CLOSE: dirty=0 → no prompt, falling through\n");
        }
        trace(L"[glazeline] WM_CLOSE: falling through to DefWindowProcW → WM_DESTROY\n");
        // Fall through to DefWindowProcW → WM_DESTROY.
        break;
    }
    case WM_QUERYENDSESSION:
        // Windows shows the reason and lets the user go back to the app.
        if (Persist_DirtyCount() > 0 || Editor_ContentPanel_HasUnsavedChanges()) {
            ShutdownBlockReasonCreate(hwnd, L"You have unsaved changes.");
            return FALSE;
        }
        return TRUE;
    case WM_ENDSESSION:
        if (!wParam) ShutdownBlockReasonDestroy(hwnd);
        return 0;
    case WM_DESTROY:
        g_wakeHwnd.store(nullptr, std::memory_order_release);
        // Defensive final save in case any state changed without a triggering event. A
        // capture leaves settings.json alone.
        if (!g_capture.active) SaveUserSettings(g_settingsPath.c_str(), g_settings);
        Cleanup(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Single source of truth for the main-window title. Format ("Glazeline — <profile name>")
// lives only here so the initial title (set right after CreateWindowExW) and the on-switch
// update (in the WM_COMMAND CMD_PROFILE_BASE branch) can never disagree about format.
// Falls back to plain "Glazeline" if no active profile is resolved (empty profile list).
static void UpdateWindowTitle(HWND hwnd) {
    std::wstring t = L"Glazeline";
    if (g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size()) {
        t += L" — ";  // U+2014 em-dash; build.bat passes /utf-8 so source bytes are read as UTF-8
        t += g_cfg.profiles[g_activeProfileIdx].name;
    }
    SetWindowTextW(hwnd, t.c_str());
}

// ─── Strip capture run ───────────────────────────────────────────────────────
// See CaptureState. Exit codes: 0 done, 2 bad settings or no target, 3 a file not written.
static constexpr int kCaptureExitSetup = 2;
static constexpr int kCaptureExitWrite = 3;

// Reads the GLAZELINE_CAPTURE_* settings. Off when GLAZELINE_CAPTURE_DIR is not set.
// False when a setting is out of range.
static bool ReadCaptureSettings()
{
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"GLAZELINE_CAPTURE_DIR", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return true;
    g_capture.active = true;
    g_capture.dir = buf;
    if (g_capture.dir.back() != L'\\' && g_capture.dir.back() != L'/') g_capture.dir.push_back(L'\\');
    const auto number = [](const wchar_t* name, double fallback) {
        wchar_t v[32] = {};
        const DWORD len = GetEnvironmentVariableW(name, v, 32);
        return (len > 0 && len < 32) ? _wtof(v) : fallback;
    };
    constexpr double kMaxFps = 1000.0, kMaxScale = 8.0;
    g_capture.fps    = number(L"GLAZELINE_CAPTURE_FPS", 60.0);
    g_capture.scale  = (float)number(L"GLAZELINE_CAPTURE_SCALE", 2.0);
    g_capture.frames = (int)number(L"GLAZELINE_CAPTURE_FRAMES", 1.0);
    g_capture.editor = number(L"GLAZELINE_CAPTURE_EDITOR", 0.0) == 1.0;
    const double start = number(L"GLAZELINE_CAPTURE_START",
                                g_capture.editor ? kCaptureEditorStartSec : 0.0);
    if (!(g_capture.fps > 0.0 && g_capture.fps <= kMaxFps) ||
        !(g_capture.scale > 0.0f && g_capture.scale <= kMaxScale) ||
        g_capture.frames < 1 || !(start >= 0.0))
        return false;
    g_capture.skip = (int)std::lround(start * g_capture.fps);
    const DWORD pn = GetEnvironmentVariableW(L"GLAZELINE_CAPTURE_PROFILE", buf, MAX_PATH);
    if (pn > 0 && pn < MAX_PATH) g_capture.profile = buf;
    if (g_capture.editor) {
        constexpr int kMinSide = 320, kMaxSide = 7680;   // a sane window, below 8K
        g_capture.editorW = kCaptureEditorW;
        g_capture.editorH = kCaptureEditorH;
        const DWORD sn = GetEnvironmentVariableW(L"GLAZELINE_CAPTURE_SIZE", buf, MAX_PATH);
        if (sn > 0 && sn < MAX_PATH &&
            swscanf_s(buf, L"%dx%d", &g_capture.editorW, &g_capture.editorH) != 2)
            return false;
        if (g_capture.editorW < kMinSide || g_capture.editorW > kMaxSide ||
            g_capture.editorH < kMinSide || g_capture.editorH > kMaxSide)
            return false;
        const DWORD zn = GetEnvironmentVariableW(L"GLAZELINE_CAPTURE_SELECT", buf, MAX_PATH);
        if (zn > 0 && zn < MAX_PATH) g_capture.select = buf;
        const DWORD ptn = GetEnvironmentVariableW(L"GLAZELINE_CAPTURE_POINTER", buf, MAX_PATH);
        if (ptn > 0 && ptn < MAX_PATH) {
            if (swscanf_s(buf, L"%d,%d", &g_capture.pointerX, &g_capture.pointerY) != 2 ||
                g_capture.pointerX < 0 || g_capture.pointerX >= g_capture.editorW ||
                g_capture.pointerY < 0 || g_capture.pointerY >= g_capture.editorH)
                return false;
            g_capture.pointer = true;
        }
    }
    return true;
}

// The capture bitmap as a 32-bit PNG with straight alpha.
static bool WriteCapturePng(const std::wstring& path)
{
    using Microsoft::WRL::ComPtr;
    UINT w = 0, h = 0;
    g_capture.bitmap->GetSize(&w, &h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    ComPtr<IWICFormatConverter>   conv;
    ComPtr<IWICStream>            stream;
    ComPtr<IWICBitmapEncoder>     encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    return SUCCEEDED(g_capture.wic->CreateFormatConverter(&conv)) &&
           SUCCEEDED(conv->Initialize(g_capture.bitmap, GUID_WICPixelFormat32bppBGRA,
                                      WICBitmapDitherTypeNone, nullptr, 0.0,
                                      WICBitmapPaletteTypeCustom)) &&
           SUCCEEDED(g_capture.wic->CreateStream(&stream)) &&
           SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(g_capture.wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
           SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
           SUCCEEDED(frame->Initialize(nullptr)) &&
           SUCCEEDED(frame->SetSize(w, h)) &&
           SUCCEEDED(frame->SetPixelFormat(&fmt)) && fmt == GUID_WICPixelFormat32bppBGRA &&
           SUCCEEDED(frame->WriteSource(conv.Get(), nullptr)) &&
           SUCCEEDED(frame->Commit()) &&
           SUCCEEDED(encoder->Commit());
}

// Editor capture: select the zone named by GLAZELINE_CAPTURE_SELECT, as `]` would, with no
// fade. False while the compiled layout has no zone by that id.
static bool CaptureSelectZone()
{
    if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size()) return false;
    const auto& rects = g_cfg.profiles[(size_t)g_activeProfileIdx].debugRects;
    for (size_t i = 0; i < rects.size(); ++i) {
        if (rects[i].isContainer || rects[i].zoneId != g_capture.select) continue;
        g_selectedRectIdx = (int)i;
        g_editorSelectIdx = (int)i;
        g_editorSelectT   = 1.0f;
        return true;
    }
    return false;
}

// Draws skip + frames frames, writing the last `frames` of them, then closes the hidden
// window (Cleanup) and returns the exit code.
static int RunCapture(HWND hwnd)
{
    int code = 0;
    CreateDirectoryW(g_capture.dir.c_str(), nullptr);
    FILE* log = nullptr;
    _wfopen_s(&log, (g_capture.dir + L"capture.txt").c_str(), L"wb");
    if (!g_rt || !g_capture.bitmap || !log) code = kCaptureExitSetup;
    if (code == 0) {
        UINT w = 0, h = 0;
        g_capture.bitmap->GetSize(&w, &h);
        fprintf(log, "size=%ux%u scale=%g fps=%g start_frame=%d frames=%d layout=%s\n", w, h,
                (double)g_capture.scale, g_capture.fps, g_capture.skip, g_capture.frames,
                g_activeProfileIdx >= 0 ? Utf8FromW(g_cfg.profiles[(size_t)g_activeProfileIdx].name).c_str() : "");
    }
    const int total = g_capture.skip + g_capture.frames;
    for (g_capture.frame = 0; code == 0 && g_capture.frame < total; ++g_capture.frame) {
        if (!g_capture.select.empty() && !g_capture.selected)
            g_capture.selected = CaptureSelectZone();
        // The pretend pointer: the editor's own mouse-move handling sets what shows near it.
        // Sent again after the first frame, once the canvas has its place on screen.
        if (g_capture.pointer && g_capture.frame <= 1)
            SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(g_capture.pointerX, g_capture.pointerY));
        Render(hwnd);
        if (!g_capture.select.empty() && !g_capture.selected) {
            g_capture.selected = CaptureSelectZone();   // the first frame compiled the layout
            if (!g_capture.selected || g_capture.frame >= g_capture.skip) {
                code = kCaptureExitSetup;               // no such zone, or too late for this frame
                break;
            }
        }
        const int out = g_capture.frame - g_capture.skip;
        if (out < 0) continue;
        wchar_t name[32];
        swprintf_s(name, L"frame_%05d.png", out);
        if (!WriteCapturePng(g_capture.dir + name)) { code = kCaptureExitWrite; break; }
        // One line per written frame: the strip time and, per zone, its slide, how far it is
        // into a slide change and its scroll position within the slide's width.
        fprintf(log, "frame=%d t=%.6f", out, (double)g_capture.frame / g_capture.fps);
        for (const Zone& z : g_zones) {
            float slot = 0.0f;
            if (!z.groups.empty()) {
                const std::vector<Slide>& slides = z.groups[(size_t)z.groupIdx].slides;
                if (!slides.empty()) slot = slides[(size_t)(z.itemIdx % (int)slides.size())].slotWidth;
            }
            fprintf(log, " %s:group=%d,slide=%d,change=%.4f,scroll=%.4f,slot=%.2f",
                    Utf8FromW(z.id).c_str(), z.groupIdx, z.itemIdx,
                    (double)std::max(z.itemAnimT, z.carouselAnimT), (double)z.carouselScrollX,
                    (double)slot);
        }
        fputc('\n', log);
    }
    if (log) fclose(log);
    DestroyWindow(hwnd);   // WM_DESTROY: Cleanup, which releases the target
    if (g_capture.bitmap) { g_capture.bitmap->Release(); g_capture.bitmap = nullptr; }
    if (g_capture.wic)    { g_capture.wic->Release();    g_capture.wic    = nullptr; }
    CoUninitialize();
    return code;
}

// ─── Entry point ─────────────────────────────────────────────────────────────
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int)
{
    // About text (--about-out <file>): writes the About box's text to the file as UTF-8 and
    // exits. No window, nothing loaded. Used by tests/about_version.ps1.
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        std::wstring aboutOut;
        bool aboutAsked = false;
        for (int i = 1; argv && i < argc; ++i) {
            if (wcscmp(argv[i], L"--about-out") != 0) continue;
            aboutAsked = true;
            if (i + 1 < argc) aboutOut = argv[i + 1];
        }
        if (argv) LocalFree(argv);
        if (aboutAsked) {
            if (aboutOut.empty()) return 2;
            const std::wstring text = AboutText();
            const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(),
                                              nullptr, 0, nullptr, nullptr);
            std::string utf8(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), utf8.data(), n,
                                nullptr, nullptr);
            std::ofstream f(aboutOut.c_str(), std::ios::binary);
            f << utf8;
            return f.good() ? 0 : 2;
        }
    }

    SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // required by WIC

    // Load config.json (defaults) and settings.json (persisted user state) before window
    // creation. Layered: config supplies defaults, settings overrides at runtime.
    {
        wchar_t exeDir[MAX_PATH];
        GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
        if (wchar_t* sl = wcsrchr(exeDir, L'\\')) *(sl + 1) = L'\0';

        wchar_t configPath[MAX_PATH];
        // GLAZELINE_LAYOUT_DUMP_CONFIG overrides the config path (only consulted when dump
        // mode is active — otherwise prod config wins). Lets the golden-layouts harness
        // point at an out-of-tree fixture file without swapping assets/config.json.
        wchar_t cfgOverride[MAX_PATH] = {0};
        DWORD dumpDirProbe = GetEnvironmentVariableW(L"GLAZELINE_LAYOUT_DUMP_DIR", cfgOverride, MAX_PATH);
        if (dumpDirProbe > 0 &&
            GetEnvironmentVariableW(L"GLAZELINE_LAYOUT_DUMP_CONFIG", cfgOverride, MAX_PATH) > 0)
        {
            wcscpy_s(configPath, cfgOverride);
        } else {
            wcscpy_s(configPath, DataDir().c_str());
            wcscat_s(configPath, L"config.json");
        }

        // Resolve sibling paths file-split.
        wchar_t settingsPath[MAX_PATH];
        wcscpy_s(settingsPath, DataDir().c_str());
        wcscat_s(settingsPath, L"settings.json");

        wchar_t profilesDir[MAX_PATH];
        wcscpy_s(profilesDir, DataDir().c_str());
        wcscat_s(profilesDir, L"profiles");
        g_profilesDir = profilesDir;  // shared with editor_persist's per-profile writer

        wchar_t templatePath[MAX_PATH];
        wcscpy_s(templatePath, profilesDir);
        wcscat_s(templatePath, L"\\_template.json");

        // Load the slimmed config.json (global block only) + the template +
        // each per-profile file. Each profile is self-contained in its
        // profiles/<slug>.json file; the loader populates typography /
        // effects / animation / brand / clock chrome directly from there.
        g_cfg = LoadAppConfig(configPath);
        g_configPath = configPath;
        LoadProfileTemplate(templatePath, g_cfg);
        LoadProfilesFromDirectory(profilesDir, g_cfg);

        // emit a per-profile validation report at startup so failed / warning-bearing
        // layouts are visible in the runtime stream without running the dump-mode harness.
        // verbose=true so operators see the full picture on first launch.
        EmitAllProfilesValidationReport(/*verbose=*/true);

        g_settingsPath = settingsPath;
    }

    // layout-dump mode (golden-test side channel). When GLAZELINE_LAYOUT_DUMP_DIR is set,
    // write one deterministic dump file per profile to that directory and exit immediately
    // — no window, no D2D, no message loop. Window dimensions for the compile pass come
    // from GLAZELINE_LAYOUT_DUMP_W / _H (defaults 1920x80). The active-profile selection is
    // irrelevant — every profile is dumped so the harness can verify all of them in one
    // launch.
    {
        wchar_t dumpDir[MAX_PATH] = {0};
        DWORD dlen = GetEnvironmentVariableW(L"GLAZELINE_LAYOUT_DUMP_DIR", dumpDir, MAX_PATH);
        if (dlen > 0 && dlen < MAX_PATH) {
            float winW = 1920.0f;
            float winH = 80.0f;
            wchar_t wbuf[16] = {0};
            if (GetEnvironmentVariableW(L"GLAZELINE_LAYOUT_DUMP_W", wbuf, 16) > 0) {
                float v = (float)_wtof(wbuf);
                if (v > 0.0f) winW = v;
            }
            wchar_t hbuf[16] = {0};
            if (GetEnvironmentVariableW(L"GLAZELINE_LAYOUT_DUMP_H", hbuf, 16) > 0) {
                float v = (float)_wtof(hbuf);
                if (v > 0.0f) winH = v;
            }
            const bool ok = DumpAllProfilesToDir(dumpDir, winW, winH);
            return ok ? 0 : 2;
        }
    }

    // Re-save mode (GLAZELINE_RESAVE_DIR): writes every layout of the data folder, and its
    // _template.json, as Save would (format 2) into that folder under the same file names,
    // then exits. No window. Used by the format round-trip tests.
    {
        wchar_t resaveDir[MAX_PATH] = {0};
        const DWORD rlen = GetEnvironmentVariableW(L"GLAZELINE_RESAVE_DIR", resaveDir, MAX_PATH);
        if (rlen > 0 && rlen < MAX_PATH) {
            std::wstring dir = resaveDir;
            if (dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
            CreateDirectoryW(dir.c_str(), nullptr);
            auto baseName = [](const std::wstring& path) {
                const size_t slash = path.find_last_of(L"\\/");
                return slash == std::wstring::npos ? path : path.substr(slash + 1);
            };
            bool ok = true;
            for (const DisplayProfile& p : g_cfg.profiles)
                ok = WriteProfileFile((dir + baseName(p.sourcePath)).c_str(), SerializeProfileToFile(p)) && ok;
            const std::wstring templateFile = DataDir() + L"profiles\\_template.json";
            DisplayProfile t;
            if (GetFileAttributesW(templateFile.c_str()) != INVALID_FILE_ATTRIBUTES) {
                ok = LoadProfileFromFile(templateFile.c_str(), t) &&
                     WriteProfileFile((dir + L"_template.json").c_str(), SerializeProfileToFile(t)) && ok;
            }
            return ok ? 0 : 2;
        }
    }

    // Side-drag script (--side-drag-script <list> --side-drag-out <folder>, see
    // editor_side_script.h): side drags and Undo through the editor's own code, each step's
    // layout written to the output folder, then exit. No window. Off unless given.
    {
        std::wstring script, outDir;
        if (SideScript_ReadArgs(script, outDir))
            return SideScript_Run(script, outDir, AssetsDir(), DataDir());
    }

    // content-roundtrip gate (GLAZELINE_CONTENT_ROUNDTRIP=1). Early-exit early-side-channel
    // — exercises the serializer's two load-bearing properties end-to-end without booting
    // the GUI:
    //   G1 (round-trip equivalence): parse(serialize(parse(file))) ≡ parse(file)
    //   G2 (idempotence):            serialize round 2 == serialize round 1
    // The gate's flow exercises the FULL write path (UTF-8 encoding + atomic
    // temp-and-rename + the real parser reading from disk), not just an in-memory string
    // round-trip. Exit code 0 = both gates green; 3 = G1 mismatch; 4 = G2 byte-diff; 5 =
    // setup failure (can't open content.gzl, can't write temp file).
    {
        wchar_t rtBuf[8] = {0};
        if (GetEnvironmentVariableW(L"GLAZELINE_CONTENT_ROUNDTRIP", rtBuf, 8) > 0 &&
            (rtBuf[0] == L'1' || rtBuf[0] == L't' || rtBuf[0] == L'T'))
        {
            // Resolve content.gzl path (same logic as InitD2D's resolution).
            wchar_t exeDir[MAX_PATH];
            GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
            if (wchar_t* sl = wcsrchr(exeDir, L'\\')) *(sl + 1) = L'\0';
            wchar_t contentPath[MAX_PATH];
            wcscpy_s(contentPath, DataDir().c_str());
            wcscat_s(contentPath, L"content.gzl");

            // The badge styles map is consumed by ParseZones for badge-type
            // lookups; load colors.json the same way InitD2D does.
            auto badgeStyles = LoadColors(ColorsJsonPath().c_str());

            // Step 1: read source (BINARY mode — preserve CRLF; text mode
            // strips CR and we'd emit LF-only header bytes), extract header.
            std::ifstream cf(contentPath, std::ios::binary);
            if (!cf.is_open()) {
                OutputDebugStringW(L"FAIL: roundtrip cannot open content.gzl\n");
                return 5;
            }
            std::string raw((std::istreambuf_iterator<char>(cf)),
                             std::istreambuf_iterator<char>());
            cf.close();
            int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), (int)raw.size(),
                                            nullptr, 0);
            std::wstring src;
            if (wlen > 0) {
                src.resize((size_t)wlen);
                MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), (int)raw.size(),
                                     &src[0], wlen);
            }
            const std::wstring header1 = ExtractHeaderText(src);

            // Step 2: parse → serialize round 1.
            const auto zones1 = ParseZones(contentPath, badgeStyles);
            const std::wstring str1 = SerializeZones(zones1, header1);

            // Step 3: write to temp via the real atomic writer.
            wchar_t tempPath[MAX_PATH];
            wcscpy_s(tempPath, DataDir().c_str());
            wcscat_s(tempPath, L"_roundtrip_tmp.gzl");
            if (!WriteProfileFile(tempPath, str1)) {
                OutputDebugStringW(L"FAIL: roundtrip cannot write temp file\n");
                return 5;
            }

            // Step 4: parse temp file back (BINARY for the same reason),
            // extract its header.
            std::ifstream tf(tempPath, std::ios::binary);
            std::string traw((std::istreambuf_iterator<char>(tf)),
                              std::istreambuf_iterator<char>());
            tf.close();
            int twlen = MultiByteToWideChar(CP_UTF8, 0, traw.c_str(), (int)traw.size(),
                                             nullptr, 0);
            std::wstring tsrc;
            if (twlen > 0) {
                tsrc.resize((size_t)twlen);
                MultiByteToWideChar(CP_UTF8, 0, traw.c_str(), (int)traw.size(),
                                     &tsrc[0], twlen);
            }
            const std::wstring header2 = ExtractHeaderText(tsrc);
            const auto zones2 = ParseZones(tempPath, badgeStyles);

            // G1: equivalence on parsed trees AND header.
            const bool g1_zones  = ZonesContentEqual(zones1, zones2);
            const bool g1_header = (header1 == header2);
            if (!g1_zones || !g1_header) {
                wchar_t msg[256];
                swprintf_s(msg,
                    L"FAIL: G1 round-trip mismatch (zones=%d header=%d)\n",
                    g1_zones ? 1 : 0, g1_header ? 1 : 0);
                OutputDebugStringW(msg);
                // Leave temp file behind on failure so the diff is inspectable.
                return 3;
            }

            // G2: serialize round 2; compare bytes.
            const std::wstring str2 = SerializeZones(zones2, header2);
            if (str1 != str2) {
                OutputDebugStringW(L"FAIL: G2 idempotence byte-diff between serializations\n");
                return 4;
            }

            // PASS — temp file (assets/_roundtrip_tmp.gzl) intentionally left
            // behind for visual inspection of the serializer's output (format,
            // CRLF, indent, attribute order, preserved top-of-file comments).
            // It's content-equivalent to content.gzl and is .gitignore-eligible.
            OutputDebugStringW(L"PASS: content roundtrip G1+G2 green\n");
            return 0;
        }
    }

    // Strip capture (see CaptureState). Read before the overlay, Developer view and editor
    // switches below, which a capture leaves off: it draws the strip as the strip shows it.
    if (!ReadCaptureSettings()) return kCaptureExitSetup;

    // Seed runtime toggles from config defaults; settings.json overrides if present.
    g_snapEnabled = g_cfg.window.defaults.snapEnabled;
    g_alwaysOnTop = g_cfg.window.defaults.alwaysOnTop;

    // optional env var to enable layout debug overlay at startup. Value "1" / "true" → on;
    // absent/anything else → off. F2 still toggles at runtime independent of the env var.
    {
        wchar_t buf[8] = {0};
        if (!g_capture.active && GetEnvironmentVariableW(L"GLAZELINE_DEBUG_OVERLAY", buf, 8) > 0) {
            if (buf[0] == L'1' || buf[0] == L't' || buf[0] == L'T') g_debugOverlay = true;
        }
    }

    // GLAZELINE_DEVELOPER_VIEW=1 starts with Developer view on (tests use it to reach the
    // engine detail it shows).
    {
        wchar_t buf[8] = {0};
        if (!g_capture.active && GetEnvironmentVariableW(L"GLAZELINE_DEVELOPER_VIEW", buf, 8) > 0) {
            if (buf[0] == L'1' || buf[0] == L't' || buf[0] == L'T') {
                g_developerView = true;
                Editor_InspectorTrace(L"[glazeline] developer-view on=1\n");
            }
        }
    }

    // GLAZELINE_EDITOR_MODE=1 starts in editor mode. Implies overlay on (the editor depends
    // on debugRects being rendered). Useful for visual verification + scripted smoke
    // testing of the inspector. the env hook captures whatever pre-bootstrap values the
    // flags hold (defaults or GLAZELINE_DEBUG_OVERLAY-set) so the first editor exit
    // restores to those.
    {
        // An editor capture (GLAZELINE_CAPTURE_EDITOR=1) starts in the editor the same way.
        wchar_t buf[8] = {0};
        if (g_capture.editor) buf[0] = L'1';
        if (g_capture.editor ||
            (!g_capture.active && GetEnvironmentVariableW(L"GLAZELINE_EDITOR_MODE", buf, 8) > 0)) {
            if (buf[0] == L'1' || buf[0] == L't' || buf[0] == L'T') {
                g_editorMode = EditorMode::LayoutEdit;
                Editor_PushFlagsForEditorEnter();
                // tween-allocate when env hook forces boot-into-editor. The debugRects
                // array isn't populated until the first ApplyFullLayoutPipeline (later in
                // WinMain); the alloc here happens BEFORE that — the array will start empty
                // and the first recompile's retarget pass populates it.
                Editor_AllocateTweensForEditorEnter();
            }
        }
    }

    bool settingsFileExisted = false;
    {
        // Pre-load settings with current toggle defaults so a missing file preserves config behavior.
        g_settings.window.snapEnabled = g_snapEnabled;
        g_settings.window.alwaysOnTop = g_alwaysOnTop;
        g_settings = LoadUserSettings(g_settingsPath.c_str(), &settingsFileExisted);
        g_snapEnabled = g_settings.window.snapEnabled;
        g_alwaysOnTop = g_settings.window.alwaysOnTop;
        g_firstRun    = !settingsFileExisted && !g_capture.active;   // no hint over a capture
    }

    // Snapshot the loaded baseline. g_cfg.profiles[] IS the on-disk state
    // at this moment — each profile was parsed from its own
    // profiles/<slug>.json file by LoadProfilesFromDirectory. The snapshot
    // is the dirty-check diff target AND the Discard revert source for
    // editor_persist.
    Persist_SnapshotLoadedBaseline(g_cfg);


    // Verification anchor. GLAZELINE_PROFILE_DUMP_LOG=<dir> writes one comprehensive
    // per-profile dump file under that directory. Sidecar semantics: no early-exit, normal
    // boot continues afterward. Window dims default to GLAZELINE_LAYOUT_DUMP_W/_H if set
    // (1920×80 otherwise) so a single env-var set reuses the same compile coords as
    // DumpAllProfilesToDir's canonical dumps.
    {
        wchar_t dirBuf[MAX_PATH] = {};
        DWORD dlen = GetEnvironmentVariableW(L"GLAZELINE_PROFILE_DUMP_LOG", dirBuf, MAX_PATH);
        if (dlen > 0 && dlen < MAX_PATH) {
            float winW = 1920.0f, winH = 80.0f;
            wchar_t wbuf[16] = {}, hbuf[16] = {};
            if (GetEnvironmentVariableW(L"GLAZELINE_LAYOUT_DUMP_W", wbuf, 16) > 0) {
                float v = (float)_wtof(wbuf); if (v > 0.0f) winW = v;
            }
            if (GetEnvironmentVariableW(L"GLAZELINE_LAYOUT_DUMP_H", hbuf, 16) > 0) {
                float v = (float)_wtof(hbuf); if (v > 0.0f) winH = v;
            }
            (void)DumpAllResolvedProfilesToDir(dirBuf, winW, winH);
        }
    }

    // Active profile: the one used last, else the starter layout, else the
    // first. -1 when there are none.
    {
        const auto find = [](const std::wstring& name) {
            for (size_t i = 0; i < g_cfg.profiles.size(); ++i)
                if (g_cfg.profiles[i].name == name) return (int)i;
            return -1;
        };
        g_activeProfileIdx = find(g_settings.profile);
        if (g_activeProfileIdx < 0) g_activeProfileIdx = find(L"Ticker");
        if (g_activeProfileIdx < 0 && !g_cfg.profiles.empty()) g_activeProfileIdx = 0;
        if (g_capture.active && !g_capture.profile.empty()) {
            g_activeProfileIdx = find(g_capture.profile);
            if (g_activeProfileIdx < 0) return kCaptureExitSetup;   // no layout by that name
        }
    }

    // Verification scaffolding (permanent affordance, env-gated).
    //
    // Env vars:
    //   • GLAZELINE_SLICE3_BUMP_PROFILE=<idx>   — profile index to mutate
    //   • GLAZELINE_SLICE3_BUMP_DELTA=<float>   — ticker_height delta to apply
    //   • GLAZELINE_SLICE3_ACTION=<action>      — save_active | save_all | discard_all |
    //     emit_dirty | noop
    //
    // BUMP is now independent of ACTION. When BUMP_PROFILE+BUMP_DELTA are set, the mutation
    // runs unconditionally here, BEFORE the action gate. ACTION still triggers the
    // bump+action+exit harness path; ACTION unset = bump applied, normal startup continues
    // with dirty state pre-loaded (used by the close-path verification harness in
    // build/slice8_followup_verify.ps1).
    {
        wchar_t pBuf[16] = {}, dBuf[32] = {};
        DWORD pLen = GetEnvironmentVariableW(L"GLAZELINE_SLICE3_BUMP_PROFILE", pBuf, 16);
        DWORD dLen = GetEnvironmentVariableW(L"GLAZELINE_SLICE3_BUMP_DELTA",   dBuf, 32);
        if (pLen > 0 && dLen > 0) {
            int   bumpIdx   = _wtoi(pBuf);
            float bumpDelta = (float)_wtof(dBuf);
            if (bumpIdx >= 0 && bumpIdx < (int)g_cfg.profiles.size()) {
                g_cfg.profiles[(size_t)bumpIdx].containerHeight += bumpDelta;
                wchar_t dbg[256];
                _snwprintf_s(dbg, _TRUNCATE,
                    L"[glazeline] slice3-test: bumped profile[%d] '%ls' "
                    L"ticker_height by %g → %g\n",
                    bumpIdx,
                    g_cfg.profiles[(size_t)bumpIdx].name.c_str(),
                    bumpDelta,
                    g_cfg.profiles[(size_t)bumpIdx].containerHeight);
                OutputDebugStringW(dbg);
            }
        }
        // optional second bump (GLAZELINE_SLICE3_BUMP2_*) so the screenshot verification
        // can force a multi-dirty state for the "Save All" / "Discard All" label variants.
        // Same shape as the primary pair; zero cost when unset.
        wchar_t p2[16] = {}, d2[32] = {};
        DWORD p2Len = GetEnvironmentVariableW(L"GLAZELINE_SLICE3_BUMP2_PROFILE", p2, 16);
        DWORD d2Len = GetEnvironmentVariableW(L"GLAZELINE_SLICE3_BUMP2_DELTA",   d2, 32);
        if (p2Len > 0 && d2Len > 0) {
            int   bumpIdx   = _wtoi(p2);
            float bumpDelta = (float)_wtof(d2);
            if (bumpIdx >= 0 && bumpIdx < (int)g_cfg.profiles.size()) {
                g_cfg.profiles[(size_t)bumpIdx].containerHeight += bumpDelta;
                wchar_t dbg[256];
                _snwprintf_s(dbg, _TRUNCATE,
                    L"[glazeline] slice3-test: BUMP2 bumped profile[%d] '%ls' "
                    L"ticker_height by %g → %g\n",
                    bumpIdx,
                    g_cfg.profiles[(size_t)bumpIdx].name.c_str(),
                    bumpDelta,
                    g_cfg.profiles[(size_t)bumpIdx].containerHeight);
                OutputDebugStringW(dbg);
            }
        }
    }

    {
        wchar_t actionBuf[32] = {};
        DWORD aLen = GetEnvironmentVariableW(L"GLAZELINE_SLICE3_ACTION", actionBuf, 32);
        if (aLen > 0) {
            // Action dispatch (operates on bumped state from the block above).
            std::wstring action(actionBuf, aLen);
            wchar_t result[512];
            if (action == L"save_active") {
                bool ok = Persist_SaveProfile(g_activeProfileIdx);
                swprintf_s(result,
                    L"[glazeline] slice3-test: ACTION=save_active "
                    L"idx=%d ok=%d dirtyAfter=%d\n",
                    g_activeProfileIdx, (int)ok,
                    (int)Persist_IsProfileDirty(g_activeProfileIdx));
            } else if (action == L"save_all") {
                int n = Persist_SaveAll();
                swprintf_s(result,
                    L"[glazeline] slice3-test: ACTION=save_all touched=%d "
                    L"dirtyAfter=%d\n",
                    n, Persist_DirtyCount());
            } else if (action == L"discard_all") {
                int n = Persist_DiscardAll();
                swprintf_s(result,
                    L"[glazeline] slice3-test: ACTION=discard_all reverted=%d "
                    L"dirtyAfter=%d\n",
                    n, Persist_DirtyCount());
            } else if (action == L"emit_dirty") {
                std::vector<std::wstring> names = Persist_DirtyProfileNames();
                std::wstring list;
                for (size_t i = 0; i < names.size(); ++i) {
                    if (i > 0) list += L",";
                    list += names[i];
                }
                _snwprintf_s(result, _TRUNCATE,
                    L"[glazeline] slice3-test: ACTION=emit_dirty count=%d "
                    L"names=[%ls]\n",
                    Persist_DirtyCount(), list.c_str());
            } else if (action == L"noop") {
                swprintf_s(result,
                    L"[glazeline] slice3-test: ACTION=noop dirtyCount=%d\n",
                    Persist_DirtyCount());
            } else {
                _snwprintf_s(result, _TRUNCATE,
                    L"[glazeline] slice3-test: ACTION='%ls' unknown\n",
                    action.c_str());
            }
            OutputDebugStringW(result);

            // Mirror to the GLAZELINE_SLICE3_ACTION_LOG sidecar if set, so the verification
            // harness captures the action result without a debugger.
            wchar_t logPath[MAX_PATH] = {};
            DWORD lp = GetEnvironmentVariableW(L"GLAZELINE_SLICE3_ACTION_LOG", logPath, MAX_PATH);
            if (lp > 0 && lp < MAX_PATH) {
                std::ofstream lf(logPath, std::ios::binary | std::ios::app);
                if (lf.is_open()) lf << Utf8FromW(result);
            }

            // Exit early — verification scaffolding never opens a window.
            CoUninitialize();
            return 0;
        }
    }


    // Effective window height = active profile's ticker_height (when > 0), else config default.
    // Must be set before CreateWindowExW (initial size) and before InitD2D's gradient-brush
    // construction, both of which read g_windowHeight directly.
    g_windowHeight = ResolveWindowHeight();

    // The app icon, large and small. The process is system DPI aware, so GetSystemMetrics
    // already gives the sizes for the system's scale. Kept for the life of the process.
    const HICON appIconBig = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_GLAZELINE), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    const HICON appIconSmall = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_GLAZELINE), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);

    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_DBLCLKS;  // enables WM_NCLBUTTONDBLCLK on the editor's drag strips
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hIcon         = appIconBig;
    wc.hIconSm       = appIconSmall;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GlazelineTicker";
    RegisterClassExW(&wc);

    // Size is per-profile (active profile's containerWidth/containerHeight,
    // with runtime_window.* inherit-default). Position is per-user: restore
    // from settings.json when present, snap to work-area top-left on first
    // run. settingsFileExisted (out-param from LoadUserSettings) is the
    // first-run signal — pre-per-profile-width move this was implicit via
    // window.size.width > 0; that field is gone, so the signal is explicit.
    RECT work; SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int wx, wy;
    int ww = (int)EffectiveClientWidth();
    if (settingsFileExisted) {
        wx = g_settings.window.position.x;
        wy = g_settings.window.position.y;
        // Belt-and-suspenders: clamp the loaded runtime position so a stale
        // config / deleted monitor / hand-edited settings.json can't strand
        // the window off-screen. Mirrors the load-bearing clamp in
        // Editor_ApplyWindowPositionOnEnter for the editor read path.
        Editor_ClampPosToWorkArea(wx, wy, ww, (int)EffectiveClientHeight());
    } else {
        wx = work.left;
        wy = work.top;
    }

    // Truly borderless: WS_POPUP only. WS_THICKFRAME / WS_SYSMENU / WS_CAPTION etc. all give
    // Windows a non-client frame it will repaint on activation transitions, alt-tab, and
    // theme changes — the classic "frame flash" symptom. Resize still works: WM_NCHITTEST
    // returns HTLEFT/HTRIGHT and WM_NCLBUTTONDOWN forwards to SC_SIZE manually. Move/drag is
    // handled by DefWindowProc's HTCAPTION path, which works on any window style.
    //
    // WS_EX_APPWINDOW forces taskbar + Alt+Tab presence for a borderless WS_POPUP that has
    // no owner — without it Windows treats this as a non-primary surface and hides it.
    // Set at creation (not via SetWindowLongPtr) so the taskbar registers the window on
    // first show without a hide/show cycle. Previously WS_EX_TOOLWINDOW was set here, which
    // explicitly suppressed both taskbar AND Alt+Tab presence — replaced.
    // A capture keeps the window hidden: it carries start-up and nothing is drawn to it.
    // An editor capture's window has the set size; nothing ever resizes it. A height below
    // the editor's own minimum (the one a person can't drag below either) is refused.
    int wh = (int)EffectiveClientHeight();
    if (g_capture.editor) {
        if (g_capture.editorH < wh) {
            CreateDirectoryW(g_capture.dir.c_str(), nullptr);
            FILE* log = nullptr;
            _wfopen_s(&log, (g_capture.dir + L"capture.txt").c_str(), L"wb");
            if (log) {
                fprintf(log, "error=GLAZELINE_CAPTURE_SIZE height %d is below the editor's minimum %d\n",
                        g_capture.editorH, wh);
                fclose(log);
            }
            return kCaptureExitSetup;
        }
        ww = g_capture.editorW;
        wh = g_capture.editorH;
    }
    DWORD exStyle = g_capture.active ? 0 : WS_EX_APPWINDOW | (g_alwaysOnTop ? WS_EX_TOPMOST : 0);
    HWND hwnd = CreateWindowExW(
        exStyle, L"GlazelineTicker", L"Glazeline",
        WS_POPUP | (g_capture.active ? 0 : WS_VISIBLE),
        wx, wy, ww, wh,
        nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return g_capture.active ? kCaptureExitSetup : 1;
    if (g_capture.active) return RunCapture(hwnd);
    // The window draws its own frame, so set its icons too; Alt+Tab and the taskbar ask
    // the window before the class.
    if (appIconBig)   SendMessageW(hwnd, WM_SETICON, ICON_BIG,   (LPARAM)appIconBig);
    if (appIconSmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)appIconSmall);
    UpdateWindowTitle(hwnd);

    MSG msg = {};
    // The strip draws whenever the queue is empty; the editor only when it needs a frame
    // (see "Editor redraw on demand" above), and otherwise sleeps until there is work.
    EditorMode loopMode = g_editorMode;
    while (msg.message != WM_QUIT) {
        if (g_editorMode != loopMode) {   // entering or leaving the editor
            loopMode = g_editorMode;
            EditorRequestFrames();
        }
        if (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessage(&msg);
        } else if (g_editorMode != EditorMode::LayoutEdit || EditorWantsFrame()) {
            Render(hwnd);
        } else {
            EditorWaitForWork();
            ++g_statWaits;
        }
    }
    return 0;
}
