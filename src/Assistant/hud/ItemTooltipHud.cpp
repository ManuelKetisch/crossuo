// SPDX-License-Identifier: AGPL-3.0-or-later

#include "ItemTooltipHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <unordered_map>

#include "Network/ModernProtocol.h"
#include "PaperdollSlots_rules.h"
#include "xuocore/enumlist.h"

#if !defined(XUO_HUD_UNIT_TEST)
#include <external/gfx/imgui/imgui.h>

#include "CorpseLootHud.h"
#include "GridInventoryHud.h"
#include "StashTabsHud.h"
#include "AssetViewer/AssetGrid.h"
#include "AssetViewer/AssetTextureCache.h"
#include "CrossUO.h"
#include "GameObjects/GameCharacter.h"
#include "GameObjects/GameItem.h"
#include "GameObjects/GameObject.h"
#include "GameObjects/GamePlayer.h"
#include "GameObjects/GameWorld.h"
#include "GameObjects/ObjectOnCursor.h"
#include "Globals.h"
#include "GUI/BaseGUI.h"
#include "Gumps/Gump.h"
#include "Gumps/GumpContainer.h"
#include "Gumps/GumpPaperdoll.h"
#include "Managers/ObjectPropertiesManager.h"
#include "SelectedObject.h"
#endif

namespace xuoassist {
namespace hud {

namespace {

constexpr float kViewportEdgePad = 8.0f;
constexpr size_t kMaxStructuredOverrides = 256u;

std::unordered_map<uint32_t, TooltipStructuredOverride> s_StructuredOverrides;

void HashMix64(uint64_t &hash, uint64_t value)
{
    hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
}

bool ContainsAscii(const std::string &haystack, const char *needle)
{
    if (needle == nullptr || needle[0] == '\0')
    {
        return false;
    }
    return haystack.find(needle) != std::string::npos;
}

std::string ToLowerAsciiStr(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))));
    }
    return out;
}

std::string WideToUtf8Simple(const wstr_t &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        const uint32_t cp = static_cast<uint32_t>(text[i]);
        if (cp < 0x80u)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp < 0x800u)
        {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else if (cp < 0x10000u)
        {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

int CountNotableAffixes(const ParsedEquipmentStats &s)
{
    int count = 0;
    if (s.DamageIncrease > 0) ++count;
    if (s.SwingSpeedIncrease > 0) ++count;
    if (s.HitChanceIncrease > 0) ++count;
    if (s.DefenseChanceIncrease > 0) ++count;
    if (s.SpellChanneling) ++count;
    if (s.SpellDamageIncrease > 0) ++count;
    if (s.LowerManaCost > 0) ++count;
    if (s.LowerReagentCost > 0) ++count;
    if (s.FasterCasting > 0) ++count;
    if (s.FasterCastRecovery > 0) ++count;
    if (s.BonusStr > 0) ++count;
    if (s.BonusDex > 0) ++count;
    if (s.BonusInt > 0) ++count;
    if (s.BonusHits > 0) ++count;
    if (s.BonusMana > 0) ++count;
    if (s.BonusStam > 0) ++count;
    if (s.RegenHits > 0) ++count;
    if (s.RegenMana > 0) ++count;
    if (s.RegenStam > 0) ++count;
    if (s.Luck > 0) ++count;
    if (s.ReflectPhysical > 0) ++count;
    if (s.EnhancePotions > 0) ++count;
    if (s.HitLifeLeech > 0) ++count;
    if (s.HitManaLeech > 0) ++count;
    if (s.HitStamLeech > 0) ++count;
    if (s.HitLightning > 0 || s.HitFireball > 0 || s.HitHarm > 0 || s.HitMagicArrow > 0) ++count;
    if (s.HitLowerAttack > 0 || s.HitLowerDefense > 0) ++count;
    if (s.TotalHitArea() > 0) ++count;
    if (s.SelfRepair > 0) ++count;
    if (s.MageArmor) ++count;
    count += static_cast<int>(s.SkillBonuses.size());
    count += s.SlayerCount();
    return count;
}

} // namespace

bool ItemTooltip_IsPrefetchableLayer(int layer)
{
    return IsPaperdollEquipmentLayer(layer) && layer != OL_HAIR && layer != OL_BEARD &&
           layer != OL_BACKPACK;
}

ItemRarity ItemTooltip_ClassifyRarity(
    const ParsedEquipmentStats &stats,
    const std::string &nameLower,
    const std::string &dataLower,
    const TooltipStructuredOverride *overrideData)
{
    if (overrideData != nullptr && overrideData->HasRarityOverride)
    {
        return overrideData->Rarity;
    }

    if (stats.ArtifactRarity > 0 ||
        ContainsAscii(dataLower, "artifact") ||
        ContainsAscii(nameLower, "artifact") ||
        ContainsAscii(dataLower, "peerless"))
    {
        return ItemRarity::Artifact;
    }

    const std::string gradeLower = ToLowerAsciiStr(WideToUtf8Simple(stats.MaterialGrade));
    const int affixes = CountNotableAffixes(stats);
    const int totalResists = stats.TotalResists();

    if (stats.WeaponLevel >= 50 ||
        stats.SlayerCount() >= 2 ||
        ContainsAscii(gradeLower, "mythic") ||
        ContainsAscii(gradeLower, "legendary") ||
        ContainsAscii(gradeLower, "platinum") ||
        ContainsAscii(gradeLower, "electrum") ||
        ContainsAscii(gradeLower, "blaze") ||
        ContainsAscii(gradeLower, "ice") ||
        ContainsAscii(gradeLower, "toxic") ||
        ContainsAscii(dataLower, "legendary"))
    {
        return ItemRarity::Legendary;
    }

    if (stats.WeaponLevel >= 20 ||
        stats.SlayerCount() >= 1 ||
        totalResists >= 45 ||
        affixes >= 5 ||
        stats.Luck >= 120)
    {
        return ItemRarity::Epic;
    }

    if (affixes >= 3 || totalResists >= 25 || stats.Luck >= 60)
    {
        return ItemRarity::Rare;
    }

    if (affixes >= 1 ||
        totalResists >= 10 ||
        ContainsAscii(dataLower, "exceptional") ||
        ContainsAscii(nameLower, "exceptional"))
    {
        return ItemRarity::Uncommon;
    }

    return ItemRarity::Common;
}

const char *ItemTooltip_RarityLabel(ItemRarity rarity)
{
    switch (rarity)
    {
        case ItemRarity::Common:
            return "Common";
        case ItemRarity::Uncommon:
            return "Uncommon";
        case ItemRarity::Rare:
            return "Rare";
        case ItemRarity::Epic:
            return "Epic";
        case ItemRarity::Legendary:
            return "Legendary";
        case ItemRarity::Artifact:
            return "Artifact";
        default:
            return "Common";
    }
}

const char *ItemTooltip_VerdictLabel(UpgradeVerdict verdict)
{
    switch (verdict)
    {
        case UpgradeVerdict::Upgrade:
            return "UPGRADE";
        case UpgradeVerdict::Downgrade:
            return "DOWNGRADE";
        case UpgradeVerdict::Sidegrade:
        default:
            return "SIDEGRADE";
    }
}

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
    float &outY)
{
    const float pad = kViewportEdgePad;
    const float minX = vpX + pad;
    const float minY = vpY + pad;
    const float maxX = vpX + vpW - cardW - pad;
    const float maxY = vpY + vpH - cardH - pad;

    float x = anchorX + cursorOffset;
    if (x + cardW + pad > vpX + vpW)
    {
        const float flipped = anchorX - cursorOffset - cardW;
        if (flipped >= minX)
        {
            x = flipped;
        }
    }

    float y = anchorY + cursorOffset;
    if (y + cardH + pad > vpY + vpH)
    {
        const float flippedY = anchorY - cursorOffset - cardH;
        if (flippedY >= minY)
        {
            y = flippedY;
        }
    }

    if (maxX < minX)
    {
        x = minX;
    }
    else
    {
        if (x < minX) x = minX;
        if (x > maxX) x = maxX;
    }

    if (maxY < minY)
    {
        y = minY;
    }
    else
    {
        if (y < minY) y = minY;
        if (y > maxY) y = maxY;
    }

    outX = std::floor(x);
    outY = std::floor(y);
}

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
    float &outY)
{
    const float pad = kViewportEdgePad;
    const float minX = vpX + pad;
    const float minY = vpY + pad;
    const float maxX = vpX + vpW - compareW - pad;
    const float maxY = vpY + vpH - compareH - pad;

    float x = primary.X + primary.Width + gap;
    if (x + compareW + pad > vpX + vpW)
    {
        const float leftX = primary.X - gap - compareW;
        if (leftX >= minX)
        {
            x = leftX;
        }
    }

    float y = primary.Y;

    if (maxX < minX)
    {
        x = minX;
    }
    else
    {
        if (x < minX) x = minX;
        if (x > maxX) x = maxX;
    }

    if (maxY < minY)
    {
        y = minY;
    }
    else
    {
        if (y < minY) y = minY;
        if (y > maxY) y = maxY;
    }

    outX = std::floor(x);
    outY = std::floor(y);
}

bool ItemTooltip_IsDeltaPositive(const EquipmentStatDelta &delta)
{
    if (delta.IsInformational)
    {
        return false;
    }
    return delta.LowerIsBetter ? (delta.Delta < 0.0) : (delta.Delta > 0.0);
}

std::string ItemTooltip_FormatStatDelta(const EquipmentStatDelta &delta)
{
    if (delta.IsInformational && !delta.DetailText.empty())
    {
        return WideToUtf8Simple(delta.DetailText);
    }

    if (delta.IsBooleanFlag)
    {
        std::string res = delta.Delta > 0.0 ? "+Gained" : "-Lost";
        if (!delta.DetailText.empty())
        {
            res += " ";
            res += WideToUtf8Simple(delta.DetailText);
        }
        return res;
    }

    if (!delta.DetailText.empty() && delta.Label == L"Mage Weapon")
    {
        return WideToUtf8Simple(delta.DetailText);
    }

    char buf[64] = {};
    if (delta.IsFloat)
    {
        std::snprintf(
            buf,
            sizeof(buf),
            "%+.1f",
            delta.Delta);
    }
    else
    {
        const long long rounded = static_cast<long long>(std::llround(delta.Delta));
        std::snprintf(
            buf,
            sizeof(buf),
            "%+lld",
            rounded);
    }

    std::string out(buf);
    if (delta.IsPercent)
    {
        out += "%";
    }
    else if (!delta.DetailText.empty())
    {
        out += WideToUtf8Simple(delta.DetailText);
    }
    return out;
}

std::string ItemTooltip_StripHtmlTags(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    bool inTag = false;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char ch = text[i];
        if (ch == '<')
        {
            inTag = true;
            continue;
        }
        if (ch == '>')
        {
            inTag = false;
            continue;
        }
        if (!inTag)
        {
            out.push_back(ch);
        }
    }
    return out;
}

std::vector<std::string> ItemTooltip_SplitLines(const std::string &text)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size())
    {
        const size_t nl = text.find('\n', start);
        std::string line =
            (nl == std::string::npos) ? text.substr(start) : text.substr(start, nl - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
        {
            line.pop_back();
        }
        size_t lead = 0;
        while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t'))
        {
            ++lead;
        }
        if (lead > 0)
        {
            line.erase(0, lead);
        }
        if (!line.empty())
        {
            lines.push_back(line);
        }
        if (nl == std::string::npos)
        {
            break;
        }
        start = nl + 1;
    }
    return lines;
}

uint64_t ItemTooltip_ComputeSignature(
    uint32_t serial,
    uint32_t revision,
    bool hasOverride,
    uint32_t overrideRevision,
    const std::vector<std::pair<uint32_t, uint32_t>> &equippedRevisions)
{
    uint64_t hash = 0xcbf29ce484222325ULL;
    HashMix64(hash, static_cast<uint64_t>(serial));
    HashMix64(hash, static_cast<uint64_t>(revision));
    HashMix64(hash, hasOverride ? 1ULL : 0ULL);
    HashMix64(hash, static_cast<uint64_t>(overrideRevision));
    HashMix64(hash, static_cast<uint64_t>(equippedRevisions.size()));
    for (size_t i = 0; i < equippedRevisions.size(); ++i)
    {
        HashMix64(hash, static_cast<uint64_t>(equippedRevisions[i].first));
        HashMix64(hash, static_cast<uint64_t>(equippedRevisions[i].second));
    }
    return hash == 0ULL ? 1ULL : hash;
}

void ItemTooltipHud_SetStructuredOverride(const TooltipStructuredOverride &overrideData)
{
    if (overrideData.Serial == 0u)
    {
        return;
    }
    if (s_StructuredOverrides.find(overrideData.Serial) == s_StructuredOverrides.end() &&
        s_StructuredOverrides.size() >= kMaxStructuredOverrides)
    {
#if !defined(XUO_HUD_UNIT_TEST)
        if (g_World != nullptr)
        {
            for (auto it = s_StructuredOverrides.begin(); it != s_StructuredOverrides.end();)
            {
                if (g_World->FindWorldObject(it->first) == nullptr)
                {
                    it = s_StructuredOverrides.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
#endif
        if (s_StructuredOverrides.size() >= kMaxStructuredOverrides)
        {
            s_StructuredOverrides.clear();
        }
    }
    s_StructuredOverrides[overrideData.Serial] = overrideData;
}

void ItemTooltipHud_ClearStructuredOverride(uint32_t serial)
{
    s_StructuredOverrides.erase(serial);
}

void ItemTooltipHud_ClearAllStructuredOverrides()
{
    s_StructuredOverrides.clear();
}

const TooltipStructuredOverride *ItemTooltipHud_FindStructuredOverride(uint32_t serial)
{
    const auto it = s_StructuredOverrides.find(serial);
    if (it == s_StructuredOverrides.end())
    {
        return nullptr;
    }
    return &it->second;
}

ItemRarity ItemTooltip_MapWireRarity(uint8_t wireRarity)
{
    switch (wireRarity)
    {
        case 0u:
            return ItemRarity::Common;
        case 1u:
            return ItemRarity::Uncommon;
        case 2u:
            return ItemRarity::Rare;
        case 3u:
            return ItemRarity::Epic;
        case 4u:
            return ItemRarity::Legendary;
        default:
            // 5 = Mythic and future reserved values clamp to highest known border style.
            return ItemRarity::Artifact;
    }
}

const char *ItemTooltip_WireRarityLabel(uint8_t wireRarity)
{
    switch (wireRarity)
    {
        case 0u:
            return "Common";
        case 1u:
            return "Uncommon";
        case 2u:
            return "Rare";
        case 3u:
            return "Epic";
        case 4u:
            return "Legendary";
        default:
            return "Mythic";
    }
}

const char *ItemTooltip_SlotKindLabel(uint8_t slotKind)
{
    switch (static_cast<TooltipSlotKind>(slotKind))
    {
        case TooltipSlotKind::OneHandedWeapon:
            return "One-Handed Weapon";
        case TooltipSlotKind::TwoHandedWeapon:
            return "Two-Handed Weapon";
        case TooltipSlotKind::Shield:
            return "Shield";
        case TooltipSlotKind::Helmet:
            return "Helmet";
        case TooltipSlotKind::Neck:
            return "Neck";
        case TooltipSlotKind::Arms:
            return "Arms";
        case TooltipSlotKind::Gloves:
            return "Gloves";
        case TooltipSlotKind::Chest:
            return "Chest";
        case TooltipSlotKind::Legs:
            return "Legs";
        case TooltipSlotKind::Shoes:
            return "Shoes";
        case TooltipSlotKind::CloakOrQuiver:
            return "Cloak / Quiver";
        case TooltipSlotKind::Waist:
            return "Waist";
        case TooltipSlotKind::Talisman:
            return "Talisman";
        case TooltipSlotKind::Ring:
            return "Ring";
        case TooltipSlotKind::Bracelet:
            return "Bracelet";
        case TooltipSlotKind::Earrings:
            return "Earrings";
        case TooltipSlotKind::Utility:
            return "Utility";
        case TooltipSlotKind::Robe:
            return "Robe";
        case TooltipSlotKind::None:
        default:
            return "";
    }
}

bool ItemTooltip_EncodeRequest(uint32_t itemSerial, uint8_t outPayload[4])
{
    if (outPayload == nullptr || itemSerial == 0u)
    {
        return false;
    }
    ModernProtocol::WriteU32BE(outPayload, itemSerial);
    return true;
}

bool ItemTooltip_DecodeSnapshot(
    const uint8_t *payload,
    size_t payloadLen,
    StructuredTooltipPacket &outPacket)
{
    outPacket = StructuredTooltipPacket();
    if (payload == nullptr || payloadLen < kTooltipSnapshotHeaderBytes)
    {
        return false;
    }

    const uint32_t itemSerial = ModernProtocol::ReadU32BE(payload + 0u);
    const uint32_t revisionSeq = ModernProtocol::ReadU32BE(payload + 4u);
    const uint32_t oplHash = ModernProtocol::ReadU32BE(payload + 8u);
    const uint8_t slotKind = payload[12];
    const uint8_t rarity = payload[13];
    const uint16_t statCount = ModernProtocol::ReadU16BE(payload + 14u);

    if (itemSerial == 0u || statCount > kTooltipMaxProtocolStats)
    {
        return false;
    }

    const size_t expectedLen =
        kTooltipSnapshotHeaderBytes + static_cast<size_t>(statCount) * kTooltipStatEntryBytes;
    if (payloadLen != expectedLen)
    {
        return false;
    }

    outPacket.ItemSerial = itemSerial;
    outPacket.RevisionSeq = revisionSeq;
    outPacket.OplHash = oplHash;
    outPacket.SlotKind = slotKind;
    outPacket.Rarity = rarity;
    outPacket.Stats.reserve(statCount);

    size_t offset = kTooltipSnapshotHeaderBytes;
    for (uint16_t i = 0u; i < statCount; ++i)
    {
        TooltipStatWire entry;
        entry.StatId = ModernProtocol::ReadU16BE(payload + offset);
        entry.Value = ModernProtocol::ReadI32BE(payload + offset + 2u);
        entry.MaxValue = ModernProtocol::ReadI32BE(payload + offset + 6u);
        outPacket.Stats.push_back(entry);
        offset += kTooltipStatEntryBytes;
    }

    return true;
}

namespace {

const char *SkillNameLabel(uint16_t skillIndex)
{
    static const char *const kSkillNames[] = {
        "Alchemy", "Anatomy", "Animal Lore", "Item ID", "Arms Lore", "Parrying",
        "Begging", "Blacksmithy", "Bowcraft", "Peacemaking", "Camping", "Carpentry",
        "Cartography", "Cooking", "Detect Hidden", "Discordance", "Evaluating Intelligence",
        "Healing", "Fishing", "Forensic Evaluation", "Herding", "Hiding", "Provocation",
        "Inscription", "Lockpicking", "Magery", "Resisting Spells", "Tactics", "Snooping",
        "Musicianship", "Poisoning", "Archery", "Spirit Speak", "Stealing", "Tailoring",
        "Animal Taming", "Taste ID", "Tinkering", "Tracking", "Veterinary", "Swordsmanship",
        "Mace Fighting", "Fencing", "Wrestling", "Lumberjacking", "Mining", "Meditation",
        "Stealth", "Remove Trap", "Necromancy", "Focus", "Chivalry", "Bushido", "Ninjitsu",
        "Spellweaving", "Mysticism", "Imbuing", "Throwing"
    };
    const size_t count = sizeof(kSkillNames) / sizeof(kSkillNames[0]);
    if (skillIndex < count)
    {
        return kSkillNames[skillIndex];
    }
    return nullptr;
}

const char *SlayerLabelFromCliloc(int32_t cliloc)
{
    switch (cliloc)
    {
        case 1060479:
        case 1017384:
            return "Undead Slayer";
        case 1060470:
        case 1017385:
            return "Orc Slayer";
        case 1060480:
        case 1017386:
            return "Troll Slayer";
        case 1060468:
        case 1017387:
            return "Ogre Slayer";
        case 1060472:
        case 1017388:
            return "Repond Slayer";
        case 1060462:
        case 1017389:
            return "Dragon Slayer";
        case 1060478:
        case 1017390:
            return "Terathan Slayer";
        case 1060475:
        case 1017391:
            return "Snake Slayer";
        case 1060467:
        case 1017392:
            return "Lizardman Slayer";
        case 1060473:
        case 1017393:
            return "Reptile Slayer";
        case 1060460:
        case 1060461:
        case 1017394:
        case 1017397:
            return "Demon Slayer";
        case 1060466:
        case 1017395:
            return "Gargoyle Slayer";
        case 1017396:
            return "Balron Damnation";
        case 1060469:
        case 1017398:
            return "Ophidian Slayer";
        case 1060477:
        case 1017399:
            return "Spider Slayer";
        case 1060474:
        case 1017400:
            return "Scorpion Slayer";
        case 1060458:
        case 1017401:
            return "Arachnid Slayer";
        case 1060465:
        case 1017402:
            return "Fire Elemental Slayer";
        case 1060481:
        case 1017403:
            return "Water Elemental Slayer";
        case 1060457:
        case 1017404:
            return "Air Elemental Slayer";
        case 1060471:
        case 1017405:
            return "Poison Elemental Slayer";
        case 1060463:
        case 1017406:
            return "Earth Elemental Slayer";
        case 1060459:
        case 1017407:
            return "Blood Elemental Slayer";
        case 1060476:
        case 1017408:
            return "Snow Elemental Slayer";
        case 1060464:
        case 1017409:
            return "Elemental Slayer";
        case 1070855:
            return "Fey Slayer";
        default:
            return nullptr;
    }
}

const char *MaterialLabelFromGrade(int32_t craftResource)
{
    switch (craftResource)
    {
        case 2:
            return "Dull Copper";
        case 3:
            return "Shadow Iron";
        case 4:
            return "Copper";
        case 5:
            return "Bronze";
        case 6:
            return "Gold";
        case 7:
            return "Agapite";
        case 8:
            return "Verite";
        case 9:
            return "Valorite";
        case 10:
            return "Blaze";
        case 11:
            return "Ice";
        case 12:
            return "Toxic";
        case 13:
            return "Electrum";
        case 14:
            return "Platinum";
        case 102:
            return "Spined Leather";
        case 103:
            return "Horned Leather";
        case 104:
            return "Barbed Leather";
        case 105:
            return "Polar Leather";
        case 106:
            return "Synthetic Leather";
        case 107:
            return "Blaze Leather";
        case 108:
            return "Daemonic Leather";
        case 109:
            return "Shadow Leather";
        case 110:
            return "Frost Leather";
        case 111:
            return "Ethereal Leather";
        case 201:
            return "Red Scales";
        case 202:
            return "Yellow Scales";
        case 203:
            return "Black Scales";
        case 204:
            return "Green Scales";
        case 205:
            return "White Scales";
        case 206:
            return "Blue Scales";
        case 302:
            return "Oak";
        case 303:
            return "Ash";
        case 304:
            return "Yew";
        case 305:
            return "Heartwood";
        case 306:
            return "Bloodwood";
        case 307:
            return "Frostwood";
        case 308:
            return "Pine";
        case 309:
            return "Mahogany";
        case 310:
            return "Zircote";
        case 311:
            return "Ebony";
        case 312:
            return "Bamboo";
        case 313:
            return "Purple Heart";
        case 314:
            return "Redwood";
        case 315:
            return "Petrified Wood";
        default:
            return nullptr;
    }
}

std::string NormalizeDedupKey(const std::string &line)
{
    const std::string lower = ToLowerAsciiStr(line);
    std::string out;
    out.reserve(lower.size());
    bool prevSpace = true;
    for (size_t i = 0; i < lower.size(); ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(lower[i]);
        if (std::isdigit(ch) || ch == '+' || ch == '-' || ch == '%' || ch == ':' || ch == '/')
        {
            break;
        }
        if (std::isspace(ch))
        {
            if (!prevSpace)
            {
                out.push_back(' ');
                prevSpace = true;
            }
        }
        else
        {
            out.push_back(static_cast<char>(ch));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ')
    {
        out.pop_back();
    }
    return out;
}

} // namespace

std::string ItemTooltip_FormatStructuredStat(const TooltipStatWire &stat)
{
    char buf[96] = {};

    // Skill Bonuses: 0x0100 + (u16)SkillName, value in tenths (+10.5 = 105)
    if (stat.StatId >= 0x0100u && stat.StatId <= 0x01FFu)
    {
        const uint16_t skillId = static_cast<uint16_t>(stat.StatId - 0x0100u);
        const char *skillName = SkillNameLabel(skillId);
        if (skillName == nullptr)
        {
            return std::string();
        }
        const double val = static_cast<double>(stat.Value) / 10.0;
        std::snprintf(buf, sizeof(buf), "%s %+.1f", skillName, val);
        return std::string(buf);
    }

    switch (stat.StatId)
    {
        // Weapon Core (0x0001..0x0010)
        case 0x0001u:
            std::snprintf(buf, sizeof(buf), "Weapon Damage %d - %d", stat.Value, stat.MaxValue);
            return std::string(buf);
        case 0x0002u:
            if (stat.MaxValue == 0)
            {
                std::snprintf(
                    buf,
                    sizeof(buf),
                    "Weapon Speed %.2fs",
                    static_cast<double>(stat.Value) / 1000.0);
            }
            else
            {
                std::snprintf(
                    buf,
                    sizeof(buf),
                    "Weapon Speed %.1f",
                    static_cast<double>(stat.Value) / 1000.0);
            }
            return std::string(buf);
        case 0x0003u:
            return stat.Value == 2 ? "Two-Handed Weapon" : "One-Handed Weapon";
        case 0x0004u:
            std::snprintf(buf, sizeof(buf), "Range %d", stat.Value);
            return std::string(buf);
        case 0x0005u:
            std::snprintf(buf, sizeof(buf), "Min Throw Range %d", stat.Value);
            return std::string(buf);
        case 0x0006u:
        {
            const char *skillName =
                stat.Value >= 0 ? SkillNameLabel(static_cast<uint16_t>(stat.Value)) : nullptr;
            if (skillName != nullptr)
            {
                std::snprintf(buf, sizeof(buf), "Skill Required: %s", skillName);
                return std::string(buf);
            }
            return std::string();
        }
        case 0x0007u:
            std::snprintf(buf, sizeof(buf), "Physical Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x0008u:
            std::snprintf(buf, sizeof(buf), "Fire Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x0009u:
            std::snprintf(buf, sizeof(buf), "Cold Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x000Au:
            std::snprintf(buf, sizeof(buf), "Poison Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x000Bu:
            std::snprintf(buf, sizeof(buf), "Energy Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x000Cu:
            std::snprintf(buf, sizeof(buf), "Chaos Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x000Du:
            std::snprintf(buf, sizeof(buf), "Direct Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x000Eu:
            return stat.Value != 0 ? "Balanced" : "";
        case 0x000Fu:
            std::snprintf(buf, sizeof(buf), "Velocity %d%%", stat.Value);
            return std::string(buf);
        case 0x0010u:
            std::snprintf(buf, sizeof(buf), "Poison Charges: %d", stat.Value);
            return std::string(buf);

        // Shared AosAttribute (0x0020..0x0037)
        case 0x0020u:
            std::snprintf(buf, sizeof(buf), "Hit Point Regeneration %d", stat.Value);
            return std::string(buf);
        case 0x0021u:
            std::snprintf(buf, sizeof(buf), "Stamina Regeneration %d", stat.Value);
            return std::string(buf);
        case 0x0022u:
            std::snprintf(buf, sizeof(buf), "Mana Regeneration %d", stat.Value);
            return std::string(buf);
        case 0x0023u:
            std::snprintf(buf, sizeof(buf), "Defense Chance Increase %d%%", stat.Value);
            return std::string(buf);
        case 0x0024u:
            std::snprintf(buf, sizeof(buf), "Hit Chance Increase %d%%", stat.Value);
            return std::string(buf);
        case 0x0025u:
            std::snprintf(buf, sizeof(buf), "Strength Bonus %+d", stat.Value);
            return std::string(buf);
        case 0x0026u:
            std::snprintf(buf, sizeof(buf), "Dexterity Bonus %+d", stat.Value);
            return std::string(buf);
        case 0x0027u:
            std::snprintf(buf, sizeof(buf), "Intelligence Bonus %+d", stat.Value);
            return std::string(buf);
        case 0x0028u:
            std::snprintf(buf, sizeof(buf), "Hit Point Increase %+d", stat.Value);
            return std::string(buf);
        case 0x0029u:
            std::snprintf(buf, sizeof(buf), "Stamina Increase %+d", stat.Value);
            return std::string(buf);
        case 0x002Au:
            std::snprintf(buf, sizeof(buf), "Mana Increase %+d", stat.Value);
            return std::string(buf);
        case 0x002Bu:
            std::snprintf(buf, sizeof(buf), "Damage Increase %d%%", stat.Value);
            return std::string(buf);
        case 0x002Cu:
            std::snprintf(buf, sizeof(buf), "Swing Speed Increase %d%%", stat.Value);
            return std::string(buf);
        case 0x002Du:
            std::snprintf(buf, sizeof(buf), "Spell Damage Increase %d%%", stat.Value);
            return std::string(buf);
        case 0x002Eu:
            std::snprintf(buf, sizeof(buf), "Faster Cast Recovery %d", stat.Value);
            return std::string(buf);
        case 0x002Fu:
            std::snprintf(buf, sizeof(buf), "Faster Casting %d", stat.Value);
            return std::string(buf);
        case 0x0030u:
            std::snprintf(buf, sizeof(buf), "Lower Mana Cost %d%%", stat.Value);
            return std::string(buf);
        case 0x0031u:
            std::snprintf(buf, sizeof(buf), "Lower Reagent Cost %d%%", stat.Value);
            return std::string(buf);
        case 0x0032u:
            std::snprintf(buf, sizeof(buf), "Reflect Physical Damage %d%%", stat.Value);
            return std::string(buf);
        case 0x0033u:
            std::snprintf(buf, sizeof(buf), "Enhance Potions %d%%", stat.Value);
            return std::string(buf);
        case 0x0034u:
            std::snprintf(buf, sizeof(buf), "Luck %d", stat.Value);
            return std::string(buf);
        case 0x0035u:
            return stat.Value != 0 ? "Spell Channeling" : "";
        case 0x0036u:
            return stat.Value != 0 ? "Night Sight" : "";
        case 0x0037u:
            std::snprintf(buf, sizeof(buf), "Increased Karma Loss %d%%", stat.Value);
            return std::string(buf);

        // Weapon & Armor Attributes (0x0040..0x0054)
        case 0x0040u:
            std::snprintf(buf, sizeof(buf), "Lower Requirements %d%%", stat.Value);
            return std::string(buf);
        case 0x0041u:
            std::snprintf(buf, sizeof(buf), "Self Repair %d", stat.Value);
            return std::string(buf);
        case 0x0042u:
            std::snprintf(buf, sizeof(buf), "Hit Life Leech %d%%", stat.Value);
            return std::string(buf);
        case 0x0043u:
            std::snprintf(buf, sizeof(buf), "Hit Stamina Leech %d%%", stat.Value);
            return std::string(buf);
        case 0x0044u:
            std::snprintf(buf, sizeof(buf), "Hit Mana Leech %d%%", stat.Value);
            return std::string(buf);
        case 0x0045u:
            std::snprintf(buf, sizeof(buf), "Hit Lower Attack %d%%", stat.Value);
            return std::string(buf);
        case 0x0046u:
            std::snprintf(buf, sizeof(buf), "Hit Lower Defense %d%%", stat.Value);
            return std::string(buf);
        case 0x0047u:
            std::snprintf(buf, sizeof(buf), "Hit Magic Arrow %d%%", stat.Value);
            return std::string(buf);
        case 0x0048u:
            std::snprintf(buf, sizeof(buf), "Hit Harm %d%%", stat.Value);
            return std::string(buf);
        case 0x0049u:
            std::snprintf(buf, sizeof(buf), "Hit Fireball %d%%", stat.Value);
            return std::string(buf);
        case 0x004Au:
            std::snprintf(buf, sizeof(buf), "Hit Lightning %d%%", stat.Value);
            return std::string(buf);
        case 0x004Bu:
            std::snprintf(buf, sizeof(buf), "Hit Dispel %d%%", stat.Value);
            return std::string(buf);
        case 0x004Cu:
            std::snprintf(buf, sizeof(buf), "Hit Cold Area %d%%", stat.Value);
            return std::string(buf);
        case 0x004Du:
            std::snprintf(buf, sizeof(buf), "Hit Fire Area %d%%", stat.Value);
            return std::string(buf);
        case 0x004Eu:
            std::snprintf(buf, sizeof(buf), "Hit Poison Area %d%%", stat.Value);
            return std::string(buf);
        case 0x004Fu:
            std::snprintf(buf, sizeof(buf), "Hit Energy Area %d%%", stat.Value);
            return std::string(buf);
        case 0x0050u:
            std::snprintf(buf, sizeof(buf), "Hit Physical Area %d%%", stat.Value);
            return std::string(buf);
        case 0x0051u:
            return stat.Value != 0 ? "Use Best Weapon Skill" : "";
        case 0x0052u:
            std::snprintf(buf, sizeof(buf), "Mage Weapon -%d Skill", stat.Value);
            return std::string(buf);
        case 0x0053u:
            std::snprintf(buf, sizeof(buf), "Durability %+d%%", stat.Value);
            return std::string(buf);
        case 0x0054u:
            return stat.Value != 0 ? "Mage Armor" : "";

        // Elemental Resists (0x0060..0x0064)
        case 0x0060u:
            std::snprintf(buf, sizeof(buf), "Physical Resist %d%%", stat.Value);
            return std::string(buf);
        case 0x0061u:
            std::snprintf(buf, sizeof(buf), "Fire Resist %d%%", stat.Value);
            return std::string(buf);
        case 0x0062u:
            std::snprintf(buf, sizeof(buf), "Cold Resist %d%%", stat.Value);
            return std::string(buf);
        case 0x0063u:
            std::snprintf(buf, sizeof(buf), "Poison Resist %d%%", stat.Value);
            return std::string(buf);
        case 0x0064u:
            std::snprintf(buf, sizeof(buf), "Energy Resist %d%%", stat.Value);
            return std::string(buf);

        // Durability, Metadata, Slayers, Excelsior & Traits (0x0070..0x007C)
        case 0x0070u:
            std::snprintf(buf, sizeof(buf), "Durability %d / %d", stat.Value, stat.MaxValue);
            return std::string(buf);
        case 0x0071u:
            std::snprintf(buf, sizeof(buf), "Strength Requirement %d", stat.Value);
            return std::string(buf);
        case 0x0072u:
            std::snprintf(buf, sizeof(buf), "Artifact Rarity %d", stat.Value);
            return std::string(buf);
        case 0x0073u:
            std::snprintf(buf, sizeof(buf), "Damage Modifier %d%%", stat.Value);
            return std::string(buf);
        case 0x0074u:
            std::snprintf(buf, sizeof(buf), "Talisman Killer +%d%%", stat.Value);
            return std::string(buf);
        case 0x0075u:
            std::snprintf(buf, sizeof(buf), "Talisman Protection +%d%%", stat.Value);
            return std::string(buf);
        case 0x0076u:
            std::snprintf(buf, sizeof(buf), "Exceptional Bonus %d%%", stat.Value);
            return std::string(buf);
        case 0x0077u:
            std::snprintf(buf, sizeof(buf), "Success Bonus %d%%", stat.Value);
            return std::string(buf);
        case 0x0078u:
        {
            const char *slayerLabel = SlayerLabelFromCliloc(stat.Value);
            return slayerLabel != nullptr ? std::string(slayerLabel) : std::string();
        }
        case 0x0079u:
            if (stat.MaxValue > 0)
            {
                std::snprintf(buf, sizeof(buf), "Weapon Level %d / %d", stat.Value, stat.MaxValue);
            }
            else
            {
                std::snprintf(buf, sizeof(buf), "Weapon Level %d", stat.Value);
            }
            return std::string(buf);
        case 0x007Au:
        {
            const char *matLabel = MaterialLabelFromGrade(stat.Value);
            return matLabel != nullptr ? std::string(matLabel) : std::string();
        }
        case 0x007Bu:
            std::snprintf(buf, sizeof(buf), "Trait Sockets %d / %d", stat.Value, stat.MaxValue);
            return std::string(buf);
        case 0x007Cu:
            std::snprintf(buf, sizeof(buf), "Relic Tier %d", stat.Value);
            return std::string(buf);

        default:
            // Unknown future stat IDs are skipped cleanly per ADR-002 §3.4.3.
            return std::string();
    }
}

void ItemTooltip_MergeStructuredStats(
    const std::vector<TooltipStatWire> &stats,
    ParsedEquipmentStats &ioStats)
{
    for (size_t i = 0; i < stats.size(); ++i)
    {
        const TooltipStatWire &s = stats[i];
        if (s.StatId >= 0x0100u && s.StatId <= 0x01FFu)
        {
            const uint32_t skillCliloc =
                1044060u + static_cast<uint32_t>(s.StatId - 0x0100u);
            const double val = static_cast<double>(s.Value) / 10.0;
            bool updated = false;
            for (size_t k = 0; k < ioStats.SkillBonuses.size(); ++k)
            {
                if (ioStats.SkillBonuses[k].SkillCliloc == skillCliloc)
                {
                    ioStats.SkillBonuses[k].Value = val;
                    updated = true;
                    break;
                }
            }
            if (!updated)
            {
                EquipmentSkillBonus bonus;
                bonus.SkillCliloc = skillCliloc;
                bonus.Value = val;
                ioStats.SkillBonuses.push_back(bonus);
            }
            continue;
        }
        switch (s.StatId)
        {
            case 0x0001u:
                ioStats.HasWeaponDamage = true;
                ioStats.MinDamage = s.Value;
                ioStats.MaxDamage = s.MaxValue;
                break;
            case 0x0002u:
                ioStats.HasWeaponSpeed = true;
                ioStats.SpeedIsMlSeconds = (s.MaxValue == 0);
                ioStats.WeaponSpeed = static_cast<double>(s.Value) / 1000.0;
                break;
            case 0x0003u:
                ioStats.IsOneHanded = (s.Value == 1);
                ioStats.IsTwoHanded = (s.Value == 2);
                break;
            case 0x0004u:
                ioStats.MaxRange = s.Value;
                break;
            case 0x0005u:
                ioStats.MinThrowRange = s.Value;
                break;
            case 0x0007u:
                ioStats.PhysDamagePct = s.Value;
                break;
            case 0x0008u:
                ioStats.FireDamagePct = s.Value;
                break;
            case 0x0009u:
                ioStats.ColdDamagePct = s.Value;
                break;
            case 0x000Au:
                ioStats.PoisonDamagePct = s.Value;
                break;
            case 0x000Bu:
                ioStats.EnergyDamagePct = s.Value;
                break;
            case 0x000Cu:
                ioStats.ChaosDamagePct = s.Value;
                break;
            case 0x000Du:
                ioStats.DirectDamagePct = s.Value;
                break;
            case 0x000Eu:
                ioStats.Balanced = (s.Value != 0);
                break;
            case 0x000Fu:
                ioStats.Velocity = s.Value;
                break;
            case 0x0010u:
                ioStats.PoisonCharges = s.Value;
                break;
            case 0x0020u:
                ioStats.RegenHits = s.Value;
                break;
            case 0x0021u:
                ioStats.RegenStam = s.Value;
                break;
            case 0x0022u:
                ioStats.RegenMana = s.Value;
                break;
            case 0x0023u:
                ioStats.DefenseChanceIncrease = s.Value;
                break;
            case 0x0024u:
                ioStats.HitChanceIncrease = s.Value;
                break;
            case 0x0025u:
                ioStats.BonusStr = s.Value;
                break;
            case 0x0026u:
                ioStats.BonusDex = s.Value;
                break;
            case 0x0027u:
                ioStats.BonusInt = s.Value;
                break;
            case 0x0028u:
                ioStats.BonusHits = s.Value;
                break;
            case 0x0029u:
                ioStats.BonusStam = s.Value;
                break;
            case 0x002Au:
                ioStats.BonusMana = s.Value;
                break;
            case 0x002Bu:
                ioStats.DamageIncrease = s.Value;
                break;
            case 0x002Cu:
                ioStats.SwingSpeedIncrease = s.Value;
                break;
            case 0x002Du:
                ioStats.SpellDamageIncrease = s.Value;
                break;
            case 0x002Eu:
                ioStats.FasterCastRecovery = s.Value;
                break;
            case 0x002Fu:
                ioStats.FasterCasting = s.Value;
                break;
            case 0x0030u:
                ioStats.LowerManaCost = s.Value;
                break;
            case 0x0031u:
                ioStats.LowerReagentCost = s.Value;
                break;
            case 0x0032u:
                ioStats.ReflectPhysical = s.Value;
                break;
            case 0x0033u:
                ioStats.EnhancePotions = s.Value;
                break;
            case 0x0034u:
                ioStats.Luck = s.Value;
                break;
            case 0x0035u:
                ioStats.SpellChanneling = (s.Value != 0);
                break;
            case 0x0036u:
                ioStats.NightSight = (s.Value != 0);
                break;
            case 0x0037u:
                ioStats.IncreasedKarmaLoss = s.Value;
                break;
            case 0x0040u:
                ioStats.LowerStatReq = s.Value;
                break;
            case 0x0041u:
                ioStats.SelfRepair = s.Value;
                break;
            case 0x0042u:
                ioStats.HitLifeLeech = s.Value;
                break;
            case 0x0043u:
                ioStats.HitStamLeech = s.Value;
                break;
            case 0x0044u:
                ioStats.HitManaLeech = s.Value;
                break;
            case 0x0045u:
                ioStats.HitLowerAttack = s.Value;
                break;
            case 0x0046u:
                ioStats.HitLowerDefense = s.Value;
                break;
            case 0x0047u:
                ioStats.HitMagicArrow = s.Value;
                break;
            case 0x0048u:
                ioStats.HitHarm = s.Value;
                break;
            case 0x0049u:
                ioStats.HitFireball = s.Value;
                break;
            case 0x004Au:
                ioStats.HitLightning = s.Value;
                break;
            case 0x004Bu:
                ioStats.HitDispel = s.Value;
                break;
            case 0x004Cu:
                ioStats.HitColdArea = s.Value;
                break;
            case 0x004Du:
                ioStats.HitFireArea = s.Value;
                break;
            case 0x004Eu:
                ioStats.HitPoisonArea = s.Value;
                break;
            case 0x004Fu:
                ioStats.HitEnergyArea = s.Value;
                break;
            case 0x0050u:
                ioStats.HitPhysicalArea = s.Value;
                break;
            case 0x0051u:
                ioStats.UseBestSkill = (s.Value != 0);
                break;
            case 0x0052u:
                ioStats.HasMageWeapon = true;
                ioStats.MageWeaponPenalty = s.Value;
                break;
            case 0x0053u:
                ioStats.DurabilityBonus = s.Value;
                break;
            case 0x0054u:
                ioStats.MageArmor = (s.Value != 0);
                break;
            case 0x0060u:
                ioStats.PhysicalResist = s.Value;
                break;
            case 0x0061u:
                ioStats.FireResist = s.Value;
                break;
            case 0x0062u:
                ioStats.ColdResist = s.Value;
                break;
            case 0x0063u:
                ioStats.PoisonResist = s.Value;
                break;
            case 0x0064u:
                ioStats.EnergyResist = s.Value;
                break;
            case 0x0070u:
                ioStats.HasDurability = true;
                ioStats.DurabilityCur = s.Value;
                ioStats.DurabilityMax = s.MaxValue;
                break;
            case 0x0071u:
                ioStats.StrengthReq = s.Value;
                break;
            case 0x0072u:
                ioStats.ArtifactRarity = s.Value;
                break;
            case 0x0073u:
                ioStats.QuiverDamageMod = s.Value;
                break;
            case 0x0074u:
                ioStats.TalismanKiller = s.Value;
                break;
            case 0x0075u:
                ioStats.TalismanProtection = s.Value;
                break;
            case 0x0076u:
                ioStats.TalismanExceptional = s.Value;
                break;
            case 0x0077u:
                ioStats.TalismanSuccess = s.Value;
                break;
            case 0x0078u:
                if (s.Value > 0)
                {
                    const uint32_t cliloc = static_cast<uint32_t>(s.Value);
                    if (std::find(ioStats.SlayerClilocs.begin(), ioStats.SlayerClilocs.end(), cliloc) ==
                        ioStats.SlayerClilocs.end())
                    {
                        ioStats.SlayerClilocs.push_back(cliloc);
                    }
                }
                break;
            case 0x0079u:
                ioStats.WeaponLevel = s.Value;
                break;
            default:
                break;
        }
    }
}

TooltipStructuredOverride ItemTooltip_BuildOverrideFromSnapshot(
    const StructuredTooltipPacket &pkt)
{
    TooltipStructuredOverride out;
    out.Serial = pkt.ItemSerial;
    out.Revision = pkt.RevisionSeq;
    out.Rarity = ItemTooltip_MapWireRarity(pkt.Rarity);
    out.HasRarityOverride = true;
    out.OplHash = pkt.OplHash;
    out.SlotKind = pkt.SlotKind;
    out.WireRarity = pkt.Rarity;
    out.StructuredStats = pkt.Stats;

    const char *rarityLabel = ItemTooltip_WireRarityLabel(pkt.Rarity);
    const char *slotLabel = ItemTooltip_SlotKindLabel(pkt.SlotKind);
    if (slotLabel != nullptr && slotLabel[0] != '\0')
    {
        out.SubtitleOverride = std::string(rarityLabel) + " - " + slotLabel;
    }
    else
    {
        out.SubtitleOverride = rarityLabel;
    }

    out.ExtraLines.reserve(pkt.Stats.size());
    for (size_t i = 0; i < pkt.Stats.size(); ++i)
    {
        const std::string formatted = ItemTooltip_FormatStructuredStat(pkt.Stats[i]);
        if (!formatted.empty())
        {
            out.ExtraLines.push_back(formatted);
        }
    }

    return out;
}

std::vector<std::string> ItemTooltip_DeduplicateExtraLines(
    const std::vector<std::string> &oplLines,
    const std::vector<std::string> &extraLines)
{
    std::vector<std::string> oplLower;
    std::vector<std::string> oplKeys;
    oplLower.reserve(oplLines.size());
    oplKeys.reserve(oplLines.size());

    for (size_t i = 0; i < oplLines.size(); ++i)
    {
        oplLower.push_back(ToLowerAsciiStr(oplLines[i]));
        oplKeys.push_back(NormalizeDedupKey(oplLines[i]));
    }

    std::vector<std::string> filtered;
    filtered.reserve(extraLines.size());
    for (size_t i = 0; i < extraLines.size(); ++i)
    {
        if (extraLines[i].empty())
        {
            continue;
        }
        const std::string lower = ToLowerAsciiStr(extraLines[i]);
        const std::string key = NormalizeDedupKey(extraLines[i]);
        bool duplicate = false;
        for (size_t j = 0; j < oplLower.size(); ++j)
        {
            if (oplLower[j] == lower || (!key.empty() && oplKeys[j] == key))
            {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
        {
            filtered.push_back(extraLines[i]);
        }
    }
    return filtered;
}

bool ItemTooltip_ShouldSendRequest(
    TooltipRequestThrottle &throttle,
    uint32_t itemSerial,
    uint32_t oplRevision,
    uint32_t nowTicks)
{
    if (itemSerial == 0u)
    {
        return false;
    }

    const auto it = throttle.RequestedOplRevision.find(itemSerial);
    if (it != throttle.RequestedOplRevision.end() && it->second == oplRevision)
    {
        return false;
    }

    if (throttle.HasSentAny &&
        static_cast<uint32_t>(nowTicks - throttle.LastRequestTicks) < throttle.MinIntervalMs)
    {
        return false;
    }

    if (throttle.RequestedOplRevision.size() >= 256u)
    {
        throttle.RequestedOplRevision.clear();
    }

    throttle.RequestedOplRevision[itemSerial] = oplRevision;
    throttle.LastRequestTicks = nowTicks;
    throttle.HasSentAny = true;
    return true;
}

void ItemTooltip_ClearRequestThrottle(TooltipRequestThrottle &throttle)
{
    throttle.LastRequestTicks = 0u;
    throttle.HasSentAny = false;
    throttle.RequestedOplRevision.clear();
}

#if !defined(XUO_HUD_UNIT_TEST)

namespace {

constexpr float kDefaultCursorOffset = 18.0f;
constexpr float kTooltipCardMinWidth = 264.0f;
constexpr float kTooltipCardMaxWidth = 368.0f;
constexpr float kTooltipPadX = 14.0f;
constexpr float kTooltipPadY = 12.0f;

struct TooltipStatusPill
{
    std::string Label;
    ImU32 AccentColor = ThemePalette::FiligreeGold;
};

struct TooltipStatRow
{
    std::string Key;
    std::string Value;
    ImU32 ValueColor = ThemePalette::StatValueGold;
    bool IsKeyValue = false;
    bool IsHighlightTrait = false;
    bool IsStructuredExtra = false;
};

struct ResolvedHudCompareTarget
{
    CGameItem *Item = nullptr;
    wstr_t SlotLabel = {};
    bool IsOffHandWeapon = false;
};

struct CachedTooltipState
{
    uint32_t Serial = 0;
    uint64_t Signature = 0;
    bool IsNpc = false;
    uint8_t NpcNotoriety = 0u;
    ItemRarity Rarity = ItemRarity::Common;
    std::string Title;
    std::string Subtitle;
    std::string BadgeLabel;
    std::string SlotSubtitle;
    std::vector<TooltipStatusPill> StatusPills;
    std::vector<TooltipStatRow> BodyRows;
    std::vector<std::string> Lines;
    std::vector<std::string> ExtraLines;
    std::string FlavorText;
    bool HasComparison = false;
    EquipmentCompareResult CompareResult;
    ImVec2 LastCardSize = ImVec2(296.0f, 136.0f);
};

std::string ToUpperAsciiHud(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(text[i]))));
    }
    return out;
}

bool TryClassifyStatusTagLine(const std::string &line, TooltipStatusPill &outPill)
{
    const std::string lower = ToLowerAsciiStr(line);
    if (lower == "blessed" || lower == "blessed item")
    {
        outPill.Label = "BLESSED";
        outPill.AccentColor = ThemePalette::WarmAmberAccent;
        return true;
    }
    if (lower == "insured")
    {
        outPill.Label = "INSURED";
        outPill.AccentColor = ThemePalette::ArcaneAzure;
        return true;
    }
    if (lower == "exceptional")
    {
        outPill.Label = "EXCEPTIONAL";
        outPill.AccentColor = ThemePalette::EmeraldAccent;
        return true;
    }
    if (lower == "cursed")
    {
        outPill.Label = "CURSED";
        outPill.AccentColor = ThemePalette::CrimsonAccent;
        return true;
    }
    if (lower == "newbied")
    {
        outPill.Label = "NEWBIED";
        outPill.AccentColor = ThemePalette::ArcaneAzure;
        return true;
    }
    if (lower == "antique")
    {
        outPill.Label = "ANTIQUE";
        outPill.AccentColor = ThemePalette::RelicViolet;
        return true;
    }
    if (lower == "brittle" || lower == "no repair")
    {
        outPill.Label = ToUpperAsciiHud(line);
        outPill.AccentColor = ThemePalette::CrimsonAccent;
        return true;
    }
    if (lower == "quest item" || lower == "account bound")
    {
        outPill.Label = ToUpperAsciiHud(line);
        outPill.AccentColor = ThemePalette::RelicViolet;
        return true;
    }
    return false;
}

bool IsTrailingNumericValueToken(const std::string &val)
{
    if (val.empty() || val.size() > 22u)
    {
        return false;
    }

    size_t scanEnd = val.size();
    static const char *const kAllowedUnits[] = {
        " stones", " stone", " skill", " items", " item", " charges", " charge", " uses", " gold"
    };
    const std::string lower = ToLowerAsciiStr(val);
    for (size_t u = 0; u < sizeof(kAllowedUnits) / sizeof(kAllowedUnits[0]); ++u)
    {
        const std::string unit(kAllowedUnits[u]);
        if (lower.size() > unit.size() &&
            lower.compare(lower.size() - unit.size(), unit.size(), unit) == 0)
        {
            scanEnd = lower.size() - unit.size();
            break;
        }
    }

    bool sawDigit = false;
    for (size_t i = 0; i < scanEnd; ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(val[i]);
        if (std::isdigit(ch))
        {
            sawDigit = true;
            continue;
        }
        if (ch == '+' || ch == '-' || ch == '.' || ch == '%' || ch == '/' || ch == ' ')
        {
            continue;
        }
        if ((ch == 's' || ch == 'S') && i + 1u == scanEnd && sawDigit)
        {
            continue;
        }
        return false;
    }
    return sawDigit;
}

ImU32 ResolveStatValueColor(const std::string &keyLower, bool isExtraStructured)
{
    if (ContainsAscii(keyLower, "fire"))
    {
        return IM_COL32(248, 142, 86, 255);
    }
    if (ContainsAscii(keyLower, "cold") || ContainsAscii(keyLower, "frost"))
    {
        return IM_COL32(124, 208, 252, 255);
    }
    if (ContainsAscii(keyLower, "poison"))
    {
        return IM_COL32(104, 226, 126, 255);
    }
    if (ContainsAscii(keyLower, "energy") || ContainsAscii(keyLower, "lightning"))
    {
        return IM_COL32(182, 148, 252, 255);
    }
    if (ContainsAscii(keyLower, "artifact") || ContainsAscii(keyLower, "relic") ||
        ContainsAscii(keyLower, "luck") || ContainsAscii(keyLower, "level"))
    {
        return ThemePalette::HighlightGild;
    }
    if (ContainsAscii(keyLower, "weight") || ContainsAscii(keyLower, "durability") ||
        ContainsAscii(keyLower, "strength requirement") || ContainsAscii(keyLower, "contents"))
    {
        return ThemePalette::WarmParchment;
    }
    if (ContainsAscii(keyLower, "physical") || ContainsAscii(keyLower, "weapon damage") ||
        ContainsAscii(keyLower, "weapon speed") || ContainsAscii(keyLower, "range"))
    {
        return ThemePalette::IvoryTitle;
    }
    return isExtraStructured ? ThemePalette::BrightGold : ThemePalette::StatValueGold;
}

bool IsNotableBooleanTrait(const std::string &lineLower)
{
    return ContainsAscii(lineLower, "slayer") ||
           ContainsAscii(lineLower, "spell channeling") ||
           ContainsAscii(lineLower, "mage armor") ||
           ContainsAscii(lineLower, "night sight") ||
           ContainsAscii(lineLower, "balanced") ||
           ContainsAscii(lineLower, "use best weapon") ||
           ContainsAscii(lineLower, "damnation") ||
           ContainsAscii(lineLower, "peerless");
}

TooltipStatRow ParseTooltipStatRow(const std::string &line, bool isExtraStructured)
{
    TooltipStatRow row;
    row.IsStructuredExtra = isExtraStructured;

    // 1) Explicit "Key: Value" format (compact values only; long prose wraps as normal line).
    const size_t colonPos = line.find(':');
    if (colonPos != std::string::npos && colonPos >= 2u && colonPos + 1u < line.size())
    {
        std::string key = line.substr(0, colonPos);
        size_t valStart = colonPos + 1u;
        while (valStart < line.size() && line[valStart] == ' ')
        {
            ++valStart;
        }
        std::string val = line.substr(valStart);
        if (!key.empty() && !val.empty() && val.size() <= 24u && key.size() <= 28u)
        {
            row.Key = key;
            row.Value = val;
            row.IsKeyValue = true;
            row.ValueColor = ResolveStatValueColor(ToLowerAsciiStr(key), isExtraStructured);
            return row;
        }
    }

    // 2) UO OPL space-separated stat format ("Damage Increase 35%", "Weapon Damage 14 - 18").
    if (line.size() >= 5u && std::isalpha(static_cast<unsigned char>(line[0])))
    {
        for (size_t i = 2u; i + 1u < line.size(); ++i)
        {
            if (line[i] != ' ')
            {
                continue;
            }
            const unsigned char nextCh = static_cast<unsigned char>(line[i + 1u]);
            const bool startsNumeric =
                std::isdigit(nextCh) ||
                ((nextCh == '+' || nextCh == '-') && i + 2u < line.size() &&
                 std::isdigit(static_cast<unsigned char>(line[i + 2u])));
            if (!startsNumeric)
            {
                continue;
            }
            const std::string val = line.substr(i + 1u);
            if (IsTrailingNumericValueToken(val))
            {
                row.Key = line.substr(0, i);
                row.Value = val;
                row.IsKeyValue = true;
                row.ValueColor = ResolveStatValueColor(ToLowerAsciiStr(row.Key), isExtraStructured);
                return row;
            }
        }
    }

    row.Key = line;
    const std::string lineLower = ToLowerAsciiStr(line);
    row.IsHighlightTrait = IsNotableBooleanTrait(lineLower);
    row.ValueColor = row.IsHighlightTrait
                         ? (ContainsAscii(lineLower, "slayer") || ContainsAscii(lineLower, "damnation")
                                ? ThemePalette::RelicViolet
                                : ThemePalette::BrightGold)
                         : (isExtraStructured ? ThemePalette::BrightGold : ThemePalette::WarmParchment);
    return row;
}

void DrawTooltipScaledText(
    ImDrawList *dl,
    const ImVec2 &pos,
    ImU32 col,
    const char *text,
    float scale,
    float wrapWidth = 0.0f)
{
    if (dl == nullptr || text == nullptr || text[0] == '\0')
    {
        return;
    }
    const ImVec2 snapped(std::floor(pos.x), std::floor(pos.y));
    ImFont *font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * scale;
    if (font != nullptr && fontSize > 0.0f)
    {
        dl->AddText(
            font, fontSize, ImVec2(snapped.x + 1.0f, snapped.y + 1.0f), ThemePalette::TextShadow, text, nullptr, wrapWidth);
        dl->AddText(font, fontSize, snapped, col, text, nullptr, wrapWidth);
    }
    else
    {
        dl->AddText(ImVec2(snapped.x + 1.0f, snapped.y + 1.0f), ThemePalette::TextShadow, text);
        dl->AddText(snapped, col, text);
    }
}

ImVec2 CalcTooltipScaledTextSize(const char *text, float scale, float wrapWidth = 0.0f)
{
    if (text == nullptr || text[0] == '\0')
    {
        return ImVec2(0.0f, 0.0f);
    }
    ImFont *font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * scale;
    if (font != nullptr && fontSize > 0.0f)
    {
        return font->CalcTextSizeA(fontSize, FLT_MAX, wrapWidth, text);
    }
    return ImGui::CalcTextSize(text);
}

CachedTooltipState s_Cache;
TooltipRequestThrottle s_RequestThrottle;
bool s_TooltipWasNegotiated = false;

ModernProtocol::HandlerId s_TooltipHandlerId = 0u;
ModernProtocol::HandlerId s_TooltipWelcomeHandlerId = 0u;
ModernProtocol::HandlerId s_TooltipCapsChangedHandlerId = 0u;

void ClearProtocolTooltipState()
{
    s_Cache = CachedTooltipState();
    s_StructuredOverrides.clear();
    ItemTooltip_ClearRequestThrottle(s_RequestThrottle);
}

void HandleWireStructuredTooltip(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    if (op != ModernProtocol::Op_StructuredItemTooltip)
    {
        return;
    }
    if (g_PlayerSerial == 0u || !ModernProtocol::HasCap(ModernProtocol::Cap_StructuredTooltip))
    {
        return;
    }

    StructuredTooltipPacket pkt;
    if (!ItemTooltip_DecodeSnapshot(payload, payloadLen, pkt))
    {
        return;
    }

    const TooltipStructuredOverride *existing = ItemTooltipHud_FindStructuredOverride(pkt.ItemSerial);
    if (existing != nullptr && existing->Revision == pkt.RevisionSeq && existing->OplHash == pkt.OplHash)
    {
        return;
    }

    ItemTooltipHud_SetStructuredOverride(ItemTooltip_BuildOverrideFromSnapshot(pkt));
}

void HandleTooltipProtocolWelcome(const ModernProtocol::WelcomeInfo &info)
{
    if ((info.EnabledCapFlags & ModernProtocol::Cap_StructuredTooltip) == 0ULL)
    {
        ClearProtocolTooltipState();
    }
}

void HandleTooltipProtocolCapsChanged(const ModernProtocol::CapsChangeInfo &info)
{
    if ((info.RevokedCapFlags & ModernProtocol::Cap_StructuredTooltip) != 0ULL ||
        (info.EnabledCapFlags & ModernProtocol::Cap_StructuredTooltip) == 0ULL)
    {
        ClearProtocolTooltipState();
    }
}

struct ItemTooltipProtocolRegistrar
{
    ItemTooltipProtocolRegistrar()
    {
        ItemTooltipHud_RegisterProtocol();
    }
};

// Registers handlers at startup so packets arriving before the first HUD draw frame are handled.
ItemTooltipProtocolRegistrar s_ItemTooltipProtocolRegistrar;

const wchar_t *HudEquipmentSlotLabel(int layer)
{
    switch (layer)
    {
        case OL_1_HAND:
            return L"Main Hand";
        case OL_2_HAND:
            return L"Off Hand";
        case OL_SHOES:
            return L"Shoes";
        case OL_PANTS:
            return L"Pants";
        case OL_SHIRT:
            return L"Shirt";
        case OL_HELMET:
            return L"Helmet";
        case OL_GLOVES:
            return L"Gloves";
        case OL_RING:
        case OL_RING_2:
        case OL_RING_3:
        case OL_RING_4:
        case OL_RING_5:
        case OL_RING_6:
            return L"Ring";
        case OL_TALISMAN:
            return L"Talisman";
        case OL_NECKLACE:
            return L"Necklace";
        case OL_WAIST:
            return L"Waist";
        case OL_TORSO:
            return L"Chest";
        case OL_BRACELET:
            return L"Left Bracelet";
        case OL_BRACELET_2:
            return L"Right Bracelet";
        case OL_15:
            return L"Face";
        case OL_TUNIC:
            return L"Tunic";
        case OL_EARRINGS:
            return L"Left Earring";
        case OL_EARRINGS_2:
            return L"Right Earring";
        case OL_ARMS:
            return L"Arms";
        case OL_CLOAK:
            return L"Cloak";
        case OL_ROBE:
            return L"Robe";
        case OL_SKIRT:
            return L"Skirt";
        case OL_LEGS:
            return L"Legs";
        default:
            return L"Equipped";
    }
}

bool HasWeaponDamageClilocHud(const CObjectProperty *prop)
{
    if (prop == nullptr)
    {
        return false;
    }
    for (size_t i = 0; i < prop->Properties.size(); ++i)
    {
        if (prop->Properties[i].first == 1061168u)
        {
            return true;
        }
    }
    return false;
}

bool IsEquippedWeaponHud(CGameItem *eq)
{
    if (eq == nullptr)
    {
        return false;
    }
    if (eq->GetStaticData() != nullptr && eq->IsWeapon())
    {
        return true;
    }
    return HasWeaponDamageClilocHud(g_ObjectPropertiesManager.Find(eq->Serial));
}

uint32_t ResolveHoveredSerial()
{
    const uint32_t gridSerial = GridInventoryHud_GetHoveredSerial();
    if (gridSerial != 0u)
    {
        return gridSerial;
    }

    const uint32_t corpseSerial = CorpseLootHud_GetHoveredSerial();
    if (corpseSerial != 0u)
    {
        return corpseSerial;
    }

    const uint32_t stashSerial = StashTabsHud_GetHoveredSerial();
    if (stashSerial != 0u)
    {
        return stashSerial;
    }

    CRenderObject *obj = g_SelectedObject.Object;
    CGump *gump = g_SelectedObject.Gump;
    if (!ImGui::GetIO().WantCaptureMouse && obj != nullptr)
    {
        if (obj->IsGameObject())
        {
            return g_SelectedObject.Serial;
        }
        if (gump != nullptr && obj->IsGUI())
        {
            if (gump->GumpType == GT_TRADE ||
                (gump->GumpType == GT_SHOP && static_cast<CBaseGUI *>(obj)->Type == GOT_SHOPITEM))
            {
                return g_SelectedObject.Serial;
            }
            if (!gump->Minimized)
            {
                if (gump->GumpType == GT_CONTAINER &&
                    g_SelectedObject.Serial != CGumpContainer::ID_GC_LOCK_MOVING &&
                    g_SelectedObject.Serial != CGumpContainer::ID_GC_MINIMIZE)
                {
                    return g_SelectedObject.Serial;
                }
                if (gump->GumpType == GT_PAPERDOLL &&
                    g_SelectedObject.Serial >= CGumpPaperdoll::ID_GP_ITEMS &&
                    g_World != nullptr)
                {
                    CGameCharacter *character = g_World->FindWorldCharacter(gump->Serial);
                    if (character != nullptr)
                    {
                        CGameObject *paperdollItem = character->FindLayer(
                            g_SelectedObject.Serial - CGumpPaperdoll::ID_GP_ITEMS);
                        if (paperdollItem != nullptr)
                        {
                            return paperdollItem->Serial;
                        }
                    }
                }
            }
        }
    }

    return 0u;
}

ImU32 VerdictColorHud(UpgradeVerdict verdict)
{
    switch (verdict)
    {
        case UpgradeVerdict::Upgrade:
            return IM_COL32(82, 224, 118, 255);
        case UpgradeVerdict::Downgrade:
            return IM_COL32(236, 86, 86, 255);
        case UpgradeVerdict::Sidegrade:
        default:
            return ThemePalette::TarnishedGold;
    }
}

void BuildComparisonTargetsForItem(
    CGameItem *item,
    const MulStaticTile2 *td,
    bool hoveredIsWeapon,
    std::vector<ResolvedHudCompareTarget> &outTargets,
    std::vector<uint32_t> &outPrefetchSerials,
    int &outTotalSlots,
    int &outOccupiedSlots)
{
    outTargets.clear();
    outPrefetchSerials.clear();
    outTotalSlots = 1;
    outOccupiedSlots = 0;

    if (item == nullptr || td == nullptr || g_Player == nullptr)
    {
        return;
    }

    if (td->Layer == OL_1_HAND)
    {
        CGameItem *mh = g_Player->FindLayer(OL_1_HAND);
        CGameItem *oh = g_Player->FindLayer(OL_2_HAND);
        const bool dualWield =
            (g_Player->GetOffHandWeapon() != nullptr) ||
            (IsEquippedWeaponHud(mh) && IsEquippedWeaponHud(oh));
        if (hoveredIsWeapon && dualWield)
        {
            outTotalSlots = 2;
            if (mh != nullptr)
            {
                outTargets.push_back({ mh, L"Main Hand", false });
                ++outOccupiedSlots;
            }
            if (oh != nullptr)
            {
                outTargets.push_back({ oh, L"Off Hand", true });
                ++outOccupiedSlots;
            }
        }
        else if (mh != nullptr)
        {
            outTargets.push_back({ mh, L"Main Hand", false });
            outOccupiedSlots = 1;
        }
        else if (IsEquippedWeaponHud(oh))
        {
            outTargets.push_back({ oh, L"Two-Handed", false });
            outOccupiedSlots = 1;
        }
    }
    else if (td->Layer == OL_2_HAND)
    {
        CGameItem *mh = g_Player->FindLayer(OL_1_HAND);
        CGameItem *oh = g_Player->FindLayer(OL_2_HAND);
        if (hoveredIsWeapon)
        {
            if (mh != nullptr)
            {
                outTargets.push_back({ mh, L"Main Hand", false });
                ++outOccupiedSlots;
            }
            if (oh != nullptr)
            {
                const bool ohWeapon = IsEquippedWeaponHud(oh);
                const wchar_t *ohLabel =
                    ohWeapon ? (mh != nullptr ? L"Off Hand" : L"Two-Handed")
                             : L"Shield / Off Hand";
                outTargets.push_back({ oh, ohLabel, ohWeapon && mh != nullptr });
                ++outOccupiedSlots;
            }
            outTotalSlots = outOccupiedSlots > 1 ? outOccupiedSlots : 1;
        }
        else if (oh != nullptr)
        {
            const bool ohWeapon = IsEquippedWeaponHud(oh);
            const wchar_t *ohLabel =
                ohWeapon ? (mh != nullptr ? L"Off Hand Weapon" : L"Two-Handed Weapon")
                         : L"Shield";
            outTargets.push_back({ oh, ohLabel, ohWeapon && mh != nullptr });
            outOccupiedSlots = 1;
        }
    }
    else if (IsBraceletLayer(td->Layer))
    {
        outTotalSlots = static_cast<int>(kPaperdollBraceletLayers.size());
        for (size_t i = 0; i < kPaperdollBraceletLayers.size(); ++i)
        {
            CGameItem *eq = g_Player->FindLayer(kPaperdollBraceletLayers[i]);
            if (eq != nullptr)
            {
                outTargets.push_back(
                    { eq, i == 0 ? L"Left Bracelet" : L"Right Bracelet", false });
                ++outOccupiedSlots;
            }
        }
    }
    else if (IsEarringsLayer(td->Layer))
    {
        outTotalSlots = static_cast<int>(kPaperdollEarringLayers.size());
        for (size_t i = 0; i < kPaperdollEarringLayers.size(); ++i)
        {
            CGameItem *eq = g_Player->FindLayer(kPaperdollEarringLayers[i]);
            if (eq != nullptr)
            {
                outTargets.push_back({ eq, i == 0 ? L"Left Earring" : L"Right Earring", false });
                ++outOccupiedSlots;
            }
        }
    }
    else if (IsRingLayer(td->Layer))
    {
        outTotalSlots = static_cast<int>(kPaperdollRingLayers.size());
        std::vector<CGameItem *> rings;
        for (size_t i = 0; i < kPaperdollRingLayers.size(); ++i)
        {
            CGameItem *eq = g_Player->FindLayer(kPaperdollRingLayers[i]);
            if (eq != nullptr)
            {
                rings.push_back(eq);
            }
        }
        outOccupiedSlots = static_cast<int>(rings.size());
        if (rings.size() == 1u)
        {
            outTargets.push_back({ rings[0], L"Ring", false });
        }
        else if (rings.size() > 1u)
        {
            CGameItem *weakestLoaded = nullptr;
            double weakestScore = 0.0;
            CGameItem *firstUnloaded = nullptr;
            for (size_t i = 0; i < rings.size(); ++i)
            {
                CGameItem *ring = rings[i];
                const CObjectProperty *ringProp = g_ObjectPropertiesManager.Find(ring->Serial);
                if (ringProp == nullptr || ringProp->Empty())
                {
                    outPrefetchSerials.push_back(ring->Serial);
                    if (firstUnloaded == nullptr)
                    {
                        firstUnloaded = ring;
                    }
                    continue;
                }
                ParsedEquipmentStats ringStats = ParseEquipmentOpl(ringProp->Properties);
                const TooltipStructuredOverride *ringOv =
                    ItemTooltipHud_FindStructuredOverride(ring->Serial);
                if (ringOv != nullptr && !ringOv->StructuredStats.empty())
                {
                    ItemTooltip_MergeStructuredStats(ringOv->StructuredStats, ringStats);
                }
                const double score = ScoreEquipment(ringStats, EquipCategory::JewelryOrUtility);
                if (weakestLoaded == nullptr || score < weakestScore)
                {
                    weakestLoaded = ring;
                    weakestScore = score;
                }
            }
            CGameItem *chosen = firstUnloaded != nullptr ? firstUnloaded : weakestLoaded;
            if (chosen != nullptr)
            {
                outTargets.push_back({ chosen, L"Weakest Ring", false });
            }
        }
    }
    else
    {
        outTotalSlots = 1;
        CGameItem *eq = g_Player->FindLayer(td->Layer);
        if (eq != nullptr)
        {
            outTargets.push_back({ eq, HudEquipmentSlotLabel(td->Layer), false });
            outOccupiedSlots = 1;
        }
    }
}

} // namespace

void ItemTooltipHud_RegisterProtocol()
{
    if (s_TooltipHandlerId == 0u)
    {
        s_TooltipHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_StructuredItemTooltip, HandleWireStructuredTooltip);
    }
    if (s_TooltipWelcomeHandlerId == 0u)
    {
        s_TooltipWelcomeHandlerId = ModernProtocol::RegisterWelcomeHandler(
            HandleTooltipProtocolWelcome);
    }
    if (s_TooltipCapsChangedHandlerId == 0u)
    {
        s_TooltipCapsChangedHandlerId = ModernProtocol::RegisterCapsChangedHandler(
            HandleTooltipProtocolCapsChanged);
    }
}

void ItemTooltipHud_UnregisterProtocol()
{
    if (s_TooltipHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(
            ModernProtocol::Op_StructuredItemTooltip, s_TooltipHandlerId);
        s_TooltipHandlerId = 0u;
    }
    if (s_TooltipWelcomeHandlerId != 0u)
    {
        ModernProtocol::UnregisterWelcomeHandler(s_TooltipWelcomeHandlerId);
        s_TooltipWelcomeHandlerId = 0u;
    }
    if (s_TooltipCapsChangedHandlerId != 0u)
    {
        ModernProtocol::UnregisterCapsChangedHandler(s_TooltipCapsChangedHandlerId);
        s_TooltipCapsChangedHandlerId = 0u;
    }
}

void ItemTooltipHud_Reset()
{
    // Preserve ModernProtocol subscriptions across logout/reconnect and HUD toggles.
    ClearProtocolTooltipState();
    s_TooltipWasNegotiated = false;
}

void ItemTooltipHud_Draw()
{
    if (ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }

    ItemTooltipHud_RegisterProtocol();

    const bool negotiated = ModernProtocol::IsNegotiated();
    if (s_TooltipWasNegotiated && !negotiated)
    {
        ClearProtocolTooltipState();
    }
    s_TooltipWasNegotiated = negotiated;

    if (!g_TooltipsEnabled || g_Player == nullptr || g_World == nullptr)
    {
        return;
    }

    // Never draw tooltips while dragging an item on the cursor.
    if (g_ObjectInHand.Enabled)
    {
        return;
    }

    const uint32_t hoveredSerial = ResolveHoveredSerial();
    if (hoveredSerial == 0u)
    {
        return;
    }

    CGameObject *worldObj = g_World->FindWorldObject(hoveredSerial);
    if (worldObj == nullptr)
    {
        // Deleted object: drop stale cache & any structured override.
        if (s_Cache.Serial == hoveredSerial)
        {
            s_Cache = CachedTooltipState();
        }
        s_StructuredOverrides.erase(hoveredSerial);
        return;
    }

    const CObjectProperty *prop = g_ObjectPropertiesManager.Find(hoveredSerial);
    if (prop == nullptr || prop->Empty())
    {
        if (g_TooltipsEnabled)
        {
            g_ObjectPropertiesManager.PrefetchEquippedSerial(hoveredSerial);
        }
        return;
    }

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    CGameItem *item = !worldObj->NPC ? g_World->FindWorldItem(hoveredSerial) : nullptr;
    const MulStaticTile2 *td = item != nullptr ? item->GetStaticData() : nullptr;

    // Rate-limited, (serial, OPL revision)-deduped 0x06 structured tooltip request on negotiated servers.
    if (item != nullptr && ModernProtocol::HasCap(ModernProtocol::Cap_StructuredTooltip))
    {
        if (ItemTooltip_ShouldSendRequest(s_RequestThrottle, hoveredSerial, prop->Revision, g_Ticks))
        {
            uint8_t reqPayload[kTooltipRequestPayloadBytes] = {};
            if (ItemTooltip_EncodeRequest(hoveredSerial, reqPayload))
            {
                ModernProtocol::SendFrame(
                    ModernProtocol::Op_StructuredItemTooltip,
                    reqPayload,
                    kTooltipRequestPayloadBytes);
            }
        }
    }

    const bool isComparableWearable =
        item != nullptr && !item->NPC && !item->IsCorpse() &&
        item->Container != g_PlayerSerial && td != nullptr &&
        (item->IsWearable() || item->IsWeapon() || item->IsArmor()) &&
        ItemTooltip_IsPrefetchableLayer(td->Layer);

    const TooltipStructuredOverride *overrideData =
        ItemTooltipHud_FindStructuredOverride(hoveredSerial);
    const uint32_t overrideRev = overrideData != nullptr ? overrideData->Revision : 0u;

    std::vector<ResolvedHudCompareTarget> targets;
    std::vector<uint32_t> prefetchSerials;
    std::vector<std::pair<uint32_t, uint32_t>> eqRevisions;
    int totalSlots = 1;
    int occupiedSlots = 0;

    ParsedEquipmentStats hoveredParsed;
    bool hoveredIsWeapon = false;

    if (isComparableWearable)
    {
        hoveredParsed = ParseEquipmentOpl(prop->Properties);
        hoveredIsWeapon = item->IsWeapon() || hoveredParsed.HasWeaponDamage;
        BuildComparisonTargetsForItem(
            item,
            td,
            hoveredIsWeapon,
            targets,
            prefetchSerials,
            totalSlots,
            occupiedSlots);

        for (size_t i = 0; i < prefetchSerials.size(); ++i)
        {
            g_ObjectPropertiesManager.PrefetchEquippedSerial(prefetchSerials[i]);
        }

        const bool hasStructuredCap =
            ModernProtocol::HasCap(ModernProtocol::Cap_StructuredTooltip);
        eqRevisions.reserve(targets.size() * 2u);
        for (size_t i = 0; i < targets.size(); ++i)
        {
            CGameItem *eq = targets[i].Item;
            if (eq == nullptr)
            {
                continue;
            }
            const CObjectProperty *eqProp = g_ObjectPropertiesManager.Find(eq->Serial);
            const bool loaded = (eqProp != nullptr && !eqProp->Empty());
            if (!loaded)
            {
                g_ObjectPropertiesManager.PrefetchEquippedSerial(eq->Serial);
            }
            else if (hasStructuredCap &&
                     ItemTooltip_ShouldSendRequest(
                         s_RequestThrottle, eq->Serial, eqProp->Revision, g_Ticks))
            {
                uint8_t eqReq[kTooltipRequestPayloadBytes] = {};
                if (ItemTooltip_EncodeRequest(eq->Serial, eqReq))
                {
                    ModernProtocol::SendFrame(
                        ModernProtocol::Op_StructuredItemTooltip,
                        eqReq,
                        kTooltipRequestPayloadBytes);
                }
            }
            const TooltipStructuredOverride *eqOv =
                ItemTooltipHud_FindStructuredOverride(eq->Serial);
            const uint32_t eqOvRev = eqOv != nullptr ? eqOv->Revision : 0u;
            eqRevisions.push_back(
                std::make_pair(eq->Serial, loaded ? eqProp->Revision : 0u));
            if (eqOvRev != 0u)
            {
                eqRevisions.push_back(std::make_pair(eq->Serial ^ 0x80000000u, eqOvRev));
            }
        }
    }

    const uint64_t signature = ItemTooltip_ComputeSignature(
        hoveredSerial, prop->Revision, overrideData != nullptr, overrideRev, eqRevisions);

    if (s_Cache.Serial != hoveredSerial || s_Cache.Signature != signature)
    {
        const ImVec2 preservedSize =
            (s_Cache.Serial == hoveredSerial) ? s_Cache.LastCardSize : ImVec2(280.0f, 120.0f);
        s_Cache = CachedTooltipState();
        s_Cache.Serial = hoveredSerial;
        s_Cache.Signature = signature;
        s_Cache.LastCardSize = preservedSize;

        if (!isComparableWearable)
        {
            hoveredParsed = ParseEquipmentOpl(prop->Properties);
        }
        if (overrideData != nullptr && !overrideData->StructuredStats.empty())
        {
            ItemTooltip_MergeStructuredStats(overrideData->StructuredStats, hoveredParsed);
        }

        const std::string rawName = ItemTooltip_StripHtmlTags(str_from(prop->Name));
        const std::string rawData = ItemTooltip_StripHtmlTags(str_from(prop->Data));
        const std::string nameLower = ToLowerAsciiStr(rawName);
        const std::string dataLower = ToLowerAsciiStr(rawData);

        s_Cache.IsNpc = worldObj->NPC;
        if (worldObj->NPC)
        {
            const CGameCharacter *gc = worldObj->GameCharacterPtr();
            if (gc != nullptr)
            {
                s_Cache.NpcNotoriety = gc->Notoriety;
            }
        }

        s_Cache.Rarity = ItemTooltip_ClassifyRarity(
            hoveredParsed, nameLower, dataLower, overrideData);

        if (overrideData != nullptr && !overrideData->TitleOverride.empty())
        {
            s_Cache.Title = overrideData->TitleOverride;
        }
        else if (!rawName.empty())
        {
            s_Cache.Title = rawName;
        }
        else
        {
            s_Cache.Title = worldObj->GetName();
        }

        if (overrideData != nullptr && !overrideData->SubtitleOverride.empty())
        {
            s_Cache.Subtitle = overrideData->SubtitleOverride;
            s_Cache.BadgeLabel = ToUpperAsciiHud(ItemTooltip_WireRarityLabel(overrideData->WireRarity));
            const char *slotLabel = ItemTooltip_SlotKindLabel(overrideData->SlotKind);
            if (slotLabel != nullptr && slotLabel[0] != '\0')
            {
                s_Cache.SlotSubtitle = slotLabel;
            }
        }
        else if (worldObj->NPC)
        {
            const char *notoStr = NotorietyLabel(s_Cache.NpcNotoriety);
            s_Cache.Subtitle = notoStr;
            s_Cache.BadgeLabel = ToUpperAsciiHud(notoStr);
        }
        else if (td != nullptr && ItemTooltip_IsPrefetchableLayer(td->Layer))
        {
            const char *rarLabel = ItemTooltip_RarityLabel(s_Cache.Rarity);
            s_Cache.BadgeLabel = ToUpperAsciiHud(rarLabel);
            s_Cache.SlotSubtitle = str_from(HudEquipmentSlotLabel(td->Layer));
            s_Cache.Subtitle = std::string(rarLabel) + " - " + s_Cache.SlotSubtitle;
        }
        else
        {
            const char *rarLabel = ItemTooltip_RarityLabel(s_Cache.Rarity);
            s_Cache.BadgeLabel = ToUpperAsciiHud(rarLabel);
            s_Cache.Subtitle = rarLabel;
        }

        s_Cache.Lines = ItemTooltip_SplitLines(rawData);
        if (overrideData != nullptr)
        {
            // Deduplicate structured stats already displayed in stock 0xD6 OPL while keeping
            // non-numeric OPL flavor lines and any stats omitted/truncated by 0xD6 (ADR-002 §4.6).
            s_Cache.ExtraLines =
                ItemTooltip_DeduplicateExtraLines(s_Cache.Lines, overrideData->ExtraLines);
            s_Cache.FlavorText = overrideData->FlavorText;
        }

        // Partition OPL lines into promoted status pills (Blessed/Insured/Exceptional/etc.)
        // and structured key/value stat rows.
        s_Cache.StatusPills.clear();
        s_Cache.BodyRows.clear();
        s_Cache.BodyRows.reserve(s_Cache.Lines.size() + s_Cache.ExtraLines.size());
        for (size_t i = 0; i < s_Cache.Lines.size(); ++i)
        {
            TooltipStatusPill pill;
            if (TryClassifyStatusTagLine(s_Cache.Lines[i], pill))
            {
                s_Cache.StatusPills.push_back(std::move(pill));
                continue;
            }
            s_Cache.BodyRows.push_back(ParseTooltipStatRow(s_Cache.Lines[i], false));
        }
        for (size_t i = 0; i < s_Cache.ExtraLines.size(); ++i)
        {
            TooltipStatusPill pill;
            if (TryClassifyStatusTagLine(s_Cache.ExtraLines[i], pill))
            {
                s_Cache.StatusPills.push_back(std::move(pill));
                continue;
            }
            s_Cache.BodyRows.push_back(ParseTooltipStatRow(s_Cache.ExtraLines[i], true));
        }

        if (isComparableWearable)
        {
            bool anyStructuredStats =
                (overrideData != nullptr && !overrideData->StructuredStats.empty());
            for (size_t i = 0; i < targets.size() && !anyStructuredStats; ++i)
            {
                if (targets[i].Item != nullptr)
                {
                    const TooltipStructuredOverride *eqOv =
                        ItemTooltipHud_FindStructuredOverride(targets[i].Item->Serial);
                    if (eqOv != nullptr && !eqOv->StructuredStats.empty())
                    {
                        anyStructuredStats = true;
                    }
                }
            }

            if (anyStructuredStats)
            {
                EquipmentCompareResult res;
                const EquipCategory category =
                    ClassifyEquipmentCategory(hoveredParsed, td->Layer, hoveredIsWeapon);

                struct MergedEquippedTarget
                {
                    ParsedEquipmentStats Stats;
                    wstr_t SlotLabel;
                    bool Loaded = false;
                };

                std::vector<MergedEquippedTarget> mergedTargets;
                mergedTargets.reserve(targets.size());
                for (size_t i = 0; i < targets.size(); ++i)
                {
                    CGameItem *eq = targets[i].Item;
                    if (eq == nullptr)
                    {
                        continue;
                    }
                    const CObjectProperty *eqProp = g_ObjectPropertiesManager.Find(eq->Serial);
                    const TooltipStructuredOverride *eqOv =
                        ItemTooltipHud_FindStructuredOverride(eq->Serial);
                    const bool oplLoaded = (eqProp != nullptr && !eqProp->Empty());
                    const bool ovLoaded = (eqOv != nullptr && !eqOv->StructuredStats.empty());

                    MergedEquippedTarget mt;
                    mt.SlotLabel = targets[i].SlotLabel;
                    mt.Loaded = oplLoaded || ovLoaded;
                    if (oplLoaded)
                    {
                        mt.Stats = ParseEquipmentOpl(eqProp->Properties);
                    }
                    if (ovLoaded)
                    {
                        ItemTooltip_MergeStructuredStats(eqOv->StructuredStats, mt.Stats);
                    }
                    if (!mt.Loaded)
                    {
                        res.LoadingEquipped = true;
                    }
                    mergedTargets.push_back(std::move(mt));
                }

                const bool combinedTwoHanded =
                    hoveredIsWeapon && td->Layer == OL_2_HAND &&
                    mergedTargets.size() == 2u && mergedTargets[0].Loaded && mergedTargets[1].Loaded;
                if (combinedTwoHanded)
                {
                    res.Comparisons.push_back(CompareAgainstCombinedStats(
                        hoveredParsed,
                        mergedTargets[0].Stats,
                        mergedTargets[1].Stats,
                        category,
                        L"Main + Off Hand"));
                    res.Valid = true;
                }
                else
                {
                    for (size_t i = 0; i < mergedTargets.size(); ++i)
                    {
                        if (!mergedTargets[i].Loaded)
                        {
                            continue;
                        }
                        res.Comparisons.push_back(CompareSingleStats(
                            hoveredParsed,
                            mergedTargets[i].Stats,
                            category,
                            mergedTargets[i].SlotLabel));
                        res.Valid = true;
                    }
                }

                s_Cache.CompareResult = std::move(res);
                s_Cache.HasComparison =
                    s_Cache.CompareResult.Valid || s_Cache.CompareResult.LoadingEquipped;
            }
            else
            {
                EquipmentCompareItemInput hoveredInput;
                hoveredInput.Serial = hoveredSerial;
                hoveredInput.Layer = td->Layer;
                hoveredInput.IsWeapon = hoveredIsWeapon;
                hoveredInput.IsOffHandWeapon = false;
                hoveredInput.PropertiesLoaded = true;
                hoveredInput.Name = prop->Name;
                hoveredInput.FormattedTooltip = prop->CreateTextData(false);
                hoveredInput.Properties = prop->Properties;
                hoveredInput.SlotLabel = HudEquipmentSlotLabel(td->Layer);

                std::vector<EquipmentCompareItemInput> equippedInputs;
                equippedInputs.reserve(targets.size());
                for (size_t i = 0; i < targets.size(); ++i)
                {
                    CGameItem *eq = targets[i].Item;
                    if (eq == nullptr)
                    {
                        continue;
                    }
                    const CObjectProperty *eqProp = g_ObjectPropertiesManager.Find(eq->Serial);
                    const bool loaded = (eqProp != nullptr && !eqProp->Empty());

                    EquipmentCompareItemInput eqInput;
                    eqInput.Serial = eq->Serial;
                    eqInput.Layer = eq->Layer != OL_NONE
                                        ? static_cast<int>(eq->Layer)
                                        : (eq->GetStaticData() != nullptr
                                               ? static_cast<int>(eq->GetStaticData()->Layer)
                                               : OL_NONE);
                    eqInput.IsWeapon = IsEquippedWeaponHud(eq);
                    eqInput.IsOffHandWeapon = targets[i].IsOffHandWeapon;
                    eqInput.PropertiesLoaded = loaded;
                    eqInput.SlotLabel = targets[i].SlotLabel;
                    if (loaded)
                    {
                        eqInput.Name = eqProp->Name;
                        eqInput.FormattedTooltip = eqProp->CreateTextData(false);
                        eqInput.Properties = eqProp->Properties;
                    }
                    else
                    {
                        eqInput.Name = wstr_from(eq->GetName());
                    }
                    equippedInputs.push_back(std::move(eqInput));
                }

                s_Cache.CompareResult = BuildEquipmentComparison(
                    hoveredInput, equippedInputs, totalSlots, occupiedSlots);
                s_Cache.HasComparison =
                    s_Cache.CompareResult.Valid || s_Cache.CompareResult.LoadingEquipped;
            }
        }
    }

    ImU32 accentCol = RarityBorderColor(s_Cache.Rarity);
    ImU32 bannerTintCol = RarityBannerTint(s_Cache.Rarity);
    const CGameCharacter *npcChar = worldObj->NPC ? worldObj->GameCharacterPtr() : nullptr;
    if (npcChar != nullptr)
    {
        accentCol = NotorietyColor(npcChar->Notoriety);
        bannerTintCol = NotorietyBannerTint(npcChar->Notoriety);
    }

    // Resolve optional item thumbnail upfront so width estimation accounts for icon well.
    ImTextureRef itemThumb;
    bool hasItemThumb = false;
    if (item != nullptr && item->Graphic != 0u)
    {
        const uint64_t staticFlags = g_Game.GetStaticFlags(item->Graphic);
        const uint16_t maskedHue = GridInventory_MaskHue(item->Color);
        const bool partialHue = GridInventory_ResolvePartialHue(
            item->Color, IsPartialHue(static_cast<int64_t>(staticFlags)));
        itemThumb = AssetGrid_AcquireThumbHued(
            AssetTextureKind::Static, item->Graphic, maskedHue, partialHue, 40);
        hasItemThumb = AssetTextureCache_IsReady(itemThumb);
    }

    const bool hasNpcEmblem = (npcChar != nullptr);
    const float emblemW = hasItemThumb ? 46.0f : (hasNpcEmblem ? 38.0f : 0.0f);
    const float emblemGap = (emblemW > 0.0f) ? 10.0f : 0.0f;

    // Pre-calculate crisp dynamic card width so right-aligned key/value rows line up on Frame 1.
    const float titleScale = 1.12f;
    const float maxInnerW = kTooltipCardMaxWidth - kTooltipPadX * 2.0f;
    float desiredInnerW = kTooltipCardMinWidth - kTooltipPadX * 2.0f;

    const ImVec2 titleRawSz = CalcTooltipScaledTextSize(s_Cache.Title.c_str(), titleScale);
    desiredInnerW = std::max(desiredInnerW, emblemW + emblemGap + std::min(titleRawSz.x + 6.0f, maxInnerW - emblemW - emblemGap));

    if (!s_Cache.BadgeLabel.empty())
    {
        float subRowW = CalcOrnateBadgeSize(s_Cache.BadgeLabel.c_str(), 7.0f, 2.0f).x;
        if (!s_Cache.SlotSubtitle.empty())
        {
            subRowW += 8.0f + CalcTooltipScaledTextSize(s_Cache.SlotSubtitle.c_str(), 0.92f).x;
        }
        desiredInnerW = std::max(desiredInnerW, emblemW + emblemGap + subRowW + 4.0f);
    }

    for (size_t i = 0; i < s_Cache.BodyRows.size(); ++i)
    {
        const TooltipStatRow &row = s_Cache.BodyRows[i];
        if (row.IsKeyValue)
        {
            const float kw = CalcTooltipScaledTextSize(row.Key.c_str(), 0.96f).x;
            const float vw = CalcTooltipScaledTextSize(row.Value.c_str(), 0.96f).x;
            desiredInnerW = std::max(desiredInnerW, kw + vw + 20.0f);
        }
        else
        {
            const float lw = CalcTooltipScaledTextSize(row.Key.c_str(), 0.96f).x +
                             (row.IsHighlightTrait ? 14.0f : 0.0f);
            desiredInnerW = std::max(desiredInnerW, lw + 4.0f);
        }
    }

    if (s_Cache.HasComparison)
    {
        desiredInnerW = std::max(desiredInnerW, 276.0f);
    }

    const float innerW = std::min(maxInnerW, desiredInnerW);
    const float targetCardW = std::floor(innerW + kTooltipPadX * 2.0f);

    const ImVec2 mousePos = ImGui::GetMousePos();
    float winX = 0.0f;
    float winY = 0.0f;
    ItemTooltip_ClampToViewport(
        mousePos.x,
        mousePos.y,
        targetCardW,
        s_Cache.LastCardSize.y,
        viewport->WorkPos.x,
        viewport->WorkPos.y,
        viewport->WorkSize.x,
        viewport->WorkSize.y,
        kDefaultCursorOffset,
        winX,
        winY);

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(ImVec2(winX, winY), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(targetCardW, 0.0f),
        ImVec2(
            targetCardW,
            std::max(72.0f, viewport->WorkSize.y - kViewportEdgePad * 2.0f)));

    // The inventory can take focus while this card is visible.
    const ImGuiWindowFlags flags = ImGuiWindowFlags_Tooltip |
                                   ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoBackground |
                                   ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoInputs;

    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kTooltipPadX, kTooltipPadY));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 5.0f);

    if (ImGui::Begin("##ModernItemTooltipCard", nullptr, flags))
    {
        const ImVec2 cardPos = ImGui::GetWindowPos();
        ImDrawList *dl = ImGui::GetWindowDrawList();

        // Split channels so exact single-frame background + header banner render behind
        // foreground typography with zero 1-frame resize lag.
        if (dl != nullptr)
        {
            dl->ChannelsSplit(2);
            dl->ChannelsSetCurrent(1);
            dl->PushClipRect(
                viewport->WorkPos,
                ImVec2(viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y),
                false);
        }

        const float headerContentX = cardPos.x + kTooltipPadX;
        const float headerContentY = cardPos.y + kTooltipPadY;
        const float textAreaX = headerContentX + emblemW + emblemGap;
        const float textAreaW = std::max(80.0f, innerW - emblemW - emblemGap);

        // Compute header typography heights first to vertically center emblem nicely.
        const ImVec2 titleSz = CalcTooltipScaledTextSize(s_Cache.Title.c_str(), titleScale, textAreaW);
        const ImVec2 badgeSz = !s_Cache.BadgeLabel.empty()
                                   ? CalcOrnateBadgeSize(s_Cache.BadgeLabel.c_str(), 7.0f, 2.0f)
                                   : ImVec2(0.0f, 0.0f);
        const float textBlockH = titleSz.y + (badgeSz.y > 0.0f ? (5.0f + badgeSz.y) : 0.0f);
        const float emblemH = hasItemThumb ? 46.0f : (hasNpcEmblem ? 38.0f : 0.0f);
        const float headerInnerH = std::max(textBlockH, emblemH);

        if (dl != nullptr)
        {
            // Left header emblem: recessed rarity item well OR sculpted NPC heraldic medallion.
            if (hasItemThumb)
            {
                const float wellY = std::floor(headerContentY + (headerInnerH - 46.0f) * 0.5f);
                const ImVec2 wellMin(headerContentX, wellY);
                const ImVec2 wellMax(wellMin.x + 46.0f, wellMin.y + 46.0f);
                DrawOrnateSlotWell(dl, wellMin, wellMax, accentCol, false, false, false, 4.0f);
                dl->AddImage(
                    itemThumb,
                    ImVec2(wellMin.x + 3.0f, wellMin.y + 3.0f),
                    ImVec2(wellMax.x - 3.0f, wellMax.y - 3.0f));
            }
            else if (hasNpcEmblem)
            {
                const float wellY = std::floor(headerContentY + (headerInnerH - 38.0f) * 0.5f);
                const ImVec2 wellMin(headerContentX, wellY);
                const ImVec2 wellMax(wellMin.x + 38.0f, wellMin.y + 38.0f);
                DrawOrnateSlotWell(dl, wellMin, wellMax, accentCol, false, false, false, 4.0f);
                const ImVec2 medCenter(wellMin.x + 19.0f, wellMin.y + 19.0f);
                DrawOrnateMedallion(
                    dl,
                    medCenter,
                    11.5f,
                    accentCol,
                    BlendColor(ThemePalette::FiligreeGold, accentCol, 0.35f),
                    true);
            }

            // Title (high-contrast ivory-blended accent with crisp drop shadow)
            const float textStartY = std::floor(headerContentY + (headerInnerH - textBlockH) * 0.5f);
            const ImU32 titleCol = BlendColor(accentCol, ThemePalette::IvoryTitle, 0.42f);
            DrawTooltipScaledText(
                dl,
                ImVec2(textAreaX, textStartY),
                titleCol,
                s_Cache.Title.c_str(),
                titleScale,
                textAreaW);

            // Subtitle row: ornate rarity/notoriety pill badge + optional slot type or live NPC flags
            float badgeX = textAreaX;
            const float badgeY = textStartY + titleSz.y + 5.0f;
            if (!s_Cache.BadgeLabel.empty())
            {
                const ImVec2 drawn = DrawOrnateBadge(
                    dl, ImVec2(badgeX, badgeY), s_Cache.BadgeLabel.c_str(), accentCol, 0u, 7.0f, 2.0f);
                badgeX += drawn.x + 7.0f;
            }
            if (!s_Cache.SlotSubtitle.empty())
            {
                const ImVec2 slotSz = CalcTooltipScaledTextSize(s_Cache.SlotSubtitle.c_str(), 0.90f);
                const float slotY = badgeY + std::max(0.0f, (badgeSz.y - slotSz.y) * 0.5f);
                DrawTooltipScaledText(
                    dl,
                    ImVec2(badgeX, slotY),
                    ThemePalette::WarmParchment,
                    s_Cache.SlotSubtitle.c_str(),
                    0.90f);
            }
            else if (npcChar != nullptr)
            {
                if (npcChar->IsDead())
                {
                    const ImVec2 drawn = DrawOrnateBadge(
                        dl, ImVec2(badgeX, badgeY), "SLAIN", ThemePalette::CrimsonAccent, 0u, 6.0f, 2.0f);
                    badgeX += drawn.x + 5.0f;
                }
                else
                {
                    if (npcChar->IsPoisoned())
                    {
                        const ImVec2 drawn = DrawOrnateBadge(
                            dl, ImVec2(badgeX, badgeY), "POISONED", ThemePalette::EmeraldAccent, 0u, 6.0f, 2.0f);
                        badgeX += drawn.x + 5.0f;
                    }
                    if (npcChar->YellowHits())
                    {
                        DrawOrnateBadge(
                            dl, ImVec2(badgeX, badgeY), "MORTAL", ThemePalette::WarmAmberAccent, 0u, 6.0f, 2.0f);
                    }
                }
            }
        }

        // Advance ImGui layout cursor cleanly past the header banner.
        ImGui::Dummy(ImVec2(innerW, headerInnerH));
        const float headerBannerBottomY = ImGui::GetCursorScreenPos().y + 5.0f;

        // Optional promoted UO status tag pills (Blessed, Insured, Exceptional, Cursed, etc.)
        GridInventoryHoverInfo gridHoverInfo;
        const bool hasGridHoverInfo =
            GridInventoryHud_GetHoveredInfo(gridHoverInfo) &&
            (gridHoverInfo.Serial == hoveredSerial);
        const bool hasGridStackSummary =
            hasGridHoverInfo &&
            (gridHoverInfo.IsAggregated ||
             (gridHoverInfo.NestDepth > 0u && !gridHoverInfo.ContainerPath.empty()));
        const bool hasNpcBody = (npcChar != nullptr);
        const bool hasBodyContent =
            !s_Cache.StatusPills.empty() || !s_Cache.BodyRows.empty() ||
            !s_Cache.FlavorText.empty() || s_Cache.HasComparison || hasNpcBody ||
            hasGridStackSummary;

        if (hasBodyContent)
        {
            ImGui::Dummy(ImVec2(innerW, 4.0f));
            OrnateSeparator(accentCol, 4.0f);
        }

        if (!s_Cache.StatusPills.empty() && dl != nullptr)
        {
            ImVec2 pillCursor = ImGui::GetCursorScreenPos();
            float curX = pillCursor.x;
            float curY = pillCursor.y;
            float rowH = 0.0f;
            for (size_t i = 0; i < s_Cache.StatusPills.size(); ++i)
            {
                const TooltipStatusPill &pill = s_Cache.StatusPills[i];
                const ImVec2 sz = CalcOrnateBadgeSize(pill.Label.c_str(), 6.5f, 2.0f);
                if (curX > pillCursor.x && (curX + sz.x) > (pillCursor.x + innerW + 1.0f))
                {
                    curX = pillCursor.x;
                    curY += rowH + 4.0f;
                    rowH = 0.0f;
                }
                DrawOrnateBadge(dl, ImVec2(curX, curY), pill.Label.c_str(), pill.AccentColor, 0u, 6.5f, 2.0f);
                curX += sz.x + 5.0f;
                rowH = std::max(rowH, sz.y);
            }
            const float totalPillH = (curY - pillCursor.y) + rowH + 3.0f;
            ImGui::Dummy(ImVec2(innerW, totalPillH));
        }

        // Structured OPL & 0x06 key/value stat rows
        if (!s_Cache.BodyRows.empty() && dl != nullptr)
        {
            const float rowScale = 0.96f;
            for (size_t i = 0; i < s_Cache.BodyRows.size(); ++i)
            {
                const TooltipStatRow &row = s_Cache.BodyRows[i];
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();

                if (row.IsKeyValue)
                {
                    const ImVec2 valSz = CalcTooltipScaledTextSize(row.Value.c_str(), rowScale);
                    const float maxKeyW = std::max(60.0f, innerW - valSz.x - 12.0f);
                    const ImVec2 keySz = CalcTooltipScaledTextSize(row.Key.c_str(), rowScale, maxKeyW);
                    const float rowH = std::max(keySz.y, valSz.y);

                    // Subtle alternating stone band behind rows for effortless scanning
                    if ((i & 1u) == 1u)
                    {
                        dl->AddRectFilled(
                            ImVec2(rowPos.x - 4.0f, rowPos.y - 1.0f),
                            ImVec2(rowPos.x + innerW + 4.0f, rowPos.y + rowH + 1.5f),
                            IM_COL32(255, 240, 210, 9),
                            2.0f);
                    }

                    DrawTooltipScaledText(
                        dl, rowPos, ThemePalette::WarmParchment, row.Key.c_str(), rowScale, maxKeyW);
                    DrawTooltipScaledText(
                        dl,
                        ImVec2(rowPos.x + innerW - valSz.x, rowPos.y),
                        row.ValueColor,
                        row.Value.c_str(),
                        rowScale);
                    ImGui::Dummy(ImVec2(innerW, rowH + 1.5f));
                }
                else if (row.IsHighlightTrait)
                {
                    const float textX = rowPos.x + 12.0f;
                    const float wrapW = std::max(60.0f, innerW - 12.0f);
                    const ImVec2 sz = CalcTooltipScaledTextSize(row.Key.c_str(), rowScale, wrapW);
                    const float cy = std::floor(rowPos.y + sz.y * 0.5f) + 0.5f;
                    const ImVec2 dTop(rowPos.x + 4.0f, cy - 3.0f);
                    const ImVec2 dRight(rowPos.x + 7.0f, cy);
                    const ImVec2 dBot(rowPos.x + 4.0f, cy + 3.0f);
                    const ImVec2 dLeft(rowPos.x + 1.0f, cy);
                    dl->AddQuadFilled(dTop, dRight, dBot, dLeft, row.ValueColor);
                    DrawTooltipScaledText(
                        dl, ImVec2(textX, rowPos.y), row.ValueColor, row.Key.c_str(), rowScale, wrapW);
                    ImGui::Dummy(ImVec2(innerW, sz.y + 1.5f));
                }
                else
                {
                    const ImVec2 sz = CalcTooltipScaledTextSize(row.Key.c_str(), rowScale, innerW);
                    DrawTooltipScaledText(dl, rowPos, row.ValueColor, row.Key.c_str(), rowScale, innerW);
                    ImGui::Dummy(ImVec2(innerW, sz.y + 1.5f));
                }
            }
        }

        // NPC live vitality bar or Sanctuary status readout so NPC tooltips feel sculpted & complete.
        if (npcChar != nullptr && dl != nullptr)
        {
            const bool isInvuln = (npcChar->Notoriety == 7);
            const bool hasHpInfo = (npcChar->MaxHits > 0u || npcChar->HitsPercent > 0u || npcChar->IsDead());

            if (isInvuln && !npcChar->IsDead())
            {
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                const char *leftTxt = "Protection";
                const char *rightTxt = "Sanctuary Ward";
                const ImVec2 rightSz = CalcTooltipScaledTextSize(rightTxt, 0.94f);
                DrawTooltipScaledText(dl, rowPos, ThemePalette::MutedAshText, leftTxt, 0.94f);
                DrawTooltipScaledText(
                    dl,
                    ImVec2(rowPos.x + innerW - rightSz.x, rowPos.y),
                    ThemePalette::FiligreeGold,
                    rightTxt,
                    0.94f);
                ImGui::Dummy(ImVec2(innerW, rightSz.y + 2.0f));
            }
            else if (hasHpInfo)
            {
                float hpFrac = 0.0f;
                char hpBuf[32] = {};
                if (npcChar->IsDead())
                {
                    std::snprintf(hpBuf, sizeof(hpBuf), "Slain");
                }
                else if (npcChar->MaxHits > 0u)
                {
                    hpFrac = ClampFraction(
                        static_cast<float>(npcChar->Hits) / static_cast<float>(npcChar->MaxHits));
                    std::snprintf(
                        hpBuf,
                        sizeof(hpBuf),
                        "%u / %u",
                        static_cast<unsigned>(npcChar->Hits),
                        static_cast<unsigned>(npcChar->MaxHits));
                }
                else
                {
                    hpFrac = ClampFraction(static_cast<float>(npcChar->HitsPercent) / 100.0f);
                    std::snprintf(hpBuf, sizeof(hpBuf), "%u%%", static_cast<unsigned>(npcChar->HitsPercent));
                }

                ImU32 hpBot = ThemePalette::HealthBottom;
                ImU32 hpTop = ThemePalette::HealthTop;
                if (npcChar->IsPoisoned())
                {
                    hpBot = ThemePalette::PoisonBottom;
                    hpTop = ThemePalette::PoisonTop;
                }
                else if (npcChar->YellowHits())
                {
                    hpBot = ThemePalette::MortalBottom;
                    hpTop = ThemePalette::MortalTop;
                }

                const ImVec2 barMin = ImGui::GetCursorScreenPos();
                const ImVec2 barMax(barMin.x + innerW, barMin.y + 15.0f);
                DrawOrnateBar(dl, barMin, barMax, hpFrac, hpBot, hpTop, accentCol, hpBuf, true, true);
                ImGui::Dummy(ImVec2(innerW, 17.0f));
            }
        }

        // Flavor text quote
        if (!s_Cache.FlavorText.empty() && dl != nullptr)
        {
            OrnateSeparator(ThemePalette::AgedBronzeDim, 4.0f);
            const std::string quoted = "\"" + s_Cache.FlavorText + "\"";
            const ImVec2 qPos = ImGui::GetCursorScreenPos();
            const ImVec2 qSz = CalcTooltipScaledTextSize(quoted.c_str(), 0.92f, innerW);
            DrawTooltipScaledText(dl, qPos, ThemePalette::MutedAshText, quoted.c_str(), 0.92f, innerW);
            ImGui::Dummy(ImVec2(innerW, qSz.y + 2.0f));
        }

        // Inline Diablo / BG3 stat-delta comparison against equipped slot(s).
        if (s_Cache.HasComparison && dl != nullptr)
        {
            OrnateSeparator(ThemePalette::BurnishedBrass, 4.0f);
            if (s_Cache.CompareResult.LoadingEquipped && s_Cache.CompareResult.Comparisons.empty())
            {
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                const char *loadTxt = "Inspecting equipped gear...";
                const ImVec2 sz = CalcTooltipScaledTextSize(loadTxt, 0.92f);
                DrawTooltipScaledText(dl, pos, ThemePalette::MutedAshText, loadTxt, 0.92f);
                ImGui::Dummy(ImVec2(innerW, sz.y + 2.0f));
            }
            else
            {
                for (size_t c = 0; c < s_Cache.CompareResult.Comparisons.size(); ++c)
                {
                    const EquipmentComparisonEntry &entry = s_Cache.CompareResult.Comparisons[c];
                    if (c > 0u)
                    {
                        ImGui::Dummy(ImVec2(innerW, 4.0f));
                    }

                    const std::string targetLabel = str_from(entry.TargetLabel);
                    const ImU32 vCol = VerdictColorHud(entry.Verdict);
                    char verdictBadge[48] = {};
                    if (entry.EquippedScore > 0.001 && std::fabs(entry.ScoreDeltaPct) >= 0.5)
                    {
                        std::snprintf(
                            verdictBadge,
                            sizeof(verdictBadge),
                            "%s %+.0f%%",
                            ItemTooltip_VerdictLabel(entry.Verdict),
                            entry.ScoreDeltaPct);
                    }
                    else
                    {
                        std::snprintf(verdictBadge, sizeof(verdictBadge), "%s", ItemTooltip_VerdictLabel(entry.Verdict));
                    }

                    const ImVec2 hdrPos = ImGui::GetCursorScreenPos();
                    const ImVec2 badgeDrawn = DrawOrnateBadge(dl, hdrPos, verdictBadge, vCol, 0u, 6.5f, 2.0f);
                    const std::string vsText = "vs " + targetLabel;
                    const ImVec2 vsSz = CalcTooltipScaledTextSize(vsText.c_str(), 0.90f);
                    DrawTooltipScaledText(
                        dl,
                        ImVec2(hdrPos.x + badgeDrawn.x + 7.0f, hdrPos.y + (badgeDrawn.y - vsSz.y) * 0.5f),
                        ThemePalette::MutedAshText,
                        vsText.c_str(),
                        0.90f);
                    ImGui::Dummy(ImVec2(innerW, badgeDrawn.y + 4.0f));

                    for (size_t d = 0; d < entry.Deltas.size(); ++d)
                    {
                        const EquipmentStatDelta &delta = entry.Deltas[d];
                        const std::string deltaStr = ItemTooltip_FormatStatDelta(delta);
                        const std::string labelStr = str_from(delta.Label);
                        ImU32 rowCol = ThemePalette::MutedAshText;
                        if (!delta.IsInformational)
                        {
                            rowCol = ItemTooltip_IsDeltaPositive(delta)
                                         ? ThemePalette::StatPositive
                                         : ThemePalette::StatNegative;
                        }

                        const ImVec2 dPos = ImGui::GetCursorScreenPos();
                        const ImVec2 valSz = CalcTooltipScaledTextSize(deltaStr.c_str(), 0.94f);
                        const float maxLblW = std::max(60.0f, innerW - valSz.x - 10.0f);
                        const ImVec2 lblSz = CalcTooltipScaledTextSize(labelStr.c_str(), 0.94f, maxLblW);
                        const float rH = std::max(lblSz.y, valSz.y);

                        DrawTooltipScaledText(
                            dl,
                            ImVec2(dPos.x + 4.0f, dPos.y),
                            ThemePalette::WarmParchment,
                            labelStr.c_str(),
                            0.94f,
                            maxLblW);
                        DrawTooltipScaledText(
                            dl,
                            ImVec2(dPos.x + innerW - valSz.x, dPos.y),
                            rowCol,
                            deltaStr.c_str(),
                            0.94f);
                        ImGui::Dummy(ImVec2(innerW, rH + 1.0f));
                    }
                }
            }
        }

        // Aggregated stack totals & sub-bag provenance when hovering a Grid Inventory slot.
        if (hasGridStackSummary && dl != nullptr)
        {
            if (!s_Cache.StatusPills.empty() || !s_Cache.BodyRows.empty() ||
                !s_Cache.FlavorText.empty() || s_Cache.HasComparison)
            {
                OrnateSeparator(ThemePalette::AgedBronzeDim, 4.0f);
            }

            if (gridHoverInfo.IsAggregated)
            {
                char totalValBuf[32] = {};
                std::snprintf(
                    totalValBuf,
                    sizeof(totalValBuf),
                    "%u",
                    static_cast<unsigned>(gridHoverInfo.TotalCount));
                const ImVec2 totPos = ImGui::GetCursorScreenPos();
                const ImVec2 valSz = CalcTooltipScaledTextSize(totalValBuf, 0.96f);
                DrawTooltipScaledText(
                    dl, totPos, ThemePalette::StatValueGold, "Total Across Bags", 0.96f);
                DrawTooltipScaledText(
                    dl,
                    ImVec2(totPos.x + innerW - valSz.x, totPos.y),
                    ThemePalette::BrightGold,
                    totalValBuf,
                    0.96f);
                ImGui::Dummy(ImVec2(innerW, valSz.y + 2.0f));

                const size_t maxRows = std::min<size_t>(gridHoverInfo.StackSources.size(), 6u);
                for (size_t s = 0; s < maxRows; ++s)
                {
                    const GridInventoryStackSource &src = gridHoverInfo.StackSources[s];
                    const char *bagLbl = src.ContainerPath.empty()
                                             ? "Current Bag"
                                             : src.ContainerPath.c_str();
                    char cntBuf[24] = {};
                    std::snprintf(cntBuf, sizeof(cntBuf), "%u", static_cast<unsigned>(src.Count));
                    const ImVec2 rPos = ImGui::GetCursorScreenPos();
                    const ImVec2 cSz = CalcTooltipScaledTextSize(cntBuf, 0.90f);
                    const float maxBagW = std::max(60.0f, innerW - cSz.x - 12.0f);
                    const ImVec2 bSz = CalcTooltipScaledTextSize(bagLbl, 0.90f, maxBagW);
                    const float rH = std::max(bSz.y, cSz.y);
                    DrawTooltipScaledText(
                        dl, ImVec2(rPos.x + 6.0f, rPos.y), ThemePalette::WarmAmberAccent, bagLbl, 0.90f, maxBagW);
                    DrawTooltipScaledText(
                        dl, ImVec2(rPos.x + innerW - cSz.x, rPos.y), ThemePalette::WarmParchment, cntBuf, 0.90f);
                    ImGui::Dummy(ImVec2(innerW, rH + 1.0f));
                }
                if (gridHoverInfo.StackSources.size() > maxRows)
                {
                    char moreBuf[40] = {};
                    std::snprintf(
                        moreBuf,
                        sizeof(moreBuf),
                        "+%u more stack%s",
                        static_cast<unsigned>(gridHoverInfo.StackSources.size() - maxRows),
                        (gridHoverInfo.StackSources.size() - maxRows) == 1u ? "" : "s");
                    const ImVec2 mPos = ImGui::GetCursorScreenPos();
                    const ImVec2 mSz = CalcTooltipScaledTextSize(moreBuf, 0.88f);
                    DrawTooltipScaledText(dl, ImVec2(mPos.x + 6.0f, mPos.y), ThemePalette::MutedAshText, moreBuf, 0.88f);
                    ImGui::Dummy(ImVec2(innerW, mSz.y + 1.0f));
                }
            }
            else if (gridHoverInfo.NestDepth > 0u && !gridHoverInfo.ContainerPath.empty())
            {
                const ImVec2 bPos = ImGui::GetCursorScreenPos();
                const ImVec2 valSz = CalcTooltipScaledTextSize(gridHoverInfo.ContainerPath.c_str(), 0.92f);
                const float maxKeyW = std::max(40.0f, innerW - valSz.x - 10.0f);
                const ImVec2 keySz = CalcTooltipScaledTextSize("Bag", 0.92f, maxKeyW);
                const float rH = std::max(keySz.y, valSz.y);
                DrawTooltipScaledText(dl, bPos, ThemePalette::MutedAshText, "Bag", 0.92f, maxKeyW);
                DrawTooltipScaledText(
                    dl,
                    ImVec2(bPos.x + innerW - std::min(valSz.x, innerW - 36.0f), bPos.y),
                    ThemePalette::WarmAmberAccent,
                    gridHoverInfo.ContainerPath.c_str(),
                    0.92f,
                    std::max(60.0f, innerW - 36.0f));
                ImGui::Dummy(ImVec2(innerW, rH + 1.0f));
            }
        }

        // Measure exact single-frame card bounds and paint layered SOTA stonework chrome on channel 0.
        const float finalBottomY = std::floor(ImGui::GetCursorScreenPos().y + kTooltipPadY - ImGui::GetStyle().ItemSpacing.y);
        const ImVec2 exactCardSize(
            targetCardW,
            std::max(headerBannerBottomY - cardPos.y + kTooltipPadY, finalBottomY - cardPos.y));
        const ImVec2 cardMax(cardPos.x + exactCardSize.x, cardPos.y + exactCardSize.y);
        s_Cache.LastCardSize = exactCardSize;

        if (dl != nullptr)
        {
            dl->PopClipRect();
            dl->ChannelsSetCurrent(0);
            dl->PushClipRect(
                ImVec2(cardPos.x - 18.0f, cardPos.y - 18.0f),
                ImVec2(cardMax.x + 18.0f, cardMax.y + 22.0f),
                false);

            // Base obsidian stonework body + atmospheric drop shadow
            DrawOrnatePanel(dl, cardPos, cardMax, accentCol, 5.0f, true, false, false);

            // Rich tinted header banner flush inside top of panel
            const float bannerBot = std::min(cardMax.y - 3.0f, headerBannerBottomY);
            DrawOrnateHeaderBanner(
                dl,
                ImVec2(cardPos.x + 2.0f, cardPos.y + 2.0f),
                ImVec2(cardMax.x - 2.0f, bannerBot),
                bannerTintCol);

            // Crisp metallic frame rim & corner filigree + centered diamond finials on top of banner edges
            const ImU32 frameCol = BlendColor(ThemePalette::BurnishedBrass, accentCol, 0.52f);
            const ImU32 filigreeCol = BlendColor(ThemePalette::FiligreeGold, accentCol, 0.35f);
            dl->AddRect(cardPos, cardMax, frameCol, 5.0f, 1.6f);
            DrawCornerFiligree(dl, cardPos, cardMax, filigreeCol, ThemePalette::WroughtIron, 11.0f, true);

            dl->PopClipRect();
            dl->ChannelsMerge();
        }
    }
    ImGui::End();

    ImGui::PopStyleVar(3);
}

#endif // !XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
