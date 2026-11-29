// SPDX-License-Identifier: AGPL-3.0-or-later

#include "CompanionHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

#include "Network/ModernProtocol.h"

#if !defined(XUO_HUD_UNIT_TEST)
#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "GameObjects/GameCharacter.h"
#include "GameObjects/GamePlayer.h"
#include "GameObjects/GameWorld.h"
#include "Globals.h"
#endif

namespace xuoassist {
namespace hud {

bool CompanionHud_DecodeDirective(
    const uint8_t *payload,
    size_t payloadLen,
    PetDirectivePacket &outPacket)
{
    outPacket = PetDirectivePacket();
    if (payload == nullptr || payloadLen != kPetDirectivePayloadBytes)
    {
        return false;
    }

    const uint32_t petSerial = ModernProtocol::ReadU32BE(payload);
    const uint8_t directive = payload[4];
    const uint32_t targetSerial = ModernProtocol::ReadU32BE(payload + 5);
    const uint8_t roleState = payload[9];

    if (petSerial == 0u)
    {
        return false;
    }
    if (directive >= kPetDirectiveCount && directive != kPetDirectiveRevoke)
    {
        return false;
    }

    outPacket.PetSerial = petSerial;
    outPacket.Directive = directive;
    outPacket.TargetSerial = targetSerial;
    outPacket.RoleState = roleState;
    return true;
}

bool CompanionHud_EncodeDirective(
    uint32_t petSerial,
    uint8_t directive,
    uint32_t targetSerial,
    std::vector<uint8_t> &outPayload)
{
    outPayload.clear();
    if (petSerial == 0u || directive >= kPetDirectiveCount)
    {
        return false;
    }

    outPayload.resize(kPetDirectivePayloadBytes);
    ModernProtocol::WriteU32BE(&outPayload[0], petSerial);
    outPayload[4] = directive;
    ModernProtocol::WriteU32BE(&outPayload[5], targetSerial);
    // Client always sends 0xFF; server is sole authority on PetCombatRole unlock/selection.
    outPayload[9] = kPetRoleLocked;
    return true;
}

bool CompanionHud_ApplyPacket(
    CompanionHudState &state,
    const PetDirectivePacket &packet,
    uint32_t nowTicks)
{
    if (packet.PetSerial == 0u)
    {
        return false;
    }

    if (packet.Directive == kPetDirectiveRevoke)
    {
        for (size_t i = 0; i < state.Companions.size(); ++i)
        {
            if (state.Companions[i].PetSerial == packet.PetSerial)
            {
                state.Companions.erase(state.Companions.begin() + static_cast<ptrdiff_t>(i));
                return true;
            }
        }
        return false;
    }

    if (packet.Directive >= kPetDirectiveCount)
    {
        return false;
    }

    for (size_t i = 0; i < state.Companions.size(); ++i)
    {
        if (state.Companions[i].PetSerial == packet.PetSerial)
        {
            state.Companions[i].Directive = packet.Directive;
            state.Companions[i].TargetSerial = packet.TargetSerial;
            state.Companions[i].RoleState = packet.RoleState;
            state.Companions[i].LastSyncTicks = nowTicks;
            return true;
        }
    }

    if (state.Companions.size() >= kMaxTrackedCompanions)
    {
        return false;
    }

    CompanionEntry entry;
    entry.PetSerial = packet.PetSerial;
    entry.Directive = packet.Directive;
    entry.TargetSerial = packet.TargetSerial;
    entry.RoleState = packet.RoleState;
    entry.LastSyncTicks = nowTicks;
    state.Companions.push_back(entry);
    return true;
}

bool CompanionHud_EncodeOrder(
    const CompanionHudState &state,
    CompanionOrder order,
    std::vector<uint8_t> &outPayload)
{
    outPayload.clear();
    if (state.Companions.size() > kMaxTrackedCompanions ||
        static_cast<uint8_t>(order) > static_cast<uint8_t>(CompanionOrder::Release))
    {
        return false;
    }
    outPayload.push_back(static_cast<uint8_t>(order));
    outPayload.push_back(0);
    for (const auto &entry : state.Companions)
    {
        if (entry.Selected)
        {
            const size_t offset = outPayload.size();
            outPayload.resize(offset + sizeof(uint32_t));
            ModernProtocol::WriteU32BE(outPayload.data() + offset, entry.PetSerial);
            ++outPayload[1];
        }
    }

    const auto count = outPayload[1];
    if (count == 0 ||
        ((order == CompanionOrder::Transfer || order == CompanionOrder::Rename ||
          order == CompanionOrder::Release) && count != 1))
    {
        outPayload.clear();
        return false;
    }
    return true;
}

void CompanionHud_ClearState(CompanionHudState &state)
{
    state.Companions.clear();
    state.LastCommandTicks = 0u;
    state.HasSentCommand = false;
}

const CompanionEntry *CompanionHud_FindCompanion(
    const CompanionHudState &state,
    uint32_t petSerial)
{
    for (size_t i = 0; i < state.Companions.size(); ++i)
    {
        if (state.Companions[i].PetSerial == petSerial)
        {
            return &state.Companions[i];
        }
    }
    return nullptr;
}

const char *CompanionHud_DirectiveLabel(uint8_t directive)
{
    switch (directive)
    {
        case kPetDirectiveAggressive:
            return "Aggressive";
        case kPetDirectiveDefensive:
            return "Defensive";
        case kPetDirectivePassive:
            return "Passive";
        case kPetDirectiveDodgeTelegraph:
            return "Dodge";
        case kPetDirectiveTauntHold:
            return "Taunt";
        default:
            return "Aggressive";
    }
}

const char *CompanionHud_DirectiveShortLabel(uint8_t directive)
{
    switch (directive)
    {
        case kPetDirectiveAggressive:
            return "Agg";
        case kPetDirectiveDefensive:
            return "Def";
        case kPetDirectivePassive:
            return "Pas";
        case kPetDirectiveDodgeTelegraph:
            return "Dodge";
        case kPetDirectiveTauntHold:
            return "Taunt";
        default:
            return "Agg";
    }
}

const char *CompanionHud_RoleBadgeLabel(uint8_t roleState)
{
    switch (roleState)
    {
        case kPetRoleNone:
            return "Role Ready";
        case kPetRoleGuardian:
            return "Guardian";
        case kPetRoleStriker:
            return "Striker";
        case kPetRoleScout:
            return "Scout";
        case kPetRoleLocked:
        default:
            return "Lv.10 Role Locked";
    }
}

bool CompanionHud_IsRoleUnlocked(uint8_t roleState)
{
    return roleState != kPetRoleLocked && roleState <= kPetRoleScout;
}

#if !defined(XUO_HUD_UNIT_TEST)

namespace {

constexpr uint32_t kDirectiveCommandCooldownMs = 180u;
constexpr float kCardContentWidth = 264.0f;
constexpr float kCardPaddingX = 8.0f;

CompanionHudState s_CompanionState;
bool s_WasNegotiated = false;

ModernProtocol::HandlerId s_PetDirectiveHandlerId = 0u;
ModernProtocol::HandlerId s_WelcomeHandlerId = 0u;
ModernProtocol::HandlerId s_CapsChangedHandlerId = 0u;

void HandleWirePetDirective(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    if (op != ModernProtocol::Op_PetDirective)
    {
        return;
    }
    if (g_PlayerSerial == 0u || !ModernProtocol::HasCap(ModernProtocol::Cap_PetDirective))
    {
        return;
    }

    PetDirectivePacket packet;
    if (!CompanionHud_DecodeDirective(payload, payloadLen, packet))
    {
        return;
    }

    CompanionHud_ApplyPacket(s_CompanionState, packet, g_Ticks);
}

void HandleProtocolWelcome(const ModernProtocol::WelcomeInfo & /*info*/)
{
    // Clear stale entries before the server's post-Welcome follower sync stream arrives.
    CompanionHud_ClearState(s_CompanionState);
}

void HandleProtocolCapsChanged(const ModernProtocol::CapsChangeInfo &info)
{
    if ((info.RevokedCapFlags & ModernProtocol::Cap_PetDirective) != 0ULL ||
        (info.EnabledCapFlags & ModernProtocol::Cap_PetDirective) == 0ULL)
    {
        CompanionHud_ClearState(s_CompanionState);
    }
    else if ((info.EnabledCapFlags & ModernProtocol::Cap_CompanionOrders) == 0ULL)
    {
        for (auto &entry : s_CompanionState.Companions)
        {
            entry.Selected = false;
        }
    }
}

struct CompanionProtocolRegistrar
{
    CompanionProtocolRegistrar()
    {
        CompanionHud_RegisterProtocol();
    }
};

// Registers handlers at startup so post-Welcome 0x09 frames arriving before first HUD draw are captured.
CompanionProtocolRegistrar s_CompanionProtocolRegistrar;

bool TrySendDirectiveCommand(
    uint32_t petSerial,
    uint8_t directive,
    uint32_t targetSerial,
    uint32_t nowTicks)
{
    if (!ModernProtocol::HasCap(ModernProtocol::Cap_PetDirective))
    {
        return false;
    }
    if (s_CompanionState.HasSentCommand &&
        static_cast<uint32_t>(nowTicks - s_CompanionState.LastCommandTicks) < kDirectiveCommandCooldownMs)
    {
        return false;
    }

    std::vector<uint8_t> payload;
    if (!CompanionHud_EncodeDirective(petSerial, directive, targetSerial, payload))
    {
        return false;
    }

    if (ModernProtocol::SendFrame(ModernProtocol::Op_PetDirective, payload.data(), payload.size()))
    {
        s_CompanionState.HasSentCommand = true;
        s_CompanionState.LastCommandTicks = nowTicks;
        return true;
    }
    return false;
}

void SendCompanionOrder(CompanionOrder order)
{
    std::vector<uint8_t> payload;
    if (CompanionHud_EncodeOrder(s_CompanionState, order, payload))
    {
        ModernProtocol::SendFrame(ModernProtocol::Op_CompanionOrders, payload.data(), payload.size());
    }
}

void DrawCompanionOrders()
{
    const auto selected = std::count_if(
        s_CompanionState.Companions.begin(),
        s_CompanionState.Companions.end(),
        [](const CompanionEntry &entry) { return entry.Selected; });
    constexpr const char *labels[] = {"Kill", "Follow", "Guard", "Stay", "Stop", "More"};
    constexpr CompanionOrder orders[] = {
        CompanionOrder::Kill, CompanionOrder::Follow, CompanionOrder::Guard,
        CompanionOrder::Stay, CompanionOrder::Stop
    };
    constexpr float gap = 4.0f;
    constexpr float width = (kCardContentWidth + 2.0f * kCardPaddingX - 5.0f * gap) / 6.0f;
    for (size_t i = 0; i < 6; ++i)
    {
        if (i != 0)
        {
            ImGui::SameLine(0.0f, gap);
        }
        ImGui::BeginDisabled(selected == 0);
        const ImVec2 min = ImGui::GetCursorScreenPos();
        const bool clicked = ImGui::InvisibleButton(labels[i], ImVec2(width, 23.0f));
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        DrawOrnateTab(
            ImGui::GetWindowDrawList(), min, ImVec2(min.x + width, min.y + 23.0f), labels[i],
            false, hovered && selected != 0,
            selected != 0 ? ThemePalette::FiligreeGold : ThemePalette::AgedBronzeDim);
        ImGui::EndDisabled();

        if (hovered && selected == 0)
        {
            ImGui::SetTooltip("Click a companion to select it.");
        }
        else if (clicked && i < 5)
        {
            SendCompanionOrder(orders[i]);
        }
        else if (clicked)
        {
            ImGui::OpenPopup("Companion orders");
        }
    }

    if (ImGui::BeginPopup("Companion orders"))
    {
        ImGui::TextDisabled("%d selected", static_cast<int>(selected));
        const auto menuItem = [selected](const char *label, CompanionOrder order, bool single = false) {
            if (ImGui::MenuItem(label, nullptr, false, single ? selected == 1 : selected > 0))
            {
                SendCompanionOrder(order);
            }
        };
        menuItem("Follow Me", CompanionOrder::FollowMe);
        menuItem("Come", CompanionOrder::Come);
        menuItem("Drop", CompanionOrder::Drop);
        menuItem("Add Friend", CompanionOrder::Friend);
        menuItem("Remove Friend", CompanionOrder::Unfriend);
        ImGui::Separator();
        ImGui::TextDisabled("One companion");
        menuItem("Transfer", CompanionOrder::Transfer, true);
        menuItem("Rename", CompanionOrder::Rename, true);
        menuItem("Release", CompanionOrder::Release, true);
        ImGui::EndPopup();
    }
}

void DrawCompanionCard(CompanionEntry &entry, bool ordersEnabled)
{
    ImGui::PushID(static_cast<int>(entry.PetSerial));

    CGameCharacter *petChar =
        (g_World != nullptr) ? g_World->FindWorldCharacter(entry.PetSerial) : nullptr;

    char nameBuf[64] = {};
    if (petChar != nullptr)
    {
        const astr_t charName = petChar->GetName();
        if (!charName.empty())
        {
            std::snprintf(nameBuf, sizeof(nameBuf), "%s", charName.c_str());
        }
    }
    if (nameBuf[0] == '\0')
    {
        std::snprintf(nameBuf, sizeof(nameBuf), "Companion 0x%X", static_cast<unsigned>(entry.PetSerial));
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (dl != nullptr)
    {
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);
    }

    const float cardWidth = kCardContentWidth;
    const float cardPadX = kCardPaddingX;
    const float cardPadY = 6.0f;
    const ImVec2 outerOrigin = ImGui::GetCursorScreenPos();

    ImGui::SetCursorScreenPos(ImVec2(outerOrigin.x + cardPadX, outerOrigin.y + cardPadY));
    ImGui::BeginGroup();

    // Resolve companion vital state & status accent
    float hpFrac = 0.0f;
    ImU32 fillBottom = ThemePalette::HealthBottom;
    ImU32 fillTop = ThemePalette::HealthTop;
    ImU32 crestCol = ThemePalette::EmeraldAccent;
    char hpLabel[48] = {};

    if (petChar == nullptr)
    {
        std::snprintf(hpLabel, sizeof(hpLabel), "Out of Range");
        fillBottom = ThemePalette::SlotWellBg;
        fillTop = ThemePalette::ObsidianPanel;
        crestCol = ThemePalette::MutedAshText;
    }
    else if (petChar->IsDead())
    {
        std::snprintf(hpLabel, sizeof(hpLabel), "Slain");
        fillBottom = ThemePalette::SlotWellBg;
        fillTop = ThemePalette::ObsidianPanel;
        crestCol = ThemePalette::CrimsonAccent;
    }
    else
    {
        if (petChar->MaxHits > 0u)
        {
            hpFrac = ClampFraction(
                static_cast<float>(petChar->Hits) / static_cast<float>(petChar->MaxHits));
            std::snprintf(
                hpLabel,
                sizeof(hpLabel),
                "%u / %u",
                static_cast<unsigned>(petChar->Hits),
                static_cast<unsigned>(petChar->MaxHits));
        }
        else
        {
            hpFrac = ClampFraction(static_cast<float>(petChar->HitsPercent) / 100.0f);
            std::snprintf(hpLabel, sizeof(hpLabel), "%u%%", static_cast<unsigned>(petChar->HitsPercent));
        }

        if (petChar->IsPoisoned())
        {
            fillBottom = ThemePalette::PoisonBottom;
            fillTop = ThemePalette::PoisonTop;
            crestCol = ThemePalette::EmeraldAccent;
        }
        else if (petChar->YellowHits())
        {
            fillBottom = ThemePalette::MortalBottom;
            fillTop = ThemePalette::MortalTop;
            crestCol = ThemePalette::WarmAmberAccent;
        }
    }

    // Header row: heraldic medallion + clipped shadowed name + ornate role pill badge
    const bool roleUnlocked = CompanionHud_IsRoleUnlocked(entry.RoleState);
    const char *rawRoleText = CompanionHud_RoleBadgeLabel(entry.RoleState);
    char roleBadgeBuf[32] = {};
    {
        size_t j = 0;
        for (; rawRoleText[j] != '\0' && j + 1u < sizeof(roleBadgeBuf); ++j)
        {
            roleBadgeBuf[j] =
                static_cast<char>(std::toupper(static_cast<unsigned char>(rawRoleText[j])));
        }
        roleBadgeBuf[j] = '\0';
    }
    const ImU32 roleAccent = roleUnlocked ? ThemePalette::FiligreeGold : ThemePalette::AgedBronzeDim;
    const ImVec2 roleBadgeSz = CalcOrnateBadgeSize(roleBadgeBuf, 6.0f, 1.5f);
    const float lineH = std::max(ImGui::GetTextLineHeight(), roleBadgeSz.y);
    const float headerGap = 8.0f;
    const float medOffset = 18.0f;
    const float maxNameWidth = std::max(44.0f, cardWidth - medOffset - roleBadgeSz.x - headerGap);
    const ImVec2 headerMin = ImGui::GetCursorScreenPos();
    const float headerMidY = headerMin.y + lineH * 0.5f;
    const auto selectionArea = [&](const char *id, float height) {
        if (!ordersEnabled)
        {
            ImGui::Dummy(ImVec2(cardWidth, height));
            return;
        }
        if (ImGui::InvisibleButton(id, ImVec2(cardWidth, height)))
        {
            entry.Selected = !entry.Selected;
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(entry.Selected ? "Click to deselect" : "Click to select");
        }
    };
    selectionArea("##select-name", lineH + 3.0f);

    if (dl != nullptr)
    {
        DrawOrnateMedallion(
            dl,
            ImVec2(headerMin.x + 6.5f, headerMidY),
            6.0f,
            crestCol,
            entry.Selected ? ThemePalette::HighlightGild : ThemePalette::FiligreeGold,
            entry.Selected);

        const float nameY = std::floor(headerMidY - ImGui::GetTextLineHeight() * 0.5f);
        dl->PushClipRect(
            ImVec2(headerMin.x + medOffset, headerMin.y - 1.0f),
            ImVec2(headerMin.x + medOffset + maxNameWidth, headerMin.y + lineH + 2.0f),
            true);
        dl->AddText(ImVec2(headerMin.x + medOffset + 1.0f, nameY + 1.0f), ThemePalette::TextShadow, nameBuf);
        dl->AddText(
            ImVec2(headerMin.x + medOffset, nameY),
            entry.Selected ? ThemePalette::HighlightGild : ThemePalette::IvoryTitle,
            nameBuf);
        dl->PopClipRect();

        const float roleX = headerMin.x + cardWidth - roleBadgeSz.x;
        const float roleY = std::floor(headerMidY - roleBadgeSz.y * 0.5f);
        DrawOrnateBadge(
            dl,
            ImVec2(roleX, roleY),
            roleBadgeBuf,
            roleAccent,
            roleUnlocked ? ThemePalette::HighlightGild : ThemePalette::MutedAshText,
            6.0f,
            1.5f);
    }
    const float bannerBotY = ImGui::GetCursorScreenPos().y;

    // Sculpted companion health bar
    const ImVec2 barMin = ImGui::GetCursorScreenPos();
    const ImVec2 barMax(barMin.x + cardWidth, barMin.y + 16.0f);
    if (dl != nullptr)
    {
        DrawOrnateBar(dl, barMin, barMax, hpFrac, fillBottom, fillTop, ThemePalette::BurnishedBrass, hpLabel, true, true);
    }
    selectionArea("##select-vitals", 18.0f);

    // Compact beveled directive selector tabs: Agg | Def | Pas | Dodge | Taunt
    const float buttonGap = 4.0f;
    const float buttonWidth =
        (cardWidth - buttonGap * static_cast<float>(kPetDirectiveCount - 1u)) /
        static_cast<float>(kPetDirectiveCount);
    const float buttonH = 22.0f;

    for (uint8_t d = 0u; d < kPetDirectiveCount; ++d)
    {
        if (d > 0u)
        {
            ImGui::SameLine(0.0f, buttonGap);
        }

        const bool isActive = (entry.Directive == d);
        const ImVec2 bMin = ImGui::GetCursorScreenPos();
        const ImVec2 bMax(bMin.x + buttonWidth, bMin.y + buttonH);

        char btnId[24] = {};
        std::snprintf(btnId, sizeof(btnId), "##dir%u", static_cast<unsigned>(d));
        const bool clicked = ImGui::InvisibleButton(btnId, ImVec2(buttonWidth, buttonH));
        const bool hovered = ImGui::IsItemHovered();

        DrawOrnateTab(
            dl,
            bMin,
            bMax,
            CompanionHud_DirectiveShortLabel(d),
            isActive,
            hovered,
            ThemePalette::FiligreeGold);

        if (clicked)
        {
            const uint32_t sendTarget =
                (d == kPetDirectivePassive) ? 0u : entry.TargetSerial;
            TrySendDirectiveCommand(entry.PetSerial, d, sendTarget, g_Ticks);
        }
        if (hovered)
        {
            ImGui::BeginTooltip();
            DrawOrnateTooltipPopupChrome(ImGui::GetWindowDrawList(), ThemePalette::FiligreeGold);
            ImGui::Text("Directive: %s", CompanionHud_DirectiveLabel(d));
            ImGui::EndTooltip();
        }
    }

    ImGui::EndGroup();

    const ImVec2 innerMax = ImGui::GetItemRectMax();
    const ImVec2 cardMax(outerOrigin.x + cardWidth + cardPadX * 2.0f, innerMax.y + cardPadY);

    if (dl != nullptr)
    {
        dl->ChannelsSetCurrent(0);
        const ImU32 cardAccent = entry.Selected ? ThemePalette::HighlightGild :
            (roleUnlocked ? ThemePalette::FiligreeGold : ThemePalette::BurnishedBrass);
        DrawOrnatePanel(dl, outerOrigin, cardMax, cardAccent, 4.0f, false, false, false);
        DrawOrnateHeaderBanner(
            dl,
            ImVec2(outerOrigin.x + 2.0f, outerOrigin.y + 2.0f),
            ImVec2(cardMax.x - 2.0f, std::min(cardMax.y - 2.0f, bannerBotY)),
            entry.Selected ? ThemePalette::FiligreeGold :
                (roleUnlocked ? ThemePalette::BurnishedBrass : ThemePalette::AgedBronzeDim));
        dl->AddRect(
            outerOrigin, cardMax, BlendColor(ThemePalette::BurnishedBrass, cardAccent, 0.65f),
            4.0f, entry.Selected ? 2.0f : 1.3f);
        DrawCornerFiligree(dl, outerOrigin, cardMax, ThemePalette::FiligreeGold, ThemePalette::WroughtIron, 8.0f, false);
        dl->ChannelsMerge();
    }

    ImGui::SetCursorScreenPos(ImVec2(outerOrigin.x, cardMax.y + 6.0f));
    ImGui::Dummy(ImVec2(cardWidth + cardPadX * 2.0f, 0.0f));
    ImGui::PopID();
}

} // namespace

void CompanionHud_RegisterProtocol()
{
    if (s_PetDirectiveHandlerId == 0u)
    {
        s_PetDirectiveHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_PetDirective, HandleWirePetDirective);
    }
    if (s_WelcomeHandlerId == 0u)
    {
        s_WelcomeHandlerId = ModernProtocol::RegisterWelcomeHandler(HandleProtocolWelcome);
    }
    if (s_CapsChangedHandlerId == 0u)
    {
        s_CapsChangedHandlerId = ModernProtocol::RegisterCapsChangedHandler(
            HandleProtocolCapsChanged);
    }
}

void CompanionHud_UnregisterProtocol()
{
    if (s_PetDirectiveHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(ModernProtocol::Op_PetDirective, s_PetDirectiveHandlerId);
        s_PetDirectiveHandlerId = 0u;
    }
    if (s_WelcomeHandlerId != 0u)
    {
        ModernProtocol::UnregisterWelcomeHandler(s_WelcomeHandlerId);
        s_WelcomeHandlerId = 0u;
    }
    if (s_CapsChangedHandlerId != 0u)
    {
        ModernProtocol::UnregisterCapsChangedHandler(s_CapsChangedHandlerId);
        s_CapsChangedHandlerId = 0u;
    }
}

void CompanionHud_Reset()
{
    // Preserve persistent ModernProtocol subscriptions across logout/reconnect and HUD toggles.
    CompanionHud_ClearState(s_CompanionState);
    s_WasNegotiated = false;
}

void CompanionHud_Draw()
{
    if (ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }

    CompanionHud_RegisterProtocol();

    const bool negotiated = ModernProtocol::IsNegotiated();
    if (s_WasNegotiated && !negotiated)
    {
        CompanionHud_ClearState(s_CompanionState);
    }
    s_WasNegotiated = negotiated;

    if (!ModernProtocol::HasCap(ModernProtocol::Cap_PetDirective) ||
        g_Player == nullptr || g_World == nullptr ||
        s_CompanionState.Companions.empty())
    {
        return;
    }

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + 16.0f, viewport->WorkPos.y + 16.0f),
        ImGuiCond_FirstUseEver,
        ImVec2(0.0f, 0.0f));

    const ImGuiWindowFlags winFlags = ImGuiWindowFlags_AlwaysAutoResize |
                                      ImGuiWindowFlags_NoDocking |
                                      ImGuiWindowFlags_NoFocusOnAppearing |
                                      ImGuiWindowFlags_NoNav;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    if (ImGui::Begin("Companions##ModernCompanionHud", nullptr, winFlags))
    {
        DrawOrnateWindowChrome(
            ImGui::GetWindowDrawList(),
            ImGui::GetWindowPos(),
            ImGui::GetWindowSize(),
            ThemePalette::BurnishedBrass,
            true,
            true,
            true);
        const bool ordersEnabled = ModernProtocol::HasCap(ModernProtocol::Cap_CompanionOrders);
        if (ordersEnabled)
        {
            DrawCompanionOrders();
        }
        for (auto &entry : s_CompanionState.Companions)
        {
            DrawCompanionCard(entry, ordersEnabled);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

#endif // !XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
