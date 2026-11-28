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
#include "Gumps/GumpDrag.h"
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
        entry.Weight = raw.Weight;
        entry.Layer = raw.Layer;
        entry.NestDepth = depth;
        entry.TileFlags = raw.TileFlags;
        entry.DrawGraphic = GridInventory_ResolveStackDrawGraphic(
            entry.Graphic, entry.Count, entry.TileFlags, entry.DoubleDraw);
        const bool isLoaded = raw.ContentsSynced || raw.Opened || raw.DirectChildCount > 0u;
        entry.IsContainer = isBag;
        entry.PartialHue = GridInventory_ResolvePartialHue(raw.RawColor, raw.TilePartialHue);
        entry.ContainerOpened = isBag && isLoaded;
        entry.ChildCount = isBag ? raw.DirectChildCount : 0u;
        entry.Name = raw.Name;
        entry.ContainerPath = pathPrefix;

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

    auto nameKey = [](const GridInventoryEntry &e) -> const std::string & {
        return !e.SearchText.empty() ? e.SearchText : e.Name;
    };

    std::sort(
        outIndices.begin(),
        outIndices.end(),
        [&items, sortMode, &nameKey](size_t lhsIdx, size_t rhsIdx) {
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

            const std::string &na = nameKey(a);
            const std::string &nb = nameKey(b);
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

    // Representative widths for the 6 category pills: All, Gear, Reagents, Potions, Scrolls, Quest.
    static const float kDefaultChipWidths[6] = { 34.0f, 44.0f, 68.0f, 58.0f, 54.0f, 52.0f };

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
        kDefaultChipWidths, 6u, layout.ContentWidth, 4.0f);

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

bool s_GridOpen = false;
bool s_IncludeSubBags = true;
char s_SearchBuf[96] = {};
ItemCategory s_CategoryFilter = ItemCategory::All;
GridSortMode s_SortMode = GridSortMode::Name;
std::vector<uint32_t> s_ContainerStack;
GridInventorySubBagScanState s_SubBagScan;
uint32_t s_HoveredSerial = 0;
uint64_t s_LastInventoryRevision = 0;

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
        s_SubBagScan = {};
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
    s_LastInventoryRevision = 0;
    s_HasWindowRect = false;
    s_ActiveResizeMask = GridResizeEdge_None;
    s_DraggingMove = false;
    s_TrimCache.clear();
}

void GridInventoryHud_Draw()
{
    s_HoveredSerial = 0;

    if (!s_GridOpen || ImGui::GetCurrentContext() == nullptr || g_Player == nullptr || g_World == nullptr)
    {
        s_ActiveResizeMask = GridResizeEdge_None;
        s_DraggingMove = false;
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
        if (!cursorState.Enabled && s_ActiveResizeMask == GridResizeEdge_None && ImGui::IsItemActivated())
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
            }
            crumbRowX += upW + 4.0f;
        }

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
            bool clickedCrumb = false;
            bool hoveredCrumb = false;
            DrawOrnateSmallButton(
                winDl,
                "##crumb",
                crumbLabel.c_str(),
                std::min(crumbW, contentAvailW),
                btnH,
                isActiveCrumb,
                clickedCrumb,
                hoveredCrumb);
            if (clickedCrumb)
            {
                s_ContainerStack.resize(crumbIdx + 1u);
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
        const float searchW = std::max(80.0f, contentAvailW - sortW - searchGap);
        ImGui::SetNextItemWidth(searchW);
        ImGui::InputTextWithHint("##GridInvSearch", "Search items...", s_SearchBuf, sizeof(s_SearchBuf));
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
            ItemCategory::Quest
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
                        (s_ActiveResizeMask == GridResizeEdge_None) && !s_DraggingMove &&
                        ImGui::IsItemHovered(hoverFlags);
                    const bool active = ImGui::IsItemActive();

                    if (hovered)
                    {
                        s_HoveredSerial = entry.Serial;
                        if (entry.NestDepth > 0u && !entry.ContainerPath.empty())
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

                    // Container corner indicator ("+" loaded, "?" unopened) or nested-bag corner gem.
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
                    else if (entry.NestDepth > 0u)
                    {
                        // Subtle nested-bag corner diamond indicator.
                        const float cx = pMin.x + 6.5f;
                        const float cy = pMin.y + 6.5f;
                        const ImVec2 dTop(cx, cy - 3.0f);
                        const ImVec2 dRight(cx + 3.0f, cy);
                        const ImVec2 dBot(cx, cy + 3.0f);
                        const ImVec2 dLeft(cx - 3.0f, cy);
                        dl->AddQuadFilled(dTop, dRight, dBot, dLeft, ThemePalette::FiligreeGold);
                        dl->AddQuad(dTop, dRight, dBot, dLeft, ThemePalette::WroughtIron, 1.0f);
                    }

                    // Crisp dark-stone quantity pill in bottom-right corner.
                    if (entry.Count > 1u)
                    {
                        char cntBuf[16] = {};
                        GridInventory_FormatStackCount(entry.Count, cntBuf, sizeof(cntBuf));
                        DrawOrnateQuantityPill(dl, pMax, cntBuf, ThemePalette::BrightGold);
                    }

                    // Drag-and-drop, targeting & click interaction (100% preserved).
                    if (hovered && cursorState.Enabled &&
                        (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                         ImGui::IsMouseReleased(ImGuiMouseButton_Left)))
                    {
                        clickedAnyCell = true;
                        const uint32_t dropTarget =
                            entry.IsContainer ? entry.Serial : activeContainer->Serial;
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

                    if (hovered && !cursorState.Enabled && !targeting &&
                        ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                    {
                        clickedAnyCell = true;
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
                        else if (io.KeyAlt && entry.Count > 1u &&
                                 (entry.TileFlags & kFlagGeneric) != 0ULL)
                        {
                            CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                            if (worldItem != nullptr && !worldItem->Dragged &&
                                g_GumpManager.GetGump(worldItem->Serial, 0, GT_DRAG) == nullptr)
                            {
                                g_GumpManager.AddGump(new CGumpDrag(
                                    worldItem->Serial,
                                    static_cast<short>(g_MouseManager.Position.X - 80),
                                    static_cast<short>(g_MouseManager.Position.Y - 38),
                                    CGumpDrag::StackAction::Split,
                                    worldItem->Container));
                            }
                        }
                        else
                        {
                            g_Game.DoubleClick(entry.Serial);
                        }
                    }

                    if (active && !cursorState.Enabled && !targeting &&
                        s_ActiveResizeMask == GridResizeEdge_None && !s_DraggingMove &&
                        ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f))
                    {
                        CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                        if (worldItem != nullptr && !worldItem->Dragged)
                        {
                            if (io.KeyShift && worldItem->IsStackable() && worldItem->Count > 1u &&
                                g_GumpManager.GetGump(worldItem->Serial, 0, GT_DRAG) == nullptr)
                            {
                                g_GumpManager.AddGump(new CGumpDrag(
                                    worldItem->Serial,
                                    static_cast<short>(g_MouseManager.Position.X - 80),
                                    static_cast<short>(g_MouseManager.Position.Y - 38),
                                    CGumpDrag::StackAction::Split,
                                    worldItem->Container));
                            }
                            else
                            {
                                g_Game.PickupItem(worldItem, 0, false);
                            }
                        }
                    }

                    if (ImGui::BeginPopupContextItem("##cellCtx"))
                    {
                        if (ImGui::MenuItem(entry.IsContainer ? "Open Container" : "Use Item"))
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
                                    else
                                    {
                                        g_Game.DoubleClick(entry.Serial);
                                    }
                                }
                            }
                            else
                            {
                                g_Game.DoubleClick(entry.Serial);
                            }
                        }
                        if (!entry.IsContainer && entry.Layer >= 1u && entry.Layer <= 24u &&
                            entry.Layer != kLayerBackpack &&
                            ImGui::MenuItem("Equip", nullptr, false, !cursorState.Enabled))
                        {
                            g_Assistant.MoveEquip(entry.Serial, entry.Layer, g_PlayerSerial);
                        }
                        if (ImGui::MenuItem("Pick Up", nullptr, false, !cursorState.Enabled))
                        {
                            CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                            if (worldItem != nullptr)
                            {
                                g_Game.PickupItem(worldItem, 0, false);
                            }
                        }
                        if (!entry.IsContainer && entry.Count > 1u &&
                            (entry.TileFlags & kFlagGeneric) != 0ULL &&
                            ImGui::MenuItem("Split Stack", nullptr, false, !cursorState.Enabled))
                        {
                            CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                            if (worldItem != nullptr && !worldItem->Dragged &&
                                g_GumpManager.GetGump(worldItem->Serial, 0, GT_DRAG) == nullptr)
                            {
                                g_GumpManager.AddGump(new CGumpDrag(
                                    worldItem->Serial,
                                    static_cast<short>(g_MouseManager.Position.X - 80),
                                    static_cast<short>(g_MouseManager.Position.Y - 38),
                                    CGumpDrag::StackAction::Split,
                                    worldItem->Container));
                            }
                        }
                        if (!entry.IsContainer && entry.NestDepth > 0u && entry.ParentSerial != 0u &&
                            ImGui::MenuItem("Open Containing Bag"))
                        {
                            NavigateToContainer(backpack->Serial, entry.ParentSerial);
                        }
                        if (entry.IsContainer && ImGui::MenuItem("Open Classic Gump"))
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
                    if (hovered && !cursorState.Enabled)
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
                                    "Amount: %u",
                                    static_cast<unsigned>(entry.Count));
                            }
                            if (entry.NestDepth > 0u && !entry.ContainerPath.empty())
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
                                "%s  |  Drag to move  |  Double-click to %s",
                                GridInventory_CategoryLabel(entry.Category),
                                entry.IsContainer ? "open" : "use");
                            ImGui::EndTooltip();
                        }
                    }

                    ImGui::PopID();
                }
            }

            // Clicking or releasing on empty grid background while holding a UO cursor item drops it into active container.
            if (cursorState.Enabled && !clickedAnyCell &&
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
            (collectStats.NestedItems > 0u || collectStats.LoadedSubBags > 0u ||
             collectStats.UnopenedSubBags > 0u))
        {
            char statsTip[160] = {};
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
        if (!cursorState.Enabled && !s_DraggingMove)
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
