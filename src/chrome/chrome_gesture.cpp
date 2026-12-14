// ────────────────────────────────────────────────────────────────────────────
// Glazeline — chrome runtime: GESTURE CORE (implementation)
// See chrome_gesture.h for the design rationale and amendment refs.
// Dormant in Relay A: no surface registers any region yet.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "chrome_gesture.h"

#include <windows.h>
#include <cstdio>     // swprintf_s
#include <cstring>    // strcmp
#include <map>

#if defined(_MSC_VER)
#include <intrin.h>   // _ReturnAddress
#endif

// Reuse the existing inspector trace channel (editor_inspector.cpp owns
// the env-probe + file-sink) — same shape as chrome_layout.cpp.
extern bool Editor_InspectorTraceEnabled();
extern void Editor_InspectorTrace(const wchar_t* line);

namespace Chrome {

namespace {

// Per-HWND dispatcher state (amendment A4 — per-HWND map; the picker and U3b popup coexist
// as live surfaces).
struct DispatcherState {
    LayoutResult                layout;       // captured at registration
    std::vector<GestureRegion>  regions;      // post-A7 filtering
    int                         activeIdx = -1;  // index into regions; -1 = none
    bool                        captureHeld = false;
};
// std::map (sorted, stable iterators) so we can safely erase a state while another HWND's
// state is alive. Lookups are O(log N) where N is the number of live chrome surfaces (≤ 4
// in practice: picker + popup + dock + main — though only the picker and U3b are runtime
// clients).
static std::map<HWND, DispatcherState> s_dispatchers;

DispatcherState* StateFor(HWND hwnd) {
    auto it = s_dispatchers.find(hwnd);
    return (it == s_dispatchers.end()) ? nullptr : &it->second;
}

bool PtInRect(POINT pt, D2D1_RECT_F r) {
    const float x = (float)pt.x, y = (float)pt.y;
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

const D2D1_RECT_F* FindRectByName(const LayoutResult& layout,
                                   const char* name) {
    if (!name) return nullptr;
    for (const auto& nr : layout.rects)
        if (nr.name && std::strcmp(nr.name, name) == 0) return &nr.rect;
    return nullptr;
}

// LOUD-on-miss helper for A7 — emits the registration failure with the
// orphaned region name + all published rect names (truncated). Same
// shape as Chrome_RectByName's miss path.
void EmitOrphanedRegionTrace(const char* badName,
                             const LayoutResult& layout,
                             void* callerAddr) {
    wchar_t avail[768];
    avail[0] = L'\0';
    int len = 0;
    for (size_t i = 0; i < layout.rects.size(); ++i) {
        int written = swprintf_s(avail + len, 768 - len,
            i == 0 ? L"%hs" : L" / %hs",
            layout.rects[i].name ? layout.rects[i].name : "<null>");
        if (written < 0) break;
        len += written;
        if (len >= 700) {
            swprintf_s(avail + len, 768 - len, L" /...");
            break;
        }
    }
    wchar_t tb[1024];
    _snwprintf_s(tb, _TRUNCATE,
        L"[chrome] region-orphaned name=%hs caller=%p available=%ls\n",
        badName ? badName : "<null>", callerAddr, avail);
    if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(tb);
    OutputDebugStringW(tb);
}

// Capture management — centralized so every exit path runs the same code.
void AcquireCapture(HWND hwnd, DispatcherState& s) {
    if (!s.captureHeld) {
        SetCapture(hwnd);
        s.captureHeld = true;
    }
}
void ReleaseCaptureIfHeld(HWND hwnd, DispatcherState& s) {
    if (s.captureHeld) {
        if (GetCapture() == hwnd) ReleaseCapture();
        s.captureHeld = false;
    }
}

// Cancel the active drag (if any). Calls the active region's onCancel,
// releases capture, clears active index. Called by Chrome_OnCancel,
// Chrome_ResetHwnd, and Chrome_RegisterRegions (replacing prior state).
void CancelActiveDrag(HWND hwnd, DispatcherState& s) {
    if (s.activeIdx >= 0 && s.activeIdx < (int)s.regions.size()) {
        const auto& r = s.regions[(size_t)s.activeIdx];
        if (r.onCancel) r.onCancel();
    }
    s.activeIdx = -1;
    ReleaseCaptureIfHeld(hwnd, s);
}

}  // anonymous namespace

// ─── Chrome_RegisterRegions — A7 guarantee point ──────────────────────────
void Chrome_RegisterRegions(HWND hwnd,
                             const LayoutResult& layout,
                             std::vector<GestureRegion> regions) {
    void* callerAddr = nullptr;
#if defined(_MSC_VER)
    callerAddr = _ReturnAddress();
#endif

    // A7 — filter regions against published rect names. Debug asserts on
    // the FIRST mismatch; release drops the orphan and keeps the rest.
    std::vector<GestureRegion> kept;
    kept.reserve(regions.size());
    for (auto& r : regions) {
        if (FindRectByName(layout, r.name) != nullptr) {
            kept.push_back(std::move(r));
            continue;
        }
        EmitOrphanedRegionTrace(r.name, layout, callerAddr);
#ifdef _DEBUG
        __debugbreak();  // declaration-implies-dispatch violation.
#endif
        // Release: drop the orphan; continue with the next.
    }

    // Relay B2 — preserve active drag across re-registration when the same region NAME
    // persists in the new list. Walk-per-paint (amendment A3) re-registers regions on every
    // frame, so destroying the active drag on every paint would make every move event
    // Passthrough as soon as the first paint after onDown runs — i.e., drags would be
    // limited to ONE move tick. The mapping by name gives idempotent re-registration when
    // the layout walk produced the same regions, and cleanly cancels when the active
    // region's name is no longer in the layout (e.g., the user triggered a mode switch
    // mid-drag and the region went away).
    int  newActiveIdx     = -1;
    bool preserveCapture  = false;
    if (auto* prev = StateFor(hwnd)) {
        if (prev->activeIdx >= 0 &&
            prev->activeIdx < (int)prev->regions.size()) {
            const char* activeName =
                prev->regions[(size_t)prev->activeIdx].name;
            if (activeName) {
                for (size_t i = 0; i < kept.size(); ++i) {
                    if (kept[i].name &&
                        std::strcmp(kept[i].name, activeName) == 0) {
                        newActiveIdx    = (int)i;
                        preserveCapture = prev->captureHeld;
                        break;
                    }
                }
            }
            if (newActiveIdx < 0) {
                // Active region's name disappeared from the new list —
                // cancel the drag (region's onCancel fires, OS capture
                // released).
                CancelActiveDrag(hwnd, *prev);
            }
        }
    }

    DispatcherState& s = s_dispatchers[hwnd];
    s.layout      = layout;
    s.regions     = std::move(kept);
    s.activeIdx   = newActiveIdx;
    s.captureHeld = preserveCapture;
}

bool Chrome_HasState(HWND hwnd) {
    return s_dispatchers.find(hwnd) != s_dispatchers.end();
}

void Chrome_ResetHwnd(HWND hwnd) {
    if (auto* s = StateFor(hwnd)) {
        CancelActiveDrag(hwnd, *s);
    }
    s_dispatchers.erase(hwnd);
}

// ─── Event entry points ──────────────────────────────────────────────────

GestureResult Chrome_OnLButtonDown(HWND hwnd, POINT pt) {
    DispatcherState* s = StateFor(hwnd);
    if (!s) return GestureResult::Passthrough;

    // Walk regions in registration order. Ignore continues to the next.
    for (size_t i = 0; i < s->regions.size(); ++i) {
        const GestureRegion& r = s->regions[i];
        const D2D1_RECT_F* rect = FindRectByName(s->layout, r.name);
        // A7 guarantee made rect non-null at registration; the find here
        // is a safety belt for the (impossible) post-registration drift
        // case. Treated as Ignore.
        if (!rect || !PtInRect(pt, *rect)) continue;
        if (!r.onDown) continue;  // null onDown == Ignore by convention.

        const D2D1_POINT_2F p = {(float)pt.x, (float)pt.y};
        const GestureVerdict v = r.onDown(p);
        switch (v) {
            case GestureVerdict::Ignore:
                continue;  // try the next region.
            case GestureVerdict::Consume:
                // Tap mode: the up phase needs to know which region
                // claimed the down so onUp fires correctly. Reuse
                // activeIdx for this purpose; no capture acquired.
                s->activeIdx = (int)i;
                return GestureResult::Consumed;
            case GestureVerdict::BeginDrag:
                s->activeIdx = (int)i;
                AcquireCapture(hwnd, *s);
                return GestureResult::Consumed;
        }
    }
    return GestureResult::Passthrough;
}

GestureResult Chrome_OnMouseMove(HWND hwnd, POINT pt) {
    DispatcherState* s = StateFor(hwnd);
    if (!s || s->activeIdx < 0) return GestureResult::Passthrough;
    // Only fire onMove when capture is held (i.e., BeginDrag claimed the
    // down). Tap mode (Consume) leaves activeIdx set but captureHeld
    // false — no movement dispatch in tap mode (matches user-visible
    // expectation: a tap doesn't track movement).
    if (!s->captureHeld) return GestureResult::Consumed;

    const GestureRegion& r = s->regions[(size_t)s->activeIdx];
    if (r.onMove) {
        const D2D1_POINT_2F p = {(float)pt.x, (float)pt.y};
        r.onMove(p);
    }
    return GestureResult::Consumed;
}

GestureResult Chrome_OnLButtonUp(HWND hwnd, POINT pt) {
    DispatcherState* s = StateFor(hwnd);
    if (!s || s->activeIdx < 0) return GestureResult::Passthrough;

    const GestureRegion& r = s->regions[(size_t)s->activeIdx];
    if (r.onUp) {
        const D2D1_POINT_2F p = {(float)pt.x, (float)pt.y};
        r.onUp(p);
    }
    s->activeIdx = -1;
    ReleaseCaptureIfHeld(hwnd, *s);
    return GestureResult::Consumed;
}

void Chrome_OnCancel(HWND hwnd) {
    DispatcherState* s = StateFor(hwnd);
    if (!s) return;
    CancelActiveDrag(hwnd, *s);
}

// ─── Synthetic-input entry points (CR-HARNESS) ────────────────────────────
//
// Run the SAME lifecycle as Chrome_OnLButtonDown / OnMouseMove /
// OnLButtonUp. The only divergence from a real-input sequence is that
// we don't go through Win32 SetCapture — the synthetic path tracks
// captureHeld in DispatcherState the same way, but doesn't call SetCapture
// against the actual OS (the scenario doesn't have a real mouse to
// route). Subsequent Chrome_OnXxx calls observe the same activeIdx +
// captureHeld state, so real and synthetic events compose deterministically.

namespace {
// Find a region by name (no rect check — used by inject; the rect check
// is the real-input lifecycle's job).
int FindRegionIndex(const DispatcherState& s, const char* name) {
    if (!name) return -1;
    for (size_t i = 0; i < s.regions.size(); ++i) {
        if (s.regions[i].name &&
            std::strcmp(s.regions[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}
}  // anonymous namespace

void Chrome_Inject_Click(HWND hwnd, const char* regionName, POINT pt) {
    DispatcherState* s = StateFor(hwnd);
    if (!s) return;
    const int idx = FindRegionIndex(*s, regionName);
    if (idx < 0) return;
    const GestureRegion& r = s->regions[(size_t)idx];
    if (!r.onDown) return;
    const D2D1_POINT_2F p = {(float)pt.x, (float)pt.y};
    const GestureVerdict v = r.onDown(p);
    if (v == GestureVerdict::Ignore) return;
    s->activeIdx = idx;
    if (v == GestureVerdict::BeginDrag) {
        // Set the flag without touching the OS capture — the scenario
        // doesn't drive real input.
        s->captureHeld = true;
    }
    // Tap mode (Consume) AND BeginDrag both run onUp with the same pt.
    if (r.onUp) r.onUp(p);
    s->activeIdx = -1;
    s->captureHeld = false;
}

void Chrome_Inject_Drag(HWND hwnd, const char* regionName,
                         POINT down,
                         const std::vector<POINT>& mids,
                         POINT up) {
    DispatcherState* s = StateFor(hwnd);
    if (!s) return;
    const int idx = FindRegionIndex(*s, regionName);
    if (idx < 0) return;
    const GestureRegion& r = s->regions[(size_t)idx];
    if (!r.onDown) return;
    const D2D1_POINT_2F pDown = {(float)down.x, (float)down.y};
    const GestureVerdict v = r.onDown(pDown);
    if (v != GestureVerdict::BeginDrag) return;  // not a drag — drop mids/up.

    s->activeIdx   = idx;
    s->captureHeld = true;
    for (const POINT& m : mids) {
        if (r.onMove) {
            const D2D1_POINT_2F pm = {(float)m.x, (float)m.y};
            r.onMove(pm);
        }
    }
    if (r.onUp) {
        const D2D1_POINT_2F pUp = {(float)up.x, (float)up.y};
        r.onUp(pUp);
    }
    s->activeIdx   = -1;
    s->captureHeld = false;
}

}  // namespace Chrome
