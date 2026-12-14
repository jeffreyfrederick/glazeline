// editor_design_system.h Glazeline Editor — design system foundation
//
// Single source of truth for spacing, sizing, radii, strokes, and the color/gradient
// helpers that all editor components reference.
//
// =============================================================================
// STRICTNESS RULE
// =============================================================================
//
// Every spacing/sizing value in editor_*.cpp and editor_*.h MUST come from the tokens
// defined in this file. Raw numeric literals representing spacing/sizing decisions are bugs
// and should be migrated to token references.
//
// EXCEPTIONS (allowed raw literals):
//   - Stroke widths via EditorStroke (1.0 / 1.5 / 2.0)
//   - Corner radii via EditorRadius
//   - Animation durations / timings (seconds, ms — different domain)
//   - Color alpha values (0.0–1.0)
//   - Geometric ratios (e.g., 0.5 for centering)
//   - Calculations derived from tokens (e.g., EditorSpacing::s8 * 2.0f if that math is
//     meaningful)
//
// If a value doesn't fit the scale, the DESIGN is wrong, not the scale. Reconsider the
// visual decision before adding an exception.
//
// =============================================================================
// CONTENT-EDITOR EXEMPTIONS
// =============================================================================
//
// Cyan is purged from editor chrome EXCEPT for:
//   - th.contentChipSelectionOutline
//   - chipFillAsset family (predates the purge; content-domain)
//
// No other cyan is allowed in editor chrome.
//
// =============================================================================

#pragma once

#include <d2d1.h>
#include <initializer_list>
#include "../scene_types.h"   // for ColorSpec


// =============================================================================
// SPACING PRIMITIVES — 8pt scale (Apple HIG style)
// =============================================================================
//
// Every spacing value in the editor must come from this set. The values
// double progressively for visual rhythm. Use semantic aliases below in
// component code; use these primitives only when no semantic alias fits.

namespace EditorSpacing {
    constexpr float s4   = 4.0f;
    constexpr float s8   = 8.0f;
    constexpr float s12  = 12.0f;   // 4-grid intermediate (allowed)
    constexpr float s16  = 16.0f;
    constexpr float s24  = 24.0f;
    constexpr float s32  = 32.0f;
    constexpr float s48  = 48.0f;
    constexpr float s64  = 64.0f;
}


// =============================================================================
// STROKE WIDTHS — sub-pixel rendering decisions, separate concept
// =============================================================================
//
// Strokes are visual weight, not layout. They live outside the 8pt grid.

namespace EditorStroke {
    constexpr float hairline = 1.0f;   // 1px lines and outlines (default)
    constexpr float thin     = 1.5f;   // caret bars, light strokes
    constexpr float medium   = 2.0f;   // emphasized borders
}


// =============================================================================
// CORNER RADII
// =============================================================================
//
// sm   — tight chips, small pills, swatches
// md   — standard panels, large pills, transient surfaces (popups, color picker)
// lg   — substantive surfaces (modals, font picker, dock window content)

namespace EditorRadius {
    constexpr float sm = 4.0f;
    constexpr float md = 8.0f;
    constexpr float lg = 12.0f;
}


// =============================================================================
// COMPONENT SIZES — heights and widths for repeating elements
// =============================================================================
//
// Snap to 8pt where reasonable; documented exceptions for icon-anchored values.

namespace EditorSize {
    constexpr float controlHeight   = 32.0f;   // buttons, pills, inputs
    constexpr float titlebarHeight  = 40.0f;   // chrome strip height (toolbar, dock window titlebar)
    constexpr float chipHeight      = 24.0f;   // inline + standalone chips
    constexpr float footerStrip     = 48.0f;   // Cancel/OK bottom strip
    constexpr float headerStrip     = 32.0f;   // text-window header inside content panel
    constexpr float ncButtonWidth   = 48.0f;   // ORPHAN — minted for dock NC buttons; superseded by
                                                // the macOS-translation redesign
                                                // (traffic-light circles, diameter 12,
                                                // dock-local geometry). Retained because
                                                // design-system tokens outlive their
                                                // original consumers (any future
                                                // Windows-style NC surface would re-consume
                                                // these).
    constexpr float ncButtonHeight  = 36.0f;   // ORPHAN — see ncButtonWidth.
    constexpr float fieldHeight     = 24.0f;   // InspectorField default height
    // Inspector panel width. Promoted to foundation because shell-right reserve derives
    // from it cross-file in editor_shell.h.
    constexpr float inspectorWidth  = 304.0f;
    // Toggle button box dimension. Foundation token because toggle box is a real component
    // dimension consumed by inspector toggle widgets.
    constexpr float toggleBoxSize   = 16.0f;
}


// =============================================================================
// SEMANTIC ALIASES — purpose-named spacing tokens
// =============================================================================
//
// Use these in component code instead of EditorSpacing primitives where
// possible. Names convey intent; values may be retuned globally.

namespace EditorSemantic {
    // Gaps between elements
    constexpr float gapInline      = EditorSpacing::s4;    // inside a chip/button
    constexpr float gapTight       = EditorSpacing::s8;    // between related elements
    constexpr float gapStandard    = EditorSpacing::s12;   // default between elements in a row
    constexpr float gapSection     = EditorSpacing::s16;   // between sections within a panel

    // Padding within containers
    constexpr float paddingControl = EditorSpacing::s8;    // inside buttons, pills, chips
    constexpr float paddingPanel   = EditorSpacing::s16;   // inside panels
    constexpr float paddingWindow  = EditorSpacing::s24;   // around window-level content

    // Margins
    constexpr float marginEdge     = EditorSpacing::s12;   // panel-to-content edge

    // Canvas-facing breathing gap between any chrome surface and the editor canvas. Used by
    // every chrome shell-reserve derivation:
    //   - Toolbar bottom edge      → canvas top
    //   - Left rail right edge     → canvas left
    //   - Inspector left edge      → canvas right
    //   - Status strip top edge    → canvas bottom
    //
    // Window-edge gaps (chrome-to-window-frame) are tracked separately by each component's
    // window-edge constant (kInspectorRightGapPx, kToolRailLeftGapPx,
    // kStatusStripBottomGapPx, and toolbar top gap which currently uses gapTight).
    //
    // Window-edge gap consistency is flagged for a separate audit (toolbar currently uses
    // 8/8 symmetric breathing; rail/status/inspector use 4 at window edge). Decision
    // deferred to a future slice; mixing canvas-facing consistency with window-edge
    // consistency blurs two distinct concerns, so the canvas-facing rule lands first.
    constexpr float gapChromeToCanvas = EditorSpacing::s8;
}


// =============================================================================
// COLOR / GRADIENT HELPERS
// =============================================================================
//
// Hex/Solid/Linear/Stop construct ColorSpec values inline without D2D
// ceremony. Component theme blocks use these to declare colors/gradients
// in a single readable line each.
//
// Examples:
//
//   Solid(Hex(0x171717, 0.92))                // panel fill at 92% opacity
//   Solid(Hex(0xFFFFFF, 0.10))                // hairline at 10% white
//   Linear(180.0f, {                          // vertical pill gradient
//       Stop(0.0f, Hex(0xFFFFFF, 0.07)),
//       Stop(1.0f, Hex(0xFFFFFF, 0.03))
//   })

// 0xRRGGBB → D2D1_COLOR_F. Optional alpha 0.0–1.0 (default 1.0).
inline constexpr D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.0f) {
    return D2D1_COLOR_F{
        ((rgb >> 16) & 0xFF) / 255.0f,
        ((rgb >>  8) & 0xFF) / 255.0f,
        ((rgb >>  0) & 0xFF) / 255.0f,
        a
    };
}

// Convenience: solid color as ColorSpec.
//
// Aggregate-init via 4 fields: solid, gradStops (empty), gradAngle, isGradient.
// Trailing stopIds defaults to {} which is correct for helper-constructed
// ColorSpec (only ParseColorSpec populates stopIds; runtime construction
// doesn't need them).
inline ColorSpec Solid(D2D1_COLOR_F c) {
    return ColorSpec{ c, {}, 90.0f, false };
}

// Convenience: gradient stop construction.
//
// Returns D2D1_GRADIENT_STOP for use in Linear(...) initializer lists. Not constexpr —
// D2D1_GRADIENT_STOP brace-init behavior in constexpr context is not proven in this SDK;
// inline is sufficient and matches runtime construction patterns at
// editor_inspector_pickers.cpp.
inline D2D1_GRADIENT_STOP Stop(float position, D2D1_COLOR_F color) {
    return D2D1_GRADIENT_STOP{ position, color };
}

// Linear gradient as ColorSpec.
//
// angleDeg follows CSS convention:
//   0°    = bottom-to-top
//   90°   = left-to-right
//   180°  = top-to-bottom (most common for "depth" effects)
//   270°  = right-to-left
//
// Note: the solid field is left at D2D1_COLOR_F{0,0,0,0} (transparent
// black) for gradient ColorSpec. Consumers correctly key on isGradient
// before reading solid, so this is safe. MakeGradBrush returns the
// gradient brush directly; CsBrush dispatches via isGradient.
inline ColorSpec Linear(float angleDeg,
                        std::initializer_list<D2D1_GRADIENT_STOP> stops)
{
    return ColorSpec{
        D2D1_COLOR_F{},
        std::vector<D2D1_GRADIENT_STOP>(stops.begin(), stops.end()),
        angleDeg,
        true
    };
}


// =============================================================================
// ANIMATION TIMINGS — interaction-domain values, not spacing
// =============================================================================
//
// Component theme blocks reference these for hover/press/open/close pacing.

namespace EditorTiming {
    // Standard fades
    constexpr float hoverFadeSec       = 0.10f;   // pill / row / button hover-in
    constexpr float pressFadeSec       = 0.08f;   // press depression
    constexpr float focusFadeSec       = 0.12f;   // window-body focus state change
                                                   // (UNCONSUMED no live caller —
                                                   // pre-provisioned for the future
                                                   // window-body-focus surface)

    // Open / close
    constexpr float popupOpenSec       = 0.16f;
    constexpr float popupCloseSec      = 0.12f;
    constexpr float modalOpenSec       = 0.26f;
    constexpr float modalCloseSec      = 0.26f;   // UNCONSUMED — modal currently uses
                                                   // modalOpenSec symmetrically for both directions;
                                                   // close-side token pre-provisions an asymmetric
                                                   // affordance modal doesn't need today.
    constexpr float warpOpenSec        = 0.30f;   // dock window cross-window warp +
                                                   // editor_content_panel.cpp warp tween
    constexpr float warpCloseSec       = 0.30f;

    // Pulse / blink rates (radians per second)
    constexpr float focusPulseRate     = 8.0f;    // InspectorField background focus pulse
                                                   // (caretBreathRate below ALIASES this)
    constexpr float caretBlinkRate     = 4.5f;    // text caret blink (FontPicker search input)
    constexpr float selectionPulseRate = 4.0f;    // EditorOverlay selection halo pulse

    // ─── Caret regimes ──────────────────────────
    //
    // BREATH — committed-value carets (inspector field, hex row, content-
    //   panel body edit). Caret persists with a high alpha floor so it
    //   reads as "alive, editing a real value". Rate ALIASES focusPulseRate
    //   above so the field bg's breath and the caret's counter-phase stay
    //   STRUCTURALLY locked — retuning focusPulseRate flows to both bg and
    //   caret together. Floor 0.70 → caret alpha sweeps [0.70, 1.00].
    //
    // BLINK — filter/search carets (font picker search input). Caret sweeps
    //   wide and visibly blinks — reads as "type to filter, not edit". No
    //   bg-coupling obligation (search input's bg is non-breathing). Floor
    //   0.25 → caret alpha sweeps [0.25, 1.00].
    //
    // Both floors live in EditorTiming despite technically being alphas not timings —
    // they're animation parameters paired with their rates, and splitting them across
    // namespaces would worsen discoverability.
    constexpr float caretBreathRate    = focusPulseRate;   // 8.0 rad/s, ALIAS
    constexpr float caretBreathFloor   = 0.70f;
    constexpr float caretBlinkFloor    = 0.25f;

    // ─── Row press-darken (FLOOR family — completion) ─
    //
    // Used by surfaces that paint INDIVIDUAL ROWS with an animated press visual (popup menu
    // rows, font picker list rows). Formula at the consumer:
    //   bg = th.toolbarPillHoverBg
    //   bg.rgb *= (1 − rowPressDarkenK · pressT)
    //   bg.a   = max(bg.a, rowPressAlphaFloorBase + rowPressAlphaFloorSlope · pressT)
    //   bg.a   *= fade
    //   draw FillRectangle(rowRect, bg)
    // PLUS a 1-px label-rect depression: textY += rowPressDepressPx · pressT. Press-fade
    // duration sourced from pressFadeSec above (shared with modal).
    //
    // The ALPHA FLOOR is load-bearing: th.toolbarPillHoverBg has very low alpha (~0.10), so
    // without lifting it on press the darkened RGB would be barely visible against the
    // panel glass beneath. The floor formula 0.10 + 0.20·pressT (= 0.10 idle → 0.30 at full
    // press) is what makes the press visible at all.
    //
    // INTENTIONAL DIVERGENCE from modal pill's BOOST formula (kPillSolidLerpPressAlphaBoost
    // in editor_pill.cpp's SolidLerp body): modal pills sit on filled chrome (toolbarPillBg
    // or kModalPrimaryFill, both more opaque than rowBg) and need α × (1 + 0.10·pressT) — a
    // multiplicative boost — because their starting alpha is already high enough that the
    // BG darken reads as a "press" without lifting alpha further. Rows sit on translucent
    // panel glass and need the alpha FLOOR to even render the darken visibly. The two
    // formulas are tuned to their substrates; no primitive-side reconciliation needed (rows
    // do not route through PillButton; pills do not route through DrawRow).
    constexpr float rowPressDarkenK         = 0.30f;
    constexpr float rowPressAlphaFloorBase  = 0.10f;
    constexpr float rowPressAlphaFloorSlope = 0.20f;
    constexpr float rowPressDepressPx       = 1.0f;

    // Other
    constexpr float editorHoverFadeSec   = 0.12f;  // EditorOverlay hover ghost
    constexpr float editorSelectFadeSec  = 0.18f;  // EditorOverlay selection halo
}
