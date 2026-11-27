// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "EquipmentCompare.h"
#include "hud/HudTheme.h"

namespace xuoassist {
namespace hud {

// Canonical 0x06 StructuredItemTooltip wire constants (ADR-002 §3.3, §3.4)
static constexpr size_t kTooltipRequestPayloadBytes = 4u;
static constexpr size_t kTooltipSnapshotHeaderBytes = 16u;
static constexpr size_t kTooltipStatEntryBytes = 10u;
static constexpr size_t kTooltipMaxProtocolStats = 64u;
static constexpr uint32_t kTooltipRequestMinIntervalMs = 125u; // <= 8/s client pacing

enum class TooltipSlotKind : uint8_t
{
    None = 0,
    OneHandedWeapon = 1,
    TwoHandedWeapon = 2,
    Shield = 3,
    Helmet = 4,
    Neck = 5,
    Arms = 6,
    Gloves = 7,
    Chest = 8,
    Legs = 9,
    Shoes = 10,
    CloakOrQuiver = 11,
    Waist = 12,
    Talisman = 13,
    Ring = 14,
    Bracelet = 15,
    Earrings = 16,
    Utility = 17,
    Robe = 18
};

enum class TooltipRarityWire : uint8_t
{
    Common = 0,
    Uncommon = 1,
    Rare = 2,
    Epic = 3,
    Legendary = 4,
    Mythic = 5
};

struct TooltipStatWire
{
    uint16_t StatId = 0u;
    int32_t Value = 0;
    int32_t MaxValue = 0;
};

struct StructuredTooltipPacket
{
    uint32_t ItemSerial = 0u;
    uint32_t RevisionSeq = 0u;
    uint32_t OplHash = 0u;
    uint8_t SlotKind = 0u;
    uint8_t Rarity = 0u;
    std::vector<TooltipStatWire> Stats;
};

struct TooltipRequestThrottle
{
    uint32_t LastRequestTicks = 0u;
    bool HasSentAny = false;
    uint32_t MinIntervalMs = kTooltipRequestMinIntervalMs;
    std::unordered_map<uint32_t, uint32_t> RequestedOplRevision;
};

// Structured server override hook (MOD-025 protocol 0x06 plugs in here cleanly;
// stock servers leave this empty and fall back to local OPL + EquipmentCompare.h).
struct TooltipStructuredOverride
{
    uint32_t Serial = 0;
    uint32_t Revision = 0;
    ItemRarity Rarity = ItemRarity::Common;
    bool HasRarityOverride = false;
    std::string TitleOverride;
    std::string SubtitleOverride;
    std::vector<std::string> ExtraLines;
    std::string FlavorText;
    uint32_t OplHash = 0;
    uint8_t SlotKind = 0;
    uint8_t WireRarity = 0;
    std::vector<TooltipStatWire> StructuredStats;
};

struct TooltipRect
{
    float X = 0.0f;
    float Y = 0.0f;
    float Width = 0.0f;
    float Height = 0.0f;
};

// Pure helpers (no ImGui context / GL / world globals required; safe for L1 tests).
bool ItemTooltip_IsPrefetchableLayer(int layer);

ItemRarity ItemTooltip_ClassifyRarity(
    const ParsedEquipmentStats &stats,
    const std::string &nameLower,
    const std::string &dataLower,
    const TooltipStructuredOverride *overrideData = nullptr);

const char *ItemTooltip_RarityLabel(ItemRarity rarity);
const char *ItemTooltip_WireRarityLabel(uint8_t wireRarity);
const char *ItemTooltip_SlotKindLabel(uint8_t slotKind);
const char *ItemTooltip_VerdictLabel(UpgradeVerdict verdict);

ItemRarity ItemTooltip_MapWireRarity(uint8_t wireRarity);

bool ItemTooltip_EncodeRequest(uint32_t itemSerial, uint8_t outPayload[4]);
bool ItemTooltip_DecodeSnapshot(
    const uint8_t *payload,
    size_t payloadLen,
    StructuredTooltipPacket &outPacket);

std::string ItemTooltip_FormatStructuredStat(const TooltipStatWire &stat);

void ItemTooltip_MergeStructuredStats(
    const std::vector<TooltipStatWire> &stats,
    ParsedEquipmentStats &ioStats);

TooltipStructuredOverride ItemTooltip_BuildOverrideFromSnapshot(
    const StructuredTooltipPacket &pkt);

std::vector<std::string> ItemTooltip_DeduplicateExtraLines(
    const std::vector<std::string> &oplLines,
    const std::vector<std::string> &extraLines);

bool ItemTooltip_ShouldSendRequest(
    TooltipRequestThrottle &throttle,
    uint32_t itemSerial,
    uint32_t oplRevision,
    uint32_t nowTicks);

void ItemTooltip_ClearRequestThrottle(TooltipRequestThrottle &throttle);

void ItemTooltip_ClampToViewport(
    float anchorX,
    float anchorY,
    float cardW,
    float cardH,
    float vpX,
    float vpY,
    float vpW,
    float vpH,
    float cursorOffset,
    float &outX,
    float &outY);

void ItemTooltip_PlaceSideBySide(
    const TooltipRect &primary,
    float compareW,
    float compareH,
    float vpX,
    float vpY,
    float vpW,
    float vpH,
    float gap,
    float &outX,
    float &outY);

bool ItemTooltip_IsDeltaPositive(const EquipmentStatDelta &delta);
std::string ItemTooltip_FormatStatDelta(const EquipmentStatDelta &delta);
std::string ItemTooltip_StripHtmlTags(const std::string &text);
std::vector<std::string> ItemTooltip_SplitLines(const std::string &text);

uint64_t ItemTooltip_ComputeSignature(
    uint32_t serial,
    uint32_t revision,
    bool hasOverride,
    uint32_t overrideRevision,
    const std::vector<std::pair<uint32_t, uint32_t>> &equippedRevisions);

// MOD-025 structured override registry (safe to call from packet handlers or tests).
void ItemTooltipHud_SetStructuredOverride(const TooltipStructuredOverride &overrideData);
void ItemTooltipHud_ClearStructuredOverride(uint32_t serial);
void ItemTooltipHud_ClearAllStructuredOverrides();
const TooltipStructuredOverride *ItemTooltipHud_FindStructuredOverride(uint32_t serial);

// Runtime HUD API (call inside ThemeGuard with valid ImGui context).
void ItemTooltipHud_RegisterProtocol();
void ItemTooltipHud_UnregisterProtocol();
void ItemTooltipHud_Draw();
void ItemTooltipHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
