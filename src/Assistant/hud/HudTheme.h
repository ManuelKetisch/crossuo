// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstdint>

#include <external/gfx/imgui/imgui.h>

namespace xuoassist {
namespace hud {

// Item rarity tiers (ready for MOD-017 / MOD-025 item borders & tooltips).
enum class ItemRarity : uint8_t
{
    Common = 0,
    Uncommon,
    Rare,
    Epic,
    Legendary,
    Artifact
};

// Dark gothic obsidian & aged-bronze palette (Diablo IV / Path of Exile 2 inspired).
struct ThemePalette
{
    static constexpr ImU32 ObsidianBg = IM_COL32(13, 11, 12, 236);
    static constexpr ImU32 ObsidianPanel = IM_COL32(22, 19, 20, 242);
    static constexpr ImU32 SlotWellBg = IM_COL32(9, 8, 9, 240);
    static constexpr ImU32 SlotHoverBg = IM_COL32(38, 30, 24, 245);
    static constexpr ImU32 SlotActiveBg = IM_COL32(58, 42, 26, 250);

    static constexpr ImU32 AgedBronze = IM_COL32(140, 106, 61, 235);
    static constexpr ImU32 AgedBronzeDim = IM_COL32(92, 70, 42, 210);
    static constexpr ImU32 TarnishedGold = IM_COL32(204, 162, 86, 255);
    static constexpr ImU32 BrightGold = IM_COL32(236, 202, 124, 255);

    static constexpr ImU32 ParchmentText = IM_COL32(234, 224, 207, 255);
    static constexpr ImU32 MutedAshText = IM_COL32(158, 146, 130, 255);
    static constexpr ImU32 TextShadow = IM_COL32(0, 0, 0, 220);

    // Vital fills (bottom -> top gradient)
    static constexpr ImU32 HealthBottom = IM_COL32(132, 18, 24, 255);
    static constexpr ImU32 HealthTop = IM_COL32(214, 48, 54, 255);

    static constexpr ImU32 PoisonBottom = IM_COL32(24, 104, 38, 255);
    static constexpr ImU32 PoisonTop = IM_COL32(68, 196, 84, 255);

    static constexpr ImU32 MortalBottom = IM_COL32(146, 114, 22, 255);
    static constexpr ImU32 MortalTop = IM_COL32(228, 192, 60, 255);

    static constexpr ImU32 ManaBottom = IM_COL32(22, 58, 138, 255);
    static constexpr ImU32 ManaTop = IM_COL32(58, 122, 228, 255);

    static constexpr ImU32 StaminaBottom = IM_COL32(148, 88, 18, 255);
    static constexpr ImU32 StaminaTop = IM_COL32(232, 158, 52, 255);

    static constexpr ImU32 CastBottom = IM_COL32(156, 108, 34, 255);
    static constexpr ImU32 CastTop = IM_COL32(238, 194, 92, 255);

    static constexpr ImU32 EnemyCastBottom = IM_COL32(154, 40, 20, 255);
    static constexpr ImU32 EnemyCastTop = IM_COL32(236, 98, 52, 255);

    static constexpr ImU32 CooldownShade = IM_COL32(6, 5, 6, 178);
    static constexpr ImU32 WarModeActive = IM_COL32(178, 36, 36, 255);
    static constexpr ImU32 PeaceModeActive = IM_COL32(42, 74, 114, 255);
};

// Pure helpers (no ImGui context required; safe for L1 unit tests).
ImU32 NotorietyColor(uint8_t notoriety);
const char *NotorietyLabel(uint8_t notoriety);
ImU32 RarityBorderColor(ItemRarity rarity);
float ClampFraction(float value);

// Applies the Dark Gothic obsidian & aged-bronze style built on bui::StyleBlender
// to dst (or current ImGui style if dst is nullptr).
void ApplyGothicStyle(ImGuiStyle *dst = nullptr, float scale = 1.0f);

// Scoped RAII guard that pushes the Dark Gothic Modern HUD style for the
// lifetime of the guard and restores the previous ImGuiStyle verbatim on exit.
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

// Reusable dark gothic draw-list primitives.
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

// Clockwise radial cooldown sweep overlay (ready for MOD-022 0x04 cooldowns).
void DrawRadialCooldownSweep(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float remainingFraction,
    ImU32 shadeCol = ThemePalette::CooldownShade);

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
