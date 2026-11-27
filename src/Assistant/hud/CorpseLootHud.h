// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstdint>
#include <deque>
#include <functional>

namespace xuoassist {
namespace hud {

static constexpr uint32_t kCorpseLootMinActionDelayMs = 650;

struct CorpseLootRequest
{
    uint32_t CorpseSerial = 0;
    uint32_t ItemSerial = 0;
    uint32_t Count = 1;
};

struct CorpseLootQueue
{
    std::deque<CorpseLootRequest> Pending;
    uint32_t LastActionTicks = 0;
    uint32_t ActionDelayMs = kCorpseLootMinActionDelayMs;
    bool HasDispatchedAny = false;
};

using CorpseLootValidateFn =
    std::function<bool(uint32_t corpseSerial, uint32_t itemSerial, uint32_t &outCount)>;

// Pure timer-paced loot queue helpers (safe for standalone L1 unit tests without ImGui/GL).
void CorpseLoot_ClearQueue(CorpseLootQueue &queue);
bool CorpseLoot_Enqueue(
    CorpseLootQueue &queue,
    uint32_t corpseSerial,
    uint32_t itemSerial,
    uint32_t count);
bool CorpseLoot_CanDispatch(
    const CorpseLootQueue &queue,
    uint32_t nowTicks,
    bool cursorBusy,
    bool playerDead,
    bool targeting);
bool CorpseLoot_PopNextValid(
    CorpseLootQueue &queue,
    uint32_t nowTicks,
    bool cursorBusy,
    bool playerDead,
    bool targeting,
    const CorpseLootValidateFn &validateItem,
    CorpseLootRequest &outReq);

bool CorpseLoot_MatchesFilter(uint16_t graphic, bool goldOnly, bool reagentsOnly);

// Runtime HUD API (call inside ThemeGuard with valid ImGui context).
uint32_t CorpseLootHud_GetHoveredSerial();
void CorpseLootHud_Draw();
void CorpseLootHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
