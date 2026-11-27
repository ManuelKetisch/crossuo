// SPDX-License-Identifier: AGPL-3.0-or-later

#include "BossBarHud.h"

#if defined(XUO_ASSISTANT)

#include <cstdio>

#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "../core/global.h"
#include "../core/world.h"
#include "Network/ModernProtocol.h"
#include "Party.h"
#include "SelectedObject.h"
#include "Spells.h"
#include "TargetGump.h"

namespace xuoassist {
namespace hud {

namespace {

static constexpr uint8_t kWireStateStart = 0u;
static constexpr uint8_t kWireStateUpdate = 1u;
static constexpr uint8_t kWireStateFinish = 2u;
static constexpr uint8_t kWireStateInterrupt = 3u;
static constexpr uint8_t kWireFlagInterruptible = 0x01u;
static constexpr uint8_t kWireFlagChanneled = 0x02u;

BossCastState s_BossCastState;
BossCastTracker s_BossCastTracker;

ModernProtocol::HandlerId s_BossCastHandlerId = 0u;
ModernProtocol::HandlerId s_BossWelcomeHandlerId = 0u;
ModernProtocol::HandlerId s_BossCapsChangedHandlerId = 0u;
bool s_BossWasNegotiated = false;

void CopyStr(char *dst, size_t dstSize, const char *src)
{
    if (dst == nullptr || dstSize == 0)
    {
        return;
    }
    if (src == nullptr)
    {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dstSize, "%s", src);
}

void ResolveEnemySpellName(uint16_t clientSpellId, char *outBuf, size_t outSize)
{
    if (outBuf == nullptr || outSize == 0u)
    {
        return;
    }
    if (clientSpellId == 0u)
    {
        CopyStr(outBuf, outSize, "Casting");
        return;
    }
    const Spell *spell = GetSpellById(clientSpellId);
    if (spell != nullptr && spell->Name != nullptr && spell->Name[0] != '\0')
    {
        CopyStr(outBuf, outSize, spell->Name);
        return;
    }
    snprintf(outBuf, outSize, "Spell #%u", static_cast<unsigned>(clientSpellId));
}

bool IsEntryLive(const BossCastState &entry, uint32_t nowTicks)
{
    if (!entry.Active || entry.TargetSerial == 0u)
    {
        return false;
    }
    return BossBar_GetCastProgress(entry, entry.TargetSerial, nowTicks) >= 0.0f;
}

void HandleBossWireCastBar(uint8_t /*op*/, const uint8_t *payload, size_t payloadLen)
{
    BossWireCastBarPacket packet;
    if (!BossBar_DecodeCastBarPayload(payload, payloadLen, packet))
    {
        return;
    }
    if (packet.CasterSerial == 0u || packet.CasterSerial == g_PlayerSerial)
    {
        return;
    }

    const uint16_t clientSpellId =
        (packet.SpellId == kUnknownBossWireSpellId) ? 0u : static_cast<uint16_t>(packet.SpellId + 1u);
    char spellName[48] = {};
    ResolveEnemySpellName(clientSpellId, spellName, sizeof(spellName));
    BossBar_ApplyCastBarPacket(s_BossCastTracker, g_PlayerSerial, packet, spellName, g_Ticks);

    // Keep legacy single-slot s_BossCastState mirrored for the latest caster.
    const BossCastState *updated = BossBar_FindTargetCast(
        s_BossCastTracker, packet.CasterSerial, g_Ticks);
    if (updated != nullptr)
    {
        s_BossCastState = *updated;
    }
    else if (s_BossCastState.TargetSerial == packet.CasterSerial)
    {
        s_BossCastState = BossCastState();
    }
}

void HandleBossProtocolWelcome(const ModernProtocol::WelcomeInfo & /*info*/)
{
    BossBar_ClearAllCasts(s_BossCastTracker);
    s_BossCastState = BossCastState();
}

void HandleBossProtocolCapsChanged(const ModernProtocol::CapsChangeInfo &info)
{
    if ((info.RevokedCapFlags & ModernProtocol::Cap_CastBar) != 0ULL)
    {
        BossBar_ClearAllCasts(s_BossCastTracker);
        s_BossCastState = BossCastState();
    }
}

struct BossBarProtocolRegistrar
{
    BossBarProtocolRegistrar()
    {
        BossBarHud_RegisterProtocol();
    }
};

// Registers handlers at startup so enemy casts arriving before the first HUD draw are captured.
BossBarProtocolRegistrar s_BossBarProtocolRegistrar;

CGameCharacter *ResolveActiveTarget()
{
    if (g_World == nullptr)
    {
        return nullptr;
    }

    const uint32_t candidates[3] = {
        g_LastAttackObject,
        g_NewTargetSystem.Serial,
        g_SelectedObject.Serial
    };

    for (int i = 0; i < 3; ++i)
    {
        const uint32_t serial = candidates[i];
        if (serial == 0u || serial == g_PlayerSerial)
        {
            continue;
        }
        CGameCharacter *ch = g_World->FindWorldCharacter(serial);
        if (ch != nullptr)
        {
            return ch;
        }
    }
    return nullptr;
}

} // namespace

float BossBar_ComputeHpFraction(const BossTargetSnapshot &target)
{
    if (target.Dead)
    {
        return 0.0f;
    }
    if (target.MaxHits > 0u)
    {
        const float raw = static_cast<float>(target.Hits) / static_cast<float>(target.MaxHits);
        return ClampFraction(raw);
    }
    if (target.HitsPercent > 0u)
    {
        return ClampFraction(static_cast<float>(target.HitsPercent) / 100.0f);
    }
    return 0.0f;
}

int BossBar_ComputeHpPercent(const BossTargetSnapshot &target)
{
    if (target.Dead)
    {
        return 0;
    }
    if (target.MaxHits > 0u)
    {
        int pct = static_cast<int>(
            (static_cast<uint32_t>(target.Hits) * 100u + (target.MaxHits / 2u)) / target.MaxHits);
        if (pct < 0)
        {
            pct = 0;
        }
        if (pct > 100)
        {
            pct = 100;
        }
        return pct;
    }
    return target.HitsPercent > 100u ? 100 : static_cast<int>(target.HitsPercent);
}

void BossBar_SetTargetCast(
    BossCastState &state,
    uint32_t targetSerial,
    const char *spellName,
    uint32_t durationMs,
    uint32_t nowTicks)
{
    if (targetSerial == 0u || durationMs == 0u)
    {
        BossBar_ClearTargetCast(state, targetSerial);
        return;
    }
    state = BossCastState();
    state.Active = true;
    state.TargetSerial = targetSerial;
    state.StartTicks = nowTicks;
    state.DurationMs = durationMs;
    CopyStr(state.SpellName, sizeof(state.SpellName), spellName);
}

void BossBar_ClearTargetCast(BossCastState &state, uint32_t targetSerial)
{
    if (targetSerial == 0u || state.TargetSerial == targetSerial)
    {
        state = BossCastState();
    }
}

bool BossBar_IsCastInterruptFlashing(const BossCastState &state, uint32_t nowTicks)
{
    if (!state.Active || !state.Interrupted)
    {
        return false;
    }
    return static_cast<int32_t>(state.FlashEndTicks - nowTicks) > 0;
}

float BossBar_GetCastProgress(
    const BossCastState &state,
    uint32_t targetSerial,
    uint32_t nowTicks)
{
    if (!state.Active || state.TargetSerial == 0u || state.TargetSerial != targetSerial)
    {
        return -1.0f;
    }
    if (state.Interrupted)
    {
        return BossBar_IsCastInterruptFlashing(state, nowTicks)
                   ? ClampFraction(state.InterruptedProgress)
                   : -1.0f;
    }
    if (state.DurationMs == 0u)
    {
        return -1.0f;
    }
    const int32_t elapsed = static_cast<int32_t>(nowTicks - state.StartTicks);
    if (elapsed < 0)
    {
        return 0.0f;
    }
    if (static_cast<uint32_t>(elapsed) >= state.DurationMs)
    {
        return -1.0f;
    }
    return static_cast<float>(elapsed) / static_cast<float>(state.DurationMs);
}

uint32_t BossBar_GetCastRemainingMs(
    const BossCastState &state,
    uint32_t targetSerial,
    uint32_t nowTicks)
{
    if (!state.Active || state.Interrupted || state.TargetSerial == 0u ||
        state.TargetSerial != targetSerial || state.DurationMs == 0u)
    {
        return 0u;
    }
    const int32_t elapsed = static_cast<int32_t>(nowTicks - state.StartTicks);
    if (elapsed < 0)
    {
        return state.DurationMs;
    }
    if (static_cast<uint32_t>(elapsed) >= state.DurationMs)
    {
        return 0u;
    }
    return state.DurationMs - static_cast<uint32_t>(elapsed);
}

bool BossBar_DecodeCastBarPayload(
    const uint8_t *payload,
    size_t payloadLen,
    BossWireCastBarPacket &outPacket)
{
    if (payload == nullptr || payloadLen != kBossCastPayloadBytes)
    {
        return false;
    }
    const uint8_t rawState = payload[4];
    if (rawState > kWireStateInterrupt)
    {
        return false;
    }

    outPacket.CasterSerial = ModernProtocol::ReadU32BE(payload + 0);
    outPacket.State = rawState;
    outPacket.SpellId = ModernProtocol::ReadU16BE(payload + 5);
    outPacket.RemainingMs = ModernProtocol::ReadU32BE(payload + 7);
    outPacket.TotalDurationMs = ModernProtocol::ReadU32BE(payload + 11);
    outPacket.Flags = payload[15];
    return true;
}

void BossBar_ApplyCastBarPacket(
    BossCastTracker &tracker,
    uint32_t localPlayerSerial,
    const BossWireCastBarPacket &packet,
    const char *resolvedSpellName,
    uint32_t nowTicks)
{
    if (packet.CasterSerial == 0u ||
        (localPlayerSerial != 0u && packet.CasterSerial == localPlayerSerial))
    {
        return;
    }

    const uint16_t clientSpellId =
        (packet.SpellId == kUnknownBossWireSpellId) ? 0u : static_cast<uint16_t>(packet.SpellId + 1u);

    // Find existing slot for this caster, or first inactive/expired slot.
    BossCastState *existing = nullptr;
    BossCastState *freeSlot = nullptr;
    BossCastState *oldestSlot = &tracker.Entries[0];
    int32_t oldestAge = -1;

    for (size_t i = 0; i < kMaxTrackedEnemyCasts; ++i)
    {
        BossCastState &entry = tracker.Entries[i];
        if (entry.Active && entry.TargetSerial == packet.CasterSerial)
        {
            existing = &entry;
            break;
        }
        if (!IsEntryLive(entry, nowTicks))
        {
            entry = BossCastState();
            if (freeSlot == nullptr)
            {
                freeSlot = &entry;
            }
        }
        else
        {
            const int32_t age = static_cast<int32_t>(nowTicks - entry.StartTicks);
            if (age > oldestAge)
            {
                oldestAge = age;
                oldestSlot = &entry;
            }
        }
    }

    if (packet.State == kWireStateFinish)
    {
        if (existing != nullptr)
        {
            *existing = BossCastState();
        }
        return;
    }

    if (packet.State == kWireStateInterrupt)
    {
        BossCastState *slot = (existing != nullptr) ? existing : (freeSlot != nullptr ? freeSlot : oldestSlot);
        float frozenProgress = 1.0f;
        char savedName[48] = {};
        if (existing != nullptr && !existing->Interrupted)
        {
            const float cur = BossBar_GetCastProgress(*existing, packet.CasterSerial, nowTicks);
            if (cur >= 0.0f)
            {
                frozenProgress = cur;
            }
            if (existing->SpellName[0] != '\0')
            {
                CopyStr(savedName, sizeof(savedName), existing->SpellName);
            }
        }
        if (resolvedSpellName != nullptr && resolvedSpellName[0] != '\0')
        {
            CopyStr(savedName, sizeof(savedName), resolvedSpellName);
        }
        else if (savedName[0] == '\0')
        {
            CopyStr(savedName, sizeof(savedName), "Casting");
        }

        *slot = BossCastState();
        slot->Active = true;
        slot->Interrupted = true;
        slot->Flags = static_cast<uint8_t>(
            packet.Flags & (kWireFlagInterruptible | kWireFlagChanneled));
        slot->SpellId = clientSpellId;
        slot->TargetSerial = packet.CasterSerial;
        slot->StartTicks = nowTicks;
        slot->DurationMs = packet.TotalDurationMs;
        slot->FlashEndTicks = nowTicks + kBossCastInterruptFlashMs;
        slot->InterruptedProgress = (frozenProgress > 0.12f) ? frozenProgress : 1.0f;
        CopyStr(slot->SpellName, sizeof(slot->SpellName), savedName);
        return;
    }

    if (packet.State == kWireStateStart || packet.State == kWireStateUpdate)
    {
        const uint32_t totalMs =
            (packet.TotalDurationMs > 0u) ? packet.TotalDurationMs : packet.RemainingMs;
        if (totalMs == 0u || packet.RemainingMs == 0u)
        {
            if (existing != nullptr)
            {
                *existing = BossCastState();
            }
            return;
        }
        const uint32_t remMs = (packet.RemainingMs <= totalMs) ? packet.RemainingMs : totalMs;
        const uint32_t elapsedMs = totalMs - remMs;

        BossCastState *slot = (existing != nullptr) ? existing : (freeSlot != nullptr ? freeSlot : oldestSlot);
        *slot = BossCastState();
        slot->Active = true;
        slot->Interrupted = false;
        slot->Flags = static_cast<uint8_t>(
            packet.Flags & (kWireFlagInterruptible | kWireFlagChanneled));
        slot->SpellId = clientSpellId;
        slot->TargetSerial = packet.CasterSerial;
        slot->StartTicks = nowTicks - elapsedMs;
        slot->DurationMs = totalMs;
        CopyStr(
            slot->SpellName,
            sizeof(slot->SpellName),
            (resolvedSpellName != nullptr && resolvedSpellName[0] != '\0')
                ? resolvedSpellName
                : "Casting");
    }
}

const BossCastState *BossBar_FindTargetCast(
    const BossCastTracker &tracker,
    uint32_t targetSerial,
    uint32_t nowTicks)
{
    if (targetSerial == 0u)
    {
        return nullptr;
    }
    for (size_t i = 0; i < kMaxTrackedEnemyCasts; ++i)
    {
        const BossCastState &entry = tracker.Entries[i];
        if (entry.Active && entry.TargetSerial == targetSerial &&
            BossBar_GetCastProgress(entry, targetSerial, nowTicks) >= 0.0f)
        {
            return &entry;
        }
    }
    return nullptr;
}

void BossBar_ClearAllCasts(BossCastTracker &tracker)
{
    for (size_t i = 0; i < kMaxTrackedEnemyCasts; ++i)
    {
        tracker.Entries[i] = BossCastState();
    }
}

BossCastState &BossBarHud_CastState()
{
    return s_BossCastState;
}

BossCastTracker &BossBarHud_CastTracker()
{
    return s_BossCastTracker;
}

void BossBarHud_SetTargetCast(
    uint32_t targetSerial,
    const char *spellName,
    uint32_t durationMs,
    uint32_t nowTicks)
{
    BossBar_SetTargetCast(s_BossCastState, targetSerial, spellName, durationMs, nowTicks);
    BossWireCastBarPacket pkt;
    pkt.CasterSerial = targetSerial;
    pkt.State = (durationMs > 0u) ? kWireStateStart : kWireStateFinish;
    pkt.RemainingMs = durationMs;
    pkt.TotalDurationMs = durationMs;
    BossBar_ApplyCastBarPacket(s_BossCastTracker, 0u, pkt, spellName, nowTicks);
}

void BossBarHud_ClearTargetCast(uint32_t targetSerial)
{
    BossBar_ClearTargetCast(s_BossCastState, targetSerial);
    if (targetSerial == 0u)
    {
        BossBar_ClearAllCasts(s_BossCastTracker);
    }
    else
    {
        for (size_t i = 0; i < kMaxTrackedEnemyCasts; ++i)
        {
            if (s_BossCastTracker.Entries[i].TargetSerial == targetSerial)
            {
                s_BossCastTracker.Entries[i] = BossCastState();
            }
        }
    }
}

void BossBarHud_RegisterProtocol()
{
    if (s_BossCastHandlerId == 0u)
    {
        s_BossCastHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_CastBar, HandleBossWireCastBar);
    }
    if (s_BossWelcomeHandlerId == 0u)
    {
        s_BossWelcomeHandlerId = ModernProtocol::RegisterWelcomeHandler(HandleBossProtocolWelcome);
    }
    if (s_BossCapsChangedHandlerId == 0u)
    {
        s_BossCapsChangedHandlerId = ModernProtocol::RegisterCapsChangedHandler(
            HandleBossProtocolCapsChanged);
    }
}

void BossBarHud_UnregisterProtocol()
{
    if (s_BossCastHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(ModernProtocol::Op_CastBar, s_BossCastHandlerId);
        s_BossCastHandlerId = 0u;
    }
    if (s_BossWelcomeHandlerId != 0u)
    {
        ModernProtocol::UnregisterWelcomeHandler(s_BossWelcomeHandlerId);
        s_BossWelcomeHandlerId = 0u;
    }
    if (s_BossCapsChangedHandlerId != 0u)
    {
        ModernProtocol::UnregisterCapsChangedHandler(s_BossCapsChangedHandlerId);
        s_BossCapsChangedHandlerId = 0u;
    }
}

void BossBarHud_Reset()
{
    // Preserve ModernProtocol subscriptions across logout/reconnect and HUD toggles.
    BossBar_ClearAllCasts(s_BossCastTracker);
    s_BossCastState = BossCastState();
    s_BossWasNegotiated = false;
}

void BossBarHud_Draw()
{
    if (ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    BossBarHud_RegisterProtocol();

    // Clear tracked enemy casts if the session disconnected or dropped ModernProtocol.
    const bool negotiated = ModernProtocol::IsNegotiated();
    if (s_BossWasNegotiated && !negotiated)
    {
        BossBar_ClearAllCasts(s_BossCastTracker);
        s_BossCastState = BossCastState();
    }
    s_BossWasNegotiated = negotiated;

    // Prune expired, out-of-range, or dead casters whose Finish/Interrupt packet cannot arrive.
    auto shouldPrune = [](const BossCastState &entry, uint32_t nowTicks) -> bool {
        if (!entry.Active)
        {
            return false;
        }
        if (!IsEntryLive(entry, nowTicks) || g_World == nullptr)
        {
            return true;
        }
        CGameCharacter *ch = g_World->FindWorldCharacter(entry.TargetSerial);
        if (ch == nullptr)
        {
            return true;
        }
        if (ch->IsDead() && !BossBar_IsCastInterruptFlashing(entry, nowTicks))
        {
            return true;
        }
        return false;
    };

    for (size_t i = 0; i < kMaxTrackedEnemyCasts; ++i)
    {
        if (shouldPrune(s_BossCastTracker.Entries[i], g_Ticks))
        {
            s_BossCastTracker.Entries[i] = BossCastState();
        }
    }
    if (shouldPrune(s_BossCastState, g_Ticks))
    {
        s_BossCastState = BossCastState();
    }

    CGameCharacter *target = ResolveActiveTarget();
    if (target == nullptr)
    {
        return;
    }

    BossTargetSnapshot snap;
    snap.Serial = target->Serial;
    snap.Hits = target->Hits;
    snap.MaxHits = target->MaxHits;
    snap.HitsPercent = target->HitsPercent;
    snap.Notoriety = target->Notoriety;
    snap.Poisoned = target->IsPoisoned();
    snap.Mortal = target->YellowHits();
    snap.Dead = target->IsDead();
    snap.ShowExactHits =
        target->CanChangeName || g_Party.Contains(static_cast<int>(target->Serial));
    const astr_t rawName = target->GetName();
    CopyStr(snap.Name, sizeof(snap.Name), rawName.empty() ? "Unknown Target" : rawName.c_str());

    const BossCastState *activeCast = BossBar_FindTargetCast(
        s_BossCastTracker, snap.Serial, g_Ticks);
    if (activeCast == nullptr &&
        BossBar_GetCastProgress(s_BossCastState, snap.Serial, g_Ticks) >= 0.0f)
    {
        activeCast = &s_BossCastState;
    }

    const float castProgress =
        (activeCast != nullptr) ? BossBar_GetCastProgress(*activeCast, snap.Serial, g_Ticks) : -1.0f;
    const bool showEnemyCast =
        (activeCast != nullptr && castProgress >= 0.0f &&
         (!snap.Dead || BossBar_IsCastInterruptFlashing(*activeCast, g_Ticks)));

    const float barWidth = 360.0f;
    const float winWidth = barWidth + 24.0f;
    const float winHeight = showEnemyCast ? 78.0f : 56.0f;

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f, viewport->WorkPos.y + 18.0f),
        ImGuiCond_Always,
        ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(winWidth, winHeight), ImGuiCond_Always);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoTitleBar;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
    if (ImGui::Begin("##ModernHudBossBar", nullptr, flags))
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const ImU32 notoCol = NotorietyColor(snap.Notoriety);

        DrawBeveledFrame(
            dl,
            winPos,
            ImVec2(winPos.x + winSize.x, winPos.y + winSize.y),
            ThemePalette::ObsidianBg,
            ThemePalette::AgedBronze,
            4.0f,
            1.5f);

        // Header row: notoriety ring emblem + target name + status tags
        const ImVec2 headerPos = ImGui::GetCursorScreenPos();
        const ImVec2 ringCenter(headerPos.x + 7.0f, headerPos.y + 8.0f);
        dl->AddCircleFilled(ringCenter, 5.5f, notoCol, 16);
        dl->AddCircle(ringCenter, 6.5f, ThemePalette::AgedBronze, 16, 1.2f);

        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 18.0f);
        ImGui::TextUnformatted(snap.Name);

        const char *notoLabel = NotorietyLabel(snap.Notoriety);
        if (notoLabel[0] != '\0')
        {
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(notoCol), "[%s]", notoLabel);
        }
        if (snap.Dead)
        {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::TextDisabled("Dead");
        }
        else
        {
            if (snap.Poisoned)
            {
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.45f, 1.0f), "Poisoned");
            }
            if (snap.Mortal)
            {
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.25f, 1.0f), "Mortal");
            }
        }

        // Target HP bar
        const float hpFrac = BossBar_ComputeHpFraction(snap);
        const int hpPct = BossBar_ComputeHpPercent(snap);
        ImU32 fillBottom = ThemePalette::HealthBottom;
        ImU32 fillTop = ThemePalette::HealthTop;
        if (snap.Poisoned)
        {
            fillBottom = ThemePalette::PoisonBottom;
            fillTop = ThemePalette::PoisonTop;
        }
        else if (snap.Mortal)
        {
            fillBottom = ThemePalette::MortalBottom;
            fillTop = ThemePalette::MortalTop;
        }

        char hpLabel[48] = {};
        if (snap.Dead)
        {
            snprintf(hpLabel, sizeof(hpLabel), "Slain (0%%)");
        }
        else if (snap.ShowExactHits && snap.MaxHits > 0u)
        {
            snprintf(
                hpLabel,
                sizeof(hpLabel),
                "%u / %u  (%d%%)",
                static_cast<unsigned>(snap.Hits),
                static_cast<unsigned>(snap.MaxHits),
                hpPct);
        }
        else
        {
            snprintf(hpLabel, sizeof(hpLabel), "%d%%", hpPct);
        }

        const ImVec2 barMin = ImGui::GetCursorScreenPos();
        const ImVec2 barMax(barMin.x + barWidth, barMin.y + 18.0f);
        DrawVitalBar(dl, barMin, barMax, hpFrac, fillBottom, fillTop, notoCol, hpLabel);
        ImGui::Dummy(ImVec2(barWidth, 18.0f));

        // Enemy castbar slot (populated by MOD-022 0x03 cast telemetry)
        if (showEnemyCast)
        {
            const bool interrupted = BossBar_IsCastInterruptFlashing(*activeCast, g_Ticks);
            const char *spellName =
                activeCast->SpellName[0] != '\0' ? activeCast->SpellName : "Casting";
            char castLabel[80] = {};
            if (interrupted)
            {
                snprintf(castLabel, sizeof(castLabel), "%s  Interrupted", spellName);
            }
            else
            {
                const uint32_t remMs = BossBar_GetCastRemainingMs(*activeCast, snap.Serial, g_Ticks);
                snprintf(
                    castLabel,
                    sizeof(castLabel),
                    "%s  %.1fs",
                    spellName,
                    static_cast<double>(remMs) / 1000.0);
            }

            const ImU32 castBottom = interrupted ? ThemePalette::HealthBottom : ThemePalette::EnemyCastBottom;
            const ImU32 castTop = interrupted ? ThemePalette::HealthTop : ThemePalette::EnemyCastTop;
            const ImU32 castBorder =
                interrupted
                    ? IM_COL32(240, 72, 72, 255)
                    : (((activeCast->Flags & kWireFlagInterruptible) != 0u)
                           ? ThemePalette::BrightGold
                           : ThemePalette::AgedBronzeDim);

            const ImVec2 cMin = ImGui::GetCursorScreenPos();
            const ImVec2 cMax(cMin.x + barWidth, cMin.y + 16.0f);
            DrawVitalBar(
                dl,
                cMin,
                cMax,
                castProgress,
                castBottom,
                castTop,
                castBorder,
                castLabel);
            ImGui::Dummy(ImVec2(barWidth, 16.0f));
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
