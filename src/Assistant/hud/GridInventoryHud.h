// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xuoassist {
namespace hud {

enum class ItemCategory : uint8_t
{
    All = 0,
    Gear,
    Reagents,
    Potions,
    Scrolls,
    Quest,
    Misc
};

enum class GridSortMode : uint8_t
{
    Name = 0,
    Category,
    Weight,
    Hue
};

struct GridInventoryEntry
{
    uint32_t Serial = 0;
    uint16_t Graphic = 0;
    uint16_t Hue = 0;
    uint32_t Count = 1;
    uint16_t Weight = 0;
    uint8_t Layer = 0;
    uint64_t TileFlags = 0;
    bool IsContainer = false;
    bool PartialHue = false;
    ItemCategory Category = ItemCategory::Misc;
    std::string Name;
    std::string SearchText; // pre-lowercased name + OPL text for fast <1 ms filtering
};

struct CursorDragState
{
    bool Enabled = false;
    uint32_t Serial = 0;
    uint16_t Graphic = 0;
    uint16_t Hue = 0;
    uint16_t Count = 0;
};

// Pure helpers (no ImGui/GL/world globals required; safe for standalone L1 tests).
const char *GridInventory_CategoryLabel(ItemCategory category);
const char *GridInventory_SortModeLabel(GridSortMode mode);
std::string GridInventory_ToLowerAscii(const std::string &text);

bool GridInventory_IsGoldGraphic(uint16_t graphic);
bool GridInventory_IsReagentGraphic(uint16_t graphic);
bool GridInventory_IsPotionGraphic(uint16_t graphic);
bool GridInventory_IsScrollGraphic(uint16_t graphic);

ItemCategory GridInventory_ClassifyItem(
    uint16_t graphic,
    uint64_t tileFlags,
    uint8_t layer,
    const char *nameLower,
    const char *oplLower);

bool GridInventory_MatchesFilter(
    const GridInventoryEntry &entry,
    const std::string &queryLower,
    ItemCategory categoryFilter);

void GridInventory_FilterAndSort(
    const std::vector<GridInventoryEntry> &items,
    const char *searchQuery,
    ItemCategory categoryFilter,
    GridSortMode sortMode,
    std::vector<size_t> &outIndices);

bool GridInventory_CanDropIntoContainer(
    const CursorDragState &cursor,
    uint32_t targetContainerSerial);

uint16_t GridInventory_MaskHue(uint16_t rawColor);
bool GridInventory_ResolvePartialHue(uint16_t rawColor, bool tilePartialHue);

void GridInventory_FormatStackCount(uint32_t count, char *buf, size_t bufSize);

// Runtime HUD API (call inside ThemeGuard with valid ImGui context).
bool GridInventoryHud_IsOpen();
void GridInventoryHud_SetOpen(bool open);
void GridInventoryHud_Toggle();

// Exports the hovered item serial for MOD-017 (ItemTooltipHud); 0 when none.
uint32_t GridInventoryHud_GetHoveredSerial();

void GridInventoryHud_Draw();
void GridInventoryHud_DrawCursorOverlay();
void GridInventoryHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
