// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor pill primitive.
//
// Reusable background-paint primitive for pill-shaped interactive surfaces. Extracted from
// editor_chrome.cpp's drawPill / drawIconBtn / profile selector / menu-bar-item paint state
// machine — four sites that were paint-equivalent modulo per-consumer state config.
//
// : "Extract PillButton as a primitive used by toolbar pills, modal pills, dock window
// pills (when built), and any other pill-shaped interactive elements."
//
// : "pill family unified principle locked, API deferred" — this slice resolves the API.
//
// ─── Scope ─────────────────────────────────────────────────────────────────
//
// The primitive owns BACKGROUND PAINT + STATE MACHINE only. Each caller owns:
//   • The hover-T storage (per-slot float in the caller's lookup table — keeps hit-test and
//     paint in lockstep without the primitive needing to know about slots)
//   • Label / icon / chevron content paint (varies per consumer — text vs SVG bitmap vs
//     label+chevron — too divergent to subsume)
//   • Hit-rect publishing (the caller's hit table receives the rect with the caller's own
//     cmd / dispatch identifier)
//
// The primitive paints: rounded rect at the spec'd radius, gradient stops derived from
// theme tokens (toolbarPillIdleGrad / HoverGrad / ActiveGrad), optional 1px active hairline
// stroke. That's it.
//
// ─── Variant model ─────────────────────────────────────────────────────────
//
// PillVariant locks the rendering model. This slice ships Gradient only; SolidLerp is
// reserved for a future modal-migration sub-slice that either adds the variant or migrates
// modal to gradient (visual change). The reservation documents intent without committing
// implementation.
//
// ─── Pixel-identity contract ───────────────────────────────────────────────
//
// The primitive's output is byte-identical to the four pre-extraction call sites at every
// state combination (idle, hover lerp at intermediate hoverT, active, disabled, fade
// tween). Two consumer-specific behaviors preserved via spec flags:
//
//   • zeroAlphaIdle    — menu bar items skip idle paint because the menu container fill
//     already paints the idle chassis; a per-item idle gradient would double-light.
//   • paintActiveStroke — toolbar toggle pills paint a 1px hairline on active state
//     (persistent toggle reinforcement); menu bar items, undo/redo, profile selector all
//     skip it (transient or stateless surfaces).
//
// Future pill consumers (dock window, etc.) choose these flags based on their semantic. The
// two are independent.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

struct EditorTheme;   // forward — full def in editor_theme.h


// Rendering model variants.
//   Gradient  — toolbar pill family: vertical gradient stops sourced from
//               theme tokens (toolbarPillIdleGrad / HoverGrad / ActiveGrad).
//               Hover lerps stops; active jumps; optional 1px hairline.
//   SolidLerp — modal pill family: solid base
//               fill, hover lerps RGB+α toward solidHoverTarget, press
//               applies an RGB darken + α boost. Caller passes the base
//               and hover-target colors via PillBackgroundSpec so the
//               primitive stays palette-neutral (modal picks primary vs
//               neutral fills caller-side; the primitive does not own
//               that policy).
//
// Why the two variants stay separate (not unified to one model): toolbar pills want
// gradient depth against the bright toolbar chassis; modal pills want flat solid fills
// against the dim modal panel. Forcing one model on both would be a visual decision
// orthogonal to the primitive's state vocabulary. The variant axis keeps that decision
// honest.
//
// isFocused is deliberately NOT a primitive state: the modal focus ring is OUTSIDE the pill
// rect (offset + larger radius) and uses an accent color independent of the pill body.
// Painting it primitive-side would couple the primitive to a specific surface's focus
// geometry. Callers that want a focus ring paint it themselves AFTER the primitive call.
enum class PillVariant {
    Gradient,
    SolidLerp,
};


// Per-frame state advanced by the caller. The primitive does NOT own
// animation state — caller's per-slot storage owns hoverT so hit routing
// and paint stay in lockstep (caller maps slot → rect → hoverT in its own
// lookup table; primitive consumes the resolved values).
struct PillBackgroundState {
    float hoverT;      // 0..1, eased (caller applies Editor_EaseOutCubic
                       // before passing in — or skip easing; the primitive
                       // only does linear lerp between idle and hover stops)
    bool  isActive;    // jumps to active gradient stops (e.g., toolbar
                       // toggle ON state, menu bar dropdown OPEN state)
    bool  isDisabled;  // multiplies stop alphas by 0.45 (visual "unavailable"
                       // signal; caller still owns hit-rect dispatch gating)
    float fade;        // outer surface fade (0..1) — slide-in/out tween of
                       // the host chrome surface; multiplies every stop alpha

    // SolidLerp consumers pass an animated press value (0..1, eased) so the primitive can
    // apply modal's BOOST-style press darken + alpha lift on top of the hover lerp.
    // Gradient variant IGNORES pressT — toolbar pills have no press visual today. Default 0
    // keeps the four existing toolbar callers byte-identical.
    float pressT = 0.0f;
};


// Pill-shape geometry + variant config. Caller computes rect (including
// any inset for container-relative rendering) and chooses behavior flags
// per surface semantic.
struct PillBackgroundSpec {
    D2D1_RECT_F rect;
    float       radius;           // height/2 for true pills; smaller for
                                  // menu-item-style rounded rectangles
    PillVariant variant;          // Gradient or SolidLerp

    // Menu bar exception: skip idle paint when both gradient stops would be zero-alpha.
    // Menu bar container fill paints the chassis; a per-item idle would double-light. False
    // for all surfaces that sit directly on the toolbar panel (no chassis under them).
    // Gradient-only flag — SolidLerp ignores it.
    bool        zeroAlphaIdle;

    // Persistent-state hairline reinforcement. True for surfaces where
    // active state is "this toggle is ON" (toolbar Overlay/Grid/Gaps/Diff
    // — the stroke reinforces the ON state visually). False for surfaces
    // where active state is "dropdown is OPEN" (menu bar items — the open
    // dropdown is the active signal; a stroke would over-emphasize) OR
    // surfaces with no active state at all (undo/redo, profile selector
    // — bool irrelevant in practice but set explicitly false for
    // documentation).
    //
    // Future consumers (dock window pills, etc.) choose based on whether
    // their active state is a persistent toggle or a transient open-state.
    // Gradient-only flag — SolidLerp ignores it.
    bool        paintActiveStroke;

    // SolidLerp variant fill recipe. solidBase is the idle RGBA; solidHoverTarget is what
    // hoverT lerps TOWARD (RGB lerp + alpha lerp, mix = kPillSolidLerpHoverMix *
    // state.hoverT). Caller decides primary vs neutral by choosing solidBase +
    // solidHoverTarget appropriately (e.g. modal picks kModalPrimaryFill for primary pills,
    // th.toolbarPillBg for neutral; both pick th.toolbarPillHoverBg as the hover target).
    // The primitive does NOT own the primary/neutral policy — it consumes the colors the
    // caller resolved. Defaults {0,0,0,0} make these inert for Gradient consumers (the four
    // existing toolbar call sites stay byte-identical with no aggregate-init changes).
    D2D1_COLOR_F solidBase        = {0.0f, 0.0f, 0.0f, 0.0f};
    D2D1_COLOR_F solidHoverTarget = {0.0f, 0.0f, 0.0f, 0.0f};
};


// Paint a pill-shape rounded rect with a vertical gradient fill via the
// stops at brushPoints (top-left → bottom-left axis). Top stop renders at
// y = rect.top; bottom stop at y = rect.bottom. Falls back to a solid
// mid-tone if the gradient brush allocation fails (D2D out-of-memory or
// device lost — same defensive posture as other gradient sites).
//
// Public so editor_chrome.cpp's menu-bar-container fill (which is NOT a
// pill button, just a chassis surface that happens to want a pill-shape
// gradient) can consume the same primitive without recreating the logic.
void Editor_FillPillGradient(const D2D1_RECT_F& rect,
                              const D2D1_COLOR_F& topStop,
                              const D2D1_COLOR_F& bottomStop,
                              float radius);


// Paint the pill background per spec + state, consuming theme gradient
// tokens. Caller paints contents (label / icon / chevron) on top of the
// painted background and publishes its own hit rect to its own lookup
// table. The primitive does not touch hit state, content rendering, or
// the caller's animation timers.
void Editor_PillButton_DrawBackground(const PillBackgroundSpec& spec,
                                       const PillBackgroundState& state,
                                       const EditorTheme& theme);
