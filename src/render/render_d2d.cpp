// ────────────────────────────────────────────────────────────────────────────
// Glazeline — D2D / DirectWrite / WIC handle storage + RebuildBgBrushes + ToDWriteAlign
// (implementation).
//
// See render_d2d.h for the public surface and the cluster's rationale. This TU owns:
//   • Storage for every D2D / DirectWrite / WIC handle the renderer holds.
//   • The two profile-sized background gradient brushes' rebuild routine.
//   • The TextAlign → DWRITE_TEXT_ALIGNMENT adapter (audit-pattern catch: only InitD2D uses
//     it; moves with the cluster).
//
// Shape A: InitD2D / Cleanup BODIES stay in main.cpp — they touch config / content / worker
// state that belongs to / future slices. This TU only owns the definition-site for the D2D
// state those bodies operate on. main.cpp reaches every symbol below through the header.
//
// Verbatim lift from main.cpp:
//   RebuildBgBrushes              (formerly :953-966)
//   ToDWriteAlign                 (formerly :354-361)
//   D2D / DirectWrite / WIC handle definitions (scattered :566-630)
// No algorithm change, no signature change. Verification: 10/10 byte-identical profile
// dumps vs build/dump_pre_phase29 + cache-size forensic post-5-profile-cycle.
// ────────────────────────────────────────────────────────────────────────────

#include "render_d2d.h"

#include "render_brushes.h"   // InvalidateGradBrushCache + MakeGradBrush for RebuildBgBrushes
#include "../app_config.h"    // g_cfg (chrome lookup in RebuildChromeBrushes)

// active-profile index for chrome lookup in RebuildChromeBrushes. Defined in main.cpp;
// declared extern here rather than going through editor_input.h to avoid pulling editor
// surface into the render-handle TU.
extern int g_activeProfileIdx;

// ─── ColorSpec sources owned by main.cpp ──────────────────────────────────
// g_colBg / g_clockBg are content-domain (loaded from colors.json by
// LoadColors). They live in main.cpp with the other ColorSpec globals
// (g_brandBg / g_brandText / g_clockText / g_colText) — splitting just
// these two out would break the colors.json ownership grouping. Externed
// in here so RebuildBgBrushes can read them. Audit-noted alternative:
// move all six ColorSpec globals into a future content / colors TU; not
// in 9d's scope.
extern ColorSpec g_colBg;
extern ColorSpec g_clockBg;

// ─── Window height owned by main.cpp ──────────────────────────────────────
// Already non-static and externed via editor_viewport.h. Re-declared here
// at TU scope (rather than #including editor_viewport.h, which would drag
// in the entire editor shell surface — wrong dependency direction for a
// pure-D2D plumbing TU). Multiple extern decls of one symbol are legal.
extern float g_windowHeight;

// ─── D2D / DirectWrite / WIC handles ──────────────────────────────────────
// Storage for everything the render path holds long-term. Init in InitD2D
// (main.cpp), release in Cleanup (main.cpp). Initialized to nullptr so the
// pre-InitD2D state is safe to query (RebuildBgBrushes early-outs on null
// g_rt, the editor TUs guard reads with `if (g_rt)`).
ID2D1Factory*           g_factory      = nullptr;
ID2D1RenderTarget*      g_rt           = nullptr;
ID2D1HwndRenderTarget*  g_rtHwnd       = nullptr;
IDWriteFactory*         g_dw           = nullptr;
IDWriteFontCollection1* g_fontColl       = nullptr;
IDWriteFontCollection1* g_fontCollEditor = nullptr;
// System (machine-installed) font collection. Populated once at InitD2D via
// IDWriteFactory::GetSystemFontCollection. Read-only after init. Consumed by
// ComputeAllZoneMetrics to resolve per-zone ZoneConfig::fontFamily against
// FindFamilyName — a HIT builds the per-zone text format against THIS
// collection (so the OS-installed font shapes content); a MISS triggers a
// controlled fall back to (Geist, g_fontColl). Null-tolerated: if the
// system call fails the per-zone path treats every fontFamily as a miss
// (everything falls back to Geist, no Segoe substitution).
IDWriteFontCollection*  g_sysColl        = nullptr;
IWICImagingFactory*     g_wic            = nullptr;  // optional — null tolerated, no PNG decode
ID2D1Bitmap*            g_brandBitmap  = nullptr;  // optional brand logo (assets/images/logo.{png,svg})

ID2D1SolidColorBrush*   g_wBrush       = nullptr;  // white, never changes
ID2D1SolidColorBrush*   g_dynBrush     = nullptr;  // reused with SetColor

// ─── RenderContext active-pointer state ────────────────────
// Contract + nesting + ownership rules: see render_d2d.h above.
RenderContext  g_renderMain;
RenderContext* g_renderActive = &g_renderMain;

void SetActiveRenderContext(RenderContext& ctx) {
    g_renderActive = &ctx;
    g_rt           = ctx.rtBase;
    g_rtHwnd       = ctx.rtHwnd;
    g_dynBrush     = ctx.dynBrush;
}

// per-context asset cache release. Idempotent; iterates and releases every D2D bitmap in
// the context's map, then clears it. Safe on a zero-initialized RenderContext (map is empty
// → no-op loop).
void ReleaseAssetBitmapsFor(RenderContext& ctx) {
    for (auto& kv : ctx.assetBitmaps) {
        if (kv.second) kv.second->Release();
    }
    ctx.assetBitmaps.clear();
}

ID2D1LinearGradientBrush* g_bgBrush          = nullptr;
ID2D1LinearGradientBrush* g_clockBgBrush     = nullptr;
ID2D1LinearGradientBrush* g_brandShadow      = nullptr;
ID2D1LinearGradientBrush* g_clockFade        = nullptr;
ID2D1Layer*               g_clockFadeLayer   = nullptr;

IDWriteTextFormat* g_fmtBrand            = nullptr;
IDWriteTextFormat* g_fmtBadge            = nullptr;
IDWriteTextFormat* g_fmtClock            = nullptr;
IDWriteTextFormat* g_fmtCarousel         = nullptr;
IDWriteTextFormat* g_fmtDebug            = nullptr;
IDWriteTextFormat* g_fmtInspectorHead    = nullptr;
IDWriteTextFormat* g_fmtInspectorVal     = nullptr;
IDWriteTextFormat* g_fmtGlyphCenter      = nullptr;
IDWriteTextFormat* g_fmtPillCenter       = nullptr;
IDWriteTextFormat* g_fmtModalTitle       = nullptr;  // modal title (Bold 13pt)
IDWriteTextFormat* g_fmtInspectorHeader  = nullptr;  // Design-system foundation slice — SemiBold 11 (uppercase + letterspacing at draw)
IDWriteTextFormat* g_fmtInspectorLabel   = nullptr;  // Regular 13
IDWriteTextFormat* g_fmtInspectorValue   = nullptr;  // Medium 13
IDWriteTextFormat* g_fmtInspectorCaption = nullptr;  // Medium 11
IDWriteTextFormat* g_fmtInspectorPrefix  = nullptr;  // ExtraBold 13 — in-field prefix labels
IDWriteTextFormat* g_fmtGridSectionHeader= nullptr;  // Bold 28 "R×C" header
IDWriteTextFormat* g_fmtHexMono          = nullptr;  // Geist Mono SemiBold 13 (N=2: picker hex field + gradient-stop list hex column)
IDWriteTextFormat* g_fmtContentPanelBody = nullptr;
IDWriteTypography* g_typoTnum            = nullptr;  // Tabular-figures (OpenType "tnum") — applied at layout level to numeric value draws

// Per-context migration g_textBrushCache retired; lives now as
// RenderContext::textBrushCache, populated by GetCachedSolidBrush and released by
// ReleaseBrushCachesFor.

// ─── Profile-switch / startup background brush rebuild ────────────────────
// Profile switch / startup: bg + clock brushes are sized to the active
// profile's window height. Also drops the gradient brush cache — old
// entries reference rects from the previous profile's zone geometry and
// would otherwise linger unused. The cache repopulates from scratch on
// the next render frame.
void RebuildBgBrushes()
{
    if (g_bgBrush)      { g_bgBrush->Release();      g_bgBrush      = nullptr; }
    if (g_clockBgBrush) { g_clockBgBrush->Release(); g_clockBgBrush = nullptr; }
    InvalidateGradBrushCache();
    if (!g_rt || g_windowHeight <= 0.0f) return;
    g_bgBrush      = MakeGradBrush(g_colBg,   {0.0f, 0.0f, 1.0f, g_windowHeight});
    g_clockBgBrush = MakeGradBrush(g_clockBg, {0.0f, 0.0f, 1.0f, g_windowHeight});
}

// rebuild g_brandShadow + g_clockFade against the active profile's chrome drop-shadow /
// fade parameters (when chrome.present AND the per-region *_explicit flag is set), falling
// back to canonical g_cfg.layout.brand.shadowWidth / g_cfg.layout.clock.fadeWidth + the
// canonical brand-shadow alpha constant (BRAND_SHADOW_A defined in main.cpp).
//
// Endpoint geometry is fungible — the render path resets startPoint/endPoint every frame
// (main.cpp brand shadow paint site), so we only need correct gradient STOPS at brush-build
// time. The width parameter does determine the second endpoint's initial X, but that's a
// placeholder; only the alpha stops + the relative endpoint spacing matter at build time.
//
// Brushes recreated rather than mutated because ID2D1LinearGradientBrush's gradient stops
// aren't mutable on an existing brush (Direct2D contract). Same shape as RebuildBgBrushes's
// bg/clockBg recreation.
//
// Wired into the same call sites as RebuildBgBrushes: InitD2D (initial build),
// profile-switch (chrome params change), WM_SIZE (geometry might not change but consistency
// keeps the brushes fresh).
void RebuildChromeBrushes()
{
    if (g_brandShadow) { g_brandShadow->Release(); g_brandShadow = nullptr; }
    if (g_clockFade)   { g_clockFade->Release();   g_clockFade   = nullptr; }
    if (!g_rt) return;

    // Resolve per-profile chrome shadow/fade params; defaults from g_cfg.
    float shadowWidth = ActiveBrandChrome().shadowWidth;
    float shadowAlpha = 0.95f;   // BRAND_SHADOW_A in main.cpp; mirrored to keep
                                  // the constant near its sole consumer (the
                                  // shadow paint site). Not promoted to a
                                  // header to avoid a one-constant include.
    float fadeWidth   = ActiveClockChrome().fadeWidth;
    if (g_activeProfileIdx >= 0 && g_activeProfileIdx < (int)g_cfg.profiles.size()) {
        const auto& p = g_cfg.profiles[g_activeProfileIdx];
        if (p.chrome.present) {
            if (p.chrome.brand.dropShadow_explicit) {
                if (p.chrome.brand.dropShadow_width > 0.0f) shadowWidth = p.chrome.brand.dropShadow_width;
                if (p.chrome.brand.dropShadow_alpha > 0.0f) shadowAlpha = p.chrome.brand.dropShadow_alpha;
            }
            if (p.chrome.clock.clockFade_explicit && p.chrome.clock.clockFade_width > 0.0f) {
                fadeWidth = p.chrome.clock.clockFade_width;
            }
        }
    }

    g_brandShadow = MakeAlphaRampBrush(
        {0.0f,        0.0f},
        {shadowWidth, 0.0f},
        {0.0f, 0.0f, 0.0f, shadowAlpha},
        {0.0f, 0.0f, 0.0f, 0.0f});
    g_clockFade = MakeAlphaRampBrush(
        {0.0f,      0.0f},
        {fadeWidth, 0.0f},
        {1.0f, 1.0f, 1.0f, 1.0f},
        {1.0f, 1.0f, 1.0f, 0.0f});
}

// ─── TextAlign → DWRITE_TEXT_ALIGNMENT adapter ────────────────────────────
DWRITE_TEXT_ALIGNMENT ToDWriteAlign(TextAlign a)
{
    switch (a) {
        case TextAlign::Left:  return DWRITE_TEXT_ALIGNMENT_LEADING;
        case TextAlign::Right: return DWRITE_TEXT_ALIGNMENT_TRAILING;
        default:               return DWRITE_TEXT_ALIGNMENT_CENTER;
    }
}
