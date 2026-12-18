// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor overlay (depth-tinted outlines, halo, banners).
//
// The overlay sits on top of the canvas in editor mode. Three visual concerns share this
// header:
//   • Layout debug outlines     — depth-tinted nested container rings.
//   • Multi-channel selection   — hue + luminance + motion + softness + thickness + shape,
//     so the selected rect stays identifiable on grayscale displays and for color-blind
//     authors.
//   • Banner geometry           — the warning/error panel and the inspector banner-dodge
//     math share these numbers.
//
// constants + g_lastBannerBottomY extern landed first. RenderLayoutDebugOverlay moved out
// of main.cpp into a real .cpp TU. This header now also declares the externs + helper
// forward decls the overlay TU needs from main.cpp (g_dynBrush, g_fmtDebug, etc., plus
// DrawLabelChip, DrawEditorPanel, and the layout-error helpers). The "everything overlay
// reads from main.cpp" surface lives here, not in an umbrella header.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <cstddef>
#include <map>
#include <string>

#include <d2d1.h>
#include <dwrite.h>

#include "../scene_types.h"  // DisplayProfile / LayoutType / ZoneConfig / LayoutDebugRect
#include "../render/render_d2d.h"  // g_factory / g_dynBrush / g_fmtDebug canonical extern
#include "editor_design_system.h"  // EditorStroke (selection halo stroke widths)
                                    // site

// Depth palette — 6-entry rotation for nested container outlines.
// Kept as an array (indexed by depth) rather than as a struct field
// because the access pattern is "palette[depth % N]".
static constexpr D2D1_COLOR_F kEditorDepthPalette[] = {
    {1.00f, 0.55f, 0.20f, 1.0f},  // orange
    {0.55f, 1.00f, 0.35f, 1.0f},  // lime
    {0.35f, 0.80f, 1.00f, 1.0f},  // sky
    {1.00f, 0.40f, 0.85f, 1.0f},  // magenta
    {1.00f, 0.90f, 0.30f, 1.0f},  // yellow
    {0.65f, 0.55f, 1.00f, 1.0f},  // violet
};
static constexpr int kEditorDepthN = (int)(sizeof(kEditorDepthPalette) /
                                            sizeof(kEditorDepthPalette[0]));

// multi-signal selection styling for color-blind accessibility. The selected rect renders
// as a STACK of independent perceptual channels so it remains identifiable in grayscale, on
// low-brightness monitors, and over compressed video. Four orthogonal signals:
//   • Hue        — kSelectCol outer outline (existing cyan)
//   • Luminance↑ — white inner stroke, inset
//   • Luminance↓ — dark carving stroke, outset (carves the edge from bright bg)
//   • Motion     — breathing pulse on the outer outline (sin g_animTime)
// Plus the existing 4-ring outer glow (softness) and hover-vs-select thickness contrast
// (1.5px hover vs 3.0px select). Six channels of redundancy, only one of which is hue —
// color-blind authors get the same identifiability. kSelectionOuterStroke (3.0): primary
// outline (hue + motion). STRICTNESS- RULE EXCEPTION — sits between EditorStroke::medium
// (2.0) and a non-existent heavier token; single-consumer halo-specific stroke that
// reinforces the selection emphasis (vs hover's EditorStroke::thin = 1.5). Kept halo-local.
// If a second consumer ever needs this weight, promote.
static constexpr float kSelectionOuterStroke    = 3.0f;
// kSelectionInnerStroke / kSelectionContrastStroke / kSelectionCornerStroke retired —
// sourced from EditorStroke::thin / hairline / medium (foundation, identical values,
// semantic match). Insets stay halo-local: STRICTNESS-RULE EXCEPTION — they're INSET
// distances (geometric offsets), not strokes, and the foundation stroke namespace is
// semantically wrong for them. The fact that the numbers happen to coincide with stroke
// widths today (both 1.5) is not a foundation match.
static constexpr float kSelectionInnerInset     = 1.5f;
static constexpr float kSelectionContrastInset  = 1.5f;
// bumped inner ring alpha from 0.85 → 0.95 for stronger luminance contrast against bright
// zone backgrounds. The white ring is the primary grayscale-survivable signal — at 0.85 it
// was visibly translucent on light grey content; 0.95 reads as nearly solid white while
// preserving a slight glass quality. Same field name retained so no caller plumbing
// changes. STRICTNESS-RULE EXCEPTION: alphas live outside the spacing scale per the
// documented exception for "color alpha values 0.0–1.0".
static constexpr float kSelectionInnerAlpha     = 0.95f;
// STRICTNESS-RULE EXCEPTION: dark carving stroke's alpha; intentionally lower than
// kSelectionInnerAlpha so the white ring dominates (luminance↑ is the primary signal;
// luminance↓ is supporting edge definition). Color-alpha exception applies.
static constexpr float kSelectionContrastAlpha  = 0.35f;
// STRICTNESS-RULE EXCEPTION: per-component geometric threshold — below 6px the inner ring
// would visually fuse with the outer outline.
static constexpr float kSelectionInnerMinPx     = 6.0f;
// corner brackets — small "L"-shaped tick marks at each corner of the selected rect.
// Independent SHAPE channel: a four-corner L pattern is unmistakable as "this is selected"
// even in grayscale, on monochrome monitors, or in compressed video, and it never collides
// with the hue-based outline. Length is in canvas units (the editor transform handles the
// scale-down). STRICTNESS-RULE EXCEPTION: per-component bracket-arm length in canvas units;
// coincides with EditorSpacing::s12 but the semantic is "bracket arm length", not "section
// gap" — coincidence not equivalence.
static constexpr float kSelectionCornerLenPx    = 12.0f;
// STRICTNESS-RULE EXCEPTION: corner alpha matches the inner ring's 0.95 — bracket marks
// need the same near-solid presence as the luminance↑ ring to read as authored shape rather
// than a wash.
static constexpr float kSelectionCornerAlpha    = 0.95f;
// STRICTNESS-RULE EXCEPTION: per-component geometric threshold — below 28px the four
// brackets would visually fuse with the inner ring (the bracket arms span ~12px each → 24px
// total per edge plus the inner ring's strokes ≈ 28px clearance needed).
static constexpr float kSelectionCornerMinPx    = 28.0f;

// Banner geometry — used by the error/warning panel itself AND by the editor
// chrome banner to dodge below it without guessing a magic ceiling.
static constexpr float kEditorBannerLineH    = 16.0f;
static constexpr float kEditorBannerHeaderH  = 22.0f;
static constexpr float kEditorBannerPadV     = 6.0f;
static constexpr int   kEditorBannerMaxLines = 8;

// snapshot-diff pin record. One entry per pinned zone id — the "before" rect captured at
// pin time. Lives here (rather than in scene_types) because the snapshot pin/diff workflow
// is entirely an editor overlay concept; nothing else in the engine consumes SnapshotEntry.
struct SnapshotEntry { float x, y, w, h; };

// Published by RenderLayoutDebugOverlay's banner block; consumed by
// RenderEditorChrome's banner-dodge. -1 means "no banner drawn this frame";
// any non-negative value is the banner's bottom-edge Y in client pixels.
// Single-threaded render path — no synchronization needed.
//
// Storage lives in main.cpp; declared here so any TU that includes
// editor_overlay.h can read or write it.
extern float g_lastBannerBottomY;

// ─── Globals the overlay TU reads (definitions live in main.cpp) ───────────
// external linkage on each of these so editor_overlay.cpp can reach them. main.cpp drops
// `static` on the matching definitions; the (g_editorMode, g_lastBannerBottomY, g_rt,
// g_windowHeight) externs live in neighbouring editor headers already. Single-threaded
// render path; no synchronization concerns.
//
// g_factory / g_dynBrush / g_fmtDebug externs moved to render_d2d.h (canonical extern site
// for every D2D handle). The #include above brings them in transitively. The remaining
// externs in this block are non-D2D state owned by main.cpp.
struct EditorTheme;  // forward decl — only the pointer is named here
extern bool                    g_debugOverlay;
extern double                  g_animTime;
extern int                     g_activeProfileIdx;
extern int                     g_selectedRectIdx;
extern bool                    g_snapshotShow;
extern std::map<std::wstring, SnapshotEntry> g_snapshotPinned;
extern std::wstring            g_snapshotLabel;
extern const EditorTheme*      g_editorTheme;

// ─── Helpers the overlay TU calls (definitions live in config_parse.cpp) ──
// LayoutTypeStr / LayoutErrorFixHint / ExtractErrorZoneId moved from main.cpp to
// src/config/config_parse.cpp alongside the validation cluster they belong to. Signatures
// unchanged — multiple compatible decls in C++ are legal and the include graph stays
// narrow: editor_overlay.cpp does not need to pull config_parse.h.
//
// DrawEditorPanel / DrawLabelChip moved to editor_chrome.h — editor_overlay.cpp reaches
// them via #include "editor_chrome.h".
const wchar_t*  LayoutTypeStr(LayoutType t);
const wchar_t*  LayoutErrorFixHint(const std::wstring& msg);
std::wstring    ExtractErrorZoneId(const std::wstring& msg);

// ─── Overlay entry point ───────────────────────────────────────────────────
// Renders the depth-tinted layout outlines and leaf rects (plain strip only; in
// the editor Labels draws just the name tags), the snapshot diff overlay,
// selection breadcrumb panel, error/warning banner, and the footer legend.
// Fills nothing over the strip. Pure visualization: reads p.debugRects + p.layout + p.zones,
// writes only g_lastBannerBottomY as a side-output. Drawn from Render()
// between the per-zone content pass and the editor chrome / inspector pass.
void RenderLayoutDebugOverlay(const DisplayProfile& p, float winW, float winH);

// ─── Grid cell guides ──────────────────────────────────
// Decoupled from RenderLayoutDebugOverlay so the editor can show grid-cell separators
// independently of the depth-tinted container outlines. Walks p.debugRects, draws vertical
// + horizontal cell separators inside every LayoutType::Grid container with columns>0 &&
// rows>0. Same kGridLineCol (th.gridGuide), same FillRectangle math as the original block —
// verbatim lift. Caller decides z-order; intended to render BEFORE RenderLayoutDebugOverlay
// so depth-tinted outlines paint on top (preserves the pre-Slice-12 z-stack when both are
// on).
void RenderEditorGridGuides(const DisplayProfile& p, float winW, float winH);

// ─── Sibling gaps ──────────────────────────────────────
// Sibling visual layer to the Grid pass above. Walks p.debugRects; for each Row / Column
// container with ≥2 direct children (parentIdx == self), fills the gap region between
// adjacent siblings using the same th.gridGuide color. Same z-order intent as
// RenderEditorGridGuides: render BEFORE RenderLayoutDebugOverlay so the depth-tinted
// outlines paint on top.
void RenderEditorGapGuides(const DisplayProfile& p, float winW, float winH);

// ─── Unified rect-identification tabs ────────────────
// Figma-style frame-badge tabs at the top-right inside each container and leaf rect.
// Replaces the old top-left "{zoneId} (c=,r=)" / "{type} d=N" label pass (deleted from
// RenderLayoutDebugOverlay). Each tab carries:
//   • Bold name run — profile name (root), synthesized {Type}{N} (nested container), or
//     zoneId (leaf).
//   • Regular metadata run — " Container [Parent|Child] " for containers, " [Child] " for
//     leaves; followed by an authored-size + compiled-dimensions tuple.
// Subtle vertical gradient background (tabGradientStart → tabGradientEnd). Nested rects
// sharing a top edge stack their tabs vertically to keep both readable.
//
// Render z-order: called AFTER RenderEditorChrome so tabs sit on top of selection halo,
// brackets, and resize handles (Figma-style "metadata-overlay sits on top").
// Editor-mode-only gate, plus an OR-gate on (g_debugOverlay || g_editorGrid) so
// Overlay-alone identification still works and Grid-alone visualization gains
// identification.
//
// For LayoutType::Unset profiles (parse failure of profile_layout post-Phase-31.6), a
// single phantom "Manual" root tab is drawn at the canvas's top-right; per-leaf tabs follow
// the normal leaf branch.
void RenderEditorRectTabs(const DisplayProfile& p, float winW, float winH);

// V15-2.2 — RenderDragAffordanceGhost retired. Replaced by inline ghost phase in main.cpp's
// zone loop that calls RenderZone at the cursor-anchored ghost rect via
// Editor_TryGetGhostRect- ForZoneId (tier 6 third canonical instance; cluster grows 2→3).

// Container tab hit-test exposure. Generalizes the original Phase-30.5-Slice-3o root-only
// accessor: now walks per-frame storage populated by RenderEditorRectTabs for EVERY
// container tab (root + nested). Coordinates are CANVAS-space (matches d.outerX/Y/W/H); the
// LBDOWN handler converts the client-space mouse point via Editor_ViewToCanvas before
// calling.
//
// On match, writes the matching container's index in p.debugRects to outDebugIdx and
// returns true; on miss, leaves outDebugIdx untouched and returns false.
//
// Returns false on:
//   • No container tab under the point (the common case — caller falls through to
//     FindDeepestRectAt for body clicks).
//   • Editor mode off / RenderEditorRectTabs gated (no storage published).
//   • Manual-coord profile (no real root container debugRect to publish; the manualRoot
//     DrawTab_ phantom uses default outRect=nullptr).
//   • Frames before the first RenderEditorRectTabs call.
//
// LEAVES intentionally do NOT publish hit rects — they're already mouse-selectable via
// FindDeepestRectAt's depth race against their occluding-children-free bodies. The
// nested-container reachability problem this accessor solves is specifically that container
// bodies are occluded by their children and lose the depth race; the tab gives them a
// dedicated hit surface.
bool Editor_TryGetTabHit(float canvasX, float canvasY, int& outDebugIdx);
