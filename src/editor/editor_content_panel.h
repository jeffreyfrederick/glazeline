// ────────────────────────────────────────────────────────────────────────────
// Glazeline — content editor panel.
//
// Edits the slides of one content zone. Content mode (editor_content_mode) attaches the
// panel to a zone, hosts it in the main window and spreads it over three columns (see
// "Content mode" below). All the panel's state (selection, undo, dirty, edit targets) is
// file-local to editor_content_panel.cpp.
//
// Lifecycle:
//   Editor_ContentPanel_Attach(zoneId)          // state seeded, content worker paused
//   Editor_ContentPanel_SetHost(mainHwnd)
//   ...edit session...
//   ContentPanel_CommitEdits / ContentPanel_RollbackEdits   (Save / Don't save)
//   Editor_ContentPanel_Detach()                // state cleared, worker resumed
//
// Commit and Rollback self-gate (nothing unsaved, nothing done), so repeat calls are harmless.
//
// Threading: UI thread only. State globals are not synchronized.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>
#include <vector>

#include <windows.h>
#include <d2d1.h>

// Seed the content-edit state for `zoneId`. Resolves the edited-zone index in
// g_contentZones (id-override first, role-match default), captures the carousel slice
// (groupIdx/itemIdx from the live g_zones), clears selection / undo / dirty state.
// Returns false when the zone can't be resolved; nothing is seeded then. Calling it again
// re-seeds.
bool Editor_ContentPanel_Attach(const std::wstring& zoneId);

// True when the content file has slides for layout zone `zoneId`.
bool Editor_ContentPanel_ZoneHasContent(const std::wstring& zoneId);

// Show the panel in `host` (the main window, for Content mode): popups, pickers and
// repaints go to it. Call right after a successful attach; detaching clears it.
void Editor_ContentPanel_SetHost(HWND host);

// Drop the attachment, clear the edit state and resume the content worker. Self-gates, so
// repeat calls do nothing.
void Editor_ContentPanel_Detach();

// True (and clears the flag) when drawing found the edited zone gone. Drawing can't re-run
// layout, so main.cpp's Render drains this after EndDraw and leaves Content mode.
bool Editor_ContentPanel_ConsumeDeferredClose();

// Popup callbacks that change content run inside main's BeginDraw, so they only set a flag.
// main.cpp's Render drains it after EndDraw: re-runs layout and returns true when it did.
bool Editor_ContentPanel_ConsumeDeferredReapply();

// Write the edited content to disk via Content_Save. No-op when not dirty. Input context
// only. Returns false when the file could not be written (or the user declined to
// overwrite a newer version); edits stay in memory and stay dirty.
bool ContentPanel_CommitEdits();

// True while the open session has content edits that Save would write.
bool Editor_ContentPanel_HasUnsavedChanges();

// True while Timing has changed the active layout during this session and that change is
// not saved yet. Layout changes made before in Design don't count.
bool Editor_ContentPanel_TimingChanged();

// Everything Content mode would ask about: content edits or Timing changes.
bool Editor_ContentPanel_HasSessionChanges();

// Don't save: the zone as it was before the first edit, and the layout's Timing as it was
// when the session started (or at the last save); Timing's layout undo steps are dropped.
// Re-runs layout. Self-gates, so repeat calls are harmless. Input context only.
void ContentPanel_RollbackEdits();

// The content part only: Timing changes stay with the layout (Content mode ending without
// asking, when its zone went away).
void ContentPanel_RollbackContent();

// Reloads of the content file. While a session is open they wait only while it has unsaved
// edits (or a drag or color pick is under way). After a reload the session points at the
// new content: same zone, slide and item clamped. A change made by another program also
// clears undo, which no longer applies; our own save's reload keeps it.
bool Editor_ContentPanel_HoldsReloads();
bool Editor_ContentPanel_FileChangedSinceLoad();
void Editor_ContentPanel_ContentReloaded();

// Back to the last saved content and Timing (the rollback above), staying on the zone: undo
// and the item selection are cleared. Input context only.
void Editor_ContentPanel_DiscardEdits();

// Keyboard input for the attached session. Each returns true when it used the message.
bool Editor_ContentPanel_OnKeyDown(HWND hwnd, WPARAM wParam);
bool Editor_ContentPanel_OnChar   (HWND hwnd, wchar_t ch);

// True while a content edit session is attached.
bool Editor_ContentPanel_IsAttached();

// True while an item drag-to-reorder, text drag or scrollbar drag is armed or active.
bool Editor_ContentPanel_IsDragging();

// WM_APP test hooks (main.cpp, env-gated on GLAZELINE_INSPECTOR_TRACE): undo / redo the
// attached session, so tests can drive Ctrl+Z/Y by PostMessage instead of SendInput. No-op
// when nothing is attached.
void Editor_ContentPanel_TestCommand_Undo();
void Editor_ContentPanel_TestCommand_Redo();

// ─── Content mode ─────────────────────────────────────────────────────────
// In Content mode the panel spreads over the main window's three columns (client
// coordinates): the zones and slides on the left, the strip, items and item editor in the
// middle, the slide's motion, the shared settings and its markup on the right.

// The three columns. Set before drawing and before input each time; they follow the window.
void Editor_ContentPanel_SetColumns(const D2D1_RECT_F& left, const D2D1_RECT_F& middle,
                                    const D2D1_RECT_F& right);

// Glass for the columns and their cards, drawn before the strip. `strip` gets the strip's
// band (main.cpp draws the canvas there at actual size); the return value is the part of it
// in view, empty when it is scrolled out of view.
D2D1_RECT_F Editor_ContentPanel_RenderBackdrop(float fade, D2D1_RECT_F* strip);

// Everything on the glass, drawn after the strip.
void Editor_ContentPanel_RenderColumns(float fade);

// The only part of RenderColumns that lies over the strip: the dim over the neighbor zones,
// drawn the same way (same clip). Frames that redraw only the strip draw this instead.
void Editor_ContentPanel_RenderStripDim(float fade);

// Where the edited zone is on the strip, in client coordinates; the rest of the strip is
// darkened around it.
void Editor_ContentPanel_SetZoneOnStrip(const D2D1_RECT_F& r);

// The status line's path in Content mode: zone, slide, selected item.
std::vector<std::wstring> Editor_ContentPanel_Breadcrumb();

// The slide the strip holds on while Content mode is open: the edited zone, group and slide,
// and whether it is paused. False when there is no slide to hold.
bool Editor_ContentPanel_StripPin(std::wstring& zoneId, int& group, int& slide, bool& paused);

// True once after Restart, or after another slide was chosen: the strip starts it over.
bool Editor_ContentPanel_ConsumeRestart();

// The zone being edited (empty when none).
std::wstring Editor_ContentPanel_ZoneId();

// The top bar and menus in Content mode.
bool Editor_ContentPanel_CanUndo();
bool Editor_ContentPanel_CanRedo();
void Editor_ContentPanel_Undo();
void Editor_ContentPanel_Redo();
bool Editor_ContentPanel_HasSelection();
// Write a Timing field still being typed in (to the layout, as one undo step). Call before
// saving or leaving. Input context only; a no-op when nothing is being typed.
void Editor_ContentPanel_CommitTiming();
void Editor_ContentPanel_DeleteSelected();

// Input in client coordinates. False when the point is outside the columns (and nothing is
// being dragged).
bool Editor_ContentPanel_HostedLButtonDown(HWND hwnd, float x, float y);
bool Editor_ContentPanel_HostedLButtonUp  (HWND hwnd, float x, float y);
bool Editor_ContentPanel_HostedMouseMove  (HWND hwnd, float x, float y);
bool Editor_ContentPanel_HostedMouseWheel (float x, float y, WPARAM wParam);
