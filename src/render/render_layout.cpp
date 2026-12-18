// ────────────────────────────────────────────────────────────────────────────
// Glazeline — runtime layout pipeline + per-zone runtime resolvers.
//
// See render_layout.h for the cluster's role, scope, and the 10a / 10b split.
//
// Folded the PostProcess cascade (PostProcessGroups + PostProcessAssetElement / TextElement
// / InlineElement / BadgeElement + ComputeItemID + MeasureItemWidth) into this TU as
// anonymous-namespace helpers and dropped the 10a-era PostProcessGroups extern. ElementSlot
// + ResolveElementSlot were promoted to the header surface — they are the inter-cluster
// contract between layout-time slot resolution (this TU) and render-time slot consumption
// (main.cpp's DrawItem / DrawXxxSlot helpers).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "render_layout.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "../app_config.h"               // g_cfg (LayoutConfig / Typography / runtimeWindow)
#include "../scene_types.h"              // Zone / ZoneMetrics / Element / ContentSnapshot
#include "../layout/layout_compile.h"    // LayoutCompile::CompileProfileLayout
#include "render_d2d.h"                  // g_dw / g_fontColl / g_wic / g_fmtCarousel / g_fmtBadge / g_rt / g_dynBrush / RenderContext::textBrushCache
#include "render_text.h"                 // MakeFmt, Begin/EndApplyShapeCache, ResetShapeStats, g_shapeInst, ShapePersistentLayout
#include "render_assets.h"               // PostProcessAssetElement needs ComputeAssetKey + EnsureAssetLoaded; DrawAssetSlot reads g_assetBitmaps / g_wicCache / g_assetMu
#include "render_brushes.h"              // MakeGradBrush + CsBrush (DrawTextSegment / DrawBadgeSlot)
#include "../content/variable_registry.h" // ResolveVariable + ApplyValuesSnapshot — shape-time variable resolution
#include "../editor/editor_overlay.h"    // g_selectedRectIdx, g_animTime
#include "../editor/editor_input.h"      // g_activeProfileIdx, g_editor* drag/hover/select state
#include "../editor/editor_viewport.h"   // g_windowHeight

// ─── Externs flowing UP from main.cpp ────
// main.cpp drops `static` on these definitions so render_layout.cpp can reach them.
extern int g_perfEvery;   // GLAZELINE_PERF; 0 = no perf log
extern std::vector<Zone>              g_zones;
extern std::vector<Zone>              g_contentZones;
extern std::mutex                     g_trashMu;
extern std::vector<std::vector<Zone>> g_trash;
extern std::mutex                     g_pendingMu;
extern std::optional<ContentSnapshot> g_pendingSnap;
extern std::wstring                   g_contentPath;

// values worker pending-snapshot surface. Mirrors the content worker's g_pendingMu /
// g_pendingSnap pair one level over. main.cpp owns the storage (definitions non-static);
// TickValuesReload picks up under the mutex and hands off to ApplyValuesSnapshot
// (variable_registry.cpp).
extern std::mutex                                        g_valuesPendingMu;
extern std::optional<std::map<std::wstring, std::wstring>> g_valuesPendingSnap;

// content worker pause flag. Set/cleared by Content_PauseWorker / Content_ResumeWorker
// (content_save.cpp); checked at the top of the worker poll cycle (main.cpp) AND at the top
// of TickContentReload (load-bearing race-1 fix — without the TickContentReload guard, a
// snapshot the worker publishes between flag-set and the worker's next-cycle check would
// still apply on the very next frame, overwriting in-editor mutations).
extern std::atomic<bool>                                 g_contentWorkerPaused;

// DrawTextSegment reads the text-gradient color spec. g_colText dropped `static` (when
// LoadColors moved to config_parse.cpp); extern'd locally here to keep render_layout.cpp
// from pulling in config_parse.h just for one symbol.
extern ColorSpec                      g_colText;

// GLAZELINE_POISON_STALE=1, for tests: a layout run marks the zones and editor rects it
// replaces and keeps them for one more run, so a reference held across the run reads
// kStaleMark, an empty slide or a null back-pointer instead of freed memory that often
// still looks right.
static const wchar_t kStaleMark[] = L"#stale#";
static bool PoisonStaleEnabled()
{
    static const bool on = [] {
        wchar_t b[8];
        return GetEnvironmentVariableW(L"GLAZELINE_POISON_STALE", b, 8) > 0;
    }();
    return on;
}


// PostProcessGroups + the entire PostProcess cascade are now file-local helpers in this TU
// (anonymous namespace below). The 10a-era `extern void PostProcessGroups(...)` is gone;
// main.cpp no longer defines it.

// ─── Forward decls (internal cluster order matches main.cpp's prior shape) ─
static void  CompileActiveProfileLayoutForWindow();
static const std::vector<ZoneConfig>* ActiveProfileZones();
static float PrimaryTickerRowHeight();
static void  CarryForwardZoneState(Zone& nz, const std::vector<Zone>& oldZones);
static void  RebuildRuntimeZones();
static void  ComputeAllZoneMetrics();
static void  ShapeAllZonesAndFinalize();
// ZONE-SCOPED REAPPLY (preview-cost diagnosis fix) — per-zone primitives extracted from the
// all-zone loops. Identical behavior by construction: each AllZones variant becomes a loop
// over its OneZone twin. The new per-zone bridge `RebindOneZoneContent` factors out the
// g_contentZones → nz.groups copy from inside RebuildRuntimeZones's per-pz iteration (lines
// 1112-1133 pre-extraction).
static void  ComputeOneZoneMetrics(Zone& z);
static void  ShapeOneZone(Zone& z);
static void  RebindOneZoneContent(Zone& nz);
static void  ApplyContentSnapshot(ContentSnapshot snap);

// ────────────────────────────────────────────────────────────────────────────
// PostProcess cascade — per-element-type post-process helpers + the per-zone dispatcher,
// the per-item width measure, and the item-identity hash. All file-local. ElementSlot +
// ResolveElementSlot are header-published (the inter-cluster contract with main.cpp's
// DrawItem) and defined in their own block below.
// ────────────────────────────────────────────────────────────────────────────

namespace {

// Three-step chain: requested family → fallback (family, coll) → controlled Geist (never
// Segoe). Used by ComputeAllZoneMetrics for the zone-side resolution (fallback = profile
// typography + g_fontColl) and by the per- Element fmt path for the element-side resolution
// (fallback = the zone's already-resolved family + coll, stored on ZoneMetrics). Factored
// out so the zone-side and element-side chains share one rule set — the previous inline
// block at this site was the byte-identical baseline. Returns owned `family` storage so
// callers can stash the value on long-lived structs.
struct ResolvedFontHandle {
    std::wstring           family;
    IDWriteFontCollection* coll = nullptr;
};
ResolvedFontHandle ResolveFamilyToColl(
    const std::wstring& requested,
    const std::wstring& fallbackFamily,
    IDWriteFontCollection* fallbackColl)
{
    ResolvedFontHandle out;
    if (requested.empty()) {
        out.family = fallbackFamily;
        out.coll   = fallbackColl;
        return out;
    }
    UINT32 idx    = 0;
    BOOL   exists = FALSE;
    if (g_sysColl &&
        SUCCEEDED(g_sysColl->FindFamilyName(requested.c_str(), &idx, &exists)) &&
        exists)
    {
        out.family = requested;
        out.coll   = g_sysColl;
        return out;
    }
    // Controlled Geist fallback — bound to the bundled collection so a
    // missing system family can't drift onto Windows' Segoe substitute.
    out.family = L"Geist";
    out.coll   = g_fontColl;
    return out;
}

// Pinned for the apply window so the shape cache's pointer-keyed hash (render_text.cpp)
// stays correct. Two roles:
//   1. Address stability — releasing a transient fmt mid-apply could see its address reused
//      by a later CreateTextFormat, leading the shape cache to serve the wrong (cached)
//      layout under a hash collision. Holding ComPtrs in this map keeps every fmt address
//      pinned until EndApplyElementFmtCache runs (after EndApplyShapeCache drains).
//   2. Dedupe — identical-typography elements share one fmt pointer, so the shape cache
//      hits naturally on the second occurrence.
// The cache is built bottom-up by BuildOrFetchElementFmt as PostProcess* visits each
// element; cleared before each apply, drained after.
struct ElementFmtKey {
    std::wstring           family;
    IDWriteFontCollection* coll  = nullptr;
    DWRITE_FONT_WEIGHT     weight = DWRITE_FONT_WEIGHT_REGULAR;
    DWRITE_FONT_STYLE      style  = DWRITE_FONT_STYLE_NORMAL;
    float                  size   = 0.0f;
    bool operator<(const ElementFmtKey& o) const {
        if (family != o.family) return family < o.family;
        if (coll   != o.coll)   return coll   < o.coll;
        if (weight != o.weight) return weight < o.weight;
        if (style  != o.style)  return style  < o.style;
        // Bit-compare to side-step FP equality oddness on otherwise
        // structurally-identical keys.
        uint32_t ab = 0, bb = 0;
        memcpy(&ab, &size, 4); memcpy(&bb, &o.size, 4);
        return ab < bb;
    }
};
std::map<ElementFmtKey, Microsoft::WRL::ComPtr<IDWriteTextFormat>> g_elementFmtCache;

void BeginApplyElementFmtCache() { g_elementFmtCache.clear(); }
void EndApplyElementFmtCache()   { g_elementFmtCache.clear(); }

IDWriteTextFormat* BuildOrFetchElementFmt(
    const std::wstring& family, IDWriteFontCollection* coll,
    DWRITE_FONT_WEIGHT weight, DWRITE_FONT_STYLE style, float size)
{
    ElementFmtKey k{ family, coll, weight, style, size };
    auto it = g_elementFmtCache.find(k);
    if (it != g_elementFmtCache.end()) return it->second.Get();
    IDWriteTextFormat* raw = MakeFmt(family.c_str(), coll, weight, style, size,
                                     DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!raw) return nullptr;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> ptr;
    ptr.Attach(raw);
    auto ins = g_elementFmtCache.emplace(std::move(k), ptr);
    return ins.first->second.Get();
}

// ─── Per-element-type post-process functions ─────────────────────────────
// Mirror the per-type render functions (DrawXxxSlot in main.cpp). Each owns one element
// type's full post-process behavior: uppercase rule, format choice, layout creation, and
// box-geometry resolution. PostProcessGroups dispatches into these by type.
//
// Forward decl —s PostProcessInlineElement dispatches into the per-type post-process
// helpers below; PostProcessBadgeElement is defined further down the file (kept in declared
// order alongside DrawBadgeSlot so the per-type pair is grep-adjacent). This decl lets
// PostProcessInlineElement reach the badge path for inline-child Badges.
void PostProcessBadgeElement(Element& e, IDWriteTextFormat* fmt, float layoutH);

void PostProcessAssetElement(Element& e, IWICImagingFactory* wic)
{
    // Asset elements bypass DirectWrite entirely. cachedWidth mirrors assetWidth
    // so MeasureItemWidth/DrawItem can use a single advance value, exactly like
    // text and badge elements. Cache key is fixed here (raster: basename only;
    // svg: basename@WxH) so the render hot path is just a hashed map lookup.
    e.cachedWidth   = e.assetWidth;
    e.boxWidth      = e.assetWidth;
    e.boxHeight     = e.assetHeight;
    e.layout.Reset();
    e.assetCacheKey = ComputeAssetKey(e.assetSrc, e.assetWidth, e.assetHeight);
    EnsureAssetLoaded(e.assetSrc, e.assetWidth, e.assetHeight, wic);
}

void PostProcessTextElement(Element& e, IDWriteTextFormat* fmt, float layoutH,
                             const ZoneMetrics& zm,
                             int parentUnderline = 0, int parentStrike = 0)
{
    // the uppercase transform is a RENDER-time presentation concern, NOT a data-model
    // concern. Pre-U1' this site mutated e.text in place — which leaked uppercase content
    // into the editor (which reads e.text directly to render the authored body). Now
    // uppercase a LOCAL copy and feed that to the layout. e.text stays as authored; the
    // editor reads the original casing; the artboard still renders uppercase. Cost: one
    // transient wstring per text element per apply.
    std::wstring shapeText = e.text;
    if (g_cfg.animation.uppercaseText && !shapeText.empty())
        CharUpperBuffW(&shapeText[0], (DWORD)shapeText.size());

    // When ANY of the four fields is non-sentinel, build (or fetch from the apply-scoped
    // cache) a per-element fmt resolving against the zone-side fallbacks stored on
    // ZoneMetrics. All-sentinel elements take the passed-in zone fmt unchanged —
    // byte-identical to the pre-slice path for content without per-Element typography.
    //
    // inline-carried typography: when this is an inline child, PostProcessInlineElement has
    // already overlaid the parent <line>'s typography onto a merged ZoneMetrics passed in
    // as `zm`, and built a per-Inline `fmt`. So the same sentinel-fallback chain
    // transparently resolves child → Inline → zone without any extra branching here.
    IDWriteTextFormat* useFmt = fmt;
    const bool hasAnyOverride =
        e.fontWeight != (DWRITE_FONT_WEIGHT)0 ||
        e.fontItalic != 0 ||
        e.fontSize   >  0.0f ||
        !e.fontFamily.empty();
    if (hasAnyOverride) {
        const DWRITE_FONT_WEIGHT w = (e.fontWeight != (DWRITE_FONT_WEIGHT)0)
            ? e.fontWeight : zm.resolvedWeight;
        const DWRITE_FONT_STYLE  s =
            (e.fontItalic == 1) ? DWRITE_FONT_STYLE_NORMAL :
            (e.fontItalic == 2) ? DWRITE_FONT_STYLE_ITALIC :
                                  zm.resolvedStyle;
        const float sz = (e.fontSize > 0.0f) ? e.fontSize : zm.fontCarousel;
        ResolvedFontHandle rh = ResolveFamilyToColl(
            e.fontFamily, zm.resolvedFamily, zm.resolvedColl);
        IDWriteTextFormat* elemFmt = BuildOrFetchElementFmt(rh.family, rh.coll, w, s, sz);
        if (elemFmt) useFmt = elemFmt;
    }

    // effective decoration combines the element's tri-state with the parent inline's
    // fallback. Child non-sentinel wins; both sentinel → off. Baked into the cached layout
    // at shape time (HashShapeKey collapses sentinel/explicit-off into one cache slot).
    const int effUnderline = (e.underline     != 0) ? e.underline     : parentUnderline;
    const int effStrike    = (e.strikethrough != 0) ? e.strikethrough : parentStrike;

    // Width sentinel = 8000.0f → wrap-bound is a no-op when text fits the line;
    // height is the zone's itemHeight so paragraph-align-center centers text
    // vertically within the zone at draw time. Discard the measured height —
    // Text/Inline box height is layoutH (zone's itemHeight) by convention.
    float measuredH = 0.0f;
    ShapePersistentLayout(shapeText, useFmt, 8000.0f, layoutH,
                          e.layout, e.cachedWidth, measuredH,
                          effUnderline, effStrike);

    e.boxWidth  = e.cachedWidth;
    e.boxHeight = layoutH;
}

// Resolves the element's tokenId against the variable registry and writes the resolved
// string into e.text, then delegates to PostProcessTextElement so the regular text-shape
// path produces an IDWriteTextLayout. The fall-through means Variables inherit E1's
// per-element typography path automatically, hit the shape cache when resolved text matches
// another element's text, and pick up the uppercase-animation flag the same way Text does.
//
// Unresolved bindings render as "@tokenId" so the missing binding is visible on the
// artboard (§3 + §2.Q2 fallback example).
//
// Forwards the inline-parent decoration fallback through to the underlying
// PostProcessTextElement — inline-child Variable inherits the window's decoration the same
// way inline-child Text does.
void PostProcessVariableElement(Element& e, IDWriteTextFormat* fmt, float layoutH,
                                 const ZoneMetrics& zm,
                                 int parentUnderline = 0, int parentStrike = 0)
{
    const std::wstring* v = ResolveVariable(e.tokenId);
    e.text = v ? *v : (L"@" + e.tokenId);
    PostProcessTextElement(e, fmt, layoutH, zm, parentUnderline, parentStrike);
}

void PostProcessInlineElement(Element& e, IDWriteTextFormat* fmt,
                               IDWriteTextFormat* fmtBdg,
                               IWICImagingFactory* wic,
                               float layoutH, const ZoneMetrics& zm)
{
    // Inline now carries window-level typography (§2.Q1 + §2.Q6) AND opens to mixed child
    // types ({Text, Variable, Badge, Asset}). The container itself holds no layout;
    // cachedWidth = sum of children's boxWidth (NOT cachedWidth — Badge's boxWidth includes
    // padding, so boxWidth is the correct accumulator for mixed types; for all-Text
    // children boxWidth == cachedWidth so existing content is byte-identical).
    //
    // Inline-carried propagation: build a MERGED ZoneMetrics where each typography fallback
    // is the inline's authored field (when non-sentinel) OR the zone's resolved field.
    // Children see this as their "zone" — their sentinel-fallback chain transparently
    // resolves child → inline → zone. When the inline has any typography override, also
    // build a per-Inline fmt that text-only children consume as their ambient fmt.
    //
    // Color + effect propagation happens at render time (DrawInlineSlot constructs an
    // effective child Element with parent fallback). Decoration is baked into each child's
    // cached layout via the parentUnderline / parentStrike params forwarded below.
    ZoneMetrics innerZm = zm;
    if (e.fontWeight != (DWRITE_FONT_WEIGHT)0)
        innerZm.resolvedWeight = e.fontWeight;
    if (e.fontItalic == 1)
        innerZm.resolvedStyle = DWRITE_FONT_STYLE_NORMAL;
    else if (e.fontItalic == 2)
        innerZm.resolvedStyle = DWRITE_FONT_STYLE_ITALIC;
    if (e.fontSize > 0.0f)
        innerZm.fontCarousel = e.fontSize;
    if (!e.fontFamily.empty()) {
        ResolvedFontHandle rh = ResolveFamilyToColl(
            e.fontFamily, zm.resolvedFamily, zm.resolvedColl);
        innerZm.resolvedFamily = rh.family;
        innerZm.resolvedColl   = rh.coll;
    }

    IDWriteTextFormat* innerFmt = fmt;
    const bool inlineHasTypography =
        e.fontWeight != (DWRITE_FONT_WEIGHT)0 ||
        e.fontItalic != 0 ||
        e.fontSize   >  0.0f ||
        !e.fontFamily.empty();
    if (inlineHasTypography) {
        IDWriteTextFormat* elemFmt = BuildOrFetchElementFmt(
            innerZm.resolvedFamily, innerZm.resolvedColl,
            innerZm.resolvedWeight, innerZm.resolvedStyle, innerZm.fontCarousel);
        if (elemFmt) innerFmt = elemFmt;
    }

    e.cachedWidth = 0.0f;
    e.layout.Reset();
    for (auto& c : e.children) {
        switch (c.type) {
            case ElemType::Badge:
                // Badge inside <line> renders at chip-row height (PostProcess
                // populates boxWidth = cachedWidth + 2*padX, boxHeight = inner
                // text height + 2*padY). Window-level typography does NOT
                // propagate to Badge — badges keep the profile-wide badge
                // typography per the zone-level precedent.
                PostProcessBadgeElement(c, fmtBdg, layoutH);
                break;
            case ElemType::Asset:
                // Asset inside <line> renders at its authored width × height,
                // unaffected by parent typography.
                PostProcessAssetElement(c, wic);
                break;
            case ElemType::Variable:
                PostProcessVariableElement(c, innerFmt, layoutH, innerZm,
                                           e.underline, e.strikethrough);
                break;
            case ElemType::Text:
            default:
                PostProcessTextElement(c, innerFmt, layoutH, innerZm,
                                       e.underline, e.strikethrough);
                break;
        }
        e.cachedWidth += c.boxWidth;
    }
    e.boxWidth  = e.cachedWidth;
    e.boxHeight = layoutH;
}

// Pure flow-width element — contributes spaceWidth to the slide's tape but produces no
// glyph, no layout, no draw call.
void PostProcessSpaceElement(Element& e, float layoutH)
{
    e.cachedWidth = e.spaceWidth;
    e.boxWidth    = e.spaceWidth;
    e.boxHeight   = layoutH;
    e.layout.Reset();
}

void PostProcessBadgeElement(Element& e, IDWriteTextFormat* fmt, float layoutH)
{
    // Badges always uppercase regardless of the global animation.uppercaseText
    // toggle (typographic convention for the pill label).
    if (!e.text.empty())
        CharUpperBuffW(&e.text[0], (DWORD)e.text.size());

    e.cachedWidth = 0.0f;
    e.layout.Reset();

    // Inner text height — local; render reads boxHeight, not the inner height.
    float innerH = 0.0f;

    if (!e.text.empty() && fmt && g_dw) {
        // Two-phase shaping: a TEMP measurement at sentinel bounds reveals the
        // text's natural width/height, which then become the persistent layout's
        // BOX dims (text + 2*padding on each axis). The persistent layout is
        // what render uses; its metrics drive cachedWidth + innerH.
        const auto& pad = g_cfg.layout.spacing.badge.padding;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> tmp;
        float measuredW = 0.0f, measuredH = 0.0f;
        ShapePersistentLayout(e.text, fmt, 8000.0f, layoutH, tmp, measuredW, measuredH);

        ShapePersistentLayout(e.text, fmt,
                              measuredW + 2.0f * pad.x,
                              measuredH + 2.0f * pad.y,
                              e.layout, e.cachedWidth, innerH);
    }

    // Box geometry — single source of truth for the rendered box dims. For
    // empty-text Badge (legacy: keep=true even with no text), cachedWidth +
    // innerH stay 0 → box becomes 2*padX × 2*padY, matching legacy "tiny
    // pill" rendering.
    const auto& pad = g_cfg.layout.spacing.badge.padding;
    e.boxWidth  = e.cachedWidth + 2.0f * pad.x;
    e.boxHeight = innerH        + 2.0f * pad.y;
}

// FNV-1a 64-bit over (type + badgeType + text [+ assetSrc | + textColor | + inline children
// + space width]) per element.
uint64_t ComputeItemID(const Slide& item)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    auto mixByte = [&h](uint8_t b) { h ^= (uint64_t)b; h *= 0x100000001b3ULL; };
    auto mixStr  = [&](const std::wstring& s) {
        for (wchar_t c : s) {
            uint16_t u = (uint16_t)c;
            mixByte((uint8_t)(u & 0xFF));
            mixByte((uint8_t)((u >> 8) & 0xFF));
        }
        mixByte(0x1F);  // unit separator → boundary between fields
    };
    auto q8 = [](float v) -> uint8_t {
        if (v <= 0.0f) return 0;
        if (v >= 1.0f) return 255;
        return (uint8_t)(v * 255.0f + 0.5f);
    };
    auto mixFloat = [&](float v) {
        uint32_t b = 0; memcpy(&b, &v, 4);
        mixByte((uint8_t)( b        & 0xFF));
        mixByte((uint8_t)((b >>  8) & 0xFF));
        mixByte((uint8_t)((b >> 16) & 0xFF));
        mixByte((uint8_t)((b >> 24) & 0xFF));
    };
    auto mixTextColor = [&](const Element& e) {
        if (!e.hasTextColor) return;
        const ColorSpec& cs = e.textColor;
        if (cs.isGradient) {
            // gradient path. Distinguishing prefix byte 0x01 makes gradient/solid sharing
            // the same RGBA prefix impossible. Mix angle + per-stop position + q8 RGBA so
            // identity tracks the authored gradient exactly.
            mixByte(0x01);
            mixFloat(cs.gradAngle);
            for (const auto& s : cs.gradStops) {
                mixFloat(s.position);
                mixByte(q8(s.color.r));
                mixByte(q8(s.color.g));
                mixByte(q8(s.color.b));
                mixByte(q8(s.color.a));
            }
        } else {
            // Solid path — byte-identical to pre-E4 (which read the same D2D1_COLOR_F
            // fields directly; ColorSpec.solid is the same field, just inside a wrapper).
            mixByte(q8(cs.solid.r));
            mixByte(q8(cs.solid.g));
            mixByte(q8(cs.solid.b));
            mixByte(q8(cs.solid.a));
        }
    };
    // Conditional mixing matches the mixTextColor pattern above: each field contributes
    // ONLY when non-sentinel, so all-sentinel elements (every element in existing
    // content.gzl) hash byte-identically to the pre-slice baseline.
    auto mixTypography = [&](const Element& e) {
        if (e.fontWeight != (DWRITE_FONT_WEIGHT)0) {
            uint32_t wv = (uint32_t)e.fontWeight;
            mixByte((uint8_t)(wv       & 0xFF));
            mixByte((uint8_t)((wv >> 8) & 0xFF));
        }
        if (e.fontItalic != 0) mixByte((uint8_t)e.fontItalic);
        if (e.fontSize   >  0.0f) mixFloat(e.fontSize);
        if (!e.fontFamily.empty()) mixStr(e.fontFamily);
    };
    // per-Element decoration. Same conditional discipline: sentinel 0 = no contribution →
    // existing content hashes byte-identical.
    auto mixDecoration = [&](const Element& e) {
        if (e.underline     != 0) mixByte((uint8_t)e.underline);
        if (e.strikethrough != 0) mixByte((uint8_t)e.strikethrough);
    };
    for (const auto& e : item.elements) {
        mixByte((uint8_t)e.type);
        mixStr(e.badgeType);
        // LOAD-BEARING: Variable's identity is the AUTHORED binding (tokenId), not the
        // resolved value PostProcessVariableElement writes into e.text. Hashing the
        // resolved text would shift item.id on every values change, resetting per-zone
        // scroll position + animation timers — content identity must follow what the AUTHOR
        // wrote, not what the runtime resolved. Non-Variable types keep mixing e.text
        // unchanged → byte-identical IDs for pre-slice content.
        if (e.type == ElemType::Variable) mixStr(e.tokenId);
        else                              mixStr(e.text);
        if (e.type == ElemType::Asset) {
            // Conditional so existing badge/text items keep their pre-Asset hashes.
            mixStr(e.assetSrc);
        }
        if (e.type == ElemType::Text) {
            // Conditional so plain text without an override hashes the same as before.
            mixTextColor(e);
            mixTypography(e);
            mixDecoration(e);
        }
        if (e.type == ElemType::Inline) {
            // inline-carried fields participate in identity. All conditional; pre-E4 Inline
            // elements (no typography / color / decoration authored on <line>) contribute
            // nothing → byte-stable.
            mixTextColor(e);
            mixTypography(e);
            mixDecoration(e);
            // Order- and color-sensitive: a child reorder or recolor produces a new
            // identity. children may be mixed types now; conditional type-byte preserves
            // pre-E4 all-Text hash.
            for (const auto& c : e.children) {
                if (c.type != ElemType::Text) mixByte((uint8_t)c.type);
                if      (c.type == ElemType::Variable) mixStr(c.tokenId);
                else if (c.type == ElemType::Badge)    { mixStr(c.text); mixStr(c.badgeType); }
                else if (c.type == ElemType::Asset)    mixStr(c.assetSrc);
                else                                    mixStr(c.text);
                mixTextColor(c);
                mixTypography(c);
                mixDecoration(c);
            }
            mixByte(0x1E);  // record separator → boundary at end of inline children
        }
        if (e.type == ElemType::Space) {
            // Space identity is its width. Conditional mix on non-zero so a zero-width
            // Space would collapse to the same hash as no Space (degenerate / never
            // serialized — defensive).
            if (e.spaceWidth > 0.0f) mixFloat(e.spaceWidth);
        }
    }
    return h;
}

// Per-item width: sum of element slots. Both layout-time measurement (here)
// and render-time advance (main.cpp's DrawItem) walk items by accumulating
// slots — keeping the per-type flow rules in one resolver (ResolveElementSlot)
// eliminates the dual-source drift between measurement and render.
float MeasureItemWidth(const Slide& item)
{
    float total = 0.0f;
    bool  first = true;
    bool  prev  = false;
    for (const auto& e : item.elements) {
        ElementSlot s = ResolveElementSlot(e, first, prev);
        total += s.lead + s.inner + s.trail;
        first = false;
        prev  = s.flowsLikeText;
    }
    return total;
}

// One place that uppercases, creates layouts (with metrics), and assigns IDs.
// ALL DirectWrite shaping happens here. Runs on the render thread for both
// hot-reload (after worker hands off raw zones) and startup, so shaping
// always sees the active profile's per-zone formats.
//
// Per-zone formats: each Zone has its own fmtCarousel/fmtBadge created in
// ComputeAllZoneMetrics at that zone's resolved font size. Layouts are sized
// to the zone's itemHeight (set by ComputeAllZoneMetrics) — per-zone vertical
// centering is handled at draw time by RenderZone's vCenter offset. 'wic' is
// the render-thread WIC factory used to preload asset bitmaps.
//
// PostProcessGroups is a dispatcher — per-type post-process behavior lives in
// PostProcessXxxElement above. Mirrors DrawItem's per-type render dispatch
// in main.cpp.
void PostProcessGroups(Zone& z, IWICImagingFactory* wic)
{
    IDWriteTextFormat* fmtCar = z.fmtCarousel ? z.fmtCarousel.Get() : g_fmtCarousel;
    IDWriteTextFormat* fmtBdg = z.fmtBadge    ? z.fmtBadge.Get()    : g_fmtBadge;
    // Text layouts are sized to the ZONE's height (set by ComputeAllZoneMetrics) so the
    // paragraph-alignment-CENTER format vertically centers text within the actual zone
    // rect at draw time. Falls back to the global config height for any zone with no
    // metrics yet (defensive — should be 0 in practice).
    const float layoutH = z.metrics.itemHeight > 0.0f ? z.metrics.itemHeight
                                                       : g_cfg.runtimeWindow.height;
    const ZoneMetrics& zm = z.metrics;

    for (auto& group : z.groups) {
        for (auto& item : group.slides) {
            for (auto& elem : item.elements) {
                switch (elem.type) {
                    case ElemType::Asset:    PostProcessAssetElement   (elem, wic);                                  break;
                    case ElemType::Inline:   PostProcessInlineElement  (elem, fmtCar, fmtBdg, wic, layoutH, zm);     break;
                    case ElemType::Badge:    PostProcessBadgeElement   (elem, fmtBdg, layoutH);                      break;
                    case ElemType::Variable: PostProcessVariableElement(elem, fmtCar, layoutH, zm);                  break;
                    case ElemType::Space:    PostProcessSpaceElement   (elem, layoutH);                              break;
                    case ElemType::Text:
                    default:                 PostProcessTextElement    (elem, fmtCar, layoutH, zm);                  break;
                }
            }
            item.id = ComputeItemID(item);
        }

        // Per-item width pass — items are independent slides, no shared tape. slotWidth is
        // MeasureItemWidth + loop_gap and serves as the wrap stride for ticker-mode rendering.
        for (auto& item : group.slides) {
            item.slotWidth = MeasureItemWidth(item) + g_cfg.animation.loopGap;
        }
    }
}

} // namespace

// ─── Header-published: ElementSlot resolver (inter-cluster contract) ─────
// ElementSlot struct lives in render_layout.h. ResolveElementSlot is its
// definition. main.cpp's DrawItem is the legitimate foreign consumer; see
// render_layout.h for the full per-type rule table.
ElementSlot ResolveElementSlot(const Element& e, bool firstElem, bool prevText)
{
    ElementSlot s{};
    s.inner = e.boxWidth;   // uniform across all types — PostProcessGroups owns the math
    switch (e.type) {
        case ElemType::Badge: {
            const auto& bs = g_cfg.layout.spacing.badge;
            s.lead          = firstElem ? 0.0f : bs.gap.left;
            s.trail         = bs.gap.right;
            s.flowsLikeText = false;
            break;
        }
        case ElemType::Asset:
            s.lead          = e.assetMarginL;
            s.trail         = e.assetMarginR;
            s.flowsLikeText = false;
            break;
        case ElemType::Space:
            // Space is pure flow-width: no inter-element gap of its own (authors pick the
            // gap explicitly via spaceWidth), no text-flow participation (Space doesn't
            // take a textGap from a following Text, nor offer one — its gap IS the
            // spaceWidth).
            s.lead          = 0.0f;
            s.trail         = 0.0f;
            s.flowsLikeText = false;
            break;
        case ElemType::Text:
        case ElemType::Inline:
        case ElemType::Variable:
        default:
            s.lead          = (firstElem || !prevText) ? 0.0f : g_cfg.layout.spacing.textGap;
            s.trail         = 0.0f;
            s.flowsLikeText = true;
            break;
    }
    return s;
}

// ════════════════════════════════════════════════════════════════════════════
// Compile driver — runs the active profile's profile_layout against the
// current window dims. Skipped on no-active-profile / None / invalid layout
// / unset dims.
// ════════════════════════════════════════════════════════════════════════════

// Convenience: compile the ACTIVE profile against the current artboard dimensions. width
// source migrated from g_rt->GetSize().width (the live HWND, which couples editor-window
// resize to the artboard) to ArtboardWidth() (the persisted container width,
// HWND-independent). No-op when no profile is active, the active layout is None / invalid,
// or artboard dims aren't ready yet. Used by every "geometry needs to be fresh" hook
// (initial load, hot-reload apply, profile switch, window resize).
//
// Step 5: the editor-state invalidation that previously lived inside CompileProfileLayout
// now lives HERE — the active-profile compile is the only path where the editor's
// debugRects indices could become stale; the dump path doesn't have a live editor. Behavior
// is byte-identical for both paths.
static void CompileActiveProfileLayoutForWindow()
{
    if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size()) return;
    DisplayProfile& p = g_cfg.profiles[g_activeProfileIdx];
    // None layouts flow through to CompileProfileLayout so the manual-coord populator
    // inside it can rebuild p.debugRects for the editor's hit-test pipeline. FAILED layouts
    // (validateOk == false) only place the brand and clock (they are items of the strip,
    // which every layout has); their zones and debugRects are left as they were.
    const float winW = ArtboardWidth();
    const float winH = ArtboardHeight();
    if (PoisonStaleEnabled() && winW > 0.0f && winH > 0.0f) {
        // Both compiles below rebuild the strip's rects (p.stripRects) and the widget
        // placement (p.widgets); the strip itself (p.strip) is stored, like p.layout. The
        // previous run's rects are kept, marked, for one more run, so anything still pointing
        // into them reads kStaleMark / null back-pointers / no widget. p.widgets is a value
        // rewritten in place (a pointer to it stays good); it is cleared here so a frame
        // drawn from it before the compile below fills it shows no brand or clock
        // (frame-widgets trace).
        static auto* s_staleStripRects = new std::vector<LayoutDebugRect>();
        for (auto& d : p.stripRects) {
            d.zoneId       = kStaleMark;
            d.widget       = StripWidget::None;
            d.editChild    = nullptr;
            d.editParent   = nullptr;
            d.editChildIdx = -1;
        }
        s_staleStripRects->swap(p.stripRects);         // the run before that goes away
        p.widgets = CompiledWidgets{};
    }
    if (!p.layout.validateOk) {
        LayoutCompile::CompileStripOnly(p, winW, winH);
        return;
    }
    if (winW <= 0.0f || winH <= 0.0f) return;

    if (PoisonStaleEnabled()) {
        static auto* s_staleRects = new std::vector<LayoutDebugRect>();   // previous run's, marked
        for (auto& d : p.debugRects) {
            d.zoneId       = kStaleMark;
            d.editChild    = nullptr;
            d.editParent   = nullptr;
            d.editChildIdx = -1;
        }
        s_staleRects->swap(p.debugRects);
    }

    // Live compile writes through to p.debugRects (the canonical overlay /
    // inspector source) and through to zone rects (the renderer's input).
    LayoutCompile::CompileProfileLayout(p, winW, winH, p.debugRects);

    // any prior selection index is invalidated by the recompile. The overlay re-validates
    // on render, but resetting here keeps the breadcrumb from briefly pointing at a
    // different rect during the swap.
    g_selectedRectIdx = -1;
    // editor indices share the same invalidation contract — both index into debugRects
    // which has just been rebuilt. Drag state is also killed (the rect under the cursor is
    // gone or has moved).
    //
    // selection state is identity-preserved across the recompile when a drag is in flight.
    // The dragged zone's zoneId survives the children[] erase+insert that drag-reorder
    // performs, so we capture it BEFORE the reset and re-resolve g_editorSelectIdx from the
    // rebuilt debugRects AFTER. g_editorSelectT is preserved (not re-zeroed) so the halo
    // doesn't fade-in-from-zero on every midpoint swap — without this, each prospective
    // swap during drag-reorder restarted the 180ms fade-in, faster than swaps happen,
    // making the halo perceptually absent. Hover index intentionally NOT restored — it
    // changes per WM_MOUSEMOVE anyway and the next move resolves it cleanly.
    //
    // F43 fix the non-drag path was missing. Every non-drag Inspector commit (Identity
    // rename, Render mode toggle, Behavior alignment, Typography overrides, Animation
    // sync_group — every editable field 5b shipped, plus the F33 family yet to come) routes
    // through ApplyFullLayoutPipeline → this function. Pre-fix, those mutations cleared
    // g_editorSelectIdx unconditionally and the user had to re-click the zone after every
    // commit. Latent since 5b because the consequent "No zone selected" prompt always
    // rendered visibly at the top of the inspector. F34a's scroll + F33-1a's content-height
    // growth surfaced it as a catastrophic "Inspector destroyed" symptom — the prompt
    // rendered above the F34a clip rect at cyStart = innerTop - scrollY < 0. Fix is the
    // symmetric non-drag capture: snapshot the currently-selected zone's id before
    // clearing, re-resolve against rebuilt debugRects after. The drag path still wins when
    // active (drag's restoreZoneId overrides the selection's).
    std::wstring restoreZoneId;
    const bool hasDrag = Editor_GetActiveDragZoneIdForSelectionRestore(restoreZoneId);
    // Container-selection preservation alongside zoneId. Containers carry
    // empty zoneId so the string-keyed path below can't find them; capture
    // their identity via editChild pointer (nested) or "root container"
    // sentinel (root, where editChild is null and parentIdx<0). Both
    // round-trip across CompileLayoutNode because LayoutChild objects live
    // in g_cfg (stable identity); root identity is structural.
    bool          restoreIsContainer = false;
    bool          restoreIsRoot      = false;
    void*         restoreEditChild   = nullptr;
    if (!hasDrag &&
        g_editorSelectIdx >= 0 &&
        g_editorSelectIdx < (int)p.debugRects.size()) {
        const auto& sd = p.debugRects[(size_t)g_editorSelectIdx];
        restoreZoneId = sd.zoneId;
        if (sd.isContainer) {
            restoreIsContainer = true;
            restoreIsRoot      = (sd.editChild == nullptr);
            restoreEditChild   = sd.editChild;  // null for root, ptr for nested
        }
    }
    const float preserveSelectT = g_editorSelectT;

    g_editorHoverIdx  = -1;
    g_editorSelectIdx = -1;
    g_editorHoverT    = 0.0f;
    g_editorSelectT   = 0.0f;
    g_editorDragKind   = EditorDragKind::None;
    g_editorDragHandle = EditorHandle::None;
    g_editorDragRectIdx = -1;

    // Restore by identity. Order:
    //   1. Leaf zoneId (the common path — non-empty zoneId means a zone).
    //   2. Container (zoneId empty + restoreIsContainer set):
    //      • Root: find the one rect with isContainer && parentIdx < 0.
    //      • Nested: find the rect whose editChild matches the captured
    //        pointer (LayoutChild lifetime spans the recompile).
    // Cleanly falls back to -1 if the target vanished (profile switch,
    // layout restructure that removed the container).
    if (restoreIsContainer) {
        for (size_t i = 0; i < p.debugRects.size(); ++i) {
            const auto& d = p.debugRects[i];
            if (!d.isContainer) continue;
            const bool match = restoreIsRoot
                ? (d.parentIdx < 0 && d.editChild == nullptr)
                : (d.editChild == restoreEditChild);
            if (match) {
                g_editorSelectIdx = (int)i;
                g_editorSelectT   = preserveSelectT;
                break;
            }
        }
    } else if (!restoreZoneId.empty()) {
        for (size_t i = 0; i < p.debugRects.size(); ++i) {
            if (p.debugRects[i].zoneId == restoreZoneId) {
                g_editorSelectIdx = (int)i;
                g_editorSelectT   = preserveSelectT;
                break;
            }
        }
    }
    // tween retarget is hoisted to the end of ApplyFullLayoutPipeline (below) so it fires
    // for every reapply, including profile switches to None-layout profiles where this
    // function early-returns before the recompile. See the retarget call site at the end of
    // ApplyFullLayoutPipeline for the call-graph rationale.
}

// ════════════════════════════════════════════════════════════════════════════
// Per-zone / per-profile resolvers
// ════════════════════════════════════════════════════════════════════════════

// Returns the zone list of the currently active profile, or nullptr when no profile is
// active (g_cfg.profiles empty, or g_activeProfileIdx out of range). Single source of truth
// for "which zones the renderer should expose right now".
static const std::vector<ZoneConfig>* ActiveProfileZones()
{
    if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size())
        return nullptr;
    return &g_cfg.profiles[g_activeProfileIdx].zones;
}

// Resolves the effective window height: active profile's container_height when > 0,
// otherwise the global config runtime_window.height. Called at startup and on every
// profile switch to recompute g_windowHeight before resizing the HWND.
float ResolveWindowHeight()
{
    if (g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size()) {
        float h = g_cfg.profiles[g_activeProfileIdx].containerHeight;
        if (h > 0.0f) return h;
    }
    return g_cfg.runtimeWindow.height;
}

// Canonical artboard dimensions, independent of the live HWND. Both axes
// now use the same shape:
//
//   Width  = active profile's containerWidth  (> 0), else g_cfg.runtimeWindow.width.
//   Height = g_windowHeight, which is ResolveWindowHeight() cached at boot
//            + profile-switch. ResolveWindowHeight does the same fallback chain
//            (containerHeight > 0 ? containerHeight : runtimeWindow.height).
//
// Width has no cache — the active-profile lookup is one indirection and runs
// at the same call rate as the renderer's ArtboardHeight() consumption. The
// inspector SizeW commit mutates the live containerWidth and the next frame
// sees it via ArtboardWidth() directly; no explicit cache refresh needed.
float ArtboardWidth()
{
    if (g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size()) {
        float w = g_cfg.profiles[g_activeProfileIdx].containerWidth;
        if (w > 0.0f) return w;
    }
    return g_cfg.runtimeWindow.width;
}

float ArtboardHeight()
{
    return g_windowHeight;
}

// Per-profile dimension resolvers. Read at every render frame; cheap (one indirect load and a
// branch). A widget's width is its strip item's (LayoutCompile::StripWidgetWidth), so the
// strip and the compiled zones agree on where the brand and clock end; with no layout, the
// template's.
static const DisplayProfile* ActiveProfileOrNull()
{
    if (g_activeProfileIdx < 0 || g_activeProfileIdx >= (int)g_cfg.profiles.size()) return nullptr;
    return &g_cfg.profiles[g_activeProfileIdx];
}

float EffectiveBrandWidth()
{
    if (const DisplayProfile* p = ActiveProfileOrNull())
        return LayoutCompile::StripWidgetWidth(*p, StripWidget::Brand);
    return std::round(g_cfg.layout.brand.width);
}
float EffectiveClockWidth()
{
    if (const DisplayProfile* p = ActiveProfileOrNull())
        return LayoutCompile::StripWidgetWidth(*p, StripWidget::Clock);
    return std::round(g_cfg.layout.clock.width);
}

// The chrome row height = the resolved height of the topmost ticker-mode zone in the
// active profile. Brand and clock attach to that row, so this is what their heights
// inherit. Falls back to g_windowHeight when no profile is active or the active profile
// has no ticker zones (the chrome then spans the full window vertically). A layout that
// failed never places its zones (they stay 0 x 0), so it has no row to attach to either: the
// brand and clock span the strip, as their items in the compiled strip do, instead of
// drawing at no height.
static float PrimaryTickerRowHeight()
{
    if (const DisplayProfile* p = ActiveProfileOrNull(); p && !p->layout.validateOk)
        return g_windowHeight;
    const auto* zones = ActiveProfileZones();
    if (zones) {
        const ZoneConfig* primary = nullptr;
        for (const auto& zc : *zones) {
            if (zc.mode != ZoneMode::Ticker) continue;
            if (!primary || zc.y < primary->y) primary = &zc;
        }
        if (primary) return primary->height;
    }
    return g_windowHeight;
}

float EffectiveBrandHeight() { return PrimaryTickerRowHeight(); }
float EffectiveClockHeight() { return PrimaryTickerRowHeight(); }

// chrome rect resolvers: lookups of the brand and clock items in the compiled strip
// (DisplayProfile::widgets), so the strip and the compiled zones agree on where each widget
// is. x and width are the item's. The painted height is still the one the widget has always
// had: the item's own when it sets one (a Fixed height or a top / bottom margin, as a format
// 1 chrome rect's y / height became), else the top of the strip down to the primary ticker
// row's height (EffectiveBrand/ClockHeight). A widget off the strip has no item: a
// zero-extent rect, which the render path's zero-extent guards skip.
static D2D1_RECT_F CompiledWidgetRect(const CompiledWidget& w, float height)
{
    if (!w.shown) return {0.0f, 0.0f, 0.0f, 0.0f};
    if (w.ownHeight) return {w.x, w.y, w.x + w.w, w.y + w.h};
    return {w.x, 0.0f, w.x + w.w, height};
}

// The compiled strip already holds the artboard width it was compiled against
// (CompiledWidgets::stripW), so these take no width: only the no-layout fallback needs one,
// and it reads ArtboardWidth(), the width every compile uses.
D2D1_RECT_F EffectiveBrandRect()
{
    const DisplayProfile* p = ActiveProfileOrNull();
    if (!p) {
        const float bw = EffectiveBrandWidth();
        return {0.0f, 0.0f, bw, EffectiveBrandHeight()};
    }
    return CompiledWidgetRect(p->widgets.brand, EffectiveBrandHeight());
}

D2D1_RECT_F EffectiveClockRect()
{
    const DisplayProfile* p = ActiveProfileOrNull();
    if (!p) {
        const float winW = ArtboardWidth();
        const float cw = EffectiveClockWidth();
        return {winW - cw, 0.0f, winW, EffectiveClockHeight()};
    }
    return CompiledWidgetRect(p->widgets.clock, EffectiveClockHeight());
}

// Where the content sits beside each widget, from the compiled strip: the content item's
// span, and which way each widget's inner edge faces (the content item after it: right).
StripBand EffectiveStripBand()
{
    const DisplayProfile* p = ActiveProfileOrNull();
    const float winW = ArtboardWidth();
    if (!p) {
        // No layout: the brand at the left end and the clock at the right, as
        // EffectiveBrandRect / EffectiveClockRect place them.
        return {EffectiveBrandWidth(), winW - EffectiveClockWidth(), true, false};
    }
    if (!p->widgets.valid) {
        // Not compiled yet: no widget is shown (their rects are empty), so the whole width.
        return {0.0f, winW, p->brandChrome.side == WidgetSide::Left, p->clockChrome.side == WidgetSide::Left};
    }
    return {p->widgets.bandL, p->widgets.bandR,
            p->widgets.brand.facesRight, p->widgets.clock.facesRight};
}


float ActiveBrandGap()
{
    const DisplayProfile* p = ActiveProfileOrNull();
    return std::max(0.0f, p ? EffectiveBrandGap(*p) : kDefaultBrandGap);
}
float ActiveClockGap()
{
    const DisplayProfile* p = ActiveProfileOrNull();
    return std::max(0.0f, p ? EffectiveClockGap(*p) : kDefaultClockGap);
}

// The shadows the brand and clock cast over the content beside them (the active layout's,
// with its effects). With no layout: the template's widths and the carried-over strengths.
LayoutCompile::WidgetShadow ActiveBrandShadow()
{
    if (const DisplayProfile* p = ActiveProfileOrNull())
        return LayoutCompile::ResolveBrandShadow(*p, ActiveEffectsConfig());
    const float w = ActiveBrandChrome().shadowWidth;
    return {w > 0.0f, w, LayoutCompile::kBrandShadowCarryAlpha, false};
}
LayoutCompile::WidgetShadow ActiveClockShadow()
{
    if (const DisplayProfile* p = ActiveProfileOrNull())
        return LayoutCompile::ResolveClockShadow(*p, ActiveEffectsConfig());
    const RegionShadow defaults;
    return {false, defaults.width, defaults.alpha, false};
}

// The fades the brand and clock put on the content beside them. With no layout: brand off,
// the clock fade from the template's clock_chrome.fade_width.
LayoutCompile::WidgetFade ActiveBrandFade()
{
    if (const DisplayProfile* p = ActiveProfileOrNull())
        return LayoutCompile::ResolveBrandFade(*p, ActiveEffectsConfig());
    return {false, kDefaultFadeWidth, false};
}
LayoutCompile::WidgetFade ActiveClockFade()
{
    if (const DisplayProfile* p = ActiveProfileOrNull())
        return LayoutCompile::ResolveClockFade(*p, ActiveEffectsConfig());
    const float w = ActiveClockChrome().fadeWidth;
    return {w > 0.0f, w, false};
}

// ════════════════════════════════════════════════════════════════════════════
// Runtime zone rebuild + sync-group propagation
// ════════════════════════════════════════════════════════════════════════════

// Carry-forward helper: for a freshly built Zone, copy runtime state (groupIdx, scroll,
// animation timers) from a previous-snapshot zone with the same id. Lets profile switches
// and hot reloads keep visible scroll position stable across structural changes.
static void CarryForwardZoneState(Zone& nz, const std::vector<Zone>& oldZones)
{
    for (const auto& old : oldZones) {
        if (!nz.id.empty() && old.id == nz.id) {
            nz.groupIdx        = old.groupIdx;
            nz.carouselScrollX = old.carouselScrollX;
            nz.carouselAnimT   = old.carouselAnimT;
            nz.itemIdx         = old.itemIdx;
            nz.itemAnimT       = old.itemAnimT;
            nz.itemHoldT       = old.itemHoldT;
            break;
        }
    }
    if (nz.groups.empty()) {
        nz.groupIdx = 0;
        nz.carouselScrollX = 0.0f; nz.carouselAnimT = 0.0f;
        nz.itemIdx = 0; nz.itemAnimT = 0.0f; nz.itemHoldT = 0.0f;
        return;
    }
    if (nz.groupIdx >= (int)nz.groups.size()) nz.groupIdx = 0;
    const auto& curGroup = nz.groups[nz.groupIdx];
    if (nz.itemIdx >= (int)curGroup.slides.size()) nz.itemIdx = 0;
    // ScrollX normalization is deferred to ShapeAllZonesAndFinalize, which runs after
    // PostProcessGroups populates per-item slotWidth.
    int itemCount = (int)nz.groups[nz.groupIdx].slides.size();
    if (itemCount <= 0) { nz.itemIdx = 0; }
    else if (nz.itemIdx >= itemCount) nz.itemIdx = 0;
}

// Mirror the leader zone's item-cycle state onto every follower in the same sync_group.
// "Leader" = the FIRST zone declared with a given non-empty syncGroup key; subsequent
// zones with the same key are followers. Per-content state (carouselScrollX, itemHoldT)
// stays per-zone — only the timeline of "which slide is shown right now" is synchronized.
//
// Called from BOTH Render() (every frame, after UpdateZone) and from RebuildRuntimeZones
// (on profile switch / content reload, so the FIRST frame after a rebuild already shows
// the synced state — otherwise a follower with default state would briefly render slide 0
// while the leader was on slide N before the next Render() reconciled them).
void RunSyncPass()
{
    // Fast-skip when no zone uses sync_groups (the common case). Avoids the
    // per-frame std::map allocation + the two N-pass loops that would otherwise
    // each iterate every zone just to skip-on-empty. Single linear scan; one
    // branch break on first hit.
    bool anySync = false;
    for (const auto& z : g_zones) {
        if (!z.syncGroup.empty()) { anySync = true; break; }
    }
    if (!anySync) return;

    std::map<std::wstring, size_t> leaders;
    for (size_t i = 0; i < g_zones.size(); ++i) {
        const std::wstring& key = g_zones[i].syncGroup;
        if (key.empty()) continue;
        leaders.emplace(key, i);
    }
    for (size_t i = 0; i < g_zones.size(); ++i) {
        Zone& z = g_zones[i];
        if (z.syncGroup.empty()) continue;
        auto it = leaders.find(z.syncGroup);
        if (it == leaders.end() || it->second == i) continue;
        const Zone& leader = g_zones[it->second];
        z.groupIdx     = leader.groupIdx % std::max<int>(1, (int)z.groups.size());
        z.itemAnimT    = leader.itemAnimT;
        z.itemHoldT    = leader.itemHoldT;
        z.carouselAnimT = leader.carouselAnimT;
        int folSlideCount = z.groups.empty() ? 1 : (int)z.groups[z.groupIdx].slides.size();
        if (folSlideCount > 0) {
            z.itemIdx = leader.itemIdx % folSlideCount;
        }
    }
}

// Content binding for one runtime zone — extracted from the per-pz iteration of
// RebuildRuntimeZones. Caller has populated nz.id / nz.role (and the other static fields).
// RebindOneZoneContent does the g_contentZones lookup (id-first, role-fallback) and assigns
// nz.groups. Unmatched profile zones log to OutputDebugString and leave nz.groups empty
// (rendered empty — matches pre-extraction behavior).
//
// Lives at file scope so the zone-scoped reapply primitive in editor_content_panel.cpp can
// reuse it via the render_layout.h export.
static void RebindOneZoneContent(Zone& nz)
{
    bool matched = false;
    for (const auto& src : g_contentZones) {
        if (!nz.id.empty() && src.id == nz.id && src.id != src.role) {
            nz.groups = src.groups;
            matched = true;
            break;
        }
    }
    if (!matched) {
        for (const auto& src : g_contentZones) {
            if (src.role == nz.role) {
                nz.groups = src.groups;
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        wchar_t dbg[256];
        _snwprintf_s(dbg, _TRUNCATE,
                   L"[glazeline] profile zone '%ls' (role='%ls') has no content match (rendered empty)\n",
                   nz.id.c_str(), nz.role.c_str());
        OutputDebugStringW(dbg);
    }
}

// Shape one zone — extracted from the per-zone body of
// ShapeAllZonesAndFinalize. Caller owns the BeginApplyElementFmtCache /
// BeginApplyShapeCache pair; this function expects to run inside an
// active shape-cache scope. Mutates z.groups (via PostProcessGroups),
// clamps z.groupIdx / z.itemIdx, and normalizes z.carouselScrollX
// against the new slotWidth.
static void ShapeOneZone(Zone& z)
{
    PostProcessGroups(z, g_wic);

    if (z.groups.empty()) return;
    if (z.groupIdx >= (int)z.groups.size()) z.groupIdx = 0;
    const auto& curGroup = z.groups[z.groupIdx];
    if (curGroup.slides.empty()) return;
    if (z.itemIdx >= (int)curGroup.slides.size()) z.itemIdx = 0;

    float w = curGroup.slides[z.itemIdx].slotWidth;
    if (w > 0.0f) {
        z.carouselScrollX = fmodf(z.carouselScrollX, w);
        if (z.carouselScrollX < 0.0f) z.carouselScrollX += w;
    }
}

// THE BINDING. Profile defines structure → content (g_contentZones) supplies groups by id →
// new g_zones is the runtime view. Called on snapshot apply AND on profile switch — so the
// architecture is uniform whether the trigger is "content changed" or "profile changed".
//
// When no profile is active, g_zones mirrors g_contentZones one-for-one — the legacy/no-
// profile path stays content-authoritative. When a profile IS active, g_zones reflects the
// PROFILE'S zone list exactly: profile zones with no content match render empty (logged),
// content zones with no profile entry are not rendered.
//
// Old g_zones is moved to the trash queue for deferred destruction on the worker thread —
// IDWriteTextLayout / D2D bitmap refs are released off the render hot path.
static void RebuildRuntimeZones()
{
    std::vector<Zone> oldZones;
    oldZones.swap(g_zones);

    const auto* profileZones = ActiveProfileZones();
    std::vector<Zone> rebuilt;

    if (profileZones) {
        rebuilt.reserve(profileZones->size());
        for (const auto& pz : *profileZones) {
            Zone nz;
            nz.role   = pz.role;
            nz.id     = pz.id;
            nz.x      = nz.baseX      = pz.x;
            nz.y      = nz.baseY      = pz.y;
            nz.width  = nz.baseWidth  = pz.width;
            nz.height = nz.baseHeight = pz.height;
            nz.clipped   = pz.clipped;
            nz.clipLeft  = pz.clipLeft;
            nz.clipRight = pz.clipRight;
            nz.clipTop    = pz.clipTop;
            nz.clipBottom = pz.clipBottom;
            nz.mode        = pz.mode;
            nz.renderMode  = pz.renderMode;
            nz.edges       = pz.edges;
            nz.scrollSpeed = pz.scrollSpeed;
            nz.hAlign      = pz.hAlign;
            nz.mainAxisJustify = pz.mainAxisJustify;
            nz.crossAxisAlign  = pz.crossAxisAlign;
            nz.itemGap         = pz.itemGap;
            nz.overflowMode    = pz.overflowMode;
            nz.syncGroup   = pz.syncGroup;

            // Content binding factored to RebindOneZoneContent (preview-
            // cost extraction). Identical behavior: prefer id match, fall
            // back to role match, log unmatched.
            RebindOneZoneContent(nz);

            CarryForwardZoneState(nz, oldZones);
            rebuilt.push_back(std::move(nz));
        }
    } else {
        // No active profile: pure content-authority mode. Mirror g_contentZones into g_zones
        // (deep copy — content cache is preserved for any future profile activation).
        rebuilt.reserve(g_contentZones.size());
        for (const auto& src : g_contentZones) {
            Zone nz = src;
            CarryForwardZoneState(nz, oldZones);
            rebuilt.push_back(std::move(nz));
        }
    }

    g_zones = std::move(rebuilt);

    // Apply sync_group immediately so a follower whose state didn't carry forward
    // (e.g. it didn't exist in the previous profile) doesn't briefly render slide 0
    // while the leader is on slide N.
    RunSyncPass();

    if (PoisonStaleEnabled()) {
        // The previous run's zones, marked. Never freed, so no text format outlives its
        // factory at exit.
        static auto* s_staleZones = new std::vector<Zone>();
        for (auto& z : oldZones) {
            z.role = kStaleMark;
            z.id   = kStaleMark;
            for (auto& g : z.groups)
                for (auto& s : g.slides) s.elements.clear();   // a held slide shows no items
        }
        s_staleZones->swap(oldZones);            // the run before that goes to the trash
    }

    if (!oldZones.empty()) {
        std::lock_guard<std::mutex> lk(g_trashMu);
        g_trash.push_back(std::move(oldZones));
    }
}

// ════════════════════════════════════════════════════════════════════════════
// Per-zone metrics + canvas + shape pass
// ════════════════════════════════════════════════════════════════════════════

// Per-zone layout metrics. Computed once per snapshot apply / profile switch / startup —
// never per-frame.
//
// Per-zone fonts: each zone gets its own IDWriteTextFormat pair, sized either to the active
// profile zone's font_size override (if set) or to the global typography defaults.
// PostProcessGroups uses these formats when shaping, so a profile that says `"font_size":
// 18` for the footer produces 18pt footer text without changing main's text. Badge size
// scales proportionally (preserving the configured carousel:badge ratio) so badge text
// doesn't visually overshoot. Per-zone metrics + per-zone IDWriteTextFormat creation.
// Extracted from the per-zone body of ComputeAllZoneMetrics so the preview-cost zone-scoped
// reapply primitive can run metrics + format-recreate on a single zone without touching the
// others. ComputeAllZoneMetrics now becomes a loop over this — behavior identical by
// construction (F41 gate).
static void ComputeOneZoneMetrics(Zone& z)
{
    const float refH = g_cfg.runtimeWindow.height;
    const auto& sp   = g_cfg.layout.spacing;
    const Typography& T =
        (g_activeProfileIdx >= 0 &&
         g_activeProfileIdx < (int)g_cfg.profiles.size())
            ? g_cfg.profiles[(size_t)g_activeProfileIdx].typography
            : g_cfg.typography;
    const std::vector<ZoneConfig>* profileZones = ActiveProfileZones();

    {
        float zoneH = z.height;
        if (zoneH <= 0.0f) zoneH = refH;

        // Resolve per-zone font size + family from the active profile's matching zone
        // config. font_size: 0 (or missing match) means "use global typography defaults";
        // badge size scales by the same factor as carousel so the type relationship between
        // text and badge stays stable. font_family: empty/missing means "use profile
        // typography.family"; non-empty queries g_sysColl via FindFamilyName and either
        // uses the system collection (HIT) or falls back to (Geist, g_fontColl) explicitly
        // (MISS) — never to Windows' default substitution.
        float              fontCarousel    = T.carousel.size;
        float              fontBadge       = T.badge.size;
        std::wstring       zoneFamily;   // empty until a per-zone authored family is matched
        // Per-zone weight / italic overrides (Bold/Italic feature,). Tri-state inheritance
        // — same shape as fontFamily / fontSize: zero sentinel means "fall back to the
        // profile's carousel role." Applied to fmtCarousel only — fmtBadge keeps the
        // profile-wide badge weight/style (the badge has its own visual role; per-zone
        // override would muddle the badge-vs-content distinction).
        DWRITE_FONT_WEIGHT resolvedWeight = T.carousel.weight;
        DWRITE_FONT_STYLE  resolvedStyle  = T.carousel.style;
        if (profileZones) {
            for (const auto& pz : *profileZones) {
                if (pz.id != z.id) continue;
                if (pz.fontSize > 0.0f) {
                    fontCarousel = pz.fontSize;
                    fontBadge    = (T.carousel.size > 0.0f)
                                 ? pz.fontSize * (T.badge.size / T.carousel.size)
                                 : T.badge.size;
                }
                zoneFamily = pz.fontFamily;
                if (pz.fontWeight != (DWRITE_FONT_WEIGHT)0) {
                    resolvedWeight = pz.fontWeight;
                }
                if (pz.fontItalic == 1) {
                    resolvedStyle = DWRITE_FONT_STYLE_NORMAL;
                } else if (pz.fontItalic == 2) {
                    resolvedStyle = DWRITE_FONT_STYLE_ITALIC;
                }
                break;
            }
        }

        // Resolve the (family, collection) pair this zone's formats build against —
        // three-level: zone fontFamily → profile typography.family (empty zone case) →
        // bundled Geist (zone fontFamily authored but not installed on this machine).
        // Behavior preserved verbatim from the pre-extraction inline block via
        // ResolveFamilyToColl (anonymous namespace above) — same controlled Geist fallback,
        // same g_sysColl HIT/MISS path.
        const ResolvedFontHandle rh = ResolveFamilyToColl(zoneFamily, T.family, g_fontColl);
        const wchar_t*         resolvedFamily = rh.family.c_str();
        IDWriteFontCollection* resolvedColl   = rh.coll;

        ZoneMetrics m;
        m.zoneHeight   = zoneH;
        // itemHeight tracks the zone's actual height — content layout (text rect, badge,
        // asset centering) is zone-relative, not anchored to global ticker_height. A zone
        // resized via profile zone.height automatically re-centers all its content.
        m.itemHeight   = zoneH;
        m.scale        = (refH > 0.0f) ? zoneH / refH : 1.0f;
        m.fontCarousel = fontCarousel;
        m.fontBadge    = fontBadge;
        m.badgePadX    = sp.badge.padding.x;
        m.badgePadY    = sp.badge.padding.y;
        m.badgeRadius  = sp.badge.cornerRadius;
        m.textGap      = sp.textGap;
        m.badgeGapL    = sp.badge.gap.left;
        m.badgeGapR    = sp.badge.gap.right;
        // stash the resolved typography tuple so PostProcessTextElement can chain
        // per-Element overrides against the zone-level fallback without re-running the
        // (family → collection) resolution per element.
        m.resolvedFamily = rh.family;
        m.resolvedColl   = resolvedColl;
        m.resolvedWeight = resolvedWeight;
        m.resolvedStyle  = resolvedStyle;
        z.metrics = m;

        // (Re)create per-zone formats at the resolved size. Reset() releases any previously
        // attached format before the new one takes its place.
        z.fmtCarousel.Reset();
        z.fmtBadge.Reset();
        if (g_dw && g_fontColl) {
            z.fmtCarousel.Attach(MakeFmt(resolvedFamily, resolvedColl,
                                         resolvedWeight, resolvedStyle, fontCarousel,
                                         DWRITE_TEXT_ALIGNMENT_LEADING,
                                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER));
            z.fmtBadge.Attach(MakeFmt(resolvedFamily, resolvedColl,
                                      T.badge.weight, T.badge.style, fontBadge,
                                      DWRITE_TEXT_ALIGNMENT_CENTER,
                                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER));
        }
    }
}

// Per-zone metrics + formats — loop wrapper. Extracted body lives in
// ComputeOneZoneMetrics; this is the loop the pipeline calls.
static void ComputeAllZoneMetrics()
{
    for (auto& z : g_zones) {
        ComputeOneZoneMetrics(z);
    }
}

// Shape all zones using their per-zone formats, then refresh runtime state that depends on
// freshly-computed slot widths. Must run AFTER ComputeAllZoneMetrics (so each zone has its
// formats) and AFTER RebuildRuntimeZones (so per-zone runtime state was carried forward).
// The scrollX normalization is the key invariant — without it, a stale scroll position
// surviving a hot reload could fall outside the new active item's slotWidth.
static void ShapeAllZonesAndFinalize()
{
    // Per-apply layout cache: scope the dedupe cache to this single shape pass. Begin
    // clears state from the prior apply; End drains every cached layout (each Element has
    // its own ComPtr ref to the layouts it uses, so the drain only decrements the transient
    // cache-owned ref). 98-99% measured hit rate on realistic vehicle-row content collapses
    // CreateTextLayout + GetMetrics work to once per unique (text, fmt, w, h) tuple.
    //
    // the element-fmt cache MUST outlast the shape cache. The shape cache hashes the fmt
    // POINTER (render_text.cpp); the fmt cache pins the transient per-Element fmt addresses
    // so they can't be reused while the shape cache still keys layouts on them. Begin
    // order: shape after fmt (irrelevant — both start empty). End order: shape FIRST so its
    // drain happens while fmt addresses are still live, then fmt.
    BeginApplyElementFmtCache();
    BeginApplyShapeCache();
    for (auto& z : g_zones) {
        ShapeOneZone(z);
    }
    EndApplyShapeCache();
    EndApplyElementFmtCache();

    // Cache invariant verification hook. GLAZELINE_SHAPE_INST_DUMP=1 emits g_shapeInst
    // counters after every apply (startup + hot reload + profile switch). Unset env = one
    // GetEnvironmentVariableW call per apply.
    {
        wchar_t envBuf[8] = {};
        DWORD envLen = GetEnvironmentVariableW(L"GLAZELINE_SHAPE_INST_DUMP", envBuf, 8);
        if (envLen > 0 && envBuf[0] == L'1') {
            wchar_t shapeBuf[512];
            swprintf_s(shapeBuf,
                L"[glazeline] shape-inst: totalCalls=%d uniqueKeys=%d duplicateHits=%d"
                L" cacheHits=%d cacheCreates=%d successCalls=%d"
                L" usCreate=%lldus usMetrics=%lldus\n",
                g_shapeInst.totalCalls, g_shapeInst.uniqueKeys, g_shapeInst.duplicateHits,
                g_shapeInst.cacheHits, g_shapeInst.cacheCreates, g_shapeInst.successCalls,
                (long long)g_shapeInst.usCreate, (long long)g_shapeInst.usMetrics);
            OutputDebugStringW(shapeBuf);
            if (g_perfEvery > 0 && !g_contentPath.empty()) {
                std::wstring perfPath = g_contentPath + L".perf.log";
                std::ofstream f(perfPath.c_str(), std::ios::binary | std::ios::app);
                if (f.is_open()) {
                    char line[512];
                    sprintf_s(line,
                        "shape-inst: totalCalls=%d uniqueKeys=%d duplicateHits=%d"
                        " cacheHits=%d cacheCreates=%d successCalls=%d"
                        " usCreate=%lldus usMetrics=%lldus\n",
                        g_shapeInst.totalCalls, g_shapeInst.uniqueKeys, g_shapeInst.duplicateHits,
                        g_shapeInst.cacheHits, g_shapeInst.cacheCreates, g_shapeInst.successCalls,
                        (long long)g_shapeInst.usCreate, (long long)g_shapeInst.usMetrics);
                    f << line;
                }
            }
        }
    }
}

// ════════════════════════════════════════════════════════════════════════════
// Snapshot apply + render-thread pickup
// ════════════════════════════════════════════════════════════════════════════

// Snapshot apply = "content cache update + runtime rebind". The snapshot's zones become
// the new content cache (g_contentZones); RebuildRuntimeZones then derives g_zones from
// the cache joined with the active profile. Per-zone runtime state (scroll/animT/holdT)
// is carried forward by id match inside RebuildRuntimeZones, so hot-edits don't reset
// visible scroll position for unchanged zones.
//
// Diagnostic emit: total snapshot-apply timing breakdown (rebuild, metrics, shape) is
// pushed to OutputDebugStringW when the apply takes longer than 5ms or when the content
// is non-trivial (>=200 elements across all zones). This is a permanent-but-low-noise
// instrumentation channel — we only want to surface large applies, not chatty per-edit
// hot-reloads. Used to track scaling behavior; not parsed by anything.
static void ApplyContentSnapshot(ContentSnapshot snap)
{
    // HARD GUARD — never replace the cache with anything empty/invalid.
    if (snap.zones.empty()) return;
    for (const auto& z : snap.zones) {
        if (z.groups.empty()) return;
        for (const auto& g : z.groups) {
            if (g.slides.empty()) return;
            for (const auto& it : g.slides) {
                if (it.elements.empty()) return;
            }
        }
    }

    // Move the snapshot into the content cache. Old cache entries' destructors run inline
    // here — they're holding ComPtrs and small POD; no GPU resources are uniquely owned at
    // the cache level (those are shared with g_zones via refcount), so this is fast.
    g_contentZones = std::move(snap.zones);

    // Reset shape instrumentation BEFORE PostProcessGroups runs (called from
    // ShapeAllZonesAndFinalize below). Captures only this snapshot's shaping work;
    // per-snapshot dedupe set is local to this apply.
    ResetShapeStats();

    auto t0 = std::chrono::steady_clock::now();
    CompileActiveProfileLayoutForWindow();   // refresh layout-managed geometry first
    RebuildRuntimeZones();
    auto t1 = std::chrono::steady_clock::now();
    ComputeAllZoneMetrics();
    auto t2 = std::chrono::steady_clock::now();
    ShapeAllZonesAndFinalize();
    auto t3 = std::chrono::steady_clock::now();

    auto ms = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    double dRebuild = ms(t0, t1), dMetrics = ms(t1, t2), dShape = ms(t2, t3), dTotal = ms(t0, t3);
    int totalElems = 0, totalSlides = 0;
    for (const auto& z : g_zones) {
        for (const auto& g : z.groups) {
            totalSlides += (int)g.slides.size();
            for (const auto& it : g.slides) totalElems += (int)it.elements.size();
        }
    }
    if (dTotal >= 5.0 || totalElems >= 200) {
        wchar_t buf[256];
        swprintf_s(buf,
            L"[glazeline] apply: %d zone(s), %d slide(s), %d elem(s); rebuild=%.1fms metrics=%.1fms shape=%.1fms total=%.1fms\n",
            (int)g_zones.size(), totalSlides, totalElems, dRebuild, dMetrics, dShape, dTotal);
        OutputDebugStringW(buf);

        // Also append to a side log file so a debugger isn't required to see scaling
        // behavior. Path is content.gzl.perf.log next to the source file (or a fallback
        // if g_contentPath is empty). Truncated to UTF-8 per emit, append mode so a
        // human can tail it during scale tests.
        if (g_perfEvery > 0 && !g_contentPath.empty()) {
            std::wstring perfPath = g_contentPath + L".perf.log";
            std::ofstream f(perfPath.c_str(), std::ios::binary | std::ios::app);
            if (f.is_open()) {
                char line[512];
                int dupPct = (g_shapeInst.totalCalls > 0)
                             ? (100 * g_shapeInst.duplicateHits) / g_shapeInst.totalCalls
                             : 0;
                int hitPct = (g_shapeInst.totalCalls > 0)
                             ? (100 * g_shapeInst.cacheHits) / g_shapeInst.totalCalls
                             : 0;
                sprintf_s(line,
                    "apply: zones=%d slides=%d elems=%d  rebuild=%.1fms metrics=%.1fms shape=%.1fms total=%.1fms"
                    "  shapeCalls=%d shapeUnique=%d shapeDup=%d (%d%%) cacheHit=%d (%d%%) cacheCreate=%d"
                    " usCreate=%lldus usMetrics=%lldus\n",
                    (int)g_zones.size(), totalSlides, totalElems, dRebuild, dMetrics, dShape, dTotal,
                    g_shapeInst.totalCalls, g_shapeInst.uniqueKeys, g_shapeInst.duplicateHits, dupPct,
                    g_shapeInst.cacheHits, hitPct, g_shapeInst.cacheCreates,
                    (long long)g_shapeInst.usCreate, (long long)g_shapeInst.usMetrics);
                f << line;
            }
        }
    }
}

// Render-thread pickup: cheap. Lock + maybe-move + unlock. No I/O, no parse, no
// measurement.
//
// race-1 guard: skip pickup entirely while the editor owns content.gzl. The worker check at
// the top of its poll cycle is NOT sufficient on its own — an in-flight snapshot the worker
// built before pause flipped (BuildContentSnapshot can take ~10ms) would still get
// published and would then apply on the next frame, overwriting editor mutations. The
// TickContentReload paused-skip closes that window. Content_PauseWorker drains
// g_pendingSnap once; Content_ResumeWorker drains again right before clearing the flag — so
// an unblocked TickContentReload after resume sees no stale pending state.
void TickContentReload()
{
    if (g_contentWorkerPaused.load(std::memory_order_acquire)) return;
    std::optional<ContentSnapshot> snap;
    {
        std::lock_guard<std::mutex> lk(g_pendingMu);
        if (g_pendingSnap) snap = std::move(g_pendingSnap);
    }
    if (snap) ApplyContentSnapshot(std::move(*snap));
}

// values-side counterpart to TickContentReload. Same lock + atomic pickup + unlock shape,
// then hands off to ApplyValuesSnapshot in variable_registry.cpp (which swaps the registry
// and runs ApplyFullLayoutPipeline so Variable elements re-resolve). If both pending slots
// are full on the same frame, both ticks run sequentially — the content apply re-shapes
// first against the current values; the values apply re-shapes again against the new
// values. Rare (both files mtime-touched within one 400ms window) and a no-op-correctness
// path.
//
// Pickup uses optional::swap, NOT move-assignment: std::optional's move only moves the
// CONTAINED value; the source stays ENGAGED with a moved-from (empty) T. TickContentReload
// uses move-assignment too but is shielded by ApplyContentSnapshot's empty-snapshot hard
// guard. ApplyValues has no equivalent guard because an empty values map is legitimate
// (author cleared values.gzl to test the dotted-path fallback). Without swap, an old
// engaged-but-empty slot would re-fire every frame and clear the registry; the swap
// atomically transfers ownership and DISENGAGES the slot so the next pickup correctly sees
// "nothing pending".
void TickValuesReload()
{
    std::optional<std::map<std::wstring, std::wstring>> snap;
    {
        std::lock_guard<std::mutex> lk(g_valuesPendingMu);
        snap.swap(g_valuesPendingSnap);
    }
    if (snap) ApplyValuesSnapshot(std::move(*snap));
}

// ════════════════════════════════════════════════════════════════════════════
// The reapply driver — sequences compile → rebuild → canvas → metrics → shape
// ════════════════════════════════════════════════════════════════════════════

// the 5-call "compile → runtime zones → canvas → metrics → shape" sequence used by every
// "geometry needs to be fresh" site (content snapshot apply, profile switch, window resize,
// editor edit). Each callee no-ops when its preconditions aren't met (no active profile,
// FAILED layout, zero dims, etc.), so this is safe to call unconditionally from any reapply
// hook.
//
// external linkage so editor_input.cpp can call it after committing a drag. ZONE-SCOPED
// REAPPLY — preview-cost fix. See render_layout.h banner for the contract. Mutates
// g_zones[zoneIdx] in place: rebinds groups from g_contentZones, recomputes metrics +
// formats, runs the shape pass with a per-call cache scope, then RunSyncPass for cross-zone
// follower invariant. Other zones are NOT touched.
//
// Skipped vs full pipeline: CompileActiveProfileLayoutForWindow and
// Editor_RetargetTweensAfterRecompile. Their work is only meaningful when layout structure
// changes (debugRects rebuild + tween retarget); preview/commit property writes don't
// change layout.
void ReapplyOneZone(int zoneIdx)
{
    if (zoneIdx < 0 || zoneIdx >= (int)g_zones.size()) return;
    Zone& nz = g_zones[(size_t)zoneIdx];

    // 1. Propagation — g_contentZones → nz.groups. Same lookup as the full pipeline's
    //    RebuildRuntimeZones (extracted in Commit 1).
    RebindOneZoneContent(nz);

    // 2. Per-zone metrics + formats. ComputeOneZoneMetrics resolves
    //    typography overrides from the active profile's matching zone
    //    config and (re)creates per-zone IDWriteTextFormats.
    ComputeOneZoneMetrics(nz);

    // 3. Per-zone shape — caller-managed cache scope (lifetime matches
    //    one ShapeOneZone call). Same Begin/End ordering invariant the
    //    all-zone path uses: shape cache must end while fmt addresses
    //    are still live (see ShapeAllZonesAndFinalize doc-comment).
    BeginApplyElementFmtCache();
    BeginApplyShapeCache();
    ShapeOneZone(nz);
    EndApplyShapeCache();
    EndApplyElementFmtCache();

    // 4. Cross-zone sync invariant. Fast-skip when no syncGroup is
    //    declared. Preserves "first frame after rebuild shows synced
    //    state" — for a leader edit, followers re-pull leader state;
    //    for a follower edit, follower stays in sync (its own state
    //    just got refreshed). Cheap; runs every frame from main's
    //    Render() anyway.
    RunSyncPass();
}

void ApplyFullLayoutPipeline()
{
    CompileActiveProfileLayoutForWindow();
    RebuildRuntimeZones();
    ComputeAllZoneMetrics();
    ShapeAllZonesAndFinalize();
    // retarget the per-zone tween primitive against the (now-rebuilt) active profile's
    // debugRects. Keyed by zone id, which survives the recompile and a replaced profile
    // (LayoutChild pointers do not survive the second). Preserves
    // currentOuterRect, updates targetOuterRect, marks animating on actual change. The call
    // sits HERE (after the pipeline tail) rather than inside
    // CompileActiveProfileLayoutForWindow because that function early-returns for
    // None-layout profiles, but profile switches TO None-layout profiles still need to
    // invalidate the prior profile's cached entries (drop them and cancel any in-flight
    // drag whose zone is among the dropped). Calling here also covers the runtime-mode →
    // editor-mode bootstrap case where the env hook allocates BEFORE the first
    // ApplyFullLayoutPipeline.
    //
    // Self-no-ops in runtime mode (s_zoneTweens is empty when Allocate hasn't been called).
    Editor_RetargetTweensAfterRecompile();
}

// ════════════════════════════════════════════════════════════════════════════
// per-frame render leaves moved from main.cpp
// ════════════════════════════════════════════════════════════════════════════
//
// Render() in main.cpp continues to orchestrate the per-frame sequence (TickContentReload →
// UpdateZone × N → RunSyncPass → per-zone bg+content interleaved in declared order → clock
// chrome → late fade strips → per-region overlays → drop shadows → brand chrome →
// transitions). Only the leaves moved.
//
// File-local helpers (anonymous namespace below) form the per-element render cascade
// reachable only through RenderZone → DrawItem → DrawXxxSlot:
//
//   GetCachedSolidBrush  text color-override cache (callee-sweep find;
//                        sole consumer is DrawTextSegment, moved together)
//   EaseInOut            animation curve (RenderZone)
//   ComputeEffectAlpha   Breathing-effect alpha dispatch (DrawTextSegment)
//   DrawTextSegment      single text run (DrawTextSlot + DrawInlineSlot)
//   DrawBadgeSlot,       per-element-type leaf renderers (DrawItem
//   DrawAssetSlot,        dispatch by elem.type)
//   DrawTextSlot,
//   DrawInlineSlot
//   DrawItem             per-slide element walk; viewport culling
//
// Dead-code carry-along (FadeLayer / Push / Pop / PaintFadedSolidBg) was retired.
//
// Header-published entry points: ResolveZoneEffect (inline template, in render_layout.h),
// ZoneActualRect, SnappedZoneRight, SnappedZoneLeft (header-inline), UpdateZone,
// RenderZone.
// ────────────────────────────────────────────────────────────────────────────

namespace {

// Render-thread-only solid-brush cache lookup. First call for a given color creates the brush;
// subsequent calls reuse it. Keyed by quantized RGBA so identical colors share a brush. Returns
// nullptr only if brush creation fails — callers fall back to the existing default-color path.
ID2D1SolidColorBrush* GetCachedSolidBrush(const D2D1_COLOR_F& c)
{
    // Per-context migration resolves through g_renderActive's textBrushCache. Brushes are
    // color-keyed AND device-bound via the active context's RT — peer contexts get their
    // own cache, no cross-device collision possible. The prior MAIN-CONTEXT-ONLY assertion
    // is retired (cross-context misuse is no longer reachable).
    if (!g_renderActive) return nullptr;
    auto& textCache = g_renderActive->textBrushCache;
    auto q = [](float v) -> uint32_t {
        if (v <= 0.0f) return 0;
        if (v >= 1.0f) return 255;
        return (uint32_t)(v * 255.0f + 0.5f);
    };
    uint32_t key = (q(c.r) << 24) | (q(c.g) << 16) | (q(c.b) << 8) | q(c.a);
    auto it = textCache.find(key);
    if (it != textCache.end()) return it->second;
    ID2D1SolidColorBrush* b = nullptr;
    if (FAILED(g_rt->CreateSolidColorBrush(c, &b)) || !b) return nullptr;
    textCache.emplace(key, b);
    return b;
}

// ─── Easing ──────────────────────────────────────────────────────────────────
float EaseInOut(float t) { return t * t * (3.0f - 2.0f * t); }

// Single dispatcher for render-only effects. Returns the alpha multiplier the brush should
// be drawn with (1.0 = unaffected). The render call site does not need to know which effect
// is active — it just sees an alpha. Adding a new effect that modulates alpha means adding
// one case below and a parser branch; no changes anywhere else in the render path.
float ComputeEffectAlpha(const Effect& fx, double t)
{
    switch (fx.type) {
        case EffectType::Breathing: {
            // sin → [-1,1] → [0,1] → [min,max]. Phase computed in double for long-uptime
            // stability. Two segments with the same speed share a phase — they breathe in
            // lockstep.
            double phase = t * (double)fx.speed;
            float  u     = 0.5f * ((float)std::sin(phase) + 1.0f);
            return fx.minAlpha + u * (fx.maxAlpha - fx.minAlpha);
        }
        case EffectType::None:
        default:
            return 1.0f;
    }
}

// Draws a single text segment (a Text element OR a child of an Inline container) at (cx,
// y). Pure render — does NOT advance cx. Honors per-element color override; falls back to
// g_colText (gradient or solid). Caller is responsible for advancing through the segment's
// box.
//
// Effects: applied via ID2D1Brush::SetOpacity on whichever brush is selected, so no
// per-frame allocation occurs. Opacity is restored to 1.0 before return so other render
// paths sharing these brushes (g_dynBrush, cached solids) see a clean baseline. CANVAS body
// color resolution. PARALLEL-SITE NOTE (asymmetric by design): the content editor panel does
// NOT mirror this resolver. Panel body uniformly paints th.textPrimary; the swatch is the
// sole indicator of a window's authored ColorSpec (one ColorSpec per text window — solid or
// gradient — is the hard rule; per-segment specs are the violation). Canvas continues to
// honor authored per-child colors so existing content renders as written, but the panel's
// uniform tone on a multi-color window is the INTENDED visual cue that the window violates
// the one-spec rule and needs swatch-driven normalization. This asymmetry is what U3c-5
// (0913a23) tried to remove and was reverted: the symptom "color does not show up" was a
// window-level write that canvas ignores on non-sentinel children — the fix is at the WRITE
// site (normalize children on swatch commit), not at the panel READ site. See
// editor_content_panel.cpp:RenderPanelFlow :: InlineChildKind::Text for the panel-side
// comment.
void DrawTextSegment(const Element& seg, float cx, float y, float renderH)
{
    if (!seg.layout) return;
    ID2D1Brush* brush = nullptr;
    ID2D1LinearGradientBrush* gb = nullptr;
    if (seg.hasTextColor) {
        // per-Element textColor is now ColorSpec; branch on isGradient. Gradient path
        // reuses the existing process-wide MakeGradBrush cache (no new keepalive cache per
        // E4 audit CALL 1).
        //
        // Rect spans the ELEMENT's actual box (cx → cx + seg.boxWidth) so gradient stops
        // align with the visible glyphs. This is DIFFERENT from the zone-level fallback
        // below (g_colText) which uses an 8000-pixel X sentinel because g_colText is
        // typically vertical (angle ~0° / ~180°) and X-axis is irrelevant;
        // horizontal/diagonal per-Element gradients need the actual element width or all
        // stops get crammed into the first few percent of an 8000-pixel range and render as
        // a near-solid starting color.
        if (seg.textColor.isGradient && seg.textColor.gradStops.size() >= 2) {
            D2D1_RECT_F tr = {cx, y, cx + seg.boxWidth, y + renderH};
            gb = MakeGradBrush(seg.textColor, tr);
            if (gb) brush = gb;
        }
        // Solid path (or gradient with < 2 stops falling back to solid).
        if (!brush) {
            ID2D1SolidColorBrush* cb = GetCachedSolidBrush(seg.textColor.solid);
            if (cb) brush = cb;
        }
    }
    if (!brush) {
        // Zone-level fallback (unchanged from pre-E4). Gradient brush sized to the zone's
        // render rect so vertical gradient stops align with the visible text region
        // regardless of zone height.
        D2D1_RECT_F tr = {cx, y, cx + 8000.0f, y + renderH};
        gb = MakeGradBrush(g_colText, tr);
        brush = gb ? (ID2D1Brush*)gb : (g_dynBrush->SetColor(g_colText.solid), (ID2D1Brush*)g_dynBrush);
    }

    bool fxActive = (seg.effect.type != EffectType::None);
    if (fxActive) brush->SetOpacity(ComputeEffectAlpha(seg.effect, g_animTime));

    g_rt->DrawTextLayout({cx, y}, seg.layout.Get(), brush);

    if (fxActive) brush->SetOpacity(1.0f);
    if (gb) gb->Release();
}

// ─── Per-element-type render functions ───────────────────────────────────────
// Each DrawXxxSlot function renders ONE element into the inline flow and
// advances `cx` through its full slot (slot.lead + slot.inner + slot.trail).
// On return, cx points at the start of the next element's slot. y/renderH
// are the zone's vertical extent — used for centering only. The element's
// own caches (layout, asset bitmap) are looked up internally.
//
// These are explicit free functions, NOT virtual methods or polymorphic
// dispatch. The dispatch site (DrawItem) is a flat switch on elem.type so
// the render order for any given element type is grep-discoverable from
// the type name alone.

void DrawBadgeSlot(const Element& elem, const ElementSlot& slot,
                    float& cx, float y, float renderH)
{
    // Badge box dimensions are TYPOGRAPHY-DRIVEN (cached text metrics + configured
    // padding) and resolved by PostProcessGroups into elem.boxWidth/boxHeight.
    // Render reads them directly — never re-derives from cached* + padding.
    // Independent of zone height; only the vertical CENTERING uses renderH.
    float badgeW = elem.boxWidth;   // = slot.inner; spelled here for symmetry with badgeH
    float badgeH = elem.boxHeight;
    float bx     = cx + slot.lead;
    float boxTop = y + std::max(0.0f, (renderH - badgeH) * 0.5f);
    D2D1_RECT_F       br = {bx, boxTop, bx + badgeW, boxTop + badgeH};
    D2D1_ROUNDED_RECT rr = {br, g_cfg.layout.spacing.badge.cornerRadius, g_cfg.layout.spacing.badge.cornerRadius};

    {
        CsBrush cb(elem.style.bg, br);
        g_rt->FillRoundedRectangle(rr, cb);
    }

    if (elem.layout) {
        // Badge text layout was created with height = badgeH (set by PostProcessGroups),
        // so paragraph-align-center centers text inside the badge box. Drawing at boxTop
        // anchors the layout to the badge top — text appears at badge center regardless
        // of the surrounding zone height.
        int   steps     = 2 * ActiveEffectsConfig().badgeTextShadow.blur + 1;
        float passAlpha = ActiveEffectsConfig().badgeTextShadow.opacity / (float)(steps * steps);
        for (int bby = -ActiveEffectsConfig().badgeTextShadow.blur; bby <= ActiveEffectsConfig().badgeTextShadow.blur; ++bby) {
            for (int bbx = -ActiveEffectsConfig().badgeTextShadow.blur; bbx <= ActiveEffectsConfig().badgeTextShadow.blur; ++bbx) {
                float ox = ActiveEffectsConfig().badgeTextShadow.offset.x + (float)bbx;
                float oy = ActiveEffectsConfig().badgeTextShadow.offset.y + (float)bby;
                g_dynBrush->SetColor({0.0f, 0.0f, 0.0f, passAlpha});
                g_rt->DrawTextLayout({bx + ox, boxTop + oy}, elem.layout.Get(), g_dynBrush);
            }
        }
        g_dynBrush->SetColor(elem.style.color);
        g_rt->DrawTextLayout({bx, boxTop}, elem.layout.Get(), g_dynBrush);
    }

    cx = bx + badgeW + slot.trail;
}

void DrawAssetSlot(const Element& elem, const ElementSlot& slot,
                    float& cx, float y, float renderH)
{
    // Asset slot is fully self-contained: lead (= marginL) + image + trail (= marginR).
    // Slot width is preserved even when the bitmap is unavailable so the surrounding
    // tape never shifts based on file presence (matters for hot-reload determinism).
    cx += slot.lead;

    // per-context lookup with lazy upload-on-miss collapses to Render_LookupAssetBitmap.
    // The render-thread-exclusive unlocked-active-context-map / mutex-guarded
    // WIC-source-fetch / unlocked-GPU-upload sequence the body used to perform inline is
    // now centralized in render_assets.cpp. Behavior-identical for main's context (the only
    // live consumer); a peer context inherits the same code path with its own per-RT cache.
    ID2D1Bitmap* bmp = Render_LookupAssetBitmap(elem.assetCacheKey);

    if (bmp && elem.boxWidth > 0.0f && elem.boxHeight > 0.0f) {
        float ay = y + (renderH - elem.boxHeight) * 0.5f;
        D2D1_RECT_F dst = {cx, ay, cx + elem.boxWidth, ay + elem.boxHeight};
        g_rt->DrawBitmap(bmp, dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }

    cx += slot.inner + slot.trail;
}

// Text element: a single text run. layout-presence guard preserves the legacy
// "no-layout text element renders nothing AND advances nothing" behavior — an
// empty-text element shouldn't reserve textGap (parse-time validation already
// filters empty text, so this guard is defensive).
void DrawTextSlot(const Element& elem, const ElementSlot& slot,
                   float& cx, float y, float renderH)
{
    if (!elem.layout) {
        // No layout → emit nothing (NOT even slot.lead, matching legacy behavior).
        return;
    }
    cx += slot.lead;
    DrawTextSegment(elem, cx, y, renderH);
    cx += slot.inner;   // slot.trail = 0 for text
}

// Inline container: a sequence of mixed-type children (Text / Variable / Badge / Asset —
// opened this; pre-E4 was Text-only) rendered with NO inter-child spacing. Outer flow is
// text-like (textGap before when prev was text). Container's boxWidth =
// sum(children.boxWidth) — DrawInlineSlot advances cx by each child's boxWidth so the
// per-child advance composes back to slot.inner.
//
// window-level color + effect propagation: a <line> with a color or effect on the parent
// tag propagates to Text/Variable children whose own corresponding field is sentinel.
// Decoration was already baked into c.layout at shape time (PostProcessInlineElement passes
// elem's underline/strike as fallback to PostProcessTextElement → ShapePersistentLayout
// collapses into the cache-key decoration byte), so no render-time decoration propagation.
// Badge and Asset children are unaffected — they have their own visual vocabulary that
// doesn't take text fill / breathing.
void DrawInlineSlot(const Element& elem, const ElementSlot& slot,
                     float& cx, float y, float renderH)
{
    cx += slot.lead;
    for (const auto& c : elem.children) {
        // Per-child slot: degenerate (lead=0, trail=0, inner=boxWidth). The
        // existing "no inter-child spacing" Inline contract holds for mixed
        // types — authors who want gaps between inline chips use literal
        // whitespace inside a <text> child.
        ElementSlot cs{};
        cs.inner         = c.boxWidth;
        cs.flowsLikeText = (c.type == ElemType::Text || c.type == ElemType::Variable);
        switch (c.type) {
            case ElemType::Badge:
                DrawBadgeSlot(c, cs, cx, y, renderH);
                break;
            case ElemType::Asset:
                DrawAssetSlot(c, cs, cx, y, renderH);
                break;
            case ElemType::Variable:
            case ElemType::Text:
            default: {
                // window-color/effect propagation. Construct an effective child on the
                // stack with parent's textColor and effect overlaid when the child's are
                // sentinel. Element copy is cheap here: inline children have an empty
                // `children` vector (parser disallows nesting), so the deep-copy cost is
                // just a few string copies + one ComPtr<IDWriteTextLayout> AddRef/Release
                // pair around the draw call.
                Element effChild = c;
                if (!effChild.hasTextColor && elem.hasTextColor) {
                    effChild.hasTextColor = true;
                    effChild.textColor    = elem.textColor;
                }
                if (effChild.effect.type == EffectType::None &&
                    elem.effect.type    != EffectType::None) {
                    effChild.effect = elem.effect;
                }
                DrawTextSlot(effChild, cs, cx, y, renderH);
                break;
            }
        }
    }
    // slot.trail = 0 for inline; no manual advance needed.
}

// ─── Draw one carousel item at vertical offset y ─────────────────────────────
// Elements are laid out left → right. cachedWidth avoids per-frame measurement. renderH is
// the zone's actual height — used for badge sizing, asset y-centering, and the text
// layout's vertical extent. All vertical alignment is zone-relative; nothing here
// references global ticker_height directly, so resizing a zone via profile zone.height
// automatically re-centers all content inside it.
//
// DrawItem is a thin DISPATCHER — per-element-type rendering lives in DrawXxxSlot
// functions. The slot resolver yields a uniform flow contract; the dispatch is a flat
// switch.
//
// Viewport culling: elements whose [elemLeft, elemRight] does not intersect [clipLeft,
// clipRight] are skipped — only their cx-advance runs. Cost shape at scale: a slide with N
// elements where only K are on-screen is now O(N) trivial-pass + O(K) draw-pass instead of
// O(N) full-draw-pass. Discovery pressure: a 1500-element ticker dropped to 26fps under
// 60fps target on the realistic broadcast-density tests; 6000 elements dropped to 6fps.
// Since each element's DrawXxxSlot does brush selection, gradient creation, layout draw,
// and bitmap blit, skipping the off-screen ones recovers the bulk of the budget without
// changing layout semantics. Slot advance is `lead+inner+trail` in every type — verified:
// badge `(cx+lead)+boxW+trail`, asset `lead + inner + trail`, text `lead+inner` (trail=0),
// inline `lead+sum(child.boxW)` (trail=0). Skipping the draw and applying that advance
// keeps cx exactly where the full-draw path would leave it, so post-cull and pre-cull cx
// values match step-for-step. CULL MARGIN: a small extra is added to each side to keep
// elements with visual extent beyond their geometric box (badge gradient halos, text shadow
// blur) visible up to the clip edge. clipRight == FLT_MAX disables culling (used by
// static-mode callers where the slide fits the zone). Flex-cell cross-axis: per-element
// content height + text ascent, read from the cached layout metrics. DirectWrite computes
// these once and caches them inside the layout, so repeated GetMetrics/GetLineMetrics calls
// are cheap. Text uses real line metrics; badge/asset/inline fall back to their box height
// (and treat their bottom edge as the baseline for baseline-align).
static float CrossAxisContentH(const Element& el)
{
    if ((el.type == ElemType::Text || el.type == ElemType::Variable) && el.layout) {
        DWRITE_TEXT_METRICS tm;
        if (SUCCEEDED(el.layout->GetMetrics(&tm))) return tm.height;
    }
    return el.boxHeight;
}
static float CrossAxisAscent(const Element& el, float contentH)
{
    if ((el.type == ElemType::Text || el.type == ElemType::Variable) && el.layout) {
        DWRITE_LINE_METRICS lm[1]; UINT32 cnt = 0;
        if (SUCCEEDED(el.layout->GetLineMetrics(lm, 1, &cnt)) && cnt > 0)
            return lm[0].baseline;
    }
    return contentH;  // non-text: baseline == bottom edge
}

void DrawItem(const Slide& item, float zoneX, float y, float renderH,
              float scrollX = 0.0f,
              float clipLeft = -FLT_MAX, float clipRight = FLT_MAX,
              float interItemGap = 0.0f,
              CrossAxisAlign crossAlign = CrossAxisAlign::Center)
{
    constexpr float CULL_MARGIN = 8.0f;
    float cx        = zoneX - scrollX;
    bool  firstElem = true;
    bool  prevText  = false;

    // Cross-axis common baseline. Only needed for Baseline mode: the shared baseline is the
    // lowest centered text baseline in the slide, so every other item shifts DOWN to meet
    // it (mirrors how mixed font sizes sit on a common line). No text → align non-text
    // bottoms to the band bottom.
    float baselineB = 0.0f;
    if (crossAlign == CrossAxisAlign::Baseline) {
        bool any = false;
        for (const auto& el : item.elements) {
            if (!((el.type == ElemType::Text || el.type == ElemType::Variable) && el.layout))
                continue;
            const float ch  = CrossAxisContentH(el);
            const float rel = (renderH - ch) * 0.5f + CrossAxisAscent(el, ch);
            baselineB = any ? std::max(baselineB, rel) : rel;
            any = true;
        }
        if (!any) baselineB = renderH;
    }

    // Per-element vertical offset from the centered position. Center returns 0 (the
    // pre-Slice-2 path — bit-identical, zero metric cost). Top/Bottom flush the content to
    // the band edges; Baseline aligns text baselines to baselineB.
    auto crossDy = [&](const Element& el) -> float {
        if (crossAlign == CrossAxisAlign::Center) return 0.0f;
        const float ch          = CrossAxisContentH(el);
        const float centeredTop = (renderH - ch) * 0.5f;
        switch (crossAlign) {
            case CrossAxisAlign::Top:    return -centeredTop;
            case CrossAxisAlign::Bottom: return  centeredTop;
            case CrossAxisAlign::Baseline:
                return baselineB - (centeredTop + CrossAxisAscent(el, ch));
            default:                     return 0.0f;
        }
    };

    for (const auto& elem : item.elements) {
        // Flex-cell main-axis gap: inter-item spacing inserted before every element except
        // the first. Applied identically on the visible and culled branches below so cx
        // advances in lockstep either way. Ticker callers pass 0, so scrolling layout is
        // unaffected.
        if (!firstElem) cx += interItemGap;
        ElementSlot s = ResolveElementSlot(elem, firstElem, prevText);

        float elemLeft  = cx + s.lead;
        float elemRight = elemLeft + s.inner;
        bool  visible   = (elemRight >= clipLeft - CULL_MARGIN) &&
                          (elemLeft  <= clipRight + CULL_MARGIN);

        if (visible) {
            // Cross-axis vertical placement: shift the band-relative y per element.
            const float ey = y + crossDy(elem);
            switch (elem.type) {
                case ElemType::Badge:    DrawBadgeSlot (elem, s, cx, ey, renderH); break;
                case ElemType::Asset:    DrawAssetSlot (elem, s, cx, ey, renderH); break;
                case ElemType::Inline:   DrawInlineSlot(elem, s, cx, ey, renderH); break;
                // Space is layout-width-only: no draw, just advance. The advance matches
                // the cull-path total (lead + inner + trail) so visible and culled paths
                // agree step-for-step (E4 audit CALL 4).
                case ElemType::Space:
                    cx += s.lead + s.inner + s.trail;
                    break;
                // Variable shaped as Text-like via PostProcessVariable → layout produced is
                // indistinguishable at draw time. Falls through to DrawTextSlot; no
                // parallel DrawVariableSlot.
                case ElemType::Variable:
                case ElemType::Text:
                default:                 DrawTextSlot  (elem, s, cx, ey, renderH); break;
            }
        } else {
            // Off-screen — skip the draw and advance cx by the slot total.
            cx += s.lead + s.inner + s.trail;
        }

        prevText  = s.flowsLikeText;
        firstElem = false;
    }
}

// Flex-cell main-axis resolution. Given the content width, item count, the chrome-occlusion
// baseOffset (0 in chrome-free contexts like the editor preview), and the visible width,
// returns the slide's starting pad and the per-item gap. Shared by RenderZone (static path)
// and RenderSlideInto (editor preview) so both get identical justify/gap behavior. See the
// inline commentary at the original call site for the back-compat rationale.
struct MainAxisLayout { float leftPad; float perGap; };
MainAxisLayout ComputeMainAxisLayout(const Zone& z, float width, int n,
                                     float baseOffset, float visW)
{
    if (width <= 0.0f) return { 0.0f, 0.0f };
    MainAxisJustify j = z.mainAxisJustify;
    if (j == MainAxisJustify::Inherit) {
        j = (z.hAlign == TextAlign::Center) ? MainAxisJustify::Center
          : (z.hAlign == TextAlign::Right)  ? MainAxisJustify::End
          :                                   MainAxisJustify::Start;
    }
    const float baseGap   = std::max(0.0f, z.itemGap);
    const int   gaps      = (n > 1) ? (n - 1) : 0;
    const float mandatory = width + baseGap * gaps;
    if (visW <= 0.0f || mandatory > visW) return { baseOffset, baseGap };
    const float freeSpace = visW - mandatory;
    switch (j) {
        case MainAxisJustify::Center:
            return { baseOffset + freeSpace * 0.5f, baseGap };
        case MainAxisJustify::End:
            return { baseOffset + freeSpace, baseGap };
        case MainAxisJustify::SpaceBetween:
            return { baseOffset, baseGap + (gaps > 0 ? freeSpace / gaps : 0.0f) };
        case MainAxisJustify::SpaceEvenly: {
            const float unit = freeSpace / (n + 1);
            return { baseOffset + unit, baseGap + unit };
        }
        case MainAxisJustify::Start:
        default:
            return { baseOffset, baseGap };
    }
}

}  // namespace

// ─── Header-published per-frame entry points ─────────────────────────────────
// Where a zone is drawn: exactly its compiled rect. The compiler already left room for the
// brand and clock (they are items of the strip), so nothing is rescaled or offset here.
D2D1_RECT_F ZoneActualRect(const Zone& z)
{
    return { z.x, z.y, z.x + z.width, z.y + z.height };
}

std::vector<D2D1_RECT_F> g_zoneDrawnRects;
std::vector<D2D1_RECT_F> g_zoneVisibleRects;

// SnappedZoneRight / SnappedZoneLeft are inline in render_layout.h (header-published).

// A zone's animation values: per-role override, then the zone's own
// scroll_speed, then the global default. Overrides are keyed by role.
struct ZoneAnimation { float scrollDelay, scrollSpeed, hold, transition; };

static ZoneAnimation ResolveZoneAnimation(const Zone& z)
{
    const auto& g = g_cfg.animation;
    ZoneAnimation a{ g.scroll.delay, z.scrollSpeed > 0.0f ? z.scrollSpeed : g.scroll.speed,
                     g.carousel.hold, g.carousel.transition };
    const auto& overrides = ActiveAnimationOverrides();
    if (auto it = overrides.find(z.role); it != overrides.end()) {
        const AnimationOverride& ov = it->second;
        if (ov.scrollDelay >= 0.0f) a.scrollDelay = ov.scrollDelay;
        if (ov.scrollSpeed >  0.0f) a.scrollSpeed = ov.scrollSpeed;
        if (ov.hold        >  0.0f) a.hold        = ov.hold;
        if (ov.transition  >  0.0f) a.transition  = ov.transition;
    }
    return a;
}

// Eased progress (0..1) of a slide transition that started `t` seconds ago.
static float TransitionProgress(float t, float duration)
{
    if (t <= 0.0f) return 0.0f;
    return duration > 0.0f ? EaseInOut(std::min(t / duration, 1.0f)) : 1.0f;
}

// Advance one zone by dt. A zone plays its groups in order, and every slide of
// a group before moving on. A slide stays for the hold time; one whose content
// is wider than the zone also scrolls all the way through first, so a long
// headline is never cut off. Zones are independent of each other.
void UpdateZone(Zone& z, float dt, float zoneW)
{
    if (z.groups.empty()) return;
    const ZoneAnimation anim = ResolveZoneAnimation(z);
    const int groupCount = (int)z.groups.size();

    const auto nextGroup = [&] {
        z.groupIdx = (z.groupIdx + 1) % groupCount;
        z.itemIdx = 0;
        z.carouselAnimT = z.carouselScrollX = z.itemAnimT = z.itemHoldT = 0.0f;
    };

    // Moving to the next group.
    if (z.carouselAnimT > 0.0f) {
        z.carouselAnimT += dt;
        if (z.carouselAnimT >= anim.transition) nextGroup();
        return;
    }

    const auto& slides = z.groups[z.groupIdx].slides;
    const int slideCount = (int)slides.size();
    if (slideCount == 0) {
        if (groupCount > 1) nextGroup();   // nothing to show: skip it
        return;
    }

    // Moving to the next slide of this group.
    if (z.itemAnimT > 0.0f) {
        z.itemAnimT += dt;
        if (z.itemAnimT >= anim.transition) {
            z.itemIdx = (z.itemIdx + 1) % slideCount;
            z.itemAnimT = z.itemHoldT = z.carouselScrollX = 0.0f;
        }
        return;
    }

    z.itemHoldT += dt;
    const int    slideIdx = z.itemIdx % slideCount;
    const Slide& slide    = slides[slideIdx];
    const float  contentW = std::max(0.0f, slide.slotWidth - g_cfg.animation.loopGap);
    const bool   scrolls  = slide.mode == ItemMode::Ticker && contentW > zoneW && anim.scrollSpeed > 0.0f;

    bool ready = !scrolls;   // a scrolling slide may only leave at the end of a pass
    if (scrolls && z.itemHoldT > anim.scrollDelay) {
        z.carouselScrollX += dt * anim.scrollSpeed;
        if (z.carouselScrollX >= slide.slotWidth) {
            z.carouselScrollX -= slide.slotWidth;
            ready = true;
        }
    }

    if (!ready || z.itemHoldT < anim.hold) return;
    if (slideIdx + 1 < slideCount)  z.itemAnimT     = dt;
    else if (groupCount > 1)        z.carouselAnimT = dt;
    else if (slideCount > 1)        z.itemAnimT     = dt;   // one group: loop its slides
}

// Draw one zone within its actual rect. Pushes an axis-aligned clip so content is hard-bounded
// to the zone — items in zone A cannot bleed into zone B regardless of scroll position.
//
// Universal model: zone is a layout container; per-slide rendering is dispatched by
// Slide::mode. The zone manages timing (group cycle / item cycle), geometry, and
// clipping; it does NOT pick the render branch — `drawSlide` does that based on item.mode.
//
//   • static slide — laid out at its natural width and aligned per zone.hAlign within zw.
//                    No scroll. Draws at r.left + alignOffset(itemW).
//   • ticker slide — left-anchored at r.left; if its content overflows zw, scrolls per
//                    z.carouselScrollX with a wrap copy at scrollX - slotWidth.
//
// Leftmost-zone clip extension fires only when the active slide is a ticker — preserves the
// legacy "text scrolls under brand" effect. Static slides clip strictly to the zone rect.
// r       — the EFFECTIVE rect: anchor for tape positioning, alignment, wrap math.
//            Pushed in by occluders so wrap cadence and alignment match what the
//            user actually sees (no scrolling "under" a sidebar that masks part
//            of the zone).
// clipR   — the CLIP rect: defines where content is allowed to render visually.
//            Usually the zone's natural rect (or wider, for the legacy ticker-
//            scrolls-under-brand effect). Larger than r when there's an occluder
//            with a fade strip — content needs to render INTO the fade area so
//            the fade's alpha taper can expose it; if clipR matched r, the fade
//            would have nothing to fade and the strip would look invisible.
void RenderZone(const Zone& z, const D2D1_RECT_F& r, const D2D1_RECT_F& clipR, float brandEdgeX)
{
    if (z.groups.empty()) return;
    float zw = r.right - r.left;
    float zh = r.bottom - r.top;
    if (zw <= 0.0f || zh <= 0.0f) return;

    const CarouselGroup& curGroup  = z.groups[z.groupIdx];
    const CarouselGroup& nextGroup = z.groups[(z.groupIdx + 1) % (int)z.groups.size()];
    if (curGroup.slides.empty()) return;

    int curII  = z.itemIdx % (int)curGroup.slides.size();
    int nextII = ((int)curGroup.slides.size() > 1) ? ((curII + 1) % (int)curGroup.slides.size()) : curII;
    const Slide& curItem = curGroup.slides[curII];

    // Vertical centering — items render at a fixed itemHeight, the zone may be taller. Carousel
    // transitions translate by zh so outgoing content fully exits and incoming fully enters.
    // itemH equals the zone's actual height (zone-relative content layout); vCenter collapses
    // to 0 because the item box fills the zone, and DirectWrite paragraph-alignment-CENTER
    // handles vertical centering of text/badges within that box.
    float itemH   = z.metrics.itemHeight > 0.0f ? z.metrics.itemHeight : zh;
    float vCenter = std::max(0.0f, (zh - itemH) * 0.5f);

    const float transition = ResolveZoneAnimation(z).transition;
    float gT          = TransitionProgress(z.carouselAnimT, transition);
    float groupCurY   = r.top + vCenter - gT * zh;          // outgoing group's active item
    float groupNextY  = r.top + vCenter + (1.0f - gT) * zh; // incoming group's first item

    float iT          = TransitionProgress(z.itemAnimT, transition);
    float itemCurY    = r.top + vCenter - iT * zh;          // outgoing item (within group)
    float itemNextY   = r.top + vCenter + (1.0f - iT) * zh; // incoming item (within group)

    // When a group transition is in flight the active item moves with the group; otherwise
    // it follows the item-cycle position. Group and item cycles never run simultaneously
    // (UpdateZone returns during group-cycle), so picking one path is unambiguous.
    float activeY = (z.carouselAnimT > 0.0f) ? groupCurY : itemCurY;

    // Clip uses clipR (typically the natural rect). This lets a tape scroll
    // through a fade strip on its left edge — the fade's alpha taper masks the
    // text gradually instead of the clip cutting it off at the visible boundary.
    // Wrap timing (zw) still uses r so the cadence matches the visible width.
    bool extendClipLeft = (curItem.mode == ItemMode::Ticker) && (clipR.left <= brandEdgeX + 0.5f);
    float clipLeft      = extendClipLeft ? 0.0f : clipR.left;
    g_rt->PushAxisAlignedClip({clipLeft, clipR.top, clipR.right, clipR.bottom}, D2D1_ANTIALIAS_MODE_ALIASED);

    // Zone-local alignment runs within r. Render() already cut r at the brand and clock
    // and moved it in by the widget's gap where the zone meets one, so r is where content
    // comes to rest.
    const float visL = r.left;
    const float visW = std::max(0.0f, r.right - r.left);

    // Flex-cell main-axis resolution. Returns the slide's starting pad (chrome-occlusion
    // baseOffset + justify pack offset) AND the per-gap spacing between items.
    // mainAxisJustify==Inherit defers to the legacy hAlign so untouched zones are
    // bit-identical; with itemGap==0 and Inherit this reproduces the previous alignOffset
    // exactly. Overflow packs at visL with the mandatory gap only (overflow policy stays
    // Clip).
    auto computeMainAxis = [&](float width, int n) -> MainAxisLayout {
        return ComputeMainAxisLayout(z, width, n, /*baseOffset*/ visL - r.left, visW);
    };

    // Per-slide render dispatch. The ONLY place item.mode is consulted at render time.
    // itemH (= zone height) is passed as renderH so DrawItem sizes badges/assets and the
    // gradient-text brush against the zone's actual height — all alignment is zone-relative.
    auto drawSlide = [&](const Slide& item, float baseY, bool useScroll) {
        float itemW = std::max(0.0f, item.slotWidth - g_cfg.animation.loopGap);
        if (item.mode == ItemMode::Ticker) {
            // Ticker culling bounds: the active D2D clip rect's horizontal extent.
            // [clipLeft, clipR.right] is what the GPU will actually keep — anything
            // outside is wasted work. Both the main pass and the wrap copy share the
            // same clip, so they pass the same bounds.
            float sx = useScroll ? z.carouselScrollX : 0.0f;
            DrawItem(item, r.left, baseY, itemH, sx, clipLeft, clipR.right);
            if (sx > 0.0f && itemW > zw)
                DrawItem(item, r.left, baseY, itemH, sx - item.slotWidth, clipLeft, clipR.right);
        } else {
            // Static path also gets viewport culling: a static slide whose
            // content is wider than its visible area (e.g. an over-large
            // static slide, or a zone narrowed by an occluder) drew every
            // element regardless of visibility before. Passing the clip
            // bounds keeps the cost O(visible_elements) here too. Slides
            // whose content fits within the zone hit the trivial
            // "all-visible" path and pay nothing for the check.
            const MainAxisLayout ma = computeMainAxis(itemW, (int)item.elements.size());
            DrawItem(item, r.left + ma.leftPad, baseY, itemH, 0.0f,
                     clipLeft, clipR.right, ma.perGap, z.crossAxisAlign);
        }
    };

    // Active slide — uses the live scroll position (only meaningful for tickers).
    drawSlide(curItem, activeY, /*useScroll*/ true);

    // Item-cycle in flight: incoming item slides up from below (fresh scroll → no useScroll).
    if (z.itemAnimT > 0.0f && (int)curGroup.slides.size() > 1)
        drawSlide(curGroup.slides[nextII], itemNextY, /*useScroll*/ false);

    // Group-cycle in flight: incoming group's first item slides up from below.
    if (z.carouselAnimT > 0.0f && !nextGroup.slides.empty())
        drawSlide(nextGroup.slides[0], groupNextY, /*useScroll*/ false);

    g_rt->PopAxisAlignedClip();
}

// Chrome-free single-slide render into an arbitrary rect. Used by the content editor's live
// PREVIEW band: draws `slide` with `zone`'s typography, flex justify, and cross-axis
// alignment, but WITHOUT the main-window chrome-occlusion logic RenderZone applies
// (brand/clock gutters) — meaningless for a preview surface. Renders statically (no
// carousel scroll/animation); the caller picks which slide. Vertically centers the item
// band within rect, clips to it.
void RenderSlideInto(const Zone& z, const Slide& slide, const D2D1_RECT_F& rect)
{
    if (!g_rt) return;
    const float rw = rect.right - rect.left;
    const float rh = rect.bottom - rect.top;
    if (rw <= 0.0f || rh <= 0.0f) return;

    g_rt->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED);

    const float itemH = z.metrics.itemHeight > 0.0f ? z.metrics.itemHeight : rh;
    const float itemW = std::max(0.0f, slide.slotWidth - g_cfg.animation.loopGap);
    const int   n     = (int)slide.elements.size();
    const float gap   = std::max(0.0f, z.itemGap);
    const float contentW = itemW + gap * (n > 1 ? (float)(n - 1) : 0.0f);

    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top  + rect.bottom) * 0.5f;

    // Center the slide's natural box on the cell. The text layouts paragraph-
    // center within the zone's (possibly tall) itemH box, so placing the box top
    // at cy - itemH/2 lands the glyph centerline exactly on cy — independent of
    // how tall the baked box is (this is the bug the old max(0,...) clamp caused:
    // a tall itemH pushed glyphs far below the small preview cell).
    const float drawX = cx - contentW * 0.5f;
    const float baseY = cy - itemH * 0.5f;

    // Fit-to-width: scale the whole slide down (never up) so wide cell content
    // fits the preview, scaled about the cell center. Culling disabled (clip rect
    // bounds the paint) since DrawItem's cull math is in pre-transform space.
    const float scale = (contentW > rw && contentW > 1.0f) ? (rw / contentW) : 1.0f;
    D2D1_MATRIX_3X2_F oldT; g_rt->GetTransform(&oldT);
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, { cx, cy }) * oldT);
    DrawItem(slide, drawX, baseY, itemH, 0.0f, -FLT_MAX, FLT_MAX, gap, z.crossAxisAlign);
    g_rt->SetTransform(oldT);

    g_rt->PopAxisAlignedClip();
}
