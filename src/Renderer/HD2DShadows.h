// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "HD2DPassHost.h"

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// MOD-010: Stencil-Masked Directional Shadows, Ground Contact AO & Ambient
// Sprite Rim-Lighting (ADR-001a Option A).
//
// Pure C++14 solar/lunar direction, shadow quad projection, contact AO
// ellipse batching, static-flag filtering, and rim-lighting parameter math
// live alongside the GL3/GLES Pass 1b renderer so the math layer compiles
// and unit-tests standalone with zero GL or client dependencies.
// ---------------------------------------------------------------------------

constexpr size_t HD2D_MAX_SHADOW_CASTERS = 4096;
constexpr size_t HD2D_MAX_SHADOW_VERTICES = HD2D_MAX_SHADOW_CASTERS * 6u;

struct HD2DShadowContext
{
    int visualPreset = 0;           // 0=Classic, 1=HD2D_Diorama, 2=Gothic_Chiaroscuro
    uint8_t serverHour = 12;        // g_ServerTimeHour (0..23)
    uint8_t serverMinute = 0;       // g_ServerTimeMinute (0..59)
    uint8_t lightLevel = 0;         // g_LightLevel (0=daylight .. 30=pitch dark)
    uint8_t personalLightLevel = 0; // g_PersonalLightLevel
    uint8_t mapIndex = 0;           // g_CurrentMap
    int playerX = 0;
    int playerY = 0;
    int windowDrawOffsetX = 0;
    int windowDrawOffsetY = 0;
    float worldDepthRef = 0.0f;     // float(playerX + playerY)
    int viewportX = 0;
    int viewportY = 0;
    int viewportWidth = 0;
    int viewportHeight = 0;
    float sceneScale = 1.0f;
    float nearLightR = 0.0f;        // Nearby point-light RGB tint (linear/sRGB)
    float nearLightG = 0.0f;
    float nearLightB = 0.0f;
    float nearLightWeight = 0.0f;   // 0..1 blend weight for dungeon/torch rim lift
    bool tierBActive = false;       // Tier B uses 3D PCSS sunShadowMap for static world & trees
};

struct HD2DSunAndRimState
{
    float sunDir[3] = { -1.0f, -1.0f, 0.5f }; // Classic default uSunDir
    float shadowDir[2] = { 0.70710678f, -0.70710678f };
    float shadowLengthScale = 0.0f;
    float shadowTint[3] = { 0.04f, 0.05f, 0.09f };
    float shadowOpacity = 0.0f;
    float contactAoTint[3] = { 0.02f, 0.02f, 0.03f };
    float contactAoOpacity = 0.0f;
    float rimLight[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; // (r, g, b, strength)
    bool isNight = false;
    bool isDungeon = false;
};

struct HD2DShadowVertex
{
    float pos[3];     // Game draw coords (x, y) + g_WorldObjectDepth (z)
    float localUV[2]; // Directional: u in [-1,1], v in [0,1]; AO: (u,v) in [-1,1]^2
    float params[4];  // rgb = shadow/AO tint, a = opacity
};

struct HD2DShadowBatchCounts
{
    size_t directionalVertices = 0;
    size_t contactAoVertices = 0;
    size_t acceptedCasters = 0;
    size_t skippedNoSurface = 0;
    size_t skippedFlags = 0;
};

using HD2DSurfaceLookupFn = const HD2DPass1aSurface *(*)(int16_t x, int16_t y, int8_t refZ);
using HD2DStaticCasterFilterFn = bool (*)(uint32_t spriteId, uint8_t kind);

// Pure C++14 deterministic math & batch builders (standalone-testable).
bool HD2DShadows_IsDungeonCoord(uint8_t mapIndex, int worldX, int worldY);
bool HD2DShadows_ShouldCastStaticShadow(uint64_t tileFlags, uint8_t tileHeight);
HD2DSunAndRimState HD2DShadows_ComputeSunAndRim(const HD2DShadowContext &ctx);
void HD2DShadows_ComputeOrthoMatrix(
    int viewportX,
    int viewportY,
    int viewportWidth,
    int viewportHeight,
    float sceneScale,
    int nearZ,
    int farZ,
    float outMat4[16]);

HD2DShadowBatchCounts HD2DShadows_BuildBatches(
    const HD2DShadowCaster *casters,
    size_t casterCount,
    const HD2DShadowContext &ctx,
    const HD2DSunAndRimState &sunState,
    HD2DSurfaceLookupFn surfaceLookup,
    HD2DStaticCasterFilterFn staticFilter,
    HD2DShadowVertex *outDirVerts,
    size_t maxDirVerts,
    HD2DShadowVertex *outAoVerts,
    size_t maxAoVerts);

// Lifecycle & Pass 1b integration (GL3/GLES; safe no-ops on GL1/standalone).
void HD2DShadows_Init();
void HD2DShadows_Shutdown();
void HD2DShadows_ExecutePass();
void HD2DShadows_OnEndFrame();
void HD2DShadows_SetPass1cRimActive(bool active);
bool HD2DShadows_IsPass1cRimActive();
bool HD2DShadows_NeedsFallbackStaticCaster();
void HD2DShadows_GetActiveDefaultUniforms(
    bool depthEnabled, bool inSceneFbo, float outSunDir[3], float outRimLight[4]);
uint32_t HD2DShadows_GetLastDrawCalls();
uint32_t HD2DShadows_GetLastCasterCount();

#if defined(USE_GL3) || defined(USE_GLES)
// Default-shader (_pProg) dynamic sun & rim-lighting uniform locations (defined in RenderInternal.cpp).
extern int _uSunDir;
extern int _uRimLight;
#endif
