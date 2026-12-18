// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor structure: where new items go, a container's direction, gap and
// padding, Clear strip, and what a delete takes with it.
//
// The editor's "Strip" is the layout root (DisplayProfile::layout, debugRects[0]); a
// "Container" is any nested ProfileLayout, Across (LayoutType::Row) or Stacked
// (LayoutType::Column). Grid stays for the test fixtures and is never made here.
//
// Every edit here is one undo step. UI thread only.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "../scene_types.h"

// Where Add (and Paste) put a new item: inside the selected container at its end, right
// after the selected zone or container in its parent, right after the selected widget
// (the start of the strip for a widget at the start, the end for one at the end), else at
// the end of the strip, which is just before a widget that ends it. Never a new container.
struct AddPlacement {
    ProfileLayout* parent = nullptr;
    int            index  = 0;
};
AddPlacement Editor_Structure_AddPlacement(DisplayProfile& p);

// Inserts `c` at the placement (a full grid grows a row, or a column when it is one row)
// and returns the inserted child.
LayoutChild* Editor_Structure_Insert(const AddPlacement& at, LayoutChild&& c);

// A new container's direction: the opposite of its parent's (Across in a grid).
LayoutType Editor_Structure_NewContainerType(const ProfileLayout& parent);

// The container a compiled rect lays out: the root's ProfileLayout or a nested one;
// nullptr for a zone or a bad index.
ProfileLayout* Editor_Structure_ContainerOf(DisplayProfile& p, int debugIdx);

// The gap between a linear container's items (its main-axis gap).
int  Editor_Structure_MainGap(const ProfileLayout& pl);
// True with the value when all four padding sides are the same.
bool Editor_Structure_UniformPadding(const ProfileLayout& pl, int* out);

// Direction / Gap / Padding of the container at debugIdx (the strip is debugIdx 0). Each a
// single undo step; nothing happens when the value is already that. `typed`: called from
// the inspector's own commit of a typed value, which keeps its field focused (so the
// inspector is not flushed first).
void Editor_SetContainerDirection(HWND hwnd, int debugIdx, LayoutType type);
void Editor_SetContainerGap(HWND hwnd, int debugIdx, int px, bool typed = false);
void Editor_SetContainerPadding(HWND hwnd, int debugIdx, int px, bool typed = false);

// True when the strip has no zone, container or widget.
bool Editor_Structure_StripIsEmpty(const DisplayProfile& p);

// Clear strip: every zone, container and widget leaves, with their effects, animation
// overrides and widget settings. The strip keeps its size, direction, gap and padding. One
// undo step, no prompt. Selects the strip.
void Editor_ClearStrip(HWND hwnd);

// After zones left the layout and p.zones: drops the effects.regions entries, transitions
// and animation overrides filed under their ids or roles, unless a remaining zone (or a
// widget on the strip, for "brand" / "clock") still uses that key.
void Editor_Structure_ForgetZones(DisplayProfile& p, const std::vector<ZoneConfig>& removed);

// ─── Sizes (format 2 step 5) ─────────────────────────────────────────────────
// The editor keeps what it writes at or above the one minimum, LayoutCompile::kMinItemPx
// (24 px), for every zone, container, widget and the strip. A size a file already holds is
// never changed behind the user's back; these only bound what a typed value can become.
//
// The smallest an item can be along one axis (axisW: width) with nothing in it under the
// minimum: a Fixed size is its own (a file's value as it is), a Fill zone or widget the
// minimum, a Fill container what its items need (but at least the minimum). Margins on
// that axis are included. Grids (test fixtures only) count the minimum per track.
float Editor_Size_ItemMin(const DisplayProfile& p, const LayoutChild& c, bool axisW);
// What a container's items need along one axis, its padding included (0 when it is empty).
float Editor_Size_ContainerMin(const DisplayProfile& p, const ProfileLayout& pl, bool axisW);
// The smallest the strip can be along one axis: its items (the brand and clock at their
// widths, the layout's items as Editor_Size_ItemMin says), gaps and padding; at least the
// minimum. `except`: count that widget as taking no room (its own limit is the rest).
float Editor_Size_StripMin(const DisplayProfile& p, bool axisW,
                           StripWidget except = StripWidget::None);
// The widest a brand or clock can be typed or dragged: the strip less everything else on
// it at its smallest. At least the minimum.
float Editor_Size_WidgetMaxWidth(const DisplayProfile& p, StripWidget w);

// Room left along a container's direction when every item in it is Fixed (decision 5):
// the container at debugIdx (the strip is 0), in whole pixels. 0 when an item is Fill, the
// container is empty or a grid, or nothing is left.
int  Editor_Size_FreePx(const DisplayProfile& p, int debugIdx);
// "Make last item Fill": the last item of the container at debugIdx becomes Fill along the
// container's direction (share 1). One undo step; the container stays selected.
void Editor_Size_MakeLastFill(HWND hwnd, int debugIdx);

// ─── Sides (format 2 step 6) ─────────────────────────────────────────────────
// Every side of every item drags: zones, containers, the brand and the clock (the strip's own
// sides are its width and height, editor_input). The side dragged moves and every other edge
// stays where it was:
//   • a side shared with a neighbor moves the space between the two: the item's size on that
//     axis becomes Fixed, a Fixed neighbor gets its new size, a Fill neighbor stays Fill and
//     takes the rest (its share is set so the other Fill items keep their sizes);
//   • a side at the container's edge, or beside free space (a margin), makes the size Fixed
//     and the margin on that side ("Space") takes the change, so the opposite edge
//     stays put. A last item's trailing side with free room after it (nothing Fill left)
//     grows into that room before it eats its margin;
//   • a side across the container (top / bottom in an Across one, left / right in a Stacked
//     one, all four in a grid cell) makes that size Fixed; the margin on the side the item
//     is aligned to keeps it in place.
// Nothing goes under LayoutCompile::kMinItemPx (a container: what its items need), the
// item or the neighbor; the drag stops there. The neighbors are the items beside it in the
// compiled strip (DisplayProfile::stripRects), so a zone beside the brand or clock shares
// its side with that widget when the layout's root joins the strip.
enum class ItemSide : uint8_t { Left, Top, Right, Bottom };

struct SideDrag {
    enum class Kind : uint8_t { Shared, Space, Cross };
    bool         ok       = false;
    Kind         kind     = Kind::Space;
    LayoutChild* item     = nullptr;
    bool         axisX    = true;    // the side's axis: left / right
    bool         trailing = false;   // right / bottom
    float        a = 0.0f, b = 0.0f; // the item's leading and trailing edges at the start
    float        lo = 0.0f, hi = 0.0f;   // where the dragged edge may go
    float        start = 0.0f;       // where it is now (a or b)
    // Shared: the neighbor across the side, its size now, and how its Fill share is set.
    LayoutChild* nb        = nullptr;
    float        nbSize    = 0.0f;
    bool         nbOnlyFill = false;  // the only Fill item: it takes the rest by itself
    float        unit      = 0.0f;    // px per share among the neighbor's Fill siblings
    // Space: the margin that takes the change, as it is now, and the free room after a last
    // item's trailing side.
    float*       margin      = nullptr;
    float        marginStart = 0.0f;
    bool         freeMode    = false;   // last item, nothing Fill beside it: room after it
    float        freeAfter   = 0.0f;
    // Cross: the extent the item sits in across its container (a grid: its cells).
    float        c0 = 0.0f, c1 = 0.0f;
};

// The drag of `side` of `item` as the last compile placed it. ok is false when the item is
// not in the compiled strip (the root, a manual-coordinate zone) or has nowhere to go.
bool  Editor_Side_Plan(const DisplayProfile& p, LayoutChild* item, ItemSide side, SideDrag& out);
// The edge, kept where the drag can put it (whole pixels).
float Editor_Side_Clamp(const SideDrag& d, float edge);
// Writes the item (and neighbor / margin) for the edge at `edge`. The caller recompiles.
void  Editor_Side_Apply(const SideDrag& d, float edge);

// ─── Space ───────────────────────────────────────────────────────────────────
// A margin's band on the canvas: the room it keeps, in artboard coordinates. Along the
// container's direction it runs the container's full depth (full height in an Across one);
// across it, the item's own length.
struct MarginBand {
    LayoutChild* item = nullptr;
    ItemSide     side = ItemSide::Left;
    float        px   = 0.0f;
    float        l = 0.0f, t = 0.0f, r = 0.0f, b = 0.0f;
};
// Every margin band of the compiled strip, in compile order.
void Editor_Side_MarginBands(const DisplayProfile& p, std::vector<MarginBand>& out);
// The item's margins in words, for the Size card: "left 16 px", "left 16 px, top 8 px".
std::wstring Editor_Side_MarginText(const LayoutMargin& m);
// A short name for an item in trace lines: its zone id, "brand", "clock", or "container".
std::wstring Editor_Side_ItemName(const LayoutChild& c);
// The brand's and clock's painted rects now, and the step that keeps them: after an edit,
// a widget with no height of its own that changed while the strip did not gets the height it
// had (Fixed). True when it gave one; the caller lays out again.
struct EditorWidgetRects { D2D1_RECT_F brand, clock; };
EditorWidgetRects Editor_Side_WidgetRects();
bool Editor_Side_KeepWidgetHeights(DisplayProfile& p, const EditorWidgetRects& before);

// Clear: the margin on `side` goes (every side when allSides). The side goes back to where
// the margin ended and the opposite edge stays: a Fixed size grows by the margin (on a side
// across the container, only the side it is aligned to). One undo step; the item stays
// selected. Returns false when there was nothing to clear.
bool Editor_ClearMargin(HWND hwnd, LayoutChild* item, ItemSide side, bool allSides);
