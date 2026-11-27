// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "HD2DPassHost.h"

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// MOD-012: Animated Water Fresnel Shimmer, Ripples & Optional Masked 2D
// Reflections (ADR-001a Option A).
//
// Pure C++14 IsWet gating, shoreline adjacency detection, world-coherent
// multi-octave wave height, Fresnel specular bounds, Pass 1b water depth math
// (+0.001f ahead of Pass 1a, behind Pass 1b shadows at +0.002f & Pass 1c),
// and batched diamond/reflection vertex builders live alongside the GL3/GLES
// Pass 1b renderer so the math layer compiles and unit-tests standalone with
// zero GL or client dependencies.
// ---------------------------------------------------------------------------

constexpr size_t HD2D_MAX_WATER_TILES = 8192;
constexpr size_t HD2D_MAX_WATER_VERTICES = HD2D_MAX_WATER_TILES * 6u;
constexpr size_t HD2D_MAX_WATER_REFLECTIONS = 1024;
constexpr size_t HD2D_MAX_WATER_REFLECTION_VERTICES = HD2D_MAX_WATER_REFLECTIONS * 6u;
constexpr size_t HD2D_MAX_WATER_LIGHTS = 16;

// Tile flags stored in HD2DWaterTile::flags
constexpr uint8_t HD2D_WATER_TILE_STRETCHED = 0x01u;
constexpr uint8_t HD2D_WATER_TILE_STATIC = 0x02u;

// Cardinal shoreline adjacency bits stored in HD2DWaterTile::shoreMask:
//   bit 0 (N): neighbor (tileX,     tileY - 1) is dry (edge v == 0, Top->Right)
//   bit 1 (E): neighbor (tileX + 1, tileY    ) is dry (edge u == 1, Right->Bottom)
//   bit 2 (S): neighbor (tileX,     tileY + 1) is dry (edge v == 1, Left->Bottom)
//   bit 3 (W): neighbor (tileX - 1, tileY    ) is dry (edge u == 0, Top->Left)
constexpr uint8_t HD2D_SHORE_N = 0x01u;
constexpr uint8_t HD2D_SHORE_E = 0x02u;
constexpr uint8_t HD2D_SHORE_S = 0x04u;
constexpr uint8_t HD2D_SHORE_W = 0x08u;

struct HD2DWaterTile
{
    int16_t tileX = 0;
    int16_t tileY = 0;
    int8_t surfaceZ = 0;
    uint8_t flags = 0;
    uint8_t shoreMask = 0;
    uint8_t _pad = 0;
    float priorityZ = 0.0f;
    float pass1aDepth = 0.0f;
    float drawX = 0.0f;
    // Isometric diamond vertex screen-Y values matching HD2DPass1aSurface:
    // [0] = Top (North), [1] = Left (West), [2] = Right (East), [3] = Bottom (South).
    float screenCornerY[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
};

struct HD2DWaterContext
{
    int visualPreset = 0; // 0=Classic, 1=HD2D_Diorama, 2=Gothic_Chiaroscuro
    uint8_t serverHour = 12;
    uint8_t serverMinute = 0;
    uint8_t lightLevel = 0;
    uint8_t personalLightLevel = 0;
    uint8_t mapIndex = 0;
    int playerX = 0;
    int playerY = 0;
    int windowDrawOffsetX = 0;
    int windowDrawOffsetY = 0;
    float worldDepthRef = 0.0f;
    int viewportX = 0;
    int viewportY = 0;
    int viewportWidth = 0;
    int viewportHeight = 0;
    float sceneScale = 1.0f;
    float timeSeconds = 0.0f;
    bool reflectionsEnabled = true;
};

struct HD2DWaterVisualParams
{
    float sunDir[3] = { 0.35f, -0.55f, 0.75f };
    float sunGlintColor[3] = { 1.00f, 0.92f, 0.72f };
    float sunGlintIntensity = 0.0f;
    float waveTint[3] = { 0.10f, 0.34f, 0.56f };
    float waveOpacity = 0.0f;
    float foamColor[3] = { 0.84f, 0.94f, 0.98f };
    float foamIntensity = 0.0f;
    float fresnelBias = 0.04f;
    float fresnelScale = 0.0f;
    float reflectionTint[3] = { 0.05f, 0.09f, 0.14f };
    float reflectionOpacity = 0.0f;
    float hdrGlintCap = 1.48f;
    bool isNight = false;
    bool isDungeon = false;
};

struct HD2DWaterPointLight
{
    float worldX = 0.0f;
    float worldY = 0.0f;
    float radiusTiles = 4.0f;
    float intensity = 1.0f;
    float r = 1.0f;
    float g = 0.65f;
    float b = 0.28f;
    float flicker = 1.0f;
};

struct HD2DWaterVertex
{
    float pos[3];        // Game draw coords (x, y) + Pass 1b water depth (z)
    float worldPos[2];   // Continuous world (x, y) across shared tile corners
    float localUV[2];    // Tile-local diamond (u, v) in [0, 1]^2
    float shoreEdges[4]; // (shoreN, shoreE, shoreS, shoreW) in {0, 1}
    float params[4];     // Water: (cornerShore, isStretched, isStatic, waveScale)
                         // Reflections: (tintR, tintG, tintB, opacity)
};

struct HD2DWaterBatchCounts
{
    size_t waterVertices = 0;
    size_t reflectionVertices = 0;
    size_t acceptedTiles = 0;
    size_t shoreTiles = 0;
    size_t acceptedReflections = 0;
    size_t activeLights = 0;
};

using HD2DWaterSurfaceLookupFn = const HD2DPass1aSurface *(*)(int16_t x, int16_t y, int8_t refZ);

// Pure C++14 deterministic math, IsWet classification, shoreline & batch builders.
bool HD2DWater_IsWetLandFlags(int64_t tileFlags);
bool HD2DWater_IsWetStaticFlags(uint64_t tileFlags, uint8_t tileHeight);
float HD2DWater_ComputeWaterDepth(
    int16_t tileX, int16_t tileY, float worldDepthRef, float maxWaterPriorityZ);
HD2DWaterVisualParams HD2DWater_ComputeVisualParams(const HD2DWaterContext &ctx);
void HD2DWater_ComputeOrthoMatrix(
    int viewportX,
    int viewportY,
    int viewportWidth,
    int viewportHeight,
    float sceneScale,
    int nearZ,
    int farZ,
    float outMat4[16]);
float HD2DWater_EvaluateWaveHeight(float worldX, float worldY, float timeSeconds);
float HD2DWater_EvaluateFresnel(float ndotv, float f0);

// Zero-heap-churn per-frame visible water tile registry.
void HD2DWater_ClearFrameData();
void HD2DWater_RecordTile(
    int16_t tileX,
    int16_t tileY,
    int8_t surfaceZ,
    float priorityZ,
    float pass1aDepth,
    float drawX,
    const float screenCornerY[4],
    bool isStretched,
    bool isStatic);
bool HD2DWater_HasTileAt(int16_t tileX, int16_t tileY);
const HD2DWaterTile *HD2DWater_FindTile(int16_t tileX, int16_t tileY);
size_t HD2DWater_GetTileCount();
const HD2DWaterTile *HD2DWater_GetTiles(size_t *outCount = nullptr);

uint8_t HD2DWater_ComputeShoreMaskForTile(
    int16_t tileX, int16_t tileY, int8_t surfaceZ, HD2DWaterSurfaceLookupFn surfaceLookup);

size_t HD2DWater_SelectNearbyLights(
    const HD2DWaterPointLight *inLights,
    size_t inCount,
    const HD2DWaterContext &ctx,
    HD2DWaterPointLight *outLights,
    size_t maxOut);

HD2DWaterBatchCounts HD2DWater_BuildBatches(
    const HD2DWaterContext &ctx,
    const HD2DWaterVisualParams &visParams,
    HD2DWaterSurfaceLookupFn surfaceLookup,
    const HD2DShadowCaster *casters,
    size_t casterCount,
    HD2DWaterVertex *outWaterVerts,
    size_t maxWaterVerts,
    HD2DWaterVertex *outReflectVerts,
    size_t maxReflectVerts);

// Lifecycle, runtime reflection toggle & Pass 1b integration (GL3/GLES; safe no-ops standalone).
void HD2DWater_Init();
void HD2DWater_Shutdown();
void HD2DWater_ExecutePass();
void HD2DWater_WarmUpOnce();
void HD2DWater_SetReflectionsEnabled(bool enabled);
bool HD2DWater_AreReflectionsEnabled();
uint32_t HD2DWater_GetLastDrawCalls();
uint32_t HD2DWater_GetLastTileCount();
uint32_t HD2DWater_GetLastReflectionCount();
