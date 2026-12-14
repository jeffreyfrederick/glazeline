// ────────────────────────────────────────────────────────────────────────────
// Glazeline — editor_warp_modal implementation. See editor_warp_modal.h for the state
// machine + callback contract.
//
// Promoted from editor_content_panel.cpp (N=2 trigger: content panel + dock c2 consumer
// arriving same slice). The module's body is the panel's original Enter* lifecycle helpers
// + StepAnim driver rewritten as a consumer-agnostic state machine. No paint code —
// consumers query state + T + rects from their existing Render path and paint via their own
// render context.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_warp_modal.h"

#include "editor_constants.h"       // Editor_StepFade (the T driver)
#include "editor_design_system.h"   // EditorTiming::warpOpenSec / warpCloseSec

namespace {

WarpState    s_state      = WarpState::Inactive;
WarpHandles  s_handles;
D2D1_RECT_F  s_sourceRect = {};
D2D1_RECT_F  s_destRect   = {};
float        s_warpT      = 0.0f;
bool         s_skipWarp   = false;

}  // namespace

bool Editor_Warp_Start(const WarpHandles& handles,
                        D2D1_RECT_F sourceRect,
                        D2D1_RECT_F destRect,
                        bool skipWarp)
{
    if (s_state != WarpState::Inactive) return false;
    s_handles    = handles;
    s_sourceRect = sourceRect;
    s_destRect   = destRect;
    s_skipWarp   = skipWarp;
    if (skipWarp) {
        // Jump straight to Open. Both callbacks fire back-to-back so the
        // consumer's onOpenComplete cleanup (release-capture etc.) lands
        // immediately after the capture-side onOpenStart hook.
        s_state = WarpState::Open;
        s_warpT = 1.0f;
        if (s_handles.onOpenStart)    s_handles.onOpenStart();
        if (s_handles.onOpenComplete) s_handles.onOpenComplete();
    } else {
        s_state = WarpState::Opening;
        s_warpT = 0.0f;
        if (s_handles.onOpenStart) s_handles.onOpenStart();
    }
    return true;
}

void Editor_Warp_RequestClose() {
    // Drop-on-double-close / drop-from-Inactive — no-op outside the active
    // open path. Identical guard to the panel's pre-promotion CloseRequest
    // at editor_content_panel.cpp's :1750-1754.
    if (s_state != WarpState::Open && s_state != WarpState::Opening) return;
    if (s_skipWarp) {
        if (s_handles.onCloseStart)    s_handles.onCloseStart();
        s_state = WarpState::Inactive;
        s_warpT = 0.0f;
        if (s_handles.onCloseComplete) s_handles.onCloseComplete();
        return;
    }
    // Mid-flight close policy. From Opening: either snap T to 1.0 (panel posture, preserves
    // c1 behavior) or keep current T (dock posture, smooth reverse). From Open: T is
    // already 1.0, the branch is moot.
    if (s_state == WarpState::Opening && !s_handles.reverseOnMidFlightClose) {
        s_warpT = 1.0f;
    }
    s_state = WarpState::Closing;
    if (s_handles.onCloseStart) s_handles.onCloseStart();
}

void Editor_Warp_ForceInactive() {
    if (s_state == WarpState::Inactive) return;
    s_state = WarpState::Inactive;
    s_warpT = 0.0f;
    if (s_handles.onCloseComplete) s_handles.onCloseComplete();
}

void Editor_Warp_StepAnim(float dt) {
    if (s_state == WarpState::Opening) {
        s_warpT = Editor_StepFade(s_warpT, 1.0f, dt, EditorTiming::warpOpenSec);
        if (s_warpT >= 0.999f) {
            s_state = WarpState::Open;
            s_warpT = 1.0f;
            if (s_handles.onOpenComplete) s_handles.onOpenComplete();
        }
    } else if (s_state == WarpState::Closing) {
        s_warpT = Editor_StepFade(s_warpT, 0.0f, dt, EditorTiming::warpCloseSec);
        if (s_warpT <= 0.001f) {
            s_state = WarpState::Inactive;
            s_warpT = 0.0f;
            if (s_handles.onCloseComplete) s_handles.onCloseComplete();
        }
    }
}

WarpState   Editor_Warp_GetState()      { return s_state; }
float       Editor_Warp_GetT()          { return s_warpT; }
D2D1_RECT_F Editor_Warp_GetSourceRect() { return s_sourceRect; }
D2D1_RECT_F Editor_Warp_GetDestRect()   { return s_destRect; }

void Editor_Warp_SetDestRect(D2D1_RECT_F destRect) {
    s_destRect = destRect;
}
