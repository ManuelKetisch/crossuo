// SPDX-License-Identifier: AGPL-3.0-or-later

#define XUO_ASSISTANT 1
#define XUO_HUD_UNIT_TEST 1

#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "Assistant/core/itemcounters_rules.h"
#include "Assistant/hud/GridInventoryHud.h"

namespace {

using namespace xuoassist::hud;

constexpr uint64_t kFlagWeapon = 0x00000002ULL;
constexpr uint64_t kFlagGeneric = 0x00000800ULL;
constexpr uint64_t kFlagContainer = 0x00200000ULL;
constexpr uint64_t kFlagWearable = 0x00400000ULL;

int g_Failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do                                                                                         \
    {                                                                                          \
        if (!(cond))                                                                           \
        {                                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++g_Failures;                                                                      \
        }                                                                                      \
    } while (0)

struct MockWorld
{
    std::unordered_map<uint32_t, std::vector<GridInventoryRawItem>> Children;
    std::unordered_map<uint32_t, uint32_t> Parents;

    void AddItem(uint32_t parentSerial, const GridInventoryRawItem &item)
    {
        GridInventoryRawItem copy = item;
        copy.ParentSerial = parentSerial;
        Children[parentSerial].push_back(copy);
        Parents[item.Serial] = parentSerial;
    }

    void SyncChildCounts()
    {
        for (auto &kv : Children)
        {
            for (size_t i = 0; i < kv.second.size(); ++i)
            {
                auto it = Children.find(kv.second[i].Serial);
                kv.second[i].DirectChildCount =
                    (it != Children.end()) ? static_cast<uint32_t>(it->second.size()) : 0u;
            }
        }
    }
};

void MockChildProvider(
    uint32_t containerSerial,
    void *userData,
    std::vector<GridInventoryRawItem> &outChildren)
{
    outChildren.clear();
    const MockWorld *world = static_cast<const MockWorld *>(userData);
    if (world == nullptr)
    {
        return;
    }
    auto it = world->Children.find(containerSerial);
    if (it != world->Children.end())
    {
        outChildren = it->second;
    }
}

uint32_t MockParentProvider(uint32_t itemSerial, void *userData)
{
    const MockWorld *world = static_cast<const MockWorld *>(userData);
    if (world == nullptr)
    {
        return 0u;
    }
    auto it = world->Parents.find(itemSerial);
    return (it != world->Parents.end()) ? it->second : 0u;
}

const GridInventoryEntry *FindEntry(
    const std::vector<GridInventoryEntry> &entries,
    uint32_t serial)
{
    for (size_t i = 0; i < entries.size(); ++i)
    {
        if (entries[i].Serial == serial)
        {
            return &entries[i];
        }
    }
    return nullptr;
}

GridInventoryRawItem MakeBag(
    uint32_t serial,
    const char *name,
    bool opened,
    uint16_t graphic = 0x0E76u,
    const char *opl = "",
    bool contentsSynced = false)
{
    GridInventoryRawItem item;
    item.Serial = serial;
    item.Graphic = graphic;
    item.TileFlags = kFlagContainer;
    item.Opened = opened;
    item.ContentsSynced = contentsSynced;
    item.Name = name;
    item.OplText = opl;
    return item;
}

GridInventoryRawItem MakeItem(
    uint32_t serial,
    uint16_t graphic,
    const char *name,
    uint32_t count = 1u,
    uint64_t tileFlags = 0ULL,
    const char *opl = "")
{
    GridInventoryRawItem item;
    item.Serial = serial;
    item.Graphic = graphic;
    item.Count = count;
    item.TileFlags = tileFlags;
    item.Name = name;
    item.OplText = opl;
    return item;
}

void TestTwoAndThreeLevelNestedDiscovery()
{
    constexpr uint32_t kBackpack = 0x40000001u;
    constexpr uint32_t kReagentBag = 0x40000010u;
    constexpr uint32_t kLootBag = 0x40000020u;
    constexpr uint32_t kAlchemyPouch = 0x40000021u;
    constexpr uint32_t kRelicBox = 0x40000022u;
    constexpr uint32_t kClosedBag = 0x40000030u;
    constexpr uint32_t kTrappedPouch = 0x40000031u;
    constexpr uint32_t kSpellbook = 0x40000040u;

    constexpr uint32_t kGold = 0x40000100u;
    constexpr uint32_t kBlackPearl = 0x40000101u;
    constexpr uint32_t kHealPotion = 0x40000102u;
    constexpr uint32_t kKatana = 0x40000103u;
    constexpr uint32_t kFakeSpellScroll = 0x40000104u;

    MockWorld world;
    world.AddItem(kBackpack, MakeItem(kGold, 0x0EEDu, "Gold Coins", 2500u));
    world.AddItem(kBackpack, MakeBag(kReagentBag, "Reagent Bag", true));
    world.AddItem(kBackpack, MakeBag(kLootBag, "Loot Bag", true));
    world.AddItem(kBackpack, MakeBag(kClosedBag, "Closed Bag", false));
    world.AddItem(kBackpack, MakeBag(kTrappedPouch, "Pouch", false, 0x0E79u, "Trapped"));

    // Spellbook carries TileFlag::Container in UO tiledata and holds fake spell entries in m_Items.
    world.AddItem(kBackpack, MakeBag(kSpellbook, "Spellbook", true, 0x0EFAu));
    world.AddItem(kSpellbook, MakeItem(kFakeSpellScroll, 0x1F2Du, "Clumsy Scroll"));

    // Level 1 inside Reagent Bag
    world.AddItem(kReagentBag, MakeItem(kBlackPearl, 0x0F7Au, "Black Pearl", 80u));

    // Level 1 -> Level 2 -> Level 3 inside Loot Bag
    world.AddItem(kLootBag, MakeBag(kAlchemyPouch, "Alchemy Pouch", true, 0x0E79u));
    world.AddItem(kAlchemyPouch, MakeItem(kHealPotion, 0x0F0Cu, "Greater Heal Potion", 10u));
    world.AddItem(kAlchemyPouch, MakeBag(kRelicBox, "Relic Box", true, 0x09AAu));
    world.AddItem(
        kRelicBox,
        MakeItem(kKatana, 0x13FFu, "Valorite Katana", 1u, kFlagWeapon | kFlagWearable, "Swing Speed Increase 30%"));

    world.SyncChildCounts();

    // 1) Recursive (All Bags) collection finds direct, 2-level, and 3-level nested items.
    std::vector<GridInventoryEntry> entries;
    GridInventoryCollectStats stats;
    GridInventory_CollectEntries(
        kBackpack, true, MockChildProvider, &world, entries, &stats);

    EXPECT_TRUE(FindEntry(entries, kGold) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kReagentBag) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kBlackPearl) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kLootBag) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kAlchemyPouch) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kHealPotion) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kRelicBox) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kKatana) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kClosedBag) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kSpellbook) != nullptr);

    // Spellbook must NOT be treated as a bag and its internal spell entries must NOT leak!
    const GridInventoryEntry *spellbookEntry = FindEntry(entries, kSpellbook);
    EXPECT_TRUE(spellbookEntry != nullptr && !spellbookEntry->IsContainer);
    EXPECT_TRUE(FindEntry(entries, kFakeSpellScroll) == nullptr);

    // Check depths, parent serials, categories, and breadcrumb paths.
    const GridInventoryEntry *bpEntry = FindEntry(entries, kBlackPearl);
    EXPECT_TRUE(bpEntry != nullptr);
    EXPECT_TRUE(bpEntry->NestDepth == 1u);
    EXPECT_TRUE(bpEntry->ParentSerial == kReagentBag);
    EXPECT_TRUE(bpEntry->Category == ItemCategory::Reagents);
    EXPECT_TRUE(bpEntry->ContainerPath == "Reagent Bag");

    const GridInventoryEntry *potEntry = FindEntry(entries, kHealPotion);
    EXPECT_TRUE(potEntry != nullptr);
    EXPECT_TRUE(potEntry->NestDepth == 2u);
    EXPECT_TRUE(potEntry->ParentSerial == kAlchemyPouch);
    EXPECT_TRUE(potEntry->Category == ItemCategory::Potions);
    EXPECT_TRUE(potEntry->ContainerPath == "Loot Bag > Alchemy Pouch");

    const GridInventoryEntry *katanaEntry = FindEntry(entries, kKatana);
    EXPECT_TRUE(katanaEntry != nullptr);
    EXPECT_TRUE(katanaEntry->NestDepth == 3u);
    EXPECT_TRUE(katanaEntry->ParentSerial == kRelicBox);
    EXPECT_TRUE(katanaEntry->Category == ItemCategory::Gear);
    EXPECT_TRUE(katanaEntry->ContainerPath == "Loot Bag > Alchemy Pouch > Relic Box");

    // Closed bag detected as unopened; trapped pouch skipped from auto-scan list.
    const GridInventoryEntry *closedEntry = FindEntry(entries, kClosedBag);
    EXPECT_TRUE(closedEntry != nullptr && closedEntry->IsContainer && !closedEntry->ContainerOpened);
    EXPECT_TRUE(stats.UnopenedSubBags == 1u);
    EXPECT_TRUE(stats.UnopenedSubBagSerials.size() == 1u);
    EXPECT_TRUE(stats.UnopenedSubBagSerials[0] == kClosedBag);
    EXPECT_TRUE(stats.LoadedSubBags == 4u); // Reagent Bag, Loot Bag, Alchemy Pouch, Relic Box
    EXPECT_TRUE(stats.DirectItems == 6u);
    EXPECT_TRUE(stats.NestedItems == 5u);
    EXPECT_TRUE(stats.CyclesSkipped == 0u);

    // Filtering by category & search query finds deeply nested items!
    std::vector<size_t> reagentIdx;
    GridInventory_FilterAndSort(entries, "", ItemCategory::Reagents, GridSortMode::Name, reagentIdx);
    EXPECT_TRUE(reagentIdx.size() == 1u);
    EXPECT_TRUE(entries[reagentIdx[0]].Serial == kBlackPearl);

    std::vector<size_t> gearIdx;
    GridInventory_FilterAndSort(entries, "swing speed", ItemCategory::Gear, GridSortMode::Name, gearIdx);
    EXPECT_TRUE(gearIdx.size() == 1u);
    EXPECT_TRUE(entries[gearIdx[0]].Serial == kKatana);

    // 2) Direct-only (This Bag) mode returns only direct children of Backpack.
    std::vector<GridInventoryEntry> directOnly;
    GridInventoryCollectStats directStats;
    GridInventory_CollectEntries(
        kBackpack, false, MockChildProvider, &world, directOnly, &directStats);
    EXPECT_TRUE(directOnly.size() == 6u);
    EXPECT_TRUE(directStats.NestedItems == 0u);
    EXPECT_TRUE(FindEntry(directOnly, kBlackPearl) == nullptr);
    EXPECT_TRUE(FindEntry(directOnly, kKatana) == nullptr);
    EXPECT_TRUE(FindEntry(directOnly, kReagentBag) != nullptr);

    // 3) Breadcrumb builder reconstructs full ancestor chain for deeply nested bag.
    const std::vector<uint32_t> crumb =
        GridInventory_BuildBreadcrumb(kBackpack, kRelicBox, MockParentProvider, &world);
    EXPECT_TRUE(crumb.size() == 4u);
    EXPECT_TRUE(crumb[0] == kBackpack);
    EXPECT_TRUE(crumb[1] == kLootBag);
    EXPECT_TRUE(crumb[2] == kAlchemyPouch);
    EXPECT_TRUE(crumb[3] == kRelicBox);
}

void TestCycleProtectionAndMaxDepth()
{
    constexpr uint32_t kRoot = 0x40001000u;
    constexpr uint32_t kBagA = 0x40001001u;
    constexpr uint32_t kBagB = 0x40001002u;
    constexpr uint32_t kItem = 0x40001003u;

    // 1) Cycle: Root -> BagA -> BagB -> BagA, plus BagA -> Root and BagB -> BagB.
    MockWorld cyclic;
    cyclic.AddItem(kRoot, MakeBag(kBagA, "Bag A", true));
    cyclic.AddItem(kBagA, MakeBag(kBagB, "Bag B", true));
    cyclic.AddItem(kBagA, MakeBag(kRoot, "Root Ref", true));
    cyclic.AddItem(kBagB, MakeBag(kBagA, "Cycle To A", true));
    cyclic.AddItem(kBagB, MakeBag(kBagB, "Self Loop", true));
    cyclic.AddItem(kBagB, MakeItem(kItem, 0x0F7Bu, "Blood Moss", 12u));
    cyclic.SyncChildCounts();

    std::vector<GridInventoryEntry> entries;
    GridInventoryCollectStats stats;
    GridInventory_CollectEntries(kRoot, true, MockChildProvider, &cyclic, entries, &stats);

    EXPECT_TRUE(entries.size() == 3u); // BagA, BagB, Blood Moss — zero duplicates, no infinite loop!
    EXPECT_TRUE(FindEntry(entries, kBagA) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kBagB) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kItem) != nullptr);
    EXPECT_TRUE(stats.CyclesSkipped == 3u);

    // Breadcrumb builder also terminates cleanly on cyclic parent chains.
    cyclic.Parents[kBagA] = kBagB;
    cyclic.Parents[kBagB] = kBagA;
    const std::vector<uint32_t> badCrumb =
        GridInventory_BuildBreadcrumb(kRoot, kBagA, MockParentProvider, &cyclic);
    EXPECT_TRUE(badCrumb.size() == 1u && badCrumb[0] == kRoot);

    // 2) Deep chain exceeding kGridInventoryMaxNestDepth (22 nested bags + leaf item).
    MockWorld deep;
    uint32_t prev = 0x40002000u;
    const uint32_t deepRoot = prev;
    for (uint32_t i = 1u; i <= 22u; ++i)
    {
        const uint32_t bagSerial = deepRoot + i;
        deep.AddItem(prev, MakeBag(bagSerial, "Nested Bag", true));
        prev = bagSerial;
    }
    const uint32_t deepLeaf = deepRoot + 100u;
    deep.AddItem(prev, MakeItem(deepLeaf, 0x0F84u, "Garlic", 5u));
    deep.SyncChildCounts();

    std::vector<GridInventoryEntry> deepEntries;
    GridInventoryCollectStats deepStats;
    GridInventory_CollectEntries(deepRoot, true, MockChildProvider, &deep, deepEntries, &deepStats);

    EXPECT_TRUE(deepEntries.size() == kGridInventoryMaxNestDepth);
    EXPECT_TRUE(deepStats.MaxDepthTruncated == 1u);
    EXPECT_TRUE(FindEntry(deepEntries, deepLeaf) == nullptr);
}

void TestPacedSubBagScanner()
{
    GridInventorySubBagScanState scan;
    const uint32_t root = 0x40003000u;
    const std::vector<uint32_t> unopened = { 0x40003001u, 0x40003002u };

    // Inactive scanner never sends unsolicited packets!
    EXPECT_TRUE(GridInventory_StepSubBagScan(scan, root, unopened, false, true, 1000u) == 0u);

    // User clicks "Scan Bags".
    scan.Active = true;
    scan.RootSerial = root;

    // First bag dispatched immediately.
    EXPECT_TRUE(GridInventory_StepSubBagScan(scan, root, unopened, false, true, 1000u) == 0x40003001u);
    EXPECT_TRUE(scan.Active);

    // Waiting while pending bag is still unopened (< timeout).
    EXPECT_TRUE(GridInventory_StepSubBagScan(scan, root, unopened, true, true, 1400u) == 0u);

    // Even if first bag opens quickly at 1300ms, interval pacing waits until 1650ms.
    EXPECT_TRUE(GridInventory_StepSubBagScan(scan, root, { 0x40003002u }, false, true, 1500u) == 0u);

    // After interval elapses, second bag is dispatched.
    EXPECT_TRUE(GridInventory_StepSubBagScan(scan, root, { 0x40003002u }, false, true, 1700u) == 0x40003002u);

    // Suppose second bag is locked and never opens -> times out at 1700 + 1800 = 3500ms,
    // and since it was already attempted, scan completes cleanly without looping!
    EXPECT_TRUE(GridInventory_StepSubBagScan(scan, root, { 0x40003002u }, true, true, 3600u) == 0u);
    EXPECT_TRUE(!scan.Active);
}

bool ApproxEq(float a, float b, float eps = 0.01f)
{
    return std::fabs(a - b) <= eps;
}

void TestResponsiveLayoutReflow()
{
    // Narrow (280px), medium (460px), wide (840px), and ultra-wide (920px) widths.
    const GridInventoryLayout narrow = GridInventory_ComputeLayout(280.0f, 340.0f, false, 12.0f);
    const GridInventoryLayout medium = GridInventory_ComputeLayout(460.0f, 480.0f, false, 12.0f);
    const GridInventoryLayout wide = GridInventory_ComputeLayout(840.0f, 520.0f, false, 12.0f);
    const GridInventoryLayout ultraWide = GridInventory_ComputeLayout(920.0f, 520.0f, false, 12.0f);

    // Slot size and slot gap MUST remain bit-exact constant across EVERY window width & height.
    EXPECT_TRUE(narrow.SlotSize == kGridInventorySlotSize);
    EXPECT_TRUE(medium.SlotSize == kGridInventorySlotSize);
    EXPECT_TRUE(wide.SlotSize == kGridInventorySlotSize);
    EXPECT_TRUE(ultraWide.SlotSize == kGridInventorySlotSize);
    EXPECT_TRUE(narrow.SlotGap == kGridInventorySlotGap);
    EXPECT_TRUE(medium.SlotGap == kGridInventorySlotGap);
    EXPECT_TRUE(wide.SlotGap == kGridInventorySlotGap);
    EXPECT_TRUE(ultraWide.SlotGap == kGridInventorySlotGap);

    // Columns scale up monotonically across narrow -> medium -> wide -> ultra-wide.
    EXPECT_TRUE(narrow.GridColumns >= kGridInventoryMinColumns && narrow.GridColumns <= 5);
    EXPECT_TRUE(medium.GridColumns > narrow.GridColumns);
    EXPECT_TRUE(wide.GridColumns > medium.GridColumns);
    EXPECT_TRUE(ultraWide.GridColumns > wide.GridColumns);
    EXPECT_TRUE(ultraWide.GridColumns <= kGridInventoryMaxColumns);

    // Distributed grid width never overflows available inner grid width and never leaves enough
    // unused space to fit an extra fixed-size column (< SlotSize + SlotGap).
    const float pitch = kGridInventorySlotSize + kGridInventorySlotGap;
    const float narrowAvail = narrow.ContentWidth - 12.0f;
    const float mediumAvail = medium.ContentWidth - 12.0f;
    const float wideAvail = wide.ContentWidth - 12.0f;
    const float ultraWideAvail = ultraWide.ContentWidth - 12.0f;
    EXPECT_TRUE(narrow.GridTotalWidth <= narrowAvail + 0.01f);
    EXPECT_TRUE(medium.GridTotalWidth <= mediumAvail + 0.01f);
    EXPECT_TRUE(wide.GridTotalWidth <= wideAvail + 0.01f);
    EXPECT_TRUE(ultraWide.GridTotalWidth <= ultraWideAvail + 0.01f);
    EXPECT_TRUE((narrowAvail - narrow.GridTotalWidth) < pitch);
    EXPECT_TRUE((mediumAvail - medium.GridTotalWidth) < pitch);
    EXPECT_TRUE((wideAvail - wide.GridTotalWidth) < pitch);
    EXPECT_TRUE((ultraWideAvail - ultraWide.GridTotalWidth) < pitch);

    // Step-by-step simulated drag across widths (260..1200px) and heights (260..860px):
    // SlotSize and icon DrawW/DrawH MUST remain bit-exact invariant at EVERY drag frame,
    // while ONLY columns, rows, and centered grid horizontal offset reflow!
    const float sampleSprites[][2] = {
        { 6.0f, 6.0f },   // Black Pearl
        { 11.0f, 11.0f }, // Key
        { 14.0f, 18.0f }, // Potion
        { 18.0f, 19.0f }, // Pouch
        { 28.0f, 20.0f }, // Gold Coin Pile
        { 44.0f, 44.0f }, // Full 44x44 Container / Art Tile
        { 24.0f, 68.0f }  // Oversized Halberd
    };
    const size_t sampleCount = sizeof(sampleSprites) / sizeof(sampleSprites[0]);
    GridIconFitRect baselineFits[sampleCount];
    for (size_t s = 0; s < sampleCount; ++s)
    {
        baselineFits[s] = GridInventory_ComputeIconFit(
            sampleSprites[s][0], sampleSprites[s][1], kGridInventorySlotSize, kGridInventoryIconPadding);
    }

    int prevCols = 0;
    for (int w = 260; w <= 1200; w += 5)
    {
        const GridInventoryLayout step =
            GridInventory_ComputeLayout(static_cast<float>(w), 480.0f, false, 12.0f);
        EXPECT_TRUE(step.SlotSize == kGridInventorySlotSize);
        EXPECT_TRUE(step.SlotGap == kGridInventorySlotGap);
        EXPECT_TRUE(step.GridColumns >= prevCols);
        EXPECT_TRUE(step.GridColumns >= kGridInventoryMinColumns);
        EXPECT_TRUE(step.GridColumns <= kGridInventoryMaxColumns);
        const float stepAvail = step.ContentWidth - 12.0f;
        EXPECT_TRUE(step.GridTotalWidth <= stepAvail + 0.001f);
        if (step.GridColumns < kGridInventoryMaxColumns)
        {
            EXPECT_TRUE((stepAvail - step.GridTotalWidth) < pitch);
        }
        for (size_t s = 0; s < sampleCount; ++s)
        {
            const GridIconFitRect fit = GridInventory_ComputeIconFit(
                sampleSprites[s][0], sampleSprites[s][1], step.SlotSize, kGridInventoryIconPadding);
            EXPECT_TRUE(fit.Scale == baselineFits[s].Scale);
            EXPECT_TRUE(fit.DrawW == baselineFits[s].DrawW);
            EXPECT_TRUE(fit.DrawH == baselineFits[s].DrawH);
            EXPECT_TRUE(fit.OffsetX == baselineFits[s].OffsetX);
            EXPECT_TRUE(fit.OffsetY == baselineFits[s].OffsetY);
        }
        prevCols = step.GridColumns;
    }

    int prevRows = 0;
    for (int h = 260; h <= 860; h += 20)
    {
        const GridInventoryLayout step =
            GridInventory_ComputeLayout(460.0f, static_cast<float>(h), false, 12.0f);
        EXPECT_TRUE(step.SlotSize == kGridInventorySlotSize);
        EXPECT_TRUE(step.GridColumns == medium.GridColumns);
        EXPECT_TRUE(step.VisibleRows >= prevRows);
        prevRows = step.VisibleRows;
    }

    // Responsive toolbar stacks below 380px and stays 1 sleek row when wider.
    EXPECT_TRUE(narrow.ToolbarStacked);
    EXPECT_TRUE(!medium.ToolbarStacked);
    EXPECT_TRUE(!wide.ToolbarStacked);

    // Category pills wrap onto 2+ rows when narrow, stay 1 row when wide.
    EXPECT_TRUE(narrow.CategoryChipRows >= 2);
    EXPECT_TRUE(medium.CategoryChipRows == 1);
    EXPECT_TRUE(wide.CategoryChipRows == 1);

    // Search + Sort never overflow ContentWidth at any width.
    EXPECT_TRUE(narrow.SearchInputWidth + narrow.SortComboWidth + 6.0f <= narrow.ContentWidth + 0.01f);
    EXPECT_TRUE(medium.SearchInputWidth + medium.SortComboWidth + 6.0f <= medium.ContentWidth + 0.01f);
    EXPECT_TRUE(wide.SearchInputWidth + wide.SortComboWidth + 6.0f <= wide.ContentWidth + 0.01f);
    EXPECT_TRUE(wide.SearchInputWidth > medium.SearchInputWidth);
    EXPECT_TRUE(medium.SearchInputWidth > narrow.SearchInputWidth);

    // Tall vs short height reflow: lengthening shows strictly more visible rows & capacity while SlotSize stays identical!
    const GridInventoryLayout shortWin = GridInventory_ComputeLayout(460.0f, 260.0f, false, 12.0f);
    const GridInventoryLayout tallWin = GridInventory_ComputeLayout(460.0f, 760.0f, false, 12.0f);
    EXPECT_TRUE(shortWin.SlotSize == kGridInventorySlotSize);
    EXPECT_TRUE(tallWin.SlotSize == kGridInventorySlotSize);
    EXPECT_TRUE(tallWin.GridAreaHeight > shortWin.GridAreaHeight + 450.0f);
    EXPECT_TRUE(tallWin.VisibleRows > shortWin.VisibleRows);
    EXPECT_TRUE(tallWin.VisibleCapacity > shortWin.VisibleCapacity);

    // Optional status strip reduces grid area cleanly without pushing footer off-window or altering SlotSize.
    const GridInventoryLayout withStrip = GridInventory_ComputeLayout(460.0f, 480.0f, true, 12.0f);
    EXPECT_TRUE(withStrip.SlotSize == kGridInventorySlotSize);
    EXPECT_TRUE(withStrip.GridAreaHeight < medium.GridAreaHeight);
}

void TestFourEdgeAndCornerResizeGeometry()
{
    GridResizeConstraints c;
    c.MinW = 260.0f;
    c.MinH = 260.0f;
    c.MaxW = 1100.0f;
    c.MaxH = 860.0f;
    c.ViewportX = 0.0f;
    c.ViewportY = 0.0f;
    c.ViewportW = 1280.0f;
    c.ViewportH = 720.0f;
    c.ViewportMargin = 8.0f;

    const GridInventoryRect start = { 400.0f, 120.0f, 440.0f, 400.0f };
    const float startRight = start.X + start.W;   // 840
    const float startBottom = start.Y + start.H;  // 520

    // 1) Hit-testing all 4 edges, all 4 corners, interior, and exterior.
    EXPECT_TRUE(GridInventory_HitTestResize(start, 402.0f, 122.0f) == GridResizeEdge_TopLeft);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 838.0f, 122.0f) == GridResizeEdge_TopRight);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 402.0f, 518.0f) == GridResizeEdge_BottomLeft);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 838.0f, 518.0f) == GridResizeEdge_BottomRight);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 403.0f, 300.0f) == GridResizeEdge_Left);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 837.0f, 300.0f) == GridResizeEdge_Right);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 600.0f, 123.0f) == GridResizeEdge_Top);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 600.0f, 517.0f) == GridResizeEdge_Bottom);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 600.0f, 300.0f) == GridResizeEdge_None);
    EXPECT_TRUE(GridInventory_HitTestResize(start, 200.0f, 300.0f) == GridResizeEdge_None);

    // 2) Left-edge drag adjusts BOTH X and W while keeping right edge bit-exact anchored!
    const GridInventoryRect leftWide =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Left, -100.0f, 0.0f, c);
    EXPECT_TRUE(ApproxEq(leftWide.X, 300.0f));
    EXPECT_TRUE(ApproxEq(leftWide.W, 540.0f));
    EXPECT_TRUE(ApproxEq(leftWide.X + leftWide.W, startRight));
    EXPECT_TRUE(ApproxEq(leftWide.Y, start.Y) && ApproxEq(leftWide.H, start.H));

    // Over-dragging left edge past MinW MUST clamp W=MinW and NEVER shift anchored right edge!
    const GridInventoryRect leftClampMin =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Left, 500.0f, 0.0f, c);
    EXPECT_TRUE(ApproxEq(leftClampMin.W, c.MinW));
    EXPECT_TRUE(ApproxEq(leftClampMin.X, startRight - c.MinW));
    EXPECT_TRUE(ApproxEq(leftClampMin.X + leftClampMin.W, startRight));

    // Over-dragging left edge past viewport left clamps at ViewportMargin and NEVER shifts right edge!
    const GridInventoryRect leftClampVp =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Left, -900.0f, 0.0f, c);
    EXPECT_TRUE(ApproxEq(leftClampVp.X, c.ViewportMargin));
    EXPECT_TRUE(ApproxEq(leftClampVp.X + leftClampVp.W, startRight));

    // 3) Right-edge drag adjusts ONLY W while keeping left edge anchored.
    const GridInventoryRect rightWide =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Right, 120.0f, 0.0f, c);
    EXPECT_TRUE(ApproxEq(rightWide.X, start.X));
    EXPECT_TRUE(ApproxEq(rightWide.W, 560.0f));

    const GridInventoryRect rightClampVp =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Right, 900.0f, 0.0f, c);
    EXPECT_TRUE(ApproxEq(rightClampVp.X, start.X));
    EXPECT_TRUE(ApproxEq(rightClampVp.X + rightClampVp.W, c.ViewportW - c.ViewportMargin));

    // 4) Top-edge drag adjusts BOTH Y and H while keeping bottom edge bit-exact anchored!
    const GridInventoryRect topTall =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Top, 0.0f, -60.0f, c);
    EXPECT_TRUE(ApproxEq(topTall.Y, 60.0f));
    EXPECT_TRUE(ApproxEq(topTall.H, 460.0f));
    EXPECT_TRUE(ApproxEq(topTall.Y + topTall.H, startBottom));

    // Over-dragging top edge past MinH clamps H=MinH without moving anchored bottom edge!
    const GridInventoryRect topClampMin =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Top, 0.0f, 400.0f, c);
    EXPECT_TRUE(ApproxEq(topClampMin.H, c.MinH));
    EXPECT_TRUE(ApproxEq(topClampMin.Y, startBottom - c.MinH));
    EXPECT_TRUE(ApproxEq(topClampMin.Y + topClampMin.H, startBottom));

    // Over-dragging top edge past viewport top clamps Y=ViewportMargin without moving bottom edge!
    const GridInventoryRect topClampVp =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Top, 0.0f, -400.0f, c);
    EXPECT_TRUE(ApproxEq(topClampVp.Y, c.ViewportMargin));
    EXPECT_TRUE(ApproxEq(topClampVp.Y + topClampVp.H, startBottom));

    // 5) Bottom-edge drag adjusts ONLY H while keeping top edge anchored.
    const GridInventoryRect bottomTall =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_Bottom, 0.0f, 100.0f, c);
    EXPECT_TRUE(ApproxEq(bottomTall.Y, start.Y));
    EXPECT_TRUE(ApproxEq(bottomTall.H, 500.0f));

    // 6) All 4 corner drags preserve their anchored opposite corners even under extreme clamping!
    const GridInventoryRect tlDrag =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_TopLeft, -80.0f, -50.0f, c);
    EXPECT_TRUE(ApproxEq(tlDrag.X + tlDrag.W, startRight));
    EXPECT_TRUE(ApproxEq(tlDrag.Y + tlDrag.H, startBottom));
    EXPECT_TRUE(ApproxEq(tlDrag.W, 520.0f) && ApproxEq(tlDrag.H, 450.0f));

    const GridInventoryRect trClamp =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_TopRight, -999.0f, 999.0f, c);
    EXPECT_TRUE(ApproxEq(trClamp.X, start.X));
    EXPECT_TRUE(ApproxEq(trClamp.Y + trClamp.H, startBottom));
    EXPECT_TRUE(ApproxEq(trClamp.W, c.MinW) && ApproxEq(trClamp.H, c.MinH));

    const GridInventoryRect blClamp =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_BottomLeft, 999.0f, -999.0f, c);
    EXPECT_TRUE(ApproxEq(blClamp.X + blClamp.W, startRight));
    EXPECT_TRUE(ApproxEq(blClamp.Y, start.Y));
    EXPECT_TRUE(ApproxEq(blClamp.W, c.MinW) && ApproxEq(blClamp.H, c.MinH));

    const GridInventoryRect brDrag =
        GridInventory_ApplyResizeDrag(start, GridResizeEdge_BottomRight, 100.0f, 80.0f, c);
    EXPECT_TRUE(ApproxEq(brDrag.X, start.X) && ApproxEq(brDrag.Y, start.Y));
    EXPECT_TRUE(ApproxEq(brDrag.W, 540.0f) && ApproxEq(brDrag.H, 480.0f));

    // 7) Move drag clamps cleanly inside viewport.
    const GridInventoryRect moved =
        GridInventory_ApplyMoveDrag(start, 2000.0f, -500.0f, c);
    EXPECT_TRUE(ApproxEq(moved.X, c.ViewportW - c.ViewportMargin - start.W));
    EXPECT_TRUE(ApproxEq(moved.Y, c.ViewportMargin));
}

void TestSmartIconFitAndOpaqueBounds()
{
    // 1) Trimming a 6x6 Black Pearl sitting inside a 44x44 transparent UO canvas.
    std::vector<uint16_t> canvas(44u * 44u, 0u);
    for (int y = 20; y < 26; ++y)
    {
        for (int x = 19; x < 25; ++x)
        {
            canvas[static_cast<size_t>(y * 44 + x)] = 0x7FFFu;
        }
    }
    int minX = 0, minY = 0, trimW = 0, trimH = 0;
    EXPECT_TRUE(GridInventory_ComputeOpaqueBounds(canvas.data(), 44, 44, minX, minY, trimW, trimH));
    EXPECT_TRUE(minX == 19 && minY == 20 && trimW == 6 && trimH == 6);

    // Empty sprite returns false cleanly.
    std::vector<uint16_t> emptyCanvas(16u * 16u, 0u);
    EXPECT_TRUE(!GridInventory_ComputeOpaqueBounds(emptyCanvas.data(), 16, 16, minX, minY, trimW, trimH));

    // 2) Small native UO sprites MUST stay strict 1:1 native size (scale == 1.0f, NEVER upscaled!).
    const float slot = kGridInventorySlotSize;
    const float pad = kGridInventoryIconPadding;
    const float avail = slot - 2.0f * pad; // 44.0f

    const GridIconFitRect pearlFit = GridInventory_ComputeIconFit(6.0f, 6.0f, slot, pad);
    EXPECT_TRUE(pearlFit.Scale == 1.0f);
    EXPECT_TRUE(pearlFit.DrawW == 6.0f && pearlFit.DrawH == 6.0f);
    EXPECT_TRUE(ApproxEq(pearlFit.OffsetX, std::floor((slot - 6.0f) * 0.5f)));
    EXPECT_TRUE(ApproxEq(pearlFit.OffsetY, std::floor((slot - 6.0f) * 0.5f)));

    const GridIconFitRect keyFit = GridInventory_ComputeIconFit(11.0f, 11.0f, slot, pad);
    EXPECT_TRUE(keyFit.Scale == 1.0f);
    EXPECT_TRUE(keyFit.DrawW == 11.0f && keyFit.DrawH == 11.0f);

    const GridIconFitRect potionFit = GridInventory_ComputeIconFit(14.0f, 18.0f, slot, pad);
    EXPECT_TRUE(potionFit.Scale == 1.0f);
    EXPECT_TRUE(potionFit.DrawW == 14.0f && potionFit.DrawH == 18.0f);

    const GridIconFitRect pouchFit = GridInventory_ComputeIconFit(18.0f, 19.0f, slot, pad);
    EXPECT_TRUE(pouchFit.Scale == 1.0f);
    EXPECT_TRUE(pouchFit.DrawW == 18.0f && pouchFit.DrawH == 19.0f);

    const GridIconFitRect goldPileFit = GridInventory_ComputeIconFit(28.0f, 20.0f, slot, pad);
    EXPECT_TRUE(goldPileFit.Scale == 1.0f);
    EXPECT_TRUE(goldPileFit.DrawW == 28.0f && goldPileFit.DrawH == 20.0f);

    // 3) Full native 44x44 UO static art sprite also stays exact 1:1 centered inside 48px slot.
    const GridIconFitRect bagFit = GridInventory_ComputeIconFit(44.0f, 44.0f, slot, pad);
    EXPECT_TRUE(bagFit.Scale == 1.0f);
    EXPECT_TRUE(bagFit.DrawW == 44.0f && bagFit.DrawH == 44.0f);
    EXPECT_TRUE(ApproxEq(bagFit.OffsetX, pad) && ApproxEq(bagFit.OffsetY, pad));

    // 4) Only oversized items (> availSize) clamp down proportionally so they never overflow the slot border.
    const GridIconFitRect halberdFit = GridInventory_ComputeIconFit(24.0f, 68.0f, slot, pad);
    EXPECT_TRUE(halberdFit.Scale < 1.0f);
    EXPECT_TRUE(ApproxEq(halberdFit.DrawH, avail));
    EXPECT_TRUE(halberdFit.DrawW <= avail);
    EXPECT_TRUE(ApproxEq(halberdFit.DrawW / halberdFit.DrawH, 24.0f / 68.0f, 0.005f));

    const GridIconFitRect widePolearmFit = GridInventory_ComputeIconFit(72.0f, 20.0f, slot, pad);
    EXPECT_TRUE(widePolearmFit.Scale < 1.0f);
    EXPECT_TRUE(ApproxEq(widePolearmFit.DrawW, avail));
    EXPECT_TRUE(widePolearmFit.DrawH <= avail);
    EXPECT_TRUE(ApproxEq(widePolearmFit.DrawW / widePolearmFit.DrawH, 72.0f / 20.0f, 0.005f));

    // 5) Stack draw graphics: gold stacks resolve to coin piles; stackable reagents double-draw.
    bool dbl = false;
    EXPECT_TRUE(GridInventory_ResolveStackDrawGraphic(0x0EEDu, 1u, kFlagGeneric, dbl) == 0x0EEDu && !dbl);
    EXPECT_TRUE(GridInventory_ResolveStackDrawGraphic(0x0EEDu, 4u, kFlagGeneric, dbl) == 0x0EEEu && !dbl);
    EXPECT_TRUE(GridInventory_ResolveStackDrawGraphic(0x0EEDu, 7481u, kFlagGeneric, dbl) == 0x0EEFu && !dbl);
    EXPECT_TRUE(GridInventory_ResolveStackDrawGraphic(0x0F7Au, 20000u, kFlagGeneric, dbl) == 0x0F7Au && dbl);
    EXPECT_TRUE(GridInventory_ResolveStackDrawGraphic(0x0F7Au, 1u, kFlagGeneric, dbl) == 0x0F7Au && !dbl);
}

void TestClosedSyncedNestedBagsAndSilentSync()
{
    constexpr uint32_t kBackpack = 0x40005000u;
    constexpr uint32_t kGearBag = 0x40005010u;
    constexpr uint32_t kWeaponPouch = 0x40005011u;
    constexpr uint32_t kEmptySyncedBag = 0x40005012u;
    constexpr uint32_t kLockedUnsyncedBox = 0x40005013u;
    constexpr uint32_t kTrappedPouch = 0x40005014u;

    constexpr uint32_t kShield = 0x40005100u;
    constexpr uint32_t kBroadSword = 0x40005101u;
    constexpr uint32_t kBandages = 0x40005102u;
    constexpr uint32_t kHealPot = 0x40005103u;

    // ZERO open classic CGumpContainer gumps: every bag has Opened == false,
    // while synced bags have ContentsSynced == true (from silent 0x3C or preserved on close).
    MockWorld world;
    world.AddItem(kBackpack, MakeBag(kGearBag, "Gear Bag", /*opened=*/false, 0x0E76u, "", /*contentsSynced=*/true));
    world.AddItem(kBackpack, MakeBag(kEmptySyncedBag, "Spare Bag", /*opened=*/false, 0x0E76u, "", /*contentsSynced=*/true));
    world.AddItem(kBackpack, MakeBag(kLockedUnsyncedBox, "Locked Box", /*opened=*/false, 0x09AAu, "Locked", /*contentsSynced=*/false));
    world.AddItem(kBackpack, MakeBag(kTrappedPouch, "Pouch", /*opened=*/false, 0x0E79u, "Trapped", /*contentsSynced=*/false));

    world.AddItem(kGearBag, MakeItem(kShield, 0x1B76u, "Heater Shield", 1u, kFlagWearable, "Defense Chance Increase 15%"));
    world.AddItem(kGearBag, MakeBag(kWeaponPouch, "Weapon Pouch", /*opened=*/false, 0x0E79u, "", /*contentsSynced=*/true));
    world.AddItem(kWeaponPouch, MakeItem(kBroadSword, 0x0F5Eu, "Runic Broadsword", 1u, kFlagWeapon | kFlagWearable, "Damage Increase 40%"));
    world.AddItem(kWeaponPouch, MakeItem(kBandages, 0x0E21u, "Clean Bandage", 150u, kFlagGeneric));
    world.AddItem(kWeaponPouch, MakeItem(kHealPot, 0x0F0Cu, "Greater Heal Potion", 12u));

    world.SyncChildCounts();

    std::vector<GridInventoryEntry> entries;
    GridInventoryCollectStats stats;
    GridInventory_CollectEntries(
        kBackpack, /*includeSubBags=*/true, MockChildProvider, &world, entries, &stats);

    // 1) All equipment & supplies inside closed (Opened == false) nested sub-bags MUST be detected!
    const GridInventoryEntry *shield = FindEntry(entries, kShield);
    EXPECT_TRUE(shield != nullptr);
    EXPECT_TRUE(shield->NestDepth == 1u && shield->ParentSerial == kGearBag);
    EXPECT_TRUE(shield->Category == ItemCategory::Gear);
    EXPECT_TRUE(shield->ContainerPath == "Gear Bag");

    const GridInventoryEntry *sword = FindEntry(entries, kBroadSword);
    EXPECT_TRUE(sword != nullptr);
    EXPECT_TRUE(sword->NestDepth == 2u && sword->ParentSerial == kWeaponPouch);
    EXPECT_TRUE(sword->Category == ItemCategory::Gear);
    EXPECT_TRUE(sword->ContainerPath == "Gear Bag > Weapon Pouch");

    const GridInventoryEntry *bandages = FindEntry(entries, kBandages);
    EXPECT_TRUE(bandages != nullptr && bandages->Count == 150u && bandages->NestDepth == 2u);

    const GridInventoryEntry *healPot = FindEntry(entries, kHealPot);
    EXPECT_TRUE(healPot != nullptr && healPot->Count == 12u && healPot->Category == ItemCategory::Potions);

    // 2) Empty synced closed sub-bag is marked loaded (NOT unopened!) despite Opened == false & ChildCount == 0!
    const GridInventoryEntry *emptySynced = FindEntry(entries, kEmptySyncedBag);
    EXPECT_TRUE(emptySynced != nullptr && emptySynced->IsContainer);
    EXPECT_TRUE(emptySynced->ContainerOpened);
    EXPECT_TRUE(emptySynced->ChildCount == 0u);

    // Loaded sub-bags: Gear Bag, Weapon Pouch, Spare Bag = 3.
    // Unopened sub-bags: ONLY Locked Box = 1 (trapped pouch skipped, empty synced bag loaded).
    EXPECT_TRUE(stats.LoadedSubBags == 3u);
    EXPECT_TRUE(stats.UnopenedSubBags == 1u);
    EXPECT_TRUE(stats.UnopenedSubBagSerials.size() == 1u && stats.UnopenedSubBagSerials[0] == kLockedUnsyncedBox);

    // Search & filter finds gear inside closed nested sub-bags immediately.
    std::vector<size_t> gearIdx;
    GridInventory_FilterAndSort(entries, "damage increase", ItemCategory::Gear, GridSortMode::Name, gearIdx);
    EXPECT_TRUE(gearIdx.size() == 1u && entries[gearIdx[0]].Serial == kBroadSword);

    // 3) Silent sync mode suppresses legacy double-click "Scan Bags" gump popups completely!
    EXPECT_TRUE(GridInventory_ResolveSyncAction(true, true, 0u) == GridInventorySyncAction::None);
    EXPECT_TRUE(GridInventory_ResolveSyncAction(true, false, 0u) == GridInventorySyncAction::SilentResync);
    EXPECT_TRUE(GridInventory_ResolveSyncAction(true, true, stats.UnopenedSubBags) ==
                GridInventorySyncAction::SilentResync);
    EXPECT_TRUE(!GridInventory_ShouldLegacyDoubleClickScan(/*silentSyncAvailable=*/true, /*scanActive=*/true));

    // Legacy server fallback (no Cap_SilentInventorySync) still allows paced scan cleanly.
    EXPECT_TRUE(GridInventory_ResolveSyncAction(false, true, 0u) == GridInventorySyncAction::None);
    EXPECT_TRUE(GridInventory_ResolveSyncAction(false, false, 0u) ==
                GridInventorySyncAction::LegacyDoubleClickScan);
    EXPECT_TRUE(GridInventory_ResolveSyncAction(false, true, 1u) ==
                GridInventorySyncAction::LegacyDoubleClickScan);
    EXPECT_TRUE(GridInventory_ShouldLegacyDoubleClickScan(/*silentSyncAvailable=*/false, /*scanActive=*/true));
    EXPECT_TRUE(!GridInventory_ShouldLegacyDoubleClickScan(/*silentSyncAvailable=*/false, /*scanActive=*/false));

    // 4) ItemCounters rules also suppress legacy double-click recount & bag-open queueing under silent sync!
    EXPECT_TRUE(!xuoassist::ItemCounters_ShouldRunRecount(true, true, true, false, /*silentSyncActive=*/true));
    EXPECT_TRUE(!xuoassist::ItemCounters_ShouldRunRecount(true, false, true, false, /*silentSyncActive=*/true));
    EXPECT_TRUE(xuoassist::ItemCounters_ShouldRunRecount(true, false, true, false, /*silentSyncActive=*/false));

    xuoassist::ContainerChangeInput chg;
    chg.InsidePlayerBackpack = true;
    chg.ContainerOpened = false;
    chg.IsNewSubcontainer = true;
    chg.MatchesTrackedCounter = true;
    chg.AutoRecountEnabled = true;
    chg.SkipPouches = false;
    chg.TargetBagGraphic = 0x0E76u;
    chg.SilentSyncActive = true;
    EXPECT_TRUE(xuoassist::ItemCounters_DecideContainerChange(chg) ==
                xuoassist::ContainerChangeAction::RefreshCountsOnly);
    chg.SilentSyncActive = false;
    EXPECT_TRUE(xuoassist::ItemCounters_DecideContainerChange(chg) ==
                xuoassist::ContainerChangeAction::RefreshAndQueueBagOpen);

    // 5) Guard strict 1:1 native icon & fixed 48px slot size invariants remain unbroken.
    EXPECT_TRUE(kGridInventorySlotSize == 48.0f);
    const GridIconFitRect nativeIcon = GridInventory_ComputeIconFit(16.0f, 16.0f, kGridInventorySlotSize, kGridInventoryIconPadding);
    EXPECT_TRUE(nativeIcon.Scale == 1.0f && nativeIcon.DrawW == 16.0f && nativeIcon.DrawH == 16.0f);
}

void TestStackableAggregationAcrossBags()
{
    constexpr uint32_t kBackpack = 0x40006000u;
    constexpr uint32_t kPouchA = 0x40006010u;
    constexpr uint32_t kPouchB = 0x40006011u;

    constexpr uint32_t kGoldMain = 0x40006100u;
    constexpr uint32_t kGoldSub = 0x40006101u;
    constexpr uint32_t kWhiteCoinsMain = 0x40006102u;
    constexpr uint32_t kWhiteCoinsSub = 0x40006103u;
    constexpr uint32_t kCyanCoins = 0x40006104u;
    constexpr uint32_t kMandrakeSub = 0x40006105u;
    constexpr uint32_t kMandrakeMain = 0x40006106u;
    constexpr uint32_t kMandrakeSub2 = 0x40006107u;
    constexpr uint32_t kGreaterPoisonA = 0x40006108u;
    constexpr uint32_t kGreaterPoisonB = 0x40006109u;
    constexpr uint32_t kLesserPoison = 0x4000610Au;
    constexpr uint32_t kSinglePearlA = 0x4000610Bu;
    constexpr uint32_t kSinglePearlB = 0x4000610Cu;
    constexpr uint32_t kKeyA = 0x4000610Du;
    constexpr uint32_t kKeyB = 0x4000610Eu;
    constexpr uint32_t kQuestBandage = 0x4000610Fu;
    constexpr uint32_t kRegularBandage = 0x40006110u;

    MockWorld world;
    world.AddItem(kBackpack, MakeBag(kPouchA, "Pouch A", true, 0x0E79u));
    world.AddItem(kBackpack, MakeBag(kPouchB, "Pouch B", true, 0x0E79u));

    // Gold coins split across Backpack (8028) and Pouch A (7481), OPL count-prefixed + singular/plural.
    world.AddItem(kBackpack, MakeItem(kGoldMain, 0x0EEDu, "8028 Gold Coins", 8028u, kFlagGeneric));
    world.AddItem(kPouchA, MakeItem(kGoldSub, 0x0EEDu, "7,481 Gold Coins", 7481u, kFlagGeneric));

    // White-hued coins (20,000 + 559) vs Cyan-hued coins (205) — same hue merges, distinct hue stays separate.
    GridInventoryRawItem whiteMain = MakeItem(kWhiteCoinsMain, 0x0EEDu, "20000 Silver Coins", 20000u, kFlagGeneric);
    whiteMain.RawColor = 0x0481u;
    GridInventoryRawItem whiteSub = MakeItem(kWhiteCoinsSub, 0x0EEDu, "559 silver coin", 559u, kFlagGeneric);
    whiteSub.RawColor = 0x0481u;
    GridInventoryRawItem cyan = MakeItem(kCyanCoins, 0x0EEDu, "205 Arcane Coins", 205u, kFlagGeneric);
    cyan.RawColor = 0x04F2u;
    world.AddItem(kBackpack, whiteMain);
    world.AddItem(kPouchA, whiteSub);
    world.AddItem(kBackpack, cyan);

    // Reagents across 3 locations with plural, singular, and article-prefixed names.
    world.AddItem(kPouchA, MakeItem(kMandrakeSub, 0x0F86u, "64 Mandrake Roots", 64u, kFlagGeneric));
    world.AddItem(kBackpack, MakeItem(kMandrakeMain, 0x0F86u, "a Mandrake Root", 1u, kFlagGeneric));
    world.AddItem(kPouchB, MakeItem(kMandrakeSub2, 0x0F86u, "Mandrake Root", 1u, kFlagGeneric));

    // Same-graphic potions: Greater Poison merges across bags, Lesser Poison stays distinct!
    world.AddItem(kPouchA, MakeItem(kGreaterPoisonA, 0x0F0Au, "6 Greater Poison Potions", 6u, kFlagGeneric));
    world.AddItem(kBackpack, MakeItem(kGreaterPoisonB, 0x0F0Au, "Greater Poison Potion", 1u, kFlagGeneric));
    world.AddItem(kBackpack, MakeItem(kLesserPoison, 0x0F0Au, "Lesser Poison Potion", 1u, kFlagGeneric));

    // Two single-item stacks across bags -> Count == 2, MaxSingleStackCount == 1 (cannot split).
    world.AddItem(kBackpack, MakeItem(kSinglePearlA, 0x0F7Au, "Black Pearl", 1u, kFlagGeneric));
    world.AddItem(kPouchB, MakeItem(kSinglePearlB, 0x0F7Au, "a black pearl", 1u, kFlagGeneric));

    // Non-stackable keys MUST NEVER merge!
    world.AddItem(kBackpack, MakeItem(kKeyA, 0x100Fu, "Gold Key", 1u, 0ULL));
    world.AddItem(kPouchA, MakeItem(kKeyB, 0x100Fu, "Gold Key", 1u, 0ULL));

    // Quest-tagged stackable MUST NOT merge with regular stackable of same graphic & hue.
    world.AddItem(kBackpack, MakeItem(kQuestBandage, 0x0E21u, "Clean Bandages", 5u, kFlagGeneric, "Quest Item"));
    world.AddItem(kPouchA, MakeItem(kRegularBandage, 0x0E21u, "10 Clean Bandages", 10u, kFlagGeneric));

    world.SyncChildCounts();

    std::vector<GridInventoryEntry> entries;
    GridInventoryCollectStats stats;
    GridInventory_CollectEntries(kBackpack, true, MockChildProvider, &world, entries, &stats);
    EXPECT_TRUE(entries.size() == 19u);

    GridInventory_AggregateStackables(entries);

    // 2 pouches + 1 gold + 1 white coins + 1 cyan coins + 1 mandrake + 1 greater poison +
    // 1 lesser poison + 1 black pearl + 2 keys + 1 quest bandage + 1 regular bandage = 13 slots!
    EXPECT_TRUE(entries.size() == 13u);

    // Gold merged: 8028 + 7481 = 15509; primary Serial = largest stack (kGoldMain), MaxSingleStackCount = 8028.
    const GridInventoryEntry *gold = FindEntry(entries, kGoldMain);
    EXPECT_TRUE(gold != nullptr);
    EXPECT_TRUE(FindEntry(entries, kGoldSub) == nullptr);
    EXPECT_TRUE(gold->Count == 15509u);
    EXPECT_TRUE(gold->MaxSingleStackCount == 8028u);
    EXPECT_TRUE(gold->StackSources.size() == 2u);
    EXPECT_TRUE(gold->DrawGraphic == 0x0EEFu);

    // White coins merged: 20000 + 559 = 20559; Cyan coins untouched at 205.
    const GridInventoryEntry *white = FindEntry(entries, kWhiteCoinsMain);
    EXPECT_TRUE(white != nullptr && white->Count == 20559u && white->MaxSingleStackCount == 20000u);
    EXPECT_TRUE(FindEntry(entries, kWhiteCoinsSub) == nullptr);
    const GridInventoryEntry *cyanE = FindEntry(entries, kCyanCoins);
    EXPECT_TRUE(cyanE != nullptr && cyanE->Count == 205u);

    // Mandrake root merged across 3 bags: 64 + 1 + 1 = 66; primary = kMandrakeSub (64).
    const GridInventoryEntry *mandrake = FindEntry(entries, kMandrakeSub);
    EXPECT_TRUE(mandrake != nullptr && mandrake->Count == 66u && mandrake->MaxSingleStackCount == 64u);
    EXPECT_TRUE(mandrake->StackSources.size() == 3u && mandrake->DoubleDraw);

    // Potions: Greater Poison merged (7), Lesser Poison kept separate (1).
    const GridInventoryEntry *gPoison = FindEntry(entries, kGreaterPoisonA);
    const GridInventoryEntry *lPoison = FindEntry(entries, kLesserPoison);
    EXPECT_TRUE(gPoison != nullptr && gPoison->Count == 7u && gPoison->StackSources.size() == 2u);
    EXPECT_TRUE(lPoison != nullptr && lPoison->Count == 1u);

    // Two single-count Black Pearls: Count == 2, DoubleDraw == true, MaxSingleStackCount == 1!
    const GridInventoryEntry *pearl = FindEntry(entries, kSinglePearlA);
    EXPECT_TRUE(pearl != nullptr && pearl->Count == 2u && pearl->MaxSingleStackCount == 1u && pearl->DoubleDraw);

    // Non-stackables and containers remain separate.
    EXPECT_TRUE(FindEntry(entries, kKeyA) != nullptr && FindEntry(entries, kKeyB) != nullptr);
    EXPECT_TRUE(FindEntry(entries, kPouchA) != nullptr && FindEntry(entries, kPouchB) != nullptr);

    // Quest vs Regular bandages remain separate.
    EXPECT_TRUE(FindEntry(entries, kQuestBandage) != nullptr && FindEntry(entries, kRegularBandage) != nullptr);

    // Misc category filter works cleanly (gold, coins, keys, regular bandages, pouches; excludes reagents/potions/quest).
    std::vector<size_t> miscIdx;
    GridInventory_FilterAndSort(entries, "", ItemCategory::Misc, GridSortMode::Name, miscIdx);
    bool foundGoldInMisc = false;
    bool foundReagentInMisc = false;
    bool foundQuestInMisc = false;
    for (size_t idx : miscIdx)
    {
        if (entries[idx].Serial == kGoldMain) foundGoldInMisc = true;
        if (entries[idx].Category == ItemCategory::Reagents) foundReagentInMisc = true;
        if (entries[idx].Category == ItemCategory::Quest) foundQuestInMisc = true;
    }
    EXPECT_TRUE(foundGoldInMisc && !foundReagentInMisc && !foundQuestInMisc);
}

void TestLongPressSplitAndDragParity()
{
    // 1) Long-press on gold stack (> 1) without Shift opens Split after delay (with 0px mouse movement).
    GridSlotPressState st;
    st.Serial = 0x40007001u;
    st.IsStackable = true;
    st.MaxSingleStackCount = 8028u;
    st.StartTicks = 1000u;
    st.StartMouseX = 200.0f;
    st.StartMouseY = 300.0f;

    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 1200u, 200.0f, 300.0f, true, false, 350u, 5.0f) ==
                GridSlotPressAction::None);
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 1349u, 202.0f, 301.0f, true, false, 350u, 5.0f) ==
                GridSlotPressAction::None);
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 1350u, 200.0f, 300.0f, true, false, 350u, 5.0f) ==
                GridSlotPressAction::OpenSplit);
    // Subsequent frames while button stays down MUST NOT re-trigger.
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 1500u, 200.0f, 300.0f, true, false, 350u, 5.0f) ==
                GridSlotPressAction::None);
    // Releasing mouse resets state cleanly.
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 1520u, 200.0f, 300.0f, false, false, 350u, 5.0f) ==
                GridSlotPressAction::None);
    EXPECT_TRUE(st.Serial == 0u && !st.Triggered);

    // 2) Shift + long-press on gold picks up whole stack immediately (classic UO parity).
    st = GridSlotPressState{ 0x40007001u, true, 8028u, 2000u, 200.0f, 300.0f, false };
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 2360u, 200.0f, 300.0f, true, true, 350u, 5.0f) ==
                GridSlotPressAction::PickupWhole);

    // 3) Dragging >= 5px without Shift on gold opens Split; with Shift picks up whole stack.
    st = GridSlotPressState{ 0x40007001u, true, 8028u, 3000u, 200.0f, 300.0f, false };
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 3020u, 206.0f, 300.0f, true, false, 350u, 5.0f) ==
                GridSlotPressAction::OpenSplit);

    st = GridSlotPressState{ 0x40007001u, true, 8028u, 3100u, 200.0f, 300.0f, false };
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 3120u, 206.0f, 300.0f, true, true, 350u, 5.0f) ==
                GridSlotPressAction::PickupWhole);

    // 4) Non-stackable OR merged stack with MaxSingleStackCount == 1 ALWAYS picks up whole stack (never splits).
    st = GridSlotPressState{ 0x40007002u, true, 1u, 4000u, 100.0f, 100.0f, false };
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 4400u, 100.0f, 100.0f, true, false, 350u, 5.0f) ==
                GridSlotPressAction::PickupWhole);

    st = GridSlotPressState{ 0x40007003u, false, 1u, 5000u, 100.0f, 100.0f, false };
    EXPECT_TRUE(GridInventory_EvaluateSlotPress(st, 5400u, 100.0f, 100.0f, true, false, 350u, 5.0f) ==
                GridSlotPressAction::PickupWhole);
}

void TestNameSortingAndSmartDropTargets()
{
    // 1) Name sorting ignores leading OPL count digits & articles ("100 Arrows", "3 Cure Potions", "a Bandage").
    EXPECT_TRUE(GridInventory_NormalizeSortName("8,028 Gold Coins") == "gold coins");
    EXPECT_TRUE(GridInventory_NormalizeSortName("a Black Pearl") == "black pearl");
    EXPECT_TRUE(GridInventory_NormalizeSortName("an Arrow") == "arrow");
    EXPECT_TRUE(GridInventory_NormalizeStackName("8028 Gold Coins") == GridInventory_NormalizeStackName("Gold Coin"));
    EXPECT_TRUE(GridInventory_NormalizeStackName("80 Blood Moss") == "blood moss");
    EXPECT_TRUE(GridInventory_NormalizeStackName("10 Torches") == "torch");
    EXPECT_TRUE(GridInventory_NormalizeStackName("5 Berries") == "berry");

    constexpr uint32_t kRoot = 0x40008000u;
    MockWorld world;
    world.AddItem(kRoot, MakeItem(0x40008001u, 0x0F3Fu, "100 Arrows", 100u, kFlagGeneric));
    world.AddItem(kRoot, MakeItem(0x40008002u, 0x0F0Cu, "12 Greater Heal Potions", 12u, kFlagGeneric));
    world.AddItem(kRoot, MakeItem(0x40008003u, 0x0EEDu, "8028 Gold Coins", 8028u, kFlagGeneric));
    world.AddItem(kRoot, MakeItem(0x40008004u, 0x0F07u, "3 Cure Potions", 3u, kFlagGeneric));
    world.AddItem(kRoot, MakeItem(0x40008005u, 0x0E21u, "a Bandage", 1u, kFlagGeneric));
    world.SyncChildCounts();

    std::vector<GridInventoryEntry> entries;
    GridInventory_CollectEntries(kRoot, true, MockChildProvider, &world, entries);

    std::vector<size_t> sorted;
    GridInventory_FilterAndSort(entries, "", ItemCategory::All, GridSortMode::Name, sorted);
    EXPECT_TRUE(sorted.size() == 5u);
    EXPECT_TRUE(entries[sorted[0]].Serial == 0x40008001u); // Arrows
    EXPECT_TRUE(entries[sorted[1]].Serial == 0x40008005u); // Bandage
    EXPECT_TRUE(entries[sorted[2]].Serial == 0x40008004u); // Cure Potions
    EXPECT_TRUE(entries[sorted[3]].Serial == 0x40008003u); // Gold Coins
    EXPECT_TRUE(entries[sorted[4]].Serial == 0x40008002u); // Greater Heal Potions

    // 2) Smart drop targeting: matching stack prefers stack with room below 60,000 cap; books accept drops.
    GridInventoryEntry goldEntry;
    goldEntry.Serial = 0x40009001u;
    goldEntry.Graphic = 0x0EEDu;
    goldEntry.Hue = 0u;
    goldEntry.IsStackable = true;
    goldEntry.StackSources = {
        { 0x40009001u, kRoot, 60000u, 0u, "" },
        { 0x40009002u, 0x40009010u, 5000u, 1u, "Pouch" }
    };
    CursorDragState cursorGold{ true, 0x40009099u, 0x0EEDu, 0u, 1000u };
    EXPECT_TRUE(GridInventory_ResolveDropTarget(cursorGold, goldEntry, kRoot) == 0x40009002u);

    // Different hue does NOT stack onto gold -> falls back to active container.
    CursorDragState cursorWhiteCoins{ true, 0x4000909Au, 0x0EEDu, 0x0481u, 100u };
    EXPECT_TRUE(GridInventory_ResolveDropTarget(cursorWhiteCoins, goldEntry, kRoot) == kRoot);

    // Dropping onto a spellbook targets the spellbook directly.
    GridInventoryEntry spellbook;
    spellbook.Serial = 0x40009050u;
    spellbook.Graphic = 0x0EFAu;
    spellbook.IsContainer = false;
    CursorDragState cursorScroll{ true, 0x4000909Bu, 0x1F2Du, 0u, 1u };
    EXPECT_TRUE(GridInventory_ResolveDropTarget(cursorScroll, spellbook, kRoot) == 0x40009050u);
}

} // namespace

int main()
{
    TestTwoAndThreeLevelNestedDiscovery();
    TestCycleProtectionAndMaxDepth();
    TestPacedSubBagScanner();
    TestResponsiveLayoutReflow();
    TestFourEdgeAndCornerResizeGeometry();
    TestSmartIconFitAndOpaqueBounds();
    TestClosedSyncedNestedBagsAndSilentSync();
    TestStackableAggregationAcrossBags();
    TestLongPressSplitAndDragParity();
    TestNameSortingAndSmartDropTargets();

    if (g_Failures > 0)
    {
        std::fprintf(stderr, "grid_inventory_test: %d failure(s)\n", g_Failures);
        return 1;
    }
    std::printf("grid_inventory_test: all tests passed\n");
    return 0;
}
