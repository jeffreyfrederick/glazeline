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
// Phase 2a: the frame's gaps are all EditorSemantic::gapFrame (editor_shell.h). The status
// line is one control height tall (mockup 34).
static constexpr float kStatusStripHeightPx    = EditorSize::controlHeight;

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
extern bool  g_developerView;     // tool row "Developer view" switch
extern float g_statusStripOpenT;
extern float g_toolbarOpenT;
extern float g_toolRailOpenT;     // the tool row above the canvas (was the left tool rail)
extern float g_leftPanelOpenT;
static constexpr float kLeftPanelOpenSec = 0.24f;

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
// Phase 2a: the slots are shared by the top bar (4 menu titles, 3 mode segments, Undo,
// Redo, zoom, saved state) and the view toggles in the tool row (5).
static constexpr int kToolbarMaxPills = 24;
// Pill commands handled in editor_input before Editor_DispatchMenuCmd: the menu titles
// open their dropdowns, the zoom pill opens the zoom choices.
static constexpr int kToolbarCmdMenuFirst = 14;   // File; Edit, View, Help follow
static constexpr int kToolbarCmdMenuView  = 16;
static constexpr int kToolbarCmdMenuLast  = 17;
static constexpr int kToolbarCmdZoomMenu  = 18;
// Tool row "Developer view" toggle and its View menu item: shows engine detail.
static constexpr int kCmdDeveloperView    = 19;
// The top bar's mode switch: Design and Content (Data comes with phase 4).
static constexpr int kCmdModeDesign       = 20;
static constexpr int kCmdModeContent      = 21;
// Edit > Clear strip and the strip panel's Clear strip (22 is Content mode's Discard).
static constexpr int kCmdClearStrip       = 23;
struct ToolbarPillRect { D2D1_RECT_F r; int cmd; };
extern ToolbarPillRect g_toolbarPills[kToolbarMaxPills];
extern int             g_toolbarPillCount;
extern int             g_toolbarHoverPill;
extern int             g_toolbarHoverProfile;  // 0/1 — the profile selector chip
extern D2D1_RECT_F     g_toolbarProfileRect;

// ─── Tool row interop types ────────────────────────────────────────────────
// Phase 2a: the left tool rail became the labeled tool row above the canvas; the "tool
// rail" names are kept for the row. Commands DON'T flow through Editor_DispatchMenuCmd
// because they map to keybinds, not menu items. The left panel's Add buttons use the same
// commands.
enum ToolRailCmd {
    TRC_None = 0,
    TRC_Select,         // active marker (no-op click — already the mode)
    TRC_CyclePrev,      // ←  same as '['
    TRC_CycleNext,      // →  same as ']'
    TRC_ClearSelection, // ○  same as '\\'
    TRC_AddZone,        // + same as Edit menu Add Zone (cmd 30)
    TRC_AddContainer,   // ▢ same as Edit menu Add Container (cmd 31)
    TRC_Delete,         // 🗑 same as Edit menu Delete + Delete key (cmd 32)
    TRC_MoveBack,       // Move left (Move up in a Stacked container): one place earlier
    TRC_MoveForward,    // Move right (Move down): one place later
    TRC_Duplicate,      // Duplicate: a copy right after it
};

struct ToolRailButton {
    const wchar_t* label;          // the word on the pill
    const char*    labelU8;        // the same word in UTF-8, for Clay's measure
    ToolRailCmd    cmd;
    const wchar_t* tooltip;        // shown after a dwell: what it does and its key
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
D2D1_RECT_F Editor_ToolRailRect  (float winW, float winH);   // the tool row
D2D1_RECT_F Editor_LeftPanelRect (float winW, float winH);

// ─── Chrome hit-test helpers (called by editor_input on WM_LBUTTONDOWN) ────
// True iff the named chrome panel currently covers (px, py) in client-pixel
// space. Used to swallow clicks that would otherwise fall through to
// underlying debug rects. Returns false while the slide-in is < 50%.
bool Editor_PointInsideInspector(float winW, float winH, float px, float py);
bool Editor_PointInsideToolbar  (float winW, float winH, float px, float py);
bool Editor_PointInsideToolRail (float winW, float winH, float px, float py);
bool Editor_PointInsideLeftPanel(float winW, float winH, float px, float py);

// ─── Chrome render entry points (called from main.cpp Render()) ────────────
// Pre-conditions: g_rt + g_dynBrush + the formats used by each surface are non-null. The
// renderer in main.cpp verifies. Each function self-no-ops when its surface's open-T is <
// ~0.001, so callers can issue the call unconditionally without paying a measurable cost
// during the off state. RenderInspectorPanel moved to editor_inspector.h.
// Editor_InspectorRect / Editor_PointInsideInspector stay above as chrome mount-point /
// hit-test helpers.
void RenderStatusStrip   (const DisplayProfile& p, float winW, float winH);
void RenderToolbar       (const DisplayProfile& p, float winW, float winH, float dt);
// Drops the top bar's cached mark bitmap, the tag's and quick bar's kept text layouts and
// the soft shadow masks; called when the main render target goes away.
void Editor_Chrome_ReleaseDeviceResources();
void RenderToolRail      (const DisplayProfile& p, float winW, float winH, float dt);  // tool row
void RenderLeftPanel     (const DisplayProfile& p, float winW, float winH, float dt);
// The selected zone's tag: its name and size kind ("Headlines · Fill", "Alerts · 240 px"),
// or a widget's "Brand · widget",
// just outside its box on the canvas, in screen space. While a side of a zone, group, brand
// or clock is dragged it shows the size the drag would leave ("884 × 40") in the same place,
// never over the item. Lays the tag out; PaintSelectionTag draws it, after the quick bar, so
// the tag sits on top of the bar's shadow. The tag's text layout is kept until its text
// changes. redrawOnly: on a frame that redraws only that region (the retained chrome's
// strip frame), what cannot reach it is skipped; null draws it all.
void RenderSelectionTag  (const DisplayProfile& p);
void PaintSelectionTag   (const D2D1_RECT_F* redrawOnly);
// The selected zone's (or brand's, or clock's) frame on the canvas: a 1 px white line just
// outside its box plus a soft violet-white glow, in device pixels so the line stays one
// pixel at every zoom. canvasRect is in canvas units under the current canvas transform.
// The glow shows on all four sides, over neighbors too; the line stays exact.
void Editor_DrawSelectionFrame(const D2D1_RECT_F& canvasRect, float fade);
// The quick bar: a row of pills above the selected zone's tag with its most-used actions
// (Edit content, Overlay, Shadow, Type; Add zone, Add container for a container or the strip; a
// widget's own pills from the widget table, never Edit content). Screen space; call
// after RenderSelectionTag, which it sits beside, and before PaintSelectionTag. It starts
// level with the zone's left edge. Its layout (pill rects, label layouts) is kept until the
// pill set or what it sits beside changes. redrawOnly as for PaintSelectionTag: a bar that
// cannot reach that region is not drawn, but still takes input.
void RenderQuickBar      (const DisplayProfile& p, float dt, const D2D1_RECT_F* redrawOnly);
// The read-only banner: across the top of the canvas when the layout can't be edited
// (IsLayoutReadOnly), "This layout can't be edited or saved: its layout section can't be
// read (<why>). Fix the file by hand or start a new layout." Screen space; drawn after the
// quick bar. redrawOnly as for PaintSelectionTag.
void RenderReadOnlyBanner(const DisplayProfile& p, const D2D1_RECT_F* redrawOnly);
// Quick bar input (called by editor_input before any canvas hit). Inside: the point is
// over the bar this frame. SetHover returns true when the hovered pill changed. Click runs
// the pill's action and returns true when the point was over the bar.
// Empty containers' "Empty container" with Zone / Container buttons, and the empty strip's
// invitation below it (Zone, Container, Brand, Clock). Screen space; drawn before the
// selection tag. Its buttons take input through the quick bar's entry points below.
void RenderEmptyHints(const DisplayProfile& p, const D2D1_RECT_F* redrawOnly);
// While a zone or container is dragged: where it will land (picture 28). Screen space;
// drawn before the selection tag, which then names the landing container.
void RenderDropLanding(const DisplayProfile& p);
// Sides on the canvas (format 2 step 6). Editor_DrawSideChrome runs on the canvas (canvas
// transform set): each item's Space (its margin) in the Gaps fill, shown whenever Gaps is on
// or while its item is selected or hovered, brighter with an outline under the pointer; then
// the selected strip's handle (just outside it) and the selected brand's or clock's frame and
// side handle, with their drag ghosts. RenderSpaceBeforePop draws, in screen space, the
// popover a click on a band opens: "Space: left 24 px [Clear]".
void Editor_DrawSideChrome(const DisplayProfile& p, float selectEase, float handleZInv);
// A side's handle (picture 24): a white pill with a dark ring (it reads on white and on
// black items) along the middle of one side of `frame` (canvas units, canvas transform set),
// kEditorSideHandleLength by kEditorSideHandleThickness screen px, snapped to device pixels
// like the selection frame. Inside the frame, so it never covers a neighbor; just outside it
// with `outside` (the strip's). Shorter on a shorter side.
enum class ItemSide : uint8_t;
void Editor_DrawSideHandle(const D2D1_RECT_F& frame, ItemSide side, bool outside, float alpha);
void RenderSpaceBeforePop(const DisplayProfile& p);
// Input: hover (canvas point; true when what is hovered changed) and the leave; a click on
// the open popover (client point: its Clear clears that side's margin, one undo step; a
// click elsewhere closes it and returns false so the click goes on), checked before any
// canvas hit; a click on a band (canvas point) opens the popover, checked after the resize
// handles; Esc closes it.
bool Editor_SpaceBefore_OnMouseMove(const DisplayProfile& p, bool inInterior, float cx, float cy);
bool Editor_SpaceBefore_ClearHover();
bool Editor_SpaceBefore_OnPopClick(HWND hwnd, POINT pt);
// Whether a Space band that shows is under a canvas point (it wins over handles).
bool Editor_SpaceBefore_BandAt(const DisplayProfile& p, float cx, float cy);
bool Editor_SpaceBefore_OnBandClick(HWND hwnd, float cx, float cy);
bool Editor_SpaceBefore_OnKeyDown(HWND hwnd, WPARAM key);
bool Editor_SpaceBefore_PopOpen();
bool Editor_QuickBar_Inside     (float px, float py);
bool Editor_QuickBar_SetHover   (float px, float py);
bool Editor_QuickBar_HandleClick(HWND hwnd, float px, float py);
// A zone's name on screen (tag, zone list): a plain lowercase word gets a capital
// ("headlines" -> "Headlines"); any other id is shown as written. Display only.
std::wstring Editor_ZonePlainName(const std::wstring& zoneId);
// A container's direction on screen: "Across" (LayoutType::Row) or "Stacked" (Column).
const wchar_t* Editor_DirectionName(LayoutType t);

// ─── Left panel interaction (called by editor_input) ───────────────────────
// Hover: returns true when the hovered item changed (caller repaints). Click: selects a
// zone row or runs an Add button; returns true when it handled the click.
bool Editor_LeftPanel_SetHover(float px, float py);
void Editor_LeftPanel_ClearHover();
bool Editor_LeftPanel_HandleClick(HWND hwnd, float px, float py);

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
