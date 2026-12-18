// ────────────────────────────────────────────────────────────────────────────
// Glazeline — glass style surface painters. See editor_surface.h for the contract.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_surface.h"

#include <d2d1_1.h>
#include <d2d1effects.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "../render/render_d2d.h"       // g_rt + g_dynBrush
#include "../render/render_brushes.h"   // MakeAlphaRampBrush (cached per render context)
#include "editor_inspector.h"           // Editor_InspectorTrace (test trace)

#pragma comment(lib, "dxguid")   // CLSID_D2D1GaussianBlur

namespace {

// ─── Smooth soft shapes ─────────────────────────────────────────────────────
// A soft shape fades to the background at its blur setting: the std dev is blur / 2.4. On
// the window's 8-bit target the selection glow (about 137 levels of blue over the canvas)
// last shows 2.4 standard deviations out, so it reaches its full 26 px from the frame.
constexpr float kSoftReachSigmas  = 2.4f;
// D2D's Gaussian kernel stops 3 standard deviations out; the mask keeps one more pixel so
// its outer row is always empty.
constexpr float kSoftKernelSigmas = 3.0f;
constexpr int   kSoftMaskMargin   = 1;
// Below this std dev the blur changes nothing an 8-bit target shows: the shape is filled.
constexpr float kSoftMinSigma     = 0.25f;
// Masks kept per device; the least recently drawn goes first. The editor draws about 30
// distinct shapes; the rest of the room is for hover pills and slider fills.
constexpr size_t kSoftMaskMax     = 96;
// Devices kept: the main window, the native popup and the native picker, and one spare.
constexpr int    kSoftDeviceMax   = 4;

// One blurred shape at full strength, as an A8 bitmap: the shape (w x h, whole pixels) sits
// `pad` pixels in from every side. An axis at least `core` long is stretchable: its middle
// column (or row) stands for any longer length.
struct SoftMask {
    int           w = 0, h = 0;
    float         radius = 0.0f, sigma = 0.0f;
    int           pad = 0, core = 0;
    ID2D1Bitmap1* bitmap = nullptr;
    UINT64        lastUse = 0;
};

// The masks and the tools that make them, for one D2D device. `maker` is a second context on
// the device; it records each shape and blurs it into its mask, in float buffers, so each
// mask is rounded to 8 bits once.
struct SoftDevice {
    ID2D1Device*          device = nullptr;   // held, so a released device's address is never reused here
    ID2D1DeviceContext*   maker  = nullptr;
    ID2D1Effect*          blur   = nullptr;
    ID2D1SolidColorBrush* white  = nullptr;
    bool                  ok     = false;     // false: the device can't blur; soft shapes are skipped
    std::vector<SoftMask> masks;
    UINT64                lastUse = 0;
};

SoftDevice s_softDevices[kSoftDeviceMax];
UINT64     s_softClock = 0;   // counts soft-shape draws; orders the caches by last use

template <class T> void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

void ReleaseSoftDevice(SoftDevice& d)
{
    for (SoftMask& m : d.masks) SafeRelease(m.bitmap);
    d.masks.clear();
    SafeRelease(d.white);
    SafeRelease(d.blur);
    SafeRelease(d.maker);
    SafeRelease(d.device);
    d.ok = false;
    d.lastUse = 0;
}

ID2D1Device* DeviceOf(ID2D1RenderTarget* rt)
{
    if (!rt) return nullptr;
    ID2D1DeviceContext* dc = nullptr;
    if (FAILED(rt->QueryInterface(__uuidof(ID2D1DeviceContext), (void**)&dc)) || !dc) return nullptr;
    ID2D1Device* dev = nullptr;
    dc->GetDevice(&dev);
    dc->Release();
    return dev;   // AddRef'd, or null
}

// The cache for the current target's device, made on first use. Null if the target is not a
// device context.
SoftDevice* SoftDeviceForTarget()
{
    ID2D1Device* dev = DeviceOf(g_rt);
    if (!dev) return nullptr;
    SoftDevice* slot = nullptr;
    for (SoftDevice& d : s_softDevices)
        if (d.device == dev) { slot = &d; break; }
    if (slot) { dev->Release(); return slot; }

    // A new device: take an empty slot, else the least recently used one.
    slot = &s_softDevices[0];
    for (SoftDevice& d : s_softDevices) {
        if (!d.device) { slot = &d; break; }
        if (d.lastUse < slot->lastUse) slot = &d;
    }
    ReleaseSoftDevice(*slot);
    slot->device = dev;   // takes DeviceOf's reference
    slot->ok = SUCCEEDED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &slot->maker)) &&
               SUCCEEDED(slot->maker->CreateEffect(CLSID_D2D1GaussianBlur, &slot->blur)) &&
               SUCCEEDED(slot->maker->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
                                                            &slot->white));
    if (slot->ok) {
        slot->maker->SetDpi(96.0f, 96.0f);   // one mask pixel per layout unit, like the window
        D2D1_RENDERING_CONTROLS ctl = {};
        slot->maker->GetRenderingControls(&ctl);
        ctl.bufferPrecision = D2D1_BUFFER_PRECISION_32BPC_FLOAT;
        slot->maker->SetRenderingControls(ctl);
        slot->blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
        slot->blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
    }
    if (Editor_InspectorTraceEnabled()) {
        wchar_t line[64];
        swprintf_s(line, L"[editor] soft-shapes device ok=%d\n", slot->ok ? 1 : 0);
        Editor_InspectorTrace(line);
    }
    return slot;
}

// Blurs a w x h rounded rect into a new mask. Null on failure.
ID2D1Bitmap1* MakeSoftMask(SoftDevice& d, int w, int h, float radius, float sigma, int pad)
{
    ID2D1Bitmap1* bitmap = nullptr;
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (FAILED(d.maker->CreateBitmap(D2D1::SizeU((UINT32)(w + 2 * pad), (UINT32)(h + 2 * pad)),
                                     nullptr, 0, props, &bitmap)))
        return nullptr;
    ID2D1CommandList* shape = nullptr;
    if (FAILED(d.maker->CreateCommandList(&shape))) { bitmap->Release(); return nullptr; }
    const float p = (float)pad;
    d.maker->SetTarget(shape);
    d.maker->BeginDraw();
    d.maker->SetTransform(D2D1::Matrix3x2F::Identity());
    d.maker->FillRoundedRectangle({ { p, p, p + (float)w, p + (float)h }, radius, radius }, d.white);
    HRESULT hr = d.maker->EndDraw();
    shape->Close();
    if (SUCCEEDED(hr)) {
        d.blur->SetInput(0, shape);
        d.blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
        d.maker->SetTarget(bitmap);
        d.maker->BeginDraw();
        d.maker->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        d.maker->DrawImage(d.blur);
        hr = d.maker->EndDraw();
        d.blur->SetInput(0, nullptr);
    }
    d.maker->SetTarget(nullptr);
    shape->Release();
    if (FAILED(hr)) { bitmap->Release(); return nullptr; }
    return bitmap;
}

// The mask for a shape, from the cache or made now. A stretchable axis is looked up at its
// core length.
const SoftMask* SoftMaskFor(SoftDevice& d, int w, int h, float radius, float sigma)
{
    const int pad  = (int)std::ceil(kSoftKernelSigmas * sigma) + kSoftMaskMargin;
    const int core = 2 * ((int)std::ceil(radius + kSoftKernelSigmas * sigma) + kSoftMaskMargin) + 1;
    const int kw = std::min(w, core), kh = std::min(h, core);
    for (SoftMask& m : d.masks) {
        if (m.w == kw && m.h == kh && m.radius == radius && m.sigma == sigma) {
            m.lastUse = s_softClock;
            return &m;
        }
    }
    if (d.masks.size() >= kSoftMaskMax) {
        auto oldest = std::min_element(d.masks.begin(), d.masks.end(),
            [](const SoftMask& a, const SoftMask& b) { return a.lastUse < b.lastUse; });
        SafeRelease(oldest->bitmap);
        d.masks.erase(oldest);
    }
    SoftMask m;
    m.w = kw; m.h = kh; m.radius = radius; m.sigma = sigma; m.pad = pad; m.core = core;
    m.bitmap = MakeSoftMask(d, kw, kh, radius, sigma, pad);
    if (!m.bitmap) return nullptr;
    m.lastUse = s_softClock;
    d.masks.push_back(m);
    if (Editor_InspectorTraceEnabled()) {
        size_t bytes = 0;
        for (const SoftMask& k : d.masks) bytes += (size_t)(k.w + 2 * k.pad) * (size_t)(k.h + 2 * k.pad);
        wchar_t line[160];
        swprintf_s(line, L"[editor] soft-mask new w=%d h=%d r=%.1f sigma=%.2f masks=%zu bytes=%zu\n",
                   kw, kh, radius, sigma, d.masks.size(), bytes);
        Editor_InspectorTrace(line);
    }
    return &d.masks.back();
}

// The source and destination spans of one axis of a mask drawn over [lo, hi): either the
// whole mask, or its start, its middle pixel stretched, and its end.
int SoftSpans(const SoftMask& m, int maskLen, int lo, int hi, float src[3][2], float dst[3][2])
{
    const int full = maskLen + 2 * m.pad;
    if (hi - lo <= maskLen) {
        src[0][0] = 0.0f;              src[0][1] = (float)full;
        dst[0][0] = (float)(lo - m.pad); dst[0][1] = (float)(hi + m.pad);
        return 1;
    }
    const int half = (m.core - 1) / 2;   // shape pixels before the middle one
    const int mid  = m.pad + half;       // the middle pixel, in the mask
    src[0][0] = 0.0f;               src[0][1] = (float)mid;
    src[1][0] = (float)mid;         src[1][1] = (float)(mid + 1);
    src[2][0] = (float)(mid + 1);   src[2][1] = (float)full;
    dst[0][0] = (float)(lo - m.pad);  dst[0][1] = (float)(lo + half);
    dst[1][0] = (float)(lo + half);   dst[1][1] = (float)(hi - half);
    dst[2][0] = (float)(hi - half);   dst[2][1] = (float)(hi + m.pad);
    return 3;
}

// The inner top light and bottom shade are 1 px lines that follow the corner curve and stop
// partway down it, the way a CSS "inset 0 1px 0" line thins out around a corner. They stop
// at this fraction of the corner radius, and never closer than two hairlines to the edge
// (so square corners still show the line itself).
constexpr float kInnerLineCornerReach = 0.5f;
constexpr float kInnerLineMinReach    = 2.0f * EditorStroke::hairline;

D2D1_COLOR_F Faded(D2D1_COLOR_F c, float k) { c.a *= k; return c; }

// A rounded rect whose 1 px stroke lies `px` pixels inside `r` (D2D centers strokes on the
// geometry, so the geometry sits half a stroke further in).
D2D1_ROUNDED_RECT StrokeInside(const D2D1_RECT_F& r, float radius, float px) {
    const float d = px + 0.5f * EditorStroke::hairline;
    const float rr = std::max(0.0f, radius - d);
    return { { r.left + d, r.top + d, r.right - d, r.bottom - d }, rr, rr };
}

// A glass fill fades from its top color to its bottom color over this band from the top, then
// stays flat. Over a tall panel a full-height fade of a few levels shows as wide bands; kept
// to the top it reads as the same light from above. A shorter surface fades over its height.
constexpr float kGlassFadeBand = EditorSpacing::s64;

void FillVertical(const D2D1_RECT_F& r, float radius,
                  D2D1_COLOR_F top, D2D1_COLOR_F bottom, float fade)
{
    const D2D1_ROUNDED_RECT rr = { r, radius, radius };
    const float rampEnd = std::min(r.bottom, r.top + kGlassFadeBand);
    ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(
        { r.left, r.top }, { r.left, rampEnd }, top, bottom);
    if (grad) {
        grad->SetOpacity(fade);
        g_rt->FillRoundedRectangle(rr, grad);
        grad->Release();
    } else {
        D2D1_COLOR_F mid = { (top.r + bottom.r) * 0.5f, (top.g + bottom.g) * 0.5f,
                             (top.b + bottom.b) * 0.5f, (top.a + bottom.a) * 0.5f };
        g_dynBrush->SetColor(Faded(mid, fade));
        g_rt->FillRoundedRectangle(rr, g_dynBrush);
    }
}

// 1 px line just inside the hairline edge, kept to the top or bottom band of the shape.
void InnerLine(const D2D1_RECT_F& r, float radius, D2D1_COLOR_F c, float fade, bool atTop) {
    if (c.a <= 0.0f) return;
    const float reach = std::max(radius * kInnerLineCornerReach, kInnerLineMinReach);
    const D2D1_RECT_F band = atTop
        ? D2D1_RECT_F{ r.left, r.top, r.right, r.top + reach }
        : D2D1_RECT_F{ r.left, r.bottom - reach, r.right, r.bottom };
    g_rt->PushAxisAlignedClip(band, D2D1_ANTIALIAS_MODE_ALIASED);
    g_dynBrush->SetColor(Faded(c, fade));
    g_rt->DrawRoundedRectangle(StrokeInside(r, radius, EditorStroke::hairline),
                               g_dynBrush, EditorStroke::hairline);
    g_rt->PopAxisAlignedClip();
}

void Edge(const D2D1_RECT_F& r, float radius, D2D1_COLOR_F c, float fade) {
    if (c.a <= 0.0f) return;
    g_dynBrush->SetColor(Faded(c, fade));
    g_rt->DrawRoundedRectangle(StrokeInside(r, radius, 0.0f), g_dynBrush, EditorStroke::hairline);
}

}  // namespace


// Soft shape in `color` (its alpha is the strength), moved down by offsetY and blurred so it
// fades to nothing `blur` pixels past its edge. Shared by drop shadows (black) and glows
// (colored, no offset). The shape is snapped to whole pixels (under half a pixel on a blur
// of several), so a moving panel reuses its mask; the caller's transform and clip apply.
// within (optional, same space as rect): the caller's clip, or a rect holding it; a piece of
// the mask that lies wholly outside it would draw nothing and is skipped.
static void DrawSoftShape(const D2D1_RECT_F& rect, float radius, float offsetY, float blur,
                          D2D1_COLOR_F color, float fade, const D2D1_RECT_F* within)
{
    if (!g_rt || !g_dynBrush) return;
    const float strength = std::min(color.a * fade, 1.0f);
    if (strength <= 0.0f) return;
    const int l = (int)std::lround(rect.left),         r = (int)std::lround(rect.right);
    const int t = (int)std::lround(rect.top + offsetY), b = (int)std::lround(rect.bottom + offsetY);
    if (r <= l || b <= t) return;
    color.a = strength;
    g_dynBrush->SetColor(color);
    const float rad   = std::max(0.0f, std::min(radius, 0.5f * (float)std::min(r - l, b - t)));
    const float sigma = blur / kSoftReachSigmas;
    if (sigma < kSoftMinSigma) {
        g_rt->FillRoundedRectangle({ { (float)l, (float)t, (float)r, (float)b }, rad, rad }, g_dynBrush);
        return;
    }
    SoftDevice* d = SoftDeviceForTarget();
    if (!d || !d->ok) return;
    ++s_softClock;
    d->lastUse = s_softClock;
    const SoftMask* m = SoftMaskFor(*d, r - l, b - t, rad, sigma);
    if (!m) return;

    float sx[3][2], dx[3][2], sy[3][2], dy[3][2];
    const int nx = SoftSpans(*m, m->w, l, r, sx, dx);
    const int ny = SoftSpans(*m, m->h, t, b, sy, dy);
    // FillOpacityMask needs aliased mode; every span starts and ends on a whole pixel.
    const D2D1_ANTIALIAS_MODE aa = g_rt->GetAntialiasMode();
    g_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    for (int iy = 0; iy < ny; ++iy) {
        for (int ix = 0; ix < nx; ++ix) {
            const D2D1_RECT_F src = { sx[ix][0], sy[iy][0], sx[ix][1], sy[iy][1] };
            const D2D1_RECT_F dst = { dx[ix][0], dy[iy][0], dx[ix][1], dy[iy][1] };
            if (within && (dst.right <= within->left || dst.left >= within->right ||
                           dst.bottom <= within->top || dst.top >= within->bottom))
                continue;
            g_rt->FillOpacityMask(m->bitmap, g_dynBrush, D2D1_OPACITY_MASK_CONTENT_GRAPHICS, &dst, &src);
        }
    }
    g_rt->SetAntialiasMode(aa);
}

// Every pixel a soft shape can touch: DrawSoftShape's snapped shape, moved by offsetY, plus
// the mask's padding around it.
static D2D1_RECT_F SoftShapeBounds(const D2D1_RECT_F& rect, float offsetY, float blur)
{
    const float l = (float)std::lround(rect.left),           r = (float)std::lround(rect.right);
    const float t = (float)std::lround(rect.top + offsetY),  b = (float)std::lround(rect.bottom + offsetY);
    const float sigma = blur / kSoftReachSigmas;
    const float pad = (sigma < kSoftMinSigma)
                          ? 0.0f
                          : (float)((int)std::ceil(kSoftKernelSigmas * sigma) + kSoftMaskMargin);
    return { l - pad, t - pad, r + pad, b + pad };
}

static D2D1_RECT_F Union(const D2D1_RECT_F& a, const D2D1_RECT_F& b)
{
    return { std::min(a.left, b.left), std::min(a.top, b.top),
             std::max(a.right, b.right), std::max(a.bottom, b.bottom) };
}

D2D1_RECT_F Editor_GlassBodyBounds(const D2D1_RECT_F& rect)
{
    // The fill, lines and edge stay inside the rect; antialiasing may touch the pixel row
    // around it, so the rect grows by one hairline.
    const float aa = EditorStroke::hairline;
    return { rect.left - aa, rect.top - aa, rect.right + aa, rect.bottom + aa };
}

D2D1_RECT_F Editor_GlassBounds(const D2D1_RECT_F& rect, const EditorGlassRecipe& g)
{
    D2D1_RECT_F out = Editor_GlassBodyBounds(rect);
    out = Union(out, SoftShapeBounds(rect, g.dropFar.offsetY,  g.dropFar.blur));
    out = Union(out, SoftShapeBounds(rect, g.dropNear.offsetY, g.dropNear.blur));
    return out;
}

void Editor_FloatingGlassShadows(const D2D1_RECT_F& rect, float radius,
                                 const EditorGlassRecipe& g, float fade, const D2D1_RECT_F* within)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    Editor_DrawShadow(rect, radius, g.dropFar,  fade, within);
    Editor_DrawShadow(rect, radius, g.dropNear, fade, within);
}

void Editor_Surface_ReleaseDeviceResources()
{
    for (SoftDevice& d : s_softDevices) ReleaseSoftDevice(d);
}

void Editor_Surface_ReleaseDeviceResourcesFor(ID2D1RenderTarget* rt)
{
    ID2D1Device* dev = DeviceOf(rt);
    if (!dev) return;
    for (SoftDevice& d : s_softDevices)
        if (d.device == dev) ReleaseSoftDevice(d);
    dev->Release();
}

void Editor_DrawShadow(const D2D1_RECT_F& rect, float radius,
                       const EditorShadow& shadow, float fade, const D2D1_RECT_F* within)
{
    DrawSoftShape(rect, radius, shadow.offsetY, shadow.blur,
                  D2D1::ColorF(0.0f, 0.0f, 0.0f, shadow.alpha), fade, within);
}

void Editor_DrawGlow(const D2D1_RECT_F& rect, float radius,
                     D2D1_COLOR_F color, float blur, float fade, const D2D1_RECT_F* within)
{
    DrawSoftShape(rect, radius, 0.0f, blur, color, fade, within);
}

void Editor_DrawInnerLine(const D2D1_RECT_F& rect, float radius,
                          D2D1_COLOR_F color, float fade, bool atTop)
{
    if (!g_rt || !g_dynBrush) return;
    InnerLine(rect, radius, color, fade, atTop);
}


void Editor_DrawGlass(const D2D1_RECT_F& rect, float radius,
                      const EditorGlassRecipe& g, float fade)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    Editor_DrawShadow(rect, radius, g.dropFar,  fade);
    Editor_DrawShadow(rect, radius, g.dropNear, fade);
    FillVertical(rect, radius, g.fillTop, g.fillBottom, fade);
    InnerLine(rect, radius, g.innerTopLight,    fade, /*atTop=*/true);
    InnerLine(rect, radius, g.innerBottomShade, fade, /*atTop=*/false);
    Edge(rect, radius, g.edge, fade);
}


void Editor_DrawFloatingGlass(const D2D1_RECT_F& rect, float radius,
                              const EditorGlassRecipe& g, D2D1_COLOR_F base, float fade)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    Editor_FloatingGlassShadows(rect, radius, g, fade);
    g_dynBrush->SetColor(Faded(base, fade));
    g_rt->FillRoundedRectangle({ rect, radius, radius }, g_dynBrush);
    EditorGlassRecipe flat = g;
    flat.dropFar  = EditorDepth::none;
    flat.dropNear = EditorDepth::none;
    Editor_DrawGlass(rect, radius, flat, fade);
}


void Editor_DrawWell(const D2D1_RECT_F& rect, float radius,
                     const EditorWellRecipe& w, float fade)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;

    // Faint light just under the bottom edge: the same shape one hairline lower, painted
    // first so the well covers all of it but that bottom line.
    if (w.outerBottomLight.a > 0.0f) {
        const D2D1_RECT_F lit = { rect.left, rect.top + EditorStroke::hairline,
                                  rect.right, rect.bottom + EditorStroke::hairline };
        g_dynBrush->SetColor(Faded(w.outerBottomLight, fade));
        g_rt->FillRoundedRectangle({ lit, radius, radius }, g_dynBrush);
    }

    g_dynBrush->SetColor(Faded(w.fill, fade));
    g_rt->FillRoundedRectangle({ rect, radius, radius }, g_dynBrush);

    // Inner shadow along the top: black at the top edge, clear by offset + half the blur.
    // Filling the whole shape with a clamped ramp keeps the shadow inside the corners. The
    // sides of a CSS inset shadow are left out; on a black well they do not show.
    if (w.inner.alpha > 0.0f) {
        const float depth = std::min(w.inner.offsetY + 0.5f * w.inner.blur,
                                     rect.bottom - rect.top);
        if (depth > 0.0f) {
            ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(
                { rect.left, rect.top }, { rect.left, rect.top + depth },
                D2D1::ColorF(0.0f, 0.0f, 0.0f, w.inner.alpha),
                D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            if (grad) {
                grad->SetOpacity(fade);
                g_rt->FillRoundedRectangle({ rect, radius, radius }, grad);
                grad->Release();
            }
        }
    }

    // Dark ring just inside the edge, then the hairline edge itself.
    if (w.innerEdge.a > 0.0f) {
        g_dynBrush->SetColor(Faded(w.innerEdge, fade));
        g_rt->DrawRoundedRectangle(StrokeInside(rect, radius, EditorStroke::hairline),
                                   g_dynBrush, EditorStroke::hairline);
    }
    Edge(rect, radius, w.edge, fade);
}
