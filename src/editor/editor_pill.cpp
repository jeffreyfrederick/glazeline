// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor pill primitive implementation.
//
// See editor_pill.h for the contract. Implementation mirrors the four pre-extraction call
// sites in editor_chrome.cpp exactly:
//
//   • drawPill        (toolbar toggle pills)        — was :925-1001
//   • menu bar items  (File/Edit/View/Help)         — was :1074-1118
//   • drawIconBtn     (undo/redo)                    — was :1228-1283
//   • profile selector                               — was :1295-1351
//
// Each was a ~20-line gradient state machine that lerped between toolbarPillIdleGrad and
// toolbarPillHoverGrad on hoverT, jumped to toolbarPillActiveGrad on isActive, applied
// isDisabled (× 0.45 alpha) and fade multipliers, then called FillPillGradient. drawPill
// additionally painted a 1px active hairline stroke; menu bar items skipped both the idle
// paint (chassis double-light exception) and the active stroke (transient open-state, not
// persistent toggle). The primitive collapses all four into one entry point parameterized
// by PillBackgroundSpec / PillBackgroundState.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_pill.h"

#include <algorithm>                     // std::min for SolidLerp alpha clamp

#include "editor_theme.h"               // EditorTheme — gradient tokens read here
#include "editor_surface.h"             // Editor_DrawGlass — Glass variant
#include "../render/render_d2d.h"        // g_rt + g_dynBrush
#include "../render/render_brushes.h"    // MakeAlphaRampBrush for the gradient fill

// ─── SolidLerp policy constants ───────────────────────────────
// Primitive-local — match Option-1 precedent (popup-local named press constants in
// editor_popup.cpp). Single-consumer today (modal pills via PillVariant::SolidLerp); not
// promoted to a foundation token because the popup row's parallel-valued press formula uses
// an alpha FLOOR (max(α, base + slope·pressT)) instead of this BOOST (α × (1 +
// boost·pressT)) — the divergence is deliberate, documented, and deferred. Naming these
// here at least gives the modal-family formula one canonical home.
namespace {
constexpr float kPillSolidLerpHoverMix       = 0.55f;
constexpr float kPillSolidLerpPressDarkenK   = 0.30f;
constexpr float kPillSolidLerpPressAlphaBoost = 0.10f;

// ─── Glass policy constants ───────────────────────────────────
// Disabled glass pills and labels dim by the same factors the Gradient variant and the
// toolbar labels already use, so a disabled control reads the same in both styles.
constexpr float kPillGlassDisabledAlpha      = 0.45f;
constexpr float kPillGlassDisabledLabelAlpha = 0.55f;
// A pressed pill sinks: its drop shadow flattens toward this fraction of full strength.
constexpr float kPillGlassPressShadowFlatten = 0.60f;
}


// Public — see editor_pill.h. Equivalent to the prior static FillPillGradient
// in editor_chrome.cpp; moved here so editor_pill.cpp's primitive and
// editor_chrome.cpp's menu-bar-container fill can both consume one
// implementation.
void Editor_FillPillGradient(const D2D1_RECT_F& rect,
                              const D2D1_COLOR_F& topStop,
                              const D2D1_COLOR_F& bottomStop,
                              float radius)
{
    D2D1_ROUNDED_RECT rr = {rect, radius, radius};
    ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(
        {rect.left, rect.top}, {rect.left, rect.bottom}, topStop, bottomStop);
    if (grad) {
        g_rt->FillRoundedRectangle(rr, grad);
        grad->Release();
    } else {
        // Fallback: solid mid-tone average of the two stops.
        D2D1_COLOR_F mid = {(topStop.r + bottomStop.r) * 0.5f,
                            (topStop.g + bottomStop.g) * 0.5f,
                            (topStop.b + bottomStop.b) * 0.5f,
                            (topStop.a + bottomStop.a) * 0.5f};
        g_dynBrush->SetColor(mid);
        g_rt->FillRoundedRectangle(rr, g_dynBrush);
    }
}


// Public — see editor_pill.h. The single entry point for pill-button background paint.
// Replaces ~20 lines × 4 call sites with one implementation parameterized by spec + state.
// Operation order is bit-identical to the modal source:
//   1. base = spec.solidBase
//   2. hover lerp toward spec.solidHoverTarget at mix × state.hoverT (RGB: base.x = base.x
//      * (1 − k) + target.x * k; alpha: base.a = base.a + (target.a − base.a) * k)
//   3. press: RGB darken by (1 − darkenK × pressT); alpha BOOST by (1 + alphaBoost ×
//      pressT), clamped to 1.0
//   4. if isDisabled: × 0.45 alpha (Gradient parity; modal doesn't use it today but the
//      field is part of the shared state)
//   5. × state.fade
//   6. skip paint when alpha ≤ 0
//
// Press uses BOOST (modal's choice) — popup's row press uses FLOOR (editor_popup.cpp
// DrawRow); the primitive deliberately does NOT arbitrate the FLOOR-vs-BOOST divergence
// (popup does not route through this primitive). See the SolidLerp policy-constant block
// above.
static void DrawSolidLerp(const PillBackgroundSpec& spec,
                          const PillBackgroundState& state) {
    D2D1_COLOR_F base = spec.solidBase;
    if (state.hoverT > 0.0f) {
        const float k = kPillSolidLerpHoverMix * state.hoverT;
        base.r = base.r * (1.0f - k) + spec.solidHoverTarget.r * k;
        base.g = base.g * (1.0f - k) + spec.solidHoverTarget.g * k;
        base.b = base.b * (1.0f - k) + spec.solidHoverTarget.b * k;
        base.a = base.a + (spec.solidHoverTarget.a - base.a) * k;
    }
    if (state.pressT > 0.0f) {
        const float k = kPillSolidLerpPressDarkenK * state.pressT;
        base.r = base.r * (1.0f - k);
        base.g = base.g * (1.0f - k);
        base.b = base.b * (1.0f - k);
        base.a = std::min(1.0f,
                          base.a * (1.0f + kPillSolidLerpPressAlphaBoost
                                          * state.pressT));
    }
    if (state.isDisabled) base.a *= 0.45f;
    base.a *= state.fade;
    if (base.a <= 0.0f) return;

    D2D1_ROUNDED_RECT rr = {spec.rect, spec.radius, spec.radius};
    g_dynBrush->SetColor(base);
    g_rt->FillRoundedRectangle(rr, g_dynBrush);
}

// ─── Glass variant ────────────────────────────────────────────

static D2D1_COLOR_F LerpColor(D2D1_COLOR_F a, const D2D1_COLOR_F& b, float t) {
    a.r += (b.r - a.r) * t;  a.g += (b.g - a.g) * t;
    a.b += (b.b - a.b) * t;  a.a += (b.a - a.a) * t;
    return a;
}

static EditorShadow LerpShadow(EditorShadow a, const EditorShadow& b, float t) {
    a.offsetY += (b.offsetY - a.offsetY) * t;
    a.blur    += (b.blur    - a.blur)    * t;
    a.alpha   += (b.alpha   - a.alpha)   * t;
    return a;
}

static EditorGlassRecipe LerpGlass(EditorGlassRecipe a, const EditorGlassRecipe& b, float t) {
    if (t <= 0.0f) return a;
    a.fillTop          = LerpColor(a.fillTop,          b.fillTop,          t);
    a.fillBottom       = LerpColor(a.fillBottom,       b.fillBottom,       t);
    a.edge             = LerpColor(a.edge,             b.edge,             t);
    a.innerTopLight    = LerpColor(a.innerTopLight,    b.innerTopLight,    t);
    a.innerBottomShade = LerpColor(a.innerBottomShade, b.innerBottomShade, t);
    a.dropFar          = LerpShadow(a.dropFar,  b.dropFar,  t);
    a.dropNear         = LerpShadow(a.dropNear, b.dropNear, t);
    return a;
}

// The white pill shows when the spec asks for it, and for a toggle only while it is on.
static bool GlassShowsPrimary(const PillBackgroundSpec& spec, const PillBackgroundState& state) {
    return spec.glassPrimary && (!spec.glassToggle || state.isActive);
}

static void DrawGlassPill(const PillBackgroundSpec& spec,
                          const PillBackgroundState& state,
                          const EditorTheme& theme)
{
    float fade = state.fade * (state.isDisabled ? kPillGlassDisabledAlpha : 1.0f);
    const bool primary = GlassShowsPrimary(spec, state);

    EditorGlassRecipe recipe;
    if (primary) {
        recipe = theme.surfaceActive;
    } else if (spec.zeroAlphaIdle) {
        // Menu titles: nothing at idle; the pill fades in on hover and holds while open.
        recipe = theme.surfacePill;
        fade *= state.isActive ? 1.0f : state.hoverT;
    } else if (spec.glassToggle) {
        // Three states. On: the bright toggle glass, white label. Off: a plain pill (still
        // reads as clickable) with a grey label. Unavailable: the off pill dimmed by
        // isDisabled above.
        recipe = state.isActive
                     ? theme.surfaceToggleOn
                     : LerpGlass(theme.surfacePill, theme.surfacePillHover, state.hoverT);
    } else {
        recipe = LerpGlass(theme.surfacePill, theme.surfacePillHover, state.hoverT);
    }
    if (fade <= 0.0f) return;

    if (state.pressT > 0.0f) {
        const float k = 1.0f - kPillGlassPressShadowFlatten * state.pressT;
        recipe.dropFar.alpha  *= k;
        recipe.dropNear.alpha *= k;
    }

    const float radius = Editor_PillRadius(spec.rect);
    Editor_DrawGlass(spec.rect, radius, recipe, fade);

    // The white pill's soft inner shade along the bottom: clear above, the theme's shade
    // color at the bottom edge, over EditorDepth::activeInner's offset plus half its blur.
    if (primary && theme.activeInnerShade.a > 0.0f) {
        const float depth = EditorDepth::activeInner.offsetY + 0.5f * EditorDepth::activeInner.blur;
        D2D1_COLOR_F clear = theme.activeInnerShade;  clear.a = 0.0f;
        ID2D1LinearGradientBrush* grad = MakeAlphaRampBrush(
            {spec.rect.left, spec.rect.bottom - depth}, {spec.rect.left, spec.rect.bottom},
            clear, theme.activeInnerShade);
        if (grad) {
            grad->SetOpacity(fade);
            g_rt->FillRoundedRectangle({spec.rect, radius, radius}, grad);
            grad->Release();
        }
    }
}

D2D1_COLOR_F Editor_PillButton_LabelColor(const PillBackgroundSpec& spec,
                                          const PillBackgroundState& state,
                                          const EditorTheme& theme)
{
    D2D1_COLOR_F c;
    if (GlassShowsPrimary(spec, state)) {
        c = theme.activeText;
    } else if (spec.glassToggle && !state.isActive) {
        // Off toggles sit grey and brighten under the pointer.
        c = LerpColor(theme.chromeTextSecondary, theme.chromeText, state.hoverT);
    } else {
        c = theme.chromeText;
    }
    if (state.isDisabled) c.a *= kPillGlassDisabledLabelAlpha;
    c.a *= state.fade;
    return c;
}


void Editor_PillButton_DrawBackground(const PillBackgroundSpec& spec,
                                       const PillBackgroundState& state,
                                       const EditorTheme& theme)
{
    if (spec.variant == PillVariant::SolidLerp) {
        DrawSolidLerp(spec, state);
        return;
    }
    if (spec.variant == PillVariant::Glass) {
        DrawGlassPill(spec, state, theme);
        return;
    }
    // PillVariant::Gradient is the only other variant today.
    if (spec.variant != PillVariant::Gradient) {
        return;  // unimplemented variant — silent no-op
    }

    // Resolve gradient stops. Active state jumps to ActiveGrad; idle/hover
    // lerps from IdleGrad → HoverGrad by hoverT. Menu bar exception:
    // zeroAlphaIdle skips idle stops entirely (lerps from 0 → HoverGrad)
    // because the chassis container fill paints the idle look.
    D2D1_COLOR_F top, bot;
    if (state.isActive) {
        top = theme.toolbarPillActiveGrad.gradStops[0].color;
        bot = theme.toolbarPillActiveGrad.gradStops[1].color;
    } else {
        const D2D1_COLOR_F& hoverTop = theme.toolbarPillHoverGrad.gradStops[0].color;
        const D2D1_COLOR_F& hoverBot = theme.toolbarPillHoverGrad.gradStops[1].color;
        if (spec.zeroAlphaIdle) {
            // Menu bar exception: lerp from 0 (idle exception) toward hover stops. Idle
            // paints nothing; hover fades in cleanly.
            const float topA = hoverTop.a * state.hoverT;
            const float botA = hoverBot.a * state.hoverT;
            top = {1.0f, 1.0f, 1.0f, topA};
            bot = {1.0f, 1.0f, 1.0f, botA};
        } else {
            // Standard idle → hover lerp via the idle gradient stops.
            const D2D1_COLOR_F& idleTop = theme.toolbarPillIdleGrad.gradStops[0].color;
            const D2D1_COLOR_F& idleBot = theme.toolbarPillIdleGrad.gradStops[1].color;
            top = {1.0f, 1.0f, 1.0f, idleTop.a + (hoverTop.a - idleTop.a) * state.hoverT};
            bot = {1.0f, 1.0f, 1.0f, idleBot.a + (hoverBot.a - idleBot.a) * state.hoverT};
        }
    }

    // Disabled state multiplies stop alphas by 0.45 (visual "unavailable").
    // Then outer fade multiplies every stop alpha. Order matters for
    // pixel-identity with the prior call sites: disabled first, fade last.
    if (state.isDisabled) {
        top.a *= 0.45f;
        bot.a *= 0.45f;
    }
    top.a *= state.fade;
    bot.a *= state.fade;

    // Skip paint when both alphas are zero (menu bar at idle with hoverT=0, or any surface
    // fully faded out). The skip is a no-op for the visible path; it prevents a transparent
    // gradient brush allocation in the degenerate case and matches the prior menu-bar-items
    // behavior at editor_chrome.cpp before extraction.
    if (top.a > 0.0f || bot.a > 0.0f) {
        Editor_FillPillGradient(spec.rect, top, bot, spec.radius);
    }

    // Active state hairline stroke — persistent-toggle visual reinforcement.
    // Toolbar toggle pills (Overlay/Grid/Gaps/Diff) opt in via
    // paintActiveStroke=true so the active ON state reads with both gradient
    // depth AND outline definition. Menu bar items / undo/redo / profile
    // selector skip the stroke (paintActiveStroke=false): menu bar items
    // because the OPEN dropdown is the active signal and a stroke would
    // over-emphasize; undo/redo + profile selector because they have no
    // active state at all (bool irrelevant but documented intent).
    if (state.isActive && spec.paintActiveStroke) {
        D2D1_ROUNDED_RECT rr = {spec.rect, spec.radius, spec.radius};
        D2D1_COLOR_F stroke = theme.toolbarPillActiveText;
        stroke.a *= state.fade * 0.35f;
        g_dynBrush->SetColor(stroke);
        g_rt->DrawRoundedRectangle(rr, g_dynBrush, 1.0f);
    }
}
