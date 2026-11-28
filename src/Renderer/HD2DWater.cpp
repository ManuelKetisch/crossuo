// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HD2DWater.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h> // abs, getenv
#include <string.h> // memset, memcpy

#if defined(USE_GL3) || defined(USE_GLES)
#include "HD2DLighting.h"
#include "HD2DShadows.h"
#include "RenderAPI.h"
#define RENDERER_INTERNAL
#include "RenderInternal.h"
#include "RenderFrameBuffer.h"
#include "../Globals.h"
#include "../ScreenStages/GameScreen.h"
#include <external/gfx/gfx.h>
#include <external/gfx/glctx.h>
#include <common/logging/logging.h>
#include <stdio.h>

#ifndef GL_BLEND_DST_RGB
#define GL_BLEND_DST_RGB 0x80C8
#endif
#ifndef GL_BLEND_SRC_RGB
#define GL_BLEND_SRC_RGB 0x80C9
#endif
#ifndef GL_BLEND_EQUATION_RGB
#define GL_BLEND_EQUATION_RGB 0x8009
#endif
#ifndef GL_ACTIVE_TEXTURE
#define GL_ACTIVE_TEXTURE 0x84E0
#endif
#ifndef GL_STENCIL_FUNC
#define GL_STENCIL_FUNC 0x0B92
#endif
#ifndef GL_STENCIL_VALUE_MASK
#define GL_STENCIL_VALUE_MASK 0x0B93
#endif
#ifndef GL_STENCIL_FAIL
#define GL_STENCIL_FAIL 0x0B94
#endif
#ifndef GL_STENCIL_PASS_DEPTH_FAIL
#define GL_STENCIL_PASS_DEPTH_FAIL 0x0B95
#endif
#ifndef GL_STENCIL_PASS_DEPTH_PASS
#define GL_STENCIL_PASS_DEPTH_PASS 0x0B96
#endif
#ifndef GL_STENCIL_REF
#define GL_STENCIL_REF 0x0B97
#endif
#endif

namespace {

// Tiledata flag bitmasks matching MulLandTile2 / MulStaticTile2 (Globals.h / RenderStaticObject.h).
constexpr uint64_t kFlagWall     = 0x0000000000000010ULL;
constexpr uint64_t kFlagWet      = 0x0000000000000080ULL;
constexpr uint64_t kFlagBridge   = 0x0000000000000400ULL;
constexpr uint64_t kFlagInternal = 0x0000000000010000ULL;
constexpr uint64_t kFlagRoof     = 0x0000000010000000ULL;

constexpr float kWaterDepthBias = 0.001f;
constexpr size_t kWaterBucketCount = 16384; // Power of two; mask = count - 1
constexpr size_t kWaterBucketMask = kWaterBucketCount - 1;

static inline float ClampF(float v, float lo, float hi)
{
    if (v < lo)
    {
        return lo;
    }
    if (v > hi)
    {
        return hi;
    }
    return v;
}

static inline int ClampI(int v, int lo, int hi)
{
    if (v < lo)
    {
        return lo;
    }
    if (v > hi)
    {
        return hi;
    }
    return v;
}

static inline float LerpF(float a, float b, float t)
{
    return a + (b - a) * t;
}

static inline void Normalize3(float v[3])
{
    const float lenSq = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (lenSq > 1e-8f)
    {
        const float inv = 1.0f / sqrtf(lenSq);
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
    }
    else
    {
        v[0] = 0.35f;
        v[1] = -0.55f;
        v[2] = 0.75f;
    }
}

static inline uint32_t HashTileXY(int16_t x, int16_t y)
{
    uint32_t h = (uint32_t(uint16_t(x)) << 16) | uint32_t(uint16_t(y));
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

static bool IsDungeonCoord(uint8_t mapIndex, int worldX)
{
    return (mapIndex == 0u || mapIndex == 1u) && worldX >= 5120 && worldX < 6144;
}

// ---------------------------------------------------------------------------
// Zero-Heap-Churn Per-Frame Water Tile Hash Table (Pure C++14)
// ---------------------------------------------------------------------------
struct WaterTileBucket
{
    uint32_t generation;
    int16_t tileX;
    int16_t tileY;
    int32_t tileIndex;
};

WaterTileBucket s_waterBuckets[kWaterBucketCount] = {};
HD2DWaterTile s_waterTiles[HD2D_MAX_WATER_TILES] = {};
size_t s_waterTileCount = 0;
uint32_t s_waterGeneration = 1;

bool s_registered = false;
bool s_reflectionsEnabled = true;
bool s_reflectionsEnvChecked = false;
uint32_t s_lastDrawCalls = 0;
uint32_t s_lastTileCount = 0;
uint32_t s_lastReflectionCount = 0;

static WaterTileBucket *FindOrInsertWaterBucket(int16_t x, int16_t y, bool allowInsert)
{
    uint32_t slot = HashTileXY(x, y) & uint32_t(kWaterBucketMask);
    for (size_t probe = 0; probe < kWaterBucketCount; ++probe)
    {
        WaterTileBucket &bucket = s_waterBuckets[slot];
        if (bucket.generation != s_waterGeneration)
        {
            if (!allowInsert)
            {
                return nullptr;
            }
            bucket.generation = s_waterGeneration;
            bucket.tileX = x;
            bucket.tileY = y;
            bucket.tileIndex = -1;
            return &bucket;
        }
        if (bucket.tileX == x && bucket.tileY == y)
        {
            return &bucket;
        }
        slot = (slot + 1u) & uint32_t(kWaterBucketMask);
    }
    return nullptr;
}

static bool IsConfirmedDryLandNeighbor(
    int16_t nx, int16_t ny, int8_t waterZ, HD2DWaterSurfaceLookupFn surfaceLookup)
{
    if (HD2DWater_HasTileAt(nx, ny))
    {
        return false;
    }
    if (surfaceLookup == nullptr)
    {
        // When no Pass 1a surface lookup is provided (isolated tests), any absent
        // cardinal neighbor is treated as shoreline.
        return true;
    }
    if (surfaceLookup(nx, ny, waterZ) != nullptr)
    {
        return true;
    }
    // Probe elevated docks/piers/cliffs slightly above water Z (> 12 Z delta).
    const int8_t higherZ = int8_t(ClampI(int(waterZ) + 16, -128, 127));
    if (surfaceLookup(nx, ny, higherZ) != nullptr)
    {
        return true;
    }
    return false;
}

static float ComputeCornerShoreWeight(
    int16_t cornerTileX,
    int16_t cornerTileY,
    int8_t waterZ,
    HD2DWaterSurfaceLookupFn surfaceLookup)
{
    // Corner (cornerTileX, cornerTileY) is shared by 4 tiles:
    //   (cx-1, cy-1), (cx, cy-1), (cx-1, cy), (cx, cy).
    static const int8_t kOff[4][2] = { { -1, -1 }, { 0, -1 }, { -1, 0 }, { 0, 0 } };
    int dryCount = 0;
    for (int k = 0; k < 4; ++k)
    {
        const int16_t tx = int16_t(int(cornerTileX) + int(kOff[k][0]));
        const int16_t ty = int16_t(int(cornerTileY) + int(kOff[k][1]));
        if (IsConfirmedDryLandNeighbor(tx, ty, waterZ, surfaceLookup))
        {
            ++dryCount;
        }
    }
    if (dryCount == 0)
    {
        return 0.0f;
    }
    // 1 dry diagonal corner => 0.45; 2 dry edge tiles => 0.85; 3 dry (cove) => 1.0.
    if (dryCount == 1)
    {
        return 0.45f;
    }
    if (dryCount == 2)
    {
        return 0.85f;
    }
    return 1.0f;
}

static bool IsNearWaterTile(int16_t cx, int16_t cy, int radiusTiles, int8_t *outWaterZ)
{
    // Prioritize tiles immediately south/southeast/southwest of the caster because
    // mirrored 2D reflections fall downward in screen-Y (+tileX, +tileY).
    for (int dy = 0; dy <= radiusTiles; ++dy)
    {
        for (int dx = -1; dx <= radiusTiles; ++dx)
        {
            const HD2DWaterTile *wt =
                HD2DWater_FindTile(int16_t(int(cx) + dx), int16_t(int(cy) + dy));
            if (wt != nullptr)
            {
                if (outWaterZ != nullptr)
                {
                    *outWaterZ = wt->surfaceZ;
                }
                return true;
            }
        }
    }
    return false;
}

#if defined(USE_GL3) || defined(USE_GLES)

// ---------------------------------------------------------------------------
// Heap-Owned GL3/GLES Water Resources (Zero Static-Destruction-Order UB)
// ---------------------------------------------------------------------------
struct HD2DWaterGpuState
{
    ShaderPipeline pipeline = {};
    GLint uProjectionLoc = -1;
    GLint uPassModeLoc = -1;
    GLint uTimeLoc = -1;
    GLint uSunDirLoc = -1;
    GLint uSunGlintColorLoc = -1;
    GLint uWaveTintLoc = -1;
    GLint uFoamColorLoc = -1;
    GLint uFresnelParamsLoc = -1;
    GLint uPointLightCountLoc = -1;
    GLint uPointLightPosRadLoc = -1;
    GLint uPointLightColorLoc = -1;
    GLuint vao = 0;
    GLuint vbo = 0;
    bool ready = false;
    bool failed = false;
    bool warmedUp = false;
    bool warmingUp = false;
    HD2DWaterVertex waterScratch[HD2D_MAX_WATER_VERTICES];
    HD2DWaterVertex reflectScratch[HD2D_MAX_WATER_REFLECTION_VERTICES];
};

HD2DWaterGpuState *s_gpu = nullptr;

static bool WaterTimerProcsAvailable()
{
#if defined(USE_GLES) || defined(XUO_GLES_DESKTOP) || defined(XUO_GL_RUNTIME)
    return _xuo_glGenQueries != nullptr && _xuo_glDeleteQueries != nullptr &&
           _xuo_glBeginQuery != nullptr && _xuo_glEndQuery != nullptr &&
           _xuo_glGetQueryObjectui64v != nullptr;
#elif defined(USE_GL3W)
    return glGenQueries != nullptr && glDeleteQueries != nullptr && glBeginQuery != nullptr &&
           glEndQuery != nullptr && glGetQueryObjectui64v != nullptr;
#else
    return false;
#endif
}

static GLint QueryUniformLoc(GLuint prog, const char *name, const char *arrayFallback)
{
    GLint loc = glGetUniformLocation(prog, name);
    if (loc < 0 && arrayFallback != nullptr)
    {
        loc = glGetUniformLocation(prog, arrayFallback);
    }
    return loc;
}

static bool EnsureWaterGpuResourcesReady()
{
    if (s_gpu != nullptr && s_gpu->ready && s_gpu->vbo != 0)
    {
        return true;
    }
    if (s_gpu != nullptr && s_gpu->failed)
    {
        return false;
    }
    if (SDL_GL_GetCurrentContext() == nullptr)
    {
        return false;
    }

    const glctx_shader_dialect *dialect = glctx_shader_dialect_get();
    if (dialect == nullptr || dialect->version == nullptr)
    {
        return false;
    }

    if (s_gpu == nullptr)
    {
        s_gpu = new HD2DWaterGpuState();
    }

    char vsBuf[1536];
    char fsBuf[7168];
    snprintf(
        vsBuf,
        sizeof(vsBuf),
        "#version %s\n"
        "%s"
        "layout (location = 0) in vec3 inPos;\n"
        "layout (location = 1) in vec2 inWorldPos;\n"
        "layout (location = 2) in vec2 inLocalUV;\n"
        "layout (location = 3) in vec4 inShoreEdges;\n"
        "layout (location = 4) in vec4 inParams;\n"
        "uniform mat4 uProjection;\n"
        "out vec2 vWorldPos;\n"
        "out vec2 vLocalUV;\n"
        "out vec4 vShoreEdges;\n"
        "out vec4 vParams;\n"
        "void main()\n"
        "{\n"
        "    vWorldPos = inWorldPos;\n"
        "    vLocalUV = inLocalUV;\n"
        "    vShoreEdges = inShoreEdges;\n"
        "    vParams = inParams;\n"
        "    gl_Position = uProjection * vec4(inPos, 1.0);\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

    // Explicit ternary NaN/Inf guard per project GLSL hygiene rules.
    snprintf(
        fsBuf,
        sizeof(fsBuf),
        "#version %s\n"
        "%s"
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n"
        "uniform int uPassMode;\n"
        "uniform float uTime;\n"
        "uniform vec3 uSunDir;\n"
        "uniform vec4 uSunGlintColor;\n"
        "uniform vec4 uWaveTint;\n"
        "uniform vec4 uFoamColor;\n"
        "uniform vec4 uFresnelParams;\n"
        "uniform int uPointLightCount;\n"
        "uniform vec4 uPointLightPosRad[16];\n"
        "uniform vec4 uPointLightColor[16];\n"
        "in vec2 vWorldPos;\n"
        "in vec2 vLocalUV;\n"
        "in vec4 vShoreEdges;\n"
        "in vec4 vParams;\n"
        "out highp vec4 xuo_fragColor;\n"
        "float sanitize(float x, float lo, float hi)\n"
        "{\n"
        "    float clean = (isnan(x) || isinf(x)) ? 0.0 : x;\n"
        "    return clamp(clean, lo, hi);\n"
        "}\n"
        "vec3 sanitizeVec3(vec3 v, float hi)\n"
        "{\n"
        "    return vec3(sanitize(v.x, 0.0, hi), sanitize(v.y, 0.0, hi), sanitize(v.z, 0.0, hi));\n"
        "}\n"
        "void main()\n"
        "{\n"
        "    float t = uTime;\n"
        "    vec2 wp = vWorldPos;\n"
        "    if (uPassMode == 1)\n"
        "    {\n"
        "        // Pass 2: Stencil-masked 2D inverted shoreline silhouette reflection\n"
        "        float ripple = sin(wp.y * 14.0 - t * 3.6 + wp.x * 4.5) * 0.14\n"
        "                     + sin(wp.x * 9.0 + t * 2.4 - wp.y * 6.0) * 0.08;\n"
        "        float ux = vLocalUV.x + ripple * (0.25 + 0.75 * vLocalUV.y);\n"
        "        float uy = (vLocalUV.y - 0.5) * 2.0;\n"
        "        float d2 = ux * ux * 1.15 + uy * uy;\n"
        "        if (d2 >= 1.0)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        float softEdge = 1.0 - d2;\n"
        "        float vFade = clamp(1.0 - vLocalUV.y * 0.85, 0.0, 1.0);\n"
        "        float bandMod = 0.72 + 0.28 * sin(wp.y * 18.0 - t * 4.2 + wp.x * 5.0);\n"
        "        float alpha = sanitize(vParams.a * softEdge * vFade * bandMod, 0.0, 0.45);\n"
        "        if (alpha <= 0.003)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        vec3 col = sanitizeVec3(vParams.rgb, 1.0);\n"
        "        xuo_fragColor = vec4(col * alpha, alpha);\n"
        "        return;\n"
        "    }\n"
        "    if (uPassMode == 2)\n"
        "    {\n"
        "        // Solid diagnostic prepass helper for warm-up depth test\n"
        "        xuo_fragColor = vec4(vParams.rgb, 1.0);\n"
        "        return;\n"
        "    }\n"
        "    // Pass 1: Continuous world-space multi-octave wave field & analytic normal\n"
        "    float p1 = wp.x * 0.85 + wp.y * 0.62 - t * 1.15;\n"
        "    float p2 = wp.x * -1.37 + wp.y * 1.93 + t * 0.92;\n"
        "    float p3 = wp.x * 3.41 - wp.y * 2.87 - t * 1.68;\n"
        "    float w1 = sin(p1);\n"
        "    float w2 = sin(p2);\n"
        "    float w3 = sin(p3);\n"
        "    float waveH = w1 * 0.52 + w2 * 0.30 + w3 * 0.18;\n"
        "    float dHdx = cos(p1) * (0.85 * 0.52) + cos(p2) * (-1.37 * 0.30) + cos(p3) * (3.41 * 0.18);\n"
        "    float dHdy = cos(p1) * (0.62 * 0.52) + cos(p2) * (1.93 * 0.30) + cos(p3) * (-2.87 * 0.18);\n"
        "    float waveScale = max(vParams.w, 0.25);\n"
        "    vec3 N = normalize(vec3(-dHdx * 0.18 * waveScale, -dHdy * 0.18 * waveScale, 1.0));\n"
        "    vec3 V = normalize(vec3(0.0, 0.58, 0.81));\n"
        "    float ndotv = clamp(dot(N, V), 0.0, 1.0);\n"
        "    float oneMinus = 1.0 - ndotv;\n"
        "    float fresnelPow = oneMinus * oneMinus * oneMinus * oneMinus * oneMinus;\n"
        "    float fresnel = clamp(uFresnelParams.x + uFresnelParams.y * fresnelPow, 0.0, 1.0);\n"
        "    // Subtle animated underwater caustic web\n"
        "    float causticA = sin(wp.x * 1.73 + wp.y * 1.49 + t * 1.10) * sin(wp.x * 1.31 - wp.y * 1.87 - t * 0.95);\n"
        "    float caustic = pow(clamp(causticA * 0.5 + 0.5, 0.0, 1.0), 4.0) * 0.08;\n"
        "    // Shoreline proximity & lapping foam/ripple rings (N=v==0, E=u==1, S=v==1, W=u==0)\n"
        "    float dN = (vShoreEdges.x > 0.5) ? vLocalUV.y : 1.0;\n"
        "    float dE = (vShoreEdges.y > 0.5) ? (1.0 - vLocalUV.x) : 1.0;\n"
        "    float dS = (vShoreEdges.z > 0.5) ? (1.0 - vLocalUV.y) : 1.0;\n"
        "    float dW = (vShoreEdges.w > 0.5) ? vLocalUV.x : 1.0;\n"
        "    float edgeDist = min(min(dN, dE), min(dS, dW));\n"
        "    float edgeProx = clamp(1.0 - edgeDist * 3.8, 0.0, 1.0);\n"
        "    float shoreProx = clamp(max(edgeProx, vParams.x * 0.52), 0.0, 1.0);\n"
        "    float rippleWave = sin(edgeDist * 18.0 - t * 2.4 + waveH * 1.4) * 0.5 + 0.5;\n"
        "    float shoreBand = smoothstep(0.48, 0.96, shoreProx);\n"
        "    float rippleRings = smoothstep(0.24, 0.88, shoreProx) * pow(rippleWave, 3.2) * 0.38;\n"
        "    float foamMask = clamp((shoreBand * (0.45 + 0.55 * rippleWave) + rippleRings) * uFoamColor.a, 0.0, 0.55);\n"
        "    // Pinpoint sun / moon specular glints\n"
        "    vec3 L = normalize(vec3(uSunDir.x, uSunDir.y, max(uSunDir.z, 0.25)));\n"
        "    vec3 H = normalize(L + V);\n"
        "    float ndoth = clamp(dot(N, H), 0.0, 1.0);\n"
        "    float specTight = pow(ndoth, 96.0);\n"
        "    float specBroad = pow(ndoth, 24.0) * 0.04;\n"
        "    float crestSparkle = smoothstep(0.55, 0.96, waveH * 0.5 + 0.5);\n"
        "    float sunGlint = (specTight * (0.40 + 1.10 * crestSparkle) + specBroad) * (0.25 + 0.75 * fresnel) * uSunGlintColor.a;\n"
        "    vec3 addRgb = uSunGlintColor.rgb * sunGlint;\n"
        "    // Nearby HDR point-light lantern/torch/spell reflections & specular glints\n"
        "    vec3 lightRefl = vec3(0.0);\n"
        "    for (int i = 0; i < 16; ++i)\n"
        "    {\n"
        "        if (i >= uPointLightCount)\n"
        "        {\n"
        "            break;\n"
        "        }\n"
        "        vec4 lp = uPointLightPosRad[i];\n"
        "        vec4 lc = uPointLightColor[i];\n"
        "        vec2 delta = wp - lp.xy;\n"
        "        // Isometric screen-space vertical reflection streak runs along (+x, +y)\n"
        "        float alongDown = (delta.x + delta.y) * 0.7071;\n"
        "        float across = (delta.x - delta.y) * 0.7071 + dHdx * 0.28;\n"
        "        float rad = max(lp.z, 1.5);\n"
        "        float dist = length(delta);\n"
        "        float radialFalloff = clamp(1.0 - dist / rad, 0.0, 1.0);\n"
        "        radialFalloff = radialFalloff * radialFalloff;\n"
        "        float streakWidth = exp(-(across * across) / max(0.35, rad * 0.22));\n"
        "        float streakLen = (alongDown > -0.6) ? exp(-max(alongDown, 0.0) / max(1.2, rad * 0.75)) : exp(alongDown * 2.2);\n"
        "        float shimmer = 0.55 + 0.45 * sin(wp.y * 6.5 + wp.x * 4.2 - t * 3.2 + float(i));\n"
        "        float reflStrength = (streakWidth * streakLen * (0.55 + 0.45 * fresnel) * shimmer + radialFalloff * 0.25 * (0.5 + 0.5 * crestSparkle)) * lp.w * lc.a;\n"
        "        lightRefl += lc.rgb * reflStrength;\n"
        "    }\n"
        "    addRgb += lightRefl;\n"
        "    float hdrCap = max(uFresnelParams.z, 0.5);\n"
        "    addRgb = sanitizeVec3(addRgb, hdrCap);\n"
        "    // Base water shimmer + caustic tint + shoreline foam (premultiplied alpha)\n"
        "    float waveShade = 0.78 + 0.22 * waveH;\n"
        "    vec3 baseCol = uWaveTint.rgb * (waveShade + caustic) + vec3(0.03, 0.07, 0.10) * fresnel;\n"
        "    float baseAlpha = clamp(uWaveTint.a * (0.55 + 0.45 * fresnel + caustic * 0.4), 0.0, 0.22);\n"
        "    float outAlpha = sanitize(clamp(baseAlpha + foamMask * 0.30, 0.0, 0.48), 0.0, 0.48);\n"
        "    vec3 premulTint = baseCol * baseAlpha + uFoamColor.rgb * (foamMask * 0.30);\n"
        "    vec3 outRgb = sanitizeVec3(premulTint + addRgb, hdrCap);\n"
        "    xuo_fragColor = vec4(outRgb, outAlpha);\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

    if (!Render_CreateShaderPipeline(vsBuf, fsBuf, &s_gpu->pipeline))
    {
        Error(Renderer, "HD2DWater: failed to compile Pass 1b water shader");
        s_gpu->failed = true;
        return false;
    }

    const GLuint prog = s_gpu->pipeline.program;
    s_gpu->uProjectionLoc = QueryUniformLoc(prog, "uProjection", nullptr);
    s_gpu->uPassModeLoc = QueryUniformLoc(prog, "uPassMode", nullptr);
    s_gpu->uTimeLoc = QueryUniformLoc(prog, "uTime", nullptr);
    s_gpu->uSunDirLoc = QueryUniformLoc(prog, "uSunDir", nullptr);
    s_gpu->uSunGlintColorLoc = QueryUniformLoc(prog, "uSunGlintColor", nullptr);
    s_gpu->uWaveTintLoc = QueryUniformLoc(prog, "uWaveTint", nullptr);
    s_gpu->uFoamColorLoc = QueryUniformLoc(prog, "uFoamColor", nullptr);
    s_gpu->uFresnelParamsLoc = QueryUniformLoc(prog, "uFresnelParams", nullptr);
    s_gpu->uPointLightCountLoc = QueryUniformLoc(prog, "uPointLightCount", nullptr);
    s_gpu->uPointLightPosRadLoc =
        QueryUniformLoc(prog, "uPointLightPosRad", "uPointLightPosRad[0]");
    s_gpu->uPointLightColorLoc =
        QueryUniformLoc(prog, "uPointLightColor", "uPointLightColor[0]");

    if (s_gpu->uProjectionLoc < 0 || s_gpu->uPassModeLoc < 0 || s_gpu->uTimeLoc < 0)
    {
        Error(Renderer, "HD2DWater: missing core uniform locations");
        Render_DestroyShaderPipeline(&s_gpu->pipeline);
        s_gpu->failed = true;
        return false;
    }

    GLint savedVao = 0;
    GLint savedVbo = 0;
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));

    if (glctx_caps_get()->has_vao && s_gpu->vao == 0)
    {
        GL_CHECK(glGenVertexArrays(1, &s_gpu->vao));
        GL_CHECK(glBindVertexArray(s_gpu->vao));
    }

    if (s_gpu->vbo == 0)
    {
        GL_CHECK(glGenBuffers(1, &s_gpu->vbo));
        GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_gpu->vbo));
        GL_CHECK(glBufferData(
            GL_ARRAY_BUFFER,
            GLsizeiptr(sizeof(HD2DWaterVertex) * 64u),
            nullptr,
            GL_DYNAMIC_DRAW));
    }

    if (glctx_caps_get()->has_vao && s_gpu->vao != 0)
    {
        GL_CHECK(glEnableVertexAttribArray(0));
        GL_CHECK(glVertexAttribPointer(
            0, 3, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
            (const void *)offsetof(HD2DWaterVertex, pos)));

        GL_CHECK(glEnableVertexAttribArray(1));
        GL_CHECK(glVertexAttribPointer(
            1, 2, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
            (const void *)offsetof(HD2DWaterVertex, worldPos)));

        GL_CHECK(glEnableVertexAttribArray(2));
        GL_CHECK(glVertexAttribPointer(
            2, 2, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
            (const void *)offsetof(HD2DWaterVertex, localUV)));

        GL_CHECK(glEnableVertexAttribArray(3));
        GL_CHECK(glVertexAttribPointer(
            3, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
            (const void *)offsetof(HD2DWaterVertex, shoreEdges)));

        GL_CHECK(glEnableVertexAttribArray(4));
        GL_CHECK(glVertexAttribPointer(
            4, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
            (const void *)offsetof(HD2DWaterVertex, params)));

        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));

    s_gpu->ready = true;
    return true;
}

static void BindWaterAttribsNoVao()
{
    GL_CHECK(glEnableVertexAttribArray(0));
    GL_CHECK(glVertexAttribPointer(
        0, 3, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
        (const void *)offsetof(HD2DWaterVertex, pos)));
    GL_CHECK(glEnableVertexAttribArray(1));
    GL_CHECK(glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
        (const void *)offsetof(HD2DWaterVertex, worldPos)));
    GL_CHECK(glEnableVertexAttribArray(2));
    GL_CHECK(glVertexAttribPointer(
        2, 2, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
        (const void *)offsetof(HD2DWaterVertex, localUV)));
    GL_CHECK(glEnableVertexAttribArray(3));
    GL_CHECK(glVertexAttribPointer(
        3, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
        (const void *)offsetof(HD2DWaterVertex, shoreEdges)));
    GL_CHECK(glEnableVertexAttribArray(4));
    GL_CHECK(glVertexAttribPointer(
        4, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DWaterVertex)),
        (const void *)offsetof(HD2DWaterVertex, params)));
}

static uint32_t SubmitWaterDraws(
    const float projectionMat[16],
    const HD2DWaterVisualParams &visParams,
    float timeSeconds,
    const HD2DWaterPointLight *lights,
    size_t lightCount,
    const HD2DWaterVertex *waterVerts,
    size_t waterVertCount,
    const HD2DWaterVertex *reflectVerts,
    size_t reflectVertCount,
    bool enableDepthTest)
{
    if (waterVertCount == 0 || waterVerts == nullptr)
    {
        return 0u;
    }
    if (!EnsureWaterGpuResourcesReady())
    {
        return 0u;
    }

    GLint savedProgram = 0;
    GLint savedVao = 0;
    GLint savedVbo = 0;
    GLint savedActiveTex = GL_TEXTURE0;
    GLboolean savedColorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean savedDepthMask = GL_TRUE;
    GLint savedDepthFunc = GL_LEQUAL;
    GLint savedStencilMask = 0xFF;
    GLint savedClearStencil = 0;
    GLint savedStencilFunc = GL_ALWAYS;
    GLint savedStencilRef = 0;
    GLint savedStencilValueMask = 0xFF;
    GLint savedStencilFail = GL_KEEP;
    GLint savedStencilZFail = GL_KEEP;
    GLint savedStencilZPass = GL_KEEP;
    GLint savedBlendSrc = GL_SRC_ALPHA;
    GLint savedBlendDst = GL_ONE_MINUS_SRC_ALPHA;
    GLint savedBlendEq = GL_FUNC_ADD;
    const GLboolean savedDepthTest = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean savedStencilTest = glIsEnabled(GL_STENCIL_TEST);
    const GLboolean savedScissorTest = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean savedBlend = glIsEnabled(GL_BLEND);

    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &savedProgram));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));
    GL_CHECK(glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActiveTex));
    GL_CHECK(glGetBooleanv(GL_COLOR_WRITEMASK, savedColorMask));
    GL_CHECK(glGetBooleanv(GL_DEPTH_WRITEMASK, &savedDepthMask));
    GL_CHECK(glGetIntegerv(GL_DEPTH_FUNC, &savedDepthFunc));
    GL_CHECK(glGetIntegerv(GL_STENCIL_WRITEMASK, &savedStencilMask));
    GL_CHECK(glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &savedClearStencil));
    GL_CHECK(glGetIntegerv(GL_STENCIL_FUNC, &savedStencilFunc));
    GL_CHECK(glGetIntegerv(GL_STENCIL_REF, &savedStencilRef));
    GL_CHECK(glGetIntegerv(GL_STENCIL_VALUE_MASK, &savedStencilValueMask));
    GL_CHECK(glGetIntegerv(GL_STENCIL_FAIL, &savedStencilFail));
    GL_CHECK(glGetIntegerv(GL_STENCIL_PASS_DEPTH_FAIL, &savedStencilZFail));
    GL_CHECK(glGetIntegerv(GL_STENCIL_PASS_DEPTH_PASS, &savedStencilZPass));
    GL_CHECK(glGetIntegerv(GL_BLEND_SRC_RGB, &savedBlendSrc));
    GL_CHECK(glGetIntegerv(GL_BLEND_DST_RGB, &savedBlendDst));
    GL_CHECK(glGetIntegerv(GL_BLEND_EQUATION_RGB, &savedBlendEq));

    const bool hasReflections = (reflectVertCount > 0 && reflectVerts != nullptr);

    GL_CHECK(glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
    GL_CHECK(glDepthMask(GL_FALSE));
    if (enableDepthTest)
    {
        GL_CHECK(glEnable(GL_DEPTH_TEST));
        GL_CHECK(glDepthFunc(GL_LEQUAL));
    }
    else
    {
        GL_CHECK(glDisable(GL_DEPTH_TEST));
    }
    GL_CHECK(glDisable(GL_SCISSOR_TEST));
    GL_CHECK(glEnable(GL_BLEND));
    GL_CHECK(glBlendEquation(GL_FUNC_ADD));
    GL_CHECK(glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA));

    GL_CHECK(glUseProgram(s_gpu->pipeline.program));
    GL_CHECK(glUniformMatrix4fv(s_gpu->uProjectionLoc, 1, GL_FALSE, projectionMat));
    GL_CHECK(glUniform1f(s_gpu->uTimeLoc, timeSeconds));
    if (s_gpu->uSunDirLoc >= 0)
    {
        GL_CHECK(glUniform3f(
            s_gpu->uSunDirLoc, visParams.sunDir[0], visParams.sunDir[1], visParams.sunDir[2]));
    }
    if (s_gpu->uSunGlintColorLoc >= 0)
    {
        GL_CHECK(glUniform4f(
            s_gpu->uSunGlintColorLoc,
            visParams.sunGlintColor[0],
            visParams.sunGlintColor[1],
            visParams.sunGlintColor[2],
            visParams.sunGlintIntensity));
    }
    if (s_gpu->uWaveTintLoc >= 0)
    {
        GL_CHECK(glUniform4f(
            s_gpu->uWaveTintLoc,
            visParams.waveTint[0],
            visParams.waveTint[1],
            visParams.waveTint[2],
            visParams.waveOpacity));
    }
    if (s_gpu->uFoamColorLoc >= 0)
    {
        GL_CHECK(glUniform4f(
            s_gpu->uFoamColorLoc,
            visParams.foamColor[0],
            visParams.foamColor[1],
            visParams.foamColor[2],
            visParams.foamIntensity));
    }
    if (s_gpu->uFresnelParamsLoc >= 0)
    {
        GL_CHECK(glUniform4f(
            s_gpu->uFresnelParamsLoc,
            visParams.fresnelBias,
            visParams.fresnelScale,
            visParams.hdrGlintCap,
            0.0f));
    }

    const size_t clampedLights =
        (lights != nullptr && lightCount > 0)
            ? ((lightCount < HD2D_MAX_WATER_LIGHTS) ? lightCount : HD2D_MAX_WATER_LIGHTS)
            : 0u;
    if (s_gpu->uPointLightCountLoc >= 0)
    {
        GL_CHECK(glUniform1i(s_gpu->uPointLightCountLoc, GLint(clampedLights)));
    }
    if (clampedLights > 0)
    {
        float posRad[HD2D_MAX_WATER_LIGHTS * 4];
        float colFlicker[HD2D_MAX_WATER_LIGHTS * 4];
        for (size_t i = 0; i < clampedLights; ++i)
        {
            posRad[i * 4 + 0] = lights[i].worldX;
            posRad[i * 4 + 1] = lights[i].worldY;
            posRad[i * 4 + 2] = lights[i].radiusTiles;
            posRad[i * 4 + 3] = lights[i].intensity;
            colFlicker[i * 4 + 0] = lights[i].r;
            colFlicker[i * 4 + 1] = lights[i].g;
            colFlicker[i * 4 + 2] = lights[i].b;
            colFlicker[i * 4 + 3] = lights[i].flicker;
        }
        if (s_gpu->uPointLightPosRadLoc >= 0)
        {
            GL_CHECK(glUniform4fv(s_gpu->uPointLightPosRadLoc, GLsizei(clampedLights), posRad));
        }
        if (s_gpu->uPointLightColorLoc >= 0)
        {
            GL_CHECK(glUniform4fv(s_gpu->uPointLightColorLoc, GLsizei(clampedLights), colFlicker));
        }
    }

    if (glctx_caps_get()->has_vao && s_gpu->vao != 0)
    {
        GL_CHECK(glBindVertexArray(s_gpu->vao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_gpu->vbo));

    const size_t waterBytes = waterVertCount * sizeof(HD2DWaterVertex);
    const size_t reflectBytes = hasReflections ? (reflectVertCount * sizeof(HD2DWaterVertex)) : 0u;
    const size_t totalBytes = waterBytes + reflectBytes;
    GL_CHECK(glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(totalBytes), nullptr, GL_DYNAMIC_DRAW));
    GL_CHECK(glBufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(waterBytes), waterVerts));
    if (hasReflections)
    {
        GL_CHECK(glBufferSubData(
            GL_ARRAY_BUFFER, GLintptr(waterBytes), GLsizeiptr(reflectBytes), reflectVerts));
    }
    if (!glctx_caps_get()->has_vao)
    {
        BindWaterAttribsNoVao();
    }
    g_frameStats.vertexUploads++;
    g_frameStats.bytesUploaded += uint64_t(totalBytes);

    uint32_t drawCalls = 0u;

    // Draw Call 1: Batched IsWet water diamonds (wave shimmer, shoreline ripples/foam,
    // Fresnel glints, and lantern/torch point-light reflections). When 2D silhouette
    // reflections are active, stamp stencil == 1 ONLY where depth-tested water passes.
    if (hasReflections)
    {
        GL_CHECK(glStencilMask(0xFF));
        GL_CHECK(glClearStencil(0));
        GL_CHECK(glClear(GL_STENCIL_BUFFER_BIT));
        GL_CHECK(glEnable(GL_STENCIL_TEST));
        GL_CHECK(glStencilFunc(GL_ALWAYS, 1, 0xFF));
        GL_CHECK(glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE));
    }
    else
    {
        GL_CHECK(glDisable(GL_STENCIL_TEST));
    }

    GL_CHECK(glUniform1i(s_gpu->uPassModeLoc, 0));
    GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, GLsizei(waterVertCount)));
    ++drawCalls;
    g_frameStats.drawCalls++;

    // Draw Call 2 (Optional): Inverted faint shoreline silhouette reflections strictly
    // masked to stencil == 1 (visible, depth-unoccluded IsWet water pixels only!).
    if (hasReflections)
    {
        GL_CHECK(glDisable(GL_DEPTH_TEST));
        GL_CHECK(glStencilMask(0x00));
        GL_CHECK(glStencilFunc(GL_EQUAL, 1, 0xFF));
        GL_CHECK(glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP));
        GL_CHECK(glUniform1i(s_gpu->uPassModeLoc, 1));
        GL_CHECK(glDrawArrays(GL_TRIANGLES, GLsizei(waterVertCount), GLsizei(reflectVertCount)));
        ++drawCalls;
        g_frameStats.drawCalls++;
    }

    // Restore ALL touched GL state cleanly before invalidating RenderState cache.
    GL_CHECK(glStencilMask(0xFF));
    GL_CHECK(glStencilFunc(
        (GLenum)savedStencilFunc, savedStencilRef, (GLuint)savedStencilValueMask));
    GL_CHECK(glStencilOp(
        (GLenum)savedStencilFail, (GLenum)savedStencilZFail, (GLenum)savedStencilZPass));
    GL_CHECK(glClearStencil(savedClearStencil));
    if (savedStencilTest)
    {
        GL_CHECK(glEnable(GL_STENCIL_TEST));
    }
    else
    {
        GL_CHECK(glDisable(GL_STENCIL_TEST));
    }
    GL_CHECK(glStencilMask((GLuint)savedStencilMask));

    GL_CHECK(glDepthMask(savedDepthMask));
    GL_CHECK(glDepthFunc((GLenum)savedDepthFunc));
    if (savedDepthTest)
    {
        GL_CHECK(glEnable(GL_DEPTH_TEST));
    }
    else
    {
        GL_CHECK(glDisable(GL_DEPTH_TEST));
    }

    GL_CHECK(glBlendEquation((GLenum)savedBlendEq));
    GL_CHECK(glBlendFunc((GLenum)savedBlendSrc, (GLenum)savedBlendDst));
    if (savedBlend)
    {
        GL_CHECK(glEnable(GL_BLEND));
    }
    else
    {
        GL_CHECK(glDisable(GL_BLEND));
    }

    if (savedScissorTest)
    {
        GL_CHECK(glEnable(GL_SCISSOR_TEST));
    }
    else
    {
        GL_CHECK(glDisable(GL_SCISSOR_TEST));
    }

    GL_CHECK(glColorMask(
        savedColorMask[0], savedColorMask[1], savedColorMask[2], savedColorMask[3]));
    GL_CHECK(glActiveTexture((GLenum)savedActiveTex));
    GL_CHECK(glUseProgram((GLuint)savedProgram));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));

    RenderState_InvalidateCache();
    return drawCalls;
}

static HD2DWaterContext BuildRuntimeContext()
{
    const HD2DFrameDesc &desc = HD2DPassHost_GetCurrentFrameDesc();

    HD2DWaterContext ctx;
    ctx.visualPreset = HD2DPassHost_GetVisualPreset();
    ctx.serverHour = g_ServerTimeHour;
    ctx.serverMinute = g_ServerTimeMinute;
    ctx.lightLevel = g_LightLevel;
    ctx.personalLightLevel = g_PersonalLightLevel;
    ctx.mapIndex = g_CurrentMap;
    ctx.playerX = g_RenderBounds.PlayerX;
    ctx.playerY = g_RenderBounds.PlayerY;
    ctx.windowDrawOffsetX = g_RenderBounds.WindowDrawOffsetX;
    ctx.windowDrawOffsetY = g_RenderBounds.WindowDrawOffsetY;
    ctx.worldDepthRef = desc.worldDepthRef;
    ctx.viewportX = desc.viewportX;
    ctx.viewportY = desc.viewportY;
    ctx.viewportWidth = desc.viewportWidth;
    ctx.viewportHeight = desc.viewportHeight;
    ctx.sceneScale = (desc.sceneScale > 0.001f) ? desc.sceneScale : 1.0f;
    // Wrap ticks modulo ~1 hour so sin() phase stays high precision in float32.
    ctx.timeSeconds = float(g_Ticks % 3600000u) * 0.001f;
    ctx.reflectionsEnabled = HD2DWater_AreReflectionsEnabled();
    return ctx;
}

static const HD2DPass1aSurface *WarmupDryNeighborLookup(int16_t x, int16_t y, int8_t refZ)
{
    static HD2DPass1aSurface s_surf;
    s_surf.tileX = x;
    s_surf.tileY = y;
    s_surf.surfaceZ = refZ;
    s_surf.maxPass1aPriorityZ = float(refZ);
    s_surf.screenCornerY[0] = 10.0f;
    s_surf.screenCornerY[1] = 32.0f;
    s_surf.screenCornerY[2] = 32.0f;
    s_surf.screenCornerY[3] = 54.0f;
    return &s_surf;
}

static void RunWarmUpSelfTestOnce()
{
    if ((s_gpu != nullptr && (s_gpu->warmedUp || s_gpu->warmingUp)) ||
        SDL_GL_GetCurrentContext() == nullptr)
    {
        return;
    }

    if (!EnsureWaterGpuResourcesReady())
    {
        return;
    }

    s_gpu->warmingUp = true;
    const RenderFrameStats savedStats = g_frameStats;

    // Preserve any live frame water tiles across warm-up (e.g. live Classic->HD2D toggle).
    const size_t savedWaterCount = s_waterTileCount;
    HD2DWaterTile *savedTiles = nullptr;
    if (savedWaterCount > 0)
    {
        savedTiles = new HD2DWaterTile[savedWaterCount];
        memcpy(savedTiles, s_waterTiles, savedWaterCount * sizeof(HD2DWaterTile));
    }

    GLint savedFbo = 0;
    GLint savedViewport[4] = { 0, 0, 0, 0 };
    GLfloat savedClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    GLint savedProgram = 0;
    GLint savedVao = 0;
    GLint savedVbo = 0;
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFbo));
    GL_CHECK(glGetIntegerv(GL_VIEWPORT, savedViewport));
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClearColor));
    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &savedProgram));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));

    bool wetMaskOk = false;
    bool depthOcclOk = false;
    uint32_t wetRgb = 0u;
    uint32_t dryRgb = 0u;
    uint32_t openRgb = 0u;
    uint32_t pierRgb = 0u;
    uint32_t singleDraws = 0u;
    uint32_t reflectDraws = 0u;
    double gpuMs = -1.0;

    CRenderFrameBuffer scratch;
    if (scratch.Init(64, 64, TextureGPUFormat::TextureGPUFormat_RGBA8, true))
    {
        float ortho[16];
        HD2DWater_ComputeOrthoMatrix(0, 0, 64, 64, 1.0f, -1024, 1024, ortho);

        auto makeSolidQuad = [](HD2DWaterVertex *dst,
                                float x0,
                                float y0,
                                float x1,
                                float y1,
                                float zDepth,
                                float r,
                                float g,
                                float b) {
            HD2DWaterVertex v = {};
            v.params[0] = r;
            v.params[1] = g;
            v.params[2] = b;
            v.params[3] = 1.0f;
            dst[0] = v; dst[0].pos[0] = x0; dst[0].pos[1] = y0; dst[0].pos[2] = zDepth;
            dst[1] = v; dst[1].pos[0] = x1; dst[1].pos[1] = y0; dst[1].pos[2] = zDepth;
            dst[2] = v; dst[2].pos[0] = x0; dst[2].pos[1] = y1; dst[2].pos[2] = zDepth;
            dst[3] = v; dst[3].pos[0] = x1; dst[3].pos[1] = y0; dst[3].pos[2] = zDepth;
            dst[4] = v; dst[4].pos[0] = x1; dst[4].pos[1] = y1; dst[4].pos[2] = zDepth;
            dst[5] = v; dst[5].pos[0] = x0; dst[5].pos[1] = y1; dst[5].pos[2] = zDepth;
        };

        auto drawDepthPrepass = [&](const HD2DWaterVertex *verts, size_t count) {
            GL_CHECK(glDisable(GL_BLEND));
            GL_CHECK(glDisable(GL_STENCIL_TEST));
            GL_CHECK(glEnable(GL_DEPTH_TEST));
            GL_CHECK(glDepthMask(GL_TRUE));
            GL_CHECK(glDepthFunc(GL_ALWAYS));
            GL_CHECK(glUseProgram(s_gpu->pipeline.program));
            GL_CHECK(glUniformMatrix4fv(s_gpu->uProjectionLoc, 1, GL_FALSE, ortho));
            GL_CHECK(glUniform1i(s_gpu->uPassModeLoc, 2));
            if (glctx_caps_get()->has_vao && s_gpu->vao != 0)
            {
                GL_CHECK(glBindVertexArray(s_gpu->vao));
            }
            GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_gpu->vbo));
            GL_CHECK(glBufferData(
                GL_ARRAY_BUFFER,
                GLsizeiptr(count * sizeof(HD2DWaterVertex)),
                verts,
                GL_DYNAMIC_DRAW));
            if (!glctx_caps_get()->has_vao)
            {
                BindWaterAttribsNoVao();
            }
            GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, GLsizei(count)));
            GL_CHECK(glDepthFunc(GL_LEQUAL));
        };

        const float water1aDepth = 1.220f; // tile (0,0), z=-5 -> (127-5)*0.01 = 1.220
        const float pier1cDepth = 1.270f;  // +5 Z pier/bridge -> 1.270 (closer)

        HD2DWaterContext testCtx;
        testCtx.visualPreset =
            (HD2DPassHost_GetVisualPreset() != 0) ? HD2DPassHost_GetVisualPreset() : 1;
        testCtx.serverHour = 10;
        testCtx.serverMinute = 30;
        testCtx.lightLevel = 2;
        testCtx.worldDepthRef = 0.0f;
        testCtx.viewportWidth = 64;
        testCtx.viewportHeight = 64;
        testCtx.windowDrawOffsetX = -22;
        testCtx.windowDrawOffsetY = -32;
        testCtx.timeSeconds = 1.25f;
        testCtx.reflectionsEnabled = true;

        const HD2DWaterVisualParams visParams = HD2DWater_ComputeVisualParams(testCtx);

        // Warm-up point light sitting right beside the synthetic water diamond so the
        // reflection + Fresnel shader path is visibly exercised with bright HDR glints.
        HD2DWaterPointLight testLight;
        testLight.worldX = 0.5f;
        testLight.worldY = 0.5f;
        testLight.radiusTiles = 4.0f;
        testLight.intensity = 1.4f;
        testLight.r = 1.0f;
        testLight.g = 0.72f;
        testLight.b = 0.30f;
        testLight.flicker = 1.0f;

        // Test 1: IsWet mask isolation — single water diamond centered at (22, 32),
        // adjacent dry land pixel at (54, 32) outside the wet diamond.
        HD2DWater_ClearFrameData();
        const float diamondY[4] = { 10.0f, 32.0f, 32.0f, 54.0f };
        HD2DWater_RecordTile(0, 0, -5, -5.0f, water1aDepth, 22.0f, diamondY, false, false);

        HD2DWaterBatchCounts c1 = HD2DWater_BuildBatches(
            testCtx,
            visParams,
            &WarmupDryNeighborLookup,
            nullptr,
            0,
            s_gpu->waterScratch,
            HD2D_MAX_WATER_VERTICES,
            s_gpu->reflectScratch,
            HD2D_MAX_WATER_REFLECTION_VERTICES);

        HD2DWaterVertex baseBg[6];
        makeSolidQuad(baseBg, 0.0f, 0.0f, 64.0f, 64.0f, water1aDepth, 0.16f, 0.28f, 0.44f);

        GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, scratch.GetFrameBuffer().handle));
        GL_CHECK(glViewport(0, 0, 64, 64));
        GL_CHECK(glClearColor(0.0f, 0.0f, 0.0f, 1.0f));
        GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
        drawDepthPrepass(baseBg, 6);
        singleDraws = SubmitWaterDraws(
            ortho,
            visParams,
            testCtx.timeSeconds,
            &testLight,
            1,
            s_gpu->waterScratch,
            c1.waterVertices,
            nullptr,
            0,
            true);

        uint8_t pxWet[4] = { 0, 0, 0, 0 };
        uint8_t pxDry[4] = { 0, 0, 0, 0 };
        GL_CHECK(glReadPixels(22, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxWet));
        GL_CHECK(glReadPixels(54, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxDry));
        wetRgb = (uint32_t(pxWet[0]) << 16) | (uint32_t(pxWet[1]) << 8) | uint32_t(pxWet[2]);
        dryRgb = (uint32_t(pxDry[0]) << 16) | (uint32_t(pxDry[1]) << 8) | uint32_t(pxDry[2]);
        // Base RGB=(41, 71, 112); wet center must be distinctly brighter, dry right pixel untouched.
        const bool dryUntouched =
            (abs(int(pxDry[0]) - 41) <= 2 && abs(int(pxDry[1]) - 71) <= 2 &&
             abs(int(pxDry[2]) - 112) <= 2);
        const bool wetShaded =
            (int(pxWet[0]) > 55 || int(pxWet[1]) > 85 || int(pxWet[2]) > 125);
        wetMaskOk = dryUntouched && wetShaded && (singleDraws == 1u);

        // Test 2: Depth occlusion (open water x<24 at z=1.220 vs +5 Z pier x>=24 at z=1.270)
        // with BOTH water pass AND stencil-masked reflection pass enabled.
        HD2DShadowCaster pierCaster = {};
        pierCaster.worldX = 0.0f;
        pierCaster.worldY = 0.0f;
        pierCaster.worldZ = 0.0f;
        pierCaster.halfWidth = 18.0f;
        pierCaster.height = 42.0f;
        pierCaster.spriteId = 1u;
        pierCaster.kind = HD2DShadowCasterKind_Static;

        HD2DWaterBatchCounts c2 = HD2DWater_BuildBatches(
            testCtx,
            visParams,
            &WarmupDryNeighborLookup,
            &pierCaster,
            1,
            s_gpu->waterScratch,
            HD2D_MAX_WATER_VERTICES,
            s_gpu->reflectScratch,
            HD2D_MAX_WATER_REFLECTION_VERTICES);

        HD2DWaterVertex splitPier[12];
        makeSolidQuad(splitPier, 0.0f, 0.0f, 24.0f, 64.0f, water1aDepth, 0.16f, 0.28f, 0.44f);
        makeSolidQuad(splitPier + 6, 24.0f, 0.0f, 64.0f, 64.0f, pier1cDepth, 0.55f, 0.40f, 0.25f);

        GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
        drawDepthPrepass(splitPier, 12);
        reflectDraws = SubmitWaterDraws(
            ortho,
            visParams,
            testCtx.timeSeconds,
            &testLight,
            1,
            s_gpu->waterScratch,
            c2.waterVertices,
            s_gpu->reflectScratch,
            c2.reflectionVertices,
            true);

        uint8_t pxOpen[4] = { 0, 0, 0, 0 };
        uint8_t pxPier[4] = { 0, 0, 0, 0 };
        GL_CHECK(glReadPixels(14, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxOpen));
        GL_CHECK(glReadPixels(30, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxPier));
        openRgb = (uint32_t(pxOpen[0]) << 16) | (uint32_t(pxOpen[1]) << 8) | uint32_t(pxOpen[2]);
        pierRgb = (uint32_t(pxPier[0]) << 16) | (uint32_t(pxPier[1]) << 8) | uint32_t(pxPier[2]);
        // Pier base RGB=(140, 102, 64) must remain 100% untouched by water & reflections!
        const bool pierUntouched =
            (abs(int(pxPier[0]) - 140) <= 2 && abs(int(pxPier[1]) - 102) <= 2 &&
             abs(int(pxPier[2]) - 64) <= 2);
        const bool openWaterShaded =
            (int(pxOpen[0]) > 50 || int(pxOpen[1]) > 80 || int(pxOpen[2]) > 120);
        depthOcclOk = pierUntouched && openWaterShaded && (reflectDraws <= 2u);

        // Test 3: Optional GPU timer measurement under XUO_GPU_TIMER=1 (pausing outer query safely).
        const char *envTimer = getenv("XUO_GPU_TIMER");
        if (envTimer != nullptr && envTimer[0] != '\0' && envTimer[0] != '0' &&
            WaterTimerProcsAvailable())
        {
            const bool outerTimer = Render_GpuTimerEnabled();
            if (outerTimer)
            {
                Render_GpuTimerEndFrame();
            }

            constexpr int kIters = 8;
            GLuint query = 0;
            GL_CHECK(glGenQueries(1, &query));
            GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, query));
            for (int it = 0; it < kIters; ++it)
            {
                SubmitWaterDraws(
                    ortho,
                    visParams,
                    testCtx.timeSeconds + float(it) * 0.016f,
                    &testLight,
                    1,
                    s_gpu->waterScratch,
                    c2.waterVertices,
                    s_gpu->reflectScratch,
                    c2.reflectionVertices,
                    true);
            }
            GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
            GLuint64 elapsedNs = 0;
            GL_CHECK(glGetQueryObjectui64v(query, GL_QUERY_RESULT, &elapsedNs));
            GL_CHECK(glDeleteQueries(1, &query));
            gpuMs = double(elapsedNs) / (double(kIters) * 1000000.0);

            if (outerTimer)
            {
                Render_GpuTimerBeginFrame();
            }
        }

        scratch.Free();
    }

    // Restore clean water registry state (and any live frame water tiles) & GL state.
    HD2DWater_ClearFrameData();
    if (savedTiles != nullptr)
    {
        for (size_t i = 0; i < savedWaterCount; ++i)
        {
            const HD2DWaterTile &t = savedTiles[i];
            HD2DWater_RecordTile(
                t.tileX,
                t.tileY,
                t.surfaceZ,
                t.priorityZ,
                t.pass1aDepth,
                t.drawX,
                t.screenCornerY,
                (t.flags & HD2D_WATER_TILE_STRETCHED) != 0u,
                (t.flags & HD2D_WATER_TILE_STATIC) != 0u);
        }
        delete[] savedTiles;
        savedTiles = nullptr;
    }

    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFbo));
    GL_CHECK(glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]));
    GL_CHECK(glClearColor(
        savedClearColor[0], savedClearColor[1], savedClearColor[2], savedClearColor[3]));
    GL_CHECK(glUseProgram((GLuint)savedProgram));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));
    RenderState_InvalidateCache();

    const GLenum err = glGetError();
    Info(
        Renderer,
        "MOD-012 HD2DWater warm-up: preset=%d shader=%d wetMask=%d (wet=0x%06x dry=0x%06x) "
        "depthOccl=%d (open=0x%06x pier=0x%06x) draws=%u reflectDraws=%u gpuMs=%.3f glErr=0x%04x",
        HD2DPassHost_GetVisualPreset(),
        s_gpu->ready ? 1 : 0,
        wetMaskOk ? 1 : 0,
        (unsigned int)wetRgb,
        (unsigned int)dryRgb,
        depthOcclOk ? 1 : 0,
        (unsigned int)openRgb,
        (unsigned int)pierRgb,
        (unsigned int)singleDraws,
        (unsigned int)reflectDraws,
        gpuMs,
        (unsigned int)err);

    g_frameStats = savedStats;
    s_gpu->warmedUp = true;
    s_gpu->warmingUp = false;
}

#endif // defined(USE_GL3) || defined(USE_GLES)

} // namespace

// ---------------------------------------------------------------------------
// Pure C++14 Deterministic Math, IsWet Classification & Batch Builders
// ---------------------------------------------------------------------------

bool HD2DWater_IsWetLandFlags(int64_t tileFlags)
{
    return (uint64_t(tileFlags) & kFlagWet) != 0ULL;
}

bool HD2DWater_IsWetStaticFlags(uint64_t tileFlags, uint8_t tileHeight)
{
    if ((tileFlags & kFlagWet) == 0ULL)
    {
        return false;
    }
    if (tileHeight != 0u)
    {
        return false;
    }
    if ((tileFlags & (kFlagRoof | kFlagBridge | kFlagWall | kFlagInternal)) != 0ULL)
    {
        return false;
    }
    return true;
}

float HD2DWater_ComputeWaterDepth(
    int16_t tileX, int16_t tileY, float worldDepthRef, float maxWaterPriorityZ)
{
    return (float(int(tileX) + int(tileY)) - worldDepthRef) +
           (127.0f + maxWaterPriorityZ) * 0.01f + kWaterDepthBias;
}

HD2DWaterVisualParams HD2DWater_ComputeVisualParams(const HD2DWaterContext &ctx)
{
    HD2DWaterVisualParams out;
    if (ctx.visualPreset == 0)
    {
        out.sunGlintIntensity = 0.0f;
        out.waveOpacity = 0.0f;
        out.foamIntensity = 0.0f;
        out.fresnelScale = 0.0f;
        out.reflectionOpacity = 0.0f;
        return out;
    }

    const bool isGothic = (ctx.visualPreset == 2);
    const bool isDungeon = IsDungeonCoord(ctx.mapIndex, ctx.playerX);
    out.isDungeon = isDungeon;

    float timeHours = 10.5f;
    if (ctx.serverHour == 0u && ctx.serverMinute == 0u)
    {
        if (ctx.lightLevel <= 6u)
        {
            timeHours = 10.5f;
        }
        else if (ctx.lightLevel <= 15u)
        {
            timeHours = 17.25f;
        }
        else
        {
            timeHours = 22.5f;
        }
    }
    else
    {
        timeHours = float(ctx.serverHour % 24u) + float(ctx.serverMinute % 60u) / 60.0f;
    }

    const bool isNight =
        (!isDungeon) && (ctx.lightLevel >= 16u || timeHours < 5.5f || timeHours >= 19.5f);
    out.isNight = isNight;

    // Match MOD-010 solar/lunar azimuth progression so water glints agree with cast shadows.
    float sunElevation = 0.5f;
    if (isDungeon)
    {
        out.sunDir[0] = -0.38f;
        out.sunDir[1] = -0.40f;
        out.sunDir[2] = 0.83f;
        Normalize3(out.sunDir);
        sunElevation = 0.80f;
    }
    else if (isNight)
    {
        const float nightHours = (timeHours >= 19.5f) ? (timeHours - 19.5f) : (timeHours + 4.5f);
        const float nightT = ClampF(nightHours / 10.0f, 0.0f, 1.0f);
        const float azAngle = LerpF(0.45f, 2.65f, nightT);
        out.sunDir[0] = cosf(azAngle) * 0.72f;
        out.sunDir[1] = -0.45f;
        out.sunDir[2] = 0.52f;
        Normalize3(out.sunDir);
        sunElevation = 0.45f;
    }
    else
    {
        const float dayT = ClampF((timeHours - 5.5f) / 14.0f, 0.0f, 1.0f);
        const float azAngle = LerpF(0.25f, 2.85f, dayT);
        const float sinAz = ClampF(sinf(azAngle), 0.0f, 1.0f);
        out.sunDir[0] = cosf(azAngle) * 0.85f;
        out.sunDir[1] = -0.35f - 0.35f * sinAz;
        out.sunDir[2] = 0.34f + 0.34f * sinAz;
        Normalize3(out.sunDir);
        sunElevation = sinAz;
    }

    if (isGothic)
    {
        // Gothic_Chiaroscuro: deep dark-slate moonlit glints & warm ember lantern reflections.
        out.waveTint[0] = isDungeon ? 0.03f : 0.04f;
        out.waveTint[1] = isDungeon ? 0.06f : 0.09f;
        out.waveTint[2] = isDungeon ? 0.10f : 0.16f;
        out.waveOpacity = isDungeon ? 0.12f : 0.15f;

        out.foamColor[0] = isNight ? 0.44f : 0.56f;
        out.foamColor[1] = isNight ? 0.52f : 0.64f;
        out.foamColor[2] = isNight ? 0.66f : 0.74f;
        out.foamIntensity = isDungeon ? 0.20f : 0.28f;

        if (isDungeon)
        {
            out.sunGlintColor[0] = 0.42f;
            out.sunGlintColor[1] = 0.52f;
            out.sunGlintColor[2] = 0.68f;
            out.sunGlintIntensity = 0.22f;
        }
        else if (isNight)
        {
            out.sunGlintColor[0] = 0.62f;
            out.sunGlintColor[1] = 0.74f;
            out.sunGlintColor[2] = 0.96f;
            out.sunGlintIntensity = 0.42f;
        }
        else
        {
            out.sunGlintColor[0] = 0.84f;
            out.sunGlintColor[1] = 0.82f;
            out.sunGlintColor[2] = 0.78f;
            out.sunGlintIntensity = 0.46f;
        }

        out.fresnelBias = 0.04f;
        out.fresnelScale = 0.55f;
        out.reflectionTint[0] = 0.02f;
        out.reflectionTint[1] = 0.03f;
        out.reflectionTint[2] = 0.06f;
        out.reflectionOpacity = 0.28f;
        out.hdrGlintCap = 1.15f;
    }
    else
    {
        // HD2D_Diorama: deep cerulean water with crisp pinpoint sparkles & thin shoreline foam.
        const float goldenT = (!isNight && !isDungeon)
                                  ? ClampF((0.65f - sunElevation) / 0.45f, 0.0f, 1.0f)
                                  : 0.0f;

        out.waveTint[0] = isDungeon ? 0.04f : LerpF(0.04f, 0.08f, goldenT);
        out.waveTint[1] = isDungeon ? 0.10f : LerpF(0.16f, 0.15f, goldenT);
        out.waveTint[2] = isDungeon ? 0.16f : LerpF(0.30f, 0.24f, goldenT);
        out.waveOpacity = isDungeon ? 0.12f : 0.15f;

        out.foamColor[0] = isNight ? 0.54f : LerpF(0.76f, 0.88f, goldenT);
        out.foamColor[1] = isNight ? 0.66f : LerpF(0.86f, 0.82f, goldenT);
        out.foamColor[2] = isNight ? 0.82f : LerpF(0.92f, 0.74f, goldenT);
        out.foamIntensity = isDungeon ? 0.22f : 0.32f;

        if (isDungeon)
        {
            out.sunGlintColor[0] = 0.48f;
            out.sunGlintColor[1] = 0.64f;
            out.sunGlintColor[2] = 0.82f;
            out.sunGlintIntensity = 0.24f;
        }
        else if (isNight)
        {
            out.sunGlintColor[0] = 0.66f;
            out.sunGlintColor[1] = 0.80f;
            out.sunGlintColor[2] = 1.00f;
            out.sunGlintIntensity = 0.42f;
        }
        else
        {
            out.sunGlintColor[0] = 1.00f;
            out.sunGlintColor[1] = LerpF(0.95f, 0.76f, goldenT);
            out.sunGlintColor[2] = LerpF(0.76f, 0.42f, goldenT);
            out.sunGlintIntensity = LerpF(0.48f, 0.56f, goldenT);
        }

        out.fresnelBias = 0.03f;
        out.fresnelScale = 0.58f;
        out.reflectionTint[0] = 0.04f;
        out.reflectionTint[1] = 0.08f;
        out.reflectionTint[2] = 0.14f;
        out.reflectionOpacity = 0.24f;
        out.hdrGlintCap = 1.22f;
    }

    return out;
}

void HD2DWater_ComputeOrthoMatrix(
    int viewportX,
    int viewportY,
    int viewportWidth,
    int viewportHeight,
    float sceneScale,
    int nearZ,
    int farZ,
    float outMat4[16])
{
    memset(outMat4, 0, sizeof(float) * 16u);
    if (viewportWidth <= 0 || viewportHeight <= 0 || farZ == nearZ)
    {
        outMat4[0] = 1.0f;
        outMat4[5] = 1.0f;
        outMat4[10] = 1.0f;
        outMat4[15] = 1.0f;
        return;
    }

    const int right = viewportX + viewportWidth;
    const int neededH = viewportY + viewportHeight;
    const float scale = (sceneScale != 0.0f) ? sceneScale : 1.0f;

    const float scaledRight = float(right) * scale;
    const float scaledLeft = float(viewportX) * scale - (scaledRight - float(right));
    const float scaledBottom = float(neededH) * scale;
    const float scaledTop = float(viewportY) * scale - (scaledBottom - float(neededH));
    const float zNear = float(nearZ);
    const float zFar = float(farZ);

    // Column-major OpenGL orthographic matrix matching HD2DPassHost ApplyWorldViewParamsCallback.
    outMat4[0] = 2.0f / (scaledRight - scaledLeft);
    outMat4[5] = 2.0f / (scaledTop - scaledBottom);
    outMat4[10] = -2.0f / (zFar - zNear);
    outMat4[12] = -(scaledRight + scaledLeft) / (scaledRight - scaledLeft);
    outMat4[13] = -(scaledTop + scaledBottom) / (scaledTop - scaledBottom);
    outMat4[14] = -(zFar + zNear) / (zFar - zNear);
    outMat4[15] = 1.0f;
}

float HD2DWater_EvaluateWaveHeight(float worldX, float worldY, float timeSeconds)
{
    const float p1 = worldX * 3.10f + worldY * 2.35f - timeSeconds * 1.65f;
    const float p2 = worldX * -2.20f + worldY * 4.15f + timeSeconds * 1.25f;
    const float p3 = worldX * 6.40f - worldY * 5.30f - timeSeconds * 2.40f;
    return sinf(p1) * 0.50f + sinf(p2) * 0.32f + sinf(p3) * 0.18f;
}

float HD2DWater_EvaluateFresnel(float ndotv, float f0)
{
    const float c = ClampF(ndotv, 0.0f, 1.0f);
    const float oneMinus = 1.0f - c;
    const float p5 = oneMinus * oneMinus * oneMinus * oneMinus * oneMinus;
    const float base = ClampF(f0, 0.0f, 1.0f);
    return ClampF(base + (1.0f - base) * p5, 0.0f, 1.0f);
}

void HD2DWater_ClearFrameData()
{
    s_waterTileCount = 0;
    ++s_waterGeneration;
    if (s_waterGeneration == 0u)
    {
        memset(s_waterBuckets, 0, sizeof(s_waterBuckets));
        s_waterGeneration = 1u;
    }
}

void HD2DWater_RecordTile(
    int16_t tileX,
    int16_t tileY,
    int8_t surfaceZ,
    float priorityZ,
    float pass1aDepth,
    float drawX,
    const float screenCornerY[4],
    bool isStretched,
    bool isStatic)
{
    WaterTileBucket *bucket = FindOrInsertWaterBucket(tileX, tileY, true);
    if (bucket == nullptr)
    {
        return;
    }

    const uint8_t tileFlags =
        uint8_t((isStretched ? HD2D_WATER_TILE_STRETCHED : 0u) |
                (isStatic ? HD2D_WATER_TILE_STATIC : 0u));

    if (bucket->tileIndex >= 0)
    {
        HD2DWaterTile &existing = s_waterTiles[bucket->tileIndex];
        // Keep the topmost water surface for this (tileX, tileY).
        if (priorityZ >= existing.priorityZ)
        {
            existing.surfaceZ = surfaceZ;
            existing.priorityZ = priorityZ;
            existing.pass1aDepth = pass1aDepth;
            existing.drawX = drawX;
            existing.flags = tileFlags;
            if (screenCornerY != nullptr)
            {
                memcpy(existing.screenCornerY, screenCornerY, sizeof(existing.screenCornerY));
            }
        }
        return;
    }

    if (s_waterTileCount >= HD2D_MAX_WATER_TILES)
    {
        return;
    }

    const int32_t newIdx = int32_t(s_waterTileCount++);
    HD2DWaterTile &entry = s_waterTiles[newIdx];
    entry.tileX = tileX;
    entry.tileY = tileY;
    entry.surfaceZ = surfaceZ;
    entry.flags = tileFlags;
    entry.shoreMask = 0u;
    entry._pad = 0u;
    entry.priorityZ = priorityZ;
    entry.pass1aDepth = pass1aDepth;
    entry.drawX = drawX;
    if (screenCornerY != nullptr)
    {
        memcpy(entry.screenCornerY, screenCornerY, sizeof(entry.screenCornerY));
    }
    else
    {
        memset(entry.screenCornerY, 0, sizeof(entry.screenCornerY));
    }
    bucket->tileIndex = newIdx;
}

bool HD2DWater_HasTileAt(int16_t tileX, int16_t tileY)
{
    const WaterTileBucket *bucket = FindOrInsertWaterBucket(tileX, tileY, false);
    return (bucket != nullptr && bucket->tileIndex >= 0);
}

const HD2DWaterTile *HD2DWater_FindTile(int16_t tileX, int16_t tileY)
{
    const WaterTileBucket *bucket = FindOrInsertWaterBucket(tileX, tileY, false);
    if (bucket == nullptr || bucket->tileIndex < 0)
    {
        return nullptr;
    }
    return &s_waterTiles[bucket->tileIndex];
}

size_t HD2DWater_GetTileCount()
{
    return s_waterTileCount;
}

const HD2DWaterTile *HD2DWater_GetTiles(size_t *outCount)
{
    if (outCount != nullptr)
    {
        *outCount = s_waterTileCount;
    }
    return s_waterTiles;
}

uint8_t HD2DWater_ComputeShoreMaskForTile(
    int16_t tileX, int16_t tileY, int8_t surfaceZ, HD2DWaterSurfaceLookupFn surfaceLookup)
{
    uint8_t mask = 0u;
    if (IsConfirmedDryLandNeighbor(tileX, int16_t(tileY - 1), surfaceZ, surfaceLookup))
    {
        mask |= HD2D_SHORE_N;
    }
    if (IsConfirmedDryLandNeighbor(int16_t(tileX + 1), tileY, surfaceZ, surfaceLookup))
    {
        mask |= HD2D_SHORE_E;
    }
    if (IsConfirmedDryLandNeighbor(tileX, int16_t(tileY + 1), surfaceZ, surfaceLookup))
    {
        mask |= HD2D_SHORE_S;
    }
    if (IsConfirmedDryLandNeighbor(int16_t(tileX - 1), tileY, surfaceZ, surfaceLookup))
    {
        mask |= HD2D_SHORE_W;
    }
    return mask;
}

size_t HD2DWater_SelectNearbyLights(
    const HD2DWaterPointLight *inLights,
    size_t inCount,
    const HD2DWaterContext &ctx,
    HD2DWaterPointLight *outLights,
    size_t maxOut)
{
    if (inLights == nullptr || inCount == 0 || outLights == nullptr || maxOut == 0 ||
        s_waterTileCount == 0)
    {
        return 0u;
    }

    const size_t cap = (maxOut < HD2D_MAX_WATER_LIGHTS) ? maxOut : HD2D_MAX_WATER_LIGHTS;
    float bestScores[HD2D_MAX_WATER_LIGHTS];
    size_t count = 0;

    for (size_t i = 0; i < inCount; ++i)
    {
        const HD2DWaterPointLight &lt = inLights[i];
        if (lt.intensity <= 0.01f || lt.radiusTiles <= 0.1f)
        {
            continue;
        }
        const float dx = lt.worldX - float(ctx.playerX);
        const float dy = lt.worldY - float(ctx.playerY);
        const float distSq = dx * dx + dy * dy;
        if (distSq > 676.0f) // > 26 tiles away
        {
            continue;
        }
        const float score = lt.intensity / (1.0f + distSq * 0.08f);
        if (count < cap)
        {
            outLights[count] = lt;
            bestScores[count] = score;
            ++count;
        }
        else
        {
            size_t minIdx = 0;
            for (size_t k = 1; k < cap; ++k)
            {
                if (bestScores[k] < bestScores[minIdx])
                {
                    minIdx = k;
                }
            }
            if (score > bestScores[minIdx])
            {
                outLights[minIdx] = lt;
                bestScores[minIdx] = score;
            }
        }
    }

    return count;
}

HD2DWaterBatchCounts HD2DWater_BuildBatches(
    const HD2DWaterContext &ctx,
    const HD2DWaterVisualParams &visParams,
    HD2DWaterSurfaceLookupFn surfaceLookup,
    const HD2DShadowCaster *casters,
    size_t casterCount,
    HD2DWaterVertex *outWaterVerts,
    size_t maxWaterVerts,
    HD2DWaterVertex *outReflectVerts,
    size_t maxReflectVerts)
{
    HD2DWaterBatchCounts counts;
    if (ctx.visualPreset == 0 || s_waterTileCount == 0 || outWaterVerts == nullptr)
    {
        return counts;
    }

    const bool doCull = (ctx.viewportWidth > 0 && ctx.viewportHeight > 0);
    float cullMinX = -1e9f;
    float cullMaxX = 1e9f;
    float cullMinY = -1e9f;
    float cullMaxY = 1e9f;
    if (doCull)
    {
        const float scale = (ctx.sceneScale > 0.001f) ? ctx.sceneScale : 1.0f;
        const float right = float(ctx.viewportX + ctx.viewportWidth);
        const float neededH = float(ctx.viewportY + ctx.viewportHeight);
        const float scaledRight = right * scale;
        const float scaledLeft = float(ctx.viewportX) * scale - (scaledRight - right);
        const float scaledBottom = neededH * scale;
        const float scaledTop = float(ctx.viewportY) * scale - (scaledBottom - neededH);
        const float pad = 64.0f;
        cullMinX = scaledLeft - pad;
        cullMaxX = scaledRight + pad;
        cullMinY = scaledTop - pad;
        cullMaxY = scaledBottom + pad;
    }

    // 1. Build batched isometric water diamonds (flat & stretched) with continuous world coords.
    for (size_t i = 0; i < s_waterTileCount; ++i)
    {
        if (counts.waterVertices + 6u > maxWaterVerts)
        {
            break;
        }

        HD2DWaterTile &tile = s_waterTiles[i];
        const float xCenter = tile.drawX;
        const float yTop = tile.screenCornerY[0];
        const float yLeft = tile.screenCornerY[1];
        const float yRight = tile.screenCornerY[2];
        const float yBottom = tile.screenCornerY[3];

        if (doCull)
        {
            const float minY = (yTop < yLeft) ? yTop : yLeft;
            const float maxY = (yBottom > yRight) ? yBottom : yRight;
            if ((xCenter + 22.0f) < cullMinX || (xCenter - 22.0f) > cullMaxX ||
                maxY < cullMinY || minY > cullMaxY)
            {
                continue;
            }
        }

        tile.shoreMask = HD2DWater_ComputeShoreMaskForTile(
            tile.tileX, tile.tileY, tile.surfaceZ, surfaceLookup);
        if (tile.shoreMask != 0u)
        {
            ++counts.shoreTiles;
        }

        const float sN = ((tile.shoreMask & HD2D_SHORE_N) != 0u) ? 1.0f : 0.0f;
        const float sE = ((tile.shoreMask & HD2D_SHORE_E) != 0u) ? 1.0f : 0.0f;
        const float sS = ((tile.shoreMask & HD2D_SHORE_S) != 0u) ? 1.0f : 0.0f;
        const float sW = ((tile.shoreMask & HD2D_SHORE_W) != 0u) ? 1.0f : 0.0f;

        const float cShoreTop =
            ComputeCornerShoreWeight(tile.tileX, tile.tileY, tile.surfaceZ, surfaceLookup);
        const float cShoreLeft = ComputeCornerShoreWeight(
            tile.tileX, int16_t(tile.tileY + 1), tile.surfaceZ, surfaceLookup);
        const float cShoreRight = ComputeCornerShoreWeight(
            int16_t(tile.tileX + 1), tile.tileY, tile.surfaceZ, surfaceLookup);
        const float cShoreBottom = ComputeCornerShoreWeight(
            int16_t(tile.tileX + 1), int16_t(tile.tileY + 1), tile.surfaceZ, surfaceLookup);

        const float waterDepth = HD2DWater_ComputeWaterDepth(
            tile.tileX, tile.tileY, ctx.worldDepthRef, tile.priorityZ);
        // Pass 1a land tiles overlap adjacent SE/SW neighbors by 1-2px with depth +1.0/+2.0.
        // Elevate shared water-only corners slightly above adjacent water Pass 1a depths so
        // open water never shows dark 44x44 tile-grid depth seams, while dry land edges keep
        // exact waterDepth so cliffs/docks/piers still occlude water cleanly.
        const bool waterE = HD2DWater_HasTileAt(int16_t(tile.tileX + 1), tile.tileY);
        const bool waterS = HD2DWater_HasTileAt(tile.tileX, int16_t(tile.tileY + 1));
        const bool waterSE = HD2DWater_HasTileAt(int16_t(tile.tileX + 1), int16_t(tile.tileY + 1));
        const float zTop = waterDepth;
        const float zLeft = waterDepth + (waterS ? 1.02f : 0.0f);
        const float zRight = waterDepth + (waterE ? 1.02f : 0.0f);
        const float zBottom = waterDepth + (waterSE ? 2.02f : ((waterE || waterS) ? 1.02f : 0.0f));

        const float wx = float(tile.tileX);
        const float wy = float(tile.tileY);
        const float isStretchedF = ((tile.flags & HD2D_WATER_TILE_STRETCHED) != 0u) ? 1.0f : 0.0f;
        const float isStaticF = ((tile.flags & HD2D_WATER_TILE_STATIC) != 0u) ? 1.0f : 0.0f;
        const float waveScale = (tile.shoreMask != 0u) ? 0.85f : 1.0f;

        // Shared corners guarantee 100% continuous worldPos across adjacent tiles:
        //   Top=(wx, wy), Left=(wx, wy+1), Right=(wx+1, wy), Bottom=(wx+1, wy+1).
        const HD2DWaterVertex vTop = {
            { xCenter, yTop, zTop },
            { wx, wy },
            { 0.0f, 0.0f },
            { sN, sE, sS, sW },
            { cShoreTop, isStretchedF, isStaticF, waveScale }
        };
        const HD2DWaterVertex vLeft = {
            { xCenter - 22.0f, yLeft, zLeft },
            { wx, wy + 1.0f },
            { 0.0f, 1.0f },
            { sN, sE, sS, sW },
            { cShoreLeft, isStretchedF, isStaticF, waveScale }
        };
        const HD2DWaterVertex vRight = {
            { xCenter + 22.0f, yRight, zRight },
            { wx + 1.0f, wy },
            { 1.0f, 0.0f },
            { sN, sE, sS, sW },
            { cShoreRight, isStretchedF, isStaticF, waveScale }
        };
        const HD2DWaterVertex vBottom = {
            { xCenter, yBottom, zBottom },
            { wx + 1.0f, wy + 1.0f },
            { 1.0f, 1.0f },
            { sN, sE, sS, sW },
            { cShoreBottom, isStretchedF, isStaticF, waveScale }
        };

        const size_t idx = counts.waterVertices;
        outWaterVerts[idx + 0] = vTop;
        outWaterVerts[idx + 1] = vLeft;
        outWaterVerts[idx + 2] = vRight;
        outWaterVerts[idx + 3] = vLeft;
        outWaterVerts[idx + 4] = vBottom;
        outWaterVerts[idx + 5] = vRight;
        counts.waterVertices += 6u;
        ++counts.acceptedTiles;
    }

    // 2. Optional masked 2D inverted silhouette reflections of nearby shoreline casters.
    if (ctx.reflectionsEnabled && visParams.reflectionOpacity > 0.005f &&
        casters != nullptr && casterCount > 0 && outReflectVerts != nullptr &&
        counts.acceptedTiles > 0)
    {
        for (size_t i = 0; i < casterCount; ++i)
        {
            if (counts.reflectionVertices + 6u > maxReflectVerts)
            {
                break;
            }
            const HD2DShadowCaster &c = casters[i];
            if (c.halfWidth < 4.0f || c.height < 14.0f)
            {
                continue;
            }

            const int16_t cx = int16_t(floorf(c.worldX + 0.5f));
            const int16_t cy = int16_t(floorf(c.worldY + 0.5f));
            int8_t nearWaterZ = 0;
            if (!IsNearWaterTile(cx, cy, 3, &nearWaterZ))
            {
                continue;
            }

            const float zAboveWater = c.worldZ - float(nearWaterZ);
            if (zAboveWater < -6.0f || zAboveWater > 24.0f)
            {
                continue;
            }

            const float baseX = (c.worldX - c.worldY) * 22.0f - float(ctx.windowDrawOffsetX);
            const float baseY = (c.worldX + c.worldY) * 22.0f - float(ctx.windowDrawOffsetY) -
                                c.worldZ * 4.0f;
            const float halfW = ClampF(c.halfWidth * 0.72f, 8.0f, 34.0f);
            const float reflH = ClampF(c.height * 0.78f, 16.0f, 84.0f);

            if (doCull &&
                ((baseX + halfW) < cullMinX || (baseX - halfW) > cullMaxX ||
                 (baseY + reflH) < cullMinY || baseY > cullMaxY))
            {
                continue;
            }

            float kindMul = 0.85f;
            if (c.kind == HD2DShadowCasterKind_Mobile)
            {
                kindMul = 1.00f;
            }
            else if (c.kind == HD2DShadowCasterKind_TreeFoliage)
            {
                kindMul = 0.92f;
            }
            else if (c.kind == HD2DShadowCasterKind_Item)
            {
                kindMul = 0.65f;
            }
            const float heightAtten = ClampF(1.0f - (zAboveWater > 0.0f ? zAboveWater / 32.0f : 0.0f), 0.35f, 1.0f);
            const float alpha = ClampF(visParams.reflectionOpacity * kindMul * heightAtten, 0.0f, 0.40f);
            const float tr = visParams.reflectionTint[0];
            const float tg = visParams.reflectionTint[1];
            const float tb = visParams.reflectionTint[2];

            // Mirror downward from caster base onto water surface; strictly clipped to stencil==1.
            const HD2DWaterVertex rTL = {
                { baseX - halfW, baseY, 0.0f },
                { c.worldX - 0.5f, c.worldY },
                { -1.0f, 0.0f },
                { 0.0f, 0.0f, 0.0f, 0.0f },
                { tr, tg, tb, alpha }
            };
            const HD2DWaterVertex rTR = {
                { baseX + halfW, baseY, 0.0f },
                { c.worldX + 0.5f, c.worldY },
                { 1.0f, 0.0f },
                { 0.0f, 0.0f, 0.0f, 0.0f },
                { tr, tg, tb, alpha }
            };
            const HD2DWaterVertex rBL = {
                { baseX - halfW, baseY + reflH, 0.0f },
                { c.worldX - 0.5f, c.worldY + reflH / 44.0f },
                { -1.0f, 1.0f },
                { 0.0f, 0.0f, 0.0f, 0.0f },
                { tr, tg, tb, alpha }
            };
            const HD2DWaterVertex rBR = {
                { baseX + halfW, baseY + reflH, 0.0f },
                { c.worldX + 0.5f, c.worldY + reflH / 44.0f },
                { 1.0f, 1.0f },
                { 0.0f, 0.0f, 0.0f, 0.0f },
                { tr, tg, tb, alpha }
            };

            const size_t idx = counts.reflectionVertices;
            outReflectVerts[idx + 0] = rBL;
            outReflectVerts[idx + 1] = rBR;
            outReflectVerts[idx + 2] = rTL;
            outReflectVerts[idx + 3] = rBR;
            outReflectVerts[idx + 4] = rTR;
            outReflectVerts[idx + 5] = rTL;
            counts.reflectionVertices += 6u;
            ++counts.acceptedReflections;
        }
    }

    return counts;
}

// ---------------------------------------------------------------------------
// Lifecycle, Runtime Toggle & Pass 1b Callback
// ---------------------------------------------------------------------------

void HD2DWater_Init()
{
    if (!s_reflectionsEnvChecked)
    {
        s_reflectionsEnvChecked = true;
        const char *env = getenv("XUO_WATER_REFLECTIONS");
        if (env != nullptr && env[0] == '0')
        {
            s_reflectionsEnabled = false;
        }
    }
    if (s_registered)
    {
        return;
    }
#if defined(USE_GL3) || defined(USE_GLES)
    HD2DPassHost_RegisterPass1b(&HD2DWater_ExecutePass);
#endif
    s_registered = true;
}

void HD2DWater_Shutdown()
{
    HD2DWater_ClearFrameData();
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_registered)
    {
        HD2DPassHost_UnregisterPass1b(&HD2DWater_ExecutePass);
    }
    if (s_gpu != nullptr)
    {
        if (SDL_GL_GetCurrentContext() != nullptr)
        {
            if (s_gpu->vao != 0)
            {
                GL_CHECK(glDeleteVertexArrays(1, &s_gpu->vao));
                s_gpu->vao = 0;
            }
            if (s_gpu->vbo != 0)
            {
                GL_CHECK(glDeleteBuffers(1, &s_gpu->vbo));
                s_gpu->vbo = 0;
            }
            Render_DestroyShaderPipeline(&s_gpu->pipeline);
        }
        delete s_gpu;
        s_gpu = nullptr;
    }
#endif
    s_registered = false;
    s_lastDrawCalls = 0u;
    s_lastTileCount = 0u;
    s_lastReflectionCount = 0u;
}

void HD2DWater_WarmUpOnce()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (!HD2DPassHost_IsActive() || SDL_GL_GetCurrentContext() == nullptr)
    {
        return;
    }
    RunWarmUpSelfTestOnce();
#endif
}

void HD2DWater_SetReflectionsEnabled(bool enabled)
{
    s_reflectionsEnvChecked = true;
    s_reflectionsEnabled = enabled;
}

bool HD2DWater_AreReflectionsEnabled()
{
    if (!s_reflectionsEnvChecked)
    {
        s_reflectionsEnvChecked = true;
        const char *env = getenv("XUO_WATER_REFLECTIONS");
        if (env != nullptr && env[0] == '0')
        {
            s_reflectionsEnabled = false;
        }
    }
    return s_reflectionsEnabled;
}

uint32_t HD2DWater_GetLastDrawCalls()
{
    return s_lastDrawCalls;
}

uint32_t HD2DWater_GetLastTileCount()
{
    return s_lastTileCount;
}

uint32_t HD2DWater_GetLastReflectionCount()
{
    return s_lastReflectionCount;
}

void HD2DWater_ExecutePass()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (!HD2DPassHost_IsActive() || g_renderCmdList == nullptr)
    {
        return;
    }

    if (s_gpu == nullptr || !s_gpu->warmedUp)
    {
        RunWarmUpSelfTestOnce();
    }

    if (s_waterTileCount == 0 || s_gpu == nullptr || !s_gpu->ready)
    {
        s_lastDrawCalls = 0u;
        s_lastTileCount = 0u;
        s_lastReflectionCount = 0u;
        return;
    }

    const HD2DWaterContext ctx = BuildRuntimeContext();
    const HD2DWaterVisualParams visParams = HD2DWater_ComputeVisualParams(ctx);

    // Gather nearby HDR point lights from MOD-008 for water lantern/torch/spell reflections.
    HD2DWaterPointLight allLights[HD2D_MAX_POINT_LIGHTS];
    HD2DWaterPointLight selectedLights[HD2D_MAX_WATER_LIGHTS];
    size_t selectedLightCount = 0u;
    if (ctx.reflectionsEnabled)
    {
        size_t rawLightCount = 0;
        const HD2DPointLight *rawLights = HD2DLighting_GetLights(&rawLightCount);
        if (rawLights != nullptr && rawLightCount > 0)
        {
            const size_t n = (rawLightCount < size_t(HD2D_MAX_POINT_LIGHTS))
                                 ? rawLightCount
                                 : size_t(HD2D_MAX_POINT_LIGHTS);
            for (size_t i = 0; i < n; ++i)
            {
                const HD2DPointLight &lt = rawLights[i];
                allLights[i].worldX = float(lt.worldX) + 0.5f;
                allLights[i].worldY = float(lt.worldY) + 0.5f;
                allLights[i].radiusTiles = ClampF(lt.radius / 38.0f, 1.5f, 10.0f);
                allLights[i].intensity = ClampF(lt.intensity, 0.25f, 2.2f);
                allLights[i].r = lt.r;
                allLights[i].g = lt.g;
                allLights[i].b = lt.b;
                allLights[i].flicker = HD2DLighting_ComputeFlickerMultiplier(
                    lt.flickerPhase, lt.flickerAmp, lt.flickerSpeed, g_Ticks);
            }
            selectedLightCount = HD2DWater_SelectNearbyLights(
                allLights, n, ctx, selectedLights, HD2D_MAX_WATER_LIGHTS);
        }
    }

    size_t casterCount = 0;
    const HD2DShadowCaster *casters = HD2DPassHost_GetShadowCasters(&casterCount);

    const HD2DWaterBatchCounts counts = HD2DWater_BuildBatches(
        ctx,
        visParams,
        &HD2DPassHost_FindPass1aSurface,
        casters,
        casterCount,
        s_gpu->waterScratch,
        HD2D_MAX_WATER_VERTICES,
        s_gpu->reflectScratch,
        HD2D_MAX_WATER_REFLECTION_VERTICES);

    const uint32_t draws = SubmitWaterDraws(
        g_renderCmdList->state.projection,
        visParams,
        ctx.timeSeconds,
        selectedLights,
        selectedLightCount,
        s_gpu->waterScratch,
        counts.waterVertices,
        s_gpu->reflectScratch,
        counts.reflectionVertices,
        true);

    s_lastDrawCalls = draws;
    s_lastTileCount = uint32_t(counts.acceptedTiles);
    s_lastReflectionCount = uint32_t(counts.acceptedReflections);
#endif
}
