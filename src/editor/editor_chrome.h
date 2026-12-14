// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor chrome (toolbar / status strip / tool rail / inspector).
//
// "embedded design application" model. In editor mode the 4-edge shell
// (src/editor/editor_shell.h) reserves room around the canvas for four chrome surfaces.
// This module owns those surfaces:
//
//   • Toolbar (top)         — pill toggle buttons + profile selector chip.
//   • Inspector (right)     — selection breadcrumb / type / geometry / structure rationale.
//   • Status strip (bottom) — active-profile pip / selection breadcrumb / FPS readout.
//   • Tool rail (left)      — vertical glyph buttons for selection cycling and
//     (placeholder) alignment.
//
// All four are docked surfaces with cinematic slide-in animations driven by per-surface
// open-T fades. The fades are stepped each frame in main.cpp's Render() against the
// editor-mode flag; chrome renderers self-no-op when their open-T is zero so production
// code paths are untouched.
//
// extracted from main.cpp. Behavior-preserving move — every constant, every state global,
// every render function migrated verbatim. The DrawEditorPanel + DrawLabelChip primitives
// (shared with the overlay TU) move here as their primary owner; editor_overlay.cpp reaches
// them via #include "editor_chrome.h".
//
// What stays in main.cpp:
//   • Editor_DispatchMenuCmd  — app-level dispatcher (settings/snapshot/profile state).
//     Chrome publishes pill cmd codes; menu dispatch consumes them in main.cpp (called by
//     editor_input on toolbar pill clicks and right-click menu).
//   • RenderEditorChrome      — selection visualization (halo, brackets, handles, drag
//     preview). Despite the name, this is canvas overlay, not chrome.
//   • LayoutTypeStr           — general LayoutType→display helper, called from multiple
//     dump + overlay paths in addition to chrome. Stays in main.cpp; chrome reaches it
//     through editor_overlay.h.
//
// Threading: chrome renders on the UI thread alongside the rest of the editor pipeline. No
// synchronization required.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include "../scene_types.h"   // DisplayProfile
#include "editor_design_system.h"  // EditorSpacing — chrome geometry constants below


// ─── Chrome geometry — cross-file shell-reserve derivation ─────────────────
// Promoted to the header so editor_shell.h's reserve derivations can read them. Each
// constant remains the canonical owner of its surface's chrome-mount dimension; chrome.cpp
// consumes them at mount sites, editor_shell.h consumes them in reserve computations.
//
// Window-edge gaps live alongside their owning surface's dimension; the canvas-facing gap
// is the shared EditorSemantic::gapChromeToCanvas token. Together with the four reserve
// derivations, this expresses the canvas-facing consistency rule formally in code.
static constexpr float kInspectorRightGapPx    = EditorSpacing::s4;   // inspector → window right edge
static constexpr float kToolRailWidthPx        = 44.0f;               // rail glyph-button strip width
static constexpr float kToolRailLeftGapPx      = EditorSpacing::s4;   // rail → window left edge
static constexpr float kStatusStripHeightPx    = 28.0f;               // status strip outer height
static constexpr float kStatusStripBottomGapPx = EditorSpacing::s4;   // status strip → window bottom edge

// ─── Open-T animation timing (referenced from main.cpp Render() stepping) ──
// Time-to-full for each chrome surface's slide-in tween. The renderer-side
// Editor_StepFade(... timing ...) call sites in Render() read these so the
// fade cadence is owned alongside the surfaces it drives.
static constexpr float kInspectorOpenSec   = 0.22f;
static constexpr float kStatusStripOpenSec = 0.20f;
static constexpr float kToolbarOpenSec     = 0.22f;
static constexpr float kToolRailOpenSec    = 0.24f;

// ─── Open-T state (stepped in main.cpp Render() against g_editorMode) ─────
// Each chrome surface advances toward 1.0 in LayoutEdit and toward 0.0 in
// Runtime mode. Renderers self-no-op when their open-T settles at zero.
extern float g_inspectorOpenT;
extern float g_statusStripOpenT;
extern float g_toolbarOpenT;
extern float g_toolRailOpenT;

// ─── FPS smoothed sample (status strip readout) ────────────────────────────
// Sampled every 500 ms in main.cpp's Render() so the displayed number stays
// steady frame-to-frame. Zero by default — first real value lands within
// the first second of runtime.
extern double g_fpsLastSampleT;
extern int    g_fpsFrameCount;
extern float  g_fpsDisplay;

// ─── Toolbar interop types ─────────────────────────────────────────────────
// Placed these in editor_input.h with a FUTURE marker pointing here; brings them home
// alongside the renderer that publishes them.
//
// Top toolbar — pill click rects, published every frame by RenderToolbar for editor_input's
// WM_LBUTTONDOWN handler to consume. -1 in cmd means "unused slot"; profile-selector rect
// lives separately. bumped 8 → 12 to accommodate the menu bar (File / Edit / View / Help)
// between EDITOR/Draft and the toggle pills. Current occupancy: 5 toggles + 2 undo/redo
// icon buttons + 4 menu titles = 11; one slot of headroom kept for future toolbar additions
// before the next bump.
static constexpr int kToolbarMaxPills = 12;
struct ToolbarPillRect { D2D1_RECT_F r; int cmd; };
extern ToolbarPillRect g_toolbarPills[kToolbarMaxPills];
extern int             g_toolbarPillCount;
extern int             g_toolbarHoverPill;
extern int             g_toolbarHoverProfile;  // 0/1 — the profile selector chip
extern D2D1_RECT_F     g_toolbarProfileRect;

// status-strip Save button hit rect. Published by RenderStatusStrip every frame the strip
// is visible; consumed by editor_input.cpp's WM_LBUTTONDOWN and main.cpp's WM_NCHITTEST (so
// the click in the chrome strip routes to HTCLIENT instead of HTCAPTION drag). Empty rect
// (right <= left) means "no Save button this frame" — happens during the strip's open/close
// tween and when no profile is active.
extern D2D1_RECT_F     g_statusSaveBtnRect;

// ─── Tool rail interop types ───────────────────────────────────────────────
// Tool rail button command identifiers. Internal to the rail — they DON'T
// flow through Editor_DispatchMenuCmd because they map to keybinds, not
// menu items. Cycle/clear are real; the alignment slots are visual-only
// placeholders for the future layout-tool surface.
enum ToolRailCmd {
    TRC_None = 0,
    TRC_Select,         // active marker (no-op click — already the mode)
    TRC_CyclePrev,      // ←  same as '['
    TRC_CycleNext,      // →  same as ']'
    TRC_ClearSelection, // ○  same as '\\'
    TRC_AddZone,        // + same as Edit menu Add Zone (cmd 30)
    TRC_AddContainer,   // ▢ same as Edit menu Add Container (cmd 31)
    TRC_Delete,         // 🗑 same as Edit menu Delete + Delete key (cmd 32)
};

struct ToolRailButton {
    const wchar_t* glyph;          // legacy Unicode fallback — used only if the
                                   // SVG asset failed to load (cache miss).
    const wchar_t* iconBasename;   // Lucide SVG basename in
                                   // assets/icons/ (e.g. L"mouse-pointer.svg").
                                   // Rasterized white via the Step 4
                                   // currentColor substitution in
                                   // PreprocessSvgForD2D; state theming
                                   // (active / idle / hover / placeholder-dim)
                                   // rides DrawBitmap's opacity parameter.
                                   // nullptr = fall back to glyph (no SVG yet).
    ToolRailCmd    cmd;
    bool           isPlaceholder;
    bool           isSection;
    const wchar_t* tooltip;
};
struct ToolRailHit { D2D1_RECT_F r; int slot; };  // slot indexes g_toolRailLayout

extern ToolRailButton g_toolRailLayout[];
extern const int      kToolRailButtonCount;
extern ToolRailHit    g_toolRailHits[];
extern int            g_toolRailHitCount;
extern int            g_toolRailHoverBtn;

// ─── Profile / menu cmd id base ────────────────────────────────────────────
// Right-click menu items and toolbar profile-pill clicks share the same
// cmd-id space. Profile entries begin at CMD_PROFILE_BASE; fixed actions
// (quit, snap, always-on-top, overlay, snapshot, etc.) occupy the lower
// range — see Editor_DispatchMenuCmd in main.cpp.
static constexpr int CMD_PROFILE_BASE = 100;

// ─── Shared editor-vocabulary drawing helpers ──────────────────────────────
// Rounded or square translucent panel with optional edge stroke. radius==0 renders as a
// rectangle (byte-identical to pre-helper sites). edge.a==0 skips the stroke pass.
// strokeWidth defaults to 1px; banners and error panels override.
//
// definition moved here from main.cpp; editor_overlay.cpp reaches it via #include
// "editor_chrome.h".
void DrawEditorPanel(const D2D1_RECT_F& r,
                     const D2D1_COLOR_F& fill,
                     const D2D1_COLOR_F& edge,
                     float radius      = 0.0f,
                     float strokeWidth = 1.0f);

// macOS-canon directional drop shadow for floating panels (context popup, profile chip
// dropdown, unsaved-changes modal). Call this BEFORE the panel's own draw + any scissor
// push, so the shadow renders outside the panel's clip and under the panel itself.
// `alphaMul` is the panel's tween-fade so the shadow appears/disappears with the panel.
void DrawFloatingPanelShadow(const D2D1_RECT_F& panel,
                             float radius,
                             float alphaMul);

// Small dark "chip" with a single line of text on top. The pattern surfaced
// in 5+ overlay sites (leaf labels, snapshot delta labels, snapshot header,
// drag-preview readout, footer legend) with three different surface forms;
// this is the canonical one. textInnerX / textInnerY offset the text inside
// the chip (defaults match the leaf-label pattern).
void DrawLabelChip(float x, float y, float w, float h,
                   const wchar_t* text, int textLen,
                   IDWriteTextFormat* fmt,
                   const D2D1_COLOR_F& panel,
                   const D2D1_COLOR_F& textCol,
                   float textInnerX = 4.0f,
                   float textInnerY = 1.0f);

// ─── Chrome rect geometry (shared between render + hit-test paths) ─────────
// Each function returns a zero-area rect when its surface's open-T is zero —
// callers can early-out on that. Geometry accounts for slide-in animation,
// banner dodge, and (where applicable) the active editor shell's reserves.
D2D1_RECT_F Editor_InspectorRect (float winW, float winH);
D2D1_RECT_F Editor_StatusStripRect(float winW, float winH);
D2D1_RECT_F Editor_ToolbarRect   (float winW, float winH);
D2D1_RECT_F Editor_ToolRailRect  (float winW, float winH);

// ─── Chrome hit-test helpers (called by editor_input on WM_LBUTTONDOWN) ────
// True iff the named chrome panel currently covers (px, py) in client-pixel
// space. Used to swallow clicks that would otherwise fall through to
// underlying debug rects. Returns false while the slide-in is < 50%.
bool Editor_PointInsideInspector(float winW, float winH, float px, float py);
bool Editor_PointInsideToolbar  (float winW, float winH, float px, float py);
bool Editor_PointInsideToolRail (float winW, float winH, float px, float py);

// ─── Chrome render entry points (called from main.cpp Render()) ────────────
// Pre-conditions: g_rt + g_dynBrush + the formats used by each surface are non-null. The
// renderer in main.cpp verifies. Each function self-no-ops when its surface's open-T is <
// ~0.001, so callers can issue the call unconditionally without paying a measurable cost
// during the off state. RenderInspectorPanel moved to editor_inspector.h.
// Editor_InspectorRect / Editor_PointInsideInspector stay above as chrome mount-point /
// hit-test helpers.
void RenderStatusStrip   (const DisplayProfile& p, float winW, float winH);
void RenderToolbar       (const DisplayProfile& p, float winW, float winH, float dt);
void RenderToolRail      (const DisplayProfile& p, float winW, float winH, float dt);

// ─── Shared tooltip primitive ──────────────────────────────────────────────
// Renders the dwell-tooltip panel + text at panelRect with the given fade (0..1). Same
// visual language across editor surfaces: translucent rounded panel (railPanel @ 0.92α),
// 1px railEdge stroke (@ 0.55α), inspectorValue text centered via g_fmtPillCenter. No-ops
// when fade < ~0.001.
//
// Caller owns: dwell state (when did the hover start), fade math (typically
// Editor_EaseOutCubic over (elapsed - kEditorTooltipDwellSec) / kEditorTooltipFadeSec,
// multiplied by the surface's master fade), and panel positioning. The rail anchors to the
// right of the hovered button; the inspector anchors below the hovered row. Width
// approximation lives in the caller (text-length × ~7 + 2×kEditorTooltipPadXPx); panel
// height is kEditorTooltipHeightPx.
//
// Extracted from RenderToolRail #6 when a second tooltip site (inspector font-row "not
// installed" hint) needed the same visual. The pre-extraction comment at the rail's tooltip
// block invited this: "If a second tooltip site appears later, refactor then."
void Editor_DrawTooltipPanel(const D2D1_RECT_F& panelRect,
                              const wchar_t* text, int textLen,
                              float fade);

// Shared tooltip timing + sizing. Editor-scoped (not rail-scoped) because
// every editor tooltip site shares them — drift between sites would read
// as inconsistent UX.
inline constexpr float kEditorTooltipDwellSec = 0.42f;  // hover dwell before showing
inline constexpr float kEditorTooltipFadeSec  = 0.10f;  // fade-in/out duration
inline constexpr float kEditorTooltipHeightPx = 22.0f;  // fixed panel height
inline constexpr float kEditorTooltipPadXPx   = 10.0f;  // inner horizontal padding

// ─── Tool-rail dispatch (called by editor_input on rail button click) ──────
// Mirrors the keyboard cycling behavior ('['/']'/' \\' → cycle prev / next /
// clear). Alignment placeholders log a single OutputDebugString line and
// no-op until the layout-tool surface lands. InvalidateRect on commit so
// the next frame picks up the selection change.
void Editor_DispatchRailCmd(HWND hwnd, ToolRailCmd cmd);
