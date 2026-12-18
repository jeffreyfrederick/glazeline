// ────────────────────────────────────────────────────────────────────────────
// Glazeline — Clay adapter for editor chrome layout (implementation).
//
// This is the ONE translation unit that defines CLAY_IMPLEMENTATION. Every other TU
// includes editor_clay.h (declarations only). See editor_clay.h for the design rationale:
// Clay is a layout CALCULATOR here, never a renderer.
//
// Dormant at landing: compiles and links, but no editor surface calls it yet. The modal
// port is client zero.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#ifndef NOMINMAX
#define NOMINMAX
#endif

#define CLAY_IMPLEMENTATION
#include "../third_party/clay.h"

#include "editor_clay.h"

#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <cstdlib>   // malloc
#include <cstring>   // strlen
#include <cstdio>    // swprintf_s
#include <string>

#include "../render/render_d2d.h"  // g_dw + editor g_fmt* text formats

// ─── Font-id → editor text format ───────────────────────────────────────────
// Clay's fontSize is intentionally ignored — the editor uses fixed pre-built
// formats with size baked in (matches the existing chrome model). Add a case
// when minting a new editor text role + a matching EditorClayFont enum value.
static IDWriteTextFormat* Editor_Clay_FormatForFont(uint16_t fontId) {
    switch (fontId) {
        case EC_FONT_MODAL_TITLE:   return g_fmtModalTitle;
        case EC_FONT_MODAL_BODY:    return g_fmtInspectorVal;
        case EC_FONT_PILL:          return g_fmtPillCenter;
        case EC_FONT_INSPECTOR_VAL: return g_fmtInspectorVal;
        case EC_FONT_SECTION_LABEL: return g_fmtInspectorHeader;
        default:                    return g_fmtInspectorVal;
    }
}

// ─── DirectWrite measure callback ───────────────────────────────────────────
// Self-contained: creates a throwaway IDWriteTextLayout, reads metrics, lets
// the ComPtr release it. Deliberately does NOT use the per-apply shape cache
// (ShapePersistentLayout) — that cache is bracketed by the broadcast content
// pass and would leak/over-retain if fed editor-chrome strings here. Clay
// caches measure results per unique word, so the per-call cost is negligible
// at chrome text counts.
static Clay_Dimensions Editor_Clay_MeasureText(Clay_StringSlice text,
                                               Clay_TextElementConfig* config,
                                               void* /*userData*/) {
    if (text.length <= 0 || !text.chars || !g_dw) return Clay_Dimensions{ 0, 0 };

    // UTF-8 (Clay) → UTF-16 (DirectWrite).
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, text.chars, text.length,
                                         nullptr, 0);
    if (wlen <= 0) return Clay_Dimensions{ 0, 0 };
    std::wstring ws((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.chars, text.length, &ws[0], wlen);

    IDWriteTextFormat* fmt =
        Editor_Clay_FormatForFont(config ? config->fontId : 0);
    if (!fmt) return Clay_Dimensions{ 0, 0 };

    // Large finite bound (not FLT_MAX — DirectWrite is happier with finite
    // box dims). Formats are minted no-wrap (MakeFmt), so width never wraps;
    // metrics report the intrinsic single-line extent.
    constexpr float kUnbounded = 100000.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g_dw->CreateTextLayout(ws.c_str(), (UINT32)ws.size(), fmt,
                                      kUnbounded, kUnbounded, &layout))
        || !layout) {
        return Clay_Dimensions{ 0, 0 };
    }
    DWRITE_TEXT_METRICS tm{};
    if (FAILED(layout->GetMetrics(&tm))) return Clay_Dimensions{ 0, 0 };
    return Clay_Dimensions{ tm.widthIncludingTrailingWhitespace, tm.height };
}

// ─── Init / arena ───────────────────────────────────────────────────────────
static bool          g_clayInited = false;
static void*         g_clayMemory = nullptr;
static Clay_Context* g_clayCtx    = nullptr;
static float         g_originX    = 0.0f;
static float         g_originY    = 0.0f;

static void Editor_Clay_OnError(Clay_ErrorData e) {
    wchar_t buf[512];
    swprintf_s(buf, L"[clay] error type=%d text=%.*hs\n",
               (int)e.errorType, (int)e.errorText.length, e.errorText.chars);
    OutputDebugStringW(buf);
#ifdef _DEBUG
    __debugbreak();
#endif
}

void Editor_Clay_Init() {
    if (g_clayInited) return;
    const uint32_t sz = Clay_MinMemorySize();
    g_clayMemory = malloc(sz);
    if (!g_clayMemory) {
        OutputDebugStringW(L"[clay] FATAL: arena malloc failed\n");
        return;  // leave uninited; Begin will no-op gracefully via guards below
    }
    Clay_Arena arena = Clay_CreateArenaWithCapacityAndMemory(sz, g_clayMemory);
    Clay_ErrorHandler handler{ Editor_Clay_OnError, nullptr };
    g_clayCtx = Clay_Initialize(arena, Clay_Dimensions{ 0, 0 }, handler);
    Clay_SetMeasureTextFunction(Editor_Clay_MeasureText, nullptr);
    g_clayInited = true;
}

// ─── Pass lifecycle ─────────────────────────────────────────────────────────
void Editor_Clay_Begin(const D2D1_RECT_F& outer) {
    Editor_Clay_Init();
    if (!g_clayInited) return;
    g_originX = outer.left;
    g_originY = outer.top;
    Clay_SetLayoutDimensions(
        Clay_Dimensions{ outer.right - outer.left, outer.bottom - outer.top });
    Clay_BeginLayout();
}

void Editor_Clay_End() {
    if (!g_clayInited) return;
    // Render-command array intentionally discarded — geometry is read back via
    // Editor_Clay_RectById. Clay still requires EndLayout to commit the pass.
    (void)Clay_EndLayout();
}

// ─── Read-back (cognate of Chrome_RectByName; LOUD on miss per A1) ───────────
D2D1_RECT_F Editor_Clay_RectByIdIndex(const char* id, uint32_t index) {
    if (g_clayInited) {
        Clay_ElementId eid = Clay_GetElementIdWithIndex(Editor_Clay_Str(id), index);
        Clay_ElementData d = Clay_GetElementData(eid);
        if (d.found) {
            const Clay_BoundingBox& bb = d.boundingBox;
            return D2D1_RECT_F{
                bb.x + g_originX,             bb.y + g_originY,
                bb.x + g_originX + bb.width,  bb.y + g_originY + bb.height };
        }
    }
    wchar_t buf[256];
    swprintf_s(buf, L"[clay] rect-not-found id=%hs index=%u\n", id ? id : "<null>", index);
    OutputDebugStringW(buf);
#ifdef _DEBUG
    __debugbreak();
#endif
    return D2D1_RECT_F{ 0, 0, 0, 0 };
}

D2D1_RECT_F Editor_Clay_RectById(const char* id) {
    if (g_clayInited) {
        Clay_ElementId eid = Clay_GetElementId(Editor_Clay_Str(id));
        Clay_ElementData d = Clay_GetElementData(eid);
        if (d.found) {
            const Clay_BoundingBox& bb = d.boundingBox;
            return D2D1_RECT_F{
                bb.x + g_originX,             bb.y + g_originY,
                bb.x + g_originX + bb.width,  bb.y + g_originY + bb.height };
        }
    }
    wchar_t buf[256];
    swprintf_s(buf, L"[clay] rect-not-found id=%hs\n", id ? id : "<null>");
    OutputDebugStringW(buf);
#ifdef _DEBUG
    __debugbreak();
#endif
    return D2D1_RECT_F{ 0, 0, 0, 0 };  // zero-area sentinel — visibly wrong, not silent
}

Clay_String Editor_Clay_Str(const char* s) {
    Clay_String cs{};
    cs.isStaticallyAllocated = false;
    cs.length = s ? (int32_t)strlen(s) : 0;
    cs.chars  = s;
    return cs;
}
