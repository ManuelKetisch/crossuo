// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

class CGameItem;
class CGameObject;

namespace xuoassist {

static constexpr uint8_t kPlayerInventoryMaxDepth = 16u;
static constexpr uint32_t kPlayerInventoryNoContainer = 0xFFFFFFFFu;
static constexpr uint8_t kPlayerInventoryLayerNone = 0u;
static constexpr uint8_t kPlayerInventoryLayerBackpack = 0x15u; // OL_BACKPACK
static constexpr uint8_t kPlayerInventoryLayerBank = 0x1Du;     // OL_BANK
static constexpr uint16_t kPlayerInventoryCorpseGraphic = 0x2006u;
static constexpr uint16_t kPlayerInventoryTradeBoxGraphic = 0x1E5Eu;
static constexpr uint16_t kPlayerInventoryPouchGraphic = 0x0E79u;

// ---------------------------------------------------------------------------
// Pure, world-independent algorithms (safe in standalone L1 headless tests)
// ---------------------------------------------------------------------------

struct PlayerInventoryNodeView
{
    uint32_t Serial = 0u;
    uint32_t ContainerSerial = kPlayerInventoryNoContainer;
    uint16_t Graphic = 0u;
    uint8_t Layer = kPlayerInventoryLayerNone;
    bool IsNpc = false;
    bool IsCorpse = false;
};

using PlayerInventoryLookupFn =
    bool (*)(uint32_t serial, void *userData, PlayerInventoryNodeView &outNode);

// Returns true iff `targetSerial` is `backpackSerial` itself or a strict ancestor-chain
// descendant inside `backpackSerial` (cycle-safe, depth-bounded, strictly excluding NPCs,
// corpses, OL_BANK, trade boxes, world ground chests, and other players' containers).
bool PlayerInventory_IsSerialInBackpackTree(
    uint32_t targetSerial,
    uint32_t playerSerial,
    uint32_t backpackSerial,
    PlayerInventoryLookupFn lookup,
    void *userData,
    uint8_t maxDepth = kPlayerInventoryMaxDepth);

// Pure predicates for protected sub-containers (spellbooks, runebooks, key rings,
// potion kegs, boards, corpses, and trapped pouches/boxes).
bool PlayerInventory_IsProtectedSubContainerGraphic(uint16_t graphic);
bool PlayerInventory_IsPouchGraphic(uint16_t graphic);
bool PlayerInventory_IsTrappedContainerText(const char *name, const char *oplText);

struct PlayerInventoryContainerEntry
{
    uint32_t Serial = 0u;
    uint16_t Graphic = 0u;
    uint8_t GraphicIncrement = 0u;
    uint16_t Count = 1u;
    int X = 0;
    int Y = 0;
    uint8_t GridIndex = 0u;
    uint32_t ContainerSerial = 0u;
    uint16_t Color = 0u;
};

struct PlayerInventoryReconcilePlan
{
    // Direct child serials currently inside the container that are ABSENT from
    // the incoming 0x3C snapshot and must be removed (along with their subtrees).
    std::vector<uint32_t> RemovedSerials;
    // Deduplicated incoming entries to upsert (preserving existing CGameItem nodes
    // and their nested children when already present in the world).
    std::vector<PlayerInventoryContainerEntry> UpsertEntries;
    // Subset of UpsertEntries whose serials already existed as direct children
    // of this container (preserved in-place without wiping nested sub-bags).
    std::vector<uint32_t> PreservedSerials;
};

// Pure non-destructive 0x3C reconciliation planner.
// Computes exact direct-child prunes + upserts while preserving existing sub-container
// nodes and guarding against duplicate or self-referential entries.
PlayerInventoryReconcilePlan PlayerInventory_PlanContainerReconcile(
    uint32_t containerSerial,
    const std::vector<uint32_t> &existingDirectChildSerials,
    const std::vector<PlayerInventoryContainerEntry> &incomingEntries);

// Pure gump-close retention policy: returns true when closing a classic GT_CONTAINER
// gump MUST preserve world children (player-owned backpack/nested sub-bag) vs false
// when it should clear them (corpse, world ground chest, bank box, vendor/trade container).
bool PlayerInventory_ShouldPreserveOnGumpClose(
    bool isOwnedPlayerContainer,
    bool isCorpse);

// Monotonic inventory revision counter (usable both in runtime and headless tests).
// Incremented on any player-owned container 0x3C, 0x25, 0x1D, 0x2E/0x78 player
// equipment change, reparenting, or OPL update for a player-owned item.
uint64_t PlayerInventory_GetRevision();
uint64_t PlayerInventory_MarkDirty();
bool PlayerInventory_HasInitialBackpackSync();
void PlayerInventory_MarkInitialBackpackSync();
void PlayerInventory_ResetSession();

// ---------------------------------------------------------------------------
// Runtime world helpers (link against CrossUO game world & ModernProtocol)
// ---------------------------------------------------------------------------
#if !defined(XUO_HEADLESS_UNIT_TEST)

// Returns g_Player's OL_BACKPACK item if present in g_World, else nullptr.
CGameItem *PlayerInventory_GetBackpack();

// Cycle-safe, depth-bounded ownership predicate:
// Returns true iff g_Player != nullptr, obj != nullptr, !obj->IsCorpse(),
// obj->Layer != OL_BANK, and obj is g_Player's OL_BACKPACK or any ancestor-chain
// descendant inside OL_BACKPACK (strictly excluding corpses, world ground chests,
// trade windows, bank boxes, and other players' containers).
bool PlayerInventory_IsOwnedContainer(const CGameItem *obj);
bool PlayerInventory_IsOwnedContainerSerial(uint32_t serial);

// Returns true iff item is inside g_Player's OL_BACKPACK tree (including sub-bags)
// OR equipped directly on g_Player (strictly excluding OL_BANK and trade boxes).
bool PlayerInventory_IsOwnedItem(const CGameItem *item);

// Returns true if item is a protected / non-bag sub-container (spellbook, runebook,
// keyring, potion keg, board, corpse, or trapped pouch/box via name or OPL text).
bool PlayerInventory_IsProtectedSubContainer(const CGameItem *item);

// Returns true if a container's contents are known/synced, completely independent of
// whether its classic CGumpContainer UI gump is currently open (`Opened`).
bool PlayerInventory_IsContainerSynced(const CGameItem *container);

// ModernProtocol Cap_SilentInventorySync helpers.
bool PlayerInventory_HasSilentSync();
bool PlayerInventory_RequestSilentSync(uint32_t containerSerial = 0u);

// Cycle-safe, depth-bounded traversal of ALL items inside g_Player's OL_BACKPACK
// and all synced nested sub-bags (regardless of whether classic bag gumps are open).
// Callback receives (const CGameItem *item, uint8_t depth) and returns true to continue
// or false to stop early. Depth 0 = direct children of OL_BACKPACK.
// Protected sub-containers are passed to the callback as items if present, but not
// recursed into unless `recurseProtected` is true.
void PlayerInventory_ForEachItem(
    const std::function<bool(const CGameItem *item, uint8_t depth)> &visitor,
    bool recurseProtected = false);

// Convenience lookup across OL_BACKPACK and all nested sub-bags (closed or open).
// Pass color == 0xFFFF to match any hue. Skips Dragged items and OL_BANK.
CGameItem *PlayerInventory_FindItem(
    uint16_t graphic,
    uint16_t color = 0xFFFFu,
    bool recurseProtected = false);

// Convenience lookup by serial restricted to g_Player's OL_BACKPACK tree
// (and optionally equipped paperdoll layers when `includeEquipped` is true).
CGameItem *PlayerInventory_FindBySerial(
    uint32_t serial,
    bool includeEquipped = false);

#endif // !defined(XUO_HEADLESS_UNIT_TEST)

} // namespace xuoassist
