// ────────────────────────────────────────────────────────────────────────────
// Glazeline — DirectWrite text helpers + per-apply layout shape cache (implementation).
//
// See render_text.h for the public surface and the cluster's rationale. This TU owns:
//   • The cache state (map + dedupe-tracking map + hash function).
//   • The instrumentation singleton (g_shapeInst).
//   • Two font infrastructure helpers (LoadFontCollection, MakeFmt).
//   • The apply-time shape cache lifecycle and the cached-layout creator.
//
// Verbatim lift from main.cpp. No algorithm change, no signature change — only the move.
// Verification: 10/10 byte-identical profile dumps + GLAZELINE_SHAPE_INST_DUMP=1 pre/post
// comparison (totalCalls / cacheHits / cacheCreates identical, usCreate / usMetrics within
// sampling noise).
// ────────────────────────────────────────────────────────────────────────────

#include "render_text.h"

#include <map>

// ─── Stats singleton (header-extern) ──────────────────────────────────────
ShapeInstrumentation g_shapeInst;

// ─── Cache state (file-local — implementation detail) ─────────────────────
// Apply-time shaping instrumentation + per-apply layout reuse cache.
//
// Measured duplicate ratio at realistic broadcast densities (vehicle ticker content):
// 98-99% of CreateTextLayout calls request an already-seen (text, fmt, w, h) tuple. Source:
// badge labels (3-4 unique values across 1000s of rows), brand names (~12 unique), user
// names (~30 unique), model strings (~80 unique). The unique-key count is FIXED by the
// content vocabulary, not the row count — at 5000 vehicles it's still 95 unique keys out of
// 20,008 calls.
//
// Cache scope: per-ShapeAllZonesAndFinalize. Cleared at the start of each apply, drained at
// the end. NOT persistent across applies — fmt pointers are recreated by
// ComputeAllZoneMetrics on every apply, so cross-apply keys would mismatch anyway. Within
// one apply, fmts ARE stable (created up front, used by every PostProcessGroups call), so
// pointer-based key is safe.
//
// Cache-hit semantics: AddRef on hit + AddRef on insert (so the cache's own ref balances
// when it drains, and the caller's ComPtr balances when the Element is destroyed). The
// Element's ComPtr is the long-lived owner; the cache holds a transient ref only for the
// duration of the apply.
//
// Why not persist across applies: fmts are per-zone and recreated on every apply (by design
// — supports profile switches changing font sizes arbitrarily). To persist would require
// either (a) stabilizing fmts so pointers survive applies (separate, more invasive change)
// or (b) hashing fmt by content (font family + size + weight + style — adds a multi-string
// hash to the hot path). Per-apply is simpler, captures the dominant win (98-99%
// duplication WITHIN one apply), and has zero cross-apply memory footprint to manage.
namespace {

// Per-apply layout cache. Stores raw IDWriteTextLayout* with one cache-owned
// ref per entry. Lifetime is one ShapeAllZonesAndFinalize call:
// BeginApplyShapeCache clears + resets, EndApplyShapeCache releases
// every entry. Element ComPtrs hold their own refs and survive past the
// drain.
struct ShapeCacheEntry {
    IDWriteTextLayout* layout;   // cache holds 1 ref; release on drain
    float              w;        // cached metrics (skips GetMetrics on hit)
    float              h;
};
std::map<uint64_t, ShapeCacheEntry> g_shapeLayoutCache;

// Tracking-only set used by the duplicate-ratio diagnostic. Counts every
// observed key vs unique keys; independent of the actual cache so the
// diagnostic stays valid even when the cache is disabled / bypassed.
std::map<uint64_t, int> g_shapeKeyCount;

uint64_t HashShapeKey(const std::wstring& text, IDWriteTextFormat* fmt, float w, float h,
                      uint8_t decoBits) {
    uint64_t h64 = 0xcbf29ce484222325ULL;
    auto mix = [&h64](uint32_t v) { h64 ^= v; h64 *= 0x100000001b3ULL; };
    for (wchar_t c : text) mix((uint32_t)(uint16_t)c);
    mix((uint32_t)((uintptr_t)fmt & 0xFFFFFFFFu));
    mix((uint32_t)(((uintptr_t)fmt >> 32) & 0xFFFFFFFFu));
    uint32_t wb, hb; memcpy(&wb, &w, 4); memcpy(&hb, &h, 4);
    mix(wb); mix(hb);
    // conditional decoration mix — preserves byte-identical hashing for pre-E4 callers
    // (Badge / undecorated Text) where decoBits stays 0. Bit 0 = underline-on; bit 1 =
    // strikethrough-on. Two decoration tuples that produce the same effective-bool pair
    // (e.g. explicit-off + inherit) share a cache slot — the rendered layout is identical.
    if (decoBits != 0) mix((uint32_t)decoBits);
    return h64;
}

}  // namespace

// ─── Reset hook called by ApplyContentSnapshot ────────────────────────────
void ResetShapeStats() {
    g_shapeInst = ShapeInstrumentation{};
    g_shapeKeyCount.clear();
}

// ─── Per-apply cache lifecycle ────────────────────────────────────────────
void BeginApplyShapeCache() {
    g_shapeLayoutCache.clear();  // any leftover layouts already drained at end of previous apply
    g_shapeKeyCount.clear();
}
void EndApplyShapeCache() {
    for (auto& [k, e] : g_shapeLayoutCache) if (e.layout) e.layout->Release();
    g_shapeLayoutCache.clear();
    g_shapeKeyCount.clear();
}

// ─── Cached layout creation ───────────────────────────────────────────────
// Shared shaping primitive used by all per-type post-process functions that
// need a persistent IDWriteTextLayout. Resets the output ComPtr/metrics, then
// (on success) attaches a fresh layout sized to (w × h) and writes the
// measured width/height back. CRITICAL: width/height come from THE SAME layout
// instance that DrawTextLayout will render — sourcing them from a separate
// measurement instance introduces a per-instance drift that surfaces as a
// sub-pixel horizontal shift on freshly-rebuilt visible items.
void ShapePersistentLayout(
    const std::wstring& text, IDWriteTextFormat* fmt, float w, float h,
    Microsoft::WRL::ComPtr<IDWriteTextLayout>& outLayout,
    float& outW, float& outH,
    int underline, int strike)
{
    ++g_shapeInst.totalCalls;
    outW = 0.0f;
    outH = 0.0f;
    outLayout.Reset();
    if (text.empty() || !fmt || !g_dw) return;

    // collapse tri-state decoration into the effective-bool pair before mixing. Two
    // elements with (underline=0/inherit, strike=0) and (underline=1/explicit-off,
    // strike=0) render identically — same layout, same cache slot. Bit 0 = underline-on;
    // bit 1 = strikethrough-on. Mixed CONDITIONALLY into the cache key (only when non-zero)
    // so pre-E4 callers keep their existing hash values.
    const uint8_t decoBits = (uint8_t)((underline == 2 ? 1 : 0) | (strike == 2 ? 2 : 0));

    // Dedupe accounting: bookkeeping only, doesn't affect output. Lets us
    // report "X duplicates out of Y total" so the cache effectiveness is
    // measurable even after the cache itself is operational.
    uint64_t key = HashShapeKey(text, fmt, w, h, decoBits);
    auto& cnt = g_shapeKeyCount[key];
    if (cnt == 0) ++g_shapeInst.uniqueKeys;
    else          ++g_shapeInst.duplicateHits;
    ++cnt;

    // Cache hit: AddRef the cached layout, hand it to the caller's ComPtr, reuse cached
    // metrics (skips both CreateTextLayout AND GetMetrics — the latter is the dominant
    // cost, ~98% of MakeGradBrush's measured total at scale). Cache holds its own ref for
    // the duration of the apply; the caller's ComPtr holds a balancing ref past the apply.
    // decoration is baked into the layout AT CREATE time (below), so the cached layout
    // already has the right SetUnderline/SetStrikethrough state on hit — no extra COM calls
    // per hit.
    auto cit = g_shapeLayoutCache.find(key);
    if (cit != g_shapeLayoutCache.end() && cit->second.layout) {
        ++g_shapeInst.cacheHits;
        cit->second.layout->AddRef();
        outLayout.Attach(cit->second.layout);
        outW = cit->second.w;
        outH = cit->second.h;
        ++g_shapeInst.successCalls;
        return;
    }

    int64_t tCreate = PerfNow();
    IDWriteTextLayout* raw = nullptr;
    HRESULT hr = g_dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, w, h, &raw);
    g_shapeInst.usCreate += PerfUs(tCreate);
    if (FAILED(hr) || !raw) return;

    // apply decoration to the whole text range BEFORE caching.
    // SetUnderline/SetStrikethrough are tri-state-aware: only `on` triggers the call
    // (off/inherit fresh-layout default is already false). State persists with the layout,
    // so cache HIT delivers the right decoration.
    if (decoBits & 1) {
        const DWRITE_TEXT_RANGE range = { 0, (UINT32)text.size() };
        raw->SetUnderline(TRUE, range);
    }
    if (decoBits & 2) {
        const DWRITE_TEXT_RANGE range = { 0, (UINT32)text.size() };
        raw->SetStrikethrough(TRUE, range);
    }

    int64_t tMetrics = PerfNow();
    DWRITE_TEXT_METRICS tm;
    raw->GetMetrics(&tm);
    g_shapeInst.usMetrics += PerfUs(tMetrics);
    outW = tm.widthIncludingTrailingWhitespace;
    outH = tm.height;

    // Cache the layout for the rest of this apply. AddRef once for the cache
    // (so the cache's drain at EndApplyShapeCache releases its own ref);
    // outLayout.Attach takes the original CreateTextLayout ref.
    raw->AddRef();
    g_shapeLayoutCache[key] = { raw, outW, outH };
    ++g_shapeInst.cacheCreates;

    outLayout.Attach(raw);
    ++g_shapeInst.successCalls;
}

// ─── Font collection ──────────────────────────────────────────────────────
IDWriteFontCollection1* LoadFontCollection(IDWriteFactory* dw, const wchar_t* fontDir)
{
    IDWriteFactory3* dw3 = nullptr;
    if (FAILED(dw->QueryInterface(__uuidof(IDWriteFactory3), (void**)&dw3))) return nullptr;

    IDWriteFontSetBuilder* builder = nullptr;
    if (FAILED(dw3->CreateFontSetBuilder(&builder))) { dw3->Release(); return nullptr; }

    const wchar_t* files[] = {
        L"Geist-Regular.ttf",   L"Geist-Medium.ttf",
        L"Geist-SemiBold.ttf",  L"Geist-Bold.ttf",
        L"Geist-ExtraBold.ttf", L"Geist-Black.ttf",
        // Every weight has its own italic; without it DirectWrite substitutes
        // the nearest one it has, which can be far heavier.
        L"Geist-Italic.ttf",          L"Geist-MediumItalic.ttf",
        L"Geist-SemiBoldItalic.ttf",  L"Geist-BoldItalic.ttf",
        L"Geist-ExtraBoldItalic.ttf", L"Geist-BlackItalic.ttf",
    };
    for (const wchar_t* f : files) {
        wchar_t path[MAX_PATH]; wcscpy_s(path, fontDir); wcscat_s(path, f);
        IDWriteFontFaceReference* ref = nullptr;
        if (SUCCEEDED(dw3->CreateFontFaceReference(path, nullptr, 0, DWRITE_FONT_SIMULATIONS_NONE, &ref))) {
            builder->AddFontFaceReference(ref); ref->Release();
        }
    }

    IDWriteFontSet* fs = nullptr; builder->CreateFontSet(&fs); builder->Release();
    IDWriteFontCollection1* coll = nullptr;
    if (fs) { dw3->CreateFontCollectionFromFontSet(fs, &coll); fs->Release(); }
    dw3->Release();
    return coll;
}

// ─── Editor font collection ───────────────────────────────────────────────
// Mirrors LoadFontCollection but registers the editor-chrome typography — separate from the
// content collection so per-profile typography changes can't alter editor surfaces.
//
// Geist sans at the five editor weights (Regular 400 / Medium 500 / SemiBold 600 / Bold 700
// / ExtraBold 800). ExtraBold is used for the in-field prefix labels (W/H/X/Y/ROLE/ID) via
// g_fmtInspectorPrefix. MakeFmt's internal Segoe UI fallback (line ~249) remains as the
// final safety net if a glyph isn't covered by Geist.
IDWriteFontCollection1* LoadFontCollectionEditor(IDWriteFactory* dw, const wchar_t* fontDir)
{
    IDWriteFactory3* dw3 = nullptr;
    if (FAILED(dw->QueryInterface(__uuidof(IDWriteFactory3), (void**)&dw3))) return nullptr;

    IDWriteFontSetBuilder* builder = nullptr;
    if (FAILED(dw3->CreateFontSetBuilder(&builder))) { dw3->Release(); return nullptr; }

    const wchar_t* files[] = {
        L"Geist-Regular.ttf",  L"Geist-Medium.ttf",
        L"Geist-SemiBold.ttf", L"Geist-Bold.ttf",
        L"Geist-ExtraBold.ttf",
        // Hex-mono micro-slice Geist Mono joins the editor collection. Family "Geist Mono"
        // is dispatched by family-name lookup inside this collection — no separate
        // g_fontCollEditor Mono needed. Today the only consumer is g_fmtPickerHexMono
        // (color picker's hex field). Future fixed-width inspector values (e.g., tabular
        // metrics) can mint their own format against "Geist Mono" without re-loading.
        // Five-weight parallel with the sans cuts above for symmetric mint flexibility.
        L"GeistMono-Regular.ttf",  L"GeistMono-Medium.ttf",
        L"GeistMono-SemiBold.ttf", L"GeistMono-Bold.ttf",
        L"GeistMono-ExtraBold.ttf",
    };
    for (const wchar_t* f : files) {
        wchar_t path[MAX_PATH]; wcscpy_s(path, fontDir); wcscat_s(path, f);
        IDWriteFontFaceReference* ref = nullptr;
        if (SUCCEEDED(dw3->CreateFontFaceReference(path, nullptr, 0, DWRITE_FONT_SIMULATIONS_NONE, &ref))) {
            builder->AddFontFaceReference(ref); ref->Release();
        }
    }

    IDWriteFontSet* fs = nullptr; builder->CreateFontSet(&fs); builder->Release();
    IDWriteFontCollection1* coll = nullptr;
    if (fs) { dw3->CreateFontCollectionFromFontSet(fs, &coll); fs->Release(); }
    dw3->Release();
    return coll;
}

// ─── Text format helper ───────────────────────────────────────────────────
IDWriteTextFormat* MakeFmt(
    const wchar_t* family, IDWriteFontCollection* coll,
    DWRITE_FONT_WEIGHT weight, DWRITE_FONT_STYLE style, float size,
    DWRITE_TEXT_ALIGNMENT ha, DWRITE_PARAGRAPH_ALIGNMENT va)
{
    IDWriteTextFormat* fmt = nullptr;
    if (FAILED(g_dw->CreateTextFormat(family, coll, weight, style,
            DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &fmt)))
        g_dw->CreateTextFormat(L"Segoe UI", nullptr, weight, style,
            DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &fmt);
    if (fmt) {
        fmt->SetTextAlignment(ha);
        fmt->SetParagraphAlignment(va);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return fmt;
}
