// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstddef>
#include <cstdint>

namespace xuoassist {
namespace hud {

static constexpr int kActionBarSlotCount = 12;

// Canonical ADR-002 §3.3 wire sizes & constants for 0x03 CastBar and 0x04 Cooldown.
static constexpr size_t kCastBarPayloadBytes = 16u;
static constexpr size_t kCooldownPayloadBytes = 11u;
static constexpr uint32_t kCastInterruptFlashMs = 450u;
static constexpr uint16_t kUnknownWireSpellId = 0xFFFFu;

static constexpr uint8_t kCastBarFlagInterruptible = 0x01u;
static constexpr uint8_t kCastBarFlagChanneled = 0x02u;

enum class WireCastBarState : uint8_t
{
    Start = 0u,
    Update = 1u,
    Finish = 2u,
    Interrupt = 3u
};

enum class WireCooldownCategory : uint8_t
{
    Spell = 0u,
    Potion = 1u,
    Bandage = 2u,
    Skill = 3u,
    Ability = 4u
};

struct WireCastBarPacket
{
    uint32_t CasterSerial = 0u;
    uint8_t State = 0u;
    uint16_t SpellId = 0u; // ModernUO SpellRegistry ID (0-based; client spell ID = SpellId + 1)
    uint32_t RemainingMs = 0u;
    uint32_t TotalDurationMs = 0u;
    uint8_t Flags = 0u;
};

struct WireCooldownPacket
{
    uint8_t Category = 0u;
    uint16_t ActionId = 0u;
    uint32_t RemainingMs = 0u;
    uint32_t TotalDurationMs = 0u;
};

enum class ActionSlotKind : uint8_t
{
    Empty = 0,
    Spell,
    WeaponAbility,
    SupplyItem,
    Skill
};

struct ActionSlot
{
    ActionSlotKind Kind = ActionSlotKind::Empty;
    int ActionId = 0;         // Spell ID, Ability index (0/1), Item graphic, or Skill index
    uint16_t ItemHue = 0xFFFF; // 0xFFFF = any hue
    char Label[32] = {};
    char Keybind[12] = {};
    uint32_t CastDurationMs = 0;
};

struct SlotCooldown
{
    uint32_t StartTicks = 0;
    uint32_t DurationMs = 0;
};

struct CastbarState
{
    bool Active = false;
    bool Authoritative = false;
    bool Interrupted = false;
    uint8_t Flags = 0u;
    uint16_t SpellId = 0;
    uint32_t StartTicks = 0;
    uint32_t DurationMs = 0;
    uint32_t FlashEndTicks = 0;
    float InterruptedProgress = 0.0f;
    char Label[48] = {};
};

struct ActionBarState
{
    ActionSlot Slots[kActionBarSlotCount];
    SlotCooldown Cooldowns[kActionBarSlotCount];
    CastbarState Castbar;
    bool Initialized = false;
};

// Pure state & logic helpers (safe to call in headless L1 unit tests without ImGui/GL).
uint32_t ActionBar_EstimateSpellCastMs(int spellId);
void ActionBar_InitDefaults(ActionBarState &state);
void ActionBar_BindSlot(
    ActionBarState &state,
    int slotIndex,
    ActionSlotKind kind,
    int actionId,
    const char *label,
    uint16_t itemHue = 0xFFFF,
    uint32_t castDurationMs = 0);

void ActionBar_StartLocalCast(
    ActionBarState &state,
    uint16_t spellId,
    const char *label,
    uint32_t durationMs,
    uint32_t nowTicks);
void ActionBar_SetAuthoritativeCast(
    ActionBarState &state,
    uint16_t spellId,
    const char *label,
    uint32_t durationMs,
    uint32_t nowTicks);
void ActionBar_ClearCast(ActionBarState &state);

// Returns progress in [0.0f, 1.0f] while active/flashing, or -1.0f when inactive/expired.
float ActionBar_GetCastProgress(const CastbarState &castbar, uint32_t nowTicks);
uint32_t ActionBar_GetCastRemainingMs(const CastbarState &castbar, uint32_t nowTicks);
bool ActionBar_IsCastInterruptFlashing(const CastbarState &castbar, uint32_t nowTicks);

void ActionBar_SetSlotCooldown(
    ActionBarState &state,
    int slotIndex,
    uint32_t durationMs,
    uint32_t nowTicks);
void ActionBar_SetSpellCooldown(
    ActionBarState &state,
    uint16_t spellId,
    uint32_t durationMs,
    uint32_t nowTicks);
uint32_t ActionBar_GetSlotCooldownRemainingMs(
    const ActionBarState &state,
    int slotIndex,
    uint32_t nowTicks);
float ActionBar_GetSlotCooldownFraction(
    const ActionBarState &state,
    int slotIndex,
    uint32_t nowTicks);

// Pure ADR-002 0x03/0x04 codec & state application helpers (headless L1 testable).
bool ActionBar_DecodeCastBarPayload(
    const uint8_t *payload,
    size_t payloadLen,
    WireCastBarPacket &outPacket);
bool ActionBar_DecodeCooldownPayload(
    const uint8_t *payload,
    size_t payloadLen,
    WireCooldownPacket &outPacket);
uint16_t ActionBar_PotionEffectToGraphic(uint16_t potionActionId);
void ActionBar_ApplyCastBarPacket(
    ActionBarState &state,
    uint32_t playerSerial,
    const WireCastBarPacket &packet,
    const char *resolvedSpellName,
    uint32_t nowTicks);
void ActionBar_ApplyCooldownPacket(
    ActionBarState &state,
    const WireCooldownPacket &packet,
    uint32_t nowTicks);
void ActionBar_ClearAllCooldowns(ActionBarState &state);

// Global singleton API (MOD-022 0x03/0x04 packets hook directly into these setters).
ActionBarState &ActionBarHud_State();
void ActionBarHud_SetAuthoritativeCast(
    uint16_t spellId,
    const char *label,
    uint32_t durationMs,
    uint32_t nowTicks);
void ActionBarHud_ClearCast();
void ActionBarHud_SetCooldown(int slotIndex, uint32_t durationMs, uint32_t nowTicks);
void ActionBarHud_SetSpellCooldown(uint16_t spellId, uint32_t durationMs, uint32_t nowTicks);

// Idempotent ModernProtocol 0x03/0x04 subscription lifecycle.
void ActionBarHud_RegisterProtocol();
void ActionBarHud_UnregisterProtocol();

// ImGui rendering entry point (must be called inside ThemeGuard with valid ImGui context).
void ActionBarHud_Draw(bool *settingsDrawerOpen, bool &craftingMenuOpen);
void ActionBarHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
