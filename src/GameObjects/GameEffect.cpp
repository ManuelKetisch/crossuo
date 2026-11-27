// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include "GameEffect.h"
#include "GameEffectMoving.h"
#include "GameWorld.h"
#include "GameCharacter.h"
#include <cstdint>
#include <xuocore/uodata.h>
#include "../CrossUO.h"
#include "../Misc.h"
#include "../Managers/EffectManager.h"
#include "../ScreenStages/GameScreen.h"
#include "../Utility/PerfMarker.h"
#include "../Renderer/RenderAPI.h"
#include "../Renderer/HD2DPassHost.h"
#include "../Renderer/HD2DLighting.h"
#include <external/gfx/hd2d_particles.h>
#include <cmath>
#include "RenderWorldObject.h"

namespace {

struct HD2DEffectSparkSlot
{
    uintptr_t key;
    uint32_t lastTick;
};

HD2DEffectSparkSlot s_effectSparkSlots[64] = {};

void SpawnHD2DSpellSparks(const CGameEffect *effect, int screenX, int screenY, bool isMovingTrail)
{
    if (!HD2DPassHost_IsActive() || effect == nullptr || effect->EffectType == EF_DRAG)
    {
        return;
    }

    const uint16_t gfx = const_cast<CGameEffect *>(effect)->GetCurrentGraphic();
    const HD2DLightClassification cls =
        HD2DLighting_ClassifySpellEffect(gfx, effect->Color, uint8_t(effect->EffectType));
    if (!cls.isEmissive)
    {
        return;
    }

    const uintptr_t key = reinterpret_cast<uintptr_t>(effect);
    const size_t slotIdx = (key >> 4) & 63u;
    const uint32_t minIntervalMs = isMovingTrail ? 28u : 45u;
    if (s_effectSparkSlots[slotIdx].key == key &&
        g_Ticks >= s_effectSparkSlots[slotIdx].lastTick &&
        (g_Ticks - s_effectSparkSlots[slotIdx].lastTick) < minIntervalMs)
    {
        return;
    }
    s_effectSparkSlots[slotIdx].key = key;
    s_effectSparkSlots[slotIdx].lastTick = g_Ticks;

    hd2d_particle_pool_t *pool = hd2d_particles_global_pool();
    const int sparkCount = isMovingTrail ? 2 : 3;
    const float hdrGain = (effect->EffectType == EF_LIGHTING) ? 1.85f : 1.55f;
    const float hdrR = cls.r * hdrGain;
    const float hdrG = cls.g * hdrGain;
    const float hdrB = cls.b * hdrGain;

    for (int i = 0; i < sparkCount; ++i)
    {
        const float angle = float(RandomInt(360)) * 0.017453292f;
        const float speed = isMovingTrail ? float(18 + RandomInt(34)) : float(24 + RandomInt(56));
        hd2d_particle_t sp = {};
        sp.x = float(screenX) + float(RandomInt(11) - 5);
        sp.y = float(screenY) + float(RandomInt(11) - 5);
        sp.vx = cosf(angle) * speed;
        sp.vy = sinf(angle) * speed - (isMovingTrail ? 6.0f : 16.0f);
        sp.ay = isMovingTrail ? 22.0f : 38.0f;
        sp.size_x = isMovingTrail ? 1.8f : 2.1f;
        sp.size_y = isMovingTrail ? 4.2f : 5.2f;
        sp.r = hdrR;
        sp.g = hdrG;
        sp.b = hdrB;
        sp.a = 0.85f;
        sp.age = 0.0f;
        sp.lifetime = isMovingTrail ? (0.18f + float(RandomInt(14)) * 0.01f)
                                    : (0.24f + float(RandomInt(20)) * 0.01f);
        sp.drag = 2.6f;
        sp.kind = uint8_t(HD2D_PARTICLE_SPELL_SPARK);
        sp.flags = HD2D_PARTICLE_FLAG_ORIENT_VEL;
        hd2d_particles_pool_spawn(pool, &sp);
    }
}

} // namespace

CGameEffect::CGameEffect()
    : CRenderWorldObject(ROT_EFFECT, 0, 0, 0, 0, 0, 0)
{
}

CGameEffect::~CGameEffect()
= default;

void CGameEffect::Draw(int x, int y)
{
    ScopedPerfMarker(__FUNCTION__);

    g_RenderedObjectsCountInGameWindow++;

    uint16_t objGraphic = GetCurrentGraphic();

    ApplyRenderMode();

    if (EffectType == EF_MOVING)
    {
        CGameEffectMoving *moving = (CGameEffectMoving *)this;

        int drawEffectX = x + moving->OffsetX;
        int drawEffectY = y + moving->OffsetY + moving->OffsetZ;

        if (moving->FixedDirection)
        {
            g_Game.DrawStaticArt(objGraphic, Color, drawEffectX, drawEffectY);
        }
        else
        {
            g_Game.DrawStaticArtRotated(objGraphic, Color, drawEffectX, drawEffectY, moving->Angle);
        }

        if (HD2DPassHost_IsActive())
        {
            g_GameScreen.AddEffectLight(this, drawEffectX, drawEffectY);
            SpawnHD2DSpellSparks(this, drawEffectX, drawEffectY, true);
        }
    }
    else if (EffectType == EF_DRAG)
    {
        CGameEffectDrag *dragEffect = (CGameEffectDrag *)this;

        g_Game.DrawStaticArt(Graphic, Color, x - dragEffect->OffsetX, y - dragEffect->OffsetY);
    }
    else
    {
        g_Game.DrawStaticArt(objGraphic, Color, x, y);

        if (HD2DPassHost_IsActive())
        {
            g_GameScreen.AddEffectLight(this, x, y);
            SpawnHD2DSpellSparks(this, x, y, false);
        }
    }

    RemoveRenderMode();
}

void CGameEffect::Update(CGameObject *parent)
{
    if (EffectType != EF_MOVING)
    {
        if (Duration < g_Ticks)
        {
            if (parent != nullptr)
            {
                parent->RemoveEffect(this);
            }
            else
            {
                g_EffectManager.RemoveEffect(this);
            }
        }
        else if (LastChangeFrameTime < g_Ticks)
        {
            LastChangeFrameTime = g_Ticks + Speed;

            if (EffectType == EF_LIGHTING)
            {
                AnimIndex++;

                if (AnimIndex >= 10)
                {
                    if (parent != nullptr)
                    {
                        parent->RemoveEffect(this);
                    }
                    else
                    {
                        g_EffectManager.RemoveEffect(this);
                    }
                }
            }
            else
            {
                CalculateCurrentGraphic();
            }
        }
    }
    else if (LastChangeFrameTime < g_Ticks)
    {
        LastChangeFrameTime = g_Ticks + Speed;

        CalculateCurrentGraphic();
    }
}

uint16_t CGameEffect::CalculateCurrentGraphic()
{
    uintptr_t addressAnimData = (uintptr_t)g_FileManager.m_AnimdataMul.Start;

    if (addressAnimData != 0u)
    {
        uint32_t addr = (Graphic * 68) + 4 * ((Graphic / 8) + 1);
        ANIM_DATA *pad = (ANIM_DATA *)(addressAnimData + addr);

        if (AnimIndex < (int)pad->FrameCount)
        {
            Increment = pad->FrameData[AnimIndex];
            AnimIndex++;
        }

        if (AnimIndex >= (int)pad->FrameCount)
        {
            AnimIndex = 0;
        }
    }

    return Graphic + Increment;
}

uint16_t CGameEffect::GetCurrentGraphic()
{
    return Graphic + Increment;
}

void CGameEffect::ApplyRenderMode() const
{
    SCOPED_GL_DEBUG_MARKER();
    if (HD2DPassHost_IsActive() &&
        (EffectType == EF_LIGHTING || EffectType == EF_STAY_AT_SOURCE))
    {
        CGameObject *owner = (g_World != nullptr) ? g_World->FindWorldObject(Serial) : nullptr;
        if (owner != nullptr)
        {
            int fxDrawX = owner->DrawX;
            int fxDrawY = owner->DrawY;
            if (owner->NPC)
            {
                CGameCharacter *gc = owner->GameCharacterPtr();
                if (gc != nullptr)
                {
                    fxDrawX += gc->OffsetX;
                    fxDrawY += gc->OffsetY - int(gc->OffsetZ) - 18;
                }
            }
            g_GameScreen.AddEffectLight(const_cast<CGameEffect *>(this), fxDrawX, fxDrawY);
            SpawnHD2DSpellSparks(this, fxDrawX, fxDrawY, false);
        }
    }
    switch (RenderMode)
    {
        case 1: //ok
        {
            RenderAdd_SetBlend(
                g_renderCmdList,
                BlendStateCmd{ BlendFactor::BlendFactor_Zero, BlendFactor::BlendFactor_SrcColor });
            break;
        }
        case 2: //ok
        case 3: //ok
        {
            RenderAdd_SetBlend(
                g_renderCmdList,
                BlendStateCmd{ BlendFactor::BlendFactor_One, BlendFactor::BlendFactor_One });
            break;
        }
        case 4: //?
        {
            RenderAdd_SetBlend(
                g_renderCmdList,
                BlendStateCmd{ BlendFactor::BlendFactor_DstColor,
                               BlendFactor::BlendFactor_OneMinusSrcAlpha });
            break;
        }
        case 5: //?
        {
            RenderAdd_SetBlend(
                g_renderCmdList,
                BlendStateCmd{ BlendFactor::BlendFactor_DstColor,
                               BlendFactor::BlendFactor_SrcColor });
            break;
        }
        case 6: //ok
        {
            RenderAdd_SetBlend(
                g_renderCmdList,
                BlendStateCmd{ BlendFactor::BlendFactor_SrcColor,
                               BlendFactor::BlendFactor_OneMinusSrcColor,
                               BlendEquation::BlendEquation_ReverseSubtract });
            break;
        }
        default:
            break;
    }
}

void CGameEffect::RemoveRenderMode() const
{
    switch (RenderMode)
    {
        case 1: //ok
        case 2: //ok
        case 3: //ok
        case 4:
        case 5:
        {
            RenderAdd_DisableBlend(g_renderCmdList);
            break;
        }
        case 6: //ok
        {
            RenderAdd_DisableBlend(g_renderCmdList);
            break;
        }
        default:
            break;
    }
}
