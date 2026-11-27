// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "HD2DPassHost.h"

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// MOD-024: Client HD-2D Ground Telegraph Shader Renderer (Pass 1b Under-Silhouette)
//
// Subscribes persistently to canonical 0xF0 0xB0 op 0x05 GroundTelegraph
// (ADR-002 §3.3, byte-for-byte parity with MOD-023 TelegraphPackets.cs), tracks
// bounded active zones with wraparound-safe timers and 180 ms HDR detonation
// bursts, and batches all 4 analytical SDF shapes (Circle, Cone, Line, Ring)
// into a single Pass 1b GL3/GLES draw call conforming to sloped Pass 1a terrain
// and flat dungeon static floors while occluding cleanly behind Pass 1c walls,
// roofs, mobiles, and +20 Z balconies.
//
// Pure C++14 wire codec, zone store, SDF geometry, and vertex batch builder
// compile and unit-test standalone with zero GL or client dependencies.
// ---------------------------------------------------------------------------

constexpr size_t HD2D_TELEGRAPH_PAYLOAD_SIZE = 28u;
constexpr size_t HD2D_TELEGRAPH_FRAME_SIZE = 33u; // [0xF0][u16 len=33][0xB0][0x05][28 B]
constexpr int HD2D_TELEGRAPH_MAX_Z_DELTA = 12;    // Matches TelegraphZone.VerticalZTolerance
constexpr float HD2D_TELEGRAPH_FX16_INV = 1.0f / 16.0f;

constexpr size_t HD2D_MAX_TELEGRAPH_ZONES = 64u;
constexpr size_t HD2D_MAX_TELEGRAPH_TILES = 4096u;
constexpr size_t HD2D_MAX_TELEGRAPH_VERTICES = HD2D_MAX_TELEGRAPH_TILES * 6u;

constexpr uint32_t HD2D_TELEGRAPH_DETONATE_FLASH_MS = 180u;
constexpr uint32_t HD2D_TELEGRAPH_EXPIRY_GRACE_MS = 500u;

enum HD2DTelegraphAction : uint8_t
{
    HD2DTelegraphAction_Spawn = 0u,
    HD2DTelegraphAction_Update = 1u,
    HD2DTelegraphAction_Cancel = 2u,
    HD2DTelegraphAction_Detonate = 3u,
};

enum HD2DTelegraphShape : uint8_t
{
    HD2DTelegraphShape_Circle = 0u,
    HD2DTelegraphShape_Cone = 1u,
    HD2DTelegraphShape_Line = 2u,
    HD2DTelegraphShape_Ring = 3u,
};

enum HD2DTelegraphDangerType : uint8_t
{
    HD2DTelegraphDanger_Damage = 0u,
    HD2DTelegraphDanger_Lethal = 1u,
    HD2DTelegraphDanger_Interrupt = 2u,
    HD2DTelegraphDanger_Heal = 3u,
};

struct HD2DTelegraphWireMsg
{
    uint32_t telegraphId = 0u;
    uint8_t action = HD2DTelegraphAction_Spawn;
    uint8_t shape = HD2DTelegraphShape_Circle;
    uint8_t dangerType = HD2DTelegraphDanger_Damage;
    int16_t worldX = 0;
    int16_t worldY = 0;
    int8_t worldZ = 0;
    uint16_t primaryRadiusFx16 = 0u;
    uint16_t secondaryParamFx16 = 0u;
    uint16_t angleDeg = 0u; // 0..359, 0° = +X East clockwise in UO Y-down world space
    uint16_t arcDeg = 0u;   // 0..360 for Cone, 0 otherwise
    uint32_t remainingMs = 0u;
    uint32_t totalDurationMs = 0u;
};

struct HD2DTelegraphZone
{
    uint32_t telegraphId = 0u;
    uint8_t shape = HD2DTelegraphShape_Circle;
    uint8_t dangerType = HD2DTelegraphDanger_Damage;
    bool detonating = false;
    int8_t worldZ = 0;
    int16_t worldX = 0;
    int16_t worldY = 0;
    uint16_t primaryRadiusFx16 = 0u;
    uint16_t secondaryParamFx16 = 0u;
    uint16_t angleDeg = 0u;
    uint16_t arcDeg = 0u;
    uint32_t remainingAtSyncMs = 0u;
    uint32_t totalDurationMs = 0u;
    uint32_t lastSyncTicksMs = 0u;
    uint32_t detonateStartTicksMs = 0u;
};

struct HD2DTelegraphStore
{
    HD2DTelegraphZone zones[HD2D_MAX_TELEGRAPH_ZONES];
    size_t count = 0u;
};

struct HD2DTelegraphContext
{
    int visualPreset = 0; // 0=Classic, 1=HD2D_Diorama, 2=Gothic_Chiaroscuro
    int windowDrawOffsetX = 0;
    int windowDrawOffsetY = 0;
    float worldDepthRef = 0.0f;
    int viewportX = 0;
    int viewportY = 0;
    int viewportWidth = 0;
    int viewportHeight = 0;
    float sceneScale = 1.0f;
    uint32_t nowTicksMs = 0u;
    float timeSeconds = 0.0f;
};

struct HD2DTelegraphVertex
{
    float pos[3];       // loc 0: screen (x, y) + Pass 1b depth (z)
    float worldPos[2];  // loc 1: continuous world tile (wx, wy), tile center == (tileX, tileY)
    float centerRad[4]; // loc 2: (centerX, centerY, primaryRadiusTiles, secondaryParamTiles)
    float angleArc[4];  // loc 3: (cosAngle, sinAngle, cosHalfArc, sinHalfArc)
    float state[4];     // loc 4: (shapeF, dangerF, progress01, detonateFlash01)
};

struct HD2DTelegraphBatchCounts
{
    size_t vertices = 0u;
    size_t acceptedTiles = 0u;
    size_t acceptedZones = 0u;
    size_t skippedNoSurface = 0u;
    size_t skippedZBand = 0u;
};

using HD2DTelegraphSurfaceLookupFn =
    const HD2DPass1aSurface *(*)(int16_t x, int16_t y, int8_t refZ);

// Pure C++14 wire codec (byte-exact parity with MOD-023 TelegraphPackets.cs).
bool HD2DTelegraphs_DecodePayload(
    const uint8_t *payload, size_t payloadLen, HD2DTelegraphWireMsg *outMsg);
bool HD2DTelegraphs_DecodeFrame(
    const uint8_t *frame, size_t frameLen, HD2DTelegraphWireMsg *outMsg);

// Pure C++14 zone store lifecycle & deterministic geometry / batch builders.
void HD2DTelegraphs_InitStore(HD2DTelegraphStore *store);
void HD2DTelegraphs_ClearStore(HD2DTelegraphStore *store);
bool HD2DTelegraphs_ApplyMessage(
    HD2DTelegraphStore *store, const HD2DTelegraphWireMsg &msg, uint32_t nowTicksMs);
size_t HD2DTelegraphs_TickStore(HD2DTelegraphStore *store, uint32_t nowTicksMs);
const HD2DTelegraphZone *HD2DTelegraphs_FindZone(
    const HD2DTelegraphStore *store, uint32_t telegraphId);

float HD2DTelegraphs_ComputeProgress(const HD2DTelegraphZone &zone, uint32_t nowTicksMs);
float HD2DTelegraphs_ComputeDetonateFlash(const HD2DTelegraphZone &zone, uint32_t nowTicksMs);
float HD2DTelegraphs_EvaluateSDF(
    const HD2DTelegraphZone &zone, float worldX, float worldY, float *outFillCoord = nullptr);

void HD2DTelegraphs_ComputeOrthoMatrix(
    int viewportX,
    int viewportY,
    int viewportWidth,
    int viewportHeight,
    float sceneScale,
    int nearZ,
    int farZ,
    float outMat4[16]);

HD2DTelegraphBatchCounts HD2DTelegraphs_BuildBatch(
    const HD2DTelegraphStore &store,
    const HD2DTelegraphContext &ctx,
    HD2DTelegraphSurfaceLookupFn surfaceLookup,
    HD2DTelegraphVertex *outVerts,
    size_t maxVerts);

// Runtime singleton, ModernProtocol subscription, and Pass 1b renderer lifecycle.
void HD2DTelegraphs_RegisterProtocol();
void HD2DTelegraphs_UnregisterProtocol();
void HD2DTelegraphs_Init();
void HD2DTelegraphs_Shutdown();
void HD2DTelegraphs_ClearZones();
void HD2DTelegraphs_SyncMapIndex(int currentMapIndex);
void HD2DTelegraphs_Tick(uint32_t nowTicksMs);
bool HD2DTelegraphs_ApplyWireMessage(const HD2DTelegraphWireMsg &msg, uint32_t nowTicksMs);
void HD2DTelegraphs_ExecutePass();
void HD2DTelegraphs_WarmUpOnce();

size_t HD2DTelegraphs_GetActiveZoneCount();
uint32_t HD2DTelegraphs_GetLastDrawCalls();
uint32_t HD2DTelegraphs_GetLastTileCount();
