// ────────────────────────────────────────────────────────────────────────────
// Glazeline — authoring-layer parser cluster.
//
// See markup_compile.h's docblock for the full scope, the cross-TU reads, the JSON/markup
// parity preservation argument, and the lifted-from ledger. This TU owns:
//
//   • Content parser (JSON path)   — ParseJElement / ParseCarousels. File-local; reached
//     only through ParseZones below.
//   • Markup AST types             — MarkupAttr / MarkupNode / MarkupDiag / MarkupCursor.
//     Anonymous-namespace-local (the types are not part of the public surface and don't
//     appear in any header).
//   • Markup parser primitives     — M* recursive-descent stack.
//   • Markup compiler              — MCompile* per-tag handlers + CompileSclToZones
//     dispatcher + MReportDiags side-log writer.
//   • Entry points                 — ParseSclZones (markup pipeline) and ParseZones (the
//     published dispatcher).
//
// All cross-TU reads land on already-published surfaces (see header docblock).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "markup_compile.h"
#include "../app_config.h"            // g_cfg.animation.breathing.*
#include "../config/config_parse.h"   // J* / JLoad* / ParseHexColor / ParseColorSpec / extern g_textColors
#include "../scene_types.h"           // Element / Slide / CarouselGroup / Zone / BadgeStyle / ColorSpec / ElemType / EffectType / ItemMode / Effect

// ─── Extern into main.cpp's TU ────────────────────────────────────────────
// g_contentPath is defined non-static in main.cpp (the same pattern that render_layout.cpp
// uses — main.cpp owns the storage; consumer TUs reach it via local extern rather than
// promoting a single string global to a header).
extern std::wstring g_contentPath;

// ─── Content parser (JSON) ───────────────────────────────────────────────────
// Badge elements resolve style from colors.json by "badge_type" name.
// Inline overrides: "background": "#hex"|"linear(...)",  "color": "#hex"|"linear(...)"
static Element ParseJElement(const std::wstring& obj,
                              const std::map<std::wstring, BadgeStyle>& styles)
{
    Element e;
    std::wstring type = JGetVal(obj, L"type");
    e.text = JGetVal(obj, L"text");

    if (type == L"badge") {
        e.type = ElemType::Badge;
        BadgeStyle s;
        e.badgeType = JGetVal(obj, L"badge_type");
        if (!e.badgeType.empty()) {
            auto it = styles.find(e.badgeType);
            if (it != styles.end()) s = it->second;
        }
        std::wstring bg = JGetVal(obj, L"background");
        if (!bg.empty()) s.bg = ParseColorSpec(bg);
        e.style = s;
    } else if (type == L"asset") {
        // Image-as-inline-element. Behaves like a badge slot in layout flow but renders a bitmap.
        // 'src' is sanitized to a basename (any path components stripped) — keeps lookups
        // confined to assets/images/ and assets/icons/ with no traversal possible.
        e.type = ElemType::Asset;
        std::wstring src = JGetVal(obj, L"src");
        size_t lastSep = src.find_last_of(L"/\\");
        e.assetSrc = (lastSep == std::wstring::npos) ? src : src.substr(lastSep + 1);
        JLoadF(obj, L"width",        e.assetWidth);
        JLoadF(obj, L"height",       e.assetHeight);
        JLoadF(obj, L"margin_left",  e.assetMarginL);
        JLoadF(obj, L"margin_right", e.assetMarginR);
    } else if (type == L"inline") {
        // Inline container: holds a sequence of text fragments rendered with NO inter-child
        // spacing. Parsed recursively so each child still gets full text-element semantics
        // (color override, named palette lookup). Non-text children are silently dropped —
        // mixing badges/assets inside an inline run is out of scope by design.
        e.type = ElemType::Inline;
        for (const auto& cObj : JArrayElems(JGetVal(obj, L"elements"))) {
            Element child = ParseJElement(cObj, styles);
            if (child.type == ElemType::Text && !child.text.empty())
                e.children.push_back(std::move(child));
        }
    } else {
        e.type = ElemType::Text;
        // Optional "color": either inline hex ("#RRGGBB" / "#RRGGBBAA") or a name from
        // colors.json's "text_colors" palette. Solid only — JSON peer of the gradient text
        // color path (markup MCompileText) stays deferred per E2/E1/E4 precedent (JSON
        // content consumers haven't materialized; markup is the authoring surface).
        // textColor type upgraded from D2D1_COLOR_F to ColorSpec; populate .solid for JSON
        // consumers (isGradient stays false → degenerate solid ColorSpec behaves
        // identically to the pre-E4 D2D1_COLOR_F path). Unknown names are silently ignored:
        // behavior matches the no-color case (default text).
        std::wstring c = JGetVal(obj, L"color");
        if (!c.empty()) {
            if (c[0] == L'#') {
                e.textColor.solid      = ParseHexColor(c);
                e.textColor.isGradient = false;
                e.hasTextColor         = true;
            } else {
                auto it = g_textColors.find(c);
                if (it != g_textColors.end()) {
                    e.textColor.solid      = it->second;
                    e.textColor.isGradient = false;
                    e.hasTextColor         = true;
                }
            }
        }

        // Optional render-only effect. Two surface forms are accepted:
        //   - Preferred: "effect": { "type": "<name>", ...params }
        //   - Legacy:    "breathing": { "enabled": true, ...params }   (kept for backcompat)
        // Either form resolves to the same internal Effect struct. Missing params fall back
        // to config.animation.<effect>.* — a single source of truth for "what does this effect
        // look like by default". Unknown effect.type names are silently ignored (None).
        auto resolveBreathing = [&](const std::wstring& blk) {
            e.effect.type     = EffectType::Breathing;
            e.effect.speed    = g_cfg.animation.breathing.speed;
            e.effect.minAlpha = g_cfg.animation.breathing.minAlpha;
            e.effect.maxAlpha = g_cfg.animation.breathing.maxAlpha;
            JLoadF(blk, L"speed",    e.effect.speed);
            JLoadF(blk, L"minAlpha", e.effect.minAlpha);
            JLoadF(blk, L"maxAlpha", e.effect.maxAlpha);
        };

        std::wstring fxBlk = JGetVal(obj, L"effect");
        if (!fxBlk.empty()) {
            std::wstring fxType = JGetVal(fxBlk, L"type");
            if (fxType == L"breathing") resolveBreathing(fxBlk);
        } else {
            std::wstring brBlk = JGetVal(obj, L"breathing");
            if (!brBlk.empty()) {
                bool enabled = false;
                JLoadB(brBlk, L"enabled", enabled);
                if (enabled) resolveBreathing(brBlk);
            }
        }

        // Clamp once at parse time so the render path can trust the values it sees.
        if (e.effect.type != EffectType::None) {
            if (e.effect.minAlpha < 0.0f) e.effect.minAlpha = 0.0f;
            if (e.effect.maxAlpha > 1.0f) e.effect.maxAlpha = 1.0f;
            if (e.effect.maxAlpha < e.effect.minAlpha) e.effect.maxAlpha = e.effect.minAlpha;
        }
    }
    return e;
}

// Parses a JSON value containing an array of carousel objects (each with "items" → "elements").
// Used by both legacy and new formats: legacy passes the root array directly; new format passes
// the per-zone "groups" array. Empty / malformed entries are filtered, never publishd.
static std::vector<CarouselGroup> ParseCarousels(const std::wstring& arr,
                                                  const std::map<std::wstring, BadgeStyle>& styles)
{
    std::vector<CarouselGroup> groups;
    for (const auto& cObj : JArrayElems(arr)) {
        CarouselGroup group;
        // Prefer the canonical "slides" key; fall back to legacy "items" for back-compat.
        std::wstring slidesArr = JGetVal(cObj, L"slides");
        if (slidesArr.empty()) slidesArr = JGetVal(cObj, L"items");
        for (const auto& iObj : JArrayElems(slidesArr)) {
            Slide item;
            std::wstring iModeStr = JGetVal(iObj, L"mode");
            if      (iModeStr == L"static") item.mode = ItemMode::Static;
            else if (iModeStr == L"ticker") item.mode = ItemMode::Ticker;
            // else: default ItemMode::Ticker
            for (const auto& eObj : JArrayElems(JGetVal(iObj, L"elements"))) {
                Element e = ParseJElement(eObj, styles);
                bool keep = false;
                switch (e.type) {
                    case ElemType::Text:     keep = !e.text.empty();      break;
                    case ElemType::Badge:    keep = true;                 break;  // empty-text badge is allowed (legacy)
                    case ElemType::Asset:    keep = !e.assetSrc.empty() && e.assetWidth > 0.0f; break;
                    case ElemType::Inline:   keep = !e.children.empty(); break;  // empty inline contributes nothing
                    case ElemType::Variable: keep = false; break;  // JSON peer deferred
                    case ElemType::Space:    keep = false; break;  // JSON peer deferred
                }
                if (keep) item.elements.push_back(std::move(e));
            }
            if (!item.elements.empty()) group.slides.push_back(std::move(item));
        }
        if (!group.slides.empty()) groups.push_back(std::move(group));
    }
    return groups;
}

// ─── Markup parser (.scl) ────────────────────────────────────────────────────
// Renderer-native authoring layer. Compiles into the existing Zone/Group/Slide/Element
// shapes — the renderer is unchanged.
//
// Hard rules (deliberate):
//   • Closed tag set: <zone> <group> <slide> <text> <badge> <asset/> <line>. Adding a tag
//     requires adding an element type to the renderer first.
//   • No mixed content. Text characters live ONLY inside <text> and <badge>. Any
//     non-whitespace text inside structural tags is a diagnostic.
//   • Strict-quoted attributes only (single OR double quotes). Every attribute has a value;
//     no HTML-style boolean shorthand.
//   • Entity escapes: &amp; &lt; &gt; &quot; &apos; only. No numeric refs, no other named
//     entities. CDATA / DOCTYPE / namespaces / processing instructions intentionally NOT
//     supported.
//   • Self-closing form <tag attrs.../> is the canonical empty-content form; <tag></tag>
//     with no children is also legal — content-model validation runs on the resolved tree,
//     not the syntactic form.
//   • Tokenizer + parser are merged into one recursive-descent flow with a stack-local
//     cursor. No separate token stream value, no AST transform passes — the MarkupNode tree
//     IS the parse output.
//   • Diagnostics are returned in a vector, never thrown. Partial-success mirrors the JSON
//     path: malformed regions degrade locally, well-formed regions still produce zones.
//     Empty results are filtered downstream by BuildContentSnapshot's gate, so a
//     totally-broken save can never publish.
//
// What this layer intentionally does NOT do (do not add without explicit architectural
// direction): no templates, no includes/imports, no selectors, no reusable components, no
// inheritance, no expressions, no scripting, no runtime DOM mutation, no generalized style
// system, no layout abstractions. Style reuse comes from the existing colors.json palettes
// — markup attributes are NAMES into those palettes.

struct MarkupAttr {
    std::wstring name;
    std::wstring value;
    int          line = 0;
    int          col  = 0;
};

struct MarkupNode {
    std::wstring             tag;       // tag name; empty for the synthetic root context
    std::vector<MarkupAttr>  attrs;
    std::wstring             text;      // raw character data; only populated for <text>/<badge>
    std::vector<MarkupNode>  children;  // structural children for non-text-bearing tags
    int                      line = 0;  // 1-based source position of '<'
    int                      col  = 0;
};

struct MarkupDiag {
    std::wstring msg;
    int          line = 0;
    int          col  = 0;
};

// Single source-of-truth for parse position + line/col tracking. Passed by
// reference through the recursive descent — no globals, no shared state.
struct MarkupCursor {
    const wchar_t* src  = nullptr;
    size_t         len  = 0;
    size_t         pos  = 0;
    int            line = 1;
    int            col  = 1;
};

static void MEmitDiag(std::vector<MarkupDiag>& diags, int line, int col,
                      const std::wstring& msg)
{
    diags.push_back({msg, line, col});
}

static wchar_t MPeek(const MarkupCursor& c, size_t off = 0)
{
    return (c.pos + off < c.len) ? c.src[c.pos + off] : L'\0';
}

static bool MMatch(const MarkupCursor& c, const wchar_t* s)
{
    size_t n = wcslen(s);
    if (c.pos + n > c.len) return false;
    return wmemcmp(c.src + c.pos, s, n) == 0;
}

static void MAdvance(MarkupCursor& c, size_t n = 1)
{
    while (n-- > 0 && c.pos < c.len) {
        if (c.src[c.pos] == L'\n') { c.line++; c.col = 1; }
        else                       { c.col++; }
        c.pos++;
    }
}

static void MSkipWS(MarkupCursor& c)
{
    while (c.pos < c.len) {
        wchar_t ch = c.src[c.pos];
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') MAdvance(c);
        else break;
    }
}

// Skip whitespace AND <!-- comments -->, repeatedly. Comments may be
// interleaved with whitespace at any structural position. Returns false ONLY
// on an unterminated comment (hard parse failure with diagnostic emitted).
static bool MSkipWSAndComments(MarkupCursor& c, std::vector<MarkupDiag>& diags)
{
    for (;;) {
        MSkipWS(c);
        if (!MMatch(c, L"<!--")) return true;
        int sLine = c.line, sCol = c.col;
        MAdvance(c, 4);
        while (c.pos < c.len && !MMatch(c, L"-->")) MAdvance(c);
        if (c.pos >= c.len) {
            MEmitDiag(diags, sLine, sCol, L"unterminated <!-- comment");
            return false;
        }
        MAdvance(c, 3);
    }
}

// Names: ASCII letter | '_' to start; letters/digits/'-'/'_' for the tail.
// Deliberately narrower than XML — covers every name we need (tags + attrs)
// and rules out grammar surprises.
static bool MIsNameStart(wchar_t ch)
{
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || ch == L'_';
}
static bool MIsNameChar(wchar_t ch)
{
    return MIsNameStart(ch) || (ch >= L'0' && ch <= L'9') || ch == L'-';
}

static bool MReadName(MarkupCursor& c, std::wstring& out)
{
    if (c.pos >= c.len || !MIsNameStart(c.src[c.pos])) return false;
    size_t start = c.pos;
    while (c.pos < c.len && MIsNameChar(c.src[c.pos])) MAdvance(c);
    out.assign(c.src + start, c.pos - start);
    return true;
}

// Expand the entity reference at the cursor (which must be on '&'). Appends
// the expanded character(s) to 'out'. Unknown references are diagnostic +
// literal '&' (cursor advances past the bare '&' so we don't loop).
static void MExpandEntity(MarkupCursor& c, std::wstring& out,
                          std::vector<MarkupDiag>& diags)
{
    int dLine = c.line, dCol = c.col;
    if      (MMatch(c, L"&amp;"))  { out.push_back(L'&');  MAdvance(c, 5); }
    else if (MMatch(c, L"&lt;"))   { out.push_back(L'<');  MAdvance(c, 4); }
    else if (MMatch(c, L"&gt;"))   { out.push_back(L'>');  MAdvance(c, 4); }
    else if (MMatch(c, L"&quot;")) { out.push_back(L'"');  MAdvance(c, 6); }
    else if (MMatch(c, L"&apos;")) { out.push_back(L'\''); MAdvance(c, 6); }
    else {
        MEmitDiag(diags, dLine, dCol,
                  L"unknown entity reference (only &amp; &lt; &gt; &quot; &apos; supported)");
        out.push_back(L'&');
        MAdvance(c);
    }
}

// Read a single quoted attribute value. Cursor must be on the opening quote
// (' or "). Reads until the matching closing quote with entity expansion.
// Bare '<' inside an attribute value is a diagnostic + literal — XML rule.
static bool MReadQuotedValue(MarkupCursor& c, std::wstring& out,
                             std::vector<MarkupDiag>& diags)
{
    int sLine = c.line, sCol = c.col;
    wchar_t quote = MPeek(c);
    if (quote != L'"' && quote != L'\'') return false;
    MAdvance(c);
    while (c.pos < c.len) {
        wchar_t ch = c.src[c.pos];
        if (ch == quote)  { MAdvance(c); return true; }
        if (ch == L'<')   {
            MEmitDiag(diags, c.line, c.col,
                      L"'<' not allowed in attribute value (use &lt; for a literal '<')");
            out.push_back(ch);
            MAdvance(c);
            continue;
        }
        if (ch == L'&')   { MExpandEntity(c, out, diags); continue; }
        out.push_back(ch);
        MAdvance(c);
    }
    MEmitDiag(diags, sLine, sCol, L"unterminated attribute value");
    return false;
}

// Whether 'name' is a tag whose body is raw text content (collected with
// entity expansion) rather than structural children. The closed-set design
// makes this a tiny in-parser rule rather than a generic content-model
// resolver — there are exactly two such tags.
static bool MIsTextBearingTag(const std::wstring& tag)
{
    // <variable> is text-bearing so values.scl's `<variable token="x">99</variable>` form
    // carries its value in node.text (entity expansion included). Content-side usage is
    // self-closing `<variable token="x"/>` — n.text stays empty and MCompileVariable's
    // "text content ignored" diagnostic only fires if an author mistakenly puts text inside
    // a content-side <variable>.
    return tag == L"text" || tag == L"badge" || tag == L"variable";
}

// Forward decl — the structural-children parser and the element parser are
// mutually recursive.
static bool MParseChildren(MarkupCursor& c, std::vector<MarkupNode>& out,
                           const std::wstring& parentTag,
                           bool& sawCloseTag, std::wstring& closeTagName,
                           std::vector<MarkupDiag>& diags);

// Read the body of a text-bearing tag (<text>/<badge>) until the matching
// </tag>. Entity references expand; all other characters are appended
// verbatim (whitespace IS preserved — text is "as authored"). Bare '<' that
// isn't '</' is a diagnostic + literal '<'. A `</X>` close tag whose name
// doesn't match the open tag is treated as literal text (cursor rewinds so
// the outer parser still sees the real close); this prevents a single typo
// like `<text>foo<b>x</b>bar</text>` from cascading through every enclosing
// structural tag and dropping subsequent siblings.
static bool MParseTextContent(MarkupCursor& c, MarkupNode& node,
                              std::vector<MarkupDiag>& diags)
{
    while (c.pos < c.len) {
        wchar_t ch = c.src[c.pos];
        if (ch == L'<') {
            if (MMatch(c, L"</")) {
                // Snapshot cursor — on a name-mismatch we rewind so the
                // outer parser can find the real close. Lenient recovery:
                // an inner-typo close tag stays as literal text, the
                // surrounding structural tree stays intact.
                MarkupCursor saved = c;
                MAdvance(c, 2);
                std::wstring closeName;
                if (!MReadName(c, closeName)) {
                    MEmitDiag(diags, saved.line, saved.col,
                              L"malformed close tag inside <" + node.tag + L">");
                    return false;
                }
                MSkipWS(c);
                if (MPeek(c) != L'>') {
                    MEmitDiag(diags, c.line, c.col,
                              L"expected '>' to close </" + closeName + L">");
                    return false;
                }
                if (closeName == node.tag) {
                    MAdvance(c);
                    return true;
                }
                // Mismatched close — rewind, diagnose, and continue reading
                // text. Pushing '<' + advance(1) keeps forward progress; the
                // remaining `/X>` is consumed as ordinary text on the next
                // iterations (no `<` until the real close), so the rest of
                // the body — and the real `</tag>` — is preserved intact.
                c = saved;
                MEmitDiag(diags, saved.line, saved.col,
                          L"close tag </" + closeName + L"> inside <" + node.tag +
                          L"> (use &lt;/" + closeName + L"&gt; to embed as text)");
                node.text.push_back(L'<');
                MAdvance(c);
                continue;
            }
            // Bare '<' inside text content. Diagnostic + treat as literal so
            // we can recover and keep reading the rest of the body.
            MEmitDiag(diags, c.line, c.col,
                      L"'<' inside <" + node.tag + L"> content (use &lt; for a literal '<')");
            node.text.push_back(L'<');
            MAdvance(c);
            continue;
        }
        if (ch == L'&') { MExpandEntity(c, node.text, diags); continue; }
        node.text.push_back(ch);
        MAdvance(c);
    }
    MEmitDiag(diags, node.line, node.col,
              L"unclosed <" + node.tag + L"> (reached end of input)");
    return false;
}

// Parse a single element. Cursor must be on '<' AND the next char must NOT
// be '/' (caller distinguishes open vs close). On success cursor is just
// past either '/>' (self-closing) or '</tag>' (paired close).
static bool MParseElement(MarkupCursor& c, MarkupNode& node,
                          std::vector<MarkupDiag>& diags)
{
    int sLine = c.line, sCol = c.col;
    if (MPeek(c) != L'<') return false;
    MAdvance(c);  // '<'

    if (!MReadName(c, node.tag)) {
        MEmitDiag(diags, c.line, c.col, L"expected tag name after '<'");
        return false;
    }
    node.line = sLine;
    node.col  = sCol;

    // Attribute list. Loop terminates on '>' (paired tag continues to body)
    // or '/>' (self-closing — element is complete).
    bool selfClose = false;
    while (c.pos < c.len) {
        MSkipWS(c);
        wchar_t ch = MPeek(c);
        if (ch == L'/') {
            MAdvance(c);
            if (MPeek(c) != L'>') {
                MEmitDiag(diags, c.line, c.col,
                          L"expected '>' immediately after '/' in self-closing tag");
                return false;
            }
            MAdvance(c);
            selfClose = true;
            break;
        }
        if (ch == L'>') { MAdvance(c); break; }
        if (!MIsNameStart(ch)) {
            MEmitDiag(diags, c.line, c.col,
                      L"expected attribute name, '>' or '/>' in <" + node.tag + L">");
            // Recovery: scan to '>' so caller can continue with siblings.
            while (c.pos < c.len && c.src[c.pos] != L'>') MAdvance(c);
            if (c.pos < c.len) MAdvance(c);
            return false;
        }
        MarkupAttr attr;
        attr.line = c.line;
        attr.col  = c.col;
        if (!MReadName(c, attr.name)) {
            MEmitDiag(diags, c.line, c.col, L"malformed attribute name");
            return false;
        }
        MSkipWS(c);
        if (MPeek(c) != L'=') {
            MEmitDiag(diags, c.line, c.col,
                      L"attribute '" + attr.name + L"' missing '=value'");
            return false;
        }
        MAdvance(c);
        MSkipWS(c);
        if (!MReadQuotedValue(c, attr.value, diags)) return false;
        node.attrs.push_back(std::move(attr));
    }
    if (selfClose) return true;

    // Paired tag — parse body. Text-bearing tags collect raw text;
    // structural tags recurse into MParseChildren.
    if (MIsTextBearingTag(node.tag)) {
        return MParseTextContent(c, node, diags);
    }

    bool sawClose = false;
    std::wstring closeName;
    if (!MParseChildren(c, node.children, node.tag, sawClose, closeName, diags))
        return false;

    if (!sawClose) {
        MEmitDiag(diags, sLine, sCol,
                  L"unclosed <" + node.tag + L"> (reached end of input)");
        return false;
    }
    if (closeName != node.tag) {
        MEmitDiag(diags, sLine, sCol,
                  L"close tag </" + closeName + L"> does not match open tag <" +
                  node.tag + L">");
    }
    return true;
}

// Parse children of a structural tag. Stops on the matching close tag
// (sawCloseTag=true; closeTagName populated) OR on EOF (sawCloseTag=false —
// caller decides if that's expected).
//
// parentTag is used for diagnostics only; pass an empty wstring at the
// top-level call so error messages read "at top level" instead of "inside
// <>".
//
// Whitespace and comments between siblings are silently consumed. Non-
// whitespace text in a structural tag is a diagnostic + skip — the closed
// no-mixed-content rule.
static bool MParseChildren(MarkupCursor& c, std::vector<MarkupNode>& out,
                           const std::wstring& parentTag,
                           bool& sawCloseTag, std::wstring& closeTagName,
                           std::vector<MarkupDiag>& diags)
{
    sawCloseTag = false;
    while (c.pos < c.len) {
        if (!MSkipWSAndComments(c, diags)) return false;
        if (c.pos >= c.len) return true;

        if (MPeek(c) != L'<') {
            int dLine = c.line, dCol = c.col;
            // Consume the run of non-tag content so we can recover.
            while (c.pos < c.len && c.src[c.pos] != L'<') MAdvance(c);
            std::wstring ctx = parentTag.empty()
                ? std::wstring(L"top level")
                : (L"<" + parentTag + L">");
            MEmitDiag(diags, dLine, dCol,
                      L"text not allowed at " + ctx +
                      L"; only <text>/<badge> carry text content");
            continue;
        }

        // '<' — either close tag or open tag. (Comments were already skipped.)
        if (MPeek(c, 1) == L'/') {
            int sLine = c.line, sCol = c.col;
            MAdvance(c, 2);
            if (!MReadName(c, closeTagName)) {
                MEmitDiag(diags, sLine, sCol, L"malformed close tag");
                return false;
            }
            MSkipWS(c);
            if (MPeek(c) != L'>') {
                MEmitDiag(diags, c.line, c.col,
                          L"expected '>' to close </" + closeTagName + L">");
                return false;
            }
            MAdvance(c);
            sawCloseTag = true;
            return true;
        }

        // Open tag — recurse. On parse failure, advance to the next '<' so
        // sibling parsing can resume; this prevents a single broken tag from
        // killing the rest of the document.
        MarkupNode child;
        if (!MParseElement(c, child, diags)) {
            while (c.pos < c.len && c.src[c.pos] != L'<') MAdvance(c);
            continue;
        }
        out.push_back(std::move(child));
    }
    return true;  // EOF — caller checks sawCloseTag
}

// Top-level entry: drives MParseChildren with an empty parentTag so error
// messages read naturally for the top-level context. A stray close tag at
// top level is a diagnostic but not a hard failure.
static std::vector<MarkupNode> MParseMarkup(const std::wstring& src,
                                             std::vector<MarkupDiag>& diags)
{
    std::vector<MarkupNode> roots;
    MarkupCursor c;
    c.src  = src.data();
    c.len  = src.size();
    c.pos  = 0;
    c.line = 1;
    c.col  = 1;

    // Optional UTF-16 BOM. Source is normally UTF-8 (decoded to UTF-16 by
    // MultiByteToWideChar); a BOM is rare but harmless to skip.
    if (MPeek(c) == 0xFEFF) MAdvance(c);

    bool sawClose = false;
    std::wstring closeName;
    MParseChildren(c, roots, std::wstring(), sawClose, closeName, diags);
    if (sawClose) {
        MEmitDiag(diags, c.line, c.col,
                  L"stray close tag </" + closeName + L"> at top level");
    }
    return roots;
}

// ─── Markup compiler (.scl → Zone tree) ──────────────────────────────────────
// Walks the MarkupNode tree produced by the parser and emits the existing
// Zone/CarouselGroup/Slide/Element shapes — the same data ParseJElement
// produces from JSON. Field-resolution helpers (palettes, color literals,
// effect defaults) are shared with the JSON path so the two surface forms
// resolve identically once decoded.
//
// Per-element 'keep' rules and per-container 'non-empty' filters mirror the
// JSON parser exactly. A malformed region produces diagnostics + drops
// elements; well-formed regions still build zones.

static const MarkupAttr* MFindAttr(const MarkupNode& n, const wchar_t* name)
{
    for (const auto& a : n.attrs) if (a.name == name) return &a;
    return nullptr;
}

// Strict float parse: rejects trailing garbage. Empty / unparsable values
// leave 'out' untouched (matching the JLoadF semantics: missing key → keep
// default).
static bool MTryFloat(const std::wstring& s, float& out)
{
    if (s.empty()) return false;
    wchar_t* end = nullptr;
    float v = wcstof(s.c_str(), &end);
    if (end == s.c_str()) return false;
    while (*end == L' ' || *end == L'\t') ++end;
    if (*end != L'\0') return false;
    out = v;
    return true;
}

// Validate that every attribute on 'n' appears in 'allowed'. Unknowns emit
// a diagnostic but do not fail — the compiler keeps building so a single
// typo doesn't drop the whole zone.
static void MValidateAllowedAttrs(const MarkupNode& n,
                                  std::initializer_list<const wchar_t*> allowed,
                                  std::vector<MarkupDiag>& diags)
{
    for (const auto& a : n.attrs) {
        bool ok = false;
        for (const wchar_t* w : allowed) if (a.name == w) { ok = true; break; }
        if (!ok) {
            MEmitDiag(diags, a.line, a.col,
                      L"unknown attribute '" + a.name + L"' on <" + n.tag + L">");
        }
    }
}

// effect="<name>" + optional speed / min-alpha / max-alpha. Mirrors the JSON
// path's defaults-from-config behavior. Unknown effect names diagnostic +
// no-effect; clamp invariants applied at parse time so render trusts values.
static void MApplyEffectAttrs(Element& e, const MarkupNode& n,
                              std::vector<MarkupDiag>& diags)
{
    const MarkupAttr* fx = MFindAttr(n, L"effect");
    if (!fx) return;
    if (fx->value == L"breathing") {
        e.effect.type     = EffectType::Breathing;
        e.effect.speed    = g_cfg.animation.breathing.speed;
        e.effect.minAlpha = g_cfg.animation.breathing.minAlpha;
        e.effect.maxAlpha = g_cfg.animation.breathing.maxAlpha;
        if (auto a = MFindAttr(n, L"speed"))     MTryFloat(a->value, e.effect.speed);
        if (auto a = MFindAttr(n, L"min-alpha")) MTryFloat(a->value, e.effect.minAlpha);
        if (auto a = MFindAttr(n, L"max-alpha")) MTryFloat(a->value, e.effect.maxAlpha);
        if (e.effect.minAlpha < 0.0f)              e.effect.minAlpha = 0.0f;
        if (e.effect.maxAlpha > 1.0f)              e.effect.maxAlpha = 1.0f;
        if (e.effect.maxAlpha < e.effect.minAlpha) e.effect.maxAlpha = e.effect.minAlpha;
    } else {
        MEmitDiag(diags, fx->line, fx->col,
                  L"unknown effect '" + fx->value + L"' on <" + n.tag +
                  L"> (supported: breathing)");
    }
}

// Tri-state decoration parser: "on" → 2, "off" → 1, anything else (incl. empty) → 0
// (inherit).
static int MParseDecoration(const std::wstring& s)
{
    if (s == L"on")  return 2;
    if (s == L"off") return 1;
    return 0;
}

// Color attribute resolution shared by <text> and <line>. Sets e.hasTextColor AND
// e.textColor (ColorSpec) on success. Three accepted forms:
//   • "#hex"        — solid hex, populates textColor.solid.
//   • "linear(...)" — gradient, populates textColor's gradient fields via the existing
//     ParseColorSpec. Same syntax backgrounds/badges use; round-trips through
//     EmitColorSpecValue.
//   • palette name  — looked up against g_textColors (solid-only palette). Unknown name
//     emits a diagnostic; e.textColor unchanged.
static void MApplyColorAttr(Element& e, const MarkupAttr* col,
                            std::vector<MarkupDiag>& diags)
{
    if (!col || col->value.empty()) return;
    const std::wstring& v = col->value;
    if (v[0] == L'#') {
        e.textColor.solid      = ParseHexColor(v);
        e.textColor.isGradient = false;
        e.textColor.gradStops.clear();
        e.hasTextColor         = true;
    } else if (v.rfind(L"linear(", 0) == 0) {
        e.textColor    = ParseColorSpec(v);
        e.hasTextColor = true;
    } else {
        auto it = g_textColors.find(v);
        if (it != g_textColors.end()) {
            e.textColor.solid      = it->second;
            e.textColor.isGradient = false;
            e.textColor.gradStops.clear();
            e.hasTextColor         = true;
        } else {
            MEmitDiag(diags, col->line, col->col,
                      L"unknown text color '" + v +
                      L"' (not in colors.json text_colors)");
        }
    }
}

// Per-Element typography + decoration attribute application. Shared by MCompileText
// (slide-level <text> + inline-child <text>) and MCompileLine. Missing attributes leave
// sentinel defaults that resolve at shape time — byte-identical to the pre-slice path for
// content that lacks any overrides.
static void MApplyTypographyAttrs(Element& e, const MarkupNode& n)
{
    if (auto a = MFindAttr(n, L"weight")) {
        if (!a->value.empty()) e.fontWeight = ParseFontWeight(a->value);
    }
    if (auto a = MFindAttr(n, L"italic")) {
        if (!a->value.empty()) {
            // Tri-state collapse: oblique folds into italic (synthesis handles
            // either at render time). Same as ZoneConfig.fontItalic.
            const DWRITE_FONT_STYLE st = ParseFontStyle(a->value);
            e.fontItalic = (st == DWRITE_FONT_STYLE_NORMAL) ? 1 : 2;
        }
    }
    if (auto a = MFindAttr(n, L"size")) {
        float v = 0.0f;
        if (MTryFloat(a->value, v) && v > 0.0f) e.fontSize = v;
    }
    if (auto a = MFindAttr(n, L"family")) {
        if (!a->value.empty()) e.fontFamily = a->value;
    }
    if (auto a = MFindAttr(n, L"underline")) {
        e.underline = MParseDecoration(a->value);
    }
    if (auto a = MFindAttr(n, L"strike")) {
        e.strikethrough = MParseDecoration(a->value);
    }
}

// Compile a <text> node into a Text element.
//
//   • color  = "#hex" | palette name | "linear(angle,#stop pct%,...)"   (E4 added gradient)
//   • weight = thin|light|regular|medium|semibold|bold|extrabold|black
//   • italic = italic|oblique|normal      (oblique folds into italic — same tri-state
//     collapse as ZoneConfig)
//   • size   = float                       (logical pixels, like font_size)
//   • family = font family name            (system collection HIT or Geist fallback per
//     ResolveFamilyToColl)
//   • underline = on|off
//   • strike    = on|off
//
// Missing attributes leave sentinel defaults that resolve to zone-level typography at shape
// time — byte-identical to the pre-slice path for content that lacks per-Element overrides.
// NOTE: the JSON peer (ParseJElement) does NOT read the typography/decoration attributes
// (E1/E4 deferred symmetry).
static bool MCompileText(const MarkupNode& n, Element& e,
                         std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n,
        { L"color", L"effect", L"speed", L"min-alpha", L"max-alpha",
          L"weight", L"italic", L"size", L"family",
          L"underline", L"strike" }, diags);
    e.type = ElemType::Text;
    e.text = n.text;
    MApplyColorAttr(e, MFindAttr(n, L"color"), diags);
    MApplyTypographyAttrs(e, n);
    MApplyEffectAttrs(e, n, diags);
    return !e.text.empty();
}

// Compile a <badge> node. Empty-text badges are kept (legacy JSON behavior:
// the pill renders even with no inner text).
static bool MCompileBadge(const MarkupNode& n, Element& e,
                          const std::map<std::wstring, BadgeStyle>& styles,
                          std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n, { L"type", L"background" }, diags);
    e.type = ElemType::Badge;
    e.text = n.text;
    BadgeStyle s;
    if (auto t = MFindAttr(n, L"type")) {
        e.badgeType = t->value;
        if (!e.badgeType.empty()) {
            auto it = styles.find(e.badgeType);
            if (it != styles.end()) s = it->second;
            else MEmitDiag(diags, t->line, t->col,
                           L"unknown badge type '" + t->value +
                           L"' (not in colors.json badge_types)");
        }
    }
    if (auto bg = MFindAttr(n, L"background")) {
        if (!bg->value.empty()) s.bg = ParseColorSpec(bg->value);
    }
    e.style = s;
    return true;
}

// Compile an <asset/> node. src + width are required (matches the JSON
// 'keep' rule). Children/text are not allowed and produce diagnostics.
static bool MCompileAsset(const MarkupNode& n, Element& e,
                          std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n,
        { L"src", L"width", L"height", L"margin-left", L"margin-right" }, diags);
    e.type = ElemType::Asset;
    if (auto src = MFindAttr(n, L"src")) {
        std::wstring v = src->value;
        size_t lastSep = v.find_last_of(L"/\\");
        e.assetSrc = (lastSep == std::wstring::npos) ? v : v.substr(lastSep + 1);
    }
    if (auto a = MFindAttr(n, L"width"))        MTryFloat(a->value, e.assetWidth);
    if (auto a = MFindAttr(n, L"height"))       MTryFloat(a->value, e.assetHeight);
    if (auto a = MFindAttr(n, L"margin-left"))  MTryFloat(a->value, e.assetMarginL);
    if (auto a = MFindAttr(n, L"margin-right")) MTryFloat(a->value, e.assetMarginR);

    if (!n.children.empty())
        MEmitDiag(diags, n.line, n.col, L"<asset> must be empty (no children)");
    if (e.assetSrc.empty()) {
        MEmitDiag(diags, n.line, n.col, L"<asset> requires 'src' attribute");
        return false;
    }
    if (e.assetWidth <= 0.0f) {
        MEmitDiag(diags, n.line, n.col, L"<asset> requires 'width' > 0");
        return false;
    }
    return true;
}

// Forward decls — MCompileLine dispatches into the per-tag compilers for its
// mixed-type children. Helpers below stay above the table; the actual
// compilers (Badge / Asset / Variable) live further down the file but were
// declared file-static earlier so we can reach them here.
static bool MCompileBadge   (const MarkupNode& n, Element& e,
                              const std::map<std::wstring, BadgeStyle>& styles,
                              std::vector<MarkupDiag>& diags);
static bool MCompileAsset   (const MarkupNode& n, Element& e,
                              std::vector<MarkupDiag>& diags);
static bool MCompileVariable(const MarkupNode& n, Element& e,
                              std::vector<MarkupDiag>& diags);

// Opened two surfaces:
//
//   1. INLINE-CARRIED TYPOGRAPHY (§2.Q1 + §2.Q6). The <line> tag accepts the same
//      typography / color / decoration / effect attributes <text> does; these apply at
//      WINDOW scope and propagate to children whose own corresponding field is sentinel
//      (PostProcessInlineElement performs the propagation at shape time). Single source of
//      truth: the typography popup commits to the Inline; render-time resolution composes
//      child override → Inline → zone.
//
//   2. MIXED CHILD TYPES. <line> children may now be {<text>, <variable>, <badge>,
//      <asset>}. <space> stays slide-level only (rejected here). Existing
//      all-<text>-children content keeps the same parse tree — Variable/Badge/Asset
//      children only appear in NEW content authored by the editor (U4 spotlight) or
//      hand-edits.
static bool MCompileLine(const MarkupNode& n, Element& e,
                         const std::map<std::wstring, BadgeStyle>& styles,
                         std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n,
        { L"color", L"effect", L"speed", L"min-alpha", L"max-alpha",
          L"weight", L"italic", L"size", L"family",
          L"underline", L"strike" }, diags);
    e.type = ElemType::Inline;
    MApplyColorAttr(e, MFindAttr(n, L"color"), diags);
    MApplyTypographyAttrs(e, n);
    MApplyEffectAttrs(e, n, diags);
    for (const auto& child : n.children) {
        Element c;
        bool keep = false;
        if      (child.tag == L"text")     keep = MCompileText    (child, c, diags);
        else if (child.tag == L"variable") keep = MCompileVariable(child, c, diags);
        else if (child.tag == L"badge")    keep = MCompileBadge   (child, c, styles, diags);
        else if (child.tag == L"asset")    keep = MCompileAsset   (child, c, diags);
        else {
            // Other tags are out of scope by design (closed tag set).
            MEmitDiag(diags, child.line, child.col,
                      L"<line> may only contain <text>/<variable>/<badge>/<asset>; got <" +
                      child.tag + L">");
            continue;
        }
        if (keep) e.children.push_back(std::move(c));
    }

    return !e.children.empty();
}

// Self-closing, slide-level only (MCompileLine rejects it). Single attribute `width` —
// logical-pixel gap width. Sentinel 0.0f means degenerate zero-width gap (no flow
// contribution); serializer omits the width attribute when 0.
//
// The author specifies visual width explicitly — no implicit default. A bare <space/> with
// no width is dropped (would render as a nothing-element); <space width="32"/> contributes
// a 32-pixel gap to the slide's flow.
static bool MCompileSpace(const MarkupNode& n, Element& e,
                          std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n, { L"width" }, diags);
    e.type = ElemType::Space;
    if (auto a = MFindAttr(n, L"width")) MTryFloat(a->value, e.spaceWidth);
    if (!n.children.empty())
        MEmitDiag(diags, n.line, n.col, L"<space> must be empty (no children)");
    if (!n.text.empty())
        MEmitDiag(diags, n.line, n.col, L"<space> text content is ignored");
    if (e.spaceWidth <= 0.0f) {
        MEmitDiag(diags, n.line, n.col, L"<space> requires 'width' > 0");
        return false;
    }
    return true;
}

// Attribute surface is exactly `token` for now — the dotted-path binding name. The element
// carries no text body (text content inside <variable> is a diagnostic + ignored; the
// binding's value comes from the runtime registry at shape time, not from the authoring
// source). Empty-token elements are dropped (a Variable without a binding is meaningless).
static bool MCompileVariable(const MarkupNode& n, Element& e,
                              std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n, { L"token" }, diags);
    e.type = ElemType::Variable;
    if (auto t = MFindAttr(n, L"token")) e.tokenId = t->value;
    if (!n.text.empty()) {
        // <variable token="x">stuff</variable> — the 'stuff' is silently
        // ignored, but emit a diagnostic so the author knows it didn't make
        // it into the runtime render. Self-closing form <variable token="x"/>
        // is the canonical shape.
        MEmitDiag(diags, n.line, n.col,
                  L"<variable> text content is ignored; value comes from values.scl at runtime");
    }
    if (e.tokenId.empty()) {
        MEmitDiag(diags, n.line, n.col,
                  L"<variable> requires a non-empty 'token' attribute");
        return false;
    }
    return true;
}

static bool MCompileSlide(const MarkupNode& n, Slide& slide,
                          const std::map<std::wstring, BadgeStyle>& styles,
                          std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n, { L"mode" }, diags);
    if (auto m = MFindAttr(n, L"mode")) {
        if      (m->value == L"static") slide.mode = ItemMode::Static;
        else if (m->value == L"ticker") slide.mode = ItemMode::Ticker;
        else MEmitDiag(diags, m->line, m->col,
                       L"<slide> mode must be 'ticker' or 'static'; got '" +
                       m->value + L"'");
    }
    for (const auto& child : n.children) {
        Element e;
        bool keep = false;
        if      (child.tag == L"text")     keep = MCompileText    (child, e, diags);
        else if (child.tag == L"badge")    keep = MCompileBadge   (child, e, styles, diags);
        else if (child.tag == L"asset")    keep = MCompileAsset   (child, e, diags);
        else if (child.tag == L"line")     keep = MCompileLine    (child, e, styles, diags);
        else if (child.tag == L"variable") keep = MCompileVariable(child, e, diags);
        else if (child.tag == L"space")    keep = MCompileSpace   (child, e, diags);
        else {
            MEmitDiag(diags, child.line, child.col,
                      L"<slide> may only contain <text>/<badge>/<asset>/<line>/<variable>/<space>; got <" +
                      child.tag + L">");
            continue;
        }
        if (keep) slide.elements.push_back(std::move(e));
    }
    return !slide.elements.empty();
}

static bool MCompileGroup(const MarkupNode& n, CarouselGroup& group,
                          const std::map<std::wstring, BadgeStyle>& styles,
                          std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n, {}, diags);
    for (const auto& child : n.children) {
        if (child.tag != L"slide") {
            MEmitDiag(diags, child.line, child.col,
                      L"<group> may only contain <slide>; got <" + child.tag + L">");
            continue;
        }
        Slide s;
        if (MCompileSlide(child, s, styles, diags))
            group.slides.push_back(std::move(s));
    }
    return !group.slides.empty();
}

static bool MCompileZone(const MarkupNode& n, Zone& zone,
                         const std::map<std::wstring, BadgeStyle>& styles,
                         std::vector<MarkupDiag>& diags)
{
    MValidateAllowedAttrs(n,
        { L"role", L"id", L"x", L"y", L"width", L"height" }, diags);

    if (auto a = MFindAttr(n, L"role"))   zone.role   = a->value;
    if (auto a = MFindAttr(n, L"id"))     zone.id     = a->value;
    if (zone.role.empty()) zone.role = zone.id;
    if (zone.id.empty())   zone.id   = zone.role;
    if (auto a = MFindAttr(n, L"x"))      MTryFloat(a->value, zone.x);
    if (auto a = MFindAttr(n, L"y"))      MTryFloat(a->value, zone.y);
    if (auto a = MFindAttr(n, L"width"))  MTryFloat(a->value, zone.width);
    if (auto a = MFindAttr(n, L"height")) MTryFloat(a->value, zone.height);
    zone.baseX      = zone.x;
    zone.baseY      = zone.y;
    zone.baseWidth  = zone.width;
    zone.baseHeight = zone.height;

    if (zone.role.empty() && zone.id.empty()) {
        MEmitDiag(diags, n.line, n.col, L"<zone> requires 'role' or 'id' attribute");
        return false;
    }
    for (const auto& child : n.children) {
        if (child.tag != L"group") {
            MEmitDiag(diags, child.line, child.col,
                      L"<zone> may only contain <group>; got <" + child.tag + L">");
            continue;
        }
        CarouselGroup g;
        if (MCompileGroup(child, g, styles, diags))
            zone.groups.push_back(std::move(g));
    }
    return true;   // a zone without slides is valid; it just shows nothing
}

static std::vector<Zone> CompileSclToZones(
    const std::vector<MarkupNode>& roots,
    const std::map<std::wstring, BadgeStyle>& styles,
    std::vector<MarkupDiag>& diags)
{
    std::vector<Zone> zones;
    for (const auto& root : roots) {
        if (root.tag != L"zone") {
            MEmitDiag(diags, root.line, root.col,
                      L"top-level node must be <zone>; got <" + root.tag + L">");
            continue;
        }
        Zone z;
        if (MCompileZone(root, z, styles, diags))
            zones.push_back(std::move(z));
    }
    return zones;
}

// Surface diagnostics through two channels:
//   • OutputDebugStringW — the project's existing debug channel (only visible when a
//     debugger / DebugView is listening).
//   • <content_path>.log — UTF-8 side log next to the source file. Always rewritten per
//     parse so authors who are mid-edit can tail it; an empty file means the last parse was
//     clean. This is the channel authors actually see — OutputDebugStringW alone is
//     invisible without tooling.
//
// Diagnostic count is capped at 20 in BOTH channels so a totally-broken file doesn't flood
// either log.
//
// Diagnostics are sorted by source (line, col) before output so authors fixing errors
// top-to-bottom see them in source order. Without sorting, all parser diagnostics print
// first, then all compiler diagnostics — which causes the log to jump back up the file at
// the parser/compiler boundary. stable_sort keeps the original order for ties (e.g. two
// diagnostics on the same line from different layers stay in emission order). `sourcePath`
// parameter so the values-side caller can route its diagnostics to assets/values.scl.log
// instead of stomping content.scl.log. The content-side caller (ParseSclZones) keeps
// passing g_contentPath; the values-side caller (ParseValuesScl) passes its own path.
static std::mutex   s_problemMu;
static std::wstring s_problem;

std::wstring ContentProblem()
{
    std::lock_guard<std::mutex> lk(s_problemMu);
    return s_problem;
}

void ContentProblem_NoteMissingImage(const std::wstring& basename)
{
    std::lock_guard<std::mutex> lk(s_problemMu);
    if (s_problem.empty()) s_problem = L"Image not found: " + basename;
}

static void MReportDiags(const std::vector<MarkupDiag>& diagsIn,
                         const std::wstring& sourcePath)
{
    std::vector<MarkupDiag> diags = diagsIn;
    std::stable_sort(diags.begin(), diags.end(),
        [](const MarkupDiag& a, const MarkupDiag& b) {
            if (a.line != b.line) return a.line < b.line;
            return a.col < b.col;
        });

    if (sourcePath == g_contentPath) {
        std::wstring problem;
        if (!diags.empty()) {
            problem = L"Line " + std::to_wstring(diags[0].line) + L": " + diags[0].msg;
            if (diags.size() > 1) problem += L" (and " + std::to_wstring(diags.size() - 1) + L" more)";
        }
        std::lock_guard<std::mutex> lk(s_problemMu);
        s_problem = std::move(problem);
    }

    // Side log first (always rewrite, even on clean parse).
    if (!sourcePath.empty()) {
        std::wstring logPath = sourcePath + L".log";
        std::ofstream f(logPath.c_str(), std::ios::binary | std::ios::trunc);
        if (f.is_open()) {
            auto wToUtf8 = [](const std::wstring& w) {
                if (w.empty()) return std::string();
                int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                            nullptr, 0, nullptr, nullptr);
                std::string out((size_t)n, '\0');
                WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                    &out[0], n, nullptr, nullptr);
                return out;
            };
            char hdr[128];
            sprintf_s(hdr, "glazeline markup parse: %zu diagnostic(s)\n", diags.size());
            f << hdr;
            size_t shown = 0;
            for (const auto& d : diags) {
                if (shown++ >= 20) { f << "  (additional diagnostics truncated)\n"; break; }
                char prefix[64];
                sprintf_s(prefix, "  line %d:%d: ", d.line, d.col);
                f << prefix << wToUtf8(d.msg) << '\n';
            }
        }
    }

    if (diags.empty()) return;
    wchar_t hdr[128];
    swprintf_s(hdr, L"[glazeline] markup parse: %zu diagnostic(s)\n", diags.size());
    OutputDebugStringW(hdr);
    size_t shown = 0;
    for (const auto& d : diags) {
        if (shown++ >= 20) {
            OutputDebugStringW(L"[glazeline]   (additional diagnostics truncated)\n");
            break;
        }
        wchar_t prefix[64];
        swprintf_s(prefix, L"[glazeline]   line %d:%d: ", d.line, d.col);
        std::wstring full = std::wstring(prefix) + d.msg + L"\n";
        OutputDebugStringW(full.c_str());
    }
}

// Top-level: parse + compile + report diagnostics. Wraps the markup pipeline
// for ParseZones to call once it has detected a markup-shaped source.
//
// A clean parse that produces zero zones (empty source / BOM-only / comments-
// only / a top-level note that yielded nothing) gets one synthesized "no
// <zone> in source" diagnostic so the side log reflects the current source
// state instead of going stale at the previous parse's content.
//
// JSON-content-in-.scl detection: when the path is .scl (extension fast-path
// in ParseZones) and the first non-WS character is '{' or '[', the markup
// parser would emit a generic "text not allowed at top level" diag for every
// stray brace/bracket — confusing for an author who renamed content.json to
// content.scl by mistake. Surface a SPECIFIC diagnostic up front so they can
// fix it immediately.
static std::vector<Zone> ParseSclZones(const std::wstring& src,
                                       const std::map<std::wstring, BadgeStyle>& styles)
{
    std::vector<MarkupDiag> diags;

    size_t first = src.find_first_not_of(L" \t\r\n\xFEFF");
    if (first != std::wstring::npos && (src[first] == L'{' || src[first] == L'[')) {
        // Compute the line/col of the offending char so authors can navigate.
        int line = 1, col = 1;
        for (size_t i = 0; i < first; ++i) {
            if (src[i] == L'\n') { line++; col = 1; } else { col++; }
        }
        wchar_t shape = src[first];
        MEmitDiag(diags, line, col,
                  std::wstring(L"file looks like JSON ('") + shape +
                  L"' at top level) but extension is .scl — markup files start "
                  L"with <zone>; rename to content.json to use the JSON parser, "
                  L"or rewrite as markup");
        // Don't run the markup parser — every brace would emit a follow-up
        // "text not allowed" diag that drowns out the real one.
        MReportDiags(diags, g_contentPath);
        return {};
    }

    auto roots = MParseMarkup(src, diags);
    auto zones = CompileSclToZones(roots, styles, diags);
    if (zones.empty() && diags.empty()) {
        MEmitDiag(diags, 1, 1, L"no <zone> elements in source");
    }
    MReportDiags(diags, g_contentPath);
    return zones;
}

// Content sources support three top-level shapes, all producing the same
// std::vector<Zone> output:
//   • Markup:  <zone>...</zone>                            (.scl, see ParseSclZones)
//   • Modern:  { "zones": [ { id, x, y, width, height, "groups": [...] }, ... ] }
//   • Legacy:  [ { "items": [...] }, ... ]                 (root array of carousels)
//
// Detection is by first non-whitespace character: '<' → markup, '{' → modern
// JSON, '[' → legacy JSON. The renderer / hot-reload / snapshot pipeline
// downstream is identical regardless of which source produced the zones.
//
// Legacy is auto-wrapped into a single zone (id="main", design rect 0,0,1,1)
// so the scaling factor is identity — visual behavior matches the pre-zone
// renderer exactly.
std::vector<Zone> ParseZones(const wchar_t* path,
                             const std::map<std::wstring, BadgeStyle>& styles)
{
    std::vector<Zone> zones;
    std::ifstream file(path);
    if (!file.is_open()) return zones;

    std::string raw((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::wstring src;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, nullptr, 0);
    if (wlen > 1) {
        src.resize(wlen - 1);
        MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, &src[0], wlen);
    }

    // Extension fast-path: a .scl path always routes through ParseSclZones,
    // even for an empty / whitespace-only file. Reason: the markup pipeline
    // owns the side-log file (content.scl.log) — if we early-returned here on
    // empty input, that log would go stale and authors would see diagnostics
    // from a previous edit. ParseSclZones synthesizes a "no <zone>" diagnostic
    // for the empty case so the side log always reflects the current source.
    auto pathEndsWith = [path](const wchar_t* suf) {
        size_t pLen = wcslen(path), sLen = wcslen(suf);
        return pLen >= sLen && _wcsicmp(path + pLen - sLen, suf) == 0;
    };
    if (pathEndsWith(L".scl")) return ParseSclZones(src, styles);

    // Detect format by first non-whitespace character (BOM treated as whitespace).
    //   '<' → markup (file misnamed but content is markup)
    //   '{' → modern JSON
    //   '[' → legacy JSON
    size_t firstNonWs = src.find_first_not_of(L" \t\r\n\xFEFF");
    if (firstNonWs == std::wstring::npos) return zones;

    if (src[firstNonWs] == L'<') {
        return ParseSclZones(src, styles);
    }

    // Helper: capture parsed positions as the zone's "base" — the value to revert to whenever
    // a profile override is removed. Called inline below so both paths stay tight.
    auto seedBase = [](Zone& z) {
        z.baseX = z.x; z.baseY = z.y;
        z.baseWidth = z.width; z.baseHeight = z.height;
    };

    if (src[firstNonWs] == L'[') {
        // Legacy [...] format: wrap all parsed carousels into a single implicit "main" zone
        // (role + id both = "main"), so config-side role/id overrides apply unchanged.
        Zone def;
        def.role   = L"main";
        def.id     = L"main";
        def.x      = 0.0f;
        def.y      = 0.0f;
        def.width  = 1.0f;
        def.height = 1.0f;
        seedBase(def);
        def.groups = ParseCarousels(src, styles);
        if (!def.groups.empty()) zones.push_back(std::move(def));
        return zones;
    }

    std::wstring zonesArr = JGetVal(src, L"zones");
    for (const auto& zObj : JArrayElems(zonesArr)) {
        Zone z;
        // Identity: role (preferred) + id (instance). Either is acceptable on its own —
        // the missing field defaults to the present one for back-compat.
        z.role = JGetVal(zObj, L"role");
        z.id   = JGetVal(zObj, L"id");
        if (z.role.empty()) z.role = z.id;
        if (z.id.empty())   z.id   = z.role;
        JLoadF(zObj, L"x",      z.x);
        JLoadF(zObj, L"y",      z.y);
        JLoadF(zObj, L"width",  z.width);
        JLoadF(zObj, L"height", z.height);
        seedBase(z);
        z.groups = ParseCarousels(JGetVal(zObj, L"groups"), styles);
        if (!z.groups.empty()) zones.push_back(std::move(z));
    }
    return zones;
}

// Reuses MParseMarkup (the markup primitive used for content.scl) but the compiled output
// is a flat token→value map, not a Zone tree. Closed top-level set: <variable token="..." >
// text </variable> only. Top-level non-<variable> elements are diagnostic + dropped. Empty
// body inside <variable> stores an empty string — the resolver treats it as bound to empty
// (still a hit; NOT the dotted-path fallback).
//
// Side log lands at <path>.log via MReportDiags (the same Markup diagnostic channel
// content.scl uses, parameterized by sourcePath).
std::map<std::wstring, std::wstring> ParseValuesScl(const wchar_t* path)
{
    std::map<std::wstring, std::wstring> out;
    std::ifstream file(path);
    if (!file.is_open()) return out;

    std::string raw((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::wstring src;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, nullptr, 0);
    if (wlen > 1) {
        src.resize(wlen - 1);
        MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, &src[0], wlen);
    }

    std::vector<MarkupDiag> diags;
    auto roots = MParseMarkup(src, diags);

    for (const auto& root : roots) {
        if (root.tag != L"variable") {
            MEmitDiag(diags, root.line, root.col,
                      L"values.scl top-level node must be <variable>; got <" +
                      root.tag + L">");
            continue;
        }
        // Allowed attrs: token only. Mirrors MCompileVariable's surface.
        for (const auto& a : root.attrs) {
            if (a.name != L"token") {
                MEmitDiag(diags, a.line, a.col,
                          L"unknown attribute '" + a.name + L"' on <variable>");
            }
        }
        std::wstring token;
        for (const auto& a : root.attrs) {
            if (a.name == L"token") { token = a.value; break; }
        }
        if (token.empty()) {
            MEmitDiag(diags, root.line, root.col,
                      L"<variable> requires a non-empty 'token' attribute");
            continue;
        }
        // Last write wins on duplicate tokens — diagnostic emitted so the
        // author notices, but the parse still produces a usable registry.
        if (out.find(token) != out.end()) {
            MEmitDiag(diags, root.line, root.col,
                      L"duplicate <variable> token '" + token +
                      L"'; later value overrides earlier");
        }
        out[token] = root.text;
    }

    if (out.empty() && diags.empty()) {
        MEmitDiag(diags, 1, 1, L"no <variable> elements in source");
    }
    MReportDiags(diags, std::wstring(path));
    return out;
}
