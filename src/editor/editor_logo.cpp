// ────────────────────────────────────────────────────────────────────────────
// Glazeline — the brand logo, from the editor. See editor_logo.h.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>
#include <commdlg.h>   // GetOpenFileNameW

#include <cstring>     // memcmp
#include <cwctype>
#include <fstream>
#include <string>
#include <vector>

#include "editor_logo.h"
#include "editor_input.h"      // Editor_ActiveProfileMut, g_activeProfileIdx, Editor_SelectChrome,
                                // ApplyFullLayoutPipeline
#include "editor_inspector.h"  // Editor_InspectorTrace, Editor_Inspector_FlushOnFocusChange
#include "editor_undo.h"
#include "../render/render_assets.h"   // g_assetsImageDir (<assets>\images\)


namespace {

// What the layout file stores: brand_chrome.image.path is relative to the folder that holds
// assets (main.cpp's LoadBrandBitmap resolves it against <assets>\..\).
constexpr const wchar_t* kStoredImageDir = L"assets/images/";

// Give up on "-N" names after this many tries; a folder that full is a mistake.
constexpr int kMaxNameTries = 1000;

// Read size for the byte-for-byte comparison.
constexpr size_t kCompareChunk = 64 * 1024;

void Trace(const std::wstring& line)
{
    if (Editor_InspectorTraceEnabled()) Editor_InspectorTrace(line.c_str());
}

void TraceError(const std::wstring& msg)
{
    Trace(L"[glazeline] logo-error msg=\"" + msg + L"\"\n");
}

std::wstring Lower(std::wstring s)
{
    for (wchar_t& c : s) c = (wchar_t)std::towlower(c);
    return s;
}

bool IsFile(const std::wstring& path)
{
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool FileSize(const std::wstring& path, ULONGLONG& size)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    size = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    return true;
}

// True when both files hold the same bytes.
bool SameBytes(const std::wstring& a, const std::wstring& b)
{
    ULONGLONG sa = 0, sb = 0;
    if (!FileSize(a, sa) || !FileSize(b, sb) || sa != sb) return false;
    std::ifstream fa(a.c_str(), std::ios::binary);
    std::ifstream fb(b.c_str(), std::ios::binary);
    if (!fa.is_open() || !fb.is_open()) return false;
    std::vector<char> ba(kCompareChunk), bb(kCompareChunk);
    for (;;) {
        fa.read(ba.data(), (std::streamsize)ba.size());
        fb.read(bb.data(), (std::streamsize)bb.size());
        const std::streamsize na = fa.gcount(), nb = fb.gcount();
        if (na != nb) return false;
        if (na == 0) return true;
        if (memcmp(ba.data(), bb.data(), (size_t)na) != 0) return false;
    }
}

}  // namespace

std::wstring Editor_Logo_ImportFile(const std::wstring& srcPath, std::wstring* err)
{
    auto fail = [&](const wchar_t* msg) {
        if (err) *err = msg;
        return std::wstring{};
    };
    if (!IsFile(srcPath)) return fail(L"The file can't be found.");

    const size_t slash = srcPath.find_last_of(L"\\/");
    const std::wstring name = (slash == std::wstring::npos) ? srcPath : srcPath.substr(slash + 1);
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot == 0) return fail(L"Use a PNG, SVG or JPEG file.");
    const std::wstring stem = name.substr(0, dot);
    const std::wstring ext  = name.substr(dot);
    const std::wstring lext = Lower(ext);
    if (lext != L".png" && lext != L".svg" && lext != L".jpg" && lext != L".jpeg")
        return fail(L"Use a PNG, SVG or JPEG file.");

    if (g_assetsImageDir.empty()) return fail(L"The assets folder isn't known yet.");
    std::wstring dir = g_assetsImageDir;   // ends in a backslash
    if (dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    CreateDirectoryW(dir.substr(0, dir.size() - 1).c_str(), nullptr);   // fine if it exists

    for (int n = 1; n <= kMaxNameTries; ++n) {
        const std::wstring candidate = (n == 1) ? name : stem + L"-" + std::to_wstring(n) + ext;
        const std::wstring dest = dir + candidate;
        if (IsFile(dest)) {
            if (SameBytes(srcPath, dest)) return kStoredImageDir + candidate;   // reuse it
            continue;                                                           // never overwrite
        }
        if (!CopyFileW(srcPath.c_str(), dest.c_str(), /*bFailIfExists=*/TRUE))
            return fail(L"The file couldn't be copied into assets/images.");
        return kStoredImageDir + candidate;
    }
    return fail(L"Too many files with this name in assets/images.");
}

bool Editor_Logo_SetPath(HWND hwnd, const std::wstring& relPath)
{
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return false;
    if (Editor_Inspector_HasFocus()) Editor_Inspector_FlushOnFocusChange(hwnd);
    Trace(L"[glazeline] logo-path path=\"" + relPath + L"\"\n");
    if (p->brandChrome.image.path != relPath) {
        const int profileIdx = g_activeProfileIdx;
        Editor_Undo_Begin(profileIdx);
        p->brandChrome.image.path = relPath;
        ApplyFullLayoutPipeline();
        Editor_RefreshAfterEdit(hwnd);   // loads the new logo; the window keeps its size
        Editor_Undo_Commit(profileIdx, std::wstring{});
    }
    Editor_SelectChrome(hwnd, EditorChromeSel::Brand);   // the rebuild clears selection
    return true;
}

void Editor_Logo_Replace(HWND hwnd)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"logo")) return;
    std::wstring src;
    wchar_t env[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"GLAZELINE_TEST_LOGO_PATH", env, MAX_PATH);
    const bool testHook = (n > 0 && n < MAX_PATH);
    if (testHook) {
        src = env;
    } else {
        wchar_t file[MAX_PATH] = {};
        OPENFILENAMEW of{};
        of.lStructSize = sizeof(of);
        of.hwndOwner   = hwnd;
        of.lpstrFilter = L"Images (PNG, SVG, JPEG)\0*.png;*.svg;*.jpg;*.jpeg\0";
        of.lpstrFile   = file;
        of.nMaxFile    = MAX_PATH;
        of.lpstrTitle  = L"Choose a logo";
        of.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&of)) return;   // cancelled
        src = file;
    }

    std::wstring err;
    const std::wstring rel = Editor_Logo_ImportFile(src, &err);
    if (rel.empty()) {
        TraceError(err);
        if (!testHook) MessageBoxW(hwnd, err.c_str(), L"Glazeline", MB_ICONWARNING | MB_OK);
        return;
    }
    Editor_Logo_SetPath(hwnd, rel);
}

void Editor_Logo_Remove(HWND hwnd)
{
    Editor_Logo_SetPath(hwnd, std::wstring{});
}

bool Editor_Logo_OnDropFile(HWND hwnd, const std::wstring& path)
{
    if (Editor_RefuseReadOnly(g_activeProfileIdx, L"logo")) return true;
    std::wstring err;
    const std::wstring rel = Editor_Logo_ImportFile(path, &err);
    if (rel.empty()) {
        TraceError(err);
        return false;
    }
    return Editor_Logo_SetPath(hwnd, rel);
}
