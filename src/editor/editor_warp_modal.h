// ────────────────────────────────────────────────────────────────────────────
// Glazeline — cross-surface two-rect warp primitive.
//
// Promoted from editor_content_panel.cpp's private warp at the N=2 trigger (content panel
// today + dock c2 consumer arriving in 3.5 c2). Pre-flagged at editor_content_panel.h —
// "Project N=2 promotion discipline ... when a second consumer materializes, promote the
// private warp helpers to a shared file editor_warp_modal.{h,cpp}".
//
// ─── Mechanism (DECISION-A amendment, ────────────────────────
// Both consumers (panel and dock c2) render the warp visuals INTO MAIN's EXISTING RENDER
// TARGET — there is no overlay window. The in-main-RT pattern is the shared mechanism for
// the dock c2 consumer and every future cross-window dock-style warp.
//
// Limitation: in-main-RT warps only work when both source and destination rects fit inside
// main's client area. Today's MVP dest (720×520 centered over main) fits cleanly. If a
// future consumer wants a warp that escapes main's client (overlapping desktop edges,
// multi-monitor span), the overlay path can return as a follow-up — but the in-main-RT
// pattern is the default and the overlay ships only when forced.
//
// ─── State machine ──────────────────────────────────────────────────────
//   Inactive --Start--> Opening
//                          | --StepAnim T→1--> Open
//                                                | --RequestClose--> Closing
//                                                                       | --StepAnim T→0--> Inactive
//
//   RequestClose from Opening: enters Closing with T snapped to 1.0 (the
//   panel's existing pre-promotion behavior — close starts from "fully
//   open" regardless of how far the open got). Reversing from current T
//   is a future enhancement, not in the c1 contract.
//
//   Start with skipWarp=true: enters Open directly; T=1.0; onOpenStart
//   and onOpenComplete fire back-to-back. RequestClose under
//   skipWarp=true: onCloseStart + onCloseComplete fire back-to-back;
//   state goes Inactive. skipWarp pre-provisions
//   DockWindowDescriptor::skipWarp (the Preferences N=2 consumer).
//
//   ForceInactive: defensive snap to Inactive without running the close
//   animation, BYPASSING onCloseStart. onCloseComplete still fires so
//   the consumer can tear down its state. Used for out-of-band
//   cancellations — the panel's "zone vanished" defensive auto-dismiss
//   is the canonical example.
//
// ─── Driver responsibilities ────────────────────────────────────────────
// The module owns: state enum, T value, source/dest rects, transition triggers, callback
// dispatch. It does NOT paint — each consumer renders its own warp visuals (via the
// consumer's existing Render call), querying GetState / GetT / GetSourceRect / GetDestRect
// as needed. The Editor_LerpRect + Editor_EaseOutCubic helpers in editor_constants.h are
// sufficient for the lerp; no helper is added here so consumers can pick either curve and
// cache results their own way.
//
// ─── Timing ─────────────────────────────────────────────────────────────
// EditorTiming::warpOpenSec (0.30s) for Opening; warpCloseSec (0.30s) for Closing. Shared
// across the panel and the dock c2 consumer per the original 3.1 DECISION-A.
//
// ─── Singleton ──────────────────────────────────────────────────────────
// The module holds a single warp session — Start while active returns false
// (drop-on-double-show, mirrors the modal / popup / picker / panel convention). Only one
// consumer animates at a time; disambiguation between consumers is the caller's
// responsibility (the panel checks Editor_ContentPanel_IsActive; the dock c2 will check
// Editor_DockWindow_IsOpen).
//
// ─── Threading ──────────────────────────────────────────────────────────
// UI thread only. State is not synchronized.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <functional>

#include <d2d1.h>

enum class WarpState { Inactive, Opening, Open, Closing };

struct WarpHandles {
    // Fires inside Start when state transitions Inactive → Opening (or
    // Inactive → Open when skipWarp=true). Consumer captures source-side
    // content — the panel calls CaptureWarpBitmap here, snapshotting its
    // composed body into a same-device CompatibleRenderTarget bitmap.
    std::function<void()> onOpenStart;

    // Fires when StepAnim drives T to 1.0 (Opening → Open) or inside
    // Start when skipWarp=true. Consumer releases temporary capture
    // resources and signals "fully open" — the panel releases its
    // s_warpBitmap ComPtrs here so live render takes over.
    std::function<void()> onOpenComplete;

    // Fires inside RequestClose when state transitions Open → Closing
    // (or Opening → Closing — the snap-to-1.0 case). Consumer re-captures
    // content for the reverse animation — the panel calls
    // CaptureWarpBitmap here so the close animation reflects any edits
    // made during Open. The dock c2 consumer will re-capture its dock
    // surface via the same hook.
    std::function<void()> onCloseStart;

    // Fires when StepAnim drives T to 0.0 (Closing → Inactive), or
    // inside RequestClose when skipWarp=true, or inside ForceInactive.
    // Consumer tears down consumer-side state — the panel clears its
    // zone identity / edit backups / undo stacks here. For the dock c2
    // consumer, this is where the 3.1 close-ordering rule fires
    // (EnableWindow TRUE → SetActiveWindow → ReleaseContext → Destroy).
    std::function<void()> onCloseComplete;

    // Esc-mid-warp policy. Controls RequestClose behavior when state is Opening (T
    // mid-flight):
    //   • false (DEFAULT, panel posture preserved from c1): RequestClose snaps T to 1.0 and
    //     enters Closing — close animates from "fully open" regardless of how far the open
    //     got. Visible snap when close fires before T ≈ 1.
    //   • true (dock c2 posture): RequestClose KEEPS the current T and enters Closing —
    //     StepAnim then drives T from its current value down to 0. Smooth reverse, no
    //     visible snap.
    // Set per-consumer at Start; panel passes false (c1 byte-identical), dock c2 passes
    // true (Esc/Cancel mid-warp reverses smoothly).
    bool reverseOnMidFlightClose = false;
};

// Start a warp session. Returns false if a session is already active
// (drop-on-double-show). Stores the handles by value (callbacks copied),
// the source + dest rects, and the skipWarp flag for the session
// lifetime. Source rect is consumer-coordinate-space (the panel passes
// canvas-space; the dock c2 consumer will pass main-client-space). Dest
// rect is the same space (panel passes window-space; dock c2 passes
// main-client-space at the position where the dock will appear under
// its centered placement).
bool Editor_Warp_Start(const WarpHandles& handles,
                        D2D1_RECT_F        sourceRect,
                        D2D1_RECT_F        destRect,
                        bool               skipWarp);

// Request a close. No-op if state is Inactive or Closing. Under
// skipWarp=true (set at Start), fires both close callbacks and snaps
// to Inactive; otherwise transitions to Closing with T snapped to 1.0
// and fires onCloseStart.
void Editor_Warp_RequestClose();

// Defensive snap to Inactive without running the close animation,
// BYPASSING onCloseStart (no re-capture). onCloseComplete still fires
// so the consumer can tear down its state. Out-of-band cancellation
// path — the panel's "zone vanished" defensive auto-dismiss is the
// canonical example.
void Editor_Warp_ForceInactive();

// Per-frame step. dt is wall-clock seconds since the last call. Drives
// T toward its target (1.0 in Opening, 0.0 in Closing). Fires the
// appropriate completion callback at the target. No-op in Inactive /
// Open states.
void Editor_Warp_StepAnim(float dt);

// Read accessors — consumers query these from their Render path.
WarpState   Editor_Warp_GetState();
float       Editor_Warp_GetT();
D2D1_RECT_F Editor_Warp_GetSourceRect();
D2D1_RECT_F Editor_Warp_GetDestRect();

// Update the destination rect mid-session. The panel calls this each
// frame during Open state (window resize → recompute dest). The dock c2
// consumer will use it too if main client resizes while the dock is
// open. Safe to call from any state; takes effect on the next paint.
void Editor_Warp_SetDestRect(D2D1_RECT_F destRect);
