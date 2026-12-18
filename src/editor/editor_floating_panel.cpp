// ────────────────────────────────────────────────────────────────────────────
// Glazeline — floating panel helpers implementation.
//
// See editor_floating_panel.h.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_floating_panel.h"

#include "../render/render_d2d.h"    // g_rt, g_dynBrush — Editor_DrawCloseGlyph uses the active RenderContext via these globals

// See editor_floating_panel.h for the contract + promotion rationale.
//
// Stroke note: the pre-promotion content-panel definition used a literal 1.4f stroke. The
// 0.1px delta is sub-perceptual under the AA stack but IS a visual change to the
// content-panel close X; gate the promotion commit on the content-panel spot-check (the
// split's value is revertability, NOT byte-identity).
void Editor_DrawCloseGlyph(D2D1_POINT_2F center, float extent, float stroke) {
    g_rt->DrawLine({center.x - extent, center.y - extent},
                   {center.x + extent, center.y + extent},
                   g_dynBrush, stroke);
    g_rt->DrawLine({center.x + extent, center.y - extent},
                   {center.x - extent, center.y + extent},
                   g_dynBrush, stroke);
}
