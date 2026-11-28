// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstdint>

#include <external/gfx/imgui/imgui.h>

namespace xuoassist {
namespace hud {

// Item rarity tiers (MOD-017 / MOD-025 item borders, slot wells & tooltips).
enum class ItemRarity : uint8_t
{
    Common = 0,
    Uncommon,
    Rare,
    Epic,
    Legendary,
    Artifact
};

// SOTA 2027 Britannia Illuminated-Brass & Obsidian Stonework Palette.
// Honors classic Ultima Online carved medieval stonework, burnished antique brass,
// and parchment typography with modern depth and legibility.
struct ThemePalette
{
    // Legacy-compatible core surface tokens (upgraded to warm obsidian stonework)
    static constexpr ImU32 ObsidianBg = IM_COL32(15, 13, 12, 244);
    static constexpr ImU32 ObsidianPanel = IM_COL32(23, 19, 17, 248);
    static constexpr ImU32 SlotWellBg = IM_COL32(10, 9, 8, 246);
    static constexpr ImU32 SlotHoverBg = IM_COL32(42, 33, 24, 248);
    static constexpr ImU32 SlotActiveBg = IM_COL32(64, 47, 28, 252);

    // Multi-stop carved stone surface gradients
    static constexpr ImU32 StoneSurfaceTop = IM_COL32(31, 26, 22, 248);
    static constexpr ImU32 StoneSurfaceMid = IM_COL32(21, 17, 15, 250);
    static constexpr ImU32 StoneSurfaceBot = IM_COL32(12, 10, 9, 252);
    static constexpr ImU32 StoneHeaderTop = IM_COL32(44, 35, 26, 252);
    static constexpr ImU32 StoneHeaderBot = IM_COL32(24, 19, 15, 252);
    static constexpr ImU32 RecessedWellTop = IM_COL32(7, 6, 6, 250);
    static constexpr ImU32 RecessedWellBot = IM_COL32(18, 15, 13, 246);

    // Burnished antique bronze, wrought iron & filigree gold chrome
    static constexpr ImU32 WroughtIron = IM_COL32(7, 6, 5, 255);
    static constexpr ImU32 DarkBronze = IM_COL32(76, 57, 35, 238);
    static constexpr ImU32 AgedBronze = IM_COL32(152, 116, 66, 242);
    static constexpr ImU32 AgedBronzeDim = IM_COL32(98, 75, 44, 220);
    static constexpr ImU32 BurnishedBrass = IM_COL32(168, 129, 72, 248);
    static constexpr ImU32 TarnishedGold = IM_COL32(208, 166, 88, 255);
    static constexpr ImU32 FiligreeGold = IM_COL32(224, 184, 104, 255);
    static constexpr ImU32 BrightGold = IM_COL32(244, 212, 134, 255);
    static constexpr ImU32 HighlightGild = IM_COL32(252, 232, 174, 255);
    static constexpr ImU32 InnerBevelLight = IM_COL32(246, 218, 156, 48);
    static constexpr ImU32 InnerBevelDark = IM_COL32(0, 0, 0, 178);

    // Typography & semantic accents
    static constexpr ImU32 IvoryTitle = IM_COL32(248, 238, 216, 255);
    static constexpr ImU32 ParchmentText = IM_COL32(234, 224, 204, 255);
    static constexpr ImU32 WarmParchment = IM_COL32(218, 206, 184, 255);
    static constexpr ImU32 MutedAshText = IM_COL32(162, 150, 132, 255);
    static constexpr ImU32 TextShadow = IM_COL32(0, 0, 0, 235);

    static constexpr ImU32 StatValueGold = IM_COL32(242, 206, 118, 255);
    static constexpr ImU32 StatPositive = IM_COL32(96, 226, 130, 255);
    static constexpr ImU32 StatNegative = IM_COL32(238, 92, 88, 255);
    static constexpr ImU32 ArcaneAzure = IM_COL32(108, 176, 248, 255);
    static constexpr ImU32 RelicViolet = IM_COL32(196, 126, 248, 255);
    static constexpr ImU32 CrimsonAccent = IM_COL32(210, 56, 58, 255);
    static constexpr ImU32 EmeraldAccent = IM_COL32(74, 200, 110, 255);
    static constexpr ImU32 WarmAmberAccent = IM_COL32(240, 190, 68, 255);

    // Vital fills (bottom -> top rich jewel gradients)
    static constexpr ImU32 HealthBottom = IM_COL32(118, 16, 22, 255);
    static constexpr ImU32 HealthTop = IM_COL32(216, 48, 54, 255);

    static constexpr ImU32 PoisonBottom = IM_COL32(20, 96, 36, 255);
    static constexpr ImU32 PoisonTop = IM_COL32(72, 202, 88, 255);

    static constexpr ImU32 MortalBottom = IM_COL32(138, 104, 18, 255);
    static constexpr ImU32 MortalTop = IM_COL32(232, 194, 62, 255);

    static constexpr ImU32 ManaBottom = IM_COL32(18, 52, 132, 255);
    static constexpr ImU32 ManaTop = IM_COL32(62, 128, 234, 255);

    static constexpr ImU32 StaminaBottom = IM_COL32(138, 82, 16, 255);
    static constexpr ImU32 StaminaTop = IM_COL32(234, 162, 54, 255);

    static constexpr ImU32 CastBottom = IM_COL32(148, 100, 28, 255);
    static constexpr ImU32 CastTop = IM_COL32(242, 198, 94, 255);

    static constexpr ImU32 EnemyCastBottom = IM_COL32(148, 36, 18, 255);
    static constexpr ImU32 EnemyCastTop = IM_COL32(238, 100, 54, 255);

    static constexpr ImU32 CooldownShade = IM_COL32(6, 5, 6, 184);
    static constexpr ImU32 WarModeActive = IM_COL32(168, 34, 36, 255);
    static constexpr ImU32 PeaceModeActive = IM_COL32(38, 70, 110, 255);
};

// Pure helpers (no ImGui context required; safe for L1 unit tests).
ImU32 NotorietyColor(uint8_t notoriety);
const char *NotorietyLabel(uint8_t notoriety);
ImU32 NotorietyBannerTint(uint8_t notoriety);
ImU32 RarityBorderColor(ItemRarity rarity);
ImU32 RarityBannerTint(ItemRarity rarity);
float ClampFraction(float value);
ImU32 WithAlpha(ImU32 col, uint8_t alpha);
ImU32 BlendColor(ImU32 a, ImU32 b, float t);

// Applies the SOTA 2027 Britannia Obsidian & Burnished Brass style built on
// bui::StyleBlender to dst (or current ImGui style if dst is nullptr).
void ApplyGothicStyle(ImGuiStyle *dst = nullptr, float scale = 1.0f);
inline void Apply(ImGuiStyle *dst = nullptr, float scale = 1.0f)
{
    ApplyGothicStyle(dst, scale);
}

// Scoped RAII guard that pushes the SOTA 2027 Britannia Modern HUD style for
// the lifetime of the guard and restores the previous ImGuiStyle verbatim on exit.
// Prevents any style mutation from leaking into X:UO Assist or AssetViewer.
class ThemeGuard
{
public:
    explicit ThemeGuard(float scale = 1.0f);
    ~ThemeGuard();

    ThemeGuard(const ThemeGuard &) = delete;
    ThemeGuard &operator=(const ThemeGuard &) = delete;

    bool IsActive() const { return m_Active; }

private:
    ImGuiStyle m_SavedStyle;
    bool m_Active = false;
};

// ============================================================================
// Unified SOTA 2027 Britannia Procedural Draw-List Primitives
// ============================================================================

// Soft multi-pass atmospheric drop shadow drawn strictly outside [pMin, pMax].
// Safe to call on both custom-background and standard titled ImGui windows.
void DrawDropShadow(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float rounding = 4.0f,
    float spread = 10.0f,
    float intensity = 1.0f);

// Engraved medieval stepped L-brackets with corner diamond rivets and optional
// centered top/bottom gilded diamond finials.
void DrawCornerFiligree(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 metalCol = ThemePalette::FiligreeGold,
    ImU32 shadowCol = ThemePalette::WroughtIron,
    float armLen = 10.0f,
    bool drawFinials = true);

// Full custom-painted carved obsidian stonework panel (best used with
// ImGuiWindowFlags_NoBackground): drop shadow + multi-stop stone gradient +
// inner framing + 3-layer metallic rim + corner filigree + diamond finials.
void DrawOrnatePanel(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 accentCol = ThemePalette::BurnishedBrass,
    float rounding = 4.0f,
    bool withShadow = true,
    bool withFiligree = true,
    bool withFinials = true);

// Non-occluding perimeter chrome for standard titled/resizable ImGui windows
// (GridInventoryHud, ModernSettingsHud, CorpseLootHud, StashTabsHud, etc.).
// Call right after ImGui::Begin() using ImGui::GetWindowPos() & GetWindowSize().
void DrawOrnateWindowChrome(
    ImDrawList *dl,
    const ImVec2 &winPos,
    const ImVec2 &winSize,
    ImU32 accentCol = ThemePalette::BurnishedBrass,
    bool withFiligree = true,
    bool withFinials = true,
    bool withShadow = true);

// Rich tinted top banner gradient accented by rarity, notoriety, or panel role.
// Optional title/subtitle are drawn with crisp drop shadow when non-null.
void DrawOrnateHeaderBanner(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 accentCol,
    const char *title = nullptr,
    const char *subtitle = nullptr,
    ImU32 titleCol = ThemePalette::IvoryTitle);

// Burnished brass separator rule with tapered edges and centered runic diamond (── ◆ ──).
void DrawOrnateDivider(
    ImDrawList *dl,
    float xMin,
    float xMax,
    float y,
    ImU32 lineCol = ThemePalette::BurnishedBrass,
    ImU32 diamondCol = ThemePalette::FiligreeGold);

// ImGui layout-integrated ornate divider (drop-in replacement for ImGui::Separator()).
void OrnateSeparator(ImU32 accentCol = ThemePalette::BurnishedBrass, float vPad = 5.0f);

// Sculpted section heading with gilded diamond emblem and trailing faded brass rule.
void DrawOrnateSectionHeader(
    const char *label,
    ImU32 accentCol = ThemePalette::FiligreeGold);

// Carved recessed leather/slate slot well with inner top/left shadow, lower/right
// brass catchlight, optional rarity corner radiance, and warm gold hover/selection ring.
void DrawOrnateSlotWell(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 rarityAccent = 0u,
    bool hovered = false,
    bool active = false,
    bool selected = false,
    float rounding = 3.0f);

// Compact dark-stone pill for bottom-right stack quantities inside slot wells.
void DrawOrnateQuantityPill(
    ImDrawList *dl,
    const ImVec2 &slotMax,
    const char *countText,
    ImU32 textCol = ThemePalette::BrightGold);

// Sculpted metallic vital / progress / cast bar with sunken iron trough,
// two-band glossy jewel fill, leading-edge highlight, quartile ticks, and end-caps.
void DrawOrnateBar(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float fraction,
    ImU32 fillBottom,
    ImU32 fillTop,
    ImU32 frameCol = ThemePalette::BurnishedBrass,
    const char *labelText = nullptr,
    bool showTicks = true,
    bool showEndCaps = true);

// Measures and draws a beveled medieval status/rarity/notoriety pill badge.
ImVec2 CalcOrnateBadgeSize(const char *text, float padX = 7.0f, float padY = 2.5f);
ImVec2 DrawOrnateBadge(
    ImDrawList *dl,
    const ImVec2 &pos,
    const char *text,
    ImU32 accentCol,
    ImU32 textCol = 0u,
    float padX = 7.0f,
    float padY = 2.5f);

// Beveled obsidian/brass tab or filter pill with luminous gold active underline & pip.
void DrawOrnateTab(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    const char *label,
    bool selected,
    bool hovered,
    ImU32 accentCol = ThemePalette::FiligreeGold);

// Heraldic carved-brass medallion with cardinal rivet ticks and jewel-lit core.
void DrawOrnateMedallion(
    ImDrawList *dl,
    const ImVec2 &center,
    float radius,
    ImU32 coreCol,
    ImU32 rimCol = ThemePalette::FiligreeGold,
    bool withCrownTicks = true);

// Subtle metallic bottom-right resize grip hash lines and edge hover cue.
void DrawOrnateResizeCue(
    ImDrawList *dl,
    const ImVec2 &winPos,
    const ImVec2 &winSize,
    bool active = false);

void DrawOrnateEdgeHighlight(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    bool active = false);

// Lightweight ornate chrome helper for auxiliary ImGui::BeginTooltip() popups.
void DrawOrnateTooltipPopupChrome(
    ImDrawList *dl,
    ImU32 accentCol = ThemePalette::BurnishedBrass);

// Legacy-compatible primitives (upgraded internally to the unified 2027 Britannia style).
void DrawBeveledFrame(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 bgCol = ThemePalette::ObsidianPanel,
    ImU32 borderCol = ThemePalette::AgedBronze,
    float rounding = 3.0f,
    float borderThickness = 1.5f);

void DrawVitalBar(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float fraction,
    ImU32 fillBottom,
    ImU32 fillTop,
    ImU32 borderCol,
    const char *labelText = nullptr);

void DrawVitalOrb(
    ImDrawList *dl,
    const ImVec2 &center,
    float radius,
    float fraction,
    ImU32 fillBottom,
    ImU32 fillTop,
    ImU32 ringCol,
    const char *valueText = nullptr,
    const char *subLabel = nullptr);

// Clockwise radial cooldown sweep overlay (MOD-022 0x04 cooldowns).
void DrawRadialCooldownSweep(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float remainingFraction,
    ImU32 shadeCol = ThemePalette::CooldownShade);

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
