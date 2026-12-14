// ────────────────────────────────────────────────────────────────────────────
// Glazeline — shared scrollbar primitive (post-Slice-2 font-picker fallout).
//
// Three independent scrollbar implementations existed when this was written:
//   1. Editor viewport (canvas pan) — fully drag-wired.
//   2. Editor_ShowPopup main panel + submenu — drawn but DRAG-LESS.
//   3. Inspector side panel — drawn but DRAG-LESS (F34b deferral; comment in
//      editor_inspector.cpp called out the missing slice).
//
// Wheel scroll worked everywhere; thumb-drag worked NOWHERE outside the canvas viewport.
//
// This module consolidates draw + drag + hover-tint + track-click page-step into one
// primitive so popup (main+submenu) AND inspector inherit the proven canvas-viewport
// pattern in a single slice. The canvas viewport remains on its own (working)
// implementation for now — its global drag state shape is a careful follow-up migration;
// documented at the declaration site so the consolidation completes when the canvas is next
// touched. The primitive's struct shape was designed to absorb that surface later without
// an API change.
//
// ─── Ownership model ────────────────────────────────────────────────────
// HOST owns:
//   • The scrollY value (this primitive only computes deltas and reads the current value
//     via Params; the host writes the new value).
//   • A ScrollbarDragState file-static per scrollable surface (the popup gets two — one
//     main, one submenu).
//   • A bool "thumb-hovered" file-static used to drive draw tint.
//   • Whatever visibility/fade logic the surface needs (popup auto-fades on idle; inspector
//     is always-visible while inspector is open).
//
// HELPER owns:
//   • Geometry derivation (track rect, thumb rect, overflow math).
//   • Hit-tests against thumb + track.
//   • Drag begin / update math (cursor delta × ratio → scroll delta).
//   • Page-step amount (= visible viewport height).
//   • Drawing the track + thumb with caller-supplied palette and fade.
//
// ─── Interaction contracts ──────────────────────────────────────────────
//   • LBDOWN on thumb            → BeginDrag, host stores DragState, SetCapture, CONSUME
//     the click.
//   • LBDOWN on track (not thumb)→ PageStep dir = ±1, host applies the delta to its
//     scrollY, CONSUME.
//   • MOUSEMOVE while drag active→ UpdateDrag returns new scrollY (host clamps + applies),
//     CONSUME.
//   • LBUP while drag active     → EndDrag, host releases capture, CONSUME — critical
//     because the same LBUP would otherwise fall through to click-to-focus / item-select on
//     whatever's under the cursor when the drag terminates.
//   • MOUSEMOVE on thumb (no drag)→ HitThumb returns true; host stores that as s_thumbHover
//     for the next Draw call.
//
// No threshold on thumb-drag init. The gesture origin IS the thumb; the 5px-promote-drag
// pattern only applies to click-vs-drag ambiguity (DnD, pill-scrub, matrix-arm). Thumb-down
// is unambiguous.
//
// ─── Vertical only (today) ──────────────────────────────────────────────
// Popup + inspector are vertical-scroll surfaces. The canvas viewport has both axes; when
// it migrates, this header gains a horizontal variant alongside (same Params/Geometry
// shape, different axis). Holding off on a generic axis param until the canvas migration
// actually needs it — avoids speculating the shape.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <d2d1.h>

namespace Scrollbar {

// Per-call configuration. Caller pre-fades the colors (caller knows its
// surface's own opacity tween — modal fade, popup fade, inspector fade —
// and bakes it into the alpha here). `fade` is an additional last-mile
// multiplier the helper applies to track + thumb alpha during draw, used
// by the popup's auto-fade-on-idle. Inspector passes 1.0.
struct Params {
    D2D1_RECT_F  panelRect;         // visible viewport; track lives along its right edge
    float        contentH      = 0.0f;
    float        scrollY       = 0.0f;
    float        trackInsetTop    = 6.0f;
    float        trackInsetBottom = 6.0f;
    float        trackInsetRight  = 4.0f;
    float        trackW           = 4.0f;
    float        minThumbPx       = 20.0f;
    D2D1_COLOR_F trackCol      = {1.0f, 1.0f, 1.0f, 0.06f};
    D2D1_COLOR_F thumbColIdle  = {1.0f, 1.0f, 1.0f, 0.28f};
    D2D1_COLOR_F thumbColHover = {1.0f, 1.0f, 1.0f, 0.45f};
    D2D1_COLOR_F thumbColDrag  = {1.0f, 1.0f, 1.0f, 0.70f};
    float        fade          = 1.0f;
};

// Computed per-frame from Params. `hasOverflow == false` ⇒ no scroll
// needed; host should skip Draw and skip hit-tests. `pixelToScrollRatio`
// is the cursor-delta-to-scroll-delta multiplier the drag math uses.
struct Geometry {
    D2D1_RECT_F track       = {0,0,0,0};
    D2D1_RECT_F thumb       = {0,0,0,0};
    bool        hasOverflow = false;
    float       viewportH   = 0.0f;
    float       overflow    = 0.0f;
    float       pixelToScrollRatio = 1.0f;
};

// One per scrollable surface, owned by the host as a file-static. The
// popup owns TWO (main + submenu); inspector owns ONE.
struct DragState {
    bool  active             = false;
    float cursorStartY       = 0.0f;
    float scrollStartY       = 0.0f;
    float pixelToScrollRatio = 1.0f;
};

// Pure: derive track/thumb rects + ratio from Params. Sole side-effect-
// free helper; safe to call per-frame inside the host's render path.
Geometry Compute(const Params& p);

// Paint the track + thumb. Thumb color picked by (dragging > hovered >
// idle). `fade` from Params multiplies both alphas. No-ops when
// !hasOverflow.
void     Draw(const Geometry& g, const Params& p, bool hovered, bool dragging);

// Hit-tests in client-pixel space.
bool     HitThumb(const Geometry& g, float px, float py);
// Returns -1 if cursor is on the track ABOVE the thumb (page-up),
// +1 if BELOW (page-down), 0 if not on the track or on the thumb itself.
int      HitTrackPage(const Geometry& g, float px, float py);

// Snapshot anchors for delta-based drag math. The host must have already
// clamped scrollY into [0, overflow] before calling (the helper's math
// assumes a sane start state — out-of-range scroll would make the first
// cursor delta take extra pixels to lift the thumb off the edge).
void     BeginDrag(DragState& ds, const Geometry& g,
                   float cursorY, float scrollY);

// Returns the new (unclamped) scrollY for the current cursor position.
// Caller clamps into [0, overflow] before applying.
float    UpdateDrag(const DragState& ds, float cursorY);

// Mark drag terminated. Caller is responsible for ReleaseCapture (if it
// SetCapture'd at BeginDrag).
void     EndDrag(DragState& ds);

// Page-step amount = visible viewport height. Caller applies the sign.
float    PageStep(const Geometry& g);

}  // namespace Scrollbar
