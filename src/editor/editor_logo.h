// ────────────────────────────────────────────────────────────────────────────
// Glazeline — the brand logo, from the editor.
//
// Picking, dropping and removing the active profile's logo (brand_chrome.image.path).
// A picked file is copied into assets/images first so the layout never points outside
// the assets folder. Existing files there are never overwritten: an identical file is
// reused, a different one with the same name gets "-2", "-3", ... added to its name.
// Removing a logo clears the path only; no file is ever deleted.
//
// Every change is one undo step and leaves the brand selected.
// UI thread only.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>

#include <windows.h>

// Copy an image (.png, .svg, .jpg, .jpeg; any case) into assets/images, creating the folder
// if needed. Returns the path the layout file stores, e.g. L"assets/images/logo-2.png"
// (forward slashes, relative to the folder that holds assets), or empty with *err set.
std::wstring Editor_Logo_ImportFile(const std::wstring& srcPath, std::wstring* err);

// Set the active profile's logo path (one undo step), relayout, reload the logo bitmap and
// select the brand. False when there is no active profile.
bool Editor_Logo_SetPath(HWND hwnd, const std::wstring& relPath);

// Ask for an image file (GLAZELINE_TEST_LOGO_PATH, when set, is used instead of the
// dialog), import it and make it the logo.
void Editor_Logo_Replace(HWND hwnd);

// Clear the logo path (one undo step). The file stays where it is.
void Editor_Logo_Remove(HWND hwnd);

// A file dropped on the brand: import it, make it the logo, select the brand. False when
// the file can't be used.
bool Editor_Logo_OnDropFile(HWND hwnd, const std::wstring& path);
