// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include <cmath> // atan2f, powf, sinf, cosf, deg2radf
#include <cstdint>
#include "Globals.h"
#include "Weather.h"
#include "Managers/ConfigManager.h"
#include "Misc.h"
#include "Renderer/Debug/OGLDebugMarker.h"
#include "Renderer/RenderAPI.h"
#include "Renderer/RenderCommands.h"
#include "Renderer/HD2DPassHost.h"
#include "Renderer/HD2DLighting.h"
#include <external/gfx/hd2d_particles.h>
#include "GameObjects/GamePlayer.h"
#include "Utility/PerfMarker.h"
#include "ScreenStages/GameScreen.h"
#include "WeatherEffect.h"

CWeather g_Weather;

float SinOscillate(float freq, int range, uint32_t current_tick)
{
    //float anglef = int((current_tick / (1000.0f / 360.0f)) * freq) % 360;
    float anglef = (float)(int((current_tick / 2.7777f) * freq) % 360);
    return sinf(deg2radf(anglef)) * range;
}

CWeather::CWeather()
= default;

void CWeather::Reset()
{
    Type = 0;
    Count = 0;
    CurrentCount = 0;
    Temperature = 0;

    Wind = 0;
    WindTimer = 0;

    Timer = 0;
    LastAmbientTick = 0;
    DustSpawnAccum = 0.0f;
    EmberSpawnAccum = 0.0f;

    m_Effects.clear();
    hd2d_particles_pool_clear(hd2d_particles_global_pool());
}

void CWeather::Generate()
{
    LastTick = g_Ticks;

    if (Type == 0xFF || Type == 0xFE)
    {
        return;
    }

    int maxEffects =
        g_ConfigManager.GameWindowWidth * g_ConfigManager.GameWindowHeight / 7500 + Count;

    if (CurrentCount > maxEffects)
    {
        CurrentCount = 0;
        Count = 0;
        m_Effects.clear();
    }

    WindTimer = 0;

    while (CurrentCount < maxEffects)
    {
        CWeatherEffect effect;

        effect.X = (float)(RandomInt(g_ConfigManager.GameWindowWidth));
        effect.Y = (float)(RandomInt(g_ConfigManager.GameWindowHeight));

        m_Effects.push_back(effect);

        CurrentCount++;
    }
}

void CWeather::Draw(int x, int y)
{
    ScopedPerfMarker(__FUNCTION__);
    SCOPED_GL_DEBUG_MARKER_LABEL("Weather");

    if (HD2DPassHost_IsActive())
    {
        DrawHD2D(x, y);
        return;
    }

    bool removeEffects = false;

    if (Timer < g_Ticks)
    {
        //if (CurrentCount) Reset();
        if (CurrentCount == 0u)
        {
            return;
        }

        removeEffects = true;
    }
    else if (Type == 0xFF || Type == 0xFE)
    {
        return;
    }

    uint32_t passed = g_Ticks - LastTick;

    if (passed > 7000) // if too much time has passed since the previous simulation tick
    {
        LastTick = g_Ticks;
        passed = 25;
    }

    bool windChanged = false;

    if (WindTimer < g_Ticks)
    {
        if (WindTimer == 0u)
        {
            windChanged = true; // to set the initial values of the snowflakes
        }

        WindTimer = g_Ticks + (RandomIntMinMax(7, 13) * 1000);

        int8_t lastWind = Wind;

        Wind = RandomInt(4);

        if (RandomInt(2) != 0)
        {
            Wind *= (-1);
        }

        if (Wind < 0 && lastWind > 0)
        {
            Wind = 0;
        }
        else if (Wind > 0 && lastWind < 0)
        {
            Wind = 0;
        }

        if (lastWind != Wind)
        {
            windChanged = true;
        }
    }

    switch (Type)
    {
        case WT_RAIN:
        case WT_FIERCE_STORM:
        {
            RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorBlue });
            break;
        }
        case WT_SNOW:
        case WT_STORM:
        {
            RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });
            break;
        }
        default:
            break;
    }

    for (auto effect = m_Effects.begin(); effect != m_Effects.end();)
    {
        if ((effect->X > (g_ConfigManager.GameWindowWidth)) ||
            (effect->Y > (g_ConfigManager.GameWindowHeight)))
        {
            if (removeEffects)
            {
                effect = m_Effects.erase(effect);

                if (CurrentCount > 0)
                {
                    CurrentCount--;
                }
                else
                {
                    CurrentCount = 0;
                }

                continue;
            }

            effect->X = (float)(RandomInt(g_ConfigManager.GameWindowWidth));
            effect->Y = (float)(RandomInt(g_ConfigManager.GameWindowHeight));
        }

        switch (Type)
        {
            case WT_RAIN:
            {
                float scaleRatio = effect->ScaleRatio;
                effect->SpeedX = -4.5f - scaleRatio;
                effect->SpeedY = 5.0f + scaleRatio;
                break;
            }
            case WT_FIERCE_STORM:
            {
                effect->SpeedX = Wind;
                effect->SpeedY = 6.0f;
                break;
            }
            case WT_SNOW:
            case WT_STORM:
            {
                if (Type == WT_SNOW)
                {
                    effect->SpeedX = Wind;
                    effect->SpeedY = 1.0f;
                }
                else
                {
                    effect->SpeedX = (Wind * 1.5f);
                    effect->SpeedY = 1.5f;
                }

                if (windChanged)
                {
                    // compute the velocity angle in degrees
                    effect->SpeedAngle = rad2degf(atan2f(effect->SpeedX, effect->SpeedY));
                    // the numeric magnitude of the speed
                    effect->SpeedMagnitude =
                        sqrtf(powf(effect->SpeedX, 2) + powf(effect->SpeedY, 2));
                }

                float speed_angle = effect->SpeedAngle;
                float speed_magnitude = effect->SpeedMagnitude;

                // scaling coefficient (used to randomize the snow speed)
                speed_magnitude += effect->ScaleRatio;

                // the force ANGLE oscillates on a sine wave; the snowflake's ID() offsets the phase
                // any constant would do here, e.g. the snowflake's ordinal number
                speed_angle += SinOscillate(0.4f, 20, g_Ticks + effect->ID);

                // back-project onto the X/Y axes from the angle and the (scalar) magnitude
                effect->SpeedX = speed_magnitude * sinf(deg2radf(speed_angle));
                effect->SpeedY = speed_magnitude * cosf(deg2radf(speed_angle));

                break;
            }
            default:
                break;
        }

        float speedOffset = passed / SimulationRatio;

        switch (Type)
        {
            case WT_RAIN:
            case WT_FIERCE_STORM:
            {
                int oldX = (int)effect->X;
                int oldY = (int)effect->Y;

                float ofsx = (effect->SpeedX * speedOffset);
                float ofsy = (effect->SpeedY * speedOffset);

                effect->X += ofsx;
                effect->Y += ofsy;

                const float maxOffsetXY = 5.0f;

                if (ofsx >= maxOffsetXY)
                {
                    oldX = (int)(effect->X - maxOffsetXY);
                }
                else if (ofsx <= -maxOffsetXY)
                {
                    oldX = (int)(effect->X + maxOffsetXY);
                }

                if (ofsy >= maxOffsetXY)
                {
                    oldY = (int)(effect->Y - maxOffsetXY);
                }
                else if (ofsy <= -maxOffsetXY)
                {
                    oldY = (int)(effect->Y + maxOffsetXY);
                }

                RenderAdd_DrawLine(
                    g_renderCmdList,
                    DrawLineCmd{ x + oldX, y + oldY, x + (int)effect->X, y + (int)effect->Y });

                break;
            }
            case WT_SNOW:
            case WT_STORM:
            {
                effect->X += (effect->SpeedX * speedOffset);
                effect->Y += (effect->SpeedY * speedOffset);

                RenderAdd_DrawUntexturedQuad(
                    g_renderCmdList,
                    DrawUntexturedQuadCmd{ x + (int)effect->X, y + (int)effect->Y, 2, 2 });

                break;
            }
            default:
                break;
        }

        ++effect;
    }

    RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });
    LastTick = g_Ticks;
}

void CWeather::DrawHD2D(int x, int y)
{
    hd2d_particle_pool_t *pool = hd2d_particles_global_pool();

    uint32_t deltaMs = 16u;
    if (LastAmbientTick != 0u && g_Ticks >= LastAmbientTick)
    {
        deltaMs = g_Ticks - LastAmbientTick;
    }
    LastAmbientTick = g_Ticks;

    float dt = float(deltaMs) * 0.001f;
    if (dt > HD2D_PARTICLES_MAX_DT)
    {
        dt = HD2D_PARTICLES_MAX_DT;
    }

    hd2d_particles_pool_step(pool, dt);

    const int viewW = g_ConfigManager.GameWindowWidth;
    const int viewH = g_ConfigManager.GameWindowHeight;
    if (viewW <= 0 || viewH <= 0)
    {
        return;
    }

    const hd2d_particle_ortho_t ortho = hd2d_particles_compute_ortho(
        float(x), float(y), float(viewW), float(viewH), float(g_GlobalScale));
    const float orthoW = ortho.right - ortho.left;
    const float orthoH = ortho.bottom - ortho.top;
    const float invViewW = 1.0f / float(viewW);
    const float invViewH = 1.0f / float(viewH);
    const float sizeScale = (orthoW * invViewW > 0.25f) ? (orthoW * invViewW) : 0.25f;

    // 1. Subtle preset-motivated ambient dust / dungeon ash motes across zoomed ortho bounds.
    const int visualPreset = HD2DPassHost_GetVisualPreset();
    const bool inDungeon =
        (g_Player != nullptr) &&
        HD2DLighting_IsDungeonCoord(g_CurrentMap, g_Player->GetX(), g_Player->GetY());
    const bool darkAmbient = inDungeon || (g_LightLevel >= 14) || (visualPreset == 2);
    const float dustRate = darkAmbient ? 9.5f : 4.5f;
    DustSpawnAccum += dt * dustRate;
    int dustToSpawn = int(DustSpawnAccum);
    if (dustToSpawn > 4)
    {
        dustToSpawn = 4;
    }
    DustSpawnAccum -= float(dustToSpawn);

    for (int i = 0; i < dustToSpawn; ++i)
    {
        hd2d_particle_t mote = {};
        mote.x = ortho.left + (float(RandomInt(viewW)) * invViewW) * orthoW;
        mote.y = ortho.top + (float(RandomInt(viewH)) * invViewH) * orthoH;
        mote.vx = float(RandomInt(13) - 6) * sizeScale;
        mote.vy = (darkAmbient ? float(-5 - RandomInt(8)) : float(-3 - RandomInt(6))) * sizeScale;
        const float sz = (1.9f + float(RandomInt(18)) * 0.12f) * sizeScale;
        mote.size_x = sz;
        mote.size_y = sz;
        if (darkAmbient)
        {
            mote.r = 0.72f;
            mote.g = 0.66f;
            mote.b = 0.58f;
            mote.a = 0.22f;
        }
        else
        {
            mote.r = 0.92f;
            mote.g = 0.88f;
            mote.b = 0.76f;
            mote.a = 0.16f;
        }
        mote.age = 0.0f;
        mote.lifetime = 3.2f + float(RandomInt(22)) * 0.1f;
        mote.phase = float(RandomInt(360)) * 0.017453292f;
        mote.wobble = (6.0f + float(RandomInt(8))) * sizeScale;
        mote.kind = uint8_t(HD2D_PARTICLE_DUST_MOTE);
        mote.flags = HD2D_PARTICLE_FLAG_NONE;
        hd2d_particles_pool_spawn(pool, &mote);
    }

    // 2. Rising warm HDR embers near active flame/torch world light sources (world-pinned).
    size_t lightCount = 0;
    const HD2DPointLight *lights = HD2DLighting_GetLights(&lightCount);
    if (lights != nullptr && lightCount > 0)
    {
        size_t flameIndices[64];
        size_t flameCount = 0;
        for (size_t i = 0; i < lightCount && flameCount < 64u; ++i)
        {
            const HD2DPointLight &lt = lights[i];
            if (lt.kind == HD2DLightKind_World && lt.r > 0.72f && lt.g > 0.24f && lt.b < 0.48f &&
                lt.screenX >= ortho.left - 32.0f && lt.screenX <= ortho.right + 32.0f &&
                lt.screenY >= ortho.top - 32.0f && lt.screenY <= ortho.bottom + 32.0f)
            {
                flameIndices[flameCount++] = i;
            }
        }

        if (flameCount > 0)
        {
            const float emberRate = (flameCount > 6u) ? 16.0f : (float(flameCount) * 2.5f);
            EmberSpawnAccum += dt * emberRate;
            int embersToSpawn = int(EmberSpawnAccum);
            if (embersToSpawn > 4)
            {
                embersToSpawn = 4;
            }
            EmberSpawnAccum -= float(embersToSpawn);

            for (int e = 0; e < embersToSpawn; ++e)
            {
                const HD2DPointLight &lt = lights[flameIndices[size_t(RandomInt(int(flameCount)))]];
                hd2d_particle_t ember = {};
                ember.x = lt.screenX + float(RandomInt(15) - 7);
                ember.y = lt.screenY - 6.0f + float(RandomInt(7) - 3);
                ember.vx = float(RandomInt(15) - 7);
                ember.vy = float(-18 - RandomInt(18));
                ember.ay = -4.0f;
                const float sz = 2.0f + float(RandomInt(12)) * 0.12f;
                ember.size_x = sz;
                ember.size_y = sz;
                // Calibrated linear HDR gain (shader sRGB-encodes into Scene FBO so
                // pow(raw, 2.2) exceeds 1.15 Karis bloom threshold without hue shift).
                ember.r = lt.r * 1.55f;
                ember.g = lt.g * 1.45f;
                ember.b = lt.b * 1.25f;
                ember.a = 0.88f;
                ember.age = 0.0f;
                ember.lifetime = 0.75f + float(RandomInt(60)) * 0.01f;
                ember.phase = float(RandomInt(360)) * 0.017453292f;
                ember.wobble = 8.0f + float(RandomInt(9));
                ember.drag = 0.45f;
                ember.kind = uint8_t(HD2D_PARTICLE_EMBER);
                ember.flags = HD2D_PARTICLE_FLAG_NONE;
                hd2d_particles_pool_spawn(pool, &ember);
            }
        }
    }

    // 3. GPU-batched weather simulation (rain streaks + splash rings, parallax snow).
    bool removeEffects = false;
    if (Timer < g_Ticks)
    {
        if (CurrentCount == 0u)
        {
            LastTick = g_Ticks;
            return;
        }
        removeEffects = true;
    }
    else if (Type == 0xFF || Type == 0xFE)
    {
        LastTick = g_Ticks;
        return;
    }

    uint32_t passed = g_Ticks - LastTick;
    if (passed > 100u)
    {
        LastTick = g_Ticks;
        passed = 100u;
    }

    bool windChanged = false;
    if (WindTimer < g_Ticks)
    {
        if (WindTimer == 0u)
        {
            windChanged = true;
        }

        WindTimer = g_Ticks + (RandomIntMinMax(7, 13) * 1000);
        int8_t lastWind = Wind;
        Wind = RandomInt(4);
        if (RandomInt(2) != 0)
        {
            Wind *= (-1);
        }
        if ((Wind < 0 && lastWind > 0) || (Wind > 0 && lastWind < 0))
        {
            Wind = 0;
        }
        if (lastWind != Wind)
        {
            windChanged = true;
        }
    }

    const float speedOffset = float(passed) / SimulationRatio;

    for (auto effect = m_Effects.begin(); effect != m_Effects.end();)
    {
        if ((effect->X > float(viewW)) || (effect->Y > float(viewH)) ||
            (effect->X < -24.0f) || (effect->Y < -24.0f))
        {
            if (Type == WT_RAIN || Type == WT_FIERCE_STORM)
            {
                const float clampedX =
                    (effect->X < 0.0f) ? 0.0f : ((effect->X > float(viewW)) ? float(viewW) : effect->X);
                const float clampedY =
                    (effect->Y < 0.0f) ? 0.0f : ((effect->Y > float(viewH)) ? float(viewH) : effect->Y);
                const float splashX = ortho.left + (clampedX * invViewW) * orthoW;
                const float splashY = ortho.top + (clampedY * invViewH) * orthoH;
                hd2d_particles_pool_spawn_rain_splash(
                    pool, splashX, splashY, effect->DepthParallax * sizeScale);
            }

            if (removeEffects)
            {
                effect = m_Effects.erase(effect);
                if (CurrentCount > 0)
                {
                    CurrentCount--;
                }
                else
                {
                    CurrentCount = 0;
                }
                continue;
            }

            effect->X = float(RandomInt(viewW));
            effect->Y = float(RandomInt(viewH));
        }

        switch (Type)
        {
            case WT_RAIN:
            {
                const float scaleRatio = effect->ScaleRatio;
                effect->SpeedX = (-4.5f - scaleRatio) * effect->DepthParallax;
                effect->SpeedY = (5.0f + scaleRatio) * effect->DepthParallax;
                break;
            }
            case WT_FIERCE_STORM:
            {
                effect->SpeedX = float(Wind) * effect->DepthParallax;
                effect->SpeedY = 6.0f * effect->DepthParallax;
                break;
            }
            case WT_SNOW:
            case WT_STORM:
            {
                if (Type == WT_SNOW)
                {
                    effect->SpeedX = float(Wind);
                    effect->SpeedY = 1.0f;
                }
                else
                {
                    effect->SpeedX = float(Wind) * 1.5f;
                    effect->SpeedY = 1.5f;
                }

                if (windChanged)
                {
                    effect->SpeedAngle = rad2degf(atan2f(effect->SpeedX, effect->SpeedY));
                    effect->SpeedMagnitude =
                        sqrtf(effect->SpeedX * effect->SpeedX + effect->SpeedY * effect->SpeedY);
                }

                float speed_angle = effect->SpeedAngle;
                float speed_magnitude = (effect->SpeedMagnitude + effect->ScaleRatio) * effect->DepthParallax;
                speed_angle += SinOscillate(0.4f, 20, g_Ticks + effect->ID);

                effect->SpeedX = speed_magnitude * sinf(deg2radf(speed_angle));
                effect->SpeedY = speed_magnitude * cosf(deg2radf(speed_angle));
                break;
            }
            default:
                break;
        }

        effect->X += effect->SpeedX * speedOffset;
        effect->Y += effect->SpeedY * speedOffset;

        if (Type == WT_RAIN || Type == WT_FIERCE_STORM)
        {
            hd2d_particle_t drop = {};
            drop.x = ortho.left + (effect->X * invViewW) * orthoW;
            drop.y = ortho.top + (effect->Y * invViewH) * orthoH;
            drop.vx = effect->SpeedX * 26.0f;
            drop.vy = effect->SpeedY * 26.0f;
            drop.size_x = 1.15f * effect->DepthParallax * sizeScale;
            drop.size_y = (7.2f + effect->ScaleRatio * 3.8f) * effect->DepthParallax * sizeScale;
            drop.r = 0.74f;
            drop.g = 0.85f;
            drop.b = 0.98f;
            drop.a = 0.42f + 0.14f * effect->DepthParallax;
            drop.age = 0.5f;
            drop.lifetime = 1.0f;
            drop.kind = uint8_t(HD2D_PARTICLE_RAIN_STREAK);
            drop.flags = HD2D_PARTICLE_FLAG_TRANSIENT | HD2D_PARTICLE_FLAG_ORIENT_VEL;
            hd2d_particles_pool_spawn(pool, &drop);

            // Occasional play-plane ground splash ripple.
            if (RandomInt(100) < 2)
            {
                hd2d_particles_pool_spawn_rain_splash(
                    pool, drop.x, drop.y, effect->DepthParallax * 0.9f * sizeScale);
            }
        }
        else if (Type == WT_SNOW || Type == WT_STORM)
        {
            hd2d_particle_t flake = {};
            flake.x = ortho.left + (effect->X * invViewW) * orthoW;
            flake.y = ortho.top + (effect->Y * invViewH) * orthoH;
            const float sz = 2.1f * effect->DepthParallax * sizeScale;
            flake.size_x = sz;
            flake.size_y = sz;
            flake.r = 0.94f;
            flake.g = 0.97f;
            flake.b = 1.00f;
            flake.a = 0.52f + 0.28f * effect->DepthParallax;
            flake.age = 0.5f;
            flake.lifetime = 1.0f;
            flake.kind = uint8_t(HD2D_PARTICLE_SNOW);
            flake.flags = HD2D_PARTICLE_FLAG_TRANSIENT;
            hd2d_particles_pool_spawn(pool, &flake);
        }

        ++effect;
    }

    LastTick = g_Ticks;
}

void CWeather::Earthquake(int duration, int magnitude)
{
    EarthquakeTimer = g_Ticks + (duration * 1000);
    g_GameScreen.EarthquakeMagnitude = magnitude;
}
