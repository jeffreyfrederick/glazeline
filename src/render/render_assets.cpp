// ────────────────────────────────────────────────────────────────────────────
// Glazeline — Asset image loader (format-agnostic) + SVG rasterizer (implementation).
//
// See render_assets.h for the public surface and the cluster's rationale. This TU owns:
//   • The SVG rasterizer device stack (g_factory1 / g_d3d11 / g_d2dDev / g_d2dCtx5) + the
//     serializing mutex (g_svgMu), file-local in the anonymous namespace.
//   • The SVG_RASTER_PX reference bound, file-local.
//   • PreprocessSvgForD2D + ParseSvgViewBox, file-local — only RasterizeSvg calls them.
//   • The seven exported helpers: InitSvgRasterizer / ShutdownSvgRasterizer / IsSvgBasename
//     / ComputeAssetKey / LoadRasterImage / RasterizeSvg / EnsureAssetLoaded.
//
// Verbatim lift from main.cpp. No algorithm change, no signature change — only the move.
// The single net-new symbol is ShutdownSvgRasterizer, which collapses Cleanup's 4-symbol
// release chain (formerly `SR(g_d2dCtx5); SR(g_d2dDev); SR(g_factory1); SR(g_d3d11);`) into
// one exported call so the device-stack globals can stay anonymous-namespace-local. Same
// release order, same per-object nullification — semantically identical.
//
// Verification: 10/10 byte-identical profile dumps + Sidebar+Ticker runtime / editor
// screenshots vs baseline (brand chip rasterized via this TU's RasterizeSvg + scrolling
// vehicle row PNGs decoded via this TU's LoadRasterImage, lazy-uploaded to GPU via the
// render path's existing g_assetBitmaps cache).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "render_assets.h"
#include "../markup/markup_compile.h"   // ContentProblem_NoteMissingImage
#include "render_d2d.h"   // g_renderActive + RenderContext::assetBitmaps

#include <windows.h>
#include <d2d1.h>
#include <d2d1_1.h>
#include <d2d1_3.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <utility>

namespace {

// ─── SVG rasterizer device stack ──────────────────────────────────────────
// Multi-threaded D2D 1.1 factory means both the render thread (initial
// brand / asset load) and the worker thread (hot reload) call RasterizeSvg
// against the same device context; g_svgMu serializes the CreateSvgDocument
// → BeginDraw → DrawSvgDocument → EndDraw → Map sequence so two callers
// never interleave. The render thread's HwndRenderTarget (in main.cpp)
// remains 1.0 / single-threaded — no change there.
ID2D1Factory1*       g_factory1  = nullptr;  // multi-threaded — protects child resources
ID3D11Device*        g_d3d11     = nullptr;
ID2D1Device*         g_d2dDev    = nullptr;
ID2D1DeviceContext5* g_d2dCtx5   = nullptr;
std::mutex           g_svgMu;

// Reference rasterization size for SVG. Chosen to give D2D enough pixels for clean
// downscales to typical display sizes (brand panel ~50×40, asset slots ~32px) — at
// 4 bytes/pixel a 1024-pixel bitmap is 4 MB, so a few dozen cached SVGs stay well
// inside ~100 MB. Aspect ratio is preserved by the SVG itself via preserveAspectRatio
// (default "meet" letterboxes); the bitmap is square so any source aspect can be
// cached uniformly. 256 was the prior value, but its 4–5× downscale to brand-sized
// targets read as soft/aliased; 1024 cuts that to ~1× and makes the result crisp.
constexpr float SVG_RASTER_PX = 1024.0f;

// Pre-process an SVG into a form D2D's renderer can actually handle. Two transformations:
//
//   1. Inline CSS classes. D2D ignores <style> blocks and the class attribute entirely
//      (only direct attributes and inline style="..." are honored). SVGs from modern
//      editors (Inkscape "Optimised SVG", Illustrator, Figma) very commonly emit
//      .cls-N { fill:url(#g); } rules with class="cls-N" on each path — D2D drops all
//      of that, every path falls back to default black fill, the whole logo renders
//      as a black silhouette. We parse each .name { decls } rule out of the <style>
//      block and rewrite class="X Y" → style="<X-decls>;<Y-decls>". The <style> block
//      itself is then stripped so D2D's parser doesn't see anything it'll skip.
//
//   2. Inline xlink:href on <linearGradient>/<radialGradient>. D2D supports xlink:href
//      only on <use>, so detailed logos that inherit gradient stops from another
//      gradient (a relief effect that is common in logos) would
//      render with empty stops. We rewrite each self-closing inheriting gradient as a
//      paired form with the parent's stops inlined and xlink:href stripped. The pass
//      iterates so chains (X→Y→Z) resolve transitively, bounded to 8 iterations.
//
// Both passes are regex-based — NOT a real XML/CSS parser. Handles the well-formed
// output of mainstream editors; fed pathological inputs (CDATA, exotic comments,
// attribute values containing `/` or `>`, deeply nested CSS rules) it preserves the
// original bytes and lets D2D do whatever it would have done anyway.
//
// R"_(...)_" delimiter (not the bare R"(...)") because the regexes contain `)"`
// sequences inside character classes, which would otherwise terminate the literal.
std::string PreprocessSvgForD2D(const std::string& src)
{
    try {
        std::string current = src;

        // ── Step 1: inline CSS classes ───────────────────────────────────────
        const std::regex styleBlock(R"_(<style\b[^>]*>([\s\S]*?)</style>)_");
        const std::regex cssRule   (R"_(\.([A-Za-z_][\w-]*)\s*\{([^}]*)\})_");
        const std::regex classAttr (R"_(\bclass\s*=\s*"([^"]+)")_");

        std::map<std::string, std::string> classToDecls;
        for (auto sb = std::sregex_iterator(current.begin(), current.end(), styleBlock);
             sb != std::sregex_iterator(); ++sb)
        {
            std::string body = (*sb)[1].str();
            for (auto cr = std::sregex_iterator(body.begin(), body.end(), cssRule);
                 cr != std::sregex_iterator(); ++cr)
            {
                // Normalize whitespace in the declaration so D2D's CSS parser sees
                // a single-line "fill: url(#X); stroke: #fff" form regardless of the
                // editor's indentation style.
                std::string raw = (*cr)[2].str();
                std::string norm;
                norm.reserve(raw.size());
                bool prevSpace = true;
                for (char c : raw) {
                    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                    if (c == ' ') {
                        if (!prevSpace && !norm.empty()) norm += ' ';
                        prevSpace = true;
                    } else {
                        norm += c;
                        prevSpace = false;
                    }
                }
                while (!norm.empty() && norm.back() == ' ') norm.pop_back();
                if (!norm.empty() && norm.back() != ';') norm += ';';
                classToDecls[(*cr)[1].str()] = norm;
            }
        }

        if (!classToDecls.empty()) {
            // Replace each class="..." with the inlined style. Multi-class supported
            // (class="a b" → declarations of a then b, in source order).
            std::string next;
            next.reserve(current.size() + classToDecls.size() * 64);
            size_t lastPos = 0;
            for (auto it = std::sregex_iterator(current.begin(), current.end(), classAttr);
                 it != std::sregex_iterator(); ++it)
            {
                const std::smatch& m = *it;
                size_t pos = (size_t)m.position();
                next.append(current, lastPos, pos - lastPos);

                std::string names = m[1].str();
                std::string inlined;
                size_t start = 0;
                while (start <= names.size()) {
                    size_t end = names.find_first_of(" \t", start);
                    if (end == std::string::npos) end = names.size();
                    if (end > start) {
                        auto cs = classToDecls.find(names.substr(start, end - start));
                        if (cs != classToDecls.end()) inlined += cs->second;
                    }
                    start = end + 1;
                }

                if (!inlined.empty()) {
                    next += "style=\"";
                    next += inlined;
                    next += "\"";
                } else {
                    next += m.str();  // unknown class — keep the attribute as-is
                }
                lastPos = pos + m.length();
            }
            next.append(current, lastPos, current.size() - lastPos);
            current = std::move(next);

            // Strip <style> blocks so D2D's parser has nothing to skip.
            current = std::regex_replace(current, styleBlock, std::string());
        }

        // ── Step 2: inline xlink:href on gradient inheritance ────────────────
        // [^/>] in the open tag's attr region prevents the paired pattern from
        // accidentally matching self-closing forms whose closing </gradient> tag
        // happens to appear later in the file.
        const std::regex paired   (R"_(<(linearGradient|radialGradient)\b([^/>]*?)>([\s\S]*?)</\1>)_");
        const std::regex selfClose(R"_(<(linearGradient|radialGradient)\b([^/>]*?)xlink:href\s*=\s*"#([^"]+)"([^/>]*?)/>)_");
        const std::regex idAttr   (R"_(\bid\s*=\s*"([^"]+)")_");

        for (int iter = 0; iter < 8; ++iter) {
            std::map<std::string, std::string> idToStops;
            for (auto it = std::sregex_iterator(current.begin(), current.end(), paired);
                 it != std::sregex_iterator(); ++it)
            {
                std::string attrs = (*it)[2].str();
                std::smatch im;
                if (std::regex_search(attrs, im, idAttr))
                    idToStops[im[1].str()] = (*it)[3].str();
            }
            if (idToStops.empty()) break;

            std::string next;
            next.reserve(current.size());
            size_t lastPos = 0;
            bool changed = false;
            for (auto it = std::sregex_iterator(current.begin(), current.end(), selfClose);
                 it != std::sregex_iterator(); ++it)
            {
                const std::smatch& m = *it;
                size_t pos = (size_t)m.position();
                next.append(current, lastPos, pos - lastPos);

                auto ref = idToStops.find(m[3].str());
                if (ref != idToStops.end()) {
                    next += "<"; next += m[1].str();
                    next += m[2].str(); next += m[4].str();
                    next += ">";        next += ref->second;
                    next += "</";       next += m[1].str(); next += ">";
                    changed = true;
                } else {
                    next += m.str();
                }
                lastPos = pos + m.length();
            }
            next.append(current, lastPos, current.size() - lastPos);

            if (!changed) break;
            current = std::move(next);
        }

        // ── Step 3: strip width/height from the <svg> root ────────────────────
        // D2D's CreateSvgDocument treats the SVG's intrinsic width/height attributes as the
        // viewport — overriding both the size hint we pass at creation AND any subsequent
        // SetViewportSize call. With those attrs in place, an SVG declaring <svg
        // width="512" height="512"> renders at 1:1 into our raster bitmap, and anything
        // past the bitmap edge gets clipped (visible right/bottom cutoff). Stripping the
        // attributes leaves only viewBox, which is what the renderer needs to map content
        // into whatever viewport size we then specify.
        //
        // the boundary in front of "width|height" is `\s+` (require explicit whitespace),
        // NOT `\b` (any word boundary). With `\b`, the pattern matches `width="2"` inside
        // `stroke-width="2"` (the `-`→`w` transition is a word boundary), corrupting
        // Lucide-format SVGs which root-anchor `stroke-width` on the <svg> element.
        // Whitespace-anchoring is also more semantically correct for "strip width/height as
        // standalone attributes" — attributes are always whitespace-separated in
        // well-formed SVG, never adjacent to another attribute's name.
        const std::regex svgOpen(R"_(<svg\b([^>]*)>)_");
        std::smatch som;
        if (std::regex_search(current, som, svgOpen)) {
            std::string attrs = som[1].str();
            attrs = std::regex_replace(attrs,
                std::regex(R"_(\s+(?:width|height)\s*=\s*"[^"]*")_"),
                std::string());
            current = current.substr(0, (size_t)som.position())
                    + "<svg" + attrs + ">"
                    + current.substr((size_t)som.position() + som.length());
        }

        // ── Step 4: Lucide currentColor → #FFFFFF ─────────────────────────────
        // Lucide ships every icon with stroke="currentColor" (and sometimes
        // fill="currentColor") so a host stylesheet can theme them. D2D's SVG renderer
        // treats unresolved currentColor as opaque black — invisible against the dark
        // editor chrome. Substitute to white once at preprocess time; chrome state theming
        // (active / idle / hover / placeholder-dim) happens at draw time via DrawBitmap's
        // opacity parameter.
        //
        // Plain find/replace is safer than regex here — "currentColor" is a CSS-spec
        // keyword with no escape sequences, and a literal substitution catches it inside
        // attribute values AND inside the style="..." strings that Step 1 inlined from
        // <style> CSS rules.
        {
            const std::string from = "currentColor";
            const std::string to   = "#FFFFFF";
            size_t pos = 0;
            while ((pos = current.find(from, pos)) != std::string::npos) {
                current.replace(pos, from.size(), to);
                pos += to.size();
            }
        }

        return current;
    } catch (const std::regex_error&) {
        return src;  // never expected; the patterns are static and valid
    }
}

// Pull the viewBox dimensions out of an SVG document by string scan. Returns (vbW, vbH);
// (1, 1) when no viewBox is found, so callers fall back cleanly to "treat as square."
// Cheap on small SVG headers — we only call this once per cached basename.
std::pair<float, float> ParseSvgViewBox(const std::string& svgBytes)
{
    auto pos = svgBytes.find("viewBox");
    if (pos == std::string::npos) return {1.0f, 1.0f};
    auto eq = svgBytes.find('=', pos);
    if (eq == std::string::npos) return {1.0f, 1.0f};
    auto q1 = svgBytes.find_first_of("\"'", eq);
    if (q1 == std::string::npos) return {1.0f, 1.0f};
    auto q2 = svgBytes.find(svgBytes[q1], q1 + 1);
    if (q2 == std::string::npos) return {1.0f, 1.0f};
    std::string content = svgBytes.substr(q1 + 1, q2 - q1 - 1);
    float minX = 0.0f, minY = 0.0f, w = 0.0f, h = 0.0f;
    int n = std::sscanf(content.c_str(), "%f %f %f %f", &minX, &minY, &w, &h);
    if (n != 4 || w <= 0.0f || h <= 0.0f) return {1.0f, 1.0f};
    return {w, h};
}

} // namespace

// ─── Format detection ─────────────────────────────────────────────────────
bool IsSvgBasename(const std::wstring& s)
{
    if (s.size() < 4) return false;
    auto lc = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? wchar_t(c + (L'a' - L'A')) : c; };
    return s[s.size()-4] == L'.' && lc(s[s.size()-3]) == L's' && lc(s[s.size()-2]) == L'v' && lc(s[s.size()-1]) == L'g';
}

// ─── Cache key generator ──────────────────────────────────────────────────
std::wstring ComputeAssetKey(const std::wstring& basename, float /*width*/, float /*height*/)
{
    return basename;
}

// ─── Raster (.png) decoder ────────────────────────────────────────────────
IWICBitmapSource* LoadRasterImage(const wchar_t* fullPath, IWICImagingFactory* factory)
{
    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(factory->CreateDecoderFromFilename(fullPath, nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnLoad, &dec)) || !dec)
        return nullptr;

    IWICFormatConverter* conv = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
        if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv) {
            if (FAILED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0f,
                                        WICBitmapPaletteTypeMedianCut))) {
                conv->Release(); conv = nullptr;
            }
        }
        frame->Release();
    }
    dec->Release();
    return conv;
}

// ─── SVG rasterizer ───────────────────────────────────────────────────────
// Output bitmap dimensions match the SVG's intrinsic aspect ratio (parsed from
// viewBox) and fit within (width × height) when those are positive; otherwise
// SVG_RASTER_PX × ditto is used as the bounding box. Producing aspect-correct
// bitmaps means the brand draw code's `imgH = imgW * (bs.h / bs.w)` reads the
// SVG's TRUE aspect, eliminating the transparent-padding letterboxing that
// would otherwise cause vertical alignment to read as broken.
//
// The file is read into memory and run through PreprocessSvgForD2D so detailed
// logos that rely on gradient inheritance / CSS classes render correctly (D2D
// drops both xlink:href on gradients and <style>/class= entirely otherwise).
IWICBitmapSource* RasterizeSvg(const wchar_t* fullPath, float width, float height,
                               IWICImagingFactory* wicFactory)
{
    if (!g_d2dCtx5 || !wicFactory) return nullptr;

    // Read entire SVG into memory and pre-process it. Buffer must outlive the IWICStream
    // (InitializeFromMemory does not copy) — the std::string stays alive on the stack
    // until we Release the stream below.
    std::ifstream f(fullPath, std::ios::binary);
    if (!f) return nullptr;
    std::stringstream ss; ss << f.rdbuf();
    std::string svgBytes = ss.str();
    if (svgBytes.empty()) return nullptr;
    svgBytes = PreprocessSvgForD2D(svgBytes);

    // Compute output bitmap dimensions: aspect from the SVG's viewBox, scaled to fit
    // within the requested (width × height) bounding box. With width/height = 0 we fall
    // back to SVG_RASTER_PX as the bound. We cap the OVERSAMPLE_FACTOR so brand-style
    // small targets still get a pixel-rich source bitmap for crisp downscaling — at 4×
    // a 50px brand becomes 200px, well above D2D's "extreme size ratio" floor and giving
    // a much cleaner LINEAR downscale than 1024px ever did.
    constexpr float OVERSAMPLE_FACTOR = 4.0f;
    auto [vbW, vbH] = ParseSvgViewBox(svgBytes);
    float aspect = vbW / vbH;
    float boundW = (width  > 0.0f) ? width  * OVERSAMPLE_FACTOR : SVG_RASTER_PX;
    float boundH = (height > 0.0f) ? height * OVERSAMPLE_FACTOR : SVG_RASTER_PX;
    float scale = std::min(boundW / vbW, boundH / vbH);
    UINT pxW = (UINT)std::max(1.0f, std::round(vbW * scale));
    UINT pxH = (UINT)std::max(1.0f, std::round(vbH * scale));

    IWICStream* stream = nullptr;
    if (FAILED(wicFactory->CreateStream(&stream)) || !stream) return nullptr;
    if (FAILED(stream->InitializeFromMemory(
            reinterpret_cast<BYTE*>(const_cast<char*>(svgBytes.data())),
            (DWORD)svgBytes.size())))
    {
        stream->Release();
        return nullptr;
    }

    IWICBitmapSource* result = nullptr;

    std::lock_guard<std::mutex> lk(g_svgMu);

    ID2D1SvgDocument* svg = nullptr;
    HRESULT svgHr = g_d2dCtx5->CreateSvgDocument(stream, D2D1::SizeF((float)pxW, (float)pxH), &svg);
    stream->Release();
    if (FAILED(svgHr) || !svg) return nullptr;

    // Viewport matches the bitmap exactly — viewBox aspect is already baked into pxW/pxH,
    // so the SVG renderer fills the entire bitmap with no transparent letterbox padding.
    svg->SetViewportSize(D2D1::SizeF((float)pxW, (float)pxH));

    D2D1_BITMAP_PROPERTIES1 bpTarget = {
        { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
        96.0f, 96.0f, D2D1_BITMAP_OPTIONS_TARGET, nullptr
    };
    ID2D1Bitmap1* target = nullptr;
    if (SUCCEEDED(g_d2dCtx5->CreateBitmap(D2D1::SizeU(pxW, pxH), nullptr, 0, &bpTarget, &target))
        && target)
    {
        g_d2dCtx5->SetTarget(target);
        g_d2dCtx5->BeginDraw();
        g_d2dCtx5->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        g_d2dCtx5->DrawSvgDocument(svg);
        HRESULT endHr = g_d2dCtx5->EndDraw();
        g_d2dCtx5->SetTarget(nullptr);

        if (SUCCEEDED(endHr)) {
            // GPU → CPU readback via a staging bitmap with CPU_READ. The target bitmap
            // itself is GPU-only; CopyFromBitmap is the documented way to bridge the two.
            D2D1_BITMAP_PROPERTIES1 bpStaging = {
                { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
                96.0f, 96.0f,
                D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, nullptr
            };
            ID2D1Bitmap1* staging = nullptr;
            if (SUCCEEDED(g_d2dCtx5->CreateBitmap(D2D1::SizeU(pxW, pxH), nullptr, 0, &bpStaging, &staging))
                && staging)
            {
                D2D1_POINT_2U dst = {0, 0};
                D2D1_RECT_U srcRect = {0, 0, pxW, pxH};
                if (SUCCEEDED(staging->CopyFromBitmap(&dst, target, &srcRect))) {
                    D2D1_MAPPED_RECT mapped = {};
                    if (SUCCEEDED(staging->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
                        IWICBitmap* wicBmp = nullptr;
                        // CreateBitmapFromMemory copies the data, so we can Unmap immediately after.
                        if (SUCCEEDED(wicFactory->CreateBitmapFromMemory(
                                pxW, pxH, GUID_WICPixelFormat32bppPBGRA,
                                mapped.pitch, mapped.pitch * pxH, mapped.bits, &wicBmp))
                            && wicBmp)
                        {
                            result = wicBmp;
                        }
                        staging->Unmap();
                    }
                }
                staging->Release();
            }
        }
        target->Release();
    }
    svg->Release();
    return result;
}

// ─── SVG rasterizer lifecycle ─────────────────────────────────────────────
void InitSvgRasterizer()
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 flags, nullptr, 0, D3D11_SDK_VERSION,
                                 &g_d3d11, &fl, nullptr)) || !g_d3d11)
    {
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                          flags, nullptr, 0, D3D11_SDK_VERSION,
                          &g_d3d11, &fl, nullptr);
    }
    if (!g_d3d11) return;

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED,
                                 __uuidof(ID2D1Factory1), nullptr, (void**)&g_factory1))
        || !g_factory1)
        return;

    IDXGIDevice* dxgi = nullptr;
    if (FAILED(g_d3d11->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi)) || !dxgi) return;
    HRESULT cdHr = g_factory1->CreateDevice(dxgi, &g_d2dDev);
    dxgi->Release();
    if (FAILED(cdHr) || !g_d2dDev) return;

    ID2D1DeviceContext* ctx = nullptr;
    if (FAILED(g_d2dDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx)) || !ctx) return;
    if (FAILED(ctx->QueryInterface(__uuidof(ID2D1DeviceContext5), (void**)&g_d2dCtx5)))
        g_d2dCtx5 = nullptr;
    ctx->Release();
}

void ShutdownSvgRasterizer()
{
    // Release in dependency order — same as the original Cleanup line in main.cpp:
    // context → device → factory → D3D. g_d2dCtx5 is queried from a transient
    // ID2D1DeviceContext; this is the only ref. Per-object nullification matches
    // the `SR(...)` lambda's behavior exactly.
    auto SR = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    SR(g_d2dCtx5); SR(g_d2dDev); SR(g_factory1); SR(g_d3d11);
}

// ─── Asset lookup ─────────────────────────────────────────────────────────
std::wstring Asset_ResolvePath(const std::wstring& basename)
{
    if (basename.empty() || g_assetsImageDir.empty()) return {};
    for (const std::wstring& dir : { g_assetsImageDir, g_assetsImageDir + L"..\\icons\\" }) {
        const std::wstring full = dir + basename;
        const DWORD attr = GetFileAttributesW(full.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) return full;
    }
    return {};
}

bool Asset_IsSameFile(const std::wstring& basename, const std::wstring& path)
{
    const std::wstring own = Asset_ResolvePath(basename);
    wchar_t a[MAX_PATH] = {}, b[MAX_PATH] = {};
    return !own.empty() &&
           GetFullPathNameW(own.c_str(),  MAX_PATH, a, nullptr) &&
           GetFullPathNameW(path.c_str(), MAX_PATH, b, nullptr) &&
           _wcsicmp(a, b) == 0;
}

// ─── Format-agnostic asset loader ─────────────────────────────────────────
void EnsureAssetLoaded(const std::wstring& basename, float width, float height,
                       IWICImagingFactory* wicFactory)
{
    if (basename.empty() || !wicFactory) return;

    std::wstring key = ComputeAssetKey(basename, width, height);
    {
        std::lock_guard<std::mutex> lk(g_assetMu);
        if (g_wicCache.count(key)) return;
    }

    const std::wstring full = Asset_ResolvePath(basename);
    if (full.empty()) { ContentProblem_NoteMissingImage(basename); return; }

    IWICBitmapSource* loaded = IsSvgBasename(basename)
        ? RasterizeSvg(full.c_str(), width, height, wicFactory)
        : LoadRasterImage(full.c_str(), wicFactory);
    if (!loaded) return;

    std::lock_guard<std::mutex> lk(g_assetMu);
    auto [it, inserted] = g_wicCache.emplace(std::move(key), loaded);
    if (!inserted) loaded->Release();  // raced; keep the existing entry
}

// ─── per-context asset bitmap lookup with lazy upload ──
//
// Single entry point for every consumer that previously did:
//     auto it = g_assetBitmaps.find(key);
//     if (it != g_assetBitmaps.end()) { ... it->second ... }
//
// The bitmap cache is now PER-RENDER-CONTEXT (RenderContext::assetBitmaps, declared in
// render_d2d.h). On miss in the active context, we take the asset mutex briefly to grab a
// ref to the WIC source from g_wicCache (device-independent), drop the lock before the GPU
// upload (Create BitmapFromWicBitmap can block on driver work), and insert into the active
// context's map. The same WIC source can feed every context's upload — that's why
// g_wicCache stays a single shared map and only the GPU-side cache went per-context.
//
// Render-thread-exclusive access to the per-context bitmaps map (no lock) — matches the
// contract render_layout.cpp documented pre-3.8. SetActiveRenderContext is itself
// UI-thread-only, so the active context can't shift under us mid-lookup.
ID2D1Bitmap* Render_LookupAssetBitmap(const std::wstring& key) {
    if (!g_renderActive) return nullptr;
    auto& bmpMap = g_renderActive->assetBitmaps;
    auto bit = bmpMap.find(key);
    if (bit != bmpMap.end()) return bit->second;

    IWICBitmapSource* wicSrc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_assetMu);
        auto wit = g_wicCache.find(key);
        if (wit != g_wicCache.end()) {
            wicSrc = wit->second;
            wicSrc->AddRef();
        }
    }
    if (!wicSrc) return nullptr;

    ID2D1Bitmap* nb = nullptr;
    if (!g_rt) {
        wicSrc->Release();
        return nullptr;
    }
    if (SUCCEEDED(g_rt->CreateBitmapFromWicBitmap(wicSrc, nullptr, &nb)) && nb) {
        bmpMap[key] = nb;
    }
    wicSrc->Release();
    return nb;
}
