// ────────────────────────────────────────────────────────────────────────────
// Glazeline — application configuration schema.
//
// Hierarchical mirror of config.json. Every field has a sensible default so the app remains
// fully functional if the config file is missing or partial. Three responsibilities, one
// cluster:
//
//   1. Type definitions for AppConfig and every nested config struct (layout / typography /
//      animation / effects / window / profiles).
//   2. extern declaration of `g_cfg`, the singleton populated at startup by LoadAppConfig()
//      in main.cpp.
//   3. Domain boundary: this header is "what config is." It does NOT contain parser
//      functions, runtime state, or rendering primitives — those live elsewhere.
//
// Dependency direction: config is upstream of layout-runtime, render path, editor chrome,
// init, and window-handling. Every consumer that needs to read a config field includes this
// header.
//
// Storage: `AppConfig g_cfg;` is DEFINED in main.cpp (next to the LoadAppConfig() parser +
// the 30+ JSON loader helpers that populate it). Header publishes the type and the extern
// declaration; main.cpp owns the instance.
//
// The config-cluster slice that 10a pre-flagged shipped. LoadAppConfig + every JLoad* /
// Load{BrandLayout, ...} helper + the layout parser/validator + profile validation
// reporting + dump-mode writer + settings I/O + LoadColors moved to
// src/config/config_parse.{h,cpp}. This header stays types-only — types are read by many
// TUs (render-time consumers included); the parser surface is written-by-one, called by
// WinMain + InitD2D + Editor_DispatchMenuCmd + Editor_ApplyWindowSize only. Splitting along
// "what reads vs what writes" preserves the include-graph fan-out.
//
// lifted from main.cpp:
//   • PaddingLR / PointXY              (formerly :100-101)
//   • BrandImage                       (formerly :103-107)
//   • BrandLayout                      (formerly :109-116)
//   • ClockLayout                      (formerly :118-123)
//   • BadgeSpacing                     (formerly :125-129)
//   • Spacing                          (formerly :131-134)
//   • LayoutConfig                     (formerly :136-141)
//   • FontRole                         (formerly :143-147)
//   • Typography                       (formerly :149-155)
//   • ScrollAnim / CarouselAnim        (formerly :157-158)
//   • BreathingDefaults                (formerly :163)
//   • AnimationOverride                (formerly :168-173)
//   • AnimationConfig                  (formerly :175-183)
//   • BadgeTextShadow                  (formerly :188-192)
//   • TransitionBlend                  (formerly :216-224)
//   • RegionBackground                 (formerly :231-235)
//   • RegionOverlay                    (formerly :241-248)
//   • ShadowSide / RegionShadow        (formerly :254-261)
//   • EffectsConfig                    (formerly :270-276)
//   • WindowDefaults                   (formerly :278-281)
//   • WindowConfig                     (formerly :283-288)
//   • AppConfig                        (formerly :308-315)
//   • extern AppConfig g_cfg;          (declaration; definition stays in main.cpp)
//
// ItemMode (formerly :297) is per-item presentation, content-domain — moved to
// scene_types.h with the other runtime types.
// ────────────────────────────────────────────────────────────────────────────

#pragma once

#include <string>
#include <vector>
#include <map>

#include <dwrite.h>   // DWRITE_FONT_WEIGHT / DWRITE_FONT_STYLE for FontRole

#include "scene_types.h"   // TextAlign, ColorSpec, DisplayProfile, plus the
                            // per-profile-payload types (Typography, EffectsConfig,
                            // AnimationOverride, BrandImage, PaddingLR, PointXY,
                            // BadgeTextShadow, RegionBackground/Overlay/Shadow,
                            // TransitionBlend, ShadowSide, BrandChromeDetails,
                            // ClockChromeDetails) — moved here so DisplayProfile can hold
                            // them as per-profile value members.

// ─── Layout sub-tree ──────────────────────────────────────────────────────
// PaddingLR + PointXY + BrandImage relocated to scene_types.h for
// per-profile DisplayProfile.{brandChrome,clockChrome} use. Used here
// via the #include of scene_types.h above.

struct BrandLayout {
    float      width        = 160.0f;
    PaddingLR  padding      = {0.0f, 8.0f};
    float      marginRight  = 28.0f;
    TextAlign  alignment    = TextAlign::Center;
    float      shadowWidth  = 14.0f;
    BrandImage image;
};

struct ClockLayout {
    float     width      = 140.0f;
    PaddingLR padding;
    TextAlign alignment  = TextAlign::Center;
    float     fadeWidth  = 140.0f;
};

struct BadgeSpacing {
    PointXY   padding      = {9.0f, 8.0f};
    float     cornerRadius = 14.0f;
    PaddingLR gap          = {40.0f, 12.0f};
};

struct Spacing {
    BadgeSpacing badge;
    float        textGap = 40.0f;
};

struct LayoutConfig {
    // containerHeight retired — moved to RuntimeWindowConfig.height (top-level under
    // g_cfg.runtimeWindow, mirroring the new JSON shape global.runtime_window.height).
    // LayoutConfig now describes only the chrome/badge layout pieces it actually owns; the
    // runtime window's nominal height is a separate concept.
    BrandLayout brand;
    ClockLayout clock;
    Spacing     spacing;
};

// ─── Runtime window sub-tree (; .width added with per-profile
// containerWidth move) ────────────────────────────────────────────────────
// Describes the runtime display surface's default dimensions. Per-profile
// DisplayProfile.containerWidth / containerHeight override these defaults (0 = inherit).
// Width was added when per-profile containerWidth replaced the legacy global
// g_settings.window.size.width — the inherit chain now mirrors height exactly. JSON shape:
// global.runtime_window.{width,height}.
struct RuntimeWindowConfig {
    float width  = 800.0f;
    float height =  40.0f;
};

// ─── Typography sub-tree ──────────────────────────────────────────────────
// FontRole + Typography relocated to scene_types.h. Used via the #include above. AppConfig
// still holds the global Typography (template per D3).

// ─── Animation sub-tree ───────────────────────────────────────────────────
struct ScrollAnim   { float delay = 3.5f;  float speed      = 100.0f; };
struct CarouselAnim { float hold  = 20.0f; float transition = 0.45f;  };

// Per-effect defaults: any param missing from a content.json effect block falls back here.
// Adding a new effect with its own params adds a sibling struct (e.g. PulseDefaults) and a
// matching block in config.json — the runtime structure mirrors the JSON one-for-one.
struct BreathingDefaults { float speed = 1.5f; float minAlpha = 0.25f; float maxAlpha = 1.0f; };

// AnimationOverride relocated to scene_types.h so per-profile
// DisplayProfile.animationOverrides can hold a map of them. Used via the #include above.
// AnimationConfig still holds the global zones map (template per D3).

struct AnimationConfig {
    ScrollAnim                                 scroll;
    CarouselAnim                               carousel;
    BreathingDefaults                          breathing;
    std::map<std::wstring, AnimationOverride>  zones;          // keyed by role
    float                                      loopGap        = 80.0f;
    float                                      maxDeltaTime   = 0.033f;
    bool                                       uppercaseText  = true;
};

// ─── Effects sub-tree ─────────────────────────────────────────────────────
// BadgeTextShadow + TransitionBlend + RegionBackground + RegionOverlay + ShadowSide +
// RegionShadow + EffectsConfig all relocated to scene_types.h so per-profile
// DisplayProfile.effects can hold them. Used via the #include above. AppConfig still holds
// the global EffectsConfig (template per D3).

// ─── Window sub-tree ──────────────────────────────────────────────────────
struct WindowDefaults {
    bool snapEnabled = true;
    bool alwaysOnTop = false;
};

struct WindowConfig {
    int            minWidth     = 320;
    int            resizeBorder = 6;
    int            snapDistance = 20;
    WindowDefaults defaults;
};

// ─── Top-level container ──────────────────────────────────────────────────
struct AppConfig {
    LayoutConfig                layout;
    RuntimeWindowConfig         runtimeWindow;   // was layout.tickerHeight
    Typography                  typography;
    AnimationConfig             animation;
    EffectsConfig               effects;
    WindowConfig                window;
    std::vector<DisplayProfile> profiles;
};

// Defined in main.cpp; populated by LoadAppConfig at startup. External
// linkage so every config consumer (layout_runtime, render path, editor
// chrome, init, window-handling) can read the schema directly.
extern AppConfig g_cfg;

// active-profile accessors. Single source of truth for "which per-profile typography /
// effects / animation overrides / chrome details should the renderer be reading right now?"
// Falls back to the global template when no profile is active (defensive — practice has
// g_activeProfileIdx >= 0 by the time renderer reads fire). These are inline so the read
// path stays a single pointer load.
extern int g_activeProfileIdx;

inline const Typography& ActiveTypography() {
    if (g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
        return g_cfg.profiles[(size_t)g_activeProfileIdx].typography;
    return g_cfg.typography;
}

inline const EffectsConfig& ActiveEffectsConfig() {
    if (g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size() &&
        g_cfg.profiles[(size_t)g_activeProfileIdx].effects)
        return *g_cfg.profiles[(size_t)g_activeProfileIdx].effects;
    return g_cfg.effects;
}

inline const std::map<std::wstring, AnimationOverride>&
ActiveAnimationOverrides() {
    if (g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size() &&
        g_cfg.profiles[(size_t)g_activeProfileIdx].animationOverrides)
        return *g_cfg.profiles[(size_t)g_activeProfileIdx].animationOverrides;
    return g_cfg.animation.zones;
}

inline const BrandChromeDetails& ActiveBrandChrome() {
    if (g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
        return g_cfg.profiles[(size_t)g_activeProfileIdx].brandChrome;
    // Fallback: synthesize from global BrandLayout details. Only hit when
    // no profile is active (g_cfg.profiles empty); returns a thread-local
    // static populated from the global template.
    static BrandChromeDetails s_fallback;
    s_fallback.image       = g_cfg.layout.brand.image;
    s_fallback.padding     = g_cfg.layout.brand.padding;
    s_fallback.alignment   = g_cfg.layout.brand.alignment;
    s_fallback.shadowWidth = g_cfg.layout.brand.shadowWidth;
    return s_fallback;
}

inline const ClockChromeDetails& ActiveClockChrome() {
    if (g_activeProfileIdx >= 0 &&
        g_activeProfileIdx < (int)g_cfg.profiles.size())
        return g_cfg.profiles[(size_t)g_activeProfileIdx].clockChrome;
    static ClockChromeDetails s_fallback;
    s_fallback.padding   = g_cfg.layout.clock.padding;
    s_fallback.alignment = g_cfg.layout.clock.alignment;
    s_fallback.fadeWidth = g_cfg.layout.clock.fadeWidth;
    return s_fallback;
}
