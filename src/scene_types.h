// ────────────────────────────────────────────────────────────────────────────
// Glazeline — scene data model.
//
// The renderer's authored shape AND the runtime-derived scene that the renderer iterates
// per frame. Every TU that touches the scene (layout compiler, runtime application, editor
// overlays, dump formatter, render path) reads these structs.
//
// ─── Two categories of citizen ─────────────────────────────────────────────
//
// Permanent layout-grammar citizens (this header is their structural home):
//   • TextAlign / ZoneMode / RenderMode / Edges / ZoneConfig
//   • LayoutType / LayoutAlign / LayoutChild / LayoutDebugRect / ProfileLayout
//   • DisplayProfile
//   • kMaxLayoutDepth
//
// These describe the AUTHORED layout grammar — the static shape of a profile declared in
// config.json. They are owned by the layout-compile cluster (src/layout/layout_compile.cpp)
// and consumed by every reader of the compiled layout. They will continue to live here.
//
// Parked-pending-content-cluster (content/runtime data model — citizens pragmatically
// housed here until a future content-cluster slice gives them a permanent home):
//   • ColorSpec
//   • BadgeStyle / EffectType / Effect / ElemType / Element
//   • ItemMode / Slide / CarouselGroup
//   • ZoneMetrics / Zone
//   • ContentSnapshot
//
// These describe per-frame RUNTIME state — Zones with carousel timers, the Elements they
// shape into IDWriteTextLayouts, the ContentSnapshot the worker thread hands off to the
// renderer. They're parked here because scene_types.h is the most-shared engine-data header
// today; layout-runtime (src/render/render_layout.cpp), the render path (main.cpp), the
// editor (src/editor/*), and the content worker (main.cpp) all need them visible. When a
// content cluster slice scopes in a future phase, these migrate wholesale with it —
// including ColorSpec, which was the first parker and remains the precedent shape for this
// section.
//
// ─── Header dependencies ───────────────────────────────────────────────────
//
// d2d1.h    — D2D1_COLOR_F, D2D1_GRADIENT_STOP (ColorSpec). dwrite.h  — IDWriteTextFormat,
// IDWriteTextLayout (Zone, Element). wrl/client.h — Microsoft::WRL::ComPtr (Zone::fmt*,
// Element::layout).
//
// The parked runtime types drag dwrite.h + wrl/client.h into every TU that includes
// scene_types.h. This is intentional — they ride along with the runtime types until the
// content-cluster slice provides a narrower home.
//
// extracted layout-grammar types from main.cpp so editor_overlay.cpp can compile against
// the same definitions main.cpp uses. ColorSpec parked here. BadgeStyle / EffectType /
// Effect / ElemType / Element / ItemMode / Slide / CarouselGroup / ZoneMetrics / Zone /
// ContentSnapshot parked here. AppConfig and its sub-trees migrated to src/app_config.h
// (config-domain published surface).
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <d2d1.h>          // D2D1_COLOR_F, D2D1_GRADIENT_STOP — ColorSpec
#include <dwrite.h>        // IDWriteTextFormat, IDWriteTextLayout — Zone, Element
#include <wrl/client.h>    // Microsoft::WRL::ComPtr — Zone::fmt*, Element::layout

// ─── PARKED: content / rendering primitive types ───────────────────────────
// (See parking-vs-permanent split in the header docblock at top.)
//
// ColorSpec — a fill spec: a solid color OR a list of gradient stops with an angle.
// Consumed by render_brushes.{h,cpp} (MakeGradBrush / CsBrush) and by app_config.h's
// TransitionBlend / RegionBackground / RegionOverlay (the region-effects schema), plus the
// badge-fill / text-color paths in main.cpp.
struct ColorSpec {
    D2D1_COLOR_F                    solid      = {1.0f, 1.0f, 1.0f, 1.0f};
    std::vector<D2D1_GRADIENT_STOP> gradStops;
    float                           gradAngle  = 90.0f;
    bool                            isGradient = false;
    // F33-1a: in-memory-only stable IDs parallel to gradStops, used by the editor's
    // gradient-stop selection to survive sort / color edit / opacity edit / reorder. NEVER
    // serialized — fresh IDs on every parse (initial load, hot-reload, settings.json
    // override merge). Bootstrapped by ParseColorSpec in config_parse.cpp immediately after
    // gradStops is populated. Selection state holds a stopId rather than an array index;
    // the "structural gradient change" selection-clear condition covers any in-flight
    // selection that would dangle on a regenerated ID after hot-reload.
    std::vector<int>                stopIds;
};

// Recursion cap for the layout tree. Validator rejects authoring beyond this
// depth; the compiler asserts it as a safety net; the overlay's breadcrumb
// uses it as a path-length bound. 16 is comfortably beyond any practical
// authored layout and well under any stack-frame risk.
static constexpr int kMaxLayoutDepth = 16;

// Per-zone horizontal alignment for static-mode content.
enum class TextAlign { Left, Center, Right };

// ─── Flex-cell controls ────────────────────────────────────────────
// A static cell behaves like a single-row horizontal flex container. These three axes plus
// a gap describe how its items distribute and align. Every default is chosen to reproduce
// the PRE-flex behavior exactly, so adding the fields cannot shift any existing profile's
// render or its serialized form:
//
//   • mainAxisJustify — horizontal distribution. Inherit (default) defers to the legacy
//     `hAlign` (Left/Center/Right) so untouched zones are unaffected until a zone
//     explicitly authors "justify". Start/Center/End mirror hAlign; the distribute modes
//     (SpaceBetween/SpaceEvenly) spread slack between items and have no hAlign equivalent.
//     Only meaningful for static (non-scrolling) cells.
//   • crossAxisAlign — vertical placement within the cell band. Center is today's block
//     paragraph-center behavior, so Center is the back-compat default. Baseline aligns
//     mixed font sizes on a shared text baseline.
//   • overflowMode — what happens when items exceed the main-axis extent. Clip is today's
//     behavior (content drawn at its offset, clipped by the zone rect), so Clip is the
//     back-compat default; Shrink/Wrap/Scroll are opt-in.
enum class MainAxisJustify { Inherit, Start, Center, End, SpaceBetween, SpaceEvenly };
enum class CrossAxisAlign  { Top, Center, Bottom, Baseline };
enum class OverflowMode     { Clip, Shrink, Wrap, Scroll };

// Zone-level GEOMETRIC layout flag. After the item-presentation refactor, zones no longer
// dictate rendering semantics (those live on each item via ItemMode); zones are pure layout
// containers + carousel managers. This flag only affects where the zone sits in the window:
//   • ticker — zone occupies the carousel lane between brand and clock chrome
//   • static — zone spans the full window (no reserved gutters)
// JSON keys "layout_mode": "ticker"/"static" (back-compat: legacy "mode" + "full_width" bool).
enum class ZoneMode { Ticker, Static };

// scrollSpeed: per-zone scroll velocity in design-pixels-per-second; 0 → inherit
// g_cfg.animation.scroll.speed.
//
// Render-mode flag: how a region treats its edges.
//   • Bounded  — region respects its rect bounds. Backgrounds and overlays paint strictly
//                inside the rect. Default; correct for isolated panels.
//   • Seamless — region's bg/overlay extends across explicitly declared edges (see Edges).
//                There is NO implicit chrome-row extension — every direction must be
//                opted into individually via render.edges.
enum class RenderMode { Bounded, Seamless };

// Per-edge participation flags. When a region is in Seamless mode, ONLY the edges
// flagged here extend; all others stay at the zone's declared rect.
//   • left   → dest.left  = brandW       (eat the brand-margin gap leftward)
//   • right  → dest.right = winW         (eat the clock area rightward)
//   • top    → dest.top   = 0            (eat space above)
//   • bottom → dest.bottom = winH        (eat space below)
//
// fadeLeft / fadeRight: opt-in alpha falloff in the corresponding extension strip.
// When set AND the matching extension edge is enabled, the bg/overlay alpha fades
// from 1.0 at the zone's natural edge to 0.0 at the chrome boundary — implemented
// as a D2D opacity-mask layer wrapping the bg/overlay paint. Hard extension (no
// fade) remains the default; existing configs keep their visual.
//
// All flags default false. An empty Edges set with mode=seamless is equivalent to bounded.
struct Edges {
    bool  left      = false;
    bool  right     = false;
    bool  top       = false;
    bool  bottom    = false;
    bool  fadeLeft  = false;
    bool  fadeRight = false;
    // fadeWidth — width (in pixels) of the alpha ramp inside the EXTENSION strip.
    //   0    — ramp spans the full extension (default; alpha 1 at natural edge,
    //          alpha 0 at chrome boundary).
    //   > 0  — ramp is fadeWidth pixels wide, starting at the natural edge and
    //          ending fadeWidth into the extension. Beyond that, alpha stays 0.
    // The natural rect itself stays at full alpha — content (text/badges) inside
    // alerts is never tinted by the fade. The fade lives entirely in the strip
    // of pixels OUTSIDE the zone, blending into adjacent regions.
    float fadeWidth = 0.0f;
    bool any() const { return left || right || top || bottom; }
};

// Identity model: role + id.
//   • role — semantic identity. Reserved values: "main", "footer", "alerts", "brand",
//            "clock". Determines how content and effects bind, and which animation
//            overrides apply. Constant across profiles; never instance-specific.
//   • id   — layout instance identity. Unique per profile. Distinguishes multiple
//            instances of the same role within one profile (e.g., two "main" panels).
//            When omitted in config, defaults to the role string for back-compat.
// Content binds to role unless an explicit id-keyed override is present.
struct ZoneConfig {
    std::wstring role;
    std::wstring id;
    float        x           = 0.0f;
    float        y           = 0.0f;
    float        width       = 0.0f;
    float        height      = 0.0f;
    // Clip, set by the layout compiler only for a zone that sticks out of a container it
    // sits in (a Fixed width that overflows its row, a Fixed height that overflows its
    // column): the part past the container's inner edge is not drawn. clipped=false means
    // nothing to cut.
    bool         clipped     = false;
    float        clipLeft    = 0.0f;
    float        clipRight   = 0.0f;
    float        clipTop     = 0.0f;
    float        clipBottom  = 0.0f;
    ZoneMode     mode        = ZoneMode::Ticker;
    RenderMode   renderMode  = RenderMode::Bounded;
    Edges        edges;       // ignored unless renderMode == Seamless
    float        scrollSpeed = 0.0f;
    float        fontSize    = 0.0f;   // 0 = inherit g_cfg.typography.carousel.size
    // Per-zone content font family. Empty = inherit profile typography.family
    // (the existing path). When set: resolves against g_sysColl at format-
    // create time; if the family isn't installed on this machine the format
    // explicitly falls back to Geist (g_fontColl) — never to Windows' default
    // (Segoe UI). Render path consumes via ComputeAllZoneMetrics; chrome is
    // unaffected (chrome uses g_fontCollEditor, a separate Geist-only
    // collection).
    std::wstring fontFamily;
    // Per-zone weight / italic overrides — parallel to fontFamily's
    // empty-means-inherit pattern. The sentinel form depends on the
    // underlying DirectWrite enum:
    //   • fontWeight: DWRITE_FONT_WEIGHT (int enum, valid values 100..900).
    //     0 = inherit profile typography (carousel role's weight). Concrete
    //     values pass through to CreateTextFormat — synthesis (faux-bold)
    //     fires automatically when the family lacks the chosen weight.
    //   • fontItalic: tri-state int (0=inherit / 1=normal / 2=italic).
    //     DWRITE_FONT_STYLE has NORMAL=0 which conflicts with a 0-sentinel,
    //     so the field stores its own tri-state rather than DWRITE_FONT_STYLE
    //     directly. Maps at render-resolution time: 1 → FONT_STYLE_NORMAL,
    //     2 → FONT_STYLE_ITALIC. Synthesis (faux-italic) fires automatically
    //     when the family lacks a real italic variant. OBLIQUE collapses into
    //     italic for round-trip purposes (the toggle UI exposes only italic).
    DWRITE_FONT_WEIGHT fontWeight = (DWRITE_FONT_WEIGHT)0;
    int                fontItalic = 0;
    TextAlign    hAlign      = TextAlign::Left;
    // Flex-cell controls. Sentinels reproduce legacy behavior; see the enum block above.
    // Absent in JSON → these defaults → no serialized output.
    MainAxisJustify mainAxisJustify = MainAxisJustify::Inherit;
    CrossAxisAlign  crossAxisAlign  = CrossAxisAlign::Center;
    float           itemGap         = 0.0f;   // extra inter-item gap, px; 0 = none
    OverflowMode    overflowMode    = OverflowMode::Clip;
    std::wstring syncGroup;   // empty = independent timing; shared key = lockstep item-cycle

    // parse-only flag set when ANY of x/y/width/height was present in the zone's JSON. Used
    // by profile-layout validation to detect mixed ownership (a zone cannot have both
    // layout-managed geometry and manual coords). Not propagated to runtime Zone; not
    // consulted after validation.
    bool         _hasAuthoredCoords = false;
};

// ─── Profile layout ────────────────────────────
// Optional, per-profile. When present, the layout COMPILES into the same x/y/width/height
// fields on each ZoneConfig the renderer already reads. The renderer is unaware: it sees
// rect-bearing ZoneConfigs either way.
//
// Authoring shape (config.json, sibling of zones[]):
//   "profile_layout": {
//     "type": "row" | "column" | "grid",
//     "gap":  <px>,
//     "columns": <int>,   // grid only
//     "rows":    <int>,   // grid only
//     "children": [
//       // LEAF: binds a sub-rect to a zone.
//       { "zone": "<id>", "size": <px> | "flex": <weight>, ... },
//       // CONTAINER: subdivides its sub-rect with another layout.
//       { "size": <px> | "flex": <weight>,
//         "layout": { "type": "...", "children": [ ... ] } }
//     ]
//   }
//
// Each child is leaf XOR container — exactly one of {zone, layout} populated. Sizing/span
// fields apply uniformly: a container's outer slot is sized at its parent's level, then its
// `layout` subdivides that slot recursively.
//
// Closed mapping (whole-tree, root-only check): every zone in zones[] must appear EXACTLY
// once across all leaves of the tree, and every leaf must reference an existing zone id. A
// zone bound by the layout cannot also have manual x/y/w/h — that's a hard error.
//
// Compile contract: pixel-in, pixel-equivalent design coords out, written directly into
// ZoneConfig.{x,y,width,height}. Recursion happens only inside the compiler — no retained
// tree, no per-frame cost. Re-runs on profile activation + window resize so fixed-px sizes
// stay fixed across resizes.
//
// Deliberately omitted (NOT a CSS engine): alignment / justify axis options, percentage /
// intrinsic / auto-content sizing, flex-shrink/grow negotiation, explicit grid placement
// (col/row), wrapping, padding/margin/border on containers, layout templates / inheritance,
// z-index / overlap, runtime layout solving, retained layout trees.
//
// absolute positioning IS supported, as a deliberate container variant for what was
// previously the manual-coord path. An Absolute container places children at their stored
// x/y/w/h coords (normalized 0..1 within the parent rect), unlike Row/Column/Grid which
// solve placement automatically. The Absolute solver is intentionally trivial — no overflow
// negotiation, no z-stacking, no overlap detection. Children are placed in declaration
// order; subsequent children paint over earlier ones at the renderer's discretion. Unset =
// sentinel for "no profile_layout key" / parse failure / leaf marker (LayoutChild with a
// zoneId carries Unset as its own layout type). The four other values are the actual
// container kinds. Pre-Phase-30.9 this enum distinguished manual-coord profiles (Unset)
// from layout-managed (everything else); post-30.9 every shipped profile carries a real
// layout type and Unset is reached only via parse error or the leaf marker. Row/Column/Grid
// are the only container kinds; Unset is the leaf/parse-failure sentinel.
enum class LayoutType { Unset, Row, Column, Grid };

// A widget item in the compiled strip (LayoutChild::widget, LayoutDebugRect::widget).
enum class StripWidget : uint8_t { None, Brand, Clock };

struct ProfileLayout;  // forward decl — LayoutChild owns one by unique_ptr.
struct LayoutChild;    // forward decl — LayoutDebugRect back-pointer.

// One entry inside a profile_layout's children array.
//
// LEAF vs CONTAINER:
//   • zoneId set, nested null → leaf (writes its sub-rect into a ZoneConfig)
//   • zoneId empty, nested set → container (recursively subdivides its sub-rect)
//   • both set / neither set    → hard error (caught in validate)
//
// Sizing model — applies to leaves AND containers identically: a width and a height, each
// Fixed pixels or Fill (AxisSize). In a row / column the main axis is Fixed (exact) or Fill
// (consumes weight/Σweight of the leftover after the Fixed sum); the cross axis is Fill
// (full extent) or Fixed (cut to the extent). In a grid the cell sizes the child and a Fixed
// width / height cuts it inside the cell.
//
// Span model (grid): default 1×1; values out of range are caught in validate.
//
// `nested` is owned by unique_ptr because ProfileLayout transitively contains LayoutChild —
// direct value-recursion is impossible. Move-only by consequence; the project never copies
// LayoutChild / ProfileLayout / DisplayProfile, only moves them via push_back /
// move-assignment, so this is contained. Row → vertical placement; column → horizontal
// placement; grid → both axes inside the cell (the same value applies uniformly — no
// per-axis flexbox alignment). Only meaningful when child cross-size is smaller than the
// available cross extent.
enum class LayoutAlign { Start, Center, End };

// Debug overlay snapshot. Captured during CompileLayoutNode (zero extra layout work — the
// rects are already computed) and consumed by the overlay render pass. Pure side-output:
// clearing or omitting it has no effect on ZoneConfig rects. Cleared and rebuilt on every
// recompile.
struct LayoutDebugRect {
    float        outerX, outerY, outerW, outerH;   // pre-padding container rect
    float        innerX, innerY, innerW, innerH;   // post-padding content rect (== outer when no padding)
    LayoutType   type;                              // Row / Column / Grid (None never recorded)
    int          depth;                             // 0 at root
    int          columns, rows, rowGap, columnGap;  // grid only; 0 otherwise
                                                    // Split symmetric `gap` into independent
                                                    // rowGap / columnGap. Row/Column
                                                    // containers mirror only the relevant axis
                                                    // (Row → columnGap is the X stride; Column
                                                    // → rowGap is the Y stride); the other
                                                    // axis tracks 0 in the legacy single-gap
                                                    // interpretation.
    std::wstring zoneId;                            // leaf label (empty when this entry is a container)
    StripWidget widget = StripWidget::None;         // a brand / clock leaf of the strip (zoneId empty)
    bool         isContainer;                       // true → container; false → leaf rect
    int          gridCol, gridRow;                  // grid leaf only (or container child placed in a grid); -1 otherwise
    int          colSpan, rowSpan;                  // grid only; 1 otherwise
    // index into debugRects of this entry's immediate parent container. -1 for the root
    // container. Captured during compile (no extra layout work) so the overlay can walk a
    // root→leaf breadcrumb without re-traversing the ProfileLayout tree.
    int          parentIdx;

    // inspector: human-readable rationale describing HOW this rect's size + position were
    // derived (main-axis sizing rule, cross-axis rule, padding contribution, grid
    // placement). Composed at compile time inside CompileLinear / CompileGrid /
    // CompileLayoutNode and rendered into the selection panel when this rect is selected.
    // Kept short — single line per axis — so it stays inside the panel without scrolling.
    std::wstring rationale;

    // ─── editor back-pointers ──────────────────────────────────────
    // Populated during compile so the editor can map a clicked rect to the ProfileLayout
    // node / LayoutChild that produced it without re-traversing the source tree. NEVER
    // dumped (memory-only — by design, parallels how `rationale` is intentionally excluded
    // from DumpProfileToStream).
    //
    // Stale-pointer hazard: the ProfileLayout tree is owned by g_cfg, which is replaced on
    // any layout recompile. Editor must clear g_editorHoverIdx / g_editorSelectIdx whenever
    // debugRects rebuilds.
    //
    // Semantics:
    //   • Root container: editChild=nullptr, editParent points to the profile's
    //     ProfileLayout (mutating padding/gap is OK).
    //   • Non-root rect:  editChild points to the LayoutChild within editParent->children,
    //     editChildIdx is its index.
    LayoutChild*   editChild     = nullptr;
    ProfileLayout* editParent    = nullptr;
    int            editChildIdx  = -1;       // index of editChild in editParent->children; -1 for root
};

// One axis of a child's size: Fixed pixels, or Fill (a weight: the share of what is left
// after the Fixed sizes). Width is always horizontal and height always vertical, whatever
// the parent's direction.
//   • Along the parent's direction (a row child's width, a column child's height) Fixed is
//     exact and the Fill children share the leftover by weight.
//   • Across it (a row child's height, a column child's width, both in a grid) Fill takes
//     the whole extent and its weight is unused; Fixed is cut to the extent and placed by
//     `align`.
enum class SizeMode : uint8_t { Fill, Fixed };
struct AxisSize {
    SizeMode mode  = SizeMode::Fill;
    float    value = 1.0f;   // Fixed: pixels. Fill: weight.

    bool IsFixed() const { return mode == SizeMode::Fixed; }
    bool IsFill()  const { return mode == SizeMode::Fill; }
    static AxisSize Fixed(float px)           { return {SizeMode::Fixed, px}; }
    static AxisSize Fill(float weight = 1.0f) { return {SizeMode::Fill, weight}; }
    bool operator==(const AxisSize& o) const  { return mode == o.mode && value == o.value; }
    bool operator!=(const AxisSize& o) const  { return !(*this == o); }
};

// Space kept clear on each side of a child, in pixels, outside its size. Key "margin" in a
// format 2 layout, written only when not all zero.
struct LayoutMargin {
    float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
    bool operator==(const LayoutMargin& o) const {
        return left == o.left && top == o.top && right == o.right && bottom == o.bottom;
    }
    bool operator!=(const LayoutMargin& o) const { return !(*this == o); }
};

struct LayoutChild {
    std::wstring                   zoneId;
    std::unique_ptr<ProfileLayout> nested;
    int                            colSpan   = 1;
    int                            rowSpan   = 1;

    // Width and height (see AxisSize) and margin. A layout file (format 1) names sizes by
    // the parent's direction — row_width / row_height, column_height / column_width,
    // cell_width / cell_height, flex — and config_parse maps them onto w and h (an absent
    // cross size is Fill). The helpers below give that per-direction view.
    AxisSize                       w;
    AxisSize                       h;
    LayoutMargin                   margin;

    // Items of the strip only (DisplayProfile::strip): a brand or clock item (`widget`, a
    // leaf with no zone), or the item that holds the layout's own root (`stripContent`:
    // compiled from DisplayProfile::layout, which the strip does not own).
    StripWidget widget       = StripWidget::None;
    bool                           stripContent = false;

    // B: x/y/hasX/hasY retired with the absolute layout type.

    // alignment — applies on the cross axis (or both grid axes) when the child's resolved
    // cross-size is smaller than available space.
    LayoutAlign                    align     = LayoutAlign::Start;

    // Explicit grid placement. Both set → place at (col,row). Both unset → existing
    // auto-placement. Exactly one set → hard error.
    int                            col       = 0;
    int                            row       = 0;
    bool                           hasCol    = false;
    bool                           hasRow    = false;
};

// Result of parsing a profile_layout block. Pre-existing zone rects (from a prior valid
// compile) are preserved untouched so the renderer doesn't crash, but the failure is loud —
// operators must fix the layout.
//
// Recursion: a child may own a nested ProfileLayout via LayoutChild::nested. The shape
// itself is identical at every depth. validateOk is set on the ROOT only — nested nodes
// carry no validation flag of their own; any sub-tree parse failure fails the root and
// aggregates errors into the root's errors[].
//
// padding: shrinks the container's outer rect to an INNER content rect before any gap /
// cell math. Applies once per container, no inheritance, no margin-collapse. Negative
// components → hard error; oversized → warning + clamp inner extent to 0 (overflow rendered
// deterministically).
//
// diagnostics: errors and warnings are accumulated for the validation report. errors[] is
// parse-time, set once at LoadAppConfig. warnings[] is compile-time, cleared and rebuilt by
// CompileProfileLayout on each invocation. hadBlock distinguishes "no profile_layout key
// authored" (manual mode, normal) from "profile_layout key authored but invalid" (FAILED
// mode, must be visible).
struct ProfileLayout {
    LayoutType               type       = LayoutType::Unset;
    // Split single `gap` into independent rowGap (vertical spacing between rows of cells) +
    // columnGap (horizontal spacing between columns). Legacy single-gap JSON migrates by
    // reading "gap": N into both (parse-side shim). Serializer emits shorthand "gap": N
    // when equal, else both keys. Row containers consume columnGap as the X-axis stride;
    // Column containers consume rowGap as the Y-axis stride; Grid consumes both.
    int                      rowGap     = 0;
    int                      columnGap  = 0;
    int                      columns    = 0;   // grid only
    int                      rows       = 0;   // grid only
    std::vector<LayoutChild> children;
    bool                     validateOk = true;
    bool                     hadBlock   = false;  // profile_layout JSON key was present (regardless of validity)

    // padding — per-side ints, in pixels. Zero = no inset.
    int                      padLeft    = 0;
    int                      padRight   = 0;
    int                      padTop     = 0;
    int                      padBottom  = 0;

    // diagnostics. errors[]: hard parse-time failures (set once at LoadAppConfig, never
    // cleared). warnings[]: compile-time soft issues (cleared at start of
    // CompileProfileLayout; repopulated each call). Both are surfaced by the validation
    // report, the dump, and the overlay banner.
    std::vector<std::wstring> errors;
    std::vector<std::wstring> warnings;

    // The authored JSON of a block that failed to parse. Written back verbatim
    // on save so a typo never costs the author their layout.
    std::wstring             failedSource;
};

// ─── A child's size seen by its parent's direction ─────────────────────────────
// The main axis runs along the parent (a row's width, a column's height); the cross axis
// across it. A grid has no main axis: both of its axes are cross axes.
inline bool IsLinearLayout(LayoutType t) { return t == LayoutType::Row || t == LayoutType::Column; }
inline AxisSize&       MainSize (LayoutChild& c,       LayoutType parent) { return parent == LayoutType::Column ? c.h : c.w; }
inline const AxisSize& MainSize (const LayoutChild& c, LayoutType parent) { return parent == LayoutType::Column ? c.h : c.w; }
inline AxisSize&       CrossSize(LayoutChild& c,       LayoutType parent) { return parent == LayoutType::Column ? c.w : c.h; }
inline const AxisSize& CrossSize(const LayoutChild& c, LayoutType parent) { return parent == LayoutType::Column ? c.w : c.h; }
// Fixed / Fill along a row or column (never true in a grid).
inline bool MainIsFixed(const LayoutChild& c, LayoutType parent) { return IsLinearLayout(parent) && MainSize(c, parent).IsFixed(); }
inline bool MainIsFill (const LayoutChild& c, LayoutType parent) { return IsLinearLayout(parent) && MainSize(c, parent).IsFill(); }
// A Fixed width / height that cuts the child across its parent: a column's or a grid's
// width, a row's or a grid's height. (A row child's Fixed width is its main size instead.)
inline bool CrossWidthFixed (const LayoutChild& c, LayoutType parent) { return parent != LayoutType::Row    && c.w.IsFixed(); }
inline bool CrossHeightFixed(const LayoutChild& c, LayoutType parent) { return parent != LayoutType::Column && c.h.IsFixed(); }

// A named display profile = a zone-arrangement preset. The active profile drives geometry
// only; content/groups still come from content.json and join by zone id. Switching profiles
// is an atomic re-application of overrides — no content reload, no snapshot rebuild.
//
// "container_height" (optional, > 0 to take effect) sets the WINDOW HEIGHT for this
// profile. Item layout (badge / text / asset internal sizing) stays anchored to the global
// runtime_window.height so a vertically split profile can grow the window without
// simultaneously scaling every item inside it. 0 (default) means "use the global default".
//
// The brand and clock are items of the strip (DisplayProfile::strip) with their own width.
// Unless an item sets its own height, the brand and clock are painted from the top of the
// strip down to the primary ticker row (the topmost ticker-mode zone):
//   • the strip's height defines total surface height
//   • zones divide the surface
//   • the widgets inherit the primary ticker row's resolved height

// ─── per-profile-payload config types ─────────────────────────
//
// four-ownership-domains restructure — migrates Typography roles, Effects regions,
// Animation role-keyed overrides, and Brand/Clock chrome details from global AppConfig into
// per-profile DisplayProfile state. The types below were originally defined in
// app_config.h; they move here so DisplayProfile (defined later in this file) can hold them
// as value members.
//
// app_config.h still uses these types via its existing #include of this header.
//
// All types below are pure value structs with no behavior — relocating them changes nothing
// about their semantics.

struct PaddingLR { float left = 0.0f, right = 0.0f; };
struct PointXY   { float x    = 0.0f, y     = 0.0f; };

struct BrandImage {
    std::wstring path;
    float        width     = 0.0f;
    TextAlign    alignment = TextAlign::Center;
};

// Typography role: font size + weight + style. The family is shared
// across roles via Typography.family.
struct FontRole {
    float              size   = 16.0f;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_BLACK;
    DWRITE_FONT_STYLE  style  = DWRITE_FONT_STYLE_NORMAL;
};

struct Typography {
    std::wstring family   = L"Geist";
    FontRole     brand    = {26.0f, DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_ITALIC};
    FontRole     badge    = {16.0f, DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_NORMAL};
    FontRole     clock    = {26.0f, DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_NORMAL};
    FontRole     carousel = {26.0f, DWRITE_FONT_WEIGHT_BLACK, DWRITE_FONT_STYLE_NORMAL};
};

// Per-role animation override: any field with a positive value overrides
// the global default for zones of that role. -1 sentinel = "inherit
// default". Keyed by role (semantic identity), never by id.
struct AnimationOverride {
    float scrollSpeed = -1.0f;
    float scrollDelay = -1.0f;
    float hold        = -1.0f;
    float transition  = -1.0f;
};

struct BadgeTextShadow {
    PointXY offset  = {0.0f, 1.5f};
    int     blur    = 1;
    float   opacity = 0.95f;
};

// Localized transition blend strip painted across a named region boundary.
struct TransitionBlend {
    bool      explicitConfig = false;
    bool      enabled        = true;
    float     bleedLeft      = -1.0f;
    float     bleedRight     = -1.0f;
    float     width          = 0.0f;
    float     opacity        = 1.0f;
    ColorSpec gradient;
};

// effects.regions.brand / .clock .background.fade {edge, width}: the widget's own background
// fades to nothing toward one edge or both, over `width` px inside the widget, so it blends
// into the strip behind it. Its text and logo stay whole. Off when the block is absent (and
// then never written). Read for the brand and clock only; a zone's background ignores it.
enum class BgFadeEdge { Off, Left, Right, Both };
inline constexpr float kDefaultBgFadeWidth = 24.0f;   // a new edge fade's width, px
struct RegionBackground {
    bool       explicitConfig = false;
    bool       enabled        = true;
    ColorSpec  gradient;
    BgFadeEdge fadeEdge       = BgFadeEdge::Off;
    float      fadeWidth      = kDefaultBgFadeWidth;
};

struct RegionOverlay {
    bool      explicitConfig = false;
    bool      enabled        = true;
    ColorSpec gradient;
    float     opacity        = 1.0f;
    float     bleedLeft      = 0.0f;
    float     bleedRight     = 0.0f;
};

enum class ShadowSide { Right, Left };
struct RegionShadow {
    bool       explicitConfig = false;
    bool       enabled        = true;
    ShadowSide side           = ShadowSide::Right;
    float      width          = 14.0f;
    float      alpha          = 0.95f;
};

// effects.regions.<id>.fade: the content thins out to nothing toward an edge; the
// background is untouched. A zone fades its own content toward `side` ("both" = both
// ends). For "brand" and "clock" the content BESIDE the widget fades toward the widget's
// inner edge, so side is not used there (a side in the file is kept, never drawn).
// Defaults when the block is present: enabled, right edge, 96 px.
inline constexpr float kDefaultFadeWidth = 96.0f;
enum class FadeSide { Left, Right, Both };
struct RegionFade {
    bool     explicitConfig = false;
    bool     enabled        = true;
    FadeSide side           = FadeSide::Right;
    bool     sideSet        = false;   // "side" was in the file; written back only when set
    float    width          = kDefaultFadeWidth;
};

struct EffectsConfig {
    BadgeTextShadow                            badgeTextShadow;
    std::map<std::wstring, RegionBackground>   regionBackgrounds;
    std::map<std::wstring, RegionOverlay>      regionOverlays;
    std::map<std::wstring, RegionShadow>       regionShadows;
    std::map<std::wstring, RegionFade>         regionFades;
    std::map<std::wstring, TransitionBlend>    transitions;
};

// D4 — per-profile brand chrome details. brandWidth lives on DisplayProfile directly
// (pre-30.8). These are the additional brand-chrome fields that migrate per-profile in
// 30.8-5.
// The brand panel's text when a layout sets no brand_chrome.text.
inline constexpr wchar_t kDefaultBrandText[] = L"GLAZELINE";

// Which end of the strip a widget (brand, clock) sits on. Brand defaults to the left end,
// the clock to the right; when both sit on the same end the brand is on the outside.
enum class WidgetSide { Left, Right };

// Gap between a widget and the content beside it: where content comes to rest. Moving
// content still slides to the widget's edge, under its shadow. Keys brand.margin_right and
// clock.margin_left; these are the values when a layout sets none.
inline constexpr float kDefaultBrandGap = 12.0f;
inline constexpr float kDefaultClockGap = 0.0f;

// The brand's settings: in a format 2 layout, keys of its strip item (written only when they
// differ from these defaults); format 1 kept them in brand_chrome. The brand's width and
// place are its strip item's.
struct BrandChromeDetails {
    BrandImage   image;
    std::wstring text;   // empty = the default text, kDefaultBrandText
    PaddingLR  padding      = {0.0f, 8.0f};
    TextAlign  alignment    = TextAlign::Center;
    // Format 1's brand_chrome.shadow_width. A format 1 layout's brand shadow is carried into
    // effects.regions.brand.shadow on load; the template's is the no-layout fallback.
    float      shadowWidth  = 14.0f;
    // The end of the strip the brand sits on: its item's place in the strip, kept here too
    // so a brand taken off the strip comes back on the same end.
    WidgetSide side         = WidgetSide::Left;
    // The text color for this layout ("color" on the brand item; format 1 brand_chrome.color).
    // Unset: colors.json brand.color. Written only when set.
    ColorSpec  color;
    bool       colorSet     = false;
};

// The clock's settings (format 1: clock_chrome), as BrandChromeDetails.
struct ClockChromeDetails {
    PaddingLR padding;
    TextAlign alignment  = TextAlign::Center;
    // Format 1's clock_chrome.fade_width, carried into effects.regions.clock.fade on load;
    // the template's is the no-layout fallback.
    float     fadeWidth  = 140.0f;
    WidgetSide side       = WidgetSide::Right;   // as BrandChromeDetails::side
    // Each written only when set, so layouts without them save unchanged.
    int        hours      = 12;                  // "hours": 12 | 24
    bool       hoursSet   = false;
    bool       seconds    = false;               // "seconds"
    bool       secondsSet = false;
    // As BrandChromeDetails::color: "color" on the clock item (format 1 clock_chrome.color);
    // unset, colors.json clock.color.
    ColorSpec  color;
    bool       colorSet   = false;
};

// ─── Chrome region (format 1 only) ─────────────────────
// A format 1 layout's "chrome" block, read only to convert it on load (config_parse): the
// brand and clock become strip items (visible, the rect's x / y / width / height), the drop
// shadow and fade join effects.regions, the background (never drawn) is dropped. Nothing
// else holds one.
//
// One chrome region = one of {brand, clock}. Position is pixels in window coords; styling
// fields reuse the existing ColorSpec / RegionShadow shapes — no new primitives.
//
// Presence flags distinguish "authored but using default" from "absent":
//   • hasRect           — any of x/y/width/height was authored (region opts into
//     explicit-rect layout)
//   • hasBackground     — background gradient/solid authored
//   • dropShadow_explicit — drop-shadow params authored (brand only; ignored for clock by
//     render path)
//   • clockFade_explicit  — fade params authored (clock only; ignored for brand by render
//     path)
//
// visible: false hides the region AND removes it from layout reservation. hasRect: false
// means the region inherits the canonical implicit rect even when chrome.present is true
// (e.g., a profile that declares only chrome.clock gets implicit brand layout).
struct ChromeRegion {
    bool      hasRect = false;
    float     x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
    bool      visible = true;

    bool      hasBackground = false;
    ColorSpec background;

    bool      dropShadow_explicit = false;
    float     dropShadow_width    = 0.0f;
    float     dropShadow_alpha    = 0.0f;

    bool      clockFade_explicit  = false;
    float     clockFade_width     = 0.0f;
};

// ─── Chrome config ─────────────────────────────────────
// Per-profile chrome. present == false → entire chrome section absent from the authored
// JSON; layout + render fall through to canonical implicit chrome behavior (byte-identical
// to pre-Slice-2). present == true with both regions hasRect == false is "authored empty
// {}" — treated identically to absent for runtime purposes; distinction matters only for
// the editor's "has the user touched this section?" check.
struct ChromeConfig {
    bool         present = false;
    ChromeRegion brand;
    ChromeRegion clock;
};

// Where the last compile put the brand and the clock in the strip (whole pixels, artboard
// coordinates), and the span between them that holds the layout's own root. `facesRight`:
// the content item comes after the widget in the strip, so its inner edge is its right edge.
// A hidden widget has no item: shown false, zero size. A widget item that runs past the
// strip's end is cut there (x / w are the part on the strip).
// `ownHeight`: the item sets its own height (a Fixed height or a top / bottom margin, as a
// format 1 chrome rect's y / height became), so it is painted at its compiled y / h; else it
// is painted from the top of the strip down to the primary ticker row.
struct CompiledWidget {
    bool  shown      = false;
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    bool  facesRight = false;
    bool  ownHeight  = false;
};
struct CompiledWidgets {
    bool           valid = false;     // false until the strip has compiled
    CompiledWidget brand;
    CompiledWidget clock;
    float          bandL = 0.0f, bandR = 0.0f;   // the content item's left and right edges
    float          stripW = 0.0f;     // the artboard width the strip was compiled against
    float          needW  = 0.0f;     // room the brand and clock items take, margins included
};

struct DisplayProfile {
    std::wstring                 name;
    std::wstring                 sourcePath;   // file it was loaded from; saves go back there
    // The strip's size ("strip": width / height; format 1: container_width /
    // container_height). 0 = the window size from config.json (written "fill").
    float                        containerWidth  = 0.0f;
    float                        containerHeight = 0.0f;
    // The widget "gap": where content beside the widget comes to rest (Render), not
    // geometry. Keys: the brand / clock item's "gap" (format 1: brand.margin_right /
    // clock.margin_left). has* false = the key is absent (kDefaultBrandGap /
    // kDefaultClockGap); only a set key is written back. Use EffectiveBrandGap /
    // EffectiveClockGap.
    bool                         hasBrandGap     = false;
    float                        brandGap        = 0.0f;
    bool                         hasClockGap     = false;
    float                        clockGap        = 0.0f;
    std::vector<ZoneConfig>      zones;
    ProfileLayout                layout;       // the editor's tree; type==Unset means "manual coords"
    std::vector<LayoutDebugRect> debugRects;   // side-output of compile, consumed by overlay + inspector

    // ─── The strip: the stored tree's root ─────────────────────────────────
    // The layout file's "strip" (format 2), or what a format 1 file's widget keys and
    // profile_layout convert to on load (config_parse). Stored and edited like the layout;
    // the compile reads it as it is. A row, column or the strip's own gap and padding; its
    // items are the brand and clock (widget items, at most one each, before or after the
    // content) and one content item (stripContent) that holds `layout`, the editor's tree:
    //   • a format 2 strip's other items are the root's own items (the root takes the
    //     strip's direction and gap), unless they are one group alone in a plain strip
    //     (across, no gap, no padding): that group is the root (LayoutCompile::RootJoinsStrip
    //     says which way it is written back);
    //   • a format 1 profile_layout is the root.
    // Until the editor works on the strip itself, `layout` is the tree it edits and the
    // brand and clock are edited through their strip items.
    //   stripRects   every compiled rect of the strip, in compile order (the dump's debug
    //                lines). debugRects stays the editor's view, rooted at the layout's own
    //                root, without widget items.
    ProfileLayout                strip;
    std::vector<LayoutDebugRect> stripRects;
    CompiledWidgets              widgets;
    // In memory only, never saved or compared:
    //   stripGroupedOnLoad  a format 1 file whose root could not take the brand and clock
    //                       as its own items (a grid, a column beside them, or a gap or
    //                       padding they would start taking): it was put whole in a group
    //                       inside the strip, and the status line says so.
    //   parkedBrandW / parkedClockW  the width a widget taken off the strip comes back with
    //                       (0 = the template's width).
    //   format1Source       the whole text of a format 1 file whose layout failed to parse.
    //                       Such a layout is read-only (IsLayoutReadOnly): the editor takes
    //                       no edits and Save never writes the file.
    bool                         stripGroupedOnLoad = false;
    float                        parkedBrandW = 0.0f;
    float                        parkedClockW = 0.0f;
    std::wstring                 format1Source;

    // ─── D4: per-profile payload ───────────────────────────────
    // Bootstrap-copied from AppConfig at LoadAppConfig time per D2. After load, the profile
    // owns its own copies — editor edits land here, not in the global template. Renderer
    // reads migrate sub-slice by sub-slice across 30.8-2 through 30.8-5; pre-migration the
    // renderer still reads
    // g_cfg.typography/.effects/.animation.zones/.layout.brand/.layout.clock and these
    // per-profile fields are populated but unused.
    Typography                              typography;
    // EffectsConfig + animationOverrides held via unique_ptr instead of
    // value to defer MSVC's eager-instantiation of map-copy-ctors
    // through the DisplayProfile → ProfileLayout → vector<LayoutChild>
    // chain (LayoutChild's copy is deleted via unique_ptr<ProfileLayout>;
    // adding value-typed std::maps to DisplayProfile triggers MSVC to
    // attempt the deleted instantiation even though it's never invoked).
    // unique_ptr indirection costs are negligible (one heap allocation
    // per profile at load); arrow-syntax at read sites is the only
    // ergonomic difference.
    std::unique_ptr<EffectsConfig>          effects;
    std::unique_ptr<std::map<std::wstring, AnimationOverride>>
                                            animationOverrides;
    BrandChromeDetails                      brandChrome;
    ClockChromeDetails                      clockChrome;
};

// An older (format 1) file whose layout section can't be read can't be written in format 2
// without losing it, so the editor opens it read-only and Save leaves the file alone.
inline bool IsLayoutReadOnly(const DisplayProfile& p) { return !p.format1Source.empty(); }

inline float EffectiveBrandGap(const DisplayProfile& p) {
    return p.hasBrandGap ? p.brandGap : kDefaultBrandGap;
}
inline float EffectiveClockGap(const DisplayProfile& p) {
    return p.hasClockGap ? p.clockGap : kDefaultClockGap;
}

// The strip's item for a widget, or nullptr when that widget is not on the strip.
inline const LayoutChild* FindStripWidget(const DisplayProfile& p, StripWidget w) {
    for (const LayoutChild& c : p.strip.children) if (c.widget == w) return &c;
    return nullptr;
}
inline LayoutChild* FindStripWidget(DisplayProfile& p, StripWidget w) {
    for (LayoutChild& c : p.strip.children) if (c.widget == w) return &c;
    return nullptr;
}
// The index of the strip's content item, or -1 when it has none.
inline int StripContentIndex(const DisplayProfile& p) {
    for (size_t i = 0; i < p.strip.children.size(); ++i)
        if (p.strip.children[i].stripContent) return (int)i;
    return -1;
}

// ════════════════════════════════════════════════════════════════════════════
// PARKED: runtime / content data model (See parking-vs-permanent split in the header
// docblock at top. These types describe the live runtime scene the renderer iterates per
// frame; they migrate wholesale when a content-cluster slice provides a permanent home.)
// ════════════════════════════════════════════════════════════════════════════

// ─── Badge style (resolved from colors.json at startup) ──────────────────
struct BadgeStyle {
    ColorSpec    bg;
    D2D1_COLOR_F color = {1.0f, 1.0f, 1.0f, 1.0f};
};

// ─── Visual effects (render-only) ────────────────────────────────────────
// Effects modulate how an element draws — never WHAT it occupies in the layout. By design
// they touch only alpha/color before DrawTextLayout; they cannot change cachedWidth, slotWidth,
// or layout phase. Adding a new effect means: 1) add an EffectType value,
// 2) extend the Effect struct if it needs a new param, 3) add one case in ComputeEffectAlpha.
// No changes to render dispatch, no scattered branches. Unknown / None types fall through
// to alpha=1.0 — i.e., element renders as if no effect were specified.
enum class EffectType { None, Breathing };

struct Effect {
    EffectType type     = EffectType::None;
    // Breathing params: angular speed (radians/sec) + alpha bounds. Future effects can either
    // reuse these slots or extend the struct. Defaults here are unused — the parser overwrites
    // them with values from config.animation.breathing whenever an effect is activated.
    float      speed    = 1.5f;
    float      minAlpha = 0.25f;
    float      maxAlpha = 1.0f;
};

// ─── Element (one per Text / Badge / Asset / Inline-container / Variable / Space) ─
enum class ElemType { Badge, Text, Asset, Inline, Variable, Space };

struct Element {
    ElemType     type;
    std::wstring text;
    std::wstring badgeType;          // raw "badge_type" string; part of identity hash
    // dotted-path binding name (e.g. "weather.temp_high"). Non-empty iff type ==
    // ElemType::Variable; empty for every other element kind. The resolved value lands in
    // `text` at shape time (PostProcessVariableElement in render_layout.cpp); `tokenId`
    // itself is the AUTHORED identity the editor reads and ComputeItemID hashes — never
    // overwritten by resolution.
    std::wstring tokenId;
    BadgeStyle   style;

    // Inner text width (DirectWrite metric from the persistent layout).
    // For Badge: the text inside the pill, BEFORE padding is added for the box.
    // For Text/Inline: the rendered text width.
    // For Asset: mirrors assetWidth (legacy convenience).
    // Set by PostProcessGroups; consumed only by PostProcessGroups itself
    // when deriving the box geometry below.
    float        cachedWidth  = 0.0f;

    // Rendered box dimensions — what the slot/render pass reads. Stable per
    // post-process pass; render NEVER recomputes these from cachedWidth +
    // padding.
    //   Badge — boxWidth  = cachedWidth + 2*badge.padding.x   (= layout box width)
    //           boxHeight = inner text height + 2*badge.padding.y
    //   Asset — boxWidth  = assetWidth
    //           boxHeight = assetHeight
    //   Text  — boxWidth  = cachedWidth                       (rendered text width)
    //           boxHeight = layout box height                 (zone's itemHeight)
    //   Inline— boxWidth  = sum(children.boxWidth)            (= cachedWidth)
    //           boxHeight = layout box height
    float        boxWidth  = 0.0f;
    float        boxHeight = 0.0f;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;  // precomputed shaping; render uses DrawTextLayout

    // Per-element text color override. The hasTextColor presence flag stays — ColorSpec has
    // no inherit sentinel (default-constructed is solid-white-opaque which is a legitimate
    // authored color), mirroring chrome.brand.background's hasBackground precedent
    // (config_parse.cpp). Color does NOT affect layout, so PostProcessGroups treats this as
    // opaque metadata; render path branches on isGradient: solid → cached solid brush;
    // gradient → MakeGradBrush via the process-wide gradient brush cache.
    bool         hasTextColor = false;
    ColorSpec    textColor;

    // Mirrors the ZoneConfig peers at scene_types.h one level down, with identical sentinel
    // conventions. Three-step inherit chain consumed at shape time by
    // PostProcessTextElement:  element → zone (fmtCarousel) → profile typography.
    //   • fontWeight: DWRITE_FONT_WEIGHT (100..900). 0 = inherit zone.
    //   • fontItalic: tri-state int. 0 = inherit / 1 = normal / 2 = italic.
    //     (DWRITE_FONT_STYLE_NORMAL==0 collides with a 0-sentinel; tri-state collapses
    //     OBLIQUE into italic identically to ZoneConfig.fontItalic.)
    //   • fontSize:   float. 0.0f = inherit zone.metrics.fontCarousel.
    //   • fontFamily: empty = inherit zone-resolved family. Non-empty queries g_sysColl
    //     with the same controlled-Geist fallback as the zone path (ResolveFamilyToColl in
    //     render_layout.cpp).
    // typography fields ALSO apply at Inline (window) level — Inline carries the window's
    // typography, and PostProcessInlineElement propagates any non-sentinel field to
    // children whose corresponding field is sentinel (child override wins; parent fills
    // sentinel slots; zone fmt + ZoneMetrics resolve the final fallback).
    DWRITE_FONT_WEIGHT fontWeight = (DWRITE_FONT_WEIGHT)0;
    int                fontItalic = 0;
    float              fontSize   = 0.0f;
    std::wstring       fontFamily;

    // Tri-state matching fontItalic's convention: 0 = inherit / 1 = off (explicit) / 2 =
    // on. Applied at SHAPE time via IDWriteTextLayout::SetUnderline/SetStrikethrough on the
    // layout's whole text range — window-scope (one decoration tuple per layout, not per
    // character span). v2 design dissolved v1's per-character cache-leak trap by promoting
    // decoration to window scope: one cache-key extension per Element, not per character
    // span. Inline-carried: same propagation rule as typography — parent fills child
    // sentinel slots; effective decoration is baked into the child's cached layout so
    // HashShapeKey's decoration-byte distinguishes cache slots.
    int                underline     = 0;
    int                strikethrough = 0;

    // Space-element-only field. Logical horizontal gap width in design-space units;
    // consumed by ResolveElementSlot as `inner` (slot total == spaceWidth since lead/trail
    // are 0). Unused for every other ElemType. Sentinel 0.0f means degenerate zero-width
    // Space (emit attribute omitted on serialize, contributes nothing to layout). Authors
    // choose visual width explicitly via <space width="..."/>.
    float        spaceWidth = 0.0f;

    // Inline-container children. Populated only when type == ElemType::Inline; always empty
    // for every other type. PostProcessInlineElement dispatches per child type; the inline
    // container's cachedWidth is the sum of children's boxWidth (was cachedWidth pre-E4;
    // equivalent for Text but Badge's boxWidth includes padding, so boxWidth is the correct
    // accumulator for mixed-type children). No inter-child spacing — authors who want gaps
    // between inline chips use literal whitespace inside a <text> child.
    std::vector<Element> children;

    // Render-only effect (alpha/color modulation). When effect.type == EffectType::None the
    // element draws normally. The dispatcher (ComputeEffectAlpha) is the single point where
    // type-specific logic lives — no scattered branches in the render path. Phase is driven
    // by a shared global clock (g_animTime), so two elements with the same effect stay in
    // lockstep and reloads resume phase-coherently.
    Effect effect;

    // Asset-element fields. Unused for Text/Badge.
    // 'src' is the basename only (e.g. "bmw.png" or "ford.svg") and is resolved against
    // assets/images/, then assets/icons/. Width/height are render dimensions in logical pixels; margins
    // contribute inline spacing exactly like a badge slot (slotWidth = marginLeft + width
    // + marginRight). 'assetCacheKey' is computed in PostProcessGroups so the render path
    // never has to compose a key per frame: raster formats (.png) cache once per basename;
    // .svg caches per (basename, target W×H) for pixel-perfect rasterization at each size.
    std::wstring assetSrc;
    std::wstring assetCacheKey;
    float        assetWidth   = 0.0f;
    float        assetHeight  = 0.0f;
    float        assetMarginL = 0.0f;
    float        assetMarginR = 0.0f;
};

// ─── Per-item presentation mode ──────────────────────────────────────────
// Per-item PRESENTATION behavior — drives how the active slide renders.
//   • static — elements lay out at their natural width and align per the zone's hAlign.
//              No scroll. Used for centered status panels, dashboards, headlines.
//   • ticker — elements form a left-anchored tape that scrolls horizontally when wider
//              than the zone, wrapping with a loop_gap-sized visual gap.
// Zones now cycle items as carousel slides regardless of mode mix; the per-slide dispatch
// in RenderZone picks the render branch from item.mode. A zone may freely mix slides.
enum class ItemMode { Static, Ticker };

struct Slide {
    std::vector<Element> elements;
    ItemMode             mode      = ItemMode::Ticker;  // presentation behavior; default = ticker
    uint64_t             id        = 0;                 // content-derived FNV-1a; set by PostProcessGroups
    float                slotWidth = 0.0f;              // MeasureItemWidth + loop_gap; ticker wrap stride
};

// A carousel track: one or more slides that cycle vertically within the zone.
// Slides are independent presentation units — no shared tape between them.
struct CarouselGroup {
    std::vector<Slide> slides;
};

// ─── Per-zone runtime metrics + Zone itself ──────────────────────────────
// A logical rendering region. Each zone hosts its own carousel/tape and renders independently
// of every other zone — own scroll position, own active group, own animation timers, own clip.
// Coordinates are in design-space units; the renderer maps them proportionally to the actual
// window via a single scale factor (winDim / canvasDim) computed once per snapshot apply, so
// resizing/fullscreen/DPI scaling all just work without per-frame layout math.
//
// IMMUTABLE LAYOUT FIELDS (id, x/y/width/height, groups) are set by the parser and never
// mutated by the render thread. RUNTIME STATE FIELDS (groupIdx, itemIdx, carouselScrollX,
// carousel/itemAnimT/HoldT) are render-thread-exclusive and are preserved across hot reloads
// by matching zone id with the previous snapshot — visible content stays where it was.
// Per-zone layout metrics. The renderer is moving from "single global runtime_window.height drives
// everything" to "each zone has its own derived metrics scaled to its actual height". Today
// only scale, zoneHeight, and itemHeight are read by the render path (used for vertical
// centering of items inside taller zones); the remaining fields are populated by
// ComputeAllZoneMetrics so that future per-zone font/badge/spacing scaling has the data path
// already wired through Zone — no struct churn when phase 2 lands.
struct ZoneMetrics {
    float scale       = 1.0f;   // zone.actualHeight / g_cfg.runtimeWindow.height (reference unit; future font scaling)
    float zoneHeight  = 0.0f;   // zone's actual rendered height in pixels
    float itemHeight  = 0.0f;   // = zoneHeight; drives renderH for badge/asset/text-layout sizing

    // Phase-2 fields — derived from g_cfg.layout × scale, not yet consumed by the renderer.
    // Listed here so the struct shape is final; ComputeAllZoneMetrics fills them in.
    float fontCarousel = 0.0f;
    float fontBadge    = 0.0f;
    float badgePadX    = 0.0f;
    float badgePadY    = 0.0f;
    float badgeRadius  = 0.0f;
    float textGap      = 0.0f;
    float badgeGapL    = 0.0f;
    float badgeGapR    = 0.0f;

    // Zone-resolved typography fallbacks — the "carousel role" values fmtCarousel was built
    // with. ComputeAllZoneMetrics writes them alongside the fmtCarousel build. resolvedColl
    // is a non-owning pointer into a globally-lived collection (g_fontColl or g_sysColl);
    // resolvedFamily holds owned storage because the original resolution can produce a
    // const-wchar_t* into either a local or a global, neither safe to stash long-term.
    std::wstring           resolvedFamily;
    IDWriteFontCollection* resolvedColl   = nullptr;
    DWRITE_FONT_WEIGHT     resolvedWeight = DWRITE_FONT_WEIGHT_REGULAR;
    DWRITE_FONT_STYLE      resolvedStyle  = DWRITE_FONT_STYLE_NORMAL;
};

struct Zone {
    std::wstring role;   // semantic identity (binds content + effects + animation overrides)
    std::wstring id;     // instance identity (unique per profile)

    // Effective positioning — what the renderer reads. Set by RebuildRuntimeZones each time
    // the active profile changes (or content reloads).
    float        x      = 0.0f;
    float        y      = 0.0f;
    float        width  = 0.0f;
    float        height = 0.0f;
    // Copied from ZoneConfig: the part of an overflowing zone past its container's edge.
    bool         clipped    = false;
    float        clipLeft   = 0.0f;
    float        clipRight  = 0.0f;
    float        clipTop    = 0.0f;
    float        clipBottom = 0.0f;

    // Per-zone derived layout metrics — computed by ComputeAllZoneMetrics.
    ZoneMetrics  metrics;

    // Per-zone DirectWrite formats. Created in ComputeAllZoneMetrics at the zone's resolved
    // font size (profile override or config default); consumed by PostProcessGroups when
    // shaping text layouts. Lifetime is bound to the Zone — released when the Zone is replaced
    // via RebuildRuntimeZones.
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtCarousel;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBadge;

    // Content-source positioning, set once at parse time and never modified after. Profile
    // switches reset x/y/w/h to these before applying the new profile's overrides, so that
    // dropping an override (switching to a profile that doesn't mention this zone) cleanly
    // reverts to the content-side default rather than carrying stale geometry forward.
    float        baseX      = 0.0f;
    float        baseY      = 0.0f;
    float        baseWidth  = 0.0f;
    float        baseHeight = 0.0f;

    // Layout flags copied from the active profile's matching ZoneConfig at rebuild time.
    // mode:        GEOMETRIC layout flag (ticker = carousel lane, static = full window). Does
    //              NOT drive rendering semantics — that lives per-slide on Slide::mode.
    // renderMode:  Edge-handling — Bounded (strict rect) or Seamless (bleed into chrome).
    // scrollSpeed: per-zone scroll velocity; 0 → inherit g_cfg.animation.scroll.speed.
    // hAlign:      applied to STATIC slides (or ticker slides whose content fits without scrolling).
    ZoneMode     mode        = ZoneMode::Ticker;
    RenderMode   renderMode  = RenderMode::Bounded;
    Edges        edges;       // active only when renderMode == Seamless
    float        scrollSpeed = 0.0f;
    TextAlign    hAlign      = TextAlign::Left;
    // Flex-cell controls — copied from the active profile's ZoneConfig at rebuild
    // time (RebuildRuntimeZones). Consumed by the static-slide layout pass.
    MainAxisJustify mainAxisJustify = MainAxisJustify::Inherit;
    CrossAxisAlign  crossAxisAlign  = CrossAxisAlign::Center;
    float           itemGap         = 0.0f;
    OverflowMode    overflowMode    = OverflowMode::Clip;
    std::wstring syncGroup;   // when non-empty, follows the leader zone in this sync group

    std::vector<CarouselGroup> groups;

    // Carousel state. Items are always treated as slides (one visible at a time).
    //   groupIdx / carouselAnimT — vertical group-level cycle (between groups).
    //   itemIdx  / itemAnimT     / itemHoldT     — vertical item-level cycle (within group).
    //   carouselScrollX                          — horizontal scroll for the active TICKER slide
    //                                              (resets when the slide changes).
    int   groupIdx        = 0;
    float carouselScrollX = 0.0f;
    float carouselAnimT   = 0.0f;
    int   itemIdx   = 0;
    float itemAnimT = 0.0f;
    float itemHoldT = 0.0f;
};

// Atomic build target for hot-reload: parsed + measured zones, ready to swap into g_zones.
struct ContentSnapshot {
    std::vector<Zone> zones;
};
