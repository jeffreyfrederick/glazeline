// ────────────────────────────────────────────────────────────────────────────
// Glazeline — shared inspector-field visual vocabulary (Part 2). See editor_field.h. The
// field background is the redesign's glass well; the stroke and shine helpers below keep
// the previous look for the surfaces that still use it.
// ────────────────────────────────────────────────────────────────────────────

#define NOMINMAX

#include "editor_field.h"

#include <algorithm>
#include <cmath>

#include "../render/render_d2d.h"       // g_rt, g_dynBrush
#include "../render/render_brushes.h"   // MakeAlphaRampBrush
#include "editor_overlay.h"             // g_animTime, g_editorTheme
#include "editor_constants.h"           // Editor_KeepAnimating
#include "editor_surface.h"             // Editor_DrawWell — glass field background

namespace {
// Trivial alpha multiplier — was a RenderInspectorPanel lambda; inlined here.
D2D1_COLOR_F alphaScale(const D2D1_COLOR_F& c, float k) {
    return D2D1::ColorF(c.r, c.g, c.b, c.a * k);
}
}  // namespace

float Editor_Field_FocusPulse() {
    Editor_KeepAnimating();   // the pulse moves every frame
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

// Glass style (editor redesign): the field is a sunk-in well from the theme, pill-shaped
// for one-line fields and capped at EditorRadius::lg for taller boxes. State shows in the
// edge: inherited = the well's own faint edge, set = theme.fieldSetEdge, focused = breathing
// toward theme.fieldFocusEdge on the field family's pulse. Disabled dims the whole well.
// strokeOverride replaces the edge outright, as before.
void Editor_Field_DrawBackground(const D2D1_RECT_F& rect,
                                 InspectorFieldVisualState st,
                                 bool focused,
                                 float fade,
                                 const D2D1_COLOR_F* strokeOverride)
{
    const EditorTheme& th = *g_editorTheme;
    EditorWellRecipe well = th.surfaceWell;
    if (st == InspectorFieldVisualState::EnabledSet) well.edge = th.fieldSetEdge;
    if (focused && st != InspectorFieldVisualState::Disabled) {
        // Editor_Field_FocusPulse runs 1 .. 1 + amp; map it to 0 .. 1.
        const float t = (Editor_Field_FocusPulse() - 1.0f) / kFocusPulseAmp;
        const D2D1_COLOR_F& a = well.edge;
        const D2D1_COLOR_F& b = th.fieldFocusEdge;
        well.edge = { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
                      a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t };
    }
    if (strokeOverride) well.edge = *strokeOverride;

    const float radius = std::min(Editor_PillRadius(rect), EditorRadius::lg);
    const float k = (st == InspectorFieldVisualState::Disabled) ? kInsFieldDisabledAlpha : 1.0f;
    Editor_DrawWell(rect, radius, well, fade * k);
}
