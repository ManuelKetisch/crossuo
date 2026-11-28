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

static constexpr uint8_t kGridInventoryMaxNestDepth = 16u;
static constexpr uint32_t kGridInventoryScanIntervalMs = 650u;
static constexpr uint32_t kGridInventoryScanTimeoutMs = 1800u;
static constexpr size_t kGridInventoryScanMaxBags = 24u;

// Responsive window sizing, 4-edge/4-corner resize grips, and fixed-slot grid reflow metrics.
// Slots and 1:1 native UO item icons stay constant in size while resizing; only column/row
// distribution and scrollable grid area adjust smoothly with the window dimensions.
static constexpr float kGridInventoryDefaultW = 448.0f;
static constexpr float kGridInventoryDefaultH = 492.0f;
static constexpr float kGridInventoryMinW = 260.0f;
static constexpr float kGridInventoryMinH = 260.0f;
static constexpr float kGridInventoryViewportMargin = 8.0f;
static constexpr float kGridInventoryEdgeGripThickness = 6.0f;
static constexpr float kGridInventoryCornerGripSize = 12.0f;
static constexpr int kGridInventoryMinColumns = 3;
static constexpr int kGridInventoryMaxColumns = 32;
static constexpr float kGridInventorySlotSize = 48.0f;
static constexpr float kGridInventoryMinSlotSize = kGridInventorySlotSize;
static constexpr float kGridInventoryNominalSlotSize = kGridInventorySlotSize;
static constexpr float kGridInventoryMaxSlotSize = kGridInventorySlotSize;
static constexpr float kGridInventorySlotGap = 4.0f;
static constexpr float kGridInventoryIconPadding = 2.0f;
static constexpr float kGridInventoryToolbarStackThreshold = 380.0f;

enum GridResizeEdge : uint8_t
{
    GridResizeEdge_None = 0u,
    GridResizeEdge_Left = 1u << 0,
    GridResizeEdge_Right = 1u << 1,
    GridResizeEdge_Top = 1u << 2,
    GridResizeEdge_Bottom = 1u << 3,

    GridResizeEdge_TopLeft = GridResizeEdge_Top | GridResizeEdge_Left,
    GridResizeEdge_TopRight = GridResizeEdge_Top | GridResizeEdge_Right,
    GridResizeEdge_BottomLeft = GridResizeEdge_Bottom | GridResizeEdge_Left,
    GridResizeEdge_BottomRight = GridResizeEdge_Bottom | GridResizeEdge_Right
};

struct GridInventoryRect
{
    float X = 0.0f;
    float Y = 0.0f;
    float W = kGridInventoryDefaultW;
    float H = kGridInventoryDefaultH;
};

struct GridResizeConstraints
{
    float MinW = kGridInventoryMinW;
    float MinH = kGridInventoryMinH;
    float MaxW = 1400.0f;
    float MaxH = 1000.0f;
    float ViewportX = 0.0f;
    float ViewportY = 0.0f;
    float ViewportW = 1280.0f;
    float ViewportH = 720.0f;
    float ViewportMargin = kGridInventoryViewportMargin;
};

struct GridInventoryLayout
{
    float ContentWidth = 0.0f;
    float ContentHeight = 0.0f;

    bool ToolbarStacked = false;
    bool CompactFooter = false;

    float SearchInputWidth = 120.0f;
    float SortComboWidth = 96.0f;

    int CategoryChipRows = 1;

    int GridColumns = 8;
    float SlotSize = kGridInventorySlotSize;
    float SlotGap = kGridInventorySlotGap;
    float GridTotalWidth = 0.0f;
    float GridHorizontalOffset = 0.0f;
    float GridAreaHeight = 140.0f;
    int VisibleRows = 2;
    int VisibleCapacity = 16;
};

struct GridIconFitRect
{
    float OffsetX = 0.0f;
    float OffsetY = 0.0f;
    float DrawW = 0.0f;
    float DrawH = 0.0f;
    float Scale = 1.0f;
};

struct GridInventoryStackSource
{
    uint32_t Serial = 0u;
    uint32_t ParentSerial = 0u;
    uint32_t Count = 1u;
    uint8_t NestDepth = 0u;
    std::string ContainerPath; // "" for direct child of active container; else e.g. "Reagent Bag"
};

struct GridInventoryEntry
{
    uint32_t Serial = 0;
    uint32_t ParentSerial = 0;
    uint16_t Graphic = 0;
    uint16_t DrawGraphic = 0;
    uint16_t Hue = 0;
    uint32_t Count = 1;
    uint32_t MaxSingleStackCount = 1; // Largest single real stack count (split ceiling)
    uint16_t Weight = 0;
    uint8_t Layer = 0;
    uint8_t NestDepth = 0; // 0 = direct child of active container, 1+ = inside nested sub-bag(s)
    uint64_t TileFlags = 0;
    bool IsContainer = false;
    bool IsStackable = false;
    bool PartialHue = false;
    bool DoubleDraw = false;
    bool ContainerOpened = false;
    uint32_t ChildCount = 0; // Direct loaded children count for bag containers
    ItemCategory Category = ItemCategory::Misc;
    std::string Name;
    std::string SortName;      // Normalized lowercased item name without leading count/articles
    std::string ContainerPath; // "" for direct children; e.g. "Reagent Bag" or "2 bags"
    std::string SearchText;    // pre-lowercased name + OPL text for fast <1 ms filtering
    std::vector<GridInventoryStackSource> StackSources; // All real stacks merged into this slot
};

struct GridInventoryHoverInfo
{
    uint32_t Serial = 0u;
    uint32_t TotalCount = 0u;
    bool IsAggregated = false;
    uint8_t NestDepth = 0u;
    std::string ContainerPath;
    std::vector<GridInventoryStackSource> StackSources;
};

enum class GridSlotPressAction : uint8_t
{
    None = 0,
    OpenSplit,
    PickupWhole
};

struct GridSlotPressState
{
    uint32_t Serial = 0u;
    bool IsStackable = false;
    uint32_t MaxSingleStackCount = 1u;
    uint32_t StartTicks = 0u;
    float StartMouseX = 0.0f;
    float StartMouseY = 0.0f;
    bool Triggered = false;
};

struct GridInventoryRawItem
{
    uint32_t Serial = 0u;
    uint32_t ParentSerial = 0u;
    uint16_t Graphic = 0u;
    uint16_t RawColor = 0u;
    uint32_t Count = 1u;
    uint16_t Weight = 0u;
    uint8_t Layer = 0u;
    uint64_t TileFlags = 0u;
    bool TilePartialHue = false;
    bool Opened = false;
    bool ContentsSynced = false;
    uint32_t DirectChildCount = 0u;
    bool IsNonBagContainer = false;
    std::string Name;
    std::string OplText;
};

struct GridInventoryCollectStats
{
    uint32_t TotalItems = 0u;
    uint32_t DirectItems = 0u;
    uint32_t NestedItems = 0u;
    uint32_t LoadedSubBags = 0u;
    uint32_t UnopenedSubBags = 0u;
    uint32_t CyclesSkipped = 0u;
    uint32_t MaxDepthTruncated = 0u;
    std::vector<uint32_t> UnopenedSubBagSerials;
};

struct GridInventorySubBagScanState
{
    bool Active = false;
    uint32_t RootSerial = 0u;
    uint32_t PendingSerial = 0u;
    uint32_t PendingRequestedAt = 0u;
    uint32_t LastRequestAt = 0u;
    bool HasSentAny = false;
    std::vector<uint32_t> AttemptedSerials;
};

using GridInventoryChildProviderFn =
    void (*)(uint32_t containerSerial, void *userData, std::vector<GridInventoryRawItem> &outChildren);

using GridInventoryParentProviderFn =
    uint32_t (*)(uint32_t itemSerial, void *userData);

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
bool GridInventory_IsBagContainer(uint16_t graphic, uint64_t tileFlags);
bool GridInventory_IsTrappedContainerText(const char *nameLower, const char *oplLower);
uint16_t GridInventory_CanonicalStackGraphic(uint16_t graphic);
bool GridInventory_IsStackable(uint16_t graphic, uint64_t tileFlags, uint32_t count = 1u);
bool GridInventory_IsBookDropTarget(uint16_t graphic);
std::string GridInventory_NormalizeSortName(const std::string &name);
std::string GridInventory_NormalizeStackName(const std::string &name);

ItemCategory GridInventory_ClassifyItem(
    uint16_t graphic,
    uint64_t tileFlags,
    uint8_t layer,
    const char *nameLower,
    const char *oplLower);

void GridInventory_CollectEntries(
    uint32_t rootContainerSerial,
    bool includeSubBags,
    GridInventoryChildProviderFn childProvider,
    void *userData,
    std::vector<GridInventoryEntry> &outEntries,
    GridInventoryCollectStats *outStats = nullptr);

void GridInventory_AggregateStackables(std::vector<GridInventoryEntry> &entries);

GridSlotPressAction GridInventory_EvaluateSlotPress(
    GridSlotPressState &state,
    uint32_t nowTicks,
    float mouseX,
    float mouseY,
    bool mouseDown,
    bool shiftHeld,
    uint32_t longPressDelayMs = 350u,
    float dragThresholdPx = 5.0f);

uint32_t GridInventory_ResolveDropTarget(
    const CursorDragState &cursor,
    const GridInventoryEntry &targetEntry,
    uint32_t activeContainerSerial);

std::vector<uint32_t> GridInventory_BuildBreadcrumb(
    uint32_t rootSerial,
    uint32_t targetSerial,
    GridInventoryParentProviderFn parentProvider,
    void *userData);

enum class GridInventorySyncAction : uint8_t
{
    None = 0,
    SilentResync,
    LegacyDoubleClickScan
};

GridInventorySyncAction GridInventory_ResolveSyncAction(
    bool silentSyncAvailable,
    bool activeRootSynced,
    uint32_t unopenedSubBags);

bool GridInventory_ShouldLegacyDoubleClickScan(
    bool silentSyncAvailable,
    bool scanActive);

uint32_t GridInventory_StepSubBagScan(
    GridInventorySubBagScanState &state,
    uint32_t rootSerial,
    const std::vector<uint32_t> &unopenedSubBagSerials,
    bool pendingStillUnopened,
    bool canSendAction,
    uint32_t nowTicks);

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

// Pure 4-edge & 4-corner resize geometry, responsive layout reflow, and crisp icon framing helpers.
uint8_t GridInventory_HitTestResize(
    const GridInventoryRect &rect,
    float mouseX,
    float mouseY,
    float edgeThickness = kGridInventoryEdgeGripThickness,
    float cornerSize = kGridInventoryCornerGripSize,
    float outerSlack = 2.0f);

GridInventoryRect GridInventory_ClampWindowRect(
    const GridInventoryRect &rect,
    const GridResizeConstraints &constraints);

GridInventoryRect GridInventory_ApplyResizeDrag(
    const GridInventoryRect &startRect,
    uint8_t edgeMask,
    float deltaX,
    float deltaY,
    const GridResizeConstraints &constraints);

GridInventoryRect GridInventory_ApplyMoveDrag(
    const GridInventoryRect &startRect,
    float deltaX,
    float deltaY,
    const GridResizeConstraints &constraints);

int GridInventory_ComputeWrapRows(
    const float *itemWidths,
    size_t itemCount,
    float availWidth,
    float gap);

void GridInventory_ComputeGridMetrics(
    float gridAvailWidth,
    int &outColumns,
    float &outSlotSize,
    float &outTotalWidth,
    float &outOffsetX);

GridInventoryLayout GridInventory_ComputeLayout(
    float windowWidth,
    float windowHeight,
    bool hasStatusStrip = false,
    float scrollbarReserve = 12.0f);

bool GridInventory_ComputeOpaqueBounds(
    const uint16_t *pixels,
    int width,
    int height,
    int &outMinX,
    int &outMinY,
    int &outTrimW,
    int &outTrimH);

GridIconFitRect GridInventory_ComputeIconFit(
    float srcW,
    float srcH,
    float slotSize = kGridInventorySlotSize,
    float padding = kGridInventoryIconPadding);

uint16_t GridInventory_ResolveStackDrawGraphic(
    uint16_t graphic,
    uint32_t count,
    uint64_t tileFlags,
    bool &outDoubleDraw);

// Runtime HUD API (call inside ThemeGuard with valid ImGui context).
bool GridInventoryHud_IsOpen();
void GridInventoryHud_SetOpen(bool open);
void GridInventoryHud_Toggle();

// Exports the hovered item serial for MOD-017 (ItemTooltipHud); 0 when none.
uint32_t GridInventoryHud_GetHoveredSerial();

// Exports aggregated stack / bag provenance metadata for the currently hovered grid slot.
bool GridInventoryHud_GetHoveredInfo(GridInventoryHoverInfo &outInfo);

void GridInventoryHud_Draw();
void GridInventoryHud_DrawCursorOverlay();
void GridInventoryHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
