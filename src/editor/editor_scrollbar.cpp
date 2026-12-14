// ────────────────────────────────────────────────────────────────────────────
// Glazeline — shared scrollbar primitive implementation.
// See editor_scrollbar.h for the full ownership + interaction contract.
// ────────────────────────────────────────────────────────────────────────────

#define NOMINMAX   // keep <Windows.h> (transitive via render_d2d.h) from
                   // shadowing std::max / std::min / std::clamp

#include "editor_scrollbar.h"

#include <algorithm>

#include "../render/render_d2d.h"   // g_rt, g_dynBrush

namespace Scrollbar {

Geometry Compute(const Params& p)
{
    Geometry g;
    g.viewportH = std::max(0.0f, p.panelRect.bottom - p.panelRect.top);
    g.overflow  = std::max(0.0f, p.contentH - g.viewportH);
    g.hasOverflow = (g.overflow > 0.5f && g.viewportH > 0.0f);
    if (!g.hasOverflow) return g;

    const float trackTop    = p.panelRect.top    + p.trackInsetTop;
    const float trackBottom = p.panelRect.bottom - p.trackInsetBottom;
    const float trackRight  = p.panelRect.right  - p.trackInsetRight;
    const float trackLeft   = trackRight - p.trackW;
    const float trackH      = std::max(0.0f, trackBottom - trackTop);
    g.track = {trackLeft, trackTop, trackRight, trackBottom};

    // Thumb height = track * (viewport / content), clamped to a minimum.
    // Min thumb makes the thumb always grabbable; the cost is the thumb
    // covers more of the track than the visible-fraction ratio strictly
    // implies, but that's the canvas viewport's precedent too.
    const float visibleFrac = (p.contentH > 0.0f) ? (g.viewportH / p.contentH) : 1.0f;
    const float thumbH      = std::max(p.minThumbPx, trackH * visibleFrac);
    // scrollFrac in [0,1] mapped from clamped scrollY.
    const float clampedScroll = std::clamp(p.scrollY, 0.0f, g.overflow);
    const float scrollFrac    = (g.overflow > 0.0f) ? (clampedScroll / g.overflow) : 0.0f;
    const float slack         = std::max(0.0f, trackH - thumbH);
    const float thumbTop      = trackTop + scrollFrac * slack;
    g.thumb = {trackLeft, thumbTop, trackRight, thumbTop + thumbH};

    // Drag ratio: ONE cursor pixel = (overflow / slack) scroll pixels.
    // slack==0 (very tall content + viewport-floor thumb) means the thumb
    // can't move — drag effectively does nothing. Guard against div-by-
    // zero by floor-clamping slack to 1.
    g.pixelToScrollRatio = g.overflow / std::max(1.0f, slack);
    return g;
}

void Draw(const Geometry& g, const Params& p, bool hovered, bool dragging)
{
    if (!g.hasOverflow || !g_rt || !g_dynBrush) return;
    if (p.fade <= 0.0f) return;

    // Track.
    D2D1_COLOR_F trackCol = p.trackCol;
    trackCol.a *= p.fade;
    g_dynBrush->SetColor(trackCol);
    const D2D1_ROUNDED_RECT trackRR = {
        g.track, p.trackW * 0.5f, p.trackW * 0.5f
    };
    g_rt->FillRoundedRectangle(trackRR, g_dynBrush);

    // Thumb. Tint escalates dragging > hovered > idle.
    D2D1_COLOR_F thumbCol = dragging ? p.thumbColDrag
                          : hovered  ? p.thumbColHover
                                     : p.thumbColIdle;
    thumbCol.a *= p.fade;
    g_dynBrush->SetColor(thumbCol);
    const D2D1_ROUNDED_RECT thumbRR = {
        g.thumb, p.trackW * 0.5f, p.trackW * 0.5f
    };
    g_rt->FillRoundedRectangle(thumbRR, g_dynBrush);
}

bool HitThumb(const Geometry& g, float px, float py)
{
    if (!g.hasOverflow) return false;
    return px >= g.thumb.left && px <= g.thumb.right &&
           py >= g.thumb.top  && py <= g.thumb.bottom;
}

int HitTrackPage(const Geometry& g, float px, float py)
{
    if (!g.hasOverflow) return 0;
    // Cursor must be horizontally on the track AND vertically on the
    // track AND NOT on the thumb.
    if (px < g.track.left  || px > g.track.right)  return 0;
    if (py < g.track.top   || py > g.track.bottom) return 0;
    if (py >= g.thumb.top  && py <= g.thumb.bottom) return 0;
    return (py < g.thumb.top) ? -1 : +1;
}

void BeginDrag(DragState& ds, const Geometry& g, float cursorY, float scrollY)
{
    ds.active             = true;
    ds.cursorStartY       = cursorY;
    ds.scrollStartY       = scrollY;
    ds.pixelToScrollRatio = g.pixelToScrollRatio;
}

float UpdateDrag(const DragState& ds, float cursorY)
{
    if (!ds.active) return ds.scrollStartY;
    const float deltaCursor = cursorY - ds.cursorStartY;
    return ds.scrollStartY + deltaCursor * ds.pixelToScrollRatio;
}

void EndDrag(DragState& ds)
{
    ds.active = false;
}

float PageStep(const Geometry& g)
{
    return g.viewportH;
}

}  // namespace Scrollbar
