// SPDX-License-Identifier: AGPL-3.0-or-later

#include "InstanceHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

#include "Network/ModernProtocol.h"

#if !defined(XUO_HUD_UNIT_TEST)
#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "GameObjects/GamePlayer.h"
#include "Globals.h"
#endif

namespace xuoassist {
namespace hud {

bool InstanceHud_DecodeStatus(
    const uint8_t *payload,
    size_t payloadLen,
    InstanceStatusPacket &outPacket)
{
    outPacket = InstanceStatusPacket();
    if (payload == nullptr || payloadLen != kInstanceStatusPayloadBytes)
    {
        return false;
    }

    const uint16_t instanceId = ModernProtocol::ReadU16BE(payload);
    const uint8_t state = payload[2];
    const uint8_t scalingTier = payload[3];
    const uint8_t difficultyScalar = payload[4];
    const uint32_t elapsedMs = ModernProtocol::ReadU32BE(payload + 5);
    const uint32_t remainingMs = ModernProtocol::ReadU32BE(payload + 9);
    const uint16_t objectivesMask = ModernProtocol::ReadU16BE(payload + 13);
    const uint8_t bossPhase = payload[15];

    if (state > kInstanceStateMax)
    {
        return false;
    }

    outPacket.InstanceId = instanceId;
    outPacket.State = state;
    outPacket.ScalingTier = scalingTier;
    outPacket.DifficultyScalar = difficultyScalar;
    outPacket.ElapsedMs = elapsedMs;
    outPacket.RemainingMs = remainingMs;
    outPacket.ObjectivesMask = objectivesMask;
    outPacket.BossPhase = bossPhase;
    return true;
}

bool InstanceHud_ApplyPacket(
    InstanceHudState &state,
    const InstanceStatusPacket &packet,
    uint32_t nowTicks)
{
    if (packet.State > kInstanceStateMax)
    {
        return false;
    }

    if (packet.State == kInstanceStateNone)
    {
        InstanceHud_ClearState(state);
        return true;
    }

    state.Active = true;
    state.Current = packet;
    state.LastSyncTicks = nowTicks;
    state.HasSync = true;
    return true;
}

void InstanceHud_ClearState(InstanceHudState &state)
{
    state.Active = false;
    state.Current = InstanceStatusPacket();
    state.LastSyncTicks = 0u;
    state.HasSync = false;
}

uint32_t InstanceHud_ComputeElapsedMs(const InstanceHudState &state, uint32_t nowTicks)
{
    if (!state.Active || !state.HasSync)
    {
        return 0u;
    }

    const uint32_t baseElapsed = state.Current.ElapsedMs;
    if (state.Current.State != kInstanceStateActive)
    {
        return baseElapsed;
    }

    const uint32_t delta = static_cast<uint32_t>(nowTicks - state.LastSyncTicks);
    // Guard against backwards timestamps using half-range unsigned wraparound check.
    const uint32_t safeDelta = (delta >= 0x80000000u) ? 0u : delta;
    if (0xFFFFFFFFu - baseElapsed < safeDelta)
    {
        return 0xFFFFFFFFu;
    }
    return baseElapsed + safeDelta;
}

uint32_t InstanceHud_ComputeRemainingMs(const InstanceHudState &state, uint32_t nowTicks)
{
    if (!state.Active || !state.HasSync || state.Current.RemainingMs == 0u)
    {
        return 0u;
    }

    const uint32_t baseRemaining = state.Current.RemainingMs;
    if (state.Current.State != kInstanceStateActive &&
        state.Current.State != kInstanceStateEvacuating &&
        state.Current.State != kInstanceStateCompleted)
    {
        return baseRemaining;
    }

    const uint32_t delta = static_cast<uint32_t>(nowTicks - state.LastSyncTicks);
    const uint32_t safeDelta = (delta >= 0x80000000u) ? 0u : delta;
    return (safeDelta >= baseRemaining) ? 0u : (baseRemaining - safeDelta);
}

uint8_t InstanceHud_CountCompletedObjectives(uint16_t objectivesMask)
{
    uint8_t count = 0u;
    uint16_t bits = objectivesMask;
    while (bits != 0u)
    {
        count = static_cast<uint8_t>(count + (bits & 1u));
        bits = static_cast<uint16_t>(bits >> 1u);
    }
    return count;
}

float InstanceHud_ComputeProgressFraction(const InstanceHudState &state)
{
    if (!state.Active)
    {
        return 0.0f;
    }
    if (state.Current.State == kInstanceStateCompleted)
    {
        return 1.0f;
    }

    const uint8_t completed = InstanceHud_CountCompletedObjectives(state.Current.ObjectivesMask);
    if (completed == 0u)
    {
        return (state.Current.BossPhase > 0u) ? 0.5f : 0.0f;
    }

    // Track against highest set bit + 1 (min 4 slots for readable bar progression).
    uint8_t highestBit = 0u;
    for (uint8_t b = 0u; b < 16u; ++b)
    {
        if ((state.Current.ObjectivesMask & static_cast<uint16_t>(1u << b)) != 0u)
        {
            highestBit = static_cast<uint8_t>(b + 1u);
        }
    }

    const uint8_t totalSlots = std::max<uint8_t>(4u, highestBit);
    const float raw = static_cast<float>(completed) / static_cast<float>(totalSlots);
    return std::max(0.0f, std::min(1.0f, raw));
}

const char *InstanceHud_StateLabel(uint8_t state)
{
    switch (state)
    {
        case kInstanceStateActive:
            return "Active";
        case kInstanceStateCompleted:
            return "Cleared";
        case kInstanceStateFailed:
            return "Failed";
        case kInstanceStateEvacuating:
            return "Evacuating";
        case kInstanceStateNone:
        default:
            return "Inactive";
    }
}

void InstanceHud_FormatDuration(uint32_t durationMs, char *outBuf, size_t outSize)
{
    if (outBuf == nullptr || outSize == 0u)
    {
        return;
    }

    const uint32_t totalSec = durationMs / 1000u;
    const uint32_t minutes = totalSec / 60u;
    const uint32_t seconds = totalSec % 60u;
    std::snprintf(
        outBuf,
        outSize,
        "%02u:%02u",
        static_cast<unsigned>(minutes),
        static_cast<unsigned>(seconds));
}

namespace {

InstanceHudState s_InstanceState;
bool s_WasNegotiated = false;

ModernProtocol::HandlerId s_InstanceStatusHandlerId = 0u;
ModernProtocol::HandlerId s_WelcomeHandlerId = 0u;
ModernProtocol::HandlerId s_CapsChangedHandlerId = 0u;

#if defined(XUO_HUD_UNIT_TEST)
uint32_t s_TestPlayerSerial = 0u;
uint32_t s_TestTicks = 0u;

uint32_t GetCurrentPlayerSerial()
{
    return s_TestPlayerSerial;
}

uint32_t GetCurrentTicks()
{
    return s_TestTicks;
}
#else
uint32_t GetCurrentPlayerSerial()
{
    return g_PlayerSerial;
}

uint32_t GetCurrentTicks()
{
    return g_Ticks;
}
#endif

void HandleWireInstanceStatus(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    if (op != ModernProtocol::Op_InstanceStatus)
    {
        return;
    }
    if (GetCurrentPlayerSerial() == 0u ||
        !ModernProtocol::HasCap(ModernProtocol::Cap_InstanceStatus))
    {
        return;
    }

    InstanceStatusPacket packet;
    if (!InstanceHud_DecodeStatus(payload, payloadLen, packet))
    {
        return;
    }

    InstanceHud_ApplyPacket(s_InstanceState, packet, GetCurrentTicks());
}

void HandleProtocolWelcome(const ModernProtocol::WelcomeInfo & /*info*/)
{
    // Clear stale instance HUD state before the server's post-Welcome 0x0A sync arrives.
    InstanceHud_ClearState(s_InstanceState);
}

void HandleProtocolCapsChanged(const ModernProtocol::CapsChangeInfo &info)
{
    if ((info.RevokedCapFlags & ModernProtocol::Cap_InstanceStatus) != 0ULL ||
        (info.EnabledCapFlags & ModernProtocol::Cap_InstanceStatus) == 0ULL)
    {
        InstanceHud_ClearState(s_InstanceState);
    }
}

struct InstanceProtocolRegistrar
{
    InstanceProtocolRegistrar()
    {
        InstanceHud_RegisterProtocol();
    }
};

// Registers handlers at startup so post-Welcome 0x0A frames arriving before first HUD draw are captured.
InstanceProtocolRegistrar s_InstanceProtocolRegistrar;

} // namespace

void InstanceHud_RegisterProtocol()
{
    if (s_InstanceStatusHandlerId == 0u)
    {
        s_InstanceStatusHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_InstanceStatus, HandleWireInstanceStatus);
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

void InstanceHud_UnregisterProtocol()
{
    if (s_InstanceStatusHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(
            ModernProtocol::Op_InstanceStatus, s_InstanceStatusHandlerId);
        s_InstanceStatusHandlerId = 0u;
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

void InstanceHud_Reset()
{
    // Preserve persistent ModernProtocol subscriptions across logout/reconnect and HUD toggles.
    InstanceHud_ClearState(s_InstanceState);
    s_WasNegotiated = false;
}

#if defined(XUO_HUD_UNIT_TEST)

void InstanceHud_SetTestRuntimeContext(uint32_t playerSerial, uint32_t nowTicks)
{
    s_TestPlayerSerial = playerSerial;
    s_TestTicks = nowTicks;
}

const InstanceHudState &InstanceHud_GetRuntimeState()
{
    return s_InstanceState;
}

#else

void InstanceHud_Draw()
{
    if (ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }

    InstanceHud_RegisterProtocol();

    const bool negotiated = ModernProtocol::IsNegotiated();
    if (s_WasNegotiated && !negotiated)
    {
        InstanceHud_ClearState(s_InstanceState);
    }
    s_WasNegotiated = negotiated;

    if (!ModernProtocol::HasCap(ModernProtocol::Cap_InstanceStatus) ||
        g_Player == nullptr ||
        !s_InstanceState.Active ||
        s_InstanceState.Current.State == kInstanceStateNone)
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
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 16.0f, viewport->WorkPos.y + 44.0f),
        ImGuiCond_FirstUseEver,
        ImVec2(1.0f, 0.0f));

    const ImGuiWindowFlags winFlags = ImGuiWindowFlags_AlwaysAutoResize |
                                      ImGuiWindowFlags_NoDocking |
                                      ImGuiWindowFlags_NoFocusOnAppearing |
                                      ImGuiWindowFlags_NoNav;

    const InstanceStatusPacket &cur = s_InstanceState.Current;
    const float panelWidth = 256.0f;

    ImU32 stateAccent = ThemePalette::FiligreeGold;
    if (cur.State == kInstanceStateCompleted)
    {
        stateAccent = ThemePalette::EmeraldAccent;
    }
    else if (cur.State == kInstanceStateFailed || cur.State == kInstanceStateEvacuating)
    {
        stateAccent = ThemePalette::CrimsonAccent;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    if (ImGui::Begin("Instance##ModernInstanceHud", nullptr, winFlags))
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        DrawOrnateWindowChrome(dl, winPos, winSize, stateAccent, true, true, true);

        // Ornate Header Banner: Dungeon ID + Tier / Difficulty pill badge
        char titleBuf[48] = {};
        std::snprintf(
            titleBuf,
            sizeof(titleBuf),
            "Dungeon #%u",
            static_cast<unsigned>(cur.InstanceId));

        char tierBuf[48] = {};
        const unsigned whole = static_cast<unsigned>(cur.DifficultyScalar) / 100u;
        const unsigned frac = static_cast<unsigned>(cur.DifficultyScalar) % 100u;
        std::snprintf(
            tierBuf,
            sizeof(tierBuf),
            "T%u  %u.%02ux",
            static_cast<unsigned>(cur.ScalingTier),
            whole,
            frac);

        const float lineH = ImGui::GetTextLineHeight();
        const float bannerH = 28.0f;
        const ImVec2 headerMin = ImGui::GetCursorScreenPos();
        if (dl != nullptr)
        {
            const ImVec2 bannerMax(headerMin.x + panelWidth, headerMin.y + bannerH);
            DrawOrnateHeaderBanner(dl, headerMin, bannerMax, stateAccent, titleBuf, nullptr, ThemePalette::IvoryTitle);
            const ImVec2 tierSz = CalcOrnateBadgeSize(tierBuf, 6.0f, 1.5f);
            DrawOrnateBadge(
                dl,
                ImVec2(bannerMax.x - tierSz.x - 6.0f, std::floor(headerMin.y + (bannerH - tierSz.y) * 0.5f)),
                tierBuf,
                ThemePalette::FiligreeGold,
                ThemePalette::HighlightGild,
                6.0f,
                1.5f);
        }
        ImGui::Dummy(ImVec2(panelWidth, bannerH + 4.0f));

        // Status pill badge & Boss Phase row
        char stateUpper[24] = {};
        const char *stateLabel = InstanceHud_StateLabel(cur.State);
        {
            size_t j = 0;
            for (; stateLabel[j] != '\0' && j + 1u < sizeof(stateUpper); ++j)
            {
                stateUpper[j] =
                    static_cast<char>(std::toupper(static_cast<unsigned char>(stateLabel[j])));
            }
            stateUpper[j] = '\0';
        }

        char phaseBuf[40] = {};
        if (cur.BossPhase > 0u)
        {
            std::snprintf(phaseBuf, sizeof(phaseBuf), "Boss Phase %u", static_cast<unsigned>(cur.BossPhase));
        }
        else
        {
            std::snprintf(phaseBuf, sizeof(phaseBuf), "Exploration");
        }

        const ImVec2 statusMin = ImGui::GetCursorScreenPos();
        const ImVec2 stateBadgeSz = CalcOrnateBadgeSize(stateUpper, 6.5f, 1.5f);
        const float statusRowH = std::max(lineH, stateBadgeSz.y);
        if (dl != nullptr)
        {
            DrawOrnateBadge(dl, statusMin, stateUpper, stateAccent, 0u, 6.5f, 1.5f);
            const float phaseW = ImGui::CalcTextSize(phaseBuf).x;
            const ImVec2 phasePos(
                std::floor(statusMin.x + std::max(84.0f, panelWidth - phaseW)),
                std::floor(statusMin.y + (statusRowH - lineH) * 0.5f));
            dl->AddText(ImVec2(phasePos.x + 1.0f, phasePos.y + 1.0f), ThemePalette::TextShadow, phaseBuf);
            dl->AddText(
                phasePos,
                cur.BossPhase > 0u ? ThemePalette::WarmAmberAccent : ThemePalette::WarmParchment,
                phaseBuf);
        }
        ImGui::Dummy(ImVec2(panelWidth, statusRowH + 2.0f));

        OrnateSeparator(stateAccent, 4.0f);

        // Sculpted objective progress bar
        const float progress = InstanceHud_ComputeProgressFraction(s_InstanceState);
        const uint8_t completedCount = InstanceHud_CountCompletedObjectives(cur.ObjectivesMask);

        char objLabel[48] = {};
        if (cur.State == kInstanceStateCompleted)
        {
            std::snprintf(objLabel, sizeof(objLabel), "Dungeon Cleared (%u obj)", static_cast<unsigned>(completedCount));
        }
        else if (cur.State == kInstanceStateEvacuating)
        {
            std::snprintf(objLabel, sizeof(objLabel), "Evacuating Slot...");
        }
        else if (cur.State == kInstanceStateFailed)
        {
            std::snprintf(objLabel, sizeof(objLabel), "Instance Failed");
        }
        else
        {
            std::snprintf(objLabel, sizeof(objLabel), "Objectives: %u", static_cast<unsigned>(completedCount));
        }

        ImU32 barBottom = ThemePalette::CastBottom;
        ImU32 barTop = ThemePalette::CastTop;
        if (cur.State == kInstanceStateCompleted)
        {
            barBottom = ThemePalette::PoisonBottom;
            barTop = ThemePalette::PoisonTop;
        }
        else if (cur.State == kInstanceStateFailed || cur.State == kInstanceStateEvacuating)
        {
            barBottom = ThemePalette::HealthBottom;
            barTop = ThemePalette::HealthTop;
        }

        const ImVec2 barMin = ImGui::GetCursorScreenPos();
        const ImVec2 barMax(barMin.x + panelWidth, barMin.y + 18.0f);
        if (dl != nullptr)
        {
            DrawOrnateBar(dl, barMin, barMax, progress, barBottom, barTop, stateAccent, objLabel, true, true);
        }
        ImGui::Dummy(ImVec2(panelWidth, 21.0f));

        // Elapsed & Remaining countdown timers (smoothly interpolated from server sync)
        const uint32_t elapsedMs = InstanceHud_ComputeElapsedMs(s_InstanceState, g_Ticks);
        const uint32_t remainingMs = InstanceHud_ComputeRemainingMs(s_InstanceState, g_Ticks);

        char elapsedStr[16] = {};
        InstanceHud_FormatDuration(elapsedMs, elapsedStr, sizeof(elapsedStr));

        char timerLeft[32] = {};
        std::snprintf(timerLeft, sizeof(timerLeft), "Elapsed %s", elapsedStr);

        char timerRight[32] = {};
        const bool urgentRem = (cur.RemainingMs > 0u && remainingMs <= 60000u);
        if (cur.RemainingMs > 0u)
        {
            char remStr[16] = {};
            InstanceHud_FormatDuration(remainingMs, remStr, sizeof(remStr));
            std::snprintf(timerRight, sizeof(timerRight), "Left %s", remStr);
        }
        else
        {
            std::snprintf(timerRight, sizeof(timerRight), "Untimed");
        }

        const ImVec2 timeMin = ImGui::GetCursorScreenPos();
        const ImVec2 urgentSz = urgentRem ? CalcOrnateBadgeSize(timerRight, 6.0f, 1.5f) : ImVec2(0.0f, lineH);
        const float timeRowH = std::max(lineH, urgentSz.y);
        if (dl != nullptr)
        {
            const float leftY = std::floor(timeMin.y + (timeRowH - lineH) * 0.5f);
            dl->AddText(ImVec2(timeMin.x + 1.0f, leftY + 1.0f), ThemePalette::TextShadow, timerLeft);
            dl->AddText(ImVec2(timeMin.x, leftY), ThemePalette::MutedAshText, timerLeft);

            if (urgentRem)
            {
                DrawOrnateBadge(
                    dl,
                    ImVec2(timeMin.x + panelWidth - urgentSz.x, timeMin.y),
                    timerRight,
                    ThemePalette::CrimsonAccent,
                    ThemePalette::IvoryTitle,
                    6.0f,
                    1.5f);
            }
            else
            {
                const float rightW = ImGui::CalcTextSize(timerRight).x;
                const ImVec2 rightPos(
                    std::floor(timeMin.x + std::max(96.0f, panelWidth - rightW)),
                    leftY);
                dl->AddText(ImVec2(rightPos.x + 1.0f, rightPos.y + 1.0f), ThemePalette::TextShadow, timerRight);
                dl->AddText(rightPos, ThemePalette::IvoryTitle, timerRight);
            }
        }
        ImGui::Dummy(ImVec2(panelWidth, timeRowH + 1.0f));
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

#endif // XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
