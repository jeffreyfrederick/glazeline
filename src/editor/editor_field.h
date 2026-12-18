// ────────────────────────────────────────────────────────────────────────────
// Glazeline — shared inspector-field visual vocabulary (Part 2).
//
// The recessed-lozenge look the inspector's editable fields wear — solid base fill +
// vertical depth gradient + flat perimeter stroke + shiny top-edge highlight + focus-pulse
// — was implemented as the `drawFieldBackground` lambda inside RenderInspectorPanel,
// capturing local render state and so uncallable from anywhere else. Two other surfaces
// have since wanted the same identity: the font picker's search input (which copied the
// color tokens as a Tier-A stopgap, see editor_font_picker.cpp) and now the gradient
// editor's bar / handles / angle disc. This module is the planned extraction: the tokens,
// the focus-pulse, the visual-state enum, and the rounded-rect background painter live here
// as a free function any editor surface can call.
//
// Behavior is byte-identical to the former lambda — only the home changed. The text-editing
// box (drawFocusedFieldBox) stays in editor_inspector.cpp: it's coupled to the edit state
// (s_edit buffer/caret/selection) and is not part of the shared background vocabulary; it
// simply calls into Editor_Field_DrawBackground for its lozenge.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

// Four-state field model (the resting/visual axis; FOCUS is the orthogonal
// pulse axis passed separately to the painter):
//                        PULSE (focused)   SHINE (Layer B drawn)
//   Disabled              —                 no
//   EnabledInherited      yes (fill only)   no
//   EnabledSet            yes (fill+layer)  yes
enum class InspectorFieldVisualState { Disabled, EnabledInherited, EnabledSet };

// ─── Field shape / stroke geometry ─────────────────────────────────────────
constexpr float kInsFieldCornerRadius          = 7.5f;
constexpr float kInsFieldStrokeWidth           = 1.0f;
// Top-edge highlight (Layer B of the enabled-state stroke).
//   - Band  = the visible vertical extent of the highlight at the rect top.
//   - Stroke thickness must be >= Band so the clipped rounded-rect stroke
//     fully fills the visible band.
constexpr float kInsFieldTopHighlightBand      = 2.0f;
constexpr float kInsFieldTopHighlightThickness = 2.0f;

// ─── Focus pulse ────────────────────────────────────────────────────────────
constexpr float kFocusPulseRate = 8.0f;   // rad/s ≈ 0.78s period
// Peak brightness scale (1.0 → 1.0 + amp) applied to BOTH the fill's
// gradient-bottom stop (kInsFieldGradBotEnabled #666666) AND the top
// highlight's center color (kInsFieldTopHighlightCenter #D3D3D3) on the same
// cosine cycle. Modulating the fill is the visibility lever — the highlight
// alone is too thin to read at low amplitude. 0.4 keeps the breath clearly
// visible without being distracting while typing.
constexpr float kFocusPulseAmp  = 0.4f;

// ─── Editing-caret geometry ────────────────────────────────────────────────
// Hoisted from editor_inspector.cpp so the ColorPicker hex row can clone the field's caret
// render without duplicating these. Originally owned by drawFocusedFieldBox; now part of
// the shared field-family vocabulary alongside the focus pulse.
//
//   kInsCaretInsetY: top + bottom inset → 24-px field − 2×7 = 10-px caret
//     bar, vertically centered with g_fmtInspectorValue's PARAGRAPH_ALIGNMENT
//     _CENTER glyph block. Reads as a tidy bar matching the digits, not a
//     tall line spanning the lozenge.
//   kCaretWidth: 2-px bar. Visibly thicker than a typical 1-px caret; gives
//     real presence against the lozenge fill + scrolling value text.
//
// Caret cadence (rate + floor) lives in EditorTiming — inspector field + hex row caret are
// BREATH-regime and source EditorTiming::caretBreathRate / caretBreathFloor. Counter-phase
// to the field bg breath:
//        bg formula      t   = 0.5*(1 − cos θ)  range 0 → 1, bright at θ=π
//        caret formula   t_c = 0.5*(1 + cos θ)  range 1 → 0, bright at θ=0
//     where θ = g_animTime × caretBreathRate (== focusPulseRate by alias).
//     The two are locked in opposition — bg brightest exactly when caret is
//     dimmest and vice versa. caretBreathFloor keeps the caret CLEARLY
//     VISIBLE at its dim end; this is a BREATH, not a blink.
constexpr float kInsCaretInsetY     = 7.0f;
constexpr float kCaretWidth         = 2.0f;

// ─── Field color tokens ─────────────────────────────────────────────────────
// All RGB literals are SVG #RRGGBB / 255.0f; alpha encodes the gradient
// "@ 0.5 opacity" overlay convention from the SVG export.
constexpr D2D1_COLOR_F kInsFieldBaseFill           = { 0x16/255.0f, 0x16/255.0f, 0x16/255.0f, 1.0f }; // #161616
constexpr D2D1_COLOR_F kInsFieldGradTopDisabled    = { 0.0f,        0.0f,        0.0f,        0.5f }; // #000000 @ 0.5
constexpr D2D1_COLOR_F kInsFieldGradBotDisabled    = { 0x66/255.0f, 0x66/255.0f, 0x66/255.0f, 0.5f }; // #666666 @ 0.5
constexpr D2D1_COLOR_F kInsFieldGradTopEnabled     = { 0x14/255.0f, 0x14/255.0f, 0x14/255.0f, 0.5f }; // #141414 @ 0.5
constexpr D2D1_COLOR_F kInsFieldGradBotEnabled     = { 0x66/255.0f, 0x66/255.0f, 0x66/255.0f, 0.5f }; // #666666 @ 0.5
constexpr D2D1_COLOR_F kInsFieldStrokeDisabled     = { 0x51/255.0f, 0x51/255.0f, 0x51/255.0f, 1.0f }; // #515151
constexpr D2D1_COLOR_F kInsFieldStrokeEnabled      = { 0x58/255.0f, 0x58/255.0f, 0x58/255.0f, 1.0f }; // #585858 (Layer A)
constexpr D2D1_COLOR_F kInsFieldTopHighlightCenter = { 0xD3/255.0f, 0xD3/255.0f, 0xD3/255.0f, 1.0f }; // #D3D3D3 (Layer B center)

// Current focus-pulse brightness scale (1.0 .. 1.0+kFocusPulseAmp), driven by
// g_animTime. Single source of truth for the field family's breath — the
// background painter and any composed surface (gradient handles) read it so
// they pulse in phase.
float Editor_Field_FocusPulse();

// Disabled fields draw at this fraction of their normal alpha (glass style).
constexpr float kInsFieldDisabledAlpha = 0.5f;

// Paint the field background into `rect` in the redesign's glass style: a sunk-in well
// (theme.surfaceWell via Editor_DrawWell), pill-shaped for one-line fields and capped at
// EditorRadius::lg for taller boxes. State shows in the edge: inherited keeps the well's
// faint edge, EnabledSet uses theme.fieldSetEdge, and `focused` breathes the edge toward
// theme.fieldFocusEdge on Editor_Field_FocusPulse. Disabled dims the whole well. `fade` is
// the host surface's open-tween alpha (1.0 when fully open).
//
// strokeOverride: optional edge color that replaces the state-derived edge. Introduced for
// the font picker search input's accent-bordered "always-focused" look.
//
// The kInsField* fill / gradient / stroke colors above describe the previous lozenge look;
// they remain only for surfaces that still paint it themselves (picker raised buttons,
// gradient handles, grid matrix) until those move to the glass style.
void Editor_Field_DrawBackground(const D2D1_RECT_F& rect,
                                 InspectorFieldVisualState st,
                                 bool focused,
                                 float fade,
                                 const D2D1_COLOR_F* strokeOverride = nullptr);

// Just the stroke layers of the field treatment — Layer A flat perimeter +
// (EnabledSet) the shiny top-edge highlight, pulse-modulated when `focused`.
// For surfaces that supply their own fill but want the field's outline (e.g.
// the gradient bar, which fills itself with the actual gradient and only
// borrows the shiny stroke). `cornerRadius` defaults to the field lozenge
// radius; pass 0 for sharp corners (the gradient bar uses sharp corners so
// stop positions read precisely at the 0% / 100% edges).
// `strokeOverride` matches Editor_Field_DrawBackground above.
void Editor_Field_DrawStroke(const D2D1_RECT_F& rect,
                             InspectorFieldVisualState st,
                             bool focused,
                             float fade,
                             float cornerRadius = kInsFieldCornerRadius,
                             const D2D1_COLOR_F* strokeOverride = nullptr);

// Pass-1 tuning — the EnabledSet "shine" (Layer B top-edge highlight) on its own, so
// surfaces that paint their own fill + stroke (badge chips, content windows) can wear the
// same glossy top arc the asset chip gets through Editor_Field_DrawStroke. Additive: draw
// it AFTER the surface's own fill + stroke. pulseScale defaults to 1.0 (static, no focus
// breathing).
void Editor_Field_DrawShine(const D2D1_RECT_F& rect,
                            float cornerRadius,
                            float fade = 1.0f,
                            float pulseScale = 1.0f);
