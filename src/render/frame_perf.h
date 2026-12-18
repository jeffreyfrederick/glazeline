// ────────────────────────────────────────────────────────────────────────────
// Glazeline — per-frame render-path instrumentation.
//
// FramePerf collects per-pass timings and counters that get emitted to
// content.{json,gzl}.perf.log on slow frames (>= 33ms), periodic samples (~2s), or when
// GLAZELINE_PERF=N is set. Cost when not emitting: a handful of integer increments per pass
// — invisible at -O2.
//
// Lives in its own header (rather than render_brushes.h or another sibling) because g_fp is
// read/written across the entire render path — overlay, content, late fade, shadow, brand,
// transitions, brush helpers, layout runtime. Every render TU that wants to instrument
// itself includes this header. Brush plumbing (render_brushes.h) is one of many consumers;
// it happens to be the first non-main.cpp consumer to ship, but it does not own the perf
// surface.
//
// PerfNow / PerfFreq / PerfUs are header-inline — they're trivial QPC wrappers, used in
// tight enough loops that the call overhead would be measurable if they weren't inlined.
//
// lifted from main.cpp (struct definition, g_fp definition, perf primitives).
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <cstdint>
#include <windows.h>   // QueryPerformanceCounter / QueryPerformanceFrequency, LARGE_INTEGER

// Per-frame perf counters + timings. All fields are reset to zero at every
// Render() entry (POD memset). Emit logic in main.cpp's Render() picks a
// subset for the log line.
struct FramePerf {
    // Per-pass durations in microseconds (post-cull deltas; 0 when pass not entered).
    int64_t usOcclude = 0;
    int64_t usUpdate  = 0;
    int64_t usSync    = 0;
    int64_t usBg      = 0;
    int64_t usContent = 0;
    int64_t usLateFade= 0;
    int64_t usOverlay = 0;
    int64_t usShadow  = 0;
    int64_t usBrand   = 0;
    int64_t usTrans   = 0;
    int64_t usEnd     = 0;

    // Cardinality / visibility counters.
    int totalZones    = 0;
    int visibleZones  = 0;     // zones with non-degenerate effective rect
    int occludedFully = 0;     // zones whose effective rect collapsed to <= 0
    int totalElems    = 0;
    int totalSlides   = 0;
    int totalGroups   = 0;

    // D2D allocation / submission counters (post-cull). Bumped at the primitive
    // boundaries: brush creators, layer push, primary draw calls.
    int gradBrushAllocs  = 0;  // MakeGradBrush returning a real brush
    int alphaBrushAllocs = 0;  // MakeAlphaRampBrush returning a real brush
    int gradBrushNullSolid = 0;// MakeGradBrush early-out (solid path)
    int layersPushed     = 0;
    int clipsPushed      = 0;
    int rectSubtractCalls= 0;  // overlay segmentation cost (O(N²) in worst case)
    int overlaySegments  = 0;  // total post-segmentation rects painted
    int fadeStripsPainted= 0;
    int shadowsPainted   = 0;

    // Brush-creation cost in microseconds (cumulative per frame). Lets us
    // separate "we made N brushes" (count) from "we burned X us doing it"
    // (cost). If usGradBrush ≈ 0 even when count is high, brush creation
    // is not where the time is going and a cache buys little.
    int64_t usGradBrush  = 0;  // time inside MakeGradBrush (success + failure)
    int64_t usAlphaBrush = 0;  // time inside MakeAlphaRampBrush
    // Sub-breakdown: split MakeGradBrush's cost between the stop-collection
    // create and the brush create. If stops dominate, a stop-collection cache
    // (rect-independent) buys most of the win at minimal invalidation cost.
    int64_t usGradStops  = 0;  // CreateGradientStopCollection inside MakeGradBrush
    int64_t usGradOnly   = 0;  // CreateLinearGradientBrush inside MakeGradBrush
    // Cache effectiveness for the gradient brush cache: hit avoids both the
    // CreateGradientStopCollection and the CreateLinearGradientBrush calls.
    int gradBrushCacheHits   = 0;
    int gradBrushCacheMisses = 0;

    // Allocation surface (small-vector heap traffic).
    int vecAllocsApprox  = 0;
};

// Single render-path instance. Definition lives in frame_perf.cpp.
extern FramePerf g_fp;

// ─── QPC perf primitives (header-inline; pattern) ──────────────────
// Sub-microsecond resolution. The frequency is cached on first use so PerfUs is two QPC
// reads + a 64-bit multiply + divide.
inline int64_t PerfNow() {
    LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart;
}
inline int64_t PerfFreq() {
    static int64_t f = []{ LARGE_INTEGER q; QueryPerformanceFrequency(&q); return q.QuadPart; }();
    return f;
}
inline int64_t PerfUs(int64_t startTicks) {
    return ((PerfNow() - startTicks) * 1000000) / PerfFreq();
}
