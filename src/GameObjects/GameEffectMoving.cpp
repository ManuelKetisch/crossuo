// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include <cmath> // atan2, sin, cos, sqrt
#include "GameEffectMoving.h"
#include "GameWorld.h"
#include "../ScreenStages/GameScreen.h"
#include "../Renderer/HD2DPassHost.h"
#include "../Renderer/HD2DLighting.h"
#include <external/gfx/hd2d_particles.h>
#include "../Managers/EffectManager.h"
#include "../Managers/MapManager.h"
#include "../GameObjects/GamePlayer.h"
#include "../Misc.h"
#include "Globals.h"

CGameEffectMoving::CGameEffectMoving()
= default;

CGameEffectMoving::~CGameEffectMoving()
= default;

void CGameEffectMoving::Update(CGameObject *parent)
{
    if (LastMoveTime > g_Ticks)
    {
        return;
    }

    LastMoveTime = g_Ticks + MoveDelay;

    CGameEffect::Update(parent);

    CGameObject *obj = g_World->FindWorldObject(DestSerial);

    if (obj != nullptr)
    {
        obj = obj->GetTopObject();

        if (obj != nullptr)
        {
            DestX = obj->GetX();
            DestY = obj->GetY();
            DestZ = obj->GetZ();
        }
    }

    int screenCenterX = g_RenderBounds.GameWindowCenterX;
    int screenCenterY = g_RenderBounds.GameWindowCenterY;

    int playerX = g_Player->GetX();
    int playerY = g_Player->GetY();

    int offsetX = m_X - playerX;
    int offsetY = m_Y - playerY;

    int drawX = screenCenterX + (offsetX - offsetY) * 22;
    int drawY = screenCenterY + (offsetX + offsetY) * 22;

    int realDrawX = drawX + OffsetX;
    int realDrawY = drawY + OffsetY;

    int offsetDestX = DestX - playerX;
    int offsetDestY = DestY - playerY;

    int drawDestX = screenCenterX + (offsetDestX - offsetDestY) * 22;
    int drawDestY = screenCenterY + (offsetDestX + offsetDestY) * 22;

    int deltaXY[2] = { abs(drawDestX - realDrawX), abs(drawDestY - realDrawY) };

    int x = 0;

    if (deltaXY[0] < deltaXY[1])
    {
        x = 1;

        int temp = deltaXY[0];

        deltaXY[0] = deltaXY[1];
        deltaXY[1] = temp;
    }

    int delta = deltaXY[0];
    int stepXY = 0;
    static const int effectSpeed = 5;
    int tempXY[2] = { effectSpeed /*m_Speed*/, 0 };

    for (int j = 0; j < effectSpeed /*m_Speed*/; j++)
    {
        stepXY += deltaXY[1];

        if (stepXY >= delta)
        {
            tempXY[1]++;

            stepXY -= deltaXY[0];
        }
    }

    if (realDrawX < drawDestX)
    {
        realDrawX += tempXY[x];

        if (realDrawX > drawDestX)
        {
            realDrawX = drawDestX;
        }
    }
    else
    {
        realDrawX -= tempXY[x];

        if (realDrawX < drawDestX)
        {
            realDrawX = drawDestX;
        }
    }

    if (realDrawY < drawDestY)
    {
        realDrawY += tempXY[(x + 1) % 2];

        if (realDrawY > drawDestY)
        {
            realDrawY = drawDestY;
        }
    }
    else
    {
        realDrawY -= tempXY[(x + 1) % 2];

        if (realDrawY < drawDestY)
        {
            realDrawY = drawDestY;
        }
    }

    int newOffsetX = (realDrawX - screenCenterX) / 22;
    int newOffsetY = (realDrawY - screenCenterY) / 22;

    int newCoordX = 0;
    int newCoordY = 0;

    TileOffsetOnMonitorToXY(newOffsetX, newOffsetY, newCoordX, newCoordY);

    int newX = playerX + newCoordX;
    int newY = playerY + newCoordY;

    if (newX == DestX && newY == DestY && m_Z == DestZ)
    {
        if (HD2DPassHost_IsActive())
        {
            const uint16_t impactGfx = GetCurrentGraphic();
            HD2DLighting_TriggerImpactFlash(
                int16_t(DestX), int16_t(DestY), int8_t(DestZ), impactGfx, Color, g_Ticks);

            const HD2DLightClassification cls =
                HD2DLighting_ClassifySpellEffect(impactGfx, Color, uint8_t(EF_STAY_AT_POS));
            if (cls.isEmissive)
            {
                const int impactScreenX = drawDestX;
                const int impactScreenY = drawDestY - int(DestZ) * 4;
                hd2d_particle_pool_t *pool = hd2d_particles_global_pool();
                const float hdrR = cls.r * 1.45f;
                const float hdrG = cls.g * 1.45f;
                const float hdrB = cls.b * 1.45f;
                for (int i = 0; i < 12; ++i)
                {
                    const float angle = (float(i) * 30.0f + float(RandomInt(22) - 11)) * 0.017453292f;
                    const float speed = float(36 + RandomInt(74));
                    const float ringR = 4.0f + float(RandomInt(6));
                    hd2d_particle_t sp = {};
                    sp.x = float(impactScreenX) + cosf(angle) * ringR;
                    sp.y = float(impactScreenY) + sinf(angle) * ringR;
                    sp.vx = cosf(angle) * speed;
                    sp.vy = sinf(angle) * speed - 18.0f;
                    sp.ay = 52.0f;
                    sp.size_x = 1.9f;
                    sp.size_y = 5.2f;
                    sp.r = hdrR;
                    sp.g = hdrG;
                    sp.b = hdrB;
                    sp.a = 0.72f;
                    sp.age = 0.0f;
                    sp.lifetime = 0.26f + float(RandomInt(22)) * 0.01f;
                    sp.drag = 3.4f;
                    sp.kind = uint8_t(HD2D_PARTICLE_SPELL_SPARK);
                    sp.flags = HD2D_PARTICLE_FLAG_ORIENT_VEL;
                    hd2d_particles_pool_spawn(pool, &sp);
                }
            }
        }

        if (Explode)
        {
            EFFECT_TYPE type = EF_STAY_AT_POS;

            if (g_World->FindWorldObject(Serial) != nullptr)
            {
                type = EF_STAY_AT_SOURCE;
            }

            m_Z = DestZ;
            g_EffectManager.CreateExplodeEffect(this, type);
        }

        g_EffectManager.RemoveEffect(this);
    }
    else
    {
        int newDrawX = screenCenterX + (newCoordX - newCoordY) * 22;
        int newDrawY = screenCenterY + (newCoordX + newCoordY) * 22;

        Changed = true;
        OffsetX = realDrawX - newDrawX;
        OffsetY = realDrawY - newDrawY;

        bool wantUpdateInRenderList = false;

        int countX = drawDestX - (newDrawX + OffsetX);
        int countY = drawDestY - (newDrawY + OffsetY);
        //int countY = drawDestY - (newDrawY + m_OffsetY + m_OffsetZ) - (m_DestZ - m_Z) * 4;

        if (m_Z != DestZ)
        {
            int stepsCountX = countX / (tempXY[x] + 1);
            int stepsCountY = countY / (tempXY[(x + 1) % 2] + 1);

            if (stepsCountX < stepsCountY)
            {
                stepsCountX = stepsCountY;
            }

            if (stepsCountX <= 0)
            {
                stepsCountX = 1;
            }

            int totalOffsetZ = 0;

            bool incZ = m_Z < DestZ;

            if (incZ)
            {
                totalOffsetZ = (DestZ - m_Z) * 4;
            }
            else
            {
                totalOffsetZ = (m_Z - DestZ) * 4;
            }

            totalOffsetZ /= stepsCountX;

            if (totalOffsetZ == 0)
            {
                totalOffsetZ = 1;
            }

            OffsetZ += totalOffsetZ;

            if (OffsetZ >= 4)
            {
                int countZ = 1; // m_OffsetZ / 4;

                if (incZ)
                {
                    m_Z += countZ;
                }
                else
                {
                    m_Z -= countZ;
                }

                if (m_Z == DestZ)
                {
                    OffsetZ = 0;
                }
                else
                {
                    OffsetZ %= 8;
                }
                //m_OffsetZ -= countZ * 4;

                wantUpdateInRenderList = true;
            }
        }

        countY -= OffsetZ + (DestZ - m_Z) * 4;

        Angle = 180.0f + (float)(atan2(countY, countX) * 57.295780); //180.0f / M_PI = 57.295780f

        if (m_X != newX || m_Y != newY)
        {
            m_X = newX;
            m_Y = newY;

            wantUpdateInRenderList = true;
        }

        if (wantUpdateInRenderList)
        {
            UpdateRealDrawCoordinates();

            g_MapManager.AddRender(this);
        }
    }
}
