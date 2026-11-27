// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HudTheme.h"

#if defined(XUO_ASSISTANT)

#include <cmath>
#include <cstdio>

#include <external/gfx/imgui/bui/imgui_bui_style.h>

namespace xuoassist {
namespace hud {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

ImVec4 ColorU32ToVec4(ImU32 col)
{
    return ImGui::ColorConvertU32ToFloat4(col);
}

void DrawShadowedTextCentered(
    ImDrawList *dl,
    const ImVec2 &center,
    ImU32 textCol,
    const char *text)
{
    if (dl == nullptr || text == nullptr || text[0] == '\0')
    {
        return;
    }
    const ImVec2 textSize = ImGui::CalcTextSize(text);
    const ImVec2 pos(
        std::floor(center.x - textSize.x * 0.5f),
        std::floor(center.y - textSize.y * 0.5f));
    dl->AddText(ImVec2(pos.x + 1.0f, pos.y + 1.0f), ThemePalette::TextShadow, text);
    dl->AddText(pos, textCol, text);
}

} // namespace

float ClampFraction(float value)
{
    if (value < 0.0f)
    {
        return 0.0f;
    }
    if (value > 1.0f)
    {
        return 1.0f;
    }
    return value;
}

ImU32 NotorietyColor(uint8_t notoriety)
{
    // Matches xuocore/enumlist.h NOTORIETY_TYPE (1..7).
    switch (notoriety)
    {
        case 1: // NT_INNOCENT
            return IM_COL32(66, 146, 245, 255);
        case 2: // NT_FRIENDLY (Guild/Ally)
            return IM_COL32(52, 204, 98, 255);
        case 3: // NT_SOMEONE_GRAY (Neutral)
            return IM_COL32(164, 168, 176, 255);
        case 4: // NT_CRIMINAL
            return IM_COL32(126, 130, 138, 255);
        case 5: // NT_ENEMY
            return IM_COL32(242, 132, 36, 255);
        case 6: // NT_MURDERER
            return IM_COL32(222, 46, 46, 255);
        case 7: // NT_INVULNERABLE
            return IM_COL32(236, 194, 48, 255);
        default:
            return ThemePalette::AgedBronze;
    }
}

const char *NotorietyLabel(uint8_t notoriety)
{
    switch (notoriety)
    {
        case 1:
            return "Innocent";
        case 2:
            return "Ally";
        case 3:
            return "Neutral";
        case 4:
            return "Criminal";
        case 5:
            return "Enemy";
        case 6:
            return "Murderer";
        case 7:
            return "Invulnerable";
        default:
            return "";
    }
}

ImU32 RarityBorderColor(ItemRarity rarity)
{
    switch (rarity)
    {
        case ItemRarity::Common:
            return IM_COL32(150, 144, 136, 235);
        case ItemRarity::Uncommon:
            return IM_COL32(68, 192, 92, 245);
        case ItemRarity::Rare:
            return IM_COL32(72, 144, 240, 245);
        case ItemRarity::Epic:
            return IM_COL32(174, 88, 236, 250);
        case ItemRarity::Legendary:
            return IM_COL32(238, 152, 42, 255);
        case ItemRarity::Artifact:
            return IM_COL32(236, 198, 92, 255);
        default:
            return ThemePalette::AgedBronze;
    }
}

void ApplyGothicStyle(ImGuiStyle *dst, float scale)
{
    ImGuiStyle &style = (dst != nullptr) ? *dst : ImGui::GetStyle();
    const float prevFontScaleMain = style.FontScaleMain;
    const float prevFontScaleDpi = style.FontScaleDpi;

    // Build cleanly on top of Blender BUI metrics, then override with obsidian & aged-bronze.
    bui::StyleBlender(&style, scale > 0.0f ? scale : 1.0f);

    if (prevFontScaleMain > 0.0f)
    {
        style.FontScaleMain = prevFontScaleMain;
    }
    if (prevFontScaleDpi > 0.0f)
    {
        style.FontScaleDpi = prevFontScaleDpi;
    }

    style.WindowPadding = ImVec2(10.0f, 8.0f);
    style.WindowRounding = 4.0f;
    style.WindowBorderSize = 1.5f;
    style.ChildRounding = 3.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupRounding = 4.0f;
    style.PopupBorderSize = 1.5f;
    style.FrameRounding = 3.0f;
    style.FrameBorderSize = 1.0f;
    style.GrabRounding = 2.5f;
    style.ItemSpacing = ImVec2(6.0f, 5.0f);

    ImVec4 *c = style.Colors;
    c[ImGuiCol_Text] = ColorU32ToVec4(ThemePalette::ParchmentText);
    c[ImGuiCol_TextDisabled] = ColorU32ToVec4(ThemePalette::MutedAshText);
    c[ImGuiCol_WindowBg] = ColorU32ToVec4(ThemePalette::ObsidianBg);
    c[ImGuiCol_ChildBg] = ColorU32ToVec4(ThemePalette::SlotWellBg);
    c[ImGuiCol_PopupBg] = ColorU32ToVec4(ThemePalette::ObsidianPanel);
    c[ImGuiCol_Border] = ColorU32ToVec4(ThemePalette::AgedBronze);
    c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.55f);
    c[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.09f, 0.09f, 0.96f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.18f, 0.14f, 0.11f, 0.98f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.24f, 0.18f, 0.12f, 1.0f);
    c[ImGuiCol_TitleBg] = ImVec4(0.07f, 0.06f, 0.06f, 0.98f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.14f, 0.11f, 0.09f, 0.98f);
    c[ImGuiCol_CheckMark] = ColorU32ToVec4(ThemePalette::BrightGold);
    c[ImGuiCol_SliderGrab] = ColorU32ToVec4(ThemePalette::TarnishedGold);
    c[ImGuiCol_SliderGrabActive] = ColorU32ToVec4(ThemePalette::BrightGold);
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.11f, 0.10f, 0.95f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.24f, 0.18f, 0.13f, 0.98f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.34f, 0.24f, 0.15f, 1.0f);
    c[ImGuiCol_Header] = ImVec4(0.18f, 0.14f, 0.10f, 0.92f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.28f, 0.21f, 0.14f, 0.96f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.38f, 0.28f, 0.16f, 1.0f);
    c[ImGuiCol_Separator] = ColorU32ToVec4(ThemePalette::AgedBronzeDim);
    c[ImGuiCol_SeparatorHovered] = ColorU32ToVec4(ThemePalette::TarnishedGold);
    c[ImGuiCol_SeparatorActive] = ColorU32ToVec4(ThemePalette::BrightGold);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0.05f, 0.04f, 0.04f, 0.70f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.28f, 0.22f, 0.15f, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.42f, 0.32f, 0.20f, 0.95f);
    c[ImGuiCol_ScrollbarGrabActive] = ColorU32ToVec4(ThemePalette::TarnishedGold);
}

ThemeGuard::ThemeGuard(float scale)
{
    if (ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }
    m_SavedStyle = ImGui::GetStyle();
    m_Active = true;
    ApplyGothicStyle(&ImGui::GetStyle(), scale);
}

ThemeGuard::~ThemeGuard()
{
    if (m_Active && ImGui::GetCurrentContext() != nullptr)
    {
        ImGui::GetStyle() = m_SavedStyle;
    }
}

void DrawBeveledFrame(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 bgCol,
    ImU32 borderCol,
    float rounding,
    float borderThickness)
{
    if (dl == nullptr)
    {
        return;
    }

    dl->AddRectFilled(pMin, pMax, bgCol, rounding);

    // Subtle inner bevel: warm top sheen + dark lower shadow.
    if (pMax.x - pMin.x > 6.0f && pMax.y - pMin.y > 6.0f)
    {
        dl->AddLine(
            ImVec2(pMin.x + 2.0f, pMin.y + 1.5f),
            ImVec2(pMax.x - 2.0f, pMin.y + 1.5f),
            IM_COL32(236, 206, 152, 34),
            1.0f);
        dl->AddLine(
            ImVec2(pMin.x + 2.0f, pMax.y - 1.5f),
            ImVec2(pMax.x - 2.0f, pMax.y - 1.5f),
            IM_COL32(0, 0, 0, 140),
            1.0f);
    }

    dl->AddRect(pMin, pMax, borderCol, rounding, 0, borderThickness);
}

void DrawVitalBar(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float fraction,
    ImU32 fillBottom,
    ImU32 fillTop,
    ImU32 borderCol,
    const char *labelText)
{
    if (dl == nullptr)
    {
        return;
    }

    const float f = ClampFraction(fraction);
    dl->AddRectFilled(pMin, pMax, ThemePalette::SlotWellBg, 2.5f);

    const float innerPad = 1.5f;
    const float fillW = (pMax.x - pMin.x - innerPad * 2.0f) * f;
    if (fillW > 0.5f)
    {
        const ImVec2 fMin(pMin.x + innerPad, pMin.y + innerPad);
        const ImVec2 fMax(pMin.x + innerPad + fillW, pMax.y - innerPad);
        dl->AddRectFilledMultiColor(fMin, fMax, fillTop, fillTop, fillBottom, fillBottom);
        dl->AddLine(
            ImVec2(fMin.x, fMin.y + 0.5f),
            ImVec2(fMax.x, fMin.y + 0.5f),
            IM_COL32(255, 245, 224, 64),
            1.0f);
    }

    dl->AddRect(pMin, pMax, borderCol, 2.5f, 0, 1.25f);

    if (labelText != nullptr && labelText[0] != '\0')
    {
        const ImVec2 center((pMin.x + pMax.x) * 0.5f, (pMin.y + pMax.y) * 0.5f);
        DrawShadowedTextCentered(dl, center, ThemePalette::ParchmentText, labelText);
    }
}

void DrawVitalOrb(
    ImDrawList *dl,
    const ImVec2 &center,
    float radius,
    float fraction,
    ImU32 fillBottom,
    ImU32 fillTop,
    ImU32 ringCol,
    const char *valueText,
    const char *subLabel)
{
    if (dl == nullptr || radius <= 2.0f)
    {
        return;
    }

    const float f = ClampFraction(fraction);
    const int segments = 32;

    // Dark obsidian glass well.
    dl->AddCircleFilled(center, radius, ThemePalette::SlotWellBg, segments);

    // Clipped liquid fill from bottom to top.
    if (f > 0.001f)
    {
        const float fillTopY = center.y + radius - (2.0f * radius * f);
        dl->PushClipRect(
            ImVec2(center.x - radius - 1.0f, fillTopY),
            ImVec2(center.x + radius + 1.0f, center.y + radius + 1.0f),
            true);
        dl->AddCircleFilled(center, radius - 1.5f, fillBottom, segments);
        dl->AddCircleFilled(
            ImVec2(center.x, center.y - radius * 0.18f),
            radius * 0.85f,
            fillTop,
            segments);
        dl->PopClipRect();

        // Subtle liquid meniscus shimmer.
        const float dy = fillTopY - center.y;
        if (std::fabs(dy) < radius - 2.0f)
        {
            const float halfChord = std::sqrt((radius - 2.0f) * (radius - 2.0f) - dy * dy);
            dl->AddLine(
                ImVec2(center.x - halfChord, fillTopY),
                ImVec2(center.x + halfChord, fillTopY),
                IM_COL32(255, 248, 232, 90),
                1.2f);
        }
    }

    // Specular glass highlight at upper-left.
    dl->AddCircleFilled(
        ImVec2(center.x - radius * 0.30f, center.y - radius * 0.32f),
        radius * 0.22f,
        IM_COL32(255, 250, 240, 34),
        16);

    // Double aged-bronze / notoriety ring.
    dl->AddCircle(center, radius, ringCol, segments, 2.0f);
    dl->AddCircle(center, radius - 2.0f, IM_COL32(0, 0, 0, 150), segments, 1.0f);

    if (valueText != nullptr && valueText[0] != '\0')
    {
        const ImVec2 valPos =
            (subLabel != nullptr && subLabel[0] != '\0')
                ? ImVec2(center.x, center.y - 5.0f)
                : center;
        DrawShadowedTextCentered(dl, valPos, ThemePalette::ParchmentText, valueText);
    }
    if (subLabel != nullptr && subLabel[0] != '\0')
    {
        DrawShadowedTextCentered(
            dl,
            ImVec2(center.x, center.y + 8.0f),
            ThemePalette::MutedAshText,
            subLabel);
    }
}

void DrawRadialCooldownSweep(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float remainingFraction,
    ImU32 shadeCol)
{
    if (dl == nullptr)
    {
        return;
    }
    const float f = ClampFraction(remainingFraction);
    if (f <= 0.001f)
    {
        return;
    }

    const ImVec2 center((pMin.x + pMax.x) * 0.5f, (pMin.y + pMax.y) * 0.5f);
    const float halfW = (pMax.x - pMin.x) * 0.5f;
    const float halfH = (pMax.y - pMin.y) * 0.5f;
    const float radius = std::sqrt(halfW * halfW + halfH * halfH) + 1.0f;

    // Sweep clockwise from 12 o'clock (-pi/2) across the remaining fraction.
    const float startAngle = -kPi * 0.5f + kTwoPi * (1.0f - f);
    const float endAngle = -kPi * 0.5f + kTwoPi;

    dl->PushClipRect(pMin, pMax, true);
    dl->PathClear();
    dl->PathLineTo(center);
    dl->PathArcTo(center, radius, startAngle, endAngle, 24);
    dl->PathFillConvex(shadeCol);
    dl->PopClipRect();
}

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
