// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride
// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#include "GameWorld.h"
#if defined(XUO_ASSISTANT)
#include <managers/trademanager.h>
#endif
#include "Constants.h"
#include "ObjectOnCursor.h"
#include "GamePlayer.h"
#include <cstdint>
#include <xuocore/uodata.h>
#include "../CrossUO.h"
#include "../Party.h"
#include "../Target.h"
#include "../Weather.h"
#include "../Managers/AnimationManager.h"
#include "../Managers/GumpManager.h"
#include "../Managers/ColorManager.h"
#include "../Managers/ConfigManager.h"
#include "../Managers/CorpseManager.h"
#include "../Managers/MapManager.h"
#include "../Network/Packets.h"
#include "../ScreenStages/GameScreen.h"
#include "../Gumps/GumpContainer.h"
#include "../Walker/Walker.h"
#include "xuocore/enumlist.h"
#if defined(XUO_ASSISTANT)
#include <config/assistantconfig.h> // xuoassist::g_AssistantConfig (corpse auto-open)
#include <core/global.h> // xuoassist::g_LastCorpseObject (the last-corpse tracking)
#include <core/itemcounters.h>
#include <core/playerinventory.h>
#endif

CGameWorld *g_World = nullptr;

CGameWorld::CGameWorld(uint32_t serial)
{
    CreatePlayer(serial);
}

CGameWorld::~CGameWorld()
{
    RemovePlayer();

    CGameObject *obj = m_Items;
    while (obj != nullptr)
    {
        CGameObject *next = (CGameObject *)obj->m_Next;
        RemoveObject(obj);
        //delete obj;
        obj = next;
    }

    m_Map.clear();

    m_Items = nullptr;
}

void CGameWorld::ResetObjectHandlesState() const
{
    for (CGameObject *obj = (CGameObject *)m_Items; obj != nullptr; obj = (CGameObject *)obj->m_Next) { obj->ClosedObjectHandle = false; }
}

void CGameWorld::ProcessFootstepsSound(int ticks, CGameCharacter *gc)
{
    if (g_ConfigManager.FootstepsSound && gc->IsHuman() && !gc->Hidden())
    {
        if (!gc->m_Steps.empty() && (int)gc->LastStepSoundTime < ticks)
        {
            int incID = gc->StepSoundOffset;
            int soundID = 0x012B;
            int delaySound = 400;

            if (gc->IsMounted())
            {
                if ((gc->m_Steps.back().Direction & 0x80) != 0)
                {
                    soundID = 0x0129;
                    delaySound = 150;
                }
                else
                {
                    incID = 0;
                    delaySound = 350;
                }
            }

            if (g_ConfigManager.StandartCharactersAnimationDelay)
            {
                delaySound = delaySound * 13 / 10;
            }
            soundID += incID;
            gc->StepSoundOffset = (incID + 1) % 2;
            g_Game.PlaySoundEffect(soundID); //0x0129 - 0x0134
            gc->LastStepSoundTime = ticks + delaySound;
        }
    }
}

void CGameWorld::ProcessAnimation()
{
    int delay =
        (g_ConfigManager.StandartCharactersAnimationDelay ? ORIGINAL_CHARACTERS_ANIMATION_DELAY :
                                                            XUO_CHARACTERS_ANIMATION_DELAY);
    g_AnimCharactersDelayValue = (float)delay;
    std::deque<CGameObject *> toRemove;
    for (CGameObject *obj = (CGameObject *)m_Items; obj != nullptr; obj = (CGameObject *)obj->m_Next)
    {
        if (obj->NPC) // Mobile
        {
            CGameCharacter *gc = obj->GameCharacterPtr();
            uint8_t dir = 0;
            gc->UpdateAnimationInfo_ProcessSteps(dir, true);

            // Extended visual range can load a mobile before the shard accepts a name request.
            const bool inNameRange = g_ConfigManager.ShowIncomingNames && gc != g_Player &&
                gc->MapIndex == g_CurrentMap && GetDistance(g_Player, gc) <= MAX_VIEW_RANGE_OLD;
            if (inNameRange && !gc->InNameDisplayRange)
            {
                g_Game.Click(gc->Serial);
            }
            gc->InNameDisplayRange = inNameRange;

            ProcessFootstepsSound(g_Ticks, gc);
            if (gc->LastAnimationChangeTime < g_Ticks && !gc->NoIterateAnimIndex())
            {
                int frameIndex = gc->AnimIndex;
                if (gc->AnimationFromServer && !gc->AnimationDirection)
                {
                    frameIndex--;
                }
                else
                {
                    frameIndex++;
                }

                auto graphic = gc->GetGraphicForAnimation();
                auto group = gc->GetGroupForAnimation(graphic, true);

                /* CHECK */
                gc->ProcessGargoyleAnims(group);
                CGameItem *mount = gc->FindLayer(OL_MOUNT);
                if (mount != nullptr)
                {
                    switch (group)
                    {
                        case PAG_FIDGET_1:
                        case PAG_FIDGET_2:
                        case PAG_FIDGET_3:
                        {
                            graphic = mount->GetGraphicForAnimation();
                            group = gc->GetGroupForAnimation(graphic, true);
                            break;
                        }
                        default:
                            break;
                    }
                }
                /* CHECK */

                bool mirror = false;
                g_AnimationManager.GetAnimDirection(dir, mirror);
                int currentDelay = delay;
                if (graphic < MAX_ANIMATIONS_DATA_INDEX_COUNT && dir < MAX_MOBILE_DIRECTIONS)
                {
                    auto *const anim =
                        g_AnimationManager.ExecuteAnimation({ graphic, group, dir }, g_Ticks);
                    if (anim != nullptr)
                    {
                        int fc = anim->FrameCount;
                        if (gc->AnimationFromServer)
                        {
                            currentDelay += currentDelay * (int)(gc->AnimationInterval + 1);
                            if (gc->AnimationFrameCount == 0u)
                            {
                                gc->AnimationFrameCount = fc;
                            }
                            else
                            {
                                fc = gc->AnimationFrameCount;
                            }

                            if (gc->AnimationPingPong)
                            {
                                // ping-pong: walk the frames back and forth; each
                                // completed traversal is one cycle of the repeat
                                // count. The pre-incremented frameIndex above does
                                // not apply here - the stored frame is the cursor.
                                frameIndex = obj->AnimIndex;
                                if (gc->AnimationDirection) // forward leg
                                {
                                    frameIndex++;
                                    if (frameIndex >= fc)
                                    {
                                        frameIndex = fc - 2;
                                        gc->AnimationDirection = false;
                                        gc->AnimationRepeatMode--;
                                    }
                                }
                                else // backward leg
                                {
                                    frameIndex--;
                                    if (frameIndex < 0)
                                    {
                                        frameIndex = 1;
                                        gc->AnimationDirection = true;
                                        gc->AnimationRepeatMode--;
                                    }
                                }
                                if (fc < 2 || gc->AnimationRepeatMode == 0)
                                {
                                    gc->SetAnimation(0xFF);
                                }
                            }
                            else if (gc->AnimationDirection) //forward
                            {
                                if (frameIndex >= fc)
                                {
                                    frameIndex = 0;
                                    if (gc->AnimationRepeat)
                                    {
                                        uint8_t repCount = gc->AnimationRepeatMode;
                                        if (repCount == 2)
                                        {
                                            repCount--;
                                            gc->AnimationRepeatMode = repCount;
                                        }
                                        else if (repCount == 1)
                                        {
                                            gc->SetAnimation(0xFF);
                                        }
                                    }
                                    else
                                    {
                                        gc->SetAnimation(0xFF);
                                    }
                                }
                            }
                            else //backward
                            {
                                if (frameIndex < 0)
                                {
                                    if (fc == 0)
                                    {
                                        frameIndex = 0;
                                    }
                                    else
                                    {
                                        frameIndex = fc - 1;
                                    }

                                    if (gc->AnimationRepeat)
                                    {
                                        uint8_t repCount = gc->AnimationRepeatMode;
                                        if (repCount == 2)
                                        {
                                            repCount--;
                                            gc->AnimationRepeatMode = repCount;
                                        }
                                        else if (repCount == 1)
                                        {
                                            gc->SetAnimation(0xFF);
                                        }
                                    }
                                    else
                                    {
                                        gc->SetAnimation(0xFF);
                                    }
                                }
                            }
                        }
                        else
                        {
                            if (frameIndex >= fc)
                            {
                                frameIndex = 0;
                                if ((obj->Serial & 0x80000000) != 0u)
                                {
                                    toRemove.push_back(obj);
                                }
                            }
                        }
                        gc->AnimIndex = (char)frameIndex;
                    }
                    else if ((obj->Serial & 0x80000000) != 0u)
                    {
                        toRemove.push_back(obj);
                    }
                }
                else if ((obj->Serial & 0x80000000) != 0)
                {
                    toRemove.push_back(obj);
                }
                gc->LastAnimationChangeTime = g_Ticks + currentDelay;
            }
        }
        else if (obj->IsCorpse()) // Item
        {
            CGameItem *gi = (CGameItem *)obj;
            uint8_t dir = gi->Layer;
            if (obj->LastAnimationChangeTime < g_Ticks)
            {
                char frameIndex = obj->AnimIndex + 1;
                uint16_t graphic = obj->GetGraphicForAnimation();
                bool mirror = false;
                g_AnimationManager.GetAnimDirection(dir, mirror);
                if (graphic < MAX_ANIMATIONS_DATA_INDEX_COUNT && dir < MAX_MOBILE_DIRECTIONS)
                {
                    const auto group =
                        g_AnimationManager.GetDieGroupIndex(graphic, gi->UsedLayer != 0);
                    auto *const anim =
                        g_AnimationManager.ExecuteAnimation({ graphic, group, dir }, g_Ticks);
                    if (anim != nullptr)
                    {
                        const int fc = anim->FrameCount;
                        if (frameIndex >= fc)
                        {
                            frameIndex = fc - 1;
                        }
                        obj->AnimIndex = frameIndex;
                    }
                }
                obj->LastAnimationChangeTime = g_Ticks + delay;
            }
        }
        obj->UpdateEffects();
    }

    if (!toRemove.empty())
    {
        for (CGameObject *obj : toRemove)
        {
            g_CorpseManager.Remove(0, obj->Serial);
            RemoveObject(obj);
        }
        g_GameScreen.RenderListInitalized = false;
    }
}

void CGameWorld::CreatePlayer(uint32_t serial)
{
    RemovePlayer();

    g_PlayerSerial = serial;
    g_Player = new CPlayer(serial);

    m_Map[serial] = g_Player;

    if (m_Items != nullptr)
    {
        m_Items->Add(g_Player);
    }
    else
    {
        m_Items = g_Player;
        m_Items->m_Next = nullptr;
        m_Items->m_Prev = nullptr;
    }
}

void CGameWorld::RemovePlayer()
{
    if (g_Player != nullptr)
    {
        RemoveFromContainer(g_Player);
        m_Map[g_Player->Serial] = nullptr;
        m_Map.erase(g_Player->Serial);
        delete g_Player;
        g_Player = nullptr;
        g_PlayerSerial = 0;
    }
}

void CGameWorld::SetPlayer(uint32_t serial)
{
    if (serial != g_Player->Serial)
    {
        CreatePlayer(serial);
    }
}

CGameItem *CGameWorld::GetWorldItem(uint32_t serial)
{
    auto it = m_Map.find(serial);
    if (it == m_Map.end() || (*it).second == nullptr)
    {
        CGameItem *obj = new CGameItem(serial);
        m_Map[serial] = obj;
        if (m_Items != nullptr)
        {
            m_Items->AddObject(obj);
        }
        else
        {
            m_Items = obj;
            m_Items->m_Next = nullptr;
            m_Items->m_Prev = nullptr;
        }
        return obj;
    }
    return (CGameItem *)(*it).second;
}

CGameCharacter *CGameWorld::GetWorldCharacter(uint32_t serial)
{
    auto it = m_Map.find(serial);
    if (it == m_Map.end() || (*it).second == nullptr)
    {
        CGameCharacter *obj = new CGameCharacter(serial);
        m_Map[serial] = obj;
        if (m_Items != nullptr)
        {
            m_Items->AddObject(obj);
        }
        else
        {
            m_Items = obj;
            m_Items->m_Next = nullptr;
            m_Items->m_Prev = nullptr;
        }
        return obj;
    }
    return it->second->GameCharacterPtr();
}

CGameObject *CGameWorld::FindWorldObject(uint32_t serial)
{
    CGameObject *result = nullptr;
    auto it = m_Map.find(serial);
    if (it != m_Map.end())
    {
        result = (*it).second;
    }
    return result;
}

CGameItem *CGameWorld::FindWorldItem(uint32_t serial)
{
    CGameItem *result = nullptr;
    auto it = m_Map.find(serial);
    if (it != m_Map.end() && !((*it).second)->NPC)
    {
        result = (CGameItem *)(*it).second;
    }
    return result;
}

CGameCharacter *CGameWorld::FindWorldCharacter(uint32_t serial)
{
    CGameCharacter *result = nullptr;
    auto it = m_Map.find(serial);
    if (it != m_Map.end() && ((*it).second)->NPC)
    {
        result = it->second->GameCharacterPtr();
    }
    return result;
}

bool CGameWorld::IsAncestorOf(uint32_t potentialAncestorSerial, uint32_t serial) const
{
    if (potentialAncestorSerial == 0u || serial == 0u || serial == 0xFFFFFFFFu)
    {
        return false;
    }

    constexpr uint8_t kMaxDepth = 16u;
    uint32_t visited[kMaxDepth];
    uint8_t visitedCount = 0u;
    uint32_t currentSerial = serial;

    for (uint8_t depth = 0u; depth < kMaxDepth; ++depth)
    {
        if (currentSerial == potentialAncestorSerial)
        {
            return true;
        }
        for (uint8_t i = 0u; i < visitedCount; ++i)
        {
            if (visited[i] == currentSerial)
            {
                return false;
            }
        }
        visited[visitedCount++] = currentSerial;

        const auto it = m_Map.find(currentSerial);
        if (it == m_Map.end() || it->second == nullptr)
        {
            return false;
        }
        const uint32_t parentSerial = it->second->Container;
        if (parentSerial == 0u || parentSerial == 0xFFFFFFFFu)
        {
            return false;
        }
        currentSerial = parentSerial;
    }

    return false;
}

bool CGameWorld::IsPlayerOwnedContainer(const CGameItem *obj) const
{
    if (obj == nullptr || g_Player == nullptr || g_PlayerSerial == 0u || obj->NPC || obj->IsCorpse())
    {
        return false;
    }

    const CGameItem *backpack = g_Player->FindLayer(OL_BACKPACK);
    if (backpack == nullptr || backpack->Serial == 0u)
    {
        return false;
    }

    constexpr uint8_t kMaxDepth = 16u;
    uint32_t visited[kMaxDepth];
    uint8_t visitedCount = 0u;
    const CGameItem *current = obj;

    for (uint8_t depth = 0u; depth < kMaxDepth && current != nullptr; ++depth)
    {
        if (current->NPC || current->IsCorpse() || current->Layer == OL_BANK ||
            current->Graphic == 0x1E5Eu)
        {
            return false;
        }

        if (current->Serial == backpack->Serial)
        {
            return current->Container == g_PlayerSerial && current->Layer == OL_BACKPACK;
        }

        for (uint8_t i = 0u; i < visitedCount; ++i)
        {
            if (visited[i] == current->Serial)
            {
                return false;
            }
        }
        visited[visitedCount++] = current->Serial;

        const uint32_t parentSerial = current->Container;
        if (parentSerial == 0u || parentSerial == 0xFFFFFFFFu || parentSerial == g_PlayerSerial)
        {
            return false;
        }

        const auto it = m_Map.find(parentSerial);
        if (it == m_Map.end() || it->second == nullptr || it->second->NPC || it->second->IsCorpse())
        {
            return false;
        }

        current = static_cast<const CGameItem *>(it->second);
    }

    return false;
}

bool CGameWorld::IsPlayerOwnedItem(const CGameItem *obj) const
{
    if (obj == nullptr || g_Player == nullptr || g_PlayerSerial == 0u || obj->NPC || obj->IsCorpse())
    {
        return false;
    }

    if (obj->Layer == OL_BANK || obj->Graphic == 0x1E5Eu)
    {
        return false;
    }

    if (obj->Container == g_PlayerSerial)
    {
        return true;
    }

    return IsPlayerOwnedContainer(obj);
}

void CGameWorld::ReplaceObject(CGameObject *obj, uint32_t newSerial)
{
    m_Map[obj->Serial] = nullptr;
    m_Map.erase(obj->Serial);

    for (CGameObject *item = (CGameObject *)obj->m_Items; item != nullptr; item = (CGameObject *)item->m_Next)
    item->Container = newSerial;

    m_Map[newSerial] = obj;
    obj->Serial = newSerial;
}

void CGameWorld::RemoveObject(CGameObject *obj)
{
    RemoveFromContainer(obj);

    uint32_t serial = obj->Serial;
    m_Map[serial] = nullptr;
    m_Map.erase(serial);
    delete obj;
}

void CGameWorld::RemoveFromContainer(CGameObject *obj)
{
    uint32_t containerSerial = obj->Container;

    if (containerSerial != 0xFFFFFFFF)
    {
        if (containerSerial < 0x40000000)
        {
            g_GumpManager.UpdateContent(containerSerial, 0, GT_PAPERDOLL);
        }
        else
        {
            g_GumpManager.UpdateContent(containerSerial, 0, GT_CONTAINER);
            g_GumpManager.UpdateContent(0, 0, GT_RESOURCETRACKER);
        }

        CGameObject *container = FindWorldObject(containerSerial);

#if defined(XUO_ASSISTANT)
        const bool wasPlayerOwned =
            !obj->NPC &&
            ((containerSerial == g_PlayerSerial && static_cast<const CGameItem *>(obj)->Layer != OL_BANK) ||
             (container != nullptr && !container->NPC &&
              IsPlayerOwnedContainer(static_cast<const CGameItem *>(container))));
        if (!obj->NPC && containerSerial >= 0x40000000)
        {
            const bool isContainer =
                obj->GetStaticData() != nullptr && obj->IsContainer() && !obj->IsCorpse();
            xuoassist::ItemCounters_OnContainerChanged(
                containerSerial, obj->Serial, obj->Graphic, obj->Color, isContainer, true);
        }
#endif

        if (container != nullptr)
        {
            container->Reject(obj);
        }
        else
        {
            obj->Container = 0xFFFFFFFF;
        }

#if defined(XUO_ASSISTANT)
        if (wasPlayerOwned)
        {
            xuoassist::PlayerInventory_MarkDirty();
        }
#endif
    }
    else
    {
        g_GameScreen.RenderListInitalized = false;

        if (m_Items != nullptr)
        {
            if (m_Items == obj)
            {
                m_Items = (CGameObject *)m_Items->m_Next;
                if (m_Items != nullptr)
                {
                    m_Items->m_Prev = nullptr;
                }
            }
            else
            {
                if (obj->m_Next != nullptr)
                {
                    if (obj->m_Prev != nullptr)
                    {
                        obj->m_Prev->m_Next = obj->m_Next;
                        obj->m_Next->m_Prev = obj->m_Prev;
                    }
                    else
                    { //WTF???
                        obj->m_Next->m_Prev = nullptr;
                    }
                }
                else if (obj->m_Prev != nullptr)
                {
                    obj->m_Prev->m_Next = nullptr;
                }
            }
        }
    }

    obj->m_Next = nullptr;
    obj->m_Prev = nullptr;
    obj->RemoveRender();
}

void CGameWorld::ClearContainer(CGameObject *obj)
{
    if (obj == nullptr)
    {
        return;
    }

    const bool wasPlayerOwned =
        !obj->NPC && IsPlayerOwnedContainer(static_cast<const CGameItem *>(obj));
    if (!obj->Empty())
    {
        obj->Clear();
    }
    if (!obj->NPC)
    {
        static_cast<CGameItem *>(obj)->ContentsSynced = false;
    }
#if defined(XUO_ASSISTANT)
    if (!obj->NPC)
    {
        xuoassist::ItemCounters_OnContainerChanged(obj->Serial, 0, 0, 0, false, true);
        if (wasPlayerOwned)
        {
            xuoassist::PlayerInventory_MarkDirty();
        }
    }
#else
    (void)wasPlayerOwned;
#endif
}

void CGameWorld::PutContainer(CGameObject *obj, uint32_t containerSerial)
{
    CGameObject *cnt = FindWorldObject(containerSerial);
    if (cnt != nullptr)
    {
        PutContainer(obj, cnt);
    }
}

void CGameWorld::PutContainer(CGameObject *obj, CGameObject *container)
{
    RemoveFromContainer(obj);
    container->AddItem(obj);
}

void CGameWorld::PutEquipment(CGameItem *obj, uint32_t containerSerial, int layer)
{
    CGameObject *cnt = FindWorldObject(containerSerial);
    if (cnt != nullptr)
    {
        PutEquipment(obj, cnt, layer);
    }
}

void CGameWorld::PutEquipment(CGameItem *obj, CGameObject *container, int layer)
{
    PutContainer(obj, container);
    obj->Layer = layer;
#if defined(XUO_ASSISTANT)
    if (container != nullptr && container->Serial == g_PlayerSerial && layer != OL_BANK)
    {
        xuoassist::PlayerInventory_MarkDirty();
    }
#endif
}

void CGameWorld::MoveToTop(CGameObject *obj)
{
    if (obj == nullptr)
    {
        return;
    }

    if (obj->Container == 0xFFFFFFFF)
    {
        g_MapManager.AddRender(obj);
    }

    if (obj->m_Next == nullptr)
    {
        return;
    }

    if (obj->Container == 0xFFFFFFFF)
    {
        if (obj->m_Prev == nullptr)
        {
            m_Items = (CGameObject *)obj->m_Next;
            m_Items->m_Prev = nullptr;

            CGameObject *item = m_Items;

            while (item != nullptr)
            {
                if (item->m_Next == nullptr)
                {
                    item->m_Next = obj;
                    obj->m_Prev = item;
                    obj->m_Next = nullptr;

                    break;
                }

                item = (CGameObject *)item->m_Next;
            }
        }
        else
        {
            CGameObject *item = (CGameObject *)obj->m_Next;

            obj->m_Prev->m_Next = obj->m_Next;
            obj->m_Next->m_Prev = obj->m_Prev;

            while (item != nullptr)
            {
                if (item->m_Next == nullptr)
                {
                    item->m_Next = obj;
                    obj->m_Prev = item;
                    obj->m_Next = nullptr;

                    break;
                }

                item = (CGameObject *)item->m_Next;
            }
        }
    }
    else
    {
        CGameObject *container = FindWorldObject(obj->Container);

        if (container == nullptr)
        {
            return;
        }

        if (obj->m_Prev == nullptr)
        {
            container->m_Items = obj->m_Next;
            container->m_Items->m_Prev = nullptr;

            CGameObject *item = (CGameObject *)container->m_Items;

            while (item != nullptr)
            {
                if (item->m_Next == nullptr)
                {
                    item->m_Next = obj;
                    obj->m_Prev = item;
                    obj->m_Next = nullptr;

                    break;
                }

                item = (CGameObject *)item->m_Next;
            }
        }
        else
        {
            CGameObject *item = (CGameObject *)obj->m_Next;

            obj->m_Prev->m_Next = obj->m_Next;
            obj->m_Next->m_Prev = obj->m_Prev;

            while (item != nullptr)
            {
                if (item->m_Next == nullptr)
                {
                    item->m_Next = obj;
                    obj->m_Prev = item;
                    obj->m_Next = nullptr;

                    break;
                }

                item = (CGameObject *)item->m_Next;
            }
        }
    }
}

CGameObject *CGameWorld::SearchWorldObject(
    int serialStart, int scanDistance, SCAN_TYPE_OBJECT scanType, SCAN_MODE_OBJECT scanMode,
    bool (*accept)(const CGameObject *))
{
    CGameObject *result = nullptr;

    CGameObject *start = FindWorldObject(serialStart);

    int count = 2;
    int startI = 0;

    if (scanMode == SMO_PREV)
    {
        if (start == nullptr || start->m_Prev == nullptr)
        {
            start = m_Items;
            startI = 1;
        }
        else
        {
            start = (CGameObject *)start->m_Prev;
        }
    }
    else
    {
        if (start == nullptr || start->m_Next == nullptr)
        {
            start = m_Items;
            startI = 1;
        }
        else
        {
            start = (CGameObject *)start->m_Next;
        }
    }

    if (start != nullptr)
    {
        CGameObject *obj = start;
        int distance = 100500;
        CGameObject *distanceResult = nullptr;

        for (int i = startI; i < count && result == nullptr; i++)
        {
            if (i != 0)
            {
                obj = m_Items;

                if (scanMode == SMO_PREV)
                {
                    while (obj != nullptr && obj->m_Next != nullptr)
                    {
                        obj = (CGameObject *)obj->m_Next;
                    }
                }
            }

            while (obj != nullptr && result == nullptr)
            {
                int dist = GetDistance(obj, g_Player);

                if (obj->Serial != serialStart && dist <= scanDistance)
                {
                    bool condition = false;

                    if (scanType == STO_OBJECTS)
                    {
                        condition = (!obj->NPC && !((CGameItem *)obj)->MultiBody);
                    }
                    else if (obj->NPC && !obj->IsPlayer())
                    {
                        if (scanType == STO_HOSTILE)
                        {
                            CGameCharacter *gc = obj->GameCharacterPtr();

                            condition =
                                (gc->Notoriety >= NT_SOMEONE_GRAY && gc->Notoriety <= NT_MURDERER);
                        }
                        else if (scanType == STO_PARTY)
                        {
                            condition = g_Party.Contains(obj->Serial);
                            //else if (scanType == STO_FOLLOWERS)
                            //	condition = false;
                        }
                        else
                        { //if (scanType == STO_MOBILES)
                            condition = true;
                        }
                    }

                    if (condition && (accept == nullptr || accept(obj)))
                    {
                        if (scanMode == SMO_NEAREST)
                        {
                            if (dist < distance)
                            {
                                distance = dist;
                                distanceResult = obj;
                            }
                        }
                        else
                        {
                            result = obj;

                            break;
                        }
                    }
                }

                if (scanMode == SMO_PREV)
                {
                    obj = (CGameObject *)obj->m_Prev;
                }
                else
                {
                    obj = (CGameObject *)obj->m_Next;
                }
            }
        }

        if (distanceResult != nullptr)
        {
            result = distanceResult;
        }
    }

    return result;
}

void CGameWorld::UpdateGameObject(
    uint32_t serial,
    uint16_t graphic,
    uint8_t graphicIncrement,
    int count,
    int x,
    int y,
    char z,
    uint8_t direction,
    uint16_t color,
    uint8_t flags,
    int a11,
    UPDATE_GAME_OBJECT_TYPE updateType,
    uint16_t a13)
{
    /*Info(
        Client,
        "UpdateGameObject 0x%08X:0x%04X 0x%04X (%i) %d:%d:%d %i",
        serial,
        graphic,
        color,
        count,
        x,
        y,
        z,
        direction);
    */
    CGameCharacter *character = nullptr;
    CGameItem *item = nullptr;
    CGameObject *obj = FindWorldObject(serial);
    if (g_ObjectInHand.Enabled && g_ObjectInHand.Serial == serial)
    {
        if ((g_ObjectInHand.Container != 0u) && g_ObjectInHand.Container != 0xFFFFFFFF)
        {
            if (g_ObjectInHand.Layer == 0u)
            {
                g_GumpManager.UpdateContent(g_ObjectInHand.Container, 0, GT_CONTAINER);
                g_GumpManager.UpdateContent(0, 0, GT_RESOURCETRACKER);
            }
            else
            {
                g_GumpManager.UpdateContent(g_ObjectInHand.Container, 0, GT_PAPERDOLL);
            }
        }

        g_ObjectInHand.UpdatedInWorld = true;
    }

    bool created = false;
    if (obj == nullptr)
    {
        created = true;
        //Info(Client, "created ");
        if (((serial & 0x40000000) == 0) && updateType != 3)
        {
            character = GetWorldCharacter(serial);
            if (character == nullptr)
            {
                Warning(Client, "no memory?");
                return;
            }

            obj = character;
            character->Graphic = graphic + graphicIncrement;
            character->OnGraphicChange(1000);
            character->Direction = direction;
            character->Color = g_ColorManager.FixColor(color, (color & 0x8000));
            character->SetX(x);
            character->SetY(y);
            character->SetZ(z);
            character->SetFlags(flags);
        }
        else
        {
            item = GetWorldItem(serial);
            if (item == nullptr)
            {
                Warning(Client, "no memory?");
                return;
            }
            obj = item;

#if defined(XUO_ASSISTANT)
            // xuoassist CGameWorld::UpdateGameObject: a corpse scrolling into
            // view counts as the last corpse and auto-opens like a fresh 0xAF
            // death does (the PacketManager 0xAF handler seam)
            if (graphic == 0x2006)
            {
                xuoassist::g_LastCorpseObject = serial;

                if (xuoassist::g_AssistantConfig.CorpsesAutoopen())
                {
                    g_CorpseManager.AddAutoOpen(
                        serial, (int)(g_Ticks + xuoassist::g_AssistantConfig.CorpseKeepDelay()));
                }
            }
#endif
        }
    }
    else
    {
        //Info(Client, "updated ");
        if (obj->Container != 0xFFFFFFFF)
        {
            RemoveFromContainer(obj);
            obj->Container = 0xFFFFFFFF;
            m_Items->AddObject(obj);
        }

        if (obj->NPC)
        {
            character = (CGameCharacter *)obj;
        }
        else
        {
            item = (CGameItem *)obj;
        }
    }

    if (obj == nullptr)
    {
        return;
    }

    obj->MapIndex = g_CurrentMap;
    if (!obj->NPC)
    {
        if (item == nullptr)
        {
            Warning(Client, "item must not be null");
            return;
        }

        if (graphic != 0x2006)
        {
            graphic += graphicIncrement;
        }

        if (updateType == UGOT_MULTI)
        {
            item->MultiBody = true;
            item->WantUpdateMulti = ((graphic & 0x3FFF) != obj->Graphic) || (obj->GetX() != x) ||
                                    (obj->GetY() != y) || (obj->GetZ() != z);
            item->Graphic = graphic & 0x3FFF;
        }
        else
        {
            item->MultiBody = false;
            item->Graphic = graphic;
        }

        if (item->Dragged)
        {
            g_GumpManager.CloseGump(serial, 0, GT_DRAG);
            item->Dragged = false;
        }

        item->SetX(x);
        item->SetY(y);
        item->SetZ(z);
        item->LightID = direction;
        if (graphic == 0x2006)
        {
            item->Layer = direction;
        }

        item->Color = g_ColorManager.FixColor(color, (color & 0x8000));
        if (count == 0)
        {
            count = 1;
        }

        item->Count = count;
        item->SetFlags(flags);
        item->OnGraphicChange(direction);
        /*Info(
            Client,
            "serial:0x%08X graphic:0x%04X color:0x%04X count:%i xyz:%d,%d,%d light:%i flags:0x%02X",
            obj->Serial,
            obj->Graphic,
            obj->Color,
            item->Count,
            obj->GetX(),
            obj->GetY(),
            obj->GetZ(),
            direction,
            obj->GetFlags());
            */
    }
    else
    {
        if (character == nullptr)
        {
            Warning(Client, "character must not be null");
            return;
        }

        graphic += graphicIncrement;
        bool found = false;
        if (character->m_Steps.size() != MAX_STEPS_COUNT)
        {
            //if (character->Graphic == graphic && character->Flags == flags)
            {
                if (!character->m_Steps.empty())
                {
                    CWalkData &wd = character->m_Steps.back();
                    if (wd.X == x && wd.Y == y && wd.Z == z && wd.Direction == direction)
                    {
                        found = true;
                    }
                }
                else if (
                    character->GetX() == x && character->GetY() == y && character->GetZ() == z &&
                    character->Direction == direction)
                {
                    found = true;
                }
            }

            if (!found)
            {
                if (character->m_Steps.empty())
                {
                    character->LastStepTime = g_Ticks;
                }

                character->m_Steps.push_back(
                    CWalkData(x, y, z, direction, graphic & 0x3FFF, flags));
                found = true;
            }
        }

        if (!found)
        {
            character->SetX(x);
            character->SetY(y);
            character->SetZ(z);
            character->Direction = direction;
            character->m_Steps.clear();
            character->OffsetX = 0;
            character->OffsetY = 0;
            character->OffsetZ = 0;
        }

        character->Graphic = graphic & 0x3FFF;
        character->Color = g_ColorManager.FixColor(color, (color & 0x8000));
        character->SetFlags(flags);

        /*Info(
            Client,
            "NPC serial:0x%08x graphic:0x%04x color:0x%04x xyz:%d,%d,%d flags:0x%02x direction:%d notoriety:%d",
            obj->Serial,
            obj->Graphic,
            obj->Color,
            obj->GetX(),
            obj->GetY(),
            obj->GetZ(),
            obj->GetFlags(),
            character->Direction,
            character->Notoriety);*/
    }

    if (created && g_ConfigManager.ShowIncomingNames && obj->IsCorpse() && !obj->Clicked &&
        obj->GetName().empty())
    {
        g_Game.Click(obj->Serial);
    }

    MoveToTop(obj);
}

void CGameWorld::UpdatePlayer(
    uint32_t serial,
    uint16_t graphic,
    uint8_t graphicIncrement,
    uint16_t color,
    uint8_t flags,
    int x,
    int y,
    uint16_t serverID,
    uint8_t direction,
    char z)
{
    if (serial == g_PlayerSerial)
    {
        g_Player->CloseBank();

        g_Walker.WalkingFailed = false;

        g_Player->SetX(x);
        g_Player->SetY(y);
        g_Player->SetZ(z);

        g_RemoveRangeXY.X = x;
        g_RemoveRangeXY.Y = y;

        g_GameScreen.UpdateDrawPos = true;

        const bool oldDead = g_Player->IsDead();
        uint16_t oldGraphic = g_Player->Graphic;

        g_Player->Graphic = graphic;
        g_Player->OnGraphicChange();

        g_Player->Direction = direction;
        g_Player->Color = g_ColorManager.FixColor(color);

        //UpdatePlayerCoordinates(x, y, z, serverID);

#if defined(XUO_ASSISTANT)
        // xuoassist CGameObject::OnChangeFlags: the stealth step counter
        // resets when the player's hidden flag flips
        if ((g_Player->GetFlags() & 0x80) != (flags & 0x80))
        {
            g_Player->StealthSteps = 0;
        }
#endif
        g_Player->SetFlags(flags);

        g_Walker.DenyWalk(-1, -1, -1, -1);
        g_Weather.Reset();

        if ((oldGraphic != 0u) && oldGraphic != g_Player->Graphic)
        {
            if (g_Player->IsDead())
            {
                g_Target.Reset();
            }
        }

        if (oldDead != g_Player->IsDead())
        {
            if (g_Player->IsDead())
            {
                g_Game.ChangeSeason(ST_DESOLATION, DEATH_MUSIC_INDEX);
            }
            else
            {
                g_Game.ChangeSeason(g_OldSeason, g_OldSeasonMusic);
            }
        }

        g_Walker.ResendPacketSended = false;

        g_GumpManager.RemoveRangedGumps();

        MoveToTop(g_Player);
    }
}

void CGameWorld::UpdateItemInContainer(CGameObject *obj, CGameObject *container, int x, int y)
{
#if defined(XUO_ASSISTANT)
    const bool wasInPlayerInventory =
        !obj->NPC && IsPlayerOwnedItem(static_cast<const CGameItem *>(obj));
#endif
    obj->SetX(x);
    obj->SetY(y);
    if (obj->Container != container->Serial)
    {
        PutContainer(obj, container);
    }
    const uint32_t containerSerial = container->Serial;

    CGump *gump = g_GumpManager.UpdateContent(containerSerial, 0, GT_BULLETIN_BOARD);
    // Message board item
    if (gump != nullptr)
    {
        CPacketBulletinBoardRequestMessageSummary(containerSerial, obj->Serial).Send();
    }
    else
    {
        gump = g_GumpManager.UpdateContent(containerSerial, 0, GT_SPELLBOOK);
        if (gump == nullptr)
        {
            gump = g_GumpManager.UpdateContent(containerSerial, 0, GT_CONTAINER);
            if (gump != nullptr && gump->GumpType == GT_CONTAINER)
            {
                ((CGumpContainer *)gump)->UpdateItemCoordinates(obj);
                g_GumpManager.UpdateContent(0, 0, GT_RESOURCETRACKER);
            }
        }
        if (gump != nullptr && !container->NPC)
        {
            ((CGameItem *)container)->Opened = true;
        }
    }

    CGameObject *top = container->GetTopObject();
    if (top != nullptr)
    {
        top = top->FindSecureTradeBox();
        if (top != nullptr)
        {
            g_GumpManager.UpdateContent(0, top->Serial, GT_TRADE);
        }
    }

#if defined(XUO_ASSISTANT)
    if (!obj->NPC && !container->NPC)
    {
        const bool isContainer =
            obj->GetStaticData() != nullptr && obj->IsContainer() && !obj->IsCorpse();
        xuoassist::ItemCounters_OnContainerChanged(
            containerSerial, obj->Serial, obj->Graphic, obj->Color, isContainer, false);
    }
    if (wasInPlayerInventory ||
        (!container->NPC && IsPlayerOwnedContainer(static_cast<const CGameItem *>(container))))
    {
        xuoassist::PlayerInventory_MarkDirty();
    }
#endif
}

void CGameWorld::UpdateContainedItem(
    uint32_t serial,
    uint16_t graphic,
    uint8_t graphicIncrement,
    uint16_t count,
    int x,
    int y,
    int containerSerial,
    uint16_t color)
{
    const uint32_t targetContainerSerial = static_cast<uint32_t>(containerSerial);
    if (serial == 0u || serial == targetContainerSerial)
    {
        return;
    }

    if (g_ObjectInHand.Serial == serial && g_ObjectInHand.Dropped)
    {
        g_ObjectInHand.Clear();
    }

    // GetWorldItem will try to find and if it can't find, it will create a new game object
    // FindWorldObject will just try to find and return null.
    // So if we're updating an item inside a container (the server said so), the container
    // must exist. If it does not exist, we create it right here.
    CGameObject *container = g_World->GetWorldItem(targetContainerSerial);
    CGameObject *obj = FindWorldObject(serial);
    assert(container && !container->NPC && "container should not be a mobile - please report this");
    if (container == nullptr || container->NPC)
    {
        return;
    }

    // Guard against cyclic reparenting (e.g. placing a parent bag inside its own descendant).
    if (obj != nullptr && IsAncestorOf(serial, targetContainerSerial))
    {
        Warning(
            Client,
            "ignoring cyclic container move item:0x%08X -> container:0x%08X",
            serial,
            targetContainerSerial);
        return;
    }

    const bool expectItem = (serial & 0x40000000u) != 0u;
    if (obj != nullptr)
    {
        // Preserve existing CGameItem nodes (including synced nested sub-bag children
        // and ContentsSynced!) rather than deleting & recreating them on 0x3C / 0x25.
        const bool kindMismatch = (expectItem && obj->NPC) || (!expectItem && !obj->NPC);
        if (kindMismatch)
        {
            RemoveObject(obj);
            obj = nullptr;
        }
        else if (!obj->NPC)
        {
            CGameItem *existingItem = static_cast<CGameItem *>(obj);
            if (existingItem->MultiBody)
            {
                existingItem->ClearMultiItems();
                existingItem->MultiBody = false;
            }
            if (existingItem->Dragged)
            {
                g_GumpManager.CloseGump(serial, 0, GT_DRAG);
                existingItem->Dragged = false;
            }
            // Unequipping an item from paperdoll into a non-corpse container must clear its worn layer.
            if (!container->IsCorpse())
            {
                existingItem->Layer = OL_NONE;
            }
        }
    }

    if (obj == nullptr)
    {
        if (expectItem)
        {
            obj = GetWorldItem(serial);
        }
        else
        {
            obj = GetWorldCharacter(serial);
        }
    }

    if (obj == nullptr)
    {
        Warning(Client, "could not find/create object serial:%08x", serial);
        return;
    }

    obj->MapIndex = g_CurrentMap;
    obj->Graphic = static_cast<uint16_t>(graphic + graphicIncrement);
    obj->OnGraphicChange();
    obj->Color = g_ColorManager.FixColor(color, (color & 0x8000));
    if (count == 0u)
    {
        count = 1;
    }
    obj->Count = count;
    obj->SetZ(0);
    UpdateItemInContainer(obj, container, x, y);
    MoveToTop(obj);
#if defined(XUO_ASSISTANT)
    if (!obj->NPC)
    {
        xuoassist::g_TradeManager.ObserveFirstOffer(targetContainerSerial, obj->Graphic);
    }
#endif

    Info(
        Client,
        "\t|0x%08X<0x%08X:%04X*%d (%d,%d) %04X",
        targetContainerSerial,
        serial,
        graphic + graphicIncrement,
        count,
        x,
        y,
        color);
}

void CGameWorld::Dump(uint8_t tCount, uint32_t serial)
{
    Info(Client, "world dump:");

    CGameObject *obj = m_Items;

    if (serial != 0xFFFFFFFF)
    {
        obj = FindWorldObject(serial);
        if (obj != nullptr)
        {
            obj = (CGameObject *)obj->m_Items;
        }
    }

    while (obj != nullptr)
    {
        if (obj->Container == serial)
        {
            if (obj->Serial == g_Player->Serial)
            {
                Info(Client, "---Player---");
            }

            for (int i = 0; i < tCount; i++)
            {
                Info(Client, "\t");
            }

            Info(
                Client,
                "%s%08X:%04X[%04X](%%02X)*%i\tin 0x%08X XYZ=%i,%i,%i on Map %i",
                (obj->NPC ? "NPC: " : "Item: "),
                obj->Serial,
                obj->Graphic,
                obj->Color,
                /*obj->Layer,*/ obj->Count,
                obj->Container,
                obj->GetX(),
                obj->GetY(),
                obj->GetZ(),
                obj->MapIndex);

            if (obj->m_Items != nullptr)
            {
                Dump(tCount + 1, obj->Container);
            }
        }

        obj = (CGameObject *)obj->m_Next;
    }
}
