// ────────────────────────────────────────────────────────────────────────────
// Glazeline — layout compile pipeline (definitions).
//
// Step 2: First .cpp file in the layout/ cluster. Hosts the pure leaf-level helpers
// (FindZoneById, EmitWarning, AlignStr, DescribeCrossAxis, FindNextFree) that previously
// lived as file-static functions inside main.cpp's `namespace LayoutCompile` block.
//
// Byte-identical extraction — no algorithm changes, no parameter churn, no reordering.
// Function bodies are verbatim from the prior main.cpp positions; only the `static`
// qualifier was dropped (external linkage required for the still-resident traversal in
// main.cpp to call across the TU boundary).
//
// OutputDebugStringW + swprintf_s require <windows.h>. UNICODE / _UNICODE match main.cpp's
// compile flags so the wide-string overloads resolve the same way; NOMINMAX matches
// editor_overlay.cpp's pattern.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

#include "layout_compile.h"

namespace LayoutCompile {

// Locate a zone in the profile by id. Returns null if missing — but closed mapping
// guarantees presence by the time compile runs, so a null return is a programmer bug.
ZoneConfig* FindZoneById(DisplayProfile& p, const std::wstring& id) {
    for (auto& z : p.zones) if (z.id == id) return &z;
    return nullptr;
}

// also collect warnings into the profile so the validation report and overlay banner can
// surface them. The DbgView log line is preserved.
void EmitWarning(DisplayProfile& p, const std::wstring& msg) {
    wchar_t buf[512];
    _snwprintf_s(buf, _TRUNCATE, L"[glazeline] layout: profile '%ls': %ls\n",
               p.name.c_str(), msg.c_str());
    OutputDebugStringW(buf);
    p.layout.warnings.push_back(msg);
}

// Inspector helpers — compose a human-readable note about how the child's cross-axis size
// was resolved. Appended to the rationale so the inspector panel shows the FULL derivation
// (main axis from the parent algorithm + cross axis from these helpers).
const wchar_t* AlignStr(LayoutAlign a) {
    switch (a) {
        case LayoutAlign::Start:  return L"start";
        case LayoutAlign::Center: return L"center";
        case LayoutAlign::End:    return L"end";
    }
    return L"start";
}
std::wstring DescribeCrossAxis(const LayoutChild& ch, AlignAxes axes,
                               float availCrossW, float availCrossH)
{
    wchar_t buf[192];
    const bool hasW = ch.w.IsFixed() && (axes == AlignAxes::Column || axes == AlignAxes::Grid);
    const bool hasH = ch.h.IsFixed() && (axes == AlignAxes::Row    || axes == AlignAxes::Grid);
    if (!hasW && !hasH) {
        if (axes == AlignAxes::Row)
            swprintf_s(buf, L"cross: full-fill height=%.0fpx", availCrossH);
        else if (axes == AlignAxes::Column)
            swprintf_s(buf, L"cross: full-fill width=%.0fpx", availCrossW);
        else
            swprintf_s(buf, L"cross: full-fill cell=%.0fx%.0fpx", availCrossW, availCrossH);
        return buf;
    }
    if (hasW && hasH) {
        _snwprintf_s(buf, _TRUNCATE, L"cross: width=%.0f height=%.0f align=%ls",
                   ch.w.value, ch.h.value, AlignStr(ch.align));
    } else if (hasW) {
        _snwprintf_s(buf, _TRUNCATE, L"cross: width=%.0f (avail %.0f) align=%ls",
                   ch.w.value, availCrossW, AlignStr(ch.align));
    } else {
        _snwprintf_s(buf, _TRUNCATE, L"cross: height=%.0f (avail %.0f) align=%ls",
                   ch.h.value, availCrossH, AlignStr(ch.align));
    }
    return buf;
}

// Row-major scan for the next free cs×rs block starting at (cursorC, cursorR).
// On success, writes the found cell back to the cursor refs and returns true.
// On failure (no free block fits in remaining grid), returns false; caller
// decides overflow behavior.
bool FindNextFree(const Occupancy& occ, int& cursorC, int& cursorR, int cs, int rs) {
    for (int r = cursorR; r <= occ.rows - rs; ++r) {
        const int startC = (r == cursorR) ? cursorC : 0;
        for (int c = startC; c <= occ.cols - cs; ++c) {
            if (occ.isFree(c, r, cs, rs)) {
                cursorC = c; cursorR = r;
                return true;
            }
        }
    }
    return false;
}

// ─── Step 3: recursive compile traversal ───────────────────
// BindChildRect / ApplyCrossAxis / CompileLinear / CompileGrid are file-static inside this
// TU; only CompileLayoutNode is exported via layout_compile.h (the still-resident
// CompileProfileLayout in main.cpp calls it across the TU boundary). Algorithms verbatim
// from the prior main.cpp positions — no reordering, no parameter churn, no warning-text
// changes. Traversal order is preserved exactly so LayoutDebugRect emission stays
// byte-identical.

// Forward decl: row/column/grid all dispatch through CompileLayoutNode for their container
// children, so the dispatcher must be visible to each. forward decl carries the
// owning-LayoutChild + parent-ProfileLayout pointers needed to back-link the container's
// debug rect to its source tree node. For the root container, all three editor-back-link
// parameters are null/-1 (root is allocated by the profile, not by any LayoutChild).
//
// CompileLayoutNode is exported via the header (external linkage); the forward decl below
// pins the in-TU signature so the file-static traversal helpers can call it without
// including the header inside the namespace.

// apply per-child cross-axis size + alignment to a candidate sub-rect. The row/column/grid
// algorithms hand BindChildRect the FULL cross extent for a child. This helper clips
// cross-axis dimensions when the child carries an explicit width/height smaller than the
// available space, then offsets the result along the cross axis(es) according to `align`.
//
// Axis selection: row major=x → cross adjustments touch y/h; column major=y → touch x/w;
// grid → touch both (independent width + height clips against the cell). Alignment uses the
// cross-axis center/end formula in each touched axis.
//
// Bigger-than-available cross sizes are clamped (with a warning); negative sizes were
// caught at parse time. Missing width/height → cross-axis untouched.
static void ApplyCrossAxis(DisplayProfile& p, const LayoutChild& ch,
                           AlignAxes axes, Rect& r);  // forward decl; impl below.

// Bind a child's resolved sub-rect:
//   • container child → recurse into its nested layout
//   • leaf child      → write the rect into the matching ZoneConfig
// Either way the rect is fully resolved by this point — the dispatch is the only place
// leaf-vs-container behavior diverges.
//
// cross-axis clipping + alignment shift happens HERE (after the row/column/grid algorithm
// assigns the full cross extent, before recursing into a nested container or writing into a
// ZoneConfig). This keeps the row/column/grid code paths unchanged and centralizes the
// cross-axis math.
//
// `rationale` is the human-readable derivation note (composed by the caller because only
// the caller knows the sizing context). Stored on the leaf debug rect for the inspector
// panel; ignored for containers (CompileLayoutNode writes the container rationale on its
// own debug rect).
static void BindChildRect(DisplayProfile& p, const LayoutChild& ch, Rect r,
                          int depth, AlignAxes axes, GridCoord gridCoord, int parentIdx,
                          const std::wstring& rationale,
                          const ProfileLayout& parentLayout, int childIdx,
                          std::vector<LayoutDebugRect>& debugTarget)
{
    ApplyCrossAxis(p, ch, axes, r);

    // The strip's content item holds the layout's own root (owned by p.layout, not by the
    // strip): it is compiled into the span between the widgets, as a nested container.
    // A layout with no valid tree (manual coordinates, FAILED) leaves its zones untouched.
    if (ch.stripContent) {
        p.widgets.bandL = r.x;
        p.widgets.bandR = r.x + r.w;
        if (p.layout.validateOk && p.layout.type != LayoutType::Unset)
            CompileLayoutNode(p, p.layout, r, depth + 1, gridCoord, parentIdx,
                              &ch, &parentLayout, childIdx, debugTarget);
        return;
    }

    // Debug overlay capture: a leaf records its final rect; a container's
    // rect is recorded by CompileLayoutNode at the start of recursion.
    if (!ch.nested) {
        LayoutDebugRect d{};
        d.outerX = r.x; d.outerY = r.y; d.outerW = r.w; d.outerH = r.h;
        d.innerX = r.x; d.innerY = r.y; d.innerW = r.w; d.innerH = r.h;
        d.type        = LayoutType::Unset;  // leaf marker
        d.depth       = depth;
        d.zoneId      = ch.zoneId;
        d.widget      = ch.widget;
        d.isContainer = false;
        d.gridCol     = gridCoord.col;
        d.gridRow     = gridCoord.row;
        d.colSpan     = gridCoord.colSpan;
        d.rowSpan     = gridCoord.rowSpan;
        d.parentIdx   = parentIdx;
        d.rationale   = rationale;
        // editor back-pointers. const_cast is contained — the compile pass remains
        // read-only over the tree; the editor (a separate code path, gated on g_editorMode)
        // writes through these.
        d.editChild     = const_cast<LayoutChild*>(&ch);
        d.editParent    = const_cast<ProfileLayout*>(&parentLayout);
        d.editChildIdx  = childIdx;
        debugTarget.push_back(std::move(d));
    }

    if (ch.nested) {
        CompileLayoutNode(p, *ch.nested, r, depth + 1, gridCoord, parentIdx,
                          &ch, &parentLayout, childIdx, debugTarget);
        return;
    }
    // A brand or clock item: where the renderer and the editor find the widget. An item past
    // the strip's end (the brand and clock wider than the strip) is cut there, like any
    // overflow, so nothing draws off the strip; one wholly past it is not shown.
    if (ch.widget != StripWidget::None) {
        CompiledWidget& w = (ch.widget == StripWidget::Brand) ? p.widgets.brand : p.widgets.clock;
        const float left  = std::max(r.x, 0.0f);
        const float right = std::min(r.x + r.w, p.widgets.stripW);
        w.shown = right > left;
        w.x = left; w.y = r.y; w.w = std::max(0.0f, right - left); w.h = r.h;
        w.ownHeight = ch.h.IsFixed() || ch.margin.top != 0.0f || ch.margin.bottom != 0.0f;
        return;
    }
    ZoneConfig* z = FindZoneById(p, ch.zoneId);
    if (!z) return;  // closed-mapping should prevent this; defensive.
    z->x = r.x; z->y = r.y; z->width = r.w; z->height = r.h;
}

// cross-axis clipping + alignment. Called by BindChildRect after the row/column/grid
// algorithm assigns the FULL cross extent to the child. Width is the horizontal cross axis
// (clipped for column + grid); height is the vertical cross axis (clipped for row + grid).
// For grid, both axes are cross axes — width AND height clip independently. `align` chooses
// where to land the clipped rect within its envelope.
static void ApplyCrossAxis(DisplayProfile& p, const LayoutChild& ch,
                           AlignAxes axes, Rect& r)
{
    const bool clipW = ch.w.IsFixed() && (axes == AlignAxes::Column || axes == AlignAxes::Grid);
    const bool clipH = ch.h.IsFixed() && (axes == AlignAxes::Row    || axes == AlignAxes::Grid);

    if (clipW) {
        float w = ch.w.value;
        if (w > r.w + 0.5f) {
            wchar_t m[256];
            _snwprintf_s(m, _TRUNCATE, L"layout child '%ls' width %.1f exceeds available %.1f — clamped",
                       ch.zoneId.empty() ? L"<nested>" : ch.zoneId.c_str(), w, r.w);
            EmitWarning(p, m);
            w = r.w;
        }
        float dx = 0.0f;
        switch (ch.align) {
            case LayoutAlign::Start:  dx = 0.0f;             break;
            case LayoutAlign::Center: dx = (r.w - w) * 0.5f; break;
            case LayoutAlign::End:    dx = r.w - w;          break;
        }
        r.x += dx;
        r.w  = w;
    }
    if (clipH) {
        float h = ch.h.value;
        if (h > r.h + 0.5f) {
            wchar_t m[256];
            _snwprintf_s(m, _TRUNCATE, L"layout child '%ls' height %.1f exceeds available %.1f — clamped",
                       ch.zoneId.empty() ? L"<nested>" : ch.zoneId.c_str(), h, r.h);
            EmitWarning(p, m);
            h = r.h;
        }
        float dy = 0.0f;
        switch (ch.align) {
            case LayoutAlign::Start:  dy = 0.0f;             break;
            case LayoutAlign::Center: dy = (r.h - h) * 0.5f; break;
            case LayoutAlign::End:    dy = r.h - h;          break;
        }
        r.y += dy;
        r.h  = h;
    }
}

// Row / column share the same algorithm modulo axis. axisIsX = true for row.
//
//   1. Sum the Fixed main sizes and the Fill weights.
//   2. Available flex space = max(0, container.major - Σsize - (n-1)·gap).
//   3. Emit overflow warning if Σsize + Σgap > container along the major axis.
//   4. Walk children in declaration order; advance cursor by each child's size + gap.
//
// Cross-axis is the full container along the perpendicular axis. The container's origin
// (container.x, container.y) is preserved so nested layouts remain anchored to their
// parent's sub-rect.
//
// `container` is the POST-padding (inner) rect; CompileLayoutNode already applied padding
// before calling here.
static void CompileLinear(DisplayProfile& p, const ProfileLayout& pl, Rect container,
                          bool axisIsX, int depth, int parentIdx,
                          std::vector<LayoutDebugRect>& debugTarget)
{
    const float majorLen = axisIsX ? container.w : container.h;
    const float crossLen = axisIsX ? container.h : container.w;

    // A child's margins along the axis are room it keeps, Fixed whatever its size; across
    // the axis they shrink the extent it gets.
    auto marginBefore = [axisIsX](const LayoutChild& c) { return axisIsX ? c.margin.left  : c.margin.top;    };
    auto marginAfter  = [axisIsX](const LayoutChild& c) { return axisIsX ? c.margin.right : c.margin.bottom; };
    float sumFixed = 0.0f;
    float sumFlex  = 0.0f;
    int   nFlex    = 0;
    for (const auto& ch : pl.children) {
        const AxisSize& m = axisIsX ? ch.w : ch.h;
        if (m.IsFixed()) sumFixed += m.value;
        else             { sumFlex += m.value; ++nFlex; }
        sumFixed += marginBefore(ch) + marginAfter(ch);
    }
    const int   n        = (int)pl.children.size();
    // Row containers consume columnGap (X stride between siblings); Column containers
    // consume rowGap (Y stride). Legacy single-gap profiles have rowGap==columnGap after
    // the parser shim, so behavior is byte-identical with the pre-split engine.
    const int   axisGap  = axisIsX ? pl.columnGap : pl.rowGap;
    const float totalGap = (n > 0) ? (float)(axisGap * (n - 1)) : 0.0f;
    float       aFlex    = std::max(0.0f, majorLen - sumFixed - totalGap);

    // Fixed sizes are exact, in rows and columns alike: they never shrink. When Fixed sizes
    // + gaps overflow the container, Fixed keep their size, Fill get 0, and the overflow is
    // cut at the container's inner edge (RecordOverflowClips), the widget edge or the strip
    // end. (Until 2026-12-15 an overflowing row or column scaled its Fixed children down to
    // fit, so the file and the screen disagreed.)
    constexpr float kOverflowTolerancePx = 0.5f;   // under half a pixel is rounding
    const bool overflow = (sumFixed + totalGap > majorLen + kOverflowTolerancePx);
    if (overflow) {
        aFlex = 0.0f;
        wchar_t m[256];
        if (&pl == &p.strip) {
            // The strip's only Fixed items are the brand and clock: say so in plain words.
            DescribeStripOverflow(p, sumFixed + totalGap, majorLen, m, _countof(m));
        } else {
            _snwprintf_s(m, _TRUNCATE,
                L"layout %ls: fixed sizes + gaps (%.1f) exceed container (%.1f) — %.1f px cut off",
                axisIsX ? L"row" : L"column",
                sumFixed + totalGap, majorLen, sumFixed + totalGap - majorLen);
        }
        EmitWarning(p, m);
    }
    if (nFlex > 0 && aFlex <= 0.0f && !overflow) {
        EmitWarning(p, axisIsX
            ? std::wstring(L"row layout has flex children but no leftover space (flex children get 0)")
            : std::wstring(L"column layout has flex children but no leftover space (flex children get 0)"));
    }

    const AlignAxes axes = axisIsX ? AlignAxes::Row : AlignAxes::Column;
    // Child edges along the major axis are whole pixels, rounded from the running total
    // (edge = round(accumulated)), so neighbors share the exact same edge and no
    // half-covered column shows between them.
    const float origin = axisIsX ? container.x : container.y;
    float cursor = 0.0f;
    for (const auto& ch : pl.children) {
        const AxisSize& m = axisIsX ? ch.w : ch.h;
        float major = 0.0f;
        if      (m.IsFixed())     major = m.value;
        else if (sumFlex > 0.0f)  major = (m.value / sumFlex) * aFlex;

        cursor += marginBefore(ch);
        const float startEdge = std::round(origin + cursor);
        const float endEdge   = std::round(origin + cursor + major);
        const float snapped   = endEdge - startEdge;
        const float crossBefore = axisIsX ? ch.margin.top    : ch.margin.left;
        const float crossAfter  = axisIsX ? ch.margin.bottom : ch.margin.right;
        const float crossSize   = std::max(0.0f, crossLen - crossBefore - crossAfter);
        Rect childRect = axisIsX
            ? Rect{ startEdge,                 container.y + crossBefore, snapped,   crossSize }
            : Rect{ container.x + crossBefore, startEdge,                 crossSize, snapped   };

        // build the rationale at the point where we know the sizing context. Format:
        //   "row[1/3] size=200px | cross: ..."
        // OR
        //   "row[2/3] flex=2/5 of 800.0px leftover = 320.0px | cross: ..."
        wchar_t rbuf[320];
        const int childIdx = (int)(&ch - pl.children.data());
        if (m.IsFixed()) {
            _snwprintf_s(rbuf, _TRUNCATE, L"%ls[%d/%d] size=%.0fpx | %ls",
                       axisIsX ? L"row" : L"column",
                       childIdx + 1, (int)pl.children.size(),
                       m.value,
                       DescribeCrossAxis(ch, axes, container.w, container.h).c_str());
        } else {
            _snwprintf_s(rbuf, _TRUNCATE, L"%ls[%d/%d] flex=%.0f/%.0f of %.1fpx leftover = %.1fpx | %ls",
                       axisIsX ? L"row" : L"column",
                       childIdx + 1, (int)pl.children.size(),
                       m.value, sumFlex, aFlex, snapped,
                       DescribeCrossAxis(ch, axes, container.w, container.h).c_str());
        }

        BindChildRect(p, ch, childRect, depth, axes, kNoGridCoord, parentIdx, rbuf,
                      pl, childIdx, debugTarget);
        cursor += major + marginAfter(ch) + (float)axisGap;
    }
}

// Grid algorithm: divides container into pl.columns × pl.rows cells with `gap` between
// them. Each child consumes a colSpan × rowSpan block placed by row-major scan
// (auto-placement) OR at an explicit (col,row) when set. Overflowing auto-placed children
// are placed past the last row (warning emitted). Explicit out-of-bounds and explicit
// overlap were caught at parse time (ValidateGridPlacements), so the compile pass can
// assume placement is well-formed.
//
// `container` is the POST-padding (inner) rect.
static void CompileGrid(DisplayProfile& p, const ProfileLayout& pl, Rect container,
                        int depth, int parentIdx,
                        std::vector<LayoutDebugRect>& debugTarget) {
    const int cols = pl.columns;
    const int rows = pl.rows;
    // Independent axis gaps. rowGap is the vertical spacing between rows; columnGap is the
    // horizontal spacing between columns. Legacy single-gap profiles have rowGap==columnGap
    // (parser shim) so the math is byte-identical with the pre-split engine.
    const float rowGap    = (float)pl.rowGap;
    const float columnGap = (float)pl.columnGap;

    // Cell sizing: horizontal pool consumes (cols-1)*columnGap; vertical pool
    // consumes (rows-1)*rowGap. Cumulative-position math (column k starts at
    // k*(colW + columnGap)) lands on exact W at the right edge — no remainder
    // pixels at the trailing edge.
    const float colW = (container.w - (cols - 1) * columnGap) / (float)cols;
    const float rowH = (container.h - (rows - 1) * rowGap)    / (float)rows;

    if (colW < 0.0f) {
        EmitWarning(p, std::wstring(L"grid columns + columnGap exceed container width — cells have negative width"));
    }
    if (rowH < 0.0f) {
        EmitWarning(p, std::wstring(L"grid rows + rowGap exceed container height — cells have negative height"));
    }

    Occupancy occ; occ.resize(cols, rows);
    int cursorC = 0, cursorR = 0;

    int gridChildIdx = -1;
    for (const auto& ch : pl.children) {
        ++gridChildIdx;
        int placedC, placedR;
        if (ch.hasCol /* and ch.hasRow — paired at parse, overlap-free per ValidateGridPlacements */) {
            placedC = ch.col;
            placedR = ch.row;
            occ.mark(placedC, placedR, ch.colSpan, ch.rowSpan);
            // Cursor unchanged — explicit placements don't advance the auto
            // cursor; they only consume cells. Auto-placed children scan past
            // them via FindNextFree's isFree check.
        } else {
            placedC = cursorC;
            placedR = cursorR;
            if (!FindNextFree(occ, placedC, placedR, ch.colSpan, ch.rowSpan)) {
                wchar_t m[256];
                const wchar_t* tag = ch.nested ? L"<nested>" : ch.zoneId.c_str();
                _snwprintf_s(m, _TRUNCATE, L"grid: child '%ls' (%dx%d span) does not fit in remaining cells — placed past grid",
                           tag, ch.colSpan, ch.rowSpan);
                EmitWarning(p, m);
                placedC = 0;
                placedR = rows;
            } else {
                occ.mark(placedC, placedR, ch.colSpan, ch.rowSpan);
            }
            cursorC = placedC + ch.colSpan;
            cursorR = placedR;
            if (cursorC >= cols) { cursorC = 0; ++cursorR; }
        }

        // A child's margins keep room inside its cells on each side.
        Rect childRect{
            container.x + placedC * (colW + columnGap) + ch.margin.left,
            container.y + placedR * (rowH + rowGap)    + ch.margin.top,
            ch.colSpan * colW + (ch.colSpan - 1) * columnGap - ch.margin.left - ch.margin.right,
            ch.rowSpan * rowH + (ch.rowSpan - 1) * rowGap    - ch.margin.top  - ch.margin.bottom
        };

        // rationale. Format:
        //   "grid cell (col=1,row=2) span=2x1 [auto-placed] = 482x298px | cross: ..."
        wchar_t rbuf[320];
        _snwprintf_s(rbuf, _TRUNCATE,
            L"grid cell (col=%d,row=%d) span=%dx%d [%ls] = %.0fx%.0fpx | %ls",
            placedC, placedR, ch.colSpan, ch.rowSpan,
            ch.hasCol ? L"explicit" : L"auto-placed",
            childRect.w, childRect.h,
            DescribeCrossAxis(ch, AlignAxes::Grid, childRect.w, childRect.h).c_str());

        BindChildRect(p, ch, childRect, depth,
                      AlignAxes::Grid,
                      GridCoord{placedC, placedR, ch.colSpan, ch.rowSpan},
                      parentIdx, rbuf, pl, gridChildIdx, debugTarget);
    }
}

// Absolute container solver. Each child carries its own authored x/y/w/h in PIXELS within
// the parent rect. Solver places each child at:
//   childRect = (container.x + x, container.y + y, width, height)
//
// Switched from normalized-0..1 to literal pixels. The motivating bugs: (a) %g
// serialization truncated drag values (e.g. 0.4833071 → 0.483307) and re-parse produced a
// different float, so dirty-detection stayed true after save; (b) window resize rescaled
// the rendered geometry because the multiply by container.w/h fed live window dims; (c)
// settings.json contained opaque normalized fractions instead of the pixel values shown in
// the Inspector. Integer pixels are exact-round-trip under %g and stable across window
// resize.
//
// Deliberately trivial:
//   • No overflow negotiation. Children may extend past the container; the renderer's
//     clipping decides what shows.
//   • No overlap detection. Children paint in declaration order; later children layer over
//     earlier ones at the renderer's discretion.
//   • No flex / size-distribution math. The fields are authored pixels; the solver is
//     straight translation.
//
// AlignAxes::Absolute tells ApplyCrossAxis (called inside BindChildRect) to skip cross-axis
// clipping — width/height ARE the child's primary size dimensions for absolute, not
// cross-axis constraints. Without that opt-out, hasWidth/hasHeight would be reinterpreted
// and the rect would re-shift via alignment math.
//
// `container` is the POST-padding (inner) rect; CompileLayoutNode already applied padding
// before calling here. Padding semantics on an Absolute container: the children's pixel
// coords are relative to the post-padding inner rect, so a child at x=0 sits at the padding
// boundary, not at the container's outer edge. Matches Row/Column/Grid padding semantics.

// Top-level dispatch: row/column/grid → matching algorithm, sub-rects piped recursively
// into nested layouts via BindChildRect.
//
// Padding is applied here BEFORE dispatch: the outer container rect gets shrunk by
// pl.{padLeft,padRight,padTop,padBottom} into an inner content rect. Inner extents are
// clamped to >= 0 (oversized padding warns). The debug overlay records BOTH outer and inner
// (so the gutter is drawable) at this point — before recursion, so the parent layer is
// captured before its children's layers.
void CompileLayoutNode(DisplayProfile& p, const ProfileLayout& pl, Rect container,
                       int depth, GridCoord gridCoord, int parentIdx,
                       const LayoutChild* owningChild,
                       const ProfileLayout* parentOfOwner,
                       int owningChildIdx,
                       std::vector<LayoutDebugRect>& debugTarget)
{
    if (pl.type == LayoutType::Unset) return;

    // Padding shrink. Negative pad components were rejected at parse time.
    const float padX = (float)(pl.padLeft + pl.padRight);
    const float padY = (float)(pl.padTop  + pl.padBottom);
    if (padX > container.w + 0.5f || padY > container.h + 0.5f) {
        wchar_t m[256];
        swprintf_s(m, L"layout padding (%dx%d / %dx%d) exceeds container (%.1fx%.1f) — inner clamped to 0",
                   pl.padLeft, pl.padRight, pl.padTop, pl.padBottom, container.w, container.h);
        EmitWarning(p, m);
    }
    Rect inner{
        container.x + (float)pl.padLeft,
        container.y + (float)pl.padTop,
        std::max(0.0f, container.w - padX),
        std::max(0.0f, container.h - padY)
    };

    // Debug capture: container row (recorded BEFORE child rects, so the overlay can render
    // deeper depths on top of shallower). stamp parentIdx (-1 at root) and remember our own
    // index so children inside this container know who their immediate parent is.
    LayoutDebugRect d{};
    d.outerX = container.x; d.outerY = container.y; d.outerW = container.w; d.outerH = container.h;
    d.innerX = inner.x;     d.innerY = inner.y;     d.innerW = inner.w;     d.innerH = inner.h;
    d.type        = pl.type;
    d.depth       = depth;
    d.zoneId      = L"";
    d.isContainer = true;
    d.columns     = pl.columns;
    d.rows        = pl.rows;
    d.rowGap      = pl.rowGap;
    d.columnGap   = pl.columnGap;
    d.gridCol     = gridCoord.col;
    d.gridRow     = gridCoord.row;
    d.colSpan     = gridCoord.colSpan;
    d.rowSpan     = gridCoord.rowSpan;
    d.parentIdx   = parentIdx;

    // Container rationale. Format depends on type:
    //   row/column: "row container 1920x600, gap=8, 3 children"
    //   grid:       "grid container 1920x600 (3x2 cells, gap=8)"
    // Grid containers emit shorthand "gap=N" when rowGap==columnGap, else "rowGap=N
    // columnGap=M". Row/Column containers are 1-D so they always report a single relevant
    // gap (Row → columnGap, Column → rowGap). Padding is appended as a separate clause when
    // present.
    {
        // Inline type label (LayoutTypeStr lives in main.cpp's file scope —
        // not used here; we branch on pl.type directly to avoid pulling that
        // helper across the TU boundary just for this label).
        const wchar_t* tlabel =
            pl.type == LayoutType::Row      ? L"row" :
            pl.type == LayoutType::Column   ? L"column" :
            pl.type == LayoutType::Grid     ? L"grid" : L"none";
        wchar_t rbuf[320];
        if (pl.type == LayoutType::Grid) {
            if (pl.rowGap == pl.columnGap) {
                swprintf_s(rbuf, L"grid container %.0fx%.0f (%dx%d cells, gap=%dpx, %d children)",
                           container.w, container.h, pl.columns, pl.rows, pl.rowGap,
                           (int)pl.children.size());
            } else {
                swprintf_s(rbuf, L"grid container %.0fx%.0f (%dx%d cells, rowGap=%dpx columnGap=%dpx, %d children)",
                           container.w, container.h, pl.columns, pl.rows,
                           pl.rowGap, pl.columnGap,
                           (int)pl.children.size());
            }
        } else {
            const int axisGap = (pl.type == LayoutType::Row) ? pl.columnGap : pl.rowGap;
            _snwprintf_s(rbuf, _TRUNCATE, L"%ls container %.0fx%.0f, gap=%dpx, %d children",
                       tlabel,
                       container.w, container.h, axisGap,
                       (int)pl.children.size());
        }
        std::wstring r = rbuf;
        if (pl.padLeft || pl.padRight || pl.padTop || pl.padBottom) {
            wchar_t pbuf[160];
            swprintf_s(pbuf, L" | pad L=%d R=%d T=%d B=%d → inner %.0fx%.0f",
                       pl.padLeft, pl.padRight, pl.padTop, pl.padBottom,
                       inner.w, inner.h);
            r += pbuf;
        }
        d.rationale = std::move(r);
    }

    // container back-pointers.
    //   • Root container (owningChild == nullptr): editChild=null, editParent points to
    //     this container's ProfileLayout so the editor can mutate padding/gap on the root.
    //   • Nested container: editChild points to the LayoutChild that owns this nested
    //     layout (its .nested == &pl), editParent points to the parent ProfileLayout,
    //     editChildIdx is the child's position there.
    if (owningChild) {
        d.editChild    = const_cast<LayoutChild*>(owningChild);
        d.editParent   = const_cast<ProfileLayout*>(parentOfOwner);
        d.editChildIdx = owningChildIdx;
    } else {
        d.editChild    = nullptr;
        d.editParent   = const_cast<ProfileLayout*>(&pl);
        d.editChildIdx = -1;
    }

    debugTarget.push_back(std::move(d));
    const int myIdx = (int)debugTarget.size() - 1;

    switch (pl.type) {
        case LayoutType::Row:    CompileLinear(p, pl, inner, /*axisIsX=*/true,  depth, myIdx, debugTarget); break;
        case LayoutType::Column: CompileLinear(p, pl, inner, /*axisIsX=*/false, depth, myIdx, debugTarget); break;
        case LayoutType::Grid:   CompileGrid  (p, pl, inner,                    depth, myIdx, debugTarget); break;
        case LayoutType::Unset:  break;
    }
}

// Rows and columns never shrink Fixed sizes, so a zone can stick out past the inner edge of a
// container it sits in. Its clip is the overlap of every ancestor's inner rect; a zone that
// fits gets none (zones are reset each compile, so a fix in the file clears it).
static void RecordOverflowClips(DisplayProfile& p, const std::vector<LayoutDebugRect>& rects)
{
    constexpr float kClipTolerancePx = 0.5f;   // under half a pixel is rounding
    for (auto& z : p.zones) z.clipped = false;
    for (const auto& d : rects) {
        if (d.isContainer || d.zoneId.empty()) continue;
        float l = d.outerX, r = d.outerX + d.outerW;
        float t = d.outerY, b = d.outerY + d.outerH;
        for (int a = d.parentIdx; a >= 0 && a < (int)rects.size(); a = rects[a].parentIdx) {
            l = std::max(l, rects[a].innerX);
            r = std::min(r, rects[a].innerX + rects[a].innerW);
            t = std::max(t, rects[a].innerY);
            b = std::min(b, rects[a].innerY + rects[a].innerH);
        }
        if (l <= d.outerX + kClipTolerancePx && r >= d.outerX + d.outerW - kClipTolerancePx &&
            t <= d.outerY + kClipTolerancePx && b >= d.outerY + d.outerH - kClipTolerancePx) continue;
        if (ZoneConfig* z = FindZoneById(p, d.zoneId)) {
            z->clipped    = true;
            z->clipLeft   = l;
            z->clipRight  = std::max(l, r);
            z->clipTop    = t;
            z->clipBottom = std::max(t, b);
        }
    }
}

// ─── The strip ──────────────────────────────────────────────
// The compiled tree's root is the stored strip (DisplayProfile::strip): the artboard's size,
// holding the brand and clock items and the content item (the layout's own root). It is read
// as it is; nothing here rebuilds it. A format 1 file's widget keys became its items on load
// (config_parse).
//
// The widget gap (the item's "gap") is not geometry: zones start at the widget's edge and only
// resting text keeps that gap (Render), so it is not a margin here.

// Room the brand and clock items take along the strip, margins included (the strip's
// overflow note), and which way each widget's inner edge faces: a widget before the content
// item faces right. A widget off the strip keeps the end it remembers.
static void PrepareStripWidgets(DisplayProfile& p, float winW)
{
    p.widgets = CompiledWidgets{};
    p.widgets.brand.facesRight = p.brandChrome.side == WidgetSide::Left;
    p.widgets.clock.facesRight = p.clockChrome.side == WidgetSide::Left;
    const ProfileLayout& s = p.strip;
    const bool across = s.type != LayoutType::Column;
    const bool hasContent = StripContentIndex(p) >= 0;
    bool beforeContent = true;
    float need = 0.0f;
    for (const LayoutChild& c : s.children) {
        if (c.stripContent) { beforeContent = false; continue; }
        if (c.widget == StripWidget::None) continue;
        CompiledWidget& w = (c.widget == StripWidget::Brand) ? p.widgets.brand : p.widgets.clock;
        if (hasContent) w.facesRight = beforeContent;
        const AxisSize& main = across ? c.w : c.h;
        if (main.IsFixed()) need += main.value;
        need += across ? c.margin.left + c.margin.right : c.margin.top + c.margin.bottom;
    }
    p.widgets.stripW = winW;
    p.widgets.needW  = need;
}

bool RootJoinsStrip(const DisplayProfile& p)
{
    const int ci = StripContentIndex(p);
    if (ci < 0) return false;
    const LayoutChild& content = p.strip.children[(size_t)ci];
    if (!content.w.IsFill() || !content.h.IsFill() || content.margin != LayoutMargin{} ||
        content.align != LayoutAlign::Start)
        return false;
    const ProfileLayout& L = p.layout;
    const ProfileLayout& S = p.strip;
    if (!IsLinearLayout(L.type)) return false;
    bool widgets = false;
    for (const LayoutChild& c : S.children) if (c.widget != StripWidget::None) widgets = true;
    if (!widgets)
        return S.padLeft == 0 && S.padRight == 0 && S.padTop == 0 && S.padBottom == 0;
    const bool padded = L.padLeft || L.padRight || L.padTop || L.padBottom;
    const int  gapL   = (L.type == LayoutType::Row) ? L.columnGap : L.rowGap;
    const int  gapS   = (S.type == LayoutType::Row) ? S.columnGap : S.rowGap;
    return L.type == S.type && gapL == gapS && !padded;
}

void DescribeStripOverflow(const DisplayProfile& p, float need, float have, wchar_t* out, size_t cap)
{
    bool brand = false, clock = false;   // the widget items the strip holds
    for (const LayoutChild& c : p.strip.children) {
        if (c.widget == StripWidget::Brand) brand = true;
        if (c.widget == StripWidget::Clock) clock = true;
    }
    const wchar_t* what = (brand && clock) ? L"The brand and clock are"
                        : brand            ? L"The brand is"
                                           : L"The clock is";
    _snwprintf_s(out, cap, _TRUNCATE, L"%ls wider than the strip (%.0f of %.0f px).", what, need, have);
}

// Compile the strip against the whole artboard into p.stripRects; the content item compiles
// the layout's own root (BindChildRect) and the widget items fill p.widgets.
static void CompileStrip(DisplayProfile& p, float winW, float winH)
{
    PrepareStripWidgets(p, winW);
    p.stripRects.clear();
    CompileLayoutNode(p, p.strip, Rect{0.0f, 0.0f, winW, winH},
                      /*depth=*/0, kNoGridCoord, /*parentIdx=*/-1,
                      /*owningChild=*/nullptr, /*parentOfOwner=*/nullptr, /*owningChildIdx=*/-1,
                      p.stripRects);
    p.widgets.valid = true;
}

// The content item's record in p.stripRects and the end of its subtree (records are in
// depth-first order, so the subtree is the run after it whose parents are inside it).
// Returns false when the layout's root was not compiled.
static bool FindContentRecords(const std::vector<LayoutDebugRect>& rects, int& first, int& end,
                               std::vector<char>& inSubtree)
{
    first = -1;
    for (int i = 0; i < (int)rects.size(); ++i)
        if (rects[(size_t)i].editChild && rects[(size_t)i].editChild->stripContent) { first = i; break; }
    if (first < 0) return false;
    inSubtree.assign(rects.size(), 0);
    inSubtree[(size_t)first] = 1;
    end = first + 1;
    while (end < (int)rects.size()) {
        const int par = rects[(size_t)end].parentIdx;
        if (par < first || !inSubtree[(size_t)par]) break;
        inSubtree[(size_t)end] = 1;
        ++end;
    }
    return true;
}

// The editor's view of the compile: the layout's own root and its subtree, re-rooted (index,
// parent and depth), with no widget items, exactly as the editor has always seen it. The
// root's outer rect is the whole strip (the editor selects, centers and resizes the strip by
// it); its inner rect is where its children were laid out: between the widgets, inside its
// padding.
static void ExtractEditorView(DisplayProfile& p, float winW, std::vector<LayoutDebugRect>& out)
{
    out.clear();
    int first = -1, end = -1;
    std::vector<char> inSubtree;
    if (!FindContentRecords(p.stripRects, first, end, inSubtree)) return;
    out.reserve((size_t)(end - first));
    for (int i = first; i < end; ++i) {
        LayoutDebugRect d = p.stripRects[(size_t)i];
        d.depth    -= 1;
        d.parentIdx = (i == first) ? -1 : d.parentIdx - first;
        out.push_back(std::move(d));
    }
    LayoutDebugRect& root = out[0];
    root.outerX       = 0.0f;
    root.outerW       = winW;
    root.editChild    = nullptr;
    root.editParent   = &p.layout;
    root.editChildIdx = -1;
}

// A joined root's items are the strip's own: its record merges into the strip's (the strip
// takes its kind and gaps; its inner rect is inside both paddings, one of which is zero) and
// its children hang straight under the strip.
static void MergeContentIntoStrip(DisplayProfile& p)
{
    std::vector<LayoutDebugRect>& rects = p.stripRects;
    int first = -1, end = -1;
    std::vector<char> inSubtree;
    if (!FindContentRecords(rects, first, end, inSubtree) || rects.empty()) return;
    const LayoutDebugRect content = rects[(size_t)first];
    LayoutDebugRect& strip = rects[0];
    strip.type      = content.type;
    strip.columns   = content.columns;
    strip.rows      = content.rows;
    strip.rowGap    = content.rowGap;
    strip.columnGap = content.columnGap;
    strip.rationale = content.rationale;
    const ProfileLayout& L = p.layout;
    const ProfileLayout& S = p.strip;
    const int padL = L.padLeft + S.padLeft, padR = L.padRight  + S.padRight;
    const int padT = L.padTop  + S.padTop,  padB = L.padBottom + S.padBottom;
    strip.innerX = strip.outerX + (float)padL;
    strip.innerY = strip.outerY + (float)padT;
    strip.innerW = std::max(0.0f, strip.outerW - (float)(padL + padR));
    strip.innerH = std::max(0.0f, strip.outerH - (float)(padT + padB));
    for (int i = first + 1; i < (int)rects.size(); ++i) {
        LayoutDebugRect& d = rects[(size_t)i];
        if (inSubtree[(size_t)i]) d.depth -= 1;
        if (d.parentIdx == first)     d.parentIdx = 0;
        else if (d.parentIdx > first) d.parentIdx -= 1;
    }
    rects.erase(rects.begin() + first);
}

// ─── Step 5: top-level compile entry point ─────────────────
// Pure compile work. Editor-state invalidation (g_selectedRectIdx + drag state reset) was
// previously inline at the bottom of this function; it now lives at the editor-context call
// site in main.cpp (CompileActiveProfileLayoutForWindow). The dump path (which calls this
// from startup, before any editor mode exists) never needed the reset; behavior is
// byte-identical for both paths.
void CompileProfileLayout(DisplayProfile& p, float winW, float winH,
                          std::vector<LayoutDebugRect>& debugTarget)
{
    // warnings are compile-time output — must be reset every call so the validation report
    // reflects the LATEST compile, not an accumulation across hot-reload / resize /
    // profile-switch cycles.
    //
    // warnings are profile-state, not target-state — both the live and authored compiles
    // surface the same validation findings, so we clear here unconditionally. The two
    // compiles can race only in the single-threaded init path (authored at config load,
    // live at InitD2D) where the live compile runs LAST and is the final source of truth.
    p.layout.warnings.clear();
    if (!p.layout.validateOk) return;
    if (winW <= 0.0f || winH <= 0.0f) return;
    // manual-coord profile editor-visibility. Replaces the prior `type == None`
    // early-return: populates one leaf-flavor entry per zone so the editor's hit-test,
    // chrome render, and inspector see manual-coord zones the same way they see
    // layout-managed leaves. No LayoutChild tree exists for manual-coord, so editChild /
    // editParent / editChildIdx stay at their struct defaults (nullptr / -1). Identity
    // travels on zoneId. Out of scope here: resize handles (gated on editChild != nullptr
    // at consumer sites) and free-drag itself. The renderer draws a zone exactly at its
    // x/y/width/height, so the editor outline is that same rect.
    if (p.layout.type == LayoutType::Unset) {
        debugTarget.clear();
        for (const auto& z : p.zones) {
            LayoutDebugRect d{};
            d.outerX = z.x;
            d.outerY = z.y;
            d.outerW = z.width;
            d.outerH = z.height;
            d.innerX = d.outerX; d.innerY = d.outerY;
            d.innerW = d.outerW; d.innerH = d.outerH;
            d.zoneId    = z.id;
            d.parentIdx = -1;
            d.gridCol   = -1;
            d.gridRow   = -1;
            d.colSpan   = 1;
            d.rowSpan   = 1;
            debugTarget.push_back(std::move(d));
        }
        CompileStrip(p, winW, winH);   // the brand and clock (zones keep their coords)
        return;
    }
    debugTarget.clear();
    CompileStrip(p, winW, winH);
    ExtractEditorView(p, winW, debugTarget);
    if (RootJoinsStrip(p)) MergeContentIntoStrip(p);
    RecordOverflowClips(p, debugTarget);
}

void CompileStripOnly(DisplayProfile& p, float winW, float winH)
{
    if (winW <= 0.0f || winH <= 0.0f) return;
    CompileStrip(p, winW, winH);
}

float StripWidgetWidth(const DisplayProfile& p, StripWidget w)
{
    const LayoutChild* c = FindStripWidget(p, w);
    if (!c || !c->w.IsFixed()) return 0.0f;
    return std::round(std::max(0.0f, c->w.value));   // widget edges are whole pixels
}

static bool FindWidgetShadowKey(const EffectsConfig& fx, const wchar_t* key, WidgetShadow& out)
{
    auto it = fx.regionShadows.find(key);
    if (it == fx.regionShadows.end() || !it->second.explicitConfig) return false;
    out = { it->second.enabled && it->second.width > 0.0f, it->second.width, it->second.alpha, true };
    return true;
}

// No key: off (a format 1 layout's older keys were carried into the key on load).
static WidgetShadow WidgetShadowOff()
{
    const RegionShadow defaults;
    return { false, defaults.width, defaults.alpha, false };
}

WidgetShadow ResolveBrandShadow(const DisplayProfile& /*p*/, const EffectsConfig& fx)
{
    WidgetShadow s{};
    if (FindWidgetShadowKey(fx, L"brand", s)) return s;
    return WidgetShadowOff();
}

WidgetShadow ResolveClockShadow(const DisplayProfile& /*p*/, const EffectsConfig& fx)
{
    WidgetShadow s{};
    if (FindWidgetShadowKey(fx, L"clock", s)) return s;
    return WidgetShadowOff();
}

// ─── Widget fades ────────────────────────────────────────────

static bool FindWidgetFadeKey(const EffectsConfig& fx, const wchar_t* key, WidgetFade& out)
{
    auto it = fx.regionFades.find(key);
    if (it == fx.regionFades.end() || !it->second.explicitConfig) return false;
    out = { it->second.enabled && it->second.width > 0.0f, it->second.width, true };
    return true;
}

WidgetFade ResolveBrandFade(const DisplayProfile& /*p*/, const EffectsConfig& fx)
{
    WidgetFade f{};
    if (FindWidgetFadeKey(fx, L"brand", f)) return f;
    return { false, kDefaultFadeWidth, false };
}

WidgetFade ResolveClockFade(const DisplayProfile& /*p*/, const EffectsConfig& fx)
{
    WidgetFade f{};
    if (FindWidgetFadeKey(fx, L"clock", f)) return f;
    return { false, kDefaultFadeWidth, false };   // as the brand (older keys: see the header)
}

const RegionFade* FindZoneFade(const EffectsConfig& fx, const std::wstring& role,
                               const std::wstring& id)
{
    auto it = fx.regionFades.find(role);
    if (it == fx.regionFades.end() && id != role) it = fx.regionFades.find(id);
    if (it == fx.regionFades.end()) return nullptr;
    const RegionFade& rf = it->second;
    if (!rf.explicitConfig || !rf.enabled || rf.width <= 0.0f) return nullptr;
    return &rf;
}

}  // namespace LayoutCompile
