// ────────────────────────────────────────────────────────────────────────────
// Glazeline — gradient brush cache + factories (implementation).
//
// See render_brushes.h for the public surface and the cluster's rationale. This TU owns:
//   • The cache state (map + FIFO order vector + cap constant).
//   • The cache-key hash (FNV-1a-style mix over gradAngle + stops + endpoints).
//   • The brush factories (MakeAlphaRampBrush, MakeFadeBrush, MakeGradBrush).
//
// Verbatim lift from main.cpp. No algorithm change, no signature change — only the move.
// Verification: 10/10 byte-identical profile dumps + perf-log pre/post comparison (cache
// hit rate stays 100% in steady state, usGradBrush ~1-2 us/frame).
// ────────────────────────────────────────────────────────────────────────────

#include "render_brushes.h"

#include <cassert>
#include <cstdint>
#include <cstring>     // memcpy
#include <cmath>       // fabsf
#include <map>
#include <vector>

// ─── Per-context cache state — keys + hashing helpers ─────────────────────
// As of the per-context brush-cache slice g_gradBrushCache / g_gradBrushCacheOrder are gone
// — moved into RenderContext::gradBrushCache / gradBrushCacheOrder. Helpers below resolve
// against g_renderActive's maps, so brushes are created against the ACTIVE context's RT and
// stay confined to that context's lifetime.
namespace {

inline uint32_t FloatBits(float v) {
    uint32_t r; std::memcpy(&r, &v, sizeof(r)); return r;
}
inline void FnvMix(uint64_t& h, uint32_t v) {
    h ^= (uint64_t)v;
    h *= 0x100000001b3ULL;
}
uint64_t HashGradBrushKey(const ColorSpec& cs, D2D1_POINT_2F p0, D2D1_POINT_2F p1) {
    uint64_t h = 0xcbf29ce484222325ULL;
    FnvMix(h, FloatBits(cs.gradAngle));
    FnvMix(h, (uint32_t)cs.gradStops.size());
    for (const auto& s : cs.gradStops) {
        FnvMix(h, FloatBits(s.position));
        FnvMix(h, FloatBits(s.color.r));
        FnvMix(h, FloatBits(s.color.g));
        FnvMix(h, FloatBits(s.color.b));
        FnvMix(h, FloatBits(s.color.a));
    }
    FnvMix(h, FloatBits(p0.x)); FnvMix(h, FloatBits(p0.y));
    FnvMix(h, FloatBits(p1.x)); FnvMix(h, FloatBits(p1.y));
    return h;
}

// Key for MakeFadeBrush. Same mix as HashGradBrushKey, over a fixed stop array, with a tag
// first so a fade never shares a key with a ramp or ColorSpec gradient.
constexpr uint32_t FADE_KEY_TAG      = 0x46414445u;  // "FADE"
constexpr uint32_t FADE_MASK_KEY_TAG = 0x464D534Bu;  // "FMSK" (MakeFadeMaskBrush)
uint64_t HashFadeBrushKey(const D2D1_GRADIENT_STOP* stops, uint32_t count,
                          D2D1_POINT_2F p0, D2D1_POINT_2F p1,
                          uint32_t tag = FADE_KEY_TAG) {
    uint64_t h = 0xcbf29ce484222325ULL;
    FnvMix(h, tag);
    FnvMix(h, count);
    for (uint32_t i = 0; i < count; ++i) {
        FnvMix(h, FloatBits(stops[i].position));
        FnvMix(h, FloatBits(stops[i].color.r));
        FnvMix(h, FloatBits(stops[i].color.g));
        FnvMix(h, FloatBits(stops[i].color.b));
        FnvMix(h, FloatBits(stops[i].color.a));
    }
    FnvMix(h, FloatBits(p0.x)); FnvMix(h, FloatBits(p0.y));
    FnvMix(h, FloatBits(p1.x)); FnvMix(h, FloatBits(p1.y));
    return h;
}

}  // namespace

void InvalidateGradBrushCache() {
    // Profile-switch invalidation hits MAIN's grad cache only — peer
    // contexts (popup, picker) don't host profile-dependent gradients
    // today. If that ever changes, add InvalidateGradBrushCacheFor(ctx)
    // and call from the profile-switch path for each affected peer.
    for (auto& [k, e] : g_renderMain.gradBrushCache) {
        if (e.brush) e.brush->Release();
    }
    g_renderMain.gradBrushCache.clear();
    g_renderMain.gradBrushCacheOrder.clear();
}

void ReleaseBrushCachesFor(RenderContext& ctx) {
    // Text brushes: cache owns the only ref (no AddRef on lookup),
    // so a single Release per entry suffices.
    for (auto& [k, b] : ctx.textBrushCache) {
        if (b) b->Release();
    }
    ctx.textBrushCache.clear();
    // Gradient brushes: cache holds ONE ref; callers receive AddRef'd
    // copies they Release after each paint, so a single Release per
    // entry returns the cache's reference.
    for (auto& [k, e] : ctx.gradBrushCache) {
        if (e.brush) e.brush->Release();
    }
    ctx.gradBrushCache.clear();
    ctx.gradBrushCacheOrder.clear();
}

// Two-stop linear gradient brush from explicit endpoints + endpoint colors.
// Used by all alpha-ramp / mask brushes (drop shadows, fade strips, opacity
// masks) where the gradient geometry is a straight point-to-point ramp and
// the stops are 0.0 / 1.0 by definition. Centralizes the create/null-check/
// release-stop-collection plumbing so each callsite is one line and the
// release-on-fail path can't drift across copies.
// Caller must Release() the returned brush. Returns nullptr on failure.
// Cached via the shared gradient brush cache (above): per-zone shadows and
// fade strips have stable (p0, p1, c0, c1) tuples across frames, so the
// expensive creation only happens on first encounter / after invalidation.
ID2D1LinearGradientBrush* MakeAlphaRampBrush(
    D2D1_POINT_2F p0, D2D1_POINT_2F p1,
    D2D1_COLOR_F c0, D2D1_COLOR_F c1)
{
    // Per-context migration resolves through g_renderActive's gradBrushCache, so brushes
    // are created against the ACTIVE context's RT (the device g_rt currently points at —
    // both stay in sync via SetActiveRenderContext). The prior MAIN-CONTEXT-ONLY assertion
    // is retired; cross-device misuse is no longer possible by construction.
    if (!g_renderActive) return nullptr;
    auto& gradCache = g_renderActive->gradBrushCache;
    auto& gradOrder = g_renderActive->gradBrushCacheOrder;
    int64_t t0 = PerfNow();

    // Build a synthetic ColorSpec just for hashing — gradAngle field is unused
    // (the caller already gave us p0/p1 directly), but the stops vector carries
    // both endpoint colors, which is what makes one alpha ramp differ from
    // another. The canonical perpendicular-axis trick from MakeGradBrush still
    // applies — fade and shadow gradients are nearly always horizontal, so the
    // y component of p0/p1 is irrelevant to the rendered result and we zero it
    // in the cache key (frees us to reuse a brush across zones at different
    // y-positions when their shadow widths/colors match).
    constexpr float AXIS_EPS = 1e-4f;
    D2D1_POINT_2F kP0 = p0, kP1 = p1;
    if (fabsf(p1.x - p0.x) < AXIS_EPS) { kP0.x = 0.0f; kP1.x = 0.0f; }  // vertical
    if (fabsf(p1.y - p0.y) < AXIS_EPS) { kP0.y = 0.0f; kP1.y = 0.0f; }  // horizontal

    ColorSpec synth;
    synth.gradAngle = 0.0f;  // not consulted; included in hash for completeness
    synth.gradStops = { {0.0f, c0}, {1.0f, c1} };
    uint64_t key = HashGradBrushKey(synth, kP0, kP1);
    auto it = gradCache.find(key);
    if (it != gradCache.end() && it->second.brush) {
        ++g_fp.gradBrushCacheHits;
        ++g_fp.alphaBrushAllocs;
        it->second.brush->SetOpacity(1.0f);
        it->second.brush->AddRef();
        g_fp.usAlphaBrush += PerfUs(t0);
        return it->second.brush;
    }

    ++g_fp.gradBrushCacheMisses;
    D2D1_GRADIENT_STOP stops[2] = { {0.0f, c0}, {1.0f, c1} };
    ID2D1GradientStopCollection* sc = nullptr;
    if (FAILED(g_rt->CreateGradientStopCollection(stops, 2, &sc)) || !sc) {
        g_fp.usAlphaBrush += PerfUs(t0);
        return nullptr;
    }
    ID2D1LinearGradientBrush* brush = nullptr;
    g_rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), sc, &brush);
    sc->Release();
    if (brush) {
        ++g_fp.alphaBrushAllocs;
        brush->AddRef();
        if (gradCache.size() >= GRAD_BRUSH_CACHE_MAX && !gradOrder.empty()) {
            uint64_t evict = gradOrder.front();
            gradOrder.erase(gradOrder.begin());
            auto eit = gradCache.find(evict);
            if (eit != gradCache.end()) {
                if (eit->second.brush) eit->second.brush->Release();
                gradCache.erase(eit);
            }
        }
        gradCache[key]    = {brush};
        gradOrder.push_back(key);
    }
    g_fp.usAlphaBrush += PerfUs(t0);
    return brush;
}

// Eased fade: alpha follows a * (1 - smoothstep(t)) from `from` (t = 0) to `to` (t = 1), rgb
// held constant. D2D interpolates linearly between stops, so the curve is sampled at
// FADE_STOP_COUNT even offsets. Same cache, contract and counters as MakeAlphaRampBrush.
ID2D1LinearGradientBrush* MakeFadeBrush(
    D2D1_POINT_2F from, D2D1_POINT_2F to, D2D1_COLOR_F colorAtFrom)
{
    static_assert(FADE_STOP_COUNT >= 2, "a fade needs both ends");
    if (!g_renderActive) return nullptr;
    auto& gradCache = g_renderActive->gradBrushCache;
    auto& gradOrder = g_renderActive->gradBrushCacheOrder;
    int64_t t0 = PerfNow();

    D2D1_GRADIENT_STOP stops[FADE_STOP_COUNT];
    for (uint32_t i = 0; i < FADE_STOP_COUNT; ++i) {
        float t = (float)i / (float)(FADE_STOP_COUNT - 1);
        float ease = t * t * (3.0f - 2.0f * t);  // smoothstep: zero slope at both ends
        D2D1_COLOR_F c = colorAtFrom;
        c.a = colorAtFrom.a * (1.0f - ease);
        stops[i] = { t, c };
    }
    stops[FADE_STOP_COUNT - 1].color.a = 0.0f;  // exact zero, no float residue

    // Same axis canonicalization as MakeAlphaRampBrush.
    constexpr float AXIS_EPS = 1e-4f;
    D2D1_POINT_2F kP0 = from, kP1 = to;
    if (fabsf(to.x - from.x) < AXIS_EPS) { kP0.x = 0.0f; kP1.x = 0.0f; }  // vertical
    if (fabsf(to.y - from.y) < AXIS_EPS) { kP0.y = 0.0f; kP1.y = 0.0f; }  // horizontal

    uint64_t key = HashFadeBrushKey(stops, FADE_STOP_COUNT, kP0, kP1);
    auto it = gradCache.find(key);
    if (it != gradCache.end() && it->second.brush) {
        ++g_fp.gradBrushCacheHits;
        ++g_fp.alphaBrushAllocs;
        it->second.brush->SetOpacity(1.0f);
        it->second.brush->AddRef();
        g_fp.usAlphaBrush += PerfUs(t0);
        return it->second.brush;
    }

    ++g_fp.gradBrushCacheMisses;
    ID2D1GradientStopCollection* sc = nullptr;
    if (FAILED(g_rt->CreateGradientStopCollection(stops, FADE_STOP_COUNT, &sc)) || !sc) {
        g_fp.usAlphaBrush += PerfUs(t0);
        return nullptr;
    }
    ID2D1LinearGradientBrush* brush = nullptr;
    g_rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to), sc, &brush);
    sc->Release();
    if (brush) {
        ++g_fp.alphaBrushAllocs;
        brush->AddRef();
        if (gradCache.size() >= GRAD_BRUSH_CACHE_MAX && !gradOrder.empty()) {
            uint64_t evict = gradOrder.front();
            gradOrder.erase(gradOrder.begin());
            auto eit = gradCache.find(evict);
            if (eit != gradCache.end()) {
                if (eit->second.brush) eit->second.brush->Release();
                gradCache.erase(eit);
            }
        }
        gradCache[key]    = {brush};
        gradOrder.push_back(key);
    }
    g_fp.usAlphaBrush += PerfUs(t0);
    return brush;
}

// One ramp's opacity at x: 1 - smoothstep, the same curve MakeFadeBrush samples.
static float FadeRampAlpha(const FadeRamp& r, float x)
{
    const float span = r.goneX - r.solidX;
    if (span == 0.0f) return 1.0f;
    float t = (x - r.solidX) / span;
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    return 1.0f - t * t * (3.0f - 2.0f * t);   // exactly 0 at t = 1
}

ID2D1LinearGradientBrush* MakeFadeMaskBrush(float x0, float x1,
                                            const FadeRamp* ramps, unsigned count)
{
    if (!g_renderActive || count == 0 || count > kMaxFadeRamps || !(x1 > x0)) return nullptr;
    auto& gradCache = g_renderActive->gradBrushCache;
    auto& gradOrder = g_renderActive->gradBrushCacheOrder;
    int64_t t0 = PerfNow();

    // Stop positions: both ends, then every ramp's samples that fall strictly inside.
    constexpr unsigned kMaxStops = 2 + kMaxFadeRamps * FADE_STOP_COUNT;
    constexpr float    kSameStop = 1e-6f;   // closer stops collapse into one
    float pos[kMaxStops];
    unsigned n = 0;
    pos[n++] = 0.0f;
    pos[n++] = 1.0f;
    const float span = x1 - x0;
    for (unsigned r = 0; r < count; ++r) {
        for (unsigned i = 0; i < FADE_STOP_COUNT; ++i) {
            const float f = (float)i / (float)(FADE_STOP_COUNT - 1);
            const float x = ramps[r].solidX + (ramps[r].goneX - ramps[r].solidX) * f;
            const float u = (x - x0) / span;
            if (u > 0.0f && u < 1.0f) pos[n++] = u;
        }
    }
    // Insertion sort (at most kMaxStops entries), dropping near-duplicates.
    for (unsigned i = 1; i < n; ++i) {
        const float v = pos[i];
        unsigned j = i;
        while (j > 0 && pos[j - 1] > v) { pos[j] = pos[j - 1]; --j; }
        pos[j] = v;
    }
    D2D1_GRADIENT_STOP stops[kMaxStops];
    unsigned stopCount = 0;
    bool anyFade = false;
    for (unsigned i = 0; i < n; ++i) {
        if (stopCount > 0 && pos[i] - stops[stopCount - 1].position < kSameStop) continue;
        const float x = x0 + pos[i] * span;
        float a = 1.0f;
        for (unsigned r = 0; r < count; ++r) a *= FadeRampAlpha(ramps[r], x);
        if (a < 1.0f) anyFade = true;
        stops[stopCount++] = { pos[i], {1.0f, 1.0f, 1.0f, a} };
    }
    if (!anyFade || stopCount < 2) { g_fp.usAlphaBrush += PerfUs(t0); return nullptr; }

    const D2D1_POINT_2F p0 = {x0, 0.0f}, p1 = {x1, 0.0f};
    uint64_t key = HashFadeBrushKey(stops, stopCount, p0, p1, FADE_MASK_KEY_TAG);
    auto it = gradCache.find(key);
    if (it != gradCache.end() && it->second.brush) {
        ++g_fp.gradBrushCacheHits;
        ++g_fp.alphaBrushAllocs;
        it->second.brush->SetOpacity(1.0f);
        it->second.brush->AddRef();
        g_fp.usAlphaBrush += PerfUs(t0);
        return it->second.brush;
    }

    ++g_fp.gradBrushCacheMisses;
    ID2D1GradientStopCollection* sc = nullptr;
    if (FAILED(g_rt->CreateGradientStopCollection(stops, stopCount, &sc)) || !sc) {
        g_fp.usAlphaBrush += PerfUs(t0);
        return nullptr;
    }
    ID2D1LinearGradientBrush* brush = nullptr;
    g_rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), sc, &brush);
    sc->Release();
    if (brush) {
        ++g_fp.alphaBrushAllocs;
        brush->AddRef();
        if (gradCache.size() >= GRAD_BRUSH_CACHE_MAX && !gradOrder.empty()) {
            uint64_t evict = gradOrder.front();
            gradOrder.erase(gradOrder.begin());
            auto eit = gradCache.find(evict);
            if (eit != gradCache.end()) {
                if (eit->second.brush) eit->second.brush->Release();
                gradCache.erase(eit);
            }
        }
        gradCache[key]    = {brush};
        gradOrder.push_back(key);
    }
    g_fp.usAlphaBrush += PerfUs(t0);
    return brush;
}

// Creates a gradient brush for cs within rect r. Returns nullptr if solid (use cs.solid directly).
// Caller must Release() the returned brush.
ID2D1LinearGradientBrush* MakeGradBrush(const ColorSpec& cs, D2D1_RECT_F r)
{
    if (!cs.isGradient || cs.gradStops.size() < 2) { ++g_fp.gradBrushNullSolid; return nullptr; }
    // Per-context migration resolves through g_renderActive's gradBrushCache; brushes are
    // created against the ACTIVE context's RT. The prior MAIN-CONTEXT-ONLY assertion is
    // retired (per-context construction guarantees no cross-device misuse).
    if (!g_renderActive) return nullptr;
    auto& gradCache = g_renderActive->gradBrushCache;
    auto& gradOrder = g_renderActive->gradBrushCacheOrder;
    int64_t tAll = PerfNow();

    // Endpoint geometry depends on rect AND angle; compute first so the cache
    // key uses the actual brush params, not the source rect. This means a
    // text gradient with a vertical angle and varying cx still hits cache
    // (endpoints don't depend on x for vertical gradients).
    float rad = cs.gradAngle * 3.14159265f / 180.0f;
    float gx = sinf(rad), gy = -cosf(rad);
    float ccx = (r.left+r.right)*0.5f, ccy = (r.top+r.bottom)*0.5f;
    float len = fabsf(gx)*(r.right-r.left)*0.5f + fabsf(gy)*(r.bottom-r.top)*0.5f;
    D2D1_POINT_2F p0 = {ccx - gx*len, ccy - gy*len};
    D2D1_POINT_2F p1 = {ccx + gx*len, ccy + gy*len};

    // Cache-key canonicalization for axis-aligned gradients. A linear gradient
    // brush projects samples along the (p1-p0) axis; the endpoints' coordinate
    // ON THE PERPENDICULAR axis is geometrically irrelevant — D2D samples by
    // projecting onto the gradient line. So a vertical gradient (gx≈0) at
    // (37, top)→(37, bot) renders identically to one at (0, top)→(0, bot). For
    // SCROLLING ticker badges (gradient bg, scroll position shifts cx every
    // frame), this canonicalization turns per-frame misses into cache hits —
    // the only gradient inputs that matter are the bg span (top,bottom) and
    // the stops content. Diagonal gradients use raw endpoints (no
    // simplification — both axes matter).
    constexpr float AXIS_EPS = 1e-4f;  // sin/cos ULP tolerance
    D2D1_POINT_2F kP0 = p0, kP1 = p1;
    if (fabsf(gx) < AXIS_EPS) { kP0.x = 0.0f; kP1.x = 0.0f; }  // vertical
    if (fabsf(gy) < AXIS_EPS) { kP0.y = 0.0f; kP1.y = 0.0f; }  // horizontal

    uint64_t key = HashGradBrushKey(cs, kP0, kP1);
    auto it = gradCache.find(key);
    if (it != gradCache.end() && it->second.brush) {
        ++g_fp.gradBrushCacheHits;
        ++g_fp.gradBrushAllocs;  // count parity: caller still receives a brush
        // Defensive opacity reset: the only render-path state mutation on these
        // brushes is DrawTextSegment's SetOpacity(alpha)/SetOpacity(1.0f) pair,
        // which already restores 1.0. This guards against a future code path
        // failing to restore. Cost: one COM call.
        it->second.brush->SetOpacity(1.0f);
        it->second.brush->AddRef();
        g_fp.usGradBrush += PerfUs(tAll);
        return it->second.brush;
    }

    ++g_fp.gradBrushCacheMisses;
    int64_t tStops = PerfNow();
    ID2D1GradientStopCollection* sc = nullptr;
    g_rt->CreateGradientStopCollection(cs.gradStops.data(), (UINT32)cs.gradStops.size(), &sc);
    g_fp.usGradStops += PerfUs(tStops);
    if (!sc) { g_fp.usGradBrush += PerfUs(tAll); return nullptr; }
    int64_t tBrush = PerfNow();
    ID2D1LinearGradientBrush* gb = nullptr;
    g_rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), sc, &gb);
    g_fp.usGradOnly += PerfUs(tBrush);
    sc->Release();

    if (gb) {
        ++g_fp.gradBrushAllocs;
        // Cache holds its own ref; AddRef so the caller gets refcount >= 1
        // and balances with their existing Release-on-done.
        gb->AddRef();
        if (gradCache.size() >= GRAD_BRUSH_CACHE_MAX && !gradOrder.empty()) {
            // FIFO eviction. The oldest entry is least likely to be reused
            // soon (LRU would be more accurate but requires per-hit
            // bookkeeping; FIFO is good enough at this cap size).
            uint64_t evict = gradOrder.front();
            gradOrder.erase(gradOrder.begin());
            auto eit = gradCache.find(evict);
            if (eit != gradCache.end()) {
                if (eit->second.brush) eit->second.brush->Release();
                gradCache.erase(eit);
            }
        }
        gradCache[key]    = {gb};
        gradOrder.push_back(key);
    }
    g_fp.usGradBrush += PerfUs(tAll);
    return gb;
}
