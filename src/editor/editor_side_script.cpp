// ────────────────────────────────────────────────────────────────────────────
// Side-drag script (see editor_side_script.h): side drags and Undo with no window, through
// the editor's own gesture and undo code.
// ────────────────────────────────────────────────────────────────────────────

#include "editor_side_script.h"

#ifndef NOMINMAX
#define NOMINMAX   // std::min / std::max, not the windows.h macros
#endif
#include <windows.h>
#include <shellapi.h>
#include <cmath>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <sstream>
#include <vector>

#include "editor_input.h"
#include "editor_undo.h"
#include "editor_viewport.h"            // g_windowHeight
#include "../app_config.h"              // g_cfg, g_activeProfileIdx
#include "../config/config_parse.h"     // SerializeProfileToFile, WriteProfileFile
#include "../render/render_layout.h"    // ApplyFullLayoutPipeline, ResolveWindowHeight, ArtboardWidth

namespace {

constexpr int kExitRefused = 2;   // unsafe or missing options: nothing was run
constexpr int kExitStep    = 3;   // a step could not run or a file was not written

std::wstring FullPath(const std::wstring& p)
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetFullPathNameW(p.c_str(), MAX_PATH, buf, nullptr);
    if (n == 0 || n >= MAX_PATH) return std::wstring{};
    std::wstring s = buf;
    if (!s.empty() && s.back() != L'\\') s.push_back(L'\\');
    return s;
}

// a is b or inside it (both full paths ending in a backslash).
bool Within(const std::wstring& a, const std::wstring& b)
{
    return !b.empty() && a.size() >= b.size() && _wcsnicmp(a.c_str(), b.c_str(), b.size()) == 0;
}

std::vector<std::wstring> SplitTabs(const std::wstring& line)
{
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;) {
        const size_t t = line.find(L'\t', start);
        out.push_back(line.substr(start, t == std::wstring::npos ? std::wstring::npos : t - start));
        if (t == std::wstring::npos) break;
        start = t + 1;
    }
    return out;
}

bool ReadLines(const std::wstring& path, std::vector<std::wstring>& lines)
{
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    const std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), nullptr, 0);
    std::wstring text((size_t)std::max(0, n), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), &text[0], n);
    if (!text.empty() && text[0] == 0xFEFF) text.erase(0, 1);
    std::wstringstream ss(text);
    std::wstring line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        lines.push_back(line);
    }
    return true;
}

// Every rect in canvas px, in the lines the inspector trace uses (the tests read both).
std::wstring RectLines(const DisplayProfile& p)
{
    std::wstring all;
    wchar_t line[320];
    for (int i = 0; i < (int)p.debugRects.size(); ++i) {
        const LayoutDebugRect& d = p.debugRects[(size_t)i];
        swprintf_s(line, L"zone-rect idx=%d zone=\"%ls\" parent=%d slot=%d main=- cw=- ch=- "
                         L"x=%ld y=%ld w=%ld h=%ld span=%dx%d\n",
                   i, d.zoneId.c_str(), d.parentIdx, d.editChildIdx,
                   std::lround(d.outerX), std::lround(d.outerY), std::lround(d.outerW), std::lround(d.outerH),
                   d.editChild ? std::max(1, d.editChild->colSpan) : 1,
                   d.editChild ? std::max(1, d.editChild->rowSpan) : 1);
        all += line;
    }
    // scroll: the view's scroll (a left or top strip drag scrolls it so the other edge stays
    // put on screen); a rect shows at its canvas place minus the scroll.
    swprintf_s(line, L"strip-size w=%.0f h=%.0f zoom=1.000 scroll=%.0f,%.0f\n",
               ArtboardWidth(), ArtboardHeight(), g_editorScrollX, g_editorScrollY);
    all += line;
    for (EditorChromeSel which : {EditorChromeSel::Brand, EditorChromeSel::Clock}) {
        const D2D1_RECT_F r = Editor_ChromeRect(which);
        swprintf_s(line, L"chrome-rect which=%ls stored=0 selected=0 x=%ld y=%ld w=%ld h=%ld\n",
                   which == EditorChromeSel::Brand ? L"brand" : L"clock",
                   std::lround(r.left), std::lround(r.top),
                   std::lround(r.right - r.left), std::lround(r.bottom - r.top));
        all += line;
    }
    return all;
}

bool WriteText(const std::wstring& path, const std::wstring& text)
{
    return WriteProfileFile(path.c_str(), text);
}

// The step's two files: NNNN.json (the layout as Save writes it) and NNNN.txt.
bool WriteStep(const std::wstring& outDir, int step, const std::wstring& what)
{
    const DisplayProfile* p = Editor_ActiveProfileMut();
    wchar_t num[16];
    swprintf_s(num, L"%04d", step);
    const std::wstring base = outDir + num;
    bool ok = WriteText(base + L".txt", what + L"\n" + (p ? RectLines(*p) : std::wstring{}));
    if (p) ok = WriteProfileFile((base + L".json").c_str(), SerializeProfileToFile(*p)) && ok;
    return ok;
}

// Selects the item the way a click or the [ ] keys would leave it: false when there is
// no such item. Its rect in canvas px goes to r.
bool SelectItem(const std::wstring& item, D2D1_RECT_F& r)
{
    DisplayProfile* p = Editor_ActiveProfileMut();
    if (!p) return false;
    if (item == L"brand" || item == L"clock") {
        const EditorChromeSel which = item == L"brand" ? EditorChromeSel::Brand : EditorChromeSel::Clock;
        r = Editor_ChromeRect(which);
        if (r.right <= r.left) return false;
        Editor_SelectChrome(nullptr, which);
        return true;
    }
    if (item.size() < 2 || item[0] != L'r') return false;
    const int idx = _wtoi(item.c_str() + 1);
    if (idx < 0 || idx >= (int)p->debugRects.size()) return false;
    const LayoutDebugRect& d = p->debugRects[(size_t)idx];
    r = {d.outerX, d.outerY, d.outerX + d.outerW, d.outerY + d.outerH};
    g_editorChromeSel = EditorChromeSel::None;
    g_editorSelectIdx = idx;
    g_selectedRectIdx = idx;
    return true;
}

}  // namespace

bool SideScript_ReadArgs(std::wstring& script, std::wstring& outDir)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    bool on = false;
    for (int i = 1; i < argc; ++i) {
        const bool isScript = wcscmp(argv[i], L"--side-drag-script") == 0;
        const bool isOut    = wcscmp(argv[i], L"--side-drag-out") == 0;
        if (!isScript && !isOut) continue;
        on = true;
        if (i + 1 < argc) (isScript ? script : outDir) = argv[++i];
    }
    LocalFree(argv);
    return on;
}

int SideScript_Run(const std::wstring& script, const std::wstring& outDirArg,
                   const std::wstring& assetsDir, const std::wstring& dataDir)
{
    // Refuse anything that could touch a person's files: the layouts must come from a copied
    // data folder, and the output folder must be outside the assets and data folders.
    if (script.empty() || outDirArg.empty()) return kExitRefused;
    const std::wstring assets = FullPath(assetsDir);
    const std::wstring data   = FullPath(dataDir);
    const std::wstring outDir = FullPath(outDirArg);
    if (assets.empty() || data.empty() || outDir.empty()) return kExitRefused;
    if (Within(data, assets) || Within(assets, data)) return kExitRefused;
    if (Within(outDir, assets) || Within(outDir, data)) return kExitRefused;
    for (const DisplayProfile& p : g_cfg.profiles) {
        const std::wstring src = FullPath(p.sourcePath);
        if (!src.empty() && Within(src, outDir)) return kExitRefused;
    }
    std::vector<std::wstring> lines;
    if (!ReadLines(script, lines)) return kExitRefused;
    if (!CreateDirectoryW(outDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        return kExitRefused;

    int  step = 0;
    bool ok   = true;
    for (const std::wstring& line : lines) {
        if (line.empty() || line[0] == L'#') continue;
        const std::vector<std::wstring> f = SplitTabs(line);
        std::wstring what;
        if (f[0] == L"layout" && f.size() >= 2) {
            int idx = -1;
            for (int i = 0; i < (int)g_cfg.profiles.size(); ++i)
                if (g_cfg.profiles[(size_t)i].name == f[1]) idx = i;
            if (idx < 0) { ok = false; what = L"error unknown layout"; }
            else {
                g_activeProfileIdx = idx;
                g_editorSelectIdx  = -1;
                g_selectedRectIdx  = -1;
                g_editorChromeSel  = EditorChromeSel::None;
                g_windowHeight     = ResolveWindowHeight();
                ApplyFullLayoutPipeline();
                what = L"layout ok";
            }
        } else if (f[0] == L"drag" && f.size() >= 5) {
            D2D1_RECT_F r{};
            if (!SelectItem(f[1], r)) { ok = false; what = L"error unknown item"; }
            else {
                const float inset = (float)_wtof(f[3].c_str());
                const float move  = (float)_wtof(f[4].c_str());
                const float midX  = std::floor(r.left + (r.right - r.left) / 2.0f);
                const float midY  = std::floor(r.top + (r.bottom - r.top) / 2.0f);
                float x = midX, y = midY, nx = 0.0f, ny = 0.0f;   // press point, outward normal
                if      (f[2] == L"left")   { x = r.left + inset;   nx = -1.0f; }
                else if (f[2] == L"right")  { x = r.right - inset;  nx =  1.0f; }
                else if (f[2] == L"top")    { y = r.top + inset;    ny = -1.0f; }
                else if (f[2] == L"bottom") { y = r.bottom - inset; ny =  1.0f; }
                const POINT down = {std::lround(x), std::lround(y)};
                const POINT up   = {std::lround(x + nx * move), std::lround(y + ny * move)};
                const bool pressed = Editor_PressResizeHandle(nullptr, down, x, y, 1.0f);
                wchar_t b[128];
                swprintf_s(b, L"press zone=%d widget=%d strip=%d",
                           g_editorDragKind == EditorDragKind::Resize ? (int)g_editorDragHandle : 0,
                           Editor_ChromeDragSide(), Editor_StripDragAxis());
                what = b;
                if (pressed) {
                    Editor_SideDragMove(nullptr, up);
                    Editor_SideDragEnd(nullptr);
                }
            }
        } else if (f[0] == L"undo") {
            what = Editor_Undo(nullptr) ? L"undo 1" : L"undo 0";
        } else {
            ok = false;
            what = L"error unknown step";
        }
        if (!WriteStep(outDir, step, what)) ok = false;
        ++step;
    }
    return ok ? 0 : kExitStep;
}
