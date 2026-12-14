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

    // editor-mode canvas content-area background. Overrides the content-domain g_bgBrush at
    // the canvas-fill site (main.cpp) when g_editorMode == LayoutEdit. Runtime mode keeps
    // reading g_bgBrush (sourced from g_cfg.layout via colors.json) so user-authored canvas
    // backgrounds apply unchanged in production.
    D2D1_COLOR_F canvasBg;

    // Layout-overlay outlines.
    D2D1_COLOR_F leaf;            // leaf rect (white)
    D2D1_COLOR_F padFill;         // padding gutter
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

    // shared edge color for floating panel chrome (modal, popup, font picker, and future
    // dock window —). Replaces three duplicate file-local constexprs that were each
    // {1,1,1,0.40}: kModalPanelEdge / kPopupPanelEdge / kPickerPanelEdge.
    ColorSpec floatingPanelEdge;

    // primary / --primary-foreground, from
    // kModalPrimaryFill/Text + kStatusPrimaryFill/Text twins. Consumed by modal primary
    // pill, status-strip Save button when dirty, and the dock bottom-strip OK pill.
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
};

// Default ("dark-cinematic") theme. Tuned to match the visual identity that landed through
// Phases 23–27.5; values are the ones previously inlined in main.cpp. Definition lives in
// editor_theme.cpp.
extern const EditorTheme kEditorThemeDark;
