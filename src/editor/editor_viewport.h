// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor viewport (framed design surface inside the shell).
//
// "pure translate" model. In runtime mode the canvas renders at (0,0) with size (winW,
// g_windowHeight) at effectiveScale=1 — production paths are identity-safe. In editor mode
// the canvas STILL renders at 1:1 (no fit-shrink); it is translated by contentOrigin so it
// sits inside the framed interior, plus shifted by panOffset (= clamped g_editorScrollX/Y)
// when it overflows the available area. fitScale + effectiveScale are pinned to 1.0; the
// fields stay on the struct so callers that still divide by effectiveScale
// (Editor_ViewToCanvas, drag-preview deltas, handle hit zones) collapse to identity without
// per-callsite changes.
//
// Per-axis behavior:
//   • canvasSize ≤ available → center the canvas in the padded area; that axis is
//     non-scrollable.
//   • canvasSize > available → pin canvas top-left to interior+pad, shifted backward by the
//     clamped scroll value. Overflow extent = canvas - avail.
//
// Hook points (search "" / "" in main.cpp):
//   • Render()           — paints stage + viewport panel, pushes a clip on shell.interior +
//     Translate(contentOrigin) around the canvas pipeline.
//   • EffectiveClientH   — HWND height in editor mode = top reserve + interior height +
//     bottom reserve.
//   • Editor_ResolveShell — chrome surface rects + interior derive from this.
//   • WndProc mouse hit-tests — pt is compensated by Editor_ViewToCanvas() (inverse of the
//     Translate transform).
//   • Editor_OnMouseWheel — wheel updates g_editorScrollY (X with Shift); out-of-range
//     values self-clamp at next resolve.
//   • Editor_UpdateDragPreview — mouse deltas still divided by effectiveScale (= 1.0 today)
//     — future zoom slice will reactivate that math.
//
// extracted from main.cpp. Header-only — every function is short and was inline before, so
// the move preserves the prior code-gen shape exactly. extern declarations for
// g_windowHeight and g_rt are added here so the inline impls can compile from any TU that
// includes us.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>
#include <algorithm>

#include "editor_shell.h"  // EditorMode, g_editorMode, EditorShell, Editor_ResolveShell
#include "../render/render_d2d.h"  // g_rt canonical extern site (—
                                    // replaces local extern; g_windowHeight stays
                                    // here, it's non-D2D viewport state).
#include "../render/render_layout.h"  // ArtboardWidth() / ArtboardHeight() —
                                       // source-of-truth for v.contentW / v.contentH
                                       // (decoupled from the live winW param).

// Storage lives in main.cpp; declared here so the inline viewport impls can
// reach it from this header's expansion site. g_rt's canonical extern lives
// in render_d2d.h (transitively included above).
extern float                   g_windowHeight;

// editor-mode canvas scroll, in canvas pixels. Range: [0, overflowX/Y]. Out-of-range values
// are clamped at every Editor_ResolveViewport call site, so writers (wheel handler, profile
// switch, mode toggles) can mutate freely without recomputing extents.
extern float                   g_editorScrollX;
extern float                   g_editorScrollY;
// editor-mode canvas zoom (1.0 = 100%). Clamped to [0.1, 8.0] at the Ctrl+wheel writer.
// Surfaces through EditorViewport.effectiveScale.
extern float                   g_editorUserZoom;

// Editor viewport tuning constants.
static constexpr float kEditorViewportMinHeightPx = 320.0f;
static constexpr float kEditorViewportPadVPx      = 24.0f;
static constexpr float kEditorViewportEdgeStroke  = 1.0f;
// stage padding — gap between the framed viewport edge and the authored canvas. Mirrors
// what Figma/Framer/Rive give you when the design surface "floats" inside the workspace.
// Selection halos, glow rings, resize handles, and hover ghosts can use this slack without
// ever visually touching the viewport boundary. Applied symmetrically on all four sides of
// the interior INSIDE Editor_ResolveViewport (subtracted from the fit-rect AND included in
// centering math). The viewport panel itself (kEditorViewportFill) still covers the full
// shell.interior so the framed surface reads as one continuous design area; the padding is
// *inside* that surface.
static constexpr float kEditorStagePadPx          = 24.0f;
// Stage and viewport panel fills. Stage covers the entire client area so the four reserve
// strips read as one continuous editor "shell" backdrop. Viewport panel is slightly
// brighter to read as the focused design surface where the layout lives.
//
// the prior cool-tinted values (0.025/0.030/0.040 stage; 0.040/0.050/0.065 viewport) were
// the most visually-prominent teal surfaces remaining after the 3h-i palette refresh.
// Swapped to neutral-950 (--background) for the stage and neutral-900 (--card) for
// the viewport panel — same brightness ramp, neutral hue. Both are already editor-mode-only
// (consumed only inside the g_editorMode == LayoutEdit gate at main.cpp), so runtime mode
// is byte-identical.
static constexpr D2D1_COLOR_F kEditorStageFill    = {0.039f, 0.039f, 0.039f, 1.0f};
static constexpr D2D1_COLOR_F kEditorViewportFill = {0.090f, 0.090f, 0.090f, 1.0f};

// scrollbar dimensions + colors. Track is 12 px on the right + bottom edges of the
// interior; the thumb fills the track (no inner padding for the thumb glyph). MinThumb
// ensures the thumb stays grabbable on tracks where the visible/total ratio would otherwise
// produce a 4-pixel sliver.
static constexpr float kEditorScrollbarPx         = 12.0f;
static constexpr float kEditorScrollbarMinThumbPx = 40.0f;
// Thumb fill — semi-transparent over the viewport panel. Idle reads as
// "present but not asking for attention"; hover and drag escalate.
static constexpr D2D1_COLOR_F kEditorScrollThumbIdle  = {0.30f, 0.30f, 0.30f, 0.60f};
static constexpr D2D1_COLOR_F kEditorScrollThumbHover = {0.45f, 0.45f, 0.45f, 0.80f};
static constexpr D2D1_COLOR_F kEditorScrollThumbDrag  = {0.60f, 0.60f, 0.60f, 1.00f};

struct EditorViewport {
    D2D1_RECT_F   viewportRect;    // outer framed region (== shell.interior)
    D2D1_POINT_2F contentOrigin;   // top-left of the scaled canvas (client-pixel)
    float         contentW;        // authored layout width  (== winW)
    float         contentH;        // authored layout height (== g_windowHeight)
    float         fitScale;        // 28.2a — max scale that keeps canvas in interior, clamped ≤ 1.0
    float         userZoom;        // FUTURE — currently 1.0, not applied
    float         effectiveScale;  // fitScale × userZoom — the scalar callers consume
    D2D1_POINT_2F panOffset;       // FUTURE — currently (0,0), not applied
};

// Interior viewport height. Layout height + 2× vertical padding, but never
// less than kEditorViewportMinHeightPx so small profiles get framing room.
// Runtime mode just returns g_windowHeight (identity).
inline float EditorViewportHeight()
{
    if (g_editorMode != EditorMode::LayoutEdit) return g_windowHeight;
    return std::max(g_windowHeight + 2.0f * kEditorViewportPadVPx,
                    kEditorViewportMinHeightPx);
}

// Resolve the editor viewport for the given client width. Runtime mode returns a viewport
// equal to the canvas with zero origin, fitScale=1, effectiveScale=1 — so production paths
// are identity-safe (the Render() transform collapses to identity and hit-tests divide by
// 1.0).
//
// Editor mode (30.10 — pure translate, scrollable canvas):
//   The canvas always renders at 1:1 (no fit-shrink). fitScale and
//   effectiveScale stay at 1.0; they are kept on the struct so callers
//   that still divide by them (Editor_ViewToCanvas, drag-preview deltas,
//   handle hit zones) collapse to identity without code changes.
//
//   Two cases per axis, based on canvas vs. available (= interior minus
//   stage padding on each side):
//     • canvas fits the axis: center it in the padded area (matches the prior small-canvas
//       behavior). No scroll on this axis.
//     • canvas overflows: pin the canvas top-left to interior+pad, shifted by the clamped
//       g_editorScrollX/Y. overflow = canvas - avail; scroll range is [0, overflow].
//       v.panOffset publishes the clamped scroll so the wheel handler / scrollbar drag and
//       the render path read one canonical value.
//
//   Off-canvas regions (when the canvas overflows) bleed past the
//   interior in raw geometry — main.cpp's Render() pushes a clip on
//   shell.interior to keep them inside the framed surface.
inline EditorViewport Editor_ResolveViewport(float winW)
{
    EditorViewport v{};
    // content dims sourced from ArtboardWidth/Height() (the persisted artboard) rather than
    // the live `winW` param (the HWND viewport extent). Downstream consumers — overflow /
    // scroll / scrollbar-thumb / centering math — automatically pick up the artboard-pinned
    // value. In editor mode artboard width = container width; viewport (winW) = container +
    // 368 chrome reserves.
    v.contentW       = ArtboardWidth();
    v.contentH       = ArtboardHeight();
    v.fitScale       = 1.0f;
    v.userZoom       = 1.0f;
    v.effectiveScale = 1.0f;
    v.panOffset      = {0.0f, 0.0f};
    if (g_editorMode != EditorMode::LayoutEdit || !g_rt) {
        v.viewportRect  = {0.0f, 0.0f, winW, g_windowHeight};
        v.contentOrigin = {0.0f, 0.0f};
        return v;
    }
    // user zoom. fitScale stays 1.0 (no auto-fit); effectiveScale = userZoom (clamped at
    // the writer, but defended here against NaN / non-positive corruption).
    float zoom = g_editorUserZoom;
    if (!(zoom > 0.0f)) zoom = 1.0f;
    v.userZoom       = zoom;
    v.effectiveScale = zoom;
    const float clientH   = g_rt->GetSize().height;
    const EditorShell s   = Editor_ResolveShell(winW, clientH);
    const float interiorW = s.interior.right  - s.interior.left;
    const float interiorH = s.interior.bottom - s.interior.top;
    const float canvasW   = (v.contentW > 0.0f) ? v.contentW : 1.0f;
    const float canvasH   = (v.contentH > 0.0f) ? v.contentH : 1.0f;
    // Stage padding (preserved). Available area is the interior inset by kEditorStagePadPx
    // on each side. Degrades to ≥ 1 px on tiny interiors so the overflow math stays finite.
    const float padX     = kEditorStagePadPx;
    const float padY     = kEditorStagePadPx;
    const float availW   = std::max(1.0f, interiorW - 2.0f * padX);
    const float availH   = std::max(1.0f, interiorH - 2.0f * padY);
    // /3: overflow + scroll in CANVAS pixels. The visible canvas portion at this zoom is
    // availW/scale (canvas units); overflow = canvasW - (availW/scale), clamped at zero.
    const float overflowX = std::max(0.0f, canvasW - availW / zoom);
    const float overflowY = std::max(0.0f, canvasH - availH / zoom);
    // NO clamp on scroll. The user can pan past either edge of the canvas (Figma-style
    // infinite pan) via wheel / MMB / Space+LMB / page-click. Editor_ResolveScrollbars
    // clamps the thumb POSITION visually so it pins to the track edge while scroll is out
    // of [0, overflow]; scrollbar thumb drag-init snaps scroll back into range so the
    // absolute-position drag math has a clean starting state.
    v.panOffset = {g_editorScrollX, g_editorScrollY};
    v.viewportRect = s.interior;
    // Single origin formula for both fits + overflow cases:
    //   originX = interior.left + pad - scrollX * zoom
    // In fits case, scrollX can be negative (canvas shifted RIGHT of the pad edge); in
    // overflow case, scrollX in [0, overflow] keeps the canvas inside the viewport bounds
    // but values outside that range are also legal. Editor_Center CanvasScroll seeds
    // scrollX/Y to the centered value on editor-enter / profile-switch.
    const float originX = s.interior.left + padX - g_editorScrollX * zoom;
    const float originY = s.interior.top  + padY - g_editorScrollY * zoom;
    v.contentOrigin = {originX, originY};
    return v;
}

// Inverse of the Render()-side Scale·Translate transform. Maps a client-
// pixel point (mouse coord) back into canvas space so hit-tests on debug
// rects + handles land on the visually correct content. Runtime mode is
// identity — origin (0,0), scale 1.0 — so callers can use this helper
// universally without a mode branch.
inline D2D1_POINT_2F Editor_ViewToCanvas(D2D1_POINT_2F view,
                                         const EditorViewport& vp)
{
    const float s = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    return {(view.x - vp.contentOrigin.x) / s,
            (view.y - vp.contentOrigin.y) / s};
}

// Convenience: resolve the active viewport and map (px, py) to canvas.
// Used by the WndProc hit-test sites that previously called
// Editor_ContentOrigin() and subtracted manually.
inline D2D1_POINT_2F Editor_ViewToCanvas(float px, float py)
{
    if (g_editorMode != EditorMode::LayoutEdit || !g_rt) return {px, py};
    const float winW = g_rt->GetSize().width;
    const EditorViewport vp = Editor_ResolveViewport(winW);
    return Editor_ViewToCanvas({px, py}, vp);
}

// scrollbar geometry. Returns the thumb rects for vertical + horizontal scrollbars, both in
// client-pixel space. Empty (hasV / hasH = false) when the corresponding axis doesn't
// overflow.
//
// Track placement:
//   • Vertical: right edge of interior, full height MINUS the corner square when horizontal
//     scrollbar is also visible.
//   • Horizontal: symmetric on the bottom edge.
// Reserving the corner avoids the two scrollbars overlapping; the corner pixel is left as
// plain viewport panel (no special chrome).
//
// Thumb sizing: track * (avail / canvas), clamped to a minimum so the thumb stays grabbable
// on very-long-canvas cases. Thumb position is linearly interpolated from clamped panOffset
// / overflow.
//
// Hit-tests and the render path BOTH consume this helper so the visible rects and the
// draggable rects can never desync.
struct EditorScrollbars {
    D2D1_RECT_F vThumb;   // zero-sized when hasV == false
    D2D1_RECT_F hThumb;   // zero-sized when hasH == false
    bool        hasV;
    bool        hasH;
};

inline EditorScrollbars Editor_ResolveScrollbars(const EditorViewport& vp)
{
    EditorScrollbars sb{};
    if (g_editorMode != EditorMode::LayoutEdit) return sb;
    const D2D1_RECT_F& ir = vp.viewportRect;
    const float interiorW = ir.right  - ir.left;
    const float interiorH = ir.bottom - ir.top;
    const float availW   = std::max(1.0f, interiorW - 2.0f * kEditorStagePadPx);
    const float availH   = std::max(1.0f, interiorH - 2.0f * kEditorStagePadPx);
    const float canvasW  = (vp.contentW > 0.0f) ? vp.contentW : 1.0f;
    const float canvasH  = (vp.contentH > 0.0f) ? vp.contentH : 1.0f;
    // overflow follows the viewport's zoom-aware math. Visible canvas portion = avail /
    // scale (canvas units).
    const float zoom = (vp.effectiveScale > 0.0f) ? vp.effectiveScale : 1.0f;
    const float overflowX = std::max(0.0f, canvasW - availW / zoom);
    const float overflowY = std::max(0.0f, canvasH - availH / zoom);
    sb.hasV = (overflowY > 0.0f);
    sb.hasH = (overflowX > 0.0f);
    // Reserve the corner square when both bars are visible.
    const float vTrackTop = ir.top;
    const float vTrackBot = sb.hasH ? (ir.bottom - kEditorScrollbarPx) : ir.bottom;
    const float vTrackLen = std::max(1.0f, vTrackBot - vTrackTop);
    const float hTrackL   = ir.left;
    const float hTrackR   = sb.hasV ? (ir.right - kEditorScrollbarPx) : ir.right;
    const float hTrackLen = std::max(1.0f, hTrackR - hTrackL);
    if (sb.hasV) {
        // Thumb size ratio = visible (canvas units) / total (canvas units)
        //                  = (availH/zoom) / canvasH = availH / (canvasH*zoom).
        float thumbH = vTrackLen * (availH / (canvasH * zoom));
        if (thumbH < kEditorScrollbarMinThumbPx) thumbH = kEditorScrollbarMinThumbPx;
        if (thumbH > vTrackLen)                  thumbH = vTrackLen;
        // clamp t to [0, 1] for the thumb position even when scroll is past the [0,
        // overflow] range. The canvas can pan freely past either edge; the thumb just pins
        // to the track edge as a visual "you're past the canvas" cue.
        float t = vp.panOffset.y / overflowY;  // hasV ⇒ overflowY > 0
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        const float thumbY = vTrackTop + (vTrackLen - thumbH) * t;
        sb.vThumb = {ir.right - kEditorScrollbarPx, thumbY,
                     ir.right,                      thumbY + thumbH};
    }
    if (sb.hasH) {
        float thumbW = hTrackLen * (availW / (canvasW * zoom));
        if (thumbW < kEditorScrollbarMinThumbPx) thumbW = kEditorScrollbarMinThumbPx;
        if (thumbW > hTrackLen)                  thumbW = hTrackLen;
        float t = vp.panOffset.x / overflowX;  // hasH ⇒ overflowX > 0
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        const float thumbX = hTrackL + (hTrackLen - thumbW) * t;
        sb.hThumb = {thumbX,          ir.bottom - kEditorScrollbarPx,
                     thumbX + thumbW, ir.bottom};
    }
    return sb;
}
