// SPDX-License-Identifier: AGPL-3.0-or-later

#include "GridInventoryHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "../core/itemcounters_rules.h"

#if !defined(XUO_HUD_UNIT_TEST)
#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "../core/assist.h"
#include "../core/playerinventory.h"
#include "../core/world.h"
#include "AssetViewer/AssetGrid.h"
#include "AssetViewer/AssetTextureCache.h"
#include "CrossUO.h"
#include "GameObjects/ObjectOnCursor.h"
#include "Globals.h"
#include "Managers/GumpManager.h"
#include "Managers/MouseManager.h"
#include "Managers/ObjectPropertiesManager.h"
#include "Target.h"
#endif

namespace xuoassist {
namespace hud {

// Tiledata flag constants matching RenderStaticObject.h / Globals.h
namespace {

constexpr uint64_t kFlagWeapon = 0x00000002ULL;
constexpr uint64_t kFlagGeneric = 0x00000800ULL;
constexpr uint64_t kFlagContainer = 0x00200000ULL;
constexpr uint64_t kFlagWearable = 0x00400000ULL;
constexpr uint64_t kFlagArmor = 0x08000000ULL;
constexpr uint8_t kLayerBackpack = 21;

float ClampFloat(float v, float lo, float hi)
{
    if (v < lo)
    {
        return lo;
    }
    if (v > hi)
    {
        return hi;
    }
    return v;
}

bool ContainsSubstring(const char *haystack, const char *needle)
{
    if (haystack == nullptr || needle == nullptr || needle[0] == '\0')
    {
        return false;
    }
    return std::strstr(haystack, needle) != nullptr;
}

void CollectEntriesRecursive(
    uint32_t containerSerial,
    uint8_t depth,
    const std::string &pathPrefix,
    bool includeSubBags,
    GridInventoryChildProviderFn childProvider,
    void *userData,
    std::unordered_set<uint32_t> &visitedContainers,
    std::unordered_set<uint32_t> &visitedItems,
    std::vector<GridInventoryEntry> &outEntries,
    GridInventoryCollectStats &stats)
{
    if (containerSerial == 0u || depth >= kGridInventoryMaxNestDepth)
    {
        return;
    }

    std::vector<GridInventoryRawItem> children;
    childProvider(containerSerial, userData, children);

    for (size_t i = 0; i < children.size(); ++i)
    {
        const GridInventoryRawItem &raw = children[i];
        if (raw.Serial == 0u)
        {
            continue;
        }

        if (visitedContainers.count(raw.Serial) != 0u)
        {
            ++stats.CyclesSkipped;
            continue;
        }
        if (!visitedItems.insert(raw.Serial).second)
        {
            ++stats.CyclesSkipped;
            continue;
        }

        const bool nonBagGraphic =
            raw.IsNonBagContainer || ItemCounters_IsNonBagContainerGraphic(raw.Graphic);
        const bool isBag =
            !nonBagGraphic &&
            (GridInventory_IsBagContainer(raw.Graphic, raw.TileFlags) || raw.DirectChildCount > 0u);

        GridInventoryEntry entry;
        entry.Serial = raw.Serial;
        entry.ParentSerial = (raw.ParentSerial != 0u) ? raw.ParentSerial : containerSerial;
        entry.Graphic = raw.Graphic;
        entry.Hue = GridInventory_MaskHue(raw.RawColor);
        entry.Count = (raw.Count > 0u) ? raw.Count : 1u;
        entry.MaxSingleStackCount = entry.Count;
        entry.Weight = raw.Weight;
        entry.Layer = raw.Layer;
        entry.NestDepth = depth;
        entry.TileFlags = raw.TileFlags;
        entry.DrawGraphic = GridInventory_ResolveStackDrawGraphic(
            entry.Graphic, entry.Count, entry.TileFlags, entry.DoubleDraw);
        const bool isLoaded = raw.ContentsSynced || raw.Opened || raw.DirectChildCount > 0u;
        entry.IsContainer = isBag;
        entry.IsStackable = !isBag && GridInventory_IsStackable(entry.Graphic, entry.TileFlags, entry.Count);
        entry.PartialHue = GridInventory_ResolvePartialHue(raw.RawColor, raw.TilePartialHue);
        entry.ContainerOpened = isBag && isLoaded;
        entry.ChildCount = isBag ? raw.DirectChildCount : 0u;
        entry.Name = raw.Name;
        entry.SortName = GridInventory_NormalizeSortName(entry.Name);
        entry.ContainerPath = pathPrefix;

        if (entry.IsStackable)
        {
            GridInventoryStackSource src;
            src.Serial = entry.Serial;
            src.ParentSerial = entry.ParentSerial;
            src.Count = entry.Count;
            src.NestDepth = entry.NestDepth;
            src.ContainerPath = entry.ContainerPath;
            entry.StackSources.push_back(std::move(src));
        }

        const std::string nameLower = GridInventory_ToLowerAscii(entry.Name);
        const std::string oplLower = GridInventory_ToLowerAscii(raw.OplText);
        entry.Category = GridInventory_ClassifyItem(
            entry.Graphic, entry.TileFlags, entry.Layer, nameLower.c_str(), oplLower.c_str());

        if (!oplLower.empty())
        {
            entry.SearchText = nameLower + " " + oplLower;
        }
        else
        {
            entry.SearchText = nameLower;
        }

        outEntries.push_back(entry);
        ++stats.TotalItems;
        if (depth == 0u)
        {
            ++stats.DirectItems;
        }
        else
        {
            ++stats.NestedItems;
        }

        if (isBag)
        {
            if (isLoaded)
            {
                ++stats.LoadedSubBags;
            }
            else if (!GridInventory_IsTrappedContainerText(nameLower.c_str(), oplLower.c_str()))
            {
                ++stats.UnopenedSubBags;
                stats.UnopenedSubBagSerials.push_back(raw.Serial);
            }

            if (includeSubBags && raw.DirectChildCount > 0u)
            {
                if (static_cast<uint32_t>(depth) + 1u >= static_cast<uint32_t>(kGridInventoryMaxNestDepth))
                {
                    ++stats.MaxDepthTruncated;
                }
                else
                {
                    visitedContainers.insert(raw.Serial);
                    const std::string bagLabel = !entry.Name.empty() ? entry.Name : std::string("Bag");
                    const std::string childPath =
                        pathPrefix.empty() ? bagLabel : (pathPrefix + " > " + bagLabel);
                    CollectEntriesRecursive(
                        raw.Serial,
                        static_cast<uint8_t>(depth + 1u),
                        childPath,
                        includeSubBags,
                        childProvider,
                        userData,
                        visitedContainers,
                        visitedItems,
                        outEntries,
                        stats);
                }
            }
        }
    }
}

} // namespace

const char *GridInventory_CategoryLabel(ItemCategory category)
{
    switch (category)
    {
        case ItemCategory::All:
            return "All";
        case ItemCategory::Gear:
            return "Gear";
        case ItemCategory::Reagents:
            return "Reagents";
        case ItemCategory::Potions:
            return "Potions";
        case ItemCategory::Scrolls:
            return "Scrolls";
        case ItemCategory::Quest:
            return "Quest";
        case ItemCategory::Misc:
            return "Misc";
        default:
            return "All";
    }
}

const char *GridInventory_SortModeLabel(GridSortMode mode)
{
    switch (mode)
    {
        case GridSortMode::Name:
            return "Name";
        case GridSortMode::Category:
            return "Category";
        case GridSortMode::Weight:
            return "Weight";
        case GridSortMode::Hue:
            return "Hue";
        default:
            return "Name";
    }
}

std::string GridInventory_ToLowerAscii(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

bool GridInventory_IsGoldGraphic(uint16_t graphic)
{
    return graphic == 0x0EED || graphic == 0x0EEE || graphic == 0x0EEF;
}

bool GridInventory_IsReagentGraphic(uint16_t graphic)
{
    switch (graphic)
    {
        // Standard Magery reagents
        case 0x0F7A: // Black Pearl
        case 0x0F7B: // Blood Moss
        case 0x0F84: // Garlic
        case 0x0F85: // Ginseng
        case 0x0F86: // Mandrake Root
        case 0x0F88: // Nightshade
        case 0x0F8C: // Sulfurous Ash
        case 0x0F8D: // Spider's Silk
        // Necromancy reagents
        case 0x0F78: // Batwing
        case 0x0F7D: // Daemon Blood
        case 0x0F8A: // Pig Iron
        case 0x0F8E: // Nox Crystal
        case 0x0F8F: // Grave Dust
        // Mysticism & Pagan reagents
        case 0x0F77: // Black Pearl (alt)
        case 0x0F79: // Blackmoor
        case 0x0F7C: // Bloodspawn
        case 0x0F7E: // Bone
        case 0x0F7F: // Brimstone
        case 0x0F80: // Daemon Bone
        case 0x0F81: // Fertile Dirt
        case 0x0F82: // Dragon's Blood
        case 0x0F83: // Executioner's Cap
        case 0x0F87: // Eye of Newt
        case 0x0F89: // Obsidian
        case 0x0F8B: // Pumice
        case 0x0F90: // Dead Wood
        case 0x0F91: // Wyrm's Heart
            return true;
        default:
            return false;
    }
}

bool GridInventory_IsPotionGraphic(uint16_t graphic)
{
    if (graphic >= 0x0F06 && graphic <= 0x0F0E)
    {
        return true;
    }
    if (graphic == 0x1940 || (graphic >= 0x2790 && graphic <= 0x2793))
    {
        return true;
    }
    return false;
}

bool GridInventory_IsScrollGraphic(uint16_t graphic)
{
    if (graphic == 0x0EF3 || graphic == 0x0E34 || graphic == 0x14F0)
    {
        return true;
    }
    if ((graphic >= 0x1F2D && graphic <= 0x1F6C) ||
        (graphic >= 0x2260 && graphic <= 0x227C) ||
        (graphic >= 0x2D51 && graphic <= 0x2D60) ||
        (graphic >= 0x2D9E && graphic <= 0x2DAD))
    {
        return true;
    }
    return false;
}

bool GridInventory_IsBagContainer(uint16_t graphic, uint64_t tileFlags)
{
    if ((tileFlags & kFlagContainer) == 0ULL)
    {
        return false;
    }
    return !ItemCounters_IsNonBagContainerGraphic(graphic);
}

bool GridInventory_IsTrappedContainerText(const char *nameLower, const char *oplLower)
{
    return ContainsSubstring(nameLower, "trapped") || ContainsSubstring(oplLower, "trapped");
}

uint16_t GridInventory_CanonicalStackGraphic(uint16_t graphic)
{
    if (graphic == 0x0EEEu || graphic == 0x0EEFu)
    {
        return 0x0EEDu;
    }
    if (graphic == 0x0EF1u || graphic == 0x0EF2u)
    {
        return 0x0EF0u;
    }
    return graphic;
}

bool GridInventory_IsStackable(uint16_t graphic, uint64_t tileFlags, uint32_t count)
{
    return ((tileFlags & kFlagGeneric) != 0ULL) || GridInventory_IsGoldGraphic(graphic) || count > 1u;
}

bool GridInventory_IsBookDropTarget(uint16_t graphic)
{
    switch (graphic)
    {
        case 0x0E3Bu:
        case 0x0EFAu:
        case 0x2252u:
        case 0x2253u:
        case 0x2254u:
        case 0x2259u:
        case 0x225Au:
        case 0x225Bu:
        case 0x22C5u:
        case 0x238Cu:
        case 0x23A0u:
        case 0x2D50u:
        case 0x2D9Du:
            return true;
        default:
            return false;
    }
}

std::string GridInventory_NormalizeSortName(const std::string &name)
{
    // Trim & collapse internal whitespace while lowercasing ASCII.
    std::string lower;
    lower.reserve(name.size());
    bool prevSpace = true;
    for (size_t i = 0; i < name.size(); ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        if (std::isspace(ch))
        {
            if (!prevSpace)
            {
                lower.push_back(' ');
                prevSpace = true;
            }
        }
        else
        {
            lower.push_back(static_cast<char>(std::tolower(ch)));
            prevSpace = false;
        }
    }
    if (!lower.empty() && lower.back() == ' ')
    {
        lower.pop_back();
    }

    // Strip leading UO OPL stack count prefix (e.g. "8028 gold coins", "20,000 silver coins").
    size_t pos = 0u;
    if (pos < lower.size() && std::isdigit(static_cast<unsigned char>(lower[pos])))
    {
        size_t scan = pos;
        while (scan < lower.size() &&
               (std::isdigit(static_cast<unsigned char>(lower[scan])) ||
                lower[scan] == ',' || lower[scan] == '.'))
        {
            ++scan;
        }
        if (scan < lower.size() && lower[scan] == ' ')
        {
            size_t rest = scan + 1u;
            bool hasAlpha = false;
            for (size_t k = rest; k < lower.size(); ++k)
            {
                if (std::isalpha(static_cast<unsigned char>(lower[k])))
                {
                    hasAlpha = true;
                    break;
                }
            }
            if (hasAlpha)
            {
                pos = rest;
            }
        }
    }

    // Strip leading indefinite article ("a " / "an ") so "a black pearl" sorts & stacks cleanly.
    if (pos + 2u < lower.size() && lower[pos] == 'a' && lower[pos + 1u] == ' ')
    {
        pos += 2u;
    }
    else if (pos + 3u < lower.size() && lower[pos] == 'a' && lower[pos + 1u] == 'n' &&
             lower[pos + 2u] == ' ')
    {
        pos += 3u;
    }

    return lower.substr(pos);
}

std::string GridInventory_NormalizeStackName(const std::string &name)
{
    std::string base = GridInventory_NormalizeSortName(name);
    if (base.size() <= 3u)
    {
        return base;
    }

    // Normalize simple English plural suffixes on the trailing word so "1 Gold Coin" /
    // tiledata "gold coin" and "8028 Gold Coins" share one canonical stack identity,
    // while distinct names like "Lesser Poison Potion" vs "Greater Poison Potion" stay separate.
    const size_t lastSpace = base.rfind(' ');
    const size_t wordStart = (lastSpace == std::string::npos) ? 0u : (lastSpace + 1u);
    const size_t wordLen = base.size() - wordStart;
    if (wordLen <= 3u)
    {
        return base;
    }

    auto endsWith = [&base](const char *suffix) -> bool {
        const size_t slen = std::strlen(suffix);
        return base.size() >= slen && base.compare(base.size() - slen, slen, suffix) == 0;
    };

    if (wordLen > 4u && endsWith("ies"))
    {
        base.resize(base.size() - 3u);
        base.push_back('y');
    }
    else if (wordLen > 4u &&
             (endsWith("ches") || endsWith("shes") || endsWith("xes") ||
              endsWith("zes") || endsWith("sses")))
    {
        base.resize(base.size() - 2u);
    }
    else if (base.back() == 's')
    {
        const char prev = base[base.size() - 2u];
        if (prev != 's' && prev != 'u' && prev != 'i')
        {
            base.pop_back();
        }
    }

    return base;
}

ItemCategory GridInventory_ClassifyItem(
    uint16_t graphic,
    uint64_t tileFlags,
    uint8_t layer,
    const char *nameLower,
    const char *oplLower)
{
    if (ContainsSubstring(oplLower, "quest item") || ContainsSubstring(nameLower, "quest"))
    {
        return ItemCategory::Quest;
    }
    if (GridInventory_IsReagentGraphic(graphic))
    {
        return ItemCategory::Reagents;
    }
    if (GridInventory_IsPotionGraphic(graphic))
    {
        return ItemCategory::Potions;
    }
    if (GridInventory_IsScrollGraphic(graphic))
    {
        return ItemCategory::Scrolls;
    }
    if ((tileFlags & (kFlagWearable | kFlagWeapon | kFlagArmor)) != 0ULL ||
        (layer >= 1u && layer <= 24u && layer != kLayerBackpack))
    {
        return ItemCategory::Gear;
    }
    return ItemCategory::Misc;
}

void GridInventory_CollectEntries(
    uint32_t rootContainerSerial,
    bool includeSubBags,
    GridInventoryChildProviderFn childProvider,
    void *userData,
    std::vector<GridInventoryEntry> &outEntries,
    GridInventoryCollectStats *outStats)
{
    outEntries.clear();
    GridInventoryCollectStats localStats;
    if (rootContainerSerial == 0u || childProvider == nullptr)
    {
        if (outStats != nullptr)
        {
            *outStats = localStats;
        }
        return;
    }

    std::unordered_set<uint32_t> visitedContainers;
    std::unordered_set<uint32_t> visitedItems;
    visitedContainers.insert(rootContainerSerial);

    CollectEntriesRecursive(
        rootContainerSerial,
        0u,
        std::string(),
        includeSubBags,
        childProvider,
        userData,
        visitedContainers,
        visitedItems,
        outEntries,
        localStats);

    if (outStats != nullptr)
    {
        *outStats = std::move(localStats);
    }
}

void GridInventory_AggregateStackables(std::vector<GridInventoryEntry> &entries)
{
    if (entries.size() <= 1u)
    {
        return;
    }

    struct StackGroupKey
    {
        uint16_t Graphic = 0u;
        uint16_t Hue = 0u;
        uint8_t Category = 0u;
        std::string StackName;

        bool operator==(const StackGroupKey &other) const
        {
            return Graphic == other.Graphic &&
                   Hue == other.Hue &&
                   Category == other.Category &&
                   StackName == other.StackName;
        }
    };

    struct StackGroupKeyHash
    {
        size_t operator()(const StackGroupKey &k) const
        {
            size_t h = static_cast<size_t>(k.Graphic);
            h = (h * 1315423911u) ^ static_cast<size_t>(k.Hue);
            h = (h * 1315423911u) ^ static_cast<size_t>(k.Category);
            h ^= std::hash<std::string>{}(k.StackName) + 0x9E3779B9u + (h << 6) + (h >> 2);
            return h;
        }
    };

    std::vector<GridInventoryEntry> merged;
    merged.reserve(entries.size());
    std::unordered_map<StackGroupKey, size_t, StackGroupKeyHash> groupToMergedIdx;
    groupToMergedIdx.reserve(entries.size());

    for (size_t i = 0; i < entries.size(); ++i)
    {
        GridInventoryEntry &item = entries[i];
        const bool isStackable =
            !item.IsContainer &&
            (item.IsStackable || GridInventory_IsStackable(item.Graphic, item.TileFlags, item.Count));
        if (!isStackable)
        {
            merged.push_back(std::move(item));
            continue;
        }

        item.IsStackable = true;
        if (item.StackSources.empty())
        {
            GridInventoryStackSource src;
            src.Serial = item.Serial;
            src.ParentSerial = item.ParentSerial;
            src.Count = item.Count;
            src.NestDepth = item.NestDepth;
            src.ContainerPath = item.ContainerPath;
            item.StackSources.push_back(std::move(src));
        }

        StackGroupKey key;
        key.Graphic = GridInventory_CanonicalStackGraphic(item.Graphic);
        key.Hue = item.Hue;
        key.Category = static_cast<uint8_t>(item.Category);
        key.StackName = GridInventory_NormalizeStackName(item.Name);

        auto it = groupToMergedIdx.find(key);
        if (it == groupToMergedIdx.end())
        {
            const size_t newIdx = merged.size();
            groupToMergedIdx.emplace(std::move(key), newIdx);
            merged.push_back(std::move(item));
        }
        else
        {
            GridInventoryEntry &dst = merged[it->second];

            // Saturating total count & weight accumulation.
            const uint64_t totalCount =
                static_cast<uint64_t>(dst.Count) + static_cast<uint64_t>(item.Count);
            dst.Count = (totalCount > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(totalCount);

            const uint32_t totalWeight =
                static_cast<uint32_t>(dst.Weight) + static_cast<uint32_t>(item.Weight);
            dst.Weight = (totalWeight > 0xFFFFu) ? 0xFFFFu : static_cast<uint16_t>(totalWeight);

            dst.TileFlags |= item.TileFlags;
            dst.PartialHue = dst.PartialHue || item.PartialHue;

            // Merge search text cleanly so searching any constituent's text/OPL still matches.
            if (!item.SearchText.empty() &&
                dst.SearchText.find(item.SearchText) == std::string::npos)
            {
                if (!dst.SearchText.empty())
                {
                    dst.SearchText.push_back(' ');
                }
                dst.SearchText += item.SearchText;
            }

            // Append constituent stack sources.
            for (size_t s = 0; s < item.StackSources.size(); ++s)
            {
                dst.StackSources.push_back(std::move(item.StackSources[s]));
            }

            // Prefer the richer display name (e.g. non-empty, longer descriptive name) if dst had fallback.
            if (dst.Name.empty() && !item.Name.empty())
            {
                dst.Name = item.Name;
                dst.SortName = GridInventory_NormalizeSortName(dst.Name);
            }
        }
    }

    // Finalize merged entries: pick primary representative stack (largest Count, shallowest bag,
    // lowest Serial), recompute stack draw graphic & double-draw from total Count, and summarize bag provenance.
    for (size_t i = 0; i < merged.size(); ++i)
    {
        GridInventoryEntry &e = merged[i];
        if (e.SortName.empty() && !e.Name.empty())
        {
            e.SortName = GridInventory_NormalizeSortName(e.Name);
        }
        if (!e.IsStackable || e.StackSources.empty())
        {
            continue;
        }

        std::sort(
            e.StackSources.begin(),
            e.StackSources.end(),
            [](const GridInventoryStackSource &a, const GridInventoryStackSource &b) {
                if (a.Count != b.Count)
                {
                    return a.Count > b.Count;
                }
                if (a.NestDepth != b.NestDepth)
                {
                    return a.NestDepth < b.NestDepth;
                }
                return a.Serial < b.Serial;
            });

        const GridInventoryStackSource &primary = e.StackSources[0];
        e.Serial = primary.Serial;
        e.ParentSerial = primary.ParentSerial;
        e.MaxSingleStackCount = primary.Count;

        // Recompute draw graphic & double-draw from the aggregated total count.
        const uint16_t baseGraphic = GridInventory_CanonicalStackGraphic(e.Graphic);
        e.DrawGraphic = GridInventory_ResolveStackDrawGraphic(
            baseGraphic, e.Count, e.TileFlags, e.DoubleDraw);

        if (e.StackSources.size() == 1u)
        {
            e.NestDepth = primary.NestDepth;
            e.ContainerPath = primary.ContainerPath;
        }
        else
        {
            std::unordered_set<uint32_t> distinctParents;
            uint8_t minDepth = 255u;
            uint8_t maxDepth = 0u;
            for (size_t s = 0; s < e.StackSources.size(); ++s)
            {
                distinctParents.insert(e.StackSources[s].ParentSerial);
                if (e.StackSources[s].NestDepth < minDepth)
                {
                    minDepth = e.StackSources[s].NestDepth;
                }
                if (e.StackSources[s].NestDepth > maxDepth)
                {
                    maxDepth = e.StackSources[s].NestDepth;
                }
            }

            if (distinctParents.size() <= 1u)
            {
                e.NestDepth = primary.NestDepth;
                e.ContainerPath = primary.ContainerPath;
            }
            else
            {
                e.NestDepth = maxDepth;
                char bagSummary[48] = {};
                std::snprintf(
                    bagSummary,
                    sizeof(bagSummary),
                    "%u bags (%u stacks)",
                    static_cast<unsigned>(distinctParents.size()),
                    static_cast<unsigned>(e.StackSources.size()));
                e.ContainerPath = bagSummary;
            }
        }
    }

    entries = std::move(merged);
}

GridSlotPressAction GridInventory_EvaluateSlotPress(
    GridSlotPressState &state,
    uint32_t nowTicks,
    float mouseX,
    float mouseY,
    bool mouseDown,
    bool shiftHeld,
    uint32_t longPressDelayMs,
    float dragThresholdPx)
{
    if (!mouseDown)
    {
        state = GridSlotPressState();
        return GridSlotPressAction::None;
    }

    if (state.Serial == 0u || state.Triggered)
    {
        return GridSlotPressAction::None;
    }

    const uint32_t effectiveDelay = (longPressDelayMs < 150u) ? 150u : longPressDelayMs;
    const float effectiveDist = (dragThresholdPx < 1.0f) ? 1.0f : dragThresholdPx;
    const float dx = mouseX - state.StartMouseX;
    const float dy = mouseY - state.StartMouseY;
    const bool dragged = (dx * dx + dy * dy) >= (effectiveDist * effectiveDist);
    const bool longPressed = (nowTicks - state.StartTicks) >= effectiveDelay;

    if (!dragged && !longPressed)
    {
        return GridSlotPressAction::None;
    }

    state.Triggered = true;
    if (state.IsStackable && state.MaxSingleStackCount > 1u && !shiftHeld)
    {
        return GridSlotPressAction::OpenSplit;
    }
    return GridSlotPressAction::PickupWhole;
}

uint32_t GridInventory_ResolveDropTarget(
    const CursorDragState &cursor,
    const GridInventoryEntry &targetEntry,
    uint32_t activeContainerSerial)
{
    if (!cursor.Enabled || cursor.Serial == 0u)
    {
        return 0u;
    }

    if (targetEntry.IsContainer)
    {
        return targetEntry.Serial;
    }

    if (GridInventory_IsBookDropTarget(targetEntry.Graphic))
    {
        return targetEntry.Serial;
    }

    // Dropping a stackable item onto a matching stackable slot stacks directly onto
    // an eligible constituent stack (preferring one with room below UO's 60,000 stack cap).
    const uint16_t cursorGraphic = GridInventory_CanonicalStackGraphic(cursor.Graphic);
    const uint16_t targetGraphic = GridInventory_CanonicalStackGraphic(targetEntry.Graphic);
    const uint16_t cursorHue = GridInventory_MaskHue(cursor.Hue);
    if (targetEntry.IsStackable && cursorGraphic == targetGraphic && cursorHue == targetEntry.Hue)
    {
        constexpr uint32_t kUoMaxStackCount = 60000u;
        uint32_t fallbackSerial = 0u;
        for (size_t i = 0; i < targetEntry.StackSources.size(); ++i)
        {
            const GridInventoryStackSource &src = targetEntry.StackSources[i];
            if (src.Serial == 0u || src.Serial == cursor.Serial)
            {
                continue;
            }
            if (fallbackSerial == 0u)
            {
                fallbackSerial = src.Serial;
            }
            if (src.Count + static_cast<uint32_t>(cursor.Count) <= kUoMaxStackCount)
            {
                return src.Serial;
            }
        }
        if (fallbackSerial != 0u)
        {
            return fallbackSerial;
        }
        if (targetEntry.Serial != 0u && targetEntry.Serial != cursor.Serial)
        {
            return targetEntry.Serial;
        }
    }

    return activeContainerSerial;
}

std::vector<uint32_t> GridInventory_BuildBreadcrumb(
    uint32_t rootSerial,
    uint32_t targetSerial,
    GridInventoryParentProviderFn parentProvider,
    void *userData)
{
    std::vector<uint32_t> path;
    if (rootSerial == 0u)
    {
        return path;
    }
    if (targetSerial == 0u || targetSerial == rootSerial || parentProvider == nullptr)
    {
        path.push_back(rootSerial);
        return path;
    }

    std::vector<uint32_t> reversed;
    std::unordered_set<uint32_t> visited;
    uint32_t cur = targetSerial;
    bool reachedRoot = false;

    for (uint8_t step = 0u; step <= kGridInventoryMaxNestDepth && cur != 0u; ++step)
    {
        if (!visited.insert(cur).second)
        {
            break;
        }
        reversed.push_back(cur);
        if (cur == rootSerial)
        {
            reachedRoot = true;
            break;
        }
        cur = parentProvider(cur, userData);
    }

    if (!reachedRoot)
    {
        path.push_back(rootSerial);
        return path;
    }

    path.assign(reversed.rbegin(), reversed.rend());
    return path;
}

GridInventorySyncAction GridInventory_ResolveSyncAction(
    bool silentSyncAvailable,
    bool activeRootSynced,
    uint32_t unopenedSubBags)
{
    if (activeRootSynced && unopenedSubBags == 0u)
    {
        return GridInventorySyncAction::None;
    }
    return silentSyncAvailable
        ? GridInventorySyncAction::SilentResync
        : GridInventorySyncAction::LegacyDoubleClickScan;
}

bool GridInventory_ShouldLegacyDoubleClickScan(
    bool silentSyncAvailable,
    bool scanActive)
{
    return !silentSyncAvailable && scanActive;
}

uint32_t GridInventory_StepSubBagScan(
    GridInventorySubBagScanState &state,
    uint32_t rootSerial,
    const std::vector<uint32_t> &unopenedSubBagSerials,
    bool pendingStillUnopened,
    bool canSendAction,
    uint32_t nowTicks)
{
    if (!state.Active)
    {
        return 0u;
    }
    if (rootSerial == 0u || state.RootSerial != rootSerial)
    {
        state.Active = false;
        state.PendingSerial = 0u;
        return 0u;
    }

    if (state.PendingSerial != 0u)
    {
        if (!pendingStillUnopened)
        {
            state.PendingSerial = 0u;
        }
        else if ((nowTicks - state.PendingRequestedAt) < kGridInventoryScanTimeoutMs)
        {
            return 0u;
        }
        else
        {
            state.PendingSerial = 0u;
        }
    }

    if (!canSendAction)
    {
        return 0u;
    }
    if (state.HasSentAny && (nowTicks - state.LastRequestAt) < kGridInventoryScanIntervalMs)
    {
        return 0u;
    }
    if (state.AttemptedSerials.size() >= kGridInventoryScanMaxBags)
    {
        state.Active = false;
        return 0u;
    }

    for (size_t i = 0; i < unopenedSubBagSerials.size(); ++i)
    {
        const uint32_t candidate = unopenedSubBagSerials[i];
        if (candidate == 0u)
        {
            continue;
        }
        if (std::find(state.AttemptedSerials.begin(), state.AttemptedSerials.end(), candidate) !=
            state.AttemptedSerials.end())
        {
            continue;
        }
        state.PendingSerial = candidate;
        state.PendingRequestedAt = nowTicks;
        state.LastRequestAt = nowTicks;
        state.HasSentAny = true;
        state.AttemptedSerials.push_back(candidate);
        return candidate;
    }

    state.Active = false;
    return 0u;
}

bool GridInventory_MatchesFilter(
    const GridInventoryEntry &entry,
    const std::string &queryLower,
    ItemCategory categoryFilter)
{
    if (categoryFilter != ItemCategory::All && entry.Category != categoryFilter)
    {
        return false;
    }
    if (queryLower.empty())
    {
        return true;
    }
    if (!entry.SearchText.empty())
    {
        return entry.SearchText.find(queryLower) != std::string::npos;
    }
    const std::string fallback = GridInventory_ToLowerAscii(entry.Name);
    return fallback.find(queryLower) != std::string::npos;
}

void GridInventory_FilterAndSort(
    const std::vector<GridInventoryEntry> &items,
    const char *searchQuery,
    ItemCategory categoryFilter,
    GridSortMode sortMode,
    std::vector<size_t> &outIndices)
{
    outIndices.clear();
    outIndices.reserve(items.size());

    const std::string queryLower =
        (searchQuery != nullptr && searchQuery[0] != '\0')
            ? GridInventory_ToLowerAscii(std::string(searchQuery))
            : std::string();

    for (size_t i = 0; i < items.size(); ++i)
    {
        if (GridInventory_MatchesFilter(items[i], queryLower, categoryFilter))
        {
            outIndices.push_back(i);
        }
    }

    auto nameKey = [](const GridInventoryEntry &e) -> std::string {
        if (!e.SortName.empty())
        {
            return e.SortName;
        }
        if (!e.Name.empty())
        {
            return GridInventory_NormalizeSortName(e.Name);
        }
        return e.SearchText;
    };

    std::vector<std::string> sortKeys(items.size());
    for (size_t idx : outIndices)
    {
        sortKeys[idx] = nameKey(items[idx]);
    }

    std::sort(
        outIndices.begin(),
        outIndices.end(),
        [&items, &sortKeys, sortMode](size_t lhsIdx, size_t rhsIdx) {
            const GridInventoryEntry &a = items[lhsIdx];
            const GridInventoryEntry &b = items[rhsIdx];

            if (a.IsContainer != b.IsContainer)
            {
                return a.IsContainer && !b.IsContainer;
            }
            if (a.IsContainer && b.IsContainer && a.NestDepth != b.NestDepth)
            {
                return a.NestDepth < b.NestDepth;
            }

            switch (sortMode)
            {
                case GridSortMode::Category:
                    if (a.Category != b.Category)
                    {
                        return static_cast<uint8_t>(a.Category) < static_cast<uint8_t>(b.Category);
                    }
                    break;
                case GridSortMode::Weight:
                    if (a.Weight != b.Weight)
                    {
                        return a.Weight > b.Weight;
                    }
                    break;
                case GridSortMode::Hue:
                    if (a.Hue != b.Hue)
                    {
                        return a.Hue < b.Hue;
                    }
                    break;
                case GridSortMode::Name:
                default:
                    break;
            }

            const std::string &na = sortKeys[lhsIdx];
            const std::string &nb = sortKeys[rhsIdx];
            if (na != nb)
            {
                return na < nb;
            }
            return a.Serial < b.Serial;
        });
}

bool GridInventory_CanDropIntoContainer(
    const CursorDragState &cursor,
    uint32_t targetContainerSerial)
{
    if (!cursor.Enabled || cursor.Serial == 0u || targetContainerSerial == 0u)
    {
        return false;
    }
    return cursor.Serial != targetContainerSerial;
}

uint16_t GridInventory_MaskHue(uint16_t rawColor)
{
    return static_cast<uint16_t>(rawColor & 0x3FFFu);
}

bool GridInventory_ResolvePartialHue(uint16_t rawColor, bool tilePartialHue)
{
    return tilePartialHue || ((rawColor & 0x8000u) != 0u);
}

void GridInventory_FormatStackCount(uint32_t count, char *buf, size_t bufSize)
{
    if (buf == nullptr || bufSize == 0u)
    {
        return;
    }
    if (count >= 1000000u)
    {
        std::snprintf(buf, bufSize, "%.1fm", static_cast<double>(count) / 1000000.0);
    }
    else if (count >= 10000u)
    {
        std::snprintf(buf, bufSize, "%uk", static_cast<unsigned>(count / 1000u));
    }
    else
    {
        std::snprintf(buf, bufSize, "%u", static_cast<unsigned>(count));
    }
}

uint8_t GridInventory_HitTestResize(
    const GridInventoryRect &rect,
    float mouseX,
    float mouseY,
    float edgeThickness,
    float cornerSize,
    float outerSlack)
{
    if (rect.W <= 0.0f || rect.H <= 0.0f)
    {
        return GridResizeEdge_None;
    }

    const float slack = std::max(0.0f, outerSlack);
    const float edge = std::max(1.0f, edgeThickness);
    const float corner = std::max(edge, cornerSize);

    const float left = rect.X;
    const float right = rect.X + rect.W;
    const float top = rect.Y;
    const float bottom = rect.Y + rect.H;

    if (mouseX < left - slack || mouseX > right + slack ||
        mouseY < top - slack || mouseY > bottom + slack)
    {
        return GridResizeEdge_None;
    }

    const bool inLeftCorner = (mouseX <= left + corner);
    const bool inRightCorner = (mouseX >= right - corner);
    const bool inTopCorner = (mouseY <= top + corner);
    const bool inBottomCorner = (mouseY >= bottom - corner);

    if (inLeftCorner && inTopCorner)
    {
        return GridResizeEdge_TopLeft;
    }
    if (inRightCorner && inTopCorner)
    {
        return GridResizeEdge_TopRight;
    }
    if (inLeftCorner && inBottomCorner)
    {
        return GridResizeEdge_BottomLeft;
    }
    if (inRightCorner && inBottomCorner)
    {
        return GridResizeEdge_BottomRight;
    }

    if (mouseX <= left + edge)
    {
        return GridResizeEdge_Left;
    }
    if (mouseX >= right - edge)
    {
        return GridResizeEdge_Right;
    }
    if (mouseY <= top + edge)
    {
        return GridResizeEdge_Top;
    }
    if (mouseY >= bottom - edge)
    {
        return GridResizeEdge_Bottom;
    }

    return GridResizeEdge_None;
}

GridInventoryRect GridInventory_ClampWindowRect(
    const GridInventoryRect &rect,
    const GridResizeConstraints &constraints)
{
    const float margin = std::max(0.0f, constraints.ViewportMargin);
    const float vpLeft = constraints.ViewportX + margin;
    const float vpTop = constraints.ViewportY + margin;
    const float vpRight = constraints.ViewportX + constraints.ViewportW - margin;
    const float vpBottom = constraints.ViewportY + constraints.ViewportH - margin;

    const float availVpW = std::max(1.0f, vpRight - vpLeft);
    const float availVpH = std::max(1.0f, vpBottom - vpTop);

    const float effMaxW = std::min(std::max(1.0f, constraints.MaxW), availVpW);
    const float effMaxH = std::min(std::max(1.0f, constraints.MaxH), availVpH);
    const float effMinW = std::min(std::max(1.0f, constraints.MinW), effMaxW);
    const float effMinH = std::min(std::max(1.0f, constraints.MinH), effMaxH);

    GridInventoryRect out = rect;
    out.W = ClampFloat(out.W, effMinW, effMaxW);
    out.H = ClampFloat(out.H, effMinH, effMaxH);

    const float maxX = std::max(vpLeft, vpRight - out.W);
    const float maxY = std::max(vpTop, vpBottom - out.H);
    out.X = ClampFloat(out.X, vpLeft, maxX);
    out.Y = ClampFloat(out.Y, vpTop, maxY);
    return out;
}

GridInventoryRect GridInventory_ApplyResizeDrag(
    const GridInventoryRect &startRect,
    uint8_t edgeMask,
    float deltaX,
    float deltaY,
    const GridResizeConstraints &constraints)
{
    if (edgeMask == GridResizeEdge_None)
    {
        return GridInventory_ClampWindowRect(startRect, constraints);
    }

    const float margin = std::max(0.0f, constraints.ViewportMargin);
    const float vpLeft = constraints.ViewportX + margin;
    const float vpTop = constraints.ViewportY + margin;
    const float vpRight = constraints.ViewportX + constraints.ViewportW - margin;
    const float vpBottom = constraints.ViewportY + constraints.ViewportH - margin;

    const float availVpW = std::max(1.0f, vpRight - vpLeft);
    const float availVpH = std::max(1.0f, vpBottom - vpTop);

    const float effMaxW = std::min(std::max(1.0f, constraints.MaxW), availVpW);
    const float effMaxH = std::min(std::max(1.0f, constraints.MaxH), availVpH);
    const float effMinW = std::min(std::max(1.0f, constraints.MinW), effMaxW);
    const float effMinH = std::min(std::max(1.0f, constraints.MinH), effMaxH);

    const float anchorLeft = startRect.X;
    const float anchorRight = startRect.X + startRect.W;
    const float anchorTop = startRect.Y;
    const float anchorBottom = startRect.Y + startRect.H;

    GridInventoryRect out = startRect;

    // Horizontal resize: anchor the opposite edge strictly.
    if ((edgeMask & GridResizeEdge_Left) != 0u)
    {
        const float maxLeft = anchorRight - effMinW;
        const float minLeft = std::min(maxLeft, std::max(vpLeft, anchorRight - effMaxW));
        const float clampedLeft = ClampFloat(anchorLeft + deltaX, minLeft, maxLeft);
        out.X = clampedLeft;
        out.W = anchorRight - clampedLeft;
    }
    else if ((edgeMask & GridResizeEdge_Right) != 0u)
    {
        const float minRight = anchorLeft + effMinW;
        const float maxRight = std::max(minRight, std::min(vpRight, anchorLeft + effMaxW));
        const float clampedRight = ClampFloat(anchorRight + deltaX, minRight, maxRight);
        out.X = anchorLeft;
        out.W = clampedRight - anchorLeft;
    }

    // Vertical resize: anchor the opposite edge strictly.
    if ((edgeMask & GridResizeEdge_Top) != 0u)
    {
        const float maxTop = anchorBottom - effMinH;
        const float minTop = std::min(maxTop, std::max(vpTop, anchorBottom - effMaxH));
        const float clampedTop = ClampFloat(anchorTop + deltaY, minTop, maxTop);
        out.Y = clampedTop;
        out.H = anchorBottom - clampedTop;
    }
    else if ((edgeMask & GridResizeEdge_Bottom) != 0u)
    {
        const float minBottom = anchorTop + effMinH;
        const float maxBottom = std::max(minBottom, std::min(vpBottom, anchorTop + effMaxH));
        const float clampedBottom = ClampFloat(anchorBottom + deltaY, minBottom, maxBottom);
        out.Y = anchorTop;
        out.H = clampedBottom - anchorTop;
    }

    return out;
}

GridInventoryRect GridInventory_ApplyMoveDrag(
    const GridInventoryRect &startRect,
    float deltaX,
    float deltaY,
    const GridResizeConstraints &constraints)
{
    GridInventoryRect moved = startRect;
    moved.X = startRect.X + deltaX;
    moved.Y = startRect.Y + deltaY;
    return GridInventory_ClampWindowRect(moved, constraints);
}

int GridInventory_ComputeWrapRows(
    const float *itemWidths,
    size_t itemCount,
    float availWidth,
    float gap)
{
    if (itemWidths == nullptr || itemCount == 0u)
    {
        return 1;
    }

    const float limitW = std::max(1.0f, availWidth);
    const float itemGap = std::max(0.0f, gap);
    int rows = 1;
    float curX = 0.0f;

    for (size_t i = 0; i < itemCount; ++i)
    {
        const float w = std::max(0.0f, itemWidths[i]);
        if (curX > 0.0f && (curX + itemGap + w) > limitW)
        {
            ++rows;
            curX = w;
        }
        else
        {
            curX += (curX > 0.0f ? itemGap : 0.0f) + w;
        }
    }

    return rows;
}

void GridInventory_ComputeGridMetrics(
    float gridAvailWidth,
    int &outColumns,
    float &outSlotSize,
    float &outTotalWidth,
    float &outOffsetX)
{
    // Strictly constant logical slot size and gap: resizing the inventory window NEVER
    // stretches or shrinks slots; it only reflows column/row distribution and horizontal centering.
    const float slot = kGridInventorySlotSize;
    const float gap = kGridInventorySlotGap;
    const float pitch = slot + gap;
    const float avail = std::max(slot, gridAvailWidth);

    int cols = static_cast<int>(std::floor((avail + gap) / pitch));
    cols = std::max(1, std::min(kGridInventoryMaxColumns, cols));

    const float totalW =
        static_cast<float>(cols) * slot + static_cast<float>(cols - 1) * gap;

    outColumns = cols;
    outSlotSize = slot;
    outTotalWidth = totalW;
    outOffsetX = std::max(0.0f, std::floor((avail - totalW) * 0.5f));
}

GridInventoryLayout GridInventory_ComputeLayout(
    float windowWidth,
    float windowHeight,
    bool hasStatusStrip,
    float scrollbarReserve)
{
    constexpr float kChromePadX = 12.0f;
    constexpr float kChromePadY = 10.0f;
    constexpr float kHeaderBannerH = 32.0f;
    constexpr float kToolbarRowH = 25.0f;
    constexpr float kSearchRowH = 28.0f;
    constexpr float kChipRowH = 24.0f;
    constexpr float kChipRowGap = 4.0f;
    constexpr float kStatusStripH = 24.0f;
    constexpr float kDividersH = 22.0f;
    constexpr float kFooterSingleH = 26.0f;
    constexpr float kFooterCompactH = 42.0f;

    // Representative widths for the 7 category pills: All, Gear, Reagents, Potions, Scrolls, Quest, Misc.
    static const float kDefaultChipWidths[7] = { 34.0f, 44.0f, 68.0f, 58.0f, 54.0f, 52.0f, 44.0f };

    const float clampedW = std::max(kGridInventoryMinW, windowWidth);
    const float clampedH = std::max(kGridInventoryMinH, windowHeight);

    GridInventoryLayout layout;
    layout.ContentWidth = std::max(120.0f, clampedW - 2.0f * kChromePadX);
    layout.ContentHeight = std::max(120.0f, clampedH - 2.0f * kChromePadY);
    layout.ToolbarStacked = (clampedW < kGridInventoryToolbarStackThreshold);
    layout.CompactFooter = (layout.ContentWidth < 296.0f);

    layout.SortComboWidth = (layout.ContentWidth < 280.0f) ? 82.0f : 98.0f;
    const float searchGap = 6.0f;
    layout.SearchInputWidth = std::max(80.0f, layout.ContentWidth - layout.SortComboWidth - searchGap);

    layout.CategoryChipRows = GridInventory_ComputeWrapRows(
        kDefaultChipWidths, 7u, layout.ContentWidth, 4.0f);

    const float sbReserve = std::max(0.0f, scrollbarReserve);
    const float gridAvailW = std::max(120.0f, layout.ContentWidth - sbReserve);
    layout.SlotGap = kGridInventorySlotGap;
    GridInventory_ComputeGridMetrics(
        gridAvailW,
        layout.GridColumns,
        layout.SlotSize,
        layout.GridTotalWidth,
        layout.GridHorizontalOffset);

    const float toolbarH = layout.ToolbarStacked ? (kToolbarRowH * 2.0f + 4.0f) : kToolbarRowH;
    const float chipsH = static_cast<float>(layout.CategoryChipRows) * kChipRowH +
                         static_cast<float>(std::max(0, layout.CategoryChipRows - 1)) * kChipRowGap;
    const float statusH = hasStatusStrip ? kStatusStripH : 0.0f;
    const float footerH = layout.CompactFooter ? kFooterCompactH : kFooterSingleH;
    const float chromeUsedH = kHeaderBannerH + toolbarH + kSearchRowH + chipsH + statusH + kDividersH + footerH;

    layout.GridAreaHeight = std::max(64.0f, layout.ContentHeight - chromeUsedH);
    const float rowPitch = layout.SlotSize + layout.SlotGap;
    layout.VisibleRows = std::max(1, static_cast<int>(std::floor((layout.GridAreaHeight + layout.SlotGap) / rowPitch)));
    layout.VisibleCapacity = layout.GridColumns * layout.VisibleRows;
    return layout;
}

bool GridInventory_ComputeOpaqueBounds(
    const uint16_t *pixels,
    int width,
    int height,
    int &outMinX,
    int &outMinY,
    int &outTrimW,
    int &outTrimH)
{
    outMinX = 0;
    outMinY = 0;
    outTrimW = 0;
    outTrimH = 0;

    if (pixels == nullptr || width <= 0 || height <= 0)
    {
        return false;
    }

    int minX = width;
    int minY = height;
    int maxX = -1;
    int maxY = -1;

    for (int y = 0; y < height; ++y)
    {
        const uint16_t *row = pixels + static_cast<size_t>(y) * static_cast<size_t>(width);
        for (int x = 0; x < width; ++x)
        {
            if (row[x] != 0u)
            {
                if (x < minX)
                {
                    minX = x;
                }
                if (x > maxX)
                {
                    maxX = x;
                }
                if (y < minY)
                {
                    minY = y;
                }
                if (y > maxY)
                {
                    maxY = y;
                }
            }
        }
    }

    if (maxX < minX || maxY < minY)
    {
        return false;
    }

    outMinX = minX;
    outMinY = minY;
    outTrimW = maxX - minX + 1;
    outTrimH = maxY - minY + 1;
    return true;
}

GridIconFitRect GridInventory_ComputeIconFit(
    float srcW,
    float srcH,
    float slotSize,
    float padding)
{
    GridIconFitRect fit;
    if (srcW <= 0.0f || srcH <= 0.0f || slotSize <= 0.0f)
    {
        return fit;
    }

    const float pad = std::max(0.0f, padding);
    const float avail = std::max(1.0f, slotSize - 2.0f * pad);
    const float maxDim = std::max(srcW, srcH);

    // Strict 1:1 native UO art size at all times — NEVER upscale above 1.0x.
    // Only scale down proportionally when an exceptionally large item's opaque bounds
    // exceed the fixed slot interior so it never overflows the slot border.
    if (maxDim > avail)
    {
        const float scale = std::min(avail / srcW, avail / srcH);
        fit.Scale = scale;
        fit.DrawW = srcW * scale;
        fit.DrawH = srcH * scale;
    }
    else
    {
        fit.Scale = 1.0f;
        fit.DrawW = srcW;
        fit.DrawH = srcH;
    }

    fit.OffsetX = std::floor((slotSize - fit.DrawW) * 0.5f);
    fit.OffsetY = std::floor((slotSize - fit.DrawH) * 0.5f);
    return fit;
}

uint16_t GridInventory_ResolveStackDrawGraphic(
    uint16_t graphic,
    uint32_t count,
    uint64_t tileFlags,
    bool &outDoubleDraw)
{
    outDoubleDraw = false;
    if (graphic == 0x0EEDu)
    {
        if (count > 5u)
        {
            return 0x0EEFu;
        }
        if (count > 1u)
        {
            return 0x0EEEu;
        }
        return 0x0EEDu;
    }
    if (graphic == 0x0EF0u)
    {
        if (count > 5u)
        {
            return 0x0EF2u;
        }
        if (count > 1u)
        {
            return 0x0EF1u;
        }
        return 0x0EF0u;
    }
    if ((tileFlags & kFlagGeneric) != 0ULL && count > 1u)
    {
        outDoubleDraw = true;
    }
    return graphic;
}

#if !defined(XUO_HUD_UNIT_TEST)

namespace {

constexpr uint32_t kGridCrispIconTextureAux = 0x47494E56u; // 'GINV'
constexpr int kTrimCacheFailRetryFrames = 30;

struct TrimmedStaticInfo
{
    int RawW = 0;
    int RawH = 0;
    int MinX = 0;
    int MinY = 0;
    int TrimW = 0;
    int TrimH = 0;
    bool Valid = false;
    int FailFrame = 0;
};

struct SplitPopupState
{
    bool Open = false;
    bool JustOpened = false;
    bool FocusInput = false;
    bool WaitingForRelease = false;
    ImVec2 AnchorPos = ImVec2(0.0f, 0.0f);
    std::string ItemName;
    uint16_t DrawGraphic = 0u;
    uint16_t Hue = 0u;
    bool PartialHue = false;
    bool DoubleDraw = false;
    uint32_t TotalAggregatedCount = 0u;
    std::vector<GridInventoryStackSource> Sources;
    size_t SelectedSourceIdx = 0u;
    int SplitAmount = 1;
};

bool s_GridOpen = false;
bool s_IncludeSubBags = true;
char s_SearchBuf[96] = {};
ItemCategory s_CategoryFilter = ItemCategory::All;
GridSortMode s_SortMode = GridSortMode::Name;
std::vector<uint32_t> s_ContainerStack;
GridInventorySubBagScanState s_SubBagScan;
uint32_t s_HoveredSerial = 0;
GridInventoryHoverInfo s_HoveredInfo;
uint64_t s_LastInventoryRevision = 0;
GridSlotPressState s_SlotPress;
SplitPopupState s_SplitPopup;
int s_LastPickupFrame = -1;

// Session-persistent window geometry & 4-edge/4-corner drag state.
GridInventoryRect s_WindowRect;
bool s_HasWindowRect = false;
uint8_t s_ActiveResizeMask = GridResizeEdge_None;
GridInventoryRect s_ResizeStartRect;
ImVec2 s_ResizeStartMouse(0.0f, 0.0f);
bool s_DraggingMove = false;
GridInventoryRect s_MoveStartRect;
ImVec2 s_MoveStartMouse(0.0f, 0.0f);

std::unordered_map<uint16_t, TrimmedStaticInfo> s_TrimCache;

ImVec4 ColorU32ToVec4Grid(ImU32 col)
{
    return ImGui::ColorConvertU32ToFloat4(col);
}

ImTextureRef AcquireCrispItemThumb(
    uint16_t drawGraphic,
    uint16_t hue,
    bool partialHue,
    float slotSize,
    float iconPadding,
    GridIconFitRect &outFit)
{
    outFit = GridIconFitRect();
    if (drawGraphic == 0u || ImGui::GetCurrentContext() == nullptr)
    {
        return ImTextureRef();
    }

    const int nowFrame = ImGui::GetFrameCount();
    std::vector<uint16_t> decodedPixels;
    bool haveDecoded = false;

    auto it = s_TrimCache.find(drawGraphic);
    TrimmedStaticInfo info;
    if (it != s_TrimCache.end())
    {
        if (it->second.Valid)
        {
            info = it->second;
        }
        else if ((nowFrame - it->second.FailFrame) < kTrimCacheFailRetryFrames)
        {
            return ImTextureRef();
        }
    }

    if (!info.Valid)
    {
        int rawW = 0;
        int rawH = 0;
        if (!AssetGrid_DecodeStatic(drawGraphic, decodedPixels, rawW, rawH))
        {
            TrimmedStaticInfo miss;
            miss.Valid = false;
            miss.FailFrame = nowFrame;
            s_TrimCache[drawGraphic] = miss;
            return ImTextureRef();
        }

        int minX = 0;
        int minY = 0;
        int trimW = 0;
        int trimH = 0;
        if (!GridInventory_ComputeOpaqueBounds(
                decodedPixels.data(), rawW, rawH, minX, minY, trimW, trimH))
        {
            TrimmedStaticInfo miss;
            miss.Valid = false;
            miss.FailFrame = nowFrame;
            s_TrimCache[drawGraphic] = miss;
            return ImTextureRef();
        }

        info.RawW = rawW;
        info.RawH = rawH;
        info.MinX = minX;
        info.MinY = minY;
        info.TrimW = trimW;
        info.TrimH = trimH;
        info.Valid = true;
        info.FailFrame = nowFrame;
        s_TrimCache[drawGraphic] = info;
        haveDecoded = true;
    }

    outFit = GridInventory_ComputeIconFit(
        static_cast<float>(info.TrimW),
        static_cast<float>(info.TrimH),
        slotSize,
        iconPadding);

    // Always upload exact native 1:1 trimmed static art pixels (ZERO CPU upscaling).
    const int texW = info.TrimW;
    const int texH = info.TrimH;
    if (texW <= 0 || texH <= 0 || texW > 2048 || texH > 2048)
    {
        return ImTextureRef();
    }

    const bool keyPartialHue = (hue != 0u) ? partialHue : true;
    const AssetTextureKey key{
        AssetTextureKind::Static,
        drawGraphic,
        hue,
        static_cast<uint16_t>(texW),
        static_cast<uint16_t>(texH),
        kGridCrispIconTextureAux,
        keyPartialHue
    };

    return AssetTextureCache_AcquireLazy(
        key,
        [decoded = std::move(decodedPixels), haveDecoded, info, drawGraphic, texW, texH](
            std::vector<uint16_t> &outPixels) -> bool {
            const uint16_t *srcData = nullptr;
            int srcW = info.RawW;
            int srcH = info.RawH;
            std::vector<uint16_t> fresh;

            if (haveDecoded && static_cast<int>(decoded.size()) >= srcW * srcH)
            {
                srcData = decoded.data();
            }
            else
            {
                if (!AssetGrid_DecodeStatic(drawGraphic, fresh, srcW, srcH) ||
                    static_cast<int>(fresh.size()) < srcW * srcH)
                {
                    return false;
                }
                srcData = fresh.data();
            }

            if (info.MinX < 0 || info.MinY < 0 ||
                info.MinX + info.TrimW > srcW || info.MinY + info.TrimH > srcH)
            {
                return false;
            }

            outPixels.resize(static_cast<size_t>(texW) * static_cast<size_t>(texH));
            for (int y = 0; y < info.TrimH; ++y)
            {
                const uint16_t *sRow =
                    srcData + static_cast<size_t>(info.MinY + y) * static_cast<size_t>(srcW) +
                    static_cast<size_t>(info.MinX);
                uint16_t *dRow =
                    outPixels.data() + static_cast<size_t>(y) * static_cast<size_t>(texW);
                std::memcpy(dRow, sRow, static_cast<size_t>(texW) * sizeof(uint16_t));
            }
            return true;
        });
}

void DrawNativeItemIcon(
    ImDrawList *dl,
    const ImTextureRef &thumb,
    const ImVec2 &slotMin,
    const ImVec2 &slotMax,
    const GridIconFitRect &fitRect,
    bool doubleDraw)
{
    if (dl == nullptr || !AssetTextureCache_IsReady(thumb) ||
        fitRect.DrawW <= 0.5f || fitRect.DrawH <= 0.5f)
    {
        return;
    }

    const ImVec2 baseMin(
        std::floor(slotMin.x + fitRect.OffsetX),
        std::floor(slotMin.y + fitRect.OffsetY));
    const ImVec2 baseMax(baseMin.x + fitRect.DrawW, baseMin.y + fitRect.DrawH);

    // Use nearest-neighbor sampling when available for 1:1 native sprites so every UO pixel
    // stays razor-sharp (matching classic UO container gumps even on 2x Retina displays).
    const ImGuiPlatformIO &platformIo = ImGui::GetPlatformIO();
    const bool useNearest =
        (fitRect.Scale >= 0.999f) &&
        (platformIo.DrawCallback_SetSamplerNearest != nullptr) &&
        (platformIo.DrawCallback_SetSamplerLinear != nullptr);

    if (useNearest)
    {
        dl->AddCallback(platformIo.DrawCallback_SetSamplerNearest, nullptr);
    }

    if (doubleDraw)
    {
        constexpr float kStackShift = 2.0f;
        const ImVec2 backMin(
            std::floor(std::max(slotMin.x + 2.0f, baseMin.x - kStackShift)),
            std::floor(std::max(slotMin.y + 2.0f, baseMin.y - kStackShift)));
        const ImVec2 backMax(backMin.x + fitRect.DrawW, backMin.y + fitRect.DrawH);
        const ImVec2 frontMax(
            std::floor(std::min(slotMax.x - 2.0f, baseMax.x + kStackShift)),
            std::floor(std::min(slotMax.y - 2.0f, baseMax.y + kStackShift)));
        const ImVec2 frontMin(frontMax.x - fitRect.DrawW, frontMax.y - fitRect.DrawH);
        dl->AddImage(
            thumb,
            backMin,
            backMax,
            ImVec2(0.0f, 0.0f),
            ImVec2(1.0f, 1.0f),
            IM_COL32(226, 220, 210, 240));
        dl->AddImage(thumb, frontMin, frontMax);
    }
    else
    {
        dl->AddImage(thumb, baseMin, baseMax);
    }

    if (useNearest)
    {
        dl->AddCallback(platformIo.DrawCallback_SetSamplerLinear, nullptr);
    }
}

void DrawOrnateSmallButton(
    ImDrawList *dl,
    const char *id,
    const char *label,
    float width,
    float height,
    bool selected,
    bool &outClicked,
    bool &outHovered,
    ImU32 accentCol = ThemePalette::FiligreeGold)
{
    const ImVec2 pMin = ImGui::GetCursorScreenPos();
    const ImVec2 pMax(pMin.x + width, pMin.y + height);
    outClicked = ImGui::InvisibleButton(id, ImVec2(width, height));
    outHovered = ImGui::IsItemHovered();
    DrawOrnateTab(dl, pMin, pMax, label, selected, outHovered, accentCol);
}

void DrawOrnateStyledTooltipText(const char *text)
{
    if (text == nullptr || text[0] == '\0')
    {
        return;
    }
    ImGui::BeginTooltip();
    DrawOrnateTooltipPopupChrome(ImGui::GetWindowDrawList(), ThemePalette::BurnishedBrass);
    ImGui::PushTextWrapPos(280.0f);
    ImGui::TextColored(ColorU32ToVec4Grid(ThemePalette::ParchmentText), "%s", text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void DrawSubtleEdgeGripTicks(
    ImDrawList *dl,
    const ImVec2 &winPos,
    const ImVec2 &winSize,
    uint8_t highlightMask,
    bool isActive)
{
    if (dl == nullptr || winSize.x < 120.0f || winSize.y < 120.0f)
    {
        return;
    }

    const ImVec2 winMax(winPos.x + winSize.x, winPos.y + winSize.y);
    const float midX = std::floor(winPos.x + winSize.x * 0.5f) + 0.5f;
    const float midY = std::floor(winPos.y + winSize.y * 0.5f) + 0.5f;

    auto edgeColor = [highlightMask, isActive](uint8_t bit) -> ImU32 {
        if ((highlightMask & bit) != 0u)
        {
            return isActive ? ThemePalette::HighlightGild : ThemePalette::FiligreeGold;
        }
        return WithAlpha(ThemePalette::AgedBronze, 150);
    };

    // Subtle engraved brass grip pips on Left and Right midpoints (3 short notches).
    const ImU32 leftCol = edgeColor(GridResizeEdge_Left);
    const ImU32 rightCol = edgeColor(GridResizeEdge_Right);
    for (int k = -1; k <= 1; ++k)
    {
        const float ty = midY + static_cast<float>(k) * 5.0f;
        dl->AddLine(ImVec2(winPos.x + 2.5f, ty - 1.5f), ImVec2(winPos.x + 2.5f, ty + 1.5f), leftCol, 1.5f);
        dl->AddLine(ImVec2(winMax.x - 2.5f, ty - 1.5f), ImVec2(winMax.x - 2.5f, ty + 1.5f), rightCol, 1.5f);
    }

    // Subtle grip ticks flanking bottom finial.
    const ImU32 botCol = edgeColor(GridResizeEdge_Bottom);
    dl->AddLine(ImVec2(midX - 24.0f, winMax.y - 2.5f), ImVec2(midX - 14.0f, winMax.y - 2.5f), botCol, 1.4f);
    dl->AddLine(ImVec2(midX + 14.0f, winMax.y - 2.5f), ImVec2(midX + 24.0f, winMax.y - 2.5f), botCol, 1.4f);

    // Highlight active/hovered edge(s) with warm gilded brass glow.
    if ((highlightMask & GridResizeEdge_Left) != 0u)
    {
        DrawOrnateEdgeHighlight(
            dl,
            ImVec2(winPos.x, winPos.y + 8.0f),
            ImVec2(winPos.x + 3.0f, winMax.y - 8.0f),
            isActive);
    }
    if ((highlightMask & GridResizeEdge_Right) != 0u)
    {
        DrawOrnateEdgeHighlight(
            dl,
            ImVec2(winMax.x - 3.0f, winPos.y + 8.0f),
            ImVec2(winMax.x, winMax.y - 8.0f),
            isActive);
    }
    if ((highlightMask & GridResizeEdge_Top) != 0u)
    {
        DrawOrnateEdgeHighlight(
            dl,
            ImVec2(winPos.x + 8.0f, winPos.y),
            ImVec2(winMax.x - 8.0f, winPos.y + 3.0f),
            isActive);
    }
    if ((highlightMask & GridResizeEdge_Bottom) != 0u)
    {
        DrawOrnateEdgeHighlight(
            dl,
            ImVec2(winPos.x + 8.0f, winMax.y - 3.0f),
            ImVec2(winMax.x - 8.0f, winMax.y),
            isActive);
    }

    const bool brHighlight = ((highlightMask & GridResizeEdge_BottomRight) == GridResizeEdge_BottomRight);
    DrawOrnateResizeCue(dl, winPos, winSize, brHighlight && isActive);
}

ImGuiMouseCursor MouseCursorForResizeMask(uint8_t edgeMask)
{
    switch (edgeMask)
    {
        case GridResizeEdge_Left:
        case GridResizeEdge_Right:
            return ImGuiMouseCursor_ResizeEW;
        case GridResizeEdge_Top:
        case GridResizeEdge_Bottom:
            return ImGuiMouseCursor_ResizeNS;
        case GridResizeEdge_TopLeft:
        case GridResizeEdge_BottomRight:
            return ImGuiMouseCursor_ResizeNWSE;
        case GridResizeEdge_TopRight:
        case GridResizeEdge_BottomLeft:
            return ImGuiMouseCursor_ResizeNESW;
        default:
            return ImGuiMouseCursor_Arrow;
    }
}

// Crisp gilded directional resize cue rendered beside the UO cursor when hovering/dragging
// an edge or corner (visible even while CrossUO suppresses OS cursor swaps).
void DrawResizeCursorBadge(uint8_t edgeMask, bool isActive)
{
    if (edgeMask == GridResizeEdge_None)
    {
        return;
    }
    ImDrawList *fg = ImGui::GetForegroundDrawList();
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    if (fg == nullptr || vp == nullptr)
    {
        return;
    }

    const ImVec2 mouse = ImGui::GetMousePos();
    const float r = 10.0f;
    const float cx = ClampFloat(mouse.x + 17.0f, vp->WorkPos.x + r + 2.0f, vp->WorkPos.x + vp->WorkSize.x - r - 2.0f);
    const float cy = ClampFloat(mouse.y + 17.0f, vp->WorkPos.y + r + 2.0f, vp->WorkPos.y + vp->WorkSize.y - r - 2.0f);
    const ImVec2 center(std::floor(cx) + 0.5f, std::floor(cy) + 0.5f);

    const ImU32 bgCol = isActive ? IM_COL32(28, 21, 14, 232) : IM_COL32(14, 12, 11, 216);
    const ImU32 rimCol = isActive ? ThemePalette::HighlightGild : ThemePalette::FiligreeGold;
    const ImU32 arrowCol = isActive ? ThemePalette::HighlightGild : ThemePalette::BrightGold;

    fg->AddCircleFilled(ImVec2(center.x + 1.0f, center.y + 1.5f), r + 1.0f, IM_COL32(0, 0, 0, 145), 20);
    fg->AddCircleFilled(center, r, bgCol, 20);
    fg->AddCircle(center, r, rimCol, 20, 1.35f);

    float dx = 0.0f;
    float dy = 0.0f;
    switch (edgeMask)
    {
        case GridResizeEdge_Left:
        case GridResizeEdge_Right:
            dx = 1.0f;
            dy = 0.0f;
            break;
        case GridResizeEdge_Top:
        case GridResizeEdge_Bottom:
            dx = 0.0f;
            dy = 1.0f;
            break;
        case GridResizeEdge_TopLeft:
        case GridResizeEdge_BottomRight:
            dx = 0.7071f;
            dy = 0.7071f;
            break;
        case GridResizeEdge_TopRight:
        case GridResizeEdge_BottomLeft:
            dx = 0.7071f;
            dy = -0.7071f;
            break;
        default:
            return;
    }

    const float px = -dy;
    const float py = dx;
    const float tip = 6.2f;
    const float base = 2.6f;
    const float wing = 2.8f;

    // Shaft
    fg->AddLine(
        ImVec2(center.x - dx * base, center.y - dy * base),
        ImVec2(center.x + dx * base, center.y + dy * base),
        arrowCol,
        1.6f);
    // +dir arrowhead
    fg->AddTriangleFilled(
        ImVec2(center.x + dx * tip, center.y + dy * tip),
        ImVec2(center.x + dx * base + px * wing, center.y + dy * base + py * wing),
        ImVec2(center.x + dx * base - px * wing, center.y + dy * base - py * wing),
        arrowCol);
    // -dir arrowhead
    fg->AddTriangleFilled(
        ImVec2(center.x - dx * tip, center.y - dy * tip),
        ImVec2(center.x - dx * base + px * wing, center.y - dy * base + py * wing),
        ImVec2(center.x - dx * base - px * wing, center.y - dy * base - py * wing),
        arrowCol);
}

std::string ResolveTiledataName(const CGameItem *item)
{
    if (item == nullptr)
    {
        return "Item";
    }
    const MulStaticTile2 *td = const_cast<CGameItem *>(item)->GetStaticData();
    if (td != nullptr && td->Name[0] != '\0')
    {
        size_t len = 0;
        while (len < sizeof(td->Name) && td->Name[len] != '\0')
        {
            ++len;
        }
        if (len > 0)
        {
            return std::string(td->Name, len);
        }
    }
    char hexBuf[24] = {};
    std::snprintf(hexBuf, sizeof(hexBuf), "Item 0x%04X", static_cast<unsigned>(item->Graphic));
    return std::string(hexBuf);
}

void ResolveItemNameAndOpl(const CGameItem *item, std::string &outName, std::string &outOpl)
{
    outName.clear();
    outOpl.clear();
    if (item == nullptr)
    {
        return;
    }

    const CObjectProperty *prop = g_ObjectPropertiesManager.Find(item->Serial);
    if (prop != nullptr && !prop->Empty())
    {
        if (!prop->Name.empty())
        {
            outName = wstr_to_utf8(prop->Name);
        }
        if (!prop->Data.empty())
        {
            outOpl = wstr_to_utf8(prop->Data);
        }
    }

    if (outName.empty())
    {
        const astr_t rawName = const_cast<CGameItem *>(item)->GetName();
        if (!rawName.empty())
        {
            outName = rawName;
        }
        else
        {
            outName = ResolveTiledataName(item);
        }
    }
}

bool IsInsideContainerHierarchy(uint32_t serial, uint32_t rootSerial)
{
    if (g_World == nullptr || serial == 0u || rootSerial == 0u)
    {
        return false;
    }
    if (serial == rootSerial)
    {
        return true;
    }
    CGameItem *cur = g_World->FindWorldItem(serial);
    for (int depth = 0; cur != nullptr && depth < 16; ++depth)
    {
        if (cur->Container == rootSerial)
        {
            return true;
        }
        cur = g_World->FindWorldItem(cur->Container);
    }
    return false;
}

void SyncContainerStack(uint32_t backpackSerial)
{
    if (s_ContainerStack.empty() || s_ContainerStack[0] != backpackSerial)
    {
        s_ContainerStack.clear();
        s_ContainerStack.push_back(backpackSerial);
        return;
    }
    while (s_ContainerStack.size() > 1u)
    {
        const uint32_t topSerial = s_ContainerStack.back();
        if (g_World->FindWorldItem(topSerial) != nullptr &&
            IsInsideContainerHierarchy(topSerial, backpackSerial))
        {
            break;
        }
        s_ContainerStack.pop_back();
    }
}

uint32_t WorldParentProvider(uint32_t itemSerial, void * /*userData*/)
{
    if (g_World == nullptr || itemSerial == 0u)
    {
        return 0u;
    }
    CGameItem *item = g_World->FindWorldItem(itemSerial);
    if (item == nullptr || item->Container == 0xFFFFFFFFu)
    {
        return 0u;
    }
    return item->Container;
}

uint32_t CountDirectContainerChildren(const CGameItem *container)
{
    if (container == nullptr)
    {
        return 0u;
    }
    uint32_t count = 0u;
    for (CBaseQueueItem *node = container->m_Items; node != nullptr; node = node->m_Next)
    {
        CGameObject *obj = static_cast<CGameObject *>(node);
        if (obj == nullptr || obj->NPC || obj->Serial == 0u)
        {
            continue;
        }
        const CGameItem *child = static_cast<const CGameItem *>(obj);
        if (child->Dragged || (g_ObjectInHand.Enabled && g_ObjectInHand.Serial == child->Serial))
        {
            continue;
        }
        ++count;
    }
    return count;
}

void WorldContainerChildProvider(
    uint32_t containerSerial,
    void * /*userData*/,
    std::vector<GridInventoryRawItem> &outChildren)
{
    outChildren.clear();
    if (g_World == nullptr || containerSerial == 0u)
    {
        return;
    }
    CGameItem *container = g_World->FindWorldItem(containerSerial);
    if (container == nullptr)
    {
        return;
    }

    for (CBaseQueueItem *node = container->m_Items; node != nullptr; node = node->m_Next)
    {
        CGameObject *obj = static_cast<CGameObject *>(node);
        if (obj == nullptr || obj->NPC || obj->Serial == 0u)
        {
            continue;
        }
        CGameItem *item = static_cast<CGameItem *>(obj);
        if (item->Dragged || (g_ObjectInHand.Enabled && g_ObjectInHand.Serial == item->Serial))
        {
            continue;
        }

        GridInventoryRawItem raw;
        raw.Serial = item->Serial;
        raw.ParentSerial = containerSerial;
        raw.Graphic = item->Graphic;
        raw.RawColor = item->Color;
        raw.Count = (item->Count > 0u) ? item->Count : 1u;

        const MulStaticTile2 *td = item->GetStaticData();
        const uint64_t flags = g_Game.GetStaticFlags(item->Graphic);
        raw.TileFlags = flags;
        raw.TilePartialHue = IsPartialHue(static_cast<int64_t>(flags));
        raw.Layer = (td != nullptr) ? td->Layer : item->Layer;
        raw.Opened = item->Opened;
        raw.ContentsSynced = PlayerInventory_IsContainerSynced(item);
        raw.IsNonBagContainer =
            item->IsCorpse() ||
            item->Layer == OL_BANK ||
            PlayerInventory_IsProtectedSubContainerGraphic(item->Graphic) ||
            g_GumpManager.GetGump(item->Serial, 0, GT_SPELLBOOK) != nullptr;
        raw.DirectChildCount = raw.IsNonBagContainer ? 0u : CountDirectContainerChildren(item);

        if (td != nullptr)
        {
            const uint32_t unitWeight = (td->Weight == 0xFFu) ? 0u : static_cast<uint32_t>(td->Weight);
            const uint32_t totalWeight = unitWeight * raw.Count;
            raw.Weight = (totalWeight > 0xFFFFu) ? 0xFFFFu : static_cast<uint16_t>(totalWeight);
        }

        ResolveItemNameAndOpl(item, raw.Name, raw.OplText);
        outChildren.push_back(std::move(raw));
    }
}

void NavigateToContainer(uint32_t backpackSerial, uint32_t targetContainerSerial)
{
    s_ContainerStack =
        GridInventory_BuildBreadcrumb(backpackSerial, targetContainerSerial, WorldParentProvider, nullptr);
    s_SubBagScan = {};
    s_SplitPopup.Open = false;
}

uint32_t ResolveLongPressDelayMs()
{
    const uint32_t configured = static_cast<uint32_t>(g_MouseManager.DoubleClickDelay);
    if (configured < 250u)
    {
        return 250u;
    }
    if (configured > 600u)
    {
        return 600u;
    }
    return configured;
}

bool OpenSplitPopupForEntry(
    const GridInventoryEntry &entry,
    const ImVec2 &anchorPos,
    bool fromLongPressOrDrag)
{
    if (g_World == nullptr || g_Player == nullptr || g_Player->IsDead() ||
        g_ObjectInHand.Enabled || g_Target.IsTargeting())
    {
        return false;
    }

    std::vector<GridInventoryStackSource> splittable;
    if (!entry.StackSources.empty())
    {
        for (size_t i = 0; i < entry.StackSources.size(); ++i)
        {
            const GridInventoryStackSource &src = entry.StackSources[i];
            CGameItem *worldItem = g_World->FindWorldItem(src.Serial);
            if (worldItem != nullptr && !worldItem->Dragged && worldItem->Count > 1u)
            {
                GridInventoryStackSource live = src;
                live.Count = worldItem->Count;
                splittable.push_back(std::move(live));
            }
        }
    }
    else
    {
        CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
        if (worldItem != nullptr && !worldItem->Dragged && worldItem->Count > 1u)
        {
            GridInventoryStackSource live;
            live.Serial = worldItem->Serial;
            live.ParentSerial = worldItem->Container;
            live.Count = worldItem->Count;
            live.NestDepth = entry.NestDepth;
            live.ContainerPath = entry.ContainerPath;
            splittable.push_back(std::move(live));
        }
    }

    if (splittable.empty())
    {
        return false;
    }

    s_SplitPopup = SplitPopupState();
    s_SplitPopup.Open = true;
    s_SplitPopup.JustOpened = true;
    s_SplitPopup.FocusInput = true;
    s_SplitPopup.WaitingForRelease = fromLongPressOrDrag && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    s_SplitPopup.AnchorPos = anchorPos;
    s_SplitPopup.ItemName = !entry.Name.empty() ? entry.Name : std::string("Stack");
    s_SplitPopup.DrawGraphic = (entry.DrawGraphic != 0u) ? entry.DrawGraphic : entry.Graphic;
    s_SplitPopup.Hue = entry.Hue;
    s_SplitPopup.PartialHue = entry.PartialHue;
    s_SplitPopup.DoubleDraw = entry.DoubleDraw;
    s_SplitPopup.TotalAggregatedCount = entry.Count;
    s_SplitPopup.Sources = std::move(splittable);
    s_SplitPopup.SelectedSourceIdx = 0u;
    s_SplitPopup.SplitAmount = static_cast<int>(s_SplitPopup.Sources[0].Count);
    return true;
}

void DrawSplitStackPopup(const ImGuiViewport *viewport)
{
    if (!s_SplitPopup.Open || viewport == nullptr)
    {
        return;
    }

    if (!s_GridOpen || g_World == nullptr || g_Player == nullptr ||
        g_Player->IsDead() || g_ObjectInHand.Enabled || g_Target.IsTargeting() ||
        s_SplitPopup.Sources.empty())
    {
        s_SplitPopup.Open = false;
        return;
    }

    if (s_SplitPopup.WaitingForRelease && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        s_SplitPopup.WaitingForRelease = false;
    }

    // Revalidate live sources from world state each frame.
    if (s_SplitPopup.SelectedSourceIdx >= s_SplitPopup.Sources.size())
    {
        s_SplitPopup.SelectedSourceIdx = 0u;
    }
    const GridInventoryStackSource &activeSrc = s_SplitPopup.Sources[s_SplitPopup.SelectedSourceIdx];
    CGameItem *targetItem = g_World->FindWorldItem(activeSrc.Serial);
    if (targetItem == nullptr || targetItem->Dragged || targetItem->Count <= 1u)
    {
        s_SplitPopup.Open = false;
        return;
    }

    const int maxCount = static_cast<int>(targetItem->Count);
    if (s_SplitPopup.SplitAmount < 1)
    {
        s_SplitPopup.SplitAmount = 1;
    }
    if (s_SplitPopup.SplitAmount > maxCount)
    {
        s_SplitPopup.SplitAmount = maxCount;
    }

    const float popupW = 264.0f;
    const float approxH = (s_SplitPopup.Sources.size() > 1u) ? 214.0f : 176.0f;
    const float margin = 8.0f;
    const float minX = viewport->WorkPos.x + margin;
    const float minY = viewport->WorkPos.y + margin;
    const float maxX = std::max(minX, viewport->WorkPos.x + viewport->WorkSize.x - popupW - margin);
    const float maxY = std::max(minY, viewport->WorkPos.y + viewport->WorkSize.y - approxH - margin);
    const float posX = ClampFloat(std::floor(s_SplitPopup.AnchorPos.x - popupW * 0.5f), minX, maxX);
    const float posY = ClampFloat(std::floor(s_SplitPopup.AnchorPos.y - 26.0f), minY, maxY);

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(posX, posY),
        s_SplitPopup.JustOpened ? ImGuiCond_Always : ImGuiCond_Appearing);
    s_SplitPopup.JustOpened = false;
    ImGui::SetNextWindowSize(ImVec2(popupW, 0.0f), ImGuiCond_Always);

    const ImGuiWindowFlags popupFlags = ImGuiWindowFlags_NoTitleBar |
                                        ImGuiWindowFlags_NoBackground |
                                        ImGuiWindowFlags_NoResize |
                                        ImGuiWindowFlags_NoCollapse |
                                        ImGuiWindowFlags_NoScrollbar |
                                        ImGuiWindowFlags_NoDocking |
                                        ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_AlwaysAutoResize;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f);

    bool confirmSplit = false;
    bool cancelSplit = false;

    if (ImGui::Begin("##GridInvSplitPopup", nullptr, popupFlags))
    {
        if (s_SplitPopup.FocusInput)
        {
            ImGui::SetWindowFocus();
        }

        const ImVec2 wPos = ImGui::GetWindowPos();
        const ImVec2 wSize = ImGui::GetWindowSize();
        const ImVec2 wMax(wPos.x + wSize.x, wPos.y + wSize.y);
        ImDrawList *pDl = ImGui::GetWindowDrawList();

        DrawOrnatePanel(
            pDl,
            wPos,
            wMax,
            ThemePalette::FiligreeGold,
            4.0f,
            /*withShadow=*/true,
            /*withFiligree=*/true,
            /*withFinials=*/false);

        const float innerW = std::max(120.0f, wSize.x - 24.0f);

        // Header row: crisp 1:1 icon + "Split Stack" title + item label.
        const ImVec2 headerPos = ImGui::GetCursorScreenPos();
        const float wellSz = 34.0f;
        const ImVec2 wellMin = headerPos;
        const ImVec2 wellMax(wellMin.x + wellSz, wellMin.y + wellSz);
        DrawOrnateSlotWell(pDl, wellMin, wellMax, ThemePalette::StatValueGold, false, false, false, 3.0f);
        GridIconFitRect fitRect;
        const ImTextureRef thumb = AcquireCrispItemThumb(
            s_SplitPopup.DrawGraphic,
            s_SplitPopup.Hue,
            s_SplitPopup.PartialHue,
            wellSz,
            2.0f,
            fitRect);
        DrawNativeItemIcon(pDl, thumb, wellMin, wellMax, fitRect, s_SplitPopup.DoubleDraw);

        const float textX = wellMax.x + 8.0f;
        const float textClipMaxX = wMax.x - 12.0f;
        pDl->PushClipRect(ImVec2(textX, wellMin.y - 2.0f), ImVec2(textClipMaxX, wellMax.y + 4.0f), true);
        pDl->AddText(ImVec2(textX + 1.0f, wellMin.y + 1.0f), ThemePalette::TextShadow, "Split Stack");
        pDl->AddText(ImVec2(textX, wellMin.y), ThemePalette::IvoryTitle, "Split Stack");
        pDl->AddText(
            ImVec2(textX, wellMin.y + 16.0f),
            ThemePalette::WarmParchment,
            s_SplitPopup.ItemName.c_str());
        pDl->PopClipRect();

        ImGui::Dummy(ImVec2(innerW, wellSz + 2.0f));
        OrnateSeparator(ThemePalette::BurnishedBrass, 3.0f);

        if (s_SplitPopup.Sources.size() > 1u)
        {
            ImGui::TextColored(
                ColorU32ToVec4Grid(ThemePalette::StatValueGold),
                "Total: %u across %u bags",
                static_cast<unsigned>(s_SplitPopup.TotalAggregatedCount),
                static_cast<unsigned>(s_SplitPopup.Sources.size()));

            const std::string curLabel =
                (activeSrc.ContainerPath.empty() ? std::string("Current Bag") : activeSrc.ContainerPath) +
                " (" + std::to_string(targetItem->Count) + ")";
            ImGui::SetNextItemWidth(innerW);
            if (ImGui::BeginCombo("##SplitSourceBag", curLabel.c_str()))
            {
                for (size_t i = 0; i < s_SplitPopup.Sources.size(); ++i)
                {
                    const GridInventoryStackSource &s = s_SplitPopup.Sources[i];
                    CGameItem *liveIt = g_World->FindWorldItem(s.Serial);
                    const uint32_t liveCnt = (liveIt != nullptr) ? liveIt->Count : s.Count;
                    const std::string optLabel =
                        (s.ContainerPath.empty() ? std::string("Current Bag") : s.ContainerPath) +
                        " (" + std::to_string(liveCnt) + ")##src" + std::to_string(i);
                    const bool isSelected = (i == s_SplitPopup.SelectedSourceIdx);
                    if (ImGui::Selectable(optLabel.c_str(), isSelected))
                    {
                        s_SplitPopup.SelectedSourceIdx = i;
                        s_SplitPopup.SplitAmount = static_cast<int>(liveCnt);
                    }
                }
                ImGui::EndCombo();
            }
        }

        // Amount slider + numeric input box (auto-focused so typing a number works immediately).
        ImGui::SetNextItemWidth(innerW);
        ImGui::SliderInt("##SplitSlider", &s_SplitPopup.SplitAmount, 1, maxCount);

        if (s_SplitPopup.FocusInput)
        {
            ImGui::SetKeyboardFocusHere();
            s_SplitPopup.FocusInput = false;
        }
        ImGui::SetNextItemWidth(innerW);
        const ImGuiInputTextFlags inputFlags =
            ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue;
        if (ImGui::InputInt("##SplitInput", &s_SplitPopup.SplitAmount, 1, 100, inputFlags))
        {
            confirmSplit = true;
        }
        if (s_SplitPopup.SplitAmount < 1)
        {
            s_SplitPopup.SplitAmount = 1;
        }
        if (s_SplitPopup.SplitAmount > maxCount)
        {
            s_SplitPopup.SplitAmount = maxCount;
        }

        // Quick preset buttons: 1 / Half / Max.
        const float presetGap = 4.0f;
        const float presetW = std::floor((innerW - 2.0f * presetGap) / 3.0f);
        const float presetH = 21.0f;
        bool p1Clicked = false, p1Hov = false;
        DrawOrnateSmallButton(pDl, "##SplitOne", "1", presetW, presetH, s_SplitPopup.SplitAmount == 1, p1Clicked, p1Hov);
        if (p1Clicked && !s_SplitPopup.WaitingForRelease)
        {
            s_SplitPopup.SplitAmount = 1;
        }
        ImGui::SameLine(0.0f, presetGap);
        const int halfVal = std::max(1, maxCount / 2);
        bool pHalfClicked = false, pHalfHov = false;
        DrawOrnateSmallButton(pDl, "##SplitHalf", "Half", presetW, presetH, s_SplitPopup.SplitAmount == halfVal, pHalfClicked, pHalfHov);
        if (pHalfClicked && !s_SplitPopup.WaitingForRelease)
        {
            s_SplitPopup.SplitAmount = halfVal;
        }
        ImGui::SameLine(0.0f, presetGap);
        bool pMaxClicked = false, pMaxHov = false;
        DrawOrnateSmallButton(pDl, "##SplitMax", "Max", presetW, presetH, s_SplitPopup.SplitAmount == maxCount, pMaxClicked, pMaxHov);
        if (pMaxClicked && !s_SplitPopup.WaitingForRelease)
        {
            s_SplitPopup.SplitAmount = maxCount;
        }

        ImGui::Dummy(ImVec2(1.0f, 2.0f));

        // Action row: Pick Up / Cancel.
        const float actGap = 6.0f;
        const float actW = std::floor((innerW - actGap) * 0.5f);
        const float actH = 24.0f;
        bool okClicked = false, okHov = false;
        DrawOrnateSmallButton(
            pDl, "##SplitOk", "Pick Up", actW, actH, true, okClicked, okHov, ThemePalette::FiligreeGold);
        if (okClicked && !s_SplitPopup.WaitingForRelease)
        {
            confirmSplit = true;
        }
        ImGui::SameLine(0.0f, actGap);
        bool cancelClicked = false, cancelHov = false;
        DrawOrnateSmallButton(
            pDl, "##SplitCancel", "Cancel", actW, actH, false, cancelClicked, cancelHov, ThemePalette::AgedBronze);
        if (cancelClicked && !s_SplitPopup.WaitingForRelease)
        {
            cancelSplit = true;
        }

        // Escape cancels; clicking outside the popup (after initial release) cancels.
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            cancelSplit = true;
        }
        else if (!s_SplitPopup.WaitingForRelease &&
                 (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                  ImGui::IsMouseClicked(ImGuiMouseButton_Right)))
        {
            const ImVec2 m = ImGui::GetMousePos();
            const bool insidePopup =
                (m.x >= wPos.x && m.x <= wMax.x && m.y >= wPos.y && m.y <= wMax.y);
            if (!insidePopup && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
            {
                cancelSplit = true;
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);

    if (confirmSplit)
    {
        const int amount = std::max(1, std::min(s_SplitPopup.SplitAmount, maxCount));
        if (!g_Player->IsDead() && !g_ObjectInHand.Enabled && !g_Target.IsTargeting() &&
            !targetItem->Dragged && amount <= static_cast<int>(targetItem->Count))
        {
            g_Game.PickupItem(targetItem, amount, false);
            s_LastPickupFrame = ImGui::GetFrameCount();
        }
        s_SplitPopup.Open = false;
    }
    else if (cancelSplit)
    {
        s_SplitPopup.Open = false;
    }
}

void CollectContainerEntries(
    CGameItem *container,
    bool includeSubBags,
    std::vector<GridInventoryEntry> &outEntries,
    GridInventoryCollectStats *outStats)
{
    if (container == nullptr)
    {
        outEntries.clear();
        if (outStats != nullptr)
        {
            *outStats = GridInventoryCollectStats();
        }
        return;
    }
    GridInventory_CollectEntries(
        container->Serial,
        includeSubBags,
        WorldContainerChildProvider,
        nullptr,
        outEntries,
        outStats);
}

CursorDragState CaptureCursorDragState()
{
    CursorDragState state;
    state.Enabled = g_ObjectInHand.Enabled;
    state.Serial = g_ObjectInHand.Serial;
    state.Graphic = g_ObjectInHand.Graphic;
    state.Hue = g_ObjectInHand.Color;
    state.Count = g_ObjectInHand.Count;
    return state;
}

} // namespace

bool GridInventoryHud_IsOpen()
{
    return s_GridOpen;
}

void GridInventoryHud_SetOpen(bool open)
{
    s_GridOpen = open;
    if (!open)
    {
        s_HoveredSerial = 0;
        s_HoveredInfo = GridInventoryHoverInfo();
        s_SubBagScan = {};
        s_SlotPress = GridSlotPressState();
        s_SplitPopup.Open = false;
        s_ActiveResizeMask = GridResizeEdge_None;
        s_DraggingMove = false;
    }
}

void GridInventoryHud_Toggle()
{
    GridInventoryHud_SetOpen(!s_GridOpen);
}

uint32_t GridInventoryHud_GetHoveredSerial()
{
    return s_HoveredSerial;
}

bool GridInventoryHud_GetHoveredInfo(GridInventoryHoverInfo &outInfo)
{
    if (s_HoveredSerial == 0u || s_HoveredInfo.Serial == 0u)
    {
        return false;
    }
    outInfo = s_HoveredInfo;
    return true;
}

void GridInventoryHud_Reset()
{
    s_GridOpen = false;
    s_IncludeSubBags = true;
    s_SearchBuf[0] = '\0';
    s_CategoryFilter = ItemCategory::All;
    s_SortMode = GridSortMode::Name;
    s_ContainerStack.clear();
    s_SubBagScan = {};
    s_HoveredSerial = 0;
    s_HoveredInfo = GridInventoryHoverInfo();
    s_SlotPress = GridSlotPressState();
    s_SplitPopup = SplitPopupState();
    s_LastPickupFrame = -1;
    s_LastInventoryRevision = 0;
    s_HasWindowRect = false;
    s_ActiveResizeMask = GridResizeEdge_None;
    s_DraggingMove = false;
    s_TrimCache.clear();
}

void GridInventoryHud_Draw()
{
    s_HoveredSerial = 0;
    s_HoveredInfo = GridInventoryHoverInfo();

    if (!s_GridOpen || ImGui::GetCurrentContext() == nullptr || g_Player == nullptr || g_World == nullptr)
    {
        s_ActiveResizeMask = GridResizeEdge_None;
        s_DraggingMove = false;
        s_SlotPress = GridSlotPressState();
        s_SplitPopup.Open = false;
        return;
    }

    CGameItem *backpack = g_Player->FindLayer(OL_BACKPACK);
    if (backpack == nullptr)
    {
        return;
    }

    SyncContainerStack(backpack->Serial);
    const uint32_t activeContainerSerial = s_ContainerStack.back();
    CGameItem *activeContainer = g_World->FindWorldItem(activeContainerSerial);
    if (activeContainer == nullptr)
    {
        activeContainer = backpack;
        s_ContainerStack.clear();
        s_ContainerStack.push_back(backpack->Serial);
    }

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    ImGuiIO &io = ImGui::GetIO();
    io.ConfigWindowsResizeFromEdges = true;

    GridResizeConstraints constraints;
    constraints.MinW = kGridInventoryMinW;
    constraints.MinH = kGridInventoryMinH;
    constraints.ViewportX = viewport->WorkPos.x;
    constraints.ViewportY = viewport->WorkPos.y;
    constraints.ViewportW = viewport->WorkSize.x;
    constraints.ViewportH = viewport->WorkSize.y;
    constraints.ViewportMargin = kGridInventoryViewportMargin;
    constraints.MaxW = std::max(constraints.MinW, viewport->WorkSize.x - 2.0f * constraints.ViewportMargin);
    constraints.MaxH = std::max(constraints.MinH, viewport->WorkSize.y - 2.0f * constraints.ViewportMargin);

    // Zero-latency live update during active 4-edge/4-corner resize or titlebar move drag.
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        s_ActiveResizeMask = GridResizeEdge_None;
        s_DraggingMove = false;
    }

    bool geometryChangedThisFrame = false;
    if (s_HasWindowRect)
    {
        if (s_ActiveResizeMask != GridResizeEdge_None)
        {
            const ImVec2 mouseNow = ImGui::GetMousePos();
            const float dragDx = std::floor(mouseNow.x - s_ResizeStartMouse.x + 0.5f);
            const float dragDy = std::floor(mouseNow.y - s_ResizeStartMouse.y + 0.5f);
            s_WindowRect = GridInventory_ApplyResizeDrag(
                s_ResizeStartRect,
                s_ActiveResizeMask,
                dragDx,
                dragDy,
                constraints);
            geometryChangedThisFrame = true;
        }
        else if (s_DraggingMove)
        {
            const ImVec2 mouseNow = ImGui::GetMousePos();
            const float dragDx = std::floor(mouseNow.x - s_MoveStartMouse.x + 0.5f);
            const float dragDy = std::floor(mouseNow.y - s_MoveStartMouse.y + 0.5f);
            s_WindowRect = GridInventory_ApplyMoveDrag(
                s_MoveStartRect,
                dragDx,
                dragDy,
                constraints);
            geometryChangedThisFrame = true;
        }
        else
        {
            s_WindowRect = GridInventory_ClampWindowRect(s_WindowRect, constraints);
        }

        ImGui::SetNextWindowViewport(viewport->ID);
        ImGui::SetNextWindowPos(ImVec2(s_WindowRect.X, s_WindowRect.Y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(s_WindowRect.W, s_WindowRect.H), ImGuiCond_Always);
    }
    else
    {
        GridInventoryRect defRect;
        defRect.W = kGridInventoryDefaultW;
        defRect.H = kGridInventoryDefaultH;
        defRect.X = std::floor(viewport->WorkPos.x + viewport->WorkSize.x - defRect.W - 16.0f);
        defRect.Y = std::floor(viewport->WorkPos.y + 84.0f);
        defRect = GridInventory_ClampWindowRect(defRect, constraints);

        ImGui::SetNextWindowViewport(viewport->ID);
        ImGui::SetNextWindowPos(ImVec2(defRect.X, defRect.Y), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(defRect.W, defRect.H), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSizeConstraints(
            ImVec2(constraints.MinW, constraints.MinH),
            ImVec2(constraints.MaxW, constraints.MaxH));
    }

    // Custom ornate frameless chrome with dedicated 4-edge (6px) & 4-corner (12px) grips
    // and custom header move handle so ImGui never fights anchored edge clamping or paints
    // a generic corner grip over our Britannia corner filigree.
    const ImGuiWindowFlags winFlags = ImGuiWindowFlags_NoTitleBar |
                                      ImGuiWindowFlags_NoBackground |
                                      ImGuiWindowFlags_NoResize |
                                      ImGuiWindowFlags_NoMove |
                                      ImGuiWindowFlags_NoCollapse |
                                      ImGuiWindowFlags_NoScrollbar |
                                      ImGuiWindowFlags_NoScrollWithMouse |
                                      ImGuiWindowFlags_NoDocking |
                                      ImGuiWindowFlags_NoFocusOnAppearing |
                                      ImGuiWindowFlags_NoNav;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f);

    uint8_t hoveredResizeMask = GridResizeEdge_None;

    if (ImGui::Begin("Backpack##ModernGridInventory", &s_GridOpen, winFlags))
    {
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const ImVec2 winMax(winPos.x + winSize.x, winPos.y + winSize.y);

        if (!s_HasWindowRect)
        {
            GridInventoryRect loaded;
            loaded.X = winPos.x;
            loaded.Y = winPos.y;
            loaded.W = winSize.x;
            loaded.H = winSize.y;
            s_WindowRect = GridInventory_ClampWindowRect(loaded, constraints);
            s_HasWindowRect = true;
            ImGui::SetWindowPos(ImVec2(s_WindowRect.X, s_WindowRect.Y), ImGuiCond_Always);
            ImGui::SetWindowSize(ImVec2(s_WindowRect.W, s_WindowRect.H), ImGuiCond_Always);
        }
        else if (geometryChangedThisFrame)
        {
            // Marks ImGui .ini dirty so resized dimensions & position persist across restarts.
            ImGui::SetWindowPos(ImVec2(s_WindowRect.X, s_WindowRect.Y), ImGuiCond_Always);
            ImGui::SetWindowSize(ImVec2(s_WindowRect.W, s_WindowRect.H), ImGuiCond_Always);
        }

        ImDrawList *winDl = ImGui::GetWindowDrawList();

        // 0) Unified SOTA 2027 Britannia obsidian stonework & burnished brass panel chrome.
        DrawOrnatePanel(
            winDl,
            winPos,
            winMax,
            ThemePalette::BurnishedBrass,
            4.0f,
            /*withShadow=*/true,
            /*withFiligree=*/true,
            /*withFinials=*/true);

        // Track authoritative player inventory revision so silent 0x3C/0x25/0x1D/0x2E updates
        // immediately keep the active view and breadcrumb hierarchy in sync.
        const uint64_t invRevision = PlayerInventory_GetRevision();
        if (invRevision != s_LastInventoryRevision)
        {
            s_LastInventoryRevision = invRevision;
            SyncContainerStack(backpack->Serial);
            activeContainer = g_World->FindWorldItem(s_ContainerStack.back());
            if (activeContainer == nullptr)
            {
                activeContainer = backpack;
                s_ContainerStack.clear();
                s_ContainerStack.push_back(backpack->Serial);
            }
        }

        // Collect entries early so header subtitle & layout status strip know exact counts.
        std::vector<GridInventoryEntry> entries;
        GridInventoryCollectStats collectStats;
        CollectContainerEntries(activeContainer, s_IncludeSubBags, entries, &collectStats);
        const size_t rawEntryCount = entries.size();
        GridInventory_AggregateStackables(entries);
        std::vector<size_t> visibleIndices;
        GridInventory_FilterAndSort(entries, s_SearchBuf, s_CategoryFilter, s_SortMode, visibleIndices);

        const CursorDragState cursorState = CaptureCursorDragState();
        const bool targeting = g_Target.IsTargeting();
        const bool silentSync = PlayerInventory_HasSilentSync();

        // Advance user-initiated paced sub-bag scan ONLY on legacy servers without
        // Cap_SilentInventorySync (never pops classic bag gumps when silent sync is active).
        if (silentSync && s_SubBagScan.Active)
        {
            s_SubBagScan = {};
        }
        if (GridInventory_ShouldLegacyDoubleClickScan(silentSync, s_SubBagScan.Active))
        {
            bool pendingStillUnopened = false;
            if (s_SubBagScan.PendingSerial != 0u)
            {
                CGameItem *pendingBag = g_World->FindWorldItem(s_SubBagScan.PendingSerial);
                pendingStillUnopened =
                    (pendingBag != nullptr && !PlayerInventory_IsContainerSynced(pendingBag));
            }
            const bool canSendAction =
                (g_GameState == GS_GAME) && !g_Player->IsDead() && !cursorState.Enabled && !targeting;
            const uint32_t nextBagToOpen = GridInventory_StepSubBagScan(
                s_SubBagScan,
                activeContainer->Serial,
                collectStats.UnopenedSubBagSerials,
                pendingStillUnopened,
                canSendAction,
                g_Ticks);
            if (nextBagToOpen != 0u)
            {
                g_Game.DoubleClick(nextBagToOpen);
            }
        }

        const bool activeRootSynced = PlayerInventory_IsContainerSynced(activeContainer);
        const bool activeRootUnloaded = !activeRootSynced;
        const GridInventorySyncAction syncAction = GridInventory_ResolveSyncAction(
            silentSync, activeRootSynced, collectStats.UnopenedSubBags);
        const bool hasStatusStrip =
            (syncAction != GridInventorySyncAction::None) || s_SubBagScan.Active;

        const GridInventoryLayout layout =
            GridInventory_ComputeLayout(winSize.x, winSize.y, hasStatusStrip, 12.0f);

        // 1) Ornate Header Banner + Drag-to-Move + Close Button
        const float bannerHeight = 32.0f;
        const ImVec2 bannerMin(winPos.x + 2.0f, winPos.y + 2.0f);
        const ImVec2 bannerMax(winMax.x - 2.0f, winPos.y + bannerHeight);
        DrawOrnateHeaderBanner(winDl, bannerMin, bannerMax, ThemePalette::BurnishedBrass);

        const float bannerMidY = (bannerMin.y + bannerMax.y) * 0.5f;
        DrawOrnateMedallion(
            winDl,
            ImVec2(winPos.x + 21.0f, bannerMidY),
            5.5f,
            ThemePalette::TarnishedGold,
            ThemePalette::FiligreeGold,
            false);

        std::string headerTitle = "Backpack";
        if (s_ContainerStack.size() > 1u)
        {
            std::string dummyOpl;
            ResolveItemNameAndOpl(activeContainer, headerTitle, dummyOpl);
            if (headerTitle.empty())
            {
                headerTitle = "Container";
            }
        }

        // Close button inset from TR corner grip (12px) and top edge grip (6px).
        const float closeSize = 20.0f;
        const ImVec2 closeMin(winMax.x - closeSize - 14.0f, winPos.y + 7.0f);
        const ImVec2 closeMax(closeMin.x + closeSize, closeMin.y + closeSize);

        // Title text clipped cleanly left of the close button.
        const float titleX = winPos.x + 33.0f;
        const ImVec2 titleTextSz = ImGui::CalcTextSize(headerTitle.c_str());
        const float titleY = std::floor(bannerMidY - titleTextSz.y * 0.5f);
        winDl->PushClipRect(
            ImVec2(titleX, bannerMin.y + 2.0f),
            ImVec2(std::max(titleX + 20.0f, closeMin.x - 8.0f), bannerMax.y - 2.0f),
            true);
        winDl->AddText(ImVec2(titleX + 1.0f, titleY + 1.0f), ThemePalette::TextShadow, headerTitle.c_str());
        winDl->AddText(ImVec2(titleX, titleY), ThemePalette::IvoryTitle, headerTitle.c_str());
        winDl->PopClipRect();

        // Close button interaction + sculpted brass X glyph.
        ImGui::SetCursorScreenPos(closeMin);
        if (ImGui::InvisibleButton("##GridInvClose", ImVec2(closeSize, closeSize)))
        {
            GridInventoryHud_SetOpen(false);
        }
        const bool closeHovered = ImGui::IsItemHovered();
        const bool closeActive = ImGui::IsItemActive();
        const ImU32 closeBg = closeActive
                                  ? IM_COL32(110, 34, 30, 240)
                                  : (closeHovered ? IM_COL32(72, 30, 26, 232) : IM_COL32(22, 18, 16, 180));
        const ImU32 closeRim = closeHovered ? ThemePalette::HighlightGild : ThemePalette::AgedBronzeDim;
        const ImU32 closeGlyph = closeHovered ? ThemePalette::HighlightGild : ThemePalette::WarmParchment;
        winDl->AddRectFilled(closeMin, closeMax, closeBg, 3.0f);
        winDl->AddRect(closeMin, closeMax, closeRim, 3.0f, 1.1f);
        const float xPad = 5.5f;
        winDl->AddLine(
            ImVec2(closeMin.x + xPad, closeMin.y + xPad),
            ImVec2(closeMax.x - xPad, closeMax.y - xPad),
            closeGlyph,
            1.6f);
        winDl->AddLine(
            ImVec2(closeMax.x - xPad, closeMin.y + xPad),
            ImVec2(closeMin.x + xPad, closeMax.y - xPad),
            closeGlyph,
            1.6f);

        // Header drag-to-move zone strictly inside top 6px edge and 12px left corner.
        const ImVec2 moveMin(winPos.x + kGridInventoryCornerGripSize, winPos.y + kGridInventoryEdgeGripThickness);
        const float moveW = std::max(16.0f, closeMin.x - 4.0f - moveMin.x);
        const float moveH = std::max(12.0f, bannerMax.y - moveMin.y);
        ImGui::SetCursorScreenPos(moveMin);
        ImGui::InvisibleButton("##GridInvHeaderMove", ImVec2(moveW, moveH));
        if (!cursorState.Enabled && !s_SplitPopup.Open && s_ActiveResizeMask == GridResizeEdge_None && ImGui::IsItemActivated())
        {
            s_DraggingMove = true;
            s_MoveStartRect = s_WindowRect;
            s_MoveStartMouse = ImGui::GetMousePos();
        }
        if (s_DraggingMove)
        {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        }

        // Start interior content below the ornate header banner.
        const float contentLeft = winPos.x + 12.0f;
        const float contentRight = winMax.x - 12.0f;
        const float contentAvailW = std::max(120.0f, contentRight - contentLeft);
        ImGui::SetCursorScreenPos(ImVec2(contentLeft, bannerMax.y + 6.0f));

        // 2) Responsive Toolbar Row: Breadcrumbs + All Bags / This Bag + Classic Bag
        const float btnH = 21.0f;
        float crumbRowX = 0.0f;

        if (s_ContainerStack.size() > 1u)
        {
            const float upW = std::ceil(ImGui::CalcTextSize("< Up").x + 14.0f);
            bool clickedUp = false;
            bool hoveredUp = false;
            DrawOrnateSmallButton(
                winDl, "##GridInvUp", "< Up", upW, btnH, false, clickedUp, hoveredUp);
            if (clickedUp)
            {
                s_ContainerStack.pop_back();
                s_SplitPopup.Open = false;
            }
            crumbRowX += upW + 4.0f;
        }

        const bool sameFrameAsPickup = (ImGui::GetFrameCount() == s_LastPickupFrame);
        for (size_t crumbIdx = 0; crumbIdx < s_ContainerStack.size(); ++crumbIdx)
        {
            if (crumbIdx > 0u || s_ContainerStack.size() > 1u)
            {
                ImGui::SameLine(0.0f, 3.0f);
            }
            if (crumbIdx > 0u)
            {
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(ColorU32ToVec4Grid(ThemePalette::AgedBronze), ">");
                ImGui::SameLine(0.0f, 3.0f);
                crumbRowX += 14.0f;
            }
            const uint32_t crumbSerial = s_ContainerStack[crumbIdx];
            std::string crumbLabel = "Backpack";
            if (crumbIdx > 0u)
            {
                CGameItem *crumbItem = g_World->FindWorldItem(crumbSerial);
                std::string dummyOpl;
                ResolveItemNameAndOpl(crumbItem, crumbLabel, dummyOpl);
                const size_t maxCrumbChars = layout.ToolbarStacked ? 12u : 16u;
                if (crumbLabel.size() > maxCrumbChars)
                {
                    crumbLabel.resize(maxCrumbChars - 1u);
                    crumbLabel.push_back('.');
                }
            }
            const float crumbW = std::ceil(ImGui::CalcTextSize(crumbLabel.c_str()).x + 14.0f);
            const bool isActiveCrumb = (crumbIdx + 1u == s_ContainerStack.size());

            // Wrap breadcrumbs cleanly if deep nesting would overflow narrow width.
            if (crumbIdx > 0u && (crumbRowX + crumbW) > contentAvailW)
            {
                ImGui::NewLine();
                ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
                crumbRowX = 0.0f;
            }

            ImGui::PushID(static_cast<int>(crumbIdx));
            const ImVec2 crumbMin = ImGui::GetCursorScreenPos();
            const float effCrumbW = std::min(crumbW, contentAvailW);
            const ImVec2 crumbMax(crumbMin.x + effCrumbW, crumbMin.y + btnH);
            const bool clickedCrumb = ImGui::InvisibleButton("##crumb", ImVec2(effCrumbW, btnH));
            const ImGuiHoveredFlags crumbHoverFlags =
                cursorState.Enabled ? ImGuiHoveredFlags_AllowWhenBlockedByActiveItem
                                    : ImGuiHoveredFlags_None;
            const bool hoveredCrumb = ImGui::IsItemHovered(crumbHoverFlags);
            const bool canDropOnCrumb =
                cursorState.Enabled && !sameFrameAsPickup && !g_Player->IsDead() &&
                GridInventory_CanDropIntoContainer(cursorState, crumbSerial) &&
                !IsInsideContainerHierarchy(crumbSerial, cursorState.Serial);
            DrawOrnateTab(
                winDl,
                crumbMin,
                crumbMax,
                crumbLabel.c_str(),
                isActiveCrumb || (hoveredCrumb && canDropOnCrumb),
                hoveredCrumb,
                (hoveredCrumb && canDropOnCrumb) ? ThemePalette::HighlightGild : ThemePalette::FiligreeGold);

            if (hoveredCrumb && canDropOnCrumb &&
                (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                 ImGui::IsMouseReleased(ImGuiMouseButton_Left)))
            {
                g_Game.DropItem(static_cast<int>(crumbSerial), 0xFFFF, 0xFFFF, 0);
            }
            else if (clickedCrumb && !cursorState.Enabled)
            {
                s_ContainerStack.resize(crumbIdx + 1u);
                s_SplitPopup.Open = false;
            }
            ImGui::PopID();
            crumbRowX += crumbW + 4.0f;
        }

        const char *scopeLabel = s_IncludeSubBags ? "All Bags" : "This Bag";
        const float scopeBtnW = std::ceil(ImGui::CalcTextSize(scopeLabel).x + 16.0f);
        const float classicBtnW = std::ceil(ImGui::CalcTextSize("Classic Bag").x + 16.0f);
        const float actionGroupW = scopeBtnW + 4.0f + classicBtnW;

        // Sleek 1-row toolbar when wide enough and breadcrumbs fit; cleanly wraps to 2 rows when < 380px.
        const bool placeActionsInline =
            !layout.ToolbarStacked && (crumbRowX + actionGroupW + 8.0f <= contentAvailW);
        if (placeActionsInline)
        {
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(
                ImVec2(contentRight - actionGroupW, ImGui::GetCursorScreenPos().y));
        }
        else
        {
            ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
        }

        bool scopeClicked = false;
        bool scopeHovered = false;
        DrawOrnateSmallButton(
            winDl,
            "##GridInvScope",
            scopeLabel,
            scopeBtnW,
            btnH,
            s_IncludeSubBags,
            scopeClicked,
            scopeHovered,
            ThemePalette::FiligreeGold);
        if (scopeClicked)
        {
            s_IncludeSubBags = !s_IncludeSubBags;
        }
        if (scopeHovered)
        {
            DrawOrnateStyledTooltipText(
                s_IncludeSubBags
                    ? "Showing items from this bag and all nested sub-bags. Click for this bag only."
                    : "Showing direct items in this bag only. Click to include nested sub-bags.");
        }

        ImGui::SameLine(0.0f, 4.0f);
        bool classicClicked = false;
        bool classicHovered = false;
        DrawOrnateSmallButton(
            winDl,
            "##GridInvClassic",
            "Classic Bag",
            classicBtnW,
            btnH,
            false,
            classicClicked,
            classicHovered,
            ThemePalette::BurnishedBrass);
        if (classicClicked)
        {
            if (activeContainer->Serial == backpack->Serial)
            {
                g_Game.OpenBackpack();
            }
            else
            {
                g_Game.DoubleClick(activeContainer->Serial);
            }
        }
        if (classicHovered)
        {
            DrawOrnateStyledTooltipText("Open the classic UO container gump.");
        }

        // 3) Responsive Search & Sort row (stretches dynamically, never overflows).
        ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y + 1.0f));
        const float sortW = layout.SortComboWidth;
        const float searchGap = 6.0f;
        const bool hasSearchText = (s_SearchBuf[0] != '\0');
        const float clearBtnW = hasSearchText ? 22.0f : 0.0f;
        const float clearGap = hasSearchText ? 4.0f : 0.0f;
        const float searchW = std::max(64.0f, contentAvailW - sortW - searchGap - clearBtnW - clearGap);
        ImGui::SetNextItemWidth(searchW);
        ImGui::InputTextWithHint("##GridInvSearch", "Search items...", s_SearchBuf, sizeof(s_SearchBuf));
        if (hasSearchText)
        {
            ImGui::SameLine(0.0f, clearGap);
            bool clearClicked = false;
            bool clearHovered = false;
            DrawOrnateSmallButton(
                winDl,
                "##GridInvClearSearch",
                "x",
                clearBtnW,
                ImGui::GetFrameHeight(),
                false,
                clearClicked,
                clearHovered,
                ThemePalette::AgedBronze);
            if (clearClicked)
            {
                s_SearchBuf[0] = '\0';
            }
            if (clearHovered)
            {
                DrawOrnateStyledTooltipText("Clear search filter");
            }
        }
        ImGui::SameLine(0.0f, searchGap);
        ImGui::SetNextItemWidth(sortW);
        static const char *const kSortLabels[] = { "Name", "Category", "Weight", "Hue" };
        int sortVal = static_cast<int>(s_SortMode);
        if (ImGui::Combo("##GridInvSort", &sortVal, kSortLabels, 4))
        {
            s_SortMode = static_cast<GridSortMode>(sortVal);
        }

        // 4) Responsive Flow-Wrapping Ornate Category Pills (never clips off right edge).
        static const ItemCategory kFilterChips[] = {
            ItemCategory::All,
            ItemCategory::Gear,
            ItemCategory::Reagents,
            ItemCategory::Potions,
            ItemCategory::Scrolls,
            ItemCategory::Quest,
            ItemCategory::Misc
        };
        const size_t chipCount = sizeof(kFilterChips) / sizeof(kFilterChips[0]);
        const float chipH = 22.0f;
        const float chipGap = 4.0f;
        float chipRowX = 0.0f;

        ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y + 1.0f));
        for (size_t c = 0; c < chipCount; ++c)
        {
            const char *chipLabel = GridInventory_CategoryLabel(kFilterChips[c]);
            const float chipW = std::min(
                contentAvailW, std::ceil(ImGui::CalcTextSize(chipLabel).x + 15.0f));
            if (c > 0u)
            {
                if (chipRowX > 0.0f && (chipRowX + chipGap + chipW) <= contentAvailW)
                {
                    ImGui::SameLine(0.0f, chipGap);
                    chipRowX += chipGap;
                }
                else
                {
                    ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
                    chipRowX = 0.0f;
                }
            }
            const bool selected = (s_CategoryFilter == kFilterChips[c]);
            ImGui::PushID(static_cast<int>(c));
            bool chipClicked = false;
            bool chipHovered = false;
            DrawOrnateSmallButton(
                winDl,
                "##catChip",
                chipLabel,
                chipW,
                chipH,
                selected,
                chipClicked,
                chipHovered,
                ThemePalette::FiligreeGold);
            if (chipClicked)
            {
                s_CategoryFilter = kFilterChips[c];
            }
            ImGui::PopID();
            chipRowX += chipW;
        }

        // Optional compact status strip for unloaded root container or unsynced sub-bags.
        if (hasStatusStrip)
        {
            ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y + 2.0f));
            if (silentSync)
            {
                const float resyncBtnW = std::ceil(ImGui::CalcTextSize("Resync").x + 14.0f);
                ImGui::AlignTextToFramePadding();
                if (activeRootUnloaded)
                {
                    ImGui::TextColored(
                        ColorU32ToVec4Grid(ThemePalette::WarmAmberAccent),
                        layout.ToolbarStacked ? "Syncing bag..." : "Syncing container contents...");
                }
                else
                {
                    ImGui::TextColored(
                        ColorU32ToVec4Grid(ThemePalette::StatValueGold),
                        "%u unsynced sub-bag%s",
                        static_cast<unsigned>(collectStats.UnopenedSubBags),
                        collectStats.UnopenedSubBags == 1u ? "" : "s");
                }
                if (ImGui::GetContentRegionAvail().x > resyncBtnW + 10.0f)
                {
                    ImGui::SameLine(0.0f, 8.0f);
                }
                bool resyncClicked = false;
                bool resyncHovered = false;
                DrawOrnateSmallButton(
                    winDl,
                    "##GridInvSilentResync",
                    "Resync",
                    resyncBtnW,
                    btnH,
                    false,
                    resyncClicked,
                    resyncHovered,
                    ThemePalette::FiligreeGold);
                if (resyncClicked)
                {
                    PlayerInventory_RequestSilentSync(activeRootUnloaded ? activeContainer->Serial : 0u);
                }
                if (resyncHovered)
                {
                    DrawOrnateStyledTooltipText(
                        "Silently refresh your backpack and nested bags without opening classic bag windows.\n"
                        "Locked or trapped containers are skipped for safety.");
                }
            }
            else if (activeRootUnloaded)
            {
                const float loadBtnW = std::ceil(ImGui::CalcTextSize("Load Bag").x + 14.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(
                    ColorU32ToVec4Grid(ThemePalette::WarmAmberAccent),
                    layout.ToolbarStacked ? "Bag not loaded." : "Bag contents not loaded yet.");
                if (ImGui::GetContentRegionAvail().x > loadBtnW + 10.0f)
                {
                    ImGui::SameLine(0.0f, 8.0f);
                }
                bool loadClicked = false;
                bool loadHovered = false;
                DrawOrnateSmallButton(
                    winDl, "##GridInvLoadBag", "Load Bag", loadBtnW, btnH, false, loadClicked, loadHovered);
                if (loadClicked)
                {
                    g_Game.DoubleClick(activeContainer->Serial);
                }
                if (loadHovered)
                {
                    DrawOrnateStyledTooltipText("Request this container's contents from the server.");
                }
            }
            else if (s_SubBagScan.Active)
            {
                const float stopBtnW = std::ceil(ImGui::CalcTextSize("Stop").x + 14.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(
                    ColorU32ToVec4Grid(ThemePalette::WarmAmberAccent),
                    "Scanning sub-bags... (%u left)",
                    static_cast<unsigned>(collectStats.UnopenedSubBags));
                ImGui::SameLine(0.0f, 8.0f);
                bool stopClicked = false;
                bool stopHovered = false;
                DrawOrnateSmallButton(
                    winDl, "##GridInvStopScan", "Stop", stopBtnW, btnH, true, stopClicked, stopHovered, ThemePalette::CrimsonAccent);
                if (stopClicked)
                {
                    s_SubBagScan = {};
                }
            }
            else if (collectStats.UnopenedSubBags > 0u)
            {
                const float scanBtnW = std::ceil(ImGui::CalcTextSize("Scan Bags").x + 14.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(
                    ColorU32ToVec4Grid(ThemePalette::StatValueGold),
                    "%u unopened sub-bag%s",
                    static_cast<unsigned>(collectStats.UnopenedSubBags),
                    collectStats.UnopenedSubBags == 1u ? "" : "s");
                ImGui::SameLine(0.0f, 8.0f);
                bool scanClicked = false;
                bool scanHovered = false;
                DrawOrnateSmallButton(
                    winDl,
                    "##GridInvScanBags",
                    "Scan Bags",
                    scanBtnW,
                    btnH,
                    false,
                    scanClicked,
                    scanHovered,
                    ThemePalette::WarmAmberAccent);
                if (scanClicked)
                {
                    s_SubBagScan = {};
                    s_SubBagScan.Active = true;
                    s_SubBagScan.RootSerial = activeContainer->Serial;
                }
                if (scanHovered)
                {
                    DrawOrnateStyledTooltipText(
                        "Open unopened sub-bags one by one so their contents load into the inventory.\n"
                        "Skips spellbooks, runebooks, key rings, kegs, and trapped pouches.");
                }
            }
        }

        // Ornate ── ◆ ── divider separating header chrome from the scrollable grid.
        ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
        OrnateSeparator(ThemePalette::BurnishedBrass, 4.0f);

        // 5) Scrollable dynamic grid region taking exact remaining vertical space above sticky footer.
        const float lineH = ImGui::GetTextLineHeight();
        const float footerDividerH = 10.0f;
        const float footerTextH = layout.CompactFooter ? (lineH * 2.0f + 5.0f) : (lineH + 4.0f);
        const float footerReserve = footerDividerH + footerTextH + 8.0f;
        const float gridHeight = std::max(64.0f, (winMax.y - 10.0f) - ImGui::GetCursorScreenPos().y - footerReserve);

        std::string hoveredProvenanceHint;

        ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ColorU32ToVec4Grid(IM_COL32(8, 7, 7, 130)));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(kGridInventorySlotGap, kGridInventorySlotGap));
        if (ImGui::BeginChild("##GridInvCells", ImVec2(contentAvailW, gridHeight), false))
        {
            const float regionW = ImGui::GetContentRegionAvail().x;
            int cols = kGridInventoryMinColumns;
            float slotSize = kGridInventorySlotSize;
            float gridTotalW = 0.0f;
            float gridOffsetX = 0.0f;
            GridInventory_ComputeGridMetrics(regionW, cols, slotSize, gridTotalW, gridOffsetX);

            ImDrawList *dl = ImGui::GetWindowDrawList();
            bool clickedAnyCell = false;
            const bool allowSlotInteraction = !s_SplitPopup.Open;
            const bool leftMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
            const ImVec2 mouseNow = ImGui::GetMousePos();
            const uint32_t longPressDelayMs = ResolveLongPressDelayMs();

            if (!leftMouseDown || cursorState.Enabled || targeting || g_Player->IsDead() ||
                s_SplitPopup.Open || s_ActiveResizeMask != GridResizeEdge_None || s_DraggingMove)
            {
                s_SlotPress = GridSlotPressState();
            }

            if (visibleIndices.empty())
            {
                ImGui::Dummy(ImVec2(1.0f, 6.0f));
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6.0f);
                ImGui::TextColored(
                    ColorU32ToVec4Grid(ThemePalette::MutedAshText),
                    "%s",
                    entries.empty() ? "This container is empty." : "No items match the current filter.");
            }
            else
            {
                const float baseCursorX = ImGui::GetCursorPosX();
                for (size_t idx = 0; idx < visibleIndices.size(); ++idx)
                {
                    const GridInventoryEntry &entry = entries[visibleIndices[idx]];
                    const int col = static_cast<int>(idx % static_cast<size_t>(cols));
                    if (col == 0)
                    {
                        if (gridOffsetX > 0.0f)
                        {
                            ImGui::SetCursorPosX(baseCursorX + gridOffsetX);
                        }
                    }
                    else
                    {
                        ImGui::SameLine(0.0f, kGridInventorySlotGap);
                    }

                    ImGui::PushID(static_cast<int>(entry.Serial));
                    const ImVec2 pMin = ImGui::GetCursorScreenPos();
                    const ImVec2 pMax(pMin.x + slotSize, pMin.y + slotSize);

                    ImGui::InvisibleButton("##slot", ImVec2(slotSize, slotSize));
                    const ImGuiHoveredFlags hoverFlags =
                        cursorState.Enabled ? ImGuiHoveredFlags_AllowWhenBlockedByActiveItem
                                            : ImGuiHoveredFlags_None;
                    const bool hovered =
                        allowSlotInteraction &&
                        (s_ActiveResizeMask == GridResizeEdge_None) && !s_DraggingMove &&
                        ImGui::IsItemHovered(hoverFlags);
                    const bool active = allowSlotInteraction && ImGui::IsItemActive();

                    if (hovered)
                    {
                        s_HoveredSerial = entry.Serial;
                        s_HoveredInfo.Serial = entry.Serial;
                        s_HoveredInfo.TotalCount = entry.Count;
                        s_HoveredInfo.IsAggregated = (entry.StackSources.size() > 1u);
                        s_HoveredInfo.NestDepth = entry.NestDepth;
                        s_HoveredInfo.ContainerPath = entry.ContainerPath;
                        s_HoveredInfo.StackSources = entry.StackSources;

                        if (entry.StackSources.size() > 1u && !entry.ContainerPath.empty())
                        {
                            hoveredProvenanceHint = "Across " + entry.ContainerPath;
                        }
                        else if (entry.NestDepth > 0u && !entry.ContainerPath.empty())
                        {
                            hoveredProvenanceHint = "Bag: " + entry.ContainerPath;
                        }
                        else if (entry.IsContainer && !entry.ContainerOpened && entry.ChildCount == 0u)
                        {
                            hoveredProvenanceHint = silentSync
                                ? "Unsynced or locked bag — double-click to inspect"
                                : "Unopened bag — double-click to open";
                        }
                    }

                    // Recessed carved leather/slate well via unified HudTheme.
                    ImU32 slotAccent = 0u;
                    if (entry.IsContainer)
                    {
                        const bool unopenedBag = (!entry.ContainerOpened && entry.ChildCount == 0u);
                        slotAccent = unopenedBag ? ThemePalette::WarmAmberAccent : ThemePalette::BurnishedBrass;
                    }
                    else if (entry.Category == ItemCategory::Quest)
                    {
                        slotAccent = ThemePalette::RelicViolet;
                    }
                    else if (GridInventory_IsGoldGraphic(entry.Graphic))
                    {
                        slotAccent = ThemePalette::StatValueGold;
                    }

                    DrawOrnateSlotWell(
                        dl, pMin, pMax, slotAccent, hovered, active, /*selected=*/false, 3.0f);

                    // Strict 1:1 native UO static art icon centered inside the fixed slot well.
                    const uint16_t drawGraphic =
                        (entry.DrawGraphic != 0u) ? entry.DrawGraphic : entry.Graphic;
                    GridIconFitRect fitRect;
                    const ImTextureRef thumb = AcquireCrispItemThumb(
                        drawGraphic, entry.Hue, entry.PartialHue, slotSize, kGridInventoryIconPadding, fitRect);
                    DrawNativeItemIcon(dl, thumb, pMin, pMax, fitRect, entry.DoubleDraw);

                    // Container corner indicator ("+" loaded, "?" unopened) or nested/merged corner gem.
                    if (entry.IsContainer)
                    {
                        const bool unopenedBag = (!entry.ContainerOpened && entry.ChildCount == 0u);
                        const ImVec2 tagMin(pMin.x + 2.0f, pMin.y + 2.0f);
                        const ImVec2 tagMax(pMin.x + 14.0f, pMin.y + 14.0f);
                        dl->AddRectFilled(tagMin, tagMax, IM_COL32(10, 8, 7, 215), 2.0f);
                        dl->AddRect(
                            tagMin,
                            tagMax,
                            unopenedBag ? ThemePalette::WarmAmberAccent : ThemePalette::AgedBronze,
                            2.0f,
                            1.0f);
                        const char *tagTxt = unopenedBag ? "?" : "+";
                        const ImVec2 tagTxtSz = ImGui::CalcTextSize(tagTxt);
                        const ImVec2 tagTxtPos(
                            std::floor((tagMin.x + tagMax.x - tagTxtSz.x) * 0.5f),
                            std::floor((tagMin.y + tagMax.y - tagTxtSz.y) * 0.5f));
                        dl->AddText(
                            tagTxtPos,
                            unopenedBag ? ThemePalette::HighlightGild : ThemePalette::FiligreeGold,
                            tagTxt);
                    }
                    else if (entry.StackSources.size() > 1u || entry.NestDepth > 0u)
                    {
                        // Subtle nested-bag / multi-bag merged corner diamond indicator.
                        const float cx = pMin.x + 6.5f;
                        const float cy = pMin.y + 6.5f;
                        const ImVec2 dTop(cx, cy - 3.0f);
                        const ImVec2 dRight(cx + 3.0f, cy);
                        const ImVec2 dBot(cx, cy + 3.0f);
                        const ImVec2 dLeft(cx - 3.0f, cy);
                        const ImU32 gemCol = (entry.StackSources.size() > 1u)
                                                 ? ThemePalette::HighlightGild
                                                 : ThemePalette::FiligreeGold;
                        dl->AddQuadFilled(dTop, dRight, dBot, dLeft, gemCol);
                        dl->AddQuad(dTop, dRight, dBot, dLeft, ThemePalette::WroughtIron, 1.0f);
                    }

                    // Crisp dark-stone quantity pill in bottom-right corner.
                    if (entry.Count > 1u)
                    {
                        char cntBuf[16] = {};
                        GridInventory_FormatStackCount(entry.Count, cntBuf, sizeof(cntBuf));
                        DrawOrnateQuantityPill(dl, pMax, cntBuf, ThemePalette::BrightGold);
                    }

                    // Subtle gilded long-press hold-charge bar on splittable stacks.
                    if (s_SlotPress.Serial == entry.Serial && !s_SlotPress.Triggered &&
                        s_SlotPress.IsStackable && s_SlotPress.MaxSingleStackCount > 1u &&
                        !io.KeyShift && leftMouseDown)
                    {
                        const uint32_t heldMs = g_Ticks - s_SlotPress.StartTicks;
                        if (heldMs >= 70u && longPressDelayMs > 70u)
                        {
                            const float frac = ClampFloat(
                                static_cast<float>(heldMs - 70u) /
                                    static_cast<float>(longPressDelayMs - 70u),
                                0.0f,
                                1.0f);
                            const float barW = std::max(2.0f, (slotSize - 6.0f) * frac);
                            dl->AddRectFilled(
                                ImVec2(pMin.x + 3.0f, pMax.y - 3.5f),
                                ImVec2(pMin.x + 3.0f + barW, pMax.y - 1.5f),
                                ThemePalette::HighlightGild,
                                1.0f);
                        }
                    }

                    // Drag-and-drop (supports containers, matching stacks, and spellbooks/runebooks).
                    if (hovered && cursorState.Enabled && !sameFrameAsPickup && !g_Player->IsDead() &&
                        (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                         ImGui::IsMouseReleased(ImGuiMouseButton_Left)))
                    {
                        clickedAnyCell = true;
                        const uint32_t dropTarget =
                            GridInventory_ResolveDropTarget(cursorState, entry, activeContainer->Serial);
                        if (GridInventory_CanDropIntoContainer(cursorState, dropTarget) &&
                            !IsInsideContainerHierarchy(dropTarget, cursorState.Serial))
                        {
                            g_Game.DropItem(static_cast<int>(dropTarget), 0xFFFF, 0xFFFF, 0);
                        }
                    }
                    else if (hovered && !cursorState.Enabled && targeting &&
                             ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                    {
                        clickedAnyCell = true;
                        g_Target.SendTargetObject(static_cast<int>(entry.Serial));
                    }

                    if (hovered && allowSlotInteraction && !cursorState.Enabled && !targeting &&
                        !g_Player->IsDead() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                    {
                        clickedAnyCell = true;
                        s_SlotPress.Triggered = true;
                        if (entry.IsContainer)
                        {
                            NavigateToContainer(backpack->Serial, entry.Serial);
                            CGameItem *subBag = g_World->FindWorldItem(entry.Serial);
                            if (subBag != nullptr && !PlayerInventory_IsContainerSynced(subBag))
                            {
                                if (silentSync)
                                {
                                    PlayerInventory_RequestSilentSync(entry.Serial);
                                }
                                else
                                {
                                    g_Game.DoubleClick(entry.Serial);
                                }
                            }
                        }
                        else if (io.KeyAlt && entry.IsStackable && entry.MaxSingleStackCount > 1u)
                        {
                            OpenSplitPopupForEntry(entry, mouseNow, /*fromLongPressOrDrag=*/false);
                        }
                        else
                        {
                            g_Game.DoubleClick(entry.Serial);
                        }
                    }

                    // Classic UO long-press & drag parity:
                    // Hold LMB (>= DoubleClickDelay) or drag (>= 5px) on a stackable item with count > 1
                    // opens the ornate Split Stack popup; hold Shift to pick up the entire stack immediately.
                    if (allowSlotInteraction && !cursorState.Enabled && !targeting && !g_Player->IsDead() &&
                        s_ActiveResizeMask == GridResizeEdge_None && !s_DraggingMove)
                    {
                        if (ImGui::IsItemActivated())
                        {
                            s_SlotPress = GridSlotPressState();
                            s_SlotPress.Serial = entry.Serial;
                            s_SlotPress.IsStackable = entry.IsStackable;
                            s_SlotPress.MaxSingleStackCount = entry.MaxSingleStackCount;
                            s_SlotPress.StartTicks = g_Ticks;
                            s_SlotPress.StartMouseX = mouseNow.x;
                            s_SlotPress.StartMouseY = mouseNow.y;
                            s_SlotPress.Triggered = false;
                        }

                        if (s_SlotPress.Serial == entry.Serial && !s_SlotPress.Triggered)
                        {
                            const GridSlotPressAction pressAction = GridInventory_EvaluateSlotPress(
                                s_SlotPress,
                                g_Ticks,
                                mouseNow.x,
                                mouseNow.y,
                                leftMouseDown,
                                io.KeyShift,
                                longPressDelayMs,
                                5.0f);

                            if (pressAction == GridSlotPressAction::OpenSplit)
                            {
                                OpenSplitPopupForEntry(entry, mouseNow, /*fromLongPressOrDrag=*/true);
                            }
                            else if (pressAction == GridSlotPressAction::PickupWhole)
                            {
                                CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                                if (worldItem != nullptr && !worldItem->Dragged)
                                {
                                    g_Game.PickupItem(worldItem, 0, false);
                                    s_LastPickupFrame = ImGui::GetFrameCount();
                                }
                            }
                        }
                    }

                    if (!cursorState.Enabled && !targeting && allowSlotInteraction &&
                        ImGui::BeginPopupContextItem("##cellCtx"))
                    {
                        const bool canAct = !g_Player->IsDead();
                        if (ImGui::MenuItem(entry.IsContainer ? "Open Container" : "Use Item", nullptr, false, canAct || entry.IsContainer))
                        {
                            if (entry.IsContainer)
                            {
                                NavigateToContainer(backpack->Serial, entry.Serial);
                                CGameItem *subBag = g_World->FindWorldItem(entry.Serial);
                                if (subBag != nullptr && !PlayerInventory_IsContainerSynced(subBag))
                                {
                                    if (silentSync)
                                    {
                                        PlayerInventory_RequestSilentSync(entry.Serial);
                                    }
                                    else if (canAct)
                                    {
                                        g_Game.DoubleClick(entry.Serial);
                                    }
                                }
                            }
                            else if (canAct)
                            {
                                g_Game.DoubleClick(entry.Serial);
                            }
                        }
                        if (!entry.IsContainer && entry.Layer >= 1u && entry.Layer <= 24u &&
                            entry.Layer != kLayerBackpack &&
                            ImGui::MenuItem("Equip", nullptr, false, canAct && !cursorState.Enabled))
                        {
                            g_Assistant.MoveEquip(entry.Serial, entry.Layer, g_PlayerSerial);
                        }
                        char pickupLabel[48] = "Pick Up";
                        if (entry.StackSources.size() > 1u)
                        {
                            std::snprintf(
                                pickupLabel,
                                sizeof(pickupLabel),
                                "Pick Up Stack (%u)",
                                static_cast<unsigned>(entry.MaxSingleStackCount));
                        }
                        if (ImGui::MenuItem(pickupLabel, nullptr, false, canAct && !cursorState.Enabled))
                        {
                            CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                            if (worldItem != nullptr && !worldItem->Dragged)
                            {
                                g_Game.PickupItem(worldItem, 0, false);
                                s_LastPickupFrame = ImGui::GetFrameCount();
                            }
                        }
                        if (!entry.IsContainer && entry.IsStackable && entry.MaxSingleStackCount > 1u &&
                            ImGui::MenuItem("Split Stack...", nullptr, false, canAct && !cursorState.Enabled))
                        {
                            OpenSplitPopupForEntry(entry, mouseNow, /*fromLongPressOrDrag=*/false);
                        }
                        if (!entry.IsContainer && entry.StackSources.size() > 1u)
                        {
                            if (ImGui::BeginMenu("Containing Bags"))
                            {
                                for (size_t s = 0; s < entry.StackSources.size(); ++s)
                                {
                                    const GridInventoryStackSource &src = entry.StackSources[s];
                                    if (src.ParentSerial == 0u)
                                    {
                                        continue;
                                    }
                                    char bagItemLabel[96] = {};
                                    const char *bagName = src.ContainerPath.empty()
                                                              ? "Current Bag"
                                                              : src.ContainerPath.c_str();
                                    std::snprintf(
                                        bagItemLabel,
                                        sizeof(bagItemLabel),
                                        "%s (%u)##srcBag%u",
                                        bagName,
                                        static_cast<unsigned>(src.Count),
                                        static_cast<unsigned>(s));
                                    if (ImGui::MenuItem(bagItemLabel))
                                    {
                                        NavigateToContainer(backpack->Serial, src.ParentSerial);
                                    }
                                }
                                ImGui::EndMenu();
                            }
                        }
                        else if (!entry.IsContainer && entry.NestDepth > 0u && entry.ParentSerial != 0u &&
                                 ImGui::MenuItem("Open Containing Bag"))
                        {
                            NavigateToContainer(backpack->Serial, entry.ParentSerial);
                        }
                        if (entry.IsContainer && ImGui::MenuItem("Open Classic Gump", nullptr, false, canAct))
                        {
                            g_Game.DoubleClick(entry.Serial);
                        }
                        if (silentSync && ImGui::MenuItem("Resync Inventory"))
                        {
                            PlayerInventory_RequestSilentSync(0u);
                        }
                        ImGui::EndPopup();
                    }

                    // Fallback SOTA-styled tooltip when ItemTooltipHud doesn't have OPL loaded
                    // (avoids overlapping a duplicate box on top of ItemTooltipHud's SOTA card).
                    if (hovered && !cursorState.Enabled && allowSlotInteraction)
                    {
                        const CObjectProperty *itemProp = g_ObjectPropertiesManager.Find(entry.Serial);
                        const bool modernCardActive =
                            g_TooltipsEnabled && (itemProp != nullptr) && !itemProp->Empty();
                        if (!modernCardActive)
                        {
                            ImGui::BeginTooltip();
                            DrawOrnateTooltipPopupChrome(
                                ImGui::GetWindowDrawList(), ThemePalette::BurnishedBrass);
                            ImGui::TextColored(
                                ColorU32ToVec4Grid(ThemePalette::IvoryTitle),
                                "%s",
                                entry.Name.c_str());
                            if (entry.Count > 1u)
                            {
                                ImGui::TextColored(
                                    ColorU32ToVec4Grid(ThemePalette::StatValueGold),
                                    entry.StackSources.size() > 1u ? "Total: %u (%u stacks)" : "Amount: %u",
                                    static_cast<unsigned>(entry.Count),
                                    static_cast<unsigned>(entry.StackSources.size()));
                            }
                            if (entry.StackSources.size() > 1u)
                            {
                                const size_t maxShown = std::min<size_t>(entry.StackSources.size(), 6u);
                                for (size_t s = 0; s < maxShown; ++s)
                                {
                                    const GridInventoryStackSource &src = entry.StackSources[s];
                                    const char *bagLabel = src.ContainerPath.empty()
                                                               ? "Current Bag"
                                                               : src.ContainerPath.c_str();
                                    ImGui::TextColored(
                                        ColorU32ToVec4Grid(ThemePalette::WarmAmberAccent),
                                        "  %s: %u",
                                        bagLabel,
                                        static_cast<unsigned>(src.Count));
                                }
                                if (entry.StackSources.size() > maxShown)
                                {
                                    ImGui::TextColored(
                                        ColorU32ToVec4Grid(ThemePalette::MutedAshText),
                                        "  +%u more stack%s",
                                        static_cast<unsigned>(entry.StackSources.size() - maxShown),
                                        (entry.StackSources.size() - maxShown) == 1u ? "" : "s");
                                }
                            }
                            else if (entry.NestDepth > 0u && !entry.ContainerPath.empty())
                            {
                                ImGui::TextColored(
                                    ColorU32ToVec4Grid(ThemePalette::WarmAmberAccent),
                                    "Bag: %s",
                                    entry.ContainerPath.c_str());
                            }
                            if (entry.IsContainer)
                            {
                                if (entry.ContainerOpened || entry.ChildCount > 0u)
                                {
                                    if (entry.ChildCount == 0u)
                                    {
                                        ImGui::TextColored(
                                            ColorU32ToVec4Grid(ThemePalette::MutedAshText),
                                            "Empty container");
                                    }
                                    else
                                    {
                                        ImGui::TextColored(
                                            ColorU32ToVec4Grid(ThemePalette::WarmParchment),
                                            "Contains: %u item%s",
                                            static_cast<unsigned>(entry.ChildCount),
                                            entry.ChildCount == 1u ? "" : "s");
                                    }
                                }
                                else
                                {
                                    ImGui::TextColored(
                                        ColorU32ToVec4Grid(ThemePalette::WarmAmberAccent),
                                        "%s",
                                        silentSync
                                            ? "Unsynced or locked — click Resync or double-click"
                                            : "Unopened — double-click or click Scan Bags to load");
                                }
                            }
                            OrnateSeparator(ThemePalette::AgedBronzeDim, 3.0f);
                            ImGui::TextColored(
                                ColorU32ToVec4Grid(ThemePalette::MutedAshText),
                                "%s  |  %s  |  Double-click to %s",
                                GridInventory_CategoryLabel(entry.Category),
                                (entry.IsStackable && entry.MaxSingleStackCount > 1u)
                                    ? "Hold/Drag to split (Shift: full)"
                                    : "Drag to move",
                                entry.IsContainer ? "open" : "use");
                            ImGui::EndTooltip();
                        }
                    }

                    ImGui::PopID();
                }
            }

            // Clicking or releasing on empty grid background while holding a UO cursor item drops it into active container.
            if (cursorState.Enabled && !clickedAnyCell && !sameFrameAsPickup && !g_Player->IsDead() &&
                allowSlotInteraction &&
                ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                 ImGui::IsMouseReleased(ImGuiMouseButton_Left)))
            {
                if (GridInventory_CanDropIntoContainer(cursorState, activeContainer->Serial) &&
                    !IsInsideContainerHierarchy(activeContainer->Serial, cursorState.Serial))
                {
                    g_Game.DropItem(static_cast<int>(activeContainer->Serial), 0xFFFF, 0xFFFF, 0);
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();

        // Ornate ── ◆ ── divider above sticky footer.
        ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
        OrnateSeparator(ThemePalette::BurnishedBrass, 3.0f);

        // 6) Sticky Ornate Footer: Weight, Gold, item count (and sub-bag hover breadcrumb if space permits).
        ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
        const uint16_t curWeight = g_Player->Weight;
        const uint16_t maxWeight = g_Player->MaxWeight;
        const bool nearCap = (maxWeight > 0u) && (curWeight * 10u >= maxWeight * 9u);
        ImGui::TextColored(
            ColorU32ToVec4Grid(nearCap ? ThemePalette::StatNegative : ThemePalette::ParchmentText),
            "Weight: %u / %u",
            static_cast<unsigned>(curWeight),
            static_cast<unsigned>(maxWeight));

        if (!layout.CompactFooter)
        {
            ImGui::SameLine(0.0f, 14.0f);
        }
        else
        {
            ImGui::SetCursorScreenPos(ImVec2(contentLeft, ImGui::GetCursorScreenPos().y));
        }

        ImGui::TextColored(
            ColorU32ToVec4Grid(ThemePalette::StatValueGold),
            "Gold: %u",
            static_cast<unsigned>(g_Player->Gold));
        ImGui::SameLine(0.0f, 12.0f);
        ImGui::TextColored(
            ColorU32ToVec4Grid(ThemePalette::MutedAshText),
            "%u / %u",
            static_cast<unsigned>(visibleIndices.size()),
            static_cast<unsigned>(entries.size()));

        if (ImGui::IsItemHovered() &&
            (rawEntryCount != entries.size() || collectStats.NestedItems > 0u ||
             collectStats.LoadedSubBags > 0u || collectStats.UnopenedSubBags > 0u))
        {
            char statsTip[224] = {};
            if (rawEntryCount > entries.size())
            {
                std::snprintf(
                    statsTip,
                    sizeof(statsTip),
                    "Slots: %u (merged from %u items)\nDirect: %u  |  In sub-bags: %u\nSub-bags: %u %s, %u %s",
                    static_cast<unsigned>(entries.size()),
                    static_cast<unsigned>(rawEntryCount),
                    static_cast<unsigned>(collectStats.DirectItems),
                    static_cast<unsigned>(collectStats.NestedItems),
                    static_cast<unsigned>(collectStats.LoadedSubBags),
                    silentSync ? "synced" : "loaded",
                    static_cast<unsigned>(collectStats.UnopenedSubBags),
                    silentSync ? "unsynced" : "unopened");
            }
            else
            {
                std::snprintf(
                    statsTip,
                    sizeof(statsTip),
                    "Direct: %u  |  In sub-bags: %u\nSub-bags: %u %s, %u %s",
                    static_cast<unsigned>(collectStats.DirectItems),
                    static_cast<unsigned>(collectStats.NestedItems),
                    static_cast<unsigned>(collectStats.LoadedSubBags),
                    silentSync ? "synced" : "loaded",
                    static_cast<unsigned>(collectStats.UnopenedSubBags),
                    silentSync ? "unsynced" : "unopened");
            }
            DrawOrnateStyledTooltipText(statsTip);
        }

        if (!hoveredProvenanceHint.empty() && !layout.CompactFooter)
        {
            const float availFooterW = ImGui::GetContentRegionAvail().x;
            const ImVec2 hintSz = ImGui::CalcTextSize(hoveredProvenanceHint.c_str());
            if (availFooterW > 80.0f && hintSz.x + 12.0f <= availFooterW)
            {
                ImGui::SameLine();
                ImGui::SetCursorScreenPos(
                    ImVec2(contentRight - hintSz.x, ImGui::GetCursorScreenPos().y));
                ImGui::TextColored(
                    ColorU32ToVec4Grid(ThemePalette::WarmAmberAccent),
                    "%s",
                    hoveredProvenanceHint.c_str());
            }
        }

        // 7) Dedicated 4-Edge (6px) & 4-Corner (12x12px) Interactive Resize Grips.
        // Placed strictly within [winPos, winMax] outside interior padding so they never
        // overlap widgets, scrollbars, or the close button, and always capture mouse cleanly.
        if (!cursorState.Enabled && !s_DraggingMove && !s_SplitPopup.Open)
        {
            const float eThick = kGridInventoryEdgeGripThickness;
            const float cSize = kGridInventoryCornerGripSize;
            const float midW = std::max(1.0f, winSize.x - 2.0f * cSize);
            const float midH = std::max(1.0f, winSize.y - 2.0f * cSize);

            struct ResizeZoneDef
            {
                const char *Id;
                uint8_t Mask;
                ImVec2 Pos;
                ImVec2 Size;
            };

            const ResizeZoneDef zones[8] = {
                { "##rzTL", GridResizeEdge_TopLeft, ImVec2(winPos.x, winPos.y), ImVec2(cSize, cSize) },
                { "##rzTR", GridResizeEdge_TopRight, ImVec2(winMax.x - cSize, winPos.y), ImVec2(cSize, cSize) },
                { "##rzBL", GridResizeEdge_BottomLeft, ImVec2(winPos.x, winMax.y - cSize), ImVec2(cSize, cSize) },
                { "##rzBR", GridResizeEdge_BottomRight, ImVec2(winMax.x - cSize, winMax.y - cSize), ImVec2(cSize, cSize) },
                { "##rzL", GridResizeEdge_Left, ImVec2(winPos.x, winPos.y + cSize), ImVec2(eThick, midH) },
                { "##rzR", GridResizeEdge_Right, ImVec2(winMax.x - eThick, winPos.y + cSize), ImVec2(eThick, midH) },
                { "##rzT", GridResizeEdge_Top, ImVec2(winPos.x + cSize, winPos.y), ImVec2(midW, eThick) },
                { "##rzB", GridResizeEdge_Bottom, ImVec2(winPos.x + cSize, winMax.y - eThick), ImVec2(midW, eThick) }
            };

            for (int z = 0; z < 8; ++z)
            {
                ImGui::SetCursorScreenPos(zones[z].Pos);
                ImGui::InvisibleButton(zones[z].Id, zones[z].Size);
                const bool zoneHovered = ImGui::IsItemHovered();
                const bool zoneActivated = ImGui::IsItemActivated();
                if (zoneActivated)
                {
                    s_ActiveResizeMask = zones[z].Mask;
                    s_ResizeStartRect = s_WindowRect;
                    s_ResizeStartMouse = ImGui::GetMousePos();
                }
                if (zoneHovered && s_ActiveResizeMask == GridResizeEdge_None)
                {
                    hoveredResizeMask = zones[z].Mask;
                }
            }
        }

        const uint8_t visualResizeMask =
            (s_ActiveResizeMask != GridResizeEdge_None) ? s_ActiveResizeMask : hoveredResizeMask;
        const bool resizeActive = (s_ActiveResizeMask != GridResizeEdge_None);
        if (visualResizeMask != GridResizeEdge_None)
        {
            ImGui::SetMouseCursor(MouseCursorForResizeMask(visualResizeMask));
            DrawResizeCursorBadge(visualResizeMask, resizeActive);
        }

        DrawSubtleEdgeGripTicks(winDl, winPos, winSize, visualResizeMask, resizeActive);
    }
    ImGui::End();
    ImGui::PopStyleVar(3);

    DrawSplitStackPopup(viewport);
}

void GridInventoryHud_DrawCursorOverlay()
{
    if (ImGui::GetCurrentContext() == nullptr || g_Player == nullptr || !g_ObjectInHand.Enabled)
    {
        return;
    }
    if (!ImGui::GetIO().WantCaptureMouse)
    {
        return;
    }

    ImDrawList *fg = ImGui::GetForegroundDrawList();
    if (fg == nullptr)
    {
        return;
    }

    bool doubleDraw = false;
    const uint16_t drawGraphic = g_ObjectInHand.GetDrawGraphic(doubleDraw);
    const uint64_t flags = g_Game.GetStaticFlags(drawGraphic);
    const uint16_t maskedHue = GridInventory_MaskHue(g_ObjectInHand.Color);
    const bool partialHue = GridInventory_ResolvePartialHue(
        g_ObjectInHand.Color, IsPartialHue(static_cast<int64_t>(flags)));

    const ImVec2 mousePos = ImGui::GetMousePos();
    const float slotBox = kGridInventorySlotSize;
    const float halfSize = slotBox * 0.5f;
    const ImVec2 pMin(std::floor(mousePos.x - halfSize), std::floor(mousePos.y - halfSize));
    const ImVec2 pMax(pMin.x + slotBox, pMin.y + slotBox);

    DrawOrnateSlotWell(fg, pMin, pMax, ThemePalette::FiligreeGold, true, false, false, 4.0f);

    GridIconFitRect fitRect;
    const ImTextureRef thumb = AcquireCrispItemThumb(
        drawGraphic, maskedHue, partialHue, slotBox, kGridInventoryIconPadding, fitRect);
    DrawNativeItemIcon(fg, thumb, pMin, pMax, fitRect, doubleDraw);

    if (g_ObjectInHand.Count > 1u)
    {
        char cntBuf[16] = {};
        GridInventory_FormatStackCount(g_ObjectInHand.Count, cntBuf, sizeof(cntBuf));
        DrawOrnateQuantityPill(fg, pMax, cntBuf, ThemePalette::BrightGold);
    }
}

#endif // !XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
