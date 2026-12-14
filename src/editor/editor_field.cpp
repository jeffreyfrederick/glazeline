// ────────────────────────────────────────────────────────────────────────────
// Glazeline — shared inspector-field visual vocabulary (Part 2). Extracted verbatim from
// RenderInspectorPanel's drawFieldBackground lambda; see editor_field.h for the rationale.
// Render output is byte-identical.
// ────────────────────────────────────────────────────────────────────────────

#define NOMINMAX

#include "editor_field.h"

#include <algorithm>
#include <cmath>

#include "../render/render_d2d.h"       // g_rt, g_dynBrush
#include "../render/render_brushes.h"   // MakeAlphaRampBrush
#include "editor_overlay.h"             // g_animTime

namespace {
// Trivial alpha multiplier — was a RenderInspectorPanel lambda; inlined here.
D2D1_COLOR_F alphaScale(const D2D1_COLOR_F& c, float k) {
    return D2D1::ColorF(c.r, c.g, c.b, c.a * k);
}
}  // namespace

float Editor_Field_FocusPulse() {
    const float t = 0.5f * (1.0f - cosf((float)g_animTime * kFocusPulseRate));
    return 1.0f + kFocusPulseAmp * t;
}

// Pass-1 tuning — the EnabledSet top-edge highlight ("SHINE", Layer B) extracted standalone
// so non-field surfaces (badge chips, content windows) can wear the SAME glossy top arc the
// asset chip already gets via Editor_Field_DrawStroke. Horizontal gradient L→R (trans →
// centerCol → trans) clipped to a thin band at the top so only the top rounded arc is lit.
// pulseScale = 1.0 → static (no focus breath).
void Editor_Field_DrawShine(const D2D1_RECT_F& rect, float cornerRadius,
                            float fade, float pulseScale)
{
    const D2D1_ROUNDED_RECT rr = { rect, cornerRadius, cornerRadius };
    D2D1_COLOR_F centerCol = kInsFieldTopHighlightCenter;
    centerCol.r = std::min(1.0f, centerCol.r * pulseScale);
    centerCol.g = std::min(1.0f, centerCol.g * pulseScale);
    centerCol.b = std::min(1.0f, centerCol.b * pulseScale);
    const D2D1_COLOR_F edgeCol = { centerCol.r, centerCol.g, centerCol.b, 0.0f };

    D2D1_GRADIENT_STOP stops[3] = {
        { 0.0f, alphaScale(edgeCol,   fade) },
        { 0.5f, alphaScale(centerCol, fade) },
        { 1.0f, alphaScale(edgeCol,   fade) },
    };
    ID2D1GradientStopCollection* stopColl = nullptr;
    if (SUCCEEDED(g_rt->CreateGradientStopCollection(stops, 3, &stopColl))
        && stopColl)
    {
        ID2D1LinearGradientBrush* topBrush = nullptr;
        g_rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(
                { rect.left,  rect.top },
                { rect.right, rect.top }),
            stopColl, &topBrush);
        if (topBrush) {
            const D2D1_RECT_F topClip = {
                rect.left,  rect.top,
                rect.right, rect.top + kInsFieldTopHighlightBand
            };
            g_rt->PushAxisAlignedClip(
                topClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            g_rt->DrawRoundedRectangle(
                rr, topBrush, kInsFieldTopHighlightThickness);
            g_rt->PopAxisAlignedClip();
            topBrush->Release();
        }
        stopColl->Release();
    }
}

void Editor_Field_DrawStroke(const D2D1_RECT_F& rect,
                             InspectorFieldVisualState st,
                             bool focused,
                             float fade,
                             float cornerRadius,
                             const D2D1_COLOR_F* strokeOverride)
{
    const D2D1_ROUNDED_RECT rr = { rect, cornerRadius, cornerRadius };
    const float pulseScale = focused ? Editor_Field_FocusPulse() : 1.0f;

    //   Disabled         → flat #515151 around the full rect.
    //   EnabledInherited → Layer A (flat #585858 perimeter) ONLY. No SHINE.
    //   EnabledSet       → Layer A + Layer B (top-edge highlight).
    //
    // strokeOverride: when non-null, replaces the state-derived Layer A color in whichever
    // branch runs. Layer B (SHINE) is unaffected.
    if (st == InspectorFieldVisualState::Disabled) {
        const D2D1_COLOR_F layerA = strokeOverride ? *strokeOverride
                                                   : kInsFieldStrokeDisabled;
        g_dynBrush->SetColor(alphaScale(layerA, fade));
        g_rt->DrawRoundedRectangle(rr, g_dynBrush, kInsFieldStrokeWidth);
    } else {
        // Layer A — flat dim stroke around the whole perimeter (BOTH
        // EnabledInherited and EnabledSet so the field always reads as a chip).
        const D2D1_COLOR_F layerA = strokeOverride ? *strokeOverride
                                                   : kInsFieldStrokeEnabled;
        g_dynBrush->SetColor(alphaScale(layerA, fade));
        g_rt->DrawRoundedRectangle(rr, g_dynBrush, kInsFieldStrokeWidth);
    }
    if (st == InspectorFieldVisualState::EnabledSet) {
        // Layer B (SHINE) — drawn ONLY when the field has a committed value. Center color
        // pulse-brightened in PHASE with the fill via the single pulseScale (no double
        // pulse formula). Now delegates to the extracted Editor_Field_DrawShine so badge
        // chips / content windows share the identical top-arc highlight.
        Editor_Field_DrawShine(rect, cornerRadius, fade, pulseScale);
    }
}

void Editor_Field_DrawBackground(const D2D1_RECT_F& rect,
                                 InspectorFieldVisualState st,
                                 bool focused,
                                 float fade,
                                 const D2D1_COLOR_F* strokeOverride)
{
    const D2D1_ROUNDED_RECT rr = { rect, kInsFieldCornerRadius,
                                           kInsFieldCornerRadius };

    // Pulse scale — computed once on the FOCUS axis (independent of shine).
    // Applied to BOTH the fill's bottom gradient stop AND (if Layer B is
    // drawn) the top highlight's center color so they breathe in phase. On a
    // focused-inherited field (no Layer B), the fill modulation alone carries
    // the breath — this is why pulseScale derives from `focused` not from `st`.
    float pulseScale = 1.0f;
    if (focused) {
        pulseScale = Editor_Field_FocusPulse();
    }

    // 1. Base solid fill (#161616).
    g_dynBrush->SetColor(alphaScale(kInsFieldBaseFill, fade));
    g_rt->FillRoundedRectangle(rr, g_dynBrush);

    // 2. Vertical linear gradient overlay (top → bottom, alpha 0.5).
    // gradBot pulse-brightened when focused — the bigger visibility lever
    // (the gradient covers the whole lozenge interior; the highlight is one
    // band at the top). Same pulseScale as Layer B so the bottom-band breath
    // stays in phase with the top-band breath when both are drawn.
    const D2D1_COLOR_F gradTop =
        (st == InspectorFieldVisualState::Disabled)
          ? kInsFieldGradTopDisabled
          : kInsFieldGradTopEnabled;
    D2D1_COLOR_F gradBot =
        (st == InspectorFieldVisualState::Disabled)
          ? kInsFieldGradBotDisabled
          : kInsFieldGradBotEnabled;
    if (focused && st != InspectorFieldVisualState::Disabled) {
        gradBot.r = std::min(1.0f, gradBot.r * pulseScale);
        gradBot.g = std::min(1.0f, gradBot.g * pulseScale);
        gradBot.b = std::min(1.0f, gradBot.b * pulseScale);
    }
    ID2D1LinearGradientBrush* fillGrad = MakeAlphaRampBrush(
        { rect.left, rect.top }, { rect.left, rect.bottom },
        alphaScale(gradTop, fade), alphaScale(gradBot, fade));
    if (fillGrad) {
        g_rt->FillRoundedRectangle(rr, fillGrad);
        fillGrad->Release();
    }

    // 3. Stroke (Layer A perimeter + Layer B top-highlight shine). Factored
    // out so non-field surfaces that fill themselves (the gradient bar) can
    // wear the same shiny stroke without the field's recessed fill.
    Editor_Field_DrawStroke(rect, st, focused, fade,
                             kInsFieldCornerRadius, strokeOverride);
}
