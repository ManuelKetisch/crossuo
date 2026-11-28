// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HudTheme.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include <external/gfx/imgui/bui/imgui_bui_style.h>

namespace xuoassist {
namespace hud {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

uint8_t ExtractR(ImU32 col)
{
    return static_cast<uint8_t>((col >> IM_COL32_R_SHIFT) & 0xFFu);
}

uint8_t ExtractG(ImU32 col)
{
    return static_cast<uint8_t>((col >> IM_COL32_G_SHIFT) & 0xFFu);
}

uint8_t ExtractB(ImU32 col)
{
    return static_cast<uint8_t>((col >> IM_COL32_B_SHIFT) & 0xFFu);
}

uint8_t ExtractA(ImU32 col)
{
    return static_cast<uint8_t>((col >> IM_COL32_A_SHIFT) & 0xFFu);
}

ImVec4 ColorU32ToVec4(ImU32 col)
{
    return ImGui::ColorConvertU32ToFloat4(col);
}

ImVec2 CalcScaledTextSize(const char *text, float scale)
{
    if (text == nullptr || text[0] == '\0')
    {
        return ImVec2(0.0f, 0.0f);
    }
    ImFont *font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * scale;
    if (font != nullptr && fontSize > 0.0f)
    {
        return font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);
    }
    return ImGui::CalcTextSize(text);
}

void DrawScaledShadowedText(
    ImDrawList *dl,
    const ImVec2 &pos,
    ImU32 textCol,
    const char *text,
    float scale)
{
    if (dl == nullptr || text == nullptr || text[0] == '\0')
    {
        return;
    }
    const ImVec2 snapped(std::floor(pos.x), std::floor(pos.y));
    ImFont *font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * scale;
    if (font != nullptr && fontSize > 0.0f)
    {
        dl->AddText(font, fontSize, ImVec2(snapped.x + 1.0f, snapped.y + 1.0f), ThemePalette::TextShadow, text);
        dl->AddText(font, fontSize, snapped, textCol, text);
    }
    else
    {
        dl->AddText(ImVec2(snapped.x + 1.0f, snapped.y + 1.0f), ThemePalette::TextShadow, text);
        dl->AddText(snapped, textCol, text);
    }
}

void DrawShadowedTextCentered(
    ImDrawList *dl,
    const ImVec2 &center,
    ImU32 textCol,
    const char *text,
    float scale = 1.0f)
{
    if (dl == nullptr || text == nullptr || text[0] == '\0')
    {
        return;
    }
    const ImVec2 textSize = CalcScaledTextSize(text, scale);
    const ImVec2 pos(
        std::floor(center.x - textSize.x * 0.5f),
        std::floor(center.y - textSize.y * 0.5f));
    DrawScaledShadowedText(dl, pos, textCol, text, scale);
}

// Clockwise filled diamond centered at (cx, cy).
void DrawDiamondFilled(
    ImDrawList *dl,
    float cx,
    float cy,
    float rx,
    float ry,
    ImU32 fillCol,
    ImU32 outlineCol = 0u)
{
    const ImVec2 top(cx, cy - ry);
    const ImVec2 right(cx + rx, cy);
    const ImVec2 bot(cx, cy + ry);
    const ImVec2 left(cx - rx, cy);
    dl->AddQuadFilled(top, right, bot, left, fillCol);
    if (ExtractA(outlineCol) > 0u)
    {
        dl->AddQuad(top, right, bot, left, outlineCol, 1.0f);
    }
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

ImU32 WithAlpha(ImU32 col, uint8_t alpha)
{
    return IM_COL32(ExtractR(col), ExtractG(col), ExtractB(col), alpha);
}

ImU32 BlendColor(ImU32 a, ImU32 b, float t)
{
    const float k = ClampFraction(t);
    const float inv = 1.0f - k;
    const uint8_t r = static_cast<uint8_t>(std::lround(ExtractR(a) * inv + ExtractR(b) * k));
    const uint8_t g = static_cast<uint8_t>(std::lround(ExtractG(a) * inv + ExtractG(b) * k));
    const uint8_t bl = static_cast<uint8_t>(std::lround(ExtractB(a) * inv + ExtractB(b) * k));
    const uint8_t al = static_cast<uint8_t>(std::lround(ExtractA(a) * inv + ExtractA(b) * k));
    return IM_COL32(r, g, bl, al);
}

ImU32 NotorietyColor(uint8_t notoriety)
{
    // Matches xuocore/enumlist.h NOTORIETY_TYPE (1..7).
    switch (notoriety)
    {
        case 1: // NT_INNOCENT
            return IM_COL32(82, 160, 248, 255);
        case 2: // NT_FRIENDLY (Guild/Ally)
            return IM_COL32(64, 210, 108, 255);
        case 3: // NT_SOMEONE_GRAY (Neutral)
            return IM_COL32(174, 176, 182, 255);
        case 4: // NT_CRIMINAL
            return IM_COL32(138, 142, 150, 255);
        case 5: // NT_ENEMY
            return IM_COL32(244, 138, 44, 255);
        case 6: // NT_MURDERER
            return IM_COL32(226, 54, 54, 255);
        case 7: // NT_INVULNERABLE
            return IM_COL32(236, 194, 72, 255);
        default:
            return ThemePalette::BurnishedBrass;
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

ImU32 NotorietyBannerTint(uint8_t notoriety)
{
    switch (notoriety)
    {
        case 1: // Innocent: royal Britannia sapphire
            return IM_COL32(54, 118, 206, 255);
        case 2: // Ally: heraldic forest emerald
            return IM_COL32(46, 160, 84, 255);
        case 3: // Neutral: weathered iron slate
            return IM_COL32(136, 134, 132, 255);
        case 4: // Criminal: shadowed pewter
            return IM_COL32(114, 118, 126, 255);
        case 5: // Enemy: ember bronze
            return IM_COL32(214, 108, 34, 255);
        case 6: // Murderer: deep blood crimson
            return IM_COL32(194, 42, 46, 255);
        case 7: // Invulnerable: sanctuary burnished amber-gold
            return IM_COL32(214, 166, 56, 255);
        default:
            return ThemePalette::BurnishedBrass;
    }
}

ImU32 RarityBorderColor(ItemRarity rarity)
{
    switch (rarity)
    {
        case ItemRarity::Common:
            return IM_COL32(158, 146, 126, 238);
        case ItemRarity::Uncommon:
            return IM_COL32(74, 198, 102, 248);
        case ItemRarity::Rare:
            return IM_COL32(82, 154, 246, 248);
        case ItemRarity::Epic:
            return IM_COL32(182, 102, 242, 252);
        case ItemRarity::Legendary:
            return IM_COL32(242, 158, 48, 255);
        case ItemRarity::Artifact:
            return IM_COL32(244, 208, 108, 255);
        default:
            return ThemePalette::BurnishedBrass;
    }
}

ImU32 RarityBannerTint(ItemRarity rarity)
{
    switch (rarity)
    {
        case ItemRarity::Common:
            return IM_COL32(142, 114, 76, 255);
        case ItemRarity::Uncommon:
            return IM_COL32(52, 164, 82, 255);
        case ItemRarity::Rare:
            return IM_COL32(58, 122, 212, 255);
        case ItemRarity::Epic:
            return IM_COL32(148, 76, 208, 255);
        case ItemRarity::Legendary:
            return IM_COL32(216, 126, 36, 255);
        case ItemRarity::Artifact:
            return IM_COL32(224, 178, 72, 255);
        default:
            return ThemePalette::BurnishedBrass;
    }
}

void ApplyGothicStyle(ImGuiStyle *dst, float scale)
{
    ImGuiStyle &style = (dst != nullptr) ? *dst : ImGui::GetStyle();
    const float prevFontScaleMain = style.FontScaleMain;
    const float prevFontScaleDpi = style.FontScaleDpi;

    // Build cleanly on top of Blender BUI metrics, then refine to SOTA 2027 Britannia stonework.
    bui::StyleBlender(&style, scale > 0.0f ? scale : 1.0f);

    if (prevFontScaleMain > 0.0f)
    {
        style.FontScaleMain = prevFontScaleMain;
    }
    if (prevFontScaleDpi > 0.0f)
    {
        style.FontScaleDpi = prevFontScaleDpi;
    }

    style.WindowPadding = ImVec2(12.0f, 10.0f);
    style.WindowRounding = 4.0f;
    style.WindowBorderSize = 1.5f;
    style.WindowTitleAlign = ImVec2(0.02f, 0.5f);
    style.ChildRounding = 3.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupRounding = 4.0f;
    style.PopupBorderSize = 1.5f;
    style.FramePadding = ImVec2(7.0f, 4.0f);
    style.FrameRounding = 3.0f;
    style.FrameBorderSize = 1.0f;
    style.GrabRounding = 2.5f;
    style.GrabMinSize = 10.0f;
    style.TabRounding = 3.0f;
    style.ScrollbarSize = 12.0f;
    style.ScrollbarRounding = 3.0f;
    style.ItemSpacing = ImVec2(7.0f, 5.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);

    ImVec4 *c = style.Colors;
    c[ImGuiCol_Text] = ColorU32ToVec4(ThemePalette::ParchmentText);
    c[ImGuiCol_TextDisabled] = ColorU32ToVec4(ThemePalette::MutedAshText);
    c[ImGuiCol_WindowBg] = ColorU32ToVec4(ThemePalette::ObsidianBg);
    c[ImGuiCol_ChildBg] = ColorU32ToVec4(ThemePalette::SlotWellBg);
    c[ImGuiCol_PopupBg] = ColorU32ToVec4(ThemePalette::ObsidianPanel);
    c[ImGuiCol_Border] = ColorU32ToVec4(ThemePalette::BurnishedBrass);
    c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.72f);

    // Recessed obsidian stone input wells
    c[ImGuiCol_FrameBg] = ImVec4(0.055f, 0.047f, 0.044f, 0.97f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.145f, 0.112f, 0.082f, 0.98f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.215f, 0.160f, 0.102f, 1.0f);

    // Burnished header titlebars
    c[ImGuiCol_TitleBg] = ImVec4(0.085f, 0.070f, 0.058f, 0.98f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.155f, 0.122f, 0.086f, 0.99f);
    c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.070f, 0.058f, 0.048f, 0.92f);

    // Brass / filigree interactive accents
    c[ImGuiCol_CheckMark] = ColorU32ToVec4(ThemePalette::HighlightGild);
    c[ImGuiCol_SliderGrab] = ColorU32ToVec4(ThemePalette::FiligreeGold);
    c[ImGuiCol_SliderGrabActive] = ColorU32ToVec4(ThemePalette::HighlightGild);

    c[ImGuiCol_Button] = ImVec4(0.135f, 0.106f, 0.082f, 0.96f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.245f, 0.186f, 0.122f, 0.98f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.340f, 0.248f, 0.142f, 1.0f);

    c[ImGuiCol_Header] = ImVec4(0.185f, 0.142f, 0.096f, 0.94f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.290f, 0.218f, 0.136f, 0.97f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.390f, 0.288f, 0.162f, 1.0f);

    c[ImGuiCol_Tab] = ImVec4(0.105f, 0.084f, 0.068f, 0.95f);
    c[ImGuiCol_TabHovered] = ImVec4(0.250f, 0.188f, 0.120f, 0.98f);
    c[ImGuiCol_TabSelected] = ImVec4(0.280f, 0.208f, 0.128f, 1.0f);
    c[ImGuiCol_TabSelectedOverline] = ColorU32ToVec4(ThemePalette::FiligreeGold);

    c[ImGuiCol_Separator] = ColorU32ToVec4(ThemePalette::AgedBronzeDim);
    c[ImGuiCol_SeparatorHovered] = ColorU32ToVec4(ThemePalette::FiligreeGold);
    c[ImGuiCol_SeparatorActive] = ColorU32ToVec4(ThemePalette::HighlightGild);

    c[ImGuiCol_ResizeGrip] = ColorU32ToVec4(WithAlpha(ThemePalette::AgedBronze, 120));
    c[ImGuiCol_ResizeGripHovered] = ColorU32ToVec4(ThemePalette::FiligreeGold);
    c[ImGuiCol_ResizeGripActive] = ColorU32ToVec4(ThemePalette::HighlightGild);

    c[ImGuiCol_ScrollbarBg] = ImVec4(0.045f, 0.038f, 0.035f, 0.80f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.310f, 0.238f, 0.152f, 0.88f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.460f, 0.352f, 0.212f, 0.96f);
    c[ImGuiCol_ScrollbarGrabActive] = ColorU32ToVec4(ThemePalette::FiligreeGold);
    c[ImGuiCol_TextSelectedBg] = ColorU32ToVec4(WithAlpha(ThemePalette::BurnishedBrass, 96));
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

void DrawDropShadow(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float rounding,
    float spread,
    float intensity)
{
    if (dl == nullptr || spread <= 0.5f || intensity <= 0.01f)
    {
        return;
    }

    const float pad = spread + 6.0f;
    dl->PushClipRect(
        ImVec2(pMin.x - pad, pMin.y - pad),
        ImVec2(pMax.x + pad, pMax.y + pad + 4.0f),
        false);

    // 4 expanding hollow shadow halos strictly outside [pMin, pMax] with a slight downward cast.
    static const float kLayerExpands[4] = { 1.5f, 4.0f, 7.0f, 10.5f };
    static const float kLayerThick[4] = { 2.5f, 3.0f, 3.5f, 4.0f };
    static const float kLayerAlpha[4] = { 118.0f, 74.0f, 40.0f, 18.0f };

    const float scale = spread / 10.0f;
    for (int i = 3; i >= 0; --i)
    {
        const float exp = kLayerExpands[i] * scale;
        const float yShift = 1.5f * scale + static_cast<float>(i) * 0.45f;
        const uint8_t alpha = static_cast<uint8_t>(
            std::min(220.0f, std::max(0.0f, kLayerAlpha[i] * intensity)));
        dl->AddRect(
            ImVec2(pMin.x - exp, pMin.y - exp * 0.7f + yShift),
            ImVec2(pMax.x + exp, pMax.y + exp + yShift),
            IM_COL32(0, 0, 0, alpha),
            rounding + exp * 0.65f,
            kLayerThick[i] * scale);
    }

    dl->PopClipRect();
}

void DrawCornerFiligree(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 metalCol,
    ImU32 shadowCol,
    float armLen,
    bool drawFinials)
{
    if (dl == nullptr)
    {
        return;
    }
    const float w = pMax.x - pMin.x;
    const float h = pMax.y - pMin.y;
    if (w < 20.0f || h < 18.0f)
    {
        return;
    }

    const float arm = std::min(armLen, std::min(w * 0.24f, h * 0.28f));
    if (arm < 5.0f)
    {
        return;
    }

    const ImU32 gildCol = BlendColor(metalCol, ThemePalette::HighlightGild, 0.35f);
    const ImU32 innerTickCol = WithAlpha(metalCol, 195);

    const float x0 = std::floor(pMin.x) + 0.5f;
    const float y0 = std::floor(pMin.y) + 0.5f;
    const float x1 = std::floor(pMax.x) - 0.5f;
    const float y1 = std::floor(pMax.y) - 0.5f;

    dl->PushClipRect(
        ImVec2(pMin.x - 6.0f, pMin.y - 6.0f),
        ImVec2(pMax.x + 6.0f, pMax.y + 6.0f),
        false);

    auto drawCorner = [&](float cx, float cy, float dx, float dy) {
        // Outer wrought-iron shadow backing
        const ImVec2 shadowPts[3] = {
            ImVec2(cx + dx * arm, cy + dy * 1.0f),
            ImVec2(cx + dx * 1.0f, cy + dy * 1.0f),
            ImVec2(cx + dx * 1.0f, cy + dy * arm)
        };
        dl->AddPolyline(shadowPts, 3, WithAlpha(shadowCol, 220), 3.4f);

        // Primary engraved burnished brass L-bracket
        const ImVec2 mainPts[3] = {
            ImVec2(cx + dx * arm, cy),
            ImVec2(cx, cy),
            ImVec2(cx, cy + dy * arm)
        };
        dl->AddPolyline(mainPts, 3, metalCol, 2.0f);

        // Inner gilded filigree highlight step
        const float innerArm = arm * 0.58f;
        const ImVec2 stepPts[3] = {
            ImVec2(cx + dx * innerArm, cy + dy * 2.5f),
            ImVec2(cx + dx * 2.5f, cy + dy * 2.5f),
            ImVec2(cx + dx * 2.5f, cy + dy * innerArm)
        };
        dl->AddPolyline(stepPts, 3, innerTickCol, 1.0f);

        // Corner diamond stud rivet
        DrawDiamondFilled(
            dl,
            cx + dx * 2.5f,
            cy + dy * 2.5f,
            2.4f,
            2.4f,
            gildCol,
            WithAlpha(shadowCol, 210));
    };

    drawCorner(x0, y0, 1.0f, 1.0f);
    drawCorner(x1, y0, -1.0f, 1.0f);
    drawCorner(x0, y1, 1.0f, -1.0f);
    drawCorner(x1, y1, -1.0f, -1.0f);

    if (drawFinials && w >= 96.0f)
    {
        const float midX = std::floor((x0 + x1) * 0.5f) + 0.5f;
        const float whisker = std::min(16.0f, w * 0.10f);

        // Top centered runic diamond finial + flanking filigree whiskers
        dl->AddLine(
            ImVec2(midX - whisker, y0),
            ImVec2(midX + whisker, y0),
            WithAlpha(gildCol, 210),
            1.5f);
        DrawDiamondFilled(dl, midX, y0, 4.4f, 3.2f, metalCol, shadowCol);
        DrawDiamondFilled(dl, midX, y0, 2.0f, 1.5f, gildCol);

        // Bottom centered diamond finial
        dl->AddLine(
            ImVec2(midX - whisker * 0.8f, y1),
            ImVec2(midX + whisker * 0.8f, y1),
            WithAlpha(metalCol, 185),
            1.2f);
        DrawDiamondFilled(dl, midX, y1, 3.8f, 2.8f, metalCol, shadowCol);
        DrawDiamondFilled(dl, midX, y1, 1.6f, 1.2f, gildCol);
    }

    dl->PopClipRect();
}

void DrawOrnatePanel(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 accentCol,
    float rounding,
    bool withShadow,
    bool withFiligree,
    bool withFinials)
{
    if (dl == nullptr)
    {
        return;
    }

    const float w = pMax.x - pMin.x;
    const float h = pMax.y - pMin.y;
    if (w <= 4.0f || h <= 4.0f)
    {
        return;
    }

    if (withShadow)
    {
        DrawDropShadow(dl, pMin, pMax, rounding, 10.0f, 1.0f);
    }

    // 1) Base rounded obsidian silhouette + 2-stage carved stone vertical gradient
    dl->AddRectFilled(pMin, pMax, ThemePalette::StoneSurfaceBot, rounding);

    const float midY = pMin.y + h * 0.42f;
    const ImVec2 innerMin(pMin.x + 1.5f, pMin.y + 1.5f);
    const ImVec2 innerMax(pMax.x - 1.5f, pMax.y - 1.5f);
    const ImU32 topTint = BlendColor(ThemePalette::StoneSurfaceTop, accentCol, 0.08f);
    dl->AddRectFilledMultiColor(
        innerMin,
        ImVec2(innerMax.x, midY),
        topTint,
        topTint,
        ThemePalette::StoneSurfaceMid,
        ThemePalette::StoneSurfaceMid);
    dl->AddRectFilledMultiColor(
        ImVec2(innerMin.x, midY),
        innerMax,
        ThemePalette::StoneSurfaceMid,
        ThemePalette::StoneSurfaceMid,
        ThemePalette::StoneSurfaceBot,
        ThemePalette::StoneSurfaceBot);

    // Subtle top stone sheen & deeper bottom vignette
    if (h > 14.0f)
    {
        dl->AddLine(
            ImVec2(pMin.x + 3.0f, pMin.y + 2.5f),
            ImVec2(pMax.x - 3.0f, pMin.y + 2.5f),
            ThemePalette::InnerBevelLight,
            1.0f);
        dl->AddLine(
            ImVec2(pMin.x + 3.0f, pMax.y - 2.5f),
            ImVec2(pMax.x - 3.0f, pMax.y - 2.5f),
            ThemePalette::InnerBevelDark,
            1.0f);
    }

    // Subtle inset carved stone hairline channel (3.5px inside perimeter)
    if (w > 24.0f && h > 24.0f)
    {
        dl->AddRect(
            ImVec2(pMin.x + 3.5f, pMin.y + 3.5f),
            ImVec2(pMax.x - 3.5f, pMax.y - 3.5f),
            WithAlpha(accentCol, 52),
            std::max(1.0f, rounding - 1.5f),
            1.0f);
    }

    // 2) Layered 3-tone metallic border:
    //    outer dark iron shadow (1px) -> antique brass/accent main frame (1.6px) -> inner bevel (1px)
    const ImU32 frameCol = BlendColor(ThemePalette::BurnishedBrass, accentCol, 0.48f);
    const ImU32 metalHighlight = BlendColor(ThemePalette::FiligreeGold, accentCol, 0.35f);

    dl->AddRect(
        ImVec2(pMin.x - 0.5f, pMin.y - 0.5f),
        ImVec2(pMax.x + 0.5f, pMax.y + 0.5f),
        ThemePalette::WroughtIron,
        rounding + 0.5f,
        1.5f);
    dl->AddRect(pMin, pMax, frameCol, rounding, 1.6f);
    if (w > 10.0f && h > 10.0f)
    {
        dl->AddRect(
            ImVec2(pMin.x + 1.5f, pMin.y + 1.5f),
            ImVec2(pMax.x - 1.5f, pMax.y - 1.5f),
            WithAlpha(ThemePalette::WroughtIron, 165),
            std::max(1.0f, rounding - 1.0f),
            1.0f);
    }

    // 3) Ornate engraved corner brackets & centered finials
    if (withFiligree)
    {
        DrawCornerFiligree(
            dl,
            pMin,
            pMax,
            metalHighlight,
            ThemePalette::WroughtIron,
            11.0f,
            withFinials);
    }
}

void DrawOrnateWindowChrome(
    ImDrawList *dl,
    const ImVec2 &winPos,
    const ImVec2 &winSize,
    ImU32 accentCol,
    bool withFiligree,
    bool withFinials,
    bool withShadow)
{
    if (dl == nullptr || winSize.x <= 8.0f || winSize.y <= 8.0f)
    {
        return;
    }

    const ImVec2 pMin = winPos;
    const ImVec2 pMax(winPos.x + winSize.x, winPos.y + winSize.y);
    const float rounding = ImGui::GetStyle().WindowRounding;

    if (withShadow)
    {
        DrawDropShadow(dl, pMin, pMax, rounding, 10.0f, 0.95f);
    }

    const ImU32 frameCol = BlendColor(ThemePalette::BurnishedBrass, accentCol, 0.45f);
    const ImU32 metalHighlight = BlendColor(ThemePalette::FiligreeGold, accentCol, 0.35f);

    // Expand clip slightly so the perimeter shadow & finials never clip on the window boundary.
    dl->PushClipRect(
        ImVec2(pMin.x - 6.0f, pMin.y - 6.0f),
        ImVec2(pMax.x + 6.0f, pMax.y + 6.0f),
        false);

    // Subtle warm top inner highlight & lower shadow lip (non-occluding)
    dl->AddLine(
        ImVec2(pMin.x + 4.0f, pMin.y + 2.0f),
        ImVec2(pMax.x - 4.0f, pMin.y + 2.0f),
        ThemePalette::InnerBevelLight,
        1.0f);
    dl->AddLine(
        ImVec2(pMin.x + 4.0f, pMax.y - 2.0f),
        ImVec2(pMax.x - 4.0f, pMax.y - 2.0f),
        ThemePalette::InnerBevelDark,
        1.0f);

    // 3-tone wrought iron + burnished brass + inner recessed channel
    dl->AddRect(
        ImVec2(pMin.x - 0.5f, pMin.y - 0.5f),
        ImVec2(pMax.x + 0.5f, pMax.y + 0.5f),
        ThemePalette::WroughtIron,
        rounding + 0.5f,
        1.5f);
    dl->AddRect(pMin, pMax, frameCol, rounding, 1.6f);
    dl->AddRect(
        ImVec2(pMin.x + 1.5f, pMin.y + 1.5f),
        ImVec2(pMax.x - 1.5f, pMax.y - 1.5f),
        WithAlpha(ThemePalette::WroughtIron, 150),
        std::max(1.0f, rounding - 1.0f),
        1.0f);

    dl->PopClipRect();

    if (withFiligree)
    {
        DrawCornerFiligree(
            dl,
            pMin,
            pMax,
            metalHighlight,
            ThemePalette::WroughtIron,
            11.0f,
            withFinials);
    }
}

void DrawOrnateHeaderBanner(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 accentCol,
    const char *title,
    const char *subtitle,
    ImU32 titleCol)
{
    if (dl == nullptr || pMax.x - pMin.x <= 4.0f || pMax.y - pMin.y <= 4.0f)
    {
        return;
    }

    // Rich horizontal & vertical tinted medieval banner wash
    const ImU32 ul = WithAlpha(BlendColor(ThemePalette::StoneHeaderTop, accentCol, 0.30f), 246);
    const ImU32 ur = WithAlpha(BlendColor(ThemePalette::StoneHeaderTop, accentCol, 0.14f), 238);
    const ImU32 bl = WithAlpha(BlendColor(ThemePalette::StoneHeaderBot, accentCol, 0.18f), 236);
    const ImU32 br = WithAlpha(BlendColor(ThemePalette::StoneHeaderBot, accentCol, 0.06f), 224);

    dl->AddRectFilledMultiColor(pMin, pMax, ul, ur, br, bl);

    // Subtle upper gilded highlight along banner crown
    dl->AddLine(
        ImVec2(pMin.x + 1.0f, pMin.y + 0.5f),
        ImVec2(pMax.x - 1.0f, pMin.y + 0.5f),
        WithAlpha(BlendColor(ThemePalette::HighlightGild, accentCol, 0.35f), 88),
        1.0f);

    // Subtle metallic bottom rule anchoring the header band
    const float midX = (pMin.x + pMax.x) * 0.5f;
    const ImU32 edgeLine = WithAlpha(accentCol, 56);
    const ImU32 midLine = WithAlpha(BlendColor(ThemePalette::FiligreeGold, accentCol, 0.45f), 196);
    dl->AddRectFilledMultiColor(
        ImVec2(pMin.x, pMax.y - 1.0f),
        ImVec2(midX, pMax.y),
        edgeLine,
        midLine,
        midLine,
        edgeLine);
    dl->AddRectFilledMultiColor(
        ImVec2(midX, pMax.y - 1.0f),
        ImVec2(pMax.x, pMax.y),
        midLine,
        edgeLine,
        edgeLine,
        midLine);

    if (title != nullptr && title[0] != '\0')
    {
        const float textX = pMin.x + 10.0f;
        const bool hasSub = (subtitle != nullptr && subtitle[0] != '\0');
        const float titleScale = 1.06f;
        const ImVec2 titleSz = CalcScaledTextSize(title, titleScale);
        const float textY = hasSub
                                ? (pMin.y + 4.0f)
                                : (pMin.y + (pMax.y - pMin.y - titleSz.y) * 0.5f);
        DrawScaledShadowedText(dl, ImVec2(textX, textY), titleCol, title, titleScale);
        if (hasSub)
        {
            DrawScaledShadowedText(
                dl,
                ImVec2(textX, textY + titleSz.y + 1.0f),
                ThemePalette::MutedAshText,
                subtitle,
                0.90f);
        }
    }
}

void DrawOrnateDivider(
    ImDrawList *dl,
    float xMin,
    float xMax,
    float y,
    ImU32 lineCol,
    ImU32 diamondCol)
{
    if (dl == nullptr || xMax - xMin < 16.0f)
    {
        return;
    }

    const float sy = std::floor(y) + 0.5f;
    const float midX = std::floor((xMin + xMax) * 0.5f) + 0.5f;
    const float gap = 8.0f;

    const ImU32 edgeFade = WithAlpha(lineCol, 28);
    const ImU32 midTone = WithAlpha(lineCol, 218);
    const ImU32 shadowTone = IM_COL32(0, 0, 0, 155);

    if (midX - gap > xMin + 4.0f)
    {
        // Left tapered rule + drop shadow
        dl->AddLine(ImVec2(xMin + 2.0f, sy + 1.0f), ImVec2(midX - gap, sy + 1.0f), shadowTone, 1.0f);
        dl->AddRectFilledMultiColor(
            ImVec2(xMin, sy - 0.5f),
            ImVec2(midX - gap, sy + 0.7f),
            edgeFade,
            midTone,
            midTone,
            edgeFade);
        // Subtle vertical flanking tick
        dl->AddLine(
            ImVec2(midX - gap - 1.5f, sy - 2.0f),
            ImVec2(midX - gap - 1.5f, sy + 2.0f),
            midTone,
            1.0f);
    }

    if (xMax - 4.0f > midX + gap)
    {
        // Right tapered rule + drop shadow
        dl->AddLine(ImVec2(midX + gap, sy + 1.0f), ImVec2(xMax - 2.0f, sy + 1.0f), shadowTone, 1.0f);
        dl->AddRectFilledMultiColor(
            ImVec2(midX + gap, sy - 0.5f),
            ImVec2(xMax, sy + 0.7f),
            midTone,
            edgeFade,
            edgeFade,
            midTone);
        // Subtle vertical flanking tick
        dl->AddLine(
            ImVec2(midX + gap + 1.5f, sy - 2.0f),
            ImVec2(midX + gap + 1.5f, sy + 2.0f),
            midTone,
            1.0f);
    }

    // Centered runic diamond (◆)
    const ImU32 coreHighlight = BlendColor(diamondCol, ThemePalette::HighlightGild, 0.45f);
    DrawDiamondFilled(dl, midX, sy, 4.2f, 3.0f, diamondCol, ThemePalette::WroughtIron);
    DrawDiamondFilled(dl, midX, sy, 1.8f, 1.3f, coreHighlight);
}

void OrnateSeparator(ImU32 accentCol, float vPad)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const float availW = ImGui::GetContentRegionAvail().x;
    const float totalH = std::max(6.0f, vPad * 2.0f);
    if (dl != nullptr && availW >= 24.0f)
    {
        const ImU32 diamondCol = BlendColor(ThemePalette::FiligreeGold, accentCol, 0.35f);
        DrawOrnateDivider(dl, cursor.x, cursor.x + availW, cursor.y + totalH * 0.5f, accentCol, diamondCol);
    }
    ImGui::Dummy(ImVec2(std::max(1.0f, availW), totalH));
}

void DrawOrnateSectionHeader(const char *label, ImU32 accentCol)
{
    if (label == nullptr || label[0] == '\0')
    {
        return;
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const float availW = ImGui::GetContentRegionAvail().x;
    const float scale = 0.94f;
    const ImVec2 textSz = CalcScaledTextSize(label, scale);
    const float rowH = textSz.y + 4.0f;

    if (dl != nullptr)
    {
        const float cy = std::floor(cursor.y + rowH * 0.5f) + 0.5f;
        const ImU32 diamondCol = BlendColor(ThemePalette::FiligreeGold, accentCol, 0.40f);
        DrawDiamondFilled(dl, cursor.x + 4.0f, cy, 3.4f, 3.4f, diamondCol, ThemePalette::WroughtIron);

        const float textX = cursor.x + 12.0f;
        const float textY = cursor.y + (rowH - textSz.y) * 0.5f;
        DrawScaledShadowedText(dl, ImVec2(textX, textY), diamondCol, label, scale);

        const float ruleStart = textX + textSz.x + 8.0f;
        const float ruleEnd = cursor.x + availW;
        if (ruleEnd - ruleStart > 12.0f)
        {
            dl->AddRectFilledMultiColor(
                ImVec2(ruleStart, cy - 0.5f),
                ImVec2(ruleEnd, cy + 0.6f),
                WithAlpha(accentCol, 170),
                WithAlpha(accentCol, 16),
                WithAlpha(accentCol, 16),
                WithAlpha(accentCol, 170));
        }
    }

    ImGui::Dummy(ImVec2(std::max(1.0f, availW), rowH));
}

void DrawOrnateSlotWell(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    ImU32 rarityAccent,
    bool hovered,
    bool active,
    bool selected,
    float rounding)
{
    if (dl == nullptr || pMax.x - pMin.x <= 4.0f || pMax.y - pMin.y <= 4.0f)
    {
        return;
    }

    const bool hasRarity = (ExtractA(rarityAccent) > 0u);
    ImU32 wellTop = ThemePalette::RecessedWellTop;
    ImU32 wellBot = ThemePalette::RecessedWellBot;

    if (active)
    {
        wellTop = IM_COL32(36, 26, 16, 250);
        wellBot = IM_COL32(62, 44, 24, 252);
    }
    else if (selected)
    {
        wellTop = IM_COL32(28, 21, 14, 250);
        wellBot = IM_COL32(48, 36, 22, 250);
    }
    else if (hovered)
    {
        wellTop = IM_COL32(24, 19, 14, 248);
        wellBot = IM_COL32(42, 32, 22, 248);
    }

    // Base recessed well fill
    dl->AddRectFilled(pMin, pMax, wellBot, rounding);
    dl->AddRectFilledMultiColor(
        ImVec2(pMin.x + 1.0f, pMin.y + 1.0f),
        ImVec2(pMax.x - 1.0f, pMax.y - 1.0f),
        wellTop,
        wellTop,
        wellBot,
        wellBot);

    // Optional rarity corner radiance wash inside the well
    if (hasRarity)
    {
        const ImU32 glowStrong = WithAlpha(rarityAccent, hovered ? 56 : 36);
        const ImU32 glowSoft = WithAlpha(rarityAccent, 6);
        dl->AddRectFilledMultiColor(
            ImVec2(pMin.x + 1.5f, pMin.y + 1.5f),
            ImVec2(pMax.x - 1.5f, pMax.y - 1.5f),
            glowStrong,
            glowSoft,
            WithAlpha(rarityAccent, hovered ? 32 : 18),
            glowSoft);
    }

    // Carved depth bevel: deep top/left inner shadow + warm bottom/right catchlight
    dl->AddLine(
        ImVec2(pMin.x + 2.0f, pMin.y + 1.5f),
        ImVec2(pMax.x - 2.0f, pMin.y + 1.5f),
        IM_COL32(0, 0, 0, 200),
        1.5f);
    dl->AddLine(
        ImVec2(pMin.x + 1.5f, pMin.y + 2.0f),
        ImVec2(pMin.x + 1.5f, pMax.y - 2.0f),
        IM_COL32(0, 0, 0, 175),
        1.5f);
    dl->AddLine(
        ImVec2(pMin.x + 2.0f, pMax.y - 1.5f),
        ImVec2(pMax.x - 2.0f, pMax.y - 1.5f),
        WithAlpha(ThemePalette::BurnishedBrass, hovered ? 110 : 52),
        1.0f);
    dl->AddLine(
        ImVec2(pMax.x - 1.5f, pMin.y + 2.0f),
        ImVec2(pMax.x - 1.5f, pMax.y - 2.0f),
        WithAlpha(ThemePalette::BurnishedBrass, hovered ? 95 : 42),
        1.0f);

    // Metallic rim frame
    ImU32 borderCol = hasRarity ? BlendColor(ThemePalette::AgedBronze, rarityAccent, 0.72f)
                                : ThemePalette::AgedBronzeDim;
    float thickness = 1.15f;
    if (selected || active)
    {
        borderCol = ThemePalette::BrightGold;
        thickness = 1.85f;
    }
    else if (hovered)
    {
        borderCol = hasRarity ? BlendColor(rarityAccent, ThemePalette::BrightGold, 0.45f)
                              : ThemePalette::FiligreeGold;
        thickness = 1.65f;
    }

    dl->AddRect(pMin, pMax, borderCol, rounding, thickness);

    // Subtle 4-corner brass ticks on hover/selection, or rarity corner jewel pip
    if (hovered || selected || active)
    {
        const float tick = std::min(5.0f, (pMax.x - pMin.x) * 0.16f);
        const ImU32 tickCol = ThemePalette::HighlightGild;
        dl->AddLine(ImVec2(pMin.x, pMin.y + tick), ImVec2(pMin.x, pMin.y), tickCol, 1.6f);
        dl->AddLine(ImVec2(pMin.x, pMin.y), ImVec2(pMin.x + tick, pMin.y), tickCol, 1.6f);
        dl->AddLine(ImVec2(pMax.x - tick, pMin.y), ImVec2(pMax.x, pMin.y), tickCol, 1.6f);
        dl->AddLine(ImVec2(pMax.x, pMin.y), ImVec2(pMax.x, pMin.y + tick), tickCol, 1.6f);
        dl->AddLine(ImVec2(pMin.x, pMax.y - tick), ImVec2(pMin.x, pMax.y), tickCol, 1.6f);
        dl->AddLine(ImVec2(pMin.x, pMax.y), ImVec2(pMin.x + tick, pMax.y), tickCol, 1.6f);
        dl->AddLine(ImVec2(pMax.x - tick, pMax.y), ImVec2(pMax.x, pMax.y), tickCol, 1.6f);
        dl->AddLine(ImVec2(pMax.x, pMax.y - tick), ImVec2(pMax.x, pMax.y), tickCol, 1.6f);
    }
    else if (hasRarity && (pMax.x - pMin.x) >= 28.0f)
    {
        DrawDiamondFilled(
            dl,
            pMax.x - 5.5f,
            pMin.y + 5.5f,
            2.4f,
            2.4f,
            rarityAccent,
            ThemePalette::WroughtIron);
    }
}

void DrawOrnateQuantityPill(
    ImDrawList *dl,
    const ImVec2 &slotMax,
    const char *countText,
    ImU32 textCol)
{
    if (dl == nullptr || countText == nullptr || countText[0] == '\0')
    {
        return;
    }

    const float scale = 0.86f;
    const ImVec2 textSz = CalcScaledTextSize(countText, scale);
    const float padX = 4.0f;
    const float padY = 1.0f;
    const ImVec2 pillMax(slotMax.x - 2.0f, slotMax.y - 2.0f);
    const ImVec2 pillMin(
        std::floor(pillMax.x - textSz.x - padX * 2.0f),
        std::floor(pillMax.y - textSz.y - padY * 2.0f));

    dl->AddRectFilled(pillMin, pillMax, IM_COL32(8, 7, 6, 224), 2.5f);
    dl->AddRect(pillMin, pillMax, WithAlpha(ThemePalette::AgedBronzeDim, 175), 2.5f, 1.0f);
    DrawScaledShadowedText(
        dl,
        ImVec2(pillMin.x + padX, pillMin.y + padY),
        textCol,
        countText,
        scale);
}

void DrawOrnateBar(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    float fraction,
    ImU32 fillBottom,
    ImU32 fillTop,
    ImU32 frameCol,
    const char *labelText,
    bool showTicks,
    bool showEndCaps)
{
    if (dl == nullptr || pMax.x - pMin.x <= 6.0f || pMax.y - pMin.y <= 4.0f)
    {
        return;
    }

    const float f = ClampFraction(fraction);
    const float h = pMax.y - pMin.y;
    const float rounding = 3.0f;

    // 1) Sunken dark iron trough with recessed inner shadow
    dl->AddRectFilled(pMin, pMax, ThemePalette::RecessedWellTop, rounding);
    dl->AddRectFilledMultiColor(
        ImVec2(pMin.x + 1.5f, pMin.y + 1.5f),
        ImVec2(pMax.x - 1.5f, pMax.y - 1.5f),
        IM_COL32(6, 5, 5, 250),
        IM_COL32(6, 5, 5, 250),
        IM_COL32(18, 15, 14, 245),
        IM_COL32(18, 15, 14, 245));

    // 2) Two-band jewel glossy liquid fill
    const float innerPad = 2.0f;
    const float innerW = std::max(0.0f, (pMax.x - pMin.x) - innerPad * 2.0f);
    const float fillW = innerW * f;
    if (fillW > 0.75f)
    {
        const ImVec2 fMin(pMin.x + innerPad, pMin.y + innerPad);
        const ImVec2 fMax(pMin.x + innerPad + fillW, pMax.y - innerPad);
        const float midY = fMin.y + (fMax.y - fMin.y) * 0.46f;

        const ImU32 glossyTop = BlendColor(fillTop, ThemePalette::HighlightGild, 0.24f);
        const ImU32 deepBot = BlendColor(fillBottom, ThemePalette::WroughtIron, 0.22f);

        // Upper glossy half
        dl->AddRectFilledMultiColor(
            fMin,
            ImVec2(fMax.x, midY),
            glossyTop,
            glossyTop,
            fillTop,
            fillTop);
        // Lower jewel-depth half
        dl->AddRectFilledMultiColor(
            ImVec2(fMin.x, midY),
            fMax,
            fillBottom,
            fillBottom,
            deepBot,
            deepBot);

        // Bright upper specular ridge
        dl->AddLine(
            ImVec2(fMin.x + 1.0f, fMin.y + 0.5f),
            ImVec2(fMax.x - 1.0f, fMin.y + 0.5f),
            IM_COL32(255, 248, 228, 92),
            1.0f);

        // Luminous leading-edge lip when partially filled
        if (f > 0.02f && f < 0.99f && fillW > 3.0f)
        {
            dl->AddLine(
                ImVec2(fMax.x - 0.5f, fMin.y),
                ImVec2(fMax.x - 0.5f, fMax.y),
                IM_COL32(255, 246, 220, 155),
                1.5f);
        }
    }

    // 3) Subtle engraved quartile notch ticks (25%, 50%, 75%)
    if (showTicks && innerW >= 64.0f && h >= 12.0f)
    {
        const float tickTop = pMin.y + 2.0f;
        const float tickBot = pMax.y - 2.0f;
        for (int q = 1; q <= 3; ++q)
        {
            const float tx = std::floor(pMin.x + innerPad + innerW * (0.25f * static_cast<float>(q))) + 0.5f;
            const bool isHalf = (q == 2);
            const float inset = isHalf ? 1.0f : (h * 0.22f);
            dl->AddLine(
                ImVec2(tx, tickTop + inset),
                ImVec2(tx, tickBot - inset),
                IM_COL32(8, 6, 5, isHalf ? 145 : 105),
                1.2f);
            dl->AddLine(
                ImVec2(tx + 1.0f, tickTop + inset),
                ImVec2(tx + 1.0f, tickBot - inset),
                IM_COL32(250, 228, 178, isHalf ? 48 : 28),
                1.0f);
        }
    }

    // 4) Recessed trough top shadow & 3-layer metallic rim
    dl->AddLine(
        ImVec2(pMin.x + 2.0f, pMin.y + 1.5f),
        ImVec2(pMax.x - 2.0f, pMin.y + 1.5f),
        IM_COL32(0, 0, 0, 140),
        1.0f);

    dl->AddRect(
        ImVec2(pMin.x - 0.5f, pMin.y - 0.5f),
        ImVec2(pMax.x + 0.5f, pMax.y + 0.5f),
        ThemePalette::WroughtIron,
        rounding + 0.5f,
        1.5f);
    dl->AddRect(pMin, pMax, frameCol, rounding, 1.45f);

    // 5) Metallic end-cap diamond rivets
    if (showEndCaps && h >= 14.0f)
    {
        const float cy = (pMin.y + pMax.y) * 0.5f;
        const ImU32 capCol = BlendColor(ThemePalette::FiligreeGold, frameCol, 0.35f);
        DrawDiamondFilled(dl, pMin.x + 1.0f, cy, 2.6f, 2.6f, capCol, ThemePalette::WroughtIron);
        DrawDiamondFilled(dl, pMax.x - 1.0f, cy, 2.6f, 2.6f, capCol, ThemePalette::WroughtIron);
    }

    // 6) Shadowed crisp centered label
    if (labelText != nullptr && labelText[0] != '\0')
    {
        const ImVec2 center((pMin.x + pMax.x) * 0.5f, (pMin.y + pMax.y) * 0.5f);
        const float textScale = (h < 15.0f) ? 0.88f : 0.96f;
        DrawShadowedTextCentered(dl, center, ThemePalette::IvoryTitle, labelText, textScale);
    }
}

ImVec2 CalcOrnateBadgeSize(const char *text, float padX, float padY)
{
    const ImVec2 textSz = CalcScaledTextSize(text, 0.88f);
    return ImVec2(std::ceil(textSz.x + padX * 2.0f), std::ceil(textSz.y + padY * 2.0f));
}

ImVec2 DrawOrnateBadge(
    ImDrawList *dl,
    const ImVec2 &pos,
    const char *text,
    ImU32 accentCol,
    ImU32 textCol,
    float padX,
    float padY)
{
    const float scale = 0.88f;
    const ImVec2 textSz = CalcScaledTextSize(text, scale);
    const ImVec2 sz(std::ceil(textSz.x + padX * 2.0f), std::ceil(textSz.y + padY * 2.0f));

    if (dl == nullptr || text == nullptr || text[0] == '\0')
    {
        return sz;
    }

    const ImVec2 pMin(std::floor(pos.x), std::floor(pos.y));
    const ImVec2 pMax(pMin.x + sz.x, pMin.y + sz.y);

    const ImU32 fillTop = WithAlpha(BlendColor(ThemePalette::StoneSurfaceTop, accentCol, 0.28f), 242);
    const ImU32 fillBot = WithAlpha(BlendColor(ThemePalette::StoneSurfaceBot, accentCol, 0.16f), 246);
    const ImU32 rimCol = BlendColor(ThemePalette::AgedBronze, accentCol, 0.72f);
    const ImU32 resolvedText = (ExtractA(textCol) > 0u)
                                   ? textCol
                                   : BlendColor(accentCol, ThemePalette::IvoryTitle, 0.48f);

    dl->AddRectFilled(pMin, pMax, fillBot, 3.0f);
    dl->AddRectFilledMultiColor(
        ImVec2(pMin.x + 1.0f, pMin.y + 1.0f),
        ImVec2(pMax.x - 1.0f, pMax.y - 1.0f),
        fillTop,
        fillTop,
        fillBot,
        fillBot);
    dl->AddLine(
        ImVec2(pMin.x + 2.0f, pMin.y + 1.0f),
        ImVec2(pMax.x - 2.0f, pMin.y + 1.0f),
        WithAlpha(ThemePalette::HighlightGild, 64),
        1.0f);
    dl->AddRect(pMin, pMax, rimCol, 3.0f, 1.15f);

    DrawScaledShadowedText(
        dl,
        ImVec2(pMin.x + padX, pMin.y + padY),
        resolvedText,
        text,
        scale);

    return sz;
}

void DrawOrnateTab(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    const char *label,
    bool selected,
    bool hovered,
    ImU32 accentCol)
{
    if (dl == nullptr || pMax.x - pMin.x <= 6.0f || pMax.y - pMin.y <= 6.0f)
    {
        return;
    }

    const float rounding = 3.0f;
    ImU32 topBg = ThemePalette::StoneSurfaceTop;
    ImU32 botBg = ThemePalette::StoneSurfaceBot;
    ImU32 borderCol = ThemePalette::AgedBronzeDim;
    ImU32 labelCol = ThemePalette::WarmParchment;

    if (selected)
    {
        topBg = WithAlpha(BlendColor(ThemePalette::StoneHeaderTop, accentCol, 0.24f), 252);
        botBg = WithAlpha(BlendColor(ThemePalette::StoneSurfaceMid, accentCol, 0.14f), 252);
        borderCol = BlendColor(ThemePalette::FiligreeGold, accentCol, 0.45f);
        labelCol = ThemePalette::HighlightGild;
    }
    else if (hovered)
    {
        topBg = IM_COL32(46, 36, 26, 248);
        botBg = IM_COL32(28, 21, 16, 248);
        borderCol = ThemePalette::TarnishedGold;
        labelCol = ThemePalette::IvoryTitle;
    }

    dl->AddRectFilled(pMin, pMax, botBg, rounding);
    dl->AddRectFilledMultiColor(
        ImVec2(pMin.x + 1.0f, pMin.y + 1.0f),
        ImVec2(pMax.x - 1.0f, pMax.y - 1.0f),
        topBg,
        topBg,
        botBg,
        botBg);

    if (selected || hovered)
    {
        dl->AddLine(
            ImVec2(pMin.x + 2.0f, pMin.y + 1.0f),
            ImVec2(pMax.x - 2.0f, pMin.y + 1.0f),
            WithAlpha(ThemePalette::HighlightGild, selected ? 92 : 48),
            1.0f);
    }

    dl->AddRect(pMin, pMax, borderCol, rounding, selected ? 1.4f : 1.0f);

    if (selected)
    {
        // Glowing warm burnished-gold bottom underline bar + centered micro diamond pip
        const float yLine = pMax.y - 1.5f;
        dl->AddRectFilledMultiColor(
            ImVec2(pMin.x + 3.0f, pMax.y - 6.0f),
            ImVec2(pMax.x - 3.0f, pMax.y - 1.0f),
            WithAlpha(accentCol, 0),
            WithAlpha(accentCol, 0),
            WithAlpha(accentCol, 64),
            WithAlpha(accentCol, 64));
        dl->AddLine(
            ImVec2(pMin.x + 3.0f, yLine),
            ImVec2(pMax.x - 3.0f, yLine),
            ThemePalette::HighlightGild,
            2.0f);
        DrawDiamondFilled(
            dl,
            (pMin.x + pMax.x) * 0.5f,
            yLine,
            2.6f,
            2.0f,
            ThemePalette::HighlightGild,
            ThemePalette::WroughtIron);
    }

    if (label != nullptr && label[0] != '\0')
    {
        const ImVec2 center((pMin.x + pMax.x) * 0.5f, (pMin.y + pMax.y) * 0.5f - (selected ? 0.5f : 0.0f));
        dl->PushClipRect(ImVec2(pMin.x + 3.0f, pMin.y + 1.0f), ImVec2(pMax.x - 3.0f, pMax.y - 1.0f), true);
        DrawShadowedTextCentered(dl, center, labelCol, label, 0.94f);
        dl->PopClipRect();
    }
}

void DrawOrnateMedallion(
    ImDrawList *dl,
    const ImVec2 &center,
    float radius,
    ImU32 coreCol,
    ImU32 rimCol,
    bool withCrownTicks)
{
    if (dl == nullptr || radius <= 2.5f)
    {
        return;
    }

    const int segs = 24;
    // Soft ground shadow
    dl->AddCircleFilled(ImVec2(center.x + 0.8f, center.y + 1.2f), radius + 1.2f, IM_COL32(0, 0, 0, 140), segs);
    // Outer wrought-iron bezel backing
    dl->AddCircleFilled(center, radius + 0.8f, ThemePalette::WroughtIron, segs);
    // Dark recessed gemstone socket
    dl->AddCircleFilled(center, radius - 1.2f, ThemePalette::RecessedWellTop, segs);

    // Jewel-lit colored core
    const float gemR = std::max(1.5f, radius - 2.3f);
    const ImU32 deepCore = BlendColor(coreCol, ThemePalette::WroughtIron, 0.42f);
    const ImU32 brightCore = BlendColor(coreCol, ThemePalette::HighlightGild, 0.32f);
    dl->AddCircleFilled(center, gemR, deepCore, segs);
    dl->AddCircleFilled(
        ImVec2(center.x - gemR * 0.14f, center.y - gemR * 0.16f),
        gemR * 0.78f,
        coreCol,
        segs);
    dl->AddCircleFilled(
        ImVec2(center.x - gemR * 0.30f, center.y - gemR * 0.32f),
        gemR * 0.32f,
        WithAlpha(brightCore, 210),
        12);

    // Sculpted burnished brass outer ring
    dl->AddCircle(center, radius, rimCol, segs, 1.8f);
    dl->AddCircle(center, radius - 1.8f, WithAlpha(ThemePalette::WroughtIron, 190), segs, 1.0f);

    if (withCrownTicks && radius >= 6.5f)
    {
        const ImU32 tickCol = BlendColor(rimCol, ThemePalette::HighlightGild, 0.40f);
        const float rIn = radius - 0.6f;
        const float rOut = radius + 2.0f;
        dl->AddLine(ImVec2(center.x, center.y - rOut), ImVec2(center.x, center.y - rIn), tickCol, 1.4f);
        dl->AddLine(ImVec2(center.x, center.y + rIn), ImVec2(center.x, center.y + rOut), tickCol, 1.4f);
        dl->AddLine(ImVec2(center.x - rOut, center.y), ImVec2(center.x - rIn, center.y), tickCol, 1.4f);
        dl->AddLine(ImVec2(center.x + rIn, center.y), ImVec2(center.x + rOut, center.y), tickCol, 1.4f);
    }
}

void DrawOrnateResizeCue(
    ImDrawList *dl,
    const ImVec2 &winPos,
    const ImVec2 &winSize,
    bool active)
{
    if (dl == nullptr || winSize.x < 40.0f || winSize.y < 40.0f)
    {
        return;
    }

    const float x1 = winPos.x + winSize.x - 4.0f;
    const float y1 = winPos.y + winSize.y - 4.0f;
    const ImU32 lineCol = active ? ThemePalette::HighlightGild : WithAlpha(ThemePalette::AgedBronze, 175);
    const ImU32 shadowCol = IM_COL32(0, 0, 0, 165);

    for (int i = 0; i < 3; ++i)
    {
        const float offset = 3.5f + static_cast<float>(i) * 3.5f;
        dl->AddLine(ImVec2(x1 - offset + 1.0f, y1), ImVec2(x1, y1 - offset + 1.0f), shadowCol, 1.3f);
        dl->AddLine(ImVec2(x1 - offset, y1), ImVec2(x1, y1 - offset), lineCol, 1.2f);
    }
}

void DrawOrnateEdgeHighlight(
    ImDrawList *dl,
    const ImVec2 &pMin,
    const ImVec2 &pMax,
    bool active)
{
    if (dl == nullptr)
    {
        return;
    }

    const ImU32 glowCol = active
                              ? WithAlpha(ThemePalette::HighlightGild, 220)
                              : WithAlpha(ThemePalette::FiligreeGold, 150);
    dl->AddRectFilled(pMin, pMax, glowCol, 1.5f);
}

void DrawOrnateTooltipPopupChrome(ImDrawList *dl, ImU32 accentCol)
{
    if (dl == nullptr)
    {
        return;
    }
    const ImVec2 winPos = ImGui::GetWindowPos();
    const ImVec2 winSize = ImGui::GetWindowSize();
    DrawOrnateWindowChrome(dl, winPos, winSize, accentCol, true, false, true);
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
    if (dl == nullptr || pMax.x - pMin.x <= 2.0f || pMax.y - pMin.y <= 2.0f)
    {
        return;
    }

    const ImU32 bgTop = BlendColor(bgCol, ThemePalette::StoneSurfaceTop, 0.25f);
    const ImU32 bgBot = BlendColor(bgCol, ThemePalette::StoneSurfaceBot, 0.30f);

    dl->AddRectFilled(pMin, pMax, bgBot, rounding);
    if (pMax.x - pMin.x > 4.0f && pMax.y - pMin.y > 4.0f)
    {
        dl->AddRectFilledMultiColor(
            ImVec2(pMin.x + 1.0f, pMin.y + 1.0f),
            ImVec2(pMax.x - 1.0f, pMax.y - 1.0f),
            bgTop,
            bgTop,
            bgBot,
            bgBot);
    }

    // Subtle inner bevel: warm top sheen + dark lower shadow.
    if (pMax.x - pMin.x > 6.0f && pMax.y - pMin.y > 6.0f)
    {
        dl->AddLine(
            ImVec2(pMin.x + 2.0f, pMin.y + 1.5f),
            ImVec2(pMax.x - 2.0f, pMin.y + 1.5f),
            ThemePalette::InnerBevelLight,
            1.0f);
        dl->AddLine(
            ImVec2(pMin.x + 2.0f, pMax.y - 1.5f),
            ImVec2(pMax.x - 2.0f, pMax.y - 1.5f),
            ThemePalette::InnerBevelDark,
            1.0f);
    }

    dl->AddRect(
        ImVec2(pMin.x - 0.5f, pMin.y - 0.5f),
        ImVec2(pMax.x + 0.5f, pMax.y + 0.5f),
        WithAlpha(ThemePalette::WroughtIron, 195),
        rounding + 0.5f,
        1.0f);
    dl->AddRect(pMin, pMax, borderCol, rounding, borderThickness);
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
    DrawOrnateBar(dl, pMin, pMax, fraction, fillBottom, fillTop, borderCol, labelText, true, true);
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
    const int segments = 36;

    // Grounded outer shadow beneath the alchemical orb chalice
    dl->AddCircleFilled(
        ImVec2(center.x + 1.0f, center.y + 2.5f),
        radius + 2.5f,
        IM_COL32(0, 0, 0, 148),
        segments);

    // Outer wrought-iron bezel backing & sunken glass well
    dl->AddCircleFilled(center, radius + 1.0f, ThemePalette::WroughtIron, segments);
    dl->AddCircleFilled(center, radius - 1.0f, ThemePalette::RecessedWellTop, segments);

    // Clipped liquid fill from bottom to top with jewel depth
    if (f > 0.001f)
    {
        const float innerR = radius - 2.2f;
        const float fillTopY = center.y + innerR - (2.0f * innerR * f);
        dl->PushClipRect(
            ImVec2(center.x - innerR - 1.0f, fillTopY),
            ImVec2(center.x + innerR + 1.0f, center.y + innerR + 1.0f),
            true);

        const ImU32 deepEdge = BlendColor(fillBottom, ThemePalette::WroughtIron, 0.35f);
        dl->AddCircleFilled(center, innerR, deepEdge, segments);
        dl->AddCircleFilled(
            ImVec2(center.x, center.y + innerR * 0.06f),
            innerR * 0.90f,
            fillBottom,
            segments);
        dl->AddCircleFilled(
            ImVec2(center.x - innerR * 0.08f, center.y - innerR * 0.16f),
            innerR * 0.80f,
            fillTop,
            segments);
        dl->PopClipRect();

        // Luminous liquid meniscus shimmer
        const float dy = fillTopY - center.y;
        if (std::fabs(dy) < innerR - 1.5f)
        {
            const float halfChord = std::sqrt((innerR - 1.5f) * (innerR - 1.5f) - dy * dy);
            dl->AddLine(
                ImVec2(center.x - halfChord, fillTopY),
                ImVec2(center.x + halfChord, fillTopY),
                IM_COL32(255, 248, 228, 132),
                1.5f);
        }
    }

    // Specular alchemical glass highlight (upper-left crescent glint + lower bounce)
    dl->AddCircleFilled(
        ImVec2(center.x - radius * 0.30f, center.y - radius * 0.32f),
        radius * 0.24f,
        IM_COL32(255, 250, 236, 44),
        16);
    dl->AddCircleFilled(
        ImVec2(center.x - radius * 0.36f, center.y - radius * 0.38f),
        radius * 0.10f,
        IM_COL32(255, 252, 244, 92),
        12);

    // Sculpted triple metallic chalice ring (iron outer, burnished brass/ringCol main, inner bevel)
    const ImU32 outerBrass = BlendColor(ThemePalette::BurnishedBrass, ringCol, 0.65f);
    const ImU32 studGold = BlendColor(ThemePalette::HighlightGild, ringCol, 0.30f);

    dl->AddCircle(center, radius + 0.5f, ThemePalette::WroughtIron, segments, 1.5f);
    dl->AddCircle(center, radius - 0.5f, outerBrass, segments, 2.4f);
    dl->AddCircle(center, radius - 2.5f, IM_COL32(0, 0, 0, 175), segments, 1.2f);
    dl->AddCircle(center, radius - 3.3f, WithAlpha(ThemePalette::HighlightGild, 52), segments, 0.9f);

    // 4 cardinal engraved brass chalice studs (N/S/E/W)
    DrawDiamondFilled(dl, center.x, center.y - radius + 0.2f, 2.8f, 2.4f, studGold, ThemePalette::WroughtIron);
    DrawDiamondFilled(dl, center.x, center.y + radius - 0.2f, 2.8f, 2.4f, studGold, ThemePalette::WroughtIron);
    DrawDiamondFilled(dl, center.x - radius + 0.2f, center.y, 2.4f, 2.8f, studGold, ThemePalette::WroughtIron);
    DrawDiamondFilled(dl, center.x + radius - 0.2f, center.y, 2.4f, 2.8f, studGold, ThemePalette::WroughtIron);

    if (valueText != nullptr && valueText[0] != '\0')
    {
        const ImVec2 valPos =
            (subLabel != nullptr && subLabel[0] != '\0')
                ? ImVec2(center.x, center.y - 5.5f)
                : center;
        DrawShadowedTextCentered(dl, valPos, ThemePalette::IvoryTitle, valueText, 1.04f);
    }
    if (subLabel != nullptr && subLabel[0] != '\0')
    {
        DrawShadowedTextCentered(
            dl,
            ImVec2(center.x, center.y + 8.5f),
            ThemePalette::FiligreeGold,
            subLabel,
            0.84f);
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
