// ────────────────────────────────────────────────────────────────────────────
// Glazeline — content serializer + round-trip equality (implementation).
//
// See markup_serialize.h for the cluster's role, round-trip contract, and acknowledged data
// losses. This TU is a pure-function island: no globals of its own; reads
// g_cfg.animation.breathing.* only for the "elide effect-defaults" emit optimization.
//
// Determinism is load-bearing for G2 idempotence. Every emit path makes a deterministic
// choice (canonical attribute order, FmtFloat3 normalizing "37.0" and "37.000" to "37",
// EmitColorSpecValue producing uppercase hex, CRLF terminators throughout). The first time
// content.gzl rounds through the serializer it normalizes; subsequent rounds are
// byte-identical to the first.
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE

#include "markup_serialize.h"

#include <cstring>
#include <cwchar>

#include "../app_config.h"             // g_cfg.animation.breathing.*
#include "../config/config_parse.h"    // FmtFloat3 / FontWeightStr / FontStyleStr / EmitColorSpecValue

namespace {

// ─── Header capture ───────────────────────────────────────────
// Walks src skipping whitespace + `<!-- ... -->` comments, returns the position of the
// first non-comment, non-whitespace character. Matches MSkipWSAndComments in
// markup_compile.cpp but returns position instead of discarding. Tolerates unterminated
// comments by stopping at the unterminated `<!--` itself (the parser will emit its own
// diagnostic; the header stays whatever was authored before the broken comment).
size_t FindFirstNonHeaderChar(const std::wstring& src)
{
    size_t i = 0;
    const size_t n = src.size();
    // Optional UTF-16 BOM (rare; harmless to skip alongside whitespace).
    if (i < n && src[i] == 0xFEFF) ++i;
    for (;;) {
        // Skip whitespace.
        while (i < n && (src[i] == L' ' || src[i] == L'\t' ||
                          src[i] == L'\r' || src[i] == L'\n')) ++i;
        if (i >= n) return i;
        // Check for <!-- comment -->.
        if (i + 4 <= n &&
            src[i] == L'<' && src[i+1] == L'!' && src[i+2] == L'-' && src[i+3] == L'-')
        {
            size_t commentStart = i;
            i += 4;
            while (i + 3 <= n &&
                   !(src[i] == L'-' && src[i+1] == L'-' && src[i+2] == L'>')) ++i;
            if (i + 3 > n) {
                // Unterminated — stop at the offending `<!--` so the parser's
                // own diagnostic surfaces cleanly. The captured header is
                // everything before this broken comment.
                return commentStart;
            }
            i += 3;
            continue;
        }
        return i;
    }
}

// ─── Element-content escape ──────────────────────────────────────────────
// Mirrors MExpandEntity's accept set in reverse: only '&' and '<' MUST be
// escaped inside text content. The other three (>, ", ') the parser
// accepts as entities but doesn't require — leave them literal for
// readability of authored content.
std::wstring EscapeTextContent(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        switch (c) {
            case L'&': out += L"&amp;"; break;
            case L'<': out += L"&lt;";  break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

// Attribute-value escape — needs the additional `"` since attribute values
// are quoted. `'` stays literal (we always emit with double quotes).
std::wstring EscapeAttrValue(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        switch (c) {
            case L'&':  out += L"&amp;";  break;
            case L'<':  out += L"&lt;";   break;
            case L'"':  out += L"&quot;"; break;
            default:    out.push_back(c); break;
        }
    }
    return out;
}

void EmitIndent(std::wstring& out, int level)
{
    for (int i = 0; i < level; ++i) out += L"  ";  // 2 spaces per level
}

void EmitAttr(std::wstring& out, const wchar_t* name, const std::wstring& value)
{
    out += L' ';
    out += name;
    out += L"=\"";
    out += EscapeAttrValue(value);
    out += L'"';
}

void EmitAttrFloat(std::wstring& out, const wchar_t* name, float value)
{
    EmitAttr(out, name, FmtFloat3(value));
}

// ─── Per-element emitters ─────────────────────────────────────
// Each emits the open tag (with attributes in canonical order), text body where applicable,
// close tag (or self-close), and trailing CRLF. Indented at `level`. Sentinel-defaulted
// attributes are omitted so the parser's "missing → default" rule round-trips losslessly.

// Decoration tri-state emit. 0 (inherit) → no attribute. 1 → "off". 2 → "on".
// Centralized so EmitTextElement and EmitLineElement share the same shape.
void EmitDecorationAttrs(std::wstring& out, const Element& e)
{
    if (e.underline != 0)
        EmitAttr(out, L"underline", e.underline == 1 ? L"off" : L"on");
    if (e.strikethrough != 0)
        EmitAttr(out, L"strike",    e.strikethrough == 1 ? L"off" : L"on");
}

// Inline-carried typography + color + decoration + effect emit on the parent open tag.
// Shared by EmitTextElement and EmitLineElement. Each emits ONLY non-sentinel fields so the
// parser's "missing → default" rule round-trips losslessly. Color uses EmitColorSpecValue
// (E3) — supports both solid hex and gradient `linear(...)` forms.
void EmitTypographyAndColorAttrs(std::wstring& out, const Element& e)
{
    if (e.hasTextColor) {
        // emit ColorSpec directly (was synthetic-solid wrapper pre-E4). Solid → hex;
        // gradient → linear(...). Round-trips through ParseColorSpec.
        EmitAttr(out, L"color", EmitColorSpecValue(e.textColor));
    }
    if (e.fontWeight != (DWRITE_FONT_WEIGHT)0)
        EmitAttr(out, L"weight", FontWeightStr(e.fontWeight));
    if (e.fontItalic != 0) {
        // tri-state 1=normal, 2=italic — collapse oblique into italic at
        // parse time means we never emit "oblique" here.
        EmitAttr(out, L"italic", e.fontItalic == 1 ? L"normal" : L"italic");
    }
    if (e.fontSize > 0.0f)         EmitAttrFloat(out, L"size", e.fontSize);
    if (!e.fontFamily.empty())     EmitAttr(out, L"family", e.fontFamily);
    EmitDecorationAttrs(out, e);

    // Effect block: emit type only when non-None; speed/min-alpha/max-alpha
    // only when they differ from the config defaults the parser would
    // re-apply. Idempotence holds because g_cfg.animation.breathing.* is
    // stable within a session.
    if (e.effect.type == EffectType::Breathing) {
        EmitAttr(out, L"effect", L"breathing");
        const auto& br = g_cfg.animation.breathing;
        if (e.effect.speed    != br.speed)    EmitAttrFloat(out, L"speed",     e.effect.speed);
        if (e.effect.minAlpha != br.minAlpha) EmitAttrFloat(out, L"min-alpha", e.effect.minAlpha);
        if (e.effect.maxAlpha != br.maxAlpha) EmitAttrFloat(out, L"max-alpha", e.effect.maxAlpha);
    }
}

void EmitTextElement(std::wstring& out, const Element& e, int level)
{
    EmitIndent(out, level);
    out += L"<text";
    EmitTypographyAndColorAttrs(out, e);
    out += L'>';
    out += EscapeTextContent(e.text);
    out += L"</text>\r\n";
}

void EmitSpaceElement(std::wstring& out, const Element& e, int level)
{
    EmitIndent(out, level);
    out += L"<space";
    // Sentinel 0.0f means degenerate zero-width (no flow contribution) and is
    // omitted on emit — but the parser drops zero-width Space at compile time
    // (MCompileSpace returns false), so we never actually serialize a 0-width
    // Space. The guard here is defensive belt-and-suspenders for the
    // theoretical case where editor-side code constructs a Space without
    // setting width.
    if (e.spaceWidth > 0.0f) EmitAttrFloat(out, L"width", e.spaceWidth);
    out += L"/>\r\n";
}

void EmitBadgeElement(std::wstring& out, const Element& e, int level)
{
    EmitIndent(out, level);
    out += L"<badge";
    if (!e.badgeType.empty()) EmitAttr(out, L"type", e.badgeType);
    // Emit background only when present. Parse-equivalence: a badge with a palette-resolved
    // style (no inline background) has its bg field populated from the palette; we can't
    // tell apart from an inline one without comparing to the palette. For E3 simplicity,
    // emit only when hasTextColor-equivalent signal is present — there isn't one for badges
    // today, so emit when style.bg is non-default OR badgeType failed lookup. Concretely:
    // if isGradient OR alpha < 1 OR solid not pure white (the struct default), emit.
    // Otherwise omit.
    const ColorSpec& bg = e.style.bg;
    const bool bgIsStructDefault =
        !bg.isGradient &&
        bg.solid.r == 1.0f && bg.solid.g == 1.0f &&
        bg.solid.b == 1.0f && bg.solid.a == 1.0f;
    if (!bgIsStructDefault) {
        EmitAttr(out, L"background", EmitColorSpecValue(bg));
    }
    if (e.text.empty()) {
        out += L"/>\r\n";
    } else {
        out += L'>';
        out += EscapeTextContent(e.text);
        out += L"</badge>\r\n";
    }
}

void EmitAssetElement(std::wstring& out, const Element& e, int level)
{
    EmitIndent(out, level);
    out += L"<asset";
    if (!e.assetSrc.empty())   EmitAttr(out, L"src",          e.assetSrc);
    if (e.assetWidth  > 0.0f)  EmitAttrFloat(out, L"width",   e.assetWidth);
    if (e.assetHeight > 0.0f)  EmitAttrFloat(out, L"height",  e.assetHeight);
    if (e.assetMarginL > 0.0f) EmitAttrFloat(out, L"margin-left",  e.assetMarginL);
    if (e.assetMarginR > 0.0f) EmitAttrFloat(out, L"margin-right", e.assetMarginR);
    out += L"/>\r\n";
}

void EmitVariableElement(std::wstring& out, const Element& e, int level)
{
    EmitIndent(out, level);
    out += L"<variable";
    if (!e.tokenId.empty()) EmitAttr(out, L"token", e.tokenId);
    // Content-side form is always self-closing — e.text holds the
    // RESOLVED runtime value at this point in the apply, not authored
    // content. Authored body inside <variable> was diagnosed away by
    // MCompileVariable; we never round-trip body bytes for content-side
    // variables. (values.gzl uses the text-bearing form; that's not
    // serialized by this path — editor never writes values.gzl per
    // §7 file ownership.)
    out += L"/>\r\n";
}

// Forward decl — Line elements call back into the per-element emit
// dispatcher for their child <text> elements.
void EmitElement(std::wstring& out, const Element& e, int level);

void EmitLineElement(std::wstring& out, const Element& e, int level)
{
    EmitIndent(out, level);
    out += L"<line";
    // inline-carried typography / color / decoration / effect emit on the <line> open tag.
    // Sentinel-defaulted fields stay omitted — existing attr-less <line> content
    // round-trips unchanged.
    EmitTypographyAndColorAttrs(out, e);
    out += L">\r\n";
    for (const auto& c : e.children) {
        EmitElement(out, c, level + 1);
    }
    EmitIndent(out, level);
    out += L"</line>\r\n";
}

void EmitElement(std::wstring& out, const Element& e, int level)
{
    switch (e.type) {
        case ElemType::Text:     EmitTextElement    (out, e, level); break;
        case ElemType::Badge:    EmitBadgeElement   (out, e, level); break;
        case ElemType::Asset:    EmitAssetElement   (out, e, level); break;
        case ElemType::Inline:   EmitLineElement    (out, e, level); break;
        case ElemType::Variable: EmitVariableElement(out, e, level); break;
        case ElemType::Space:    EmitSpaceElement   (out, e, level); break;
    }
}

void EmitSlide(std::wstring& out, const Slide& slide, int level)
{
    EmitIndent(out, level);
    out += L"<slide";
    // Slide mode always emits (parser default is Ticker; emitting always
    // makes authoring explicit and round-trip preserves whatever the
    // source had). Both modes survive parse.
    EmitAttr(out, L"mode", slide.mode == ItemMode::Static ? L"static" : L"ticker");
    out += L">\r\n";
    for (const auto& e : slide.elements) {
        EmitElement(out, e, level + 1);
    }
    EmitIndent(out, level);
    out += L"</slide>\r\n";
}

void EmitGroup(std::wstring& out, const CarouselGroup& group, int level)
{
    EmitIndent(out, level);
    out += L"<group>\r\n";
    for (const auto& s : group.slides) {
        EmitSlide(out, s, level + 1);
    }
    EmitIndent(out, level);
    out += L"</group>\r\n";
}

void EmitZone(std::wstring& out, const Zone& z)
{
    out += L"<zone";
    // Identity emission: when role == id (the common content.gzl authoring shape, e.g.
    // <zone id="customer_view">), emit just id. When they differ (separate role + id
    // authoring), emit both in the parser's canonical read order (role first).
    if (z.role != z.id && !z.role.empty()) {
        EmitAttr(out, L"role", z.role);
    }
    if (!z.id.empty()) {
        EmitAttr(out, L"id", z.id);
    }
    if (z.x      != 0.0f) EmitAttrFloat(out, L"x",      z.x);
    if (z.y      != 0.0f) EmitAttrFloat(out, L"y",      z.y);
    if (z.width  != 0.0f) EmitAttrFloat(out, L"width",  z.width);
    if (z.height != 0.0f) EmitAttrFloat(out, L"height", z.height);
    out += L">\r\n";
    for (const auto& g : z.groups) {
        EmitGroup(out, g, 1);
    }
    out += L"</zone>\r\n";
}

// ─── Deep structural equality (G1 gate's comparator) ─────────────────────
// Bit-exact float comparison — round-trip property is "same authored bytes
// emit the same float and re-parse to the same float", so epsilon would
// mask real emit/parse bugs. memcmp on the IEEE-754 representation.
bool FloatBitEqual(float a, float b)
{
    uint32_t ai, bi;
    std::memcpy(&ai, &a, 4);
    std::memcpy(&bi, &b, 4);
    return ai == bi;
}

bool ColorEqual(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b)
{
    return FloatBitEqual(a.r, b.r) && FloatBitEqual(a.g, b.g) &&
           FloatBitEqual(a.b, b.b) && FloatBitEqual(a.a, b.a);
}

bool ColorSpecEqual(const ColorSpec& a, const ColorSpec& b)
{
    if (a.isGradient != b.isGradient) return false;
    if (!ColorEqual(a.solid, b.solid)) return false;
    if (!FloatBitEqual(a.gradAngle, b.gradAngle)) return false;
    if (a.gradStops.size() != b.gradStops.size()) return false;
    for (size_t i = 0; i < a.gradStops.size(); ++i) {
        if (!FloatBitEqual(a.gradStops[i].position, b.gradStops[i].position)) return false;
        if (!ColorEqual(a.gradStops[i].color, b.gradStops[i].color)) return false;
    }
    return true;
}

bool EffectEqual(const Effect& a, const Effect& b)
{
    if (a.type != b.type) return false;
    if (a.type == EffectType::None) return true;
    return FloatBitEqual(a.speed,    b.speed)    &&
           FloatBitEqual(a.minAlpha, b.minAlpha) &&
           FloatBitEqual(a.maxAlpha, b.maxAlpha);
}

bool ElementEqual(const Element& a, const Element& b);  // recursive forward decl

bool ElementEqual(const Element& a, const Element& b)
{
    if (a.type != b.type) return false;
    if (a.text != b.text) return false;
    if (a.badgeType != b.badgeType) return false;
    if (a.tokenId   != b.tokenId)   return false;
    if (a.hasTextColor != b.hasTextColor) return false;
    // textColor upgraded D2D1_COLOR_F → ColorSpec; deep-compare both solid and gradient
    // state.
    if (a.hasTextColor && !ColorSpecEqual(a.textColor, b.textColor)) return false;
    if (!ColorSpecEqual(a.style.bg, b.style.bg)) return false;
    if (!EffectEqual(a.effect, b.effect)) return false;
    if (a.assetSrc != b.assetSrc) return false;
    if (!FloatBitEqual(a.assetWidth,   b.assetWidth))   return false;
    if (!FloatBitEqual(a.assetHeight,  b.assetHeight))  return false;
    if (!FloatBitEqual(a.assetMarginL, b.assetMarginL)) return false;
    if (!FloatBitEqual(a.assetMarginR, b.assetMarginR)) return false;
    if (a.fontWeight != b.fontWeight) return false;
    if (a.fontItalic != b.fontItalic) return false;
    if (!FloatBitEqual(a.fontSize, b.fontSize)) return false;
    if (a.fontFamily != b.fontFamily) return false;
    // decoration + Space width.
    if (a.underline     != b.underline)     return false;
    if (a.strikethrough != b.strikethrough) return false;
    if (!FloatBitEqual(a.spaceWidth, b.spaceWidth)) return false;
    if (a.children.size() != b.children.size()) return false;
    for (size_t i = 0; i < a.children.size(); ++i)
        if (!ElementEqual(a.children[i], b.children[i])) return false;
    return true;
}

bool SlideEqual(const Slide& a, const Slide& b)
{
    if (a.mode != b.mode) return false;
    if (a.elements.size() != b.elements.size()) return false;
    for (size_t i = 0; i < a.elements.size(); ++i)
        if (!ElementEqual(a.elements[i], b.elements[i])) return false;
    return true;
}

bool GroupEqual(const CarouselGroup& a, const CarouselGroup& b)
{
    if (a.slides.size() != b.slides.size()) return false;
    for (size_t i = 0; i < a.slides.size(); ++i)
        if (!SlideEqual(a.slides[i], b.slides[i])) return false;
    return true;
}

bool ZoneEqual(const Zone& a, const Zone& b)
{
    if (a.role != b.role) return false;
    if (a.id   != b.id)   return false;
    if (!FloatBitEqual(a.x,      b.x))      return false;
    if (!FloatBitEqual(a.y,      b.y))      return false;
    if (!FloatBitEqual(a.width,  b.width))  return false;
    if (!FloatBitEqual(a.height, b.height)) return false;
    if (a.groups.size() != b.groups.size()) return false;
    for (size_t i = 0; i < a.groups.size(); ++i)
        if (!GroupEqual(a.groups[i], b.groups[i])) return false;
    return true;
}

}  // anonymous namespace

// ─── Published surface ───────────────────────────────────────────────────

std::wstring ExtractHeaderText(const std::wstring& src)
{
    size_t pos = FindFirstNonHeaderChar(src);
    return src.substr(0, pos);
}

std::wstring SerializeZones(const std::vector<Zone>& zones,
                            const std::wstring& header)
{
    std::wstring out;
    out.reserve(2048);
    out += header;
    for (size_t i = 0; i < zones.size(); ++i) {
        if (i > 0) out += L"\r\n";   // blank line between zones
        EmitZone(out, zones[i]);
    }
    return out;
}

std::wstring SerializeSlide(const Slide& slide)
{
    std::wstring out;
    EmitSlide(out, slide, 0);
    return out;
}

bool ZonesContentEqual(const std::vector<Zone>& a, const std::vector<Zone>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!ZoneEqual(a[i], b[i])) return false;
    return true;
}
