// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor input (canvas interaction).
//
// Owns the editor's CANVAS interaction surface: selection / hover state, drag state, resize
// handles, hit-testing, drag-preview math, cursor resolution, and the WndProc entry points
// that drive editor-mode mouse + keyboard behavior. Pure interaction — no rendering, no
// layout compilation, no chrome surfaces. Mutates the in-memory ProfileLayout via
// LayoutDebugRect back-pointers; ApplyFullLayoutPipeline (still in main.cpp) does the
// recompile after each commit.
//
// extracted from main.cpp. The canvas-interaction cluster was the largest remaining
// concentration of editor logic in the WndProc — eight resize handles, drag-state machine,
// fit-scale-aware hit-test, hover-vs-selection cycling, inspector / toolbar / rail click
// consumption. All of it moves here verbatim; behavior is byte-identical.
//
// Chrome surfaces (toolbar pills, tool rail buttons, inspector panel) are NOT owned here —
// their rendering + layout still live in main.cpp until the chrome cluster migrates
// (planned: phase 29 chrome slice). Editor input only consumes their published hit-rects
// through extern declarations below. The intermediate-state structs (ToolbarPillRect /
// ToolRailHit / ToolRailButton / ToolRailCmd) are declared here so editor_input can reach
// into the rect arrays; when the chrome cluster lands, they migrate alongside their owning
// module.
//
// Ownership contract:
//   • editor_input mutates LayoutChild fields on commit; never reorders the children vector
//     or touches scene types it didn't author.
//   • editor_input consumes viewport transforms via editor_viewport.h; never duplicates
//     fit-scale or origin math.
//   • main.cpp owns: ApplyFullLayoutPipeline, chrome rendering, chrome dispatch
//     (Editor_DispatchMenuCmd / Editor_DispatchRailCmd), Editor_ApplyWindowSize,
//     point-inside helpers for chrome surfaces. editor_input reaches those via the externs
//     declared here.
//
// Threading: editor input runs entirely on the UI thread (WndProc). No synchronization
// required.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <vector>

#include <windows.h>
#include <d2d1.h>

#include "../scene_types.h"   // LayoutDebugRect, LayoutChild, ProfileLayout, DisplayProfile
#include "../layout/layout_compile.h"   // LayoutCompile::kMinItemPx

// ─── Canvas hit-test / handle constants ────────────────────────────────────
// How far from a side, in screen px, the pointer still grabs it (each way). The drawn
// handle is smaller; the bigger invisible target eliminates the "missed by 1 px"
// frustration, especially on a fit-shrunk canvas.
static constexpr float kEditorHandleHit  = 14.0f;
// A side's handle (picture 24): a white pill along the middle of the side, inside the item
// (outside the strip), in screen px.
static constexpr float kEditorSideHandleLength    = 24.0f;
static constexpr float kEditorSideHandleThickness = 6.0f;
// A side's grab area is at least this wide across the side, in screen px. The reach inside
// the item alone covers it, so it holds where a neighbor widget or a Space band takes the
// outer half (they win there); on an open side the grab is 2 * kEditorHandleHit, centered.
static constexpr float kEditorSideGrabMin = 12.0f;
static_assert(kEditorHandleHit >= kEditorSideGrabMin, "the reach inside the item covers the minimum");

// container-exit grace margin for drag-reorder. While a drag is in flight inside a
// Row/Column container, cursor leaving the parent container's outer rect by more than this
// many SCREEN pixels cancels the drag and reverts the prospective reorder. Screen-px
// convention mirrors kEditorDragThresholdPx — divided by viewport effectiveScale at the
// compare site so the buffer feels consistent across fit-shrunk canvases.
static constexpr float kDragCancelGracePx = 20.0f;

// ─── Drag state machine ────────────────────────────────────────────────────
//   • None        — no drag in flight
//   • Resize      — one of 8 handles is being dragged; mutates LayoutChild
//                   size/width/height on commit
//   • Reposition  — body of selected rect is being dragged; preview only —
//                   serializing repositions into a flex layout is a separate
//                   problem (zones in a flex tree don't HAVE pixel positions
//                   independent of their siblings). Banner explains.
enum class EditorDragKind { None, Resize, Reposition };

// scrollbar drag axis. Separate from EditorDragKind because scrollbar drag mutates pan
// state, not canvas content. Render reads the hover/drag globals below to choose thumb
// colors.
enum class EditorScrollDragAxis { None, Vertical, Horizontal };

// The 8 cardinal/intercardinal resize handles, plus a sentinel.
enum class EditorHandle   { None, N, NE, E, SE, S, SW, W, NW };

// ─── Canvas interaction state (definitions live in editor_input.cpp) ───────
// Hover + select state — both index into the active profile's debugRects.
// Hover is recomputed on every WM_MOUSEMOVE; select sticks until WM_LBUTTONUP
// on a non-handle area or until the user clicks empty canvas. Both reset to
// -1 on every recompile (ApplyFullLayoutPipeline → debugRects rebuilds).
extern int   g_editorHoverIdx;
extern int   g_editorSelectIdx;

// scrollbar interaction state. Hover/drag drive thumb color in the render path. Drag axis +
// cursor + scroll anchors drive the pan math during a thumb drag.
extern EditorScrollDragAxis g_editorScrollDragAxis;
extern bool                 g_editorScrollHoverV;
extern bool                 g_editorScrollHoverH;
// scrollbar visibility fade (0..1). Multiplies the thumb alpha so the bars only appear when
// relevant — cursor over the interior, drag in flight, or within ~1 s of the last wheel /
// track click. Editor_StepScrollbarsFade advances this in lockstep with the other editor
// chrome fades (Render's per-frame fade-step block).
extern float                g_editorScrollbarsT;
void Editor_StepScrollbarsFade(HWND hwnd, float dt);
void Editor_ScrollbarsBumpInteract();
// seeds g_editorScrollX/Y to centered values for the current zoom + canvas + interior. The
// viewport resolve no longer auto-centers in fits cases (incompatible with
// zoom-around-cursor), so callers explicitly center on editor-enter and profile-switch.
// Safe to call from any thread that already holds the UI lock.
void Editor_CenterCanvasScroll();
// keyboard zoom shortcuts.
//   Editor_ResetZoom            — Shift+0: 1.0x, canvas centered.
//   Editor_FitCanvasInViewport  — Shift+1: fit full canvas in interior.
//   Editor_ZoomToSelection      — Shift+2: fit selected zone in interior;
//                                 no-op when nothing is selected.
// All three converge on a shared Editor_SetZoomCenterOnCanvas helper (file-scope in
// editor_input.cpp) so the clamp + centering math has a single source of truth.
void Editor_ResetZoom();
void Editor_FitCanvasInViewport();
void Editor_ZoomToSelection();
// per-profile editor-view persistence. Each profile remembers its own zoom + scroll across
// editor toggles AND profile switches within the same process lifetime. Save → load pair
// coordinates the transitions:
//   • Save BEFORE leaving (editor exit, profile switch out).
//   • Load AFTER arriving (editor enter, profile switch in).
// First visit to a profile fits canvas-in-viewport and snapshots so the next visit restores
// rather than refits.
void Editor_SaveCurrentProfileView();
void Editor_LoadProfileViewOrFit();
// Auto fit: centered at 100%, scaled down only when the strip is bigger than the canvas,
// re-applied every frame until the user zooms or pans (detected by comparing the view
// with what auto fit last wrote). Editor_StepAutoFit runs at the top of each frame.
void Editor_StepAutoFit();
void Editor_SetAutoFit(bool on);
bool Editor_AutoFitOn();

// grid-cell-guide visibility, editor-mode-only. Mirrors g_debugOverlay's lifecycle pattern
// (non-persistent, force-true on F3 entry and GLAZELINE_EDITOR_MODE=1). Render gate
// consumed by main.cpp's Render before the RenderLayoutDebugOverlay invocation so grid
// lines retain their pre-Slice-12 under-outline z-order when both toggles are on.
extern bool  g_editorGrid;

// sibling-gap-guide visibility, editor-mode-only. Independent of g_editorGrid — the two
// toggles drive orthogonal visual layers (Grid = cell structure inside Grid containers;
// Gaps = sibling separation inside Row/Column containers). Lifecycle managed by
// Editor_PushFlagsForEditorEnter / Editor_PopFlagsForEditorExit below.
extern bool  g_editorGaps;

// Smoothed 0..1 fade-in values driven from the main render dt. Cubic ease-out
// on rising edge (snappy in, gentle out) so selection feels immediate without
// being jarring. Hover settles faster (~120ms) than select (~200ms) so quick
// rect-to-rect tracking doesn't feel mushy.
extern float g_editorHoverT;
extern float g_editorSelectT;

extern EditorDragKind g_editorDragKind;
extern EditorHandle   g_editorDragHandle;
extern POINT          g_editorDragStart;           // client-space cursor at LBUTTONDOWN
extern int            g_editorDragRectIdx;         // index into debugRects at drag start
extern float          g_editorDragStartOuterX;     // rect outer at drag start (snapshot)
extern float          g_editorDragStartOuterY;
extern float          g_editorDragStartOuterW;
extern float          g_editorDragStartOuterH;

// Smallest size a zone may be dragged or typed to, on either axis: the layout's one minimum
// (LayoutCompile::kMinItemPx), which the status line also checks.
static constexpr float kEditorMinZonePx = LayoutCompile::kMinItemPx;

// The most a layout child may measure along one axis (axisX: width) inside its parent, so
// no drag or typed value overflows. Row/Column main axis: the parent's inner length less
// the other children at their smallest (Editor_Size_ItemMin: a fixed size as it is, the
// minimum for a Fill zone, what a Fill container's items need), and the gaps. Cross axis:
// the parent's inner length. Grid: the child's cell (its span of the uniform tracks). 0 when
// there is no limit (root, unknown parent).
float Editor_ChildSizeLimit(const DisplayProfile& p, int rectIdx, bool axisX);

// ─── Brand and clock on the canvas (phase 2b) ──────────────────────────
// Brand and clock are strip chrome, not layout children, so they have their own selection
// beside g_editorSelectIdx; the two are exclusive (a zone selection clears this one).
// Their rects come from the renderer's EffectiveBrandRect / EffectiveClockRect, in canvas
// space. Each side drags as any item's does (Editor_Side_Plan): the inner edge moves the
// space between it and its neighbor, the outer, top and bottom edges its size or a margin.
// The width is always written Fixed. No handle when the widget is not on the strip.
enum class EditorChromeSel { None, Brand, Clock };
extern EditorChromeSel g_editorChromeSel;
D2D1_RECT_F     Editor_ChromeRect(EditorChromeSel which);      // canvas space; empty if hidden
bool            Editor_ChromeResizable(EditorChromeSel which);
bool            Editor_ChromeDragActive();
D2D1_RECT_F     Editor_ChromePreviewRect();                    // valid while dragging
void            Editor_SelectChrome(HWND hwnd, EditorChromeSel which);
// Input hooks, called by the editor's mouse handlers with client (pt) and canvas (cx, cy)
// points. Each returns true when it consumed the event.
bool            Editor_Chrome_OnLButtonDownHandle(HWND hwnd, POINT pt, float cx, float cy);
bool            Editor_Chrome_OnLButtonDownBody(HWND hwnd, float cx, float cy);
bool            Editor_Chrome_OnMouseMove(HWND hwnd, POINT pt);
bool            Editor_Chrome_OnLButtonUp(HWND hwnd);
// The selected widget's side under a canvas point: 0 none, else 1 + ItemSide.
int             Editor_Chrome_HandleUnder(float cx, float cy);
// Where the widget's handle for a side sits (canvas space), and whether that side can move.
bool            Editor_Chrome_SideCanMove(EditorChromeSel which, int side);
int             Editor_ChromeDragSide();                       // 0 when no widget drag
// The widget under a canvas point (Brand / Clock), or None. Inside a widget the widget wins
// every click, over the strip's and a zone's handles.
EditorChromeSel Editor_WidgetAt(float cx, float cy);
// True when the widget sits on the strip's right end (its inner edge is then its left).
bool            Editor_ChromeAtRightEnd(EditorChromeSel which);
// The part of debugRects[idx] that shows, given r (its compiled or tweened rect): a cut-off
// zone's visible part. Selection frame, handles and the tag sit on it.
D2D1_RECT_F     Editor_ShownRect(const DisplayProfile& p, int idx, D2D1_RECT_F r);

// ─── Strip handles (phase 2b) ──────────────────────────────────────────
// With the root (the whole strip) selected: the left and right edges → container_width,
// the top and bottom edges → container_height. The handles and their grab areas sit just
// outside the strip, so nothing on it (the clock) covers them. Dragging the left or top
// edge keeps the opposite edge where it is on screen (the view scrolls by the change).
// HandleUnder returns 1 (right), 2 (bottom), 3 (left), 4 (top) or 0.
bool  Editor_RootSelected();
int   Editor_Strip_HandleUnder(float cx, float cy);
int   Editor_StripDragAxis();          // 0 when no strip drag
float Editor_StripPreviewValue();
D2D1_RECT_F Editor_StripPreviewRect(); // canvas space, valid while dragging
bool  Editor_Strip_OnLButtonDownHandle(HWND hwnd, POINT pt, float cx, float cy);
bool  Editor_Strip_OnMouseMove(HWND hwnd, POINT pt);
bool  Editor_Strip_OnLButtonUp(HWND hwnd);

// Test trace of every compiled rect (screen rect + authored size), emitted on change.
// No-op unless GLAZELINE_INSPECTOR_TRACE is set. Called once per editor frame.
void Editor_TraceZoneRects(const DisplayProfile& p);

// Latest preview rect during drag (target outer rect the user sees). When
// EditorDragKind != None, the editor overlay renders this ghost in addition
// to the (still-current) debug rect. Committed on WM_LBUTTONUP.
extern float g_editorPreviewX;
extern float g_editorPreviewY;
extern float g_editorPreviewW;
extern float g_editorPreviewH;

// g_editorDirty was deleted. Dirty state is now derived per-profile from the
// canonical-snapshot diff in editor_persist.h. Callers that need to know whether to show a
// "draft" affordance ask Persist_IsProfileDirty(idx) (per-profile, for the active-profile
// pip / status-strip Save button) or Persist_DirtyCount() (aggregate, for the toolbar Draft
// badge / on-close prompt). The latch-style global was both the wrong shape (per-session
// not per-profile) and never load-bearing for the save path.

// ─── Pure hit-test / handle helpers ────────────────────────────────────────
// All canvas-space math — coordinates are pre-transformed by the caller via
// Editor_ViewToCanvas (in editor_viewport.h).
D2D1_RECT_F  Editor_DebugRectBounds(const LayoutDebugRect& d);

// returns the rect a render path should DRAW for `d`. Three fallbacks return compiled
// bounds (root container, settled, or zone not registered in the tween vector); only an
// animating identity-match returns the in-flight tweened rect. Safe to call from any editor
// render site — uninvolved zones degrade to compiled bounds with no animation. Interaction
// paths (hit-test, drag anchor, retarget target capture) must keep calling
// Editor_DebugRectBounds directly to observe compiled truth.
D2D1_RECT_F  Editor_TweenedRectFor(const LayoutDebugRect& d);

// Returns the (cx, cy) center of a given handle position around a rect.
void         Editor_HandleCenter(const D2D1_RECT_F& r, EditorHandle h,
                                 float& cx, float& cy);

// Hit-test the 8 handles around `r`, then anywhere along each edge. Returns None when the
// point is outside every handle's tolerance band. Near a corner the closer edge wins (no
// corner is offered). (px, py) and `r` are in CANVAS space; the tolerance is divided by
// `effectiveScale` so the hit zone stays the same on screen at any zoom. With a profile,
// a handle whose edge can't move (Editor_HandleChangesAmount) is skipped.
EditorHandle Editor_HandleAt(const D2D1_RECT_F& r, float px, float py,
                             float effectiveScale = 1.0f,
                             const DisplayProfile* profile = nullptr,
                             int rectIdx = -1);

// The handle the pointer is near: a zone handle, the selected widget's side (0 none, else
// 1 + ItemSide), the strip's side (1 right, 2 bottom, 3 left, 4 top). Only that handle is
// drawn; the others show just the frame.
EditorHandle Editor_HoveredZoneHandle();
int          Editor_HoveredWidgetSide();
int          Editor_HoveredStripAxis();

// True when handle `h` of debug rect `rectIdx` can move: every side of every item drags
// (format 2 step 6, Editor_Side_Plan), unless it has no room (a minimum on both sides of
// it). A grid child's Fill right / bottom edge takes whole cells instead. Sides
// only: a corner is never offered (picture 24).
bool Editor_HandleChangesAmount(EditorHandle h, const DisplayProfile& p, int rectIdx);

// System cursor for a handle direction. Used during hover + drag.
LPCWSTR      Editor_HandleCursor(EditorHandle h);

// Deepest-rect hit test used by Shift+click inspector (overlay-mode) AND the
// editor canvas hover/select path. Walks `rects` deepest-first so nested
// children win over their parents. Returns -1 when nothing contains the
// point. Caller is responsible for mapping window pixels to canvas space
// via Editor_ViewToCanvas before calling.
int          FindDeepestRectAt(const std::vector<LayoutDebugRect>& rects,
                               float px, float py);

// GLAZELINE_HOVER_TRACE — mirrors GLAZELINE_POPUP_TRACE.
bool         Editor_HoverTraceEnabled();
void         Editor_HoverTrace(const wchar_t* line);

// ─── Drag commit / preview ─────────────────────────────────────────────────
// Apply the drag delta to the preview rect. Anchor opposite handle stays put.
// Reads g_editorDrag*, the viewport effective-scale, and (Shift to disable
// snap) the keyboard state.
void Editor_UpdateDragPreview(POINT clientPt);

// Commit an in-flight drag. Mutates the selected LayoutChild's size /
// width / height based on the handle direction and parent layout type, then
// runs the standard reapply pipeline. After ApplyFullLayoutPipeline,
// debugRects is rebuilt — we re-find the selected element by editChild
// pointer (which survives the rebuild — the LayoutChild itself is owned by
// g_cfg, which is NOT replaced on a normal edit).
//
// Returns false when the drag wasn't applicable (e.g. drag was on the root,
// or the editChild pointer is stale).
bool Editor_CommitDrag(HWND hwnd);

// The side resize gesture, for the canvas and for the side-drag script (hwnd null: no
// window, nothing to capture or repaint). Press: a press at canvas (cx, cy) on a resize
// handle (the selected brand's or clock's, the strip's, the selected rect's) starts that
// resize; scale is the canvas scale on screen. Move: the drag follows pt (true while a
// resize is in flight). End: the resize is written and goes on the undo stack.
bool Editor_PressResizeHandle(HWND hwnd, POINT pt, float cx, float cy, float scale);
bool Editor_SideDragMove(HWND hwnd, POINT pt);
void Editor_SideDragEnd(HWND hwnd);

// ─── WndProc entry points ──────────────────────────────────────────────────
// One per editor-relevant message. Each returns true when the message was
// fully handled (router returns 0) and false to let the router fall through
// to its own default path. Runtime mode always returns false (no editor
// interaction outside LayoutEdit).
bool Editor_OnKeyDown        (HWND hwnd, WPARAM wParam);
bool Editor_OnMouseMove      (HWND hwnd, LPARAM lParam);
bool Editor_OnMouseLeave     (HWND hwnd);
bool Editor_OnLButtonDown    (HWND hwnd, LPARAM lParam);
bool Editor_OnLButtonUp      (HWND hwnd, LPARAM lParam);
// Resolves the deepest containing rect via FindDeepestRectAt + leaf-only filter
// (isContainer==false && !zoneId.empty()), selects it and enters Content mode with that
// zone. Dispatch order in WM_LBUTTONDBLCLK: this BEFORE Editor_Inspector_HandleDoubleClick
// (canvas-first matches WM_LBUTTONDOWN editor-first pattern).
bool Editor_OnLButtonDblClk  (HWND hwnd, float px, float py);
bool Editor_OnCaptureChanged (HWND hwnd);
// WM_MOUSEWHEEL forwarder for popup overflow scroll. Returns true when consumed by an
// active popup; false otherwise so the router can fall through to its own default
// (currently nothing — the runtime/editor canvas doesn't react to wheel events outside the
// popup). in editor mode also pans the canvas when cursor is over the interior (Shift =
// horizontal). WM_MOUSEHWHEEL has its own entry point below for tilt-wheels / trackpad
// two-finger / mouse drivers that remap Shift+wheel → horizontal wheel.
bool Editor_OnMouseWheel     (HWND hwnd, WPARAM wParam, LPARAM lParam);
bool Editor_OnMouseHWheel    (HWND hwnd, WPARAM wParam, LPARAM lParam);
// middle-button + Space+LMB canvas pan handlers. Editor_OnKeyUp added for VK_SPACE release
// tracking; Editor_OnKeyDown already exists. Cursor-management consumers query
// Editor_IsCanvasPan{Active,Ready} to decide whether to apply the grab cursor instead of
// the default selection / handle cursors.
bool Editor_OnMButtonDown    (HWND hwnd, LPARAM lParam);
bool Editor_OnMButtonUp      (HWND hwnd, LPARAM lParam);
bool Editor_OnKeyUp          (HWND hwnd, WPARAM wParam);
void Editor_OnFocusLost(HWND hwnd);
bool Editor_IsCanvasPanActive();
bool Editor_IsCanvasPanReady();

// editor-enter / editor-exit flag-state push/pop. Push captures the three
// editor-visualization flags into file-scope save slots, then force-trues all three. Pop
// restores from those save slots. Intra-editor mutations (F2, cmd=4/10/11, snapshot
// cmd=6/7) are discarded at exit — user-stated semantics ("should only stay on after
// closing the Editor if it was on before turning on the editor").
void Editor_PushFlagsForEditorEnter();
void Editor_PopFlagsForEditorExit();

// ─── drag-input + per-zone tween primitive ────────────
// Establishes the input layer that distinguishes a click from a drag gesture on the editor
// canvas, and the per-zone tween primitive that subsequent slices (2–8) consume to render
// reflow animations. Verification is trace-driven (GLAZELINE_DRAG_TRACE=1) and
// byte-identical-dump regression.
//
// Drag-state machine (file-static in editor_input.cpp):
//   • EditorDragCandidate — LBDOWN registered on a zone body; threshold not yet crossed.
//     Torn down on recompile (idx-keyed by debugRect index).
//   • EditorDragMode      — threshold crossed; pinned by LayoutChild* so the state survives
//     layout recompile.
// State singletons stay file-static; no extern access path. Tests reach the state machine
// through the GLAZELINE_DRAG_TRACE sidecar only.
//
// Tween primitive (file-static std::vector<ZoneTweenState> in editor_input.cpp):
//   Each entry holds the (current, target) outer-rect pair for one LayoutChild.
//   The retarget pass (called by render_layout.cpp after every recompile)
//   updates targets while leaving current rects undisturbed; the advance pass
//   (called by RenderEditorChrome's prelude, alongside Editor_StepFade)
//   interpolates current toward target over 200 ms using ease-out cubic.
//   produces no pixels — wires the resolved current rect
//   into the render path.
//
// Identity key. LayoutChild* — survives recompile because g_cfg owns the LayoutChild
// objects and recompile only rebuilds the debugRects projection. Same precedent as
// Editor_CommitDrag re-finding the selected element by editChild pointer after
// ApplyFullLayoutPipeline (see comment above the function declaration in this header). Root
// container (editChild == nullptr) is excluded from tween animations — it never moves and
// never reorders.

bool Editor_DragTraceEnabled();
void Editor_DragTrace(const wchar_t* line);

// GLAZELINE_RESIZE_SNAP_TRACE sidecar. Mirrors the GLAZELINE_DRAG_TRACE pair above.
// Consumed by the V4-V9 harness (build/slice30_5_4_resize_snap_capture.ps1) to probe
// post-clamp/snap preview state per WM_MOUSEMOVE during a resize drag. Header decl present
// only so the trace functions match the project's "extern surface in the header, body in
// the cpp" convention; runtime code only calls them from inside Editor_UpdateDragPreview.
bool Editor_ResizeSnapTraceEnabled();
void Editor_ResizeSnapTrace(const wchar_t* line);

// Lifecycle — paired withs Push/Pop helpers at every editor enter/exit site (3 enter + 2
// exit grep enumeration). Allocate sizes the tween vector parallel to the active profile's
// debugRects, seeding each entry's current == target (no animation). Free drops the vector
// and cancels any in-flight drag-candidate / drag-mode.
//
// application: paired with existing Push/Pop, NOT folded into them — helpers have a focused
// "save-flag-state" semantic; drag-state is a separate concern; future Slice-7 (cancel)
// work may extend the new helpers without touching Push/Pop.
void Editor_AllocateTweensForEditorEnter();
void Editor_FreeTweensForEditorExit();

// Recompile-time retarget pass — called from render_layout.cpp's
// CompileActiveProfileLayoutForWindow immediately after the layout solver returns,
// alongside the existing g_editor* invalidation. For each rebuilt debugRect whose editChild
// matches a cached tween entry, set the new target and (when target != current) mark
// animating; entries whose editChild is gone from the rebuilt rect set are dropped (and any
// in-flight drag they owned is cancelled).
void Editor_RetargetTweensAfterRecompile();

// Per-frame advance — called from RenderEditorChrome alongside the existing
// Editor_StepFade calls. Walks the tween vector; for each `animating` entry,
// interpolates currentOuterRect toward targetOuterRect using
// Editor_EaseOutCubic over kZoneTweenDurationSec from tweenStartT. Marks
// animating=false (and emits tween-complete trace) when current matches
// target within an epsilon.
void Editor_AdvanceZoneTweens(float dt);

// Content-side entry into the same tween table that Editor_TweenedRectFor surfaces to
// chrome. Keyed by zoneId so the content render loop (which iterates g_zones[] and only has
// a Zone& in scope, not a LayoutDebugRect) can find a tween entry directly. Distinct from
// Editor_TweenedRectFor because content rendering wants a different fall-through contract:
// it asks "is THIS zone mid-tween right now? if so, paint at the current tween rect; if
// not, leave naturalRects[i] alone." Returns true ONLY when the zone is registered AND
// animating; returns false (without writing `out`) for unregistered zones, settled zones,
// container zones, and runtime mode. The settled-zone false-return preserves byte-identical
// settled rendering — naturalRects[i] stays exactly at ZoneActualRect(...) output, so the
// pre-3f compiled-position path runs verbatim outside the tween window.
//
// Call from Render()'s naturalRects[i] population loop, gated by an outer (g_editorMode ==
// LayoutEdit && Editor_AnyZoneTweenActive()) check; the outer fast-out keeps editor-idle
// and runtime frames at zero per-zone lookup cost (see Editor_AnyZoneTweenActive below).
bool         Editor_TryGetTweenedRectForZoneId(const std::wstring& zoneId,
                                               D2D1_RECT_F& out);

// fast-out predicate. True iff at least one entry in the tween vector has animating ==
// true. Backed by a counter that is bumped on every false→true transition (retarget-changed
// + new-zone-bloom) and decremented on every true→false transition (advance-done +
// drop-of-animating-entry); reset to 0 on tween-vector clear (editor-enter snap +
// editor-exit free). The counter and the per-entry animating flag flip together at the same
// call sites, so they never drift.
//
// Use as the outer fast-out before Editor_TryGetTweenedRectForZoneId: when false
// (editor-idle, no drag, no profile-switch bloom), skip the per-zone lookup entirely —
// naturalRects[i] is just ZoneActualRect(...) like pre-3f. When true (active drag tween or
// bloom), the per-zone lookup runs for each Zone in g_zones[]; the inner animating==true
// gate inside Editor_TryGetTweenedRectForZoneId then selects which zones actually
// substitute.
bool         Editor_AnyZoneTweenActive();

// (preview-render parity), SECOND canonical instance. Mirror of
// Editor_TryGetTweenedRectForZoneId for the resize-drag preview path. Returns true and
// writes the in-flight resize preview rect into `out` when ALL of:
//   • g_editorMode == EditorMode::LayoutEdit
//   • g_editorDragKind == EditorDragKind::Resize
//   • g_editorDragRectIdx is in-range against the active profile's debugRects
//   • the debugRect at that index has zoneId == queried zoneId
// Returns false otherwise; `out` is untouched (caller keeps naturalRects[i] at its
// ZoneActualRect(...) value). The four-condition gate is load-bearing: runtime mode
// trivially returns false (mode check), non-resize gestures (reorder, free-drag) trivially
// return false (kind check), and any rectIdx invalidation between LBDOWN and the next paint
// trivially returns false (range check). Same fall-through contract as
// Editor_TryGetTweenedRectForZoneId.
//
// Why this exists: closed tier 6 for drag-reorder by substituting naturalRects[i] with the
// tween's currentOuterRect for animating leaf zones. Resize-drag never enters the tween
// primitive (no mid-drag recompile fires; the preview lives in g_editorPreview* only), so
// without this accessor the resize gesture left content + chrome consuming different
// sources of truth — chrome's drag preview ghost at main.cpp reads g_editorPreview*, every
// other render surface reads the compiled state which lags until LBUP commit. The
// user-visible defect was content overflowing past the preview ghost's bottom on Dashboard
// 2x2 shrinks.
//
// Caller (main.cpp's naturalRects population loop, after the tween substitution): both
// substitutions are mutually exclusive at runtime — resize doesn't fire tween retargets and
// drag-reorder doesn't fire resize previews — so ordering is for code-reader clarity, not
// correctness.
bool         Editor_TryGetResizePreviewRectForZoneId(const std::wstring& zoneId,
                                                      D2D1_RECT_F& out);

// drag-time visual-affordance accessor. Returns true iff a drag is active AND its zone
// identity matches `zoneId`; writes the pre-drag anchor outer-rect (captured at drag-mode
// entry) into `out`. The Render zone loop reads this to (a) draw a chrome-only phantom
// outline at the anchor and (b) wrap the dragged zone's content render in a 0.30-alpha dim
// layer. Container drags have an empty zoneId in s_dragMode and are excluded; only leaf
// zone drags surface a phantom + dim treatment.
bool         Editor_GetActiveDragAnchorForZoneId(const std::wstring& zoneId,
                                                 D2D1_RECT_F& out);

// recompile-postlude selection restore. Returns true iff a leaf-zone drag is in flight
// (s_dragMode.active && !s_dragMode.zoneId.empty()) and writes the dragged zoneId to `out`.
// Called from render_layout.cpp's CompileActiveProfileLayoutForWindow postlude AFTER
// debugRects is rebuilt: the index-keyed g_editorSelectIdx + g_editorSelectT have just been
// zeroed; this accessor lets the postlude walk the rebuilt debugRects, find the rect whose
// zoneId matches the dragged zone, and re-resolve the index. Selection fade-T is preserved
// (not reset to zero) so the halo doesn't fade-in-from-zero on every midpoint swap during
// drag-reorder.
bool         Editor_GetActiveDragZoneIdForSelectionRestore(std::wstring& out);

// drag-affordance predicates for the chrome-side halo repurpose. Three signals, three
// render paths, three rect sources.
//
//   • Editor_IsDragActive()                — gate for hover-ghost suppression during drag
//     and the no-prospective halo absence check.
//   • Editor_DragHasProspectiveMutation()  — true iff a drag is active AND the prospective
//     slot differs from the original. Drives §4 halo absence: when cursor sits in the
//     dragged zone's own slot region (no destination yet), no halo renders.
//   • Editor_IsActiveDragZone(zoneId)      — rect-source branch in the halo render: true
//     iff the queried debugRect IS the dragged zone, in which case the halo reads
//     Editor_DebugRectBounds(d) (destination = prospective compiled position) instead of
//     Editor_TweenedRectFor(d) (which returns anchor for the dragged zone retarget-skip).
//     Empty zoneId guards container drags out of the branch.
//
// Pairs architecturally with: identity-keyed selection restore at recompile postlude
// ensures g_editorSelectIdx tracks the dragged zone through every prospective mutation;
// without that prerequisite, the destination lookup would resolve to the wrong debugRect.
bool         Editor_IsDragActive();
bool         Editor_DragHasProspectiveMutation();
bool         Editor_IsActiveDragZone(const std::wstring& zoneId);

// V15-3.1 (revised) — rejection-flash render gate. True iff a drag-mode is active AND the
// rejection-flash beat is in flight (set by Editor_CancelDrag with reason=="drop-rejected";
// cleared by Editor_AdvanceZoneTweens when flash elapsed >= kFlashDurationSec). Render-path
// consumer paints the ghost in kEditorRejectionFlashColor while this returns true; reverts
// to the normal ghost color (or whatever the snap-back branch dictates) otherwise. Geometry
// is supplied separately by Editor_TryGetGhostRectForZoneId — same accessor + flash state
// but the geometry stays cursor-anchored static during flash per D3 sequential beats.
// Always false in runtime mode (s_dragMode.active never set outside editor input handlers).
bool         Editor_DragGhostIsFlashing();

// V15-4b — hover-rejection container predicate. True iff a drag is active AND `d` is the
// container the cursor is currently hovering as a REJECTED drop target (sibling-only,
// mixed-Grid, or min-size predicate failure per V15-4a's enumeration). Consumer: main.cpp's
// per-frame chrome render pass paints kEditorRejectionFlashColor at pulse-modulated alpha
// over d's outer rect when this returns true. Pointer identity match against
// s_dragMode.hoverRejectedContainer; handles both nested (editChild->nested) and root
// (editParent) container debugRect shapes. Returns false in runtime mode (s_dragMode.active
// is false) and for non-container debugRects.
bool         Editor_IsHoverRejectedContainer(const LayoutDebugRect& d);

// V15-4b — yes/no predicate for the ghost-side hover-rejection overlay. True when drag is
// active and cursor is over a rejected drop target OR in NoHit transit territory. Ghost
// pulses red in both states (release-here-rejects feedback).
bool         Editor_IsHoverRejectionActive();

// V15-4b — returns the debugRect index that the hover-rejection tint pass should paint
// over, or -1 when no tint is active. Resolution order: (1) explicitly Rejected container;
// (2) deepest non-root non-dragged debugRect cursor is currently over (NoHit fallback so
// transit over ks_panel-style leaves shows feedback);
// (3) 1 when neither applies.
int          Editor_GetHoverTintDebugRectIdx(const std::vector<LayoutDebugRect>& dr);

// V15-2.2 — THIRD CANONICAL INSTANCE. Anti-invocation chain ends; cluster grows from 2 to
// 3.
//
// Returns true iff a Reposition leaf drag is active AND zoneId matches the dragged zone. On
// true, writes a cursor-centered ghost rect (same dimensions as `natural`, origin offset to
// center on s_dragMode.cursorCanvas) to outGhostRect. Caller is main.cpp's post-iteration
// ghost phase; the dragged zone's compiled rect (naturalRects[i]) is passed in as `natural`
// so the accessor can produce a same-size ghost without a g_zones dependency.
//
// Tween and resize accessors continue to fire for non-dragged zones uniformly.
bool Editor_TryGetGhostRectForZoneId(const std::wstring& zoneId,
                                     const D2D1_RECT_F& natural,
                                     D2D1_RECT_F& outGhostRect);

// b — container ghost render counterpart to the leaf ghost accessor above. Returns true iff
// a container drag is active and the ghost should render this frame. Writes:
//   outGhostRect          — cursor-anchored OR snap-back-interpolated
//                           target rect (same dims as outSrcRect)
//   outSrcRect            — the dragged container's compiled source rect
//                           (drives the translate vector for subtree
//                           render in main.cpp)
//   outDraggedContainer   — pointer for the descendant filter (see
//                           Editor_ZoneIsDescendantOfContainer below)
//
// Composes with V15-3.1 flash + snap-back: during flash, returns the static cursor-anchored
// rect; during snap-back, returns the interpolated rect via the same Editor_EaseOutCubic
// curve as the leaf accessor.
struct EditorContainerGhostInfo {
    D2D1_RECT_F     ghostRect;
    D2D1_RECT_F     srcRect;
    // pre-drag anchor rect (captured at threshold-cross from the dragged debugRect; same
    // shape as s_dragMode.anchorOuterRect for leaf drags). Stays FIXED across mid-drag
    // within-parent reorders / cross-container hops, in contrast to srcRect which tracks
    // the dragged container's CURRENT resolved outer rect. Consumed by main.cpp's container
    // anchor-dim + phantom-outline pass (paired with the existing leaf anchor-dim pass) so
    // a dragged container shows the same "you started here" affordance leaves do.
    D2D1_RECT_F     anchorRect;
    ProfileLayout*  draggedContainer;
};
bool Editor_TryGetContainerGhostInfo(EditorContainerGhostInfo& out);

// Where a dragged zone or container will land (picture 28). Nothing reflows during the
// drag, so the accessors above that drew a moving copy of the content stay false; the
// editor draws this instead (RenderDropLanding, editor_chrome): the old place dimmed with
// a dashed outline, the container that will take it outlined with its tag lit, a bar in
// the gap where it goes (or its whole inside when it is empty), and the item's name in a
// pill under the pointer. A drag that can't land shows no bar, dims the pill and says why
// on the status line. Canvas coordinates. A dragged brand or clock fills in the same
// struct with no landing (the strip's ends only, for now).
struct EditorDropVisual {
    bool          active      = false;
    bool          ok          = false;        // a place to land, shown by the marker
    bool          markerIsBox = false;        // empty container: its whole inside
    D2D1_RECT_F   marker      = {0, 0, 0, 0}; // the bar as a line (zero width or height)
    int           destIdx     = -1;           // debugRects index of the container
    D2D1_RECT_F   oldPlace    = {0, 0, 0, 0}; // where the item is now
    D2D1_POINT_2F cursor      = {0, 0};
    const wchar_t* label      = L"";          // the item's name for the pill
};
bool Editor_GetDropVisual(EditorDropVisual& out);
// Why the drag in flight can't land where the pointer is, in plain words; null otherwise.
const wchar_t* Editor_DragRefusalText();

// b — descendant filter used by the container ghost render branch in main.cpp. Walks the
// active profile's debugRects parentIdx chain upward from the leaf with matching zoneId;
// returns true iff any ancestor's editChild->nested or editParent equals `root`. 6b-a
// shipped as a dormant file-static helper; 6b-b removes the static and exposes it here for
// cross-TU consumption (single caller in main.cpp's container ghost render branch).
bool Editor_ZoneIsDescendantOfContainer(const std::wstring& zoneId,
                                        const ProfileLayout* root);

// dirty-flicker suppression during drag-reorder. The toolbar Draft badge / status-strip pip
// query Persist_IsProfileDirty every UI render. During an active reorder drag, zones[]
// mutates per cursor move (each prospective recompile changes the order), and each mutation
// would briefly toggle the user-visible dirty signal on/off as the cursor crosses midpoint
// boundaries. Persist_IsProfileDirty short-circuits to the pre-drag cached value for the
// dragged profile by calling this helper. Other profiles continue normal computation (only
// the active profile is mutated during a drag).
//
// Returns true when the caller should use `cachedOut` instead of running the diff; false
// when normal computation should proceed. Cache is seeded at drag-mode entry (one
// Persist_IsProfileDirty call against canonical), torn down on drag-end / cancel / commit.
bool Editor_DragCachedDirtyForProfile(int profileIdx, bool& cachedOut);

// ─── Externs from main.cpp consumed by editor_input.cpp ────────────────────
// Everything editor_input.cpp dereferences but does not own.
//
// Chrome interop (toolbar pill arrays / tool rail hit arrays / point-inside helpers /
// Editor_DispatchRailCmd / ToolRailCmd / CMD_PROFILE_BASE) moved to editor_chrome.h.
// editor_input.cpp now reaches those via #include "editor_chrome.h" alongside this header.
extern int          g_activeProfileIdx;
extern int          g_selectedRectIdx;
extern bool         g_debugOverlay;

// Menu-cmd dispatcher — still defined in main.cpp (deep entanglement with
// settings / snapshot / profile state). Chrome publishes pill cmd codes;
// editor_input.cpp forwards rail/toolbar clicks here.
void Editor_DispatchMenuCmd     (HWND hwnd, int cmd);

// Editor-aware HWND resize (chrome reserve calc) and the layout reapply pipeline. Both live
// in main.cpp.
//
// Editor_ApplyWindowPositionOnEnter is a one-shot sibling of Editor_ApplyWindowSize, called
// ONLY on Runtime → LayoutEdit transitions (Editor_DispatchMenuCmd cmd=8 + the F3 keybind
// in editor_input.cpp). Editor_ApplyWindowSize keeps SWP_NOMOVE for all three of its
// callers (enter, profile switch, inspector commit); the mid-session callers must NOT
// teleport the window. This helper completes the persist→ reload round-trip for
// editor.viewport.position on the enter edge, then clamps the result to the nearest
// monitor's work area so a stale / hand-edited saved value can't strand the window
// off-screen.
bool Editor_ApplyWindowSize             (HWND hwnd);
bool Editor_ApplyWindowPositionOnEnter  (HWND hwnd);
void ApplyFullLayoutPipeline            ();

// After an edit to the brand, the clock or the logo: fonts, brushes and the logo follow the
// layout (RefreshActiveProfileResourcesKeepWindow), and the editor window keeps its size,
// even when it is smaller than the editor's minimum. Only when the edit changed the strip's
// own height does the window follow it (Editor_ApplyWindowSize), as a strip edit does.
void Editor_RefreshAfterEdit            (HWND hwnd);

// Active profile accessor. Returns nullptr when no profile is active. Implemented in
// editor_input.cpp. Avoids exposing the AppConfig struct to callers that only need the
// active profile; editor_input.cpp includes app_config.h to reach g_cfg.
DisplayProfile* Editor_ActiveProfileMut();
int             Editor_ProfileCount();
const wchar_t*  Editor_ProfileName(int idx);  // nullptr when idx out of range

// menu bar state accessor. Returns the cmd code of the menu bar item whose dropdown is
// currently open (14 = File, 15 = Edit, 16 = View, 17 = Help), or -1 when no menu bar
// dropdown is open. Consumed by the toolbar renderer to highlight the open item; consumed
// by the click + mousemove handlers to drive sticky-menu switching (cursor hover-over a
// different menu item while one is open swaps the dropdown without an extra click). State
// lives in editor_input.cpp alongside the menu-bar input handlers that own it.
int  Editor_GetOpenMenuBarCmd();

// ─── Add-Zone (and future Add-Container) action ────────────────────────────
// Add a new leaf zone into the active profile, anchored to the current selection:
//   • selected container  → append as last child of that container
//   • selected leaf       → append as sibling of that leaf (= last child of the leaf's
//     parent)
//   • nothing selected    → append as last child of the root ProfileLayout
//
//   ZoneConfig.id, role = "zone N" (Editor_MakeNewZoneName): the name the left list,
//                          the tag and the inspector's Name field all show
//   ZoneConfig.mode     = ZoneMode::Static (simplest; no carousel timing)
//   ZoneConfig.hAlign   = TextAlign::Left
//   LayoutChild.w / .h  = Fill, weight 1 (claim equal share — Row /
//                          Column ignore size in this state, Grid reads the
//
// Pipeline reuse (same as DnD's cross-container insert leg):
//   Editor_Undo_Begin → mutate (push_back ZoneConfig + LayoutChild) →
//   ApplyFullLayoutPipeline → set selection to the new zone's debugRect
//   index → Editor_Undo_Commit(profileIdx, newZoneId).
//
// Selection-restore on Undo: Editor_Undo_Commit's selectionZoneId param receives the new
// id, so Ctrl+Z removes the zone AND clears the selection (because the restored pre-add
// state has no rect with that id).
//
// Idempotency: defensive no-op when no profile is active. The single caller-side gate is
// the cmd dispatcher's editor-mode check; this helper itself doesn't gate on EditorMode
// (matches Editor_DispatchRailCmd's no-mode-gate convention — the rail itself is
// editor-mode-only).
//
// After the Add, the inspector's Name field has the focus with the name selected, so
// typing renames the zone (no undo step until a changed name is committed).
//
// A new zone's id and name (role): "zone N" for the smallest N that is no zone's id or name
// yet. Layout ids are free text (docs/layouts.md: "Unique name"); the editor shows the id as
// the zone's name everywhere but the Name field, which shows the role, so both are the same.
std::wstring Editor_MakeNewZoneName(const DisplayProfile& p);
void         Editor_AddZoneIntoSelected(HWND hwnd);

// Add a new empty container into the active profile, anchored to the current selection.
// Same three-case target resolution as Editor_AddZoneIntoSelected (selected container → its
// children; selected leaf → its parent; nothing → root). Same grid-auto-grow step before
// the push_back when the target is a full Grid.
//
// Defaults: LayoutChild with zoneId empty, nested = a fresh ProfileLayout(type=Row, gap=4,
// children={}). Width and height Fill (flex 1). Empty children vector is a valid intermediate state —
// the validator at config_parse.cpp only checks leaf zoneId resolution / uniqueness, and an
// empty container has zero leaves to validate. The compiler renders an empty Row as a blank
// rect; user fills it with further Add Zone / Add Container or DnD.
//
// After-add selection: containers have no zoneId, so identity is pointer-based. Scan
// rebuilt debugRects for the entry whose editChild points to the just-inserted LayoutChild
// (the pointer is stable through the recompile — LayoutChild lives in the unique_ptr-owned
// vector that ApplyFullLayoutPipeline doesn't touch; only debugRects rebuild).
// Editor_Undo_Commit gets an EMPTY selectionZoneId, matching DnD container drags' contract
// (editor_undo.h: containers' selection clears on undo, because the pre-revert state has no
// rect with the new ptr).
void         Editor_AddContainerIntoSelected(HWND hwnd);

// ─── Delete-selected action ────────────────────────────────────────────────
// Inverse of Add Zone / Add Container. Removes the currently selected LayoutChild from its
// parent's children vector:
//   • Leaf delete  → erases the LayoutChild AND removes the matching ZoneConfig from
//     profile.zones[] (the asymmetry from Add: zones own a paired ZoneConfig entry that Add
//     created together; Delete cleans it up together). Validator (config_parse.cpp) doesn't
//     catch orphaned zones[] entries, so cleanup is the editor's job for id-collision-scan
//     honesty + Add/Delete symmetry.
//   • Container delete → erases the LayoutChild; its unique_ptr< ProfileLayout> nested
//     destructor recursively frees the whole subtree (inverse of the push_back(std::move)
//     Add Container used).
//
// Root refusal: editChild == nullptr identifies the root container (same gate Add uses for
// root tab refusal). Root is silent no-op (HOVER trace emit for harness gating).
//
// populated-container caveat: deletes populated containers IMMEDIATELY without a
// confirmation prompt.
//
// Pipeline reuse:
//   Editor_Undo_Begin → erase LayoutChild (+ ZoneConfig for leaves) →
//   ApplyFullLayoutPipeline → parent re-selection (pointer-identity
//   scan in rebuilt debugRects) → Editor_Undo_Commit(profileIdx,
//   deletedZoneIdIfLeafElseEmpty).
//
// Selection-after-delete: selects the PARENT of the deleted node (zoom out one level —
// continuity of focus, parent always exists since root delete is refused). For non-root
// parents the identity is the parent ProfileLayout pointer (editChild->nested.get()); for
// root parent the identity is &p.layout (debugRect has editChild == nullptr && editParent
// == &p.layout).
//
// Undo selection-restore (confirmed via Editor_Undo at editor_undo.cpp: 174-204): passing
// the deleted leaf's zoneId makes Ctrl+Z restore the profile AND re-select the
// formerly-deleted leaf by id-scan in the rebuilt debugRects. For container deletes,
// selectionZoneId is empty (containers have no zone id — same contract DnD container drags
// use at editor_undo.h).
void         Editor_DeleteSelected(HWND hwnd);

// ─── Clipboard surface (Cut / Copy / Paste) ────────────────────────────────
// Internal in-memory clipboard — NOT system clipboard, NOT serialized, NOT cross-instance.
// Covers "duplicate within session" — the same scope DnD's move and Add's create do.
//
// A single slot holds a deep-cloned LayoutChild subtree + its descendant ZoneConfigs.
// Detached from the source profile after copy (source can be edited / deleted / discarded;
// clipboard is unaffected). Session-persistent (cleared only on editor exit); cross-profile
// paste is a natural property because id-regen mints against the destination profile.
//
// Editor_MakeUniqueZoneIds(p, count) — extends the single-id helper Editor_MakeUniqueZoneId
// to mint `count` collision-free ids in one pass. Each minted id is checked against
// p.zones[].id AND against the in-flight result vector, so the returned ids are pairwise
// distinct AND distinct from existing zones. Optional preferredIds: when non-empty, each
// preferredIds[i] is tried as the preferred id for the i-th output slot. If that preferred
// id is free (not in profile.zones[] AND not already minted in this call's output), it's
// reused; otherwise a fresh "new_zone_N" is minted for that slot. Used by Cut+Paste to
// restore original ids when they were freed by the preceding delete — preserves zone
// identity across the cut roundtrip while still upholding the closed-mapping invariant
// (every output id is unique against profile.zones[] AND against the other outputs by
// construction). Copy paths pass an empty preferredIds (always-fresh).
std::vector<std::wstring> Editor_MakeUniqueZoneIds(
    const DisplayProfile& p, int count,
    const std::vector<std::wstring>& preferredIds = {});

// Copy the currently selected node into the internal clipboard slot. Refuses:
//   • Root (sd.editChild == nullptr — same gate Add/Delete use).
//   • Containers.
// Deep-clones the LayoutChild + its ZoneConfig into the slot, detached from the source
// profile. Trace emits `copy id='<zoneId>' kind=leaf` for harness gating. No mutation to
// the active profile.
void         Editor_CopySelected(HWND hwnd);

// Paste the clipboard slot into the active profile, anchored to the
// current selection via Editor_ResolveAddTargetContainer (matches Add
// Zone / Add Container's resolver — selected container → inside it;
// selected leaf → sibling; nothing → root). No-op when the clipboard
// is empty (trace: paste-noop reason=empty-clipboard).
//
// Pipeline:
//   1. Resolve target.
//   2. Deep-clone the slot's LayoutChild + ZoneConfigs.
//   3. Build old→new id map via Editor_MakeUniqueZoneIds against the
//      destination profile. Apply to BOTH the cloned leaf zoneIds AND
//      the cloned ZoneConfig ids — by-construction closed mapping.
//   4. Grid auto-grow if target is a full Grid.
//   5. Editor_Undo_Begin → push_back ZoneConfigs into p.zones[] →
//      push_back LayoutChild into target->children →
//      ApplyFullLayoutPipeline → select pasted leaf by pointer identity →
//      Editor_Undo_Commit(profileIdx, newZoneId).
//
// Trace emit `paste kind=leaf oldId='X' newId='new_zone_N' selectIdx=K`
// for harness gating.
void         Editor_PasteFromClipboard(HWND hwnd);

// True iff the clipboard slot is non-empty. Consumed by
// Editor_OpenMenuBarDropdown's Edit menu build to grey the "Paste"
// PopupItem when empty.
bool         Editor_ClipboardIsActive();

// Cut = Copy + Delete (no modal). Populates the clipboard slot like Editor_CopySelected,
// then runs the delete mutation DIRECTLY via Editor_PerformDeleteMutation — bypassing the
// populated-container confirm modal Editor_DeleteSelected would route through. Cut is
// move-like (the content isn't lost — it's in the clipboard, immediately pasteable), so
// confirming would be anti-convention. The clipboard IS the safety net.
//
// Same surfaces as Copy: refuses root (silent no-op with trace); works on both leaves and
// containers. Inspector flush + drag cancel happen once between the copy and delete steps.
//
// Trace shape: `cut kind=leaf|container id='X' wasPopulated=N` fires at the gesture
// boundary (before the copy/delete sub-traces). The constituent copy/delete traces still
// fire from their own handlers; harness can grep the `cut` trace alone for gesture
// verification, or the full sequence for diagnostic chasing.
void         Editor_CutSelected(HWND hwnd);

// Tool row (phase 2b). Move the selection one place earlier (dir < 0) or later among its
// siblings; duplicate it right after itself with fresh ids (clipboard untouched). Each is
// one undo step and keeps the moved / new child selected. The Can* checks gate the tools'
// unavailable look: false for no selection, the root, or an end slot.
bool         Editor_CanMoveSelected(int dir);
// True when the selection sits in a Stacked container: its moves go up and down.
bool         Editor_SelectedMovesVertically();
bool         Editor_CanDuplicateSelected();
// Delete applies: a zone that can be duplicated, or the selected brand or clock.
bool         Editor_CanDeleteSelected();
void         Editor_MoveSelected(HWND hwnd, int dir);
void         Editor_DuplicateSelected(HWND hwnd);

// open the menu bar dropdown for `cmd` anchored below `pillRect`. Placeholder contents this
// slice; future slices replace the items vector with real PopupItem lists per menu (File /
// Edit / View / Help). Called by the menu-bar click site AND by the hover-switch site so
// both gestures route through the same primitive. Sets the open-cmd state; the popup's
// onChoice callback clears it. Called from editor input only (UI thread).
void Editor_OpenMenuBarDropdown(HWND hwnd, D2D1_RECT_F pillRect, int cmd);

// A4. Cancel an in-flight drag (candidate or mode) from outside editor_input.cpp.
//
// Reason taxonomy is a small closed set so trace assertions can grep on known strings;
// current values are esc / capture-lost / recompile-invalidated / cursor-outside-grace /
// below-threshold-up / editor-exit / profile-vanished / profile-switch / undo-redo.
void Editor_CancelDrag(const wchar_t* reason,
                       float cursorCanvasX = 0.0f,
                       float cursorCanvasY = 0.0f,
                       const wchar_t* zoneIdForTrace = nullptr);
