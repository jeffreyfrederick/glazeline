// ────────────────────────────────────────────────────────────────────────────
// Glazeline — the inspector's source card painter. See editor_source_card.h.
// ────────────────────────────────────────────────────────────────────────────

#define NOMINMAX   // keep <Windows.h> (transitive via render_d2d.h) from
                   // shadowing std::max / std::min

#include "editor_source_card.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <vector>

#include <dwrite.h>
#include <wrl/client.h>

#include "editor_theme.h"
#include "../render/render_d2d.h"   // g_rt, g_dw, g_fmtCodeMono

using Microsoft::WRL::ComPtr;

namespace {

// ─── Tokens ───────────────────────────────────────────────────────────────
// A tokenizer turns text into colored spans: JSON (the layout source card) and content
// markup (Content mode's markup card).

enum class CodeToken { Plain, Punctuation, Key, String, Number, Literal, Count };

struct CodeSpan {
    UINT32    start;
    UINT32    length;
    CodeToken kind;
};

bool IsJsonPunctuation(wchar_t c)
{
    return c == L'{' || c == L'}' || c == L'[' || c == L']' || c == L':' || c == L',';
}

bool IsNumberChar(wchar_t c)
{
    return (c >= L'0' && c <= L'9') || c == L'.' || c == L'-' || c == L'+' ||
           c == L'e' || c == L'E';
}

// Never fails: an unclosed string runs to the end of its line, and anything unknown is
// Plain. Whitespace gets no span.
std::vector<CodeSpan> TokenizeJson(const wchar_t* s, UINT32 n)
{
    std::vector<CodeSpan> spans;
    UINT32 i = 0;
    while (i < n) {
        const wchar_t c = s[i];
        if (c == L' ' || c == L'\t' || c == L'\n' || c == L'\r') { ++i; continue; }

        if (IsJsonPunctuation(c)) {
            spans.push_back({i, 1, CodeToken::Punctuation});
            ++i;
            continue;
        }

        if (c == L'"') {
            const UINT32 start = i++;
            while (i < n && s[i] != L'"' && s[i] != L'\n') {
                if (s[i] == L'\\' && i + 1 < n && s[i + 1] != L'\n') ++i;
                ++i;
            }
            if (i < n && s[i] == L'"') ++i;   // closing quote
            // A key is a string followed by ':' (spaces and line breaks allowed between).
            UINT32 j = i;
            while (j < n && (s[j] == L' ' || s[j] == L'\t' || s[j] == L'\n' || s[j] == L'\r')) ++j;
            const bool isKey = (j < n && s[j] == L':');
            spans.push_back({start, i - start, isKey ? CodeToken::Key : CodeToken::String});
            continue;
        }

        const bool startsNumber =
            (c >= L'0' && c <= L'9') ||
            (c == L'-' && i + 1 < n && ((s[i + 1] >= L'0' && s[i + 1] <= L'9') || s[i + 1] == L'.'));
        if (startsNumber) {
            const UINT32 start = i++;
            while (i < n && IsNumberChar(s[i])) ++i;
            spans.push_back({start, i - start, CodeToken::Number});
            continue;
        }

        if (std::iswalpha(c) || c == L'_') {
            const UINT32 start = i++;
            while (i < n && (std::iswalnum(s[i]) || s[i] == L'_')) ++i;
            const std::wstring word(s + start, i - start);
            const bool literal = (word == L"true" || word == L"false" || word == L"null");
            spans.push_back({start, i - start, literal ? CodeToken::Literal : CodeToken::Plain});
            continue;
        }

        spans.push_back({i, 1, CodeToken::Plain});
        ++i;
    }
    return spans;
}

// Content markup: inside a tag, < > / = are punctuation and quoted values are strings;
// names and the text between tags are plain. Never fails, like TokenizeJson.
std::vector<CodeSpan> TokenizeMarkup(const wchar_t* s, UINT32 n)
{
    std::vector<CodeSpan> spans;
    bool inTag = false;
    UINT32 i = 0;
    while (i < n) {
        const wchar_t c = s[i];
        if (!inTag) {
            if (c == L'<') { inTag = true; spans.push_back({i, 1, CodeToken::Punctuation}); }
            ++i;
            continue;
        }
        if (c == L'>' || c == L'/' || c == L'=') {
            spans.push_back({i, 1, CodeToken::Punctuation});
            if (c == L'>') inTag = false;
            ++i;
            continue;
        }
        if (c == L'"') {
            const UINT32 start = i++;
            while (i < n && s[i] != L'"' && s[i] != L'\n') ++i;
            if (i < n && s[i] == L'"') ++i;
            spans.push_back({start, i - start, CodeToken::String});
            continue;
        }
        ++i;
    }
    return spans;
}

// ─── Soft wrap ────────────────────────────────────────────────────────────
// Long lines are wrapped for display only: the source string is never changed. Each
// wrapped piece after the first starts at the line's own indent plus a hanging indent,
// so it sits under the value instead of at column 0. Breaks are decided by column count
// (the font is monospace), and the layout itself never wraps, so Measure and Draw see
// exactly the same lines.

// Continuation lines start this many columns past the line's indent (two 2-space steps).
constexpr UINT32 kHangingIndentCols = 4;
// A continuation keeps at least this many columns of text; the hanging indent shrinks
// first on a very narrow card.
constexpr UINT32 kMinContinuationCols = 8;

struct WrappedText {
    std::wstring        display;     // source with inserted line breaks and indent
    std::vector<UINT32> srcToDisp;   // display index of each source character
};

bool IsBreakSpace(wchar_t c) { return c == L' ' || c == L'\t'; }

bool IsWordChar(wchar_t c) { return std::iswalnum(c) || c == L'#' || c == L'_'; }

// End (exclusive) of the next piece of line[p, lineEnd) that fits in `cap` columns.
// Prefers a break after a comma (taking one following space with it), then after a
// space, then before the word the limit falls in (so "#RRGGBB" stays whole), and only
// then anywhere. `minEnd` keeps the piece from being empty or all indent.
UINT32 ChooseBreak(const std::wstring& s, UINT32 p, UINT32 lineEnd, UINT32 cap, UINT32 minEnd)
{
    const UINT32 limit = p + cap;   // caller guarantees limit < lineEnd
    UINT32 afterComma = 0, afterSpace = 0;
    for (UINT32 b = minEnd; b <= limit; ++b) {
        if (s[b - 1] == L',') afterComma = b;
        else if (IsBreakSpace(s[b - 1])) afterSpace = b;
    }
    if (afterComma) {
        if (afterComma < lineEnd && IsBreakSpace(s[afterComma])) ++afterComma;
        return afterComma;
    }
    if (afterSpace) return afterSpace;
    // Last resort: back up to the start of the word the limit splits, if that leaves text.
    if (IsWordChar(s[limit - 1]) && IsWordChar(s[limit])) {
        UINT32 w = limit;
        while (w > minEnd && IsWordChar(s[w - 1])) --w;
        if (!IsWordChar(s[w - 1])) return w;   // the whole word moves to the next line
    }
    return limit;
}

WrappedText WrapForDisplay(const std::wstring& s, UINT32 len, UINT32 cols)
{
    WrappedText out;
    out.display.reserve(len + len / 4);
    out.srcToDisp.assign(len, 0);
    cols = std::max<UINT32>(cols, 1);

    UINT32 i = 0;
    while (i < len) {
        UINT32 lineEnd = i;
        while (lineEnd < len && s[lineEnd] != L'\n') ++lineEnd;
        UINT32 contentEnd = lineEnd;   // drop a CR before the line break
        if (contentEnd > i && s[contentEnd - 1] == L'\r') --contentEnd;

        UINT32 indent = 0;
        while (i + indent < contentEnd && IsBreakSpace(s[i + indent])) ++indent;

        UINT32 hang = indent + kHangingIndentCols;
        if (cols < kMinContinuationCols)              hang = 0;
        else if (hang > cols - kMinContinuationCols) hang = cols - kMinContinuationCols;

        UINT32 p = i;
        bool first = true;
        while (true) {
            const UINT32 lead = first ? 0 : hang;
            const UINT32 cap  = cols - lead;
            if (!first) out.display.append(lead, L' ');
            UINT32 end = contentEnd;
            if (contentEnd - p > cap) {
                // The first piece must carry something past the line's indent.
                const UINT32 minEnd = first ? std::min(i + indent + 1, p + cap) : p + 1;
                end = ChooseBreak(s, p, contentEnd, cap, minEnd);
            }
            for (UINT32 k = p; k < end; ++k) {
                out.srcToDisp[k] = (UINT32)out.display.size();
                out.display.push_back(s[k]);
            }
            p = end;
            // A continuation never starts with spaces.
            while (p < contentEnd && IsBreakSpace(s[p])) {
                out.srcToDisp[p] = (UINT32)out.display.size();
                ++p;
            }
            if (p >= contentEnd) break;
            out.display.push_back(L'\n');
            first = false;
        }
        for (UINT32 k = contentEnd; k < lineEnd; ++k) out.srcToDisp[k] = (UINT32)out.display.size();
        if (lineEnd < len) {
            out.srcToDisp[lineEnd] = (UINT32)out.display.size();
            out.display.push_back(L'\n');
        }
        i = lineEnd + 1;
    }
    return out;
}

// ─── Cache ────────────────────────────────────────────────────────────────

constexpr int kTokenCount = (int)CodeToken::Count;

// Layout: rebuilt only when the text, the width or the format changes. Holding a
// reference to the format means a new format can never reuse its address.
std::wstring              s_text;
CodeLanguage              s_lang  = CodeLanguage::Json;
float                     s_width = -1.0f;
ComPtr<IDWriteTextFormat> s_format;
float                     s_cellWidth = 0.0f;   // advance of one mono character in s_format
ComPtr<IDWriteTextLayout> s_layout;
std::vector<UINT32>       s_srcToDisp;          // source index -> display index
bool                      s_colored = false;    // drawing effects applied with s_brushes

// Brushes: one per token kind, made on s_brushTarget. Holding a reference to the target
// means a new target can never reuse its address and be mistaken for it.
ComPtr<ID2D1RenderTarget>    s_brushTarget;
ComPtr<ID2D1SolidColorBrush> s_brushes[kTokenCount];

D2D1_COLOR_F TokenColor(CodeToken k, const EditorTheme& th)
{
    switch (k) {
        case CodeToken::Punctuation: return th.codePunctuation;
        case CodeToken::String:      return th.codeString;
        case CodeToken::Number:      return th.codeNumber;
        case CodeToken::Literal:     return th.codeLiteral;
        case CodeToken::Key:
        case CodeToken::Plain:
        default:                     return th.chromeTextCode;
    }
}

// Line breaks at the end would add an empty line to the height; leave them out.
UINT32 TrimmedLength(const std::wstring& text)
{
    size_t n = text.size();
    while (n > 0 && (text[n - 1] == L'\n' || text[n - 1] == L'\r')) --n;
    return (UINT32)n;
}

// Height is unbounded; the layout grows down one row per display line.
constexpr float kUnboundedHeight = 1.0e6f;

// Advance of one character in the mono format, measured once per format. A run of
// characters averages out any rounding in a single advance.
float MeasureCellWidth(IDWriteTextFormat* fmt)
{
    constexpr UINT32 kSampleCount = 64;
    const std::wstring sample(kSampleCount, L'0');
    ComPtr<IDWriteTextLayout> probe;
    if (FAILED(g_dw->CreateTextLayout(sample.c_str(), kSampleCount, fmt, kUnboundedHeight,
                                      kUnboundedHeight, probe.GetAddressOf())))
        return 0.0f;
    probe->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TEXT_METRICS m{};
    if (FAILED(probe->GetMetrics(&m))) return 0.0f;
    return m.widthIncludingTrailingWhitespace / (float)kSampleCount;
}

IDWriteTextLayout* EnsureLayout(const std::wstring& text, float width, CodeLanguage lang)
{
    if (!g_dw || !g_fmtCodeMono) return nullptr;
    const float w = std::max(width, 1.0f);
    const bool sameFormat = (s_format.Get() == g_fmtCodeMono);
    if (s_layout && sameFormat && w == s_width && lang == s_lang && text == s_text)
        return s_layout.Get();

    if (!sameFormat) {
        s_format    = g_fmtCodeMono;
        s_cellWidth = MeasureCellWidth(g_fmtCodeMono);
    }
    s_layout.Reset();
    s_srcToDisp.clear();
    s_colored = false;
    s_text  = text;
    s_lang  = lang;
    s_width = w;
    if (s_cellWidth <= 0.0f) return nullptr;

    const UINT32 len  = TrimmedLength(text);
    const UINT32 cols = (UINT32)std::max(1.0f, std::floor(w / s_cellWidth));
    WrappedText wrapped = WrapForDisplay(text, len, cols);
    if (FAILED(g_dw->CreateTextLayout(wrapped.display.c_str(), (UINT32)wrapped.display.size(),
                                      g_fmtCodeMono, w, kUnboundedHeight,
                                      s_layout.GetAddressOf()))) {
        s_layout.Reset();
        return nullptr;
    }
    // Lines are already broken to fit; the layout must not wrap them again.
    s_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    s_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    s_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    s_srcToDisp = std::move(wrapped.srcToDisp);
    return s_layout.Get();
}

void ReleaseBrushes()
{
    for (auto& b : s_brushes) b.Reset();
    s_brushTarget.Reset();
    s_colored = false;
}

bool EnsureBrushes(const EditorTheme& th)
{
    if (!g_rt) return false;
    if (s_brushTarget.Get() != g_rt) {
        ReleaseBrushes();
        for (int k = 0; k < kTokenCount; ++k) {
            if (FAILED(g_rt->CreateSolidColorBrush(TokenColor((CodeToken)k, th),
                                                   s_brushes[k].GetAddressOf()))) {
                ReleaseBrushes();
                return false;
            }
        }
        s_brushTarget = g_rt;
    }
    return true;
}

void ApplyColors(IDWriteTextLayout* layout)
{
    const UINT32 len = TrimmedLength(s_text);
    const auto spans = s_lang == CodeLanguage::Markup ? TokenizeMarkup(s_text.c_str(), len)
                                                      : TokenizeJson(s_text.c_str(), len);
    for (const CodeSpan& sp : spans) {
        // Plain and keys use the default brush passed to DrawTextLayout.
        if (sp.kind == CodeToken::Plain || sp.kind == CodeToken::Key) continue;
        if (sp.length == 0 || sp.start + sp.length > s_srcToDisp.size()) continue;
        // A span split by a soft wrap covers the inserted break and indent too; those
        // draw nothing, so the color simply carries on to the next line.
        const UINT32 first = s_srcToDisp[sp.start];
        const UINT32 last  = s_srcToDisp[sp.start + sp.length - 1];
        layout->SetDrawingEffect(s_brushes[(int)sp.kind].Get(),
                                 DWRITE_TEXT_RANGE{first, last - first + 1});
    }
    s_colored = true;
}

}  // namespace

float Editor_SourceCode_Measure(const std::wstring& text, float width, CodeLanguage lang)
{
    if (TrimmedLength(text) == 0) return 0.0f;
    IDWriteTextLayout* layout = EnsureLayout(text, width, lang);
    if (!layout) return 0.0f;
    DWRITE_TEXT_METRICS m{};
    if (FAILED(layout->GetMetrics(&m))) return 0.0f;
    return m.height;
}

void Editor_SourceCode_Draw(const std::wstring& text, D2D1_POINT_2F origin, float width,
                            float fade, const EditorTheme& th, CodeLanguage lang)
{
    if (!g_rt || TrimmedLength(text) == 0) return;
    IDWriteTextLayout* layout = EnsureLayout(text, width, lang);
    if (!layout || !EnsureBrushes(th)) return;
    if (!s_colored) ApplyColors(layout);

    const float opacity = std::clamp(fade, 0.0f, 1.0f);
    for (int k = 0; k < kTokenCount; ++k) {
        s_brushes[k]->SetColor(TokenColor((CodeToken)k, th));
        s_brushes[k]->SetOpacity(opacity);
    }
    g_rt->DrawTextLayout(origin, layout, s_brushes[(int)CodeToken::Plain].Get());
}

void Editor_SourceCode_ReleaseDeviceResources()
{
    s_layout.Reset();
    s_srcToDisp.clear();
    s_format.Reset();
    s_cellWidth = 0.0f;
    s_text.clear();
    s_width = -1.0f;
    ReleaseBrushes();
}
