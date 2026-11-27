// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstddef>
#include <cstdint>

namespace xuoassist {
namespace hud {

// Canonical 0x0A InstanceStatus wire constants (ADR-002 §3.3)
static constexpr size_t kInstanceStatusPayloadBytes = 16u;
static constexpr size_t kInstanceStatusFrameBytes = 21u;

static constexpr uint8_t kInstanceStateNone = 0u;
static constexpr uint8_t kInstanceStateActive = 1u;
static constexpr uint8_t kInstanceStateCompleted = 2u;
static constexpr uint8_t kInstanceStateFailed = 3u;
static constexpr uint8_t kInstanceStateEvacuating = 4u;
static constexpr uint8_t kInstanceStateMax = kInstanceStateEvacuating;

struct InstanceStatusPacket
{
    uint16_t InstanceId = 0u;
    uint8_t State = kInstanceStateNone;
    uint8_t ScalingTier = 0u;
    uint8_t DifficultyScalar = 100u;
    uint32_t ElapsedMs = 0u;
    uint32_t RemainingMs = 0u;
    uint16_t ObjectivesMask = 0u;
    uint8_t BossPhase = 0u;
};

struct InstanceHudState
{
    bool Active = false;
    InstanceStatusPacket Current;
    uint32_t LastSyncTicks = 0u;
    bool HasSync = false;
};

// Pure codec & state helpers (no ImGui/GL/world globals; safe for standalone C++14 L1 tests).
bool InstanceHud_DecodeStatus(
    const uint8_t *payload,
    size_t payloadLen,
    InstanceStatusPacket &outPacket);

bool InstanceHud_ApplyPacket(
    InstanceHudState &state,
    const InstanceStatusPacket &packet,
    uint32_t nowTicks);

void InstanceHud_ClearState(InstanceHudState &state);

uint32_t InstanceHud_ComputeElapsedMs(const InstanceHudState &state, uint32_t nowTicks);
uint32_t InstanceHud_ComputeRemainingMs(const InstanceHudState &state, uint32_t nowTicks);
uint8_t InstanceHud_CountCompletedObjectives(uint16_t objectivesMask);
float InstanceHud_ComputeProgressFraction(const InstanceHudState &state);
const char *InstanceHud_StateLabel(uint8_t state);
void InstanceHud_FormatDuration(uint32_t durationMs, char *outBuf, size_t outSize);

// Protocol lifecycle & runtime HUD API (call InstanceHud_Draw inside ThemeGuard with valid ImGui context).
void InstanceHud_RegisterProtocol();
void InstanceHud_UnregisterProtocol();
void InstanceHud_Reset();

#if defined(XUO_HUD_UNIT_TEST)
void InstanceHud_SetTestRuntimeContext(uint32_t playerSerial, uint32_t nowTicks);
const InstanceHudState &InstanceHud_GetRuntimeState();
#else
void InstanceHud_Draw();
#endif

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
