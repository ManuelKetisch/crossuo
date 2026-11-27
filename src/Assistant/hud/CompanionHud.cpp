// SPDX-License-Identifier: AGPL-3.0-or-later

#include "CompanionHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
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

void DrawCompanionCard(const CompanionEntry &entry)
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

    ImGui::BeginGroup();

    const ImVec2 cardMin = ImGui::GetCursorScreenPos();
    const float cardWidth = 248.0f;

    // Header row: clipped companion name on left + right-aligned role badge (never overlaps).
    const bool roleUnlocked = CompanionHud_IsRoleUnlocked(entry.RoleState);
    const char *roleText = CompanionHud_RoleBadgeLabel(entry.RoleState);
    const ImU32 roleColor = roleUnlocked ? ThemePalette::TarnishedGold : ThemePalette::MutedAshText;
    const float roleWidth = ImGui::CalcTextSize(roleText).x;
    const float lineH = ImGui::GetTextLineHeight();
    const float headerGap = 8.0f;
    const float maxNameWidth = std::max(40.0f, cardWidth - roleWidth - headerGap);
    const ImVec2 headerMin = ImGui::GetCursorScreenPos();

    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (dl != nullptr)
    {
        dl->PushClipRect(
            headerMin,
            ImVec2(headerMin.x + maxNameWidth, headerMin.y + lineH + 2.0f),
            true);
        dl->AddText(headerMin, ThemePalette::ParchmentText, nameBuf);
        dl->PopClipRect();

        const float roleX = headerMin.x + std::max(maxNameWidth + headerGap, cardWidth - roleWidth);
        dl->AddText(ImVec2(roleX, headerMin.y), roleColor, roleText);
    }
    ImGui::Dummy(ImVec2(cardWidth, lineH + 2.0f));

    // Health bar + live status from CGameCharacter when in update range
    const ImVec2 barMin = ImGui::GetCursorScreenPos();
    const ImVec2 barMax(barMin.x + cardWidth, barMin.y + 14.0f);

    float hpFrac = 0.0f;
    ImU32 fillBottom = ThemePalette::HealthBottom;
    ImU32 fillTop = ThemePalette::HealthTop;
    char hpLabel[48] = {};

    if (petChar == nullptr)
    {
        std::snprintf(hpLabel, sizeof(hpLabel), "Out of Range");
        fillBottom = ThemePalette::SlotWellBg;
        fillTop = ThemePalette::ObsidianPanel;
    }
    else if (petChar->IsDead())
    {
        std::snprintf(hpLabel, sizeof(hpLabel), "Dead");
        fillBottom = ThemePalette::SlotWellBg;
        fillTop = ThemePalette::ObsidianPanel;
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
        }
        else if (petChar->YellowHits())
        {
            fillBottom = ThemePalette::MortalBottom;
            fillTop = ThemePalette::MortalTop;
        }
    }

    if (dl != nullptr)
    {
        DrawVitalBar(dl, barMin, barMax, hpFrac, fillBottom, fillTop, ThemePalette::AgedBronzeDim, hpLabel);
    }
    ImGui::Dummy(ImVec2(cardWidth, 16.0f));

    // Compact directive selector buttons: Aggressive | Defensive | Passive | Dodge | Taunt
    const float buttonGap = 3.0f;
    const float buttonWidth =
        (cardWidth - buttonGap * static_cast<float>(kPetDirectiveCount - 1u)) /
        static_cast<float>(kPetDirectiveCount);

    for (uint8_t d = 0u; d < kPetDirectiveCount; ++d)
    {
        if (d > 0u)
        {
            ImGui::SameLine(0.0f, buttonGap);
        }

        const bool isActive = (entry.Directive == d);
        if (isActive)
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ThemePalette::SlotActiveBg);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ThemePalette::SlotActiveBg);
            ImGui::PushStyleColor(ImGuiCol_Border, ThemePalette::BrightGold);
            ImGui::PushStyleColor(ImGuiCol_Text, ThemePalette::BrightGold);
        }
        else
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ThemePalette::SlotWellBg);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ThemePalette::SlotHoverBg);
            ImGui::PushStyleColor(ImGuiCol_Border, ThemePalette::AgedBronzeDim);
            ImGui::PushStyleColor(ImGuiCol_Text, ThemePalette::ParchmentText);
        }

        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, isActive ? 1.5f : 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.0f, 3.0f));

        char btnLabel[24] = {};
        std::snprintf(btnLabel, sizeof(btnLabel), "%s##dir%u", CompanionHud_DirectiveShortLabel(d), static_cast<unsigned>(d));
        if (ImGui::Button(btnLabel, ImVec2(buttonWidth, 20.0f)))
        {
            const uint32_t sendTarget =
                (d == kPetDirectivePassive) ? 0u : entry.TargetSerial;
            TrySendDirectiveCommand(entry.PetSerial, d, sendTarget, g_Ticks);
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Directive: %s", CompanionHud_DirectiveLabel(d));
        }

        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(4);
    }

    ImGui::EndGroup();

    if (dl != nullptr)
    {
        const ImVec2 cardMax = ImGui::GetItemRectMax();
        dl->AddRect(
            ImVec2(cardMin.x - 4.0f, cardMin.y - 3.0f),
            ImVec2(cardMax.x + 4.0f, cardMax.y + 3.0f),
            ThemePalette::AgedBronzeDim,
            3.0f,
            0,
            1.0f);
    }

    ImGui::Dummy(ImVec2(0.0f, 4.0f));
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

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
    if (ImGui::Begin("Companions##ModernCompanionHud", nullptr, winFlags))
    {
        for (size_t i = 0; i < s_CompanionState.Companions.size(); ++i)
        {
            DrawCompanionCard(s_CompanionState.Companions[i]);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

#endif // !XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
