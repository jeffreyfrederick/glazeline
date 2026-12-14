// ────────────────────────────────────────────────────────────────────────────
// Glazeline — borderless-window NC chrome implementation. See editor_window_chrome.h for
// the cluster role + the future-home commentary for the at-work-area / maximize-toggle
// helpers reserved for the D3-ruled third caller.
//
// Promoted from main.cpp (RestoreFromMaximizedUnder Cursor body). N=2 consumers: main
// (existing WM_NCLBUTTONDOWN HTCAPTION handler at main.cpp) + the dock (3.6c
// WM_NCLBUTTONDOWN handler replacing the 3.3a swallow).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include "editor_window_chrome.h"

void Editor_RestoreFromMaximizedUnderCursor(HWND        hwnd,
                                              const RECT& preMaxRect,
                                              int         cursorScreenX,
                                              int         cursorScreenY)
{
    const int restoredW = preMaxRect.right  - preMaxRect.left;
    const int restoredH = preMaxRect.bottom - preMaxRect.top;
    if (restoredW <= 0 || restoredH <= 0) return;

    RECT cur; GetWindowRect(hwnd, &cur);
    const int maxW = cur.right - cur.left;
    if (maxW <= 0) return;

    // Proportional X — cursor sits at the same fractional X within the
    // restored window as it did within the maximized one. Fixed Y
    // (newY = cur.top) keeps the cursor at its current screen Y, which
    // (because the chrome strip starts at the window's top edge for
    // every borderless caller) places the cursor in the same chrome
    // pixel of the restored window. Simpler than a proportional Y
    // mapping and visually correct for our chrome layout.
    const float propX = (float)(cursorScreenX - cur.left) / (float)maxW;
    const int   newX  = cursorScreenX - (int)(propX * (float)restoredW);
    const int   newY  = cur.top;

    SetWindowPos(hwnd, nullptr, newX, newY, restoredW, restoredH,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

void Editor_ClampPosToWorkArea(int& x, int& y, int w, int h)
{
    RECT want = { x, y, x + w, y + h };
    HMONITOR hMon = MonitorFromRect(&want, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;
    const RECT& work = mi.rcWork;
    const int waW = work.right  - work.left;
    const int waH = work.bottom - work.top;
    if (w >= waW) {
        x = work.left;
    } else {
        if (x < work.left)      x = work.left;
        if (x + w > work.right) x = work.right - w;
    }
    if (h >= waH) {
        y = work.top;
    } else {
        if (y < work.top)        y = work.top;
        if (y + h > work.bottom) y = work.bottom - h;
    }
}
