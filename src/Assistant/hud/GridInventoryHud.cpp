// SPDX-License-Identifier: AGPL-3.0-or-later

#include "GridInventoryHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#if !defined(XUO_HUD_UNIT_TEST)
#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "../core/world.h"
#include "AssetViewer/AssetGrid.h"
#include "AssetViewer/AssetTextureCache.h"
#include "CrossUO.h"
#include "GameObjects/ObjectOnCursor.h"
#include "Globals.h"
#include "Managers/ObjectPropertiesManager.h"
#include "Target.h"
#endif

namespace xuoassist {
namespace hud {

// Tiledata flag constants matching RenderStaticObject.h / Globals.h
namespace {

constexpr uint64_t kFlagWeapon = 0x00000002ULL;
constexpr uint64_t kFlagWearable = 0x00400000ULL;
constexpr uint64_t kFlagArmor = 0x08000000ULL;
constexpr uint8_t kLayerBackpack = 21;

bool ContainsSubstring(const char *haystack, const char *needle)
{
    if (haystack == nullptr || needle == nullptr || needle[0] == '\0')
    {
        return false;
    }
    return std::strstr(haystack, needle) != nullptr;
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

#if !defined(XUO_HUD_UNIT_TEST)

namespace {

bool s_GridOpen = false;
char s_SearchBuf[96] = {};
ItemCategory s_CategoryFilter = ItemCategory::All;
GridSortMode s_SortMode = GridSortMode::Name;
std::vector<uint32_t> s_ContainerStack;
uint32_t s_HoveredSerial = 0;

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

void CollectContainerEntries(CGameItem *container, std::vector<GridInventoryEntry> &outEntries)
{
    outEntries.clear();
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
        GridInventoryEntry entry;
        entry.Serial = item->Serial;
        entry.Graphic = item->Graphic;
        entry.Hue = GridInventory_MaskHue(item->Color);
        entry.Count = (item->Count > 0u) ? item->Count : 1u;

        const MulStaticTile2 *td = item->GetStaticData();
        const uint64_t flags = g_Game.GetStaticFlags(item->Graphic);
        entry.TileFlags = flags;
        entry.PartialHue = GridInventory_ResolvePartialHue(
            item->Color, IsPartialHue(static_cast<int64_t>(flags)));
        entry.IsContainer = ::IsContainer(static_cast<int64_t>(flags));
        entry.Layer = (td != nullptr) ? td->Layer : item->Layer;

        if (td != nullptr)
        {
            const uint32_t unitWeight = (td->Weight == 0xFFu) ? 0u : static_cast<uint32_t>(td->Weight);
            const uint32_t totalWeight = unitWeight * entry.Count;
            entry.Weight = (totalWeight > 0xFFFFu) ? 0xFFFFu : static_cast<uint16_t>(totalWeight);
        }

        std::string oplText;
        ResolveItemNameAndOpl(item, entry.Name, oplText);
        const std::string nameLower = GridInventory_ToLowerAscii(entry.Name);
        const std::string oplLower = GridInventory_ToLowerAscii(oplText);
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
    }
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
    s_SearchBuf[0] = '\0';
    s_CategoryFilter = ItemCategory::All;
    s_SortMode = GridSortMode::Name;
    s_ContainerStack.clear();
    s_HoveredSerial = 0;
}

void GridInventoryHud_Draw()
{
    s_HoveredSerial = 0;

    if (!s_GridOpen || ImGui::GetCurrentContext() == nullptr || g_Player == nullptr || g_World == nullptr)
    {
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

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 16.0f, viewport->WorkPos.y + 84.0f),
        ImGuiCond_FirstUseEver,
        ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(416.0f, 460.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f, 280.0f), ImVec2(760.0f, 820.0f));

    const ImGuiWindowFlags winFlags = ImGuiWindowFlags_NoDocking |
                                      ImGuiWindowFlags_NoFocusOnAppearing |
                                      ImGuiWindowFlags_NoNav;

    if (ImGui::Begin("Backpack##ModernGridInventory", &s_GridOpen, winFlags))
    {
        // 1) Top bar: Breadcrumb + Classic Bag button
        if (s_ContainerStack.size() > 1u)
        {
            if (ImGui::SmallButton("< Up"))
            {
                s_ContainerStack.pop_back();
            }
            ImGui::SameLine(0.0f, 6.0f);
        }

        for (size_t crumbIdx = 0; crumbIdx < s_ContainerStack.size(); ++crumbIdx)
        {
            if (crumbIdx > 0u)
            {
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::TextDisabled(">");
                ImGui::SameLine(0.0f, 3.0f);
            }
            const uint32_t crumbSerial = s_ContainerStack[crumbIdx];
            std::string crumbLabel = "Backpack";
            if (crumbIdx > 0u)
            {
                CGameItem *crumbItem = g_World->FindWorldItem(crumbSerial);
                std::string dummyOpl;
                ResolveItemNameAndOpl(crumbItem, crumbLabel, dummyOpl);
                if (crumbLabel.size() > 18u)
                {
                    crumbLabel.resize(17u);
                    crumbLabel.push_back('.');
                }
            }
            ImGui::PushID(static_cast<int>(crumbIdx));
            if (ImGui::SmallButton(crumbLabel.c_str()))
            {
                s_ContainerStack.resize(crumbIdx + 1u);
            }
            ImGui::PopID();
        }

        const float classicBtnW = 86.0f;
        const float availRight = ImGui::GetContentRegionAvail().x;
        if (availRight > classicBtnW + 12.0f)
        {
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - classicBtnW);
        }
        else
        {
            ImGui::SameLine();
        }
        if (ImGui::SmallButton("Classic Bag"))
        {
            g_Game.OpenBackpack();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Open the classic UO backpack gump.");
        }

        // 2) Search & Sort row
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 104.0f);
        ImGui::InputTextWithHint("##GridInvSearch", "Search...", s_SearchBuf, sizeof(s_SearchBuf));
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::SetNextItemWidth(98.0f);
        static const char *const kSortLabels[] = { "Name", "Category", "Weight", "Hue" };
        int sortVal = static_cast<int>(s_SortMode);
        if (ImGui::Combo("##GridInvSort", &sortVal, kSortLabels, 4))
        {
            s_SortMode = static_cast<GridSortMode>(sortVal);
        }

        // 3) Category filter chips
        static const ItemCategory kFilterChips[] = {
            ItemCategory::All,
            ItemCategory::Gear,
            ItemCategory::Reagents,
            ItemCategory::Potions,
            ItemCategory::Scrolls,
            ItemCategory::Quest
        };
        const size_t chipCount = sizeof(kFilterChips) / sizeof(kFilterChips[0]);
        for (size_t c = 0; c < chipCount; ++c)
        {
            if (c > 0u)
            {
                ImGui::SameLine(0.0f, 4.0f);
            }
            const bool selected = (s_CategoryFilter == kFilterChips[c]);
            if (selected)
            {
                ImGui::PushStyleColor(
                    ImGuiCol_Button,
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::SlotActiveBg));
                ImGui::PushStyleColor(
                    ImGuiCol_Border,
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::TarnishedGold));
            }
            if (ImGui::SmallButton(GridInventory_CategoryLabel(kFilterChips[c])))
            {
                s_CategoryFilter = kFilterChips[c];
            }
            if (selected)
            {
                ImGui::PopStyleColor(2);
            }
        }

        ImGui::Separator();

        // 4) Collect, filter & sort items in active container
        std::vector<GridInventoryEntry> entries;
        CollectContainerEntries(activeContainer, entries);
        std::vector<size_t> visibleIndices;
        GridInventory_FilterAndSort(entries, s_SearchBuf, s_CategoryFilter, s_SortMode, visibleIndices);

        // 5) Scrollable grid region
        const float footerHeight = ImGui::GetFrameHeightWithSpacing() + 6.0f;
        const float gridHeight = std::max(120.0f, ImGui::GetContentRegionAvail().y - footerHeight);
        const CursorDragState cursorState = CaptureCursorDragState();

        if (ImGui::BeginChild("##GridInvCells", ImVec2(0.0f, gridHeight), false))
        {
            const float slotSize = 50.0f;
            const float slotPad = 5.0f;
            const float regionW = ImGui::GetContentRegionAvail().x;
            const int cols = std::max(1, static_cast<int>((regionW + slotPad) / (slotSize + slotPad)));
            ImDrawList *dl = ImGui::GetWindowDrawList();

            bool clickedAnyCell = false;

            if (visibleIndices.empty())
            {
                ImGui::TextDisabled(
                    entries.empty() ? "This container is empty." : "No items match the current filter.");
            }
            else
            {
                for (size_t idx = 0; idx < visibleIndices.size(); ++idx)
                {
                    const GridInventoryEntry &entry = entries[visibleIndices[idx]];
                    const int col = static_cast<int>(idx % static_cast<size_t>(cols));
                    if (col > 0)
                    {
                        ImGui::SameLine(0.0f, slotPad);
                    }

                    ImGui::PushID(static_cast<int>(entry.Serial));
                    const ImVec2 pMin = ImGui::GetCursorScreenPos();
                    const ImVec2 pMax(pMin.x + slotSize, pMin.y + slotSize);

                    ImGui::InvisibleButton("##slot", ImVec2(slotSize, slotSize));
                    const ImGuiHoveredFlags hoverFlags =
                        cursorState.Enabled ? ImGuiHoveredFlags_AllowWhenBlockedByActiveItem
                                            : ImGuiHoveredFlags_None;
                    const bool hovered = ImGui::IsItemHovered(hoverFlags);
                    const bool active = ImGui::IsItemActive();

                    if (hovered)
                    {
                        s_HoveredSerial = entry.Serial;
                    }

                    const ImU32 bgCol =
                        active ? ThemePalette::SlotActiveBg
                               : (hovered ? ThemePalette::SlotHoverBg : ThemePalette::SlotWellBg);
                    const ImU32 borderCol =
                        hovered ? ThemePalette::TarnishedGold
                                : (entry.IsContainer ? ThemePalette::AgedBronze : ThemePalette::AgedBronzeDim);

                    DrawBeveledFrame(dl, pMin, pMax, bgCol, borderCol, 3.0f, hovered ? 1.6f : 1.15f);

                    // Hued UO static art thumbnail via MOD-002 AssetGrid_AcquireThumbHued
                    const ImTextureRef thumb = AssetGrid_AcquireThumbHued(
                        AssetTextureKind::Static,
                        entry.Graphic,
                        entry.Hue,
                        entry.PartialHue,
                        40);
                    if (AssetTextureCache_IsReady(thumb))
                    {
                        const ImVec2 imgMin(pMin.x + 5.0f, pMin.y + 5.0f);
                        const ImVec2 imgMax(pMax.x - 5.0f, pMax.y - 5.0f);
                        dl->AddImage(thumb, imgMin, imgMax);
                    }

                    // Container corner indicator
                    if (entry.IsContainer)
                    {
                        dl->AddText(
                            ImVec2(pMin.x + 3.0f, pMin.y + 1.0f),
                            ThemePalette::TarnishedGold,
                            "+");
                    }

                    // Stack count badge (bottom-right)
                    if (entry.Count > 1u)
                    {
                        char cntBuf[16] = {};
                        GridInventory_FormatStackCount(entry.Count, cntBuf, sizeof(cntBuf));
                        const ImVec2 cntSize = ImGui::CalcTextSize(cntBuf);
                        const ImVec2 cntPos(pMax.x - cntSize.x - 3.0f, pMax.y - cntSize.y - 1.0f);
                        dl->AddText(
                            ImVec2(cntPos.x + 1.0f, cntPos.y + 1.0f),
                            ThemePalette::TextShadow,
                            cntBuf);
                        dl->AddText(cntPos, ThemePalette::BrightGold, cntBuf);
                    }

                    // Drag-and-drop, targeting & click interaction
                    const bool targeting = g_Target.IsTargeting();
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
                            s_ContainerStack.push_back(entry.Serial);
                            CGameItem *subBag = g_World->FindWorldItem(entry.Serial);
                            if (subBag != nullptr && subBag->m_Items == nullptr)
                            {
                                g_Game.DoubleClick(entry.Serial);
                            }
                        }
                        else
                        {
                            g_Game.DoubleClick(entry.Serial);
                        }
                    }

                    if (active && !cursorState.Enabled && !targeting &&
                        ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f))
                    {
                        CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                        if (worldItem != nullptr)
                        {
                            g_Game.PickupItem(worldItem, 0, false);
                        }
                    }

                    if (ImGui::BeginPopupContextItem("##cellCtx"))
                    {
                        if (ImGui::MenuItem(entry.IsContainer ? "Open Container" : "Use Item"))
                        {
                            if (entry.IsContainer)
                            {
                                s_ContainerStack.push_back(entry.Serial);
                                CGameItem *subBag = g_World->FindWorldItem(entry.Serial);
                                if (subBag != nullptr && subBag->m_Items == nullptr)
                                {
                                    g_Game.DoubleClick(entry.Serial);
                                }
                            }
                            else
                            {
                                g_Game.DoubleClick(entry.Serial);
                            }
                        }
                        if (ImGui::MenuItem("Pick Up", nullptr, false, !cursorState.Enabled))
                        {
                            CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                            if (worldItem != nullptr)
                            {
                                g_Game.PickupItem(worldItem, 0, false);
                            }
                        }
                        if (entry.IsContainer && ImGui::MenuItem("Open Classic Gump"))
                        {
                            g_Game.DoubleClick(entry.Serial);
                        }
                        ImGui::EndPopup();
                    }

                    if (hovered && !cursorState.Enabled)
                    {
                        ImGui::BeginTooltip();
                        ImGui::TextUnformatted(entry.Name.c_str());
                        if (entry.Count > 1u)
                        {
                            ImGui::TextDisabled("Amount: %u", static_cast<unsigned>(entry.Count));
                        }
                        ImGui::TextDisabled(
                            "%s  |  Drag to move  |  Double-click to %s",
                            GridInventory_CategoryLabel(entry.Category),
                            entry.IsContainer ? "open" : "use");
                        ImGui::EndTooltip();
                    }

                    ImGui::PopID();
                }
            }

            // Clicking or releasing on empty grid background while holding a UO cursor item drops it into active container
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

        ImGui::Separator();

        // 6) Footer: Weight, Gold, and item count
        const uint16_t curWeight = g_Player->Weight;
        const uint16_t maxWeight = g_Player->MaxWeight;
        const bool nearCap = (maxWeight > 0u) && (curWeight * 10u >= maxWeight * 9u);
        if (nearCap)
        {
            ImGui::TextColored(
                ImVec4(0.95f, 0.45f, 0.35f, 1.0f),
                "Weight: %u / %u",
                static_cast<unsigned>(curWeight),
                static_cast<unsigned>(maxWeight));
        }
        else
        {
            ImGui::Text(
                "Weight: %u / %u",
                static_cast<unsigned>(curWeight),
                static_cast<unsigned>(maxWeight));
        }
        ImGui::SameLine(0.0f, 14.0f);
        ImGui::TextColored(
            ImVec4(0.92f, 0.78f, 0.42f, 1.0f),
            "Gold: %u",
            static_cast<unsigned>(g_Player->Gold));
        ImGui::SameLine(0.0f, 14.0f);
        ImGui::TextDisabled(
            "%u / %u",
            static_cast<unsigned>(visibleIndices.size()),
            static_cast<unsigned>(entries.size()));
    }
    ImGui::End();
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
    const ImTextureRef thumb = AssetGrid_AcquireThumbHued(
        AssetTextureKind::Static,
        drawGraphic,
        maskedHue,
        partialHue,
        44);

    const ImVec2 mousePos = ImGui::GetMousePos();
    const float halfSize = 22.0f;
    const ImVec2 pMin(mousePos.x - halfSize, mousePos.y - halfSize);
    const ImVec2 pMax(mousePos.x + halfSize, mousePos.y + halfSize);

    fg->AddRectFilled(pMin, pMax, IM_COL32(14, 12, 12, 150), 4.0f);
    fg->AddRect(pMin, pMax, ThemePalette::TarnishedGold, 4.0f, 0, 1.25f);

    if (AssetTextureCache_IsReady(thumb))
    {
        if (doubleDraw)
        {
            fg->AddImage(thumb, ImVec2(pMin.x - 3.0f, pMin.y - 3.0f), ImVec2(pMax.x - 3.0f, pMax.y - 3.0f));
        }
        fg->AddImage(thumb, pMin, pMax);
    }

    if (g_ObjectInHand.Count > 1u)
    {
        char cntBuf[16] = {};
        GridInventory_FormatStackCount(g_ObjectInHand.Count, cntBuf, sizeof(cntBuf));
        const ImVec2 cntSize = ImGui::CalcTextSize(cntBuf);
        const ImVec2 cntPos(pMax.x - cntSize.x - 2.0f, pMax.y - cntSize.y - 1.0f);
        fg->AddText(ImVec2(cntPos.x + 1.0f, cntPos.y + 1.0f), ThemePalette::TextShadow, cntBuf);
        fg->AddText(cntPos, ThemePalette::BrightGold, cntBuf);
    }
}

#endif // !XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
