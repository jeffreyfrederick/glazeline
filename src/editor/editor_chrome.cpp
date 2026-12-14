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

#include <algorithm>
#include <cmath>
#include <cstdio>     // swprintf_s
#include <cwchar>
#include <string>

#include "editor_theme.h"      // EditorTheme, g_editorTheme
#include "editor_design_system.h"  // migration: EditorSize / EditorSemantic / EditorSpacing / EditorRadius tokens
#include "editor_pill.h"       // PillButton primitive + Editor_FillPillGradient
#include "editor_shell.h"      // EditorShell, Editor_ResolveShell, g_editorMode
#include "editor_constants.h"  // Editor_StepFade, Editor_EaseOutCubic
#include "editor_input.h"      // g_editorSelectIdx, g_editorHoverIdx,
                               // g_editorSelectT, Editor_ActiveProfileMut,
                               // g_activeProfileIdx
#include "editor_persist.h"     // Persist_DirtyCount,
#include "editor_undo.h"       // Editor_Undo_CanUndo / CanRedo
                               // Persist_IsProfileDirty, Persist_DirtyProfileNames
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
// cross-file. Local alias preserves the surface-specific name. kInspectorRightGapPx also
// promoted to editor_chrome.h (cross-file reserve consumer); kept here in spirit via the
// header include.
static constexpr float kInspectorWidthPx         = EditorSize::inspectorWidth;
static constexpr float kInspectorTopGapPx        = EditorSpacing::s4;
static constexpr float kInspectorBottomReservePx = EditorSpacing::s24;   // footer-legend reserve

// Editor open / inspector open progress. 0..1, stepped per-frame in
// main.cpp's Render() against g_editorMode. Inspector survives a brief
// moment after editor exit so the slide-out animates rather than snapping.
float g_inspectorOpenT = 0.0f;

// ============================================================================
// Status strip — bottom-docked glass strip with state breadcrumb + FPS.
// ============================================================================
//
// Replaces the legacy footer legend (which keeps its current behavior when editor mode is
// OFF) with a calm state surface: active profile, selection breadcrumb, FPS. Slides in/out
// alongside the inspector.
static constexpr float kStatusStripLeftPadPx    = 16.0f;
static constexpr float kStatusStripRightPadPx   = 16.0f;
static constexpr float kStatusStripSegmentGapPx = 18.0f;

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
// Toolbar — top-docked glass strip with pill toggles + profile selector.
// ============================================================================
//
// Compact glass toolbar at the top of the client area, REPLACING the prior editor banner.
// Left: ●/○ dirty pip + "EDITOR" badge. Middle: pill toggle buttons (Overlay / Snapshot /
// Diff). Right: clickable profile selector that opens the existing profile submenu. Each
// pill dispatches to the existing menu command ID path so the right-click menu and the
// toolbar share a single behavior implementation — no parallel command surface. Toolbar
// geometry that maps cleanly to design-system tokens (height, top gap, side margin, pill
// gap, segment gap, panel radius, hairline inset) references those tokens directly at the
// call sites — no local alias maintained. The constants below remain local because no
// semantic token cleanly fits their surface-specific intent.
static constexpr float kToolbarPillH          = 24.0f;
// Height/2 invariant: pills are half-round. Design-system equivalent is
// EditorRadius::lg = 12; deriving from kToolbarPillH preserves the invariant
// if pill height ever changes again.
static constexpr float kToolbarPillRadius     = kToolbarPillH * 0.5f;
// symmetric internal padding kToolbarPillPadXPx on each side guarantees optical centering
// regardless of glyph width via centered text formats. Width = text + 2*PadX; height =
// kToolbarPillH. Chevron-bearing chips (profile selector) add kToolbarChevronWPx on the
// trailing edge for the affordance. No semantic token cleanly fits "pill inner pad X";
// value equals EditorSpacing::s16.
static constexpr float kToolbarPillPadXPx     = EditorSpacing::s16;
static constexpr float kToolbarChevronWPx     = 24.0f;     // value = EditorSpacing::s24
static constexpr float kEditorBadgeWidthPx    = 72.0f;     // promoted from nested scope at the badge-cluster render site
static constexpr float kToolbarOffscreenPadPx = EditorSpacing::s8;   // slide-in start offset above the docked top
static constexpr float kToolbarPipWidthPx     = EditorSpacing::s12;  // dirty-pip glyph rect width (4-grid)
static constexpr float kToolbarHoverFadeSec   = 0.10f;     // animation timing (strictness-rule exception)
float g_toolbarOpenT = 0.0f;
// Per-button hover indices into the pills laid out this frame. -1 = no hover.
// Index spaces are separate for pills vs the profile selector to keep their
// hover/click logic disjoint.
int          g_toolbarHoverPill = -1;
int          g_toolbarHoverProfile = 0;  // 0/1 (the profile selector chip)
// Per-pill smoothed hover-T (independent fade-in/out per pill). Indexed by
// the pill's slot in the toolbar layout. Stepped each frame in the toolbar
// render pass against (hover == idx ? 1.0 : 0.0).
static float g_toolbarPillHoverT[kToolbarMaxPills] = {};
static float g_toolbarProfileHoverT = 0.0f;

// Pill click hit-test rects, published by RenderToolbar for the WndProc
// to consume on WM_LBUTTONDOWN. Re-populated every frame so resize /
// inspector dodge stays in sync with what the user sees.
ToolbarPillRect g_toolbarPills[kToolbarMaxPills] = {};
int             g_toolbarPillCount = 0;
D2D1_RECT_F     g_toolbarProfileRect = {0, 0, 0, 0};
D2D1_RECT_F     g_statusSaveBtnRect  = {0, 0, 0, 0};

// ============================================================================
// Tool rail — left-docked vertical glyph button strip.
// ============================================================================
//
// Houses minimal interaction "tools" — in v1 the only real tool is Select (the existing
// click + drag-handles workflow), so the rail focuses on surfacing the selection-cycling
// keys (] / [ / \) as glanceable buttons. Future alignment / spacing tools land in this
// same rail without changing the visual vocabulary.
static constexpr float kToolRailButtonH       = 32.0f;
static constexpr float kToolRailButtonRadius  = 8.0f;
static constexpr float kToolRailButtonGapY    = 4.0f;
static constexpr float kToolRailSectionGapY   = 10.0f;
static constexpr float kToolRailTopPadY       = 8.0f;
static constexpr float kToolRailHoverFadeSec  = 0.10f;
static constexpr int   kToolRailMaxButtons    = 12;
float g_toolRailOpenT = 0.0f;
int   g_toolRailHoverBtn = -1;
static float g_toolRailBtnHoverT[kToolRailMaxButtons] = {};

// Tool rail layout + commands.
//
// each entry now carries a Lucide SVG basename in addition to its legacy Unicode glyph. The
// glyph stays only as a fallback for the degenerate case where the asset failed to load
// (file missing, decode failure) — under normal operation the rail renders the SVG via the
// asset cache (warmed once in InitD2D's editor-icon pre-load) and the glyph is never drawn.
ToolRailButton g_toolRailLayout[] = {
    { L"◇",  L"mouse-pointer.svg",      TRC_Select,         false, false, L"Select"          },
    { L"↑",  L"arrow-up.svg",           TRC_CyclePrev,      false, false, L"Previous zone  ["        },
    { L"↓",  L"arrow-down.svg",         TRC_CycleNext,      false, false, L"Next zone  ]"          },
    { L"○",  L"x.svg",                  TRC_ClearSelection, false, false, L"Clear selection  \\"         },
    { L"+",  L"plus.svg",               TRC_AddZone,        false, true,  L"Add zone"      },
    { L"▢",  L"container.svg",          TRC_AddContainer,   false, false, L"Add container"   },
    { L"⌫",  L"trash-2.svg",            TRC_Delete,         false, false, L"Delete  Del"        },
};
const int kToolRailButtonCount =
    (int)(sizeof(g_toolRailLayout) / sizeof(g_toolRailLayout[0]));
static_assert((int)(sizeof(g_toolRailLayout) / sizeof(g_toolRailLayout[0]))
              <= kToolRailMaxButtons,
              "tool rail layout exceeds max button slots");

ToolRailHit g_toolRailHits[kToolRailMaxButtons] = {};
int         g_toolRailHitCount = 0;

// ─── tool-rail tooltips ────────────────────────────────────────
// Lightweight Direct2D tooltip system. After the cursor dwells on a rail button for
// kEditorTooltipDwellSec, a small rounded panel fades in to the right of the button showing
// the button's `tooltip` string. No Win32 tooltip control — per-rail dwell state evaluated
// against g_toolRailHoverBtn during the rail render pass. Dwell timing is anchored to
// g_animTime so it advances continuously across paint events. Fade uses Editor_StepFade so
// the same motion vocabulary as the rest of the editor chrome carries through.
//
// #6: the panel + text render extracted into Editor_DrawTooltipPanel (editor_chrome.h) when
// the inspector's font-row "not installed" hint added a second site. Timing + sizing
// constants promoted to public kEditorTooltip* in the header for visual consistency across
// surfaces. Rail-specific bits (positioning offset, hover-state globals, dwell tick) stay
// local — each site owns its own dwell.
static constexpr float  kToolRailTooltipOffsetX  = 6.0f;   // gap from button to tooltip
static constexpr float  kToolRailTooltipPadYPx   = 4.0f;   // inner vertical padding (unused — height is fixed)
static constexpr float  kEditorTooltipRadius     = 5.0f;   // shared panel corner radius
static int    g_toolRailTooltipBtn   = -1;     // which button started the dwell timer
static double g_toolRailTooltipDwell = 0.0;    // g_animTime when hover began
static float  g_toolRailTooltipT     = 0.0f;   // eased fade-in/out (0..1)

// Shared tooltip primitive — see editor_chrome.h for the contract. Same
// visual language across all editor surfaces; callers own positioning and
// the dwell/fade math.
void Editor_DrawTooltipPanel(const D2D1_RECT_F& panelRect,
                              const wchar_t* text, int textLen,
                              float fade)
{
    if (fade <= 0.001f || !text || textLen <= 0) return;
    if (!g_rt || !g_dynBrush || !g_fmtPillCenter) return;
    const EditorTheme& th = *g_editorTheme;
    auto withAlpha = [](D2D1_COLOR_F c, float k) { c.a *= k; return c; };
    D2D1_COLOR_F panel = th.railPanel;  panel.a = 0.92f;
    D2D1_COLOR_F edge  = th.railEdge;   edge.a  = 0.55f;
    DrawEditorPanel(panelRect, withAlpha(panel, fade),
                    withAlpha(edge,  fade),
                    /*radius=*/kEditorTooltipRadius,
                    /*strokeW=*/1.0f);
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

// floating-panel drop-shadow tunables. Four-ring approximation of a gaussian falloff,
// translated by a small down-right offset for the macOS-canon directional character. Same
// parameters for all three floating surfaces (modal / context popup / profile-chip
// dropdown); the modal's perceived shadow over its 55% dim backdrop reads ~half the
// contrast of the popup shadow, which is intentional — the dim already grounds the modal;
// the shadow's role there is the floating-panel geometry signature, not the grounding.
namespace {
constexpr float kPanelShadowOffsetX        = 2.0f;
constexpr float kPanelShadowOffsetY        = 8.0f;
constexpr float kPanelShadowRingExp[4]     = {0.0f, 3.0f, 6.0f, 9.0f};
constexpr float kPanelShadowRingAlpha[4]   = {0.35f, 0.20f, 0.10f, 0.04f};
}  // namespace

void DrawFloatingPanelShadow(const D2D1_RECT_F& panel,
                             float radius,
                             float alphaMul)
{
    if (!g_rt || !g_dynBrush) return;
    if (alphaMul <= 0.0f) return;
    for (int i = 0; i < 4; ++i) {
        const float exp   = kPanelShadowRingExp[i];
        const float a     = kPanelShadowRingAlpha[i] * alphaMul;
        const D2D1_RECT_F r = {
            panel.left   - exp + kPanelShadowOffsetX,
            panel.top    - exp + kPanelShadowOffsetY,
            panel.right  + exp + kPanelShadowOffsetX,
            panel.bottom + exp + kPanelShadowOffsetY
        };
        // Ring corner radius grows with expansion so the shadow's outer
        // silhouette stays visually soft rather than getting sharper at
        // larger ring indices.
        const D2D1_ROUNDED_RECT rr = {r, radius + exp, radius + exp};
        g_dynBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, a));
        g_rt->FillRoundedRectangle(rr, g_dynBrush);
    }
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

// paint a vertical color gradient INSIDE the silhouette of an icon bitmap. Mirrors the
// paintGradStrip pattern at main.cpp: wrap the bitmap in an opacity-mask layer, fill the
// layer's content rect with a gradient brush. The bitmap's alpha channel gates the
// gradient, so the visible result is the icon glyph rendered in the gradient instead of in
// the bitmap's source color (Lucide SVGs are rasterized white at PreprocessSvgForD2D step 4
// — the alpha channel is what carries shape).
//
// Defensive: if CreateBitmapBrush or CreateLayer fails (device-lost class of error), fall
// back to alpha-tinted DrawBitmap so the icon stays visible even if the gradient path can't
// render. The fallback loses the vertical gradient but preserves icon visibility, matching
// the pre-3h-iii rendering exactly.
static void DrawIconGlyphGradient(ID2D1Bitmap* iconBmp,
                                  const D2D1_RECT_F& dst,
                                  const D2D1_COLOR_F& topStop,
                                  const D2D1_COLOR_F& bottomStop,
                                  float opacity)
{
    if (!iconBmp || !g_rt) return;

    ID2D1BitmapBrush* mask = nullptr;
    g_rt->CreateBitmapBrush(iconBmp, &mask);
    if (mask) {
        D2D1_SIZE_U sz = iconBmp->GetPixelSize();
        if (sz.width > 0 && sz.height > 0) {
            const float sx = (dst.right - dst.left) / (float)sz.width;
            const float sy = (dst.bottom - dst.top) / (float)sz.height;
            mask->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) *
                               D2D1::Matrix3x2F::Translation(dst.left, dst.top));
        }
        mask->SetExtendModeX(D2D1_EXTEND_MODE_CLAMP);
        mask->SetExtendModeY(D2D1_EXTEND_MODE_CLAMP);
        mask->SetInterpolationMode(D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

        ID2D1Layer* layer = nullptr;
        if (SUCCEEDED(g_rt->CreateLayer(nullptr, &layer)) && layer) {
            D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
                dst, nullptr,
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(),
                opacity, mask, D2D1_LAYER_OPTIONS_NONE);
            g_rt->PushLayer(&lp, layer);
            ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(
                {dst.left, dst.top}, {dst.left, dst.bottom},
                topStop, bottomStop);
            if (grad) {
                g_rt->FillRectangle(dst, grad);
                grad->Release();
            }
            g_rt->PopLayer();
            layer->Release();
            mask->Release();
            return;
        }
        mask->Release();
    }

    // Fallback: pre-3h-iii alpha-tinted DrawBitmap. Loses the gradient
    // but preserves icon visibility. The opacity argument already
    // composes state alpha + fade, matching the prior render behavior.
    g_rt->DrawBitmap(iconBmp, dst, opacity,
                     D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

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
    const float panelW = kInspectorWidthPx;
    // Slide-in: when t=0 the panel is fully off-screen right; when t=1 the
    // panel is docked at right - kInspectorRightGapPx.
    const float dockedRight = winW - kInspectorRightGapPx;
    const float offRight    = winW + kInspectorWidthPx;     // fully off
    const float right = offRight + (dockedRight - offRight) * t;
    const float left  = right - panelW;
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    float top, bottom;
    if (shell.active) {
        top    = shell.inspectorSlot.top + kInspectorTopGapPx;
        bottom = shell.inspectorSlot.bottom - kInspectorTopGapPx;
        if (bottom < top + 40.0f) bottom = top + 40.0f;
    } else {
        top    = (g_lastBannerBottomY > 0.0f)
                   ? std::min(winH * 0.6f,
                              g_lastBannerBottomY + kEditorBannerPadV)
                   : kInspectorTopGapPx;
        bottom = std::max(top + 40.0f, winH - kInspectorBottomReservePx);
    }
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

// Compute the status strip's outer rect. Bottom-anchored full-width. In the
// 28.1c shell the status slot lives BELOW the inspector slot — they don't
// horizontally overlap any more, so the strip can span the full client
// width without dodging.
D2D1_RECT_F Editor_StatusStripRect(float winW, float winH)
{
    if (g_statusStripOpenT <= 0.0f) return {0, 0, 0, 0};
    const float t = Editor_EaseOutCubic(g_statusStripOpenT);
    const float dockedTop = winH - kStatusStripHeightPx - kStatusStripBottomGapPx;
    const float offTop    = winH;
    const float top    = offTop + (dockedTop - offTop) * t;
    const float bottom = top + kStatusStripHeightPx;
    const float left   = kStatusStripBottomGapPx;
    const float right  = winW - kStatusStripBottomGapPx;
    return {left, top, right, bottom};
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

    // Base panel (no rounded corners — the strip is a docked surface)
    // plus a 1px top hairline for the "this is a control surface"
    // affordance, mirroring the inspector's left-edge accent.
    DrawEditorPanel(outer, alpha(th.statusPanel, fade),
                    D2D1::ColorF(0, 0, 0, 0));
    g_dynBrush->SetColor(alpha(th.statusEdge, fade));
    g_rt->FillRectangle({outer.left, outer.top,
                         outer.right, outer.top + 1.0f}, g_dynBrush);

    // ── Layout cursor ──────────────────────────────────────────────────────
    float cx = outer.left + kStatusStripLeftPadPx;
    const float cy = outer.top;
    const float ch = kStatusStripHeightPx;

    // Segment-drawing helper. Draws label (muted) + value (primary) inline
    // and advances cx past the segment + a gap. Returns the new cursor.
    // valueCol nullptr → use statusValue. Skips silently if there's no room.
    auto drawSegment = [&](const wchar_t* label, const wchar_t* value,
                           const D2D1_COLOR_F* valueCol = nullptr,
                           IDWriteTextFormat* valueFmt = nullptr) {
        if (!value || !*value) return;
        if (cx >= outer.right - 40.0f) return;
        IDWriteTextFormat* vfmt = valueFmt ? valueFmt : g_fmtInspectorVal;
        const D2D1_COLOR_F val = alpha(valueCol ? *valueCol : th.statusValue,
                                       fade);

        // Approximate widths via char count (no DirectWrite measure in the
        // status path — matches the breadcrumb panel's heuristic). Both
        // strips use the same 13px medium font so 7.5px/char tracks well.
        const float charW = 7.5f;
        const int   ll    = (label && *label) ? (int)wcslen(label) : 0;
        const int   vl    = (int)wcslen(value);
        const float labW  = ll > 0 ? ((float)ll * charW + 6.0f) : 0.0f;
        const float valW  = (float)vl * charW + 6.0f;

        if (ll > 0) {
            g_dynBrush->SetColor(alpha(th.statusLabel, fade));
            g_rt->DrawTextW(label, (UINT32)ll, g_fmtInspectorVal,
                            D2D1_RECT_F{cx, cy, cx + labW, cy + ch},
                            g_dynBrush);
            cx += labW;
        }
        g_dynBrush->SetColor(val);
        g_rt->DrawTextW(value, (UINT32)vl, vfmt,
                        D2D1_RECT_F{cx, cy, cx + valW, cy + ch},
                        g_dynBrush);
        cx += valW + kStatusStripSegmentGapPx;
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
        drawSegment(nullptr, nameWithMark.c_str(), &th.statusValue);
    }

    // ── Selection breadcrumb ───────────────────────────────────────────────
    // Walk parentIdx chain root→leaf so the strip shows the full path
    // (matches the inspector PATH section). Segment format mirrors the
    // inspector: Grid containers carry their cell dims, other containers
    // show their layout type, leaves show zoneId.
    if (g_editorSelectIdx >= 0 &&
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
                } else {
                    _snwprintf_s(b, 64, _TRUNCATE, L"%ls", LayoutTypeStr(d.type));
                }
            } else {
                _snwprintf_s(b, 64, _TRUNCATE, L"%ls",
                           d.zoneId.empty() ? L"?" : d.zoneId.c_str());
            }
            ++segCount;
            idx = d.parentIdx;
        }
        // Render path segments tightly. The 7.5px/char heuristic that
        // drawSegment uses overshoots for narrow chars (parens, ×) and
        // produces visibly uneven gaps, so this loop measures each
        // segment via DirectWrite and advances cx by the real width
        // plus a uniform 8px padding between segments.
        auto measure = [](const wchar_t* t, UINT32 n) -> float {
            if (!g_dw || !g_fmtInspectorVal || n == 0) return 0.0f;
            IDWriteTextLayout* layout = nullptr;
            if (FAILED(g_dw->CreateTextLayout(t, n, g_fmtInspectorVal,
                                              10000.0f, 100.0f, &layout))
                || !layout) return (float)n * 7.5f;
            DWRITE_TEXT_METRICS m{};
            const HRESULT hr = layout->GetMetrics(&m);
            layout->Release();
            return SUCCEEDED(hr) ? m.width : (float)n * 7.5f;
        };
        const D2D1_COLOR_F labelCol = alpha(th.statusLabel, fade);
        const D2D1_COLOR_F valueCol = alpha(th.statusValue, fade);
        const float labW    = measure(L"→ ", 2);
        const float padPx   = 8.0f;  // separation between segments
        for (int i = segCount - 1; i >= 0; --i) {
            if (cx >= outer.right - 40.0f) break;
            const wchar_t* seg = segBuf[i];
            const UINT32 sl = (UINT32)wcslen(seg);
            const float valW = measure(seg, sl);
            g_dynBrush->SetColor(labelCol);
            g_rt->DrawTextW(L"→ ", 2, g_fmtInspectorVal,
                            D2D1_RECT_F{cx, cy, cx + labW + 4.0f, cy + ch},
                            g_dynBrush);
            cx += labW;
            g_dynBrush->SetColor(valueCol);
            g_rt->DrawTextW(seg, sl, g_fmtInspectorVal,
                            D2D1_RECT_F{cx, cy, cx + valW + 4.0f, cy + ch},
                            g_dynBrush);
            cx += valW + padPx;
        }
    }

    // ── Content problem ─────────────────────────────────────────────────────
    // Whatever is wrong with content.scl, in the space before the Save button.
    {
        constexpr float kRightClusterW = 240.0f;   // Save + fps
        static std::wstring s_problem;             // refreshed twice a second
        static double s_nextPoll = 0.0;
        if (g_animTime >= s_nextPoll) { s_problem = ContentProblem(); s_nextPoll = g_animTime + 0.5; }
        const float right = outer.right - kRightClusterW;
        if (!s_problem.empty() && right - cx > 80.0f) {
            g_dynBrush->SetColor(alpha(th.dirtyPip, fade));
            g_rt->DrawTextW(s_problem.c_str(), (UINT32)s_problem.size(), g_fmtInspectorVal,
                            D2D1_RECT_F{cx, cy, right, cy + ch}, g_dynBrush,
                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    // ── Right-aligned FPS readout ──────────────────────────────────────────
    // compile-status chips (FAILED / ⚠ / ✓ READY) removed. The overlay banner system
    // (RenderLayoutDebugOverlay) already announces layout errors and warnings; duplicating
    // them on the status strip was engineer-style noise. The strip is now intentionally
    // calm.
    float fpsLeftEdge = outer.right;  // for Save button right-edge anchor
    {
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

    // ── Save button (right edge, before FPS) ───────────────────────────────
    // explicit "Save" action wired to cmd 9 (Editor_DispatchMenuCmd save-active arm).
    // Disabled appearance when the active profile has no unsaved edits; click still
    // dispatches (the dispatch is a no-op when nothing is dirty, which matches Ctrl+S
    // semantics in document apps). Layout: a small pill with "Save" + the "Ctrl+S" hint
    // shown muted at the right.
    {
        const bool activeDirty = Persist_IsProfileDirty(g_activeProfileIdx);
        const wchar_t* lbl = L"Save";
        const wchar_t* hint = L"Ctrl+S";
        const int  ll  = (int)wcslen(lbl);
        const int  hl  = (int)wcslen(hint);
        const float charW = 7.5f;
        const float lblW  = (float)ll * charW;
        const float hintW = (float)hl * charW;
        const float gap   = 8.0f;
        const float padX  = 10.0f;
        const float w     = lblW + gap + hintW + 2.0f * padX;
        const float right = fpsLeftEdge - 14.0f;
        const float left  = right - w;
        // 4-px vertical inset gives the pill visible breathing room against the strip's
        // 1-px top hairline (4× the hairline width — the same ratio the toolbar uses
        // between its 1-px bottom hairline and the 7-px pill margin in its 36-px strip,
        // translated to the status strip's 28-px scale). 20-px pill height comfortably
        // houses the 13-pt Medium label.
        const float btnTop    = outer.top    + 4.0f;
        const float btnBottom = outer.bottom - 4.0f;
        if (left > outer.left + 60.0f) {
            const D2D1_RECT_F br = {left, btnTop, right, btnBottom};

            // Pill bg: subtle hover/active styling. active (dirty) Save now uses the
            // primary fill (th.primaryFill) — Save is an action button, not an active-state
            // surface (the cyan identity-accent vocabulary is reserved for state /
            // selection / focus). Disabled (clean) keeps the muted toolbar pill background.
            D2D1_COLOR_F bg = activeDirty ? th.primaryFill
                                          : th.toolbarPillBg;
            if (!activeDirty) bg.a *= 0.5f;
            DrawEditorPanel(br, alpha(bg, fade),
                            D2D1::ColorF(0, 0, 0, 0),
                            /*radius=*/4.0f, /*strokeW=*/1.0f);

            // Label
            D2D1_COLOR_F lblCol = activeDirty ? th.primaryText
                                              : th.toolbarPillText;
            if (!activeDirty) lblCol.a *= 0.55f;
            g_dynBrush->SetColor(alpha(lblCol, fade));
            g_rt->DrawTextW(lbl, (UINT32)ll, g_fmtPillCenter,
                            D2D1_RECT_F{left + padX, btnTop,
                                        left + padX + lblW, btnBottom},
                            g_dynBrush);
            // Hint — muted right of the label. when activeDirty the pill fill is bright
            // primary, so the hint switches to a muted variant of th.primaryText (dark)
            // instead of the gray statusLabel which would vanish on the bright fill.
            D2D1_COLOR_F hintCol = activeDirty
                ? D2D1_COLOR_F{th.primaryText.r, th.primaryText.g,
                               th.primaryText.b, 0.65f}
                : th.statusLabel;
            if (!activeDirty) hintCol.a *= 0.6f;
            g_dynBrush->SetColor(alpha(hintCol, fade));
            g_rt->DrawTextW(hint, (UINT32)hl, g_fmtPillCenter,
                            D2D1_RECT_F{left + padX + lblW + gap, btnTop,
                                        right - padX, btnBottom},
                            g_dynBrush);

            g_statusSaveBtnRect = br;
        } else {
            g_statusSaveBtnRect = {0, 0, 0, 0};
        }
    }
}

// ============================================================================
// Toolbar.
// ============================================================================

// Compute the toolbar's outer rect. Top-anchored, slides down from above
// the viewport via g_toolbarOpenT. Dodges the error banner via the same
// g_lastBannerBottomY published by RenderLayoutDebugOverlay (so when the
// layout fails the toolbar appears below the failure banner).
D2D1_RECT_F Editor_ToolbarRect(float winW, float winH)
{
    if (g_toolbarOpenT <= 0.0f) return {0, 0, 0, 0};
    const float t = Editor_EaseOutCubic(g_toolbarOpenT);

    // 28.1c: in editor mode the toolbar docks at the TOP of the client area
    // (inside shell.toolbarSlot), above the canvas viewport. Runtime mode
    // keeps the legacy banner-aware float so the few code paths that probe
    // chrome geometry when the editor is closed still behave.
    float topAnchor;
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    if (shell.active) {
        topAnchor = shell.toolbarSlot.top + EditorSemantic::gapTight;
    } else {
        topAnchor = (g_lastBannerBottomY > 0.0f)
                      ? std::min(winH * 0.5f,
                                 g_lastBannerBottomY + kEditorBannerPadV)
                      : EditorSemantic::gapTight;
    }
    const float dockedTop = topAnchor;
    const float offTop    = topAnchor - EditorSize::titlebarHeight - kToolbarOffscreenPadPx;
    const float top    = offTop + (dockedTop - offTop) * t;
    const float bottom = top + EditorSize::titlebarHeight;
    const float left  = EditorSemantic::gapSection;
    const float right = winW - EditorSemantic::gapSection;
    return {left, top, right, bottom};
}

bool Editor_PointInsideToolbar(float winW, float winH, float px, float py)
{
    if (g_toolbarOpenT <= 0.5f) return false;
    const D2D1_RECT_F r = Editor_ToolbarRect(winW, winH);
    return px >= r.left && px <= r.right && py >= r.top && py <= r.bottom;
}

// Render the top toolbar. Pills are laid out left-to-right; the profile
// selector occupies the right edge. Hover state is tracked per-pill with a
// short fade so quick mouse-traversal doesn't flash.
void RenderToolbar(const DisplayProfile& p, float winW, float winH, float dt)
{
    if (!g_rt || !g_dynBrush || !g_fmtInspectorHead || !g_fmtInspectorVal) return;
    if (g_toolbarOpenT <= 0.001f) return;

    const D2D1_RECT_F outer = Editor_ToolbarRect(winW, winH);
    if (outer.right - outer.left < 120.0f) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(g_toolbarOpenT);
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    // Toolbar panel: rounded glass surface. EditorRadius::md (8px) corner
    // radius keeps the bar reading as a discrete control surface (not glued
    // to the edge).
    DrawEditorPanel(outer, alpha(th.toolbarPanel, fade),
                    D2D1::ColorF(0, 0, 0, 0),
                    /*radius=*/EditorRadius::md);
    // bottom hairline removed. The toolbar reads as a clean floating glass surface with
    // symmetric breathing room above and below (kEditorShellTopReservePx now derives 8 + 40
    // + 8 = 56 so the 8px below-gap matches the 8px top gap). th.toolbarEdge was the only
    // consumer; token deleted from editor_theme.{h,cpp}.

    const float cy = outer.top + (EditorSize::titlebarHeight - kToolbarPillH) * 0.5f;
    float cx = outer.left + EditorSemantic::gapSection;

    // ── Left: ●/○ aggregate dirty pip + EDITOR badge + Draft tag ──────────
    // dirty pip is now AGGREGATE — lit when any profile has unsaved edits, not just the
    // active one. User mental model: the pip warns "you have unsaved work somewhere"; the
    // Draft tag tells them how much. Both derive from the per-profile diff in
    // editor_persist.cpp; no latch.
    {
        const int dirtyCount = Persist_DirtyCount();
        const bool anyDirty  = dirtyCount > 0;
        const wchar_t* pip = anyDirty ? L"●" : L"○";
        const D2D1_COLOR_F& pipCol = anyDirty ? th.dirtyPip : th.cleanPip;
        g_dynBrush->SetColor(alpha(pipCol, fade));
        g_rt->DrawTextW(pip, 1, g_fmtInspectorVal,
                        D2D1_RECT_F{cx, outer.top, cx + kToolbarPipWidthPx, outer.bottom},
                        g_dynBrush);
        cx += EditorSemantic::gapSection;
        g_dynBrush->SetColor(alpha(th.toolbarBadge, fade));
        // Build a per-call layout with explicit Bold weight so the badge
        // reads as a strong identifier (no g_fmtInspectorHeadBold exists;
        // inline is cheaper than adding another format extern).
        {
            // EDITOR badge bumped from g_fmtInspectorHead's 10 pt → 13 pt + Bold so the
            // brand marker reads with more presence next to the menu bar (10 pt looked
            // subordinate to the menu titles even at SEMIBOLD weight). Width allocation
            // 60→72 px to give the larger glyphs room without optical compression.
            // SetFontSize overrides the format's 10 pt for the badge layout only — every
            // other inspector-head consumer keeps the original. kEditorBadgeWidthPx
            // promoted to file scope so the post-badge cursor advance below references the
            // same constant.
            constexpr float kEditorBadgePtSize = 13.0f;
            IDWriteTextLayout* edLayout = nullptr;
            if (g_dw && g_fmtInspectorHead) {
                g_dw->CreateTextLayout(L"EDITOR", 6, g_fmtInspectorHead,
                                        kEditorBadgeWidthPx,
                                        outer.bottom - outer.top,
                                        &edLayout);
            }
            if (edLayout) {
                const DWRITE_TEXT_RANGE r = {0, 6};
                edLayout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, r);
                edLayout->SetFontSize(kEditorBadgePtSize, r);
                g_rt->DrawTextLayout({cx, outer.top}, edLayout, g_dynBrush);
                edLayout->Release();
            } else {
                g_rt->DrawTextW(L"EDITOR", 6, g_fmtInspectorHead,
                                D2D1_RECT_F{cx, outer.top,
                                            cx + kEditorBadgeWidthPx, outer.bottom},
                                g_dynBrush);
            }
        }
        // tighter coupling between EDITOR and the menu bar — they read as one
        // identification cluster ("you are in EDITOR mode, with these menus available").
        // The wider separation (24 px) lives AFTER the menu bar, before the toggle pills,
        // where the user requested more breathing room between the menu strip and the
        // action pills.
        cx += kEditorBadgeWidthPx + EditorSemantic::gapTight;
        // DRAFT tag relocated to the right cluster (immediately left of the undo button)
        // per user direction. The dirty signal pairs more naturally with the edit-history
        // controls than with the EDITOR badge — "DRAFT" labels the state that Undo / Redo
        // operate on. Rendering deferred to the right-cluster geometry block below.
    }

    // ── Right cluster width, measured first ───────────────────────────────
    // The toggle pills only draw while they clear it; in a narrow window the
    // View menu still has all of them. Long profile names end in an ellipsis.
    constexpr float kRightClusterCharW = 7.5f;
    constexpr int   kProfileChipMaxChars = 28;
    wchar_t pname[kProfileChipMaxChars + 1];
    _snwprintf_s(pname, _TRUNCATE, L"%ls", p.name.c_str());
    if ((int)p.name.size() > kProfileChipMaxChars) pname[kProfileChipMaxChars - 1] = L'…';
    const int   pnLen        = (int)wcslen(pname);
    const float profileW     = (float)pnLen * kRightClusterCharW + 2.0f * kToolbarPillPadXPx + kToolbarChevronWPx;
    const float profileRight = outer.right - EditorSemantic::gapSection;
    const float profileLeft  = profileRight - profileW;
    constexpr float kHistoryButtonsW = 2.0f * 28.0f;   // undo + redo
    constexpr float kDraftTagMaxW    = 11.0f * kRightClusterCharW;
    const float middleLimit = profileLeft - 2.0f * EditorSemantic::gapSection -
                              kHistoryButtonsW - EditorSemantic::gapTight - kDraftTagMaxW;

    // ── Middle: pill toggle buttons ────────────────────────────────────────
    g_toolbarPillCount = 0;
    auto drawPill = [&](const wchar_t* label, int cmd, bool isActive,
                        bool isDisabled = false) {
        if (g_toolbarPillCount >= kToolbarMaxPills) return;
        const int ll = (int)wcslen(label);
        // symmetric inner padding kToolbarPillPadXPx on each side; text rect == full pill
        // rect with g_fmtPillCenter handling optical centering.
        const float charW = 7.5f;
        const float w = (float)ll * charW + 2.0f * kToolbarPillPadXPx;
        if (cx + w > middleLimit) return;
        const D2D1_RECT_F pr = {cx, cy, cx + w, cy + kToolbarPillH};
        // Advance per-pill hover-T toward target.
        const int slot = g_toolbarPillCount;
        const float target = (g_toolbarHoverPill == slot && !isDisabled) ? 1.0f : 0.0f;
        g_toolbarPillHoverT[slot] = Editor_StepFade(g_toolbarPillHoverT[slot],
                                                    target, dt,
                                                    kToolbarHoverFadeSec);
        const float hv = Editor_EaseOutCubic(g_toolbarPillHoverT[slot]);

        // pill background paint extracted to Editor_PillButton_DrawBackground.
        PillBackgroundSpec  spec  = {pr, kToolbarPillRadius,
                                     PillVariant::Gradient,
                                     /*zeroAlphaIdle=*/false,
                                     /*paintActiveStroke=*/true};
        PillBackgroundState state = {hv, isActive, isDisabled, fade};
        Editor_PillButton_DrawBackground(spec, state, th);

        D2D1_COLOR_F txt = isActive ? th.toolbarPillActiveText
                                    : th.toolbarPillText;
        if (isDisabled) txt.a *= 0.55f;
        g_dynBrush->SetColor(alpha(txt, fade));
        // Center text in the full pill rect via the centered text format.
        // The pill is short (22px tall) so vertical center is just the
        // pill rect itself with the paragraph-CENTER alignment baked in.
        g_rt->DrawTextW(label, (UINT32)ll, g_fmtPillCenter, pr, g_dynBrush);

        g_toolbarPills[g_toolbarPillCount] = {pr, isDisabled ? -1 : cmd};
        ++g_toolbarPillCount;
        cx += w + EditorSemantic::gapTight;
    };

    // ── Menu bar ──────────
    // File / Edit / View / Help inside ONE rounded rectangle, not four separate pills. The
    // container reads as a single chrome surface (menu bar), with per-item hover and active
    // highlights painted inside. User mental model parity with desktop apps (VS Code,
    // Linear, macOS) where menu items live inside a continuous strip rather than as
    // standalone buttons.
    //
    // Geometry:
    //   • Items butt directly together (no inter-item gap) and each gets kMenuBarItemPadPx
    //     of inner horizontal padding so the labels have breathing room without growing the
    //     container excessively.
    //   • The container itself adds kMenuBarOuterPadPx on each side between the outer rect
    //     edge and the first/last item — gives the rounded corners visual room.
    //   • Hover / active highlights are inset by 1 px from the container edge and use a
    //     tighter inner radius so they fit cleanly inside the outer rect's curves.
    //
    // Items publish their hit rects into g_toolbarPills with cmd codes 14-17 — same
    // dispatch shape as before; editor_input intercepts these codes BEFORE
    // Editor_DispatchMenuCmd to open the popup via Editor_OpenMenuBarDropdown.
    {
        // container radius reads as a rounded rectangle instead of a pill
        // (kToolbarPillRadius on a pill-height container is fully rounded at the ends).
        // Item highlights share the container's radius and full height (no inset) so the
        // hover / active fills "fit" inside the container's silhouette, matching the
        // rounded-rect aesthetic the user asked for.
        constexpr float kMenuBarOuterPadPx   = 4.0f;
        constexpr float kMenuBarItemPadPx    = 12.0f;
        constexpr float kMenuBarContainerRadius = 6.0f;
        constexpr float kMenuBarItemRadius   = 6.0f;
        constexpr float kMenuBarItemInsetPx  = 0.0f;

        struct MenuBarItem { const wchar_t* label; int cmd; };
        const MenuBarItem mbItems[] = {
            { L"File", 14 }, { L"Edit", 15 },
            { L"View", 16 }, { L"Help", 17 },
        };
        const int mbCount = (int)(sizeof(mbItems) / sizeof(mbItems[0]));
        const int openCmd = Editor_GetOpenMenuBarCmd();
        const float charW = 7.5f;

        // Pre-measure: per-item rect widths.
        float itemW[4] = {};
        float totalItemsW = 0.0f;
        for (int i = 0; i < mbCount; ++i) {
            const float w = (float)wcslen(mbItems[i].label) * charW
                            + 2.0f * kMenuBarItemPadPx;
            itemW[i]      = w;
            totalItemsW  += w;
        }
        const float containerW = totalItemsW + 2.0f * kMenuBarOuterPadPx;
        const float containerL = cx;
        const float containerR = cx + containerW;
        const D2D1_RECT_F containerRect = {containerL, cy,
                                           containerR, cy + kToolbarPillH};

        // Container fill: subtle so the surface reads as a grouping
        // chassis, not as a button. Slightly above the idleBot pill
        // alpha (0.03 → 0.05) so the menu bar is perceptibly more
        // present than empty toolbar space but still calm.
        D2D1_COLOR_F containerFill = {1.0f, 1.0f, 1.0f, 0.05f * fade};
        Editor_FillPillGradient(containerRect, containerFill, containerFill,
                                kMenuBarContainerRadius);

        // Per-item layout + render.
        float itemX = containerL + kMenuBarOuterPadPx;
        for (int i = 0; i < mbCount; ++i) {
            if (g_toolbarPillCount >= kToolbarMaxPills) break;
            const float xL = itemX;
            const float xR = itemX + itemW[i];
            const D2D1_RECT_F itemRect = {xL, cy, xR, cy + kToolbarPillH};
            const D2D1_RECT_F insetRect = {xL + kMenuBarItemInsetPx,
                                           cy + kMenuBarItemInsetPx,
                                           xR - kMenuBarItemInsetPx,
                                           cy + kToolbarPillH - kMenuBarItemInsetPx};

            const int   slot     = g_toolbarPillCount;
            const bool  isActive = (openCmd == mbItems[i].cmd);
            const float target   = (g_toolbarHoverPill == slot || isActive) ? 1.0f : 0.0f;
            g_toolbarPillHoverT[slot] = Editor_StepFade(g_toolbarPillHoverT[slot],
                                                        target, dt,
                                                        kToolbarHoverFadeSec);
            const float hv = Editor_EaseOutCubic(g_toolbarPillHoverT[slot]);

            // menu bar item background paint extracted to Editor_PillButton_DrawBackground.
            //   zeroAlphaIdle=true: container fill above paints the idle
            //     chassis; per-item idle would double-light.
            //   paintActiveStroke=false: OPEN-state is the active signal;
            //     a stroke would over-emphasize the transient state.
            PillBackgroundSpec  spec  = {insetRect, kMenuBarItemRadius,
                                         PillVariant::Gradient,
                                         /*zeroAlphaIdle=*/true,
                                         /*paintActiveStroke=*/false};
            PillBackgroundState state = {hv, isActive, /*isDisabled=*/false, fade};
            Editor_PillButton_DrawBackground(spec, state, th);

            // Label. menu bar items render at th.textPrimary regardless of hover / active
            // state, same luminance the dropdown popup items use. This pairs the two
            // surfaces (top-level menu titles + their dropdown rows) on one shared text
            // vocabulary so the user reads the menu bar as a coherent control rather than
            // as three differently-weighted text styles. State differentiation rides on the
            // background highlight (hover / active fills) instead of on text weight or
            // color.
            g_dynBrush->SetColor(alpha(th.textPrimary, fade));
            g_rt->DrawTextW(mbItems[i].label,
                            (UINT32)wcslen(mbItems[i].label),
                            g_fmtPillCenter, itemRect, g_dynBrush);

            g_toolbarPills[g_toolbarPillCount] = {itemRect, mbItems[i].cmd};
            ++g_toolbarPillCount;
            itemX = xR;
        }
        // wider gap (24 px vs the standard 14 px segment gap) between the menu bar and the
        // toggle pill cluster — emphasizes the conceptual boundary between menu-bar
        // commands (multi-action surfaces) and inline toggle pills (single-action toggles).
        // Pairs with the tighter EDITOR→menu-bar coupling above.
        constexpr float kMenuBarTrailingGapPx = 24.0f;
        cx = containerR + kMenuBarTrailingGapPx;
    }

    drawPill(L"Overlay",  4, g_debugOverlay);
    drawPill(L"Grid",     10, g_editorGrid);
    drawPill(L"Gaps",     11, g_editorGaps);
    drawPill(L"Snapshot", 6, /*isActive=*/false);
    // Snapshot diff: disabled until a snapshot is pinned, active when
    // both pinned and currently displayed. Same MF_GRAYED semantics as
    // the right-click menu.
    drawPill(L"Diff",     7, g_snapshotShow,
             /*isDisabled=*/g_snapshotPinned.empty());

    // ── Right cluster: [Undo][Redo] ⏐ [Profile selector] ──────────────────
    // undo / redo icon-only pill buttons live immediately to the LEFT of the profile chip,
    // separated by EditorSemantic::gapSection so the two clusters read as conceptually
    // distinct ("edit history" vs "which profile am I editing"). Both sub-clusters anchor
    // to the right edge of the toolbar — middle pills (left-anchored, grow rightward) never
    // overflow them as long as outer.right - outer.left ≥ 120 (the existing early-return
    // gate at the top of this function).
    //
    // Compute the profile chip's geometry first so the undo/redo buttons can position
    // relative to its left edge.
    // ── Undo / Redo icon-only pill buttons ───────────
    // Square-ish icon pills (28x22) carrying the Lucide undo.svg / redo.svg glyphs
    // pre-rasterized to GPU bitmaps at startup (main.cpp's kChromeIcons list). Disabled
    // when the active profile has nothing to undo / redo — visual treatment is alpha-only
    // (×0.45 on both fill gradient stops and icon opacity), matching the existing "Diff"
    // pill's disabled treatment so the chrome vocabulary stays consistent.
    {
        constexpr float kIconBtnW    = 28.0f;
        constexpr float kIconPx      = 14.0f;
        const bool      canUndo = Editor_Undo_CanUndo(g_activeProfileIdx);
        const bool      canRedo = Editor_Undo_CanRedo(g_activeProfileIdx);

        // Redo sits immediately left of the profile chip; undo immediately
        // left of redo. Separation from the profile chip uses the segment
        // gap (semantic boundary); within the undo/redo pair, the pill gap
        // (visual cluster).
        const float redoRight = profileLeft - EditorSemantic::gapSection;
        const float redoLeft  = redoRight - kIconBtnW;
        const float undoRight = redoLeft - EditorSemantic::gapTight;
        const float undoLeft  = undoRight - kIconBtnW;

        // ── DRAFT tag. Sits immediately left of the undo button when any profile has
        // unsaved edits; collapses to zero width when clean. User mental model: DRAFT
        // labels the state that Undo / Redo operates on, so the three controls cluster
        // together — DRAFT (status), Undo, Redo. Aggregate count (Persist_DirtyCount)
        // preserved so the multi-profile "× N" signal still surfaces.
        const int  draftDirty   = Persist_DirtyCount();
        const bool draftAnyDirty = (draftDirty > 0);
        wchar_t    draftTag[32]  = L"";
        int        draftTagLen   = 0;
        float      draftTagW     = 0.0f;
        if (draftAnyDirty) {
            if (draftDirty > 1) swprintf_s(draftTag, L"DRAFT × %d", draftDirty);
            else                swprintf_s(draftTag, L"DRAFT");
            draftTagLen = (int)wcslen(draftTag);
            draftTagW   = (float)draftTagLen * 7.5f + 6.0f;
        }
        if (draftAnyDirty) {
            const float draftRight = undoLeft - EditorSemantic::gapTight;
            const float draftLeft  = draftRight - draftTagW;
            g_dynBrush->SetColor(alpha(th.dirtyPip, fade));
            g_rt->DrawTextW(draftTag, (UINT32)draftTagLen, g_fmtInspectorHead,
                            D2D1_RECT_F{draftLeft, outer.top,
                                        draftRight, outer.bottom},
                            g_dynBrush);
        }

        auto drawIconBtn = [&](float xL, float xR, int cmd,
                               bool isEnabled, const wchar_t* iconBasename)
        {
            if (g_toolbarPillCount >= kToolbarMaxPills) return;
            const D2D1_RECT_F pr = {xL, cy, xR, cy + kToolbarPillH};
            const int   slot   = g_toolbarPillCount;
            const float target = (g_toolbarHoverPill == slot && isEnabled) ? 1.0f : 0.0f;
            g_toolbarPillHoverT[slot] = Editor_StepFade(g_toolbarPillHoverT[slot],
                                                        target, dt,
                                                        kToolbarHoverFadeSec);
            const float hv = Editor_EaseOutCubic(g_toolbarPillHoverT[slot]);

            // icon button background paint extracted to Editor_PillButton_DrawBackground.
            // No active state — undo/redo are momentary actions, not toggles.
            // paintActiveStroke=false documents this even though isActive=false makes it
            // moot.
            PillBackgroundSpec  spec  = {pr, kToolbarPillRadius,
                                         PillVariant::Gradient,
                                         /*zeroAlphaIdle=*/false,
                                         /*paintActiveStroke=*/false};
            PillBackgroundState state = {hv, /*isActive=*/false,
                                         /*isDisabled=*/!isEnabled, fade};
            Editor_PillButton_DrawBackground(spec, state, th);

            // Icon. Cache miss → silent no-op (the pill fill alone still reads as a
            // button); mirrors the chevron-down.svg fallback discipline above but without
            // the U+25BE Unicode safety net because undo/redo don't have a comparable
            // single-glyph fallback. The asset is pre-rasterized at startup, so a miss here
            // would indicate a missing file in assets/icons/ — a deploy-time concern, not a
            // runtime one. per-context lookup with lazy upload-on-miss.
            ID2D1Bitmap* iconBmp = Render_LookupAssetBitmap(iconBasename);
            if (iconBmp) {
                const float ccx = (pr.left + pr.right) * 0.5f;
                const float ccy = (pr.top  + pr.bottom) * 0.5f;
                const D2D1_RECT_F dst = {ccx - kIconPx * 0.5f,
                                         ccy - kIconPx * 0.5f,
                                         ccx + kIconPx * 0.5f,
                                         ccy + kIconPx * 0.5f};
                // Icon opacity matches the toolbar pill text intent (slight
                // dim on idle, full on hover). Disabled state collapses
                // both states to one low-alpha value so it reads as
                // unavailable without disappearing entirely.
                const float baseOpacity = isEnabled
                    ? (0.78f + 0.22f * hv)   // 0.78 idle → 1.00 hover
                    : 0.35f;
                g_rt->DrawBitmap(iconBmp, dst, baseOpacity * fade,
                                 D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }

            // Publish hit rect. cmd = -1 when disabled so the click /
            // hover dispatch in editor_input.cpp ignores it (existing
            // contract — same shape as the Diff pill's disabled state).
            g_toolbarPills[g_toolbarPillCount] = {pr, isEnabled ? cmd : -1};
            ++g_toolbarPillCount;
        };

        drawIconBtn(undoLeft, undoRight, /*cmd=*/12, canUndo, L"undo.svg");
        drawIconBtn(redoLeft, redoRight, /*cmd=*/13, canRedo, L"redo.svg");
    }

    // ── Right: profile selector chip ──────────────────────────────────────
    // same symmetric pad as drawPill, plus kToolbarChevronWPx of trailing room for the "▾"
    // affordance. The label is centered in the LEFT (w - chevW) sub-rect; the chevron
    // occupies the trailing chevW band. Combined width keeps the chip visually balanced.
    {
        // reuse the geometry computed above for the undo/redo cluster positioning.
        // Variables aliased here so the existing block reads unchanged below.
        const int   nl     = pnLen;
        const float w      = profileW;
        const float prX    = profileLeft;
        const D2D1_RECT_F pr = {prX, cy, prX + w, cy + kToolbarPillH};

        // Hover state.
        const float target = (g_toolbarHoverProfile == 1) ? 1.0f : 0.0f;
        g_toolbarProfileHoverT = Editor_StepFade(g_toolbarProfileHoverT,
                                                  target, dt,
                                                  kToolbarHoverFadeSec);
        const float hv = Editor_EaseOutCubic(g_toolbarProfileHoverT);
        // profile selector background paint extracted to Editor_PillButton_DrawBackground.
        // No active state.
        PillBackgroundSpec  spec  = {pr, kToolbarPillRadius,
                                     PillVariant::Gradient,
                                     /*zeroAlphaIdle=*/false,
                                     /*paintActiveStroke=*/false};
        PillBackgroundState state = {hv, /*isActive=*/false,
                                     /*isDisabled=*/false, fade};
        Editor_PillButton_DrawBackground(spec, state, th);

        const D2D1_RECT_F labelRect = {prX, pr.top,
                                       prX + w - kToolbarChevronWPx, pr.bottom};
        const D2D1_RECT_F chevRect  = {prX + w - kToolbarChevronWPx, pr.top,
                                       prX + w, pr.bottom};
        g_dynBrush->SetColor(alpha(th.toolbarPillText, fade));
        g_rt->DrawTextW(pname, (UINT32)nl, g_fmtPillCenter, labelRect, g_dynBrush);
        // Chevron affordance. Lucide chevron-down.svg via the asset cache. Opacity-themed:
        // muted to statusLabel.a (same alpha the pre-slice DrawTextW path used) so the
        // chevron reads as affordance, not as primary content. Falls back to the U+25BE
        // glyph on asset-cache miss for visual safety.
        {
            const float chevOpacity = th.statusLabel.a * fade;
            // per-context lookup with lazy upload-on-miss.
            ID2D1Bitmap* chevBmp = Render_LookupAssetBitmap(L"chevron-down.svg");
            if (chevBmp) {
                constexpr float kChevIconPx = 12.0f;
                const float ccx = (chevRect.left + chevRect.right) * 0.5f;
                const float ccy = (chevRect.top + chevRect.bottom) * 0.5f;
                const D2D1_RECT_F dst = {ccx - kChevIconPx * 0.5f,
                                         ccy - kChevIconPx * 0.5f,
                                         ccx + kChevIconPx * 0.5f,
                                         ccy + kChevIconPx * 0.5f};
                g_rt->DrawBitmap(chevBmp, dst, chevOpacity,
                                 D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                g_dynBrush->SetColor(alpha(th.statusLabel, fade));
                g_rt->DrawTextW(L"▾", 1, g_fmtPillCenter, chevRect, g_dynBrush);
            }
        }

        g_toolbarProfileRect = pr;
    }
}

// ============================================================================
// Tool rail.
// ============================================================================

// Compute the tool rail outer rect. Left-docked vertical strip below the
// toolbar and above the status strip; slides in from off-left via the
// eased open tween.
D2D1_RECT_F Editor_ToolRailRect(float winW, float winH)
{
    if (g_toolRailOpenT <= 0.0f) return {0, 0, 0, 0};
    const float t = Editor_EaseOutCubic(g_toolRailOpenT);
    // 28.1c: the rail docks INSIDE shell.railSlot — the left strip between
    // toolbar bottom and status top. Runtime mode (shell inactive) falls
    // back to the legacy full-height docking math used by the few paths
    // that consult the rect when editor mode is closed.
    const EditorShell shell = Editor_ResolveShell(winW, winH);
    float top, bottom;
    if (shell.active) {
        top    = shell.railSlot.top    + kToolRailLeftGapPx;
        bottom = shell.railSlot.bottom - kToolRailLeftGapPx;
    } else {
        top    = (g_toolbarOpenT > 0.1f)
                   ? Editor_ToolbarRect(winW, winH).bottom + 6.0f
                   : kToolRailLeftGapPx;
        bottom = (g_statusStripOpenT > 0.1f)
                   ? Editor_StatusStripRect(winW, winH).top - 6.0f
                   : winH - kInspectorBottomReservePx;
    }
    if (bottom - top < 60.0f) bottom = top + 60.0f;

    const float dockedLeft = kToolRailLeftGapPx;
    const float offLeft    = -kToolRailWidthPx - 8.0f;
    const float left  = offLeft + (dockedLeft - offLeft) * t;
    const float right = left + kToolRailWidthPx;
    return {left, top, right, bottom};
}

bool Editor_PointInsideToolRail(float winW, float winH, float px, float py)
{
    if (g_toolRailOpenT <= 0.5f) return false;
    const D2D1_RECT_F r = Editor_ToolRailRect(winW, winH);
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
        default: return;
    }
    if (g_editorMode == EditorMode::LayoutEdit) {
        g_editorSelectIdx = g_selectedRectIdx;
        g_editorSelectT   = (g_editorSelectIdx >= 0) ? 1.0f : 0.0f;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Render the left tool rail. Tools are listed top-to-bottom in
// g_toolRailLayout; each gets a button row + an optional section gap
// before it. The active "Select" tool gets a cyan vertical accent bar
// at its left edge.
void RenderToolRail(const DisplayProfile& p, float winW, float winH, float dt)
{
    (void)p;
    if (!g_rt || !g_dynBrush || !g_fmtGlyphCenter) return;
    if (g_toolRailOpenT <= 0.001f) return;

    const D2D1_RECT_F outer = Editor_ToolRailRect(winW, winH);
    if (outer.right - outer.left < 12.0f) return;

    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(g_toolRailOpenT);
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    // Rail panel — rounded glass. Same vocabulary as the toolbar.
    DrawEditorPanel(outer, alpha(th.railPanel, fade),
                    D2D1::ColorF(0, 0, 0, 0),
                    /*radius=*/10.0f);

    const float centerX = (outer.left + outer.right) * 0.5f;
    const float bw      = outer.right - outer.left - 12.0f;
    const float bx      = centerX - bw * 0.5f;
    float by            = outer.top + kToolRailTopPadY;

    g_toolRailHitCount = 0;

    for (int i = 0; i < kToolRailButtonCount; ++i) {
        const ToolRailButton& b = g_toolRailLayout[i];
        if (b.isSection) {
            // Section separator: thin hairline + extra vertical gap.
            const float sepY = by + kToolRailSectionGapY * 0.5f;
            g_dynBrush->SetColor(alpha(th.railSeparator, fade));
            g_rt->FillRectangle({outer.left + 8.0f, sepY,
                                 outer.right - 8.0f, sepY + 1.0f},
                                g_dynBrush);
            by += kToolRailSectionGapY;
        }

        if (by + kToolRailButtonH > outer.bottom) break;  // viewport guard

        const D2D1_RECT_F br = {bx, by, bx + bw, by + kToolRailButtonH};

        // Per-button smoothed hover-T. Index by slot so hover state
        // survives reorder during a future tool addition.
        const int slot = i;
        const bool hovered = (g_toolRailHoverBtn == slot) && !b.isPlaceholder;
        const float target = hovered ? 1.0f : 0.0f;
        g_toolRailBtnHoverT[slot] = Editor_StepFade(g_toolRailBtnHoverT[slot],
                                                     target, dt,
                                                     kToolRailHoverFadeSec);
        const float hv = Editor_EaseOutCubic(g_toolRailBtnHoverT[slot]);

        const bool isActive = (b.cmd == TRC_Select);

        // Composite background.
        D2D1_COLOR_F bg;
        if (isActive) bg = th.railBtnActiveBg;
        else {
            bg = th.railBtnHoverBg;
            bg.a = bg.a * hv;
        }
        if (hv > 0.0f && !isActive) bg = th.railBtnHoverBg, bg.a *= hv;

        if (bg.a > 0.0f) {
            DrawEditorPanel(br, alpha(bg, fade),
                            D2D1::ColorF(0, 0, 0, 0),
                            /*radius=*/kToolRailButtonRadius);
        }

        // Active accent bar (left of the active tool button). 2px cyan
        // stripe — same "selection-aware accent" the inspector uses,
        // visually anchoring "this is the current tool".
        if (isActive) {
            g_dynBrush->SetColor(alpha(th.railActiveAccent, fade));
            const float accentY0 = br.top + 6.0f;
            const float accentY1 = br.bottom - 6.0f;
            g_rt->FillRectangle({outer.left + 2.0f, accentY0,
                                 outer.left + 4.0f, accentY1},
                                g_dynBrush);
        }

        // Icon. Lucide SVG via the asset cache (pre-warmed in InitD2D's editor-icon load).
        // The SVG is rasterized once at white (currentColor → #FFFFFF in
        // PreprocessSvgForD2D Step 4); the bitmap's alpha channel carries shape.
        //
        // per-state theming is now a vertical "lit from above" gradient INSIDE the icon
        // silhouette (top brighter, bottom dimmer), via DrawIconGlyphGradient's
        // opacity-mask layer pattern (mirrors paintGradStrip at main.cpp- 1696). Active
        // state is the brightest (neutral-200 bottom), hover one notch dimmer
        // (neutral-300), idle dimmest (--muted-foreground bottom). All three pairs use
        // --foreground at the top, so glyphs read consistently from above and
        // token-shift from below. Placeholder state attenuates the layer opacity by
        // 0.45 just as the prior alpha-tinted DrawBitmap did.
        //
        // Asset-cache miss falls back to the legacy Unicode glyph so a missing icon file
        // (or a pre-load that hasn't run yet) doesn't leave the rail visually broken.
        {
            // per-context lookup with lazy upload-on-miss.
            ID2D1Bitmap* iconBmp = nullptr;
            if (b.iconBasename) {
                iconBmp = Render_LookupAssetBitmap(b.iconBasename);
            }
            if (iconBmp) {
                constexpr float kRailIconPx = 18.0f;
                const float bcx = (br.left + br.right) * 0.5f;
                const float bcy = (br.top + br.bottom) * 0.5f;
                const D2D1_RECT_F dst = {bcx - kRailIconPx * 0.5f,
                                         bcy - kRailIconPx * 0.5f,
                                         bcx + kRailIconPx * 0.5f,
                                         bcy + kRailIconPx * 0.5f};
                // Per-state gradient stops (top stop is always
                // --foreground; bottom stop varies with state).
                const D2D1_COLOR_F topStop = {0.980f, 0.980f, 0.980f, 1.0f};
                D2D1_COLOR_F botStop;
                if (isActive)        botStop = {0.898f, 0.898f, 0.898f, 1.0f};  // --primary / neutral-200
                else if (hv > 0.0f)  botStop = {0.832f, 0.832f, 0.832f, 1.0f};  // neutral-300
                else                 botStop = {0.639f, 0.639f, 0.639f, 1.0f};  // --muted-foreground
                // Smooth idle↔hover bottom transition via hv.
                if (!isActive && hv > 0.0f && hv < 1.0f) {
                    const float idleB = 0.639f, hoverB = 0.832f;
                    const float v = idleB + (hoverB - idleB) * hv;
                    botStop = {v, v, v, 1.0f};
                }
                float opacity = b.isPlaceholder ? 0.45f : 1.0f;
                opacity *= fade;
                DrawIconGlyphGradient(iconBmp, dst, topStop, botStop, opacity);
            } else {
                D2D1_COLOR_F glyphCol = isActive ? th.railBtnActiveText
                                                 : th.railBtnIdle;
                if (b.isPlaceholder) glyphCol.a *= 0.45f;
                g_dynBrush->SetColor(alpha(glyphCol, fade));
                g_rt->DrawTextW(b.glyph, 1, g_fmtGlyphCenter,
                                D2D1_RECT_F{br.left, br.top, br.right, br.bottom},
                                g_dynBrush);
            }
        }

        if (!b.isPlaceholder && g_toolRailHitCount < kToolRailMaxButtons) {
            g_toolRailHits[g_toolRailHitCount] = {br, slot};
            ++g_toolRailHitCount;
        }
        by += kToolRailButtonH + kToolRailButtonGapY;
    }

    // ── Tooltip ──────────────────────────────────────────────
    // Dwell-then-fade-in tooltip for the currently hovered rail button. Tick the dwell
    // state every frame so the timer advances continuously. Reset whenever the hovered
    // button changes (so each new hover starts its own dwell window — no carry-over from a
    // previous hover).
    //
    // hard-snap the fade value to 0 on hover-target change. The earlier design let T ease
    // out naturally so a still-visible tooltip would fade rather than vanish — but in
    // practice that caused a stale-feeling pop: with T near 1.0 from a completed dwell on
    // the previous icon, the very next frame would draw the new icon's tooltip panel at
    // near-full opacity (correct text/position, carried-over alpha) and only then begin
    // fading. The visual read was "the old tooltip lingered onto the new icon." Snapping T
    // to 0 makes every hover change deterministic: rapid sweeps render nothing, only a
    // sustained dwell surfaces a tooltip, and the panel always fades in from 0 against the
    // authoritative hover identity. Text and position are still derived from
    // g_toolRailHoverBtn at render time, so identity is never stale by construction.
    if (g_toolRailHoverBtn != g_toolRailTooltipBtn) {
        g_toolRailTooltipBtn   = g_toolRailHoverBtn;
        g_toolRailTooltipDwell = g_animTime;
        g_toolRailTooltipT     = 0.0f;
    }
    const bool   dwellMet = (g_toolRailTooltipBtn >= 0) &&
        ((g_animTime - g_toolRailTooltipDwell) >= (double)kEditorTooltipDwellSec);
    const float  ttTarget = dwellMet ? 1.0f : 0.0f;
    g_toolRailTooltipT = Editor_StepFade(g_toolRailTooltipT, ttTarget, dt,
                                         kEditorTooltipFadeSec);
    if (g_toolRailTooltipT > 0.001f && g_toolRailHoverBtn >= 0 &&
        g_toolRailHoverBtn < kToolRailButtonCount)
    {
        const ToolRailButton& tb = g_toolRailLayout[g_toolRailHoverBtn];
        if (tb.tooltip && tb.tooltip[0]) {
            // Find the hovered button's rect via the hit-test array.
            D2D1_RECT_F btnRect = {0, 0, 0, 0};
            for (int j = 0; j < g_toolRailHitCount; ++j) {
                if (g_toolRailHits[j].slot == g_toolRailHoverBtn) {
                    btnRect = g_toolRailHits[j].r;
                    break;
                }
            }
            if (btnRect.right > btnRect.left) {
                const int tlen = (int)wcslen(tb.tooltip);
                // Width: rough 7.0 px/char + 2*PadX. The label is short
                // enough (always under ~16 chars in v1) that the
                // approximation lands inside DirectWrite's actual layout
                // by a couple of pixels — acceptable for a label panel
                // and avoids a per-frame IDWriteTextLayout allocation.
                const float ttW = (float)tlen * 7.0f + 2.0f * kEditorTooltipPadXPx;
                const float ttH = kEditorTooltipHeightPx;
                const float ttX = btnRect.right + kToolRailTooltipOffsetX;
                const float ttY = btnRect.top + 0.5f * ((btnRect.bottom - btnRect.top) - ttH);
                const D2D1_RECT_F ttR = {ttX, ttY, ttX + ttW, ttY + ttH};
                const float ttFade = Editor_EaseOutCubic(g_toolRailTooltipT) * fade;
                Editor_DrawTooltipPanel(ttR, tb.tooltip, tlen, ttFade);
                (void)kToolRailTooltipPadYPx;
            }
        }
    }
}
