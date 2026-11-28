// SPDX-License-Identifier: AGPL-3.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <map>
#include <set>
#include <vector>

#include "Assistant/core/playerinventory.h"

namespace
{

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

struct MockItem
{
    uint32_t Serial = 0u;
    uint32_t Container = xuoassist::kPlayerInventoryNoContainer;
    uint16_t Graphic = 0u;
    uint16_t Color = 0u;
    uint16_t Count = 1u;
    int X = 0;
    int Y = 0;
    uint8_t Layer = xuoassist::kPlayerInventoryLayerNone;
    bool IsNpc = false;
    bool IsCorpse = false;
    bool Opened = false;
    bool ContentsSynced = false;
    std::vector<uint32_t> Children;
};

struct MockWorld
{
    uint32_t PlayerSerial = 0x00000001u;
    uint32_t BackpackSerial = 0x40000100u;
    std::map<uint32_t, MockItem> Items;
    std::set<uint32_t> OpenContainerGumps;
    std::vector<uint32_t> OplRequests;

    static bool LookupNode(uint32_t serial, void *userData, xuoassist::PlayerInventoryNodeView &out)
    {
        const auto *world = static_cast<const MockWorld *>(userData);
        const auto it = world->Items.find(serial);
        if (it == world->Items.end())
        {
            return false;
        }
        out.Serial = it->second.Serial;
        out.ContainerSerial = it->second.Container;
        out.Graphic = it->second.Graphic;
        out.Layer = it->second.Layer;
        out.IsNpc = it->second.IsNpc;
        out.IsCorpse = it->second.IsCorpse;
        return true;
    }

    bool IsOwnedContainer(uint32_t serial) const
    {
        return xuoassist::PlayerInventory_IsSerialInBackpackTree(
            serial, PlayerSerial, BackpackSerial, &MockWorld::LookupNode, const_cast<MockWorld *>(this));
    }

    void AddRawItem(const MockItem &item)
    {
        Items[item.Serial] = item;
        if (item.Container != xuoassist::kPlayerInventoryNoContainer)
        {
            auto parentIt = Items.find(item.Container);
            if (parentIt != Items.end())
            {
                auto &children = parentIt->second.Children;
                if (std::find(children.begin(), children.end(), item.Serial) == children.end())
                {
                    children.push_back(item.Serial);
                }
            }
        }
    }

    void DetachFromParent(uint32_t serial)
    {
        auto it = Items.find(serial);
        if (it == Items.end())
        {
            return;
        }
        const uint32_t oldParent = it->second.Container;
        if (oldParent != xuoassist::kPlayerInventoryNoContainer)
        {
            auto pIt = Items.find(oldParent);
            if (pIt != Items.end())
            {
                auto &ch = pIt->second.Children;
                ch.erase(std::remove(ch.begin(), ch.end(), serial), ch.end());
            }
            it->second.Container = xuoassist::kPlayerInventoryNoContainer;
        }
    }

    void RemoveSubtree(uint32_t serial)
    {
        auto it = Items.find(serial);
        if (it == Items.end())
        {
            return;
        }
        const bool wasOwned = IsOwnedContainer(serial) || it->second.Container == PlayerSerial;
        const std::vector<uint32_t> childrenCopy = it->second.Children;
        for (uint32_t child : childrenCopy)
        {
            RemoveSubtree(child);
        }
        DetachFromParent(serial);
        OpenContainerGumps.erase(serial);
        Items.erase(serial);
        if (wasOwned)
        {
            xuoassist::PlayerInventory_MarkDirty();
        }
    }

    // Simulates GumpManager.cpp OnRightMouseButtonUp(GT_CONTAINER) with our refactored policy.
    void CloseContainerGump(uint32_t containerSerial)
    {
        OpenContainerGumps.erase(containerSerial);
        auto it = Items.find(containerSerial);
        if (it == Items.end())
        {
            return;
        }
        MockItem &container = it->second;
        const bool owned = IsOwnedContainer(containerSerial);
        if (container.IsCorpse)
        {
            const std::vector<uint32_t> childrenCopy = container.Children;
            for (uint32_t childSerial : childrenCopy)
            {
                auto cIt = Items.find(childSerial);
                if (cIt != Items.end() && cIt->second.Layer == xuoassist::kPlayerInventoryLayerNone)
                {
                    RemoveSubtree(childSerial);
                }
            }
            container.ContentsSynced = false;
        }
        else if (!xuoassist::PlayerInventory_ShouldPreserveOnGumpClose(owned, container.IsCorpse))
        {
            const std::vector<uint32_t> childrenCopy = container.Children;
            for (uint32_t childSerial : childrenCopy)
            {
                RemoveSubtree(childSerial);
            }
            container.ContentsSynced = false;
        }
        container.Opened = false;
    }

    // Simulates PacketManager 0x24 OpenContainer (non-destructive for owned containers).
    void HandleOpenContainer(uint32_t containerSerial)
    {
        OpenContainerGumps.insert(containerSerial);
        auto it = Items.find(containerSerial);
        if (it == Items.end())
        {
            return;
        }
        it->second.Opened = true;
        if (!it->second.IsCorpse && !IsOwnedContainer(containerSerial))
        {
            const std::vector<uint32_t> childrenCopy = it->second.Children;
            for (uint32_t childSerial : childrenCopy)
            {
                RemoveSubtree(childSerial);
            }
            it->second.ContentsSynced = false;
        }
    }

    // Simulates non-destructive 0x25 UpdateContainedItem (preserves existing nodes & nested children!).
    void HandleUpdateContainedItem(const xuoassist::PlayerInventoryContainerEntry &entry)
    {
        auto contIt = Items.find(entry.ContainerSerial);
        if (contIt == Items.end())
        {
            MockItem created;
            created.Serial = entry.ContainerSerial;
            Items[entry.ContainerSerial] = created;
            contIt = Items.find(entry.ContainerSerial);
        }

        auto itemIt = Items.find(entry.Serial);
        const bool wasOwned = itemIt != Items.end() &&
            (IsOwnedContainer(entry.Serial) || itemIt->second.Container == PlayerSerial);
        if (itemIt == Items.end())
        {
            MockItem created;
            created.Serial = entry.Serial;
            Items[entry.Serial] = created;
            itemIt = Items.find(entry.Serial);
        }

        MockItem &item = itemIt->second;
        if (!contIt->second.IsCorpse)
        {
            item.Layer = xuoassist::kPlayerInventoryLayerNone;
        }
        item.Graphic = static_cast<uint16_t>(entry.Graphic + entry.GraphicIncrement);
        item.Color = entry.Color;
        item.Count = (entry.Count == 0u) ? 1u : entry.Count;
        item.X = entry.X;
        item.Y = entry.Y;

        if (item.Container != entry.ContainerSerial)
        {
            DetachFromParent(entry.Serial);
            item.Container = entry.ContainerSerial;
            contIt->second.Children.push_back(entry.Serial);
        }

        if (wasOwned || IsOwnedContainer(entry.ContainerSerial))
        {
            OplRequests.push_back(entry.Serial);
            xuoassist::PlayerInventory_MarkDirty();
        }
    }

    // Simulates PacketManager 0x3C HandleUpdateContainedItems (silent or open!).
    void HandleContainerContent(
        uint32_t containerSerial,
        const std::vector<xuoassist::PlayerInventoryContainerEntry> &incoming)
    {
        auto contIt = Items.find(containerSerial);
        if (contIt == Items.end())
        {
            return;
        }

        if (IsOwnedContainer(containerSerial))
        {
            const xuoassist::PlayerInventoryReconcilePlan plan =
                xuoassist::PlayerInventory_PlanContainerReconcile(
                    containerSerial, contIt->second.Children, incoming);

            for (uint32_t removedSerial : plan.RemovedSerials)
            {
                RemoveSubtree(removedSerial);
            }
            for (const auto &entry : plan.UpsertEntries)
            {
                HandleUpdateContainedItem(entry);
            }
            Items[containerSerial].ContentsSynced = true;
            if (containerSerial == BackpackSerial)
            {
                xuoassist::PlayerInventory_MarkInitialBackpackSync();
            }
            xuoassist::PlayerInventory_MarkDirty();
        }
        else
        {
            const std::vector<uint32_t> childrenCopy = contIt->second.Children;
            for (uint32_t childSerial : childrenCopy)
            {
                RemoveSubtree(childSerial);
            }
            for (const auto &entry : incoming)
            {
                HandleUpdateContainedItem(entry);
            }
            Items[containerSerial].ContentsSynced = true;
        }
    }
};

xuoassist::PlayerInventoryContainerEntry MakeEntry(
    uint32_t serial,
    uint32_t containerSerial,
    uint16_t graphic,
    uint16_t count = 1u,
    uint16_t color = 0u)
{
    xuoassist::PlayerInventoryContainerEntry e;
    e.Serial = serial;
    e.ContainerSerial = containerSerial;
    e.Graphic = graphic;
    e.Count = count;
    e.Color = color;
    return e;
}

void TestOwnershipExclusionsCyclesAndDepth()
{
    MockWorld world;

    // Player backpack + 3 nested sub-bags.
    world.AddRawItem({ world.BackpackSerial, world.PlayerSerial, 0x0E75u, 0u, 1u, 0, 0,
                       xuoassist::kPlayerInventoryLayerBackpack, false, false, false, false, {} });
    world.AddRawItem({ 0x40000101u, world.BackpackSerial, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    world.AddRawItem({ 0x40000102u, 0x40000101u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    world.AddRawItem({ 0x40000103u, 0x40000102u, 0x0E79u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });

    EXPECT_TRUE(world.IsOwnedContainer(world.BackpackSerial));
    EXPECT_TRUE(world.IsOwnedContainer(0x40000101u));
    EXPECT_TRUE(world.IsOwnedContainer(0x40000102u));
    EXPECT_TRUE(world.IsOwnedContainer(0x40000103u));

    // Excluded: corpse & bag inside corpse.
    world.AddRawItem({ 0x40000200u, xuoassist::kPlayerInventoryNoContainer, 0x2006u, 0u, 1u, 0, 0, 0u, false, true, false, false, {} });
    world.AddRawItem({ 0x40000201u, 0x40000200u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000200u));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000201u));

    // Excluded: world ground chest & bag inside it.
    world.AddRawItem({ 0x40000300u, xuoassist::kPlayerInventoryNoContainer, 0x0E42u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    world.AddRawItem({ 0x40000301u, 0x40000300u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000300u));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000301u));

    // Excluded: player bank box (OL_BANK) & bag inside bank box.
    world.AddRawItem({ 0x40000400u, world.PlayerSerial, 0x09ABu, 0u, 1u, 0, 0,
                       xuoassist::kPlayerInventoryLayerBank, false, false, false, false, {} });
    world.AddRawItem({ 0x40000401u, 0x40000400u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000400u));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000401u));

    // Excluded: secure trade window (0x1E5E) on player & bag inside trade window.
    world.AddRawItem({ 0x40000500u, world.PlayerSerial, 0x1E5Eu, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    world.AddRawItem({ 0x40000501u, 0x40000500u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000500u));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000501u));

    // Excluded: other player's backpack & sub-bag.
    world.AddRawItem({ 0x40000600u, 0x00000002u, 0x0E75u, 0u, 1u, 0, 0,
                       xuoassist::kPlayerInventoryLayerBackpack, false, false, false, false, {} });
    world.AddRawItem({ 0x40000601u, 0x40000600u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000600u));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000601u));

    // Excluded: equipped paperdoll item (non-backpack layer on g_Player).
    world.AddRawItem({ 0x40000700u, world.PlayerSerial, 0x0EFAu, 0u, 1u, 0, 0, 1u, false, false, false, false, {} });
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000700u));

    // Cycle safety: self-cycle and 2-node cycle must terminate immediately and return false.
    world.AddRawItem({ 0x40000800u, 0x40000800u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    world.AddRawItem({ 0x40000801u, 0x40000802u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    world.AddRawItem({ 0x40000802u, 0x40000801u, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000800u));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000801u));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000802u));

    // Depth bound: chain deeper than kPlayerInventoryMaxDepth must be rejected cleanly.
    uint32_t parent = world.BackpackSerial;
    for (uint32_t i = 0u; i < 20u; ++i)
    {
        const uint32_t s = 0x40000900u + i;
        world.AddRawItem({ s, parent, 0x0E76u, 0u, 1u, 0, 0, 0u, false, false, false, false, {} });
        parent = s;
    }
    EXPECT_TRUE(world.IsOwnedContainer(0x40000900u + (xuoassist::kPlayerInventoryMaxDepth - 2u)));
    EXPECT_TRUE(!world.IsOwnedContainer(0x40000900u + 19u));
}

void TestProtectedSubContainerDetection()
{
    // Spellbooks, runebooks, key rings, kegs, corpses, trade boxes are protected.
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x0EFAu)); // Magery spellbook
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x2253u)); // Necro spellbook
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x22C5u)); // Runebook
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x1011u)); // Key ring
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x1769u)); // Key ring
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x1940u)); // Potion keg
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x2006u)); // Corpse
    EXPECT_TRUE(xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x1E5Eu)); // Trade box

    // Ordinary bags & untrapped pouches are NOT protected by graphic.
    EXPECT_TRUE(!xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x0E75u)); // Backpack
    EXPECT_TRUE(!xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x0E76u)); // Bag
    EXPECT_TRUE(!xuoassist::PlayerInventory_IsProtectedSubContainerGraphic(0x0E79u)); // Pouch
    EXPECT_TRUE(xuoassist::PlayerInventory_IsPouchGraphic(0x0E79u));
    EXPECT_TRUE(!xuoassist::PlayerInventory_IsPouchGraphic(0x0E76u));

    // Trapped pouch/container text detection is case-insensitive.
    EXPECT_TRUE(xuoassist::PlayerInventory_IsTrappedContainerText("A Trapped Pouch", nullptr));
    EXPECT_TRUE(xuoassist::PlayerInventory_IsTrappedContainerText("pouch", "Weight: 1 stone\nMagic TRAPPED"));
    EXPECT_TRUE(!xuoassist::PlayerInventory_IsTrappedContainerText("reagent pouch", "Weight: 12 stones"));
    EXPECT_TRUE(!xuoassist::PlayerInventory_IsTrappedContainerText(nullptr, nullptr));
}

void TestGumpClosePreservesOwnedAndClearsForeignContainers()
{
    xuoassist::PlayerInventory_ResetSession();
    MockWorld world;

    // Setup Backpack -> SubBag -> (BlackPearl, HealPotion) + DirectSword.
    world.AddRawItem({ world.BackpackSerial, world.PlayerSerial, 0x0E75u, 0u, 1u, 0, 0,
                       xuoassist::kPlayerInventoryLayerBackpack, false, false, false, false, {} });
    world.HandleContainerContent(world.BackpackSerial, {
        MakeEntry(0x40001001u, world.BackpackSerial, 0x0F61u, 1u), // Longsword
        MakeEntry(0x40001002u, world.BackpackSerial, 0x0E76u, 1u), // Reagent SubBag
    });
    world.HandleContainerContent(0x40001002u, {
        MakeEntry(0x40001010u, 0x40001002u, 0x0F7Au, 150u), // Black Pearl
        MakeEntry(0x40001011u, 0x40001002u, 0x0F0Cu, 12u),  // Heal Potion
    });

    // Open classic gumps for Backpack and SubBag, then CLOSE BOTH.
    world.HandleOpenContainer(world.BackpackSerial);
    world.HandleOpenContainer(0x40001002u);
    EXPECT_TRUE(world.Items[world.BackpackSerial].Opened);
    EXPECT_TRUE(world.Items[0x40001002u].Opened);

    world.CloseContainerGump(0x40001002u);
    world.CloseContainerGump(world.BackpackSerial);

    // Classic UI gumps are closed (Opened == false), YET 100% of items & nested sub-bags survive!
    EXPECT_TRUE(world.OpenContainerGumps.empty());
    EXPECT_TRUE(!world.Items[world.BackpackSerial].Opened);
    EXPECT_TRUE(!world.Items[0x40001002u].Opened);
    EXPECT_TRUE(world.Items[world.BackpackSerial].ContentsSynced);
    EXPECT_TRUE(world.Items[0x40001002u].ContentsSynced);
    EXPECT_TRUE(world.Items.count(0x40001001u) == 1u);
    EXPECT_TRUE(world.Items.count(0x40001002u) == 1u);
    EXPECT_TRUE(world.Items.count(0x40001010u) == 1u);
    EXPECT_TRUE(world.Items.count(0x40001011u) == 1u);
    EXPECT_TRUE(world.Items[0x40001010u].Count == 150u);

    // Setup foreign world chest + bank box + corpse: closing MUST still clear non-owned containers!
    world.AddRawItem({ 0x40002000u, xuoassist::kPlayerInventoryNoContainer, 0x0E42u, 0u, 1u, 0, 0, 0u, false, false, true, true, {} });
    world.AddRawItem({ 0x40002001u, 0x40002000u, 0x0EEDu, 0u, 500u, 0, 0, 0u, false, false, false, false, {} });
    world.CloseContainerGump(0x40002000u);
    EXPECT_TRUE(world.Items[0x40002000u].Children.empty());
    EXPECT_TRUE(!world.Items[0x40002000u].ContentsSynced);
    EXPECT_TRUE(world.Items.count(0x40002001u) == 0u);

    world.AddRawItem({ 0x40003000u, world.PlayerSerial, 0x09ABu, 0u, 1u, 0, 0,
                       xuoassist::kPlayerInventoryLayerBank, false, false, true, true, {} });
    world.AddRawItem({ 0x40003001u, 0x40003000u, 0x0EEDu, 0u, 9999u, 0, 0, 0u, false, false, false, false, {} });
    world.CloseContainerGump(0x40003000u);
    EXPECT_TRUE(world.Items[0x40003000u].Children.empty());
    EXPECT_TRUE(world.Items.count(0x40003001u) == 0u);

    // Corpse: closing removes OL_NONE loot while keeping worn corpse equipment (Layer != 0).
    world.AddRawItem({ 0x40004000u, xuoassist::kPlayerInventoryNoContainer, 0x2006u, 0u, 1u, 0, 0, 0u, false, true, true, true, {} });
    world.AddRawItem({ 0x40004001u, 0x40004000u, 0x0EEDu, 0u, 75u, 0, 0, 0u, false, false, false, false, {} });
    world.AddRawItem({ 0x40004002u, 0x40004000u, 0x1F03u, 0u, 1u, 0, 0, 22u, false, false, false, false, {} });
    world.CloseContainerGump(0x40004000u);
    EXPECT_TRUE(world.Items.count(0x40004001u) == 0u);
    EXPECT_TRUE(world.Items.count(0x40004002u) == 1u);
    EXPECT_TRUE(!world.Items[0x40004000u].ContentsSynced);
}

void TestNonDestructive0x3CReconciliationPreservesSubBags()
{
    xuoassist::PlayerInventory_ResetSession();
    MockWorld world;

    world.AddRawItem({ world.BackpackSerial, world.PlayerSerial, 0x0E75u, 0u, 1u, 0, 0,
                       xuoassist::kPlayerInventoryLayerBackpack, false, false, false, false, {} });

    // Initial silent 0x3C populates Backpack + nested SubBagA (with 2 items inside SubBagA).
    world.HandleContainerContent(world.BackpackSerial, {
        MakeEntry(0x40005001u, world.BackpackSerial, 0x0F61u, 1u),  // Sword
        MakeEntry(0x40005002u, world.BackpackSerial, 0x0E76u, 1u),  // SubBagA
        MakeEntry(0x40005003u, world.BackpackSerial, 0x0F6Bu, 1u),  // OldTorch (will be pruned)
        MakeEntry(0x40005004u, world.BackpackSerial, 0x0E21u, 50u), // Bandages (will change to 42)
    });
    world.HandleContainerContent(0x40005002u, {
        MakeEntry(0x40005010u, 0x40005002u, 0x0F7Au, 200u), // BlackPearl in SubBagA
        MakeEntry(0x40005011u, 0x40005002u, 0x0F7Bu, 180u), // BloodMoss in SubBagA
    });

    // Verify pure planner directly first (including duplicate + self-parent + foreign entry filtering).
    const xuoassist::PlayerInventoryReconcilePlan plan =
        xuoassist::PlayerInventory_PlanContainerReconcile(
            world.BackpackSerial,
            { 0x40005001u, 0x40005002u, 0x40005003u, 0x40005004u },
            {
                MakeEntry(0x40005001u, world.BackpackSerial, 0x0F61u, 1u),
                MakeEntry(0x40005002u, world.BackpackSerial, 0x0E76u, 1u),
                MakeEntry(0x40005004u, world.BackpackSerial, 0x0E21u, 45u),
                MakeEntry(0x40005004u, world.BackpackSerial, 0x0E21u, 42u), // Duplicate keeps latest
                MakeEntry(0x40005005u, world.BackpackSerial, 0x108Au, 1u),  // NewRing
                MakeEntry(world.BackpackSerial, world.BackpackSerial, 0x0E75u, 1u), // Self-parent ignored
                MakeEntry(0x40009999u, 0x40008888u, 0x0EEDu, 10u), // Foreign container ignored
            });

    EXPECT_TRUE(plan.RemovedSerials.size() == 1u && plan.RemovedSerials[0] == 0x40005003u);
    EXPECT_TRUE(plan.PreservedSerials.size() == 3u);
    EXPECT_TRUE(plan.UpsertEntries.size() == 4u);
    EXPECT_TRUE(plan.UpsertEntries[2].Serial == 0x40005004u && plan.UpsertEntries[2].Count == 42u);

    // Now open classic Backpack (0x24) AND receive refreshed 0x3C on Backpack!
    world.HandleOpenContainer(world.BackpackSerial);
    world.HandleContainerContent(world.BackpackSerial, {
        MakeEntry(0x40005001u, world.BackpackSerial, 0x0F61u, 1u),
        MakeEntry(0x40005002u, world.BackpackSerial, 0x0E76u, 1u),
        MakeEntry(0x40005004u, world.BackpackSerial, 0x0E21u, 42u),
        MakeEntry(0x40005005u, world.BackpackSerial, 0x108Au, 1u),
    });

    // OldTorch pruned, NewRing added, Bandages updated, AND SubBagA + ALL its nested children survived!
    EXPECT_TRUE(world.Items.count(0x40005003u) == 0u);
    EXPECT_TRUE(world.Items.count(0x40005005u) == 1u);
    EXPECT_TRUE(world.Items[0x40005004u].Count == 42u);
    EXPECT_TRUE(world.Items.count(0x40005002u) == 1u);
    EXPECT_TRUE(world.Items[0x40005002u].ContentsSynced);
    EXPECT_TRUE(world.Items[0x40005002u].Children.size() == 2u);
    EXPECT_TRUE(world.Items.count(0x40005010u) == 1u && world.Items[0x40005010u].Count == 200u);
    EXPECT_TRUE(world.Items.count(0x40005011u) == 1u && world.Items[0x40005011u].Count == 180u);
}

void TestSilentClosedBagMutationsAndRevisionCounter()
{
    xuoassist::PlayerInventory_ResetSession();
    EXPECT_TRUE(!xuoassist::PlayerInventory_HasInitialBackpackSync());
    const uint64_t revStart = xuoassist::PlayerInventory_GetRevision();

    MockWorld world;
    world.AddRawItem({ world.BackpackSerial, world.PlayerSerial, 0x0E75u, 0u, 1u, 0, 0,
                       xuoassist::kPlayerInventoryLayerBackpack, false, false, false, false, {} });

    // 1. Silent BFS 0x3C sync (ZERO 0x24 packets, ZERO open gumps): Backpack -> SubBag1 -> SubBag2.
    world.HandleContainerContent(world.BackpackSerial, {
        MakeEntry(0x40006001u, world.BackpackSerial, 0x0E76u, 1u), // SubBag1
    });
    EXPECT_TRUE(xuoassist::PlayerInventory_HasInitialBackpackSync());
    const uint64_t revAfterPack = xuoassist::PlayerInventory_GetRevision();
    EXPECT_TRUE(revAfterPack > revStart);

    world.HandleContainerContent(0x40006001u, {
        MakeEntry(0x40006002u, 0x40006001u, 0x0E76u, 1u), // SubBag2
    });
    world.HandleContainerContent(0x40006002u, {
        MakeEntry(0x40006010u, 0x40006002u, 0x0F0Cu, 5u), // 5 Heal Potions inside closed SubBag2
    });
    const uint64_t revAfterSubBags = xuoassist::PlayerInventory_GetRevision();
    EXPECT_TRUE(revAfterSubBags > revAfterPack);
    EXPECT_TRUE(world.OpenContainerGumps.empty());
    EXPECT_TRUE(!world.Items[world.BackpackSerial].Opened);
    EXPECT_TRUE(!world.Items[0x40006001u].Opened);
    EXPECT_TRUE(!world.Items[0x40006002u].Opened);
    EXPECT_TRUE(world.Items[0x40006002u].ContentsSynced);
    EXPECT_TRUE(!world.OplRequests.empty());

    // 2. Live 0x25 adds an item to closed nested SubBag2.
    world.HandleUpdateContainedItem(MakeEntry(0x40006011u, 0x40006002u, 0x0F07u, 3u)); // 3 Cure Potions
    const uint64_t revAfterAdd = xuoassist::PlayerInventory_GetRevision();
    EXPECT_TRUE(revAfterAdd > revAfterSubBags);
    EXPECT_TRUE(world.Items.count(0x40006011u) == 1u);
    EXPECT_TRUE(world.Items[0x40006002u].Children.size() == 2u);
    EXPECT_TRUE(!world.Items[0x40006002u].Opened);

    // 3. Live 0x25 reparents closed SubBag2 directly into Backpack — nested potions MUST survive!
    world.HandleUpdateContainedItem(MakeEntry(0x40006002u, world.BackpackSerial, 0x0E76u, 1u));
    const uint64_t revAfterMove = xuoassist::PlayerInventory_GetRevision();
    EXPECT_TRUE(revAfterMove > revAfterAdd);
    EXPECT_TRUE(world.Items[0x40006002u].Container == world.BackpackSerial);
    EXPECT_TRUE(world.Items[0x40006001u].Children.empty());
    EXPECT_TRUE(world.Items[0x40006002u].Children.size() == 2u);
    EXPECT_TRUE(world.Items.count(0x40006010u) == 1u && world.Items.count(0x40006011u) == 1u);
    EXPECT_TRUE(world.IsOwnedContainer(0x40006002u));

    // 4. Live 0x25 decrements Heal Potion stack inside closed SubBag2 from 5 to 4.
    world.HandleUpdateContainedItem(MakeEntry(0x40006010u, 0x40006002u, 0x0F0Cu, 4u));
    const uint64_t revAfterStack = xuoassist::PlayerInventory_GetRevision();
    EXPECT_TRUE(revAfterStack > revAfterMove);
    EXPECT_TRUE(world.Items[0x40006010u].Count == 4u);

    // 5. Live 0x1D removes Cure Potions from closed SubBag2.
    world.RemoveSubtree(0x40006011u);
    const uint64_t revAfterDelete = xuoassist::PlayerInventory_GetRevision();
    EXPECT_TRUE(revAfterDelete > revAfterStack);
    EXPECT_TRUE(world.Items.count(0x40006011u) == 0u);
    EXPECT_TRUE(world.Items[0x40006002u].Children.size() == 1u);

    // 6. Session reset clears initial-sync flag and advances revision.
    xuoassist::PlayerInventory_ResetSession();
    EXPECT_TRUE(!xuoassist::PlayerInventory_HasInitialBackpackSync());
    EXPECT_TRUE(xuoassist::PlayerInventory_GetRevision() > revAfterDelete);
}

} // namespace

int main()
{
    TestOwnershipExclusionsCyclesAndDepth();
    TestProtectedSubContainerDetection();
    TestGumpClosePreservesOwnedAndClearsForeignContainers();
    TestNonDestructive0x3CReconciliationPreservesSubBags();
    TestSilentClosedBagMutationsAndRevisionCounter();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "player_inventory_test: %d failure(s)\n", g_Failures);
        return 1;
    }

    std::printf("player_inventory_test: all tests passed\n");
    return 0;
}
