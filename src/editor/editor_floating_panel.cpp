// ────────────────────────────────────────────────────────────────────────────
// Glazeline — unified floating panel chrome helper implementation.
//
// See editor_floating_panel.h for the architectural rationale, paint order,
// caller pre-fade contract, and the popup / content-panel exclusion notes.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_floating_panel.h"

#include "editor_chrome.h"           // DrawFloatingPanelShadow, DrawEditorPanel
#include "../render/render_d2d.h"    // g_rt, g_dynBrush — Editor_DrawCloseGlyph uses the active RenderContext via these globals

void Editor_DrawFloatingPanel(D2D1_RECT_F  rect,
                              float        radius,
                              D2D1_COLOR_F fill,
                              D2D1_COLOR_F edge,
                              float        shadowAlpha)
{
    // 1. Drop shadow — drawn BEFORE the panel so the shadow rings sit
    //    under the silhouette. DrawFloatingPanelShadow short-circuits
    //    on alphaMul <= 0, so transient pre-tween frames don't paint.
    DrawFloatingPanelShadow(rect, radius, shadowAlpha);

    // 2-3. Fill + edge — DrawEditorPanel renders FillRoundedRectangle
    //    followed by DrawRoundedRectangle, skipping the stroke when
    //    edge.a <= 0. Stroke width fixed at 1.0 — every floating-panel
    //    consumer pre-Phase-2.6b passed strokeW=1.0, so this matches
    //    the previous behavior byte-for-byte.
    DrawEditorPanel(rect, fill, edge, radius, /*strokeWidth=*/1.0f);
}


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
