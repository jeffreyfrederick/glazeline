// ────────────────────────────────────────────────────────────────────────────
// Glazeline — floating panel helpers.
//
// Floating panels (modal, font picker, color picker, popups, tooltips) are painted with
// Editor_DrawFloatingGlass (editor_surface.h) in the redesign's glass style. This header
// keeps the close glyph those panels share.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

#include "editor_design_system.h"   // EditorRadius — consumer convenience

// Close-X glyph centered at `center`. Two diagonal DrawLine calls (NE-SW and NW-SE) forming
// an X with arm half-length = `extent`. Paints into the active RenderContext via g_dynBrush
// + g_rt — c1 cache-safe (no GetCachedSolidBrush, no MakeAlphaRampBrush). Caller sets
// g_dynBrush's color before the call; this helper does NOT mutate brush color.
//
// promotion: lifted from editor_content_panel.cpp's file-local DrawHeaderCloseGlyph (was a
// single-consumer paint helper). Caller-passed extent + stroke let each consumer scale it
// to its own context.
void Editor_DrawCloseGlyph(D2D1_POINT_2F center, float extent, float stroke);
