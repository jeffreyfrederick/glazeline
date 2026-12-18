// ────────────────────────────────────────────────────────────────────────────
// Glazeline — cross-cutting editor motion / interaction constants.
//
// named so cross-surface tuning lives in one place. Hover settles faster than select on
// purpose — quick rect-to-rect tracking shouldn't feel mushy, but selection should feel
// deliberate.
//
// extracted from main.cpp. This header is intentionally minimal — only constants genuinely
// shared across multiple editor modules live here. Module-specific constants (shell
// reserves, viewport pads, inspector/toolbar/rail metrics) stay file-local until their
// owning module migrates.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <algorithm>

#include <d2d1.h>

// kEditorHoverFadeSec / kEditorSelectFadeSec / kSelectionPulseRate retired — now source the
// foundation tokens EditorTiming::editorHoverFadeSec / editorSelectFadeSec /
// selectionPulseRate (identical values; foundation namespace had zero consumers, was the
// natural canonical home).
//
// kSelectionPulseAmp / kSelectionPulseBase stay file-local — STRICTNESS- RULE EXCEPTION
// (animation ratios specific to the halo's pulse shape; no foundation token sized for these
// halo-specific magnitudes).
static constexpr float  kSelectionPulseAmp     = 0.12f;   // amplitude around 0.88
static constexpr float  kSelectionPulseBase    = 0.88f;
static constexpr float  kEditorSnapGridPx      = 8.0f;    // resize snap quantum
// neighbor-edge resize-snap threshold (canvas-px). Strictly less than kEditorSnapGridPx (8)
// so edge-snap engages WITHIN a single grid step — when edge-snap fires, the grid-snap line
// is gated off, and the engaged window never overlaps a grid boundary that would otherwise
// quantize the snapped edge away.
static constexpr float  kEditorResizeSnapPx    = 6.0f;    // canvas-px
static constexpr float  kEditorPanelRadius     = 6.0f;    // rounded-panel default
static constexpr int    kEditorSelectGlowRings = 4;       // halo expansion steps

// / 3m-i / 3n-i — drag-time visual affordances.
//   • Phantom outline at the pre-drag anchor: 2.0px stroke at 0.55 alpha (3m-i boost from
//     the 3m baseline of 1.5px @ 0.30 alpha — user eyeball showed the original outline was
//     perceptually too subtle against the neutral-900 editor panel). Width sits between the
//     hover-ghost 1.5px stroke and the selection-outer 3.0px stroke, so the phantom reads
//     as its own visual category — not a hover, not a selection. Stays at anchor as the
//     ghost-rect geometry signal.
//   • Anchor dim alpha (3n-i repurpose of kEditorDragDimAlpha): 0.85 BLACK overlay painted
//     INSIDE the anchor rect, dimming whatever sibling now occupies that slot. The two
//     re-tunes reinforced the perceptual asymmetry note: anchor (BLACK-over-near-black) and
//     destination (WHITE-over-near-black) have different luminance-contrast budgets despite
//     painting against the same baseline, so their alphas correctly diverge (anchor 0.85,
//     destination 0.20 — see destination doc-block below for the 0.08 → 0.20 follow-up #3
//     tune that completed the pair).
//   • Destination bright alpha (3n-i repurpose of kEditorDragPhantomFillAlpha): 0.20 WHITE
//     overlay painted on TOP of the dragged zone's bg+content render at its compiled
//     (post-mutation) position. Reads as "to here, landing." Constant name predates the
//     inversion — kept as-is to avoid rename churn; the numeric magnitude no longer matches
//     the anchor (it was 0.08 when 3n-i shipped, when both sides shared the 3m-era 0.08
//     phantom-fill magnitude). The asymmetric-budget hypothesis from follow-up #2 still
//     holds — anchor 0.85 and destination 0.20 sit at ~4.25× ratio, well below the
//     hypothesis's 10× ceiling because destination only needs to read "actively lifted" to
//     balance the anchor's "much darker," not to match its absolute perceptual magnitude.
static constexpr float  kEditorDragPhantomAlpha     = 0.55f;
static constexpr float  kEditorDragPhantomFillAlpha = 0.20f;
static constexpr float  kEditorDragDimAlpha         = 0.85f;
static constexpr float  kEditorDragPhantomStroke    = 2.0f;
// V15-2.2 — full-content ghost-clone layer opacity. PushLayer alpha applied to the entire
// ghost render (bg + content) at the cursor position. 0.75 keeps the dragged zone's content
// readable while marking it as a "moving copy" rather than the live composition. Lower
// values (~0.55) read as more spectral; higher (~0.85) start competing visually with the
// underlying placeholder slot. Drop-shadow alpha at main.cpp's FillRoundedRectangle
// (currently 0.35) should scale alongside if this value is tuned significantly.
static constexpr float  kEditorDragGhostOpacity     = 0.85f;

// V15-3 — minimum readable size for a layout-managed leaf zone after a cross-container
// drop (Fill children get what is left). Below this, the drop produces a strip too thin for the
// ticker content the leaf is expected to host (~broadcast 16-20px text + zone padding).
// V15-3 ships the constant DECLARATION ONLY — no consumer in this slice. V15-4 consumes at
// hit-test time in Editor_FindCrossContainerDest to reject drops that would push any
// sibling below this threshold (rejection predicate fires at drop-target qualification,
// preventing the commit before it lands so the user never sees an unreadable strip). 24px
// chosen from the V15 user-evidence boundary: the canonical 240×24 strip the user flagged
// as "rendered but visually broken" sits right at this threshold; below 24px is the
// rejection zone.
static constexpr float  kMinLeafReadableHeightPx    = 24.0f;

// V15-3.1 (revised) — drop-rejection flash color for the ghost. ARM 0 grep confirmed no
// pre-existing warning / error theme color in src/editor/* — introducing this constant as
// the canonical rejection signal. Reused for any future rejection-visual surface (V15-4
// invalid-target hover predicate, etc.) so the editor reads as one coherent rejection-color
// vocabulary across all drag affordances.
static constexpr D2D1_COLOR_F kEditorRejectionFlashColor =
    { 1.0f, 0.2f, 0.2f, 0.75f };

// V15-4b — hover-rejection tint pulse rhythm. Distinct from the V15-2.3 placeholder
// accept-target pulse (1.4s period, 0.20-0.60 alpha, WHITE): slower (2.0s) and dimmer (peak
// 0.45) so the rhythms read as different vocabularies — accept = "brisk + bright = active
// target," reject = "slower + dimmer = warning." Color is the primary distinguishing signal
// (red vs white); rhythm reinforces. g_animTime as canonical phase source (P15 + P21
// framework pay-down — same source as selection halo pulse and V15-2.3 placeholder pulse).
//
// Alpha computation: floor + amp * (sin(t * rate) + 1.0). With floor 0.20 and amp 0.125,
// the range maps from 0.20 (at sin=-1) to 0.20 + 0.25 = 0.45 (at sin=+1). Stays comfortably
// below the V15-2.3 accept pulse's 0.60 peak so the visual differentiation is clear when
// both are visible (mutually exclusive by state today, but the rhythm vocabulary remains
// distinct on inspection).
static constexpr double kRejectPulsePeriod = 0.5;
static constexpr double kRejectPulseRate   = 6.28318530717958647692 / kRejectPulsePeriod;
static constexpr float  kRejectPulseFloor  = 0.20f;
static constexpr float  kRejectPulseAmp    = 0.125f;

// ─── Shared editor animation primitives ────────────────────────────────────
// pure-math functions used by multiple editor surfaces (overlay halo fade, toolbar pill
// fade, tool rail tooltip, inspector slide-in, etc.). Kept inline-in-header — they're tiny
// and the compiler already inlined the `static inline` originals in main.cpp.

// Cubic ease-out: starts fast, settles gently. Used for hover/select fade-in.
inline float Editor_EaseOutCubic(float t)
{
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    const float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

// Cubic ease-in-out: slow start, accelerates through the middle, slow settle. Used for
// surfaces where the eye should catch the motion mid-animation rather than seeing it ~87%
// complete in the first half. Ease-out is preferred for "snap into place" (hover,
// selection); ease-in-out is preferred for "compose into being" (modal entry).
inline float Editor_EaseInOutCubic(float t)
{
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    if (t < 0.5f) {
        return 4.0f * t * t * t;
    }
    const float u = -2.0f * t + 2.0f;
    return 1.0f - u * u * u * 0.5f;
}

// component-wise lerp on a D2D1_RECT_F. Takes the already-eased parameter `t` (apply
// Editor_EaseOutCubic / EaseInOutCubic before calling — keeps easing-vs-lerp orthogonal so
// callers can pick either curve without an extra branch in here).
inline D2D1_RECT_F Editor_LerpRect(const D2D1_RECT_F& a, const D2D1_RECT_F& b, float t)
{
    return D2D1_RECT_F{
        a.left   + (b.left   - a.left  ) * t,
        a.top    + (b.top    - a.top   ) * t,
        a.right  + (b.right  - a.right ) * t,
        a.bottom + (b.bottom - a.bottom) * t,
    };
}

// The editor draws only when something changed or moves (main.cpp). Anything drawn this
// frame that moves on its own calls this so the next frame is drawn too. Editor code that
// calls it also gets the whole window redrawn next frame, not only the strip (see
// "Retained editor chrome" in main.cpp).
void Editor_KeepAnimating();

// The editor keeps its last full picture and, while nothing outside the strip changes,
// redraws only the strip region (main.cpp). Call this when something outside the strip
// changed without a window message: the next frame redraws the whole window. Every window
// message already does this for a while (see main.cpp), so input handlers need not call it.
void Editor_ChromeDirty();

// Step a fade value toward `target` at the given time-to-full rate. dt is the
// per-frame delta from Render. Symmetric in/out — call with target=1.0f for
// "fade in" and target=0.0f for "fade out".

inline float Editor_StepFade(float current, float target, float dt, float timeToFull)
{
    if (timeToFull <= 0.0f) return target;
    const float step = dt / timeToFull;
    float next = current;
    if (target > current) next = std::min(1.0f, current + step);
    if (target < current) next = std::max(0.0f, current - step);
    if (next != target) Editor_KeepAnimating();   // still on its way
    return next;
}

// Another program (Windows' clipboard history, a clipboard manager) can hold the clipboard
// for a moment right after any copy, and OpenClipboard then fails. Retry briefly before
// giving up, so Copy and Paste don't silently do nothing.
static constexpr int   kClipboardOpenTries    = 10;
static constexpr DWORD kClipboardRetryMs      = 10;      // 10 x 10 ms = at most 100 ms

inline bool Editor_OpenClipboard(HWND hwnd)
{
    for (int i = 0; i < kClipboardOpenTries; ++i) {
        if (OpenClipboard(hwnd)) return true;
        Sleep(kClipboardRetryMs);
    }
    return false;
}
