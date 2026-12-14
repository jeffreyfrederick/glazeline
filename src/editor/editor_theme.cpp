// ────────────────────────────────────────────────────────────────────────────
// Glazeline — dark editor theme definition.
//
// extracted from main.cpp. The values here are byte-for-byte the ones that previously lived
// inline at file scope.
//
// dark-theme palette refresh. 25 entries + errorText re-mapped to neutral
// grayscale tokens (Tailwind neutral palette, used as ground-truth sRGB equivalents of
// OKLCH source values).
//
// per-surface-semantic discipline. Three entries from the 3h-i "kept unchanged" list —
// cleanPip / inspectorEdge / railEdge — were preserved on color-family grounds, but
// per-surface-semantic re-examination identified them as calm-state / panel-border /
// panel-border surfaces, not state-identity accents. Swapped to --muted-foreground (calm
// state) and --border (structural separators) respectively. canvasBg field added to
// override the content-domain g_bgBrush in editor mode; runtime mode is byte-identical
// (preserves user-authored bg).
//
// cyan-as-brand-accent decision REVERSED per user feedback. The six 3h-iv kept-cyan
// identity-accent entries — selection / hover / inspectorAccent / toolbarPillActiveBg /
// railBtnActiveBg / railActiveAccent — all swapped to luminance-only neutrals (--foreground
// white at varying alphas). Cyan is FULLY PURGED from editor chrome. Active-state
// distinguishability now relies on luminance/alpha/stroke/width contrast across each
// surface's multiple channels (audit §4 walked each pair; selection-handle outline got an
// in-slice dark-stroke fix at main.cpp to preserve handle edge definition against the
// now-white fill). Modal/popup panel strokes unified at file-local constexpr (1,1,1,0.40)
// per consumer site — see editor_modal.cpp + editor_popup.cpp.
//
// Token mapping (OKLCH → sRGB):
//   --background          oklch(0.145 0 0)  → #0a0a0a (neutral-950) [unused]
//   --foreground          oklch(0.985 0 0)  → #fafafa (neutral-50)
//   --card / --popover    oklch(0.205 0 0)  → #171717 (neutral-900)
//   --primary (dark inv.) oklch(0.922 0 0)  → #e5e5e5 (neutral-200) [unused]
//   --secondary/muted/accent oklch(0.269 0 0) → #262626 (neutral-800)
//   --muted-foreground    oklch(0.708 0 0)  → #a3a3a3 (neutral-400)
//   --ring                oklch(0.556 0 0)  → #737373 (neutral-500) [unused]
//   --border              oklch(1 0 0 /10%) → white @ 10%
//   --input               oklch(1 0 0 /15%) → white @ 15% [unused]
//   --destructive         oklch(0.704 0.191 22.216) → red-orange [APPROXIMATED;
//                         intentionally NOT applied — see errorPanel/errorEdge]
//
// Entries kept unchanged are domain-specific (selection cyan, snap amber, drag orange,
// gridGuide overlay, error dark-blood, etc.) — uniform mapping to a general-purpose palette
// would damage their tuned semantics.
// ────────────────────────────────────────────────────────────────────────────

#include "editor_theme.h"
#include "editor_design_system.h"   // Linear / Stop / Hex helpers for gradient tokens

const EditorTheme kEditorThemeDark = {
    /* glassPanel     */ {0.090f, 0.090f, 0.090f, 0.92f},  // card (was black-translucent)
    /* bannerPanel    */ {0.090f, 0.090f, 0.090f, 0.92f},  // card (was cool-tinted control surface)
    /* chipBg         */ {0.090f, 0.090f, 0.090f, 0.55f},  // card @ 55% (label-chip backdrop)
    /* textPrimary    */ {0.980f, 0.980f, 0.980f, 0.95f},  // foreground (drops cool blue tint)
    /* textMuted      */ {0.639f, 0.639f, 0.639f, 0.95f},  // muted-foreground (neutral-400)
    /* canvasBg       */ {0.039f, 0.039f, 0.039f, 1.00f},  // background (neutral-950) — editor-mode canvas content-area override
    /* leaf           */ {1.00f, 1.00f, 1.00f, 0.95f},     // unchanged — leaf-rect overlay outline (white guide)
    /* padFill        */ {1.00f, 0.85f, 0.20f, 0.16f},     // unchanged — semantic warm padding gutter
    /* gridGuide      */ {1.00f, 1.00f, 1.00f, 0.30f},     // unchanged — overlay-over-content (intentionally stronger than --border)
    /* selection      */ {0.980f, 0.980f, 0.980f, 1.0f},   // foreground (cyan purged; selection halo's other channels — inner ring, dark carving, brackets, pulse, width — carry the distinction)
    /* hover          */ {0.980f, 0.980f, 0.980f, 0.55f},  // foreground at 0.55 (cyan purged; hover ghost outline still perceivable on dark canvas)
    /* errorPanel     */ {0.45f, 0.05f, 0.05f, 0.92f},     // unchanged — intentional dark-blood (see header note re --destructive)
    /* errorEdge      */ {1.00f, 0.30f, 0.30f, 1.00f},     // unchanged — bright red edge (--destructive OKLCH approx not applied)
    /* errorText      */ {0.980f, 0.980f, 0.980f, 1.00f},  // foreground (was pinkish-tinted; destructive text is neutral)
    /* snapPanel      */ {0.18f, 0.12f, 0.04f, 0.85f},     // unchanged — snapshot-diff amber, no analog
    /* snapEdge       */ {1.00f, 0.75f, 0.20f, 0.95f},     // unchanged
    /* snapMoved      */ {1.00f, 0.45f, 0.30f, 0.95f},     // unchanged
    /* dragEdge       */ {1.00f, 0.65f, 0.20f, 0.95f},     // unchanged — drag-preview orange, domain-specific
    /* dragFill       */ {1.00f, 0.65f, 0.20f, 0.08f},     // unchanged
    /* dragReadoutBg  */ {0.10f, 0.06f, 0.02f, 0.85f},     // unchanged
    /* dragReadoutText*/ {1.00f, 0.85f, 0.55f, 1.00f},     // unchanged
    /* dirtyPip       */ {1.00f, 0.65f, 0.20f, 0.95f},     // unchanged — semantic warning amber
    /* cleanPip       */ {0.639f, 0.639f, 0.639f, 0.80f},  // muted-foreground (calm-state pip ≠ identity-accent)
    /* inspectorPanel    */ {0.090f, 0.090f, 0.090f, 0.92f},  // card (was cool-tinted)
    /* inspectorEdge     */ {1.00f, 1.00f, 1.00f, 0.35f},     // border (canvas perimeter — structural separator ≠ identity-accent)
    /* inspectorHeader   */ {0.639f, 0.639f, 0.639f, 0.95f},  // muted-foreground (was 0.70 cool-tint; deeper mute)
    /* inspectorKey      */ {0.639f, 0.639f, 0.639f, 0.90f},  // muted-foreground (was 0.66 cool-tint)
    /* inspectorValue    */ {0.980f, 0.980f, 0.980f, 0.98f},  // foreground (was cool-tinted)
    /* inspectorSeparator*/ {1.00f, 1.00f, 1.00f, 0.10f},     // border (was 0.06; bumped to spec)
    /* inspectorAccent   */ {0.980f, 0.980f, 0.980f, 1.00f},  // foreground (cyan purged; inspector pip / status pip / modal focus ring / popup checked-bar all auto-inherit white)
    /* popupPersistentToggleAccent */ {0.85f, 0.75f, 0.30f, 1.00f},  // unchanged — gold (vs cyan transient toggles)
    // unified floating panel edge color. Was duplicated as kModalPanelEdge /
    // kPopupPanelEdge / kPickerPanelEdge file-local constexprs in editor_modal.cpp /
    // editor_popup.cpp / editor_font_picker.cpp; consolidated here. Value preserved
    // byte-for-byte: {1,1,1,0.40} ≡ Hex(0xFFFFFF, 0.40).
    /* floatingPanelEdge          */ Solid(Hex(0xFFFFFF, 0.40f)),
    // primary / --primary-foreground canonicalized from kModalPrimaryFill/Text +
    // kStatusPrimaryFill/Text twins. Byte-identical to the four file-local sources being
    // deleted.
    /* primaryFill       */ {0.898f, 0.898f, 0.898f, 0.95f},
    /* primaryText       */ {0.090f, 0.090f, 0.090f, 1.00f},
    /* statusPanel       */ {0.090f, 0.090f, 0.090f, 0.92f},  // card
    /* statusEdge        */ {1.00f, 1.00f, 1.00f, 0.10f},     // border
    /* statusLabel       */ {0.639f, 0.639f, 0.639f, 0.85f},  // muted-foreground (drops cool tint)
    /* statusValue       */ {0.980f, 0.980f, 0.980f, 0.95f},  // foreground
    /* toolbarPanel      */ {0.090f, 0.090f, 0.090f, 0.92f},  // card
    /* toolbarBadge      */ {0.980f, 0.980f, 0.980f, 0.95f},  // foreground ("EDITOR" badge text)
    /* toolbarPillBg     */ {1.00f, 1.00f, 1.00f, 0.05f},     // unchanged — translucent over --card panel (additive vocabulary)
    /* toolbarPillHoverBg*/ {1.00f, 1.00f, 1.00f, 0.10f},     // unchanged — same translucent reasoning
    /* toolbarPillText   */ {0.639f, 0.639f, 0.639f, 0.95f},  // muted-foreground (was 0.78 cool-tint)
    /* toolbarPillActiveText*/{0.980f, 0.980f, 0.980f, 1.00f},// foreground
    // design-system migration — gradient tokens replacing the inline pill-paint literals
    // previously at editor_chrome.cpp.
    /* toolbarPillIdleGrad   */ Linear(180.0f, {
                                    Stop(0.0f, Hex(0xFFFFFF, 0.07f)),
                                    Stop(1.0f, Hex(0xFFFFFF, 0.03f))
                                }),
    /* toolbarPillHoverGrad  */ Linear(180.0f, {
                                    Stop(0.0f, Hex(0xFFFFFF, 0.13f)),
                                    Stop(1.0f, Hex(0xFFFFFF, 0.07f))
                                }),
    /* toolbarPillActiveGrad */ Linear(180.0f, {
                                    Stop(0.0f, Hex(0xFFFFFF, 0.22f)),
                                    Stop(1.0f, Hex(0xFFFFFF, 0.14f))
                                }),
    /* railPanel         */ {0.090f, 0.090f, 0.090f, 0.92f},  // card
    /* railEdge          */ {1.00f, 1.00f, 1.00f, 0.10f},     // border (rail tooltip edge — panel separator ≠ identity-accent)
    /* railBtnIdle       */ {0.639f, 0.639f, 0.639f, 0.95f},  // muted-foreground (icon SVG is white-rasterized; this is alpha tint + legacy fallback RGB)
    /* railBtnHoverBg    */ {1.00f, 1.00f, 1.00f, 0.10f},     // unchanged — translucent overlay
    /* railBtnActiveBg   */ {1.00f, 1.00f, 1.00f, 0.20f},     // white-translucent (cyan purged; active state distinguished by icon-gradient brightness + accent bar + bg fill)
    /* railBtnActiveText */ {0.980f, 0.980f, 0.980f, 1.00f},  // foreground (icon SVG white; legacy fallback RGB)
    /* railSeparator     */ {1.00f, 1.00f, 1.00f, 0.10f},     // border (was 0.06)
    /* railActiveAccent  */ {0.980f, 0.980f, 0.980f, 1.00f},  // foreground (cyan purged; 2px white vertical bar reads as clear "you are here" indicator)
    // Tab gradient — retuned from cool-tinted (0.08, 0.10, 0.13, 0.92) → (0.04, 0.06, 0.09,
    // 0.88) to neutral-gray (--secondary @ 92% → --card @ 88%).
    /* tabGradientStart  */ {0.149f, 0.149f, 0.149f, 0.92f},  // secondary / neutral-800 @ 92%
    /* tabGradientEnd    */ {0.090f, 0.090f, 0.090f, 0.88f},  // card / neutral-900 @ 88%
    /* tabNameText       */ {0.980f, 0.980f, 0.980f, 1.00f},  // foreground (was pure white)
    /* tabMetaText       */ {0.639f, 0.639f, 0.639f, 1.00f},  // muted-foreground (was white @ 70%)
    /* tabContainerGradientStart */ {0.55f, 0.14f, 0.14f, 0.92f},  // deep crimson @ 92%
    /* tabContainerGradientEnd   */ {0.32f, 0.07f, 0.07f, 0.88f},  // darker crimson @ 88%
    /* tabContainerNameText      */ {1.000f, 1.000f, 1.000f, 1.00f},  // pure white
    /* tabContainerMetaText      */ {1.000f, 1.000f, 1.000f, 1.00f},  // pure white
};
