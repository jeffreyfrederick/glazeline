// ────────────────────────────────────────────────────────────────────────────
// Glazeline — runtime layout pipeline + per-zone runtime resolvers.
//
// The "geometry needs to be fresh" cluster. Every reapply hook (initial load, content
// hot-reload, profile switch, window resize, editor edit) runs through
// ApplyFullLayoutPipeline, which sequences four sub-steps:
//
//   compile  → CompileActiveProfileLayoutForWindow  (layout_compile.h driver)
//   bind     → RebuildRuntimeZones                  (content × profile → g_zones)
//   metrics  → ComputeAllZoneMetrics                (per-zone DWrite formats)
//   shape    → ShapeAllZonesAndFinalize             (PostProcessGroups + cache)
//
// Each callee no-ops when its preconditions aren't met (no active profile, FAILED layout,
// zero dims, etc.), so the whole sequence is safe to call unconditionally.
//
// Two header surfaces:
//
//   1. Reapply triggers — ApplyFullLayoutPipeline (called by editor_input.cpp, main.cpp's
//      WndProc profile-switch + mode-toggle handlers, and the InitD2D startup path).
//   2. Per-frame runtime resolvers — Effective{Brand,Clock}{Width,Height},
//      ResolveWindowHeight (read by main.cpp's Render path + WinMain + WM_COMMAND),
//      RunSyncPass + TickContentReload (called from Render() between the per-zone update
//      loop and the chrome compositor).
//
// Cluster-private functions (RebuildRuntimeZones, ComputeAllZoneMetrics,
// ShapeAllZonesAndFinalize, ApplyContentSnapshot, ActiveProfileZones,
// PrimaryTickerRowHeight, CarryForwardZoneState, CompileActiveProfileLayoutForWindow) are
// NOT exposed here — they live file-local in render_layout.cpp.
//
// Scope split:
//
//   the runtime pipeline cluster, AppConfig publication
//   (src/app_config.h), and the runtime-types parking expansion in
//   scene_types.h. The PostProcess cascade (PostProcessGroups +
//   PostProcessAssetElement / TextElement / InlineElement / BadgeElement +
//   ComputeItemID + MeasureItemWidth + ElementSlot / ResolveElementSlot)
//   stayed in main.cpp during 10a. ShapeAllZonesAndFinalize in
//   render_layout.cpp reached PostProcessGroups via a single extern
//   flowing UP to main.cpp.
//
//   (this one) — relocates the PostProcess cascade into
//   render_layout.cpp as file-local helpers (PostProcessGroups +
//   PostProcessAssetElement / TextElement / InlineElement / BadgeElement +
//   ComputeItemID + MeasureItemWidth become anonymous-namespace
//   internals; the 10a-era PostProcessGroups extern is gone) and promotes
//   ElementSlot + ResolveElementSlot to the header surface below. DrawItem
//   in main.cpp is the legitimate FOREIGN consumer of ElementSlot —
//   that's the inter-cluster contract between layout-time slot resolution
//   and render-time slot consumption, NOT a cluster-private rule
//   violation. If DrawItem migrates to its own render-cluster slice
//   later, ElementSlot's header home stays correct.
//
// ─── Header dependencies ────────────────────────────────────────────────────
//
// app_config.h    —s published config schema; ComputeAllZoneMetrics
//                   reads g_cfg.layout / g_cfg.typography.
// scene_types.h   — Zone / ContentSnapshot / DisplayProfile (function signatures).
// render_d2d.h    — g_dw / g_fontColl / g_wic / g_fmtCarousel / g_fmtBadge
//                   (reached transitively by .cpp via this header chain).
// render_text.h   — MakeFmt, Begin/EndApplyShapeCache, ShapePersistentLayout,
//                   ResetShapeStats, g_shapeInst.
//
// lifted from main.cpp:
//   • Cluster forward decls               (formerly :2337-2342)
//   • ApplyFullLayoutPipeline             (formerly :2354-2361)
//   • Editor_ActiveProfileMut/Count/Name  (stayed in main.cpp — editor accessors tied to
//     g_cfg.profiles[], declared in editor_input.h, deliberately do NOT migrate with the
//     cluster)
//   • CompileActiveProfileLayoutForWindow (formerly :1889-1913)
//   • ActiveProfileZones                  (formerly :3963-3968)
//   • ResolveWindowHeight                 (formerly :3973-3980)
//   • Effective{Brand,Clock}{Width,Height} (formerly :4023-4062)
//   • PrimaryTickerRowHeight              (formerly :4044-4059)
//   • CarryForwardZoneState               (formerly :4067-4095)
//   • RunSyncPass                         (formerly :4130-4163)
//   • RebuildRuntimeZones                 (formerly :4176-4252)
//   • ComputeAllZoneMetrics               (formerly :4268-4332)
//   • RecomputeCanvas                     (formerly :4339-4357; retired)
//   • ShapeAllZonesAndFinalize            (formerly :4364-4428)
//   • ApplyContentSnapshot                (formerly :4441-4522)
//   • TickContentReload                   (formerly :4525-4533)
//
// lifted from main.cpp:
//   • ElementSlot / ResolveElementSlot     (formerly :3265-3298  — header-promoted)
//   • MeasureItemWidth                     (formerly :3300-3312  — anonymous-ns)
//   • ComputeItemID                        (formerly :3332-3379  — anonymous-ns)
//   • PostProcessAssetElement              (formerly :3397-3410  — anonymous-ns)
//   • PostProcessTextElement               (formerly :3412-3425  — anonymous-ns)
//   • PostProcessInlineElement             (formerly :3427-3442  — anonymous-ns)
//   • PostProcessBadgeElement              (formerly :3444-3477  — anonymous-ns)
//   • PostProcessGroups                    (formerly :3497-3528  — anonymous-ns)
//
// per-frame render leaves lifted from main.cpp.
//   • GetCachedSolidBrush         (formerly :463-480    — anonymous-ns, callee-sweep find)
//   • ResolveZoneEffect (template) (formerly :658-680    — header-promoted, inline)
//   • EaseInOut                   (formerly :789-790    — anonymous-ns)
//   • ComputeEffectAlpha          (formerly :1089-1107  — anonymous-ns)
//   • DrawTextSegment             (formerly :1108-1141  — anonymous-ns)
//   • DrawBadgeSlot / Asset / Text / Inline / DrawItem    (formerly :1143-1335  —
//     anonymous-ns)
//   • ZoneActualRect              (formerly :1524-1544  — header-promoted)
//   • SnappedZoneRight / Left     (formerly :1546-1558  — header-promoted, inline)
//   • UpdateZone                  (formerly :1560-1645  — header-promoted)
//   • RenderZone                  (formerly :1647-1779  — header-promoted)
//
// 12c published surface is tighter than the framing audit anticipated: DrawItem /
// DrawXxxSlot / DrawTextSegment / ComputeEffectAlpha / EaseInOut / GetCachedSolidBrush stay
// file-local — RenderZone is the only render-cluster public entry that calls into the
// per-element render cascade. Render() in main.cpp reaches only UpdateZone / RenderZone /
// ZoneActualRect / the snap helpers / ResolveZoneEffect; the rest is internal.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <cmath>              // std::ceil / std::floor (SnappedZoneRight / SnappedZoneLeft inline bodies)
#include <d2d1.h>             // D2D1_RECT_F (ZoneActualRect / SnappedZone* / RenderZone signatures)

#include "../scene_types.h"   // Zone, ContentSnapshot (function signatures)

// ─── Reapply triggers ──────────────────────────────────────────────────────
// ApplyFullLayoutPipeline — runs compile → rebuild → canvas → metrics → shape
// in lockstep. Called from:
//   • InitD2D's tail (startup geometry)
//   • WM_COMMAND profile-switch handler in main.cpp
//   • WM_COMMAND editor-mode toggle handler in main.cpp
//   • editor_input.cpp's drag-commit path (post-drag rect commit)
void ApplyFullLayoutPipeline();

// ZONE-SCOPED REAPPLY — runs the propagation + metrics + shape pass for ONE zone
// (g_zones[zoneIdx]) only. Skips CompileActiveProfileLayoutFor Window (preview/commit
// writes don't change layout structure) and Editor_RetargetTweensAfterRecompile (no
// debugRects change → no tween retarget needed). Calls RunSyncPass at the tail because
// syncGroup followers receive leader state — fast-skips when no syncGroup is declared (the
// common case for content-edit dock sessions).
//
// CONTRACT — caller MUST guarantee:
//   • zoneIdx is in [0, g_zones.size()).
//   • The pending mutation is property-level (effect.type, color, typography overrides),
//     NOT a structural change (add/delete elements, change inline children count, swap
//     slide layouts). Structural changes route through the full ApplyFullLayoutPipeline so
//     the content-binding lookup + carry-forward + clamp logic handles index drift cleanly.
//   • Caller is OUTSIDE BeginDraw (the cache lifecycle + the implicit ResolveFamilyToColl /
//     MakeFmt calls inside ComputeOneZoneMetrics are not Bug-4-blacklisted, but the cache
//     invariants are most legible at apply-pipeline scope).
//
// PERF — empirically (preview-cost diagnosis
//   ApplyFullLayoutPipeline: ~390us/call mean on Profile 3 (2 zones),
//   with shape ~310us (~90%). ReapplyOneZone: targets the shape
//   majority by scoping to one zone — Profile 3 cuts ~½, larger
//   profiles cut proportionally more.
void ReapplyOneZone(int zoneIdx);

// TickContentReload — render-thread pickup of any pending hot-reload snapshot.
// Cheap: lock + maybe-move + unlock. Calls ApplyContentSnapshot only when a
// new snapshot has been published by the content worker. Called once per
// frame from main.cpp's Render() right before the per-zone update loop.
void TickContentReload();

// values-side counterpart. Same shape: lock + maybe-move + unlock, hands off to
// ApplyValuesSnapshot (variable_registry.cpp). Called from the same Render() pickup site as
// TickContentReload, immediately after it so a same-frame content+values double-publish
// applies content first (against current values) then values (re-shape against new values).
void TickValuesReload();

// ─── Per-frame / per-resize runtime resolvers ──────────────────────────────
// ResolveWindowHeight — active profile's container_height (when > 0), else the
// global config runtime_window.height. Called at startup (WinMain) and on
// every profile switch (WM_COMMAND in main.cpp) to recompute g_windowHeight
// before resizing the HWND.
float ResolveWindowHeight();

// ArtboardWidth / ArtboardHeight — canonical authored artboard dimensions.
// Independent of the live HWND, independent of editor mode. These are the
// dimensions the layout solver, content compile, and runtime render path
// should consume; live HWND dims are viewport-state only (consumed by the
// editor shell + viewport resolvers).
//
// Both axes use the same inherit chain: per-profile DisplayProfile.container*
// (when > 0) overrides g_cfg.runtimeWindow.* (the config-level default).
// Width: DisplayProfile.containerWidth  → g_cfg.runtimeWindow.width.
// Height: g_windowHeight cached from ResolveWindowHeight() at startup +
//         profile switch, which itself reads containerHeight → runtimeWindow.height.
//
// Writers of the artboard dimensions: profile load + inspector commit (drafty,
// Ctrl+S persists to the per-profile file). The legacy global
// g_settings.window.size.width writer is gone — width is per-profile data,
// the same as height was.
float ArtboardWidth();
float ArtboardHeight();

// Effective{Brand,Clock}{Width,Height} — per-profile dimension resolvers.
// Each falls through profile override → global config (width) or →
// g_windowHeight-derived (height). Read at every render frame; cheap.
// Brand+Clock heights both = PrimaryTickerRowHeight() — chrome auto-derives
// height from the topmost ticker-mode zone in the active profile.
float EffectiveBrandWidth();
float EffectiveBrandGap();   // space between the brand panel and the zones
float EffectiveClockWidth();
float EffectiveBrandHeight();
float EffectiveClockHeight();

// per-profile chrome rect resolvers. When the active profile has chrome.brand.hasRect (or
// clock) → return the declared rect. Otherwise → return the canonical implicit rect: brand
// at (0, 0, EffectiveBrandWidth, EffectiveBrandHeight), clock at (winW -
// EffectiveClockWidth, 0, winW, EffectiveClockHeight). Read at every render frame from
// main.cpp's chrome paint sites; cheap (one indirect load + a branch on chrome.present).
// winW is the live render-target width so the canonical clock anchor stays pinned to the
// window's right edge across resizes.
D2D1_RECT_F EffectiveBrandRect(float winW);
D2D1_RECT_F EffectiveClockRect(float winW);

// ─── Per-frame sync-group propagation ──────────────────────────────────────
// RunSyncPass — mirrors leader-zone item-cycle state onto every follower
// in the same sync_group. Called from main.cpp's Render() (every frame,
// after UpdateZone) AND from RebuildRuntimeZones (so the FIRST frame after
// a profile switch or content rebuild already shows synced state).
void RunSyncPass();

// ─── Per-element flow resolver (inter-cluster contract) ───────────────────
// Resolved slot geometry for a single Element within an item's tape. An item's measured
// advance is the sum of (lead + inner + trail) over its elements; rendering walks the same
// accumulator and draws inner at the cumulative cursor + lead. Keeping the per-type flow
// rules in one resolver eliminates the dual-source drift risk between measurement
// (PostProcessGroups → MeasureItemWidth) and rendering (DrawItem).
//
//   Badge   — lead = (firstElem ? 0 : badge.gap.left)
//             inner = cachedWidth + 2 * badge.padding.x        (= layout box width)
//             trail = badge.gap.right
//             flowsLikeText = false
//   Asset   — lead = assetMarginL                              (NOT firstElem-suppressed)
//             inner = cachedWidth                              (= assetWidth)
//             trail = assetMarginR
//             flowsLikeText = false
//   Text /  — lead = (firstElem || !prevText) ? 0 : textGap
//   Inline    inner = cachedWidth                              (Inline = sum of children)
//             trail = 0
//             flowsLikeText = true
//
// promoted ElementSlot + ResolveElementSlot to the header surface because main.cpp's
// DrawItem (and its DrawXxxSlot per-type helpers) is the legitimate FOREIGN consumer of
// these — the contract is between layout-time slot resolution (here) and render-time slot
// consumption (main.cpp). If DrawItem ever migrates to its own render-cluster slice,
// ElementSlot's header home stays correct.
struct ElementSlot {
    float lead          = 0.0f;
    float inner         = 0.0f;
    float trail         = 0.0f;
    bool  flowsLikeText = false;
};

ElementSlot ResolveElementSlot(const Element& e, bool firstElem, bool prevText);

// ─── Per-frame render leaves ───────────────────────────────────
// Called by main.cpp's Render() orchestrator. Render() retains every per-frame ordering
// invariant (TickContentReload → UpdateZone × N → RunSyncPass → per-zone bg+content
// interleaved in declared order → clock chrome → late fade strips → per-region overlays →
// drop shadows → brand chrome → transitions). The leaves below are ordering-agnostic: each
// consumes the rect / Zone / dt it's given and produces per-call output. Render() holds the
// ordering knowledge.

// Resolve a per-region effect entry for a zone using the standard binding
// rule (match by role first, fall back to id when id != role). Returns the
// entry pointer (lifetime tied to g_cfg, valid until next config reload) or
// nullptr when neither key has an explicit entry. Single source of truth
// for zone-identity → effect-config binding; every render-path lookup of
// regionBackgrounds / regionOverlays / regionShadows goes through here.
//
// Template (vs. four overloads): callers reach for different g_cfg maps
// (regionBackgrounds: map<wstring, RegionBackground>; same shape for
// regionOverlays / regionShadows). One template body keeps the binding
// rule in exactly one place.
template<typename Map>
inline const typename Map::mapped_type*
ResolveZoneEffect(const Map& m, const Zone& z)
{
    auto it = m.find(z.role);
    if (it != m.end()) return &it->second;
    if (z.id != z.role) {
        it = m.find(z.id);
        if (it != m.end()) return &it->second;
    }
    return nullptr;
}

// Map a zone's design-space rect to actual window coords. Ticker zones occupy the carousel
// lane between brand and clock; static zones span the full window when chrome is NOT
// active, or the chrome-reduced carousel lane when chrome IS active. Vertical extent is
// always the full window height (carouselH).
//
// chromeActive=true means the active profile authored chrome and the layout solver reserved
// a strip via AvailableLayoutRect. Static zones in that case must respect the same strip —
// otherwise w:1.0 static zones for chrome-active profiles span past the layout-reserved
// area into the chrome rect itself.
D2D1_RECT_F ZoneActualRect(const Zone& z,
                            float carouselX, float carouselW,
                            float carouselH, float winW,
                            bool chromeActive);

// Pixel column where a zone's edge JOINS its late-painted neighbors (fade
// strip, drop shadow). Bg fill ends at this column, the late paint starts
// at this column. Centralizing the rule (ceil right, floor left) here
// makes the 1-pixel subpixel-mismatch flicker syntactically impossible —
// every site that paints into the join reads the same integer column.
inline float SnappedZoneRight(const D2D1_RECT_F& natural) {
    return std::ceil(natural.right);
}
inline float SnappedZoneLeft(const D2D1_RECT_F& natural) {
    return std::floor(natural.left);
}

// Advance one zone's runtime state by dt. Universal item-as-slide model:
// group cycle (vertical slide between groups), item cycle (vertical slide
// between items within active group), scroll (horizontal advance on the
// active item when item.mode == Ticker AND content overflows zone width).
// Each zone owns its own state; no cross-zone coupling here.
void UpdateZone(Zone& z, float dt, float zoneW);

// Draw one zone within its effective rect, clipped by clipR. The orchestrator
// (main.cpp's Render()) holds zone declared-order and chrome-row interleave;
// RenderZone draws strictly within the rect it's given. Universal model:
// zone is a layout container; per-slide render branch is dispatched inside
// by Slide::mode.
void RenderZone(const Zone& z, const D2D1_RECT_F& r,
                const D2D1_RECT_F& clipR, float carouselX);

// Chrome-free single-slide render into `rect`. Draws `slide` with `zone`'s typography +
// flex justify/cross-axis, no chrome-occlusion gutters, no carousel animation. Built for
// the content editor's live preview band; the caller chooses the slide and clips/sizes the
// rect. Vertically centers the band.
void RenderSlideInto(const Zone& z, const Slide& slide, const D2D1_RECT_F& rect);
