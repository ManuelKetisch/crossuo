// SPDX-License-Identifier: AGPL-3.0-or-later

#include "CorpseLootHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "GridInventoryHud.h"

#if !defined(XUO_HUD_UNIT_TEST)
#include <external/gfx/imgui/imgui.h>

#include "HudTheme.h"
#include "../core/world.h"
#include "AssetViewer/AssetGrid.h"
#include "AssetViewer/AssetTextureCache.h"
#include "Constants.h"
#include "CrossUO.h"
#include "GameObjects/ObjectOnCursor.h"
#include "Globals.h"
#include "Managers/ConfigManager.h"
#include "../../Gumps/Gump.h"
#include "../../Managers/GumpManager.h"
#include "Managers/ObjectPropertiesManager.h"
#include "Target.h"
#endif

namespace xuoassist {
namespace hud {

void CorpseLoot_ClearQueue(CorpseLootQueue &queue)
{
    queue.Pending.clear();
    queue.LastActionTicks = 0;
    queue.HasDispatchedAny = false;
    if (queue.ActionDelayMs < kCorpseLootMinActionDelayMs)
    {
        queue.ActionDelayMs = kCorpseLootMinActionDelayMs;
    }
}

bool CorpseLoot_Enqueue(
    CorpseLootQueue &queue,
    uint32_t corpseSerial,
    uint32_t itemSerial,
    uint32_t count)
{
    if (corpseSerial == 0u || itemSerial == 0u || count == 0u)
    {
        return false;
    }
    for (size_t i = 0; i < queue.Pending.size(); ++i)
    {
        if (queue.Pending[i].ItemSerial == itemSerial)
        {
            return false;
        }
    }
    CorpseLootRequest req;
    req.CorpseSerial = corpseSerial;
    req.ItemSerial = itemSerial;
    req.Count = count;
    queue.Pending.push_back(req);
    return true;
}

bool CorpseLoot_CanDispatch(
    const CorpseLootQueue &queue,
    uint32_t nowTicks,
    bool cursorBusy,
    bool playerDead,
    bool targeting)
{
    if (queue.Pending.empty() || cursorBusy || playerDead || targeting)
    {
        return false;
    }
    const uint32_t effectiveDelay =
        (queue.ActionDelayMs >= kCorpseLootMinActionDelayMs)
            ? queue.ActionDelayMs
            : kCorpseLootMinActionDelayMs;
    if (queue.HasDispatchedAny && (nowTicks - queue.LastActionTicks) < effectiveDelay)
    {
        return false;
    }
    return true;
}

bool CorpseLoot_PopNextValid(
    CorpseLootQueue &queue,
    uint32_t nowTicks,
    bool cursorBusy,
    bool playerDead,
    bool targeting,
    const CorpseLootValidateFn &validateItem,
    CorpseLootRequest &outReq)
{
    if (cursorBusy || playerDead || targeting)
    {
        return false;
    }

    while (!queue.Pending.empty())
    {
        const CorpseLootRequest &front = queue.Pending.front();
        uint32_t liveCount = front.Count;
        const bool stillValid =
            validateItem ? validateItem(front.CorpseSerial, front.ItemSerial, liveCount) : true;
        if (!stillValid || liveCount == 0u)
        {
            queue.Pending.pop_front();
            continue;
        }

        if (!CorpseLoot_CanDispatch(queue, nowTicks, cursorBusy, playerDead, targeting))
        {
            return false;
        }

        outReq = front;
        outReq.Count = liveCount;
        queue.Pending.pop_front();
        queue.LastActionTicks = nowTicks;
        queue.HasDispatchedAny = true;
        return true;
    }

    return false;
}

bool CorpseLoot_MatchesFilter(uint16_t graphic, bool goldOnly, bool reagentsOnly)
{
    if (goldOnly)
    {
        return GridInventory_IsGoldGraphic(graphic);
    }
    if (reagentsOnly)
    {
        return GridInventory_IsReagentGraphic(graphic);
    }
    return true;
}

#if !defined(XUO_HUD_UNIT_TEST)

namespace {

static constexpr int kCorpseLootReachTiles = 2;

CorpseLootQueue s_LootQueue;
uint32_t s_ActiveCorpseSerial = 0;
uint32_t s_DismissedCorpseSerial = 0;
uint32_t s_CorpseHoveredSerial = 0;

struct CorpseItemView
{
    uint32_t Serial = 0;
    uint16_t Graphic = 0;
    uint16_t Hue = 0;
    uint32_t Count = 1;
    bool PartialHue = false;
    bool IsContainer = false;
    std::string Name;
};

bool IsLootableCorpseItem(CGameItem *item)
{
    if (item == nullptr || item->Serial == 0u || item->Count == 0u || item->MultiBody)
    {
        return false;
    }
    if (item->GetStaticData() == nullptr)
    {
        return false;
    }
    return item->Layer == OL_NONE || IsLayerUnsafe(item->Layer);
}

bool HasLootableCorpseItems(CGameItem *corpse)
{
    if (corpse == nullptr)
    {
        return false;
    }
    for (CBaseQueueItem *node = corpse->m_Items; node != nullptr; node = node->m_Next)
    {
        CGameObject *obj = static_cast<CGameObject *>(node);
        if (obj == nullptr || obj->NPC)
        {
            continue;
        }
        if (IsLootableCorpseItem(static_cast<CGameItem *>(obj)))
        {
            return true;
        }
    }
    return false;
}

std::string ResolveCorpseItemName(const CGameItem *item)
{
    if (item == nullptr)
    {
        return "Item";
    }
    const CObjectProperty *prop = g_ObjectPropertiesManager.Find(item->Serial);
    if (prop != nullptr && !prop->Empty() && !prop->Name.empty())
    {
        return wstr_to_utf8(prop->Name);
    }
    const astr_t rawName = const_cast<CGameItem *>(item)->GetName();
    if (!rawName.empty())
    {
        return rawName;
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

bool IsCorpseAccessible(CGameItem *corpse)
{
    if (corpse == nullptr || g_Player == nullptr || !corpse->IsCorpse())
    {
        return false;
    }
    if (corpse->Container != 0xFFFFFFFFu || corpse->MapIndex != g_Player->MapIndex)
    {
        return false;
    }
    if (GetDistance(g_Player, corpse) > kCorpseLootReachTiles)
    {
        return false;
    }
    CGump *gump = g_GumpManager.GetGump(corpse->Serial, 0, GT_CONTAINER);
    return corpse->Opened || (gump != nullptr && !gump->RemoveMark);
}

CGameItem *ResolveActiveCorpse()
{
    if (g_World == nullptr || g_Player == nullptr)
    {
        s_ActiveCorpseSerial = 0;
        return nullptr;
    }

    if (s_ActiveCorpseSerial != 0u)
    {
        CGameItem *existing = g_World->FindWorldItem(s_ActiveCorpseSerial);
        if (IsCorpseAccessible(existing) && HasLootableCorpseItems(existing))
        {
            return existing;
        }
        s_ActiveCorpseSerial = 0;
    }

    CGameItem *bestCorpse = nullptr;
    int bestDist = kCorpseLootReachTiles + 1;

    for (WORLD_MAP::iterator it = g_World->m_Map.begin(); it != g_World->m_Map.end(); ++it)
    {
        CGameObject *obj = it->second;
        if (obj == nullptr || obj->NPC || !obj->IsCorpse())
        {
            continue;
        }
        CGameItem *corpse = static_cast<CGameItem *>(obj);
        if (corpse->Serial == s_DismissedCorpseSerial)
        {
            continue;
        }
        if (!IsCorpseAccessible(corpse) || !HasLootableCorpseItems(corpse))
        {
            continue;
        }
        const int dist = GetDistance(g_Player, corpse);
        if (dist < bestDist)
        {
            bestDist = dist;
            bestCorpse = corpse;
        }
    }

    if (bestCorpse != nullptr)
    {
        s_ActiveCorpseSerial = bestCorpse->Serial;
    }
    return bestCorpse;
}

void TickLootQueue()
{
    if (s_LootQueue.Pending.empty())
    {
        return;
    }
    if (g_World == nullptr || g_Player == nullptr ||
        (g_GameState != GS_GAME && g_GameState != GS_GAME_BLOCKED))
    {
        CorpseLoot_ClearQueue(s_LootQueue);
        return;
    }

    const auto validateItem = [](uint32_t corpseSerial, uint32_t itemSerial, uint32_t &outCount) -> bool {
        if (g_World == nullptr || g_Player == nullptr)
        {
            return false;
        }
        CGameItem *corpse = g_World->FindWorldItem(corpseSerial);
        if (corpse == nullptr || !corpse->IsCorpse() ||
            corpse->Container != 0xFFFFFFFFu ||
            corpse->MapIndex != g_Player->MapIndex ||
            GetDistance(g_Player, corpse) > kCorpseLootReachTiles)
        {
            return false;
        }
        CGameItem *item = g_World->FindWorldItem(itemSerial);
        if (item == nullptr || item->Container != corpseSerial || !IsLootableCorpseItem(item))
        {
            return false;
        }
        if (item->IsContainer() || item->IsDoor())
        {
            return false;
        }
        outCount = item->Count;
        return true;
    };

    CorpseLootRequest nextReq;
    const bool popped = CorpseLoot_PopNextValid(
        s_LootQueue,
        g_Ticks,
        g_ObjectInHand.Enabled,
        g_Player->IsDead(),
        g_Target.IsTargeting(),
        validateItem,
        nextReq);
    if (!popped)
    {
        return;
    }

    CGameItem *item = g_World->FindWorldItem(nextReq.ItemSerial);
    if (item == nullptr)
    {
        return;
    }

    // Call CGame::LootItem directly so one-click looting works even when AssistantEnabled=false,
    // preserving all CanQuickLoot legality checks regardless of DoubleClickLoot setting.
    const bool prevDoubleClickLoot = g_ConfigManager.DoubleClickLoot;
    g_ConfigManager.DoubleClickLoot = true;
    g_Game.LootItem(item, static_cast<int>(nextReq.Count));
    g_ConfigManager.DoubleClickLoot = prevDoubleClickLoot;
}

void EnqueueMatchingCorpseItems(
    uint32_t corpseSerial,
    const std::vector<CorpseItemView> &items,
    bool goldOnly,
    bool reagentsOnly)
{
    for (size_t i = 0; i < items.size(); ++i)
    {
        const CorpseItemView &entry = items[i];
        if (entry.IsContainer)
        {
            continue;
        }
        if (CorpseLoot_MatchesFilter(entry.Graphic, goldOnly, reagentsOnly))
        {
            CorpseLoot_Enqueue(s_LootQueue, corpseSerial, entry.Serial, entry.Count);
        }
    }
}

} // namespace

uint32_t CorpseLootHud_GetHoveredSerial()
{
    return s_CorpseHoveredSerial;
}

void CorpseLootHud_Reset()
{
    CorpseLoot_ClearQueue(s_LootQueue);
    s_ActiveCorpseSerial = 0;
    s_DismissedCorpseSerial = 0;
    s_CorpseHoveredSerial = 0;
}

void CorpseLootHud_Draw()
{
    s_CorpseHoveredSerial = 0;

    if (ImGui::GetCurrentContext() == nullptr || g_Player == nullptr || g_World == nullptr)
    {
        return;
    }

    // Always tick the timer-paced loot queue while in gameplay.
    TickLootQueue();

    CGameItem *corpse = ResolveActiveCorpse();
    if (corpse == nullptr)
    {
        return;
    }

    std::vector<CorpseItemView> items;
    for (CBaseQueueItem *node = corpse->m_Items; node != nullptr; node = node->m_Next)
    {
        CGameObject *obj = static_cast<CGameObject *>(node);
        if (obj == nullptr || obj->NPC)
        {
            continue;
        }
        CGameItem *item = static_cast<CGameItem *>(obj);
        if (!IsLootableCorpseItem(item))
        {
            continue;
        }
        const uint64_t flags = g_Game.GetStaticFlags(item->Graphic);
        CorpseItemView view;
        view.Serial = item->Serial;
        view.Graphic = item->Graphic;
        view.Hue = GridInventory_MaskHue(item->Color);
        view.Count = item->Count;
        view.PartialHue = GridInventory_ResolvePartialHue(
            item->Color, IsPartialHue(static_cast<int64_t>(flags)));
        view.IsContainer = ::IsContainer(static_cast<int64_t>(flags));
        view.Name = ResolveCorpseItemName(item);
        items.push_back(view);
    }

    if (items.empty())
    {
        s_ActiveCorpseSerial = 0;
        return;
    }

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + 16.0f, viewport->WorkPos.y + 84.0f),
        ImGuiCond_FirstUseEver,
        ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(320.0f, 340.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(260.0f, 180.0f), ImVec2(540.0f, 680.0f));

    const ImGuiWindowFlags winFlags = ImGuiWindowFlags_NoDocking |
                                      ImGuiWindowFlags_NoFocusOnAppearing |
                                      ImGuiWindowFlags_NoNav;

    bool windowOpen = true;
    const std::string corpseTitle = ResolveCorpseItemName(corpse) + "###ModernCorpseLoot";
    if (ImGui::Begin(corpseTitle.c_str(), &windowOpen, winFlags))
    {
        ImDrawList *winDl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        DrawOrnateWindowChrome(winDl, winPos, winSize, ThemePalette::BurnishedBrass, true, true, true);
        DrawOrnateResizeCue(winDl, winPos, winSize, false);

        // Quick-loot action bar
        if (ImGui::SmallButton("Loot Gold"))
        {
            EnqueueMatchingCorpseItems(corpse->Serial, items, true, false);
        }
        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::SmallButton("Loot Reagents"))
        {
            EnqueueMatchingCorpseItems(corpse->Serial, items, false, true);
        }
        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::SmallButton("Loot All"))
        {
            EnqueueMatchingCorpseItems(corpse->Serial, items, false, false);
        }

        if (!s_LootQueue.Pending.empty())
        {
            ImGui::SameLine(0.0f, 8.0f);
            char qBuf[20] = {};
            std::snprintf(qBuf, sizeof(qBuf), "%u QUEUED", static_cast<unsigned>(s_LootQueue.Pending.size()));
            const ImVec2 bPos = ImGui::GetCursorScreenPos();
            const ImVec2 bSz = DrawOrnateBadge(winDl, bPos, qBuf, ThemePalette::WarmAmberAccent, 0u, 6.0f, 2.0f);
            ImGui::Dummy(bSz);
            ImGui::SameLine(0.0f, 5.0f);
            if (ImGui::SmallButton("Stop"))
            {
                CorpseLoot_ClearQueue(s_LootQueue);
            }
        }

        OrnateSeparator(ThemePalette::BurnishedBrass, 5.0f);

        if (ImGui::BeginChild("##CorpseLootList", ImVec2(0.0f, 0.0f), false))
        {
            ImDrawList *dl = ImGui::GetWindowDrawList();
            const float rowH = 44.0f;
            const float wellSize = 36.0f;
            const float iconSize = 30.0f;

            for (size_t i = 0; i < items.size(); ++i)
            {
                const CorpseItemView &entry = items[i];
                ImGui::PushID(static_cast<int>(entry.Serial));

                const ImVec2 pMin = ImGui::GetCursorScreenPos();
                const float rowW = std::max(120.0f, ImGui::GetContentRegionAvail().x);
                const ImVec2 pMax(pMin.x + rowW, pMin.y + rowH);

                const bool rowClicked = ImGui::InvisibleButton("##corpseRow", ImVec2(rowW, rowH));
                const bool hovered = ImGui::IsItemHovered();
                const bool active = ImGui::IsItemActive();

                if (hovered)
                {
                    s_CorpseHoveredSerial = entry.Serial;
                }

                ImU32 rowAccent = 0u;
                if (GridInventory_IsGoldGraphic(entry.Graphic))
                {
                    rowAccent = ThemePalette::WarmAmberAccent;
                }
                else if (GridInventory_IsReagentGraphic(entry.Graphic))
                {
                    rowAccent = ThemePalette::EmeraldAccent;
                }
                else if (entry.IsContainer)
                {
                    rowAccent = ThemePalette::FiligreeGold;
                }

                DrawOrnateSlotWell(dl, pMin, pMax, rowAccent, hovered, active, false, 3.5f);

                // Dedicated recessed thumbnail well
                const ImVec2 wellMin(pMin.x + 4.0f, pMin.y + 4.0f);
                const ImVec2 wellMax(wellMin.x + wellSize, wellMin.y + wellSize);
                DrawOrnateSlotWell(dl, wellMin, wellMax, rowAccent, hovered, false, false, 3.0f);

                const ImTextureRef thumb = AssetGrid_AcquireThumbHued(
                    AssetTextureKind::Static,
                    entry.Graphic,
                    entry.Hue,
                    entry.PartialHue,
                    32);
                const float iconPad = (wellSize - iconSize) * 0.5f;
                const ImVec2 imgMin(wellMin.x + iconPad, wellMin.y + iconPad);
                const ImVec2 imgMax(imgMin.x + iconSize, imgMin.y + iconSize);
                if (AssetTextureCache_IsReady(thumb))
                {
                    dl->AddImage(thumb, imgMin, imgMax);
                }

                // Shadowed item name + ornate right-aligned count pill
                const float textX = wellMax.x + 10.0f;
                const float textY = std::floor(pMin.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f);
                const float clipRight = (entry.Count > 1u) ? (pMax.x - 56.0f) : (pMax.x - 8.0f);
                dl->PushClipRect(ImVec2(textX, pMin.y), ImVec2(std::max(textX + 20.0f, clipRight), pMax.y), true);
                dl->AddText(ImVec2(textX + 1.0f, textY + 1.0f), ThemePalette::TextShadow, entry.Name.c_str());
                dl->AddText(
                    ImVec2(textX, textY),
                    hovered ? ThemePalette::IvoryTitle : ThemePalette::ParchmentText,
                    entry.Name.c_str());
                dl->PopClipRect();

                if (entry.Count > 1u)
                {
                    char cntBuf[20] = {};
                    GridInventory_FormatStackCount(entry.Count, cntBuf, sizeof(cntBuf));
                    const ImVec2 pillSz = CalcOrnateBadgeSize(cntBuf, 6.0f, 1.5f);
                    const ImVec2 pillPos(
                        pMax.x - pillSz.x - 6.0f,
                        std::floor(pMin.y + (rowH - pillSz.y) * 0.5f));
                    DrawOrnateBadge(
                        dl,
                        pillPos,
                        cntBuf,
                        rowAccent != 0u ? rowAccent : ThemePalette::FiligreeGold,
                        ThemePalette::BrightGold,
                        6.0f,
                        1.5f);
                }

                if (active && !g_ObjectInHand.Enabled && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 6.0f))
                {
                    CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                    if (worldItem != nullptr)
                    {
                        g_Game.PickupItem(worldItem, 0, false);
                    }
                }
                else if (rowClicked && !g_ObjectInHand.Enabled)
                {
                    if (entry.IsContainer)
                    {
                        g_Game.DoubleClick(entry.Serial);
                    }
                    else
                    {
                        CorpseLoot_Enqueue(s_LootQueue, corpse->Serial, entry.Serial, entry.Count);
                    }
                }

                if (hovered)
                {
                    ImGui::BeginTooltip();
                    DrawOrnateTooltipPopupChrome(
                        ImGui::GetWindowDrawList(),
                        rowAccent != 0u ? rowAccent : ThemePalette::BurnishedBrass);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(ThemePalette::IvoryTitle),
                        "%s",
                        entry.Name.c_str());
                    OrnateSeparator(ThemePalette::AgedBronzeDim, 3.0f);
                    ImGui::TextDisabled(
                        entry.IsContainer ? "Click to open container" : "Click to loot  |  Drag to pick up");
                    ImGui::EndTooltip();
                }

                ImGui::PopID();
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();

    if (!windowOpen)
    {
        s_DismissedCorpseSerial = corpse->Serial;
        s_ActiveCorpseSerial = 0;
    }
}

#endif // !XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
