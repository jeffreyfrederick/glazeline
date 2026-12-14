// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor popup-menu implementation.
//
// See editor_popup.h for the ownership model + async-callback contract + modal/popup
// synchronous-dismiss ordering rationale.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_popup.h"

#include <algorithm>
#include <cwchar>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "editor_chrome.h"            // DrawFloatingPanelShadow
#include "editor_constants.h"         // Editor_StepFade, Editor_EaseOutCubic
#include "editor_design_system.h"     // EditorTiming::pressFadeSec
#include "editor_theme.h"             // EditorTheme
#include "editor_overlay.h"           // g_editorTheme extern
#include "editor_shell.h"             // g_editorMode for runtime margin relax
#include "editor_scrollbar.h"         // shared scrollbar primitive
#include "../render/render_d2d.h"     // g_rt, g_dynBrush, g_fmtPillCenter,
                                       //  g_fmtInspectorVal
#include "../render/render_assets.h"  // g_assetBitmaps for chevron-right SVG

// ─── Tunables ──────────────────────────────────────────────────────────────
// Entry / exit speed —: kPopupOpenSec / kPopupCloseSec retired, now source the foundation
// tokens EditorTiming::popupOpenSec / popupCloseSec (same values 0.16 / 0.12). Popups are
// micro-interactions, not focus-grabbing modals — quick snap-in feels right; the modal's
// 260ms compose-into-being would feel slow here.

// Per-item hover/press fade timings. Mirror the modal pill values; the row visual reuses
// the same cubic ease-out curve.
//
// kPopupPressFadeSec retired; the popup-press fade now sources EditorTiming::pressFadeSec
// directly (foundation token, identical 0.08 value). Foundation was the natural home —
// previously had zero consumers; popup is now the first.
static constexpr float kPopupHoverFadeSec = 0.10f;

// popup row press-darken constants retired and promoted to EditorTiming::rowPress*
// (foundation; FLOOR family). Second consumer (font picker rows) joins this commit as N=2
// promotion justification. See editor_design_system.h's row-press-darken block for the
// FLOOR-vs-BOOST divergence rationale (modal pills keep their BOOST formula in
// editor_pill.cpp's SolidLerp body; intentional, documented). Same numeric values (0.30 /
// 0.10 / 0.20 / 1.0); pure rename.

// Submenu hover-arm timer. 280ms reads marginally snappier than the
// 300ms Windows default without feeling premature. Click-on-parent
// short-circuits this entirely.
static constexpr float kPopupSubmenuArmSec = 0.28f;
// How long the cursor must dwell on a NON-parent main-menu row (or outside both panels)
// before the open submenu auto-closes. Pre-tune, the close fired on the first MM tick over
// an adjacent row, which made diagonal traversal toward the submenu items feel snappy in a
// bad way ("I lost my menu"). 0.4s gives comfortable headroom while still being responsive
// when the user genuinely moves to a different main-menu item.
static constexpr float kPopupSubmenuDisarmSec = 0.4f;

// Geometry.
static constexpr float kPopupRowH         = 26.0f;
static constexpr float kPopupRowPadX      = 14.0f;
static constexpr float kPopupSepLineH     = 1.0f;
static constexpr float kPopupSepPadV      = 4.0f;   // above + below the line
static constexpr float kPopupPanelPadV    = 6.0f;   // top + bottom inside panel
static constexpr float kPopupPanelMinW    = 160.0f;
static constexpr float kPopupPanelMaxW    = 320.0f;
static constexpr float kPopupCornerRadius = 8.0f;
static constexpr float kPopupCharWidthApprox = 7.5f; // matches chrome convention
static constexpr float kPopupAccentBarW   = 3.0f;    // checked-state left edge
static constexpr float kPopupChevronW     = 16.0f;   // submenu-parent right gutter
static constexpr float kPopupSubmenuGapPx = 4.0f;    // gap parent → submenu
static constexpr float kPopupScreenMargin = 8.0f;    // keep panel off screen edge
static constexpr float kPopupChevronIconPx = 10.0f;  // SVG render size
static constexpr float kPopupAccentBarInsetY = 4.0f; // shorter than full row
// Per-item interaction state is dynamically sized — vectors below are resized to
// s_items.size() (or s_submenu items size) on every popup open / submenu open. Previously a
// fixed kPopupMaxItems=32 cap silently truncated items.resize() at ShowPopup, dropping
// anything past index 31 — discovered when the font-family picker stopped at ~the letter
// "C" alphabetically on installs with more than 30 families. Removing the cap entirely
// (rather than bumping it to N) eliminates the regression class by construction.

// popup panel stroke. Was inspectorAccent × fade × 0.55 (effective cyan @ ~0.55) — user's
// "menus blue" complaint mapped here. Swapped to grayish-white {1,1,1,0.40} to unify with
// modal + font picker so all floating menu/popup/modal surfaces share the same stroke
// vocabulary.
//
// the file-local constexpr was promoted to EditorTheme::floatingPanelEdge so the three
// duplicates across modal / popup / font picker collapse to one source. See the consumer
// below.

// Separator visual height (consumed by layout math).
static constexpr float kPopupSepH = kPopupSepLineH + 2.0f * kPopupSepPadV;

// ─── State ─────────────────────────────────────────────────────────────────
namespace {

bool                                 s_active        = false;
bool                                 s_closing       = false;  // out-tween in flight
float                                s_openT         = 0.0f;
std::vector<PopupItem>               s_items;
PopupAnchor                          s_anchorMode    = PopupAnchor::AtPoint;
D2D1_RECT_F                          s_anchorRect    = {0,0,0,0};

// Per-frame computed.
D2D1_RECT_F                          s_panelRect     = {0,0,0,0};
bool                                 s_panelFlipUp   = false;
float                                s_contentH      = 0.0f;   // total un-clipped item content
float                                s_viewportH     = 0.0f;   // visible scroll viewport

// Scroll.
float                                s_scrollY       = 0.0f;
// Last-scroll-activity timestamp per panel (g_animTime units). -1 ⇒
// inactive ⇒ scrollbar fully hidden. Updated on wheel scroll and on
// popup open so the scrollbar briefly peeks when content overflows.
double                               s_scrollLastT      = -1.0;
double                               s_subScrollLastT   = -1.0;

// ── Native popup window (runtime mode only) ────────────────────────────────
// In runtime mode the ticker window is typically a narrow strip; a custom in-window popup
// gets clamped and scrolled to a tiny viewport. The native popup is a top-level layered
// HWND owned by the ticker window that floats above the desktop. Same rendering code
// (DrawPanel) blits into a memory DIBSECTION via ID2D1DCRenderTarget, then
// UpdateLayeredWindow shows it with per-pixel alpha so the rounded panel corners stay
// anti-aliased.
HWND                                 s_popupHwnd        = nullptr;
HWND                                 s_popupOwner       = nullptr;  // main window
bool                                 s_popupClassReg    = false;
bool                                 s_usingNativeWindow = false;
ID2D1DCRenderTarget*                 s_popupRT          = nullptr;
ID2D1SolidColorBrush*                s_popupBrush       = nullptr;
HBITMAP                              s_popupBitmap      = nullptr;
HDC                                  s_popupMemDC       = nullptr;
int                                  s_popupBmpW        = 0;
int                                  s_popupBmpH        = 0;
POINT                                s_popupScreenPos   = {0, 0};

// Cross-device peer RenderContext for the popup's DC-RT. Populated when
// NativePopup_EnsureBitmap creates s_popupRT + s_popupBrush; torn down
// (including ReleaseAssetBitmapsFor) inside NativePopup_ReleaseRTAndBitmap.
// During the swapped paint scope SetActiveRenderContext(s_popupCtx)
// repoints g_rt / g_rtHwnd / g_dynBrush / g_renderActive simultaneously:
//   • g_rt       = s_popupRT
//   • g_rtHwnd   = nullptr   (this is a DCRT context; see :1822-style
//                              swap-site banner for the contract)
//   • g_dynBrush = s_popupBrush
//   • g_renderActive = &s_popupCtx
// The fourth repoint is the load-bearing fix vs the prior manual two-
// pointer swap: Render_LookupAssetBitmap routes through
// g_renderActive->assetBitmaps, so the prior shape returned MAIN-device
// bitmaps to a popup-RT DrawBitmap call (UB-adjacent cross-device use).
// With the peer context, the popup's own asset cache lazily uploads
// to the popup RT's device on first lookup — correct cross-device
// behavior, by construction.
static RenderContext                 s_popupCtx;

// Selection / interaction (main menu).
int                                  s_focusIdx      = -1;
int                                  s_hoverIdx      = -1;
int                                  s_pressedIdx    = -1;
std::vector<float>                   s_itemHoverT;
std::vector<float>                   s_itemPressT;
std::vector<D2D1_RECT_F>             s_itemRects;

// Submenu (one level).
int                                  s_submenuParent  = -1;       // idx into s_items, -1 = none
bool                                 s_submenuClosing = false;
float                                s_submenuOpenT   = 0.0f;
float                                s_submenuArmT    = 0.0f;
float                                s_submenuDisarmT = 0.0f;
D2D1_RECT_F                          s_submenuRect    = {0,0,0,0};
bool                                 s_submenuFlipLeft = false;
float                                s_subContentH    = 0.0f;
float                                s_subViewportH   = 0.0f;
float                                s_subScrollY     = 0.0f;
int                                  s_subFocusIdx    = -1;
int                                  s_subHoverIdx    = -1;
int                                  s_subPressedIdx  = -1;
std::vector<float>                   s_subItemHoverT;
std::vector<float>                   s_subItemPressT;
std::vector<D2D1_RECT_F>             s_subItemRects;

// Per-panel scrollbar interaction state. Main + submenu each own their
// own DragState and hover-flag. Drag-active state must be checked BEFORE
// the item hit-test in every input handler — an LBUP that terminates a
// drag MUST be consumed, otherwise it falls through and fires a no-op
// item-click on whatever's under the cursor. Geometry is re-computed
// on-demand inside the handlers from (panelRect, contentH, scrollY) so
// input is not coupled to render order.
Scrollbar::DragState                 s_sbDragMain;
Scrollbar::DragState                 s_sbDragSub;
bool                                 s_sbHoverMain = false;
bool                                 s_sbHoverSub  = false;

// Async callback + dismiss ordering state.
std::function<void(int)>             s_onChoice;
int                                  s_pendingCmd    = 0;
bool                                 s_pendingFire   = false;

// U3d — cancel hook. Fired EXACTLY ONCE per popup show by every teardown path that doesn't
// commit a user choice: Esc + click-outside (via the dismiss-tween completion in StepAnim)
// and Editor_Popup_DismissImmediate (via :1695 — the single external choke for all
// DismissImmediate call sites: main.cpp re-anchor, editor_input.cpp modal-launch contexts,
// editor_popup.cpp re-anchor / drop-on-double-show + the popup HWND's own WM_KILLFOCUS).
// Does NOT fire on item commit (FireChoice with cmd > 0) — that's a commit, not a cancel;
// the hook is dropped without invoking. Idempotent via move-out-clear-then-call: after one
// fire s_onCancel is empty; any re-entrant teardown sees nothing to call.
std::function<void()>                s_onCancel;

// U3d — focused-item-changed hook. Fires whenever s_focusIdx settles on a new selectable
// item (arrow nav OR hover). Used by live-preview callers to write the candidate to the
// staged session as the user navigates the popup. Dispatched from StepAnim — the single
// per-frame choke that runs after every input handler's mutation, so arrow-nav, hover-move,
// AND the same-frame focus-clear-after-submenu-close all converge here. Fires at most once
// per cmd change. Empty (nullptr) callers (today's inspector dropdowns, font picker, etc.)
// pay nothing.
std::function<void(int)>             s_onFocusChange;
int                                  s_lastFiredFocusCmd = -1;

// Diagnostic trace (env-var-gated, cached at popup open).
bool                                 s_traceEnabled  = false;
std::wstring                         s_traceLogPath;

void Trace(const wchar_t* line) {
    if (!s_traceEnabled) return;
    OutputDebugStringW(line);
    if (!s_traceLogPath.empty()) {
        std::ofstream f(s_traceLogPath, std::ios::binary | std::ios::app);
        if (f.is_open()) {
            // Quick UTF-16 → UTF-8 transcode for the file sink (mirrors the
            // GLAZELINE_WMCLOSE_TRACE pattern in main.cpp).
            int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
            if (n > 0) {
                std::string buf((size_t)n - 1, '\0');
                WideCharToMultiByte(CP_UTF8, 0, line, -1, buf.data(), n, nullptr, nullptr);
                f << buf;
            }
        }
    }
}

// Logical row height (pre-scroll) for an item. Separator rows are
// shorter; everything else uses kPopupRowH.
float ItemRowHeight(const PopupItem& it) {
    return (it.kind == PopupItemKind::Separator) ? kPopupSepH : kPopupRowH;
}

// True when an item is keyboard-navigable (skipped by ↑/↓).
bool IsItemSelectable(const PopupItem& it) {
    return it.kind != PopupItemKind::Separator && !it.disabled;
}

// Approximate label-width-to-pixels — matches the rest of the chrome's 7.5 px/char
// heuristic. DirectWrite measure would be more accurate but the popup needs the value at
// popup-open time before any text is drawn, and the difference is sub-pixel for the slice's
// font (Geist Medium 13pt) at the label lengths in play.
float MeasureLabelPx(const std::wstring& s) {
    return (float)s.size() * kPopupCharWidthApprox;
}

// Compute the natural panel width for `items`. Adds padding for the
// right-edge chevron when any item is a Submenu, and for the left-edge
// accent bar when any item is checked. Clamped to [min, max].
float ComputePanelWidth(const std::vector<PopupItem>& items) {
    float maxLabel = 0.0f;
    bool  anySub   = false;
    bool  anyCheck = false;
    for (const auto& it : items) {
        if (it.kind == PopupItemKind::Separator) continue;
        const float w = MeasureLabelPx(it.label);
        if (w > maxLabel) maxLabel = w;
        if (it.kind == PopupItemKind::Submenu) anySub = true;
        if (it.checked) anyCheck = true;
    }
    float w = maxLabel + 2.0f * kPopupRowPadX;
    if (anyCheck) w += kPopupAccentBarW + 4.0f;  // accent bar + visual breathing
    if (anySub)   w += kPopupChevronW;
    if (w < kPopupPanelMinW) w = kPopupPanelMinW;
    if (w > kPopupPanelMaxW) w = kPopupPanelMaxW;
    return w;
}

// Total content height (sum of row heights) + panel padding.
float ComputeContentHeight(const std::vector<PopupItem>& items) {
    float h = 2.0f * kPopupPanelPadV;
    for (const auto& it : items) h += ItemRowHeight(it);
    return h;
}

// Logical Y (pre-scroll) of item i, measured from the panel top.
float ItemLogicalTop(const std::vector<PopupItem>& items, int idx) {
    float y = kPopupPanelPadV;
    for (int i = 0; i < idx && i < (int)items.size(); ++i) {
        y += ItemRowHeight(items[(size_t)i]);
    }
    return y;
}

// Clamp a scroll offset to its valid range.
float ClampScroll(float scrollY, float contentH, float viewportH) {
    const float maxScroll = std::max(0.0f, contentH - viewportH);
    if (scrollY < 0.0f)        return 0.0f;
    if (scrollY > maxScroll)   return maxScroll;
    return scrollY;
}

// Bring item `idx` into view by adjusting `scrollY` (no easing — used
// during keyboard nav so the focused item is always visible after the
// arrow keypress).
void ScrollIntoView(const std::vector<PopupItem>& items, int idx,
                    float& scrollY, float viewportH, float contentH)
{
    if (idx < 0 || idx >= (int)items.size()) return;
    const float top = ItemLogicalTop(items, idx);
    const float bot = top + ItemRowHeight(items[(size_t)idx]);
    if (top < scrollY) {
        scrollY = top;
    } else if (bot > scrollY + viewportH) {
        scrollY = bot - viewportH;
    }
    scrollY = ClampScroll(scrollY, contentH, viewportH);
}

// First selectable item (skipping disabled / separator). -1 if none.
int FirstSelectable(const std::vector<PopupItem>& items) {
    for (int i = 0; i < (int)items.size(); ++i) {
        if (IsItemSelectable(items[(size_t)i])) return i;
    }
    return -1;
}

// Advance focus by `dir` (+1 or -1), skipping non-selectable items,
// wrapping at boundaries. Returns the new focus idx (-1 if none).
int AdvanceFocus(const std::vector<PopupItem>& items, int curIdx, int dir) {
    const int n = (int)items.size();
    if (n == 0) return -1;
    int idx = (curIdx < 0) ? (dir > 0 ? -1 : n) : curIdx;
    for (int step = 0; step < n; ++step) {
        idx = (idx + dir + n) % n;
        if (IsItemSelectable(items[(size_t)idx])) return idx;
    }
    return curIdx;  // nothing selectable
}

// ─── Dismiss / fire helpers ────────────────────────────────────────────────

// Snap the popup to inactive state. ReleaseCapture if we held it; clear
// item arrays. Used by both FireChoice (synchronous-dismiss path) and
// the dismiss-tween-completes path in StepAnim.
void TearDownPopupState() {
    // Hide the native popup window first so the layered-window blit stops
    // before state resets (otherwise the next frame's RenderToBitmap could
    // try to read cleared state). Release the mouse capture if we own it.
    if (s_popupHwnd && GetCapture() == s_popupHwnd) ReleaseCapture();
    if (s_popupHwnd) ShowWindow(s_popupHwnd, SW_HIDE);
    s_usingNativeWindow = false;
    s_active            = false;
    s_closing           = false;
    s_openT             = 0.0f;
    s_submenuParent     = -1;
    s_submenuClosing    = false;
    s_submenuOpenT      = 0.0f;
    s_submenuArmT       = 0.0f;
    s_focusIdx          = -1;
    s_hoverIdx          = -1;
    s_pressedIdx        = -1;
    s_subFocusIdx       = -1;
    s_subHoverIdx       = -1;
    s_subPressedIdx     = -1;
    s_scrollY           = 0.0f;
    s_subScrollY        = 0.0f;
    s_scrollLastT       = -1.0;
    s_subScrollLastT    = -1.0;
    // Drop per-item state when tearing down. Vectors are emptied (not
    // zero-filled) — the next ShowPopup resizes from scratch.
    s_itemHoverT.clear();
    s_itemPressT.clear();
    s_itemRects.clear();
    s_subItemHoverT.clear();
    s_subItemPressT.clear();
    s_subItemRects.clear();
    s_items.clear();
    // Scrollbar interaction state — reset both panels' drag + hover so a
    // stale drag from a previous popup doesn't leak across opens.
    Scrollbar::EndDrag(s_sbDragMain);
    Scrollbar::EndDrag(s_sbDragSub);
    s_sbHoverMain = false;
    s_sbHoverSub  = false;
    if (GetCapture()) ReleaseCapture();
}

// Fire the user callback for `cmd`. Synchronous-dismiss-before-callback ordering:
//
//   1. Capture cmd into a local + capture the callback by-move.
//   2. Tear down popup state (s_active=false, ReleaseCapture, items cleared).
//      Editor_Popup_IsActive() returns false from this point.
//   3. Invoke the local callback with the local cmd.
//
// The callback may legitimately open a modal (right-click → Close → WM_CLOSE →
// Editor_ShowModal_UnsavedChanges). Step (2) guarantees the popup is fully gone before the
// modal materializes — no overlap, no frame of popup-still-visible-during-modal-fade.
//
// Don't rely on the popup being null'd as a side effect of the callback. Make it an
// explicit step before the callback fires.
void FireChoice(int cmd) {
    if (!s_active) return;
    // Step 1 — capture locally so the callback can re-enter freely.
    const int captureCmd = cmd;
    auto      captureCb  = std::move(s_onChoice);
    s_onChoice = nullptr;
    // U3d — cancel hook DROPPED without firing on commit paths. FireChoice with cmd > 0 is
    // the item-commit path; live-preview callers already wrote the candidate via
    // onFocusChange and want commit semantics (= no revert). Discard the hook so it can't
    // run later. onFocusChange also dropped (popup teardown).
    {
        auto discardCancel = std::move(s_onCancel);
        s_onCancel = nullptr;
        (void)discardCancel;
        auto discardFC = std::move(s_onFocusChange);
        s_onFocusChange = nullptr;
        (void)discardFC;
    }
    {
        wchar_t buf[160];
        swprintf_s(buf, L"[glazeline] popup: FireChoice cmd=%d → tearing down "
                        L"BEFORE callback (synchronous-dismiss ordering)\n",
                   captureCmd);
        Trace(buf);
    }
    // Step 2 — tear down popup state. Editor_Popup_IsActive() == false
    // from this point. Modal can safely open from inside the callback.
    TearDownPopupState();
    // Step 3 — invoke the user callback.
    if (captureCb) {
        Trace(L"[glazeline] popup: invoking onChoice callback\n");
        captureCb(captureCmd);
    }
}

// Open the dismiss-tween. Click-outside / Esc dismissals run through here;
// item-click goes straight to FireChoice (no out-tween — would make the
// menu feel laggy).
void StartDismissTween(int dismissCmd) {
    if (!s_active) return;
    s_closing       = true;
    s_pendingCmd    = dismissCmd;
    s_pendingFire   = true;
    {
        wchar_t buf[120];
        swprintf_s(buf, L"[glazeline] popup: dismiss-tween started cmd=%d\n",
                   dismissCmd);
        Trace(buf);
    }
}

void OpenSubmenu(int parentIdx) {
    if (parentIdx < 0 || parentIdx >= (int)s_items.size()) return;
    const PopupItem& parent = s_items[(size_t)parentIdx];
    if (parent.kind != PopupItemKind::Submenu) return;
    if (s_submenuParent == parentIdx) return;  // already open
    s_submenuParent  = parentIdx;
    s_submenuClosing = false;
    s_submenuOpenT   = 0.0f;
    s_submenuArmT    = 0.0f;
    s_subFocusIdx    = -1;
    s_subHoverIdx    = -1;
    s_subPressedIdx  = -1;
    s_subScrollY     = 0.0f;
    s_subScrollLastT = g_animTime;
    // Size + zero the submenu per-item state to the parent's submenu list.
    const size_t subN = parent.submenu.size();
    s_subItemHoverT.assign(subN, 0.0f);
    s_subItemPressT.assign(subN, 0.0f);
    s_subItemRects.assign(subN, D2D1_RECT_F{0,0,0,0});
    Trace(L"[glazeline] popup: submenu opened\n");
}

void CloseSubmenu() {
    if (s_submenuParent < 0) return;
    s_submenuParent  = -1;
    s_submenuClosing = false;
    s_submenuOpenT   = 0.0f;
    s_submenuArmT    = 0.0f;
    s_subFocusIdx    = -1;
    s_subHoverIdx    = -1;
    s_subPressedIdx  = -1;
    // Submenu scrollbar state goes with the submenu — drop any active
    // drag/hover so reopening lands in a clean slate.
    Scrollbar::EndDrag(s_sbDragSub);
    s_sbHoverSub = false;
    Trace(L"[glazeline] popup: submenu closed\n");
}

}  // anonymous namespace

// Forward decls for the native popup window helpers defined at the end of
// this TU. Callable from public functions below.
static bool NativePopup_Open(HWND owner, POINT screenAnchor);
static RECT NativePopup_WorkArea(POINT at);
static bool NativePopup_Redirect(HWND from, UINT msg, LPARAM lParam);
static void NativePopup_RenderToBitmap();

// ─── Public API ────────────────────────────────────────────────────────────

void Editor_ShowPopup(HWND hwnd,
                      D2D1_RECT_F anchorRect,
                      PopupAnchor anchor,
                      std::vector<PopupItem> items,
                      std::function<void(int)> onChoice,
                      std::function<void()> onCancel,
                      std::function<void(int)> onFocusChange)
{
    if (s_active) {
        // Drop-on-double-show: same policy as the modal. A second show
        // while one is already up is silently ignored.
        OutputDebugStringW(L"[glazeline] popup: ShowPopup called while "
                           L"already active — drop\n");
        return;
    }
    if (items.empty()) {
        OutputDebugStringW(L"[glazeline] popup: ShowPopup with empty items "
                           L"— drop\n");
        return;
    }
    // No cap. Per-item state vectors are sized from items.size() below. Restoring a cap
    // here would re-introduce the alphabetic-truncation class of bug (the Slice-2 picker
    // symptom) for any popup whose item list grows past it.

    // Trace-env probe. Cached for the popup's lifetime; cheap re-probe on
    // every show so a runtime env change is picked up at next open.
    s_traceEnabled = false;
    s_traceLogPath.clear();
    {
        wchar_t b[8] = {};
        DWORD n = GetEnvironmentVariableW(L"GLAZELINE_POPUP_TRACE", b, 8);
        s_traceEnabled = (n > 0 && b[0] == L'1');
    }
    if (s_traceEnabled) {
        wchar_t pathBuf[MAX_PATH] = {};
        DWORD pl = GetEnvironmentVariableW(L"GLAZELINE_TRACE_LOG",
                                            pathBuf, MAX_PATH);
        if (pl > 0 && pl < MAX_PATH) s_traceLogPath = pathBuf;
    }

    s_active        = true;
    s_closing       = false;
    s_openT         = 0.0f;
    s_items         = std::move(items);
    s_anchorMode    = anchor;
    s_anchorRect    = anchorRect;
    s_panelRect     = {0,0,0,0};
    s_panelFlipUp   = false;
    s_scrollY       = 0.0f;
    s_scrollLastT   = g_animTime;  // brief peek on open so user sees scrollability
    s_subScrollLastT = -1.0;       // submenu not yet open
    s_focusIdx      = -1;          // first arrow keypress lands focus
    s_hoverIdx      = -1;
    s_pressedIdx    = -1;
    s_submenuParent = -1;
    s_submenuOpenT  = 0.0f;
    s_submenuArmT   = 0.0f;
    s_subScrollY    = 0.0f;
    s_subFocusIdx   = -1;
    s_subHoverIdx   = -1;
    s_subPressedIdx = -1;
    // Size + zero the main-panel per-item state to the new item list.
    // Submenu vectors stay empty until OpenSubmenu sizes them to its
    // parent's submenu list.
    const size_t mainN = s_items.size();
    s_itemHoverT.assign(mainN, 0.0f);
    s_itemPressT.assign(mainN, 0.0f);
    s_itemRects.assign(mainN, D2D1_RECT_F{0,0,0,0});
    s_subItemHoverT.clear();
    s_subItemPressT.clear();
    s_subItemRects.clear();
    s_onChoice          = std::move(onChoice);
    s_onCancel          = std::move(onCancel);
    s_onFocusChange     = std::move(onFocusChange);
    s_lastFiredFocusCmd = -1;
    s_pendingFire       = false;
    s_pendingCmd        = 0;

    InvalidateRect(hwnd, nullptr, FALSE);

    // Native top-level popup window opens for:
    //   (a) runtime mode — popups can float outside the ticker bounds.
    //   (b) editor mode but invoker != main (the U3d dock-hosted path). Main HWND is
    //       identified by class name "GlazelineTicker" (set in main.cpp). Dock is
    //       "GlazelineDock"; anything else (future peer surfaces) gets native too, by
    //       exclusion.
    // Inspector dropdowns invoke with main HWND → in-window render preserved (existing
    // behavior unchanged).
    s_usingNativeWindow = false;
    bool wantNativeWindow = (g_editorMode != EditorMode::LayoutEdit);
    if (!wantNativeWindow) {
        wchar_t cls[64] = {};
        if (GetClassNameW(hwnd, cls, 64) > 0 &&
            wcscmp(cls, L"GlazelineTicker") != 0)
        {
            wantNativeWindow = true;
        }
    }
    if (wantNativeWindow) {
        POINT screenAnchor;
        if (anchor == PopupAnchor::BelowRect) {
            screenAnchor.x = (int)anchorRect.left;
            screenAnchor.y = (int)anchorRect.bottom;
        } else {
            screenAnchor.x = (int)anchorRect.left;
            screenAnchor.y = (int)anchorRect.top;
        }
        ClientToScreen(hwnd, &screenAnchor);
        NativePopup_Open(hwnd, screenAnchor);
    }

    {
        wchar_t buf[160];
        _snwprintf_s(buf, _TRUNCATE, L"[glazeline] popup: ShowPopup opened, %zu items, "
                        L"anchor=%ls\n",
                   s_items.size(),
                   anchor == PopupAnchor::BelowRect ? L"BelowRect" : L"AtPoint");
        Trace(buf);
    }
}

bool Editor_Popup_IsActive() {
    return s_active;
}

// ─── Geometry ──────────────────────────────────────────────────────────────

namespace {

// Compute s_panelRect + s_contentH + s_viewportH + s_panelFlipUp from
// the current anchor. Called every frame from Render so dragging the
// window keeps the popup positioned sensibly.
void ComputePanelGeometry(float winW, float winH) {
    const float panelW = ComputePanelWidth(s_items);
    s_contentH = ComputeContentHeight(s_items);

    // Anchor → preferred top-left.
    float left, topPreferred;
    if (s_anchorMode == PopupAnchor::BelowRect) {
        left = s_anchorRect.left;
        topPreferred = s_anchorRect.bottom;
    } else {
        left = s_anchorRect.left;
        topPreferred = s_anchorRect.top;
    }

    // Horizontal clamp to client area.
    if (left + panelW > winW - kPopupScreenMargin) {
        left = winW - kPopupScreenMargin - panelW;
    }
    if (left < kPopupScreenMargin) left = kPopupScreenMargin;

    // Vertical fit decision: prefer below (or at-point), flip above when
    // there's not enough room below the anchor. The flip uses the
    // anchor's TOP (BelowRect) or the cursor (AtPoint) as the panel's
    // BOTTOM.
    const float roomBelow = winH - kPopupScreenMargin - topPreferred;
    const float wantedH   = s_contentH;

    s_panelFlipUp = false;
    float top, bottom;
    if (wantedH <= roomBelow) {
        top    = topPreferred;
        bottom = top + wantedH;
        s_viewportH = wantedH;
    } else {
        // Try flipping above.
        const float anchorTopForFlip = (s_anchorMode == PopupAnchor::BelowRect)
                                        ? s_anchorRect.top
                                        : s_anchorRect.top;
        const float roomAbove = anchorTopForFlip - kPopupScreenMargin;
        if (wantedH <= roomAbove) {
            // Fits above — flip up.
            s_panelFlipUp = true;
            bottom = anchorTopForFlip;
            top    = bottom - wantedH;
            s_viewportH = wantedH;
        } else if (roomBelow >= roomAbove) {
            // Doesn't fit either way — clamp to whichever side has more
            // room, scroll inside the clamped panel.
            top    = topPreferred;
            bottom = winH - kPopupScreenMargin;
            s_viewportH = bottom - top;
        } else {
            s_panelFlipUp = true;
            bottom = anchorTopForFlip;
            top    = kPopupScreenMargin;
            s_viewportH = bottom - top;
        }
    }

    s_panelRect = {left, top, left + panelW, bottom};
    s_scrollY = ClampScroll(s_scrollY, s_contentH, s_viewportH);
}

// Compute s_submenuRect + s_subContentH + s_subViewportH + s_submenuFlipLeft
// for the currently open submenu. Vertically aligned with the parent
// row by default; clamped to client area; auto-flips horizontally to
// the LEFT of the parent panel when right-edge would clip.
void ComputeSubmenuGeometry(float winW, float winH) {
    if (s_submenuParent < 0) return;
    if (s_submenuParent >= (int)s_items.size()) return;
    const PopupItem& parent = s_items[(size_t)s_submenuParent];
    if (parent.submenu.empty()) return;

    const float subW = ComputePanelWidth(parent.submenu);
    s_subContentH = ComputeContentHeight(parent.submenu);

    // Parent row's screen Y = panel top + logicalTop - scrollY.
    const float parentLogicalTop = ItemLogicalTop(s_items, s_submenuParent);
    const float parentScreenTop  = s_panelRect.top + parentLogicalTop - s_scrollY;

    // Default: submenu top aligns with parent row top.
    float subTop = parentScreenTop;
    // Clamp top to keep submenu on-screen.
    if (subTop + s_subContentH > winH - kPopupScreenMargin) {
        subTop = winH - kPopupScreenMargin - s_subContentH;
    }
    if (subTop < kPopupScreenMargin) subTop = kPopupScreenMargin;
    float subBottom = subTop + s_subContentH;
    if (subBottom > winH - kPopupScreenMargin) {
        subBottom = winH - kPopupScreenMargin;
    }
    s_subViewportH = subBottom - subTop;

    // Horizontal: prefer right-of-parent. Flip left when right-edge clips.
    s_submenuFlipLeft = false;
    float subLeft = s_panelRect.right + kPopupSubmenuGapPx;
    if (subLeft + subW > winW - kPopupScreenMargin) {
        // Try flipping left.
        const float leftCandidate = s_panelRect.left - kPopupSubmenuGapPx - subW;
        if (leftCandidate >= kPopupScreenMargin) {
            s_submenuFlipLeft = true;
            subLeft = leftCandidate;
        } else {
            // Last resort: clamp right-edge to client edge.
            subLeft = winW - kPopupScreenMargin - subW;
            if (subLeft < kPopupScreenMargin) subLeft = kPopupScreenMargin;
        }
    }

    s_submenuRect = {subLeft, subTop, subLeft + subW, subBottom};
    s_subScrollY  = ClampScroll(s_subScrollY, s_subContentH, s_subViewportH);
}

}  // namespace

// ─── Animation ─────────────────────────────────────────────────────────────

void Editor_Popup_StepAnim(float dt) {
    if (!s_active && s_openT <= 0.0f) return;

    // U3d — focused-item-changed dispatcher. Single per-frame choke; captures focus changes
    // from any source (arrow nav in OnKeyDown, hover-move in OnMouseMove, focus reset after
    // submenu close, etc.). Fires AT MOST once per cmd change. Empty (nullptr) callers pay
    // nothing.
    if (s_active && s_onFocusChange && !s_closing) {
        int focusedCmd = -1;
        if (s_focusIdx >= 0 && s_focusIdx < (int)s_items.size()) {
            focusedCmd = s_items[(size_t)s_focusIdx].cmd;
        }
        if (focusedCmd >= 0 && focusedCmd != s_lastFiredFocusCmd) {
            s_lastFiredFocusCmd = focusedCmd;
            auto cb = s_onFocusChange;  // copy — callback might re-enter
            cb(focusedCmd);
        }
    }

    // Open / close tween for the parent panel.
    const float openTarget = s_closing ? 0.0f : 1.0f;
    const float openSec    = s_closing ? EditorTiming::popupCloseSec : EditorTiming::popupOpenSec;
    s_openT = Editor_StepFade(s_openT, openTarget, dt, openSec);

    // Submenu open tween. Same shape as parent.
    if (s_submenuParent >= 0) {
        const float subTarget = s_submenuClosing ? 0.0f : 1.0f;
        const float subSec    = s_submenuClosing ? EditorTiming::popupCloseSec : EditorTiming::popupOpenSec;
        s_submenuOpenT = Editor_StepFade(s_submenuOpenT, subTarget, dt, subSec);
    }

    // Submenu hover-arm timer. Ramps toward 1 when:
    //   • The hovered MAIN item is a submenu parent
    //   • That submenu is NOT yet open
    //   • The popup is open (not closing)
    // Ramps toward 0 otherwise. Crosses 1.0 → opens the submenu.
    if (!s_closing && s_hoverIdx >= 0 && s_hoverIdx < (int)s_items.size()) {
        const PopupItem& it = s_items[(size_t)s_hoverIdx];
        const bool armable = (it.kind == PopupItemKind::Submenu) &&
                             (s_submenuParent != s_hoverIdx);
        if (armable) {
            s_submenuArmT = Editor_StepFade(s_submenuArmT, 1.0f, dt,
                                             kPopupSubmenuArmSec);
            if (s_submenuArmT >= 1.0f) OpenSubmenu(s_hoverIdx);
        } else {
            s_submenuArmT = Editor_StepFade(s_submenuArmT, 0.0f, dt,
                                             kPopupSubmenuArmSec);
        }
    } else {
        s_submenuArmT = Editor_StepFade(s_submenuArmT, 0.0f, dt,
                                         kPopupSubmenuArmSec);
    }

    // Submenu disarm (auto-close) dwell timer. Ramps toward 1 when the submenu is open AND
    // the cursor is hovering a NON-parent main-menu row (i.e., the user has visibly moved
    // off the submenu's anchor). Reaching 1.0 closes the submenu. Reset to 0 the moment
    // cursor enters the submenu panel, returns to the parent row, or hovers nowhere
    // (mid-traversal). Replaces the immediate close that previously fired on the first MM
    // tick over an adjacent row.
    if (s_submenuParent >= 0 && !s_submenuClosing) {
        const bool insideSubmenu = (s_subHoverIdx >= 0);
        const bool onParent      = (s_hoverIdx == s_submenuParent);
        const bool onOtherMain   = (s_hoverIdx >= 0 && !onParent);
        if (onOtherMain && !insideSubmenu) {
            s_submenuDisarmT = Editor_StepFade(s_submenuDisarmT, 1.0f, dt,
                                                kPopupSubmenuDisarmSec);
            if (s_submenuDisarmT >= 1.0f) CloseSubmenu();
        } else {
            s_submenuDisarmT = Editor_StepFade(s_submenuDisarmT, 0.0f, dt,
                                                kPopupSubmenuDisarmSec);
        }
    } else {
        s_submenuDisarmT = 0.0f;
    }

    // Per-item hover/press fades — main menu.
    for (int i = 0; i < (int)s_items.size(); ++i) {
        const float hT = (!s_closing && s_hoverIdx == i &&
                          IsItemSelectable(s_items[(size_t)i])) ? 1.0f : 0.0f;
        s_itemHoverT[i] = Editor_StepFade(s_itemHoverT[i], hT, dt,
                                           kPopupHoverFadeSec);
        const float pT = (!s_closing && s_pressedIdx == i &&
                          s_hoverIdx == i) ? 1.0f : 0.0f;
        s_itemPressT[i] = Editor_StepFade(s_itemPressT[i], pT, dt,
                                           EditorTiming::pressFadeSec);
    }
    // Per-item hover/press fades — submenu.
    if (s_submenuParent >= 0 && s_submenuParent < (int)s_items.size()) {
        const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
        for (int i = 0; i < (int)subItems.size(); ++i) {
            const float hT = (!s_submenuClosing && s_subHoverIdx == i &&
                              IsItemSelectable(subItems[(size_t)i])) ? 1.0f : 0.0f;
            s_subItemHoverT[i] = Editor_StepFade(s_subItemHoverT[i], hT, dt,
                                                  kPopupHoverFadeSec);
            const float pT = (!s_submenuClosing && s_subPressedIdx == i &&
                              s_subHoverIdx == i) ? 1.0f : 0.0f;
            s_subItemPressT[i] = Editor_StepFade(s_subItemPressT[i], pT, dt,
                                                  EditorTiming::pressFadeSec);
        }
    }

    // Dismiss-tween completion: fire any queued callback once openT settles to 0. U3d —
    // also fires the cancel hook on cancel paths (cmd == 0 covers Esc + click-outside).
    // Move both callbacks out BEFORE TearDownPopupState so the callbacks themselves are
    // free to re-enter Editor_ShowPopup (modals / chained pickers).
    if (s_closing && s_openT <= 0.0f) {
        const int  cmd = s_pendingCmd;
        const bool fire = s_pendingFire;
        auto cb       = std::move(s_onChoice);
        auto cancelCb = std::move(s_onCancel);
        s_onChoice = nullptr;
        s_onCancel = nullptr;
        s_onFocusChange = nullptr;  // U3d — popup torn down
        TearDownPopupState();
        if (fire && cb) {
            Trace(L"[glazeline] popup: dismiss-tween completed → invoking "
                  L"onChoice callback\n");
            cb(cmd);
        }
        if (cmd == 0 && cancelCb) {
            Trace(L"[glazeline] popup: dismiss-tween completed → invoking "
                  L"onCancel hook (Esc / click-outside)\n");
            cancelCb();
        }
    }
}

// ─── Render ────────────────────────────────────────────────────────────────

namespace {

// geometric-difference ring stroke for popup + profile-menu panels. Replaces
// DrawEditorPanel's centered DrawRoundedRectangle stroke — D2D's stroke-on-curve synthesis
// path can produce a thicker apparent stroke at corner curves than the requested 1-px
// width, which the user perceives as "corners look bolder than straight edges." The ring is
// the geometric difference of an outer rounded rect at the silhouette and an inner rounded
// rect inset by stroke_width: a 1-px-wide band entirely INSIDE the silhouette, rendered via
// FillGeometry — fill rasterizer, no stroke synthesis, mathematically uniform width along
// the curve (outer + inner share the same arc centers, radii differ by 1).
//
// The 1-px inward shift of the visible outer edge is intentional and perceptually
// negligible; outward compensation would push the silhouette into sub-pixel AA territory,
// recreating the artifact this fix addresses. The panel fill is rendered at full silhouette
// before the ring is filled, so the stroke band overdraws the fill in place — no canvas
// bleed at corner curves.
//
// Modal + the 13 other DrawEditorPanel call sites are explicitly untouched — only the popup
// main panel and submenu (both flow through DrawPanel) route through this helper. Modal
// corner perception remains under DrawEditorPanel's centered-stroke path, which the user
// rates acceptable.
void DrawPopupPanelWithGeometricStroke(const D2D1_RECT_F& rect,
                                       float radius,
                                       const D2D1_COLOR_F& fillColor,
                                       const D2D1_COLOR_F& strokeColor)
{
    if (!g_rt || !g_dynBrush || !g_factory) return;
    constexpr float kStrokeWidth = 1.0f;

    // Panel fill — full silhouette. The stroke band overdraws this in place.
    const D2D1_ROUNDED_RECT rrOuter = {rect, radius, radius};
    g_dynBrush->SetColor(fillColor);
    g_rt->FillRoundedRectangle(rrOuter, g_dynBrush);

    if (strokeColor.a <= 0.0f) return;

    ID2D1RoundedRectangleGeometry* outerGeom = nullptr;
    if (FAILED(g_factory->CreateRoundedRectangleGeometry(rrOuter, &outerGeom))
        || !outerGeom) return;

    const D2D1_RECT_F innerRect = {rect.left   + kStrokeWidth,
                                   rect.top    + kStrokeWidth,
                                   rect.right  - kStrokeWidth,
                                   rect.bottom - kStrokeWidth};
    const float innerRadius = radius - kStrokeWidth;
    const D2D1_ROUNDED_RECT rrInner = {innerRect, innerRadius, innerRadius};
    ID2D1RoundedRectangleGeometry* innerGeom = nullptr;
    if (FAILED(g_factory->CreateRoundedRectangleGeometry(rrInner, &innerGeom))
        || !innerGeom) {
        outerGeom->Release();
        return;
    }

    ID2D1PathGeometry* ringGeom = nullptr;
    if (FAILED(g_factory->CreatePathGeometry(&ringGeom)) || !ringGeom) {
        innerGeom->Release();
        outerGeom->Release();
        return;
    }
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(ringGeom->Open(&sink)) || !sink) {
        ringGeom->Release();
        innerGeom->Release();
        outerGeom->Release();
        return;
    }
    outerGeom->CombineWithGeometry(innerGeom, D2D1_COMBINE_MODE_EXCLUDE,
                                    nullptr,
                                    D2D1_DEFAULT_FLATTENING_TOLERANCE,
                                    sink);
    sink->Close();
    sink->Release();

    g_dynBrush->SetColor(strokeColor);
    g_rt->FillGeometry(ringGeom, g_dynBrush);

    ringGeom->Release();
    innerGeom->Release();
    outerGeom->Release();
}

// +: rounded clip around the row loop only — fixes mechanism B (row-fill bleeding into
// corner-triangle slivers). Pre-Slice-19 the stroke was centered on the silhouette and the
// clip matched at half-width; both geometries had to update together.
// DrawPopupPanelWithGeometricStroke renders BEFORE the push so its ring fill isn't clipped.
// Per-push lifetime matches main.cpp.
void PushRoundedPanelClip(const D2D1_RECT_F& rect, float radius,
                          ID2D1Layer** layer,
                          ID2D1RoundedRectangleGeometry** geom)
{
    *layer = nullptr;
    *geom  = nullptr;
    if (!g_factory || !g_rt) return;
    constexpr float kPanelStrokeInset = 1.0f;
    const D2D1_RECT_F insetRect = {rect.left   + kPanelStrokeInset,
                                   rect.top    + kPanelStrokeInset,
                                   rect.right  - kPanelStrokeInset,
                                   rect.bottom - kPanelStrokeInset};
    const float insetRadius = radius - kPanelStrokeInset;
    const D2D1_ROUNDED_RECT rr = {insetRect, insetRadius, insetRadius};
    if (FAILED(g_factory->CreateRoundedRectangleGeometry(rr, geom)) || !*geom) {
        return;
    }
    if (FAILED(g_rt->CreateLayer(nullptr, layer)) || !*layer) {
        (*geom)->Release();
        *geom = nullptr;
        return;
    }
    const D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
        rect, *geom, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
        D2D1::IdentityMatrix(), 1.0f, nullptr, D2D1_LAYER_OPTIONS_NONE);
    g_rt->PushLayer(&lp, *layer);
}

void PopRoundedPanelClip(ID2D1Layer* layer,
                         ID2D1RoundedRectangleGeometry* geom)
{
    if (layer) {
        g_rt->PopLayer();
        layer->Release();
    }
    if (geom) geom->Release();
}

// Draw a single row at screen rect `r`. Hover/press/checked/disabled/
// submenu-parent visuals are composed from theme colors. Caller is
// responsible for clipping.
void DrawRow(const D2D1_RECT_F& r, const PopupItem& it,
             float hoverT, float pressT,
             bool isFocus, bool isSubmenuOpen,
             const EditorTheme& th, float fade)
{
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    if (it.kind == PopupItemKind::Separator) {
        const float midY = (r.top + r.bottom) * 0.5f;
        g_dynBrush->SetColor(alpha(th.inspectorSeparator, fade));
        g_rt->FillRectangle({r.left + 6.0f, midY - kPopupSepLineH * 0.5f,
                             r.right - 6.0f, midY + kPopupSepLineH * 0.5f},
                            g_dynBrush);
        return;
    }

    // Combined "highlighted" state for hover, focus, and "submenu-open
    // stays highlighted on the parent row" — the unified visual matches
    // OS popup convention.
    float highlightT = hoverT;
    if (isFocus       && highlightT < 1.0f) highlightT = 1.0f;
    if (isSubmenuOpen && highlightT < 1.0f) highlightT = 1.0f;

    // Row background (highlight fade).
    if (highlightT > 0.0f) {
        D2D1_COLOR_F bg = th.toolbarPillHoverBg;
        bg.a *= highlightT;
        g_dynBrush->SetColor(alpha(bg, fade));
        g_rt->FillRectangle(r, g_dynBrush);
    }
    // Pressed darken (FLOOR family — EditorTiming::rowPress* tokens).
    // See editor_design_system.h's row-press-darken block for the formula
    // rationale, the load-bearing alpha-floor reason, and the documented
    // FLOOR-vs-BOOST divergence from modal pill press.
    if (pressT > 0.0f) {
        const float k = EditorTiming::rowPressDarkenK * pressT;
        const float darkAlphaFloor = EditorTiming::rowPressAlphaFloorBase
                                   + EditorTiming::rowPressAlphaFloorSlope * pressT;
        D2D1_COLOR_F bg = th.toolbarPillHoverBg;
        bg.r *= (1.0f - k);
        bg.g *= (1.0f - k);
        bg.b *= (1.0f - k);
        bg.a = std::max(bg.a, darkAlphaFloor);
        g_dynBrush->SetColor(alpha(bg, fade));
        g_rt->FillRectangle(r, g_dynBrush);
    }

    // Checked accent bar (left edge, vertically inset). persistent-toggle items
    // (Always-on-top, Snap-to-edges) render the accent in popupPersistentToggleAccent
    // (gold) instead of inspectorAccent (cyan) — visual signal that the toggle persists
    // across launches.
    if (it.checked) {
        const D2D1_RECT_F bar = {r.left + 2.0f,
                                 r.top + kPopupAccentBarInsetY,
                                 r.left + 2.0f + kPopupAccentBarW,
                                 r.bottom - kPopupAccentBarInsetY};
        const D2D1_COLOR_F& accent = it.isPersistentToggle
                                      ? th.popupPersistentToggleAccent
                                      : th.inspectorAccent;
        g_dynBrush->SetColor(alpha(accent, fade));
        g_rt->FillRectangle(bar, g_dynBrush);
    }

    // Label.
    D2D1_COLOR_F lbl = th.textPrimary;
    if (it.disabled) lbl.a *= 0.55f;
    g_dynBrush->SetColor(alpha(lbl, fade));
    // Label rect: leave room for accent bar on the left and chevron on
    // the right (only if the row needs the gutter — we add the gutter
    // unconditionally for visual stability across mixed rows in the
    // same panel).
    const float depressY = pressT * EditorTiming::rowPressDepressPx;
    const D2D1_RECT_F lr = {r.left + kPopupRowPadX,
                             r.top + depressY,
                             r.right - kPopupRowPadX,
                             r.bottom + depressY};
    g_rt->DrawTextW(it.label.c_str(), (UINT32)it.label.size(),
                    g_fmtInspectorVal, lr, g_dynBrush);

    // Submenu chevron (right edge).
    if (it.kind == PopupItemKind::Submenu) {
        D2D1_COLOR_F chev = th.textMuted;
        if (it.disabled) chev.a *= 0.5f;
        const float ccx = r.right - kPopupChevronW * 0.5f;
        const float ccy = (r.top + r.bottom) * 0.5f;
        // per-context lookup with lazy upload-on-miss.
        ID2D1Bitmap* chevBmp = Render_LookupAssetBitmap(L"chevron-right.svg");
        if (chevBmp) {
            const D2D1_RECT_F dst = {ccx - kPopupChevronIconPx * 0.5f,
                                      ccy - kPopupChevronIconPx * 0.5f,
                                      ccx + kPopupChevronIconPx * 0.5f,
                                      ccy + kPopupChevronIconPx * 0.5f};
            g_rt->DrawBitmap(chevBmp, dst, chev.a * fade,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            // Glyph fallback — same opacity treatment.
            g_dynBrush->SetColor(alpha(chev, fade));
            const D2D1_RECT_F gr = {ccx - 6.0f, r.top + depressY,
                                     ccx + 6.0f, r.bottom + depressY};
            g_rt->DrawTextW(L"▸", 1, g_fmtPillCenter, gr, g_dynBrush);
        }
    }
}

// Build the shared scrollbar Params for a popup panel. Used by both the
// render path (DrawPanel) and the input path (LBDOWN / MOUSEMOVE) so the
// geometry hit-test and the geometry that was painted are guaranteed to
// match — same colors / insets / track width / min-thumb in both places.
Scrollbar::Params MakePopupScrollbarParams(const D2D1_RECT_F& panelRect,
                                           float scrollY, float contentH,
                                           float fade)
{
    Scrollbar::Params p;
    p.panelRect        = panelRect;
    p.contentH         = contentH;
    p.scrollY          = scrollY;
    p.trackInsetTop    = 6.0f;
    p.trackInsetBottom = 6.0f;
    p.trackInsetRight  = 4.0f;
    p.trackW           = 4.0f;
    p.minThumbPx       = 20.0f;
    p.trackCol         = {1.0f, 1.0f, 1.0f, 0.06f};
    p.thumbColIdle     = {1.0f, 1.0f, 1.0f, 0.28f};
    p.thumbColHover    = {1.0f, 1.0f, 1.0f, 0.45f};
    p.thumbColDrag     = {1.0f, 1.0f, 1.0f, 0.70f};
    p.fade             = fade;
    return p;
}

// Draw the popup panel + items. Reused for both the parent menu and a
// submenu (caller passes the appropriate state arrays). `sbThumbHover` +
// `sbDragging` are scrollbar interaction state pulled from the per-panel
// flags (main vs submenu) so the shared scrollbar primitive draws the
// thumb in the right tint.
void DrawPanel(const D2D1_RECT_F& panelRect,
               const std::vector<PopupItem>& items,
               float scrollY, float contentH,
               int hoverIdx, int focusIdx, int pressedIdx,
               int openSubmenuParent,  // -1 if not applicable to this panel
               const float* hoverTArr, const float* pressTArr,
               D2D1_RECT_F* outItemRects,
               double scrollActivityT,
               bool sbThumbHover, bool sbDragging,
               const EditorTheme& th, float fade)
{
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };
    // ring-fill stroke (entirely inside silhouette) replaces DrawEditorPanel's centered
    // DrawRoundedRectangle synthesis for popup + profile-menu corner crispness. Multiplier
    // dropped — token value IS the rendered alpha (× fade for tween only).
    DrawPopupPanelWithGeometricStroke(panelRect,
                                      kPopupCornerRadius,
                                      alpha(th.glassPanel, fade),
                                      alpha(th.floatingPanelEdge.solid, fade));

    // rounded clip around row loop — see helper header.
    ID2D1Layer*                     clipLayer = nullptr;
    ID2D1RoundedRectangleGeometry*  clipGeom  = nullptr;
    PushRoundedPanelClip(panelRect, kPopupCornerRadius, &clipLayer, &clipGeom);

    // Draw rows. Logical Y (panel-relative) = padV + sum(prev rows) - scrollY.
    const float viewportTop = panelRect.top    + 0.0f;  // panel = viewport (radius is rendered inside)
    const float viewportBot = panelRect.bottom - 0.0f;
    float yLogical = kPopupPanelPadV;
    for (int i = 0; i < (int)items.size(); ++i) {
        const PopupItem& it = items[(size_t)i];
        const float h = ItemRowHeight(it);
        const float top = panelRect.top + yLogical - scrollY;
        const float bot = top + h;
        const D2D1_RECT_F rowRect = {panelRect.left, top,
                                      panelRect.right, bot};
        if (outItemRects) outItemRects[i] = rowRect;
        // Cull rows fully outside viewport.
        if (bot >= viewportTop && top <= viewportBot) {
            const float hT = hoverTArr ? hoverTArr[i] : 0.0f;
            const float pT = pressTArr ? pressTArr[i] : 0.0f;
            const bool  isFocus = (focusIdx == i);
            const bool  isSubOpen = (openSubmenuParent == i);
            DrawRow(rowRect, it, hT, pT, isFocus, isSubOpen, th, fade);
        }
        yLogical += h;
    }

    PopRoundedPanelClip(clipLayer, clipGeom);

    // Scrollbar — overlay-style: held fully visible for kSbHoldSec after
    // the last scroll activity (wheel / drag / page-step / open peek),
    // then fades out over kSbFadeSec. While a drag is in flight the
    // scrollbar is pinned fully visible (overrides the fade clock) so
    // the thumb never disappears mid-grab.
    constexpr double kSbHoldSec = 0.8;
    constexpr double kSbFadeSec = 0.4;
    float sbFade = 0.0f;
    if (sbDragging) {
        sbFade = 1.0f;
    } else if (scrollActivityT >= 0.0) {
        const double elapsed = g_animTime - scrollActivityT;
        if      (elapsed < 0.0)                  sbFade = 1.0f;
        else if (elapsed < kSbHoldSec)           sbFade = 1.0f;
        else if (elapsed < kSbHoldSec + kSbFadeSec) {
            sbFade = 1.0f - (float)((elapsed - kSbHoldSec) / kSbFadeSec);
        }
    }
    const Scrollbar::Params sbP =
        MakePopupScrollbarParams(panelRect, scrollY, contentH, fade * sbFade);
    const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
    Scrollbar::Draw(sbG, sbP, sbThumbHover, sbDragging);

    (void)hoverIdx; (void)pressedIdx;
}

}  // namespace

void Editor_Popup_Render(float winW, float winH) {
    if (!g_rt || !g_dynBrush) return;
    if (s_openT <= 0.001f && !s_active) return;
    if (!g_fmtInspectorVal || !g_fmtPillCenter) return;
    // Native popup window path: render into its own RT each frame so
    // animations (open tween, hover, scrollbar fade) stay smooth. The
    // in-window draw path below is skipped — nothing renders into the
    // main RT for the popup in this mode.
    if (s_usingNativeWindow && s_popupHwnd) {
        NativePopup_RenderToBitmap();
        return;
    }

    const EditorTheme& th = *g_editorTheme;
    // Use ease-out for both entrance and exit. Popups are small surfaces
    // — the modal's ease-in-out compose-into-being is overkill at this
    // scale and would feel laggy.
    const float fade = Editor_EaseOutCubic(s_openT);

    ComputePanelGeometry(winW, winH);

    // drop shadow drawn BEFORE PushAxisAlignedClip so the shadow renders OUTSIDE the
    // panel-rect clip (the clip exists to catch in-progress scroll-row bleed, not to bound
    // the panel silhouette). Same shared parameter set as the modal.
    DrawFloatingPanelShadow(s_panelRect, kPopupCornerRadius, fade);
    // Apply scissor to the parent panel rect so any in-progress scroll
    // doesn't bleed rows past the panel edge. Direct2D's PushAxisAlignedClip
    // is the cheapest scissor for axis-aligned rects.
    g_rt->PushAxisAlignedClip(s_panelRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    DrawPanel(s_panelRect, s_items, s_scrollY, s_contentH,
              s_hoverIdx, s_focusIdx, s_pressedIdx,
              s_submenuParent,
              s_itemHoverT.data(), s_itemPressT.data(),
              s_itemRects.data(), s_scrollLastT,
              s_sbHoverMain, s_sbDragMain.active,
              th, fade);
    g_rt->PopAxisAlignedClip();

    // Submenu (one level).
    if (s_submenuParent >= 0 && s_submenuParent < (int)s_items.size()) {
        const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
        if (!subItems.empty()) {
            ComputeSubmenuGeometry(winW, winH);
            const float subFade = Editor_EaseOutCubic(s_submenuOpenT);
            // shadow under the submenu's own panel.
            DrawFloatingPanelShadow(s_submenuRect, kPopupCornerRadius, subFade);
            g_rt->PushAxisAlignedClip(s_submenuRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            DrawPanel(s_submenuRect, subItems, s_subScrollY, s_subContentH,
                      s_subHoverIdx, s_subFocusIdx, s_subPressedIdx,
                      /*openSubmenuParent=*/-1,  // no nested submenu
                      s_subItemHoverT.data(), s_subItemPressT.data(),
                      s_subItemRects.data(), s_subScrollLastT,
                      s_sbHoverSub, s_sbDragSub.active,
                      th, subFade);
            g_rt->PopAxisAlignedClip();
        }
    }
}

// ─── Hit-testing ───────────────────────────────────────────────────────────

namespace {

int HitMainItem(float px, float py) {
    if (px < s_panelRect.left || px > s_panelRect.right ||
        py < s_panelRect.top  || py > s_panelRect.bottom) return -1;
    for (int i = 0; i < (int)s_items.size(); ++i) {
        const D2D1_RECT_F& r = s_itemRects[i];
        if (px >= r.left && px <= r.right &&
            py >= r.top  && py <= r.bottom) return i;
    }
    return -1;
}

int HitSubItem(float px, float py) {
    if (s_submenuParent < 0) return -1;
    if (px < s_submenuRect.left || px > s_submenuRect.right ||
        py < s_submenuRect.top  || py > s_submenuRect.bottom) return -1;
    if (s_submenuParent >= (int)s_items.size()) return -1;
    const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
    for (int i = 0; i < (int)subItems.size(); ++i) {
        const D2D1_RECT_F& r = s_subItemRects[i];
        if (px >= r.left && px <= r.right &&
            py >= r.top  && py <= r.bottom) return i;
    }
    return -1;
}

bool InMainPanel(float px, float py) {
    return px >= s_panelRect.left && px <= s_panelRect.right &&
           py >= s_panelRect.top  && py <= s_panelRect.bottom;
}

bool InSubmenuPanel(float px, float py) {
    if (s_submenuParent < 0) return false;
    return px >= s_submenuRect.left && px <= s_submenuRect.right &&
           py >= s_submenuRect.top  && py <= s_submenuRect.bottom;
}

}  // namespace

// ─── Input handlers ────────────────────────────────────────────────────────

bool Editor_Popup_OnKeyDown(HWND hwnd, WPARAM wParam) {
    if (!s_active) return false;
    if (s_closing) return true;

    // When the submenu is open, keyboard events route to the submenu
    // unless the key is "go back to parent" (Esc/Left).
    const bool subOpen = (s_submenuParent >= 0) && !s_submenuClosing;

    switch (wParam) {
    case VK_ESCAPE:
        if (subOpen) {
            // sign-off: Esc inside submenu closes the submenu and returns focus to the
            // parent — matches every desktop popup convention.
            CloseSubmenu();
            s_focusIdx = s_submenuParent;
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        Trace(L"[glazeline] popup: Esc → dismiss\n");
        StartDismissTween(0);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;

    case VK_LEFT:
        // ← inside submenu: close submenu, return focus to parent.
        // ← outside submenu: no-op (popups don't have a "back" history).
        if (subOpen) {
            CloseSubmenu();
            s_focusIdx = s_submenuParent;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;

    case VK_RIGHT: {
        // → on a submenu-parent row: open the submenu and focus first item.
        // Otherwise no-op.
        if (subOpen) return true;
        const int focused = s_focusIdx;
        if (focused >= 0 && focused < (int)s_items.size() &&
            s_items[(size_t)focused].kind == PopupItemKind::Submenu)
        {
            OpenSubmenu(focused);
            const auto& subItems = s_items[(size_t)focused].submenu;
            s_subFocusIdx = FirstSelectable(subItems);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }

    case VK_DOWN: {
        if (subOpen && s_submenuParent < (int)s_items.size()) {
            const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
            s_subFocusIdx = AdvanceFocus(subItems, s_subFocusIdx, +1);
            ScrollIntoView(subItems, s_subFocusIdx, s_subScrollY,
                           s_subViewportH, s_subContentH);
        } else {
            s_focusIdx = AdvanceFocus(s_items, s_focusIdx, +1);
            ScrollIntoView(s_items, s_focusIdx, s_scrollY,
                           s_viewportH, s_contentH);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    case VK_UP: {
        if (subOpen && s_submenuParent < (int)s_items.size()) {
            const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
            s_subFocusIdx = AdvanceFocus(subItems, s_subFocusIdx, -1);
            ScrollIntoView(subItems, s_subFocusIdx, s_subScrollY,
                           s_subViewportH, s_subContentH);
        } else {
            s_focusIdx = AdvanceFocus(s_items, s_focusIdx, -1);
            ScrollIntoView(s_items, s_focusIdx, s_scrollY,
                           s_viewportH, s_contentH);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    case VK_RETURN:
    case VK_SPACE: {
        if (subOpen && s_submenuParent < (int)s_items.size()) {
            const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
            const int idx = s_subFocusIdx;
            if (idx >= 0 && idx < (int)subItems.size() &&
                IsItemSelectable(subItems[(size_t)idx]))
            {
                FireChoice(subItems[(size_t)idx].cmd);
            }
            return true;
        }
        const int idx = s_focusIdx;
        if (idx >= 0 && idx < (int)s_items.size() &&
            IsItemSelectable(s_items[(size_t)idx]))
        {
            const PopupItem& it = s_items[(size_t)idx];
            if (it.kind == PopupItemKind::Submenu) {
                // Enter on a submenu-parent → same as Right-arrow.
                OpenSubmenu(idx);
                s_subFocusIdx = FirstSelectable(it.submenu);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                FireChoice(it.cmd);
            }
        }
        return true;
    }
    }
    // Eat all other keys while popup is up.
    return true;
}

bool Editor_Popup_OnLButtonDown(HWND hwnd, LPARAM lParam,
                                 float /*winW*/, float /*winH*/) {
    if (!s_active) return false;
    if (s_closing) return true;
    if (NativePopup_Redirect(hwnd, WM_LBUTTONDOWN, lParam)) return true;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);

    // ─── Scrollbar gates ────────────────────────────────────────────────
    // Run BEFORE item hit-tests so a thumb-down on the scrollbar inside
    // the panel doesn't fall through and arm a row press. Submenu first
    // (z-order). Both panels go through the same Compute → HitThumb /
    // HitTrackPage chain via the shared primitive.
    if (s_submenuParent >= 0 && s_submenuParent < (int)s_items.size()) {
        const Scrollbar::Params sbP =
            MakePopupScrollbarParams(s_submenuRect, s_subScrollY,
                                     s_subContentH, 1.0f);
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        if (Scrollbar::HitThumb(sbG, px, py)) {
            // Snap into [0, overflow] before snapshotting so the drag
            // math starts from a valid anchor.
            if (s_subScrollY < 0.0f)         s_subScrollY = 0.0f;
            if (s_subScrollY > sbG.overflow) s_subScrollY = sbG.overflow;
            Scrollbar::BeginDrag(s_sbDragSub, sbG, py, s_subScrollY);
            s_subScrollLastT = g_animTime;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        const int trackDir = Scrollbar::HitTrackPage(sbG, px, py);
        if (trackDir != 0) {
            const float step = Scrollbar::PageStep(sbG);
            s_subScrollY += (float)trackDir * step;
            s_subScrollY = std::clamp(s_subScrollY, 0.0f, sbG.overflow);
            s_subScrollLastT = g_animTime;
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }
    if (InMainPanel(px, py)) {
        const Scrollbar::Params sbP =
            MakePopupScrollbarParams(s_panelRect, s_scrollY,
                                     s_contentH, 1.0f);
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        if (Scrollbar::HitThumb(sbG, px, py)) {
            if (s_scrollY < 0.0f)         s_scrollY = 0.0f;
            if (s_scrollY > sbG.overflow) s_scrollY = sbG.overflow;
            Scrollbar::BeginDrag(s_sbDragMain, sbG, py, s_scrollY);
            s_scrollLastT = g_animTime;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        const int trackDir = Scrollbar::HitTrackPage(sbG, px, py);
        if (trackDir != 0) {
            const float step = Scrollbar::PageStep(sbG);
            s_scrollY += (float)trackDir * step;
            s_scrollY = std::clamp(s_scrollY, 0.0f, sbG.overflow);
            s_scrollLastT = g_animTime;
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
    }

    // Submenu first (z-order — submenu sits to the side, can intercept
    // its own clicks before they fall through to anything else).
    const int subHit = HitSubItem(px, py);
    if (subHit >= 0 && s_submenuParent < (int)s_items.size()) {
        const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
        if (subHit < (int)subItems.size() &&
            IsItemSelectable(subItems[(size_t)subHit]))
        {
            s_subFocusIdx   = subHit;
            s_subPressedIdx = subHit;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        // Click inside submenu but on a disabled/separator → swallow.
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    const int hit = HitMainItem(px, py);
    if (hit >= 0 && IsItemSelectable(s_items[(size_t)hit])) {
        s_focusIdx   = hit;
        s_pressedIdx = hit;
        // Click on submenu-parent → open submenu immediately (short-circuit
        // hover-arm). FireChoice is NOT called; submenu-parent rows commit
        // to "open" not "fire" on click.
        if (s_items[(size_t)hit].kind == PopupItemKind::Submenu) {
            OpenSubmenu(hit);
            s_subFocusIdx = FirstSelectable(s_items[(size_t)hit].submenu);
            s_pressedIdx  = -1;  // not arming a fire — just opened submenu
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Click on disabled/separator inside the main panel → swallow silently.
    if (InMainPanel(px, py)) {
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Click outside both panels → dismiss with cmd=0.
    Trace(L"[glazeline] popup: click-outside → dismiss\n");
    StartDismissTween(0);
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_Popup_OnLButtonUp(HWND hwnd, LPARAM lParam,
                               float /*winW*/, float /*winH*/) {
    if (!s_active) return false;
    if (NativePopup_Redirect(hwnd, WM_LBUTTONUP, lParam)) return true;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);

    // ─── Scrollbar drag terminator ──────────────────────────────────────
    // MUST run before the item-commit blocks below. An LBUP that ends a
    // thumb-drag would otherwise fall through and fire a stray no-op
    // commit on whatever item happens to be under the cursor when the
    // drag releases (the press-arm state is empty for drag-init clicks,
    // so the commit blocks are no-ops in practice, but consuming the
    // event keeps the semantics clean and prevents future regressions).
    if (s_sbDragSub.active) {
        Scrollbar::EndDrag(s_sbDragSub);
        s_subScrollLastT = g_animTime;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (s_sbDragMain.active) {
        Scrollbar::EndDrag(s_sbDragMain);
        s_scrollLastT = g_animTime;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Submenu commit.
    if (s_subPressedIdx >= 0) {
        const int armed = s_subPressedIdx;
        const int hit   = HitSubItem(px, py);
        s_subPressedIdx = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        if (s_submenuParent >= 0 && s_submenuParent < (int)s_items.size()) {
            const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
            if (hit == armed && hit >= 0 && hit < (int)subItems.size() &&
                IsItemSelectable(subItems[(size_t)hit]))
            {
                FireChoice(subItems[(size_t)hit].cmd);
            }
        }
        return true;
    }

    // Main commit.
    if (s_pressedIdx >= 0) {
        const int armed = s_pressedIdx;
        const int hit   = HitMainItem(px, py);
        s_pressedIdx    = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit == armed && hit >= 0 && hit < (int)s_items.size() &&
            IsItemSelectable(s_items[(size_t)hit]))
        {
            const PopupItem& it = s_items[(size_t)hit];
            if (it.kind == PopupItemKind::Action) FireChoice(it.cmd);
        }
        return true;
    }
    return true;  // swallow stray mouseups
}

bool Editor_Popup_OnMouseMove(HWND hwnd, LPARAM lParam,
                               float /*winW*/, float /*winH*/) {
    if (!s_active) return false;
    if (NativePopup_Redirect(hwnd, WM_MOUSEMOVE, lParam)) return true;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);

    // ─── Active scrollbar drag → update scrollY ─────────────────────────
    // Drag takes precedence over hover bookkeeping: while a drag is in
    // flight the item-hover state is meaningless and the cursor may
    // legitimately leave the panel rect entirely (SetCapture keeps the
    // mouse events flowing here).
    if (s_sbDragSub.active) {
        const Scrollbar::Params sbP =
            MakePopupScrollbarParams(s_submenuRect, s_subScrollY,
                                     s_subContentH, 1.0f);
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        const float nextY = Scrollbar::UpdateDrag(s_sbDragSub, py);
        s_subScrollY = std::clamp(nextY, 0.0f, sbG.overflow);
        s_subScrollLastT = g_animTime;
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (s_sbDragMain.active) {
        const Scrollbar::Params sbP =
            MakePopupScrollbarParams(s_panelRect, s_scrollY,
                                     s_contentH, 1.0f);
        const Scrollbar::Geometry sbG = Scrollbar::Compute(sbP);
        const float nextY = Scrollbar::UpdateDrag(s_sbDragMain, py);
        s_scrollY = std::clamp(nextY, 0.0f, sbG.overflow);
        s_scrollLastT = g_animTime;
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    // Hover updates feed both the hover-T fades AND the submenu-arm
    // timer (StepAnim consults s_hoverIdx every frame).
    const int subHit  = HitSubItem(px, py);
    const int mainHit = HitMainItem(px, py);

    if (subHit != s_subHoverIdx) {
        s_subHoverIdx = subHit;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (mainHit != s_hoverIdx) {
        const int prev = s_hoverIdx;
        s_hoverIdx = mainHit;
        InvalidateRect(hwnd, nullptr, FALSE);
        // Submenu close is now driven by the disarm dwell timer in
        // StepAnim (kPopupSubmenuDisarmSec). The immediate-close on
        // first MM tick over a non-parent row was too snappy for
        // diagonal traversal toward the submenu items.
        (void)prev;
    }

    // ─── Thumb hover for tint ───────────────────────────────────────────
    // Hover on the thumb wakes the scrollbar (bumps the fade timer) so a
    // user approaching the right edge of the panel sees the thumb before
    // trying to grab it. Track-only hover (track but not thumb) doesn't
    // currently wake — keeps the visual quiet until the user is on a
    // grabbable target.
    bool subHoverThumb = false;
    if (s_submenuParent >= 0 && s_submenuParent < (int)s_items.size()) {
        const Scrollbar::Params sbP =
            MakePopupScrollbarParams(s_submenuRect, s_subScrollY,
                                     s_subContentH, 1.0f);
        subHoverThumb = Scrollbar::HitThumb(Scrollbar::Compute(sbP), px, py);
    }
    if (subHoverThumb != s_sbHoverSub) {
        s_sbHoverSub = subHoverThumb;
        if (s_sbHoverSub) s_subScrollLastT = g_animTime;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    bool mainHoverThumb = false;
    {
        const Scrollbar::Params sbP =
            MakePopupScrollbarParams(s_panelRect, s_scrollY,
                                     s_contentH, 1.0f);
        mainHoverThumb = Scrollbar::HitThumb(Scrollbar::Compute(sbP), px, py);
    }
    if (mainHoverThumb != s_sbHoverMain) {
        s_sbHoverMain = mainHoverThumb;
        if (s_sbHoverMain) s_scrollLastT = g_animTime;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}

bool Editor_Popup_OnMouseWheel(HWND hwnd, WPARAM wParam, LPARAM lParam) {
    if (!s_active) return false;
    // wParam high word is the delta (signed). 120 units per notch.
    const short delta = (short)HIWORD(wParam);
    // Scroll target: whichever panel the cursor is over. lParam is in
    // SCREEN coords for WM_MOUSEWHEEL; convert to client.
    POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
    ScreenToClient(s_usingNativeWindow ? s_popupHwnd : hwnd, &pt);
    const float px = (float)pt.x;
    const float py = (float)pt.y;
    const float step = -((float)delta / 120.0f) * kPopupRowH * 1.5f;

    if (InSubmenuPanel(px, py)) {
        s_subScrollY = ClampScroll(s_subScrollY + step,
                                    s_subContentH, s_subViewportH);
        s_subScrollLastT = g_animTime;
    } else {
        s_scrollY = ClampScroll(s_scrollY + step, s_contentH, s_viewportH);
        s_scrollLastT = g_animTime;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

// ─── re-anchor helpers — see header for call-site contract ──────
void Editor_Popup_DismissImmediate() {
    if (!s_active) return;
    Trace(L"[glazeline] popup: DismissImmediate (re-anchor)\n");
    // U3d — cancel hook fires here. This is the SINGLE EXTERNAL CHOKE for every
    // DismissImmediate call site (audit-verified: main.cpp re-anchor, editor_input.cpp
    // modal-launch contexts, editor_popup.cpp popup-internal re-anchor /
    // drop-on-double-show + the popup HWND's WM_KILLFOCUS). Move-then-clear-then-call so
    // the callback can re-enter Editor_ShowPopup freely (the existing s_onChoice pattern's
    // reasoning applies).
    auto cancelCb = std::move(s_onCancel);
    s_onCancel = nullptr;
    s_onFocusChange = nullptr;  // U3d — popup torn down
    // Drop s_onChoice without invoking — DismissImmediate is a no-commit
    // teardown by design (existing behavior preserved).
    {
        auto discardChoice = std::move(s_onChoice);
        s_onChoice = nullptr;
        (void)discardChoice;
    }
    TearDownPopupState();
    if (cancelCb) {
        Trace(L"[glazeline] popup: DismissImmediate → invoking onCancel hook\n");
        cancelCb();
    }
}

bool Editor_Popup_HitTestsPanel(int px, int py) {
    if (!s_active) return false;
    return InMainPanel((float)px, (float)py) || InSubmenuPanel((float)px, (float)py);
}

// ─── Native popup window (runtime mode) ────────────────────────────────────
// Lazily-created top-level layered HWND so the right-click popup can float outside the
// ticker window's bounds in runtime mode. Editor mode keeps the in-window render path. main
// panel only (no submenu rendering in the native window yet).

static constexpr wchar_t kPopupWndClass[] = L"GlazelinePopupWindow";

static LRESULT CALLBACK NativePopup_WndProc(HWND hwnd, UINT msg,
                                            WPARAM wParam, LPARAM lParam);

static bool NativePopup_EnsureClass() {
    if (s_popupClassReg) return true;
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = NativePopup_WndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kPopupWndClass;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    s_popupClassReg = true;
    return true;
}

static bool NativePopup_EnsureHwnd(HWND owner) {
    // An owned window dies with its owner, so a popup made for the dock can't
    // be reused for the main window or for the next dock.
    if (s_popupHwnd && s_popupOwner == owner) return true;
    if (s_popupHwnd) DestroyWindow(s_popupHwnd);
    if (!NativePopup_EnsureClass()) return false;
    s_popupOwner = owner;
    s_popupHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kPopupWndClass, L"",
        WS_POPUP,
        0, 0, 100, 100,  // resized on each open
        owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    return s_popupHwnd != nullptr;
}

static void NativePopup_ReleaseRTAndBitmap() {
    // Release any popup-RT-bound asset bitmaps BEFORE dropping the RT
    // reference. ReleaseAssetBitmapsFor is idempotent and safe on an
    // empty map (no entries cached yet on first call). Mirrors the dock
    // peer-context teardown pattern; pair with the EnsureBitmap-side
    // population so cross-show recycling doesn't accumulate stale
    // device-bound bitmaps.
    ReleaseAssetBitmapsFor(s_popupCtx);
    // Per-context brush caches — same lifetime constraint. Empty today
    // (popup paint reaches no MakeGradBrush / GetCachedSolidBrush call
    // sites — DrawPanel + DrawFloatingPanelShadow + DrawEditorPanel
    // route through g_dynBrush only); pair-by-construction so any
    // future popup-side gradient/text-cache consumer gets cleanup
    // wired automatically.
    ReleaseBrushCachesFor(s_popupCtx);
    s_popupCtx.rtBase   = nullptr;
    s_popupCtx.rtHwnd   = nullptr;
    s_popupCtx.dynBrush = nullptr;
    if (s_popupBrush) { s_popupBrush->Release(); s_popupBrush = nullptr; }
    if (s_popupRT)    { s_popupRT->Release();    s_popupRT    = nullptr; }
    if (s_popupMemDC) { DeleteDC(s_popupMemDC);  s_popupMemDC = nullptr; }
    if (s_popupBitmap){ DeleteObject(s_popupBitmap); s_popupBitmap = nullptr; }
    s_popupBmpW = 0;
    s_popupBmpH = 0;
}

static bool NativePopup_EnsureBitmap(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (s_popupBmpW == w && s_popupBmpH == h && s_popupRT && s_popupBitmap) return true;
    NativePopup_ReleaseRTAndBitmap();
    if (!g_factory) return false;
    // 32bpp top-down ARGB DIB.
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screenDC = GetDC(nullptr);
    s_popupMemDC = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);
    if (!s_popupMemDC) return false;
    void* bits = nullptr;
    s_popupBitmap = CreateDIBSection(s_popupMemDC, &bi, DIB_RGB_COLORS,
                                      &bits, nullptr, 0);
    if (!s_popupBitmap) { NativePopup_ReleaseRTAndBitmap(); return false; }
    SelectObject(s_popupMemDC, s_popupBitmap);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(g_factory->CreateDCRenderTarget(&props, &s_popupRT))) {
        NativePopup_ReleaseRTAndBitmap();
        return false;
    }
    RECT bindRect = {0, 0, w, h};
    if (FAILED(s_popupRT->BindDC(s_popupMemDC, &bindRect))) {
        NativePopup_ReleaseRTAndBitmap();
        return false;
    }
    if (FAILED(s_popupRT->CreateSolidColorBrush(D2D1::ColorF(0, 0),
                                                 &s_popupBrush))) {
        NativePopup_ReleaseRTAndBitmap();
        return false;
    }
    s_popupBmpW = w;
    s_popupBmpH = h;
    // Populate the cross-device peer context. rtHwnd intentionally stays
    // nullptr — this is a DCRT, not an HwndRT, and the swap-site banner
    // documents the contract (no g_rtHwnd readers may execute inside the
    // popup paint scope).
    s_popupCtx.rtBase   = s_popupRT;
    s_popupCtx.rtHwnd   = nullptr;
    s_popupCtx.dynBrush = s_popupBrush;
    return true;
}

// Render the popup (panel + optional submenu) into the offscreen bitmap
// and blit via UpdateLayeredWindow. The native window dynamically resizes
// to fit the panel + submenu combined extents so the submenu renders
// inside the same layered window as the parent panel.
static void NativePopup_RenderToBitmap() {
    if (!s_popupHwnd || !s_popupRT || !s_popupBrush) return;

    // ── Compute combined window size: panel + optional submenu. ─────────
    int panelW = (int)(s_panelRect.right - s_panelRect.left);
    int panelH = (int)(s_panelRect.bottom - s_panelRect.top);
    int totalW = panelW;
    int totalH = panelH;
    const bool haveSubmenu = (s_submenuParent >= 0 &&
                              s_submenuParent < (int)s_items.size() &&
                              !s_items[(size_t)s_submenuParent].submenu.empty());
    if (haveSubmenu) {
        const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
        const float subWf = ComputePanelWidth(subItems);
        s_subContentH    = ComputeContentHeight(subItems);
        const int subW = (int)subWf;
        const int gap  = (int)kPopupSubmenuGapPx;
        const RECT work = NativePopup_WorkArea(s_popupScreenPos);
        const int margin = (int)kPopupScreenMargin;
        const int subH = std::min((int)s_subContentH, (int)(work.bottom - work.top) - 2 * margin);

        // Beside the parent row; shifted up to fit, and on the left side when
        // the right side would leave the monitor.
        const int rowTop = (int)(ItemLogicalTop(s_items, s_submenuParent) - s_scrollY);
        const int lowest = work.bottom - margin - subH - s_popupScreenPos.y;
        const int subTop = std::max(std::min(rowTop, lowest), (int)work.top + margin - (int)s_popupScreenPos.y);
        s_submenuFlipLeft = s_popupScreenPos.x + panelW + gap + subW > work.right - margin &&
                            s_popupScreenPos.x - gap - subW >= work.left + margin;

        // The window covers both panels; its origin moves when the submenu
        // extends above or to the left of the main panel.
        const float offX = s_submenuFlipLeft ? (float)(subW + gap) : 0.0f;
        const float offY = subTop < 0 ? (float)-subTop : 0.0f;
        s_panelRect = {offX, offY, offX + (float)panelW, offY + (float)panelH};
        const float subX = s_submenuFlipLeft ? 0.0f : (float)(panelW + gap);
        s_submenuRect = {subX, offY + (float)subTop, subX + (float)subW, offY + (float)(subTop + subH)};
        s_subViewportH = (float)subH;
        totalW = panelW + gap + subW;
        totalH = (int)std::max(s_panelRect.bottom, s_submenuRect.bottom);
    } else {
        s_panelRect = {0.0f, 0.0f, (float)panelW, (float)panelH};
    }
    const POINT winPos = {s_popupScreenPos.x - (LONG)s_panelRect.left,
                          s_popupScreenPos.y - (LONG)s_panelRect.top};

    // ── Resize bitmap if combined extents changed. ──────────────────────
    // UpdateLayeredWindow below moves and sizes the window itself.
    if (totalW != s_popupBmpW || totalH != s_popupBmpH) {
        if (!NativePopup_EnsureBitmap(totalW, totalH)) return;
    }

    // ── Swap globals so DrawPanel renders into the DC RT. ───────────────
    // SetActiveRenderContext repoints g_rt + g_rtHwnd + g_dynBrush + g_renderActive
    // simultaneously to s_popupCtx's members. Replaces a pre-3.8c1 manual two-pointer (g_rt
    // + g_dynBrush) save/restore that left g_renderActive pointing at &g_renderMain — which
    // made Render_LookupAssetBitmap return main-device-bound bitmaps for DrawBitmap calls
    // on s_popupRT (UB-adjacent cross-device use; today chevron-right.svg only). The
    // cross-device peer pattern is the intended fix per render_d2d.h.
    //
    // PINNED CONTRACT: g_rtHwnd IS nullptr INSIDE THIS SCOPE.
    //   s_popupCtx.rtHwnd is nullptr (DCRT, not HwndRT). Any future code
    //   added to DrawPanel's call chain that reads g_rtHwnd would
    //   dereference null. Audit before adding such a path — either use
    //   g_renderActive->rtBase (the active RT, base-typed) or carry an
    //   explicit HwndRT through the call. Cross-reference the
    //   RenderContext contract at render_d2d.h.
    //
    // Nesting: save g_renderActive (NOT g_renderMain — restoring to &g_renderMain would be
    // wrong if this paint were ever nested inside another peer's swap). Today popups never
    // paint inside another peer's scope; defensive correctness regardless.
    RenderContext* prev = g_renderActive;
    SetActiveRenderContext(s_popupCtx);
    s_popupRT->BeginDraw();
    s_popupRT->Clear(D2D1::ColorF(0, 0));
    const EditorTheme& th = *g_editorTheme;
    const float fade = Editor_EaseOutCubic(s_openT);
    DrawPanel(s_panelRect, s_items, s_scrollY, s_contentH,
              s_hoverIdx, s_focusIdx, s_pressedIdx,
              s_submenuParent,
              s_itemHoverT.data(), s_itemPressT.data(),
              s_itemRects.data(), s_scrollLastT,
              s_sbHoverMain, s_sbDragMain.active,
              th, fade);
    if (haveSubmenu) {
        const auto& subItems = s_items[(size_t)s_submenuParent].submenu;
        const float subFade = Editor_EaseOutCubic(s_submenuOpenT);
        DrawFloatingPanelShadow(s_submenuRect, kPopupCornerRadius, subFade);
        DrawPanel(s_submenuRect, subItems, s_subScrollY, s_subContentH,
                  s_subHoverIdx, s_subFocusIdx, s_subPressedIdx,
                  -1,
                  s_subItemHoverT.data(), s_subItemPressT.data(),
                  s_subItemRects.data(), s_subScrollLastT,
                  s_sbHoverSub, s_sbDragSub.active,
                  th, subFade);
    }
    HRESULT hr = s_popupRT->EndDraw();
    SetActiveRenderContext(*prev);
    if (FAILED(hr)) return;

    // ── Blit DIB to screen via UpdateLayeredWindow. ─────────────────────
    POINT srcPos = {0, 0};
    SIZE  size   = {s_popupBmpW, s_popupBmpH};
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    HDC screenDC = GetDC(nullptr);
    POINT dstPos = winPos;
    UpdateLayeredWindow(s_popupHwnd, screenDC, &dstPos, &size,
                        s_popupMemDC, &srcPos, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screenDC);
}

static void NativePopup_Hide() {
    s_usingNativeWindow = false;
    if (s_popupHwnd) {
        ShowWindow(s_popupHwnd, SW_HIDE);
    }
}

// Work area of the monitor the popup opens on.
static RECT NativePopup_WorkArea(POINT at) {
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcWork;
}

// Mouse messages that reach the window behind the popup (the OS can hand
// capture back between clicks) are re-sent in the popup's own coordinates.
static bool NativePopup_Redirect(HWND from, UINT msg, LPARAM lParam) {
    if (!s_usingNativeWindow || !s_popupHwnd || from == s_popupHwnd) return false;
    POINT pt = {(int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam)};
    MapWindowPoints(from, s_popupHwnd, &pt, 1);
    SendMessageW(s_popupHwnd, msg, 0, MAKELPARAM(pt.x, pt.y));
    return true;
}

// Open the native popup window at a SCREEN-coord anchor point, sized to fit
// the popup panel. Returns true on success; false ⇒ caller should fall back
// to the in-window popup path.
static bool NativePopup_Open(HWND owner, POINT screenAnchor) {
    if (!NativePopup_EnsureHwnd(owner)) return false;
    const float panelW = ComputePanelWidth(s_items);
    s_contentH = ComputeContentHeight(s_items);
    const RECT work = NativePopup_WorkArea(screenAnchor);
    const int monW = work.right - work.left;
    const int monH = work.bottom - work.top;
    const int wPx = (int)panelW;
    int hPx = (int)s_contentH;
    if (hPx > monH - 16) hPx = monH - 16;
    s_viewportH = (float)hPx;
    int xPx = screenAnchor.x;
    int yPx = screenAnchor.y;
    // Prefer below cursor; flip above if it would overflow the work area.
    if (yPx + hPx > work.bottom - 8) {
        // Try flipping above.
        const int aboveTop = yPx - hPx;
        if (aboveTop >= work.top + 8) {
            yPx = aboveTop;
        } else {
            // Clamp to work area; scroll inside.
            yPx = work.bottom - 8 - hPx;
            if (yPx < work.top + 8) yPx = work.top + 8;
        }
    }
    if (xPx + wPx > work.right - 8)  xPx = work.right - 8 - wPx;
    if (xPx < work.left + 8)         xPx = work.left + 8;
    s_popupScreenPos = {xPx, yPx};
    // Panel renders at (0,0) in window-local coords; item rects + hit-test
    // inherit this frame.
    s_panelRect = {0.0f, 0.0f, (float)wPx, (float)hPx};
    s_panelFlipUp = false;
    if (!NativePopup_EnsureBitmap(wPx, hPx)) return false;
    SetWindowPos(s_popupHwnd, HWND_TOPMOST, xPx, yPx, wPx, hPx,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    s_usingNativeWindow = true;
    // Mouse capture so clicks outside the popup come to our WndProc and
    // can be treated as dismiss events (coords land outside (0,0,w,h)).
    SetCapture(s_popupHwnd);
    NativePopup_RenderToBitmap();
    return true;
}

static LRESULT CALLBACK NativePopup_WndProc(HWND hwnd, UINT msg,
                                            WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_LBUTTONDOWN: {
            // SetCapture routes outside-the-popup clicks to us with coords
            // outside the window's client area — treat those as dismiss.
            const int x = (int)(short)LOWORD(lParam);
            const int y = (int)(short)HIWORD(lParam);
            if (x < 0 || x >= s_popupBmpW || y < 0 || y >= s_popupBmpH) {
                Editor_Popup_DismissImmediate();
                return 0;
            }
            Editor_Popup_OnLButtonDown(hwnd, lParam,
                                       (float)s_popupBmpW,
                                       (float)s_popupBmpH);
            return 0;
        }
        case WM_RBUTTONDOWN: {
            // Right-click outside dismisses; inside is a no-op (matches OS).
            const int x = (int)(short)LOWORD(lParam);
            const int y = (int)(short)HIWORD(lParam);
            if (x < 0 || x >= s_popupBmpW || y < 0 || y >= s_popupBmpH) {
                Editor_Popup_DismissImmediate();
            }
            return 0;
        }
        case WM_LBUTTONUP:
            if (GetCapture() == hwnd) ReleaseCapture();
            Editor_Popup_OnLButtonUp(hwnd, lParam,
                                     (float)s_popupBmpW,
                                     (float)s_popupBmpH);
            // Keep receiving outside clicks if the menu is still up (a click on
            // a disabled row or the end of a scrollbar drag).
            if (s_active && !s_closing && s_usingNativeWindow) SetCapture(hwnd);
            return 0;
        case WM_MOUSEMOVE:
            Editor_Popup_OnMouseMove(hwnd, lParam,
                                     (float)s_popupBmpW,
                                     (float)s_popupBmpH);
            return 0;
        case WM_MOUSEWHEEL: {
            Editor_Popup_OnMouseWheel(hwnd, wParam, lParam);   // lParam stays in screen coords
            return 0;
        }
        case WM_NCDESTROY:
            s_popupHwnd  = nullptr;
            s_popupOwner = nullptr;
            s_usingNativeWindow = false;
            break;
        case WM_KILLFOCUS:
            // Lost activation — dismiss to match OS context-menu behavior.
            Editor_Popup_DismissImmediate();
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
