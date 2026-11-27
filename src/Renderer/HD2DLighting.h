// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// MOD-008: Additive HDR Lightmap Point Lights, Motivated Daylight & Spell
// Illumination (ADR-001a Option A).
//
// Pure C++14 light classification, motivated ambient radiance, deterministic
// flicker, viewport culling, and batched quad geometry live alongside the
// GL3/GLES GL_RGBA16F additive lightmap renderer so the math layer can be
// compiled and unit-tested standalone with zero GL/client dependencies.
// ---------------------------------------------------------------------------

constexpr int HD2D_MAX_POINT_LIGHTS = 256;

enum HD2DLightKind : uint8_t
{
    HD2DLightKind_World = 0,
    HD2DLightKind_Spell = 1,
    HD2DLightKind_MovingSpell = 2,
    HD2DLightKind_ImpactFlash = 3,
};

struct HD2DPointLight
{
    float screenX = 0.0f;
    float screenY = 0.0f;
    int16_t worldX = 0;
    int16_t worldY = 0;
    int8_t worldZ = 0;
    uint8_t lightId = 0;
    uint16_t graphic = 0;
    uint16_t color = 0;
    uint32_t serial = 0;
    float radius = 150.0f;
    float aspectY = 0.92f; // Isometric floor-hugging ellipse for world lights; 1.0 for aerial spells
    float r = 1.0f;
    float g = 0.62f;
    float b = 0.24f;
    float intensity = 1.4f;
    float falloffPower = 2.6f;
    float flickerPhase = 0.0f;
    float flickerAmp = 0.06f;
    float flickerSpeed = 5.5f;
    uint8_t kind = HD2DLightKind_World;
};

struct HD2DAmbientColor
{
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
};

struct HD2DLightClassification
{
    float r = 1.0f;
    float g = 0.62f;
    float b = 0.24f;
    float radius = 150.0f;
    float aspectY = 0.92f;
    float intensity = 1.4f;
    float falloffPower = 2.6f;
    float flickerAmp = 0.06f;
    float flickerSpeed = 5.5f;
    bool isEmissive = true;
};

struct HD2DLightingContext
{
    int viewportX = 0;
    int viewportY = 0;
    int viewportWidth = 0;
    int viewportHeight = 0;
    float sceneScale = 1.0f;
    int visualPreset = 0;          // 0=Classic, 1=HD2D_Diorama, 2=Gothic_Chiaroscuro
    uint8_t lightLevel = 0;        // g_LightLevel (0 = daylight .. 30 = pitch dark)
    uint8_t personalLightLevel = 0; // g_PersonalLightLevel (Night Sight / personal light)
    uint8_t mapIndex = 0;          // g_CurrentMap
    bool darkNights = false;       // g_ConfigManager.DarkNights
    uint32_t ticksMs = 0;          // g_Ticks
    int playerX = 0;
    int playerY = 0;
    int windowDrawOffsetX = 0;     // g_RenderBounds.WindowDrawOffsetX (for impact flash projection)
    int windowDrawOffsetY = 0;     // g_RenderBounds.WindowDrawOffsetY
};

struct HD2DOrthoBounds
{
    float left = 0.0f;
    float right = 1.0f;
    float bottom = 1.0f;
    float top = 0.0f;
};

struct HD2DLightQuadVertex
{
    float ndcPos[2];
    float localUV[2];
    float radiance[4]; // rgb = HDR linear color * intensity, a = falloff core sharpness
};

// Pure C++14 deterministic math & classification helpers (standalone-testable).
bool HD2DLighting_IsDungeonCoord(uint8_t mapIndex, int worldX, int worldY);
HD2DAmbientColor HD2DLighting_ComputeAmbient(const HD2DLightingContext &ctx);
float HD2DLighting_ComputeFlickerPhase(int16_t worldX, int16_t worldY, uint32_t serial, uint16_t graphic);
float HD2DLighting_ComputeFlickerMultiplier(float phase, float amp, float speed, uint32_t ticksMs);
HD2DLightClassification HD2DLighting_ClassifyWorldLight(
    uint8_t lightId, uint16_t graphic, uint16_t hueColor);
HD2DLightClassification HD2DLighting_ClassifySpellEffect(
    uint16_t graphic, uint16_t hueColor, uint8_t effectType);
HD2DOrthoBounds HD2DLighting_ComputeOrthoBounds(
    int viewportX, int viewportY, int viewportWidth, int viewportHeight, float sceneScale);
bool HD2DLighting_IsLightVisible(const HD2DPointLight &light, const HD2DOrthoBounds &bounds);
size_t HD2DLighting_BuildBatchedQuadVertices(
    const HD2DPointLight *lights,
    size_t lightCount,
    const HD2DOrthoBounds &bounds,
    uint32_t ticksMs,
    HD2DLightQuadVertex *outVertices,
    size_t maxVertices,
    size_t *outVisibleLightCount = nullptr);

// Per-frame light accumulation & lifecycle.
void HD2DLighting_Init();
void HD2DLighting_Shutdown();
void HD2DLighting_BeginFrame(const HD2DLightingContext &ctx);
bool HD2DLighting_AddPointLight(const HD2DPointLight &light);
void HD2DLighting_TriggerImpactFlash(
    int16_t worldX, int16_t worldY, int8_t worldZ, uint16_t graphic, uint16_t hueColor, uint32_t ticksMs);
size_t HD2DLighting_GetLightCount();
const HD2DPointLight *HD2DLighting_GetLights(size_t *outCount = nullptr);
uint32_t HD2DLighting_GetLastDrawCalls();
uint32_t HD2DLighting_GetLastVisibleLightCount();
void HD2DLighting_ResetForTest();

// Registered pass callback & warm-up helper (GL3/GLES no-ops on GL1/standalone).
void HD2DLighting_ExecutePass();
void HD2DLighting_WarmUpOnce();
