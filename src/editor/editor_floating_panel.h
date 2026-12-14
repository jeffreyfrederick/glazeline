// ────────────────────────────────────────────────────────────────────────────
// Glazeline — unified floating panel chrome helper.
//
// extracts the shared paint sequence for floating panel surfaces (modal, font picker, color
// picker, and the future dock window —) into a single helper. Before extraction, each
// consumer paired DrawFloatingPanelShadow with DrawEditorPanel inline at the call site.
// Drop shadow geometry was already shared; this header consolidates the post-shadow chrome
// layer too.
//
// Editor_DrawFloatingPanel — paint order:
//   1. drop shadow  (DrawFloatingPanelShadow, alphaMul = shadowAlpha)
//   2. panel fill   (DrawEditorPanel)
//   3. panel edge   (DrawEditorPanel, skipped when edge.a == 0)
//
// CALLER PRE-FADES colors. Each consumer composes alpha(theme.X, fade) at the call site so
// the fade source stays grep-discoverable. The helper does no fade math — fill / edge /
// shadowAlpha are consumed as-is.
//
// RADIUS — caller passes a foundation token, NOT a magic number:
//   EditorRadius::lg (= 12) — substantive surfaces (modal, font picker)
//   EditorRadius::md (=  8) — transient surfaces (color picker)
// classification. The substantive/transient split is by surface dwell time + permanence,
// not by visual weight.
//
// EDGE — caller passes a pre-faded edge color, or D2D1::ColorF(0, 0, 0, 0) to skip the
// stroke pass entirely. DrawEditorPanel keys on edge.a > 0, so transparent edges are
// byte-identical to no-stroke.
//
// ───────────────────────────────────────────────────────────────────────────
// POPUP IS NOT A CONSUMER of this helper.
//
// editor_popup.cpp keeps its own DrawPopupPanelWithGeometricStroke paint path. Routing
// popup chrome through this helper would re-introduce centered stroke synthesis and regress
// that fix.
//
// The divergence is intentional and documented; the popup is still a floating panel by
// every other measure (shadow + fill + edge + the shared floatingPanelEdge token). It just
// paints its own chrome.
//
// ───────────────────────────────────────────────────────────────────────────
// CONTENT PANEL IS NOT A CONSUMER.
//
// editor_content_panel.cpp's modal frame uses a different edge alpha (0.08 ≠ 0.40) and a
// different corner radius (16, not 12 or 8).
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

#include "editor_design_system.h"   // EditorRadius — consumer convenience

void Editor_DrawFloatingPanel(D2D1_RECT_F  rect,
                              float        radius,        // EditorRadius::lg or ::md
                              D2D1_COLOR_F fill,          // pre-faded
                              D2D1_COLOR_F edge,          // pre-faded; {0,0,0,0} skips stroke
                              float        shadowAlpha);  // typically == the fade applied to fill


// Close-X glyph centered at `center`. Two diagonal DrawLine calls (NE-SW and NW-SE) forming
// an X with arm half-length = `extent`. Paints into the active RenderContext via g_dynBrush
// + g_rt — c1 cache-safe (no GetCachedSolidBrush, no MakeAlphaRampBrush). Caller sets
// g_dynBrush's color before the call; this helper does NOT mutate brush color.
//
// promotion: lifted from editor_content_panel.cpp's file-local DrawHeaderCloseGlyph (was a
// single-consumer paint helper). Dock titlebar close button (3.3b p2) is the N=2 consumer
// that motivated the promotion. Caller-passed extent + stroke keep both consumers free to
// scale to their own context (content panel header glyph ≠ NC button glyph dimensions).
void Editor_DrawCloseGlyph(D2D1_POINT_2F center, float extent, float stroke);
