// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor visual vocabulary.
//
// named semantic colors used by every editor rendering pass (overlay, chrome, inspector,
// banners, labels). NOT a theme engine — just a concrete struct of D2D colors so the same
// surface vocabulary stays consistent across surfaces. The dark-cinematic theme is the only
// theme; palette switching is a deferred concern.
//
// extracted from main.cpp into its own translation unit. Type + extern declaration only;
// definition lives in editor_theme.cpp.
//
// Selection vocabulary deliberately differentiates state via multiple visual channels —
// color, outline thickness, glow extent, breathing pulse, dashed stroke — so the editor
// remains usable for color-blind authors without requiring a separate palette.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

#include "../scene_types.h"   // ColorSpec — toolbarPill*Grad gradient fields
#include "editor_design_system.h"   // EditorShadow, EditorDepth — glass recipes

// ─── Glass style recipes (editor redesign, GLAZELINE_REDESIGN.md section 5) ──
//
// A recipe is the full look of one kind of surface, so every surface of that kind draws the
// same way. Editor_DrawGlass / Editor_DrawWell (editor_surface.h) paint them. Any color with
// alpha 0 and any shadow with alpha 0 is skipped.
//
// Glass: panels, cards, pills, the chosen segment, the selected list row, the white
// "active" pill. A vertical fill, a hairline edge, a bright line along the inside top edge,
// a dark line along the inside bottom edge, and up to two drop shadows.
struct EditorGlassRecipe {
    D2D1_COLOR_F fillTop;
    D2D1_COLOR_F fillBottom;
    D2D1_COLOR_F edge;
    D2D1_COLOR_F innerTopLight;
    D2D1_COLOR_F innerBottomShade;
    EditorShadow dropFar;
    EditorShadow dropNear;
};

// Well: text fields, segmented controls, code boxes, slider tracks. Pure black, sunk in: a
// hairline edge, a dark line just inside it, an inner shadow along the top, and a faint
// light line just under the bottom edge.
struct EditorWellRecipe {
    D2D1_COLOR_F fill;
    D2D1_COLOR_F edge;
    D2D1_COLOR_F innerEdge;
    EditorShadow inner;
    D2D1_COLOR_F outerBottomLight;
};

struct EditorTheme {
    // Panel surfaces. Two intentionally-distinct families:
    //   • glassPanel     — pure-dark high-translucency panel for content
    //                      readability (breadcrumb, inspector cards). Lets
    //                      the canvas read through softly.
    //   • bannerPanel    — slightly cool-tinted near-opaque panel for floating
    //                      status banners (editor banner, future status strip).
    //                      Reads as a discrete "control surface" rather than
    //                      a content backdrop.
    D2D1_COLOR_F glassPanel;
    D2D1_COLOR_F bannerPanel;
    D2D1_COLOR_F chipBg;          // small label chip behind text
    D2D1_COLOR_F textPrimary;     // bright readable text on cool surfaces
    D2D1_COLOR_F textMuted;       // secondary detail text

    // Layout-overlay outlines.
    D2D1_COLOR_F leaf;            // leaf rect (white)
    D2D1_COLOR_F gridGuide;       // grid cell separator lines

    // Selection / interaction.
    D2D1_COLOR_F selection;       // primary selection color (cyan)
    D2D1_COLOR_F hover;           // hover ghost outline

    // Status colors — errors / snapshots / drag preview. warn{Panel,Edge,Text} removed
    // alongside the warning-only banner — the warning UI surface no longer exists.
    D2D1_COLOR_F errorPanel;
    D2D1_COLOR_F errorEdge;
    D2D1_COLOR_F errorText;
    D2D1_COLOR_F snapPanel;       // pin / diff
    D2D1_COLOR_F snapEdge;
    D2D1_COLOR_F snapMoved;
    D2D1_COLOR_F dragEdge;        // resize-preview outline (orange)
    D2D1_COLOR_F dragFill;        // resize-preview body fill
    D2D1_COLOR_F dragReadoutBg;
    D2D1_COLOR_F dragReadoutText;
    D2D1_COLOR_F dirtyPip;        // editor-banner dirty indicator (orange)
    D2D1_COLOR_F cleanPip;        // editor-banner clean indicator (cyan)

    // Inspector surface.
    D2D1_COLOR_F inspectorPanel;     // base translucent panel
    // th.inspectorEdge
    //
    // HISTORICAL NAMING — originated as the inspector-panel canvas-facing accent hairline.
    // Now serves as shared chrome perimeter accent across:
    //   - src/main.cpp — interior viewport perimeter hairline (4-sided frame around the
    //     canvas in editor mode)
    //
    // The inspector panel itself no longer paints an edge hairline (the perimeter ownership
    // migrated to the viewport frame). The token stays live because the viewport frame is
    // its sole remaining consumer.
    //
    // RENAME DEFERRED: a future cleanup slice should rename this to chromePerimeterEdge /
    // viewportFrameAccent / similar. Until then the name reflects origin, not current
    // scope.
    D2D1_COLOR_F inspectorEdge;      // viewport perimeter hairline (see block above)
    D2D1_COLOR_F inspectorHeader;    // section header text (muted-bright)
    D2D1_COLOR_F inspectorKey;       // key column text
    D2D1_COLOR_F inspectorValue;     // value column text
    D2D1_COLOR_F inspectorSeparator; // 1px row separator
    D2D1_COLOR_F inspectorAccent;    // selection-aware accent (cyan)

    // popup persistent-toggle accent. The right-click popup's checked-state left-edge
    // accent renders cyan (inspectorAccent) for transient toggles + radio-style markers
    // (profile selection). For toggles that persist across launches (Always-on-top,
    // Snap-to-edges), the accent renders in this distinct gold so the user can tell at a
    // glance which menu items will outlive the session.
    D2D1_COLOR_F popupPersistentToggleAccent;

    // shared edge color for floating panel chrome (modal, popup, font picker). Replaces
    // three duplicate file-local constexprs that were each {1,1,1,0.40}:
    // kModalPanelEdge / kPopupPanelEdge / kPickerPanelEdge.
    ColorSpec floatingPanelEdge;

    // primary / --primary-foreground, from
    // kModalPrimaryFill/Text + kStatusPrimaryFill/Text twins. Consumed by modal primary
    // pill and the status-strip Save button when dirty.
    // Action-button semantic — the cyan active-state vocabulary is reserved for
    // state/selection/focus surfaces; primary action buttons get this neutral-200
    // fill with neutral-900 foreground so "this is the affirmative click" reads regardless
    // of selection-vocabulary tuning.
    //
    // Save-button PillButton migration (separate ledger item) is deferred — this slice
    // canonicalizes the constants only, leaving the status-strip Save site on its current
    // DrawEditorPanel path.
    D2D1_COLOR_F primaryFill;
    D2D1_COLOR_F primaryText;

    // Bottom status strip.
    D2D1_COLOR_F statusPanel;        // base translucent strip
    D2D1_COLOR_F statusEdge;         // 1px top hairline
    D2D1_COLOR_F statusLabel;        // segment label / muted text
    D2D1_COLOR_F statusValue;        // segment primary value

    // Top toolbar.
    D2D1_COLOR_F toolbarPanel;       // base translucent toolbar
    D2D1_COLOR_F toolbarBadge;       // "EDITOR" badge text
    // th.toolbarPillBg / toolbarPillHoverBg
    //
    // HISTORICAL NAMING — these tokens originated as toolbar pill solid-fill values. They
    // now serve as shared neutral-surface vocabulary across:
    //   - editor_chrome.cpp (Save button disabled/clean bg)
    //   - editor_modal.cpp (modal neutral pill + hover lerp)
    //   - editor_popup.cpp (popup row hover bg)
    //   - editor_font_picker.cpp (font picker row hover)
    //
    // RENAME DEFERRED: a future cleanup slice should rename these to neutralSurfaceBg /
    // neutralSurfaceHoverBg or similar. Until then, the name reflects origin, not current
    // scope.
    D2D1_COLOR_F toolbarPillBg;      // inactive pill fill
    D2D1_COLOR_F toolbarPillHoverBg; // hover-state pill fill
    D2D1_COLOR_F toolbarPillText;    // inactive pill text
    D2D1_COLOR_F toolbarPillActiveText; // active pill text
    // design-system migration: toolbar pill paint moved from solid bg tokens to vertical
    // "lit from above" gradients. Consumed by editor_chrome.cpp's drawPill / drawIconBtn /
    // profile-selector / menu-bar-item paths. Each token is a 2-stop linear gradient at
    // 180° (top → bottom); call sites extract gradStops[0/1].color and apply fade /
    // idle→hover lerp. Idle stops are NOT used by the menu bar items (see editor_chrome.cpp
    // exception note — container fill chassis already paints the idle look).
    ColorSpec    toolbarPillIdleGrad;
    ColorSpec    toolbarPillHoverGrad;
    ColorSpec    toolbarPillActiveGrad;

    // Left tool rail.
    D2D1_COLOR_F railPanel;          // base translucent rail
    D2D1_COLOR_F railEdge;           // 1px right-edge accent hairline
    D2D1_COLOR_F railBtnIdle;        // inactive button glyph color
    D2D1_COLOR_F railBtnHoverBg;     // hover-state button fill
    D2D1_COLOR_F railBtnActiveBg;    // active marker fill
    D2D1_COLOR_F railBtnActiveText;  // active marker glyph color
    D2D1_COLOR_F railSeparator;      // 1px section separator
    D2D1_COLOR_F railActiveAccent;   // 2px vertical accent bar at active tool

    // unified rect-identification tabs. Figma-style frame badge at each container's /
    // leaf's top-right inside its outer rect. Bold name + regular metadata + dimension on a
    // subtle vertical gradient. Gradient stops apply top → bottom; bold name uses
    // tabNameText, regular metadata uses tabMetaText.
    D2D1_COLOR_F tabGradientStart;   // top stop of tab background gradient
    D2D1_COLOR_F tabGradientEnd;     // bottom stop of tab background gradient
    D2D1_COLOR_F tabNameText;        // bold name run (high contrast)
    D2D1_COLOR_F tabMetaText;        // regular metadata run (secondary info)
    // Container tabs use a red gradient so the layout structure (containers
    // vs leaves) is visually distinguishable at a glance. Same gradient
    // shape (top → bottom), just a different hue family. Both text runs
    // render in white so the metadata stays legible against the red bg
    // (the leaf-tab muted-gray meta color would crush against crimson).
    D2D1_COLOR_F tabContainerGradientStart;
    D2D1_COLOR_F tabContainerGradientEnd;
    D2D1_COLOR_F tabContainerNameText;
    D2D1_COLOR_F tabContainerMetaText;

    // ─── Glass style (editor redesign) ───────────────────────────────────────
    // Values from the approved mockups. Not consumed by the older fields above; surfaces
    // move over to these one at a time. Pure black is for editor chrome only; the strip
    // keeps its own colors.
    D2D1_COLOR_F chromeWindowBg;        // editor window background, pure black
    D2D1_COLOR_F chromeText;            // body text
    D2D1_COLOR_F chromeTextSecondary;   // secondary text, inactive controls
    D2D1_COLOR_F chromeTextLabel;       // small spaced capitals, hints
    D2D1_COLOR_F chromeTextRow;         // unselected list row text
    D2D1_COLOR_F chromeTextWarn;        // quiet warnings and their mark (amber, not alarm red)
    // Source cards (layout JSON, later markup), Geist Mono, quiet syntax colors (owner,
    // 2026-12-15; no blue or purple text, whatever the mockups show):
    D2D1_COLOR_F chromeTextCode;        // keys and tag names (and any other code text)
    D2D1_COLOR_F codePunctuation;       // { } [ ] : , and quotes around keys
    D2D1_COLOR_F codeString;            // string values
    D2D1_COLOR_F codeNumber;            // numbers
    D2D1_COLOR_F codeLiteral;           // true / false / null

    EditorGlassRecipe surfacePanel;
    // The always-on-screen panels (toolbar, tool rail, status line, inspector): surfacePanel
    // without the far shadow. On the black window the far shadow only shows where it falls
    // on a neighbor, so for panels that sit side by side it would only dim each other.
    // Floating panels (popups, modal, pickers) keep surfacePanel.
    EditorGlassRecipe surfaceChrome;
    EditorGlassRecipe surfaceCard;
    EditorGlassRecipe surfacePill;
    EditorGlassRecipe surfacePillHover;
    EditorGlassRecipe surfaceActive;      // white "active" / primary pill
    EditorGlassRecipe surfaceRaised;      // chosen pill in a segmented control
    EditorGlassRecipe surfaceRowSelected; // selected left-panel row
    EditorWellRecipe  surfaceWell;
    EditorWellRecipe  surfaceSliderTrack;
    // Text fields are wells. A field holding its own value (not inherited from the layout)
    // gets a brighter edge; a focused field's edge breathes toward fieldFocusEdge.
    D2D1_COLOR_F      fieldSetEdge;
    D2D1_COLOR_F      fieldFocusEdge;
    D2D1_COLOR_F      activeText;         // text on surfaceActive
    D2D1_COLOR_F      activeInnerShade;   // inner shade at the bottom of surfaceActive

    // Accent: a violet-to-ice gradient, only in slider fills and switches that are on.
    D2D1_COLOR_F accentStart;           // left of a slider fill
    D2D1_COLOR_F accentEnd;             // right of a slider fill
    D2D1_COLOR_F accentGlow;            // faint light around a slider fill
    D2D1_COLOR_F accentTopLight;        // bright line along the top of a slider fill
    D2D1_COLOR_F accentBottomShade;     // dark line along the bottom of a slider fill
    D2D1_COLOR_F switchOnTop;
    D2D1_COLOR_F switchOnBottom;
    D2D1_COLOR_F switchOnEdge;

    // Knobs (slider, switch, gradient stops, canvas handles): lit from the upper left.
    D2D1_COLOR_F knobLight;
    D2D1_COLOR_F knobDark;
    D2D1_COLOR_F knobEdge;
    D2D1_COLOR_F switchKnobDark;        // switch knob is a touch lighter than a slider knob
    D2D1_COLOR_F switchOffKnobLight;    // off switch: grey knob in a well
    D2D1_COLOR_F switchOffKnobDark;

    // Selected zone on the canvas: the only full glow in the editor.
    D2D1_COLOR_F selectOutline;
    D2D1_COLOR_F selectGlow;

    // Status words. Always shown with the word, never color alone.
    D2D1_COLOR_F statusGood;
    D2D1_COLOR_F statusBad;

    // Canvas stage (the area around the display) and the display outline.
    D2D1_COLOR_F stageCenter;
    D2D1_COLOR_F stageMid;
    D2D1_COLOR_F stageEdge;
    D2D1_COLOR_F stageBorder;
    D2D1_COLOR_F displayTop;
    D2D1_COLOR_F displayBottom;
    D2D1_COLOR_F displayEdge;

    // A toggle that is on: brighter glass than a plain pill or the chosen segment, so "on"
    // never reads as an ordinary button. Off toggles use surfacePill with a grey label.
    EditorGlassRecipe surfaceToggleOn;

    // Faint line just outside the strip on the canvas, so its edges show against the black
    // canvas. Editor only: the strip itself is never drawn with it.
    D2D1_COLOR_F stripHairline;
};

// Default ("dark-cinematic") theme. Tuned to match the visual identity that landed through
// Phases 23–27.5; values are the ones previously inlined in main.cpp. Definition lives in
// editor_theme.cpp.
extern const EditorTheme kEditorThemeDark;
