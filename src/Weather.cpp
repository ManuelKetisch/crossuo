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
#if defined(XUO_SDL_GPU)
#include "Renderer/GPU/HD2DGpuPipelines.h"
#include "Renderer/GPU/GpuParticleCompute.h"
#endif
#include "CrossUO.h"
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
    MothSpawnAccum = 0.0f;
    SmokeSpawnAccum = 0.0f;
    CandleSpawnAccum = 0.0f;
    ArcaneSpawnAccum = 0.0f;
    HasLastCamOrigin = false;
    LastCamOriginX = 0.0f;
    LastCamOriginY = 0.0f;
    FixtureEmitSeq = 0u;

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

    // Smooth-camera world-space lock for persistent fixture particles (keeps orbiting moths,
    // embers, heat wisps, and moongate motes rock-solid on their fixtures while walking/running).
    size_t lightCount = 0;
    const HD2DPointLight *lights = HD2DLighting_GetLights(&lightCount);
    {
        float camOriginX = float(g_RenderBounds.WindowDrawOffsetX);
        float camOriginY = float(g_RenderBounds.WindowDrawOffsetY);
        if (lights != nullptr && lightCount > 0u)
        {
            // Recover exact sub-pixel smooth camera origin from any static world light
            // (static light satisfies screen == (worldPx - WindowDrawOffset) + smoothCamFrac).
            for (size_t i = 0u; i < lightCount; ++i)
            {
                const HD2DPointLight &lt = lights[i];
                if (lt.kind != HD2DLightKind_World)
                {
                    continue;
                }
                const float worldPxX = float((int(lt.worldX) - int(lt.worldY)) * 22);
                const float worldPxY =
                    float((int(lt.worldX) + int(lt.worldY)) * 22 - int(lt.worldZ) * 4);
                const float candX = worldPxX - lt.screenX;
                const float candY = worldPxY - lt.screenY;
                if (fabsf(candX - camOriginX) <= 1.5f && fabsf(candY - camOriginY) <= 1.5f)
                {
                    camOriginX = candX;
                    camOriginY = candY;
                    break;
                }
            }
        }
        if (HasLastCamOrigin)
        {
            const float dCamX = camOriginX - LastCamOriginX;
            const float dCamY = camOriginY - LastCamOriginY;
            if (fabsf(dCamX) + fabsf(dCamY) > 240.0f)
            {
                hd2d_particles_pool_clear_world_pinned(pool);
            }
            else if (fabsf(dCamX) > 1e-5f || fabsf(dCamY) > 1e-5f)
            {
                hd2d_particles_pool_shift_world(pool, -dCamX, -dCamY);
            }
        }
        LastCamOriginX = camOriginX;
        LastCamOriginY = camOriginY;
        HasLastCamOrigin = true;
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

    // 2. Fixture-accurate world VFX (orbiting lantern moths on glass lampposts, velocity-stretched
    //    incandescent fire embers + rising heat wisps on torches/braziers/campfires/fireplaces,
    //    serene wick micro-motes on candles, and diamond arcane motes on moongates/fields).
    //    On Tier B Metal, MOD-042 GpuParticleCompute renders these directly in Stage 7 into linear
    //    HDR tierBLitColorTex AFTER DeferredPbrLighting with D32_FLOAT occlusion — skip 2D duplicates.
    bool tierBGpuParticlesActive = false;
#if defined(XUO_SDL_GPU)
    if (HD2DGpuPipelines_GetActiveRendererTier() == kDioramaRendererTierB_Diorama)
    {
        GpuParticleCompute *gpuP = HD2DGpuPipelines_GetGpuParticleCompute();
        tierBGpuParticlesActive = (gpuP != nullptr && gpuP->IsInitialized() && gpuP->IsAllocated());
    }
#endif
    if (tierBGpuParticlesActive)
    {
        hd2d_particles_pool_clear_world_pinned(pool);
    }
    else if (lights != nullptr && lightCount > 0u)
    {
        static constexpr size_t kMaxCat = 64u;
        size_t lanternIdx[kMaxCat];
        size_t fireIdx[kMaxCat];
        size_t candleIdx[kMaxCat];
        size_t arcaneIdx[kMaxCat];
        hd2d_fixture_anchor_t lanternAnc[kMaxCat];
        hd2d_fixture_anchor_t fireAnc[kMaxCat];
        hd2d_fixture_anchor_t candleAnc[kMaxCat];
        hd2d_fixture_anchor_t arcaneAnc[kMaxCat];
        size_t lanternCount = 0u;
        size_t fireCount = 0u;
        size_t candleCount = 0u;
        size_t arcaneCount = 0u;

        for (size_t i = 0u; i < lightCount; ++i)
        {
            const HD2DPointLight &lt = lights[i];
            if (lt.kind != HD2DLightKind_World)
            {
                continue;
            }
            const CSize dims = (lt.graphic != 0u) ? g_Game.GetStaticArtDimension(lt.graphic) : CSize();
            const hd2d_fixture_anchor_t anc = hd2d_particles_resolve_fixture_anchor(
                lt.graphic, lt.lightId, lt.kind, float(dims.Width), float(dims.Height));
            if (anc.archetype == HD2D_FIXTURE_NONE)
            {
                continue;
            }
            const float ax = lt.screenX + anc.offset_x;
            const float ay = lt.screenY + anc.offset_y;
            if (ax < ortho.left - 48.0f || ax > ortho.right + 48.0f ||
                ay < ortho.top - 48.0f || ay > ortho.bottom + 48.0f)
            {
                continue;
            }
            if (anc.archetype == HD2D_FIXTURE_ENCLOSED_LANTERN && lanternCount < kMaxCat)
            {
                lanternIdx[lanternCount] = i;
                lanternAnc[lanternCount] = anc;
                ++lanternCount;
            }
            else if (anc.archetype == HD2D_FIXTURE_OPEN_FIRE && fireCount < kMaxCat)
            {
                fireIdx[fireCount] = i;
                fireAnc[fireCount] = anc;
                ++fireCount;
            }
            else if (anc.archetype == HD2D_FIXTURE_CANDLE && candleCount < kMaxCat)
            {
                candleIdx[candleCount] = i;
                candleAnc[candleCount] = anc;
                ++candleCount;
            }
            else if (anc.archetype == HD2D_FIXTURE_ARCANE_PORTAL && arcaneCount < kMaxCat)
            {
                arcaneIdx[arcaneCount] = i;
                arcaneAnc[arcaneCount] = anc;
                ++arcaneCount;
            }
        }

        ++FixtureEmitSeq;

        // 2a. Enclosed glass street lampposts & hanging lanterns -> orbiting nocturnal lantern moths.
        if (lanternCount > 0u)
        {
            const float mothRate = (lanternCount > 8u) ? 14.0f : (float(lanternCount) * 1.75f);
            MothSpawnAccum += dt * mothRate;
            int toSpawn = int(MothSpawnAccum);
            if (toSpawn > 4)
            {
                toSpawn = 4;
            }
            MothSpawnAccum -= float(toSpawn);

            for (int m = 0; m < toSpawn; ++m)
            {
                const size_t pick = (FixtureEmitSeq + size_t(m) * 7u) % lanternCount;
                const HD2DPointLight &lt = lights[lanternIdx[pick]];
                const hd2d_fixture_anchor_t &anc = lanternAnc[pick];
                const float rScale = anc.is_compact ? 0.62f : 1.0f;
                const float rx = (6.5f + float(RandomInt(80)) * 0.1f) * rScale;
                const float ry = (3.2f + float(RandomInt(44)) * 0.1f) * rScale;
                const float dir = (RandomInt(2) == 0) ? -1.0f : 1.0f;
                const float omega = dir * (1.55f + float(RandomInt(155)) * 0.01f);
                const float phi = float(RandomInt(360)) * 0.017453292f;
                const float phiY = (phi > 3.1415926f) ? (phi * 2.0f) : (phi + 0.52f);

                hd2d_particle_t moth = {};
                moth.x = lt.screenX + anc.offset_x + rx * cosf(phi);
                moth.y = lt.screenY + anc.offset_y + ry * sinf(phiY);
                moth.vx = -rx * omega * sinf(phi);
                moth.vy = ry * omega * cosf(phiY);
                moth.ax = rx;
                moth.ay = ry;
                moth.wobble = omega;
                moth.phase = phi;
                const float sz = (1.5f + float(RandomInt(11)) * 0.09f) * (anc.is_compact ? 0.85f : 1.0f);
                moth.size_x = sz * 1.30f;
                moth.size_y = sz * 0.95f;
                moth.r = 1.45f;
                moth.g = 1.32f;
                moth.b = 0.96f;
                moth.a = 0.86f;
                moth.age = 0.0f;
                moth.lifetime = 2.4f + float(RandomInt(180)) * 0.01f;
                moth.kind = uint8_t(HD2D_PARTICLE_LANTERN_MOTH);
                moth.flags = HD2D_PARTICLE_FLAG_WORLD_PINNED | HD2D_PARTICLE_FLAG_ORBITAL |
                             HD2D_PARTICLE_FLAG_ORIENT_VEL;
                hd2d_particles_pool_spawn(pool, &moth);
            }
        }

        // 2b. Open fire fixtures -> velocity-stretched blackbody ember sparks + soft rising heat wisps.
        if (fireCount > 0u)
        {
            const float emberRate = (fireCount > 8u) ? 24.0f : (float(fireCount) * 3.4f);
            EmberSpawnAccum += dt * emberRate;
            int embersToSpawn = int(EmberSpawnAccum);
            if (embersToSpawn > 5)
            {
                embersToSpawn = 5;
            }
            EmberSpawnAccum -= float(embersToSpawn);

            for (int e = 0; e < embersToSpawn; ++e)
            {
                const size_t pick = (FixtureEmitSeq + size_t(e) * 5u) % fireCount;
                const HD2DPointLight &lt = lights[fireIdx[pick]];
                const hd2d_fixture_anchor_t &anc = fireAnc[pick];

                hd2d_particle_t ember = {};
                const float rx = (float(RandomInt(201)) * 0.01f - 1.0f) * anc.spawn_radius_x;
                const float ry = (float(RandomInt(201)) * 0.01f - 1.0f) * anc.spawn_radius_y;
                ember.x = lt.screenX + anc.offset_x + rx;
                ember.y = lt.screenY + anc.offset_y + ry;
                ember.vx = float(RandomInt(33) - 16);
                ember.vy = -float(26 + RandomInt(40)) * (anc.is_compact ? 0.80f : 1.0f);
                ember.ay = -14.0f;
                ember.size_x = 0.95f + float(RandomInt(8)) * 0.08f;
                ember.size_y = 2.2f + float(RandomInt(14)) * 0.12f;
                ember.r = 1.95f;
                ember.g = 1.45f;
                ember.b = 0.65f;
                ember.a = 0.92f;
                ember.age = 0.0f;
                ember.lifetime = 0.55f + float(RandomInt(70)) * 0.01f;
                ember.phase = float(RandomInt(360)) * 0.017453292f;
                ember.wobble = 14.0f + float(RandomInt(12));
                ember.drag = 0.72f;
                ember.kind = uint8_t(HD2D_PARTICLE_EMBER);
                ember.flags = HD2D_PARTICLE_FLAG_WORLD_PINNED | HD2D_PARTICLE_FLAG_ORIENT_VEL;
                hd2d_particles_pool_spawn(pool, &ember);
            }

            const float smokeRate = (fireCount > 8u) ? 9.5f : (float(fireCount) * 1.35f);
            SmokeSpawnAccum += dt * smokeRate;
            int wisps = int(SmokeSpawnAccum);
            if (wisps > 2)
            {
                wisps = 2;
            }
            SmokeSpawnAccum -= float(wisps);

            for (int w = 0; w < wisps; ++w)
            {
                const size_t pick = (FixtureEmitSeq + size_t(w) * 11u) % fireCount;
                const HD2DPointLight &lt = lights[fireIdx[pick]];
                const hd2d_fixture_anchor_t &anc = fireAnc[pick];

                hd2d_particle_t wisp = {};
                const float rx = (float(RandomInt(201)) * 0.01f - 1.0f) * anc.spawn_radius_x * 0.7f;
                wisp.x = lt.screenX + anc.offset_x + rx;
                wisp.y = lt.screenY + anc.offset_y - 3.0f - float(RandomInt(4));
                wisp.vx = float(RandomInt(13) - 6);
                wisp.vy = -float(12 + RandomInt(11));
                wisp.ay = -6.0f;
                const float sz = anc.is_compact ? (2.6f + float(RandomInt(12)) * 0.1f)
                                                : (3.6f + float(RandomInt(16)) * 0.1f);
                wisp.size_x = sz;
                wisp.size_y = sz;
                wisp.r = 0.52f;
                wisp.g = 0.40f;
                wisp.b = 0.30f;
                wisp.a = anc.is_compact ? 0.09f : 0.13f;
                wisp.age = 0.0f;
                wisp.lifetime = 1.25f + float(RandomInt(90)) * 0.01f;
                wisp.phase = float(RandomInt(360)) * 0.017453292f;
                wisp.wobble = 9.0f + float(RandomInt(6));
                wisp.drag = 0.55f;
                wisp.kind = uint8_t(HD2D_PARTICLE_HEAT_SMOKE);
                wisp.flags = HD2D_PARTICLE_FLAG_WORLD_PINNED | HD2D_PARTICLE_FLAG_EXPAND;
                hd2d_particles_pool_spawn(pool, &wisp);
            }
        }

        // 2c. Candles & candelabras -> minimal serene warm micro-mote right at the wick.
        if (candleCount > 0u)
        {
            const float cRate = (candleCount > 10u) ? 7.0f : (float(candleCount) * 0.85f);
            CandleSpawnAccum += dt * cRate;
            int motes = int(CandleSpawnAccum);
            if (motes > 2)
            {
                motes = 2;
            }
            CandleSpawnAccum -= float(motes);

            for (int c = 0; c < motes; ++c)
            {
                const size_t pick = (FixtureEmitSeq + size_t(c) * 3u) % candleCount;
                const HD2DPointLight &lt = lights[candleIdx[pick]];
                const hd2d_fixture_anchor_t &anc = candleAnc[pick];

                hd2d_particle_t cm = {};
                cm.x = lt.screenX + anc.offset_x + (float(RandomInt(201)) * 0.01f - 1.0f) * anc.spawn_radius_x;
                cm.y = lt.screenY + anc.offset_y + (float(RandomInt(101)) * 0.01f - 0.5f) * anc.spawn_radius_y;
                cm.vx = float(RandomInt(7) - 3);
                cm.vy = -float(8 + RandomInt(9));
                const float sz = 0.9f + float(RandomInt(7)) * 0.08f;
                cm.size_x = sz;
                cm.size_y = sz;
                cm.r = 1.55f;
                cm.g = 1.25f;
                cm.b = 0.65f;
                cm.a = 0.58f;
                cm.age = 0.0f;
                cm.lifetime = 0.50f + float(RandomInt(45)) * 0.01f;
                cm.phase = float(RandomInt(360)) * 0.017453292f;
                cm.wobble = 3.5f;
                cm.drag = 1.20f;
                cm.kind = uint8_t(HD2D_PARTICLE_CANDLE_SHIMMER);
                cm.flags = HD2D_PARTICLE_FLAG_WORLD_PINNED;
                hd2d_particles_pool_spawn(pool, &cm);
            }
        }

        // 2d. Arcane moongates & magical fields -> upward-spiraling diamond-spark spectral motes.
        if (arcaneCount > 0u)
        {
            const float aRate = (arcaneCount > 6u) ? 20.0f : (float(arcaneCount) * 4.5f);
            ArcaneSpawnAccum += dt * aRate;
            int awisps = int(ArcaneSpawnAccum);
            if (awisps > 4)
            {
                awisps = 4;
            }
            ArcaneSpawnAccum -= float(awisps);

            for (int a = 0; a < awisps; ++a)
            {
                const size_t pick = (FixtureEmitSeq + size_t(a) * 9u) % arcaneCount;
                const HD2DPointLight &lt = lights[arcaneIdx[pick]];
                const hd2d_fixture_anchor_t &anc = arcaneAnc[pick];

                const float ang = float(RandomInt(360)) * 0.017453292f;
                const bool goldAccent = (RandomInt(5) == 0);
                hd2d_particle_t am = {};
                am.x = lt.screenX + anc.offset_x + cosf(ang) * (2.0f + float(RandomInt(int(anc.spawn_radius_x))));
                am.y = lt.screenY + anc.offset_y + (float(RandomInt(201)) * 0.01f - 1.0f) * anc.spawn_radius_y;
                am.vx = -sinf(ang) * float(8 + RandomInt(12));
                am.vy = -float(16 + RandomInt(20));
                am.ay = -10.0f;
                const float sz = 1.6f + float(RandomInt(12)) * 0.11f;
                am.size_x = sz;
                am.size_y = sz;
                am.r = goldAccent ? 1.85f : (lt.r * 1.65f + 0.35f);
                am.g = goldAccent ? 1.70f : (lt.g * 1.65f + 0.35f);
                am.b = goldAccent ? 1.05f : (lt.b * 1.65f + 0.35f);
                am.a = 0.88f;
                am.age = 0.0f;
                am.lifetime = 0.95f + float(RandomInt(85)) * 0.01f;
                am.phase = ang;
                am.wobble = 14.0f;
                am.drag = 0.60f;
                am.kind = uint8_t(HD2D_PARTICLE_ARCANE_MOTE);
                am.flags = HD2D_PARTICLE_FLAG_WORLD_PINNED;
                hd2d_particles_pool_spawn(pool, &am);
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
