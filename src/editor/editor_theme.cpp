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
// state) and --border (structural separators) respectively. (The canvasBg field
// added then was removed: the editor canvas shows the strip's own background.)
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
    /* textPrimary    */ Hex(0xECEDF1),                      // glass: chrome text
    /* textMuted      */ Hex(0x9A9DA6),                      // glass: secondary text
    /* leaf           */ {1.00f, 1.00f, 1.00f, 0.95f},     // unchanged — leaf-rect overlay outline (white guide)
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
    /* cleanPip       */ Hex(0x9A9DA6),                      // glass: secondary text (calm state)
    /* inspectorPanel    */ {0.090f, 0.090f, 0.090f, 0.92f},  // card (was cool-tinted)
    /* inspectorEdge     */ {1.00f, 1.00f, 1.00f, 0.35f},     // border (canvas perimeter — structural separator ≠ identity-accent)
    /* inspectorHeader   */ Hex(0x8C8F99),                   // glass: small spaced capitals
    /* inspectorKey      */ Hex(0x9A9DA6),                   // glass: secondary text
    /* inspectorValue    */ Hex(0xECEDF1),                   // glass: chrome text
    /* inspectorSeparator*/ Hex(0xFFFFFF, 0.06f),            // glass: hairline divider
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
    /* statusLabel       */ Hex(0x9A9DA6),                   // glass: secondary text
    /* statusValue       */ Hex(0xECEDF1),                   // glass: chrome text
    /* toolbarPanel      */ {0.090f, 0.090f, 0.090f, 0.92f},  // card
    /* toolbarBadge      */ Hex(0xECEDF1),                   // glass: chrome text
    /* toolbarPillBg     */ {1.00f, 1.00f, 1.00f, 0.05f},     // unchanged — translucent over --card panel (additive vocabulary)
    /* toolbarPillHoverBg*/ {1.00f, 1.00f, 1.00f, 0.10f},     // unchanged — same translucent reasoning
    /* toolbarPillText   */ Hex(0x9A9DA6),                   // glass: secondary text
    /* toolbarPillActiveText*/ Hex(0xECEDF1),                // glass: chrome text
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
    /* railBtnIdle       */ Hex(0x9A9DA6),                   // glass: secondary text
    /* railBtnHoverBg    */ {1.00f, 1.00f, 1.00f, 0.10f},     // unchanged — translucent overlay
    /* railBtnActiveBg   */ {1.00f, 1.00f, 1.00f, 0.20f},     // white-translucent (cyan purged; active state distinguished by icon-gradient brightness + accent bar + bg fill)
    /* railBtnActiveText */ Hex(0xECEDF1),                   // glass: chrome text
    /* railSeparator     */ Hex(0xFFFFFF, 0.06f),            // glass: hairline divider
    /* railActiveAccent  */ {0.980f, 0.980f, 0.980f, 1.00f},  // foreground (cyan purged; 2px white vertical bar reads as clear "you are here" indicator)
    // Tab gradient — retuned from cool-tinted (0.08, 0.10, 0.13, 0.92) → (0.04, 0.06, 0.09,
    // 0.88) to neutral-gray (--secondary @ 92% → --card @ 88%).
    /* tabGradientStart  */ {0.149f, 0.149f, 0.149f, 0.92f},  // secondary / neutral-800 @ 92%
    /* tabGradientEnd    */ {0.090f, 0.090f, 0.090f, 0.88f},  // card / neutral-900 @ 88%
    /* tabNameText       */ {0.980f, 0.980f, 0.980f, 1.00f},  // foreground (was pure white)
    /* tabMetaText       */ Hex(0x9A9DA6),                   // glass: secondary text
    /* tabContainerGradientStart */ {0.55f, 0.14f, 0.14f, 0.92f},  // deep crimson @ 92%
    /* tabContainerGradientEnd   */ {0.32f, 0.07f, 0.07f, 0.88f},  // darker crimson @ 88%
    /* tabContainerNameText      */ {1.000f, 1.000f, 1.000f, 1.00f},  // pure white
    /* tabContainerMetaText      */ {1.000f, 1.000f, 1.000f, 1.00f},  // pure white

    // ─── Glass style (editor redesign) — values from design/mockups ─────────
    /* chromeWindowBg      */ Hex(0x000000),
    /* chromeText          */ Hex(0xECEDF1),
    /* chromeTextSecondary */ Hex(0x9A9DA6),
    /* chromeTextLabel     */ Hex(0x8C8F99),
    /* chromeTextRow       */ Hex(0xD8DAE0),
    /* chromeTextWarn      */ Hex(0xF2C27A),   // the source cards' number amber
    /* chromeTextCode      */ Hex(0xECEDF1),
    /* codePunctuation     */ Hex(0x7A7E88),
    /* codeString          */ Hex(0xA8D8B0),
    /* codeNumber          */ Hex(0xF2C27A),
    /* codeLiteral         */ Hex(0xF29A8E),
    //                         fillTop               fillBottom             edge                   innerTopLight          innerBottomShade       dropFar                   dropNear
    /* surfacePanel        */ { Hex(0xFFFFFF, 0.06f),  Hex(0xFFFFFF, 0.018f), Hex(0xFFFFFF, 0.09f), Hex(0xFFFFFF, 0.12f), Hex(0x000000, 0.70f), EditorDepth::panelFar,    EditorDepth::panelNear },
    /* surfaceChrome       */ { Hex(0xFFFFFF, 0.06f),  Hex(0xFFFFFF, 0.018f), Hex(0xFFFFFF, 0.09f), Hex(0xFFFFFF, 0.12f), Hex(0x000000, 0.70f), EditorDepth::none,        EditorDepth::panelNear },
    /* surfaceCard         */ { Hex(0xFFFFFF, 0.055f), Hex(0xFFFFFF, 0.012f), Hex(0xFFFFFF, 0.08f), Hex(0xFFFFFF, 0.09f), Hex(0x000000, 0.00f), EditorDepth::card,        EditorDepth::none },
    /* surfacePill         */ { Hex(0xFFFFFF, 0.13f),  Hex(0xFFFFFF, 0.03f),  Hex(0xFFFFFF, 0.11f), Hex(0xFFFFFF, 0.16f), Hex(0x000000, 0.40f), EditorDepth::pill,        EditorDepth::none },
    // Hover is not drawn in the mockups; it borrows the selected-row glass so a hovered
    // pill brightens toward the "chosen" look without becoming the white active pill.
    /* surfacePillHover    */ { Hex(0xFFFFFF, 0.18f),  Hex(0xFFFFFF, 0.05f),  Hex(0xFFFFFF, 0.16f), Hex(0xFFFFFF, 0.22f), Hex(0x000000, 0.40f), EditorDepth::pill,        EditorDepth::none },
    /* surfaceActive       */ { Hex(0xFFFFFF),         Hex(0xC4C8D4),         Hex(0xFFFFFF),        Hex(0xFFFFFF, 0.00f), Hex(0x000000, 0.00f), EditorDepth::pillActive,  EditorDepth::none },
    /* surfaceRaised       */ { Hex(0xFFFFFF, 0.22f),  Hex(0xFFFFFF, 0.07f),  Hex(0xFFFFFF, 0.16f), Hex(0xFFFFFF, 0.25f), Hex(0x000000, 0.00f), EditorDepth::raised,      EditorDepth::none },
    /* surfaceRowSelected  */ { Hex(0xFFFFFF, 0.18f),  Hex(0xFFFFFF, 0.05f),  Hex(0xFFFFFF, 0.16f), Hex(0xFFFFFF, 0.22f), Hex(0x000000, 0.00f), EditorDepth::rowSelected, EditorDepth::none },
    //                         fill            edge                   innerEdge              inner                    outerBottomLight
    /* surfaceWell         */ { Hex(0x020203), Hex(0xFFFFFF, 0.06f), Hex(0x000000, 0.70f), EditorDepth::wellInner,  Hex(0xFFFFFF, 0.07f) },
    /* surfaceSliderTrack  */ { Hex(0x010102), Hex(0xFFFFFF, 0.00f), Hex(0x000000, 0.80f), EditorDepth::trackInner, Hex(0xFFFFFF, 0.09f) },
    // Not in the mockups (they show one resting field): the set/inherited and focus edges
    // are stepped up from the well's own 6 % edge.
    /* fieldSetEdge        */ Hex(0xFFFFFF, 0.14f),
    /* fieldFocusEdge      */ Hex(0xFFFFFF, 0.40f),
    /* activeText          */ Hex(0x07070A),
    /* activeInnerShade    */ Hex(0x000000, 0.20f),
    /* accentStart         */ Hex(0x4C5BEA),
    /* accentEnd           */ Hex(0xB9C2FF),
    /* accentGlow          */ Hex(0x7887FF, 0.30f),
    /* accentTopLight      */ Hex(0xFFFFFF, 0.45f),
    /* accentBottomShade   */ Hex(0x000000, 0.35f),
    /* switchOnTop         */ Hex(0x5A68F5),
    /* switchOnBottom      */ Hex(0x9AA6FF),
    /* switchOnEdge        */ Hex(0xFFFFFF, 0.25f),
    /* knobLight           */ Hex(0xFFFFFF),
    /* knobDark            */ Hex(0xB4B8C6),
    /* knobEdge            */ Hex(0x000000, 0.70f),
    /* switchKnobDark      */ Hex(0xC9CCD8),
    // The off switch is not drawn in the mockups; its knob is the secondary text grey,
    // shaded down the same way the white knob is.
    /* switchOffKnobLight  */ Hex(0x9A9DA6),
    /* switchOffKnobDark   */ Hex(0x6B6E78),
    /* selectOutline       */ Hex(0xFFFFFF),
    /* selectGlow          */ Hex(0x96A5FF, 0.55f),
    /* statusGood          */ Hex(0x3DDC84),
    /* statusBad           */ Hex(0xFF7B7B),
    /* stageCenter         */ Hex(0x15161D),
    /* stageMid            */ Hex(0x050506),
    /* stageEdge           */ Hex(0x000000),
    /* stageBorder         */ Hex(0xFFFFFF, 0.05f),
    /* displayTop          */ Hex(0x1B1D26),
    /* displayBottom       */ Hex(0x0A0B0F),
    /* displayEdge         */ Hex(0xFFFFFF, 0.14f),
    //                         fillTop                 fillBottom             edge                  innerTopLight         innerBottomShade      dropFar                    dropNear
    /* surfaceToggleOn     */ { Hex(0xFFFFFF, 0.32f),  Hex(0xFFFFFF, 0.14f),  Hex(0xFFFFFF, 0.34f), Hex(0xFFFFFF, 0.40f), Hex(0x000000, 0.00f), EditorDepth::raised,      EditorDepth::none },
    /* stripHairline       */ Hex(0xFFFFFF, 0.12f),
};
