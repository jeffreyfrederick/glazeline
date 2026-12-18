// ────────────────────────────────────────────────────────────────────────────
// Glazeline — layout compile pipeline (data types).
//
// Pixel-in, pixel-out rect compiler. The authored profile_layout tree compiles into
// x/y/width/height fields on each ZoneConfig the renderer already reads; the renderer is
// unaware that those rects came from the compiler vs. manual coords. Compile-local types
// live in `namespace LayoutCompile` so they don't pollute file scope.
//
// Step 1: This header was extracted from main.cpp's inline LayoutCompile namespace. ONLY
// type / constant definitions moved this step — every function definition still lives in
// main.cpp. The header exists so the next slice steps (helper move, recursive traversal
// move, entry-point move) have a stable destination header to land against.
//
// What this header is NOT:
//   • A public API for the renderer (Compile* entry-point declarations land in a later
//     step).
//   • A retained scene graph or layout tree (the compile pass is a single traversal — no
//     retained tree, no per-frame cost).
//   • A generic layout framework (the compiler is handcrafted; the brief forbids generic
//     node systems / visitor frameworks / plugin layers).
//
// Pure data — no Win32, no Direct2D types, no rendering. Every TU that touches the compile
// pipeline reads these types from this header.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>
#include <vector>

#include "../scene_types.h"  // LayoutType / LayoutChild / ProfileLayout / DisplayProfile / ZoneConfig

namespace LayoutCompile {

// The smallest an item should be on either axis: every zone, container, widget and the
// strip. The compiler never enforces it (a file is laid out as written); the editor keeps
// its own edits at or above it and the status line names anything under it.
inline constexpr float kMinItemPx = 24.0f;

// Sub-rect carried through recursion. Same coordinate space as ZoneConfig
// (top-left origin, pixel units at compile time).
struct Rect { float x, y, w, h; };

// `depth` and `gridCoord` exist for debug-overlay capture; they have no effect on the
// compiled rects. `gridCoord` is {col,row,colSpan,rowSpan} for a child placed inside a grid
// (debug breadcrumb only), {-1,-1,1,1} otherwise.
struct GridCoord { int col, row, colSpan, rowSpan; };
static const GridCoord kNoGridCoord = {-1, -1, 1, 1};

// row/column/grid → axis selection for cross-axis sizing + alignment. Row major=x → cross
// adjustments touch y/h; column major=y → touch x/w; grid → touch both (independent width +
// height clips against the cell).
//
// Absolute opts out of cross-axis clipping entirely — the absolute solver already produces
// the final rect from authored x/y/w/h before BindChildRect runs, so ApplyCrossAxis must
// not re-clip width/height (which would re-interpret them as cross-axis constraints and
// shift the rect).
enum class AlignAxes { Row, Column, Grid, Absolute };

// Grid occupancy primitive — kept separate from traversal so a future explicit-
// placement source (col/row fields per child) can call mark() directly without
// going through findNextFree.
struct Occupancy {
    int               cols  = 0;
    int               rows  = 0;
    std::vector<bool> cells;  // size cols*rows; true = occupied

    void resize(int c, int r) { cols = c; rows = r; cells.assign((size_t)c * (size_t)r, false); }
    bool isFree(int c, int r, int cs, int rs) const {
        if (c < 0 || r < 0 || c + cs > cols || r + rs > rows) return false;
        for (int dr = 0; dr < rs; ++dr)
            for (int dc = 0; dc < cs; ++dc)
                if (cells[(size_t)(r + dr) * (size_t)cols + (size_t)(c + dc)]) return false;
        return true;
    }
    void mark(int c, int r, int cs, int rs) {
        for (int dr = 0; dr < rs; ++dr)
            for (int dc = 0; dc < cs; ++dc)
                cells[(size_t)(r + dr) * (size_t)cols + (size_t)(c + dc)] = true;
    }
};

// ─── Step 2: pure compile helpers ──────────────────────────
// Leaf-level helpers extracted to layout_compile.cpp. These functions are byte-identical to
// their prior static definitions in main.cpp — only the `static` qualifier dropped, because
// external linkage is required for cross-TU calls.

// Locate a zone in the profile by id. Returns null if missing — but closed mapping
// guarantees presence by the time compile runs, so a null return is a programmer bug.
ZoneConfig* FindZoneById(DisplayProfile& p, const std::wstring& id);

// emit a layout warning. Pushed to OutputDebugStringW AND collected into the profile so the
// validation report and overlay banner can surface it.
void EmitWarning(DisplayProfile& p, const std::wstring& msg);

// Inspector helpers — compose a human-readable note about how the child's cross-axis size
// was resolved. Appended to the rationale so the inspector panel shows the FULL derivation.
const wchar_t* AlignStr(LayoutAlign a);
std::wstring   DescribeCrossAxis(const LayoutChild& ch, AlignAxes axes,
                                 float availCrossW, float availCrossH);

// Row-major scan for the next free cs×rs block starting at (cursorC, cursorR).
// On success, writes the found cell back to the cursor refs and returns true.
// On failure (no free block fits in remaining grid), returns false; caller
// decides overflow behavior.
bool FindNextFree(const Occupancy& occ, int& cursorC, int& cursorR, int cs, int rs);

// ─── Step 3: recursive compile traversal entry point ───────
// Top-level dispatch: row/column/grid → matching algorithm, sub-rects piped recursively
// into nested layouts via BindChildRect.
//
// Padding is applied here BEFORE dispatch: the outer container rect gets shrunk by
// pl.{padLeft,padRight,padTop,padBottom} into an inner content rect. Inner extents are
// clamped to >= 0 (oversized padding warns). The debug overlay records BOTH outer and inner
// (so the gutter is drawable) at this point — before recursion, so the parent layer is
// captured before its children's layers.
//
// owningChild + parentOfOwner + owningChildIdx carry the editor back-link pointers for the
// container's debug rect. For the root container, all three are null/-1 (root is allocated
// by the profile, not by any LayoutChild).
//
// The full traversal stack (BindChildRect / ApplyCrossAxis / CompileLinear / CompileGrid)
// is file-static inside layout_compile.cpp — only this entry point is visible to callers
// (CompileProfileLayout in main.cpp Step 5).
void CompileLayoutNode(DisplayProfile& p, const ProfileLayout& pl, Rect container,
                       int depth, GridCoord gridCoord, int parentIdx,
                       const LayoutChild* owningChild,
                       const ProfileLayout* parentOfOwner,
                       int owningChildIdx,
                       std::vector<LayoutDebugRect>& debugTarget);

// ─── Step 5: top-level compile entry point ─────────────────
// Public entry point: compile the layout for a single profile against the given window
// pixel dimensions. No-op when the profile has no validated layout (manual coords are
// preserved untouched). Safe to call repeatedly.
//
// debugRects is cleared and repopulated on every call. It's a pure side-output of compile —
// read by the overlay render pass only; never mutates ZoneConfig. Clearing here ensures
// resize/profile-switch/hot-reload all keep the overlay in sync with the latest geometry.
//
// warnings[] is also cleared and repopulated on every call so the validation report
// reflects the LATEST compile, not an accumulation across hot-reload / resize /
// profile-switch cycles.
//
// Step 5 split: this function does the PURE compile work only. Editor-state invalidation
// (g_selectedRectIdx + g_editorHoverIdx + drag state reset) was previously inline at the
// bottom of this function; it now lives at the editor-context call site in main.cpp
// (CompileActiveProfileLayoutForWindow), because the layout compiler has no business
// knowing about editor state. The dump path (which calls this from startup, before any
// editor mode exists) never needed the reset; behavior is byte-identical for both paths.
// `debugTarget` is where the compile pass writes the per-rect side-output (overlay +
// inspector consume it). All current callers pass p.debugRects; the parameter is kept
// explicit so the function's outputs are obvious at the call site. (Historical: introduced
// an authored-resolution side-cache that aliased a sibling vector here, reverted.)
// ─── Brand and clock widths ─────────────────────────────────
// A widget's width: its strip item's Fixed width, rounded to whole pixels; 0 when the widget
// is not on the strip or its width is Fill (its compiled rect says how wide it is then).
float StripWidgetWidth(const DisplayProfile& p, StripWidget w);

// Whether the layout's own root (DisplayProfile::layout) is the strip's own items, so its
// rects are recorded straight under the strip and a format 2 file writes its items as the
// strip's: the strip's content item is plain (Fill, no margin, start) and either
//   • no widget is on the strip, the strip has no padding and the root is a row or column
//     (the root's direction, gap and padding are the strip's), or
//   • the root has the strip's direction and gap, and no padding.
// Otherwise the root is one group inside the strip. A format 1 strip is a plain row, so
// this is the rule format 1 files were laid out by: beside a widget only a row with no gap
// and no padding joins (the widgets never take a root's gap or padding).
bool RootJoinsStrip(const DisplayProfile& p);

// ─── Widget shadows ─────────────────────────────────────────
// The dark band a widget casts over the content beside it (toward the content; no side
// key). effects.regions.brand.shadow / effects.regions.clock.shadow {enabled, width, alpha}
// when the layout sets it; otherwise off, reported with RegionShadow's default width and
// strength. (A format 1 layout's older brand shadow keys are carried into
// effects.regions.brand.shadow on load, with kBrandShadowCarryAlpha when no strength was
// set.) fx is the effects the layout draws with (its own block, else the template's).
inline constexpr float kBrandShadowCarryAlpha = 0.95f;
struct WidgetShadow { bool enabled; float width; float alpha; bool fromKey; };
WidgetShadow ResolveBrandShadow(const DisplayProfile& p, const EffectsConfig& fx);
WidgetShadow ResolveClockShadow(const DisplayProfile& p, const EffectsConfig& fx);

// ─── Widget fades ───────────────────────────────────────────
// The content beside a widget thins out to nothing toward the widget's inner edge, over
// `width` px (no side key: the edge is the side facing the content).
// effects.regions.brand.fade / effects.regions.clock.fade {enabled, width} when the layout
// sets it; on when enabled and width > 0. Otherwise off, reported with kDefaultFadeWidth. (A
// format 1 layout's older clock fade keys are carried into effects.regions.clock.fade on
// load.)
struct WidgetFade { bool enabled; float width; bool fromKey; };
WidgetFade ResolveBrandFade(const DisplayProfile& p, const EffectsConfig& fx);
WidgetFade ResolveClockFade(const DisplayProfile& p, const EffectsConfig& fx);

// A zone's own Fade (effects.regions.<role or id>.fade, role first, as every region
// effect binds), or nullptr when it has none, it is turned off, or its width is not > 0.
const RegionFade* FindZoneFade(const EffectsConfig& fx, const std::wstring& role,
                               const std::wstring& id);

//
// The compiled tree's root is the stored strip (DisplayProfile::strip, the whole artboard),
// read as it is: its brand and clock items and the content item holding the layout's own
// root. Every rect goes to p.stripRects; debugTarget gets the editor's view of the same
// compile (the layout's own root first, its outer rect the whole strip, no widget items).
void CompileProfileLayout(DisplayProfile& p, float winW, float winH,
                          std::vector<LayoutDebugRect>& debugTarget);

// A layout with no tree to compile (FAILED): places only the brand and clock in the strip
// (p.widgets, p.stripRects), so they draw as they would around any layout.
void CompileStripOnly(DisplayProfile& p, float winW, float winH);

// The plain-words note for a strip whose brand and clock items (with any chrome rect's
// offset) need more room than it has, naming only the widgets the strip holds:
// "The brand and clock are wider than the strip (300 of 280 px)." Written into out (cap
// characters). The compiler warns with it; the editor's status line shows it. A warning
// only: the layout still compiles (the content gets no room, the end of the clock is cut).
void DescribeStripOverflow(const DisplayProfile& p, float need, float have, wchar_t* out, size_t cap);

}  // namespace LayoutCompile
