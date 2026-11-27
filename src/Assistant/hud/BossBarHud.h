// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstddef>
#include <cstdint>

namespace xuoassist {
namespace hud {

static constexpr size_t kBossCastPayloadBytes = 16u;
static constexpr size_t kMaxTrackedEnemyCasts = 16u;
static constexpr uint32_t kBossCastInterruptFlashMs = 450u;
static constexpr uint16_t kUnknownBossWireSpellId = 0xFFFFu;

struct BossTargetSnapshot
{
    uint32_t Serial = 0;
    uint16_t Hits = 0;
    uint16_t MaxHits = 0;
    uint8_t HitsPercent = 0;
    uint8_t Notoriety = 0;
    bool Poisoned = false;
    bool Mortal = false;
    bool Dead = false;
    bool ShowExactHits = false;
    char Name[64] = {};
};

struct BossCastState
{
    bool Active = false;
    bool Interrupted = false;
    uint8_t Flags = 0u;
    uint16_t SpellId = 0u;
    uint32_t TargetSerial = 0;
    uint32_t StartTicks = 0;
    uint32_t DurationMs = 0;
    uint32_t FlashEndTicks = 0;
    float InterruptedProgress = 0.0f;
    char SpellName[48] = {};
};

struct BossWireCastBarPacket
{
    uint32_t CasterSerial = 0u;
    uint8_t State = 0u;
    uint16_t SpellId = 0u; // ModernUO SpellRegistry ID (0-based; client spell ID = SpellId + 1)
    uint32_t RemainingMs = 0u;
    uint32_t TotalDurationMs = 0u;
    uint8_t Flags = 0u;
};

struct BossCastTracker
{
    BossCastState Entries[kMaxTrackedEnemyCasts];
};

// Pure helpers (safe for headless L1 unit tests without ImGui/GL).
float BossBar_ComputeHpFraction(const BossTargetSnapshot &target);
int BossBar_ComputeHpPercent(const BossTargetSnapshot &target);
void BossBar_SetTargetCast(
    BossCastState &state,
    uint32_t targetSerial,
    const char *spellName,
    uint32_t durationMs,
    uint32_t nowTicks);
void BossBar_ClearTargetCast(BossCastState &state, uint32_t targetSerial = 0);
bool BossBar_IsCastInterruptFlashing(const BossCastState &state, uint32_t nowTicks);
float BossBar_GetCastProgress(
    const BossCastState &state,
    uint32_t targetSerial,
    uint32_t nowTicks);
uint32_t BossBar_GetCastRemainingMs(
    const BossCastState &state,
    uint32_t targetSerial,
    uint32_t nowTicks);

// Pure ADR-002 0x03 multi-enemy cast tracking helpers (headless L1 testable).
bool BossBar_DecodeCastBarPayload(
    const uint8_t *payload,
    size_t payloadLen,
    BossWireCastBarPacket &outPacket);
void BossBar_ApplyCastBarPacket(
    BossCastTracker &tracker,
    uint32_t localPlayerSerial,
    const BossWireCastBarPacket &packet,
    const char *resolvedSpellName,
    uint32_t nowTicks);
const BossCastState *BossBar_FindTargetCast(
    const BossCastTracker &tracker,
    uint32_t targetSerial,
    uint32_t nowTicks);
void BossBar_ClearAllCasts(BossCastTracker &tracker);

// Global singleton API (MOD-022 0x03 enemy cast packets hook directly into these).
BossCastState &BossBarHud_CastState();
BossCastTracker &BossBarHud_CastTracker();
void BossBarHud_SetTargetCast(
    uint32_t targetSerial,
    const char *spellName,
    uint32_t durationMs,
    uint32_t nowTicks);
void BossBarHud_ClearTargetCast(uint32_t targetSerial = 0);

// Idempotent ModernProtocol 0x03 subscription lifecycle.
void BossBarHud_RegisterProtocol();
void BossBarHud_UnregisterProtocol();

// ImGui rendering entry point (must be called inside ThemeGuard with valid ImGui context).
void BossBarHud_Draw();
void BossBarHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
