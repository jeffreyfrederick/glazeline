// ────────────────────────────────────────────────────────────────────────────
// Glazeline — config parser + profile validation cluster.
//
// See config_parse.h's header docblock for the scope, the 12a lifted-from ledger, and the
// static-drop list. This TU owns:
//
//   • JSON primitives (J* / JLoad*) — published; also consumed by the content parser still
//     in main.cpp (12b will lift that).
//   • Style + color parsers (ParseHexColor / ParseColorSpec) — published.
//   • Per-field config loaders (Load*) — file-local; helpers of LoadAppConfig.
//   • Layout-parse + validation (EmitLayoutError / ParseLayoutNode / ValidateGridPlacements
//     / CollectAndValidateLeaves / ParseProfileLayout) — file-local.
//   • LoadAppConfig — published.
//   • Profile validation reporting + dump path (LayoutStatus / ClassifyLayout / *Str /
//     *Hint / TreeSummary / WriteValidationReportBlock / DumpProfileToStream /
//     DumpAllProfilesToDir / EmitProfileValidationReport / EmitAllProfilesValidationReport)
//     — dump entries published, the chain internals file-local.
//   • LayoutTypeStr / LayoutErrorFixHint / ExtractErrorZoneId — external linkage; consumed
//     by editor_overlay.cpp via forward decls in editor_overlay.h.
//   • Settings I/O (LoadUserSettings / Utf8FromW / SaveUserSettings) — published.
//   • LoadColors — published; writes the five color globals defined in main.cpp (extern
//     decl in config_parse.h) plus g_colBg / g_clockBg (which 9d Shape A already dropped
//     static on; extern declared at top-of-file below).
// ────────────────────────────────────────────────────────────────────────────

#define UNICODE
#define _UNICODE
#define NOMINMAX

#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "config_parse.h"
#include "../app_config.h"
#include "../scene_types.h"
#include "../layout/layout_compile.h"

// ─── Externs into main.cpp's TU ───────────────────────────────────────────
// g_colBg / g_clockBg were dropped `static` Shape A (consumed by render_d2d.cpp's
// RebuildBgBrushes). LoadColors writes them; we need an extern decl here. Not promoted to a
// header because main.cpp's render path is the only other reader.
extern ColorSpec g_colBg;
extern ColorSpec g_clockBg;

// COL_WHITE is a file-static constant in main.cpp (line 95). LoadColors
// uses it as the default text color. Mirror it here as a file-static so
// the two definitions stay in sync; the constant is small enough that
// duplication is cheaper than publishing a header surface for it.
static const D2D1_COLOR_F COL_WHITE = {1.000f, 1.000f, 1.000f, 1.0f};

// ─── Color / gradient helpers ────────────────────────────────────────────────
// Accepts "#RRGGBB" or "#RRGGBBAA" (alpha optional, defaults to 1.0)
D2D1_COLOR_F ParseHexColor(const std::wstring& hex)
{
    if (hex.size() < 7 || hex[0] != L'#') return {0.5f, 0.5f, 0.5f, 1.0f};
    auto hv = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        return 0;
    };
    auto isHex = [](wchar_t c) {
        return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'F') || (c >= L'a' && c <= L'f');
    };
    D2D1_COLOR_F col = {
        (hv(hex[1]) * 16 + hv(hex[2])) / 255.0f,
        (hv(hex[3]) * 16 + hv(hex[4])) / 255.0f,
        (hv(hex[5]) * 16 + hv(hex[6])) / 255.0f,
        1.0f
    };
    if (hex.size() >= 9 && isHex(hex[7]) && isHex(hex[8]))
        col.a = (hv(hex[7]) * 16 + hv(hex[8])) / 255.0f;
    return col;
}

// Parses "#RRGGBB" or "linear(angle,stop,...)" where each stop is "#RRGGBB" or "#RRGGBB pos%"
ColorSpec ParseColorSpec(const std::wstring& val)
{
    ColorSpec cs;
    if (val.empty()) return cs;
    if (val[0] == L'#') { cs.solid = ParseHexColor(val); return cs; }
    if (val.rfind(L"linear(", 0) != 0) return cs;

    size_t close = val.find(L')', 7);
    std::wstring inner = val.substr(7, close == std::wstring::npos ? val.size()-7 : close-7);

    std::vector<std::wstring> parts;
    size_t p = 0;
    while (true) {
        size_t c = inner.find(L',', p);
        std::wstring part = inner.substr(p, c == std::wstring::npos ? c : c-p);
        size_t a = part.find_first_not_of(L" \t"), b = part.find_last_not_of(L" \t");
        if (a != std::wstring::npos) parts.push_back(part.substr(a, b-a+1));
        if (c == std::wstring::npos) break;
        p = c + 1;
    }
    if (parts.size() < 2) return cs;

    cs.gradAngle  = (float)wcstol(parts[0].c_str(), nullptr, 10);
    cs.isGradient = true;

    for (size_t i = 1; i < parts.size(); ++i) {
        const std::wstring& pt = parts[i];
        size_t h = pt.find(L'#');
        if (h == std::wstring::npos) continue;
        // Find end of hex digits after '#' so we know where the optional position field starts
        size_t hexEnd = h + 1;
        while (hexEnd < pt.size() &&
               ((pt[hexEnd] >= L'0' && pt[hexEnd] <= L'9') ||
                (pt[hexEnd] >= L'A' && pt[hexEnd] <= L'F') ||
                (pt[hexEnd] >= L'a' && pt[hexEnd] <= L'f'))) ++hexEnd;
        D2D1_COLOR_F col = ParseHexColor(pt.substr(h, hexEnd - h));

        float pos = -1.0f;
        size_t pct = pt.find(L'%', hexEnd);
        if (pct != std::wstring::npos) {
            size_t ns = pct;
            while (ns > hexEnd && (iswdigit(pt[ns-1]) || pt[ns-1]==L'.')) --ns;
            pos = (float)wcstof(pt.substr(ns, pct-ns).c_str(), nullptr) / 100.0f;
        }
        cs.gradStops.push_back({pos, col});
    }

    // Resolve auto-spaced stops (pos == -1)
    size_t n = cs.gradStops.size();
    for (size_t i = 0; i < n; ++i)
        if (cs.gradStops[i].position < 0.0f)
            cs.gradStops[i].position = (n == 1) ? 0.0f : (float)i / (float)(n-1);

    if (!cs.gradStops.empty()) cs.solid = cs.gradStops[0].color;

    // F33-1a: bootstrap stopIds parallel to gradStops. Sequential [0..gradStops.size()) —
    // fresh on EVERY parse (initial load, hot-reload, settings.json override merge). Never
    // serialized, never reused across parses. Editor's selection state holds a stopId
    // rather than an array index so identity survives sort / color edit / opacity edit /
    // reorder. Hot-reload mid-session re-bootstraps cleanly; in-flight editor selection
    // clears via the structural-mutation discipline if its stopId is no longer findable in
    // the regenerated vector.
    cs.stopIds.clear();
    cs.stopIds.reserve(cs.gradStops.size());
    for (size_t i = 0; i < cs.gradStops.size(); ++i) {
        cs.stopIds.push_back((int)i);
    }
    return cs;
}

// ─── JSON utilities ──────────────────────────────────────────────────────────
void JSkipWS(const std::wstring& s, size_t& p) {
    while (p < s.size() && (s[p]==L' '||s[p]==L'\t'||s[p]==L'\r'||s[p]==L'\n')) ++p;
}

std::wstring JReadStr(const std::wstring& s, size_t& p) {
    if (p >= s.size() || s[p] != L'"') return {};
    ++p;
    std::wstring r;
    while (p < s.size() && s[p] != L'"') {
        if (s[p] == L'\\' && p+1 < s.size()) {
            ++p;
            switch (s[p]) {
                case L'"':  r += L'"';  break; case L'\\': r += L'\\'; break;
                case L'n':  r += L'\n'; break; case L't':  r += L'\t'; break;
                default:    r += s[p];  break;
            }
        } else { r += s[p]; }
        ++p;
    }
    if (p < s.size()) ++p;
    return r;
}

size_t JMatchClose(const std::wstring& s, size_t pos) {
    wchar_t open  = s[pos];
    wchar_t close = (open==L'[') ? L']' : (open==L'{') ? L'}' : 0;
    if (!close) return std::wstring::npos;
    int depth = 0; bool inStr = false;
    for (size_t i = pos; i < s.size(); ++i) {
        if (inStr) { if (s[i]==L'\\') ++i; else if (s[i]==L'"') inStr = false; }
        else {
            if      (s[i]==L'"')               inStr = true;
            else if (s[i]==open)               ++depth;
            else if (s[i]==close && --depth==0) return i;
        }
    }
    return std::wstring::npos;
}

// Returns the value for 'key' in a JSON object string (outer {} optional)
std::wstring JGetVal(const std::wstring& obj, const std::wstring& key) {
    size_t p = 0;
    JSkipWS(obj, p);
    if (p < obj.size() && obj[p] == L'{') ++p;
    while (p < obj.size()) {
        JSkipWS(obj, p);
        if (p >= obj.size() || obj[p] == L'}') break;
        if (obj[p] == L',') { ++p; continue; }
        if (obj[p] != L'"') break;
        std::wstring k = JReadStr(obj, p);
        JSkipWS(obj, p);
        if (p >= obj.size() || obj[p] != L':') break;
        ++p; JSkipWS(obj, p);
        if (k == key) {
            if (p >= obj.size()) return {};
            if (obj[p] == L'"') return JReadStr(obj, p);
            if (obj[p]==L'['||obj[p]==L'{') {
                size_t cl = JMatchClose(obj, p);
                return cl==std::wstring::npos ? std::wstring{} : obj.substr(p, cl-p+1);
            }
            size_t e = p;
            while (e < obj.size() && obj[e]!=L','&&obj[e]!=L'}'&&obj[e]!=L'\n'&&obj[e]!=L'\r') ++e;
            std::wstring v = obj.substr(p, e-p);
            size_t a = v.find_first_not_of(L" \t"), b = v.find_last_not_of(L" \t");
            return (a!=std::wstring::npos) ? v.substr(a, b-a+1) : L"";
        }
        // Skip non-matching value
        if (p >= obj.size()) break;
        if (obj[p] == L'"') JReadStr(obj, p);
        else if (obj[p]==L'['||obj[p]==L'{') {
            size_t cl = JMatchClose(obj, p);
            if (cl==std::wstring::npos) break;
            p = cl + 1;
        } else { while (p < obj.size() && obj[p]!=L','&&obj[p]!=L'}') ++p; }
    }
    return {};
}

// Splits a JSON array into element substrings (objects/arrays kept whole; strings unquoted)
std::vector<std::wstring> JArrayElems(const std::wstring& arr) {
    std::vector<std::wstring> result;
    size_t p = 0;
    JSkipWS(arr, p);
    if (p >= arr.size() || arr[p] != L'[') return result;
    ++p;
    while (true) {
        JSkipWS(arr, p);
        if (p >= arr.size() || arr[p] == L']') break;
        if (arr[p] == L',') { ++p; continue; }
        if (arr[p]==L'{'||arr[p]==L'[') {
            size_t cl = JMatchClose(arr, p);
            if (cl==std::wstring::npos) break;
            result.push_back(arr.substr(p, cl-p+1));
            p = cl + 1;
        } else if (arr[p] == L'"') {
            result.push_back(JReadStr(arr, p));
        } else {
            size_t e = p;
            while (e < arr.size() && arr[e]!=L','&&arr[e]!=L']') ++e;
            result.push_back(arr.substr(p, e-p));
            p = e;
        }
    }
    return result;
}

// Returns {key, rawValue} pairs for every entry in a JSON object string.
// Object/array values are returned as the full {...}/{[...]} substring; strings are unquoted.
std::vector<std::pair<std::wstring,std::wstring>> JObjectEntries(const std::wstring& obj)
{
    std::vector<std::pair<std::wstring,std::wstring>> out;
    size_t p = 0; JSkipWS(obj, p);
    if (p < obj.size() && obj[p] == L'{') ++p;
    while (p < obj.size()) {
        JSkipWS(obj, p);
        if (p >= obj.size() || obj[p] == L'}') break;
        if (obj[p] == L',') { ++p; continue; }
        if (obj[p] != L'"') break;
        std::wstring key = JReadStr(obj, p);
        JSkipWS(obj, p);
        if (p >= obj.size() || obj[p] != L':') break;
        ++p; JSkipWS(obj, p);
        if (p >= obj.size()) break;
        std::wstring val;
        if (obj[p] == L'"') {
            val = JReadStr(obj, p);
        } else if (obj[p]==L'['||obj[p]==L'{') {
            size_t cl = JMatchClose(obj, p);
            if (cl == std::wstring::npos) break;
            val = obj.substr(p, cl-p+1); p = cl+1;
        } else {
            size_t e = p;
            while (e < obj.size() && obj[e]!=L','&&obj[e]!=L'}') ++e;
            size_t a = obj.find_first_not_of(L" \t", p), b = obj.find_last_not_of(L" \t", e-1);
            val = (a!=std::wstring::npos && a<e) ? obj.substr(a, b-a+1) : L"";
            p = e;
        }
        out.push_back({key, val});
    }
    return out;
}

// ─── Config loader ───────────────────────────────────────────────────────────
// Each helper writes to its target ONLY when the key is present in the JSON block.
// Missing keys leave struct defaults intact, so config.json can carry overrides only.
void JLoadF(const std::wstring& blk, const wchar_t* key, float& out) {
    auto v = JGetVal(blk, key); if (!v.empty()) out = wcstof(v.c_str(), nullptr);
}
void JLoadI(const std::wstring& blk, const wchar_t* key, int& out) {
    auto v = JGetVal(blk, key); if (!v.empty()) out = (int)wcstol(v.c_str(), nullptr, 10);
}
void JLoadB(const std::wstring& blk, const wchar_t* key, bool& out) {
    auto v = JGetVal(blk, key); if (!v.empty()) out = (v == L"true" || v == L"1");
}
void JLoadS(const std::wstring& blk, const wchar_t* key, std::wstring& out) {
    auto v = JGetVal(blk, key); if (!v.empty()) out = v;
}

static TextAlign ParseAlignment(const std::wstring& s) {
    if (s == L"left")  return TextAlign::Left;
    if (s == L"right") return TextAlign::Right;
    return TextAlign::Center;
}
DWRITE_FONT_WEIGHT ParseFontWeight(const std::wstring& s) {
    if (s == L"thin")      return DWRITE_FONT_WEIGHT_THIN;
    if (s == L"light")     return DWRITE_FONT_WEIGHT_LIGHT;
    if (s == L"regular")   return DWRITE_FONT_WEIGHT_REGULAR;
    if (s == L"medium")    return DWRITE_FONT_WEIGHT_MEDIUM;
    if (s == L"semibold")  return DWRITE_FONT_WEIGHT_SEMI_BOLD;
    if (s == L"bold")      return DWRITE_FONT_WEIGHT_BOLD;
    if (s == L"extrabold") return DWRITE_FONT_WEIGHT_EXTRA_BOLD;
    if (s == L"black")     return DWRITE_FONT_WEIGHT_BLACK;
    return DWRITE_FONT_WEIGHT_REGULAR;
}
DWRITE_FONT_STYLE ParseFontStyle(const std::wstring& s) {
    if (s == L"italic")  return DWRITE_FONT_STYLE_ITALIC;
    if (s == L"oblique") return DWRITE_FONT_STYLE_OBLIQUE;
    return DWRITE_FONT_STYLE_NORMAL;
}
// Flex-cell string→enum parsers. Unrecognized / absent values fall back to the back-compat
// sentinel default so existing profiles round-trip unchanged.
static MainAxisJustify ParseMainAxisJustify(const std::wstring& s) {
    if (s == L"start")         return MainAxisJustify::Start;
    if (s == L"center")        return MainAxisJustify::Center;
    if (s == L"end")           return MainAxisJustify::End;
    if (s == L"space-between") return MainAxisJustify::SpaceBetween;
    if (s == L"space-evenly")  return MainAxisJustify::SpaceEvenly;
    return MainAxisJustify::Inherit;
}
static CrossAxisAlign ParseCrossAxisAlign(const std::wstring& s) {
    if (s == L"top")      return CrossAxisAlign::Top;
    if (s == L"bottom")   return CrossAxisAlign::Bottom;
    if (s == L"baseline") return CrossAxisAlign::Baseline;
    return CrossAxisAlign::Center;
}
static OverflowMode ParseOverflowMode(const std::wstring& s) {
    if (s == L"shrink") return OverflowMode::Shrink;
    if (s == L"wrap")   return OverflowMode::Wrap;
    if (s == L"scroll") return OverflowMode::Scroll;
    return OverflowMode::Clip;
}

static void LoadPaddingLR(const std::wstring& blk, PaddingLR& p) {
    JLoadF(blk, L"left",  p.left);
    JLoadF(blk, L"right", p.right);
}
static void LoadPointXY(const std::wstring& blk, PointXY& p) {
    JLoadF(blk, L"x", p.x);
    JLoadF(blk, L"y", p.y);
}
static void LoadAlignmentField(const std::wstring& blk, const wchar_t* key, TextAlign& a) {
    auto v = JGetVal(blk, key); if (!v.empty()) a = ParseAlignment(v);
}

static void LoadBrandLayout(const std::wstring& blk, BrandLayout& b) {
    JLoadF(blk, L"width",        b.width);
    JLoadF(blk, L"margin_right", b.marginRight);
    JLoadF(blk, L"shadow_width", b.shadowWidth);
    LoadPaddingLR(JGetVal(blk, L"padding"), b.padding);
    LoadAlignmentField(blk, L"alignment", b.alignment);
    auto imgBlk = JGetVal(blk, L"image");
    JLoadS(imgBlk, L"path",  b.image.path);
    JLoadF(imgBlk, L"width", b.image.width);
    LoadAlignmentField(imgBlk, L"alignment", b.image.alignment);
}
static void LoadClockLayout(const std::wstring& blk, ClockLayout& c) {
    JLoadF(blk, L"width",      c.width);
    JLoadF(blk, L"fade_width", c.fadeWidth);
    LoadPaddingLR(JGetVal(blk, L"padding"), c.padding);
    LoadAlignmentField(blk, L"alignment", c.alignment);
}
static void LoadSpacing(const std::wstring& blk, Spacing& s) {
    JLoadF(blk, L"text_gap", s.textGap);
    auto badgeBlk = JGetVal(blk, L"badge");
    JLoadF(badgeBlk, L"corner_radius", s.badge.cornerRadius);
    LoadPointXY  (JGetVal(badgeBlk, L"padding"), s.badge.padding);
    LoadPaddingLR(JGetVal(badgeBlk, L"gap"),     s.badge.gap);
}

static void LoadFontRole(const std::wstring& blk, FontRole& r) {
    JLoadF(blk, L"size", r.size);
    auto w = JGetVal(blk, L"weight"); if (!w.empty())  r.weight = ParseFontWeight(w);
    auto s = JGetVal(blk, L"style");  if (!s.empty())  r.style  = ParseFontStyle(s);
}
static void LoadTypography(const std::wstring& blk, Typography& t) {
    JLoadS(blk, L"family", t.family);
    auto roles = JGetVal(blk, L"roles");
    LoadFontRole(JGetVal(roles, L"brand"),    t.brand);
    LoadFontRole(JGetVal(roles, L"badge"),    t.badge);
    LoadFontRole(JGetVal(roles, L"clock"),    t.clock);
    LoadFontRole(JGetVal(roles, L"carousel"), t.carousel);
}

static void LoadAnimationConfig(const std::wstring& blk, AnimationConfig& a) {
    JLoadF(blk, L"loop_gap",       a.loopGap);
    JLoadF(blk, L"max_delta_time", a.maxDeltaTime);
    JLoadB(blk, L"uppercase_text", a.uppercaseText);
    auto scrollBlk = JGetVal(blk, L"scroll");
    JLoadF(scrollBlk, L"delay", a.scroll.delay);
    JLoadF(scrollBlk, L"speed", a.scroll.speed);
    auto carBlk = JGetVal(blk, L"carousel");
    JLoadF(carBlk, L"hold",       a.carousel.hold);
    JLoadF(carBlk, L"transition", a.carousel.transition);
    auto brBlk = JGetVal(blk, L"breathing");
    JLoadF(brBlk, L"speed",     a.breathing.speed);
    JLoadF(brBlk, L"min_alpha", a.breathing.minAlpha);
    JLoadF(brBlk, L"max_alpha", a.breathing.maxAlpha);

    // Per-role overrides: animation.zones.<role>.{scroll_speed, scroll_delay, hold, transition}.
    // Any field set wins over the global default for zones of that role; missing fields inherit.
    auto zonesBlk = JGetVal(blk, L"zones");
    if (!zonesBlk.empty()) {
        for (const auto& kv : JObjectEntries(zonesBlk)) {
            AnimationOverride& ov = a.zones[kv.first];
            JLoadF(kv.second, L"scroll_speed", ov.scrollSpeed);
            JLoadF(kv.second, L"scroll_delay", ov.scrollDelay);
            JLoadF(kv.second, L"hold",         ov.hold);
            JLoadF(kv.second, L"transition",   ov.transition);
        }
    }
}

// Parse one region-scoped overlay object: { enabled, gradient, opacity, bleed_* }.
// Empty input leaves explicitConfig=false → no overlay drawn (no fallback synthesis).
static void LoadRegionOverlay(const std::wstring& blk, RegionOverlay& ro)
{
    if (blk.empty()) return;
    ro.explicitConfig = true;
    JLoadB(blk, L"enabled",     ro.enabled);
    JLoadF(blk, L"opacity",     ro.opacity);
    JLoadF(blk, L"bleed_left",  ro.bleedLeft);
    JLoadF(blk, L"bleed_right", ro.bleedRight);
    auto g = JGetVal(blk, L"gradient");
    if (!g.empty()) ro.gradient = ParseColorSpec(g);
}

// Parse one transition blend object: { enabled, width, gradient, opacity }. Empty input
// leaves explicitConfig=false (no transition drawn). No fallback — transitions are
// opt-in localized polish at named boundaries.
static void LoadTransitionBlend(const std::wstring& blk, TransitionBlend& tb)
{
    if (blk.empty()) return;
    tb.explicitConfig = true;
    JLoadB(blk, L"enabled",     tb.enabled);
    JLoadF(blk, L"width",       tb.width);
    JLoadF(blk, L"bleed_left",  tb.bleedLeft);
    JLoadF(blk, L"bleed_right", tb.bleedRight);
    JLoadF(blk, L"opacity",     tb.opacity);
    auto g = JGetVal(blk, L"gradient");
    if (!g.empty()) tb.gradient = ParseColorSpec(g);
}

// Parse one per-region background object: { enabled, gradient }. Empty input leaves
// explicitConfig=false so the renderer treats the region as having no override.
static void LoadRegionBackground(const std::wstring& blk, RegionBackground& rb)
{
    if (blk.empty()) return;
    rb.explicitConfig = true;
    JLoadB(blk, L"enabled", rb.enabled);
    auto g = JGetVal(blk, L"gradient");
    if (!g.empty()) rb.gradient = ParseColorSpec(g);
}

// Parse one per-region shadow object: { enabled, side, width, alpha }. Defaults match
// brand's drop shadow (width=14, alpha=0.95) so opting in with just `enabled: true`
// gives a familiar starting point.
static void LoadRegionShadow(const std::wstring& blk, RegionShadow& rs)
{
    if (blk.empty()) return;
    rs.explicitConfig = true;
    JLoadB(blk, L"enabled", rs.enabled);
    JLoadF(blk, L"width",   rs.width);
    JLoadF(blk, L"alpha",   rs.alpha);
    auto sideStr = JGetVal(blk, L"side");
    if      (sideStr == L"left")  rs.side = ShadowSide::Left;
    else if (sideStr == L"right") rs.side = ShadowSide::Right;
}

static void LoadEffectsConfig(const std::wstring& blk, EffectsConfig& e) {
    auto bts = JGetVal(blk, L"badge_text_shadow");
    LoadPointXY(JGetVal(bts, L"offset"), e.badgeTextShadow.offset);
    JLoadI(bts, L"blur",    e.badgeTextShadow.blur);
    JLoadF(bts, L"opacity", e.badgeTextShadow.opacity);

    // Unified region-based effects: effects.regions.<id>.{background, overlay}.
    // <id> is "main", "footer", "alerts", "brand", "clock", or any custom zone id.
    // No global shadow, no surface shadow, no fallback synthesis — explicit only.
    auto regionsBlk = JGetVal(blk, L"regions");
    if (!regionsBlk.empty()) {
        for (const auto& kv : JObjectEntries(regionsBlk)) {
            auto bgObj = JGetVal(kv.second, L"background");
            if (!bgObj.empty()) LoadRegionBackground(bgObj, e.regionBackgrounds[kv.first]);
            auto ovObj = JGetVal(kv.second, L"overlay");
            if (!ovObj.empty()) LoadRegionOverlay(ovObj, e.regionOverlays[kv.first]);
            auto shObj = JGetVal(kv.second, L"shadow");
            if (!shObj.empty()) LoadRegionShadow(shObj, e.regionShadows[kv.first]);
        }
    }

    auto transBlk = JGetVal(blk, L"transitions");
    if (!transBlk.empty()) {
        for (const auto& kv : JObjectEntries(transBlk)) {
            LoadTransitionBlend(kv.second, e.transitions[kv.first]);
        }
    }
}

static void LoadWindowConfig(const std::wstring& blk, WindowConfig& w) {
    JLoadI(blk, L"min_width",     w.minWidth);
    JLoadI(blk, L"resize_border", w.resizeBorder);
    JLoadI(blk, L"snap_distance", w.snapDistance);
    auto def = JGetVal(blk, L"defaults");
    JLoadB(def, L"snap_enabled",  w.defaults.snapEnabled);
    JLoadB(def, L"always_on_top", w.defaults.alwaysOnTop);
}

// ─── profile_layout parse + validate ────────────────────────────
// Recursive parser. Each LayoutChild is leaf XOR container: a leaf carries a "zone" id, a
// container carries its own nested "layout" block. Recursion is purely a parse-time
// expansion — the rest of the engine (renderer, hot-reload, runtime) sees only ZoneConfigs
// after CompileProfileLayout writes rects.
//
// On hard error: emits one diagnostic via OutputDebugStringW, marks the (sub-)layout as
// type=None / validateOk=false, returns. Failures bubble up: any sub-tree validation
// failure fails the root. Closed-mapping is checked only at the root (after the full tree
// is parsed), against the union of leaf zoneIds across the entire tree.
//
// kMaxLayoutDepth (recursion cap; deeper is rejected) lives in scene_types.h.

// route every parse-time error through a sink the caller owns (the root ProfileLayout's
// errors vector). EmitLayoutError ALSO writes to the debug log so DbgView users keep seeing
// diagnostics in the live stream — the sink is additive, never a replacement. Keeping the
// OutputDebugStringW path means existing test_phase23_errors.ps1 / test_layout_errors.ps1
// harnesses still observe the same log lines they always did.
static void EmitLayoutError(std::vector<std::wstring>& sink,
                            const std::wstring& profileName,
                            const std::wstring& msg)
{
    wchar_t buf[512];
    _snwprintf_s(buf, _TRUNCATE, L"[glazeline] layout: profile '%ls': %ls\n",
               profileName.c_str(), msg.c_str());
    OutputDebugStringW(buf);
    sink.push_back(msg);
}

// Recursive node parser. Validates per-node fields ONLY (type / gap / grid
// dims / sizing / spans / leaf-vs-container exclusivity / depth bound). It
// does NOT know about zones[] — that check happens in ValidateLayoutClosure.
static ProfileLayout ParseLayoutNode(const std::wstring&        blk,
                                     const std::wstring&        profileName,
                                     std::vector<std::wstring>& errorSink,
                                     int                        depth)
{
    ProfileLayout pl;
    if (depth > kMaxLayoutDepth) {
        wchar_t m[256];
        swprintf_s(m, L"profile_layout: nesting depth %d exceeds limit (%d)",
                   depth, kMaxLayoutDepth);
        EmitLayoutError(errorSink, profileName, m);
        pl.type = LayoutType::Unset; pl.validateOk = false;
        return pl;
    }

    auto fail = [&](const std::wstring& msg) {
        EmitLayoutError(errorSink, profileName, msg);
        pl.type = LayoutType::Unset; pl.validateOk = false;
    };

    std::wstring typeStr = JGetVal(blk, L"type");
    if      (typeStr == L"row")    pl.type = LayoutType::Row;
    else if (typeStr == L"column") pl.type = LayoutType::Column;
    else if (typeStr == L"grid")   pl.type = LayoutType::Grid;
    else { fail(L"profile_layout.type must be 'row', 'column', or 'grid'"); return pl; }

    // two-gap migration. Legacy single-gap profiles read `"gap": N` first; both rowGap and
    // columnGap inherit N. Then the new keys, if present, override per-axis. A grid
    // authored as
    //   { "gap": 8, "rowGap": 12 }
    // resolves to rowGap=12, columnGap=8 — most-specific-wins on each axis.
    int legacyGap = 0;
    const bool hasLegacyGap = !JGetVal(blk, L"gap").empty();
    if (hasLegacyGap) {
        JLoadI(blk, L"gap", legacyGap);
        if (legacyGap < 0) { fail(L"profile_layout.gap must be >= 0"); return pl; }
        pl.rowGap    = legacyGap;
        pl.columnGap = legacyGap;
    }
    if (!JGetVal(blk, L"rowGap").empty()) {
        JLoadI(blk, L"rowGap", pl.rowGap);
        if (pl.rowGap < 0) { fail(L"profile_layout.rowGap must be >= 0"); return pl; }
    }
    if (!JGetVal(blk, L"columnGap").empty()) {
        JLoadI(blk, L"columnGap", pl.columnGap);
        if (pl.columnGap < 0) { fail(L"profile_layout.columnGap must be >= 0"); return pl; }
    }

    // padding. Three accepted forms:
    //   1. integer  → uniform (all four sides equal)
    //   2. {x,y}    → x = left/right, y = top/bottom
    //   3. {left,right,top,bottom} → explicit per side
    // Negative on any side → hard error. Mixing form 2 + form 3 in the same object is
    // allowed (form 3 keys override form 2 keys when both present).
    std::wstring padRaw = JGetVal(blk, L"padding");
    if (!padRaw.empty()) {
        // Distinguish scalar vs object: an object value starts with '{' after
        // JGetVal's leading-whitespace strip; everything else is a bare number.
        if (!padRaw.empty() && padRaw[0] == L'{') {
            int px = 0, py = 0;
            JLoadI(padRaw, L"x", px);
            JLoadI(padRaw, L"y", py);
            pl.padLeft = pl.padRight = px;
            pl.padTop  = pl.padBottom = py;
            // Per-side overrides — only applied when the key is actually present.
            if (!JGetVal(padRaw, L"left"  ).empty()) JLoadI(padRaw, L"left",   pl.padLeft);
            if (!JGetVal(padRaw, L"right" ).empty()) JLoadI(padRaw, L"right",  pl.padRight);
            if (!JGetVal(padRaw, L"top"   ).empty()) JLoadI(padRaw, L"top",    pl.padTop);
            if (!JGetVal(padRaw, L"bottom").empty()) JLoadI(padRaw, L"bottom", pl.padBottom);
        } else {
            int p = (int)wcstol(padRaw.c_str(), nullptr, 10);
            pl.padLeft = pl.padRight = pl.padTop = pl.padBottom = p;
        }
        if (pl.padLeft < 0 || pl.padRight < 0 || pl.padTop < 0 || pl.padBottom < 0) {
            fail(L"profile_layout.padding values must be >= 0"); return pl;
        }
    }

    if (pl.type == LayoutType::Grid) {
        JLoadI(blk, L"columns", pl.columns);
        JLoadI(blk, L"rows",    pl.rows);
        if (pl.columns <= 0 || pl.rows <= 0) {
            fail(L"grid layout requires positive 'columns' and 'rows'"); return pl;
        }
    }

    std::wstring childArr = JGetVal(blk, L"children");
    if (childArr.empty()) { fail(L"profile_layout.children is required and non-empty"); return pl; }

    // B — per-shape accepted-key sets. Role-strict: a key is valid ONLY for the layout
    // shape it's declared on. The same INTERNAL storage field
    // (LayoutChild.size/flex/width/height/col/row) is populated via different role-aware
    // JSON keys per parent shape.
    //
    // B: the absolute branch retired with the layout type. The 32.2 overloaded-width wart
    // (`width` accepted on absolute, rejected on column/grid) self-resolves —
    // `width`/`height`/`x`/`y` are no longer accepted by ANY shape. Role-specific names
    // (column_width, cell_width, cell_height, row_width, row_height) are the only path.
    auto KeyAcceptedForShape = [&](const std::wstring& key, LayoutType type) -> bool {
        // Common across all shapes.
        if (key == L"zone" || key == L"layout" || key == L"align") return true;
        switch (type) {
            case LayoutType::Row:
                return key == L"row_width"  || key == L"row_height" || key == L"flex";
            case LayoutType::Column:
                return key == L"column_height" || key == L"column_width" || key == L"flex";
            case LayoutType::Grid:
                return key == L"cell_width" || key == L"cell_height" ||
                       key == L"col" || key == L"row" ||
                       key == L"colSpan" || key == L"rowSpan";
            default:
                return false;
        }
    };

    for (const auto& cObj : JArrayElems(childArr)) {
        LayoutChild ch;

        // Role-strict key validation. Walk every key on the child object;
        // reject any not in the per-shape accepted set. This is the
        // category-coverage gate that catches authoring mistakes (e.g.,
        // `column_height` on a row child) at parse time.
        for (const auto& [k, v] : JObjectEntries(cObj)) {
            (void)v;
            if (!KeyAcceptedForShape(k, pl.type)) {
                const wchar_t* tname =
                    pl.type == LayoutType::Row      ? L"row"      :
                    pl.type == LayoutType::Column   ? L"column"   :
                    pl.type == LayoutType::Grid     ? L"grid"     :
                    L"none";
                std::wstring msg = L"layout child has key '" + k +
                                   L"' not valid for " + tname + L" container";
                fail(msg);
                return pl;
            }
        }

        // Leaf XOR container — exactly one of {zone, layout} must be present.
        std::wstring zoneRef   = JGetVal(cObj, L"zone");
        std::wstring nestedBlk = JGetVal(cObj, L"layout");
        const bool   hasZone   = !zoneRef.empty();
        const bool   hasNested = !nestedBlk.empty();
        if (hasZone && hasNested) {
            fail(L"layout child has both 'zone' and 'layout' (use exactly one)"); return pl;
        }
        if (!hasZone && !hasNested) {
            fail(L"layout child requires 'zone' (leaf) or 'layout' (container)"); return pl;
        }

        if (hasZone) {
            ch.zoneId = std::move(zoneRef);
        } else {
            ProfileLayout sub = ParseLayoutNode(nestedBlk, profileName, errorSink, depth + 1);
            if (!sub.validateOk) {
                pl.type = LayoutType::Unset; pl.validateOk = false;
                return pl;
            }
            ch.nested = std::make_unique<ProfileLayout>(std::move(sub));
        }

        // Role-aware key → internal-storage mapping. Internal storage stays
        // in main/cross-axis terms (size/flex/width/height/x/y/col/row);
        // the parser does the role→axis translation per shape.
        auto parseFloatKey = [&](const std::wstring& key,
                                 float& outVal, bool& outHas) {
            std::wstring s = JGetVal(cObj, key);
            outHas = !s.empty();
            if (outHas) outVal = wcstof(s.c_str(), nullptr);
        };

        if (pl.type == LayoutType::Row) {
            parseFloatKey(L"row_width",  ch.size,   ch.hasSize);
            parseFloatKey(L"flex",       ch.flex,   ch.hasFlex);
            parseFloatKey(L"row_height", ch.height, ch.hasHeight);
        }
        else if (pl.type == LayoutType::Column) {
            parseFloatKey(L"column_height", ch.size,  ch.hasSize);
            parseFloatKey(L"flex",          ch.flex,  ch.hasFlex);
            parseFloatKey(L"column_width",  ch.width, ch.hasWidth);
        }
        else if (pl.type == LayoutType::Grid) {
            parseFloatKey(L"cell_width",  ch.width,  ch.hasWidth);
            parseFloatKey(L"cell_height", ch.height, ch.hasHeight);
            JLoadI(cObj, L"colSpan", ch.colSpan);
            JLoadI(cObj, L"rowSpan", ch.rowSpan);
            if (ch.colSpan < 1) ch.colSpan = 1;
            if (ch.rowSpan < 1) ch.rowSpan = 1;
            std::wstring colStr = JGetVal(cObj, L"col");
            std::wstring rowStr = JGetVal(cObj, L"row");
            ch.hasCol = !colStr.empty();
            ch.hasRow = !rowStr.empty();
            if (ch.hasCol) ch.col = (int)wcstol(colStr.c_str(), nullptr, 10);
            if (ch.hasRow) ch.row = (int)wcstol(rowStr.c_str(), nullptr, 10);
            if (ch.hasCol != ch.hasRow) {
                fail(L"grid child needs both 'col' and 'row' or neither "
                     L"(no partial explicit placement)");
                return pl;
            }
            if (ch.hasCol && (ch.col < 0 || ch.row < 0)) {
                fail(L"grid child 'col' / 'row' must be >= 0"); return pl;
            }
        }
        // B: absolute branch retired with the layout type.

        // Range checks (post-role-aware-parse).
        if (ch.hasWidth  && ch.width  < 0.0f) { fail(L"layout child width must be >= 0");  return pl; }
        if (ch.hasHeight && ch.height < 0.0f) { fail(L"layout child height must be >= 0"); return pl; }

        // align — common across all shapes (the only multi-shape position-key).
        std::wstring alignStr = JGetVal(cObj, L"align");
        if (!alignStr.empty()) {
            if      (alignStr == L"start")  ch.align = LayoutAlign::Start;
            else if (alignStr == L"center") ch.align = LayoutAlign::Center;
            else if (alignStr == L"end")    ch.align = LayoutAlign::End;
            else { fail(L"layout child 'align' must be 'start', 'center', or 'end'"); return pl; }
        }

        // Sizing rules apply uniformly to leaves AND containers — a container's
        // outer slot still needs a size in its parent's row/column.
        // Error messages reference the role-aware JSON key for clarity.
        if (pl.type == LayoutType::Row || pl.type == LayoutType::Column) {
            const wchar_t* mainKey =
                (pl.type == LayoutType::Row) ? L"row_width" : L"column_height";
            if ( ch.hasSize &&  ch.hasFlex) {
                std::wstring m = L"layout child has both '";
                m += mainKey; m += L"' and 'flex' (use one)";
                fail(m); return pl;
            }
            if (!ch.hasSize && !ch.hasFlex) {
                std::wstring m = L"layout child requires '";
                m += mainKey; m += L"' (px) or 'flex' (weight)";
                fail(m); return pl;
            }
            if (ch.hasSize && ch.size < 0.0f) {
                std::wstring m = L"layout child '"; m += mainKey; m += L"' must be >= 0";
                fail(m); return pl;
            }
            if (ch.hasFlex && ch.flex < 0.0f) {
                fail(L"layout child 'flex' must be >= 0"); return pl;
            }
        }
        if (pl.type == LayoutType::Grid) {
            if (ch.colSpan > pl.columns) {
                fail(L"grid child colSpan exceeds 'columns'"); return pl;
            }
            if (ch.rowSpan > pl.rows) {
                fail(L"grid child rowSpan exceeds 'rows'"); return pl;
            }
            // Explicit placement bounds — caught here so the compile pass can
            // assume valid coordinates and only worry about overlap.
            if (ch.hasCol) {
                if (ch.col + ch.colSpan > pl.columns) {
                    fail(L"grid child explicit 'col' + colSpan exceeds 'columns'"); return pl;
                }
                if (ch.row + ch.rowSpan > pl.rows) {
                    fail(L"grid child explicit 'row' + rowSpan exceeds 'rows'"); return pl;
                }
            }
        }
        // D3 "sole child fills parent" default is now resolved by the absolute solver:
        // missing x/y → 0, missing width/height → container extent. Authoring `{"zone":
        // "main"}` inside an absolute container still yields a fill-the-parent child, but
        // the LayoutChild keeps hasX/hasY/hasWidth/hasHeight false, so the override
        // serializer doesn't emit synthetic coords. Pre-30.9-2c the default was pre-filled
        // here with normalized 1.0; under pixel-literal schema there is no parse-time
        // constant that means "fill parent."

        pl.children.push_back(std::move(ch));
    }

    return pl;
}

// recursively validate explicit grid placements across the tree. For each grid node,
// simulates placement (explicit + auto) in declaration order using a flat occupancy bitmap.
// Catches:
//   • explicit cells overlapping a prior explicit placement
//   • explicit cells overlapping a prior auto-placement
// Out-of-bounds was caught by ParseLayoutNode already.
//
// Auto-placement overflow (no free cell available) is NOT a hard error — that's a runtime
// warning behavior (the rect gets placed past the last row and rendered as overflow). Only
// explicit overlap is rejected.
//
// Done before CompileProfileLayout writes any rects, so a failure here means the layout is
// dropped wholesale and the profile falls back to manual coords.
static bool ValidateGridPlacements(const ProfileLayout&       pl,
                                   const std::wstring&        profileName,
                                   std::vector<std::wstring>& errorSink)
{
    bool ok = true;
    if (pl.type == LayoutType::Grid) {
        const int C = pl.columns, R = pl.rows;
        std::vector<bool> occ((size_t)C * (size_t)R, false);
        auto isFree = [&](int c, int r, int cs, int rs) {
            if (c < 0 || r < 0 || c + cs > C || r + rs > R) return false;
            for (int dr = 0; dr < rs; ++dr)
                for (int dc = 0; dc < cs; ++dc)
                    if (occ[(size_t)(r + dr) * (size_t)C + (size_t)(c + dc)]) return false;
            return true;
        };
        auto mark = [&](int c, int r, int cs, int rs) {
            for (int dr = 0; dr < rs; ++dr)
                for (int dc = 0; dc < cs; ++dc)
                    occ[(size_t)(r + dr) * (size_t)C + (size_t)(c + dc)] = true;
        };
        auto findNext = [&](int& cc, int& cr, int cs, int rs) -> bool {
            for (int r = cr; r <= R - rs; ++r) {
                const int sc = (r == cr) ? cc : 0;
                for (int c = sc; c <= C - cs; ++c)
                    if (isFree(c, r, cs, rs)) { cc = c; cr = r; return true; }
            }
            return false;
        };
        int cursorC = 0, cursorR = 0;
        for (const auto& ch : pl.children) {
            if (ch.hasCol) {
                if (!isFree(ch.col, ch.row, ch.colSpan, ch.rowSpan)) {
                    wchar_t m[256];
                    const wchar_t* tag = ch.nested ? L"<nested>" : ch.zoneId.c_str();
                    _snwprintf_s(m, _TRUNCATE, L"grid: explicit placement of '%ls' at (col=%d,row=%d span=%dx%d) overlaps a prior placement",
                               tag, ch.col, ch.row, ch.colSpan, ch.rowSpan);
                    EmitLayoutError(errorSink, profileName, m);
                    ok = false;
                    // Continue walking — surfaces every overlap in one report
                    // pass so the author sees all conflicts at once instead of
                    // one-per-edit-cycle.
                    continue;
                }
                mark(ch.col, ch.row, ch.colSpan, ch.rowSpan);
            } else {
                int pc = cursorC, pr = cursorR;
                if (findNext(pc, pr, ch.colSpan, ch.rowSpan)) {
                    mark(pc, pr, ch.colSpan, ch.rowSpan);
                    cursorC = pc + ch.colSpan;
                    cursorR = pr;
                    if (cursorC >= C) { cursorC = 0; ++cursorR; }
                }
                // overflow: ignored here (runtime warning only).
            }
        }
    }
    // Recurse into nested layouts; aggregate failures across the tree.
    for (const auto& ch : pl.children) {
        if (ch.nested) {
            if (!ValidateGridPlacements(*ch.nested, profileName, errorSink)) ok = false;
        }
    }
    return ok;
}

// Walks the parsed tree, gathering leaf zoneIds. Validates per-leaf:
//   • the referenced zone exists in zones[]
//   • no zone is referenced more than once across the whole tree
// Returns false on first failure (diagnostic already emitted).
static bool CollectAndValidateLeaves(const ProfileLayout&             pl,
                                     const std::vector<ZoneConfig>&   zones,
                                     const std::wstring&              profileName,
                                     std::vector<std::wstring>&       leafIds,
                                     std::vector<std::wstring>&       errorSink)
{
    bool ok = true;
    for (const auto& ch : pl.children) {
        if (ch.nested) {
            if (!CollectAndValidateLeaves(*ch.nested, zones, profileName, leafIds, errorSink))
                ok = false;
            continue;
        }
        bool exists = false;
        for (const auto& z : zones) if (z.id == ch.zoneId) { exists = true; break; }
        if (!exists) {
            wchar_t m[256];
            _snwprintf_s(m, _TRUNCATE, L"layout child references unknown zone id '%ls'", ch.zoneId.c_str());
            EmitLayoutError(errorSink, profileName, m);
            ok = false;
            continue;
        }
        bool dup = false;
        for (const auto& seen : leafIds) {
            if (seen == ch.zoneId) {
                wchar_t m[256];
                _snwprintf_s(m, _TRUNCATE, L"layout has duplicate child for zone '%ls'", ch.zoneId.c_str());
                EmitLayoutError(errorSink, profileName, m);
                ok = false;
                dup = true;
                break;
            }
        }
        if (!dup) leafIds.push_back(ch.zoneId);
    }
    return ok;
}

// parse one chrome region block (brand or clock). Operates on the JSON object string for
// the region. Caller decides which sub-field of ChromeConfig to populate. dropShadow_*
// fields only apply to brand; clockFade_* only applies to clock; both are parsed
// unconditionally and the non-applicable one stays at default (clean and orthogonal — the
// renderer ignores the irrelevant pair). Empty blk → region stays at defaults
// (visible=true, hasRect=false), which the layout/render paths interpret as "inherit
// canonical implicit chrome for this region."
static void ParseChromeRegion(const std::wstring& blk, ChromeRegion& r) {
    if (blk.empty()) return;
    // Geometry — hasRect toggles true on ANY x/y/width/height key, mirroring
    // ZoneConfig::_hasAuthoredCoords. Allows partial-rect authoring (e.g.,
    // chrome.brand: {"width": 80} stays at default x/y/height but width
    // overrides) for forward-compat with editor authoring.
    if (!JGetVal(blk, L"x").empty()      ||
        !JGetVal(blk, L"y").empty()      ||
        !JGetVal(blk, L"width").empty()  ||
        !JGetVal(blk, L"height").empty())
        r.hasRect = true;
    JLoadF(blk, L"x",      r.x);
    JLoadF(blk, L"y",      r.y);
    JLoadF(blk, L"width",  r.width);
    JLoadF(blk, L"height", r.height);
    JLoadB(blk, L"visible", r.visible);

    // Background — solid or gradient string via the existing ColorSpec parser.
    auto bgStr = JGetVal(blk, L"background");
    if (!bgStr.empty()) {
        r.background    = ParseColorSpec(bgStr);
        r.hasBackground = true;
    }

    // Drop shadow (brand-only at render time; parsed orthogonally).
    auto dsBlk = JGetVal(blk, L"drop_shadow");
    if (!dsBlk.empty()) {
        r.dropShadow_explicit = true;
        JLoadF(dsBlk, L"width", r.dropShadow_width);
        JLoadF(dsBlk, L"alpha", r.dropShadow_alpha);
    }

    // Clock fade (clock-only at render time; parsed orthogonally).
    auto fBlk = JGetVal(blk, L"fade");
    if (!fBlk.empty()) {
        r.clockFade_explicit = true;
        JLoadF(fBlk, L"width", r.clockFade_width);
    }
}

// Parse a chrome config block. .present is set on ANY non-empty input, regardless of
// whether the inner brand/clock sub-blocks have content — the editor needs the "user
// authored this section" signal even when the section is structurally empty.
static void ParseChromeConfig(const std::wstring& blk, ChromeConfig& c) {
    if (blk.empty()) return;
    c.present = true;
    ParseChromeRegion(JGetVal(blk, L"brand"), c.brand);
    ParseChromeRegion(JGetVal(blk, L"clock"), c.clock);
}

// Zone-array parser. Called by LoadProfileFromFile when reading a profiles/<slug>.json
// document. Operates purely on the JSON array string; no captured state. (The name retains
// "Overrides" from when the override layer was the sole caller — kept for grep stability
// across the file-split arc; the function is just a zone-array parser today.)
static std::vector<ZoneConfig> ParseZoneOverrides(const std::wstring& arr) {
    std::vector<ZoneConfig> out;
    for (const auto& zObj : JArrayElems(arr)) {
        ZoneConfig zc;
        // Identity: role (semantic) + id (instance). When config provides only one,
        // the other defaults to it — preserves back-compat with id-only configs.
        zc.role = JGetVal(zObj, L"role");
        zc.id   = JGetVal(zObj, L"id");
        if (zc.role.empty()) zc.role = zc.id;
        if (zc.id.empty())   zc.id   = zc.role;
        JLoadF(zObj, L"x",            zc.x);
        JLoadF(zObj, L"y",            zc.y);
        JLoadF(zObj, L"width",        zc.width);
        JLoadF(zObj, L"height",       zc.height);
        // Track presence of any geometry key for the layout validator's
        // mixed-ownership check. Empty JGetVal means "key absent"; explicit 0
        // is preserved (manually-zero geometry is malformed in its own right
        // but isn't this validator's concern).
        if (!JGetVal(zObj, L"x").empty()      ||
            !JGetVal(zObj, L"y").empty()      ||
            !JGetVal(zObj, L"width").empty()  ||
            !JGetVal(zObj, L"height").empty())
            zc._hasAuthoredCoords = true;
        // Layout mode: prefer the canonical "layout_mode" key, fall back to legacy "mode",
        // then to even-older "full_width" bool. All three eventually resolve to ZoneMode.
        std::wstring modeStr = JGetVal(zObj, L"layout_mode");
        if (modeStr.empty()) modeStr = JGetVal(zObj, L"mode");
        if      (modeStr == L"static") zc.mode = ZoneMode::Static;
        else if (modeStr == L"ticker") zc.mode = ZoneMode::Ticker;
        else {
            bool legacyFullWidth = false;
            JLoadB(zObj, L"full_width", legacyFullWidth);
            if (legacyFullWidth) zc.mode = ZoneMode::Static;
        }

        JLoadF(zObj, L"scroll_speed", zc.scrollSpeed);
        JLoadF(zObj, L"font_size",    zc.fontSize);
        JLoadS(zObj, L"font_family",  zc.fontFamily);
        // font_weight / font_style — reuse the existing string→enum parsers used by the
        // profile FontRole block. Omitted fields leave the tri-state inherit sentinels (0 /
        // 0) intact, so legacy profiles round-trip byte-identical.
        {
            auto wStr = JGetVal(zObj, L"font_weight");
            if (!wStr.empty()) zc.fontWeight = ParseFontWeight(wStr);
            auto sStr = JGetVal(zObj, L"font_style");
            if (!sStr.empty()) {
                const DWRITE_FONT_STYLE st = ParseFontStyle(sStr);
                // Tri-state collapse: OBLIQUE folds into italic — the
                // toggle exposes only italic; synthesis handles either.
                zc.fontItalic = (st == DWRITE_FONT_STYLE_NORMAL) ? 1 : 2;
            }
        }
        zc.syncGroup = JGetVal(zObj, L"sync_group");

        // Render mode + directional edges. Mode is "bounded" (default) or "seamless".
        // edges is an array of "left" / "right" / "top" / "bottom" — only declared
        // edges extend in their direction. Empty / missing edges = no extension, even
        // when mode is seamless (back-compat default for configs without an array).
        std::wstring renderBlk = JGetVal(zObj, L"render");
        std::wstring rmStr     = JGetVal(renderBlk, L"mode");
        if (rmStr.empty()) rmStr = JGetVal(zObj, L"render_mode");
        if      (rmStr == L"seamless") zc.renderMode = RenderMode::Seamless;
        else if (rmStr == L"bounded")  zc.renderMode = RenderMode::Bounded;

        std::wstring edgesArr = JGetVal(renderBlk, L"edges");
        for (const auto& e : JArrayElems(edgesArr)) {
            if      (e == L"left")   zc.edges.left   = true;
            else if (e == L"right")  zc.edges.right  = true;
            else if (e == L"top")    zc.edges.top    = true;
            else if (e == L"bottom") zc.edges.bottom = true;
        }

        // Optional per-edge fade. Only applies on edges that are also extending —
        // a fade declaration on a non-extending edge is silently ignored.
        std::wstring fadeArr = JGetVal(renderBlk, L"fade_edges");
        for (const auto& e : JArrayElems(fadeArr)) {
            if      (e == L"left")  zc.edges.fadeLeft  = true;
            else if (e == L"right") zc.edges.fadeRight = true;
        }
        JLoadF(renderBlk, L"fade_width", zc.edges.fadeWidth);

        // Alignment accepts either "behavior": { "alignment": "..." } or flat "align":
        std::wstring behaviorBlk = JGetVal(zObj, L"behavior");
        std::wstring alignStr    = JGetVal(behaviorBlk, L"alignment");
        if (alignStr.empty()) alignStr = JGetVal(zObj, L"align");
        if      (alignStr == L"center") zc.hAlign = TextAlign::Center;
        else if (alignStr == L"right")  zc.hAlign = TextAlign::Right;
        else                            zc.hAlign = TextAlign::Left;

        // Flex-cell controls. All optional; absent keys leave the back-compat sentinel
        // defaults intact, so legacy profiles round-trip byte-identical. "justify"
        // supersedes legacy "align" only when present.
        {
            std::wstring jStr = JGetVal(zObj, L"justify");
            if (!jStr.empty()) zc.mainAxisJustify = ParseMainAxisJustify(jStr);
            std::wstring vaStr = JGetVal(zObj, L"v_align");
            if (!vaStr.empty()) zc.crossAxisAlign = ParseCrossAxisAlign(vaStr);
            std::wstring ovStr = JGetVal(zObj, L"overflow");
            if (!ovStr.empty()) zc.overflowMode = ParseOverflowMode(ovStr);
        }
        JLoadF(zObj, L"item_gap", zc.itemGap);
        if (!zc.id.empty()) out.push_back(std::move(zc));
    }
    return out;
}

// Root entry point. Parses the full tree (recursive structural validation), then runs
// closed-mapping over leaves vs zones[]. Empty blk → manual mode (hadBlock stays false;
// validateOk stays true; renderer uses manual coords). Non-empty blk → hadBlock=true
// regardless of validity; on any error the layout is FAILED and the renderer is loudly
// notified.
//
// errors are collected into pl.errors as a complete report, not bailed on first hit.
// Closed-mapping errors in particular surface ALL missing / duplicated zones in a single
// pass so the author fixes them in one edit.
static ProfileLayout ParseProfileLayout(const std::wstring&            blk,
                                        const std::vector<ZoneConfig>& zones,
                                        const std::wstring&            profileName)
{
    ProfileLayout pl;
    if (blk.empty()) return pl;

    // Collect tree-walk errors into a local sink first, then attach to the
    // returned ProfileLayout. This avoids the move-assignment race where
    // `pl = ParseLayoutNode(...)` would overwrite an in-place errors vector.
    std::vector<std::wstring> errs;
    pl = ParseLayoutNode(blk, profileName, errs, /*depth=*/0);
    pl.hadBlock = true;
    pl.errors   = std::move(errs);

    if (!pl.validateOk || pl.type == LayoutType::Unset) {
        // Tree-level parse already populated pl.errors via the sink. Mark as
        // failed (loud) so the dump / overlay / runtime see FAILED, not MANUAL.
        pl.validateOk = false;
        pl.failedSource = blk;
        return pl;
    }

    std::vector<std::wstring> leafIds;
    bool leavesOk = CollectAndValidateLeaves(pl, zones, profileName, leafIds, pl.errors);
    // catch explicit grid placement overlaps at parse time so the compile pass never writes
    // partial state on a doomed layout. Run this even when leaves failed — independent
    // diagnostic surface.
    bool gridsOk = ValidateGridPlacements(pl, profileName, pl.errors);

    // Closed mapping (whole-tree): every zone in zones[] must be referenced by
    // exactly one leaf, and no layout-bound zone may carry manual x/y/w/h.
    // Walk every zone — collect every violation so the author fixes them all
    // at once. Skip when leaves failed (zone IDs may be wrong → cascading noise).
    bool closureOk = true;
    if (leavesOk) {
        for (const auto& z : zones) {
            bool referenced = false;
            for (const auto& id : leafIds) if (id == z.id) { referenced = true; break; }
            if (!referenced) {
                wchar_t m[256];
                _snwprintf_s(m, _TRUNCATE, L"zone '%ls' not referenced by profile_layout (closed mapping required)",
                           z.id.c_str());
                EmitLayoutError(pl.errors, profileName, m);
                closureOk = false;
            }
            if (z._hasAuthoredCoords) {
                wchar_t m[256];
                _snwprintf_s(m, _TRUNCATE, L"zone '%ls' has both layout-managed geometry and manual x/y/width/height",
                           z.id.c_str());
                EmitLayoutError(pl.errors, profileName, m);
                closureOk = false;
            }
        }
    }

    if (!leavesOk || !gridsOk || !closureOk) {
        pl.type = LayoutType::Unset; pl.validateOk = false;
        pl.failedSource = blk;
    }
    return pl;
}

AppConfig LoadAppConfig(const wchar_t* path)
{
    AppConfig cfg;  // defaults from struct initializers

    std::ifstream file(path);
    if (!file.is_open()) return cfg;
    std::string raw((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    StripUtf8Bom(raw);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return cfg;
    std::wstring src(wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, &src[0], wlen);

    // Post-32.6 canonical config shape:
    //   { "global": { "window": …, "spacing": …, "runtime_window": … } }
    // Per-profile state lives in profiles/<slug>.json, loaded separately
    // via LoadProfilesFromDirectory. profiles/_template.json (loaded by
    // LoadProfileTemplate) supplies the bootstrap source for new profiles.
    auto globalBlk = JGetVal(src, L"global");
    if (globalBlk.empty()) {
        OutputDebugStringW(
            L"[glazeline] config.json missing top-level \"global\" block; "
            L"expected { \"global\": { window, spacing, runtime_window } }. "
            L"Per-profile state lives in profiles/<slug>.json. Returning "
            L"defaults — downstream loaders will populate from the profiles "
            L"directory.\n");
        return cfg;
    }

    LoadWindowConfig(JGetVal(globalBlk, L"window"), cfg.window);
    LoadSpacing     (JGetVal(globalBlk, L"spacing"), cfg.layout.spacing);
    // runtime_window holds the runtime display surface's nominal default
    // dimensions. Per-profile DisplayProfile.containerWidth / containerHeight
    // (JSON: container_width / container_height) override these; 0 = inherit
    // this default.
    {
        auto rwBlk = JGetVal(globalBlk, L"runtime_window");
        JLoadF(rwBlk, L"width",  cfg.runtimeWindow.width);
        JLoadF(rwBlk, L"height", cfg.runtimeWindow.height);
    }

    return cfg;
}

// ─── layout dump mode (golden-test side channel) ───────────────────
// GLAZELINE_LAYOUT_DUMP_DIR side-channel: configured via WinMain (still in main.cpp); the
// per-profile dump writer lives here alongside the validation chain. Format is
// line-oriented, sorted-where-determinism-requires-it, fixed-precision floats — the harness
// consumes these and diffs against committed baselines.

static std::wstring SanitizeProfileNameForFile(const std::wstring& name) {
    std::wstring out; out.reserve(name.size());
    for (wchar_t c : name) {
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
            (c >= L'0' && c <= L'9') || c == L'_' || c == L'-') out.push_back(c);
        else if (c == L' ') out.push_back(L'_');
        // everything else (parens, slashes, plus signs, ...) is dropped — keeps
        // filenames portable across Windows / shell / git surfaces.
    }
    if (out.empty()) out = L"unnamed";
    return out;
}

const wchar_t* LayoutTypeStr(LayoutType t) {
    switch (t) {
        case LayoutType::Row:      return L"row";
        case LayoutType::Column: return L"column";
        case LayoutType::Grid:   return L"grid";
        case LayoutType::Unset:  return L"none";
    }
    return L"none";
}

// Format a float as %.3f, then strip trailing zeros and a trailing dot — so
// "120.000" becomes "120" and "84.500" becomes "84.5". Keeps dumps readable
// without sacrificing the millipixel resolution that catches real changes.
std::wstring FmtFloat3(float v) {
    wchar_t buf[32];
    swprintf_s(buf, L"%.3f", v);
    std::wstring s(buf);
    // strip trailing zeros, then a dangling '.'
    if (s.find(L'.') != std::wstring::npos) {
        while (!s.empty() && s.back() == L'0') s.pop_back();
        if (!s.empty() && s.back() == L'.') s.pop_back();
    }
    if (s.empty()) s = L"0";
    return s;
}

// classify a profile for the validation report. Three states:
//   • valid  → had profile_layout JSON, parsed clean, type set, validateOk
//   • failed → had profile_layout JSON but parse/validate failed (silent fallback was
//     finding; now this is loud)
//   • manual → no profile_layout JSON authored; profile uses manual coords
// The dump's `mode:` field maps these three states 1:1; the overlay banner only triggers on
// `failed` or when warnings exist.
enum class LayoutStatus { Valid, Failed, Manual };
static LayoutStatus ClassifyLayout(const ProfileLayout& l) {
    if (l.hadBlock && (!l.validateOk || l.type == LayoutType::Unset)) return LayoutStatus::Failed;
    if (l.hadBlock && l.validateOk && l.type != LayoutType::Unset)    return LayoutStatus::Valid;
    return LayoutStatus::Manual;
}
static const wchar_t* LayoutStatusStr(LayoutStatus s) {
    switch (s) {
        case LayoutStatus::Valid:  return L"valid";
        case LayoutStatus::Failed: return L"failed";
        case LayoutStatus::Manual: return L"manual";
    }
    return L"manual";
}

// human-readable fix hint for a parser-style error message. Lookup is substring-based (the
// parser builds messages with parameterized segments like zone names — `find` lets us match
// the stable prefix). One-line hints describe HOW TO FIX the problem in author-action
// terms, not in parser-rule terms. Returns nullptr when no hint exists; the overlay falls
// back to showing the raw message alone.
//
// Adding a hint: append a {needle, hint} pair below. The needle should be a stable
// substring that doesn't include parameterized text (zone ids, etc.). Keep hints under ~80
// chars so they fit comfortably in the overlay banner.
const wchar_t* LayoutErrorFixHint(const std::wstring& msg) {
    struct Pair { const wchar_t* needle; const wchar_t* hint; };
    static const Pair kHints[] = {
        { L"both 'zone' and 'layout'",
          L"remove either the 'zone' or the 'layout' field — children are leaf XOR container" },
        { L"requires 'zone' (leaf) or 'layout' (container)",
          L"add a 'zone' field to bind a zone, or a 'layout' field to nest another container" },
        { L"both 'size' and 'flex'",
          L"pick one — 'size' for fixed pixels, 'flex' for a share of leftover space" },
        { L"requires 'size' (px) or 'flex' (weight)",
          L"add 'size': N for fixed px, or 'flex': N for a share of the remaining space" },
        { L"'size' must be >= 0",
          L"set 'size' to zero or a positive number" },
        { L"'flex' must be >= 0",
          L"set 'flex' to zero or a positive number" },
        { L"padding values must be >= 0",
          L"use non-negative numbers for padding (or omit to remove the inset)" },
        { L"'width' must be >= 0",
          L"set 'width' to zero or a positive number (it clips on the cross axis)" },
        { L"'height' must be >= 0",
          L"set 'height' to zero or a positive number (it clips on the cross axis)" },
        { L"'align' must be 'start', 'center', or 'end'",
          L"use one of: \"start\", \"center\", \"end\"" },
        { L"needs both 'col' and 'row'",
          L"explicit grid placement needs both fields — add the missing one or remove both" },
        { L"are only valid on grid children",
          L"'col' / 'row' only apply inside a 'grid' container — remove them or change parent" },
        { L"'col' / 'row' must be >= 0",
          L"col / row are zero-based; use non-negative integers" },
        { L"explicit 'col' + colSpan exceeds 'columns'",
          L"the cell span runs off the grid — reduce col, colSpan, or grow the grid 'columns'" },
        { L"explicit 'row' + rowSpan exceeds 'rows'",
          L"the cell span runs off the grid — reduce row, rowSpan, or grow the grid 'rows'" },
        { L"colSpan exceeds 'columns'",
          L"colSpan is larger than the grid is wide — shrink the span or grow the grid" },
        { L"rowSpan exceeds 'rows'",
          L"rowSpan is taller than the grid — shrink the span or grow the grid" },
        { L"overlaps a prior placement",
          L"two children claim the same cell — change explicit col/row or reorder children" },
        { L"not referenced by profile_layout",
          L"either bind this zone to a leaf in profile_layout, or remove it from 'zones'" },
        { L"both layout-managed geometry and manual",
          L"remove the manual x/y/width/height — profile_layout owns this zone's rect" },
        { L"unknown zone id",
          L"this zone id is not in the profile's 'zones' array — fix the spelling or add it" },
        { L"duplicate child for zone",
          L"a zone can only appear once across all layout leaves — remove the duplicate" },
        { L"profile_layout.type must be",
          L"set 'type' to one of: \"row\", \"column\", \"grid\"" },
        { L"profile_layout.gap must be >= 0",
          L"set 'gap' to zero or a positive number of pixels" },
        { L"profile_layout.rowGap must be >= 0",
          L"set 'rowGap' to zero or a positive number of pixels" },
        { L"profile_layout.columnGap must be >= 0",
          L"set 'columnGap' to zero or a positive number of pixels" },
        { L"grid layout requires positive 'columns' and 'rows'",
          L"a grid needs 'columns' and 'rows' (both > 0)" },
        { L"profile_layout.children is required",
          L"every layout needs at least one child in 'children': [ ... ]" },
        { L"nesting depth",
          L"the layout tree is too deeply nested — flatten or split into smaller containers" },
    };
    for (const auto& p : kHints) {
        if (msg.find(p.needle) != std::wstring::npos) return p.hint;
    }
    return nullptr;
}

// extract a zone id from an error message when the message's stable prefix references one
// (e.g. "zone 'x' not referenced..."). Used by the overlay banner to group errors by zone.
// Returns empty when the message isn't zone-scoped (e.g. "padding values must be >= 0",
// which is container-scoped). The match is intentionally loose — false positives are OK
// because the grouping is just a presentation detail, not semantic.
std::wstring ExtractErrorZoneId(const std::wstring& msg) {
    // Pattern: ... '<id>' ... — pick the FIRST single-quoted token. Most
    // diagnostics put the zone id first; messages that don't reference any
    // zone return empty (single-quoted constants like 'col' / 'row' / 'zone'
    // / 'layout' are filtered).
    size_t a = msg.find(L'\'');
    if (a == std::wstring::npos) return {};
    size_t b = msg.find(L'\'', a + 1);
    if (b == std::wstring::npos || b == a + 1) return {};
    std::wstring tok = msg.substr(a + 1, b - a - 1);
    // Filter out the obvious grammar literals so we don't "group" by them.
    static const wchar_t* kLiterals[] = {
        L"row", L"column", L"grid", L"col", L"row", L"zone", L"layout",
        L"size", L"flex", L"width", L"height", L"align", L"padding", L"gap",
        L"start", L"center", L"end", L"colSpan", L"rowSpan", L"columns", L"rows",
    };
    for (const auto* lit : kLiterals) if (tok == lit) return {};
    return tok;
}

// Lightweight tree summary line — counts containers + leaves + max depth across
// the parsed (sub)tree. Used in the validation report so authors can sanity-
// check structure without reading the full debug-rect dump. Pure structural
// walk; no compile required.
struct LayoutTreeSummary { int containers = 0; int leaves = 0; int maxDepth = 0; };
static void WalkLayoutTreeSummary(const ProfileLayout& pl, int depth, LayoutTreeSummary& out) {
    if (pl.type == LayoutType::Unset) return;
    ++out.containers;
    if (depth > out.maxDepth) out.maxDepth = depth;
    for (const auto& ch : pl.children) {
        if (ch.nested) WalkLayoutTreeSummary(*ch.nested, depth + 1, out);
        else           ++out.leaves;
    }
}
static LayoutTreeSummary SummarizeLayoutTree(const ProfileLayout& pl) {
    LayoutTreeSummary s; WalkLayoutTreeSummary(pl, 0, s); return s;
}

// Append the per-profile validation report block to a stream. Used by the dump AND by
// EmitValidationReportToLog (runtime stream) so the two surfaces stay in sync. Format
// intentionally mirrors what the overlay banner shows so authors learn one vocabulary.
static void WriteValidationReportBlock(std::wostringstream& os, const DisplayProfile& p)
{
    LayoutStatus st = ClassifyLayout(p.layout);
    LayoutTreeSummary tree = SummarizeLayoutTree(p.layout);

    os << L"report: " << LayoutStatusStr(st)
       << L" errors=" << (int)p.layout.errors.size()
       << L" warnings=" << (int)p.layout.warnings.size();
    if (st == LayoutStatus::Valid || st == LayoutStatus::Failed) {
        os << L" tree=" << LayoutTypeStr(p.layout.type)
           << L" containers=" << tree.containers
           << L" leaves=" << tree.leaves
           << L" depth=" << tree.maxDepth;
    }
    os << L"\n";

    for (size_t i = 0; i < p.layout.errors.size(); ++i) {
        os << L"error " << (int)i << L": " << p.layout.errors[i] << L"\n";
    }
    for (size_t i = 0; i < p.layout.warnings.size(); ++i) {
        os << L"warning " << (int)i << L": " << p.layout.warnings[i] << L"\n";
    }
}

static void DumpProfileToStream(std::wostringstream& os, DisplayProfile& p,
                                float winW, float winH)
{
    // the dump's `mode:` value is the FAILED-aware classification. 'invalid' is no longer
    // reachable: a parse failure now returns FAILED (instead of silently falling back to
    // 'manual'). Existing valid layouts keep dumping `mode: layout` byte-identically.
    LayoutStatus st = ClassifyLayout(p.layout);
    const wchar_t* mode = (st == LayoutStatus::Valid)  ? L"layout" :
                          (st == LayoutStatus::Failed) ? L"failed" :
                                                         L"manual";
    os << L"profile: " << p.name << L"\n";
    os << L"window: "  << (int)winW << L" " << (int)winH << L"\n";
    os << L"mode: "    << mode << L"\n";

    // Compile (when applicable) — this is the same path the runtime takes; no
    // mutation outside DisplayProfile fields the renderer is expected to read.
    // Compile populates p.layout.warnings (cleared at top of the function);
    // do this BEFORE the report block writes so warnings count is accurate.
    if (st == LayoutStatus::Valid) {
        LayoutCompile::CompileProfileLayout(p, winW, winH, p.debugRects);
    }

    // Validation report — emitted only when the profile authored a layout (failed OR valid)
    // so manual-mode goldens stay byte-identical to their baselines. Errors/warnings
    // sections are similarly omitted when both are empty (the common happy path).
    if (st != LayoutStatus::Manual ||
        !p.layout.errors.empty() || !p.layout.warnings.empty())
    {
        WriteValidationReportBlock(os, p);
    }

    // Zones — sort by id so dump order is independent of declaration order.
    // (Declaration order matters for occlusion at runtime, but the dump is for
    // geometry regression, not render-order regression.)
    std::vector<const ZoneConfig*> sorted; sorted.reserve(p.zones.size());
    for (const auto& z : p.zones) sorted.push_back(&z);
    std::sort(sorted.begin(), sorted.end(),
              [](const ZoneConfig* a, const ZoneConfig* b) { return a->id < b->id; });
    for (const auto* z : sorted) {
        os << L"zone " << z->id
           << L": x=" << FmtFloat3(z->x)
           << L" y="  << FmtFloat3(z->y)
           << L" w="  << FmtFloat3(z->width)
           << L" h="  << FmtFloat3(z->height)
           << L"\n";
    }

    // Debug rects — compile order. Each line is self-describing; "container"
    // and "leaf" tags split the two record kinds. Inner rect omitted when ==
    // outer (no padding), to keep diffs concentrated on what actually changed.
    for (size_t i = 0; i < p.debugRects.size(); ++i) {
        const auto& d = p.debugRects[i];
        os << L"debug " << (int)i;
        if (d.isContainer) {
            os << L": container " << LayoutTypeStr(d.type)
               << L" d=" << d.depth
               << L" parent=" << d.parentIdx
               << L" outer=" << FmtFloat3(d.outerX) << L"," << FmtFloat3(d.outerY)
               << L"," << FmtFloat3(d.outerW) << L"," << FmtFloat3(d.outerH);
            const bool padded =
                d.outerX != d.innerX || d.outerY != d.innerY ||
                d.outerW != d.innerW || d.outerH != d.innerH;
            if (padded) {
                os << L" inner=" << FmtFloat3(d.innerX) << L"," << FmtFloat3(d.innerY)
                   << L"," << FmtFloat3(d.innerW) << L"," << FmtFloat3(d.innerH);
            }
            if (d.type == LayoutType::Grid) {
                os << L" grid=" << d.columns << L"x" << d.rows;
                // shorthand "gap=N" when equal; "rowGap=N columnGap=M" otherwise.
                if (d.rowGap == d.columnGap) {
                    os << L" gap=" << d.rowGap;
                } else {
                    os << L" rowGap=" << d.rowGap << L" columnGap=" << d.columnGap;
                }
            }
            if (d.gridCol >= 0) {
                os << L" cell=" << d.gridCol << L"," << d.gridRow
                   << L" span=" << d.colSpan << L"x" << d.rowSpan;
            }
        } else {
            os << L": leaf"
               << L" d=" << d.depth
               << L" parent=" << d.parentIdx
               << L" zone=" << (d.zoneId.empty() ? L"?" : d.zoneId)
               << L" outer=" << FmtFloat3(d.outerX) << L"," << FmtFloat3(d.outerY)
               << L"," << FmtFloat3(d.outerW) << L"," << FmtFloat3(d.outerH);
            if (d.gridCol >= 0) {
                os << L" cell=" << d.gridCol << L"," << d.gridRow
                   << L" span=" << d.colSpan << L"x" << d.rowSpan;
            }
        }
        os << L"\n";
    }
}

bool DumpAllProfilesToDir(const std::wstring& dir, float winW, float winH)
{
    // Ensure the directory exists. CreateDirectoryW is no-op-friendly: returns
    // false with ERROR_ALREADY_EXISTS when the dir is already present, which
    // is the normal case after the first run.
    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS) {
            wchar_t buf[512];
            _snwprintf_s(buf, _TRUNCATE, L"[glazeline] layout-dump: cannot create directory '%ls' (err=%lu)\n",
                       dir.c_str(), e);
            OutputDebugStringW(buf);
            return false;
        }
    }

    bool allOk = true;
    for (auto& p : g_cfg.profiles) {
        std::wostringstream os;
        DumpProfileToStream(os, p, winW, winH);

        std::wstring fname = SanitizeProfileNameForFile(p.name) + L".txt";
        std::wstring full  = dir;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full.push_back(L'\\');
        full += fname;

        // UTF-8 output (deterministic across locales). std::wofstream's default
        // codecvt is locale-dependent — convert to bytes ourselves.
        std::wstring text = os.str();
        int blen = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(),
                                       nullptr, 0, nullptr, nullptr);
        std::string bytes((size_t)blen, '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(),
                            blen ? &bytes[0] : nullptr, blen, nullptr, nullptr);

        std::ofstream f(full, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) {
            wchar_t buf[512];
            _snwprintf_s(buf, _TRUNCATE, L"[glazeline] layout-dump: cannot open '%ls' for write\n", full.c_str());
            OutputDebugStringW(buf);
            allOk = false;
            continue;
        }
        f.write(bytes.data(), (std::streamsize)bytes.size());
    }

    wchar_t status[256];
    _snwprintf_s(status, _TRUNCATE, L"[glazeline] layout-dump: %zu profiles → '%ls' (winW=%.0f winH=%.0f)\n",
               g_cfg.profiles.size(), dir.c_str(), winW, winH);
    OutputDebugStringW(status);
    return allOk;
}


// ─── validation report (runtime stream) ────────────────────────────
// Emits a per-profile summary to OutputDebugStringW so DbgView users see the validation
// status of every profile at startup / hot-reload, without having to invoke dump mode.
// Structurally identical to the dump's report block — authors learn one vocabulary across
// both surfaces.
//
// Per profile:
//   "[glazeline] layout-report: 'NAME' valid|failed|manual errors=N warnings=M tree=row containers=2 leaves=5 depth=1"
//
// Noise reduction: per-error / per-warning detail lines are gated by `verbose`. Caller
// passes verbose=true at startup (operators want the firehose then); steady-state runtime
// callers pass verbose=false so the periodic header alone lands in DbgView. Counts in the
// header are still accurate, so a non-zero error count remains visible without spam.
static void EmitProfileValidationReport(const DisplayProfile& p, bool verbose) {
    LayoutStatus st = ClassifyLayout(p.layout);
    LayoutTreeSummary tree = SummarizeLayoutTree(p.layout);
    wchar_t hdr[512];
    if (st == LayoutStatus::Manual) {
        _snwprintf_s(hdr, _TRUNCATE,
            L"[glazeline] layout-report: '%ls' %ls errors=%d warnings=%d\n",
            p.name.c_str(), LayoutStatusStr(st),
            (int)p.layout.errors.size(), (int)p.layout.warnings.size());
    } else {
        _snwprintf_s(hdr, _TRUNCATE,
            L"[glazeline] layout-report: '%ls' %ls errors=%d warnings=%d tree=%ls containers=%d leaves=%d depth=%d\n",
            p.name.c_str(), LayoutStatusStr(st),
            (int)p.layout.errors.size(), (int)p.layout.warnings.size(),
            LayoutTypeStr(p.layout.type), tree.containers, tree.leaves, tree.maxDepth);
    }
    OutputDebugStringW(hdr);
    if (!verbose) return;
    for (size_t i = 0; i < p.layout.errors.size(); ++i) {
        wchar_t line[768];
        _snwprintf_s(line, _TRUNCATE, L"[glazeline] layout-report:   error[%zu]: %ls\n", i, p.layout.errors[i].c_str());
        OutputDebugStringW(line);
        if (const wchar_t* h = LayoutErrorFixHint(p.layout.errors[i])) {
            wchar_t hl[768];
            _snwprintf_s(hl, _TRUNCATE, L"[glazeline] layout-report:     → %ls\n", h);
            OutputDebugStringW(hl);
        }
    }
    for (size_t i = 0; i < p.layout.warnings.size(); ++i) {
        wchar_t line[768];
        _snwprintf_s(line, _TRUNCATE, L"[glazeline] layout-report:   warning[%zu]: %ls\n", i, p.layout.warnings[i].c_str());
        OutputDebugStringW(line);
    }
}

// Walks every profile and emits a per-profile validation report. Called once
// after LoadAppConfig at startup. `verbose` propagates to the per-profile
// report (see EmitProfileValidationReport).
void EmitAllProfilesValidationReport(bool verbose) {
    int valid = 0, failed = 0, manual = 0;
    for (const auto& p : g_cfg.profiles) {
        EmitProfileValidationReport(p, verbose);
        switch (ClassifyLayout(p.layout)) {
            case LayoutStatus::Valid:  ++valid;  break;
            case LayoutStatus::Failed: ++failed; break;
            case LayoutStatus::Manual: ++manual; break;
        }
    }
    wchar_t totals[256];
    swprintf_s(totals,
        L"[glazeline] layout-report: %zu profiles total — %d valid, %d failed, %d manual\n",
        g_cfg.profiles.size(), valid, failed, manual);
    OutputDebugStringW(totals);
}

// ─── User settings load / save ───────────────────────────────────────────────
// settings.json holds runtime-mutable state (window position + toggles +
// editor viewport + active profile name). Defaults in the struct initializers
// cover the missing-file case cleanly. Artboard dimensions are NOT in this
// file — they live in per-profile JSON (DisplayProfile.containerWidth /
// containerHeight) with the runtime_window default fallback in config.json.
//
// The outFileExists out-param distinguishes "settings.json absent" (first
// run — caller defaults position to work-area top-left) from "file present
// but field defaulted" (returning user — restore persisted position even if
// it happens to be 0,0). Pre-per-profile-width move this was implicit via
// window.size.width > 0; that field is gone, so the signal is explicit.

UserSettings LoadUserSettings(const wchar_t* path, bool* outFileExists)
{
    UserSettings s;
    if (outFileExists) *outFileExists = false;

    std::ifstream file(path);
    if (!file.is_open()) return s;
    if (outFileExists) *outFileExists = true;
    std::string raw((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    StripUtf8Bom(raw);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return s;
    std::wstring src(wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, &src[0], wlen);

    JLoadI(src, L"version", s.version);
    auto winBlk  = JGetVal(src, L"window");
    auto posBlk  = JGetVal(winBlk, L"position");
    JLoadI(posBlk,  L"x",     s.window.position.x);
    JLoadI(posBlk,  L"y",     s.window.position.y);
    JLoadB(winBlk,  L"always_on_top", s.window.alwaysOnTop);
    JLoadB(winBlk,  L"snap_enabled",  s.window.snapEnabled);
    // editor viewport user-state. Missing block (legacy settings.json predating this slice)
    // → all-zero defaults; Editor_ApplyWindowSize's max(floor, saved) logic degrades
    // cleanly to the tight-wrap (artboard + chrome reserves) floor.
    auto edBlk      = JGetVal(src,    L"editor");
    auto vpBlk      = JGetVal(edBlk,  L"viewport");
    auto vpPosBlk   = JGetVal(vpBlk,  L"position");
    auto vpSizeBlk  = JGetVal(vpBlk,  L"size");
    JLoadI(vpPosBlk,  L"x",      s.editor.viewport.position.x);
    JLoadI(vpPosBlk,  L"y",      s.editor.viewport.position.y);
    JLoadI(vpSizeBlk, L"width",  s.editor.viewport.size.width);
    JLoadI(vpSizeBlk, L"height", s.editor.viewport.size.height);
    // dock window user-state. Missing block (legacy settings.json predating this slice) →
    // all-zero defaults; Editor_DockWindow_Open's size==(0,0) sentinel detects first-run
    // and degrades cleanly to the centered 720x520 default.
    auto dockBlk      = JGetVal(src,     L"dock");
    auto dockPosBlk   = JGetVal(dockBlk, L"position");
    auto dockSizeBlk  = JGetVal(dockBlk, L"size");
    JLoadI(dockPosBlk,  L"x",         s.dock.position.x);
    JLoadI(dockPosBlk,  L"y",         s.dock.position.y);
    JLoadI(dockSizeBlk, L"width",     s.dock.size.width);
    JLoadI(dockSizeBlk, L"height",    s.dock.size.height);
    JLoadB(dockBlk,     L"maximized", s.dock.maximized);
    JLoadS(src,     L"profile",       s.profile);
    return s;
}

// Convert a wstring to UTF-8 for the JSON writer. Assumes profile names contain no embedded
// double-quotes or control characters — true for ours and any reasonable user-authored name.
std::string Utf8FromW(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}

// Manual writer — small, dependency-free, deterministic field order for clean diffs.
void SaveUserSettings(const wchar_t* path, const UserSettings& s)
{
    if (!path || !*path) return;
    std::ostringstream out;
    out << "{\n";
    out << "  \"version\": " << s.version << ",\n";
    out << "  \"window\": {\n";
    out << "    \"position\":      { \"x\": " << s.window.position.x
        <<                      ", \"y\": " << s.window.position.y << " },\n";
    out << "    \"always_on_top\": " << (s.window.alwaysOnTop ? "true" : "false") << ",\n";
    out << "    \"snap_enabled\":  " << (s.window.snapEnabled ? "true" : "false") << "\n";
    out << "  },\n";
    // editor viewport user-state. Emitted unconditionally so missing-block (legacy file)
    // round-trips into the new schema on first save.
    out << "  \"editor\": {\n";
    out << "    \"viewport\": {\n";
    out << "      \"position\": { \"x\": " << s.editor.viewport.position.x
        <<                   ", \"y\": " << s.editor.viewport.position.y << " },\n";
    out << "      \"size\":     { \"width\": " << s.editor.viewport.size.width
        <<                    ", \"height\": " << s.editor.viewport.size.height << " }\n";
    out << "    }\n";
    out << "  },\n";
    // dock window user-state. Emitted unconditionally so missing-block (legacy
    // settings.json) round-trips into the new schema on first save. Mirrors the editor
    // viewport block above.
    out << "  \"dock\": {\n";
    out << "    \"position\":  { \"x\": " << s.dock.position.x
        <<                   ", \"y\": " << s.dock.position.y << " },\n";
    out << "    \"size\":      { \"width\": " << s.dock.size.width
        <<                    ", \"height\": " << s.dock.size.height << " },\n";
    out << "    \"maximized\": " << (s.dock.maximized ? "true" : "false") << "\n";
    out << "  },\n";
    out << "  \"profile\": \"" << Utf8FromW(s.profile) << "\"\n";
    out << "}\n";
    std::ofstream file(path);
    if (file.is_open()) file << out.str();
}

// ─── Section-level equality + serialization ──────────────────────────────────
//
// Section semantics: each authored section is the equality unit; partial-field comparisons
// aren't supported. Persist_IsProfileDirty consumes ProfilesSectionsAllEqual;
// SerializeProfileToFile emits every section unconditionally (full-snapshot persistence).
//
// Determinism is the load-bearing property: a profile that was edited and saved twice
// produces byte-identical output the second time. The save-→-restart-→-save idempotency
// check depends on this.
//
// Float formatting: integer-valued floats emit as bare integers (matches how authors write
// width: 80 not 80.0); non-integer values emit via %g. Without this, every save would
// convert "80" → "80.0" and the idempotency check would fail on the second cycle.

namespace {

std::wstring EmitNumberF(float v) {
    if (v == std::floor(v) && std::fabs(v) < 1.0e9f) {
        wchar_t buf[32];
        swprintf_s(buf, L"%d", (int)v);
        return buf;
    }
    wchar_t buf[32];
    swprintf_s(buf, L"%g", v);
    return buf;
}

std::wstring EmitNumberI(int v) {
    wchar_t buf[32]; swprintf_s(buf, L"%d", v); return buf;
}

std::wstring EmitBool(bool b) { return b ? L"true" : L"false"; }

// Quote-wrap a string. Mirrors Utf8FromW's documented assumption — strings
// authored here don't contain embedded quotes or control characters
// (profile names, zone ids, role names, sync group names, mode/align enums).
std::wstring EmitJStr(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 2);
    out.push_back(L'"');
    out.append(s);
    out.push_back(L'"');
    return out;
}

bool D2DColorEqual(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

bool ColorSpecEqual(const ColorSpec& a, const ColorSpec& b) {
    if (a.isGradient != b.isGradient) return false;
    if (a.gradAngle  != b.gradAngle)  return false;
    if (!D2DColorEqual(a.solid, b.solid)) return false;
    if (a.gradStops.size() != b.gradStops.size()) return false;
    for (size_t i = 0; i < a.gradStops.size(); ++i) {
        if (a.gradStops[i].position != b.gradStops[i].position) return false;
        if (!D2DColorEqual(a.gradStops[i].color, b.gradStops[i].color)) return false;
    }
    return true;
}

bool EdgesEqual(const Edges& a, const Edges& b) {
    return a.left      == b.left      &&
           a.right     == b.right     &&
           a.top       == b.top       &&
           a.bottom    == b.bottom    &&
           a.fadeLeft  == b.fadeLeft  &&
           a.fadeRight == b.fadeRight &&
           a.fadeWidth == b.fadeWidth;
}

bool ZoneConfigEqual(const ZoneConfig& a, const ZoneConfig& b) {
    // x/y/width/height are dual-purpose on ZoneConfig — they are authored input (when JSON
    // declared them) AND compile output (when LayoutCompile::CompileProfileLayout writes
    // the solved rect back through ZoneConfig.x/y/width/height as the hand-off to
    // RebuildRuntimeZones). _hasAuthoredCoords distinguishes the two: parser sets it iff
    // x/y/w/h was authored. Compile never touches the flag.
    //
    // For dirty detection: when BOTH sides are layout-managed (_hasAuthoredCoords is
    // false), x/y/w/h are compile-derived and must be excluded from the diff — otherwise
    // the active profile (which compile mutated) trivially diffs against canonical (which
    // compile didn't touch) and reports dirty at editor entry with zero session edits.
    //
    // When EITHER side has _hasAuthoredCoords==true, the fields are authored (either
    // originally in canonical, or set by a settings.json override that upgraded a
    // layout-managed zone to manual geometry) and the comparison is meaningful.
    const bool bothLayoutManaged = !a._hasAuthoredCoords && !b._hasAuthoredCoords;
    if (!bothLayoutManaged) {
        if (a.x      != b.x)      return false;
        if (a.y      != b.y)      return false;
        if (a.width  != b.width)  return false;
        if (a.height != b.height) return false;
    }
    return a.role        == b.role        &&
           a.id          == b.id          &&
           a.mode        == b.mode        &&
           a.renderMode  == b.renderMode  &&
           EdgesEqual(a.edges, b.edges)   &&
           a.scrollSpeed == b.scrollSpeed &&
           a.fontSize    == b.fontSize    &&
           a.fontFamily  == b.fontFamily  &&
           a.fontWeight  == b.fontWeight  &&
           a.fontItalic  == b.fontItalic  &&
           a.hAlign      == b.hAlign      &&
           a.mainAxisJustify == b.mainAxisJustify &&
           a.crossAxisAlign  == b.crossAxisAlign  &&
           a.itemGap         == b.itemGap         &&
           a.overflowMode    == b.overflowMode    &&
           a.syncGroup   == b.syncGroup;
}

bool ZonesEqual(const std::vector<ZoneConfig>& a, const std::vector<ZoneConfig>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!ZoneConfigEqual(a[i], b[i])) return false;
    return true;
}

bool LayoutChildEqual(const LayoutChild& a, const LayoutChild& b);
bool ProfileLayoutEqual(const ProfileLayout& a, const ProfileLayout& b);

bool LayoutChildEqual(const LayoutChild& a, const LayoutChild& b) {
    if (a.zoneId    != b.zoneId)    return false;
    if (a.size      != b.size)      return false;
    if (a.flex      != b.flex)      return false;
    if (a.hasSize   != b.hasSize)   return false;
    if (a.hasFlex   != b.hasFlex)   return false;
    if (a.colSpan   != b.colSpan)   return false;
    if (a.rowSpan   != b.rowSpan)   return false;
    if (a.width     != b.width)     return false;
    if (a.height    != b.height)    return false;
    if (a.hasWidth  != b.hasWidth)  return false;
    if (a.hasHeight != b.hasHeight) return false;
    // B: x/y/hasX/hasY retired with LayoutChild's absolute positional fields.
    if (a.align     != b.align)     return false;
    if (a.col       != b.col)       return false;
    if (a.row       != b.row)       return false;
    if (a.hasCol    != b.hasCol)    return false;
    if (a.hasRow    != b.hasRow)    return false;
    if ((a.nested == nullptr) != (b.nested == nullptr)) return false;
    if (a.nested && b.nested && !ProfileLayoutEqual(*a.nested, *b.nested)) return false;
    return true;
}

bool ProfileLayoutEqual(const ProfileLayout& a, const ProfileLayout& b) {
    if (a.type      != b.type)      return false;
    if (a.rowGap    != b.rowGap)    return false;
    if (a.columnGap != b.columnGap) return false;
    if (a.columns   != b.columns)   return false;
    if (a.rows      != b.rows)      return false;
    if (a.padLeft   != b.padLeft)   return false;
    if (a.padRight  != b.padRight)  return false;
    if (a.padTop    != b.padTop)    return false;
    if (a.padBottom != b.padBottom) return false;
    if (a.hadBlock  != b.hadBlock)  return false;
    if (a.children.size() != b.children.size()) return false;
    for (size_t i = 0; i < a.children.size(); ++i)
        if (!LayoutChildEqual(a.children[i], b.children[i])) return false;
    return true;
}

bool ChromeRegionEqual(const ChromeRegion& a, const ChromeRegion& b) {
    if (a.hasRect             != b.hasRect)             return false;
    if (a.x                   != b.x)                   return false;
    if (a.y                   != b.y)                   return false;
    if (a.width               != b.width)               return false;
    if (a.height              != b.height)              return false;
    if (a.visible             != b.visible)             return false;
    if (a.hasBackground       != b.hasBackground)       return false;
    if (a.hasBackground && !ColorSpecEqual(a.background, b.background)) return false;
    if (a.dropShadow_explicit != b.dropShadow_explicit) return false;
    if (a.dropShadow_width    != b.dropShadow_width)    return false;
    if (a.dropShadow_alpha    != b.dropShadow_alpha)    return false;
    if (a.clockFade_explicit  != b.clockFade_explicit)  return false;
    if (a.clockFade_width     != b.clockFade_width)     return false;
    return true;
}

bool ChromeConfigEqual(const ChromeConfig& a, const ChromeConfig& b) {
    if (a.present != b.present) return false;
    if (!ChromeRegionEqual(a.brand, b.brand)) return false;
    if (!ChromeRegionEqual(a.clock, b.clock)) return false;
    return true;
}

// ── per-profile section equality helpers ──────────────────────
// Typography / effects / animationOverrides / brandChrome / clockChrome migrated to
// DisplayProfile in 30.8-1..5. Bootstrap-copied at LoadAppConfig; the override-block diff
// distinguishes "still matches the global template" (no section emitted) from "profile
// diverged" (section emitted wholesale).
//
// Section semantics mirror chrome: replace-wholesale on apply; no partial-field merging. So
// equality is full-deep (any field difference fails the predicate) and serialization emits
// the entire section.

bool FontRoleEqual(const FontRole& a, const FontRole& b) {
    return a.size == b.size && a.weight == b.weight && a.style == b.style;
}
bool TypographyEqual(const Typography& a, const Typography& b) {
    return a.family == b.family                 &&
           FontRoleEqual(a.brand,    b.brand)   &&
           FontRoleEqual(a.badge,    b.badge)   &&
           FontRoleEqual(a.clock,    b.clock)   &&
           FontRoleEqual(a.carousel, b.carousel);
}

bool AnimationOverrideEqual(const AnimationOverride& a, const AnimationOverride& b) {
    return a.scrollSpeed == b.scrollSpeed &&
           a.scrollDelay == b.scrollDelay &&
           a.hold        == b.hold        &&
           a.transition  == b.transition;
}
bool AnimationOverrideMapEqual(const std::map<std::wstring, AnimationOverride>& a,
                               const std::map<std::wstring, AnimationOverride>& b) {
    if (a.size() != b.size()) return false;
    auto ia = a.begin(), ib = b.begin();
    for (; ia != a.end(); ++ia, ++ib) {
        if (ia->first != ib->first) return false;
        if (!AnimationOverrideEqual(ia->second, ib->second)) return false;
    }
    return true;
}

bool PaddingLREqual(const PaddingLR& a, const PaddingLR& b) {
    return a.left == b.left && a.right == b.right;
}
bool BrandImageEqual(const BrandImage& a, const BrandImage& b) {
    return a.path == b.path && a.width == b.width && a.alignment == b.alignment;
}
bool BrandChromeDetailsEqual(const BrandChromeDetails& a, const BrandChromeDetails& b) {
    return BrandImageEqual(a.image, b.image)    &&
           PaddingLREqual(a.padding, b.padding) &&
           a.alignment   == b.alignment         &&
           a.shadowWidth == b.shadowWidth;
}
bool ClockChromeDetailsEqual(const ClockChromeDetails& a, const ClockChromeDetails& b) {
    return PaddingLREqual(a.padding, b.padding) &&
           a.alignment == b.alignment           &&
           a.fadeWidth == b.fadeWidth;
}

bool BadgeTextShadowEqual(const BadgeTextShadow& a, const BadgeTextShadow& b) {
    return a.offset.x == b.offset.x && a.offset.y == b.offset.y &&
           a.blur     == b.blur     && a.opacity  == b.opacity;
}
bool RegionBackgroundEqual(const RegionBackground& a, const RegionBackground& b) {
    return a.explicitConfig == b.explicitConfig && a.enabled == b.enabled &&
           ColorSpecEqual(a.gradient, b.gradient);
}
bool RegionOverlayEqual(const RegionOverlay& a, const RegionOverlay& b) {
    return a.explicitConfig == b.explicitConfig && a.enabled == b.enabled &&
           ColorSpecEqual(a.gradient, b.gradient) &&
           a.opacity    == b.opacity    &&
           a.bleedLeft  == b.bleedLeft  &&
           a.bleedRight == b.bleedRight;
}
bool RegionShadowEqual(const RegionShadow& a, const RegionShadow& b) {
    return a.explicitConfig == b.explicitConfig && a.enabled == b.enabled &&
           a.side  == b.side  && a.width == b.width && a.alpha == b.alpha;
}
bool TransitionBlendEqual(const TransitionBlend& a, const TransitionBlend& b) {
    return a.explicitConfig == b.explicitConfig && a.enabled == b.enabled &&
           a.bleedLeft  == b.bleedLeft  && a.bleedRight == b.bleedRight &&
           a.width      == b.width      && a.opacity    == b.opacity   &&
           ColorSpecEqual(a.gradient, b.gradient);
}
template<class Map, class Eq>
bool OrderedMapEqual(const Map& a, const Map& b, Eq eq) {
    if (a.size() != b.size()) return false;
    auto ia = a.begin(), ib = b.begin();
    for (; ia != a.end(); ++ia, ++ib) {
        if (ia->first != ib->first) return false;
        if (!eq(ia->second, ib->second)) return false;
    }
    return true;
}
bool EffectsConfigEqual(const EffectsConfig& a, const EffectsConfig& b) {
    if (!BadgeTextShadowEqual(a.badgeTextShadow, b.badgeTextShadow))                          return false;
    if (!OrderedMapEqual(a.regionBackgrounds, b.regionBackgrounds, RegionBackgroundEqual))    return false;
    if (!OrderedMapEqual(a.regionOverlays,    b.regionOverlays,    RegionOverlayEqual))       return false;
    if (!OrderedMapEqual(a.regionShadows,     b.regionShadows,     RegionShadowEqual))        return false;
    if (!OrderedMapEqual(a.transitions,       b.transitions,       TransitionBlendEqual))     return false;
    return true;
}

}  // close anon ns so EmitColorSpecValue has external linkage matching the header

// ColorSpec → string form ParseColorSpec round-trips. Solid emits hex (#RRGGBBAA when alpha
// < 1, else #RRGGBB). Gradient emits "linear(angle,#stop1 pct%,...)" matching the parser's
// accepted form. promoted out of the anonymous namespace; declared in config_parse.h for
// markup_serialize.cpp to consume.
std::wstring EmitColorSpecValue(const ColorSpec& cs) {
    auto hex = [](const D2D1_COLOR_F& c) -> std::wstring {
        const int r = (int)(c.r * 255.0f + 0.5f);
        const int g = (int)(c.g * 255.0f + 0.5f);
        const int b = (int)(c.b * 255.0f + 0.5f);
        const int a = (int)(c.a * 255.0f + 0.5f);
        wchar_t buf[16];
        if (a >= 255) swprintf_s(buf, L"#%02X%02X%02X",   r, g, b);
        else          swprintf_s(buf, L"#%02X%02X%02X%02X", r, g, b, a);
        return buf;
    };
    if (!cs.isGradient) return hex(cs.solid);
    std::wstring out = L"linear(";
    out += EmitNumberF(cs.gradAngle);
    for (const auto& s : cs.gradStops) {
        out += L",";
        out += hex(s.color);
        // Position as percentage with one decimal max — matches typical authoring.
        const float pct = s.position * 100.0f;
        wchar_t buf[32]; swprintf_s(buf, L" %g%%", pct);
        out += buf;
    }
    out += L")";
    return out;
}

namespace {  // reopen anon ns

// ── Serializers ────────────────────────────────────────────────────────────
// All emit at a caller-supplied base indent so the override block nests
// cleanly inside settings.json's profile_overrides level. The block itself
// is at 4-space depth inside settings.json (the "Name": { ... } entry under
// "profile_overrides"); contents of the block use 6-space indent.

const wchar_t* ZoneModeStr(ZoneMode m) {
    return m == ZoneMode::Static ? L"static" : L"ticker";
}
const wchar_t* RenderModeStr(RenderMode m) {
    return m == RenderMode::Seamless ? L"seamless" : L"bounded";
}
const wchar_t* AlignStr(TextAlign a) {
    return a == TextAlign::Center ? L"center" :
           a == TextAlign::Right  ? L"right"  : L"left";
}
const wchar_t* LayoutAlignStr(LayoutAlign a) {
    return a == LayoutAlign::Center ? L"center" :
           a == LayoutAlign::End    ? L"end"    : L"start";
}
// Flex-cell enum→string emitters. MainAxisJustify::Inherit and the other sentinel defaults
// are never serialized (SerializeZone skips them via the compare-to-default guard), so
// these only need to name the concrete values.
static const wchar_t* MainAxisJustifyStr(MainAxisJustify j) {
    switch (j) {
        case MainAxisJustify::Center:       return L"center";
        case MainAxisJustify::End:          return L"end";
        case MainAxisJustify::SpaceBetween: return L"space-between";
        case MainAxisJustify::SpaceEvenly:  return L"space-evenly";
        case MainAxisJustify::Start:        return L"start";
        default:                            return L"start";  // Inherit (never emitted)
    }
}
static const wchar_t* CrossAxisAlignStr(CrossAxisAlign a) {
    switch (a) {
        case CrossAxisAlign::Top:      return L"top";
        case CrossAxisAlign::Bottom:   return L"bottom";
        case CrossAxisAlign::Baseline: return L"baseline";
        default:                       return L"center";
    }
}
static const wchar_t* OverflowModeStr(OverflowMode m) {
    switch (m) {
        case OverflowMode::Shrink: return L"shrink";
        case OverflowMode::Wrap:   return L"wrap";
        case OverflowMode::Scroll: return L"scroll";
        default:                   return L"clip";
    }
}
const wchar_t* LayoutTypeJStr(LayoutType t) {
    return t == LayoutType::Row      ? L"row"      :
           t == LayoutType::Column ? L"column" :
           t == LayoutType::Grid   ? L"grid"   : L"none";
}

// Emit a single ZoneConfig as a single-line object. Fields are emitted in a fixed order
// whenever they differ from ZoneConfig{} struct defaults so the round-trip parse → re-emit
// is byte-stable. role + id are always emitted because they're the zone's identity (every
// zone needs them at minimum).
//
// optional canonical pointer. When BOTH current AND canonical have
// _hasAuthoredCoords==false, x/y/width/height are compile-derived (not authored) and MUST
// NOT be serialized — emitting them would freeze the current window's compile-output
// coordinates as a saved override, locking the layout at the active window width on next
// startup. When either side claims manual geometry, emission proceeds normally. Same
// predicate as ZoneConfigEqual; same rationale (see that function's comment block).
// Canonical==nullptr keeps legacy emission behavior for code paths that don't have a
// canonical reference (none today; defensive for future use). FontWeightStr is declared in
// config_parse.h and defined at file scope below — visible here via the header.

std::wstring SerializeZone(const ZoneConfig& z, const ZoneConfig* canonical) {
    const ZoneConfig def;
    std::wstring out = L"{ ";
    bool first = true;
    auto sep = [&]() { if (!first) out += L", "; first = false; };

    sep(); out += L"\"role\": " + EmitJStr(z.role);
    sep(); out += L"\"id\": "   + EmitJStr(z.id);

    const bool suppressGeom =
        canonical &&
        !z._hasAuthoredCoords &&
        !canonical->_hasAuthoredCoords;
    if (!suppressGeom) {
        if (z.x      != def.x)      { sep(); out += L"\"x\": "      + EmitNumberF(z.x); }
        if (z.y      != def.y)      { sep(); out += L"\"y\": "      + EmitNumberF(z.y); }
        if (z.width  != def.width)  { sep(); out += L"\"width\": "  + EmitNumberF(z.width); }
        if (z.height != def.height) { sep(); out += L"\"height\": " + EmitNumberF(z.height); }
    }

    if (z.mode != def.mode) {
        sep(); out += L"\"layout_mode\": ";
        out += EmitJStr(ZoneModeStr(z.mode));
    }
    if (z.scrollSpeed != def.scrollSpeed) {
        sep(); out += L"\"scroll_speed\": " + EmitNumberF(z.scrollSpeed);
    }
    if (z.fontSize != def.fontSize) {
        sep(); out += L"\"font_size\": " + EmitNumberF(z.fontSize);
    }
    if (!z.fontFamily.empty()) {
        sep(); out += L"\"font_family\": " + EmitJStr(z.fontFamily);
    }
    // font_weight / font_style — emit only when overridden. Defaults (fontWeight=0,
    // fontItalic=0) mean inherit and serialize to nothing, so existing profiles without
    // these fields round-trip byte-identical.
    if (z.fontWeight != (DWRITE_FONT_WEIGHT)0) {
        sep(); out += L"\"font_weight\": " + EmitJStr(FontWeightStr(z.fontWeight));
    }
    if (z.fontItalic != 0) {
        const wchar_t* s = (z.fontItalic == 2) ? L"italic" : L"normal";
        sep(); out += L"\"font_style\": " + EmitJStr(s);
    }
    if (!z.syncGroup.empty()) {
        sep(); out += L"\"sync_group\": " + EmitJStr(z.syncGroup);
    }
    if (z.renderMode != def.renderMode || z.edges.any() || z.edges.fadeWidth > 0.0f) {
        sep(); out += L"\"render\": { ";
        bool rfirst = true;
        auto rsep = [&]() { if (!rfirst) out += L", "; rfirst = false; };
        if (z.renderMode != def.renderMode) {
            rsep(); out += L"\"mode\": " + EmitJStr(RenderModeStr(z.renderMode));
        }
        if (z.edges.any()) {
            rsep(); out += L"\"edges\": [";
            bool efirst = true;
            auto eemit = [&](const wchar_t* n) {
                if (!efirst) out += L", ";
                efirst = false;
                out += EmitJStr(n);
            };
            if (z.edges.left)   eemit(L"left");
            if (z.edges.right)  eemit(L"right");
            if (z.edges.top)    eemit(L"top");
            if (z.edges.bottom) eemit(L"bottom");
            out += L"]";
        }
        if (z.edges.fadeLeft || z.edges.fadeRight) {
            rsep(); out += L"\"fade_edges\": [";
            bool ffirst = true;
            auto femit = [&](const wchar_t* n) {
                if (!ffirst) out += L", ";
                ffirst = false;
                out += EmitJStr(n);
            };
            if (z.edges.fadeLeft)  femit(L"left");
            if (z.edges.fadeRight) femit(L"right");
            out += L"]";
        }
        if (z.edges.fadeWidth > 0.0f) {
            rsep(); out += L"\"fade_width\": " + EmitNumberF(z.edges.fadeWidth);
        }
        out += L" }";
    }
    if (z.hAlign != def.hAlign) {
        sep(); out += L"\"align\": " + EmitJStr(AlignStr(z.hAlign));
    }
    // Flex-cell controls. Emit only when overridden — the sentinel defaults (Inherit /
    // Center / 0 / Clip) reproduce legacy behavior and emit nothing, so profiles authored
    // before this field set round-trip unchanged.
    if (z.mainAxisJustify != def.mainAxisJustify) {
        sep(); out += L"\"justify\": " + EmitJStr(MainAxisJustifyStr(z.mainAxisJustify));
    }
    if (z.crossAxisAlign != def.crossAxisAlign) {
        sep(); out += L"\"v_align\": " + EmitJStr(CrossAxisAlignStr(z.crossAxisAlign));
    }
    if (z.itemGap != def.itemGap) {
        sep(); out += L"\"item_gap\": " + EmitNumberF(z.itemGap);
    }
    if (z.overflowMode != def.overflowMode) {
        sep(); out += L"\"overflow\": " + EmitJStr(OverflowModeStr(z.overflowMode));
    }

    out += L" }";
    return out;
}

// canonical zones threaded so each emitted zone can be paired with its canonical
// counterpart for the layout-managed geometry suppression check (see SerializeZone).
// Pairing is by index — same model as ZonesEqual at line 1857. When sizes differ (override
// replaced the whole vector with a different count), each zone is emitted without a
// canonical pair (suppressGeom=false → legacy emission).
std::wstring SerializeZones(const std::vector<ZoneConfig>& zs,
                            const std::vector<ZoneConfig>& canonical,
                            const std::wstring& indent) {
    std::wstring out = L"[\n";
    const bool sameSize = (zs.size() == canonical.size());
    for (size_t i = 0; i < zs.size(); ++i) {
        const ZoneConfig* can = sameSize ? &canonical[i] : nullptr;
        out += indent + L"  " + SerializeZone(zs[i], can);
        if (i + 1 < zs.size()) out += L",";
        out += L"\n";
    }
    out += indent + L"]";
    return out;
}

// LayoutChild + ProfileLayout — recursive. Each container's contents indent
// by 2 spaces beyond its parent.
std::wstring SerializeProfileLayoutInner(const ProfileLayout& pl, const std::wstring& indent);

// SerializeLayoutChild now takes parentType so it can emit role-aware keys (row →
// row_width/row_height; column → column_height/column_width; grid → cell_width/cell_height;
// absolute → width/height/x/y unchanged). Internal storage stays main/cross-axis; the
// emit-time mapping mirrors the parse-time mapping.
std::wstring SerializeLayoutChild(const LayoutChild& ch,
                                  LayoutType         parentType,
                                  const std::wstring& indent) {
    const LayoutChild def;
    std::wstring out = L"{\n";
    const std::wstring& I = indent;
    bool first = true;
    auto sep = [&]() { if (!first) out += L",\n"; first = false; };

    if (!ch.zoneId.empty()) {
        sep(); out += I + L"  \"zone\": " + EmitJStr(ch.zoneId);
    }
    if (ch.nested) {
        sep(); out += I + L"  \"layout\": " + SerializeProfileLayoutInner(*ch.nested, I + L"  ");
    }

    // Role-aware key emission, mirroring the parse-time role-strict map.
    if (parentType == LayoutType::Row) {
        if (ch.hasSize)   { sep(); out += I + L"  \"row_width\": "  + EmitNumberF(ch.size);   }
        if (ch.hasFlex)   { sep(); out += I + L"  \"flex\": "       + EmitNumberF(ch.flex);   }
        if (ch.hasHeight) { sep(); out += I + L"  \"row_height\": " + EmitNumberF(ch.height); }
    }
    else if (parentType == LayoutType::Column) {
        if (ch.hasSize)  { sep(); out += I + L"  \"column_height\": " + EmitNumberF(ch.size);  }
        if (ch.hasFlex)  { sep(); out += I + L"  \"flex\": "          + EmitNumberF(ch.flex);  }
        if (ch.hasWidth) { sep(); out += I + L"  \"column_width\": "  + EmitNumberF(ch.width); }
    }
    else if (parentType == LayoutType::Grid) {
        if (ch.hasWidth)  { sep(); out += I + L"  \"cell_width\": "  + EmitNumberF(ch.width);  }
        if (ch.hasHeight) { sep(); out += I + L"  \"cell_height\": " + EmitNumberF(ch.height); }
        if (ch.colSpan != def.colSpan) { sep(); out += I + L"  \"colSpan\": " + EmitNumberI(ch.colSpan); }
        if (ch.rowSpan != def.rowSpan) { sep(); out += I + L"  \"rowSpan\": " + EmitNumberI(ch.rowSpan); }
        if (ch.hasCol) { sep(); out += I + L"  \"col\": " + EmitNumberI(ch.col); }
        if (ch.hasRow) { sep(); out += I + L"  \"row\": " + EmitNumberI(ch.row); }
    }
    // B: absolute branch retired.

    // align — common across all shapes.
    if (ch.align != def.align) {
        sep(); out += I + L"  \"align\": " + EmitJStr(LayoutAlignStr(ch.align));
    }
    out += L"\n" + I + L"}";
    return out;
}

std::wstring SerializeProfileLayoutInner(const ProfileLayout& pl, const std::wstring& indent) {
    const ProfileLayout def;
    std::wstring out = L"{\n";
    const std::wstring& I = indent;

    out += I + L"  \"type\": " + EmitJStr(LayoutTypeJStr(pl.type));

    // Emit shorthand "gap" when rowGap==columnGap; emit separate keys when they differ.
    // Preserves byte-identical round-trip for legacy single-gap profiles (which all have
    // implicit rowGap==columnGap after the parser shim) AND emits the new shape only when
    // the data genuinely requires it.
    if (pl.rowGap == pl.columnGap) {
        if (pl.rowGap != def.rowGap) {
            out += L",\n" + I + L"  \"gap\": " + EmitNumberI(pl.rowGap);
        }
    } else {
        out += L",\n" + I + L"  \"rowGap\": "    + EmitNumberI(pl.rowGap);
        out += L",\n" + I + L"  \"columnGap\": " + EmitNumberI(pl.columnGap);
    }
    // Padding: emit as object form whenever any side is non-zero. Always
    // emit per-side keys (the validator accepts both compact and per-side;
    // per-side is unambiguous).
    if (pl.padLeft  != def.padLeft  || pl.padRight != def.padRight ||
        pl.padTop   != def.padTop   || pl.padBottom != def.padBottom) {
        out += L",\n" + I + L"  \"padding\": { "
             + L"\"left\": "   + EmitNumberI(pl.padLeft)   + L", "
             + L"\"right\": "  + EmitNumberI(pl.padRight)  + L", "
             + L"\"top\": "    + EmitNumberI(pl.padTop)    + L", "
             + L"\"bottom\": " + EmitNumberI(pl.padBottom)
             + L" }";
    }
    if (pl.type == LayoutType::Grid) {
        out += L",\n" + I + L"  \"columns\": " + EmitNumberI(pl.columns);
        out += L",\n" + I + L"  \"rows\": "    + EmitNumberI(pl.rows);
    }

    out += L",\n" + I + L"  \"children\": [";
    if (pl.children.empty()) {
        out += L"]";
    } else {
        out += L"\n";
        for (size_t i = 0; i < pl.children.size(); ++i) {
            out += I + L"    " + SerializeLayoutChild(pl.children[i], pl.type, I + L"    ");
            if (i + 1 < pl.children.size()) out += L",";
            out += L"\n";
        }
        out += I + L"  ]";
    }
    out += L"\n" + I + L"}";
    return out;
}

std::wstring SerializeChromeRegion(const ChromeRegion& r, const std::wstring& indent) {
    const ChromeRegion def;
    std::wstring out = L"{ ";
    bool first = true;
    auto sep = [&]() { if (!first) out += L", "; first = false; };

    if (r.hasRect) {
        sep(); out += L"\"x\": "      + EmitNumberF(r.x);
        sep(); out += L"\"y\": "      + EmitNumberF(r.y);
        sep(); out += L"\"width\": "  + EmitNumberF(r.width);
        sep(); out += L"\"height\": " + EmitNumberF(r.height);
    }
    if (r.visible != def.visible) {
        sep(); out += L"\"visible\": " + EmitBool(r.visible);
    }
    if (r.hasBackground) {
        sep(); out += L"\"background\": " + EmitJStr(EmitColorSpecValue(r.background));
    }
    if (r.dropShadow_explicit) {
        sep(); out += L"\"drop_shadow\": { \"width\": " + EmitNumberF(r.dropShadow_width)
             + L", \"alpha\": " + EmitNumberF(r.dropShadow_alpha) + L" }";
    }
    if (r.clockFade_explicit) {
        sep(); out += L"\"fade\": { \"width\": " + EmitNumberF(r.clockFade_width) + L" }";
    }
    out += L" }";
    (void)indent;
    return out;
}

std::wstring SerializeChromeConfig(const ChromeConfig& c, const std::wstring& indent) {
    std::wstring out = L"{\n";
    out += indent + L"  \"brand\": " + SerializeChromeRegion(c.brand, indent + L"  ");
    out += L",\n";
    out += indent + L"  \"clock\": " + SerializeChromeRegion(c.clock, indent + L"  ");
    out += L"\n" + indent + L"}";
    return out;
}

// ── per-profile section serializers ───────────────────────────
// Field names mirror the per-profile file schema (LoadTypography / LoadEffectsConfig /
// LoadAnimationConfig zones / brand_chrome / clock_chrome reads in LoadProfileFromFile) so
// SerializeProfileToFile round-trips through the same parser paths. Each emits a full
// section (no partial-field merge).

}  // close anon ns for FontWeightStr / FontStyleStr external-linkage promotion

// promoted out of the anonymous namespace; declared in config_parse.h so
// markup_serialize.cpp consumes them.
const wchar_t* FontWeightStr(DWRITE_FONT_WEIGHT w) {
    switch (w) {
        case DWRITE_FONT_WEIGHT_THIN:       return L"thin";
        case DWRITE_FONT_WEIGHT_LIGHT:      return L"light";
        case DWRITE_FONT_WEIGHT_REGULAR:    return L"regular";
        case DWRITE_FONT_WEIGHT_MEDIUM:     return L"medium";
        case DWRITE_FONT_WEIGHT_SEMI_BOLD:  return L"semibold";
        case DWRITE_FONT_WEIGHT_BOLD:       return L"bold";
        case DWRITE_FONT_WEIGHT_EXTRA_BOLD: return L"extrabold";
        case DWRITE_FONT_WEIGHT_BLACK:      return L"black";
        default:                            return L"regular";
    }
}
const wchar_t* FontStyleStr(DWRITE_FONT_STYLE s) {
    switch (s) {
        case DWRITE_FONT_STYLE_ITALIC:  return L"italic";
        case DWRITE_FONT_STYLE_OBLIQUE: return L"oblique";
        default:                        return L"normal";
    }
}

namespace {  // reopen anon ns for ShadowSideStr et al.

const wchar_t* ShadowSideStr(ShadowSide s) {
    return s == ShadowSide::Left ? L"left" : L"right";
}

std::wstring SerializeFontRole(const FontRole& r) {
    std::wstring out = L"{ ";
    out += L"\"size\": "    + EmitNumberF(r.size);
    out += L", \"weight\": " + EmitJStr(FontWeightStr(r.weight));
    out += L", \"style\": "  + EmitJStr(FontStyleStr(r.style));
    out += L" }";
    return out;
}
std::wstring SerializeTypography(const Typography& t, const std::wstring& indent) {
    std::wstring out = L"{\n";
    const std::wstring& I = indent;
    out += I + L"  \"family\": " + EmitJStr(t.family) + L",\n";
    out += I + L"  \"roles\": {\n";
    out += I + L"    \"brand\":    " + SerializeFontRole(t.brand)    + L",\n";
    out += I + L"    \"badge\":    " + SerializeFontRole(t.badge)    + L",\n";
    out += I + L"    \"clock\":    " + SerializeFontRole(t.clock)    + L",\n";
    out += I + L"    \"carousel\": " + SerializeFontRole(t.carousel) + L"\n";
    out += I + L"  }\n";
    out += I + L"}";
    return out;
}

std::wstring SerializeAnimationOverrideMap(
    const std::map<std::wstring, AnimationOverride>& m,
    const std::wstring& indent)
{
    if (m.empty()) return L"{}";
    std::wstring out = L"{\n";
    const std::wstring& I = indent;
    bool first = true;
    for (const auto& [role, ov] : m) {
        if (!first) out += L",\n";
        first = false;
        out += I + L"  " + EmitJStr(role) + L": { ";
        bool ofirst = true;
        auto osep = [&]() { if (!ofirst) out += L", "; ofirst = false; };
        if (ov.scrollSpeed >= 0.0f) { osep(); out += L"\"scroll_speed\": " + EmitNumberF(ov.scrollSpeed); }
        if (ov.scrollDelay >= 0.0f) { osep(); out += L"\"scroll_delay\": " + EmitNumberF(ov.scrollDelay); }
        if (ov.hold        >= 0.0f) { osep(); out += L"\"hold\": "         + EmitNumberF(ov.hold); }
        if (ov.transition  >= 0.0f) { osep(); out += L"\"transition\": "   + EmitNumberF(ov.transition); }
        out += L" }";
    }
    out += L"\n" + I + L"}";
    return out;
}

std::wstring SerializeBrandImage(const BrandImage& b) {
    std::wstring out = L"{ ";
    bool first = true;
    auto sep = [&]() { if (!first) out += L", "; first = false; };
    if (!b.path.empty())  { sep(); out += L"\"path\": "      + EmitJStr(b.path); }
    if (b.width > 0.0f)   { sep(); out += L"\"width\": "     + EmitNumberF(b.width); }
    sep(); out += L"\"alignment\": " + EmitJStr(AlignStr(b.alignment));
    out += L" }";
    return out;
}
std::wstring SerializeBrandChromeDetails(const BrandChromeDetails& b, const std::wstring& indent) {
    std::wstring out = L"{\n";
    const std::wstring& I = indent;
    out += I + L"  \"image\":        " + SerializeBrandImage(b.image) + L",\n";
    out += I + L"  \"padding\":      { \"left\": "  + EmitNumberF(b.padding.left)
         + L", \"right\": " + EmitNumberF(b.padding.right) + L" },\n";
    out += I + L"  \"alignment\":    " + EmitJStr(AlignStr(b.alignment)) + L",\n";
    out += I + L"  \"shadow_width\": " + EmitNumberF(b.shadowWidth) + L"\n";
    out += I + L"}";
    return out;
}
std::wstring SerializeClockChromeDetails(const ClockChromeDetails& c, const std::wstring& indent) {
    std::wstring out = L"{\n";
    const std::wstring& I = indent;
    out += I + L"  \"padding\":    { \"left\": "  + EmitNumberF(c.padding.left)
         + L", \"right\": " + EmitNumberF(c.padding.right) + L" },\n";
    out += I + L"  \"alignment\":  " + EmitJStr(AlignStr(c.alignment)) + L",\n";
    out += I + L"  \"fade_width\": " + EmitNumberF(c.fadeWidth) + L"\n";
    out += I + L"}";
    return out;
}

std::wstring SerializeBadgeTextShadow(const BadgeTextShadow& b) {
    std::wstring out = L"{ ";
    out += L"\"offset\": { \"x\": " + EmitNumberF(b.offset.x)
         + L", \"y\": " + EmitNumberF(b.offset.y) + L" }";
    out += L", \"blur\": "    + EmitNumberI(b.blur);
    out += L", \"opacity\": " + EmitNumberF(b.opacity);
    out += L" }";
    return out;
}
std::wstring SerializeRegionBackground(const RegionBackground& r) {
    std::wstring out = L"{ ";
    out += L"\"enabled\": "  + EmitBool(r.enabled);
    out += L", \"gradient\": " + EmitJStr(EmitColorSpecValue(r.gradient));
    out += L" }";
    return out;
}
std::wstring SerializeRegionOverlay(const RegionOverlay& r) {
    std::wstring out = L"{ ";
    out += L"\"enabled\": "    + EmitBool(r.enabled);
    out += L", \"gradient\": " + EmitJStr(EmitColorSpecValue(r.gradient));
    out += L", \"opacity\": "  + EmitNumberF(r.opacity);
    if (r.bleedLeft  != 0.0f) out += L", \"bleed_left\": "  + EmitNumberF(r.bleedLeft);
    if (r.bleedRight != 0.0f) out += L", \"bleed_right\": " + EmitNumberF(r.bleedRight);
    out += L" }";
    return out;
}
std::wstring SerializeRegionShadow(const RegionShadow& r) {
    std::wstring out = L"{ ";
    out += L"\"enabled\": "  + EmitBool(r.enabled);
    out += L", \"side\": "   + EmitJStr(ShadowSideStr(r.side));
    out += L", \"width\": "  + EmitNumberF(r.width);
    out += L", \"alpha\": "  + EmitNumberF(r.alpha);
    out += L" }";
    return out;
}
std::wstring SerializeTransitionBlend(const TransitionBlend& t) {
    std::wstring out = L"{ ";
    out += L"\"enabled\": " + EmitBool(t.enabled);
    out += L", \"width\": " + EmitNumberF(t.width);
    if (t.bleedLeft  != -1.0f) out += L", \"bleed_left\": "  + EmitNumberF(t.bleedLeft);
    if (t.bleedRight != -1.0f) out += L", \"bleed_right\": " + EmitNumberF(t.bleedRight);
    out += L", \"opacity\": "  + EmitNumberF(t.opacity);
    out += L", \"gradient\": " + EmitJStr(EmitColorSpecValue(t.gradient));
    out += L" }";
    return out;
}
std::wstring SerializeEffectsConfig(const EffectsConfig& e, const std::wstring& indent) {
    std::wstring out = L"{\n";
    const std::wstring& I = indent;
    out += I + L"  \"badge_text_shadow\": " + SerializeBadgeTextShadow(e.badgeTextShadow);

    // regions: zip the three explicit-config maps (background/overlay/shadow)
    // by id. std::map's key order is deterministic, so re-emission is
    // byte-stable. A region id appears iff at least one of its three sub-blocks
    // is explicitConfig — otherwise the parser would never have created the
    // entry, and serializing it back would create a phantom region in the
    // override block.
    std::map<std::wstring, char> regionKeys;
    for (const auto& kv : e.regionBackgrounds) if (kv.second.explicitConfig) regionKeys[kv.first] = 1;
    for (const auto& kv : e.regionOverlays)    if (kv.second.explicitConfig) regionKeys[kv.first] = 1;
    for (const auto& kv : e.regionShadows)     if (kv.second.explicitConfig) regionKeys[kv.first] = 1;
    if (!regionKeys.empty()) {
        out += L",\n" + I + L"  \"regions\": {\n";
        bool firstReg = true;
        for (const auto& [id, _] : regionKeys) {
            if (!firstReg) out += L",\n";
            firstReg = false;
            out += I + L"    " + EmitJStr(id) + L": {";
            bool sfirst = true;
            auto bgIt = e.regionBackgrounds.find(id);
            if (bgIt != e.regionBackgrounds.end() && bgIt->second.explicitConfig) {
                if (!sfirst) out += L",";
                sfirst = false;
                out += L"\n" + I + L"      \"background\": " + SerializeRegionBackground(bgIt->second);
            }
            auto ovIt = e.regionOverlays.find(id);
            if (ovIt != e.regionOverlays.end() && ovIt->second.explicitConfig) {
                if (!sfirst) out += L",";
                sfirst = false;
                out += L"\n" + I + L"      \"overlay\": " + SerializeRegionOverlay(ovIt->second);
            }
            auto shIt = e.regionShadows.find(id);
            if (shIt != e.regionShadows.end() && shIt->second.explicitConfig) {
                if (!sfirst) out += L",";
                sfirst = false;
                out += L"\n" + I + L"      \"shadow\": " + SerializeRegionShadow(shIt->second);
            }
            out += L"\n" + I + L"    }";
        }
        out += L"\n" + I + L"  }";
    }

    // transitions: similar but single-shape per id.
    bool anyTrans = false;
    for (const auto& kv : e.transitions) if (kv.second.explicitConfig) { anyTrans = true; break; }
    if (anyTrans) {
        out += L",\n" + I + L"  \"transitions\": {\n";
        bool firstTr = true;
        for (const auto& [id, tb] : e.transitions) {
            if (!tb.explicitConfig) continue;
            if (!firstTr) out += L",\n";
            firstTr = false;
            out += I + L"    " + EmitJStr(id) + L": " + SerializeTransitionBlend(tb);
        }
        out += L"\n" + I + L"  }";
    }
    out += L"\n" + I + L"}";
    return out;
}

}  // anonymous namespace

// ─── Resolved-profile dump ─────────────────────────────────────
// GLAZELINE_PROFILE_DUMP_LOG. Was the byte-identical-dump anchor redesign arc (override
// retirement → naming migration → file split → cleanup). Distinct from DumpAllProfilesToDir
// in two ways:
// (a) comprehensive — every field of every per-profile section is emitted
// ; (b) sidecar semantics, no early-exit — runs alongside normal startup. Retained as a
// runtime diagnostic for verifying parse → serialize round-trips when authoring profile
// files by hand.
//
// Located here (after the anonymous namespace closes) so the namespace's serializer helpers
// (ZoneModeStr / RenderModeStr / AlignStr / FontWeightStr / EmitColorSpecValue /
// ShadowSideStr / LayoutAlignStr / LayoutTypeJStr / FontStyleStr) are visible without
// forward-decls that would collide with the namespace's internal definitions.

static const wchar_t* PD_BoolStr(bool b) { return b ? L"true" : L"false"; }

static void PD_EmitColorSpecLine(std::wostringstream& os, const std::wstring& key,
                                 const ColorSpec& cs) {
    os << key << L" = " << EmitColorSpecValue(cs) << L"\n";
}

static void PD_DumpLayoutSubtree(std::wostringstream& os, const std::wstring& prefix,
                                 const ProfileLayout& pl)
{
    os << prefix << L".type = "         << LayoutTypeJStr(pl.type)        << L"\n";
    // shorthand "gap" line when rowGap==columnGap; separate lines when they differ.
    // Byte-identical preservation for legacy single-gap profiles in dump fixtures.
    if (pl.rowGap == pl.columnGap) {
        os << prefix << L".gap = "          << pl.rowGap                       << L"\n";
    } else {
        os << prefix << L".rowGap = "       << pl.rowGap                       << L"\n";
        os << prefix << L".columnGap = "    << pl.columnGap                    << L"\n";
    }
    os << prefix << L".columns = "      << pl.columns                      << L"\n";
    os << prefix << L".rows = "         << pl.rows                         << L"\n";
    os << prefix << L".pad_left = "     << pl.padLeft                      << L"\n";
    os << prefix << L".pad_right = "    << pl.padRight                     << L"\n";
    os << prefix << L".pad_top = "      << pl.padTop                       << L"\n";
    os << prefix << L".pad_bottom = "   << pl.padBottom                    << L"\n";
    os << prefix << L".validate_ok = "  << PD_BoolStr(pl.validateOk)       << L"\n";
    os << prefix << L".had_block = "    << PD_BoolStr(pl.hadBlock)         << L"\n";
    os << prefix << L".errors.count = " << pl.errors.size()                << L"\n";
    for (size_t i = 0; i < pl.errors.size(); ++i) {
        os << prefix << L".errors[" << i << L"] = " << pl.errors[i] << L"\n";
    }
    os << prefix << L".warnings.count = " << pl.warnings.size() << L"\n";
    for (size_t i = 0; i < pl.warnings.size(); ++i) {
        os << prefix << L".warnings[" << i << L"] = " << pl.warnings[i] << L"\n";
    }
    os << prefix << L".children.count = " << pl.children.size() << L"\n";
    for (size_t i = 0; i < pl.children.size(); ++i) {
        const LayoutChild& c = pl.children[i];
        wchar_t idxBuf[16]; swprintf_s(idxBuf, L"[%zu]", i);
        const std::wstring cp = prefix + L".children" + idxBuf;
        os << cp << L".zone = "       << c.zoneId                          << L"\n";
        os << cp << L".size = "       << FmtFloat3(c.size)                 << L"\n";
        os << cp << L".has_size = "   << PD_BoolStr(c.hasSize)             << L"\n";
        os << cp << L".flex = "       << FmtFloat3(c.flex)                 << L"\n";
        os << cp << L".has_flex = "   << PD_BoolStr(c.hasFlex)             << L"\n";
        os << cp << L".width = "      << FmtFloat3(c.width)                << L"\n";
        os << cp << L".has_width = "  << PD_BoolStr(c.hasWidth)            << L"\n";
        os << cp << L".height = "     << FmtFloat3(c.height)               << L"\n";
        os << cp << L".has_height = " << PD_BoolStr(c.hasHeight)           << L"\n";
        os << cp << L".col = "        << c.col                             << L"\n";
        os << cp << L".has_col = "    << PD_BoolStr(c.hasCol)              << L"\n";
        os << cp << L".row = "        << c.row                             << L"\n";
        os << cp << L".has_row = "    << PD_BoolStr(c.hasRow)              << L"\n";
        os << cp << L".col_span = "   << c.colSpan                         << L"\n";
        os << cp << L".row_span = "   << c.rowSpan                         << L"\n";
        os << cp << L".align = "      << LayoutAlignStr(c.align)           << L"\n";
        if (c.nested) {
            os << cp << L".nested = present\n";
            PD_DumpLayoutSubtree(os, cp + L".nested", *c.nested);
        } else {
            os << cp << L".nested = null\n";
        }
    }
}

static void PD_DumpResolvedProfile(std::wostringstream& os, DisplayProfile& p,
                                   float winW, float winH)
{
    os << L"# glazeline profile dump v1\n";
    os << L"# winW=" << FmtFloat3(winW) << L" winH=" << FmtFloat3(winH) << L"\n";
    os << L"name = " << p.name << L"\n";
    os << L"container_width = "  << FmtFloat3(p.containerWidth)  << L"\n";
    os << L"container_height = " << FmtFloat3(p.containerHeight) << L"\n";
    os << L"brand_width = "   << FmtFloat3(p.brandWidth)   << L"\n";
    os << L"clock_width = "   << FmtFloat3(p.clockWidth)   << L"\n";

    // Typography (per-profile post-30.8).
    os << L"typography.family = " << p.typography.family << L"\n";
    auto emitRole = [&](const wchar_t* k, const FontRole& r) {
        os << L"typography." << k << L".size = "   << FmtFloat3(r.size)        << L"\n";
        os << L"typography." << k << L".weight = " << FontWeightStr(r.weight)  << L"\n";
        os << L"typography." << k << L".style = "  << FontStyleStr(r.style)    << L"\n";
    };
    emitRole(L"brand",    p.typography.brand);
    emitRole(L"badge",    p.typography.badge);
    emitRole(L"clock",    p.typography.clock);
    emitRole(L"carousel", p.typography.carousel);

    // Brand chrome details (per-profile).
    os << L"brand_chrome.alignment = "      << AlignStr(p.brandChrome.alignment)       << L"\n";
    os << L"brand_chrome.padding.left = "   << FmtFloat3(p.brandChrome.padding.left)   << L"\n";
    os << L"brand_chrome.padding.right = "  << FmtFloat3(p.brandChrome.padding.right)  << L"\n";
    os << L"brand_chrome.shadow_width = "   << FmtFloat3(p.brandChrome.shadowWidth)    << L"\n";
    os << L"brand_chrome.image.path = "     << p.brandChrome.image.path                << L"\n";
    os << L"brand_chrome.image.width = "    << FmtFloat3(p.brandChrome.image.width)    << L"\n";
    os << L"brand_chrome.image.alignment = "<< AlignStr(p.brandChrome.image.alignment) << L"\n";

    // Clock chrome details (per-profile).
    os << L"clock_chrome.alignment = "      << AlignStr(p.clockChrome.alignment)       << L"\n";
    os << L"clock_chrome.padding.left = "   << FmtFloat3(p.clockChrome.padding.left)   << L"\n";
    os << L"clock_chrome.padding.right = "  << FmtFloat3(p.clockChrome.padding.right)  << L"\n";
    os << L"clock_chrome.fade_width = "     << FmtFloat3(p.clockChrome.fadeWidth)      << L"\n";

    // Declarative chrome regions.
    os << L"chrome.present = " << PD_BoolStr(p.chrome.present) << L"\n";
    if (p.chrome.present) {
        auto emitRegion = [&](const wchar_t* k, const ChromeRegion& r) {
            os << L"chrome." << k << L".has_rect = " << PD_BoolStr(r.hasRect) << L"\n";
            os << L"chrome." << k << L".rect = "
               << FmtFloat3(r.x) << L"," << FmtFloat3(r.y) << L","
               << FmtFloat3(r.width) << L"," << FmtFloat3(r.height) << L"\n";
            os << L"chrome." << k << L".visible = "       << PD_BoolStr(r.visible)       << L"\n";
            os << L"chrome." << k << L".has_background = "<< PD_BoolStr(r.hasBackground) << L"\n";
            if (r.hasBackground) PD_EmitColorSpecLine(os, std::wstring(L"chrome.") + k + L".background", r.background);
            os << L"chrome." << k << L".drop_shadow_explicit = " << PD_BoolStr(r.dropShadow_explicit) << L"\n";
            os << L"chrome." << k << L".drop_shadow_width = "    << FmtFloat3(r.dropShadow_width)     << L"\n";
            os << L"chrome." << k << L".drop_shadow_alpha = "    << FmtFloat3(r.dropShadow_alpha)     << L"\n";
            os << L"chrome." << k << L".clock_fade_explicit = "  << PD_BoolStr(r.clockFade_explicit)  << L"\n";
            os << L"chrome." << k << L".clock_fade_width = "     << FmtFloat3(r.clockFade_width)      << L"\n";
        };
        emitRegion(L"brand", p.chrome.brand);
        emitRegion(L"clock", p.chrome.clock);
    }

    // Zones — sorted by id (matches DumpProfileToStream convention; render
    // order is separately captured via debug_rects below).
    std::vector<const ZoneConfig*> zsorted; zsorted.reserve(p.zones.size());
    for (const auto& z : p.zones) zsorted.push_back(&z);
    std::sort(zsorted.begin(), zsorted.end(),
              [](const ZoneConfig* a, const ZoneConfig* b) { return a->id < b->id; });
    os << L"zones.count = " << zsorted.size() << L"\n";
    for (const auto* z : zsorted) {
        const std::wstring k = L"zone[" + z->id + L"]";
        os << k << L".role = "         << z->role                       << L"\n";
        os << k << L".mode = "         << ZoneModeStr(z->mode)          << L"\n";
        os << k << L".render_mode = "  << RenderModeStr(z->renderMode)  << L"\n";
        os << k << L".edges.left = "        << PD_BoolStr(z->edges.left)       << L"\n";
        os << k << L".edges.right = "       << PD_BoolStr(z->edges.right)      << L"\n";
        os << k << L".edges.top = "         << PD_BoolStr(z->edges.top)        << L"\n";
        os << k << L".edges.bottom = "      << PD_BoolStr(z->edges.bottom)     << L"\n";
        os << k << L".edges.fade_left = "   << PD_BoolStr(z->edges.fadeLeft)   << L"\n";
        os << k << L".edges.fade_right = "  << PD_BoolStr(z->edges.fadeRight)  << L"\n";
        os << k << L".edges.fade_width = "  << FmtFloat3(z->edges.fadeWidth)   << L"\n";
        os << k << L".scroll_speed = " << FmtFloat3(z->scrollSpeed)     << L"\n";
        os << k << L".font_size = "    << FmtFloat3(z->fontSize)        << L"\n";
        // Emit ONLY when authored — keeps existing-content dumps byte-identical (zones
        // without a per-zone family produce no .font_family line at all, matching
        // pre-Slice-1 baselines).
        if (!z->fontFamily.empty()) {
            os << k << L".font_family = " << z->fontFamily             << L"\n";
        }
        os << k << L".h_align = "      << AlignStr(z->hAlign)           << L"\n";
        os << k << L".sync_group = "   << z->syncGroup                  << L"\n";
        os << k << L".x = "            << FmtFloat3(z->x)               << L"\n";
        os << k << L".y = "            << FmtFloat3(z->y)               << L"\n";
        os << k << L".width = "        << FmtFloat3(z->width)           << L"\n";
        os << k << L".height = "       << FmtFloat3(z->height)          << L"\n";
        os << k << L".has_authored_coords = " << PD_BoolStr(z->_hasAuthoredCoords) << L"\n";
    }

    // Authored layout tree (recursive).
    PD_DumpLayoutSubtree(os, L"layout", p.layout);

    // Compile the layout so debug_rects reflect this dump's winW×winH.
    // Same call DumpProfileToStream uses (Valid-only); failed/manual leave
    // debugRects in whatever state the prior runtime compile left them.
    if (ClassifyLayout(p.layout) == LayoutStatus::Valid) {
        LayoutCompile::CompileProfileLayout(p, winW, winH, p.debugRects);
    }
    os << L"debug_rects.count = " << p.debugRects.size() << L"\n";
    for (size_t i = 0; i < p.debugRects.size(); ++i) {
        const auto& d = p.debugRects[i];
        wchar_t ib[16]; swprintf_s(ib, L"debug[%zu]", i);
        const std::wstring k = ib;
        os << k << L".is_container = " << PD_BoolStr(d.isContainer)     << L"\n";
        os << k << L".type = "         << LayoutTypeJStr(d.type)        << L"\n";
        os << k << L".depth = "        << d.depth                       << L"\n";
        os << k << L".parent = "       << d.parentIdx                   << L"\n";
        os << k << L".zone = "         << d.zoneId                      << L"\n";
        os << k << L".outer = "
           << FmtFloat3(d.outerX) << L"," << FmtFloat3(d.outerY) << L","
           << FmtFloat3(d.outerW) << L"," << FmtFloat3(d.outerH) << L"\n";
        os << k << L".inner = "
           << FmtFloat3(d.innerX) << L"," << FmtFloat3(d.innerY) << L","
           << FmtFloat3(d.innerW) << L"," << FmtFloat3(d.innerH) << L"\n";
        os << k << L".columns = " << d.columns << L"\n";
        os << k << L".rows = "    << d.rows    << L"\n";
        // shorthand "gap" when equal; separate lines otherwise.
        if (d.rowGap == d.columnGap) {
            os << k << L".gap = "     << d.rowGap     << L"\n";
        } else {
            os << k << L".rowGap = "    << d.rowGap    << L"\n";
            os << k << L".columnGap = " << d.columnGap << L"\n";
        }
        os << k << L".grid_col = " << d.gridCol << L"\n";
        os << k << L".grid_row = " << d.gridRow << L"\n";
        os << k << L".col_span = " << d.colSpan << L"\n";
        os << k << L".row_span = " << d.rowSpan << L"\n";
    }

    // Effects (per-profile; held via unique_ptr).
    if (!p.effects) {
        os << L"effects.present = false\n";
    } else {
        os << L"effects.present = true\n";
        const EffectsConfig& fx = *p.effects;
        os << L"effects.badge_text_shadow.offset_x = " << FmtFloat3(fx.badgeTextShadow.offset.x) << L"\n";
        os << L"effects.badge_text_shadow.offset_y = " << FmtFloat3(fx.badgeTextShadow.offset.y) << L"\n";
        os << L"effects.badge_text_shadow.blur = "     << fx.badgeTextShadow.blur                << L"\n";
        os << L"effects.badge_text_shadow.opacity = "  << FmtFloat3(fx.badgeTextShadow.opacity)  << L"\n";

        os << L"effects.region_backgrounds.count = " << fx.regionBackgrounds.size() << L"\n";
        for (const auto& [name, rb] : fx.regionBackgrounds) {
            const std::wstring k = L"effects.region_background[" + name + L"]";
            os << k << L".explicit = " << PD_BoolStr(rb.explicitConfig) << L"\n";
            os << k << L".enabled = "  << PD_BoolStr(rb.enabled)        << L"\n";
            PD_EmitColorSpecLine(os, k + L".gradient", rb.gradient);
        }
        os << L"effects.region_overlays.count = " << fx.regionOverlays.size() << L"\n";
        for (const auto& [name, ro] : fx.regionOverlays) {
            const std::wstring k = L"effects.region_overlay[" + name + L"]";
            os << k << L".explicit = "    << PD_BoolStr(ro.explicitConfig) << L"\n";
            os << k << L".enabled = "     << PD_BoolStr(ro.enabled)        << L"\n";
            PD_EmitColorSpecLine(os, k + L".gradient", ro.gradient);
            os << k << L".opacity = "     << FmtFloat3(ro.opacity)      << L"\n";
            os << k << L".bleed_left = "  << FmtFloat3(ro.bleedLeft)    << L"\n";
            os << k << L".bleed_right = " << FmtFloat3(ro.bleedRight)   << L"\n";
        }
        os << L"effects.region_shadows.count = " << fx.regionShadows.size() << L"\n";
        for (const auto& [name, rs] : fx.regionShadows) {
            const std::wstring k = L"effects.region_shadow[" + name + L"]";
            os << k << L".explicit = " << PD_BoolStr(rs.explicitConfig) << L"\n";
            os << k << L".enabled = "  << PD_BoolStr(rs.enabled)        << L"\n";
            os << k << L".side = "     << ShadowSideStr(rs.side)        << L"\n";
            os << k << L".width = "    << FmtFloat3(rs.width)           << L"\n";
            os << k << L".alpha = "    << FmtFloat3(rs.alpha)           << L"\n";
        }
        os << L"effects.transitions.count = " << fx.transitions.size() << L"\n";
        for (const auto& [name, tb] : fx.transitions) {
            const std::wstring k = L"effects.transition[" + name + L"]";
            os << k << L".explicit = "    << PD_BoolStr(tb.explicitConfig) << L"\n";
            os << k << L".enabled = "     << PD_BoolStr(tb.enabled)        << L"\n";
            os << k << L".bleed_left = "  << FmtFloat3(tb.bleedLeft)       << L"\n";
            os << k << L".bleed_right = " << FmtFloat3(tb.bleedRight)      << L"\n";
            os << k << L".width = "       << FmtFloat3(tb.width)           << L"\n";
            os << k << L".opacity = "     << FmtFloat3(tb.opacity)         << L"\n";
            PD_EmitColorSpecLine(os, k + L".gradient", tb.gradient);
        }
    }

    // Animation overrides (per-role map; held via unique_ptr).
    if (!p.animationOverrides) {
        os << L"animation_overrides.count = 0\n";
    } else {
        os << L"animation_overrides.count = " << p.animationOverrides->size() << L"\n";
        for (const auto& [role, ov] : *p.animationOverrides) {
            const std::wstring k = L"animation_override[" + role + L"]";
            os << k << L".scroll_speed = " << FmtFloat3(ov.scrollSpeed) << L"\n";
            os << k << L".scroll_delay = " << FmtFloat3(ov.scrollDelay) << L"\n";
            os << k << L".hold = "         << FmtFloat3(ov.hold)        << L"\n";
            os << k << L".transition = "   << FmtFloat3(ov.transition)  << L"\n";
        }
    }
}

bool DumpAllResolvedProfilesToDir(const std::wstring& dir, float winW, float winH)
{
    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS) {
            wchar_t buf[512];
            _snwprintf_s(buf, _TRUNCATE, L"[glazeline] profile-dump: cannot create directory '%ls' (err=%lu)\n",
                       dir.c_str(), e);
            OutputDebugStringW(buf);
            return false;
        }
    }

    bool allOk = true;
    for (auto& p : g_cfg.profiles) {
        std::wostringstream os;
        PD_DumpResolvedProfile(os, p, winW, winH);

        std::wstring fname = SanitizeProfileNameForFile(p.name) + L".txt";
        std::wstring full  = dir;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full.push_back(L'\\');
        full += fname;

        std::wstring text = os.str();
        int blen = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(),
                                       nullptr, 0, nullptr, nullptr);
        std::string bytes((size_t)blen, '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(),
                            blen ? &bytes[0] : nullptr, blen, nullptr, nullptr);

        std::ofstream f(full, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) {
            wchar_t buf[512];
            _snwprintf_s(buf, _TRUNCATE, L"[glazeline] profile-dump: cannot open '%ls' for write\n", full.c_str());
            OutputDebugStringW(buf);
            allOk = false;
            continue;
        }
        f.write(bytes.data(), (std::streamsize)bytes.size());
    }

    wchar_t status[256];
    _snwprintf_s(status, _TRUNCATE,
        L"[glazeline] profile-dump: %zu profiles → '%ls' (winW=%.0f winH=%.0f)\n",
        g_cfg.profiles.size(), dir.c_str(), winW, winH);
    OutputDebugStringW(status);
    return allOk;
}

bool ProfilesSectionsAllEqual(const DisplayProfile& a, const DisplayProfile& b) {
    if (a.containerWidth  != b.containerWidth)  return false;
    if (a.containerHeight != b.containerHeight) return false;
    if (a.brandWidth   != b.brandWidth)   return false;
    if (a.clockWidth   != b.clockWidth)   return false;
    if (!ZonesEqual(a.zones, b.zones))    return false;
    if (!ProfileLayoutEqual(a.layout, b.layout)) return false;
    if (!ChromeConfigEqual(a.chrome, b.chrome))  return false;

    // per-profile typography / effects / animation overrides / brand+clock chrome.
    // unique_ptr-held sections (effects, animationOverrides) compare both presence and
    // contents. Bootstrap-copied state is non-null on both sides in practice; the nullptr
    // branches stay defensive.
    if (!TypographyEqual(a.typography, b.typography)) return false;
    {
        const EffectsConfig* ea = a.effects.get();
        const EffectsConfig* eb = b.effects.get();
        if ((ea == nullptr) != (eb == nullptr)) return false;
        if (ea && eb && !EffectsConfigEqual(*ea, *eb)) return false;
    }
    {
        const auto* ma = a.animationOverrides.get();
        const auto* mb = b.animationOverrides.get();
        if ((ma == nullptr) != (mb == nullptr)) return false;
        if (ma && mb && !AnimationOverrideMapEqual(*ma, *mb)) return false;
    }
    if (!BrandChromeDetailsEqual(a.brandChrome, b.brandChrome)) return false;
    if (!ClockChromeDetailsEqual(a.clockChrome, b.clockChrome)) return false;
    return true;
}

// ─── file-split: slug + per-profile file loader/writer ──────────
//
// Filename derivation rule (cached + confirmed):
//   1. lowercase
//   2. whitespace → '-'
//   3. strip non-[a-z0-9-]
//   4. collapse multi '-' to single
//   5. trim leading/trailing '-'
// Empty result returned as empty wstring — caller decides interactive-reject vs
// migration-disambiguate policy.

void StripUtf8Bom(std::string& bytes) {
    if (bytes.compare(0, 3, "\xEF\xBB\xBF") == 0) bytes.erase(0, 3);
}

std::wstring DeriveProfileSlug(const std::wstring& name) {
    std::wstring s;
    s.reserve(name.size());
    bool prevWasHyphen = false;
    auto pushHyphen = [&]() {
        if (!s.empty() && !prevWasHyphen) { s.push_back(L'-'); prevWasHyphen = true; }
    };
    for (wchar_t c : name) {
        wchar_t lc = c;
        if (c >= L'A' && c <= L'Z') lc = (wchar_t)(c - L'A' + L'a');
        const bool isAlnum = (lc >= L'a' && lc <= L'z') || (lc >= L'0' && lc <= L'9');
        const bool isWs    = (c == L' ' || c == L'\t' || c == L'\n' || c == L'\r');
        if (isAlnum)       { s.push_back(lc); prevWasHyphen = false; }
        else if (lc == L'-' || isWs) pushHyphen();
        // else: strip (everything not in [a-z0-9-])
    }
    // Trim trailing hyphen.
    while (!s.empty() && s.back() == L'-') s.pop_back();
    return s;
}

// Per-profile full-document serializer. Reuses the section emit primitives
// (SerializeZones/SerializeProfileLayoutInner/SerializeChromeConfig/...) at
// 0-space outer base so the file's root is `{` with 2-space field indent.
std::wstring SerializeProfileToFile(const DisplayProfile& current)
{
    const std::wstring inner = L"  ";  // 2-space inner indent
    std::wstring out;
    out += L"{\n";
    out += L"  \"name\": "             + EmitJStr(current.name) + L",\n";
    out += L"  \"container_width\": "  + EmitNumberF(current.containerWidth)  + L",\n";
    out += L"  \"container_height\": " + EmitNumberF(current.containerHeight) + L",\n";
    out += L"  \"brand\": { \"width\": " + EmitNumberF(current.brandWidth) + L" },\n";
    out += L"  \"clock\": { \"width\": " + EmitNumberF(current.clockWidth) + L" },\n";
    out += L"  \"zones\": "  + SerializeZones(current.zones, current.zones, inner) + L",\n";
    // Absent stays absent, and a block that didn't parse goes back as written.
    if (!current.layout.failedSource.empty()) {
        out += L"  \"profile_layout\": " + current.layout.failedSource + L",\n";
    } else if (current.layout.hadBlock) {
        out += L"  \"profile_layout\": " +
               SerializeProfileLayoutInner(current.layout, inner) + L",\n";
    }
    if (current.chrome.present) {
        out += L"  \"chrome\": " + SerializeChromeConfig(current.chrome, inner) + L",\n";
    }
    out += L"  \"typography\": " + SerializeTypography(current.typography, inner) + L",\n";
    {
        EffectsConfig defaultFx;
        const EffectsConfig& fx = current.effects ? *current.effects : defaultFx;
        out += L"  \"effects\": " + SerializeEffectsConfig(fx, inner) + L",\n";
    }
    {
        std::map<std::wstring, AnimationOverride> defaultM;
        const auto& m = current.animationOverrides ? *current.animationOverrides : defaultM;
        out += L"  \"animation_overrides\": " + SerializeAnimationOverrideMap(m, inner) + L",\n";
    }
    out += L"  \"brand_chrome\": " + SerializeBrandChromeDetails(current.brandChrome, inner) + L",\n";
    out += L"  \"clock_chrome\": " + SerializeClockChromeDetails(current.clockChrome, inner) + L"\n";
    out += L"}\n";
    return out;
}

// Atomic per-profile writer: write to <path>.tmp, then MoveFileEx replace.
// Standard tmp-then-rename atomicity; rename is atomic on NTFS same-volume.
bool WriteProfileFile(const wchar_t* path, const std::wstring& content) {
    if (!path || !*path) return false;
    std::wstring tmpPath = std::wstring(path) + L".tmp";

    // Convert wide content → UTF-8 bytes.
    int blen = WideCharToMultiByte(CP_UTF8, 0, content.c_str(), (int)content.size(),
                                   nullptr, 0, nullptr, nullptr);
    std::string bytes((size_t)blen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, content.c_str(), (int)content.size(),
                        blen ? &bytes[0] : nullptr, blen, nullptr, nullptr);

    // Write tmp.
    {
        std::ofstream f(tmpPath.c_str(), std::ios::binary | std::ios::trunc);
        if (!f.is_open()) {
            wchar_t buf[512];
            _snwprintf_s(buf, _TRUNCATE, L"[glazeline] WriteProfileFile: cannot open '%ls' (errno=%d)\n",
                       tmpPath.c_str(), errno);
            OutputDebugStringW(buf);
            return false;
        }
        // Writes are buffered: a full disk only shows up at flush or close.
        f.write(bytes.data(), (std::streamsize)bytes.size());
        f.close();
        if (f.fail()) {
            DeleteFileW(tmpPath.c_str());
            wchar_t buf[512];
            _snwprintf_s(buf, _TRUNCATE, L"[glazeline] WriteProfileFile: write failed for '%ls'\n",
                       tmpPath.c_str());
            OutputDebugStringW(buf);
            return false;
        }
    }
    // Atomic rename. MOVEFILE_REPLACE_EXISTING replaces atomically on NTFS.
    if (!MoveFileExW(tmpPath.c_str(), path,
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        wchar_t buf[512];
        _snwprintf_s(buf, _TRUNCATE, L"[glazeline] WriteProfileFile: rename '%ls' → '%ls' failed (err=%lu)\n",
                   tmpPath.c_str(), path, GetLastError());
        OutputDebugStringW(buf);
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

// ─── Per-profile file loaders ──────────────────────────────────────────────
// LoadProfileFromFile parses a single JSON document (post-32.5 shape: each profile is
// self-contained, no canonical-vs-override split). Reuses every existing parse primitive
// (ParseZoneOverrides, ParseProfileLayout, ParseChromeConfig, LoadTypography,
// LoadEffectsConfig, brand/clock chrome reads). Returns true on a parseable file with
// non-empty name; false otherwise.
bool LoadProfileFromFile(const wchar_t* path, DisplayProfile& out)
{
    if (!path || !*path) return false;
    std::ifstream file(path);
    if (!file.is_open()) {
        wchar_t buf[512];
        _snwprintf_s(buf, _TRUNCATE, L"[glazeline] LoadProfileFromFile: cannot open '%ls'\n", path);
        OutputDebugStringW(buf);
        return false;
    }
    std::string raw((std::istreambuf_iterator<char>(file)),
                     std::istreambuf_iterator<char>());
    StripUtf8Bom(raw);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return false;
    std::wstring src((size_t)wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, &src[0], wlen);

    out.name = JGetVal(src, L"name");
    out.sourcePath = path;
    JLoadF(src, L"container_width",  out.containerWidth);
    JLoadF(src, L"container_height", out.containerHeight);
    JLoadF(JGetVal(src, L"brand"), L"width", out.brandWidth);
    JLoadF(JGetVal(src, L"clock"), L"width", out.clockWidth);

    out.zones  = ParseZoneOverrides(JGetVal(src, L"zones"));
    out.layout = ParseProfileLayout(JGetVal(src, L"profile_layout"),
                                     out.zones, out.name);
    ParseChromeConfig(JGetVal(src, L"chrome"), out.chrome);

    // Per-profile sections (post-30.8). Each parses unconditionally — the file should be
    // self-contained per the 32.5 settled model. Absent sections leave struct defaults
    // intact (matches the FontRole / etc. defaults declared in scene_types.h).
    auto typoBlk = JGetVal(src, L"typography");
    if (!typoBlk.empty()) LoadTypography(typoBlk, out.typography);

    auto fxBlk = JGetVal(src, L"effects");
    if (!fxBlk.empty()) {
        out.effects = std::make_unique<EffectsConfig>();
        LoadEffectsConfig(fxBlk, *out.effects);
    }

    auto animOvBlk = JGetVal(src, L"animation_overrides");
    if (!animOvBlk.empty()) {
        out.animationOverrides =
            std::make_unique<std::map<std::wstring, AnimationOverride>>();
        for (const auto& kv : JObjectEntries(animOvBlk)) {
            AnimationOverride& ov = (*out.animationOverrides)[kv.first];
            JLoadF(kv.second, L"scroll_speed", ov.scrollSpeed);
            JLoadF(kv.second, L"scroll_delay", ov.scrollDelay);
            JLoadF(kv.second, L"hold",         ov.hold);
            JLoadF(kv.second, L"transition",   ov.transition);
        }
    }

    auto bcBlk = JGetVal(src, L"brand_chrome");
    if (!bcBlk.empty()) {
        LoadPaddingLR    (JGetVal(bcBlk, L"padding"),   out.brandChrome.padding);
        LoadAlignmentField(bcBlk, L"alignment", out.brandChrome.alignment);
        JLoadF(bcBlk, L"shadow_width", out.brandChrome.shadowWidth);
        auto imgBlk = JGetVal(bcBlk, L"image");
        if (!imgBlk.empty()) {
            JLoadS(imgBlk, L"path",  out.brandChrome.image.path);
            JLoadF(imgBlk, L"width", out.brandChrome.image.width);
            LoadAlignmentField(imgBlk, L"alignment", out.brandChrome.image.alignment);
        }
    }
    auto ccBlk = JGetVal(src, L"clock_chrome");
    if (!ccBlk.empty()) {
        LoadPaddingLR     (JGetVal(ccBlk, L"padding"),   out.clockChrome.padding);
        LoadAlignmentField(ccBlk, L"alignment", out.clockChrome.alignment);
        JLoadF(ccBlk, L"fade_width", out.clockChrome.fadeWidth);
    }

    return !out.name.empty();
}

// Scan `dir` for *.json (excluding _template.json), parse each, append to
// cfg.profiles[]. Returns true if every file parsed without error. Profile-
// name uniqueness validated post-scan: duplicates by `name` field logged
// and the later-loaded skipped.
bool LoadProfilesFromDirectory(const wchar_t* dir, AppConfig& cfg)
{
    if (!dir || !*dir) return false;
    std::wstring pattern = std::wstring(dir);
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/')
        pattern.push_back(L'\\');
    pattern += L"*.json";

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        // No files (or directory missing). Caller decides whether that's
        // a hard error or an empty-profile-state fallback.
        return true;
    }

    // Sort filenames for deterministic load order (then byte-identical dump regardless of
    // filesystem iteration order).
    std::vector<std::wstring> files;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        if (name == L"_template.json") continue;
        files.push_back(std::move(name));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(files.begin(), files.end());

    bool allOk = true;
    std::wstring dirPrefix = std::wstring(dir);
    if (!dirPrefix.empty() && dirPrefix.back() != L'\\' && dirPrefix.back() != L'/')
        dirPrefix.push_back(L'\\');

    for (const auto& fname : files) {
        std::wstring full = dirPrefix + fname;
        DisplayProfile p;
        if (!LoadProfileFromFile(full.c_str(), p)) {
            wchar_t buf[512];
            _snwprintf_s(buf, _TRUNCATE,
                L"[glazeline] LoadProfilesFromDirectory: failed to parse '%ls'\n",
                full.c_str());
            OutputDebugStringW(buf);
            allOk = false;
            continue;
        }
        // Uniqueness by `name` field — log + skip duplicates.
        bool dup = false;
        for (const auto& existing : cfg.profiles) {
            if (existing.name == p.name) {
                wchar_t buf[512];
                _snwprintf_s(buf, _TRUNCATE,
                    L"[glazeline] LoadProfilesFromDirectory: duplicate name "
                    L"'%ls' (file '%ls' skipped; first-loaded wins)\n",
                    p.name.c_str(), fname.c_str());
                OutputDebugStringW(buf);
                dup = true;
                break;
            }
        }
        if (dup) { allOk = false; continue; }
        cfg.profiles.push_back(std::move(p));
    }
    return allOk;
}

// Parse `_template.json` into the cfg.typography / animation / effects /
// layout.brand / layout.clock fields. These remain the bootstrap source
// for NEW profiles created via the editor (the editor copies these values
// into the new profile's per-profile file). Existing profiles are self-
// contained in their files — the template doesn't affect them at load.
bool LoadProfileTemplate(const wchar_t* path, AppConfig& cfg)
{
    if (!path || !*path) return false;
    std::ifstream file(path);
    if (!file.is_open()) {
        wchar_t buf[256];
        _snwprintf_s(buf, _TRUNCATE, L"[glazeline] LoadProfileTemplate: cannot open '%ls' "
                        L"(falling back to struct defaults)\n", path);
        OutputDebugStringW(buf);
        return false;
    }
    std::string raw((std::istreambuf_iterator<char>(file)),
                     std::istreambuf_iterator<char>());
    StripUtf8Bom(raw);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return false;
    std::wstring src((size_t)wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, &src[0], wlen);

    // Brand/clock cosmetic detail keys live in the cfg.layout.brand/.clock structs (same
    // shape as the pre-32.5 new_profile_template block).
    {
        auto brandBlk       = JGetVal(src, L"brand");
        auto brandChromeBlk = JGetVal(src, L"brand_chrome");
        JLoadF(brandBlk, L"width", cfg.layout.brand.width);
        LoadPaddingLR    (JGetVal(brandChromeBlk, L"padding"),   cfg.layout.brand.padding);
        LoadAlignmentField(brandChromeBlk, L"alignment", cfg.layout.brand.alignment);
        JLoadF(brandChromeBlk, L"shadow_width", cfg.layout.brand.shadowWidth);
        auto imgBlk = JGetVal(brandChromeBlk, L"image");
        if (!imgBlk.empty()) {
            JLoadS(imgBlk, L"path",  cfg.layout.brand.image.path);
            JLoadF(imgBlk, L"width", cfg.layout.brand.image.width);
            LoadAlignmentField(imgBlk, L"alignment", cfg.layout.brand.image.alignment);
        }
    }
    {
        auto clockBlk       = JGetVal(src, L"clock");
        auto clockChromeBlk = JGetVal(src, L"clock_chrome");
        JLoadF(clockBlk, L"width", cfg.layout.clock.width);
        LoadPaddingLR     (JGetVal(clockChromeBlk, L"padding"),   cfg.layout.clock.padding);
        LoadAlignmentField(clockChromeBlk, L"alignment", cfg.layout.clock.alignment);
        JLoadF(clockChromeBlk, L"fade_width", cfg.layout.clock.fadeWidth);
    }
    LoadTypography     (JGetVal(src, L"typography"), cfg.typography);
    LoadAnimationConfig(JGetVal(src, L"animation"),  cfg.animation);
    LoadEffectsConfig  (JGetVal(src, L"effects"),    cfg.effects);
    return true;
}

// ─── Color loader ─────────────────────────────────────────────────────────────
// Parses assets/colors.json. Top-level sections:
//   "brand"   → background, color
//   "clock"   → background, color
//   "column"  → background, color
//   "shadow"  → background (gradient; opacity multiplier lives in config.json)
//   "badges"  → named badge palette entries (each: background, color)
// Any color value accepts "#RRGGBB"/"#RRGGBBAA" or "linear(angle,stop,...)".
std::map<std::wstring, BadgeStyle> LoadColors(const wchar_t* path)
{
    // Default background: the original hardcoded vertical gradient
    const std::vector<D2D1_GRADIENT_STOP> kBgStops = {
        {0.0000f, {0.161f, 0.161f, 0.161f, 1.0f}}, // #292929
        {0.1442f, {0.161f, 0.161f, 0.161f, 1.0f}}, // #292929
        {0.3510f, {0.027f, 0.027f, 0.027f, 1.0f}}, // #070707
        {0.7981f, {0.098f, 0.098f, 0.098f, 1.0f}}, // #191919
        {1.0000f, {0.000f, 0.000f, 0.000f, 1.0f}}, // #000000
    };
    g_colBg      = ColorSpec{{0.161f, 0.161f, 0.161f, 1.0f}, kBgStops, 180.0f, true};
    g_clockBg    = g_colBg;
    g_brandBg    = ColorSpec{{0.800f, 0.000f, 0.000f, 1.0f}, {}, 90.0f, false};
    g_brandText  = ColorSpec{COL_WHITE, {}, 90.0f, false};
    g_clockText  = ColorSpec{COL_WHITE, {}, 90.0f, false};
    g_colText    = ColorSpec{COL_WHITE, {}, 90.0f, false};

    std::map<std::wstring, BadgeStyle> result;
    std::ifstream file(path);
    if (!file.is_open()) return result;

    std::string raw((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    StripUtf8Bom(raw);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return result;
    std::wstring src(wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), -1, &src[0], wlen);

    // Brand section
    std::wstring brandBlk = JGetVal(src, L"brand");
    if (!brandBlk.empty()) {
        std::wstring bg = JGetVal(brandBlk, L"background");
        std::wstring tx = JGetVal(brandBlk, L"color");
        if (!bg.empty()) g_brandBg   = ParseColorSpec(bg);
        if (!tx.empty()) g_brandText = ParseColorSpec(tx);
    }

    // Clock section
    std::wstring clockBlk = JGetVal(src, L"clock");
    if (!clockBlk.empty()) {
        std::wstring bg = JGetVal(clockBlk, L"background");
        std::wstring tx = JGetVal(clockBlk, L"color");
        if (!bg.empty()) g_clockBg   = ParseColorSpec(bg);
        if (!tx.empty()) g_clockText = ParseColorSpec(tx);
    }

    // Column section
    std::wstring colBlk = JGetVal(src, L"column");
    if (!colBlk.empty()) {
        std::wstring bg = JGetVal(colBlk, L"background");
        std::wstring tx = JGetVal(colBlk, L"color");
        if (!bg.empty()) g_colBg   = ParseColorSpec(bg);
        if (!tx.empty()) g_colText = ParseColorSpec(tx);
    }

    // Badges section
    std::wstring badgesBlk = JGetVal(src, L"badges");
    for (auto& [name, blk] : JObjectEntries(badgesBlk)) {
        BadgeStyle style;
        std::wstring bg = JGetVal(blk, L"background");
        std::wstring tc = JGetVal(blk, L"color");
        if (!bg.empty()) style.bg = ParseColorSpec(bg);
        if (!tc.empty()) style.color = ParseHexColor(tc);
        result[name] = style;
    }

    // Text-color palette: named hex entries that text elements can reference by name via
    // their "color" field, e.g. "color": "success" instead of "color": "#22C55E". Inline
    // hex still works — the parser tries named-lookup only when the string doesn't start
    // with '#'. Solid only by design (gradient text remains a global concern).
    g_textColors.clear();
    std::wstring textColorsBlk = JGetVal(src, L"text_colors");
    for (auto& [name, val] : JObjectEntries(textColorsBlk)) {
        if (!val.empty() && val[0] == L'#')
            g_textColors[name] = ParseHexColor(val);
    }
    return result;
}
