// ────────────────────────────────────────────────────────────────────────────
// Glazeline — glass style controls. See editor_controls.h for the contract.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_controls.h"

#include <algorithm>

#include "editor_surface.h"
#include "../render/render_d2d.h"       // g_rt + g_dynBrush
#include "../render/render_brushes.h"   // MakeAlphaRampBrush (cached per render context)

namespace {

// The knob's highlight is a soft spot toward the upper left, where the mockups put the
// center of the knob's radial light (35 % across, 28 % down). It is a small glow kept well
// inside the rim; size and softness are fractions of the knob's diameter.
constexpr float kKnobHighlightX     = 0.35f;
constexpr float kKnobHighlightY     = 0.28f;
constexpr float kKnobHighlightSize  = 0.24f;
constexpr float kKnobHighlightBlur  = 0.16f;
constexpr float kKnobHighlightAlpha = 0.70f;

// A hovered, unchosen segment shows a faint pill at this fraction of the pill's strength.
constexpr float kSegmentHoverStrength = 0.5f;

D2D1_COLOR_F Lerp(D2D1_COLOR_F a, const D2D1_COLOR_F& b, float t) {
    a.r += (b.r - a.r) * t;  a.g += (b.g - a.g) * t;
    a.b += (b.b - a.b) * t;  a.a += (b.a - a.a) * t;
    return a;
}

D2D1_COLOR_F Faded(D2D1_COLOR_F c, float k) { c.a *= k; return c; }

// Fill a rounded rect with a cached two-stop ramp from p0 to p1, faded by brush opacity.
void FillRamp(const D2D1_RECT_F& r, float radius, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
              D2D1_COLOR_F c0, D2D1_COLOR_F c1, float fade)
{
    if (fade <= 0.0f) return;
    ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(p0, p1, c0, c1);
    if (grad) {
        grad->SetOpacity(fade);
        g_rt->FillRoundedRectangle({ r, radius, radius }, grad);
        grad->Release();
    } else {
        g_dynBrush->SetColor(Faded(Lerp(c0, c1, 0.5f), fade));
        g_rt->FillRoundedRectangle({ r, radius, radius }, g_dynBrush);
    }
}

void HairlineInside(const D2D1_RECT_F& r, float radius, D2D1_COLOR_F c, float fade) {
    if (c.a <= 0.0f || fade <= 0.0f) return;
    const float d = 0.5f * EditorStroke::hairline;
    const float rr = std::max(0.0f, radius - d);
    g_dynBrush->SetColor(Faded(c, fade));
    g_rt->DrawRoundedRectangle({ { r.left + d, r.top + d, r.right - d, r.bottom - d }, rr, rr },
                               g_dynBrush, EditorStroke::hairline);
}

}  // namespace


void Editor_DrawKnob(D2D1_POINT_2F c, float diameter,
                     D2D1_COLOR_F light, D2D1_COLOR_F dark,
                     const EditorShadow& shadow, float fade, const EditorTheme& th)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    const float rad = 0.5f * diameter;
    const D2D1_RECT_F r = { c.x - rad, c.y - rad, c.x + rad, c.y + rad };
    Editor_DrawShadow(r, rad, shadow, fade);
    FillRamp(r, rad, { r.left, r.top }, { r.left, r.bottom }, light, dark, fade);

    const float hx = r.left + diameter * kKnobHighlightX;
    const float hy = r.top  + diameter * kKnobHighlightY;
    const float hs = 0.5f * diameter * kKnobHighlightSize;
    D2D1_COLOR_F hl = light;  hl.a = kKnobHighlightAlpha;
    Editor_DrawGlow({ hx - hs, hy - hs, hx + hs, hy + hs }, hs, hl,
                    diameter * kKnobHighlightBlur, fade);

    HairlineInside(r, rad, th.knobEdge, fade);
}


void Editor_DrawSwitch(const D2D1_RECT_F& rect, float onT, float fade, const EditorTheme& th)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    onT = std::clamp(onT, 0.0f, 1.0f);
    const float radius = Editor_PillRadius(rect);

    // Off track: a well. On track: the accent gradient with an inner top shadow and a light
    // edge, faded in over the well by onT.
    Editor_DrawWell(rect, radius, th.surfaceWell, fade);
    const float onFade = fade * onT;
    if (onFade > 0.0f) {
        FillRamp(rect, radius, { rect.left, rect.top }, { rect.left, rect.bottom },
                 th.switchOnTop, th.switchOnBottom, onFade);
        const EditorShadow& in = EditorDepth::switchInner;
        const float depth = std::min(in.offsetY + 0.5f * in.blur, rect.bottom - rect.top);
        FillRamp(rect, radius, { rect.left, rect.top }, { rect.left, rect.top + depth },
                 D2D1::ColorF(0.0f, 0.0f, 0.0f, in.alpha), D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f),
                 onFade);
        HairlineInside(rect, radius, th.switchOnEdge, onFade);
    }

    // Knob, inset equally on all sides (EditorSpacing::s4 at the standard switch size).
    const float d     = EditorSize::switchKnob;
    const float inset = 0.5f * ((rect.bottom - rect.top) - d);
    const float x0    = rect.left + inset + 0.5f * d;
    const float x1    = rect.right - inset - 0.5f * d;
    const D2D1_POINT_2F c = { x0 + (x1 - x0) * onT, 0.5f * (rect.top + rect.bottom) };
    Editor_DrawKnob(c, d,
                    Lerp(th.switchOffKnobLight, th.knobLight,      onT),
                    Lerp(th.switchOffKnobDark,  th.switchKnobDark, onT),
                    EditorDepth::switchKnob, fade, th);
}


float Editor_SliderKnobX(const D2D1_RECT_F& rect, float value01) {
    const float half = 0.5f * EditorSize::sliderKnob;
    const float x0 = rect.left + half, x1 = rect.right - half;
    return x0 + (x1 - x0) * std::clamp(value01, 0.0f, 1.0f);
}

float Editor_SliderValueAt(const D2D1_RECT_F& rect, float x) {
    const float half = 0.5f * EditorSize::sliderKnob;
    const float x0 = rect.left + half, x1 = rect.right - half;
    if (x1 <= x0) return 0.0f;
    return std::clamp((x - x0) / (x1 - x0), 0.0f, 1.0f);
}


void Editor_DrawSlider(const D2D1_RECT_F& rect, float value01, float fade, const EditorTheme& th)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    const float cy    = 0.5f * (rect.top + rect.bottom);
    const float halfT = 0.5f * EditorSize::sliderTrack;
    const D2D1_RECT_F track = { rect.left, cy - halfT, rect.right, cy + halfT };
    const float radius = Editor_PillRadius(track);
    Editor_DrawWell(track, radius, th.surfaceSliderTrack, fade);

    // Fill from the left end to the knob, never narrower than the track is tall so its
    // round end stays round.
    const float knobX = Editor_SliderKnobX(rect, value01);
    const float fillR = std::max(knobX, track.left + EditorSize::sliderTrack);
    const D2D1_RECT_F fill = { track.left, track.top, fillR, track.bottom };
    Editor_DrawGlow(fill, radius, th.accentGlow, EditorDepth::fillGlow.blur, fade);
    FillRamp(fill, radius, { track.left, track.top }, { track.right, track.top },
             th.accentStart, th.accentEnd, fade);
    Editor_DrawInnerLine(fill, radius, th.accentTopLight,    fade, /*atTop=*/true);
    Editor_DrawInnerLine(fill, radius, th.accentBottomShade, fade, /*atTop=*/false);

    Editor_DrawKnob({ knobX, cy }, EditorSize::sliderKnob, th.knobLight, th.knobDark,
                    EditorDepth::knob, fade, th);
}


void Editor_DrawSegmentWell(const D2D1_RECT_F& rect, float fade, const EditorTheme& th) {
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    Editor_DrawWell(rect, Editor_PillRadius(rect), th.surfaceWell, fade);
}

void Editor_DrawSegment(const D2D1_RECT_F& rect, bool chosen, float hoverT, float fade,
                        const EditorTheme& th)
{
    if (!g_rt || !g_dynBrush || fade <= 0.0f) return;
    const float radius = Editor_PillRadius(rect);
    if (chosen) {
        Editor_DrawGlass(rect, radius, th.surfaceRaised, fade);
    } else if (hoverT > 0.0f) {
        Editor_DrawGlass(rect, radius, th.surfacePill, fade * hoverT * kSegmentHoverStrength);
    }
}

D2D1_COLOR_F Editor_SegmentLabelColor(bool chosen, float hoverT, float fade,
                                      const EditorTheme& th)
{
    D2D1_COLOR_F c = chosen ? th.chromeText
                            : Lerp(th.chromeTextSecondary, th.chromeText, hoverT);
    c.a *= fade;
    return c;
}
