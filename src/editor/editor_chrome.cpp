// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor chrome implementation.
//
// Owns the four docked editor surfaces (toolbar / status strip / tool rail / inspector) and
// the shared DrawEditorPanel / DrawLabelChip primitives.
//
// See editor_chrome.h for the public surface and the slice-7 ownership boundary.
// Behavior-preserving move from main.cpp — every render function, every constant, every
// storage global lifted verbatim.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "../markup/markup_compile.h"   // ContentProblem
#include "editor_chrome.h"
#include "editor_content_mode.h"
#include "editor_content_panel.h"   // Editor_ContentMode_IsActive (mode switch)

#include <algorithm>
#include <cmath>
#include <cstdio>     // swprintf_s
#include <cwchar>
#include <map>
#include <wincodec.h>  // the top bar's mark: icon to D2D bitmap
#include <wrl/client.h>
#include <string>
#include <string_view>

#include "../res/resource.h"   // IDI_GLAZELINE_MARK
#include "editor_theme.h"      // EditorTheme, g_editorTheme
#include "editor_design_system.h"  // migration: EditorSize / EditorSemantic / EditorSpacing / EditorRadius tokens
#include "editor_pill.h"       // PillButton primitive + Editor_FillPillGradient
#include "editor_surface.h"    // Editor_DrawGlass — glass panels (toolbar, status, rail, tooltip)
#include "editor_shell.h"      // EditorShell, Editor_ResolveShell, g_editorMode
#include "editor_viewport.h"   // g_editorUserZoom — the top bar's zoom pill
#include "editor_controls.h"   // Editor_DrawSegmentWell — the mode switch
#include "../chrome/editor_clay.h"  // Clay layout for the top bar and tool row
#include "editor_constants.h"  // Editor_StepFade, Editor_EaseOutCubic
#include "editor_input.h"      // g_editorSelectIdx, g_editorHoverIdx,
                               // g_editorSelectT, Editor_ActiveProfileMut,
                               // g_activeProfileIdx
#include "editor_persist.h"     // Persist_DirtyCount,
#include "editor_undo.h"       // Editor_Undo_CanUndo / CanRedo
#include "editor_inspector.h"  // Editor_InspectorTrace — status-note test trace;
                               // Editor_Inspector_RevealSection — quick bar
#include "editor_widgets.h"    // the widget table: tag, quick bar pills, Delete
#include "editor_structure.h"  // Editor_Structure_StripIsEmpty
#include "editor_popup.h"      // the empty container's "+" choices
#include "editor_overlay.h"    // g_lastBannerBottomY, kEditorBannerPadV,
                               // g_dynBrush, g_fmtDebug, g_animTime,
                               // g_debugOverlay, g_snapshotShow,
                               // g_snapshotPinned, LayoutTypeStr
#include "../render/render_brushes.h"  // MakeAlphaRampBrush for pill / icon gradients
#include "../render/render_d2d.h"  // canonical extern site for g_rt + g_fmtInspectorHead /
                                    // g_fmtInspectorVal / g_fmtPillCenter /
                                    // g_fmtGlyphCenter
#include "../render/render_assets.h"  // g_assetBitmaps for
                                       // Lucide SVG rail / chevron lookups
                                       // (pre-warmed in InitD2D). Render-thread
                                       // only — no lock needed for lookup.

// ============================================================================
// Inspector — right-docked translucent control surface.
// ============================================================================
//
// The inspector surfaces information about the currently-selected layout rect: path in the
// tree, type, geometry, sizing semantics, and the compile-time rationale string. Pure
// read-only — editing happens through the existing resize handles.
//
// Rendering: separate function called from Render() between the overlay and the editor
// chrome — inspector sits ABOVE outlines/labels/banner so it's always a readable surface,
// but BELOW editor handles + drag preview so resize interactions can extend visually onto
// the inspector's neighborhood without disappearing behind it.
//
// Hit-testing: clicks inside the inspector rect are consumed by editor_input so a user
// can't accidentally select an underlying debug rect through it.
//
// panel BODY (RenderInspectorPanel + section bodies + content-pad/row/header geometry)
// lives in editor_inspector.{h,cpp}. The mount-point geometry constants below participate
// in the editor shell's reserve computation and stay here as chrome layout decisions. width
// migrated 300 → 304 (8×38 grid). inspector width promoted to EditorSize::inspectorWidth in
// editor_design_system.h so editor_shell.h's right-reserve derivation can read it
// cross-file. Local alias preserves the surface-specific name. Its place in the window
// comes from the editor frame (editor_shell.h).
static constexpr float kInspectorWidthPx         = EditorSize::inspectorWidth;
static constexpr float kInspectorTopGapPx        = EditorSpacing::s4;
static constexpr float kInspectorBottomReservePx = EditorSpacing::s24;   // footer-legend reserve

// Editor open / inspector open progress. 0..1, stepped per-frame in
// main.cpp's Render() against g_editorMode. Inspector survives a brief
// moment after editor exit so the slide-out animates rather than snapping.
float g_inspectorOpenT = 0.0f;
// Developer view (tool row switch): engine detail in the editor — ids, layout notes, kind
// badges, inner size, canvas tab detail. Off by default.
bool  g_developerView = false;

// ============================================================================
// Status strip — bottom-docked glass strip with state breadcrumb + FPS.
// ============================================================================
//
// Replaces the legacy footer legend (which keeps its current behavior when editor mode is
// OFF) with a calm state surface: active profile, selection breadcrumb, FPS. Slides in/out
// alongside the inspector.
static constexpr float kStatusStripLeftPadPx    = 16.0f;
static constexpr float kStatusStripRightPadPx   = 16.0f;

// status strip Save = primary button when dirty. Canonicalized 3.4 p1 to
// th.primaryFill / th.primaryText (was file-local kStatusPrimaryFill / kStatusPrimaryText,
// byte-identical to editor_modal.cpp's kModalPrimaryFill/Text — both twins consolidated to
// the shared theme pair).
float g_statusStripOpenT = 0.0f;

// Smoothed FPS reading. Sampled every 500ms in main.cpp's Render() so the
// number doesn't dance frame-to-frame. Zero by default — first real value
// lands within the first second of runtime.
double g_fpsLastSampleT = 0.0;
int    g_fpsFrameCount  = 0;
float  g_fpsDisplay     = 0.0f;

// ============================================================================
// Top bar — the frame's top panel (phase 2a).
// ============================================================================
//
// Left to right (GLAZELINE_REDESIGN.md section 4): logo and name; the layout picker; File,
// Edit, View, Help; the mode switch, centered; Undo, Redo, zoom, and the saved state.
// Every control dispatches through the existing command ids, so the menus, the right-click
// menu and the top bar share one implementation. Geometry comes from Clay; text is measured
// with DirectWrite through Clay's measure callback.
static constexpr float kToolbarHoverFadeSec   = 0.10f;     // animation timing (strictness-rule exception)
float g_toolbarOpenT = 0.0f;
// Per-button hover indices into the pills laid out this frame. -1 = no hover.
// Index spaces are separate for pills vs the profile selector to keep their
// hover/click logic disjoint.
int          g_toolbarHoverPill = -1;
int          g_toolbarHoverProfile = 0;  // 0/1 (the layout picker)
// Per-pill smoothed hover-T (independent fade-in/out per pill). Indexed by the pill's slot
// in this frame's layout. Stepped each frame against (hover == idx ? 1.0 : 0.0).
static float g_toolbarPillHoverT[kToolbarMaxPills] = {};
static float g_toolbarProfileHoverT = 0.0f;

// Pill click hit-test rects, published by RenderToolbar and the tool row for the WndProc
// to consume on WM_LBUTTONDOWN. Re-populated every frame.
ToolbarPillRect g_toolbarPills[kToolbarMaxPills] = {};
int             g_toolbarPillCount = 0;
D2D1_RECT_F     g_toolbarProfileRect = {0, 0, 0, 0};

// ============================================================================
// Tool row — labeled tools above the canvas (phase 2a; was the left tool rail).
// ============================================================================
//
// Left: the tools (Select, Previous, Next, Delete). Right: the view toggles (Labels,
// Grid, Gaps, Developer view), which moved here from the top bar. Snapshot and Diff are
// developer tools in the View menu, shown only while Developer view is on.
static constexpr float kToolRailHoverFadeSec  = 0.10f;
static constexpr int   kToolRailMaxButtons    = 12;
float g_toolRailOpenT = 0.0f;
int   g_toolRailHoverBtn = -1;
static float g_toolRailBtnHoverT[kToolRailMaxButtons] = {};

ToolRailButton g_toolRailLayout[] = {
    // [ and ] still step the selection through the zones; they no longer have buttons.
    { L"Select",     "Select",     TRC_Select,      L"Select zones on the canvas"              },
    { L"Move left",  "Move left",  TRC_MoveBack,    L"Move one place left in its container"  },
    { L"Move right", "Move right", TRC_MoveForward, L"Move one place right in its container" },
    { L"Duplicate",  "Duplicate",  TRC_Duplicate,   L"Add a copy right after it"               },
    { L"Delete",     "Delete",     TRC_Delete,      L"Delete the selection  Del"               },
};
// In a Stacked container the move tools say up and down instead (same commands).
static const ToolRailButton kMoveUpButton   = { L"Move up",   "Move up",   TRC_MoveBack,
                                                L"Move one place up in its container"   };
static const ToolRailButton kMoveDownButton = { L"Move down", "Move down", TRC_MoveForward,
                                                L"Move one place down in its container" };
// The button as the tool row shows it this frame.
static const ToolRailButton& ToolRailShown(int i, bool vertical)
{
    const ToolRailButton& b = g_toolRailLayout[i];
    if (vertical && b.cmd == TRC_MoveBack)    return kMoveUpButton;
    if (vertical && b.cmd == TRC_MoveForward) return kMoveDownButton;
    return b;
}
const int kToolRailButtonCount =
    (int)(sizeof(g_toolRailLayout) / sizeof(g_toolRailLayout[0]));
static_assert((int)(sizeof(g_toolRailLayout) / sizeof(g_toolRailLayout[0]))
              <= kToolRailMaxButtons,
              "tool row layout exceeds max button slots");

ToolRailHit g_toolRailHits[kToolRailMaxButtons] = {};
int         g_toolRailHitCount = 0;

// ─── Tool row tooltips ─────────────────────────────────────────
// After the cursor dwells on a tool for kEditorTooltipDwellSec, a small panel fades in
// below it with the tool's tooltip. Dwell timing is anchored to g_animTime; each hover
// change snaps the fade to 0 so a tooltip never carries over to the next tool.
static constexpr float  kEditorTooltipRadius     = EditorRadius::lg;   // small floating glass panel
static int    g_toolRailTooltipBtn   = -1;     // which button started the dwell timer
static double g_toolRailTooltipDwell = 0.0;    // g_animTime when hover began
static float  g_toolRailTooltipT     = 0.0f;   // eased fade-in/out (0..1)

// Left panel open progress (phase 2a), stepped in main.cpp's Render().
float g_leftPanelOpenT = 0.0f;

// Shared tooltip primitive — see editor_chrome.h for the contract. Same
// visual language across all editor surfaces; callers own positioning and
// the dwell/fade math.
void Editor_DrawTooltipPanel(const D2D1_RECT_F& panelRect,
                              const wchar_t* text, int textLen,
                              float fade)
{
    if (fade <= 0.001f || !text || textLen <= 0) return;
    if (!g_rt || !g_dynBrush || !g_fmtPillCenter) return;
    // A tooltip can lie over the strip; while one shows, every frame redraws everything.
    Editor_ChromeDirty();
    const EditorTheme& th = *g_editorTheme;
    auto withAlpha = [](D2D1_COLOR_F c, float k) { c.a *= k; return c; };
    // Glass style: a small floating glass panel.
    Editor_DrawFloatingGlass(panelRect, kEditorTooltipRadius, th.surfacePanel, th.chromeWindowBg, fade);
    g_dynBrush->SetColor(withAlpha(th.inspectorValue, fade));
    g_rt->DrawTextW(text, (UINT32)textLen, g_fmtPillCenter, panelRect, g_dynBrush);
}

// ============================================================================
// Shared editor-vocabulary drawing helpers.
// ============================================================================
//
// All helpers assume g_rt + g_dynBrush are non-null — callers verified this
// in the parent render functions. The dynamic brush is mutated freely; every
// helper resets it to the color it actually uses before drawing.

// Popup and submenu drop shadow: one smooth blur (Editor_DrawShadow), moved a little down and
// right. It keeps the look of the four rings it replaced (out to 9 px, alphas .35, .20, .10,
// .04, together 1 - .65 x .80 x .90 x .96 = about 55% dark under the panel): the same offset
// and strength, fading out over the rings' reach plus one ring step.
namespace {
constexpr float kPanelShadowOffsetX = 2.0f;
constexpr float kPanelShadowOffsetY = 8.0f;
constexpr float kPanelShadowBlur    = 12.0f;
constexpr float kPanelShadowAlpha   = 0.55f;
}  // namespace

void DrawFloatingPanelShadow(const D2D1_RECT_F& panel,
                             float radius,
                             float alphaMul)
{
    if (!g_rt || !g_dynBrush) return;
    if (alphaMul <= 0.0f) return;
    const D2D1_RECT_F moved = { panel.left + kPanelShadowOffsetX, panel.top,
                                panel.right + kPanelShadowOffsetX, panel.bottom };
    Editor_DrawShadow(moved, radius, { kPanelShadowOffsetY, kPanelShadowBlur, kPanelShadowAlpha },
                      alphaMul);
}

void DrawEditorPanel(const D2D1_RECT_F& r,
                     const D2D1_COLOR_F& fill,
                     const D2D1_COLOR_F& edge,
                     float radius,
                     float strokeWidth)
{
    if (radius > 0.0f) {
        D2D1_ROUNDED_RECT rr = {r, radius, radius};
        g_dynBrush->SetColor(fill);
        g_rt->FillRoundedRectangle(rr, g_dynBrush);
        if (edge.a > 0.0f) {
            g_dynBrush->SetColor(edge);
            g_rt->DrawRoundedRectangle(rr, g_dynBrush, strokeWidth);
        }
    } else {
        g_dynBrush->SetColor(fill);
        g_rt->FillRectangle(r, g_dynBrush);
        if (edge.a > 0.0f) {
            g_dynBrush->SetColor(edge);
            g_rt->DrawRectangle(r, g_dynBrush, strokeWidth);
        }
    }
}

// FillPillGradient extracted to editor_pill.cpp as Editor_FillPillGradient (public via
// editor_pill.h). The menu bar container fill (the only remaining non-pill consumer in this
// TU) calls the public helper directly; the four pill paint sites consume it indirectly
// through Editor_PillButton_DrawBackground.


void DrawLabelChip(float x, float y, float w, float h,
                   const wchar_t* text, int textLen,
                   IDWriteTextFormat* fmt,
                   const D2D1_COLOR_F& panel,
                   const D2D1_COLOR_F& textCol,
                   float textInnerX,
                   float textInnerY)
{
    const D2D1_RECT_F r = {x, y, x + w, y + h};
    g_dynBrush->SetColor(panel);
    g_rt->FillRectangle(r, g_dynBrush);
    g_dynBrush->SetColor(textCol);
    g_rt->DrawTextW(text, (UINT32)textLen, fmt,
                    D2D1_RECT_F{x + textInnerX, y + textInnerY, x + w, y + h},
                    g_dynBrush);
}

// ============================================================================
// Inspector.
// ============================================================================

// Compute the inspector panel's outer rect in window-pixel space, accounting
// for slide-in animation, banner dodge, and footer reserve. Returns a zero-
// area rect when g_inspectorOpenT == 0 — caller can early-out on that.
// Shared between renderer and hit-test so the click-consumption math sees
// the exact same rect the user sees on screen.
//
// 28.1c: when the editor shell is active, the inspector docks INSIDE the
// shell's right strip (between toolbar bottom and status top). When the
// shell is inactive (runtime mode), the panel falls back to the legacy
// full-height docking against the window's right edge.
D2D1_RECT_F Editor_InspectorRect(float winW, float winH)
{
    if (g_inspectorOpenT <= 0.0f) return {0, 0, 0, 0};
    const float t = Editor_EaseOutCubic(g_inspectorOpenT);
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    if (shell.active) {
        // Phase 2a: the inspector is the frame's right column, top bar to window bottom.
        // Slide-in: at t = 0 the panel sits just past the window's right edge.
        D2D1_RECT_F r = shell.inspectorSlot;
        const float slide = (1.0f - t) * (winW - r.left);
        r.left  += slide;
        r.right += slide;
        return r;
    }
    // Runtime mode: the legacy full-height docking against the window's right edge, for the
    // few paths that still probe it while the panel slides out.
    const float panelW = kInspectorWidthPx;
    const float dockedRight = winW - EditorSemantic::gapFrame;
    const float offRight    = winW + kInspectorWidthPx;     // fully off
    const float right = offRight + (dockedRight - offRight) * t;
    const float left  = right - panelW;
    const float top    = (g_lastBannerBottomY > 0.0f)
                           ? std::min(winH * 0.6f,
                                      g_lastBannerBottomY + kEditorBannerPadV)
                           : kInspectorTopGapPx;
    const float bottom = std::max(top + 40.0f, winH - kInspectorBottomReservePx);
    return {left, top, right, bottom};
}

// True iff the inspector panel currently covers the given client-pixel point.
// Used by WM_LBUTTONDOWN to swallow clicks that would otherwise fall through
// to underlying debug rects. Reads the same g_inspectorOpenT the renderer
// uses, so what you click is exactly what you see.
bool Editor_PointInsideInspector(float winW, float winH, float px, float py)
{
    if (g_inspectorOpenT <= 0.5f) return false;  // fade-in not far enough to block
    const D2D1_RECT_F r = Editor_InspectorRect(winW, winH);
    return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
}

// ============================================================================
// Status strip.
// ============================================================================

// Compute the status line's outer rect: the bottom of the frame's middle column (phase 2a),
// slid up from below the window while it opens. Zero-area outside editor mode.
D2D1_RECT_F Editor_StatusStripRect(float winW, float winH)
{
    if (g_statusStripOpenT <= 0.0f) return {0, 0, 0, 0};
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    if (!shell.active) return {0, 0, 0, 0};
    const float t = Editor_EaseOutCubic(g_statusStripOpenT);
    D2D1_RECT_F r = shell.statusSlot;
    const float slide = (1.0f - t) * (winH - r.top);
    r.top    += slide;
    r.bottom += slide;
    return r;
}

// Bottom status strip: profile pip + name / selection breadcrumb / FPS. Drawn AFTER the
// inspector so the strip never visually overlaps the right-docked panel. stripped of
// compile-status chips — the overlay banner system is the single channel for layout errors.
void RenderStatusStrip(const DisplayProfile& p, float winW, float winH)
{
    if (!g_rt || !g_dynBrush || !g_fmtDebug ||
        !g_fmtInspectorHead || !g_fmtInspectorVal) return;
    if (g_statusStripOpenT <= 0.001f) return;

    const D2D1_RECT_F outer = Editor_StatusStripRect(winW, winH);
    if (outer.right - outer.left < 40.0f) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(g_statusStripOpenT);

    auto alpha = [&](D2D1_COLOR_F c, float k) {
        c.a *= k; return c;
    };

    // Glass panel, pill-shaped like the mockups' status line. The glass recipe's own edge
    // and top light replace the old 1px top hairline.
    Editor_DrawGlass(outer, Editor_PillRadius(outer), th.surfaceChrome, fade);

    // ── Layout cursor ──────────────────────────────────────────────────────
    float cx = outer.left + kStatusStripLeftPadPx;
    const float cy = outer.top;
    const float ch = kStatusStripHeightPx;

    // One word of the line, measured by DirectWrite; the cursor moves past it and the one
    // gap every segment shares.
    const auto drawWord = [&](std::wstring_view t, const D2D1_COLOR_F& c) {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> lay;
        if (!g_dw || FAILED(g_dw->CreateTextLayout(t.data(), (UINT32)t.size(), g_fmtInspectorVal,
                                                   outer.right - cx, ch, &lay))) return;
        lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TEXT_METRICS m{};
        lay->GetMetrics(&m);
        g_dynBrush->SetColor(c);
        g_rt->DrawTextLayout({ cx, cy }, lay.Get(), g_dynBrush);
        cx += m.widthIncludingTrailingWhitespace + EditorSpacing::s8;
    };

    // One step of a path, for both modes: a "›" in the label color, then the segment in
    // the value color. Returns false once the line is too full to add more.
    const auto drawPathStep = [&](std::wstring_view seg) {
        if (cx >= outer.right - EditorSpacing::s48) return false;
        drawWord(L"›", alpha(th.statusLabel, fade));
        drawWord(seg, alpha(th.statusValue, fade));
        return true;
    };

    // ── Profile pip + name ─────────────────────────────────────────────────
    {
        // ● pip in the selection accent color signals "you are here" — same color used for
        // the inspector accent so the two surfaces share a single "active state" color
        // across the editor. when the active profile is dirty, swap the accent color for
        // the dirty-pip color and append a " *" suffix (document-app convention) to the
        // profile name. The toolbar's aggregate Draft tag tells the user "there are unsaved
        // changes somewhere"; this strip-level signal tells them "specifically, this
        // profile."
        const bool activeDirty = Persist_IsProfileDirty(g_activeProfileIdx);
        const D2D1_COLOR_F& pipCol = activeDirty ? th.dirtyPip
                                                 : th.inspectorAccent;
        g_dynBrush->SetColor(alpha(pipCol, fade));
        g_rt->DrawTextW(L"●", 1, g_fmtInspectorVal,
                        D2D1_RECT_F{cx, cy, cx + 12.0f, cy + ch},
                        g_dynBrush);
        cx += 14.0f;
        std::wstring nameWithMark = p.name;
        if (activeDirty) nameWithMark += L" *";
        drawWord(nameWithMark, alpha(th.statusValue, fade));
    }

    // ── Selection breadcrumb ───────────────────────────────────────────────
    // Walk parentIdx chain root→leaf so the strip shows the full path
    // (matches the inspector PATH section). Segment format mirrors the
    // inspector: Grid containers carry their cell dims, other containers
    // show their layout type, leaves show zoneId.
    // Content mode: the zone, slide and item being edited, in words.
    if (Editor_ContentMode_IsActive()) {
        const std::vector<std::wstring> path = Editor_ContentPanel_Breadcrumb();
        if (Editor_InspectorTraceEnabled()) {   // test trace, when the path changes
            static std::wstring s_lastPath;
            std::wstring joined;
            for (const auto& seg : path) joined += (joined.empty() ? L"" : L" > ") + seg;
            if (joined != s_lastPath) {
                s_lastPath = joined;
                Editor_InspectorTrace((L"[editor] status-path \"" + joined + L"\"\n").c_str());
            }
        }
        for (const std::wstring& seg : path) {
            if (!drawPathStep(seg)) break;
        }
    }
    else if (g_editorSelectIdx >= 0 &&
        g_editorSelectIdx < (int)p.debugRects.size())
    {
        constexpr int kPathMax = kMaxLayoutDepth + 1;
        wchar_t segBuf[kPathMax][64];
        int segCount = 0;
        for (int idx = g_editorSelectIdx;
             idx >= 0 && segCount < kPathMax;)
        {
            const auto& d = p.debugRects[(size_t)idx];
            wchar_t* b = segBuf[segCount];
            if (d.isContainer) {
                if (d.type == LayoutType::Grid) {
                    _snwprintf_s(b, 64, _TRUNCATE, L"%ls(%d×%d)",
                               LayoutTypeStr(d.type), d.columns, d.rows);
                } else if (d.parentIdx < 0) {
                    _snwprintf_s(b, 64, _TRUNCATE, L"Strip");
                } else {
                    _snwprintf_s(b, 64, _TRUNCATE, L"Container · %ls", Editor_DirectionName(d.type));
                }
            } else {
                _snwprintf_s(b, 64, _TRUNCATE, L"%ls",
                           d.zoneId.empty() ? L"?" : d.zoneId.c_str());
            }
            ++segCount;
            idx = d.parentIdx;
        }
        // Root first, drawn the same way as Content mode's path.
        for (int i = segCount - 1; i >= 0; --i) {
            if (!drawPathStep(segBuf[i])) break;
        }
    }

    // ── Content problem ─────────────────────────────────────────────────────
    // Whatever is wrong with content.gzl, in the space before the Save button.
    {
        constexpr float kRightClusterW = 240.0f;   // Save + fps
        static std::wstring s_problem;             // refreshed twice a second
        static double s_nextPoll = 0.0;
        // A little under the editor's half-second tick, so every tick frame re-checks even
        // when an input frame polled just before it.
        constexpr double kProblemPollSec = 0.45;
        if (g_animTime >= s_nextPoll) { s_problem = ContentProblem(); s_nextPoll = g_animTime + kProblemPollSec; }
        const float right = outer.right - kRightClusterW;
        // A layout whose file asks for more room than there is. Rows and columns keep every
        // Fixed size and the end is cut off at the container's edge, the brand, the clock or
        // the strip's end (CompileLinear); a cross size is cut to its cell or row
        // (ApplyCrossAxis). A Fill zone left with nothing has no room. Either way the screen
        // and the file disagree, so say so in plain words; content problems come first. The
        // note names the zone that loses the most ("alerts is cut off by 40 px."), how many
        // others, then a Fill zone with no room ("main has no room.").
        static std::wstring s_sizeNote;
        // First, what an Add just did to the strip itself (until the next change), the answer
        // to the click; then content problems.
        const wchar_t* note = Editor_DragRefusalText();   // a drag that can't land: why
        if (!note) note = Editor_Widget_StripNote(p);
        if (!note && !s_problem.empty()) note = s_problem.c_str();
        // First the strip itself: the brand and clock wider than it leave the layout no
        // room at all, so that is the one thing to say. A warning, not a failure.
        static wchar_t s_stripNote[128];
        constexpr float kStripOverPx = 0.5f;   // under half a pixel is rounding
        if (!note && p.widgets.valid && p.widgets.needW > p.widgets.stripW + kStripOverPx) {
            LayoutCompile::DescribeStripOverflow(p, p.widgets.needW, p.widgets.stripW,
                                                 s_stripNote, _countof(s_stripNote));
            note = s_stripNote;
        }
        if (!note) {
            bool flagged = false;
            for (const auto& w : p.layout.warnings) {
                if (w.find(L"no leftover space") != std::wstring::npos ||
                    w.find(L"cut off") != std::wstring::npos ||
                    w.find(L"exceeds available") != std::wstring::npos) { flagged = true; break; }
            }
            if (flagged) {
                constexpr float kOverPx = 0.5f;   // under half a pixel is rounding, not a squeeze
                std::wstring first, firstNoRoom;
                int count = 0, cutCount = 0, noRoomCount = 0;
                float worst = 0.0f;   // name the zone most over its room
                for (const auto& d : p.debugRects) {
                    const LayoutChild* c = d.editChild;
                    if (!c || !d.editParent) continue;
                    const LayoutType pt = d.editParent->type;
                    // The room a row child has ends at its row's inner right edge; a column
                    // child's at its column's inner bottom edge.
                    float rowRight = 0.0f, colBottom = 0.0f;
                    if (d.parentIdx >= 0 && d.parentIdx < (int)p.debugRects.size()) {
                        const LayoutDebugRect& par = p.debugRects[(size_t)d.parentIdx];
                        rowRight  = par.innerX + par.innerW;
                        colBottom = par.innerY + par.innerH;
                    }
                    // A Fill zone that got nothing along its container's axis.
                    if (MainIsFill(*c, pt) &&
                        ((pt == LayoutType::Row    && d.outerW <= kOverPx) ||
                         (pt == LayoutType::Column && d.outerH <= kOverPx))) {
                        if (noRoomCount++ == 0)
                            firstNoRoom = Editor_ZonePlainName(
                                d.isContainer ? std::wstring(L"A group") : d.zoneId);
                        continue;
                    }
                    float want = 0.0f, got = 0.0f; const wchar_t* dim = L"wide";
                    bool cut = false;
                    if (pt == LayoutType::Row && MainIsFixed(*c, pt) &&
                        d.outerX + d.outerW > rowRight + kOverPx) {
                        // Fixed width kept; how much of it runs past the row's end.
                        cut  = true;
                        want = d.outerW;
                        got  = std::max(0.0f, rowRight - d.outerX);
                    } else if (pt == LayoutType::Column && MainIsFixed(*c, pt) &&
                               d.outerY + d.outerH > colBottom + kOverPx) {
                        // Fixed height kept; how much of it runs past the column's end.
                        cut  = true;
                        want = d.outerH;
                        got  = std::max(0.0f, colBottom - d.outerY);
                    } else if (CrossWidthFixed(*c, pt) && c->w.value > d.outerW + kOverPx) {
                        want = c->w.value; got = d.outerW;
                    } else if (CrossHeightFixed(*c, pt) && c->h.value > d.outerH + kOverPx) {
                        want = c->h.value; got = d.outerH; dim = L"tall";
                    } else {
                        continue;
                    }
                    ++count;
                    if (cut) ++cutCount;
                    if (want - got > worst) {
                        worst = want - got;
                        const std::wstring name = Editor_ZonePlainName(
                            d.isContainer ? std::wstring(L"A group") : d.zoneId);
                        wchar_t b[200];
                        if (cut)
                            swprintf_s(b, L"%ls is cut off by %.0f px.", name.c_str(), want - got);
                        else
                            swprintf_s(b, L"%ls is saved at %.0f px %ls but has room for %.0f px, so it is shrunk to fit.",
                                       name.c_str(), want, dim, got);
                        first = b;
                    }
                }
                if (count == 0 && noRoomCount == 0) {
                    s_sizeNote = L"Some sizes in this layout are bigger than their space.";
                } else if (count == 0) {
                    s_sizeNote.clear();
                } else {
                    s_sizeNote = first;
                    if (count > 1) {
                        // All cut off, all shrunk, or a mix.
                        const bool allCut    = cutCount == count;
                        const bool noneCut   = cutCount == 0;
                        const wchar_t* verb1 = allCut ? L"is cut off too" : noneCut ? L"is shrunk too"
                                                                                    : L"does not fit either";
                        const wchar_t* verbN = allCut ? L"are cut off too" : noneCut ? L"are shrunk too"
                                                                                     : L"do not fit either";
                        wchar_t more[80];
                        if (count == 2) swprintf_s(more, L" 1 more zone %ls.", verb1);
                        else            swprintf_s(more, L" %d more zones %ls.", count - 1, verbN);
                        s_sizeNote += more;
                    }
                }
                if (noRoomCount > 0) {
                    wchar_t nr[160];
                    if (noRoomCount == 1)
                        swprintf_s(nr, L"%ls has no room.", firstNoRoom.c_str());
                    else if (noRoomCount == 2)
                        swprintf_s(nr, L"%ls and 1 more zone have no room.", firstNoRoom.c_str());
                    else
                        swprintf_s(nr, L"%ls and %d more zones have no room.", firstNoRoom.c_str(), noRoomCount - 1);
                    if (!s_sizeNote.empty()) s_sizeNote += L" ";
                    s_sizeNote += nr;
                }
                note = s_sizeNote.c_str();
            }
        }
        // Then anything under the minimum (LayoutCompile::kMinItemPx) on either axis, in the
        // compiled strip: the strip itself, a widget, a container or a zone. The compiler
        // lays a file out as written, so the note is the only sign. "headlines is under the
        // 24 px minimum." / "... and 2 more are under ...".
        static std::wstring s_minNote;
        if (!note) {
            int under = 0;
            const LayoutDebugRect* firstUnder = nullptr;
            for (const LayoutDebugRect& d : p.stripRects) {
                if (d.outerW >= LayoutCompile::kMinItemPx && d.outerH >= LayoutCompile::kMinItemPx) continue;
                if (under++ == 0) firstUnder = &d;
            }
            if (firstUnder) {
                const LayoutDebugRect& d = *firstUnder;
                const std::wstring name =
                    d.widget == StripWidget::Brand ? std::wstring(L"The brand") :
                    d.widget == StripWidget::Clock ? std::wstring(L"The clock") :
                    d.parentIdx < 0               ? std::wstring(L"The strip") :
                    d.isContainer                 ? std::wstring(L"A container") :
                                                    Editor_ZonePlainName(d.zoneId);
                wchar_t b[200];
                if (under == 1)
                    swprintf_s(b, L"%ls is under the %.0f px minimum.", name.c_str(), LayoutCompile::kMinItemPx);
                else if (under == 2)
                    swprintf_s(b, L"%ls and 1 more are under the %.0f px minimum.", name.c_str(), LayoutCompile::kMinItemPx);
                else
                    swprintf_s(b, L"%ls and %d more are under the %.0f px minimum.", name.c_str(), under - 1,
                               LayoutCompile::kMinItemPx);
                if (s_minNote != b) s_minNote = b;
                note = s_minNote.c_str();
            }
        }
        // Last, a format 1 layout whose root could not take the brand and clock as its own
        // items (a grid or a column beside them, or a gap or padding they would start
        // taking): it was put whole in one group inside the strip on load.
        if (!note && p.stripGroupedOnLoad && p.layout.validateOk && p.layout.type != LayoutType::Unset &&
            !p.stripRects.empty() && !LayoutCompile::RootJoinsStrip(p)) {
            note = L"This layout is kept in one group inside the strip.";
        }
        // Test trace: the note's text whenever it changes.
        {
            static std::wstring s_lastNote;
            const std::wstring now = note ? note : L"";
            if (now != s_lastNote) {
                s_lastNote = now;
                if (Editor_InspectorTraceEnabled()) {
                    const std::wstring line = L"[glazeline] status-note text=\"" + now + L"\"\n";
                    Editor_InspectorTrace(line.c_str());
                }
            }
        }
        if (note && right - cx > 80.0f) {
            g_dynBrush->SetColor(alpha(th.dirtyPip, fade));
            g_rt->DrawTextW(note, (UINT32)wcslen(note), g_fmtInspectorVal,
                            D2D1_RECT_F{cx, cy, right, cy + ch}, g_dynBrush,
                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    // ── Right-aligned FPS readout ──────────────────────────────────────────
    // compile-status chips (FAILED / ⚠ / ✓ READY) removed. The overlay banner system
    // (RenderLayoutDebugOverlay) already announces layout errors and warnings; duplicating
    // them on the status strip was engineer-style noise. The strip is now intentionally
    // calm.
    // Shown only in Developer view.
    float fpsLeftEdge = outer.right;  // for Save button right-edge anchor
    if (g_developerView) {
        wchar_t fps[24];
        swprintf_s(fps, L"%.0f fps", g_fpsDisplay);
        const int fl = (int)wcslen(fps);
        const float charW = 7.5f;
        const float fw = (float)fl * charW + 6.0f;
        const float fx = outer.right - kStatusStripRightPadPx - fw;
        g_dynBrush->SetColor(alpha(th.statusLabel, fade));
        g_rt->DrawTextW(fps, (UINT32)fl, g_fmtInspectorVal,
                        D2D1_RECT_F{fx, cy, fx + fw, cy + ch},
                        g_dynBrush);
        fpsLeftEdge = fx;
    }

}
// ============================================================================
// Selected zone's tag (phase 2b).
// ============================================================================

namespace {
// The tag's text, "<name> · <size kind>", written into `out` (its storage is reused).
// The name is a container's kind, else the zone's name as Editor_ZonePlainName gives it.
// The size kind is in the words the file uses: a child that shares its row's or column's
// leftover space is "Fill", a fixed one its pixels on that axis; a grid cell or the root
// its width × height.
void TagTextFor(const LayoutDebugRect& d, std::wstring& out)
{
    wchar_t b[48];
    // The strip (the root): its size and direction, as the left list's first row.
    if (d.isContainer && !d.editChild) {
        swprintf_s(b, L"Strip · %.0f × %.0f · ", d.outerW, d.outerH);
        out.assign(b);
        out.append(Editor_DirectionName(d.type));
        return;
    }
    if (d.isContainer) {
        if (d.type == LayoutType::Grid) {
            out.assign(L"Grid");
        } else {
            out.assign(L"Container · ");
            out.append(Editor_DirectionName(d.type));
        }
    } else if (d.zoneId.empty()) {
        out.assign(L"Zone");
    } else {
        out.assign(d.zoneId);
    }
    out.append(L" · ");
    const LayoutType pt = d.editParent ? d.editParent->type : LayoutType::Unset;
    const bool fill = d.editChild && MainIsFill(*d.editChild, pt);
    if ((pt == LayoutType::Row || pt == LayoutType::Column) && fill) {
        out.append(L"Fill");
        return;
    }
    if (pt == LayoutType::Row)         swprintf_s(b, L"%.0f px", d.outerW);
    else if (pt == LayoutType::Column) swprintf_s(b, L"%.0f px tall", d.outerH);
    else                               swprintf_s(b, L"%.0f × %.0f", d.outerW, d.outerH);
    out.append(b);
}
}  // namespace

const wchar_t* Editor_DirectionName(LayoutType t)
{
    switch (t) {
        case LayoutType::Row:    return L"Across";
        case LayoutType::Column: return L"Stacked";
        case LayoutType::Grid:   return L"Grid";
        default:                 return L"Across";
    }
}

std::wstring Editor_ZonePlainName(const std::wstring& zoneId)
{
    // Shown exactly as written in the file ("main", "rt_c"), so it matches the id.
    return zoneId.empty() ? std::wstring(L"Zone") : zoneId;
}

// What the tag drew this frame, for the quick bar beside it. Cleared at the top of every
// RenderSelectionTag, so a frame without a tag leaves the bar nothing to sit on.
namespace {
bool        s_tagShown  = false;
D2D1_RECT_F s_tagRect   = {0, 0, 0, 0};   // the tag, client pixels
D2D1_RECT_F s_tagBox    = {0, 0, 0, 0};   // the selected box, client pixels
D2D1_RECT_F s_tagLayout = {0, 0, 0, 0};   // the whole layout, client pixels
// The tag's text, laid out by RenderSelectionTag and drawn by PaintSelectionTag after the
// quick bar, so the bar's drop shadow never falls on the tag. Points into s_tagCache; cleared
// when painted.
IDWriteTextLayout* s_tagText = nullptr;
D2D1_RECT_F        s_tagView = {0, 0, 0, 0};   // the canvas view, for the clip
bool               s_tagLit  = false;          // a drag's landing container: a white tag

// The tag's laid-out text and its measured size, kept across frames: the layout is made
// again only when the text, the format or the width it is laid out in changes.
struct TagTextCache {
    IDWriteTextLayout*  layout = nullptr;
    std::wstring        text;
    IDWriteTextFormat*  format = nullptr;
    float               maxW   = 0.0f;
    DWRITE_TEXT_METRICS metrics{};
};
TagTextCache s_tagCache;
std::wstring s_tagScratch;   // this frame's tag text, built in place (no per-frame allocation)

bool Overlaps(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
{
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

void ReleaseTagCache()
{
    if (s_tagCache.layout) { s_tagCache.layout->Release(); s_tagCache.layout = nullptr; }
    s_tagCache.text.clear();
    s_tagCache.format = nullptr;
    s_tagText = nullptr;
}
}  // namespace

void Editor_DrawSelectionFrame(const D2D1_RECT_F& canvasRect, float fade)
{
    if (!g_rt || !g_dynBrush || !g_editorTheme || fade <= 0.0f) return;
    // The canvas transform is a scale plus a translate, so mapping the corners is enough.
    D2D1_MATRIX_3X2_F m;
    g_rt->GetTransform(&m);
    auto toDevice = [&m](const D2D1_RECT_F& c) {
        // Snapped to whole device pixels so a line lands on one pixel row, never two half ones.
        return D2D1_RECT_F{ std::round(m._11 * c.left  + m._31), std::round(m._22 * c.top    + m._32),
                            std::round(m._11 * c.right + m._31), std::round(m._22 * c.bottom + m._32) };
    };
    const D2D1_RECT_F b = toDevice(canvasRect);
    if (b.right < b.left || b.bottom < b.top) return;
    if (Editor_InspectorTraceEnabled()) {   // test trace: where the frame's box is, on change
        static D2D1_RECT_F s_lastB = {-1, -1, -1, -1};
        if (b.left != s_lastB.left || b.top != s_lastB.top || b.right != s_lastB.right ||
            b.bottom != s_lastB.bottom) {
            s_lastB = b;
            wchar_t line[128];
            swprintf_s(line, L"[editor] selection-frame x=%d y=%d w=%d h=%d\n", (int)b.left,
                       (int)b.top, (int)(b.right - b.left), (int)(b.bottom - b.top));
            Editor_InspectorTrace(line);
        }
    }
    g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    const EditorTheme& th = *g_editorTheme;

    // Glow outside the box only (a CSS box-shadow never shows under its own box), on all four
    // sides: it is a soft halo and may fall over neighbor zones and widgets. Only the frame
    // line and the handles are kept off the neighbors. Four bands around the box, each
    // clipped and drawing the same soft shape.
    const float reach = EditorDepth::selectGlow.blur;
    const D2D1_RECT_F bands[4] = {
        { b.left - reach, b.top - reach, b.right + reach, b.top },
        { b.left - reach, b.bottom,      b.right + reach, b.bottom + reach },
        { b.left - reach, b.top,         b.left,          b.bottom },
        { b.right,        b.top,         b.right + reach, b.bottom },
    };
    for (const D2D1_RECT_F& band : bands) {
        g_rt->PushAxisAlignedClip(band, D2D1_ANTIALIAS_MODE_ALIASED);
        Editor_DrawGlow(b, 0.0f, th.selectGlow, EditorDepth::selectGlow.blur, fade, &band);
        g_rt->PopAxisAlignedClip();
    }

    // The line: one pixel just outside the box. D2D centers a stroke on its geometry, so
    // the geometry sits half a pixel out.
    const float half = 0.5f * EditorStroke::hairline;
    D2D1_COLOR_F line = th.selectOutline;
    line.a *= fade;
    g_dynBrush->SetColor(line);
    g_rt->DrawRectangle({ b.left - half, b.top - half, b.right + half, b.bottom + half },
                        g_dynBrush, EditorStroke::hairline);
    g_rt->SetTransform(m);
}

void RenderSelectionTag(const DisplayProfile& p)
{
    s_tagShown = false;
    s_tagText  = nullptr;
    if (g_editorMode != EditorMode::LayoutEdit || !g_rt || !g_dw || !g_fmtInspectorVal) return;
    if (p.debugRects.empty()) return;

    // A zone or group (on the part of it that shows), or else the selected brand or clock
    // ("Brand · widget").
    D2D1_RECT_F canvasBox = {0, 0, 0, 0};
    std::wstring& text = s_tagScratch;
    WidgetKind widget;
    // While a side of a zone, group, brand or clock is dragged, the tag is its size as the
    // drag would leave it ("884 × 40"), in the same place outside the strip, never over the
    // item. The same goes for the strip's own outer edges.
    const bool zoneSizing   = g_editorDragKind == EditorDragKind::Resize;
    const bool widgetSizing = Editor_ChromeDragActive();
    const bool stripSizing  = Editor_StripDragAxis() != 0;
    const bool sizing       = zoneSizing || widgetSizing || stripSizing;
    // While a drag shows where it lands, the tag is the container that will take it, lit.
    EditorDropVisual drop;
    const bool dropping = !sizing && Editor_GetDropVisual(drop);
    s_tagLit = dropping && drop.ok && drop.destIdx >= 0 && drop.destIdx < (int)p.debugRects.size();
    if (dropping && !s_tagLit) return;
    if (sizing) {
        canvasBox = stripSizing ? Editor_StripPreviewRect()
                  : zoneSizing  ? D2D1_RECT_F{g_editorPreviewX, g_editorPreviewY,
                                              g_editorPreviewX + g_editorPreviewW,
                                              g_editorPreviewY + g_editorPreviewH}
                                : Editor_ChromePreviewRect();
        wchar_t size[48];
        swprintf_s(size, L"%.0f × %.0f", canvasBox.right - canvasBox.left, canvasBox.bottom - canvasBox.top);
        text.assign(size);
    } else if (s_tagLit) {
        const LayoutDebugRect& d = p.debugRects[(size_t)drop.destIdx];
        canvasBox = {d.outerX, d.outerY, d.outerX + d.outerW, d.outerY + d.outerH};
        TagTextFor(d, text);
    } else if (g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)p.debugRects.size()) {
        const LayoutDebugRect& d = p.debugRects[(size_t)g_editorSelectIdx];
        canvasBox = Editor_ShownRect(p, g_editorSelectIdx,
                                     {d.outerX, d.outerY, d.outerX + d.outerW, d.outerY + d.outerH});
        TagTextFor(d, text);
    } else if (Editor_Widget_FromSel(g_editorChromeSel, &widget) && !Editor_ChromeDragActive()) {
        canvasBox = Editor_ChromeRect(g_editorChromeSel);
        if (canvasBox.right <= canvasBox.left) return;
        text.assign(Editor_Widget_Info(widget).tag);
    } else {
        return;
    }

    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    const D2D1_RECT_F box = {vp.contentOrigin.x + canvasBox.left * s,
                             vp.contentOrigin.y + canvasBox.top * s,
                             vp.contentOrigin.x + canvasBox.right * s,
                             vp.contentOrigin.y + canvasBox.bottom * s};
    const D2D1_RECT_F view = vp.viewportRect;
    if (!sizing) {
        static std::wstring s_lastTag;   // test trace: the tag's text whenever it changes
        if (text != s_lastTag) {
            s_lastTag = text;
            if (Editor_InspectorTraceEnabled()) {
                const std::wstring line = L"[glazeline] selection-tag text=\"" + text + L"\"\n";
                Editor_InspectorTrace(line.c_str());
            }
        }
    }
    // The text's layout and size, made again only when the text, format or width changes.
    const float maxW = view.right - view.left;
    TagTextCache& tc = s_tagCache;
    if (!tc.layout || tc.text != text || tc.format != g_fmtInspectorVal || tc.maxW != maxW) {
        ReleaseTagCache();
        IDWriteTextLayout* lay = nullptr;
        if (FAILED(g_dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), g_fmtInspectorVal,
                                          maxW, EditorSize::controlHeight, &lay)) || !lay)
            return;
        // The format centers text in its box; the tag's glass hugs the text, so anchor it to
        // the top or it would hang below the glass.
        lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        tc.layout = lay;
        tc.text   = text;
        tc.format = g_fmtInspectorVal;
        tc.maxW   = maxW;
        tc.metrics = DWRITE_TEXT_METRICS{};
        lay->GetMetrics(&tc.metrics);
    }
    const DWRITE_TEXT_METRICS& m = tc.metrics;

    // Tokens: text padded s8 across and s4 down. The tag never covers content: it sits
    // gapTight (s8) outside the whole layout, above it, or below it when there is no room
    // above, level with the selected box's left edge and kept inside the canvas view. Only
    // when neither fits does it fall back to just outside the box itself.
    const float padX = EditorSpacing::s8, padY = EditorSpacing::s4;
    const float gap  = EditorSemantic::gapTight;
    const float tw = m.width + 2.0f * padX, thh = m.height + 2.0f * padY;
    const LayoutDebugRect& root = p.debugRects[0];
    float layoutTop    = vp.contentOrigin.y + root.outerY * s;
    float layoutBottom = vp.contentOrigin.y + (root.outerY + root.outerH) * s;
    // A strip edge drag can take the strip past its own laid-out edges: the tag clears the
    // strip as the drag would leave it.
    if (stripSizing) {
        layoutTop    = std::min(layoutTop, box.top);
        layoutBottom = std::max(layoutBottom, box.bottom);
    }
    float top = layoutTop - gap - thh;
    if (top < view.top + gap) top = layoutBottom + gap;
    if (top + thh > view.bottom - gap) {
        top = box.top - gap - thh;
        if (top < view.top + gap) top = box.bottom + gap;
    }
    float left = std::max(view.left + gap, std::min(box.left, view.right - gap - tw));
    const D2D1_RECT_F tag = {left, top, left + tw, top + thh};
    s_tagShown  = true;
    s_tagRect   = tag;
    s_tagBox    = box;
    if (sizing && Editor_InspectorTraceEnabled()) {   // test trace: the size readout, on change
        static std::wstring s_lastSize;
        wchar_t line[200];
        swprintf_s(line, L"[editor] drag-size text=\"%ls\" x=%d y=%d w=%d h=%d box_x=%d box_y=%d box_w=%d box_h=%d\n",
                   text.c_str(), (int)std::lround(tag.left), (int)std::lround(tag.top),
                   (int)std::lround(tag.right - tag.left), (int)std::lround(tag.bottom - tag.top),
                   (int)std::lround(box.left), (int)std::lround(box.top),
                   (int)std::lround(box.right - box.left), (int)std::lround(box.bottom - box.top));
        if (s_lastSize != line) { s_lastSize = line; Editor_InspectorTrace(line); }
    } else if (Editor_InspectorTraceEnabled()) {   // test trace: the box the tag and bar sit on
        static std::wstring s_lastBox;
        wchar_t line[160];
        swprintf_s(line, L"[editor] selection-box x=%d y=%d w=%d h=%d tag_x=%d tag_y=%d\n",
                   (int)std::lround(box.left), (int)std::lround(box.top),
                   (int)std::lround(box.right - box.left), (int)std::lround(box.bottom - box.top),
                   (int)std::lround(tag.left), (int)std::lround(tag.top));
        if (s_lastBox != line) { s_lastBox = line; Editor_InspectorTrace(line); }
    }
    s_tagLayout = {vp.contentOrigin.x + root.outerX * s, layoutTop,
                   vp.contentOrigin.x + (root.outerX + root.outerW) * s, layoutBottom};

    s_tagText = tc.layout;   // drawn by PaintSelectionTag
    s_tagView = view;
}

void PaintSelectionTag(const D2D1_RECT_F* redrawOnly)
{
    if (!s_tagText) return;
    if (s_tagShown && g_rt && g_dynBrush && g_editorTheme) {
        // Text padding as laid out above: s8 across, s4 down.
        const float padX = EditorSpacing::s8, padY = EditorSpacing::s4;
        const EditorTheme& th = *g_editorTheme;
        // A partial redraw that misses the tag skips it; one that reaches only its shadows
        // (the tag sits beside the layout, the shadows fall on it) draws just those. The
        // glass and text stay inside the tag's rect, so either way the pixels are the same.
        const D2D1_RECT_F all  = Editor_GlassBounds(s_tagRect, th.surfaceRaised);
        const D2D1_RECT_F body = Editor_GlassBodyBounds(s_tagRect);
        if (redrawOnly && !Overlaps(*redrawOnly, all)) { s_tagText = nullptr; return; }
        if (redrawOnly && !Overlaps(*redrawOnly, body)) {
            g_rt->PushAxisAlignedClip(s_tagView, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            Editor_FloatingGlassShadows(s_tagRect, EditorRadius::sm, th.surfaceRaised, 1.0f,
                                        redrawOnly);
            g_rt->PopAxisAlignedClip();
            s_tagText = nullptr;
            return;
        }
        g_rt->PushAxisAlignedClip(s_tagView, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        Editor_DrawFloatingGlass(s_tagRect, EditorRadius::sm, th.surfaceRaised,
                                 th.chromeWindowBg, 1.0f);
        if (s_tagLit) {
            g_dynBrush->SetColor(th.chromeText);
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(s_tagRect, EditorRadius::sm, EditorRadius::sm),
                                       g_dynBrush);
        }
        g_dynBrush->SetColor(s_tagLit ? th.chromeWindowBg : th.chromeText);
        g_rt->DrawTextLayout({s_tagRect.left + padX, s_tagRect.top + padY}, s_tagText,
                             g_dynBrush);
        g_rt->PopAxisAlignedClip();
    }
    s_tagText = nullptr;   // still held by s_tagCache
}

// ============================================================================
// Quick bar: the selected zone's most-used actions, above its tag.
// ============================================================================

namespace {
enum class QuickAction { EditContent, Overlay, Shadow, Type, AddZone, AddContainer, Widget };
struct QuickPill {
    const wchar_t* label;
    const char*    labelU8;   // for Clay's measure
    QuickAction    action;
    bool           primary;   // the white pill (the first action, as in the mockups)
    WidgetAction   widgetAction = WidgetAction::Shadow;   // QuickAction::Widget only
};
const QuickPill kZonePills[] = {
    { L"Edit content", "Edit content", QuickAction::EditContent, true  },
    { L"Overlay",      "Overlay",      QuickAction::Overlay,     false },
    { L"Shadow",       "Shadow",       QuickAction::Shadow,      false },
    { L"Type",         "Type",         QuickAction::Type,        false },
};
// Groups and the root: they hold zones, not effects (effects.regions matches a zone's role
// or id; a container has neither), so only the left panel's Add buttons.
const QuickPill kGroupPills[] = {
    { L"Add zone", "Add zone", QuickAction::AddZone, true  },
    { L"Add container", "Add container", QuickAction::AddContainer, false },
};
constexpr int   kQuickBarMaxPills    = 4;
// A widget's pills come from its row in the widget table (editor_widgets), copied here once.
QuickPill s_widgetPills[kWidgetCount][kQuickBarMaxPills] = {};
int       s_widgetPillCount[kWidgetCount] = {};
bool      s_widgetPillsBuilt = false;
void BuildWidgetPills()
{
    if (s_widgetPillsBuilt) return;
    s_widgetPillsBuilt = true;
    for (int i = 0; i < kWidgetCount; ++i) {
        const WidgetInfo& wi = Editor_Widget_InfoAt(i);
        const int n = std::min(wi.pillCount, kQuickBarMaxPills);
        for (int k = 0; k < n; ++k)
            s_widgetPills[i][k] = { wi.pills[k].label, wi.pills[k].labelU8, QuickAction::Widget,
                                    wi.pills[k].primary, wi.pills[k].action };
        s_widgetPillCount[i] = n;
    }
}
constexpr float kQuickBarHoverFadeSec = 0.10f;   // animation timing, same as the top bar

// Published by RenderQuickBar every frame for input. s_qbShown is false whenever the bar
// was not drawn, so a hidden bar never takes a click.
bool             s_qbShown = false;
D2D1_RECT_F      s_qbBar   = {0, 0, 0, 0};
const QuickPill* s_qbPills = nullptr;
int              s_qbCount = 0;
D2D1_RECT_F      s_qbRects[kQuickBarMaxPills]    = {};
int              s_qbHover = -1;
float            s_qbHoverT[kQuickBarMaxPills]   = {};

// The bar's layout, kept across frames: Clay runs and the labels are laid out again only
// when the pill set, the label format, the canvas view or what the bar sits beside (the
// tag, the selected box, the whole layout) changes. Hover and press only change colors.
struct QuickBarCache {
    bool               valid  = false;
    const QuickPill*   pills  = nullptr;
    int                count  = 0;
    IDWriteTextFormat* format = nullptr;
    D2D1_RECT_F        view{}, tagRect{}, tagBox{}, tagLayout{};
    D2D1_RECT_F        bar{};
    D2D1_RECT_F        rects[kQuickBarMaxPills]{};
    IDWriteTextLayout* labels[kQuickBarMaxPills] = {};
};
QuickBarCache s_qbCache;

void ReleaseQuickBarCache()
{
    for (IDWriteTextLayout*& l : s_qbCache.labels)
        if (l) { l->Release(); l = nullptr; }
    s_qbCache.valid = false;
}

bool SameRect(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

D2D1_RECT_F UnionRect(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
{
    return { std::min(a.left, b.left), std::min(a.top, b.top),
             std::max(a.right, b.right), std::max(a.bottom, b.bottom) };
}

bool PointIn(const D2D1_RECT_F& r, float px, float py)
{
    return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
}

// Defined with the top bar below.
void DrawLabeledPill(const D2D1_RECT_F& r, const wchar_t* label, PillBackgroundSpec spec,
                     const PillBackgroundState& state, const EditorTheme& th);
void DrawLabeledPill(const D2D1_RECT_F& r, IDWriteTextLayout* label, PillBackgroundSpec spec,
                     const PillBackgroundState& state, const EditorTheme& th);
PillBackgroundSpec GlassSpec();
void TraceBarRect(const wchar_t* label, bool live, const D2D1_RECT_F& r);
// The bar's pills and labels for this pill set, placed beside the tag (s_tagRect, s_tagBox,
// s_tagLayout) inside the canvas view: Clay sizes them, then each label is laid out once in
// its pill. Fills out.bar, out.rects and out.labels; false when nothing fits.
bool LayOutQuickBar(const QuickPill* pills, int count, const D2D1_RECT_F& view, QuickBarCache& out)
{
    // Tokens: the bar pads s4 around its pills, s4 between them (mockup 5 and 4); each
    // pill is controlHeight tall and pads s16 each side, like the tool row's.
    const uint16_t ctlH = (uint16_t)EditorSize::controlHeight;
    const uint16_t s4   = (uint16_t)EditorSpacing::s4;
    const uint16_t s16  = (uint16_t)EditorSpacing::s16;
    // Laid out at the origin first; the bar's size decides where it goes.
    Editor_Clay_Begin({0.0f, 0.0f, view.right - view.left, view.bottom - view.top});
    CLAY({ .id = CLAY_ID("qbBar"),
           .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                       .padding = CLAY_PADDING_ALL(s4),
                       .childGap = s4,
                       .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
        for (int i = 0; i < count; ++i) {
            CLAY({ .id = CLAY_IDI("qbPill", i),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                               .padding = { .left = s16, .right = s16 },
                               .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                CLAY_TEXT(Editor_Clay_Str(pills[i].labelU8),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
    }
    Editor_Clay_End();
    const D2D1_RECT_F bar0 = Editor_Clay_RectById("qbBar");
    const float barW = bar0.right - bar0.left;
    const float barH = bar0.bottom - bar0.top;
    if (barW <= 0.0f || barH <= 0.0f) return false;

    // Place it beside the tag, on the side away from the box: above the tag when the tag
    // sits above the layout, below it when the tag sits below. If that side has no room,
    // the other side of the layout; last, kept inside the canvas view. gapTight (s8) from
    // the tag, the layout and the view's edges, as the tag itself uses.
    const float gap = EditorSemantic::gapTight;
    const bool tagAbove = s_tagRect.bottom <= s_tagBox.top;
    float top;
    if (tagAbove) {
        top = s_tagRect.top - gap - barH;
        if (top < view.top + gap) top = std::max(s_tagLayout.bottom, s_tagRect.bottom) + gap;
    } else {
        top = s_tagRect.bottom + gap;
        if (top + barH > view.bottom - gap) top = std::min(s_tagLayout.top, s_tagRect.top) - gap - barH;
    }
    top = std::max(view.top + gap, std::min(top, view.bottom - gap - barH));
    // Level with the selected box's left edge.
    const float zoneLeft = s_tagBox.left;
    const float left = std::max(view.left + gap, std::min(zoneLeft, view.right - gap - barW));
    const float dx = left - bar0.left, dy = top - bar0.top;
    out.bar = {bar0.left + dx, bar0.top + dy, bar0.right + dx, bar0.bottom + dy};

    for (int i = 0; i < count; ++i) {
        const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("qbPill", (uint32_t)i);
        out.rects[i] = {r.left + dx, r.top + dy, r.right + dx, r.bottom + dy};
        // Laid out in the pill's box with the pill format, as DrawText would lay it out.
        const wchar_t* label = pills[i].label;
        if (FAILED(g_dw->CreateTextLayout(label, (UINT32)wcslen(label), g_fmtPillCenter,
                                          out.rects[i].right - out.rects[i].left,
                                          out.rects[i].bottom - out.rects[i].top,
                                          &out.labels[i])) || !out.labels[i])
            return false;   // the caller releases what was made
    }
    return true;
}
}  // namespace

void RenderQuickBar(const DisplayProfile& p, float dt, const D2D1_RECT_F* redrawOnly)
{
    s_qbShown = false;
    if (!s_tagShown || !g_rt || !g_dw || !g_dynBrush || !g_fmtPillCenter) return;
    // Hidden while anything on the canvas is being dragged or panned.
    if (g_editorDragKind != EditorDragKind::None || Editor_IsDragActive() ||
        Editor_ChromeDragActive() || Editor_StripDragAxis() != 0 ||
        Editor_IsCanvasPanActive()) return;

    // Which actions: a zone with content (a leaf with an id), a group or the root, or a
    // widget's own (never Edit content).
    const QuickPill* pills = nullptr;
    int count = 0;
    if (g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)p.debugRects.size()) {
        const LayoutDebugRect& d = p.debugRects[(size_t)g_editorSelectIdx];
        if (!d.isContainer && !d.zoneId.empty()) {
            pills = kZonePills;
            count = (int)(sizeof(kZonePills) / sizeof(kZonePills[0]));
        } else if (d.isContainer) {
            pills = kGroupPills;
            count = (int)(sizeof(kGroupPills) / sizeof(kGroupPills[0]));
        }
    } else {
        WidgetKind widget;
        if (Editor_Widget_FromSel(g_editorChromeSel, &widget)) {
            BuildWidgetPills();
            const int wi = (widget == WidgetKind::Clock) ? 1 : 0;
            pills = s_widgetPills[wi];
            count = s_widgetPillCount[wi];
        }
    }
    if (!pills || count <= 0) return;
    count = std::min(count, kQuickBarMaxPills);

    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    const D2D1_RECT_F view = vp.viewportRect;
    QuickBarCache& qc = s_qbCache;
    if (!qc.valid || qc.pills != pills || qc.count != count || qc.format != g_fmtPillCenter ||
        !SameRect(qc.view, view) || !SameRect(qc.tagRect, s_tagRect) ||
        !SameRect(qc.tagBox, s_tagBox) || !SameRect(qc.tagLayout, s_tagLayout)) {
        ReleaseQuickBarCache();
        if (!LayOutQuickBar(pills, count, view, qc)) { ReleaseQuickBarCache(); return; }
        qc.valid  = true;
        qc.pills  = pills;
        qc.count  = count;
        qc.format = g_fmtPillCenter;
        qc.view = view; qc.tagRect = s_tagRect; qc.tagBox = s_tagBox; qc.tagLayout = s_tagLayout;
    }
    s_qbBar   = qc.bar;
    s_qbPills = pills;
    s_qbCount = count;
    for (int i = 0; i < count; ++i) s_qbRects[i] = qc.rects[i];
    if (s_qbHover >= count) s_qbHover = -1;
    s_qbShown = true;

    for (int i = 0; i < count; ++i) {
        const float target = (s_qbHover == i) ? 1.0f : 0.0f;
        s_qbHoverT[i] = Editor_StepFade(s_qbHoverT[i], target, dt, kQuickBarHoverFadeSec);
    }

    // A partial redraw (redrawOnly) draws only what reaches it. The bar's glass and its pills
    // (with their shadows, a pill's at any hover) are drawn whole if any of it reaches; if
    // only the bar's drop shadows do (the bar sits beside the layout, its shadows fall on
    // it), just those, drawn as the whole bar draws them. Anything else is clipped away.
    const EditorTheme& th = *g_editorTheme;
    bool drawAll = true, drawShadows = false;
    if (redrawOnly) {
        D2D1_RECT_F body = Editor_GlassBodyBounds(s_qbBar);
        for (int i = 0; i < count; ++i) {
            body = UnionRect(body, Editor_GlassBounds(s_qbRects[i], th.surfacePill));
            body = UnionRect(body, Editor_GlassBounds(s_qbRects[i], th.surfacePillHover));
            body = UnionRect(body, Editor_GlassBounds(s_qbRects[i], th.surfaceActive));
        }
        drawAll     = Overlaps(*redrawOnly, body);
        drawShadows = !drawAll && Overlaps(*redrawOnly, Editor_GlassBounds(s_qbBar, th.surfacePanel));
    }

    // Draw: floating glass for the bar, glass pills on it, the first one white.
    const float barRadius = Editor_PillRadius(s_qbBar);
    if (drawAll) {
        g_rt->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        Editor_DrawFloatingGlass(s_qbBar, barRadius, th.surfacePanel, th.chromeWindowBg, 1.0f);
        for (int i = 0; i < count; ++i) {
            PillBackgroundSpec spec = GlassSpec();
            spec.glassPrimary = pills[i].primary;
            PillBackgroundState state = {Editor_EaseOutCubic(s_qbHoverT[i]), false, false,
                                         1.0f};
            DrawLabeledPill(s_qbRects[i], qc.labels[i], spec, state, th);
        }
        g_rt->PopAxisAlignedClip();
    } else if (drawShadows) {
        g_rt->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        Editor_FloatingGlassShadows(s_qbBar, barRadius, th.surfacePanel, 1.0f, redrawOnly);
        g_rt->PopAxisAlignedClip();
    }

    // Test trace: each pill's rect, whenever any of them moves or the set changes.
    if (Editor_InspectorTraceEnabled()) {
        static std::wstring s_lastRects;
        std::wstring all;
        for (int i = 0; i < count; ++i) {
            const D2D1_RECT_F& r = s_qbRects[i];
            wchar_t line[160];
            swprintf_s(line, L"[editor] quickbar-rect label=\"%ls\" x=%d y=%d w=%d h=%d\n",
                       pills[i].label, (int)r.left, (int)r.top,
                       (int)(r.right - r.left), (int)(r.bottom - r.top));
            all += line;
        }
        if (all != s_lastRects) {
            s_lastRects = all;
            Editor_InspectorTrace(all.c_str());
        }
    }
}

// ============================================================================
// Empty containers and the empty strip (format 2 step 4, pictures 26).
// ============================================================================
// An empty container says "Empty container" with its own Add buttons (Zone, Container)
// centered in it; one too short for them shows the label and one small "+" that opens the
// same choices in a popup. An empty strip gets an invitation below it: "Empty strip. Add a
// zone to start." with Zone (the white pill), Container, Brand and Clock. Each button
// selects its container (the strip for the invitation) and runs the same Add as the left
// panel. The input entry points are the quick bar's (Editor_QuickBar_*), which these share.

namespace {
enum class HintAction { Zone, Container, Brand, Clock, Choices };
struct HintButton {
    D2D1_RECT_F    r{};
    int            debugIdx = -1;   // the container it adds into
    HintAction     action   = HintAction::Zone;
    const wchar_t* label    = L"";
    bool           primary  = false;
};
constexpr int kMaxEmptyHints   = 8;                       // empty containers labeled at once
constexpr int kMaxHintButtons  = kMaxEmptyHints * 2 + 4;  // two each, four on the invitation
HintButton  s_hintBtns[kMaxHintButtons];
int         s_hintBtnCount = 0;
int         s_hintHover    = -1;
D2D1_RECT_F s_invitePanel  = {0, 0, 0, 0};
bool        s_inviteShown  = false;

const wchar_t kEmptyContainerText[] = L"Empty container";
const wchar_t kChoicesLabel[]       = L"+";
// The "+" popup's items (PopupItem::cmd).
constexpr int kChoiceZone      = 1;
constexpr int kChoiceContainer = 2;
const wchar_t kInviteTitle[]        = L"Empty strip. Add a zone to start.";
const wchar_t kInviteSub[]          = L"Zones hold your content; containers group them.";
struct HintPill { const wchar_t* w; const char* u8; HintAction a; bool primary; };
const HintPill kContainerPills[] = {
    { L"Zone",      "Zone",      HintAction::Zone,      false },
    { L"Container", "Container", HintAction::Container, false },
};
const HintPill kInvitePills[] = {
    { L"Zone",      "Zone",      HintAction::Zone,      true  },
    { L"Container", "Container", HintAction::Container, false },
    { L"Brand",     "Brand",     HintAction::Brand,     false },
    { L"Clock",     "Clock",     HintAction::Clock,     false },
};
constexpr int kContainerPillCount = (int)(sizeof(kContainerPills) / sizeof(kContainerPills[0]));
constexpr int kInvitePillCount    = (int)(sizeof(kInvitePills) / sizeof(kInvitePills[0]));

// Both layouts are fixed words, so Clay runs once (again only if the pill format changes)
// and each frame only moves the rects into place. Offsets are from the layout's top left.
struct HintLayout {
    bool               valid = false;
    IDWriteTextFormat* format = nullptr;
    // Empty container: label then the two pills, in one line.
    D2D1_SIZE_F        ecSize{};
    D2D1_RECT_F        ecLabel{};
    D2D1_RECT_F        ecPills[kContainerPillCount]{};
    // Too short for the pills: label then a small "+", in one line.
    D2D1_SIZE_F        ccSize{};
    D2D1_RECT_F        ccLabel{}, ccPlus{};
    // Invitation: title, the line under it, then the four pills.
    D2D1_SIZE_F        invSize{};
    D2D1_RECT_F        invTitle{}, invSub{};
    D2D1_RECT_F        invPills[kInvitePillCount]{};
};
HintLayout s_hintLayout;

D2D1_RECT_F Offset(const D2D1_RECT_F& r, float x, float y)
{
    return {r.left + x, r.top + y, r.right + x, r.bottom + y};
}

bool LayOutHints(HintLayout& out)
{
    // Tokens: pills controlHeight tall, padded s12 (container) / s16 (invitation) each side;
    // gapTight (s8) between items; the invitation pads s16 inside its panel. The compact
    // "+" is a chipHeight (24) circle, gapTight (s8) after the label.
    const uint16_t ctlH = (uint16_t)EditorSize::controlHeight;
    const uint16_t chipH = (uint16_t)EditorSize::chipHeight;
    const uint16_t s8   = (uint16_t)EditorSemantic::gapTight;
    const uint16_t s12  = (uint16_t)EditorSpacing::s12;
    const uint16_t s16  = (uint16_t)EditorSpacing::s16;
    constexpr float kLayoutRoom = 4096.0f;   // room Clay measures in; both layouts hug
    Editor_Clay_Begin({0.0f, 0.0f, kLayoutRoom, kLayoutRoom});
    CLAY({ .id = CLAY_ID("ecRow"),
           .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                       .childGap = s8,
                       .childAlignment = { .x = CLAY_ALIGN_X_CENTER },
                       .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
        CLAY({ .id = CLAY_ID("ecLabel"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() } } }) {
            CLAY_TEXT(CLAY_STRING("Empty container"),
                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
        CLAY({ .id = CLAY_ID("ecPills"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                           .childGap = s8 } }) {
        for (int i = 0; i < kContainerPillCount; ++i) {
            CLAY({ .id = CLAY_IDI("ecPill", i),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                               .padding = { .left = s12, .right = s12 },
                               .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                CLAY_TEXT(Editor_Clay_Str(kContainerPills[i].u8),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
        }
    }
    CLAY({ .id = CLAY_ID("ccRow"),
           .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                       .childGap = s8,
                       .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
        CLAY({ .id = CLAY_ID("ccLabel"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() } } }) {
            CLAY_TEXT(CLAY_STRING("Empty container"),
                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
        CLAY({ .id = CLAY_ID("ccPlus"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIXED(chipH), .height = CLAY_SIZING_FIXED(chipH) } } }) {}
    }
    CLAY({ .id = CLAY_ID("invPanel"),
           .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                       .padding = CLAY_PADDING_ALL(s16),
                       .childGap = s8,
                       .childAlignment = { .x = CLAY_ALIGN_X_CENTER },
                       .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
        CLAY({ .id = CLAY_ID("invTitle"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() } } }) {
            CLAY_TEXT(CLAY_STRING("Empty strip. Add a zone to start."),
                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_MODAL_TITLE, .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
        CLAY({ .id = CLAY_ID("invSub"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() } } }) {
            CLAY_TEXT(CLAY_STRING("Zones hold your content; containers group them."),
                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_INSPECTOR_VAL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
        CLAY({ .id = CLAY_ID("invRow"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                           .childGap = s8 } }) {
            for (int i = 0; i < kInvitePillCount; ++i) {
                CLAY({ .id = CLAY_IDI("invPill", i),
                       .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                                   .padding = { .left = s16, .right = s16 },
                                   .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                    CLAY_TEXT(Editor_Clay_Str(kInvitePills[i].u8),
                              CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                }
            }
        }
    }
    Editor_Clay_End();
    const D2D1_RECT_F ec = Editor_Clay_RectById("ecRow");
    const D2D1_RECT_F inv = Editor_Clay_RectById("invPanel");
    const D2D1_RECT_F cc = Editor_Clay_RectById("ccRow");
    if (ec.right <= ec.left || inv.right <= inv.left || cc.right <= cc.left) return false;
    out.ccSize  = {cc.right - cc.left, cc.bottom - cc.top};
    out.ccLabel = Offset(Editor_Clay_RectById("ccLabel"), -cc.left, -cc.top);
    out.ccPlus  = Offset(Editor_Clay_RectById("ccPlus"), -cc.left, -cc.top);
    out.ecSize  = {ec.right - ec.left, ec.bottom - ec.top};
    out.ecLabel = Offset(Editor_Clay_RectById("ecLabel"), -ec.left, -ec.top);
    for (int i = 0; i < kContainerPillCount; ++i)
        out.ecPills[i] = Offset(Editor_Clay_RectByIdIndex("ecPill", (uint32_t)i), -ec.left, -ec.top);
    out.invSize  = {inv.right - inv.left, inv.bottom - inv.top};
    out.invTitle = Offset(Editor_Clay_RectById("invTitle"), -inv.left, -inv.top);
    out.invSub   = Offset(Editor_Clay_RectById("invSub"), -inv.left, -inv.top);
    for (int i = 0; i < kInvitePillCount; ++i)
        out.invPills[i] = Offset(Editor_Clay_RectByIdIndex("invPill", (uint32_t)i), -inv.left, -inv.top);
    return true;
}

bool EmptyHintsInside(float px, float py)
{
    if (s_inviteShown && PointIn(s_invitePanel, px, py)) return true;
    for (int i = 0; i < s_hintBtnCount; ++i)
        if (PointIn(s_hintBtns[i].r, px, py)) return true;
    return false;
}

bool EmptyHintsSetHover(float px, float py)
{
    int hover = -1;
    for (int i = 0; i < s_hintBtnCount; ++i)
        if (PointIn(s_hintBtns[i].r, px, py)) { hover = i; break; }
    const bool changed = hover != s_hintHover;
    s_hintHover = hover;
    return changed;
}

// The container it belongs to becomes the selection, so Add puts the item inside it.
void RunHintAdd(HWND hwnd, int debugIdx, HintAction a)
{
    Editor_Inspector_FlushOnFocusChange(hwnd);
    g_editorSelectIdx = debugIdx;
    g_selectedRectIdx = debugIdx;
    g_editorSelectT   = 1.0f;
    g_editorChromeSel = EditorChromeSel::None;
    Editor_DispatchRailCmd(hwnd, a == HintAction::Zone ? TRC_AddZone : TRC_AddContainer);
}

bool EmptyHintsHandleClick(HWND hwnd, float px, float py)
{
    for (int i = 0; i < s_hintBtnCount; ++i) {
        const HintButton& b = s_hintBtns[i];
        if (!PointIn(b.r, px, py)) continue;
        if (Editor_InspectorTraceEnabled()) {
            wchar_t line[96];
            swprintf_s(line, L"[editor] empty-hint-action label=\"%ls\" idx=%d\n", b.label, b.debugIdx);
            Editor_InspectorTrace(line);
        }
        if (b.action == HintAction::Brand || b.action == HintAction::Clock) {
            Editor_Widget_Add(hwnd, b.action == HintAction::Brand ? WidgetKind::Brand : WidgetKind::Clock);
            return true;
        }
        if (b.action == HintAction::Choices) {
            // The same choices as the container's pills; the pick runs that pill's Add.
            std::vector<PopupItem> items;
            for (const HintPill& hp : kContainerPills) {
                PopupItem it;
                it.label = hp.w;
                it.cmd   = hp.a == HintAction::Zone ? kChoiceZone : kChoiceContainer;
                items.push_back(std::move(it));
            }
            const int idx = b.debugIdx;
            Editor_ShowPopup(hwnd, b.r, PopupAnchor::BelowRect, std::move(items), [hwnd, idx](int cmd) {
                if (cmd != kChoiceZone && cmd != kChoiceContainer) return;
                const DisplayProfile* p = Editor_ActiveProfileMut();
                if (!p || idx < 0 || idx >= (int)p->debugRects.size() ||
                    !p->debugRects[(size_t)idx].isContainer) return;
                RunHintAdd(hwnd, idx, cmd == kChoiceZone ? HintAction::Zone : HintAction::Container);
            });
            return true;
        }
        RunHintAdd(hwnd, b.debugIdx, b.action);
        return true;
    }
    // The invitation's panel around its buttons takes the click too.
    return s_inviteShown && PointIn(s_invitePanel, px, py);
}
}  // namespace

void RenderEmptyHints(const DisplayProfile& p, const D2D1_RECT_F* redrawOnly)
{
    s_hintBtnCount = 0;
    s_inviteShown  = false;
    if (!g_rt || !g_dw || !g_dynBrush || !g_fmtPillCenter || !g_fmtModalTitle ||
        !g_fmtInspectorVal || p.debugRects.empty()) return;
    // Hidden while anything on the canvas is being dragged or panned, as the quick bar.
    if (g_editorDragKind != EditorDragKind::None || Editor_IsDragActive() ||
        Editor_ChromeDragActive() || Editor_StripDragAxis() != 0 ||
        Editor_IsCanvasPanActive()) return;
    HintLayout& hl = s_hintLayout;
    if (!hl.valid || hl.format != g_fmtPillCenter) {
        hl.valid  = LayOutHints(hl);
        hl.format = g_fmtPillCenter;
        if (!hl.valid) return;
    }
    const EditorTheme& th = *g_editorTheme;
    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    auto toView = [&](float x, float y, float w, float h) {
        return D2D1_RECT_F{vp.contentOrigin.x + x * s, vp.contentOrigin.y + y * s,
                           vp.contentOrigin.x + (x + w) * s, vp.contentOrigin.y + (y + h) * s};
    };
    const D2D1_RECT_F view = vp.viewportRect;
    g_rt->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    auto pill = [&](const D2D1_RECT_F& r, const wchar_t* label, bool primary, int i) {
        PillBackgroundSpec spec = GlassSpec();
        spec.glassPrimary = primary;
        const PillBackgroundState state = {s_hintHover == i ? 1.0f : 0.0f, false, false, 1.0f};
        if (!redrawOnly || Overlaps(*redrawOnly, Editor_GlassBounds(r, th.surfacePillHover)))
            DrawLabeledPill(r, label, spec, state, th);
    };
    // Test trace lines are only built when the trace is on (no strings otherwise).
    const bool traceOn = Editor_InspectorTraceEnabled();
    std::wstring trace;
    wchar_t line[160];

    // Empty containers (not the strip: its invitation sits below it).
    int shown = 0;
    for (int i = 1; i < (int)p.debugRects.size() && shown < kMaxEmptyHints; ++i) {
        const LayoutDebugRect& d = p.debugRects[(size_t)i];
        if (!d.isContainer || !d.editChild || !d.editChild->nested ||
            !d.editChild->nested->children.empty()) continue;
        const D2D1_RECT_F box = toView(d.innerX, d.innerY, d.innerW, d.innerH);
        // Inset s4 at the sides keeps the words off the container's outline; a 48 px strip
        // at less than 100% is shorter than a pill, so the height has no inset.
        constexpr float kHintMinLabelH = 16.0f;   // one line of the label's text
        const float inset = EditorSpacing::s4;
        const float roomW = box.right - box.left - 2.0f * inset;
        const float roomH = box.bottom - box.top;
        const bool  whole = hl.ecSize.width <= roomW && hl.ecSize.height <= roomH;
        const bool  compact = !whole && hl.ccSize.width <= roomW && hl.ccSize.height <= roomH;
        const float labelW = hl.ecLabel.right - hl.ecLabel.left;
        if (!whole && !compact && (labelW > roomW || roomH < kHintMinLabelH)) continue;   // too small
        if (compact) {
            // Label and "+" centered in one line.
            const float cx = std::round(0.5f * (box.left + box.right - hl.ccSize.width));
            const float cy = std::round(0.5f * (box.top + box.bottom - hl.ccSize.height));
            const D2D1_RECT_F label = Offset(hl.ccLabel, cx, cy);
            if (!redrawOnly || Overlaps(*redrawOnly, label)) {
                g_dynBrush->SetColor(th.chromeTextLabel);
                g_rt->DrawTextW(kEmptyContainerText, (UINT32)wcslen(kEmptyContainerText),
                                g_fmtPillCenter, label, g_dynBrush);
            }
            swprintf_s(line, L"[editor] empty-hint kind=container idx=%d x=%d y=%d w=%d h=%d buttons=1\n",
                       i, (int)label.left, (int)label.top, (int)(label.right - label.left),
                       (int)(label.bottom - label.top));
            if (traceOn) trace += line;
            ++shown;
            if (s_hintBtnCount < kMaxHintButtons) {
                HintButton& b = s_hintBtns[s_hintBtnCount];
                b.r        = Offset(hl.ccPlus, cx, cy);
                b.debugIdx = i;
                b.action   = HintAction::Choices;
                b.label    = kChoicesLabel;
                b.primary  = false;
                pill(b.r, b.label, b.primary, s_hintBtnCount);
                swprintf_s(line, L"[editor] empty-hint-button label=\"%ls\" idx=%d x=%d y=%d w=%d h=%d\n",
                           b.label, i, (int)b.r.left, (int)b.r.top, (int)(b.r.right - b.r.left),
                           (int)(b.r.bottom - b.r.top));
                if (traceOn) trace += line;
                ++s_hintBtnCount;
            }
            continue;
        }
        const float labelH = hl.ecLabel.bottom - hl.ecLabel.top;
        const float x0 = std::round(0.5f * (box.left + box.right - hl.ecSize.width));
        const float y0 = whole ? std::round(0.5f * (box.top + box.bottom - hl.ecSize.height))
                               : std::round(0.5f * (box.top + box.bottom - std::min(labelH, roomH)) -
                                            hl.ecLabel.top);
        D2D1_RECT_F label = Offset(hl.ecLabel, x0, y0);
        label.bottom = label.top + std::min(labelH, roomH);
        if (!redrawOnly || Overlaps(*redrawOnly, label)) {
            g_dynBrush->SetColor(th.chromeTextLabel);
            g_rt->DrawTextW(kEmptyContainerText, (UINT32)wcslen(kEmptyContainerText),
                            g_fmtPillCenter, label, g_dynBrush);
        }
        swprintf_s(line, L"[editor] empty-hint kind=container idx=%d x=%d y=%d w=%d h=%d buttons=%d\n",
                   i, (int)label.left, (int)label.top, (int)(label.right - label.left),
                   (int)(label.bottom - label.top), whole ? kContainerPillCount : 0);
        if (traceOn) trace += line;
        ++shown;
        if (!whole) continue;
        for (int k = 0; k < kContainerPillCount && s_hintBtnCount < kMaxHintButtons; ++k) {
            HintButton& b = s_hintBtns[s_hintBtnCount];
            b.r = Offset(hl.ecPills[k], x0, y0);
            b.debugIdx = i;
            b.action   = kContainerPills[k].a;
            b.label    = kContainerPills[k].w;
            b.primary  = kContainerPills[k].primary;
            pill(b.r, b.label, b.primary, s_hintBtnCount);
            swprintf_s(line, L"[editor] empty-hint-button label=\"%ls\" idx=%d x=%d y=%d w=%d h=%d\n",
                       b.label, i, (int)b.r.left, (int)b.r.top, (int)(b.r.right - b.r.left),
                       (int)(b.r.bottom - b.r.top));
            if (traceOn) trace += line;
            ++s_hintBtnCount;
        }
    }

    // The empty strip: the invitation, below the strip, level with its left edge, sectionGap
    // (s24) under it; kept inside the canvas view.
    if (Editor_Structure_StripIsEmpty(p)) {
        const LayoutDebugRect& root = p.debugRects[0];
        const D2D1_RECT_F strip = toView(root.outerX, root.outerY, root.outerW, root.outerH);
        const float gap = EditorSpacing::s24;
        const float centered = 0.5f * (strip.left + strip.right - hl.invSize.width);
        float x0 = std::max(view.left + gap, std::min(centered, view.right - gap - hl.invSize.width));
        float y0 = strip.bottom + gap;
        if (y0 + hl.invSize.height > view.bottom - gap) y0 = strip.top - gap - hl.invSize.height;
        x0 = std::round(x0);
        y0 = std::round(y0);
        s_invitePanel = {x0, y0, x0 + hl.invSize.width, y0 + hl.invSize.height};
        s_inviteShown = true;
        const bool drawPanel = !redrawOnly ||
            Overlaps(*redrawOnly, Editor_GlassBounds(s_invitePanel, th.surfacePanel));
        if (drawPanel) {
            Editor_DrawFloatingGlass(s_invitePanel, EditorRadius::panel, th.surfacePanel,
                                     th.chromeWindowBg, 1.0f);
            g_dynBrush->SetColor(th.chromeText);
            g_rt->DrawTextW(kInviteTitle, (UINT32)wcslen(kInviteTitle), g_fmtModalTitle,
                            Offset(hl.invTitle, x0, y0), g_dynBrush);
            g_dynBrush->SetColor(th.chromeTextLabel);
            g_rt->DrawTextW(kInviteSub, (UINT32)wcslen(kInviteSub), g_fmtInspectorVal,
                            Offset(hl.invSub, x0, y0), g_dynBrush);
        }
        swprintf_s(line, L"[editor] empty-hint kind=strip x=%d y=%d w=%d h=%d\n",
                   (int)s_invitePanel.left, (int)s_invitePanel.top,
                   (int)(s_invitePanel.right - s_invitePanel.left),
                   (int)(s_invitePanel.bottom - s_invitePanel.top));
        if (traceOn) trace += line;
        for (int k = 0; k < kInvitePillCount && s_hintBtnCount < kMaxHintButtons; ++k) {
            HintButton& b = s_hintBtns[s_hintBtnCount];
            b.r = Offset(hl.invPills[k], x0, y0);
            b.debugIdx = 0;
            b.action   = kInvitePills[k].a;
            b.label    = kInvitePills[k].w;
            b.primary  = kInvitePills[k].primary;
            if (drawPanel) pill(b.r, b.label, b.primary, s_hintBtnCount);
            swprintf_s(line, L"[editor] empty-hint-button label=\"%ls\" idx=0 x=%d y=%d w=%d h=%d\n",
                       b.label, (int)b.r.left, (int)b.r.top, (int)(b.r.right - b.r.left),
                       (int)(b.r.bottom - b.r.top));
            if (traceOn) trace += line;
            ++s_hintBtnCount;
        }
    }
    g_rt->PopAxisAlignedClip();
    if (s_hintHover >= s_hintBtnCount) s_hintHover = -1;

    if (traceOn) {   // test trace, whenever the hints change
        static std::wstring s_last;
        if (trace.empty()) trace = L"[editor] empty-hint none\n";
        if (trace != s_last) {
            s_last = trace;
            Editor_InspectorTrace(trace.c_str());
        }
    }
}

// ============================================================================
// Where a dragged item will land (format 2 step 4, picture 28).
// ============================================================================
// Nothing reflows during the drag. The old place is dimmed with a dashed outline; the
// container that will take the item is outlined (its tag lights up in RenderSelectionTag);
// a bar in the gap shows where it goes, or the container's whole inside when it is empty;
// the item's name rides in a pill under the pointer, dimmed where it can't land.

namespace {
constexpr float kDropOldPlaceDim    = 0.55f;   // black over the old place
constexpr float kDropOldPlaceLine   = 0.70f;   // its dashed outline, of the select outline
constexpr float kDropMarkerPx       = 2.0f;    // the bar's thickness, screen px
constexpr float kDropMarkerDotPx    = 4.0f;    // the round ends' radius, screen px
constexpr float kDropGhostDim       = 0.45f;   // the pill where it can't land
ID2D1StrokeStyle* s_dropDash = nullptr;        // device-independent; made once
// The pill's label, laid out again only when the text or format changes.
std::wstring        s_ghostText;
IDWriteTextFormat*  s_ghostFormat = nullptr;
IDWriteTextLayout*  s_ghostLayout = nullptr;
float               s_ghostTextW  = 0.0f;
}  // namespace

void RenderDropLanding(const DisplayProfile& p)
{
    EditorDropVisual v;
    if (!g_rt || !g_dw || !g_dynBrush || !g_editorTheme || !g_fmtPillCenter ||
        !Editor_GetDropVisual(v)) return;
    const EditorTheme& th = *g_editorTheme;
    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    auto toView = [&](const D2D1_RECT_F& c) {
        return D2D1_RECT_F{std::round(vp.contentOrigin.x + c.left * s),
                           std::round(vp.contentOrigin.y + c.top * s),
                           std::round(vp.contentOrigin.x + c.right * s),
                           std::round(vp.contentOrigin.y + c.bottom * s)};
    };
    if (!s_dropDash && g_factory) {
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties();
        sp.dashStyle = D2D1_DASH_STYLE_DASH;
        g_factory->CreateStrokeStyle(sp, nullptr, 0, &s_dropDash);
    }
    g_rt->PushAxisAlignedClip(vp.viewportRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const float half = 0.5f * EditorStroke::hairline;

    // The old place.
    if (v.oldPlace.right > v.oldPlace.left) {
        const D2D1_RECT_F o = toView(v.oldPlace);
        g_dynBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, kDropOldPlaceDim));
        g_rt->FillRectangle(o, g_dynBrush);
        D2D1_COLOR_F line = th.selectOutline;
        line.a *= kDropOldPlaceLine;
        g_dynBrush->SetColor(line);
        g_rt->DrawRectangle({o.left + half, o.top + half, o.right - half, o.bottom - half},
                            g_dynBrush, EditorStroke::hairline, s_dropDash);
    }

    // The container that takes it, and the marker.
    D2D1_RECT_F markerView = {0, 0, 0, 0};
    if (v.ok && v.destIdx >= 0 && v.destIdx < (int)p.debugRects.size()) {
        const LayoutDebugRect& d = p.debugRects[(size_t)v.destIdx];
        const D2D1_RECT_F box = toView({d.outerX, d.outerY, d.outerX + d.outerW, d.outerY + d.outerH});
        g_dynBrush->SetColor(th.selectOutline);
        g_rt->DrawRectangle({box.left - half, box.top - half, box.right + half, box.bottom + half},
                            g_dynBrush, EditorStroke::hairline);
        g_dynBrush->SetColor(th.chromeText);
        const D2D1_RECT_F mk = toView(v.marker);
        if (v.markerIsBox) {
            const float h2 = 0.5f * kDropMarkerPx;
            markerView = mk;
            g_rt->DrawRectangle({mk.left + h2, mk.top + h2, mk.right - h2, mk.bottom - h2},
                                g_dynBrush, kDropMarkerPx);
        } else {
            const bool vertical = (mk.right - mk.left) < (mk.bottom - mk.top);
            const float h2 = 0.5f * kDropMarkerPx;
            markerView = vertical ? D2D1_RECT_F{mk.left - h2, mk.top, mk.left + h2, mk.bottom}
                                  : D2D1_RECT_F{mk.left, mk.top - h2, mk.right, mk.top + h2};
            g_rt->FillRectangle(markerView, g_dynBrush);
            const D2D1_POINT_2F a = D2D1::Point2F(mk.left, mk.top);
            const D2D1_POINT_2F b = vertical ? D2D1::Point2F(mk.left, mk.bottom) : D2D1::Point2F(mk.right, mk.top);
            g_rt->FillEllipse(D2D1::Ellipse(a, kDropMarkerDotPx, kDropMarkerDotPx), g_dynBrush);
            g_rt->FillEllipse(D2D1::Ellipse(b, kDropMarkerDotPx, kDropMarkerDotPx), g_dynBrush);
        }
    }

    // The pill under the pointer: the item's name, padded s12 each side, controlHeight tall,
    // s12 right of and below the pointer.
    const std::wstring_view label(v.label);
    if (!s_ghostLayout || s_ghostFormat != g_fmtPillCenter || s_ghostText != label) {
        if (s_ghostLayout) { s_ghostLayout->Release(); s_ghostLayout = nullptr; }
        s_ghostText.assign(label);
        s_ghostFormat = g_fmtPillCenter;
        s_ghostTextW  = 0.0f;
        constexpr float kMeasureRoom = 4096.0f;   // room DirectWrite measures the name in
        if (SUCCEEDED(g_dw->CreateTextLayout(s_ghostText.c_str(), (UINT32)s_ghostText.size(),
                                             g_fmtPillCenter, kMeasureRoom,
                                             EditorSize::controlHeight, &s_ghostLayout)) &&
            s_ghostLayout) {
            DWRITE_TEXT_METRICS tm{};
            s_ghostLayout->GetMetrics(&tm);
            s_ghostTextW = std::ceil(tm.widthIncludingTrailingWhitespace);
        }
    }
    const float padX = EditorSpacing::s12;
    const float gx = std::round(vp.contentOrigin.x + v.cursor.x * s) + EditorSpacing::s12;
    const float gy = std::round(vp.contentOrigin.y + v.cursor.y * s) + EditorSpacing::s12;
    const D2D1_RECT_F pill = {gx, gy, gx + s_ghostTextW + 2.0f * padX, gy + EditorSize::controlHeight};
    const PillBackgroundState state = {0.0f, false, false, v.ok ? 1.0f : kDropGhostDim};
    DrawLabeledPill(pill, s_ghostText.c_str(), GlassSpec(), state, th);
    g_rt->PopAxisAlignedClip();

    if (Editor_InspectorTraceEnabled()) {   // test trace: the marker on screen, on change
        static wchar_t s_last[200];
        wchar_t line[200];
        swprintf_s(line, L"[editor] drop-landing ok=%d dest=%d box=%d x=%d y=%d w=%d h=%d label=\"%ls\"\n",
                   v.ok ? 1 : 0, v.destIdx, v.markerIsBox ? 1 : 0, (int)markerView.left,
                   (int)markerView.top, (int)(markerView.right - markerView.left),
                   (int)(markerView.bottom - markerView.top), v.label);
        if (wcscmp(line, s_last) != 0) {
            wcscpy_s(s_last, line);
            Editor_InspectorTrace(line);
        }
    }
}

bool Editor_QuickBar_Inside(float px, float py)
{
    return (s_qbShown && PointIn(s_qbBar, px, py)) || EmptyHintsInside(px, py);
}

bool Editor_QuickBar_SetHover(float px, float py)
{
    const bool hintChanged = EmptyHintsSetHover(px, py);
    int hover = -1;
    if (s_qbShown && PointIn(s_qbBar, px, py)) {
        for (int i = 0; i < s_qbCount; ++i) {
            if (PointIn(s_qbRects[i], px, py)) { hover = i; break; }
        }
    }
    const bool changed = (hover != s_qbHover) || hintChanged;
    s_qbHover = hover;
    return changed;
}

bool Editor_QuickBar_HandleClick(HWND hwnd, float px, float py)
{
    if (!(s_qbShown && PointIn(s_qbBar, px, py))) return EmptyHintsHandleClick(hwnd, px, py);
    for (int i = 0; i < s_qbCount; ++i) {
        if (!PointIn(s_qbRects[i], px, py)) continue;
        const QuickPill& qp = s_qbPills[i];
        if (Editor_InspectorTraceEnabled()) {
            wchar_t line[96];
            swprintf_s(line, L"[editor] quickbar-action label=\"%ls\"\n", qp.label);
            Editor_InspectorTrace(line);
        }
        switch (qp.action) {
            case QuickAction::EditContent: Editor_ContentMode_Enter(hwnd);                     break;
            case QuickAction::Overlay:     Editor_Inspector_RevealSection(L"effects.overlay"); break;
            case QuickAction::Shadow:      Editor_Inspector_RevealSection(L"effects.shadow");  break;
            case QuickAction::Type:        Editor_Inspector_RevealSection(L"typography");      break;
            case QuickAction::Widget: {
                WidgetKind widget;
                if (Editor_Widget_FromSel(g_editorChromeSel, &widget))
                    Editor_Widget_RunAction(hwnd, widget, qp.widgetAction);
                break;
            }
            // The left panel's Add buttons: inside the selected container (or the strip).
            case QuickAction::AddZone:     Editor_DispatchRailCmd(hwnd, TRC_AddZone);          break;
            case QuickAction::AddContainer: Editor_DispatchRailCmd(hwnd, TRC_AddContainer);    break;
        }
        break;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;   // a click anywhere on the bar is the bar's, never the zone's under it
}

// ============================================================================
// Top bar.
// ============================================================================

// Compute the top bar's outer rect: the frame's top panel (phase 2a), slid down from above
// the window while it opens. Runtime mode keeps the legacy banner-aware float for the few
// paths that probe it while the bar slides out.
D2D1_RECT_F Editor_ToolbarRect(float winW, float winH)
{
    if (g_toolbarOpenT <= 0.0f) return {0, 0, 0, 0};
    const float t = Editor_EaseOutCubic(g_toolbarOpenT);
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    if (shell.active) {
        D2D1_RECT_F r = shell.toolbarSlot;
        const float slide = (1.0f - t) * r.bottom;
        r.top    -= slide;
        r.bottom -= slide;
        return r;
    }
    const float topAnchor = (g_lastBannerBottomY > 0.0f)
                              ? std::min(winH * 0.5f,
                                         g_lastBannerBottomY + kEditorBannerPadV)
                              : EditorSemantic::gapFrame;
    const float offTop = topAnchor - EditorSize::barHeight - EditorSemantic::gapFrame;
    const float top    = offTop + (topAnchor - offTop) * t;
    return {EditorSemantic::gapFrame, top,
            winW - EditorSemantic::gapFrame, top + EditorSize::barHeight};
}

bool Editor_PointInsideToolbar(float winW, float winH, float px, float py)
{
    if (g_toolbarOpenT <= 0.5f) return false;
    const D2D1_RECT_F r = Editor_ToolbarRect(winW, winH);
    return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
}

namespace {

// A control that is not available here: its word dims like a disabled pill's label.
constexpr float kModeUnavailableLabelAlpha = 0.55f;

// UTF-16 → UTF-8 for Clay's text elements.
std::string ChromeUtf8(const wchar_t* w)
{
    if (!w || !*w) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string s((size_t)(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

// Advance one pill's smoothed hover and return it eased. `slot` indexes g_toolbarPills.
float StepPillHover(int slot, bool hoverable, float dt)
{
    const float target = (g_toolbarHoverPill == slot && hoverable) ? 1.0f : 0.0f;
    g_toolbarPillHoverT[slot] = Editor_StepFade(g_toolbarPillHoverT[slot], target, dt,
                                                kToolbarHoverFadeSec);
    return Editor_EaseOutCubic(g_toolbarPillHoverT[slot]);
}

// Publish a pill's hit rect. cmd <= 0 means "not clickable this frame".
int PushPill(const D2D1_RECT_F& r, int cmd)
{
    if (g_toolbarPillCount >= kToolbarMaxPills) return -1;
    const int slot = g_toolbarPillCount++;
    g_toolbarPills[slot] = {r, cmd};
    return slot;
}

// A glass pill with a centered label. Returns nothing; the caller has pushed the hit rect.
void DrawLabeledPill(const D2D1_RECT_F& r, const wchar_t* label, PillBackgroundSpec spec,
                     const PillBackgroundState& state, const EditorTheme& th)
{
    spec.rect   = r;
    spec.radius = Editor_PillRadius(r);
    Editor_PillButton_DrawBackground(spec, state, th);
    g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, state, th));
    g_rt->DrawTextW(label, (UINT32)wcslen(label), g_fmtPillCenter, r, g_dynBrush);
}

// The same pill with its label already laid out in r's box (the quick bar keeps its labels).
void DrawLabeledPill(const D2D1_RECT_F& r, IDWriteTextLayout* label, PillBackgroundSpec spec,
                     const PillBackgroundState& state, const EditorTheme& th)
{
    spec.rect   = r;
    spec.radius = Editor_PillRadius(r);
    Editor_PillButton_DrawBackground(spec, state, th);
    g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, state, th));
    g_rt->DrawTextLayout({r.left, r.top}, label, g_dynBrush);
}

PillBackgroundSpec GlassSpec()
{
    return PillBackgroundSpec{ {0, 0, 0, 0}, 0.0f, PillVariant::Glass,
                               /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false };
}

// Test trace: a top bar control's words, whether it can be clicked, and its rect, whenever
// any of that changes.
void TraceBarRect(const wchar_t* label, bool live, const D2D1_RECT_F& r)
{
    if (!Editor_InspectorTraceEnabled()) return;
    static std::map<std::wstring, std::wstring> s_last;
    wchar_t line[200];
    swprintf_s(line, L"[editor] bar-rect label=\"%ls\" live=%d x=%d y=%d w=%d h=%d\n", label, live ? 1 : 0,
               (int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top));
    const std::wstring key = (label[0] == L'S' || label[0] == L'N') ? L"saved" : label;   // Saved / Not saved
    if (s_last[key] == line) return;
    s_last[key] = line;
    Editor_InspectorTrace(line);
}

// The Glazeline mark, from the exe's IDI_GLAZELINE_MARK icon. Made once for the box size and
// the target it was made on; released with the main target and rebuilt on the next draw.
Microsoft::WRL::ComPtr<ID2D1Bitmap> s_brandMark;
ID2D1RenderTarget* s_brandMarkTarget = nullptr;   // not owned; the target s_brandMark is for
int                s_brandMarkPx     = 0;         // icon size it was loaded at
bool               s_brandMarkFailed = false;     // don't retry every frame after a failure

constexpr float kDefaultDpi = 96.0f;   // D2D's unscaled DPI

ID2D1Bitmap* BrandMarkBitmap(const D2D1_RECT_F& r)
{
    float dpiX = kDefaultDpi, dpiY = kDefaultDpi;
    g_rt->GetDpi(&dpiX, &dpiY);
    const int px = (int)std::lround((r.right - r.left) * dpiX / kDefaultDpi);
    if (s_brandMark && s_brandMarkTarget == g_rt && s_brandMarkPx == px) return s_brandMark.Get();
    if (s_brandMarkFailed && s_brandMarkTarget == g_rt && s_brandMarkPx == px) return nullptr;

    s_brandMark.Reset();
    s_brandMarkTarget = g_rt;
    s_brandMarkPx     = px;
    s_brandMarkFailed = true;
    if (!g_wic || px <= 0) return nullptr;

    // LoadImageW picks the icon's closest size to px.
    HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_GLAZELINE_MARK),
                                   IMAGE_ICON, px, px, LR_DEFAULTCOLOR);
    if (!icon) return nullptr;
    Microsoft::WRL::ComPtr<IWICBitmap> wic;
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (SUCCEEDED(g_wic->CreateBitmapFromHICON(icon, &wic)) &&
        SUCCEEDED(g_wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(wic.Get(), GUID_WICPixelFormat32bppPBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeMedianCut)) &&
        SUCCEEDED(g_rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &s_brandMark))) {
        s_brandMarkFailed = false;
    }
    DestroyIcon(icon);
    return s_brandMark.Get();
}

void DrawBrandMark(const D2D1_RECT_F& r, float fade)
{
    if (ID2D1Bitmap* mark = BrandMarkBitmap(r)) {
        g_rt->DrawBitmap(mark, r, fade, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
}

void DrawChevron(const D2D1_RECT_F& r, float opacity)
{
    ID2D1Bitmap* chev = Render_LookupAssetBitmap(L"chevron-down.svg");
    if (chev) {
        g_rt->DrawBitmap(chev, r, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        g_rt->DrawTextW(L"▾", 1, g_fmtPillCenter, r, g_dynBrush);
    }
}

}  // namespace

void Editor_Chrome_ReleaseDeviceResources()
{
    s_brandMark.Reset();
    s_brandMarkTarget = nullptr;
    s_brandMarkPx     = 0;
    s_brandMarkFailed = false;
    ReleaseTagCache();
    ReleaseQuickBarCache();
    Editor_Surface_ReleaseDeviceResources();   // the cached shadow and glow masks
}

// Render the top bar. Hover state is tracked per pill with a short fade so quick mouse
// traversal doesn't flash.
void RenderToolbar(const DisplayProfile& p, float winW, float winH, float dt)
{
    if (!g_rt || !g_dynBrush || !g_fmtPillCenter || !g_fmtModalTitle) return;
    if (g_toolbarOpenT <= 0.001f) return;

    const D2D1_RECT_F outer = Editor_ToolbarRect(winW, winH);
    if (outer.right - outer.left < 120.0f) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(g_toolbarOpenT);
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    Editor_DrawGlass(outer, Editor_PillRadius(outer), th.surfaceChrome, fade);

    // ── Words on the bar ───────────────────────────────────────────────────
    struct Word { const wchar_t* w; const char* u8; int cmd; };
    static const Word kMenus[] = {
        { L"File", "File", kToolbarCmdMenuFirst + 0 }, { L"Edit", "Edit", kToolbarCmdMenuFirst + 1 },
        { L"View", "View", kToolbarCmdMenuFirst + 2 }, { L"Help", "Help", kToolbarCmdMenuFirst + 3 },
    };
    // The modes that can be chosen. Data joins them when it does something.
    static const Word kModes[] = {
        { L"Design", "Design", kCmdModeDesign }, { L"Content", "Content", kCmdModeContent },
    };
    const int kModeChosen = Editor_ContentMode_IsActive() ? 1 : 0;
    constexpr int kMenuCount = (int)(sizeof(kMenus) / sizeof(kMenus[0]));
    constexpr int kModeCount = (int)(sizeof(kModes) / sizeof(kModes[0]));

    // In Content mode Undo, Redo, the menus and the saved state work on the content; the
    // layout picker, the View menu and zoom don't apply there (the strip shows at actual
    // size) and show disabled, so nothing looks clickable and does nothing.
    const bool content = Editor_ContentMode_IsActive();
    const bool barLive = !content;
    const bool canUndo = content ? Editor_ContentPanel_CanUndo() : Editor_Undo_CanUndo(g_activeProfileIdx);
    const bool canRedo = content ? Editor_ContentPanel_CanRedo() : Editor_Undo_CanRedo(g_activeProfileIdx);
    const bool contentDirty = content && Editor_ContentPanel_HasUnsavedChanges();
    const int  dirty   = Persist_DirtyCount() + (contentDirty ? 1 : 0);

    // Dynamic words: kept static so Clay's string views outlive the pass.
    static std::wstring s_zoomW, s_savedW;
    static std::string  s_profileU8, s_zoomU8, s_savedU8;
    {
        wchar_t zb[16];
        swprintf_s(zb, L"%.0f%%", g_editorUserZoom * 100.0f);
        s_zoomW = zb;
        if (dirty == 0)      s_savedW = L"Saved";
        else if (dirty == 1) s_savedW = L"Not saved";
        else {
            wchar_t sb[48];
            swprintf_s(sb, contentDirty ? L"Not saved (%d files)" : L"Not saved (%d layouts)", dirty);
            s_savedW = sb;
        }
        s_profileU8 = ChromeUtf8(p.name.c_str());
        if (s_profileU8.empty()) s_profileU8 = " ";
        s_zoomU8  = ChromeUtf8(s_zoomW.c_str());
        s_savedU8 = ChromeUtf8(s_savedW.c_str());
    }

    // ── Layout (Clay) ──────────────────────────────────────────────────────
    // Tokens: bar padding s8 (EditorSpacing) with the brand inset another s8; gaps between
    // controls gapTight (s8); pills pad s16 on each side, menu titles s12; the mode switch
    // well pads s4 around segmentHeight pills spaced s4 (= controlHeight tall); the saved
    // state pads s12 with gapTight between dot and word.
    const uint16_t ctlH  = (uint16_t)EditorSize::controlHeight;
    const uint16_t s4    = (uint16_t)EditorSpacing::s4;
    const uint16_t s8    = (uint16_t)EditorSpacing::s8;
    const uint16_t s12   = (uint16_t)EditorSpacing::s12;
    const uint16_t s16   = (uint16_t)EditorSpacing::s16;
    const uint16_t gap   = (uint16_t)EditorSemantic::gapTight;
    Editor_Clay_Begin(outer);
    CLAY({ .id = CLAY_ID("tbRoot"),
           .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() },
                       .padding = { .left = s8, .right = s8, .top = s8, .bottom = s8 },
                       .childGap = gap,
                       .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
        CLAY({ .id = CLAY_ID("tbBrand"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                           .padding = { .left = s8, .right = s8 },
                           .childGap = gap,
                           .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
            CLAY({ .id = CLAY_ID("tbMark"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(EditorSize::brandMark),
                                           .height = CLAY_SIZING_FIXED(EditorSize::brandMark) } } }) {}
            CLAY({ .id = CLAY_ID("tbName"),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_GROW() } } }) {
                CLAY_TEXT(CLAY_STRING("Glazeline"),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_MODAL_TITLE, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
        CLAY({ .id = CLAY_ID("tbLayout"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                           .padding = { .left = s16, .right = s12 },
                           .childGap = gap,
                           .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
            CLAY({ .id = CLAY_ID("tbLayoutName"),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_GROW() } } }) {
                CLAY_TEXT(Editor_Clay_Str(s_profileU8.c_str()),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
            CLAY({ .id = CLAY_ID("tbLayoutChev"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(EditorSize::iconSize),
                                           .height = CLAY_SIZING_FIXED(EditorSize::iconSize) } } }) {}
        }
        CLAY({ .id = CLAY_ID("tbMenus"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) } } }) {
            for (int i = 0; i < kMenuCount; ++i) {
                CLAY({ .id = CLAY_IDI("tbMenu", i),
                       .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_GROW() },
                                   .padding = { .left = s12, .right = s12 },
                                   .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                    CLAY_TEXT(Editor_Clay_Str(kMenus[i].u8),
                              CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                }
            }
        }
        CLAY({ .id = CLAY_ID("tbSpaceL"),
               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() } } }) {}
        CLAY({ .id = CLAY_ID("tbModes"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                           .padding = CLAY_PADDING_ALL(s4),
                           .childGap = s4,
                           .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
            for (int i = 0; i < kModeCount; ++i) {
                CLAY({ .id = CLAY_IDI("tbMode", i),
                       .layout = { .sizing = { .width  = CLAY_SIZING_FIT(),
                                               .height = CLAY_SIZING_FIXED(EditorSize::segmentHeight) },
                                   .padding = { .left = s16, .right = s16 },
                                   .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                    CLAY_TEXT(Editor_Clay_Str(kModes[i].u8),
                              CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                }
            }
        }
        CLAY({ .id = CLAY_ID("tbSpaceR"),
               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() } } }) {}
        const char* actU8[3] = { "Undo", "Redo", s_zoomU8.c_str() };
        for (int i = 0; i < 3; ++i) {
            CLAY({ .id = CLAY_IDI("tbAct", i),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                               .padding = { .left = s16, .right = s16 },
                               .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                CLAY_TEXT(Editor_Clay_Str(actU8[i]),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
        CLAY({ .id = CLAY_ID("tbSaved"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                           .padding = { .left = s12, .right = s12 },
                           .childGap = gap,
                           .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
            CLAY({ .id = CLAY_ID("tbSavedDot"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(EditorSize::statusDot),
                                           .height = CLAY_SIZING_FIXED(EditorSize::statusDot) } } }) {}
            CLAY({ .id = CLAY_ID("tbSavedText"),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_GROW() } } }) {
                CLAY_TEXT(Editor_Clay_Str(s_savedU8.c_str()),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
    }
    Editor_Clay_End();

    // ── Paint and publish hit rects ────────────────────────────────────────
    g_toolbarPillCount = 0;

    // Logo and name.
    DrawBrandMark(Editor_Clay_RectById("tbMark"), fade);
    g_dynBrush->SetColor(alpha(th.chromeText, fade));
    g_rt->DrawTextW(L"Glazeline", 9, g_fmtModalTitle, Editor_Clay_RectById("tbName"), g_dynBrush);

    // Layout picker: the most important control, right after the name.
    {
        const D2D1_RECT_F pr = Editor_Clay_RectById("tbLayout");
        const float target = (barLive && g_toolbarHoverProfile == 1) ? 1.0f : 0.0f;
        g_toolbarProfileHoverT = Editor_StepFade(g_toolbarProfileHoverT, target, dt,
                                                  kToolbarHoverFadeSec);
        const float hv = Editor_EaseOutCubic(g_toolbarProfileHoverT);
        PillBackgroundSpec  spec  = GlassSpec();
        spec.rect = pr; spec.radius = Editor_PillRadius(pr);
        PillBackgroundState state = {hv, /*isActive=*/false, /*isDisabled=*/!barLive, fade};
        Editor_PillButton_DrawBackground(spec, state, th);
        g_dynBrush->SetColor(Editor_PillButton_LabelColor(spec, state, th));
        g_rt->DrawTextW(p.name.c_str(), (UINT32)p.name.size(), g_fmtPillCenter,
                        Editor_Clay_RectById("tbLayoutName"), g_dynBrush,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP);
        DrawChevron(Editor_Clay_RectById("tbLayoutChev"),
                    th.chromeTextSecondary.a * fade * (barLive ? 1.0f : kModeUnavailableLabelAlpha));
        g_toolbarProfileRect = barLive ? pr : D2D1_RECT_F{0, 0, 0, 0};
    }

    // Menu titles: nothing at rest, a glass pill on hover and while the menu is open.
    {
        const int openCmd = Editor_GetOpenMenuBarCmd();
        for (int i = 0; i < kMenuCount; ++i) {
            const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("tbMenu", (uint32_t)i);
            const bool live = barLive || kMenus[i].cmd != kToolbarCmdMenuView;
            TraceBarRect(kMenus[i].w, live, r);
            const int slot = PushPill(r, live ? kMenus[i].cmd : -1);
            if (slot < 0) break;
            const bool isOpen = live && (openCmd == kMenus[i].cmd);
            const float target = (live && (g_toolbarHoverPill == slot || isOpen)) ? 1.0f : 0.0f;
            g_toolbarPillHoverT[slot] = Editor_StepFade(g_toolbarPillHoverT[slot], target, dt,
                                                        kToolbarHoverFadeSec);
            PillBackgroundSpec spec = GlassSpec();
            spec.zeroAlphaIdle = true;
            spec.glassToggle   = true;
            PillBackgroundState state = {Editor_EaseOutCubic(g_toolbarPillHoverT[slot]),
                                         isOpen, /*isDisabled=*/!live, fade};
            DrawLabeledPill(r, kMenus[i].w, spec, state, th);
        }
    }

    // Mode switch: a well holding the modes; the current one is the white pill.
    {
        Editor_DrawSegmentWell(Editor_Clay_RectById("tbModes"), fade, th);
        for (int i = 0; i < kModeCount; ++i) {
            const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("tbMode", (uint32_t)i);
            const bool chosen = (i == kModeChosen);
            const int slot = PushPill(r, kModes[i].cmd);
            if (slot < 0) break;
            if (chosen) {
                PillBackgroundSpec spec = GlassSpec();
                spec.glassPrimary = true;
                PillBackgroundState state = {0.0f, /*isActive=*/true, /*isDisabled=*/false, fade};
                DrawLabeledPill(r, kModes[i].w, spec, state, th);
            } else {
                // The other mode: a plain label that lights up under the cursor.
                const float hv = StepPillHover(slot, true, dt);
                D2D1_COLOR_F c = th.chromeTextSecondary;
                c.a *= fade;
                const D2D1_COLOR_F h = th.chromeText;
                c.r += (h.r - c.r) * hv; c.g += (h.g - c.g) * hv; c.b += (h.b - c.b) * hv;
                g_dynBrush->SetColor(c);
                g_rt->DrawTextW(kModes[i].w, (UINT32)wcslen(kModes[i].w), g_fmtPillCenter, r,
                                g_dynBrush);
            }
        }
    }

    // Test trace: the mode switch's pills, and which is chosen, whenever that changes.
    if (Editor_InspectorTraceEnabled()) {
        static std::wstring s_lastModes;
        std::wstring all;
        for (int i = 0; i < kModeCount; ++i) {
            const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("tbMode", (uint32_t)i);
            wchar_t line[160];
            swprintf_s(line, L"[editor] mode-rect label=\"%ls\" chosen=%d x=%d y=%d w=%d h=%d\n",
                       kModes[i].w, (int)(i == kModeChosen), (int)r.left, (int)r.top,
                       (int)(r.right - r.left), (int)(r.bottom - r.top));
            all += line;
        }
        if (all != s_lastModes) {
            s_lastModes = all;
            Editor_InspectorTrace(all.c_str());
        }
    }

    // Undo, Redo, zoom: plain glass pills.
    {
        const wchar_t* actW[3]   = { L"Undo", L"Redo", s_zoomW.c_str() };
        const bool     actOn[3]  = { canUndo, canRedo, barLive };
        const int      actCmd[3] = { 12, 13, kToolbarCmdZoomMenu };
        for (int i = 0; i < 3; ++i) {
            const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("tbAct", (uint32_t)i);
            const int slot = PushPill(r, actOn[i] ? actCmd[i] : -1);
            if (slot < 0) break;
            const float hv = StepPillHover(slot, actOn[i], dt);
            PillBackgroundState state = {hv, /*isActive=*/false, /*isDisabled=*/!actOn[i], fade};
            DrawLabeledPill(r, actW[i], GlassSpec(), state, th);
            TraceBarRect(i == 2 ? L"Zoom" : actW[i], actOn[i], r);
        }
    }

    // Saved state: a status word with its dot. With unsaved changes it is a pill that saves
    // every changed layout (Save all, the same as File > Save all).
    {
        const D2D1_RECT_F r = Editor_Clay_RectById("tbSaved");
        const bool unsaved = dirty > 0;
        const int slot = PushPill(r, unsaved ? 40 : -1);
        if (slot >= 0 && unsaved) {
            const float hv = StepPillHover(slot, true, dt);
            PillBackgroundSpec spec = GlassSpec();
            spec.rect = r; spec.radius = Editor_PillRadius(r);
            PillBackgroundState state = {hv, false, false, fade};
            Editor_PillButton_DrawBackground(spec, state, th);
        }
        const D2D1_RECT_F dot = Editor_Clay_RectById("tbSavedDot");
        const float rad = 0.5f * (dot.right - dot.left);
        g_dynBrush->SetColor(alpha(unsaved ? th.statusBad : th.statusGood, fade));
        g_rt->FillEllipse({{dot.left + rad, dot.top + rad}, rad, rad}, g_dynBrush);
        g_dynBrush->SetColor(alpha(unsaved ? th.chromeText : th.chromeTextSecondary, fade));
        g_rt->DrawTextW(s_savedW.c_str(), (UINT32)s_savedW.size(), g_fmtPillCenter,
                        Editor_Clay_RectById("tbSavedText"), g_dynBrush);
        TraceBarRect(s_savedW.c_str(), unsaved, r);
    }
}

// ============================================================================
// Tool row.
// ============================================================================

// Compute the tool row's outer rect: the top of the frame's middle column (phase 2a). It
// fades in with its open tween; zero-area outside editor mode.
D2D1_RECT_F Editor_ToolRailRect(float winW, float winH)
{
    if (g_toolRailOpenT <= 0.0f) return {0, 0, 0, 0};
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    if (!shell.active) return {0, 0, 0, 0};
    return shell.toolRowSlot;
}

bool Editor_PointInsideToolRail(float winW, float winH, float px, float py)
{
    if (g_toolRailOpenT <= 0.5f) return false;
    const D2D1_RECT_F r = Editor_ToolRailRect(winW, winH);
    return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
}

// Compute the left panel's outer rect: the frame's left column, top bar to window bottom,
// slid in from the left while it opens. Zero-area outside editor mode.
D2D1_RECT_F Editor_LeftPanelRect(float winW, float winH)
{
    if (g_leftPanelOpenT <= 0.0f) return {0, 0, 0, 0};
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    if (!shell.active) return {0, 0, 0, 0};
    const float t = Editor_EaseOutCubic(g_leftPanelOpenT);
    D2D1_RECT_F r = shell.leftPanelSlot;
    const float slide = (1.0f - t) * r.right;
    r.left  -= slide;
    r.right -= slide;
    return r;
}

bool Editor_PointInsideLeftPanel(float winW, float winH, float px, float py)
{
    if (g_leftPanelOpenT <= 0.5f) return false;
    const D2D1_RECT_F r = Editor_LeftPanelRect(winW, winH);
    return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
}

// Dispatch tool-rail button presses. Cycle commands mirror the existing
// '['/']'/' \\' keyboard handlers; alignment placeholders are explicit
// no-ops with a debug-log breadcrumb so authors can see they were
// recognized (and we know we wired them up). Future alignment work fills
// these in without changing the rail surface.
void Editor_DispatchRailCmd(HWND hwnd, ToolRailCmd cmd)
{
    if (cmd == TRC_None || cmd == TRC_Select) return;  // active marker has no action
    DisplayProfile* prof = Editor_ActiveProfileMut();
    if (!prof) return;
    const auto& dr = prof->debugRects;
    const int n = (int)dr.size();
    if (n == 0 && (cmd == TRC_CyclePrev || cmd == TRC_CycleNext)) return;

    switch (cmd) {
        case TRC_CycleNext:
            g_selectedRectIdx = (g_selectedRectIdx < 0) ? 0
                              : (g_selectedRectIdx + 1) % n;
            break;
        case TRC_CyclePrev:
            g_selectedRectIdx = (g_selectedRectIdx <= 0) ? (n - 1)
                              : (g_selectedRectIdx - 1);
            break;
        case TRC_ClearSelection:
            g_selectedRectIdx = -1;
            break;
        case TRC_AddZone:
            // Route through the same Editor_AddZoneIntoSelected handler the
            // Edit menu cmd-30 path uses. The handler self-manages selection
            // (sets g_editorSelectIdx to the new zone's debugRect), undo
            // (Begin → mutate → ApplyFullLayoutPipeline → Commit), inspector
            // flush, and drag cancel. Skipping the post-switch selection
            // mirror below is deliberate — Editor_AddZoneIntoSelected wrote
            // the right g_editorSelectIdx already, and the mirror logic
            // would overwrite it from the stale g_selectedRectIdx.
            Editor_AddZoneIntoSelected(hwnd);
            return;
        case TRC_AddContainer:
            // Mirror of TRC_AddZone — same handler shape, same selection-
            // mirror-skip rationale. Editor_AddContainerIntoSelected sets
            // g_editorSelectIdx via pointer-identity match against the
            // new LayoutChild (containers have no zoneId).
            Editor_AddContainerIntoSelected(hwnd);
            return;
        case TRC_Delete:
            // Mirror of TRC_AddZone / TRC_AddContainer dispatch shape.
            // Editor_DeleteSelected self-manages selection (parent re-
            // selection post-recompile), undo (Begin → erase → Apply →
            // Commit), inspector flush, drag cancel, and root refusal.
            Editor_DeleteSelected(hwnd);
            return;
        case TRC_MoveBack:    Editor_MoveSelected(hwnd, -1);   return;
        case TRC_MoveForward: Editor_MoveSelected(hwnd, +1);   return;
        case TRC_Duplicate:   Editor_DuplicateSelected(hwnd);  return;
        default: return;
    }
    if (g_editorMode == EditorMode::LayoutEdit) {
        g_editorSelectIdx = g_selectedRectIdx;
        g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Render the tool row: labeled tools on the left, the view toggles on the right. The
// current tool (Select) is raised glass; the toggles use the glass toggle look.
void RenderToolRail(const DisplayProfile& p, float winW, float winH, float dt)
{
    (void)p;
    if (!g_rt || !g_dynBrush || !g_fmtPillCenter) return;
    if (g_toolRailOpenT <= 0.001f) return;

    const D2D1_RECT_F outer = Editor_ToolRailRect(winW, winH);
    if (outer.right - outer.left < 120.0f) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(g_toolRailOpenT);

    Editor_DrawGlass(outer, Editor_PillRadius(outer), th.surfaceChrome, fade);

    struct Toggle { const wchar_t* w; const char* u8; int cmd; bool on; bool disabled; };
    const Toggle allToggles[] = {
        { L"Labels",   "Labels",   4,  g_debugOverlay,            false },
        { L"Grid",     "Grid",     10, g_editorGrid,              false },
        { L"Gaps",     "Gaps",     11, g_editorGaps,              false },
        // Snapshot reads as on while a snapshot is held; clicking it again takes a new one.
        { L"Snapshot", "Snapshot", 6,  !g_snapshotPinned.empty(), false },
        // Diff: unavailable until a snapshot is held; on while the diff is shown.
        { L"Diff",     "Diff",     7,  g_snapshotShow,            g_snapshotPinned.empty() },
        { L"Developer view", "Developer view", kCmdDeveloperView, g_developerView, false },
    };
    constexpr int kAllToggleCount = (int)(sizeof(allToggles) / sizeof(allToggles[0]));
    // Snapshot and Diff live in the View menu, shown there only in Developer view; the row
    // has no room for them beside the Developer view switch at common window widths.
    Toggle toggles[kAllToggleCount];
    int toggleCount = 0;
    for (const Toggle& tg : allToggles) {
        const bool menuOnly = (tg.cmd == 6 || tg.cmd == 7);
        if (menuOnly) continue;
        toggles[toggleCount++] = tg;
    }

    // Tokens: row padding s8 on every side (barHeight = controlHeight + 2 × s8); gapTight
    // between pills; pills pad s16 on each side.
    const uint16_t ctlH = (uint16_t)EditorSize::controlHeight;
    const uint16_t s8   = (uint16_t)EditorSpacing::s8;
    const uint16_t s16  = (uint16_t)EditorSpacing::s16;
    const uint16_t gap  = (uint16_t)EditorSemantic::gapTight;
    const bool vertical = Editor_SelectedMovesVertically();
    Editor_Clay_Begin(outer);
    CLAY({ .id = CLAY_ID("trRoot"),
           .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() },
                       .padding = CLAY_PADDING_ALL(s8),
                       .childGap = gap,
                       .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
        for (int i = 0; i < kToolRailButtonCount; ++i) {
            CLAY({ .id = CLAY_IDI("trTool", i),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                               .padding = { .left = s16, .right = s16 },
                               .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                CLAY_TEXT(Editor_Clay_Str(ToolRailShown(i, vertical).labelU8),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
        CLAY({ .id = CLAY_ID("trSpace"),
               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() } } }) {}
        for (int i = 0; i < toggleCount; ++i) {
            CLAY({ .id = CLAY_IDI("trToggle", i),
                   .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                               .padding = { .left = s16, .right = s16 },
                               .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                CLAY_TEXT(Editor_Clay_Str(toggles[i].u8),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
    }
    Editor_Clay_End();

    // Tools.
    g_toolRailHitCount = 0;
    for (int i = 0; i < kToolRailButtonCount; ++i) {
        const ToolRailButton& b = ToolRailShown(i, vertical);
        const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("trTool", (uint32_t)i);
        const float target = (g_toolRailHoverBtn == i) ? 1.0f : 0.0f;
        g_toolRailBtnHoverT[i] = Editor_StepFade(g_toolRailBtnHoverT[i], target, dt,
                                                 kToolRailHoverFadeSec);
        PillBackgroundSpec spec = GlassSpec();
        // The current tool shows as an "on" toggle: raised glass.
        const bool current = (b.cmd == TRC_Select);
        spec.glassToggle = current;
        // Actions that can't apply to the selection (none, the root, an end slot) dim.
        bool unavailable = false;
        switch (b.cmd) {
            case TRC_MoveBack:    unavailable = !Editor_CanMoveSelected(-1);    break;
            case TRC_MoveForward: unavailable = !Editor_CanMoveSelected(+1);    break;
            case TRC_Duplicate:   unavailable = !Editor_CanDuplicateSelected(); break;
            case TRC_Delete:      unavailable = !Editor_CanDeleteSelected();    break;
            default: break;
        }
        PillBackgroundState state = {Editor_EaseOutCubic(g_toolRailBtnHoverT[i]), current,
                                     unavailable, fade};
        DrawLabeledPill(r, b.label, spec, state, th);
        if (g_toolRailHitCount < kToolRailMaxButtons) {
            g_toolRailHits[g_toolRailHitCount++] = {r, i};
        }
    }

    // Test trace: each tool's rect, whenever any of them moves.
    if (Editor_InspectorTraceEnabled()) {
        static std::wstring s_lastTools;
        std::wstring all;
        for (int j = 0; j < g_toolRailHitCount; ++j) {
            const D2D1_RECT_F& r = g_toolRailHits[j].r;
            wchar_t line[160];
            swprintf_s(line, L"[glazeline] tool-rect label=\"%ls\" x=%d y=%d w=%d h=%d\n",
                       ToolRailShown(g_toolRailHits[j].slot, vertical).label,
                       (int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top));
            all += line;
        }
        if (all != s_lastTools) {
            s_lastTools = all;
            Editor_InspectorTrace(all.c_str());
        }
    }

    // View toggles: published with the top bar's pills so they share its click dispatch.
    for (int i = 0; i < toggleCount; ++i) {
        const Toggle& tg = toggles[i];
        const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("trToggle", (uint32_t)i);
        const int slot = PushPill(r, tg.disabled ? -1 : tg.cmd);
        if (slot < 0) break;
        const float hv = StepPillHover(slot, !tg.disabled, dt);
        PillBackgroundSpec spec = GlassSpec();
        spec.glassToggle = true;
        PillBackgroundState state = {hv, tg.on, tg.disabled, fade};
        DrawLabeledPill(r, tg.w, spec, state, th);
    }

    // Test trace: the Developer view toggle's rect, whenever it moves.
    if (Editor_InspectorTraceEnabled()) {
        static std::wstring s_lastDevToggle;
        for (int i = 0; i < toggleCount; ++i) {
            if (toggles[i].cmd != kCmdDeveloperView) continue;
            const D2D1_RECT_F r = Editor_Clay_RectByIdIndex("trToggle", (uint32_t)i);
            wchar_t line[160];
            swprintf_s(line, L"[glazeline] tool-rect label=\"%ls\" x=%d y=%d w=%d h=%d\n",
                       toggles[i].w,
                       (int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top));
            if (s_lastDevToggle != line) {
                s_lastDevToggle = line;
                Editor_InspectorTrace(line);
            }
        }
    }

    // ── Tooltip ──────────────────────────────────────────────
    // Dwell-then-fade-in tooltip below the hovered tool. A hover change snaps the fade to 0
    // so a tooltip never carries over from the previous tool.
    if (g_toolRailHoverBtn != g_toolRailTooltipBtn) {
        g_toolRailTooltipBtn   = g_toolRailHoverBtn;
        g_toolRailTooltipDwell = g_animTime;
        g_toolRailTooltipT     = 0.0f;
    }
    const bool dwellMet = (g_toolRailTooltipBtn >= 0) &&
        ((g_animTime - g_toolRailTooltipDwell) >= (double)kEditorTooltipDwellSec);
    g_toolRailTooltipT = Editor_StepFade(g_toolRailTooltipT, dwellMet ? 1.0f : 0.0f, dt,
                                         kEditorTooltipFadeSec);
    if (g_toolRailTooltipT > 0.001f && g_toolRailHoverBtn >= 0 &&
        g_toolRailHoverBtn < kToolRailButtonCount)
    {
        const ToolRailButton& tb = ToolRailShown(g_toolRailHoverBtn, vertical);
        D2D1_RECT_F btnRect = {0, 0, 0, 0};
        for (int j = 0; j < g_toolRailHitCount; ++j) {
            if (g_toolRailHits[j].slot == g_toolRailHoverBtn) { btnRect = g_toolRailHits[j].r; break; }
        }
        if (tb.tooltip && tb.tooltip[0] && btnRect.right > btnRect.left) {
            const int tlen = (int)wcslen(tb.tooltip);
            // Width from DirectWrite's measure, plus the tooltip's inner padding.
            float textW = 0.0f;
            IDWriteTextLayout* lay = nullptr;
            if (g_dw && SUCCEEDED(g_dw->CreateTextLayout(tb.tooltip, (UINT32)tlen, g_fmtPillCenter,
                                                         10000.0f, kEditorTooltipHeightPx, &lay)) && lay) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(lay->GetMetrics(&m))) textW = m.width;
                lay->Release();
            }
            const float ttW = textW + 2.0f * kEditorTooltipPadXPx;
            const float ttX = btnRect.left;
            const float ttY = outer.bottom + EditorSemantic::gapTight;
            const D2D1_RECT_F ttR = {ttX, ttY, ttX + ttW, ttY + kEditorTooltipHeightPx};
            Editor_DrawTooltipPanel(ttR, tb.tooltip, tlen,
                                    Editor_EaseOutCubic(g_toolRailTooltipT) * fade);
        }
    }
}

// ============================================================================
// Read-only banner.
// ============================================================================
// An older layout whose layout section can't be read (IsLayoutReadOnly) opens read-only. A
// banner across the top of the canvas says so and why. Clay lays it out: the canvas view
// padded gapTight (s8), the banner as wide as that and as tall as its wrapped text, padded
// paddingPanel (s16). Floating glass, as the quick bar. The text and its layout are kept
// until the text or the view changes.
namespace {
std::wstring       s_roText;          // what the banner says
std::string        s_roTextU8;        // the same for Clay's measure (outlives the pass)
D2D1_RECT_F        s_roView = {};     // the view it was laid out in
D2D1_RECT_F        s_roRect = {};     // the banner
D2D1_POINT_2F      s_roTextAt = {};   // its text box's top left
IDWriteTextLayout* s_roLayout = nullptr;   // its text, laid out in the text box

void ReleaseReadOnlyBanner()
{
    if (s_roLayout) { s_roLayout->Release(); s_roLayout = nullptr; }
    s_roText.clear();
}

std::wstring ReadOnlyBannerText(const DisplayProfile& p)
{
    std::wstring why = p.layout.errors.empty() ? std::wstring(L"it isn't valid") : p.layout.errors.front();
    if (!why.empty() && why.back() == L'.') why.pop_back();
    return L"This layout can't be edited or saved: its layout section can't be read (" + why +
           L"). Fix the file by hand or start a new layout.";
}

bool LayOutReadOnlyBanner(const D2D1_RECT_F& view)
{
    const uint16_t s8  = (uint16_t)EditorSemantic::gapTight;
    const uint16_t s16 = (uint16_t)EditorSemantic::paddingPanel;
    Editor_Clay_Begin(view);
    CLAY({ .id = CLAY_ID("roView"),
           .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_GROW() },
                       .padding = CLAY_PADDING_ALL(s8) } }) {
        CLAY({ .id = CLAY_ID("roBanner"),
               .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() },
                           .padding = CLAY_PADDING_ALL(s16) } }) {
            CLAY({ .id = CLAY_ID("roText"),
                   .layout = { .sizing = { .width = CLAY_SIZING_GROW(), .height = CLAY_SIZING_FIT() } } }) {
                CLAY_TEXT(Editor_Clay_Str(s_roTextU8.c_str()),
                          CLAY_TEXT_CONFIG({ .fontId = EC_FONT_MODAL_BODY, .wrapMode = CLAY_TEXT_WRAP_WORDS }));
            }
        }
    }
    Editor_Clay_End();
    s_roRect = Editor_Clay_RectById("roBanner");
    const D2D1_RECT_F text = Editor_Clay_RectById("roText");
    if (text.right <= text.left || text.bottom <= text.top) return false;
    s_roTextAt = { text.left, text.top };
    if (FAILED(g_dw->CreateTextLayout(s_roText.c_str(), (UINT32)s_roText.size(), g_fmtInspectorVal,
                                      text.right - text.left, text.bottom - text.top, &s_roLayout)) ||
        !s_roLayout)
        return false;
    s_roLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    return true;
}
}  // namespace

void RenderReadOnlyBanner(const DisplayProfile& p, const D2D1_RECT_F* redrawOnly)
{
    if (!IsLayoutReadOnly(p) || !g_rt || !g_dw || !g_dynBrush || !g_fmtInspectorVal) {
        if (!s_roText.empty()) ReleaseReadOnlyBanner();
        return;
    }
    const D2D1_RECT_F view = Editor_ResolveViewport(g_rt->GetSize().width).viewportRect;
    const std::wstring text = ReadOnlyBannerText(p);
    if (text != s_roText || !SameRect(view, s_roView) || !s_roLayout) {
        ReleaseReadOnlyBanner();
        s_roText = text;
        const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
        s_roTextU8.assign((size_t)std::max(n, 0), '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), &s_roTextU8[0], n, nullptr, nullptr);
        s_roView = view;
        if (!LayOutReadOnlyBanner(view)) { ReleaseReadOnlyBanner(); return; }
        if (Editor_InspectorTraceEnabled()) {
            wchar_t pos[96];
            swprintf_s(pos, L"\" x=%d y=%d w=%d h=%d\n", (int)s_roRect.left, (int)s_roRect.top,
                       (int)(s_roRect.right - s_roRect.left), (int)(s_roRect.bottom - s_roRect.top));
            Editor_InspectorTrace((L"[editor] read-only banner text=\"" + s_roText + pos).c_str());
        }
    }
    const EditorTheme& th = *g_editorTheme;
    // A partial redraw draws the banner only when it reaches it.
    if (redrawOnly && !Overlaps(*redrawOnly, Editor_GlassBounds(s_roRect, th.surfacePanel))) return;
    g_rt->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    Editor_DrawFloatingGlass(s_roRect, EditorRadius::lg, th.surfacePanel, th.chromeWindowBg, 1.0f);
    g_dynBrush->SetColor(th.textPrimary);
    g_rt->DrawTextLayout(s_roTextAt, s_roLayout, g_dynBrush);
    g_rt->PopAxisAlignedClip();
}

// ============================================================================
// Sides on the canvas (format 2 step 6, pictures 24 and 27).
// ============================================================================
// Space: an item's margin, drawn like a gap (the Gaps layer's fill, theme gridGuide)
// over the band it covers: full height in an Across container, full width in a Stacked one.
// It shows whenever Gaps is on, or while its item is selected or hovered; under the pointer
// it brightens and gets an outline, and a click opens a small popover, "Space: left 24 px
// [Clear]". Clear removes that side's margin (Editor_ClearMargin: the dragging rule, one
// undo step); Esc or a click elsewhere closes it. Also here: the selected strip's handles
// (outside it) and the selected brand's or clock's, with their drag ghosts.

namespace {
struct SpaceRef {
    LayoutChild* item = nullptr;
    ItemSide     side = ItemSide::Left;
    bool operator==(const SpaceRef& o) const { return item == o.item && side == o.side; }
};
std::vector<MarginBand> s_bands;          // this frame's bands (Editor_Side_MarginBands)
SpaceRef    s_spaceHover;                  // the band under the pointer
struct SpacePop {
    bool     open = false;
    SpaceRef ref;
} s_pop;
// The popover's layout, kept until its words or place change.
struct SpacePopLayout {
    bool         valid = false;
    std::wstring value;                    // "left 24 px"
    IDWriteTextFormat* format = nullptr;
    D2D1_RECT_F  panel{}, label{}, valueR{}, clear{};
} s_popLayout;
bool        s_popShown      = false;
bool        s_popClearHover = false;
D2D1_RECT_F s_popPanelAt{}, s_popClearAt{};   // where the popover and its Clear were drawn

const wchar_t kSpaceWords[]       = L"Space:";
const wchar_t kSpaceClearWords[]  = L"Clear";
const wchar_t* const kSideWords[4] = {L"left", L"top", L"right", L"bottom"};

// The hovered band's fill is the Gaps fill this much stronger; its outline is white at this alpha.
constexpr float kSpaceHoverFillGain = 2.0f;
constexpr float kSpaceHoverEdgeAlpha = 0.6f;

bool SpaceItemSelected(const DisplayProfile& p, const LayoutChild* item)
{
    if (g_editorSelectIdx >= 0 && g_editorSelectIdx < (int)p.debugRects.size())
        return p.debugRects[(size_t)g_editorSelectIdx].editChild == item;
    if (item->widget == StripWidget::Brand) return g_editorChromeSel == EditorChromeSel::Brand;
    if (item->widget == StripWidget::Clock) return g_editorChromeSel == EditorChromeSel::Clock;
    return false;
}

bool SpaceItemHovered(const DisplayProfile& p, const LayoutChild* item)
{
    return g_editorHoverIdx >= 0 && g_editorHoverIdx < (int)p.debugRects.size() &&
           p.debugRects[(size_t)g_editorHoverIdx].editChild == item;
}

bool SidesDragActive()
{
    return g_editorDragKind != EditorDragKind::None || Editor_IsDragActive() ||
           Editor_ChromeDragActive() || Editor_StripDragAxis() != 0;
}

bool SpaceBandShown(const DisplayProfile& p, const MarginBand& b)
{
    const SpaceRef ref{b.item, b.side};
    return g_editorGaps || SpaceItemSelected(p, b.item) || SpaceItemHovered(p, b.item) ||
           ref == s_spaceHover || (s_pop.open && ref == s_pop.ref);
}

const MarginBand* FindBand(const SpaceRef& ref)
{
    for (const MarginBand& b : s_bands)
        if (b.item == ref.item && b.side == ref.side) return &b;
    return nullptr;
}

// The band that shows under a canvas point (none during a drag).
const MarginBand* ShownBandAt(const DisplayProfile& p, float cx, float cy)
{
    if (SidesDragActive()) return nullptr;
    for (const MarginBand& b : s_bands) {
        if (cx < b.l || cx > b.r || cy < b.t || cy > b.b) continue;
        if (SpaceBandShown(p, b)) return &b;
    }
    return nullptr;
}

D2D1_RECT_F BandToScreen(const MarginBand& b)
{
    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    return {vp.contentOrigin.x + b.l * s, vp.contentOrigin.y + b.t * s,
            vp.contentOrigin.x + b.r * s, vp.contentOrigin.y + b.b * s};
}

void DrawSpaceBands(const DisplayProfile& p, float zInv)
{
    Editor_Side_MarginBands(p, s_bands);
    if (s_spaceHover.item && !FindBand(s_spaceHover)) s_spaceHover = SpaceRef{};
    const bool dragging = SidesDragActive();
    const EditorTheme& th = *g_editorTheme;
    std::wstring trace;
    const bool traceOn = Editor_InspectorTraceEnabled();
    for (const MarginBand& b : s_bands) {
        const bool shown = !dragging && SpaceBandShown(p, b);
        const bool hover = shown && SpaceRef{b.item, b.side} == s_spaceHover;
        if (shown) {
            const D2D1_RECT_F r = {b.l, b.t, b.r, b.b};
            D2D1_COLOR_F fill = th.gridGuide;
            if (hover) fill.a = std::min(1.0f, fill.a * kSpaceHoverFillGain);
            g_dynBrush->SetColor(fill);
            g_rt->FillRectangle(r, g_dynBrush);
            if (hover) {
                const float sw = EditorStroke::hairline * zInv;
                const D2D1_RECT_F e = {r.left + 0.5f * sw, r.top + 0.5f * sw, r.right - 0.5f * sw, r.bottom - 0.5f * sw};
                g_dynBrush->SetColor({1.0f, 1.0f, 1.0f, kSpaceHoverEdgeAlpha});
                if (e.right > e.left && e.bottom > e.top) g_rt->DrawRectangle(e, g_dynBrush, sw);
            }
        }
        if (traceOn) {
            const D2D1_RECT_F sr = BandToScreen(b);
            wchar_t line[200];
            swprintf_s(line, L"[editor] margin-band item=\"%ls\" side=%ls px=%g x=%d y=%d w=%d h=%d shown=%d hover=%d\n",
                       Editor_Side_ItemName(*b.item).c_str(), kSideWords[(int)b.side], b.px,
                       (int)std::lround(sr.left), (int)std::lround(sr.top),
                       (int)std::lround(sr.right - sr.left), (int)std::lround(sr.bottom - sr.top),
                       shown ? 1 : 0, hover ? 1 : 0);
            trace += line;
        }
    }
    if (traceOn) {
        static std::wstring s_last;
        if (trace.empty()) trace = L"[editor] margin-band none\n";
        if (trace != s_last) {
            s_last = trace;
            Editor_InspectorTrace(trace.c_str());
        }
    }
}

bool LayOutSpacePop(SpacePopLayout& L, const std::string& valueU8)
{
    // Tokens: the panel pads s16 on the left, s8 elsewhere (the pill sits s8 from the
    // edge); s12 between the words, the value and the pill; the pill is controlHeight
    // tall and pads s12 each side.
    const uint16_t ctlH = (uint16_t)EditorSize::controlHeight;
    const uint16_t s8   = (uint16_t)EditorSpacing::s8;
    const uint16_t s12  = (uint16_t)EditorSpacing::s12;
    const uint16_t s16  = (uint16_t)EditorSpacing::s16;
    constexpr float kLayoutRoom = 4096.0f;   // room Clay measures in; the panel hugs
    Editor_Clay_Begin({0.0f, 0.0f, kLayoutRoom, kLayoutRoom});
    CLAY({ .id = CLAY_ID("spPanel"),
           .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() },
                       .padding = { .left = s16, .right = s8, .top = s8, .bottom = s8 },
                       .childGap = s12,
                       .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
        CLAY({ .id = CLAY_ID("spLabel"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() } } }) {
            CLAY_TEXT(CLAY_STRING("Space:"),
                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_INSPECTOR_VAL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
        CLAY({ .id = CLAY_ID("spValue"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIT() } } }) {
            CLAY_TEXT(Editor_Clay_Str(valueU8.c_str()),
                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_INSPECTOR_VAL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
        CLAY({ .id = CLAY_ID("spClear"),
               .layout = { .sizing = { .width = CLAY_SIZING_FIT(), .height = CLAY_SIZING_FIXED(ctlH) },
                           .padding = { .left = s12, .right = s12 },
                           .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
            CLAY_TEXT(CLAY_STRING("Clear"),
                      CLAY_TEXT_CONFIG({ .fontId = EC_FONT_PILL, .wrapMode = CLAY_TEXT_WRAP_NONE }));
        }
    }
    Editor_Clay_End();
    const D2D1_RECT_F panel = Editor_Clay_RectById("spPanel");
    if (panel.right <= panel.left) return false;
    L.panel  = panel;
    L.label  = Editor_Clay_RectById("spLabel");
    L.valueR = Editor_Clay_RectById("spValue");
    L.clear  = Editor_Clay_RectById("spClear");
    return true;
}

void CloseSpacePop()
{
    s_pop = SpacePop{};
    s_popShown = false;
    s_popClearHover = false;
}
}  // namespace

void Editor_DrawSideHandle(const D2D1_RECT_F& frame, ItemSide side, bool outside, float alpha)
{
    if (!g_rt || !g_dynBrush || alpha <= 0.0f) return;
    // In device pixels, snapped as the selection frame's box is, so the pill lies flush
    // with the box (and the frame line just outside it stays exact) at every zoom.
    D2D1_MATRIX_3X2_F m;
    g_rt->GetTransform(&m);
    const D2D1_RECT_F b = { std::round(m._11 * frame.left  + m._31), std::round(m._22 * frame.top    + m._32),
                            std::round(m._11 * frame.right + m._31), std::round(m._22 * frame.bottom + m._32) };
    if (b.right <= b.left || b.bottom <= b.top) return;
    const float t  = kEditorSideHandleThickness;
    const bool upright = side == ItemSide::Left || side == ItemSide::Right;
    const float len = std::min(kEditorSideHandleLength, upright ? b.bottom - b.top : b.right - b.left);
    const float mx = std::round(0.5f * (b.left + b.right)), my = std::round(0.5f * (b.top + b.bottom));
    const float h0 = std::round(0.5f * len);
    D2D1_RECT_F r = {0, 0, 0, 0};
    switch (side) {
        case ItemSide::Left:   { const float x = outside ? b.left - t : b.left;    r = {x, my - h0, x + t, my - h0 + len}; break; }
        case ItemSide::Right:  { const float x = outside ? b.right : b.right - t;  r = {x, my - h0, x + t, my - h0 + len}; break; }
        case ItemSide::Top:    { const float y = outside ? b.top - t : b.top;      r = {mx - h0, y, mx - h0 + len, y + t}; break; }
        case ItemSide::Bottom: { const float y = outside ? b.bottom : b.bottom - t; r = {mx - h0, y, mx - h0 + len, y + t}; break; }
    }
    const float radius = 0.5f * std::min(r.right - r.left, r.bottom - r.top);   // a full pill
    g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    // Two tones, so it reads on any item: a near-opaque dark pill, then a white core one
    // hairline inside it. On a dark item the white core carries it; on a light item the dark
    // ring does. Both stay inside the pill's rect (it never grows onto the content beside it).
    constexpr float kHandleRingAlpha = 0.90f;   // the dark ring: near black, near opaque
    constexpr float kHandleCoreAlpha = 1.00f;   // the white core: solid
    g_dynBrush->SetColor({0.0f, 0.0f, 0.0f, kHandleRingAlpha * alpha});
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), g_dynBrush);
    const float ring = EditorStroke::hairline;
    const D2D1_RECT_F core = {r.left + ring, r.top + ring, r.right - ring, r.bottom - ring};
    g_dynBrush->SetColor({1.0f, 1.0f, 1.0f, kHandleCoreAlpha * alpha});
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(core, radius - ring, radius - ring), g_dynBrush);
    g_rt->SetTransform(m);
}

void Editor_DrawSideChrome(const DisplayProfile& p, float selectEase, float handleZInv)
{
    if (!g_rt || !g_dynBrush) return;
    DrawSpaceBands(p, handleZInv);
    const EditorTheme& th = *g_editorTheme;

    // The selected strip: a handle just outside the edge near the pointer (or being dragged).
    if (Editor_RootSelected()) {
        const float aw = ArtboardWidth(), ah = ArtboardHeight();
        const int axis = Editor_StripDragAxis();
        if (axis != 0)
            DrawEditorPanel(Editor_StripPreviewRect(), th.dragFill, th.dragEdge, /*radius=*/0.0f, /*strokeW=*/2.0f);
        // Axis 1 right, 2 bottom, 3 left, 4 top.
        const ItemSide sides[4] = {ItemSide::Right, ItemSide::Bottom, ItemSide::Left, ItemSide::Top};
        for (int a = 1; a <= 4; ++a) {
            if (a != Editor_HoveredStripAxis() && a != axis) continue;
            Editor_DrawSideHandle({0.0f, 0.0f, aw, ah}, sides[a - 1], /*outside=*/true, selectEase);
        }
    }

    // The selected brand or clock: its frame, and a handle on the side near the pointer.
    if (g_editorChromeSel != EditorChromeSel::None && g_editorSelectIdx < 0) {
        D2D1_RECT_F r = Editor_ChromeRect(g_editorChromeSel);
        if (r.right > r.left) {
            if (Editor_ChromeDragActive()) {
                r = Editor_ChromePreviewRect();
                DrawEditorPanel(r, th.dragFill, th.dragEdge, /*radius=*/0.0f, /*strokeW=*/2.0f);
            }
            Editor_DrawSelectionFrame(r, selectEase);
            const int side = Editor_ChromeDragActive() ? Editor_ChromeDragSide() : Editor_HoveredWidgetSide();
            // Inside the widget, so it never covers the content beside it.
            if (side != 0 && Editor_ChromeResizable(g_editorChromeSel))
                Editor_DrawSideHandle(r, (ItemSide)(side - 1), /*outside=*/false, 1.0f);
        }
    }
}

void RenderSpaceBeforePop(const DisplayProfile& p)
{
    (void)p;
    s_popShown = false;
    if (!s_pop.open || !g_rt || !g_dw || !g_dynBrush || !g_fmtInspectorVal || !g_fmtPillCenter) return;
    const MarginBand* b = FindBand(s_pop.ref);
    if (!b || SidesDragActive()) { CloseSpacePop(); return; }
    wchar_t value[32];
    swprintf_s(value, L"%ls %g px", kSideWords[(int)b->side], b->px);
    const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
    const D2D1_RECT_F view = vp.viewportRect;
    const D2D1_RECT_F band = BandToScreen(*b);
    SpacePopLayout& L = s_popLayout;
    if (!L.valid || L.value != value || L.format != g_fmtInspectorVal) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
        std::string u8((size_t)std::max(n - 1, 0), '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, value, -1, &u8[0], n, nullptr, nullptr);
        L.valid = LayOutSpacePop(L, u8);
        if (!L.valid) return;
        L.value  = value;
        L.format = g_fmtInspectorVal;
    }
    // Below the band, gapTight (s8) under it, level with its left edge; above it when there
    // is no room below; kept inside the canvas view.
    const float gap = EditorSemantic::gapTight;
    const float pw = L.panel.right - L.panel.left, ph = L.panel.bottom - L.panel.top;
    float top = band.bottom + gap;
    if (top + ph > view.bottom - gap) top = band.top - gap - ph;
    top = std::round(std::max(view.top + gap, std::min(top, view.bottom - gap - ph)));
    const float left = std::round(std::max(view.left + gap, std::min(band.left, view.right - gap - pw)));
    const float dx = left - L.panel.left, dy = top - L.panel.top;
    auto at = [&](const D2D1_RECT_F& r) { return D2D1_RECT_F{r.left + dx, r.top + dy, r.right + dx, r.bottom + dy}; };
    const D2D1_RECT_F panel = at(L.panel), label = at(L.label), valueR = at(L.valueR), clear = at(L.clear);

    const EditorTheme& th = *g_editorTheme;
    g_rt->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    Editor_DrawFloatingGlass(panel, Editor_PillRadius(panel), th.surfacePanel, th.chromeWindowBg, 1.0f);
    g_dynBrush->SetColor(th.chromeTextSecondary);
    g_rt->DrawTextW(kSpaceWords, (UINT32)wcslen(kSpaceWords), g_fmtInspectorVal, label, g_dynBrush);
    g_dynBrush->SetColor(th.chromeText);
    g_rt->DrawTextW(value, (UINT32)wcslen(value), g_fmtInspectorVal, valueR, g_dynBrush);
    const PillBackgroundState state = {s_popClearHover ? 1.0f : 0.0f, false, false, 1.0f};
    DrawLabeledPill(clear, kSpaceClearWords, GlassSpec(), state, th);
    g_rt->PopAxisAlignedClip();
    s_popShown   = true;
    s_popPanelAt = panel;
    s_popClearAt = clear;
    if (Editor_InspectorTraceEnabled()) {
        static std::wstring s_last;
        wchar_t line[300];
        swprintf_s(line, L"[editor] margin-pop item=\"%ls\" side=%ls px=%g clear_x=%d clear_y=%d clear_w=%d clear_h=%d text=\"%ls %ls\"\n",
                   Editor_Side_ItemName(*b->item).c_str(), kSideWords[(int)b->side], b->px,
                   (int)clear.left, (int)clear.top, (int)(clear.right - clear.left), (int)(clear.bottom - clear.top),
                   kSpaceWords, value);
        if (s_last != line) { s_last = line; Editor_InspectorTrace(line); }
    }
}
bool Editor_SpaceBefore_OnMouseMove(const DisplayProfile& p, bool inInterior, float cx, float cy)
{
    SpaceRef hover;
    if (inInterior)
        if (const MarginBand* b = ShownBandAt(p, cx, cy)) hover = SpaceRef{b->item, b->side};
    bool clearHover = false;
    if (s_popShown && g_rt) {
        const EditorViewport vp = Editor_ResolveViewport(g_rt->GetSize().width);
        const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
        const float px = vp.contentOrigin.x + cx * s, py = vp.contentOrigin.y + cy * s;
        clearHover = PointIn(s_popClearAt, px, py);
    }
    const bool changed = !(hover == s_spaceHover) || clearHover != s_popClearHover;
    s_spaceHover    = hover;
    s_popClearHover = clearHover;
    return changed;
}

bool Editor_SpaceBefore_ClearHover()
{
    const bool changed = s_spaceHover.item != nullptr || s_popClearHover;
    s_spaceHover    = SpaceRef{};
    s_popClearHover = false;
    return changed;
}

bool Editor_SpaceBefore_PopOpen() { return s_pop.open; }

bool Editor_SpaceBefore_OnPopClick(HWND hwnd, POINT pt)
{
    if (s_pop.open) {
        const float px = (float)pt.x, py = (float)pt.y;
        if (s_popShown && PointIn(s_popClearAt, px, py)) {
            const SpaceRef ref = s_pop.ref;
            CloseSpacePop();
            Editor_ClearMargin(hwnd, ref.item, ref.side, /*allSides=*/false);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        if (s_popShown && PointIn(s_popPanelAt, px, py)) return true;
        // A click elsewhere closes it and goes on to whatever is there.
        CloseSpacePop();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return false;
}

bool Editor_SpaceBefore_BandAt(const DisplayProfile& p, float cx, float cy)
{
    return ShownBandAt(p, cx, cy) != nullptr;
}

bool Editor_SpaceBefore_OnBandClick(HWND hwnd, float cx, float cy)
{
    const DisplayProfile* p = Editor_ActiveProfileMut();
    const MarginBand* b = p ? ShownBandAt(*p, cx, cy) : nullptr;
    if (!b) return false;
    s_pop.open = true;
    s_pop.ref  = SpaceRef{b->item, b->side};
    if (Editor_InspectorTraceEnabled()) {
        wchar_t line[160];
        swprintf_s(line, L"[editor] margin-pop-open item=\"%ls\" side=%ls px=%g\n",
                   Editor_Side_ItemName(*b->item).c_str(), kSideWords[(int)b->side], b->px);
        Editor_InspectorTrace(line);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_SpaceBefore_OnKeyDown(HWND hwnd, WPARAM key)
{
    if (key != VK_ESCAPE || !s_pop.open) return false;
    CloseSpacePop();
    if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(L"[editor] margin-pop-close\n");
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}