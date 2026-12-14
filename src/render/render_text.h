// ────────────────────────────────────────────────────────────────────────────
// Glazeline — DirectWrite text helpers + per-apply layout shape cache.
//
// Three responsibilities, one cluster:
//   1. Font infrastructure (LoadFontCollection, MakeFmt) — startup-only bridge from
//      filesystem fonts + Typography config to IDWriteTextFormat pointers the renderer can
//      hold.
//   2. Per-apply layout shape cache (ShapeInstrumentation + ShapePersistentLayout +
//      BeginApplyShapeCache + EndApplyShapeCache) —s collapse of CreateTextLayout +
//      GetMetrics work to once per unique (text, fmt, w, h) tuple within one
//      ShapeAllZonesAndFinalize pass.
//   3. Shape stats reset (ResetShapeStats) — ApplyContentSnapshot's pre-apply hook to start
//      a fresh diagnostic snapshot. Wraps the instrumentation reset AND the
//      (anonymous-namespace-local) dedupe-tracking map reset in one call so the dedupe map
//      can stay private.
//
// Cache state itself (ShapeCacheEntry / g_shapeLayoutCache / g_shapeKeyCount /
// HashShapeKey) lives in an anonymous namespace inside render_text.cpp — implementation
// detail, not header surface. The instrumentation struct (g_shapeInst) IS header-extern
// because main.cpp's ApplyContentSnapshot reads its counters for the per-apply perf log.
//
// Linkage:
//   • g_dw lives in render_d2d.cpp. This header reaches it through #include "render_d2d.h"
//     below — no more local extern shim.
//   • g_fp instrumentation reached through "frame_perf.h" — not used by the shape cluster
//     directly, but included transitively via the PerfNow / PerfUs primitives
//     ShapePersistentLayout calls.
//
// local extern for g_dw replaced with #include "render_d2d.h". No behavior change —
// canonical extern site consolidation only.
//
// lifted from main.cpp:
//   • LoadFontCollection                  (formerly :827–855)
//   • shape-cache header comment (formerly :4309–4346)
//   • ShapeInstrumentation struct         (formerly :4347–4357)
//   • ShapeCacheEntry struct              (formerly :4364–4374)
//   • BeginApplyShapeCache                (formerly :4376–4379)
//   • EndApplyShapeCache                  (formerly :4380–4384)
//   • HashShapeKey                        (formerly :4385–4394)
//   • ShapePersistentLayout               (formerly :4396–4453)
//   • MakeFmt                             (formerly :5234–5251)
// LoadFontRole stays in main.cpp — config-domain (depends on JSON parse helpers JLoadF /
// JGetVal / ParseFontWeight / ParseFontStyle), would pull JSON internals into render_text
// otherwise.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <dwrite.h>
#include <dwrite_3.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>

#include "frame_perf.h"   // PerfNow / PerfUs (ShapePersistentLayout times itself)
#include "render_d2d.h"   // g_dw canonical extern site

// ─── Apply-time shape cache instrumentation ───────────────────────────────
// Counters bumped by ShapePersistentLayout. main.cpp's ApplyContentSnapshot
// reads them at the tail of every apply for the .perf.log line, and resets
// them via ResetShapeStats() before the next apply.
struct ShapeInstrumentation {
    int     totalCalls    = 0;   // every ShapePersistentLayout entry, even empty/failed
    int     successCalls  = 0;   // succeeded with a layout attached
    int64_t usCreate      = 0;   // time inside CreateTextLayout
    int64_t usMetrics     = 0;   // time inside GetMetrics
    int     uniqueKeys    = 0;   // distinct (text, fmt, w, h) tuples observed
    int     duplicateHits = 0;   // calls whose key already appeared earlier this snapshot
    int     cacheHits     = 0;   // cache hits during this apply
    int     cacheCreates  = 0;   // brand-new layouts created this apply
};
extern ShapeInstrumentation g_shapeInst;

// ─── Stats reset ───────────────────────────────────────────────────────────
// Resets g_shapeInst AND the anonymous-namespace-local dedupe-tracking map
// (g_shapeKeyCount). main.cpp calls this from ApplyContentSnapshot before
// every snapshot apply so the diagnostic captures only that apply's shaping
// work. Exposed as a helper so the dedupe map can stay private.
void ResetShapeStats();

// ─── Font collection from a directory of .ttf files ───────────────────────
// Returns a custom IDWriteFontCollection1* covering the Geist family files shipped under
// assets/fonts/ (Regular / Medium / SemiBold / Bold / ExtraBold / Black / BlackItalic — the
// weights/styles the Typography roles request). Caller (main.cpp's InitD2D) holds the lone
// reference and Releases on Cleanup. Nullptr on failure.
IDWriteFontCollection1* LoadFontCollection(IDWriteFactory* dw, const wchar_t* fontDir);

// ─── Editor font collection ───────────────────────────────────────────────
// separate collection covering the five editor Geist weights (Regular / Medium / SemiBold /
// Bold / ExtraBold) shipped under assets/fonts/. Editor/dev chrome consumes "Geist" against
// this collection so per-profile typography changes (g_cfg.typography.family) cannot affect
// editor surfaces. Caller (main.cpp's InitD2D) holds the lone reference and Releases on
// Cleanup. Nullptr on failure — falls back to Segoe UI at use.
IDWriteFontCollection1* LoadFontCollectionEditor(IDWriteFactory* dw, const wchar_t* fontDir);

// ─── Text format factory ──────────────────────────────────────────────────
// Wraps CreateTextFormat with the Segoe UI fallback and the project-wide
// defaults (FONT_STRETCH_NORMAL, en-us locale, no word wrap, configurable
// alignments). Returns a new IDWriteTextFormat* owned by the caller — main
// holds these as long-lived globals (g_fmtBrand / g_fmtBadge / g_fmtClock /
// g_fmtCarousel / g_fmtDebug / g_fmtInspectorHead / etc.) and Releases on
// Cleanup; per-zone formats hold them through ComPtrs.
IDWriteTextFormat* MakeFmt(
    const wchar_t* family, IDWriteFontCollection* coll,
    DWRITE_FONT_WEIGHT weight, DWRITE_FONT_STYLE style, float size,
    DWRITE_TEXT_ALIGNMENT ha, DWRITE_PARAGRAPH_ALIGNMENT va);

// ─── Per-apply shape cache lifecycle ──────────────────────────────────────
// Bracket EVERY ShapeAllZonesAndFinalize pass with Begin / End. Begin
// clears any leftover state from the previous apply; End drains every
// cached IDWriteTextLayout (each entry holds one cache-owned ref;
// callers' ComPtrs hold their own balancing refs and survive the drain).
void BeginApplyShapeCache();
void EndApplyShapeCache();

// ─── Cached IDWriteTextLayout creation ────────────────────────────────────
// Returns a layout for (text, fmt, w, h [, underline, strike]) reusing one from the
// per-apply cache when the key has been seen before. Writes the measured width/height back
// through outW/outH (cached on the entry to skip GetMetrics on a hit). Resets
// outLayout/outW/outH to zero/null on empty input or any DirectWrite failure.
//
// Added optional decoration params:
//   • underline / strike — tri-state ints matching Element::underline / ::strikethrough (0
//     = inherit/off, 1 = explicit off, 2 = on). The cache key collapses (state == 2) into a
//     single effective-bool per decoration, so explicit-off and inherit-off elements share
//     cache slots (they render identically). The layout is created with
//     SetUnderline/SetStrikethrough applied AT CACHE INSERT time — cache HIT returns a
//     layout already in the right decoration state, no extra COM calls per hit. Defaults
//     preserve pre-E4 callers (Badge measurement + final layout) byte-for-byte: when both
//     default to 0, the cache key collapses to the same FNV hash as pre-E4 (the decoration
//     byte is mixed CONDITIONALLY only when non-zero).
void ShapePersistentLayout(
    const std::wstring& text, IDWriteTextFormat* fmt, float w, float h,
    Microsoft::WRL::ComPtr<IDWriteTextLayout>& outLayout,
    float& outW, float& outH,
    int underline = 0, int strike = 0);
