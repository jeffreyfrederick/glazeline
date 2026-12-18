// ────────────────────────────────────────────────────────────────────────────
// Glazeline — gradient brush creation + cache + RAII wrapper.
//
// Three pieces, one cluster (plus MakeFadeBrush, an eased sibling of MakeAlphaRampBrush):
//   1. MakeAlphaRampBrush  — two-stop linear gradient (drop shadows, fade strips, opacity
//      masks). Endpoints + endpoint colors in, cached brush out.
//   2. MakeGradBrush       — ColorSpec-driven linear gradient (region bg, badge bg, text
//      gradient). Angle + stops + rect in, cached brush out. Returns nullptr if the
//      ColorSpec is solid (caller uses cs.solid via CsBrush).
//   3. CsBrush             — RAII wrapper that resolves a ColorSpec to a usable
//      ID2D1Brush*. Gradient → fresh brush, released on destruction. Solid → mutates the
//      shared g_dynBrush in place.
//
// All three share the gradient-brush cache: per-process std::map keyed on (gradAngle, stops
// content, p0, p1). Cache returns AddRef'd brushes so callers' existing "I will Release
// this" contract is preserved. FIFO eviction at GRAD_BRUSH_CACHE_MAX entries. Cleared by
// RebuildBgBrushes (profile switch) and Cleanup (shutdown). The cache state itself is
// file-local in render_brushes.cpp — implementation detail, not a header concern.
//
// Cache-key canonicalization: axis-aligned gradients (horizontal/vertical) project samples
// along one axis; the perpendicular endpoint coordinate is geometrically irrelevant. So a
// vertical gradient at (37, top)→(37, bot) renders identically to one at (0, top)→(0, bot).
// The key zeros the perpendicular axis to make scrolling badges hit cache every frame
// instead of missing on every x-change.
//
// Brush state safety: only DrawTextSegment mutates a gradient brush's opacity at render
// time, and it always restores 1.0 before returning. As a defensive belt-and-suspenders,
// the cache returns brushes with SetOpacity(1.0f) reapplied on every hit (one COM call,
// invisible relative to the avoided brush creation).
//
// Linkage:
//   • g_rt and g_dynBrush definitions live in render_d2d.cpp; this header reaches them
//     through #include "render_d2d.h" below — no more local extern shim. Same for any
//     future D2D handle a brush helper needs.
//   • g_fp instrumentation reached through "frame_perf.h" — every brush create / hit / miss
//     bumps a counter and adds to a microsecond tally.
//
// lifted from main.cpp verbatim. local externs for g_rt + g_dynBrush replaced with #include
// "render_d2d.h". No behavior change — canonical extern site consolidation only.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

#include "frame_perf.h"        // g_fp + PerfNow / PerfUs (brush helpers instrument themselves)
#include "render_d2d.h"        // g_rt + g_dynBrush + RenderContext + GradBrushCacheEntry
#include "../scene_types.h"    // ColorSpec (full type needed for MakeGradBrush signature)

// Cache capacity ceiling — caller-side knob. Kept here (not in render_d2d.h)
// because it's a brush-helper implementation detail, not RenderContext shape.
constexpr size_t GRAD_BRUSH_CACHE_MAX = 256;

// ─── Cache lifecycle ──────────────────────────────────────────────────────
// Releases every gradient brush in g_renderMain's grad cache + clears the
// map + order vector. Called by RebuildBgBrushes on profile switch (zone
// rects + colors changed → old keys may not match again) and by Cleanup
// at shutdown. Per-context migration note: peer contexts (popup, picker)
// don't host profile-dependent gradient brushes today, so profile-switch
// invalidation legitimately targets MAIN only. If a future peer context
// caches profile-dependent gradients, add InvalidateGradBrushCacheFor(ctx)
// and call from the profile-switch path for each affected peer.
void InvalidateGradBrushCache();

// ReleaseBrushCachesFor declaration lives in render_d2d.h alongside
// ReleaseAssetBitmapsFor (peer pair). Implementation lives in this TU.

// ─── Two-stop alpha-ramp gradient ─────────────────────────────────────────
// Used by all drop-shadow / fade-strip / opacity-mask sites. Stops are
// implicitly 0.0/1.0 with the endpoint colors given. Caller must Release()
// the returned brush. Returns nullptr on D2D failure.
ID2D1LinearGradientBrush* MakeAlphaRampBrush(
    D2D1_POINT_2F p0, D2D1_POINT_2F p1,
    D2D1_COLOR_F c0, D2D1_COLOR_F c1);

// ─── Eased fade to nothing ────────────────────────────────────────────────
// For broadcast shadows and fades. Goes from colorAtFrom at `from` to the same rgb at
// alpha 0 at `to`, with alpha = colorAtFrom.a * (1 - smoothstep(t)): zero slope at both
// ends, so the fade has no crease where it meets nothing. A two-stop ramp stops dead at
// the transparent end; this one eases out. Sampled at FADE_STOP_COUNT even stops, which
// keeps every slope change under one 8-bit level per pixel for fades up to ~200 px.
// Contract is exactly MakeAlphaRampBrush's: cached in the active render context's
// gradient cache (released by ReleaseBrushCachesFor / InvalidateGradBrushCache), returned
// AddRef'd, so the caller must Release() it after each paint. Returns nullptr on failure.
constexpr unsigned FADE_STOP_COUNT = 17;
ID2D1LinearGradientBrush* MakeFadeBrush(
    D2D1_POINT_2F from, D2D1_POINT_2F to, D2D1_COLOR_F colorAtFrom);

// ─── Fade mask (several fades in one brush) ───────────────────────────────
// One horizontal fade: opaque at solidX, gone at goneX (either order), eased exactly as
// MakeFadeBrush, held beyond both ends.
struct FadeRamp { float solidX; float goneX; };
// The most fades one zone's content can take: its own two ends, the brand's, the clock's.
constexpr unsigned kMaxFadeRamps = 4;
// A white opacity mask across [x0, x1] whose alpha is the product of the ramps, each
// sampled at FADE_STOP_COUNT points (plus x0 and x1), so fades that meet or overlap
// multiply instead of needing nested layers. Same cache and contract as MakeFadeBrush
// (caller Releases). Returns nullptr when nothing in [x0, x1] fades (every stop opaque),
// when count is 0 or above kMaxFadeRamps, or on failure. No heap allocation on a cache hit.
ID2D1LinearGradientBrush* MakeFadeMaskBrush(float x0, float x1,
                                            const FadeRamp* ramps, unsigned count);

// ─── ColorSpec-driven gradient ────────────────────────────────────────────
// Creates a gradient brush for cs within rect r. Returns nullptr if the
// ColorSpec is solid (use cs.solid directly via g_dynBrush — that's the
// CsBrush path below). Caller must Release() the returned brush.
ID2D1LinearGradientBrush* MakeGradBrush(const ColorSpec& cs, D2D1_RECT_F r);

// ─── RAII brush selector ──────────────────────────────────────────────────
// Resolves a ColorSpec to a usable brush:
//   • Gradient path — builds a fresh gradient brush sized to `r`,
//                     releases it on destruction.
//   • Solid path    — mutates the shared g_dynBrush in place.
// Implicitly converts to ID2D1Brush* so callsites read:
//   CsBrush cb(cs, r); g_rt->FillRectangle(r, cb);
// Two CsBrush instances must NOT be alive simultaneously — both would
// clobber g_dynBrush. Render-time use is always one-at-a-time.
struct CsBrush {
    ID2D1Brush* use = nullptr;
    ID2D1LinearGradientBrush* gb = nullptr;

    CsBrush(const ColorSpec& cs, D2D1_RECT_F r) {
        gb = MakeGradBrush(cs, r);
        if (gb) {
            use = gb;
        } else {
            g_dynBrush->SetColor(cs.solid);
            use = g_dynBrush;
        }
    }
    ~CsBrush() { if (gb) gb->Release(); }

    operator ID2D1Brush*() const { return use; }

    CsBrush(const CsBrush&) = delete;
    CsBrush& operator=(const CsBrush&) = delete;
};
