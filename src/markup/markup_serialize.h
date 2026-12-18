// ────────────────────────────────────────────────────────────────────────────
// Glazeline — content serializer + round-trip equality cluster.
//
// Sibling to markup_compile; the parser's inverse. Owns:
//
//   • SerializeZones        — Zone tree → .gzl markup wstring.
//   • ZonesContentEqual     — deep structural equality (G1 round-trip gate).
//   • ExtractHeaderText     — pre-parse byte capture of the top-of-file comment block
//     (parser drops comments via MSkipWSAndComments; serializer needs this side-channel to
//     preserve them across saves).
//
// Q8.4 resolution: EQUIVALENT preservation, not STRICT. The gates carry the correctness
// load:
//   • G1 round-trip equivalence: parse(serialize(parse(file))) ≡ parse(file).
//   • G2 idempotence: serialize(parse(serialize(parse(file)))) == serialize(parse(file))
//     byte-for-byte.
//
// Acknowledged data losses on first save through the editor:
//   • Inline <!-- … --> comments (parser drops them; deferred symmetry).
//   • Palette-name colors like color="gold" normalize to hex on emit (deferred symmetry:
//     reverse-palette-lookup is option B in the audit).
//   • Whitespace normalizes to 2-space indent + CRLF.
//   • Attribute order normalizes to the parser's canonical read order.
//
// Determinism: SerializeZones is a pure function of (zones, header) modulo a single
// g_cfg.animation.breathing.* read at emit time (for the "emit effect speed only when
// non-default" optimization — config-stable within a session → idempotence holds).
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>
#include <vector>

#include "../scene_types.h"   // Zone, Element, ColorSpec, etc.

// Capture the verbatim leading byte range from src — everything from src[0]
// up to (but not including) the first non-comment, non-whitespace character
// (i.e., the first '<' that opens a real element after any leading WS and
// <!-- ... --> comments). Returns the empty string when the source starts
// directly with a structural tag. Used by the content loader to seed
// g_contentHeader for round-trip preservation across editor saves.
//
// Mirrors MSkipWSAndComments's walk but returns the position instead of
// discarding the comment bytes. Tolerates unterminated comments (returns
// the position of the unterminated '<!--' so the rest of the file still
// reaches the parser cleanly).
std::wstring ExtractHeaderText(const std::wstring& src);

// Serialize a Zone tree to .gzl markup. Output format:
//   • `header` is written verbatim at the start (top-of-file comments).
//   • Each zone emits as <zone …>…</zone> with attributes in the parser's
//     canonical read order: role (when ≠ id), id, x/y/w/h (when ≠ 0).
//   • 2-space indent per nesting level (zone:0, group:2, slide:4,
//     element:6, line-child:8).
//   • CRLF line terminators (matches content.gzl's existing convention).
//   • One blank line between zones.
//   • Per-element attributes emit only when non-sentinel — the parser's
//     "missing → default" in reverse. Sentinel-defaulted fields are omitted
//     so round-trip stays equivalent and idempotence trivially holds.
//
// Round-trip contract: see header docblock above. Pure function modulo the
// g_cfg.animation.breathing.* read for effect-default elision.
std::wstring SerializeZones(const std::vector<Zone>& zones,
                            const std::wstring& header);

// One slide on its own, exactly as SerializeZones writes it inside a zone but starting
// at column 0. For showing a slide's markup; not a file format of its own.
std::wstring SerializeSlide(const Slide& slide);

// Deep structural equality on Zone trees — the G1 gate's comparison
// function. Recursive into groups/slides/elements; bit-exact float
// comparison (memcmp on raw bytes, NOT epsilon — round-trip is "same
// authored float emits the same bytes and re-parses to the same float"
// so epsilon would mask real emit/parse bugs).
//
// Compared fields per type:
//   • Zone:          role, id, x/y/w/h, mode (renderMode/edges/scrollSpeed
//                    are profile-side, not parsed from content.gzl), groups.
//                    base{X,Y,Width,Height} derived from x/y/w/h — not
//                    compared (would be redundant).
//   • CarouselGroup: slides.
//   • Slide:         mode, elements (order-sensitive — reorder is a real edit).
//   • Element:       type, text, badgeType, tokenId, hasTextColor + textColor
//                    (bit-exact), style.bg (ColorSpec deep equal), effect,
//                    asset{Src,Width,Height,MarginL,MarginR},
//                    font{Weight,Italic,Size,Family}, children (recursive).
//   • ColorSpec:     isGradient, solid (bit-exact), gradAngle (bit-exact),
//                    gradStops vector (bit-exact position+color).
//
// Runtime-only fields (cachedWidth, boxWidth/Height, layout, assetCacheKey,
// stopIds) are NOT compared — they're per-shape-pass derivatives.
bool ZonesContentEqual(const std::vector<Zone>& a, const std::vector<Zone>& b);
