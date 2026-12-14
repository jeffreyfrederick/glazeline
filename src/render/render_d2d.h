// ────────────────────────────────────────────────────────────────────────────
// Glazeline — D2D / DirectWrite / WIC global handles + background gradient brush rebuild +
// TextAlign→DWrite adapter.
//
// "Permanent home" for the long-lived D2D objects that InitD2D allocates and Cleanup
// releases. Three responsibilities:
//
//   1. Definition-site for every D2D / DirectWrite / WIC handle the rest of the renderer
//      reaches through extern. Single TU owns the storage; everyone else gets one header to
//      include.
//   2. RebuildBgBrushes — the background gradient brush pair (g_bgBrush + g_clockBgBrush)
//      is rebuilt on every profile switch (window-height change) and on startup. Lives here
//      because it ONLY touches D2D-domain state: the two ColorSpec sources (g_colBg /
//      g_clockBg, externed in from main.cpp), g_windowHeight (externed in from main.cpp's
//      viewport block), and the gradient brushes themselves. Also drops the gradient brush
//      cache via InvalidateGradBrushCache so prior-profile entries don't linger.
//   3. ToDWriteAlign — config-time TextAlign→DWRITE_TEXT_ALIGNMENT adapter. Audit-pattern
//      catch: only InitD2D calls it (g_cfg.layout.brand / .clock alignment fields fed into
//      MakeFmt).
//
// Shape A scope decision: ONLY the global definitions, RebuildBgBrushes, and ToDWriteAlign
// migrated. InitD2D / Cleanup BODIES stay in main.cpp.
//
// Canonical-extern strategy: once this header exists, the five pre-existing "local extern
// blocks" (render_brushes.h / render_text.h / editor_chrome.cpp / editor_overlay.h /
// editor_viewport.h) are replaced with #include "render/render_d2d.h". Multiple extern
// decls of one symbol are legal C++ — the cleanup is deliberate consolidation, not a
// correctness fix, so the canonical site doesn't compete with stale local externs that
// future readers might paste from.
//
// Shape A: lifted from main.cpp:
//   • Global definitions for g_factory / g_rt / g_brandBitmap / g_wic / g_dw / g_fontColl /
//     g_wBrush / g_dynBrush / g_bgBrush / g_clockBgBrush / g_brandShadow / g_clockFade /
//     g_clockFadeLayer / g_fmtBrand / g_fmtBadge / g_fmtClock / g_fmtCarousel / g_fmtDebug
//     / g_fmtInspectorHead / g_fmtInspectorVal / g_fmtGlyphCenter / g_fmtPillCenter.
//     (g_textBrushCache retired by the per-context migration; lives now as
//     RenderContext::textBrushCache.)
//   • RebuildBgBrushes               (formerly main.cpp)
//   • ToDWriteAlign                  (formerly main.cpp)
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>
#include <dwrite.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <cstdint>
#include <map>
#include <vector>

#include "../scene_types.h"   // TextAlign (config-domain enum) for ToDWriteAlign signature

// ─── D2D / DirectWrite / WIC handles ──────────────────────────────────────
// Single definition site is render_d2d.cpp. Every other TU that touches
// these reaches them through this header (or via transitive include from
// render_brushes.h / render_text.h / editor_chrome.cpp / editor_overlay.h /
// editor_viewport.h, which now include this header instead of carrying
// their own extern blocks).
extern ID2D1Factory*           g_factory;
// Base-class typed so non-HwndRT render targets (e.g., ID2D1DCRenderTarget
// for the native popup window's layered-window path) can be temporarily
// assigned during their own render pass. The Hwnd-specific pointer below
// stays available for Resize / GetHwnd / WindowState checks.
extern ID2D1RenderTarget*      g_rt;
extern ID2D1HwndRenderTarget*  g_rtHwnd;
extern IDWriteFactory*         g_dw;
extern IDWriteFontCollection1* g_fontColl;
// separate font collection for editor/dev chrome (Geist static instances). Decouples editor
// typography from per-profile content typography so changing g_cfg.typography.family
// doesn't bleed into editor chrome and vice versa. Loaded once at InitD2D, released in
// Cleanup — session-static, no profile-switch rebuild.
extern IDWriteFontCollection1* g_fontCollEditor;
// System-installed font collection. See render_d2d.cpp for ownership /
// fallback contract. Per-zone ZoneConfig::fontFamily resolves against this;
// chrome (g_fontCollEditor) is unaffected.
extern IDWriteFontCollection*  g_sysColl;
extern IWICImagingFactory*     g_wic;
extern ID2D1Bitmap*            g_brandBitmap;

// ─── Solid brushes ────────────────────────────────────────────────────────
// g_wBrush is the immutable white brush (anything that always paints in
// pure white). g_dynBrush is the project's shared "set color before each
// draw" brush — every solid-fill path mutates it via SetColor() right
// before a draw call. Render-thread exclusive; no synchronization.
extern ID2D1SolidColorBrush*   g_wBrush;
extern ID2D1SolidColorBrush*   g_dynBrush;

// ─── RenderContext — cross-device peer-context contract ────
//
// A RenderContext bundles the three globals every cross-device peer needs to swap together:
// the typed Hwnd render target, its base-typed alias, and a matched solid brush. The
// "active" context is the one g_rt / g_rtHwnd / g_dynBrush currently point at. Default
// active = g_renderMain (canonical primary, set up at the end of InitD2D);
// SetActiveRenderContext repoints the three globals at another context's matching members
// and updates g_renderActive accordingly.
//
// Contract (READ BEFORE INTRODUCING A NEW CONTEXT):
//
//  (a) SetActiveRenderContext is for CROSS-DEVICE peer contexts — a second HwndRT bound to
//      a different HWND, a DCRenderTarget for a layered window, anything whose device
//      differs from g_renderMain's. The content panel's single-pointer g_rt swap at
//      editor_content_panel.cpp is the cheaper SAME-DEVICE sub-RT pattern (an
//      ID2D1BitmapRenderTarget created via g_rtHwnd->CreateCompatibleRenderTarget — same
//      device, so g_dynBrush stays valid without re-binding). That pattern deliberately
//      stays as-is; do NOT replace it with SetActiveRenderContext.
//
//  (b) Nesting / restoration: callers save g_renderActive's value before switching and
//      restore it after EndDraw. NEVER hardcode the restore target — restoring to
//      g_renderMain is wrong if the caller is itself nested inside another peer's paint.
//      Pattern: RenderContext* prev = g_renderActive; SetActiveRenderContext(myCtx); ...
//      BeginDraw / Draw / EndDraw ... SetActiveRenderContext(*prev);
//
//  (c) Ownership: g_renderMain's members (rtHwnd / rtBase / dynBrush) are non-owning views
//      — the underlying objects are owned by the existing globals and released on the
//      existing main.cpp Cleanup path.
//
//  (d) Forward flag — REVISED. ASSET BITMAP CACHE: CLOSED — moved per-context as the
//      `assetBitmaps` member below. Lookups route through Render_LookupAssetBitmap which
//      re-uploads lazily from g_wicCache (the device-INDEPENDENT WIC source map) on miss in
//      the active context. Dock-ready: when dock content rendering lands, the dock's
//      RenderContext owns its own per-RT bitmap cache that re-uploads at first frame. Old
//      behavior fell through to main's RT-bound bitmaps from any context — UB-adjacent in
//      cross-device peer setups. g_textBrushCache and g_gradBrushCache — CLOSED in the
//      per-context brush-cache slice. Both caches are now RenderContext members
//      (textBrushCache + gradBrushCache + gradBrushCacheOrder); the helpers
//      (GetCachedSolidBrush, MakeAlphaRampBrush, MakeGradBrush) consult g_renderActive's
//      maps and create brushes against the ACTIVE context's RT. Per-context teardown via
//      ReleaseBrushCachesFor pairs with ReleaseAssetBitmapsFor at every context-release
//      site. MAIN-CONTEXT-ONLY debug asserts retired. The PillButton Gradient-variant dock
//      prohibition dissolves by construction (gradient brushes route through the active
//      context's cache; cross-device misuse is no longer possible).
// Gradient brush cache entry — keyed by the FNV64 of (ColorSpec, p0, p1) canonicalized for
// axis-aligned gradients. Promoted out of render_brushes.cpp's file-local anonymous
// namespace in the per-context migration so RenderContext can hold the map by value.
// Trivial single-pointer struct; room to grow if future profiling wants per-entry metadata.
struct GradBrushCacheEntry {
    ID2D1LinearGradientBrush* brush = nullptr;
};

struct RenderContext {
    ID2D1HwndRenderTarget*  rtHwnd   = nullptr;  // HWND-bound; null for non-Hwnd peers (DC RT)
    ID2D1RenderTarget*      rtBase   = nullptr;  // base-typed alias of rtHwnd OR a non-Hwnd RT
    ID2D1SolidColorBrush*   dynBrush = nullptr;  // matched to rtBase's device

    // per-context asset bitmap cache (closes forward flag (d) for bitmaps). Device-bound
    // D2D bitmaps created via CreateBitmapFromWicBitmap against this context's RT.
    // Owner-released by the consumer that owns the context: g_renderMain's entries are
    // released in Cleanup() (main.cpp); a peer context (dock's s_dockCtx) releases via
    // ReleaseAssetBitmapsFor in its own tear-down. WIC sources (g_wicCache in
    // render_assets.h) are device-INDEPENDENT and shared across all contexts — the cache
    // here holds only the GPU-side uploads keyed off those sources.
    std::map<std::wstring, ID2D1Bitmap*> assetBitmaps;

    // Per-context brush caches (closes forward flag (d) for text +
    // gradient brushes). Both maps are device-bound and must be
    // released BEFORE this context's rtBase/rtHwnd is released:
    //   • textBrushCache — keyed by packed RGBA8 uint32. Solid-color
    //     brush instances; cache OWNS the only ref (no AddRef on
    //     lookup). Used by GetCachedSolidBrush in the layout text
    //     path. Cleared per-context by ReleaseBrushCachesFor.
    //   • gradBrushCache — keyed by FNV64 of (ColorSpec, p0, p1).
    //     Linear gradient brushes; cache holds ONE ref, callers
    //     receive an AddRef'd reference (must Release after use).
    //     Used by MakeAlphaRampBrush / MakeGradBrush.
    //     gradBrushCacheOrder is the FIFO eviction queue (cap at
    //     GRAD_BRUSH_CACHE_MAX in render_brushes.h).
    std::map<uint32_t, ID2D1SolidColorBrush*> textBrushCache;
    std::map<uint64_t, GradBrushCacheEntry>   gradBrushCache;
    std::vector<uint64_t>                     gradBrushCacheOrder;

    // Growth note: per-context wBrush, per-context bg / clock / shadow
    // gradient brushes. Added incrementally as peer surfaces start
    // consuming them — keep this struct minimal until forced otherwise.
};

// release every bitmap in a context's asset cache, then clear the map. Idempotent; safe to
// call on a zero-initialized RenderContext. Used by Cleanup() for g_renderMain and by
// ReleaseDockContext for the dock's peer context.
void ReleaseAssetBitmapsFor(RenderContext& ctx);

// Per-context migration — release every cached brush in `ctx` (textBrushCache +
// gradBrushCache + gradBrushCacheOrder) and clear the maps. Idempotent; safe on a
// zero-initialized RenderContext. Mirrors ReleaseAssetBitmapsFor's shape; called by every
// context-teardown site (main's Cleanup, ReleaseDockContext, NativePopup_
// ReleaseRTAndBitmap). Implementation lives in render_brushes.cpp but the declaration sits
// here so context-owner TUs don't need to pull the brush header just for teardown.
void ReleaseBrushCachesFor(RenderContext& ctx);

extern RenderContext  g_renderMain;     // canonical primary context (non-owning views into the long-lived globals)
extern RenderContext* g_renderActive;   // points at the currently-active context; default = &g_renderMain

void SetActiveRenderContext(RenderContext& ctx);

// ─── Background gradient brushes + clock fade layer ───────────────────────
// g_bgBrush / g_clockBgBrush — rebuilt on every profile switch (window-
// height change) by RebuildBgBrushes; their gradient stops are sized to
// g_windowHeight so vertical stops aren't crushed against a short rect.
// g_brandShadow — drop shadow cast by the brand panel onto the bg to its
// right. g_clockFade + g_clockFadeLayer — opacity mask for the carousel
// right-edge fade. Created once in InitD2D; never rebuilt mid-session.
extern ID2D1LinearGradientBrush* g_bgBrush;
extern ID2D1LinearGradientBrush* g_clockBgBrush;
extern ID2D1LinearGradientBrush* g_brandShadow;
extern ID2D1LinearGradientBrush* g_clockFade;
extern ID2D1Layer*               g_clockFadeLayer;

// ─── Long-lived IDWriteTextFormat handles ─────────────────────────────────
// One format per major typography role. Created in InitD2D from
// g_cfg.typography and held for the process lifetime; per-zone shaping
// holds these through ComPtrs. Released in Cleanup before g_dw / g_rt.
extern IDWriteTextFormat* g_fmtBrand;
extern IDWriteTextFormat* g_fmtBadge;
extern IDWriteTextFormat* g_fmtClock;
extern IDWriteTextFormat* g_fmtCarousel;
extern IDWriteTextFormat* g_fmtDebug;          // Debug overlay labels
extern IDWriteTextFormat* g_fmtInspectorHead;  // Inspector section headers (legacy — still on breadcrumb/EDITOR badge/draftTag)
extern IDWriteTextFormat* g_fmtInspectorVal;   // Inspector primary values (legacy — still on breadcrumb path/FPS/status segments)
extern IDWriteTextFormat* g_fmtGlyphCenter;    // single-glyph rail buttons
extern IDWriteTextFormat* g_fmtPillCenter;     // pill/chip-centered text
extern IDWriteTextFormat* g_fmtModalTitle;     // modal title (Bold 13pt; body-size match)
// ─── Design-system type scale (foundation slice) ──────────────────────────
// Inspector-field-area typography. Weight hierarchy (HIG-style): SemiBold headers, Regular
// labels, Medium values. Header gets uppercase + letterspacing applied at draw time
// (per-call CreateTextLayout + SetCharacterSpacing) because IDWriteTextFormat carries
// weight/size/family but not transforms. Later sections of the chrome migrate from
// g_fmtInspector Head/Val to these tokens as they're restyled — see propagation pattern
// comment in editor_inspector.cpp's spacing-scale block.
extern IDWriteTextFormat* g_fmtInspectorHeader;   // SemiBold 11, used uppercase + letterspaced at draw
extern IDWriteTextFormat* g_fmtInspectorLabel;    // Regular 13
extern IDWriteTextFormat* g_fmtInspectorValue;    // Medium 13 (apply g_typoTnum at the layout for tabular figures)
extern IDWriteTextFormat* g_fmtInspectorCaption;  // Medium 11
extern IDWriteTextFormat* g_fmtInspectorPrefix;   // ExtraBold 13 — in-field prefix labels (W/H/X/Y/ROLE/ID); LEADING + CENTER, callers right-align via per-call layout
// big "R×C" header in the GRID inspector section. Bold 28 (LEADING + NEAR) — the only
// big-display type tier in the inspector. Only consumed by the grid section's live
// "rows×cols" summary; created in MakeInspectorTextFormats alongside the other editor
// formats.
extern IDWriteTextFormat* g_fmtGridSectionHeader;
// Hex-mono format — Geist Mono SemiBold 13 for fixed-width hex displays in editor chrome.
// Spec-matched to g_fmtInspector Value (size, weight, alignment) so the swap is
// metric-for-metric except for the fixed-width glyph cell.
//
// Consumers (N=2 — name dropped its picker-specific prefix at the stop-list addition):
//   • editor_inspector_pickers.cpp's hex field (editable, picker chrome). Draw + caret-math
//     share one IDWriteTextLayout built from this format — PadWrite rule satisfied by
//     construction.
//   • editor_inspector_pickers.cpp's gradient-stop list hex column (display-only — single
//     DrawTextW per row, no caret math).
//
// See render_text.cpp's LoadFontCollectionEditor for the five-weight Mono cuts added to
// g_fontCollEditor alongside the existing sans.
extern IDWriteTextFormat* g_fmtHexMono;     // SemiBold 13 mono
// Geist Medium 13px, EMERGENCY_BREAK + UNIFORM line spacing, baked at format creation. The
// editor-typography format for window-body literal text (separate from g_fmtInspectorVal's
// NO_WRAP discipline so chip labels and body text keep independent wrap rules).
extern IDWriteTextFormat* g_fmtContentPanelBody;

// IDWriteTypography object carrying the OpenType "tnum" (tabular figures) feature. Applied
// per-IDWriteTextLayout via SetTypography() because typography features are layout-level in
// DirectWrite, not format-level. Every numeric value draw site that builds a layout
// (drawEditableNumField unfocused, drawEditableNullableNumField unfocused,
// drawFocusedFieldBox's caret/text layout) calls SetTypography(g_typoTnum, full-range) so
// digits render at uniform width regardless of glyph (1, 8, 0 all advance the same).
// Without this, stacked numeric columns (Size/Position rows, typography numerics) would
// mis-align as the user cycles through values. Geist ships with tnum in its OpenType
// feature table; if a future font swap drops support, layouts still render fine
// (proportional figures) — SetTypography is a no-op when the feature isn't present in the
// font.
extern IDWriteTypography*  g_typoTnum;

// ─── Per-color solid-brush cache ──────────────────────────────────────────
// Keyed by quantized RGBA (0xRRGGBBAA). First call for a given color creates the brush;
// subsequent calls reuse it. Render-thread exclusive Per-context migration —
// g_textBrushCache is retired as a global; the cache is now RenderContext::textBrushCache
// (see the RenderContext struct above). GetCachedSolidBrush consults
// g_renderActive->textBrushCache; teardown happens via ReleaseBrushCachesFor at each
// context-release site.

// ─── Profile-switch / startup brush rebuild ───────────────────────────────
// Releases the two profile-sized gradient brushes (g_bgBrush /
// g_clockBgBrush), invalidates the gradient brush cache (entries from the
// prior profile reference rects that no longer match), then rebuilds the
// two brushes sized to the current g_windowHeight from g_colBg / g_clockBg.
// Safe to call before g_rt exists (early-out on null g_rt or zero height).
// Called from InitD2D's tail and from WM_COMMAND's profile-switch path
// when window height changes.
void RebuildBgBrushes();

// rebuild g_brandShadow + g_clockFade brushes against the active profile's
// chrome.brand.dropShadow / chrome.clock.fade params when chrome.present, else canonical
// g_cfg.layout.brand.shadowWidth / clock.fadeWidth. Called from the same sites as
// RebuildBgBrushes (InitD2D initial / profile switch / WM_SIZE) so chrome brushes stay
// consistent with the active profile across hot reloads, resizes, and switches.
void RebuildChromeBrushes();

// ─── TextAlign → DWRITE_TEXT_ALIGNMENT adapter ────────────────────────────
// One callsite cluster today (InitD2D's MakeFmt calls for brand + clock).
// Lives here rather than in main.cpp because the cluster it serves is
// pure D2D / DirectWrite plumbing — TextAlign comes from config (parsed
// in main.cpp's JSON layer), the DWRITE_TEXT_ALIGNMENT result is consumed
// by the format brushes this header defines.
DWRITE_TEXT_ALIGNMENT ToDWriteAlign(TextAlign a);
