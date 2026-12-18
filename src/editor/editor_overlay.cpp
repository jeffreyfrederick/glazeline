// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor overlay implementation.
//
// the FIRST behavioral .cpp extraction. RenderLayoutDebugOverlay previously lived inside
// main.cpp (~565 lines). It moves here verbatim — same statements, same constants, same
// draw order — so the slice is byte-identical across all 10 profile dumps and
// screenshot-identical for the runtime and editor render paths.
//
// Architectural intent:
//   • Overlay-only visualization layer — consumes the compiled scene, never mutates it. The
//     single side-output is g_lastBannerBottomY, used by the chrome banner-dodge math.
//   • Reads viewport transforms; does not own them.
//   • Reuses main.cpp's DrawEditorPanel / DrawLabelChip / LayoutTypeStr /
//     LayoutErrorFixHint / ExtractErrorZoneId until the chrome cluster moves; declared in
//     editor_overlay.h with external linkage.
//
// Nothing else moves in this slice. No signature changes, no inlining tweaks, no header
// reshuffles beyond the externs already itemised in editor_overlay.h.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>     // brings the DrawText → DrawTextW macro that ID2D1RenderTarget calls go through
#include <algorithm>
#include <cwchar>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>

#include "editor_overlay.h"
#include "editor_chrome.h"    // DrawEditorPanel, DrawLabelChip
#include "editor_shell.h"     // EditorMode, g_editorMode
#include "editor_theme.h"     // EditorTheme (g_editorTheme dereference)
#include "editor_viewport.h"  // g_rt, g_windowHeight (only g_rt is touched here)
#include "editor_input.h"     // Editor_HoverTraceEnabled / Editor_HoverTrace — per-frame tab-rect emit so the smoke harness can locate container tabs by debugRects idx
#include "../render/render_brushes.h"  // MakeAlphaRampBrush — tab gradient

namespace {
// Where a container's guides may draw: its inner rect cut at the inner edge of every
// container above it (the root's inner edge is the band between the brand and clock). The
// guides never lie over a widget or past the part of the container that shows.
D2D1_RECT_F GuideClip(const DisplayProfile& p, int idx)
{
    const LayoutDebugRect& d = p.debugRects[(size_t)idx];
    D2D1_RECT_F r = {d.innerX, d.innerY, d.innerX + d.innerW, d.innerY + d.innerH};
    const int n = (int)p.debugRects.size();
    int steps = 0;
    for (int j = d.parentIdx; j >= 0 && j < n && steps < n; j = p.debugRects[(size_t)j].parentIdx, ++steps) {
        const LayoutDebugRect& c = p.debugRects[(size_t)j];
        r.left   = std::max(r.left,   c.innerX);
        r.top    = std::max(r.top,    c.innerY);
        r.right  = std::min(r.right,  c.innerX + c.innerW);
        r.bottom = std::min(r.bottom, c.innerY + c.innerH);
    }
    return r;
}

// Fill r cut to clip; nothing when they do not meet.
void FillClipped(D2D1_RECT_F r, const D2D1_RECT_F& clip, ID2D1Brush* brush)
{
    r.left   = std::max(r.left,   clip.left);
    r.top    = std::max(r.top,    clip.top);
    r.right  = std::min(r.right,  clip.right);
    r.bottom = std::min(r.bottom, clip.bottom);
    if (r.right > r.left && r.bottom > r.top) g_rt->FillRectangle(r, brush);
}
}  // namespace

// grid cell guide separators, decoupled from the depth-tinted container outline pass so the
// editor can show layout grid structure without the rest of the overlay's visual noise.
// Verbatim lift of the block previously embedded in RenderLayoutDebugOverlay's container
// loop — same kGridLineCol (th.gridGuide), same innerW/innerH/gap math, same FillRectangle
// calls. Single sibling function so the caller controls the z-order independently.
void RenderEditorGridGuides(const DisplayProfile& p, float winW, float winH)
{
    (void)winW; (void)winH;
    if (!g_rt || !g_dynBrush) return;
    if (p.debugRects.empty()) return;

    const D2D1_COLOR_F& kGridLineCol = g_editorTheme->gridGuide;

    for (int gi = 0; gi < (int)p.debugRects.size(); ++gi) {
        const auto& d = p.debugRects[(size_t)gi];
        if (!d.isContainer) continue;
        if (d.type != LayoutType::Grid) continue;
        if (d.columns <= 0 || d.rows <= 0) continue;
        const D2D1_RECT_F clip = GuideClip(p, gi);

        g_dynBrush->SetColor(kGridLineCol);
        // columnGap drives vertical separators (X axis); rowGap drives horizontal
        // separators (Y axis).
        const float columnGap = (float)d.columnGap;
        const float rowGap    = (float)d.rowGap;
        const float colW = (d.innerW - (d.columns - 1) * columnGap) / (float)d.columns;
        const float rowH = (d.innerH - (d.rows    - 1) * rowGap)    / (float)d.rows;
        // Cell separators: the gap itself is the marker. A grid with no gap shows none: a
        // line there would lie over a cell's content.
        for (int c = 1; c < d.columns && columnGap > 0.0f; ++c) {
            float x0 = d.innerX + c * colW + (c - 1) * columnGap;
            float x1 = x0 + columnGap;
            FillClipped({x0, d.innerY, x1, d.innerY + d.innerH}, clip, g_dynBrush);
        }
        for (int r = 1; r < d.rows && rowGap > 0.0f; ++r) {
            float y0 = d.innerY + r * rowH + (r - 1) * rowGap;
            float y1 = y0 + rowGap;
            FillClipped({d.innerX, y0, d.innerX + d.innerW, y1}, clip, g_dynBrush);
        }
    }
}

// sibling-gap separators. Sibling visual layer to the Grid pass above; each toggles
// independently in the toolbar (Overlay / Grid / Gaps are three orthogonal layers after
// this slice). Walks p.debugRects; for every Row or Column container with ≥2 direct
// children, fills the actual on-canvas gap rectangle between adjacent siblings (in
// main-axis order) using the same th.gridGuide color the Grid pass uses.
//
// Why the gap is computed from the children's rendered outerX/Y instead of the container's
// d.rowGap/d.columnGap fields: the fields are the AUTHORED gap, but a child can be inflated
// or clamped during compile — using the rendered geometry makes the visualization match
// what the user actually sees, which is the only invariant Gaps is trying to surface. For
// Row, sort by outerX and fill {prev.right .. curr.left} × full innerY band; for Column,
// sort by outerY and fill innerX band × {prev.bottom .. curr.top}. A pair with no gap shows
// nothing (as the Grid pass does): a marker would lie over a zone's content. Every fill is
// cut to the part of the container that shows (GuideClip).
//
// Grid containers are explicitly SKIPPED so the two passes stay semantically orthogonal —
// Grid says "cell structure," Gaps says "sibling separation." Same color makes a
// hypothetical double-draw harmless, but the explicit skip keeps the intent obvious and
// avoids redundant FillRectangle work when both pills are on. Nested containers are
// structurally isolated by the parentIdx == idx filter — each container in the walk only
// emits separators between its OWN direct children, never grandchildren.
void RenderEditorGapGuides(const DisplayProfile& p, float winW, float winH)
{
    (void)winW; (void)winH;
    if (!g_rt || !g_dynBrush) return;
    if (p.debugRects.empty()) return;

    const D2D1_COLOR_F& kGapLineCol = g_editorTheme->gridGuide;
    g_dynBrush->SetColor(kGapLineCol);

    const int n = (int)p.debugRects.size();
    std::vector<int> kids;  // reused per container; tiny (children of one node)
    for (int i = 0; i < n; ++i) {
        const auto& d = p.debugRects[(size_t)i];
        if (!d.isContainer) continue;
        // S pass owns Grid; keep the two semantic layers orthogonal.
        if (d.type != LayoutType::Row && d.type != LayoutType::Column) continue;

        kids.clear();
        for (int j = i + 1; j < n; ++j) {
            if (p.debugRects[(size_t)j].parentIdx == i) kids.push_back(j);
        }
        if (kids.size() < 2) continue;  // nothing to separate
        const D2D1_RECT_F clip = GuideClip(p, i);

        if (d.type == LayoutType::Row) {
            std::sort(kids.begin(), kids.end(), [&](int a, int b) {
                return p.debugRects[(size_t)a].outerX <
                       p.debugRects[(size_t)b].outerX;
            });
            for (size_t k = 1; k < kids.size(); ++k) {
                const auto& prev = p.debugRects[(size_t)kids[k - 1]];
                const auto& curr = p.debugRects[(size_t)kids[k]];
                float x0 = prev.outerX + prev.outerW;
                float x1 = curr.outerX;
                if (x1 <= x0) continue;  // no gap: nothing to show (a marker would cover a zone)
                FillClipped({x0, d.innerY, x1, d.innerY + d.innerH}, clip, g_dynBrush);
            }
        } else {  // Column
            std::sort(kids.begin(), kids.end(), [&](int a, int b) {
                return p.debugRects[(size_t)a].outerY <
                       p.debugRects[(size_t)b].outerY;
            });
            for (size_t k = 1; k < kids.size(); ++k) {
                const auto& prev = p.debugRects[(size_t)kids[k - 1]];
                const auto& curr = p.debugRects[(size_t)kids[k]];
                float y0 = prev.outerY + prev.outerH;
                float y1 = curr.outerY;
                if (y1 <= y0) continue;  // no gap: nothing to show (a marker would cover a zone)
                FillClipped({d.innerX, y0, d.innerX + d.innerW, y1}, clip, g_dynBrush);
            }
        }
    }
}

// ─── unified rect-identification tabs ────────────────
//
// Figma-style frame-badge tabs at the top-right inside each container and leaf rect.
// Replaces the deleted top-left "{zoneId} (c=,r=)" / "{type} d=N" label pass; see
// editor_overlay.h doc-block for the visual + semantic contract. This block keeps the
// format / geometry / gradient / stacking math self-contained — no new globals, no
// scene_types changes, no per-frame allocations beyond the IDWriteTextLayouts (which are
// Released at the end of each tab).
//
// Toggle gating: tabs draw only with Overlay on (phase 2b; the selection tag now names the
// selection, so Grid alone shows just its cell lines). The gate lives at the call site in
// main.cpp Render(); this function assumes it has passed.
//
// Z-order: called AFTER RenderEditorChrome (selection halo / brackets / resize handles) so
// tabs sit visually on top — matches Figma's "metadata-overlay sits on top" mental model.
// Geometry is chosen so the tab does not OVERLAP the NE handle or TR selection bracket on a
// selected rect (6-px inset → 2-px clearance from NE handle interior).
//
// audit §1 / §2 / §3 / §5 / §7 are the source of every magic number and branch below; the
// doc-block deliberately stays terse to avoid duplicating the audit (which lives in the
// slice authoring conversation, not in tree).

namespace {

// Geometry constants.
constexpr float kTabInsetPx        = 6.0f;     // distance from rect's top-right corner inward
constexpr float kTabHeightPx       = 18.0f;    // includes 11pt text + 3.5px vertical padding
constexpr float kTabPadXPx         = 5.0f;     // horizontal padding inside the tab
constexpr float kTabCornerRadiusPx = 3.0f;     // 4-corner uniform round (audit deferred 2-corner geometry-sink)
constexpr float kTabMaxWidthPx     = 300.0f;   // hard cap; per-rect budget below this when zone is narrow
constexpr float kTabStackGapPx     = 2.0f;     // vertical gap between stacked nested tabs
constexpr float kTabTextOffsetY    = 2.0f;     // bold/regular runs y-anchor inside the tab
// root container's tab anchors ABOVE the layout's outer rect. kTabRootGap is the vertical
// gap between rect's top edge and tab's bottom edge. kTabHeightPx + kTabRootGap = 22 px —
// fits within the editor viewport's 24-px stage pad (see editor_viewport.h
// kEditorStagePadPx).
constexpr float kTabRootGap        = 4.0f;
static_assert(kEditorStagePadPx >= kTabHeightPx + kTabRootGap,
    "Stage pad must accommodate root tab. Adjust kTabRootGap or stage pad if either changes.");
// hide threshold for the new per-rect width budget.
constexpr float kTabHideMinOuterWPx = 32.0f;

// Container tab hit-test storage. Per-frame vector of (canvas-space rect, debugRects index)
// for EVERY container's tab — root and nested. Populated by RenderEditorRectTabs in the
// container branches via DrawTab_'s outRect param; cleared at function entry so frames
// without container tabs (manual-coord profiles, editor-off, empty debugRects) leave the
// accessor reporting "no tab hits."
//
// Originally only the root container tab was exposed because nested containers were
// unreachable via mouse and the keyboard cycling (']'/'[') was the only path to select
// them. extends the storage to all containers so clicking ANY container's tab selects it —
// the nested-container reachability fix. Leaves still don't participate (their body-click
// already selects them via the depth race in FindDeepestRectAt).
//
// Coordinate space is CANVAS (the same space d.outerX/Y/W/H live in); the LBDOWN handler
// converts the client-space mouse point via Editor_ViewToCanvas before comparing.
// Single-threaded render path, no synchronization — render frame completes before next
// LBDOWN fires (Win32 message loop is serial).
struct EditorTabHit { D2D1_RECT_F rect; int debugIdx; };
static std::vector<EditorTabHit> s_editorTabHits;

// Build the authored-size string for a LayoutChild. Empty when the child
// has no main-axis size (Grid leaf placed in a uniform cell). Cross-axis
// (width / height) is appended when present — matches the audit §2 matrix.
std::wstring BuildAuthoredSizeStr_(const LayoutChild* lc, LayoutType parentType)
{
    if (!lc) return {};
    wchar_t buf[64] = {0};
    int written = 0;
    if (MainIsFixed(*lc, parentType)) {
        written = swprintf_s(buf, L"size=%g", (double)MainSize(*lc, parentType).value);
    } else if (MainIsFill(*lc, parentType)) {
        written = swprintf_s(buf, L"flex=%g", (double)MainSize(*lc, parentType).value);
    }
    std::wstring out = (written > 0) ? std::wstring(buf) : std::wstring();
    if (CrossWidthFixed(*lc, parentType)) {
        wchar_t add[32];
        _snwprintf_s(add, _TRUNCATE, L"%lsw=%g", out.empty() ? L"" : L", ", (double)lc->w.value);
        out += add;
    }
    if (CrossHeightFixed(*lc, parentType)) {
        wchar_t add[32];
        _snwprintf_s(add, _TRUNCATE, L"%lsh=%g", out.empty() ? L"" : L", ", (double)lc->h.value);
        out += add;
    }
    return out;
}

// Synthesize a name for a nested container: "{TypeStr}{N}" where N is the
// 0-based index of this container among its container siblings under the
// same parent. Walks p.debugRects once per caller — caller is responsible
// for invoking only on entries with parentIdx >= 0 and isContainer == true.
std::wstring SynthNestedContainerName_(const DisplayProfile& p, int idx)
{
    const auto& self = p.debugRects[(size_t)idx];
    int sibContainerOrdinal = 0;
    for (int j = 0; j < idx; ++j) {
        const auto& d = p.debugRects[(size_t)j];
        if (d.parentIdx == self.parentIdx && d.isContainer) ++sibContainerOrdinal;
    }
    const wchar_t* typeStr =
        self.type == LayoutType::Row    ? L"Row"    :
        self.type == LayoutType::Column ? L"Column" :
        self.type == LayoutType::Grid   ? L"Grid"   :
                                          L"Node";
    wchar_t buf[32];
    _snwprintf_s(buf, _TRUNCATE, L"%ls%d", typeStr, sibContainerOrdinal);
    return std::wstring(buf);
}

// Draw a single tab at (tabRight, tabTop) anchored at its top-RIGHT edge, extending
// leftward to fit `boldName` + best-fitting meta tail within `contentBudget` pixels of
// content width (i.e. excluding the 2× horizontal padding).
//   • bold name + `metaFull`. If it fits, draw both.
//   • bold name + `metaShort` (caller drops the parenthesized authored-size + dimensions
//     block).
//   • bold name truncated with `…` ellipsis + `metaShort` retained, when at least
//     kMinNameBudget px remain for the name.
//   • bold name truncated + ellipsis, `metaShort` dropped.
// Truncation uses IDWriteTextLayout::HitTestPoint to char-fit the name into the remaining
// budget (canonical DirectWrite measure-and-adjust). Releases every IDWriteTextLayout it
// creates.
void DrawTab_(float tabRight, float tabTop,
              float contentBudget,
              const std::wstring& boldName,
              const std::wstring& metaFull,
              const std::wstring& metaShort,
              bool isContainer = false,
              D2D1_RECT_F* outRect = nullptr)
{
    if (!g_dw || !g_rt || !g_dynBrush || !g_fmtDebug) return;
    if (contentBudget <= 0.0f) return;

    // Build the bold-portion layout (a separate IDWriteTextLayout per the
    // audit's option (iii) — simpler than SetDrawingEffect plumbing).
    IDWriteTextLayout* boldLayout = nullptr;
    g_dw->CreateTextLayout(boldName.c_str(), (UINT32)boldName.size(),
                            g_fmtDebug, kTabMaxWidthPx, kTabHeightPx,
                            &boldLayout);
    if (!boldLayout) return;
    DWRITE_TEXT_RANGE allRange = { 0, (UINT32)boldName.size() };
    boldLayout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, allRange);
    DWRITE_TEXT_METRICS boldM = {};
    boldLayout->GetMetrics(&boldM);
    float boldW = boldM.widthIncludingTrailingWhitespace;

    // try full meta. Build & measure.
    IDWriteTextLayout* metaLayout = nullptr;
    float metaW = 0.0f;
    auto buildMeta = [&](const std::wstring& s) {
        if (metaLayout) { metaLayout->Release(); metaLayout = nullptr; }
        metaW = 0.0f;
        if (s.empty()) return;
        g_dw->CreateTextLayout(s.c_str(), (UINT32)s.size(),
                                g_fmtDebug, kTabMaxWidthPx, kTabHeightPx,
                                &metaLayout);
        if (metaLayout) {
            DWRITE_TEXT_METRICS m = {};
            metaLayout->GetMetrics(&m);
            metaW = m.widthIncludingTrailingWhitespace;
        }
    };
    buildMeta(metaFull);

    bool fits = (boldW + metaW <= contentBudget);
    if (!fits) {
        // drop the parenthesized block, keep the role marker.
        buildMeta(metaShort);
        fits = (boldW + metaW <= contentBudget);
    }
    if (!fits) {
        // truncate the bold name with an ellipsis. Measure the ellipsis once at bold weight
        // so the char-fit budget accounts for its tail width.
        const wchar_t kEllipsis[2] = { L'…', L'\0' };
        float ellipW = 0.0f;
        {
            IDWriteTextLayout* el = nullptr;
            g_dw->CreateTextLayout(kEllipsis, 1, g_fmtDebug,
                                    kTabMaxWidthPx, kTabHeightPx, &el);
            if (el) {
                DWRITE_TEXT_RANGE er = { 0, 1 };
                el->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, er);
                DWRITE_TEXT_METRICS em = {};
                el->GetMetrics(&em);
                ellipW = em.widthIncludingTrailingWhitespace;
                el->Release();
            }
        }

        // (keep metaShort) vs (drop it). 3a only if a meaningful slice of name budget
        // remains after metaW + ellipW.
        constexpr float kMinNameBudget = 18.0f;  // ~2-3 chars + ellipsis
        float nameBudget;
        if (metaLayout && (contentBudget - metaW - ellipW) >= kMinNameBudget) {
            nameBudget = contentBudget - metaW - ellipW;
        } else {
            buildMeta(L"");
            nameBudget = contentBudget - ellipW;
        }
        if (nameBudget < 0.0f) nameBudget = 0.0f;

        // Char-fit via HitTestPoint on the FULL boldLayout (still measured
        // at full text). textPosition is the index whose left edge is at
        // pointX — we use it directly as the keep-count, producing
        // `boldName[0..fitIdx)` + "…".
        UINT32 fitIdx = 0;
        if (nameBudget > 0.0f) {
            BOOL trailing = FALSE, inside = FALSE;
            DWRITE_HIT_TEST_METRICS htm = {};
            HRESULT hr = boldLayout->HitTestPoint(
                nameBudget, kTabHeightPx * 0.5f,
                &trailing, &inside, &htm);
            if (SUCCEEDED(hr)) fitIdx = htm.textPosition;
        }
        if (fitIdx > (UINT32)boldName.size()) fitIdx = (UINT32)boldName.size();

        std::wstring trunc;
        if (fitIdx > 0) trunc.assign(boldName, 0, (size_t)fitIdx);
        trunc += kEllipsis[0];

        // Rebuild boldLayout with the truncated string at bold weight.
        boldLayout->Release();
        boldLayout = nullptr;
        g_dw->CreateTextLayout(trunc.c_str(), (UINT32)trunc.size(),
                                g_fmtDebug, kTabMaxWidthPx, kTabHeightPx,
                                &boldLayout);
        if (!boldLayout) {
            if (metaLayout) metaLayout->Release();
            return;
        }
        DWRITE_TEXT_RANGE r2 = { 0, (UINT32)trunc.size() };
        boldLayout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, r2);
        DWRITE_TEXT_METRICS bm = {};
        boldLayout->GetMetrics(&bm);
        boldW = bm.widthIncludingTrailingWhitespace;
    }

    // Combined width (capped by contentBudget — over-budget falls back to
    // DirectWrite's own clipping inside the layout's maxWidth).
    float contentW = boldW + metaW;
    if (contentW > contentBudget) contentW = contentBudget;
    const float tabW = contentW + 2.0f * kTabPadXPx;

    // Tab is right-anchored: caller passed tabRight as the RIGHT edge target.
    // Compute the actual rectangle by extending leftward.
    const D2D1_RECT_F tabR = { tabRight - tabW, tabTop, tabRight, tabTop + kTabHeightPx };

    // Gradient background. MakeAlphaRampBrush caches by (p0, p1, c0, c1);
    // identical tab heights across the frame collapse to one brush.
    const EditorTheme& th = *g_editorTheme;
    const D2D1_COLOR_F& gradStart = isContainer
        ? th.tabContainerGradientStart : th.tabGradientStart;
    const D2D1_COLOR_F& gradEnd   = isContainer
        ? th.tabContainerGradientEnd   : th.tabGradientEnd;
    ID2D1LinearGradientBrush* bg = MakeAlphaRampBrush(
        D2D1::Point2F(tabR.left, tabR.top),
        D2D1::Point2F(tabR.left, tabR.bottom),
        gradStart, gradEnd);
    if (bg) {
        D2D1_ROUNDED_RECT rr = { tabR, kTabCornerRadiusPx, kTabCornerRadiusPx };
        g_rt->FillRoundedRectangle(rr, bg);
        bg->Release();
    }

    // Text runs. Bold first, then regular tail at bold's trailing edge.
    const D2D1_COLOR_F& nameCol = isContainer
        ? th.tabContainerNameText : th.tabNameText;
    const D2D1_COLOR_F& metaCol = isContainer
        ? th.tabContainerMetaText : th.tabMetaText;
    g_dynBrush->SetColor(nameCol);
    g_rt->DrawTextLayout({tabR.left + kTabPadXPx, tabR.top + kTabTextOffsetY},
                          boldLayout, g_dynBrush);
    if (metaLayout) {
        g_dynBrush->SetColor(metaCol);
        g_rt->DrawTextLayout({tabR.left + kTabPadXPx + boldW,
                              tabR.top + kTabTextOffsetY},
                              metaLayout, g_dynBrush);
        metaLayout->Release();
    }
    boldLayout->Release();

    // hand the rendered tab rect back to the caller when they asked for it. Used by
    // RenderEditorRectTabs to publish the root container tab's geometry so
    // Editor_OnLButtonDown can hit-test it. Default nullptr keeps leaf/nested/manualRoot
    // calls unchanged.
    if (outRect) *outRect = tabR;
}

}  // namespace

void RenderEditorRectTabs(const DisplayProfile& p, float winW, float winH)
{
    (void)winH;
    // Reset container tab hit storage at function entry. Frames that
    // don't render container tabs (manual-coord profile, empty
    // debugRects, init guards below) leave the storage empty and
    // Editor_TryGetTabHit reports "no tab hits."
    s_editorTabHits.clear();
    if (!g_rt || !g_dynBrush || !g_dw || !g_fmtDebug) return;
    if (!g_editorTheme) return;

    // Degenerate "no profile_layout" tab — one phantom "Manual" root tab anchored ABOVE the
    // canvas's top edge. Fires when a profile carries LayoutType::Unset, which
    // post-Phase-31.6 means parse failure of the profile_layout block (the legacy
    // implicit-absolute wrap was retired with kAuthoredCanvasW). Per-leaf tabs use the
    // normal leaf branch below. The 24-px stage pad (editor_viewport.h kEditorStagePadPx)
    // gives this tab 24 px of clearance above canvas y=0; tab height 18 + gap 4 = 22 px
    // fits with 2 px to spare.
    const bool manualRoot = (p.layout.type == LayoutType::Unset);
    if (manualRoot) {
        wchar_t metaBuf[128];
        _snwprintf_s(metaBuf, _TRUNCATE, L" [Parent] (%ls)", p.name.c_str());
        const float tabMaxW = std::min(winW - 2.0f * kTabInsetPx, kTabMaxWidthPx);
        const float contentBudget = tabMaxW - 2.0f * kTabPadXPx;
        DrawTab_(winW, -kTabRootGap - kTabHeightPx,
                  contentBudget, L"Manual",
                  g_developerView ? std::wstring(metaBuf) : std::wstring(),
                  g_developerView ? std::wstring(L" [Parent]") : std::wstring(),
                  /*isContainer=*/true);
    }

    if (p.debugRects.empty()) return;

    // Precompute per-rect tab y-offset (conditional vertical stacking per audit §5 option
    // (a)): when a rect shares its parent's top edge AND both tabs' x-ranges would overlap,
    // the child's tab drops by one row. Simple O(N) walk because parentIdx already chains
    // to root; we just count "top-shared ancestors" per rect.
    //
    // Es two issues in the original predicate:
    //   • x-overlap was a STRICT right-edge equality (|ourR-pR| ≤ 1 px) — missed real
    //     visual collisions when tabs anchor to different right edges but tab x-bands still
    //     interleave. Replaced with a conservative tab-x-band-overlap using kTabMaxWidthPx
    //     as an upper bound (pessimistic; never misses an actual overlap).
    //   • Root container's tab now anchors OUTSIDE its rect (above), so it does not occupy
    //     interior tab x-band space. Children sharing the root's top edge no longer need to
    //     stack against it — skip the root container when walking ancestors.
    const int n = (int)p.debugRects.size();
    std::vector<int> stackRow(n, 0);
    constexpr float kTopEpsilon = 1.0f;  // px tolerance for "shares top edge"
    for (int i = 0; i < n; ++i) {
        const auto& d = p.debugRects[(size_t)i];
        int parent = d.parentIdx;
        int row = 0;
        while (parent >= 0 && parent < n) {
            const auto& pd = p.debugRects[(size_t)parent];
            const bool isRootAnchor = (pd.parentIdx < 0 && pd.isContainer);
            if (!isRootAnchor) {
                const bool topShared =
                    fabsf(pd.outerY - d.outerY) <= kTopEpsilon;
                // Tab x-band overlap (pessimistic): each tab anchors at
                // its rect's right edge minus kTabInsetPx and extends LEFT
                // by up to kTabMaxWidthPx. Use the upper bound for both
                // bands — over-stacks where actual tab widths are short,
                // but never misses a real overlap.
                const float ourRight    = d.outerX  + d.outerW  - kTabInsetPx;
                const float parentRight = pd.outerX + pd.outerW - kTabInsetPx;
                const float ourLeft     = ourRight    - kTabMaxWidthPx;
                const float parentLeft  = parentRight - kTabMaxWidthPx;
                const bool xOverlap =
                    !(ourLeft >= parentRight || ourRight <= parentLeft);
                if (topShared && xOverlap) ++row;
            }
            parent = pd.parentIdx;
        }
        stackRow[(size_t)i] = row;
    }

    // Walk all debugRects. Containers and leaves share the loop; format branch picks per
    // (isContainer, parentIdx, gridCol) state.
    //
    // each rect carries TWO meta strings — metaFull (format with authored-size + dimensions
    // block) and metaShort (role marker only). DrawTab_'s waterfall picks whichever tier
    // fits the per-rect content budget.
    //
    // authored-resolution side-cache was reverted — tab dimension readouts now come from
    // the LIVE p.debugRects so they track the editor window. Window resize / maximize
    // updates the displayed px in real time, matching the inspector's GEOMETRY section.
    for (int i = 0; i < n; ++i) {
        const auto& d = p.debugRects[(size_t)i];

        // Hide threshold: skip rects so narrow that even a truncated name + ellipsis won't
        // legibly fit. Root containers are always full-canvas-wide, so this never trips
        // them.
        if (d.outerW < kTabHideMinOuterWPx) continue;

        std::wstring boldName;
        std::wstring metaFull;
        std::wstring metaShort;
        wchar_t bufFull[160];
        wchar_t bufShort[64];

        const bool isRootContainer = (d.isContainer && d.parentIdx < 0);
        if (d.isContainer) {
            if (isRootContainer) {
                // The strip, named as the left list's first row and the selection tag.
                wchar_t stripName[64];
                swprintf_s(stripName, L"Strip · %g × %g", (double)d.outerW, (double)d.outerH);
                boldName = stripName;
                swprintf_s(bufFull, L" · %ls", Editor_DirectionName(d.type));
                bufShort[0] = L'\0';
            } else {
                boldName = SynthNestedContainerName_(p, i);
                // Nested container's authored size lives on its editChild.
                const std::wstring auth =
                    d.editChild ? BuildAuthoredSizeStr_(d.editChild, d.editParent ? d.editParent->type : LayoutType::Unset)
                                : std::wstring();
                if (!auth.empty()) {
                    _snwprintf_s(bufFull, _TRUNCATE, L" Container [Child] (%ls (%g×%gpx))",
                                auth.c_str(),
                                (double)d.outerW, (double)d.outerH);
                } else {
                    swprintf_s(bufFull, L" Container [Child] (%g×%gpx)",
                                (double)d.outerW, (double)d.outerH);
                }
                swprintf_s(bufShort, L" Container [Child]");
            }
        } else {
            // Leaf branch.
            boldName = d.zoneId.empty() ? std::wstring(L"?") : d.zoneId;
            const std::wstring auth =
                d.editChild ? BuildAuthoredSizeStr_(d.editChild, d.editParent ? d.editParent->type : LayoutType::Unset)
                            : std::wstring();
            if (!auth.empty()) {
                _snwprintf_s(bufFull, _TRUNCATE, L" [Child] (%ls (%g×%gpx))",
                            auth.c_str(),
                            (double)d.outerW, (double)d.outerH);
            } else {
                // Grid cell or manual-coord leaf — no authored block, just
                // compiled dimensions.
                swprintf_s(bufFull, L" [Child] (%g×%gpx)",
                            (double)d.outerW, (double)d.outerH);
            }
            swprintf_s(bufShort, L" [Child]");
        }
        metaFull  = bufFull;
        metaShort = bufShort;
        // Outside Developer view a tab shows only the plain name: the zone id, the layout's
        // name on the root, "Container" on a nested container.
        if (!g_developerView) {
            if (d.isContainer && !isRootContainer) boldName = L"Container";
            metaFull.clear();
            metaShort.clear();
        }

        // Per-rect content budget: tab cannot exceed the rect's outerW
        // (minus the 6-px inset on each side) and cannot exceed the
        // 300-px hard cap. Subtract the 2× horizontal padding to get the
        // content-only budget consumed by bold + meta layouts.
        const float tabMaxW =
            std::min(d.outerW - 2.0f * kTabInsetPx, kTabMaxWidthPx);
        const float contentBudget = tabMaxW - 2.0f * kTabPadXPx;

        // Tab position. No inset (the tab is outside the NE-handle clearance zone
        // entirely). The stage-pad invariant is encoded as a static_assert at the
        // kTabRootGap definition site (above), so a runtime fallback is unnecessary — the
        // build fails if either constant moves out of safe range.
        float tabRight, tabTop;
        if (isRootContainer) {
            tabRight = d.outerX + d.outerW;
            tabTop   = d.outerY - kTabRootGap - kTabHeightPx;
        } else {
            tabRight = d.outerX + d.outerW - kTabInsetPx;
            tabTop   = d.outerY + kTabInsetPx +
                        (float)stackRow[(size_t)i] *
                        (kTabHeightPx + kTabStackGapPx);
        }
        // Publish CONTAINER tab rects for the LBDOWN hit-test — both root and nested.
        // Leaves don't publish: their body-click already selects them via
        // FindDeepestRectAt's depth race. nested-container reachability extension: nested
        // containers previously couldn't be mouse-selected (their bodies are fully occluded
        // by child leaves, which win the depth race), so their tabs now publish too —
        // clicking a nested container's tab selects it. Tab rects can stack vertically via
        // stackRow when parent/child tabs share the same top-right corner — each row gets
        // its own rect in the hit list, no overlap.
        if (d.isContainer) {
            D2D1_RECT_F tabR{};
            DrawTab_(tabRight, tabTop, contentBudget,
                     boldName, metaFull, metaShort,
                     /*isContainer=*/true,
                     &tabR);
            // DrawTab_ writes outRect only when it actually renders the
            // tab (early-return paths leave the local zero-initialized).
            // Width > 0 is the "rendered" predicate.
            if (tabR.right > tabR.left) {
                s_editorTabHits.push_back({tabR, i});
                // Trace emit so the smoke harness can locate
                // container tabs by debugRects idx without
                // hardcoding the per-profile tab geometry.
                // Per-frame per-container-tab; guarded by the
                // channel probe so the formatting cost only
                // pays in tracing runs.
                //
                // Emit COORDINATES IN CLIENT-SPACE (after the
                // canvas Scale·Translate transform): the storage
                // s_editorTabHits keeps canvas-space coords so
                // the click handler can compare against
                // Editor_ViewToCanvas(client) directly, but the
                // harness can't easily invert the transform from
                // PowerShell. Emitting client-space makes the
                // trace directly clickable via PostMessage
                // WM_LBUTTONDOWN with lParam=(client_x, client_y).
                if (Editor_HoverTraceEnabled()) {
                    const float winW   = g_rt->GetSize().width;
                    const EditorViewport vp = Editor_ResolveViewport(winW);
                    const float sclient = (vp.effectiveScale > 0.0f)
                                           ? vp.effectiveScale : 1.0f;
                    const float clientX = tabR.left  * sclient + vp.contentOrigin.x;
                    const float clientY = tabR.top   * sclient + vp.contentOrigin.y;
                    const float clientW = (tabR.right  - tabR.left) * sclient;
                    const float clientH = (tabR.bottom - tabR.top)  * sclient;
                    wchar_t tb[256];
                    swprintf_s(tb,
                        L"[glazeline] tab-rect idx=%d depth=%d "
                        L"isContainer=1 parentIdx=%d "
                        L"x=%d y=%d w=%d h=%d\n",
                        i, d.depth, d.parentIdx,
                        (int)clientX, (int)clientY,
                        (int)clientW, (int)clientH);
                    Editor_HoverTrace(tb);
                    // also publish the container's OUTER rect in client-space so the smoke
                    // harness can compute drop-target positions (drag tab into a sibling
                    // container's body) without per-profile coordinate-math. Identical
                    // transform path as tab-rect above; separate emit line keeps the
                    // existing tab-rect format untouched.
                    const float outerClientX = d.outerX * sclient + vp.contentOrigin.x;
                    const float outerClientY = d.outerY * sclient + vp.contentOrigin.y;
                    const float outerClientW = d.outerW * sclient;
                    const float outerClientH = d.outerH * sclient;
                    wchar_t tb2[256];
                    swprintf_s(tb2,
                        L"[glazeline] container-rect idx=%d depth=%d "
                        L"parentIdx=%d x=%d y=%d w=%d h=%d\n",
                        i, d.depth, d.parentIdx,
                        (int)outerClientX, (int)outerClientY,
                        (int)outerClientW, (int)outerClientH);
                    Editor_HoverTrace(tb2);
                }
            }
        } else {
            DrawTab_(tabRight, tabTop, contentBudget,
                     boldName, metaFull, metaShort,
                     /*isContainer=*/d.isContainer);
        }
    }
}

// Container tab hit-test accessor — generalizes the prior
// Editor_TryGetRootTabHit to cover root AND nested containers.
// See header doc-block for the contract. Walks s_editorTabHits
// (populated by RenderEditorRectTabs each frame) and returns the
// first rect that contains the canvas-space point. Order of
// iteration matches insertion order — RenderEditorRectTabs walks
// debugRects front-to-back, so deeper containers tend to push
// later; the stackRow logic already prevents same-corner overlap,
// so any hit resolves to exactly one container.
bool Editor_TryGetTabHit(float canvasX, float canvasY, int& outDebugIdx)
{
    for (const auto& h : s_editorTabHits) {
        if (canvasX >= h.rect.left && canvasX <= h.rect.right &&
            canvasY >= h.rect.top  && canvasY <= h.rect.bottom)
        {
            outDebugIdx = h.debugIdx;
            return true;
        }
    }
    return false;
}

void RenderLayoutDebugOverlay(const DisplayProfile& p, float winW, float winH)
{
    if (!g_debugOverlay || !g_rt || !g_dynBrush || !g_fmtDebug) return;

    // error-first overlay. A FAILED layout produces no debugRects (compile is a no-op when
    // validateOk=false), but we still render a banner so the failure is impossible to miss
    // visually. Same for warnings on a valid layout. Only when the layout is clean (no
    // errors / no warnings) AND has no debug rects do we early-exit completely.
    const bool hasErrors   = !p.layout.errors.empty();
    const bool hasWarnings = !p.layout.warnings.empty();
    // warning-only banner removed; warnings alone no longer trigger overlay rendering.
    // Errors and debugRects still do.
    if (p.debugRects.empty() && !hasErrors) return;

    // pull palette + semantic surface colors from the active theme. kDepthColors /
    // kPaletteN aliases retained so the existing local references (Pass 1 container
    // outlines + the selection breadcrumb path colors) read cleanly.
    const EditorTheme& th = *g_editorTheme;
    constexpr int kPaletteN = kEditorDepthN;
    static_assert(kEditorDepthN > 0, "depth palette must be non-empty");
    auto& kDepthColors = kEditorDepthPalette;
    const D2D1_COLOR_F& kLeafColor    = th.leaf;
    // th.gridGuide alias dropped here — sole consumer of the grid color now lives in
    // RenderEditorGridGuides above.
    const D2D1_COLOR_F& kBgPanel      = th.chipBg;

    // Labels adds name tags and nothing else: no fill anywhere. (A padding-gutter tint used
    // to fill each container's outer-minus-inner ring; the root's outer rect is the whole
    // strip and its inner the band between the brand and the clock, so it tinted both.)
    // In the editor the name tags (RenderEditorRectTabs) are all Labels draws, so the
    // outlines below are for the plain strip's F2 view only.
    const bool outlines = (g_editorMode != EditorMode::LayoutEdit);

    // Pass 1 — containers (back-to-front by depth so deeper sits on top).
    for (const auto& d : p.debugRects) {
        if (!outlines) break;
        if (!d.isContainer) continue;
        const D2D1_COLOR_F& col = kDepthColors[d.depth % kPaletteN];

        D2D1_RECT_F outer = {d.outerX, d.outerY, d.outerX + d.outerW, d.outerY + d.outerH};

        // grid cell guides hoisted to RenderEditorGridGuides (sibling function in this TU)
        // so the editor toolbar's Grid pill can toggle them independently of Overlay.
        // Z-order preserved by calling the new function BEFORE this one in main.cpp's
        // Render() pass.

        // Outer outline — depth-tinted. depth-0 root container outline suppressed — it
        // always renders at the window edge (outer == client interior) and conveys no
        // spatial information beyond "there is a layout." Pass 2's leaf outlines and
        // nested-container outlines (parentIdx >= 0) remain; only the perimeter ring is
        // removed. The padding gutter fill above still runs for padded roots (Padded
        // Dashboard P23, Inset Card P23) so their authored profile padding stays visible.
        // parentIdx<0 is the minimum-precise predicate (depth==0 is implied for any
        // container without a parent).
        if (d.parentIdx >= 0) {
            g_dynBrush->SetColor(col);
            g_rt->DrawRectangle(outer, g_dynBrush, EditorStroke::thin);
        }
    }

    // Pass 2 — leaves on top (white).
    g_dynBrush->SetColor(kLeafColor);
    for (const auto& d : p.debugRects) {
        if (!outlines) break;
        if (d.isContainer) continue;
        D2D1_RECT_F r = {d.outerX, d.outerY, d.outerX + d.outerW, d.outerY + d.outerH};
        g_rt->DrawRectangle(r, g_dynBrush, EditorStroke::thin);
    }

    // the legacy Pass 3 zone-label loop (top-left "{zoneId} (c=,r=)" / "{type} d=N" labels
    // via DrawLabelChip) is REPLACED by RenderEditorRectTabs above — Figma-style top-right
    // tabs with bold-name + regular metadata + dimensions on a subtle gradient. The tab
    // pass renders LATER in the frame (after RenderEditorChrome, not here) so tabs sit on
    // top of selection halo + handles. See the RenderEditorRectTabs doc-block above for the
    // visual contract and the editor_overlay.h declaration for the audit reference.

    // snapshot diff overlay. Renders pinned zone rects as amber-dashed outlines on top of
    // the current state, plus a per-zone delta label for movers. Sits between the
    // leaf-label pass and the selection panel so the selection cyan still wins where it
    // matters. No-op when nothing pinned or display toggle is off.
    if (g_snapshotShow && !g_snapshotPinned.empty()) {
        // snapshot diff palette now flows through the editor theme. Aliases preserve the
        // existing identifier surface inside the block.
        const D2D1_COLOR_F& kSnapColor   = th.snapEdge;
        const D2D1_COLOR_F& kSnapMoveCol = th.snapMoved;
        const D2D1_COLOR_F& kSnapPanel   = th.snapPanel;
        ID2D1StrokeStyle* dashed = nullptr;
        // Build a dashed stroke style on demand. Using D2D1_DASH_STYLE_DASH
        // (4-px-on / 2-px-off pattern at our 1.5px width). Released at end.
        if (g_factory) {
            D2D1_STROKE_STYLE_PROPERTIES sp = {};
            sp.dashStyle  = D2D1_DASH_STYLE_DASH;
            sp.lineJoin   = D2D1_LINE_JOIN_MITER;
            sp.startCap   = D2D1_CAP_STYLE_FLAT;
            sp.endCap     = D2D1_CAP_STYLE_FLAT;
            sp.dashCap    = D2D1_CAP_STYLE_FLAT;
            sp.miterLimit = 10.0f;
            g_factory->CreateStrokeStyle(sp, nullptr, 0, &dashed);
        }

        int moved = 0, removed = 0;
        // Build a quick lookup of current zones for movement deltas.
        for (const auto& kv : g_snapshotPinned) {
            const auto& id = kv.first;
            const auto& sr = kv.second;

            // Find current rect for this zone id (linear scan — zones are O(20)).
            const ZoneConfig* curr = nullptr;
            for (const auto& z : p.zones) if (z.id == id) { curr = &z; break; }

            if (!curr) {
                // Zone removed since pin → render as dashed amber alone.
                ++removed;
                if (dashed) {
                    g_dynBrush->SetColor(kSnapColor);
                    g_rt->DrawRectangle({sr.x, sr.y, sr.x + sr.w, sr.y + sr.h},
                                        g_dynBrush, EditorStroke::thin, dashed);
                }
                continue;
            }
            const float dx = curr->x      - sr.x;
            const float dy = curr->y      - sr.y;
            const float dw = curr->width  - sr.w;
            const float dh = curr->height - sr.h;
            const bool same = (dx == 0.0f && dy == 0.0f && dw == 0.0f && dh == 0.0f);
            if (same) continue;  // skip — no visual delta

            ++moved;
            if (dashed) {
                g_dynBrush->SetColor(kSnapColor);
                g_rt->DrawRectangle({sr.x, sr.y, sr.x + sr.w, sr.y + sr.h},
                                    g_dynBrush, EditorStroke::thin, dashed);
            }
            // Movement label near the new rect's top-right (avoid colliding
            // with the depth label on the top-left).
            wchar_t lbl[96];
            _snwprintf_s(lbl, _TRUNCATE, L"%ls dx=%+.0f dy=%+.0f dw=%+.0f dh=%+.0f",
                       id.c_str(), dx, dy, dw, dh);
            const int llen = (int)wcslen(lbl);
            const float lblW = std::min(curr->width - 4.0f, (float)llen * 6.5f + 8.0f);
            const float lblH = 14.0f;
            if (lblW >= 16.0f && curr->height >= 18.0f) {
                const float lx = curr->x + curr->width - lblW - 3.0f;
                const float ly = curr->y + curr->height - lblH - 3.0f;
                DrawLabelChip(lx, ly, lblW, lblH, lbl, llen, g_fmtDebug,
                              kSnapPanel, kSnapMoveCol,
                              /*innerX=*/4.0f, /*innerY=*/0.0f);
            }
        }
        // Header strip (top-center): "SNAPSHOT DIFF — N moved / N removed —
        // pinned: <label>". Drawn beneath the error banner if both are on
        // (banner sits at y=0, this at y=panelH).
        {
            wchar_t hdr[256];
            _snwprintf_s(hdr, _TRUNCATE, L"SNAPSHOT DIFF — %d moved, %d removed — pinned: %ls",
                       moved, removed, g_snapshotLabel.c_str());
            const int hlen = (int)wcslen(hdr);
            const float hw = std::min(winW - 8.0f, (float)hlen * 7.0f + 24.0f);
            const float hx = (winW - hw) * 0.5f;
            // y offset: if errors/warnings banner exists, push below it.
            const bool hasBanner = !p.layout.errors.empty() || !p.layout.warnings.empty();
            const float hy = hasBanner ? 0.0f : 4.0f;
            // Draw on a separate strip if the banner is on; otherwise top.
            const float hyOff = hasBanner ? 6.0f : 0.0f;  // small gap below banner-edge
            const float hh = 18.0f;
            const float headerY = hasBanner ? (hy + hh + hyOff + 200.0f) : hy;
            // Simpler: anchor at top-center + a vertical offset based on banner presence.
            // To avoid overlap, just push below winY=140 when banner exists. Cheap.
            // Dodge below the error banner when present. The published
            // g_lastBannerBottomY (set just below by the banner block) is the
            // exact bottom edge of whatever was drawn this frame, with a
            // conservative fallback when the banner code path didn't run yet
            // (snapshot diff is drawn earlier than the banner — see render
            // order below). Old code used a hardcoded 200px ceiling here.
            const float bannerBottom = (g_lastBannerBottomY > 0.0f)
                                         ? g_lastBannerBottomY
                                         : 200.0f;  // pre-banner fallback
            const float drawY = hasBanner
                                  ? std::min(winH - hh - 4.0f, bannerBottom + 6.0f)
                                  : 4.0f;
            const D2D1_RECT_F hr = {hx, drawY, hx + hw, drawY + hh};
            DrawEditorPanel(hr, kSnapPanel, kSnapColor, /*radius=*/0.0f, /*strokeW=*/1.5f);
            g_dynBrush->SetColor({1.00f, 0.95f, 0.85f, 1.00f});
            g_rt->DrawTextW(hdr, (UINT32)hlen, g_fmtDebug,
                            D2D1_RECT_F{hx + 8.0f, drawY + 2.0f, hx + hw - 4.0f, drawY + hh},
                            g_dynBrush);
            (void)headerY; (void)hy; (void)hyOff; (void)hh;  // silence unused intermediates
        }
        if (dashed) dashed->Release();
    }

    // selected-rect highlight + path-trace breadcrumb panel. Drawn LAST so it sits on top
    // of every outline/label. Selection is the index into p.debugRects cycled by ']' / '['
    // / '\' while overlay is on. No-op when nothing is selected (initial state,
    // post-recompile, or after explicit clear).
    const int selN = (int)p.debugRects.size();
    if (g_selectedRectIdx >= 0 && g_selectedRectIdx < selN) {
        const D2D1_COLOR_F& kSelColor = th.selection;
        const auto& sd = p.debugRects[(size_t)g_selectedRectIdx];

        // 3px outline on the selected outer rect. In the editor the canvas selection frame
        // (one pixel plus the glow) already marks it, so only runtime draws this one.
        if (g_editorMode != EditorMode::LayoutEdit) {
            g_dynBrush->SetColor(kSelColor);
            g_rt->DrawRectangle({sd.outerX, sd.outerY,
                                 sd.outerX + sd.outerW, sd.outerY + sd.outerH},
                                g_dynBrush, kSelectionOuterStroke);
        }

        // Breadcrumb: walk parentIdx chain up to root, build label segments
        // from root → leaf. Capped at kMaxLayoutDepth+1 to bound work in the
        // (impossible-by-validation) case of a corrupted parent chain.
        constexpr int kPathMax = kMaxLayoutDepth + 1;
        const wchar_t* segs[kPathMax]; int segLen[kPathMax]; wchar_t segBuf[kPathMax][64];
        int segCount = 0;
        for (int idx = g_selectedRectIdx; idx >= 0 && segCount < kPathMax; ) {
            const auto& d = p.debugRects[(size_t)idx];
            wchar_t* b = segBuf[segCount];
            if (d.isContainer) {
                if (d.type == LayoutType::Grid) {
                    _snwprintf_s(b, 64, _TRUNCATE, L"%ls(%dx%d)", LayoutTypeStr(d.type), d.columns, d.rows);
                } else {
                    _snwprintf_s(b, 64, _TRUNCATE, L"%ls", LayoutTypeStr(d.type));
                }
            } else {
                _snwprintf_s(b, 64, _TRUNCATE, L"leaf:%ls", d.zoneId.empty() ? L"?" : d.zoneId.c_str());
            }
            segs[segCount] = b;
            segLen[segCount] = (int)wcslen(b);
            ++segCount;
            idx = d.parentIdx;
        }
        // Reverse into root → leaf order.
        for (int a = 0, z = segCount - 1; a < z; ++a, --z) {
            std::swap(segs[a], segs[z]);
            std::swap(segLen[a], segLen[z]);
        }

        // Build the panel lines: path + per-rect details + rationale. Bumped to 12 slots /
        // 256 wchars to fit the rationale comfortably (it describes main-axis sizing +
        // cross-axis + padding context).
        wchar_t lines[12][256]; int lineCount = 0;
        // Line 1: Path: a > b > c
        {
            wchar_t* b = lines[lineCount];
            int written = swprintf_s(b, 256, L"Path: ");
            for (int i = 0; i < segCount && written > 0 && written < 240; ++i) {
                int rem = 256 - written;
                int w = (i == 0)
                    ? swprintf_s(b + written, (size_t)rem, L"%ls", segs[i])
                    : swprintf_s(b + written, (size_t)rem, L" > %ls", segs[i]);
                if (w <= 0) break;
                written += w;
            }
            ++lineCount;
        }
        if (sd.isContainer) {
            swprintf_s(lines[lineCount++], 256, L"Type: %ls (container, depth %d)",
                       LayoutTypeStr(sd.type), sd.depth);
        } else {
            swprintf_s(lines[lineCount++], 256, L"Type: leaf '%ls' (depth %d)",
                       sd.zoneId.empty() ? L"?" : sd.zoneId.c_str(), sd.depth);
        }
        swprintf_s(lines[lineCount++], 256, L"Outer: x=%.1f y=%.1f w=%.1f h=%.1f",
                   sd.outerX, sd.outerY, sd.outerW, sd.outerH);
        const bool padded =
            sd.outerX != sd.innerX || sd.outerY != sd.innerY ||
            sd.outerW != sd.innerW || sd.outerH != sd.innerH;
        if (padded) {
            swprintf_s(lines[lineCount++], 256, L"Inner: x=%.1f y=%.1f w=%.1f h=%.1f",
                       sd.innerX, sd.innerY, sd.innerW, sd.innerH);
        }
        if (sd.isContainer && sd.type == LayoutType::Grid) {
            // Shorthand when equal; both axes when asymmetric.
            if (sd.rowGap == sd.columnGap) {
                swprintf_s(lines[lineCount++], 256, L"Grid: %dx%d gap=%d",
                           sd.columns, sd.rows, sd.rowGap);
            } else {
                swprintf_s(lines[lineCount++], 256, L"Grid: %dx%d rowGap=%d colGap=%d",
                           sd.columns, sd.rows, sd.rowGap, sd.columnGap);
            }
        }
        if (sd.gridCol >= 0) {
            swprintf_s(lines[lineCount++], 256, L"Cell: c=%d r=%d span=%dx%d",
                       sd.gridCol, sd.gridRow, sd.colSpan, sd.rowSpan);
        }
        // derivation note from compile time (the "why this rect looks like this" string).
        // Empty for legacy entries that predate the field; the panel just skips the line in
        // that case.
        if (!sd.rationale.empty() && lineCount < 12) {
            swprintf_s(lines[lineCount++], 256, L"Logic: %ls", sd.rationale.c_str());
        }
        swprintf_s(lines[lineCount++], 256, L"Sel: %d/%d", g_selectedRectIdx, selN);

        // when editor mode is on, inspector panel is the canonical home for selected-rect
        // detail. Skip the legacy floating breadcrumb in that case so the same data doesn't
        // appear twice on screen. Non-editor overlay-only browsing (overlay on, editor off,
        // cycling via ] / [) keeps the floating breadcrumb — the inspector only renders in
        // editor mode.
        if (g_editorMode != EditorMode::LayoutEdit) {
            // Layout the panel: top-right, padded box, lines stacked. Width
            // auto-sized loosely from longest line (rough char metric —
            // overlay font doesn't expose a measure API here, so estimate
            // at 7px/char).
            int maxLen = 0;
            for (int i = 0; i < lineCount; ++i) {
                int L = (int)wcslen(lines[i]);
                if (L > maxLen) maxLen = L;
            }
            float panelW = std::min(winW - 16.0f, (float)maxLen * 7.0f + 24.0f);
            float panelH = (float)lineCount * 16.0f + 12.0f;
            float panelX = std::max(8.0f, winW - panelW - 8.0f);
            float panelY = 8.0f;

            const D2D1_RECT_F panelR = {panelX, panelY,
                                        panelX + panelW, panelY + panelH};
            DrawEditorPanel(panelR, g_editorTheme->glassPanel, kSelColor,
                            /*radius=*/0.0f, /*strokeW=*/1.5f);

            for (int i = 0; i < lineCount; ++i) {
                // cyan-vs-soft-white hierarchy collapsed to white-vs-white when selection
                // cyan was purged. Restored as bold white (textPrimary) for the first line
                // (path) vs muted gray (textMuted) for the body lines — luminance hierarchy
                // replaces hue accent.
                g_dynBrush->SetColor(i == 0 ? g_editorTheme->textPrimary
                                            : g_editorTheme->textMuted);
                g_rt->DrawTextW(lines[i], (UINT32)wcslen(lines[i]), g_fmtDebug,
                                D2D1_RECT_F{panelX + 8.0f, panelY + 6.0f + i * 16.0f,
                                            panelX + panelW - 4.0f, panelY + panelH},
                                g_dynBrush);
            }
        }
    }

    // error-first banner. Top-anchored so it covers the layout outlines / labels —
    // operators see "LAYOUT FAILED" before they see anything else. Drawn LAST (above
    // selection panel) so it dominates visually whenever the layout has errors. Warnings,
    // when present alongside errors, are listed as [warn] body lines under the error
    // header; they no longer raise a banner of their own.
    const bool drawBanner = hasErrors;

    // Default: no banner drawn this frame. The banner block below publishes
    // the actual bottom edge so RenderEditorChrome (and the snapshot diff
    // header) can dodge below it without guessing a magic ceiling.
    g_lastBannerBottomY = -1.0f;

    if (drawBanner) {
        // pull panel/edge/text colors from the active theme.
        const EditorTheme& th = *g_editorTheme;
        const D2D1_COLOR_F& panelCol = th.errorPanel;
        const D2D1_COLOR_F& edgeCol  = th.errorEdge;
        const D2D1_COLOR_F& textCol  = th.errorText;

        // Cap the number of errors/warnings shown to keep the banner from
        // overflowing the window. Operators get the count + the first N;
        // the full list is in the dump and the runtime log.
        constexpr int kMaxLines = 8;
        wchar_t header[256];
        _snwprintf_s(header, _TRUNCATE,
            L"LAYOUT FAILED — profile '%ls': %d error%ls%ls",
            p.name.c_str(),
            (int)p.layout.errors.size(),
            p.layout.errors.size() == 1 ? L"" : L"s",
            hasWarnings ? L" + warnings" : L"");

        // group errors by the zone id they reference (when the message has one), then by
        // "container-scoped" (no zone). Each group gets a sub-header line. Per-error lines
        // are indented further and followed by an italic-style "→ <fix hint>" line when a
        // hint exists in the lookup. Warnings keep the flat layout (they're typically
        // overflow / clamp messages with no actionable single fix).
        std::vector<std::wstring> body;
        auto pushLine = [&](const std::wstring& s) {
            if ((int)body.size() < kMaxLines) body.push_back(s);
        };

        // Group errors: ordered list of (zone-id-or-empty, indices into errors[]).
        std::vector<std::pair<std::wstring, std::vector<size_t>>> groups;
        for (size_t i = 0; i < p.layout.errors.size(); ++i) {
            std::wstring z = ExtractErrorZoneId(p.layout.errors[i]);
            bool placed = false;
            for (auto& g : groups) {
                if (g.first == z) { g.second.push_back(i); placed = true; break; }
            }
            if (!placed) groups.push_back({std::move(z), {i}});
        }

        for (const auto& g : groups) {
            if ((int)body.size() >= kMaxLines) break;
            wchar_t hdr[256];
            if (g.first.empty()) {
                _snwprintf_s(hdr, _TRUNCATE, L"  [container] %d issue%ls",
                           (int)g.second.size(), g.second.size() == 1 ? L"" : L"s");
            } else {
                _snwprintf_s(hdr, _TRUNCATE, L"  [zone %ls] %d issue%ls",
                           g.first.c_str(),
                           (int)g.second.size(), g.second.size() == 1 ? L"" : L"s");
            }
            pushLine(hdr);
            for (size_t idx : g.second) {
                if ((int)body.size() >= kMaxLines) break;
                const std::wstring& msg = p.layout.errors[idx];
                wchar_t line[768];
                _snwprintf_s(line, _TRUNCATE, L"      %ls", msg.c_str());
                pushLine(line);
                const wchar_t* hint = LayoutErrorFixHint(msg);
                if (hint && (int)body.size() < kMaxLines) {
                    wchar_t hl[768];
                    _snwprintf_s(hl, _TRUNCATE, L"        → %ls", hint);  // arrow + hint
                    pushLine(hl);
                }
            }
        }

        for (size_t i = 0; i < p.layout.warnings.size() && (int)body.size() < kMaxLines; ++i) {
            wchar_t buf[768];
            _snwprintf_s(buf, _TRUNCATE, L"  [warn] %ls", p.layout.warnings[i].c_str());
            body.emplace_back(buf);
        }
        // Compute "omitted" against ALL surfaced lines (group headers + bodies +
        // hints). Cheap: count what we WOULD emit minus what we DID.
        int produced = 0;
        for (const auto& g : groups) {
            produced += 1 + (int)g.second.size();  // header + each error
            for (size_t idx : g.second) {
                if (LayoutErrorFixHint(p.layout.errors[idx])) ++produced;
            }
        }
        produced += (int)p.layout.warnings.size();
        const int omitted = produced - (int)body.size();
        if (omitted > 0 && (int)body.size() < kMaxLines + 1) {
            wchar_t buf[96];
            swprintf_s(buf, L"  ... (+%d more lines — see dump / log)", omitted);
            body.emplace_back(buf);
        }

        const float panelY = 0.0f;
        const float panelH = kEditorBannerHeaderH +
                             kEditorBannerLineH * (float)body.size() +
                             kEditorBannerPadV;
        const float panelW = std::min(winW - 8.0f, 880.0f);
        const float panelX = 4.0f;

        const D2D1_RECT_F panelR = {panelX, panelY,
                                    panelX + panelW, panelY + panelH};
        DrawEditorPanel(panelR, panelCol, edgeCol, /*radius=*/0.0f, /*strokeW=*/2.0f);

        g_dynBrush->SetColor(edgeCol);
        g_rt->DrawTextW(header, (UINT32)wcslen(header), g_fmtDebug,
                        D2D1_RECT_F{panelX + 10.0f, panelY + 4.0f,
                                    panelX + panelW - 6.0f,
                                    panelY + kEditorBannerHeaderH},
                        g_dynBrush);
        g_dynBrush->SetColor(textCol);
        for (size_t i = 0; i < body.size(); ++i) {
            const float ly = panelY + kEditorBannerHeaderH +
                             (float)i * kEditorBannerLineH;
            g_rt->DrawTextW(body[i].c_str(), (UINT32)body[i].size(), g_fmtDebug,
                            D2D1_RECT_F{panelX + 10.0f, ly,
                                        panelX + panelW - 6.0f,
                                        ly + kEditorBannerLineH},
                            g_dynBrush);
        }
        // Publish the bottom edge for cross-block dodge math. Consumers
        // (editor chrome banner, snapshot-diff header) read this directly,
        // killing the previous magic 200/232 ceilings.
        g_lastBannerBottomY = panelY + panelH;
    }

    // Footer: short legend bottom-left. One line; doesn't move. suppressed in editor mode —
    // the bottom status strip is the canonical bottom surface there. Non-editor
    // overlay-only browsing keeps the legend so keyboard cycle / Shift+click affordances
    // stay discoverable.
    if (g_editorMode != EditorMode::LayoutEdit) {
        wchar_t legend[256];
        swprintf_s(legend, L"[F2] overlay  [ ]/[ cycle  \\ clear  Shift+click inspect  [F3] editor");
        const int legendLen = (int)wcslen(legend);
        const float legendW = std::max(268.0f, (float)legendLen * 7.0f + 16.0f);
        float by = winH - 16.0f;
        DrawLabelChip(4.0f, by, legendW, 14.0f,
                      legend, legendLen, g_fmtDebug,
                      kBgPanel, D2D1::ColorF(0.95f, 0.95f, 0.95f, 0.9f));
    }
}

// V15-2.2 — RenderDragAffordanceGhost retired. The V15-2 label-card and V15-2.1
// swatch+shadow polish were both wrong abstractions per V15 user feedback ("clone image of
// the zone itself"). Implementation lives in main.cpp's zone loop + post-iteration ghost
// phase; see Editor_TryGetGhostRectForZoneId in editor_input.{h,cpp} for the new accessor.
