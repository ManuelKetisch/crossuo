// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstddef>
#include <cstdint>
#include <vector>

namespace xuoassist {
namespace hud {

// Canonical 0x09 PetDirective wire constants (ADR-002 §3.3)
static constexpr size_t kPetDirectivePayloadBytes = 10u;
static constexpr uint8_t kPetDirectiveAggressive = 0u;
static constexpr uint8_t kPetDirectiveDefensive = 1u;
static constexpr uint8_t kPetDirectivePassive = 2u;
static constexpr uint8_t kPetDirectiveDodgeTelegraph = 3u;
static constexpr uint8_t kPetDirectiveTauntHold = 4u;
static constexpr uint8_t kPetDirectiveCount = 5u;
static constexpr uint8_t kPetDirectiveRevoke = 0xFFu;

// Authoritative PetCombatRole state bytes (0xFF = Locked < Lv. 10)
static constexpr uint8_t kPetRoleNone = 0u;
static constexpr uint8_t kPetRoleGuardian = 1u;
static constexpr uint8_t kPetRoleStriker = 2u;
static constexpr uint8_t kPetRoleScout = 3u;
static constexpr uint8_t kPetRoleLocked = 0xFFu;

static constexpr size_t kMaxTrackedCompanions = 16u;

enum class CompanionOrder : uint8_t
{
    Kill = 0,
    Follow = 1,
    FollowMe = 2,
    Guard = 3,
    Stay = 4,
    Stop = 5,
    Come = 6,
    Drop = 7,
    Friend = 8,
    Unfriend = 9,
    Transfer = 10,
    Rename = 11,
    Release = 12
};

struct PetDirectivePacket
{
    uint32_t PetSerial = 0u;
    uint8_t Directive = kPetDirectiveAggressive;
    uint32_t TargetSerial = 0u;
    uint8_t RoleState = kPetRoleLocked;
};

struct CompanionEntry
{
    uint32_t PetSerial = 0u;
    uint8_t Directive = kPetDirectiveAggressive;
    uint32_t TargetSerial = 0u;
    uint8_t RoleState = kPetRoleLocked;
    uint32_t LastSyncTicks = 0u;
    bool Selected = false;
};

struct CompanionHudState
{
    std::vector<CompanionEntry> Companions;
    uint32_t LastCommandTicks = 0u;
    bool HasSentCommand = false;
};

// Pure codec & state helpers (no ImGui/GL/world globals; safe for standalone C++14 L1 tests).
bool CompanionHud_DecodeDirective(
    const uint8_t *payload,
    size_t payloadLen,
    PetDirectivePacket &outPacket);

bool CompanionHud_EncodeDirective(
    uint32_t petSerial,
    uint8_t directive,
    uint32_t targetSerial,
    std::vector<uint8_t> &outPayload);

bool CompanionHud_ApplyPacket(
    CompanionHudState &state,
    const PetDirectivePacket &packet,
    uint32_t nowTicks);

bool CompanionHud_EncodeOrder(
    const CompanionHudState &state,
    CompanionOrder order,
    std::vector<uint8_t> &outPayload);

void CompanionHud_ClearState(CompanionHudState &state);

const CompanionEntry *CompanionHud_FindCompanion(
    const CompanionHudState &state,
    uint32_t petSerial);

const char *CompanionHud_DirectiveLabel(uint8_t directive);
const char *CompanionHud_DirectiveShortLabel(uint8_t directive);
const char *CompanionHud_RoleBadgeLabel(uint8_t roleState);
bool CompanionHud_IsRoleUnlocked(uint8_t roleState);

// Runtime HUD API (call CompanionHud_Draw inside ThemeGuard with valid ImGui context).
void CompanionHud_RegisterProtocol();
void CompanionHud_UnregisterProtocol();
void CompanionHud_Draw();
void CompanionHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
