// Content mode: the editor's second mode (Design / Content / Data on the top bar).
//
// Content mode spreads the content panel (editor_content_panel) over the main window's three
// columns, for one zone: the selected zone, else the first zone with content. The middle
// shows the real strip at actual size, held on the slide being edited. The panel edits the
// content file's slides; its Timing card changes the active layout's timing for the zone's
// role. Leaving, or switching to another zone, with unsaved content or Timing changes asks
// once: Save / Don't save / Cancel, for both. Changes another program makes
// to the content file show at once, except while there are unsaved edits; those reloads wait
// until the edits are saved or discarded.
#pragma once

#include <windows.h>
#include <d2d1.h>

#include <functional>
#include <string>
#include <vector>

struct Zone;

enum class EditorView { Design, Content };
extern EditorView g_editorView;

inline bool Editor_ContentMode_IsActive() { return g_editorView == EditorView::Content; }

// Switch to Content mode. False (and nothing changes) outside the editor, or when the layout
// has no zone to show.
bool Editor_ContentMode_Enter(HWND hwnd);

// Back to Design. With unsaved content or Timing changes this asks first (Save writes the
// content and the layout; Don't save puts both back); `then` runs once Content mode has
// closed (not on Cancel, nor when saving fails).
void Editor_ContentMode_Leave(HWND hwnd, std::function<void()> then);

// The zone being edited went away (profile switch, layout reload): close without asking,
// dropping unsaved content changes (Timing changes stay as unsaved layout changes). Input
// context only (re-runs layout).
void Editor_ContentMode_Drop(HWND hwnd);

// Edit another zone's content (asks first when there are unsaved content or Timing changes).
void Editor_ContentMode_SwitchZone(HWND hwnd, const std::wstring& zoneId);

// Back to Design with `zoneId` selected and its Motion card open (asks first, as Leave).
void Editor_ContentMode_OpenMotion(HWND hwnd, const std::wstring& zoneId);

// A top bar or menu command while in Content mode. True when it was handled here; false
// leaves it to the normal dispatcher (Save all also saves the layouts there).
bool Editor_ContentMode_OnCommand(HWND hwnd, int cmd);

// File > Discard changes: asks, then returns the content and Timing to the last save and
// stays on the zone. Only on the File menu while in Content mode, and only live with unsaved
// content or Timing changes.
static constexpr int kCmdContentDiscard = 22;

// Test trace of the File menu's state as it opens in Content mode.
void Editor_ContentMode_TraceFileMenu();

// Reloads of the content file, around the frame's pickup. Before: hold reloads while there
// are unsaved edits, let them run again (re-reading the file if it changed) once there are
// none. After: a reload was applied; the panel moves to the new content.
void Editor_ContentMode_BeforeReload();
void Editor_ContentMode_AfterReload();

// The middle column the mode takes over (tool row top to canvas bottom).
D2D1_RECT_F Editor_ContentMode_HostRect(float winW, float winH);

// Draw the mode in two passes around the strip. The backdrop (glass) returns where the strip
// goes and the canvas transform that puts the edited zone in view there; false when the
// strip is out of view. Then the columns' contents.
bool Editor_ContentMode_RenderBackdrop(float winW, float winH, float fade, float canvasW,
                                       float canvasH, D2D1_RECT_F& stripClip,
                                       D2D1_POINT_2F& canvasOrigin);
void Editor_ContentMode_Render(float winW, float winH, float fade);

// Hold the strip on the edited slide (after the zones advance). `paused` is true when the
// edited zone must not advance this frame.
bool Editor_ContentMode_StripPaused(const std::wstring& zoneId);
void Editor_ContentMode_HoldStrip(std::vector<Zone>& zones);

// Input while in Content mode. Each returns true when it used (or swallowed) the message;
// false leaves it to the editor's normal handling (modal, popup, pickers, the mode switch).
bool Editor_ContentMode_OnLButtonDown(HWND hwnd, LPARAM lParam);
bool Editor_ContentMode_OnLButtonUp  (HWND hwnd, LPARAM lParam);
bool Editor_ContentMode_OnMouseMove  (HWND hwnd, LPARAM lParam);
bool Editor_ContentMode_OnMouseWheel (HWND hwnd, WPARAM wParam, LPARAM lParam);
bool Editor_ContentMode_OnKeyDown    (HWND hwnd, WPARAM wParam);
bool Editor_ContentMode_OnChar       (HWND hwnd, wchar_t ch);
