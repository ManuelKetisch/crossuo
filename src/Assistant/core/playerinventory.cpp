// SPDX-License-Identifier: AGPL-3.0-or-later

#include "playerinventory.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_set>

#if !defined(XUO_HEADLESS_UNIT_TEST)
#include "../../GameObjects/GameItem.h"
#include "../../GameObjects/GamePlayer.h"
#include "../../GameObjects/GameWorld.h"
#include "../../Managers/ObjectPropertiesManager.h"
#include "../../Network/ModernProtocol.h"
#include <common/str.h>
#include <xuocore/enumlist.h>
#endif

namespace xuoassist {

namespace {

uint64_t s_InventoryRevision = 1ULL;
bool s_InitialBackpackSync = false;

bool ContainsAsciiCaseInsensitive(const char *haystack, const char *needle)
{
    if (haystack == nullptr || needle == nullptr || needle[0] == '\0')
    {
        return false;
    }

    const size_t needleLen = std::strlen(needle);
    for (const char *p = haystack; *p != '\0'; ++p)
    {
        size_t i = 0u;
        while (i < needleLen && p[i] != '\0' &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
                   std::tolower(static_cast<unsigned char>(needle[i])))
        {
            ++i;
        }
        if (i == needleLen)
        {
            return true;
        }
    }
    return false;
}

#if !defined(XUO_HEADLESS_UNIT_TEST)

bool ContainsAsciiCaseInsensitiveW(const wstr_t &haystack, const char *needle)
{
    if (haystack.empty() || needle == nullptr || needle[0] == '\0')
    {
        return false;
    }

    const size_t needleLen = std::strlen(needle);
    if (haystack.size() < needleLen)
    {
        return false;
    }

    for (size_t start = 0u; start + needleLen <= haystack.size(); ++start)
    {
        size_t i = 0u;
        while (i < needleLen)
        {
            const wchar_t wc = haystack[start + i];
            if (wc < 0 || wc > 127)
            {
                break;
            }
            if (std::tolower(static_cast<unsigned char>(wc)) !=
                std::tolower(static_cast<unsigned char>(needle[i])))
            {
                break;
            }
            ++i;
        }
        if (i == needleLen)
        {
            return true;
        }
    }
    return false;
}

bool TraverseBackpackSubtree(
    const CGameItem *container,
    uint8_t depth,
    bool recurseProtected,
    std::unordered_set<uint32_t> &visitedContainers,
    const std::function<bool(const CGameItem *item, uint8_t depth)> &visitor)
{
    if (container == nullptr || depth >= kPlayerInventoryMaxDepth)
    {
        return true;
    }

    if (!visitedContainers.insert(container->Serial).second)
    {
        return true;
    }

    for (const CGameObject *node = static_cast<const CGameObject *>(container->m_Items);
         node != nullptr;
         node = static_cast<const CGameObject *>(node->m_Next))
    {
        if (node->NPC || node->IsCorpse() || node->Container != container->Serial)
        {
            continue;
        }

        const auto *item = static_cast<const CGameItem *>(node);
        if (item->Layer == OL_BANK || item->Dragged)
        {
            continue;
        }

        if (!visitor(item, depth))
        {
            return false;
        }

        if (!item->Empty() && (recurseProtected || !PlayerInventory_IsProtectedSubContainer(item)))
        {
            if (!TraverseBackpackSubtree(
                    item, static_cast<uint8_t>(depth + 1u), recurseProtected, visitedContainers, visitor))
            {
                return false;
            }
        }
    }

    return true;
}

#endif // !defined(XUO_HEADLESS_UNIT_TEST)

} // namespace

bool PlayerInventory_IsSerialInBackpackTree(
    uint32_t targetSerial,
    uint32_t playerSerial,
    uint32_t backpackSerial,
    PlayerInventoryLookupFn lookup,
    void *userData,
    uint8_t maxDepth)
{
    if (targetSerial == 0u ||
        targetSerial == kPlayerInventoryNoContainer ||
        playerSerial == 0u ||
        backpackSerial == 0u ||
        lookup == nullptr)
    {
        return false;
    }

    const uint8_t depthLimit = (maxDepth == 0u || maxDepth > kPlayerInventoryMaxDepth)
        ? kPlayerInventoryMaxDepth
        : maxDepth;

    uint32_t visited[kPlayerInventoryMaxDepth];
    uint8_t visitedCount = 0u;
    uint32_t currentSerial = targetSerial;

    for (uint8_t depth = 0u; depth < depthLimit; ++depth)
    {
        for (uint8_t i = 0u; i < visitedCount; ++i)
        {
            if (visited[i] == currentSerial)
            {
                return false;
            }
        }
        visited[visitedCount++] = currentSerial;

        PlayerInventoryNodeView node;
        if (!lookup(currentSerial, userData, node))
        {
            return false;
        }

        if (node.IsNpc ||
            node.IsCorpse ||
            node.Graphic == kPlayerInventoryCorpseGraphic ||
            node.Graphic == kPlayerInventoryTradeBoxGraphic ||
            node.Layer == kPlayerInventoryLayerBank)
        {
            return false;
        }

        if (currentSerial == backpackSerial)
        {
            return node.ContainerSerial == playerSerial &&
                   node.Layer == kPlayerInventoryLayerBackpack;
        }

        if (node.ContainerSerial == 0u ||
            node.ContainerSerial == kPlayerInventoryNoContainer ||
            node.ContainerSerial == playerSerial)
        {
            return false;
        }

        currentSerial = node.ContainerSerial;
    }

    return false;
}

bool PlayerInventory_IsProtectedSubContainerGraphic(uint16_t graphic)
{
    switch (graphic)
    {
        // Spellbooks (Magery, Necromancy, Chivalry, Bushido, Ninjitsu,
        // Spellweaving, Mysticism, Mastery/Bard, Book of Arms)
        case 0x0E3Bu:
        case 0x0EFAu:
        case 0x2252u:
        case 0x2253u:
        case 0x2254u:
        case 0x225Au:
        case 0x225Bu:
        case 0x238Cu:
        case 0x23A0u:
        case 0x2D50u:
        case 0x2D9Du:
        // Runebooks, runic atlases, bulk order books, recipe/powerscroll books, tomes
        case 0x2259u:
        case 0x22C5u:
        case 0x9981u:
        case 0x9982u:
        case 0x9A95u:
        case 0x9AA7u:
        case 0x9C16u:
        case 0x9C17u:
        case 0xA266u:
        case 0xA267u:
        case 0xA5CEu:
        case 0xA5CFu:
        case 0xA5D0u:
        case 0xA5D1u:
        case 0xA92Fu:
        case 0xA930u:
        // Key rings (including shard resource key rings)
        case 0x1011u:
        case 0x1769u:
        case 0x176Au:
        case 0x176Bu:
        case 0xA0C1u:
        case 0xA0C2u:
        case 0xA0C3u:
        case 0xA0C4u:
        // Potion kegs, game boards, trade chests, bulletin boards, corpses
        case 0x0E1Cu:
        case 0x0FA6u:
        case 0x1940u:
        case 0x1E5Eu:
        case 0x1E5Fu:
        case 0x2006u:
        case 0x3D65u:
        case 0x3D66u:
        case 0x3D67u:
        case 0x3D68u:
        case 0x3D69u:
        case 0x3D6Au:
        case 0x3D6Bu:
            return true;
        default:
            return false;
    }
}

bool PlayerInventory_IsPouchGraphic(uint16_t graphic)
{
    return graphic == kPlayerInventoryPouchGraphic;
}

bool PlayerInventory_IsTrappedContainerText(const char *name, const char *oplText)
{
    return ContainsAsciiCaseInsensitive(name, "trapped") ||
           ContainsAsciiCaseInsensitive(oplText, "trapped");
}

PlayerInventoryReconcilePlan PlayerInventory_PlanContainerReconcile(
    uint32_t containerSerial,
    const std::vector<uint32_t> &existingDirectChildSerials,
    const std::vector<PlayerInventoryContainerEntry> &incomingEntries)
{
    PlayerInventoryReconcilePlan plan;
    if (containerSerial == 0u || containerSerial == kPlayerInventoryNoContainer)
    {
        return plan;
    }

    std::unordered_set<uint32_t> existingSet;
    existingSet.reserve(existingDirectChildSerials.size());
    for (uint32_t serial : existingDirectChildSerials)
    {
        if (serial != 0u && serial != containerSerial)
        {
            existingSet.insert(serial);
        }
    }

    std::unordered_set<uint32_t> incomingSet;
    incomingSet.reserve(incomingEntries.size());
    plan.UpsertEntries.reserve(incomingEntries.size());

    for (const PlayerInventoryContainerEntry &entry : incomingEntries)
    {
        if (entry.Serial == 0u ||
            entry.Serial == containerSerial ||
            entry.ContainerSerial != containerSerial)
        {
            continue;
        }

        if (!incomingSet.insert(entry.Serial).second)
        {
            // Keep the latest snapshot entry if a shard repeats a serial within one 0x3C frame.
            for (PlayerInventoryContainerEntry &prev : plan.UpsertEntries)
            {
                if (prev.Serial == entry.Serial)
                {
                    prev = entry;
                    break;
                }
            }
            continue;
        }

        plan.UpsertEntries.push_back(entry);
        if (existingSet.count(entry.Serial) != 0u)
        {
            plan.PreservedSerials.push_back(entry.Serial);
        }
    }

    for (uint32_t existingSerial : existingDirectChildSerials)
    {
        if (existingSerial != 0u &&
            existingSerial != containerSerial &&
            incomingSet.count(existingSerial) == 0u)
        {
            plan.RemovedSerials.push_back(existingSerial);
        }
    }

    return plan;
}

bool PlayerInventory_ShouldPreserveOnGumpClose(
    bool isOwnedPlayerContainer,
    bool isCorpse)
{
    return isOwnedPlayerContainer && !isCorpse;
}

uint64_t PlayerInventory_GetRevision()
{
    return s_InventoryRevision;
}

uint64_t PlayerInventory_MarkDirty()
{
    ++s_InventoryRevision;
    if (s_InventoryRevision == 0ULL)
    {
        s_InventoryRevision = 1ULL;
    }
    return s_InventoryRevision;
}

bool PlayerInventory_HasInitialBackpackSync()
{
    return s_InitialBackpackSync;
}

void PlayerInventory_MarkInitialBackpackSync()
{
    s_InitialBackpackSync = true;
}

void PlayerInventory_ResetSession()
{
    s_InitialBackpackSync = false;
    PlayerInventory_MarkDirty();
}

#if !defined(XUO_HEADLESS_UNIT_TEST)

CGameItem *PlayerInventory_GetBackpack()
{
    if (g_World == nullptr || g_Player == nullptr)
    {
        return nullptr;
    }
    return g_Player->FindLayer(OL_BACKPACK);
}

bool PlayerInventory_IsOwnedContainer(const CGameItem *obj)
{
    if (g_World == nullptr || g_Player == nullptr || obj == nullptr)
    {
        return false;
    }
    return g_World->IsPlayerOwnedContainer(obj);
}

bool PlayerInventory_IsOwnedContainerSerial(uint32_t serial)
{
    if (g_World == nullptr || g_Player == nullptr || serial == 0u || serial == 0xFFFFFFFFu)
    {
        return false;
    }
    const CGameItem *item = g_World->FindWorldItem(serial);
    return item != nullptr && g_World->IsPlayerOwnedContainer(item);
}

bool PlayerInventory_IsOwnedItem(const CGameItem *item)
{
    if (g_World == nullptr || g_Player == nullptr || item == nullptr)
    {
        return false;
    }
    return g_World->IsPlayerOwnedItem(item);
}

bool PlayerInventory_IsProtectedSubContainer(const CGameItem *item)
{
    if (item == nullptr)
    {
        return true;
    }

    if (item->IsCorpse() || item->Layer == OL_BANK)
    {
        return true;
    }

    if (PlayerInventory_IsProtectedSubContainerGraphic(item->Graphic))
    {
        return true;
    }

    const astr_t name = const_cast<CGameItem *>(item)->GetName();
    if (!name.empty() && ContainsAsciiCaseInsensitive(name.c_str(), "trapped"))
    {
        return true;
    }

    const CObjectProperty *prop = g_ObjectPropertiesManager.Find(item->Serial);
    if (prop != nullptr &&
        (ContainsAsciiCaseInsensitiveW(prop->Name, "trapped") ||
         ContainsAsciiCaseInsensitiveW(prop->Data, "trapped")))
    {
        return true;
    }

    return false;
}

bool PlayerInventory_IsContainerSynced(const CGameItem *container)
{
    if (container == nullptr || container->IsCorpse() || container->Layer == OL_BANK)
    {
        return false;
    }

    if (container->ContentsSynced || !container->Empty())
    {
        return true;
    }

    // On servers with Cap_SilentInventorySync, once OL_BACKPACK has completed its
    // initial silent sync, an empty non-protected owned sub-bag has already been
    // synced (UO's empty 0x3C carries no container serial).
    if (PlayerInventory_HasSilentSync() &&
        PlayerInventory_HasInitialBackpackSync() &&
        PlayerInventory_IsOwnedContainer(container) &&
        !PlayerInventory_IsProtectedSubContainer(container))
    {
        return true;
    }

    return container->Opened;
}

bool PlayerInventory_HasSilentSync()
{
    return ModernProtocol::HasCap(ModernProtocol::Cap_SilentInventorySync);
}

bool PlayerInventory_RequestSilentSync(uint32_t containerSerial)
{
    if (!PlayerInventory_HasSilentSync())
    {
        return false;
    }
    return ModernProtocol::SendInventorySyncRequest(containerSerial);
}

void PlayerInventory_ForEachItem(
    const std::function<bool(const CGameItem *item, uint8_t depth)> &visitor,
    bool recurseProtected)
{
    if (!visitor)
    {
        return;
    }

    const CGameItem *backpack = PlayerInventory_GetBackpack();
    if (backpack == nullptr)
    {
        return;
    }

    std::unordered_set<uint32_t> visitedContainers;
    TraverseBackpackSubtree(backpack, 0u, recurseProtected, visitedContainers, visitor);
}

CGameItem *PlayerInventory_FindItem(
    uint16_t graphic,
    uint16_t color,
    bool recurseProtected)
{
    CGameItem *found = nullptr;
    uint16_t bestColor = 0xFFFFu;

    PlayerInventory_ForEachItem(
        [&](const CGameItem *item, uint8_t) -> bool {
            if (item->Graphic != graphic)
            {
                return true;
            }
            if (color == 0xFFFFu)
            {
                if (found == nullptr || item->Color < bestColor)
                {
                    found = const_cast<CGameItem *>(item);
                    bestColor = item->Color;
                }
            }
            else if (item->Color == color || static_cast<uint16_t>(item->Color & 0x3FFFu) == color)
            {
                found = const_cast<CGameItem *>(item);
                return false;
            }
            return true;
        },
        recurseProtected);

    return found;
}

CGameItem *PlayerInventory_FindBySerial(
    uint32_t serial,
    bool includeEquipped)
{
    if (g_World == nullptr || g_Player == nullptr || serial == 0u || serial == 0xFFFFFFFFu)
    {
        return nullptr;
    }

    CGameItem *item = g_World->FindWorldItem(serial);
    if (item == nullptr || item->IsCorpse() || item->Layer == OL_BANK)
    {
        return nullptr;
    }

    if (includeEquipped && item->Container == g_PlayerSerial &&
        item->Graphic != kPlayerInventoryTradeBoxGraphic)
    {
        return item;
    }

    if (g_World->IsPlayerOwnedContainer(item))
    {
        return item;
    }

    return nullptr;
}

#endif // !defined(XUO_HEADLESS_UNIT_TEST)

} // namespace xuoassist
