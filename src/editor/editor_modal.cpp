// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor modal implementation.
//
// See editor_modal.h for the ownership model + async-callback rationale.
//
// The state is GENERIC: title / body lines / pills vectors instead of hardcoded "Unsaved
// changes" + dirty-name list + 3 pills. The Editor_ShowModal_UnsavedChanges +
// Editor_ShowModal_DeleteConfirm concrete wrappers build domain-specific body/pills and
// translate the generic int-indexed callback into UnsavedChoice / bool. Adding a new modal
// type means writing one wrapper, not duplicating the render + input + animation surface.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_modal.h"

#include <algorithm>
#include <cwchar>
#include <string>
#include <vector>

#include "editor_chrome.h"            // DrawEditorPanel (legacy; non-pill panel paint)
#include "editor_constants.h"         // Editor_StepFade, Editor_EaseOutCubic
#include "editor_design_system.h"     // EditorRadius / EditorTiming
#include "editor_floating_panel.h"    // Editor_DrawFloatingPanel
#include "editor_persist.h"           // Persist_DirtyCount, Persist_DirtyProfileNames
#include "editor_pill.h"              // Editor_PillButton_DrawBackground / SolidLerp
#include "editor_theme.h"             // EditorTheme
#include "editor_overlay.h"           // g_editorTheme extern
#include "../render/render_d2d.h"     // g_rt, g_dynBrush, g_fmtInspectorVal,
                                       //  g_fmtPillCenter, g_fmtModalTitle
#include "../chrome/editor_clay.h"    // Clay layout calculator

// Modal entrance animation —: kModalOpenSec retired; sources EditorTiming::modalOpenSec
// (same value 0.26). 0.26s ease-in-out — slow start + middle accel + slow settle so the eye
// catches the modal composing into being rather than blink-arriving. 260ms mid-bands Apple
// HIG (200-300ms) and Material Motion (225ms) modal entry conventions. Close-out keeps
// ease-OUT for a decisive exit; modal uses the SAME duration for open + close, so it
// sources modalOpenSec for both directions. EditorTiming::modalCloseSec stays orphaned
// today (foundation pre-provisions an asymmetric-duration affordance modal doesn't
// currently need).

// Per-pill hover/press fade timings — retired the file-local kModalPillHoverSec /
// kModalPillPressSec (both 0.10 / 0.08) and now source the foundation tokens
// EditorTiming::hoverFadeSec / pressFadeSec directly. Identical values; this is a pure
// relocation killing the duplicates. Toolbar's own kToolbarHoverFadeSec stays put (separate
// consumer family).

// Modal pill press-depression: the label rect translates +1 px y on press
// while the pill bg stays put. Caller-owned content rendering — this stays
// modal-side; SolidLerp owns the bg-darken / α-boost part of press.
static constexpr float kModalPillPressDepressPx = 1.0f;

// Panel sizing. Width is fixed within sensible bounds; height is computed
// from title + body + button row at render time. Bounds are screen pixels
// regardless of viewport scale — modal is client-space chrome.
static constexpr float kModalPanelW    = 440.0f;
static constexpr float kModalPanelMinW = 320.0f;
// Geometry is solved by Clay (Editor_Clay_*); these constants feed the tree.
static constexpr float kModalGutter      = 24.0f;  // SPACE_XL — the ONE content gutter
static constexpr float kModalSectionGap  = 16.0f;  // title / body / pill-row rhythm
static constexpr float kModalBodyLineGap = 4.0f;   // between body lines
static constexpr float kModalPillH       = 28.0f;  // pill control height
static constexpr float kModalPillRadius  = 14.0f;
static constexpr float kModalPillGap     = 8.0f;   // between pills
static constexpr float kModalPillPadX    = 16.0f;  // pill interior L/R padding
static constexpr float kModalPillMinW    = 72.0f;  // pill min width (control min)
// kModalCornerRadius file-local constexpr removed; modal is a SUBSTANTIVE floating surface,
// so its panel paint at Editor_Modal_Render reads EditorRadius::lg directly from the
// design-system foundation (value preserved at 12).
static constexpr float kModalFocusOffset  = 3.0f;
static constexpr float kModalFocusStroke  = 2.0f;
static constexpr float kModalDimAlpha     = 0.55f;

// Primary-pill (style) fill + text — canonicalized 3.4 p1 to th.primaryFill /
// th.primaryText (was file-local kModalPrimaryFill / kModalPrimaryText). Used when
// ModalPill.isPrimary is true; neutral pills use th.toolbarPillBg / th.toolbarPillText.
// Values byte-identical to the prior file-locals. kModalPanelEdge file-local constexpr
// removed; the edge color now lives in EditorTheme::floatingPanelEdge (consumed below as
// alpha(th.floatingPanelEdge.solid, tFade)). Unifies the previously-duplicated {1,1,1,0.40}
// value across modal / popup / font picker.

// ─── State ─────────────────────────────────────────────────────────────────
//
// Generic: title / body / pills are vectors instead of hardcoded unsaved-changes shape.
// s_pillHoverT / PressT / Rects sized to s_pills.size at Show time (small allocations;
// deallocated on dismiss).
namespace {

bool                                   s_active        = false;
bool                                   s_closing       = false;
float                                  s_openT         = 0.0f;
std::wstring                           s_title;
std::vector<ModalBodyLine>             s_body;
std::vector<ModalPill>                 s_pills;
std::vector<float>                     s_pillHoverT;
std::vector<float>                     s_pillPressT;
std::vector<D2D1_RECT_F>               s_pillRects;
int                                    s_focusIdx      = 0;
int                                    s_dismissIdx    = 0;
int                                    s_hoverIdx      = -1;
int                                    s_pressedIdx    = -1;
std::function<void(int)>               s_onChoice;
int                                    s_pendingChoice = -1;
bool                                   s_pendingFire   = false;
D2D1_RECT_F                            s_panelRect     = {0,0,0,0};

void ResetState() {
    s_active        = false;
    s_closing       = false;
    s_openT         = 0.0f;
    s_title.clear();
    s_body.clear();
    s_pills.clear();
    s_pillHoverT.clear();
    s_pillPressT.clear();
    s_pillRects.clear();
    s_focusIdx      = 0;
    s_dismissIdx    = 0;
    s_hoverIdx      = -1;
    s_pressedIdx    = -1;
    s_onChoice      = nullptr;
    s_pendingChoice = -1;
    s_pendingFire   = false;
    s_panelRect     = {0,0,0,0};
}

// Trigger the close-out tween OR fire immediately, per the chosen pill's
// playCloseOut flag.
//   playCloseOut=true  → animate the out-tween, then deactivate, THEN call
//                        the callback. Stay-open visual confirmation that
//                        the choice was registered. The default for new
//                        modals (DeleteConfirm); preserves modal-dismiss
//                        animation visibility.
//   playCloseOut=false → fire IMMEDIATELY (no tween). For pills whose
//                        callback destroys the window (Unsaved-Changes Save
//                        / Discard); DestroyWindow covers the missing
//                        out-tween cleanly.
void FireChoice(int chosenIdx) {
    if (!s_active) return;
    if (chosenIdx < 0 || chosenIdx >= (int)s_pills.size()) return;
    auto cb = s_onChoice;
    const bool playCloseOut = s_pills[(size_t)chosenIdx].playCloseOut;
    if (playCloseOut) {
        s_closing       = true;
        s_pendingFire   = true;
        s_pendingChoice = chosenIdx;
    } else {
        s_pendingFire = false;
        const int idx = chosenIdx;
        ResetState();
        if (cb) cb(idx);
    }
}

// PillBg / PillText retired. Pill body paint moved to Editor_PillButton_DrawBackground via
// PillVariant::SolidLerp, which owns the hover lerp + press darken/boost formula
// (bit-identical relocation of the prior PillBg body — same operation order, same
// constants, same final color). Text-color selection collapses to a one-line ternary at the
// call site (primary vs neutral); no helper needed for two ternaries.

}  // anonymous namespace

// ─── Generic public API ────────────────────────────────────────────────────

void Editor_ShowModal_Generic(HWND                              hwnd,
                              std::wstring                      title,
                              std::vector<ModalBodyLine>        body,
                              std::vector<ModalPill>            pills,
                              int                               initialFocusIdx,
                              int                               dismissIdx,
                              std::function<void(int)>          onChoice)
{
    if (s_active) {
        OutputDebugStringW(L"[glazeline] modal: ShowModal_Generic called while "
                           L"already active — drop\n");
        return;
    }
    if (pills.empty()) {
        OutputDebugStringW(L"[glazeline] modal: ShowModal_Generic with empty "
                           L"pills — drop (caller bug)\n");
        return;
    }
    s_active        = true;
    s_closing       = false;
    s_openT         = 0.0f;
    s_title         = std::move(title);
    s_body          = std::move(body);
    s_pills         = std::move(pills);
    const int n     = (int)s_pills.size();
    s_pillHoverT.assign((size_t)n, 0.0f);
    s_pillPressT.assign((size_t)n, 0.0f);
    s_pillRects.assign((size_t)n, D2D1_RECT_F{0,0,0,0});
    s_focusIdx      = (initialFocusIdx >= 0 && initialFocusIdx < n)
                      ? initialFocusIdx : 0;
    s_dismissIdx    = (dismissIdx >= 0 && dismissIdx < n)
                      ? dismissIdx : (n - 1);
    s_hoverIdx      = -1;
    s_pressedIdx    = -1;
    s_onChoice      = std::move(onChoice);
    s_pendingFire   = false;
    s_pendingChoice = -1;

    InvalidateRect(hwnd, nullptr, FALSE);
    OutputDebugStringW(L"[glazeline] modal: ShowModal_Generic opened\n");
}

// ─── Concrete wrapper: Unsaved-Changes ─────────────────────────────────────

void Editor_ShowModal_UnsavedChanges(HWND hwnd,
                                     std::function<void(UnsavedChoice)> onChoice)
{
    const EditorTheme& th = *g_editorTheme;
    const int dirtyCount = Persist_DirtyCount();
    const std::vector<std::wstring> dirtyNames = Persist_DirtyProfileNames();
    constexpr int kMaxListLines = 6;

    // Body lines (lead + bulleted names + optional "and N more").
    std::vector<ModalBodyLine> body;
    {
        wchar_t lead[128];
        if (dirtyCount == 1) {
            swprintf_s(lead, L"You have unsaved changes to 1 profile:");
        } else {
            swprintf_s(lead, L"You have unsaved changes to %d profiles:",
                       dirtyCount);
        }
        body.push_back({lead, th.textMuted, false});

        const int listLines = std::min((int)dirtyNames.size(), kMaxListLines);
        for (int i = 0; i < listLines; ++i) {
            wchar_t row[160];
            _snwprintf_s(row, _TRUNCATE, L"• %ls", dirtyNames[(size_t)i].c_str());
            body.push_back({row, th.textPrimary, true});
        }
        if ((int)dirtyNames.size() > kMaxListLines) {
            const int more = (int)dirtyNames.size() - kMaxListLines;
            wchar_t row[64];
            swprintf_s(row, L"… and %d more", more);
            body.push_back({row, th.textMuted, true});
        }
    }

    // Pills. Save/Discard playCloseOut=false preserves the pre-generalization behavior
    // (callback fires immediately so the caller's DestroyWindow tears the modal down
    // without a 260ms stall). Cancel plays the close-out tween so the user sees the
    // dismiss.
    std::vector<ModalPill> pills;
    pills.push_back({(dirtyCount > 1 ? L"Save All"    : L"Save"),
                     /*isPrimary=*/true,  /*playCloseOut=*/false});
    pills.push_back({(dirtyCount > 1 ? L"Discard All" : L"Discard"),
                     /*isPrimary=*/false, /*playCloseOut=*/false});
    pills.push_back({L"Cancel",
                     /*isPrimary=*/false, /*playCloseOut=*/true});

    // Translate the generic int callback to the UnsavedChoice enum.
    auto wrapped = [cb = std::move(onChoice)](int idx) {
        UnsavedChoice c = UnsavedChoice::Cancel;
        if      (idx == 0) c = UnsavedChoice::SaveAll;
        else if (idx == 1) c = UnsavedChoice::DiscardAll;
        else               c = UnsavedChoice::Cancel;
        if (cb) cb(c);
    };

    Editor_ShowModal_Generic(hwnd,
                              L"Unsaved changes",
                              std::move(body),
                              std::move(pills),
                              /*initialFocusIdx=*/0,
                              /*dismissIdx=*/2,
                              std::move(wrapped));
}

// ─── Concrete wrapper: Delete-Confirm ──────────────────────────────────────

void Editor_ShowModal_DeleteConfirm(HWND                              hwnd,
                                    const std::wstring&               containerName,
                                    int                               childCount,
                                    std::function<void(bool)>         onChoice)
{
    const EditorTheme& th = *g_editorTheme;
    // Body: name + scope-stating sentence. The audit-confirmed framing is
    // "Delete '<name>' and its <N> children?" with direct-children count
    // (not full descendant count) — clearer mental model. Empty containers
    // never reach this modal (immediate delete); childCount is always > 0.
    std::vector<ModalBodyLine> body;
    {
        wchar_t line[256];
        const wchar_t* nameForBody = containerName.empty()
            ? L"this container" : containerName.c_str();
        if (childCount == 1) {
            _snwprintf_s(line, _TRUNCATE, L"Delete '%ls' and its 1 child?", nameForBody);
        } else {
            _snwprintf_s(line, _TRUNCATE, L"Delete '%ls' and its %d children?",
                       nameForBody, childCount);
        }
        body.push_back({line, th.textPrimary, false});
        body.push_back({L"This removes the container and everything inside it.",
                        th.textMuted, false});
    }

    // Pills. Both pills play the close-out tween (no DestroyWindow follows — editor
    // continues).
    std::vector<ModalPill> pills;
    pills.push_back({L"Delete", /*isPrimary=*/true,  /*playCloseOut=*/true});
    pills.push_back({L"Cancel", /*isPrimary=*/false, /*playCloseOut=*/true});

    // Translate int callback → bool (true = Delete confirmed, false = any
    // cancel path).
    auto wrapped = [cb = std::move(onChoice)](int idx) {
        if (cb) cb(idx == 0);
    };

    Editor_ShowModal_Generic(hwnd,
                              L"Delete container?",
                              std::move(body),
                              std::move(pills),
                              /*initialFocusIdx=*/1,
                              /*dismissIdx=*/1,
                              std::move(wrapped));
}

// ─── Lifecycle / input handlers ────────────────────────────────────────────

bool Editor_Modal_IsActive() {
    return s_active;
}

void Editor_Modal_StepAnim(float dt) {
    if (!s_active && s_openT <= 0.0f) return;
    const float target = s_closing ? 0.0f : 1.0f;
    s_openT = Editor_StepFade(s_openT, target, dt, EditorTiming::modalOpenSec);
    const int n = (int)s_pills.size();
    for (int i = 0; i < n; ++i) {
        const float hTarget = (!s_closing && s_hoverIdx == i)   ? 1.0f : 0.0f;
        s_pillHoverT[(size_t)i] = Editor_StepFade(
            s_pillHoverT[(size_t)i], hTarget, dt, EditorTiming::hoverFadeSec);
        const float pTarget = (!s_closing && s_pressedIdx == i && s_hoverIdx == i)
                              ? 1.0f : 0.0f;
        s_pillPressT[(size_t)i] = Editor_StepFade(
            s_pillPressT[(size_t)i], pTarget, dt, EditorTiming::pressFadeSec);
    }
    if (s_closing && s_openT <= 0.0f) {
        // Out-tween finished — fire any queued callback now, then deactivate.
        auto cb     = s_onChoice;
        const int   choice = s_pendingChoice;
        const bool  fire   = s_pendingFire;
        ResetState();
        if (fire && cb) cb(choice);
    }
}

// ─── Render ────────────────────────────────────────────────────────────────

void Editor_Modal_Render(float winW, float winH) {
    if (!g_rt || !g_dynBrush) return;
    if (s_openT <= 0.001f && !s_active) return;
    if (!g_fmtModalTitle || !g_fmtInspectorVal || !g_fmtPillCenter) return;

    const EditorTheme& th = *g_editorTheme;
    const float tFade = s_closing
        ? Editor_EaseOutCubic  (s_openT)
        : Editor_EaseInOutCubic(s_openT);
    auto alpha = [&](D2D1_COLOR_F c, float k) { c.a *= k; return c; };

    // Dim overlay.
    g_dynBrush->SetColor(D2D1::ColorF(0, 0, 0, kModalDimAlpha * tFade));
    g_rt->FillRectangle(D2D1_RECT_F{0, 0, winW, winH}, g_dynBrush);

    // Panel width: fixed, clamped for tiny windows. Height is content-driven
    // (Clay FIT) — never pinned. Window-drag re-centers via the full-window
    // root's center alignment.
    float panelW = kModalPanelW;
    if (panelW > winW - 32.0f) panelW = std::max(kModalPanelMinW, winW - 32.0f);

    const int n = (int)s_pills.size();

    // Strings → UTF-8 for Clay. These buffers MUST outlive Editor_Clay_End()
    // and the RectById read-back (Clay stores non-owning char* pointers).
    auto toU8 = [](const std::wstring& w) -> std::string {
        if (w.empty()) return std::string();
        const int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                             nullptr, 0, nullptr, nullptr);
        std::string s((size_t)(len > 0 ? len : 0), '\0');
        if (len > 0)
            WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                &s[0], len, nullptr, nullptr);
        return s;
    };
    auto cstr = [](const std::string& s) -> Clay_String {
        Clay_String cs{}; cs.isStaticallyAllocated = false;
        cs.length = (int32_t)s.size(); cs.chars = s.c_str(); return cs;
    };

    const std::string titleU8 = toU8(s_title);
    std::vector<std::string> bodyU8;  bodyU8.reserve(s_body.size());
    std::vector<std::string> bodyIds; bodyIds.reserve(s_body.size());
    for (size_t i = 0; i < s_body.size(); ++i) {
        bodyU8.push_back(toU8(s_body[i].text));
        bodyIds.push_back("modalBodyLine" + std::to_string(i));
    }
    std::vector<std::string> pillU8((size_t)n), pillIds((size_t)n);
    for (int i = 0; i < n; ++i) {
        pillU8[(size_t)i]  = toU8(s_pills[(size_t)i].label);
        pillIds[(size_t)i] = "modalPill" + std::to_string(i);
    }

    // ── Layout via Clay (calculator only — drawing happens below). A
    //    full-window root center-aligns the FIT-height panel, so Clay does
    //    the centering and RectById returns window-space rects. Spacing is
    //    token-only; pills FIT to MEASURED text (no glyph-width estimate). ──
    Editor_Clay_Begin(D2D1_RECT_F{ 0, 0, winW, winH });
    CLAY({ .id = CLAY_ID("modalScreen"),
           .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                   .height = CLAY_SIZING_GROW() },
                       .childAlignment = { .x = CLAY_ALIGN_X_CENTER,
                                           .y = CLAY_ALIGN_Y_CENTER } } }) {
        CLAY({ .id = CLAY_ID("modalPanel"),
               .layout = { .sizing = { .width  = CLAY_SIZING_FIXED(panelW),
                                       .height = CLAY_SIZING_FIT() },
                           .padding = CLAY_PADDING_ALL((uint16_t)kModalGutter),
                           .childGap = (uint16_t)kModalSectionGap,
                           .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
            // Title.
            if (!titleU8.empty()) {
                CLAY({ .id = CLAY_ID("modalTitle"),
                       .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                               .height = CLAY_SIZING_FIT() } } }) {
                    CLAY_TEXT(cstr(titleU8),
                              CLAY_TEXT_CONFIG({ .fontId   = EC_FONT_MODAL_TITLE,
                                                 .wrapMode = CLAY_TEXT_WRAP_NONE }));
                }
            }
            // Body — one flush-left column; every line shares the gutter edge.
            if (!bodyU8.empty()) {
                CLAY({ .id = CLAY_ID("modalBody"),
                       .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                               .height = CLAY_SIZING_FIT() },
                                   .childGap = (uint16_t)kModalBodyLineGap,
                                   .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
                    for (size_t i = 0; i < bodyU8.size(); ++i) {
                        CLAY({ .id = Clay_GetElementId(cstr(bodyIds[i])),
                               .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                                       .height = CLAY_SIZING_FIT() } } }) {
                            CLAY_TEXT(cstr(bodyU8[i]),
                                      CLAY_TEXT_CONFIG({ .fontId   = EC_FONT_MODAL_BODY,
                                                         .wrapMode = CLAY_TEXT_WRAP_NONE }));
                        }
                    }
                }
            }
            // Pill row — right-aligned cluster. Declared in REVERSE semantic
            // order so semantic pill 0 lands rightmost (matches focus/Enter
            // convention).
            CLAY({ .id = CLAY_ID("modalPills"),
                   .layout = { .sizing = { .width  = CLAY_SIZING_GROW(),
                                           .height = CLAY_SIZING_FIT() },
                               .childGap = (uint16_t)kModalPillGap,
                               .childAlignment = { .x = CLAY_ALIGN_X_RIGHT,
                                                   .y = CLAY_ALIGN_Y_CENTER },
                               .layoutDirection = CLAY_LEFT_TO_RIGHT } }) {
                for (int slot = 0; slot < n; ++slot) {
                    const int idx = (n - 1) - slot;
                    CLAY({ .id = Clay_GetElementId(cstr(pillIds[(size_t)idx])),
                           .layout = { .sizing = { .width  = CLAY_SIZING_FIT(kModalPillMinW),
                                                   .height = CLAY_SIZING_FIXED(kModalPillH) },
                                       .padding = { .left  = (uint16_t)kModalPillPadX,
                                                    .right = (uint16_t)kModalPillPadX },
                                       .childAlignment = { .x = CLAY_ALIGN_X_CENTER,
                                                           .y = CLAY_ALIGN_Y_CENTER } } }) {
                        CLAY_TEXT(cstr(pillU8[(size_t)idx]),
                                  CLAY_TEXT_CONFIG({ .fontId   = EC_FONT_PILL,
                                                     .wrapMode = CLAY_TEXT_WRAP_NONE }));
                    }
                }
            }
        }
    }
    Editor_Clay_End();

    // ── Draw from the computed geometry (window space). ──
    s_panelRect = Editor_Clay_RectById("modalPanel");

    Editor_DrawFloatingPanel(s_panelRect,
                             /*radius=*/EditorRadius::lg,
                             alpha(th.glassPanel, tFade),
                             alpha(th.floatingPanelEdge.solid, tFade),
                             /*shadowAlpha=*/tFade);

    // Title.
    if (!s_title.empty()) {
        g_dynBrush->SetColor(alpha(th.textPrimary, tFade));
        g_rt->DrawTextW(s_title.c_str(), (UINT32)s_title.size(),
                        g_fmtModalTitle, Editor_Clay_RectById("modalTitle"),
                        g_dynBrush);
    }

    // Body lines.
    for (size_t i = 0; i < s_body.size(); ++i) {
        g_dynBrush->SetColor(alpha(s_body[i].color, tFade));
        g_rt->DrawTextW(s_body[i].text.c_str(), (UINT32)s_body[i].text.size(),
                        g_fmtInspectorVal, Editor_Clay_RectById(bodyIds[i].c_str()),
                        g_dynBrush);
    }

    // Pills — bg + focus ring + label, in semantic order.
    for (int idx = 0; idx < n; ++idx) {
        const D2D1_RECT_F pr = Editor_Clay_RectById(pillIds[(size_t)idx].c_str());
        s_pillRects[(size_t)idx] = pr;
        const bool  isFocus = (s_focusIdx == idx);
        const float hoverT  = s_pillHoverT[(size_t)idx];
        const float pressT  = s_pillPressT[(size_t)idx];
        const ModalPill& pill = s_pills[(size_t)idx];

        // Pill body paint via Editor_PillButton_DrawBackground / SolidLerp —
        // primitive owns hover lerp + press darken/boost; modal selects the
        // primary-vs-neutral base. Label-rect depression stays caller-side.
        const D2D1_COLOR_F solidBase = pill.isPrimary ? th.primaryFill
                                                      : th.toolbarPillBg;
        const PillBackgroundSpec  pillSpec  = {
            pr, kModalPillRadius, PillVariant::SolidLerp,
            /*zeroAlphaIdle=*/false, /*paintActiveStroke=*/false,
            solidBase, th.toolbarPillHoverBg
        };
        const PillBackgroundState pillState = {
            hoverT, /*isActive=*/false, /*isDisabled=*/false, tFade, pressT
        };
        Editor_PillButton_DrawBackground(pillSpec, pillState, th);

        if (isFocus) {
            const D2D1_RECT_F fr = {pr.left  - kModalFocusOffset,
                                    pr.top   - kModalFocusOffset,
                                    pr.right + kModalFocusOffset,
                                    pr.bottom + kModalFocusOffset};
            const D2D1_ROUNDED_RECT frr = {fr,
                kModalPillRadius + kModalFocusOffset,
                kModalPillRadius + kModalFocusOffset};
            g_dynBrush->SetColor(alpha(th.inspectorAccent, tFade));
            g_rt->DrawRoundedRectangle(frr, g_dynBrush, kModalFocusStroke);
        }
        const float depressY = kModalPillPressDepressPx * pressT;
        const D2D1_RECT_F tr = {pr.left,  pr.top    + depressY,
                                pr.right, pr.bottom + depressY};
        const D2D1_COLOR_F pillText = pill.isPrimary ? th.primaryText
                                                     : th.toolbarPillText;
        g_dynBrush->SetColor(alpha(pillText, tFade));
        g_rt->DrawTextW(pill.label.c_str(), (UINT32)pill.label.size(),
                        g_fmtPillCenter, tr, g_dynBrush);
    }
}

// ─── Input handlers ────────────────────────────────────────────────────────

bool Editor_Modal_OnKeyDown(HWND hwnd, WPARAM wParam) {
    if (!s_active) return false;
    if (s_closing) return true;
    const int n = (int)s_pills.size();
    if (n == 0) return true;
    switch (wParam) {
    case VK_RETURN:
        FireChoice(s_focusIdx);
        return true;
    case VK_ESCAPE:
        FireChoice(s_dismissIdx);
        return true;
    case VK_TAB: {
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (shift) s_focusIdx = (s_focusIdx + n - 1) % n;
        else       s_focusIdx = (s_focusIdx + 1)     % n;
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    case VK_LEFT:
        s_focusIdx = (s_focusIdx + n - 1) % n;
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    case VK_RIGHT:
        s_focusIdx = (s_focusIdx + 1) % n;
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    return true;  // eat all other keys while modal is up
}

static int HitPillIdx(float px, float py) {
    const int n = (int)s_pillRects.size();
    for (int i = 0; i < n; ++i) {
        const D2D1_RECT_F& r = s_pillRects[(size_t)i];
        if (px >= r.left && px <= r.right &&
            py >= r.top  && py <= r.bottom) return i;
    }
    return -1;
}

bool Editor_Modal_OnLButtonDown(HWND hwnd, LPARAM lParam,
                                float /*winW*/, float /*winH*/) {
    if (!s_active) return false;
    if (s_closing) return true;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);
    const int hit = HitPillIdx(px, py);
    if (hit >= 0) {
        s_focusIdx   = hit;
        s_pressedIdx = hit;
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    const D2D1_RECT_F& pr = s_panelRect;
    const bool inPanel = (px >= pr.left && px <= pr.right &&
                          py >= pr.top  && py <= pr.bottom);
    if (!inPanel) {
        FireChoice(s_dismissIdx);
        return true;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    return true;
}

bool Editor_Modal_OnLButtonUp(HWND hwnd, LPARAM lParam,
                              float /*winW*/, float /*winH*/) {
    if (!s_active) return false;
    if (s_pressedIdx >= 0) {
        const int armed = s_pressedIdx;
        const float px  = (float)(int)(short)LOWORD(lParam);
        const float py  = (float)(int)(short)HIWORD(lParam);
        const int hit   = HitPillIdx(px, py);
        s_pressedIdx    = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit == armed && !s_closing) {
            FireChoice(armed);
        }
        return true;
    }
    return true;
}

bool Editor_Modal_OnMouseMove(HWND hwnd, LPARAM lParam,
                              float /*winW*/, float /*winH*/) {
    if (!s_active) return false;
    const float px = (float)(int)(short)LOWORD(lParam);
    const float py = (float)(int)(short)HIWORD(lParam);
    const int hit = HitPillIdx(px, py);
    if (hit != s_hoverIdx) {
        s_hoverIdx = hit;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return true;
}
