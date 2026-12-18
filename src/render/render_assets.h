// ────────────────────────────────────────────────────────────────────────────
// Glazeline — Asset image loader (format-agnostic) + SVG rasterizer stack.
//
// Three responsibilities, one cluster:
//   1. Format detection + decode pipeline (IsSvgBasename, LoadRasterImage, RasterizeSvg,
//      EnsureAssetLoaded). Both the worker thread (hot-reload) and the render thread
//      (initial brand / asset load) reach into this surface — the rasterizer is shared, the
//      format dispatch is shared.
//   2. SVG rasterizer device stack (D3D11 + D2D 1.1 multi-threaded factory). Init/Shutdown
//      bracket the lifetime; RasterizeSvg is the only consumer. Device-stack globals
//      (g_factory1 / g_d3d11 / g_d2dDev / g_d2dCtx5 + g_svgMu) live in an anonymous
//      namespace inside render_assets.cpp — implementation detail, not header surface.
//   3. Cache-key computation (ComputeAssetKey). Used by PostProcessGroups to stamp
//      Element::assetCacheKey + by EnsureAssetLoaded for its idempotency guard. One source
//      of truth for the (basename, w, h) → key mapping.
//
// Asset cache state itself (g_wicCache / g_assetBitmaps / g_assetMu / g_assetsImageDir) is
// declared extern below — DEFINITIONS stay in main.cpp because the render-path lazy-upload
// site at main.cpp's DrawAssetElement and Cleanup's bulk release both reach into the maps
// directly.
//
// PreprocessSvgForD2D + ParseSvgViewBox + SVG_RASTER_PX are file-local in the .cpp — only
// RasterizeSvg calls them.
//
// lifted from main.cpp:
//   • IsSvgBasename                       (formerly :2616–2621)
//   • ComputeAssetKey                     (formerly :2629–2632)
//   • SVG_RASTER_PX                       (formerly :2641, now file-local)
//   • LoadRasterImage                     (formerly :2644–2665)
//   • PreprocessSvgForD2D                 (formerly :2692–2848, file-local)
//   • ParseSvgViewBox                     (formerly :2853–2868, file-local)
//   • RasterizeSvg                        (formerly :2886–2990)
//   • InitSvgRasterizer                   (formerly :2997–3027)
//   • EnsureAssetLoaded                   (formerly :3034–3057)
//   • SVG rasterizer device stack + g_svgMu                             (formerly :825–829,
//     now file-local)
// ShutdownSvgRasterizer is new — replaces the 4-symbol release chain `SR(g_d2dCtx5);
// SR(g_d2dDev); SR(g_factory1); SR(g_d3d11);` that previously lived in main.cpp's Cleanup.
// One exported helper so the device-stack globals can stay anonymous-namespace-local (the
// 9b ResetShapeStats precedent).
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <windows.h>
#include <d2d1.h>
#include <wincodec.h>
#include <map>
#include <mutex>
#include <string>

// ─── SVG rasterizer lifecycle ─────────────────────────────────────────────
// One-time setup of the shared D2D 1.1 device context used to convert .svg
// files into PBGRA WIC bitmaps. Multi-threaded D2D factory means both the
// render thread (initial brand / asset load in InitD2D) and the worker
// thread (hot reload) can call RasterizeSvg without per-thread devices.
// WARP fallback keeps SVG working on machines without a usable D3D11 GPU
// driver. On failure the internal device-stack stays null and RasterizeSvg
// becomes a no-op — SVG assets then fall through to the empty-spacer path
// without breaking layout.
void InitSvgRasterizer();

// Release the SVG rasterizer device stack in dependency order
// (context → device → factory → D3D). Called from main.cpp's Cleanup
// after the asset-cache release and before the master g_factory release,
// matching the original line-by-line teardown order.
void ShutdownSvgRasterizer();

// ─── Format detection ─────────────────────────────────────────────────────
// Extension test. Adding a new raster decoder later (.jpg, .webp) means
// only extending this routing + the dispatch in EnsureAssetLoaded — the
// rest of the pipeline (cache, GPU upload, render) stays identical.
bool IsSvgBasename(const std::wstring& s);

// ─── Cache key generator ──────────────────────────────────────────────────
// Both raster and vector cache by basename — one decoded / rasterized
// bitmap per asset, scaled to whatever slot dimensions the render thread
// asks for via DrawBitmap. SVG rasterization happens once at a fixed
// reference resolution rather than per-target-size; D2D's SVG renderer
// fails to produce visible output at extreme size ratios (e.g. 28px target
// / 512 viewBox), so always rendering into a comfortable bitmap size is
// more reliable than chasing pixel-perfect sizing.
std::wstring ComputeAssetKey(const std::wstring& basename, float width, float height);

// ─── Raster (.png) decoder ────────────────────────────────────────────────
// Decode a raster file into a PBGRA WIC bitmap. Caller owns the returned
// ref. Used both for asset elements (via EnsureAssetLoaded) and the brand
// bitmap path in InitD2D (raster fall-through when the configured brand
// image isn't an .svg).
IWICBitmapSource* LoadRasterImage(const wchar_t* fullPath, IWICImagingFactory* factory);

// ─── SVG rasterizer ───────────────────────────────────────────────────────
// Rasterize an .svg file via the shared D2D 1.1 device context (serialized
// internally by the rasterizer mutex). Caller owns the returned ref. Output
// is a CPU-side PBGRA WIC bitmap created via the supplied wicFactory so the
// bitmap is apartment-affined to the calling thread; the render-thread
// upload (CreateBitmapFromWicBitmap → ID2D1Bitmap) is identical to the
// raster path with no SVG awareness in the render code.
//
// Aspect-correct: output bitmap dimensions inherit the SVG's viewBox
// aspect ratio and fit within (width × height) when both positive;
// otherwise the internal SVG_RASTER_PX bound is used as the bounding box.
IWICBitmapSource* RasterizeSvg(const wchar_t* fullPath, float width, float height,
                               IWICImagingFactory* wicFactory);

// ─── Format-agnostic asset loader ─────────────────────────────────────────
// Detects format by extension, dispatches to the raster or SVG path, and
// inserts the resulting WIC bitmap into the shared asset cache (g_wicCache)
// under a key computed by ComputeAssetKey. Idempotent and thread-safe.
// Missing files / decode failures silently no-op; the render path treats
// absence as a spacer so the tape's slotWidth stays preserved.
void EnsureAssetLoaded(const std::wstring& basename, float width, float height,
                       IWICImagingFactory* wicFactory);

// ─── Asset cache state (definitions in main.cpp) ──────────────────────────
// Two-tier cache, format-agnostic:
//   • g_wicCache     — CPU-side WIC bitmap (decoded PNG, or rasterized SVG). Written by
//     EnsureAssetLoaded on whichever thread first sees the asset (worker for hot-reload,
//     render for initial brand / asset load). Read by both EnsureAssetLoaded (idempotency
//     check) and the render path's lazy GPU upload. Mutex-guarded.
//   • g_assetBitmaps — GPU-side D2D bitmap, lazily created on the render thread the first
//     frame an asset is drawn. Pure render-thread state — no lock needed for lookup, only
//     for the WIC source lookup before upload.
//   • g_assetMu      — Protects both maps for cross-thread access.
//   • g_assetsImageDir — Absolute path with trailing slash; resolved at startup in InitD2D.
//     Read by Asset_ResolvePath.
//
// Cache survives content reloads; entries persist for the lifetime of the app.
extern std::mutex                                g_assetMu;
extern std::map<std::wstring, IWICBitmapSource*> g_wicCache;
// g_assetBitmaps moved to RenderContext::assetBitmaps (see render_d2d.h). Lookups route
// through Render_LookupAssetBitmap below which queries g_renderActive and re-uploads lazily
// on miss. The WIC source map above remains device-INDEPENDENT and shared.
extern std::wstring                              g_assetsImageDir;

// Full path of an asset by file name: assets/images first, then the bundled
// icon set in assets/icons. Empty when neither has it.
std::wstring Asset_ResolvePath(const std::wstring& basename);

// True when `path` is the file that `basename` resolves to.
bool Asset_IsSameFile(const std::wstring& basename, const std::wstring& path);

// lookup the D2D bitmap for `key` in the ACTIVE render context's asset cache. On miss,
// attempts a lazy re-upload from g_wicCache against the active context's RT and inserts the
// new bitmap into the active context's cache. Returns the bitmap or null when neither cache
// has the key (or the GPU upload failed).
//
// Single read entry point for every consumer that previously called
// `g_assetBitmaps.find(key)`. The lazy-upload-on-miss behavior makes peer contexts (the
// popup's and picker's RenderContexts) "just work" — first frame uploads, subsequent frames
// hit the per-context cache.
ID2D1Bitmap* Render_LookupAssetBitmap(const std::wstring& key);
