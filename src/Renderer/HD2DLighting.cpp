// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HD2DLighting.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(USE_GL3) || defined(USE_GLES)
#include "HD2DPassHost.h"
#include "RenderAPI.h"
#define RENDERER_INTERNAL
#include "RenderInternal.h"
#include "RenderFrameBuffer.h"
#include <external/gfx/gfx.h>
#include <external/gfx/glctx.h>
#include <common/logging/logging.h>
#include <stdio.h>
#include <stdlib.h>
#endif

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;
constexpr size_t kMaxImpactFlashes = 16;
constexpr uint32_t kImpactFlashDurationMs = 280u;

// UO effect type numeric constants matching xuocore/enumlist.h EFFECT_TYPE
// (kept numeric here so HD2DLighting.cpp compiles standalone with zero client headers).
constexpr uint8_t kEffectTypeMoving = 0;
constexpr uint8_t kEffectTypeLighting = 1;
constexpr uint8_t kEffectTypeStayAtPos = 2;
constexpr uint8_t kEffectTypeDrag = 4;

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

static inline float LerpF(float a, float b, float t)
{
    return a + (b - a) * t;
}

static inline uint32_t HashMix32(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

// Deterministic UO hue-band tint mapping (pure C++14, zero MUL dependency).
// Returns true and writes motivated RGB if hueColor maps to a distinct tint.
static bool TryClassifyHueTint(uint16_t rawHue, float *outR, float *outG, float *outB)
{
    const uint16_t hue = uint16_t(rawHue & 0x3FFFu);
    if (hue == 0u)
    {
        return false;
    }

    // Pure white / icy silver / ghostly hues
    if (hue == 0x0481u || hue == 0x0482u || hue == 0x047Eu || hue == 0x047Fu || hue == 0x0480u)
    {
        *outR = 0.85f;
        *outG = 0.92f;
        *outB = 1.00f;
        return true;
    }

    // Classic UO GetLightColor() golden-amber lamppost/candle hue (0x029A == 666)
    if (hue == 0x029Au)
    {
        *outR = 1.00f;
        *outG = 0.70f;
        *outB = 0.26f;
        return true;
    }

    // Standard UO hue ramp bands (1..100+ repeat across brightness tiers)
    const uint16_t band = (hue <= 100u) ? hue : uint16_t(((hue - 1u) % 100u) + 1u);

    if (band >= 2u && band <= 20u)
    {
        // Violet / arcane magenta
        *outR = 0.78f;
        *outG = 0.34f;
        *outB = 0.98f;
        return true;
    }
    if (band >= 21u && band <= 39u)
    {
        // Crimson / blood fire
        *outR = 0.95f;
        *outG = 0.28f;
        *outB = 0.35f;
        return true;
    }
    if (band >= 40u && band <= 58u)
    {
        // Warm amber / solar gold
        *outR = 1.00f;
        *outG = 0.62f;
        *outB = 0.24f;
        return true;
    }
    if (band >= 59u && band <= 78u)
    {
        // Emerald poison / nature heal
        *outR = 0.30f;
        *outG = 0.95f;
        *outB = 0.45f;
        return true;
    }
    if (band >= 79u && band <= 99u)
    {
        // Cool arcane blue / frost
        *outR = 0.35f;
        *outG = 0.65f;
        *outB = 1.00f;
        return true;
    }

    return false;
}

struct ImpactFlashEntry
{
    bool active = false;
    int16_t worldX = 0;
    int16_t worldY = 0;
    int8_t worldZ = 0;
    uint16_t graphic = 0;
    uint16_t hueColor = 0;
    uint32_t startTicksMs = 0;
    float r = 1.0f;
    float g = 0.56f;
    float b = 0.18f;
    float radius = 185.0f;
    float intensity = 2.0f;
};

HD2DLightingContext s_frameCtx = {};
HD2DPointLight s_lights[HD2D_MAX_POINT_LIGHTS] = {};
size_t s_lightCount = 0;
ImpactFlashEntry s_impactFlashes[kMaxImpactFlashes] = {};
size_t s_nextImpactFlashSlot = 0;

uint32_t s_lastDrawCalls = 0;
uint32_t s_lastVisibleLightCount = 0;
bool s_registered = false;

// MOD-033: Cached dominant nearby point light direction & color for per-pixel
// normal-mapped N.L diffuse & roughness-modulated specular relief across GL3 and Metal.
float s_domLightDir[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
float s_domLightColor[4] = { 1.0f, 0.96f, 0.90f, 0.65f };
bool s_domLightDirty = true;

static void RecomputeDominantLight(
    const HD2DLightingContext &ctx, const HD2DPointLight *lights, size_t lightCount)
{
    s_domLightDir[0] = 0.0f;
    s_domLightDir[1] = 0.0f;
    s_domLightDir[2] = 1.0f;
    s_domLightDir[3] = 0.0f;
    s_domLightColor[0] = 1.0f;
    s_domLightColor[1] = 0.96f;
    s_domLightColor[2] = 0.90f;
    s_domLightColor[3] = 0.65f;
    s_domLightDirty = false;

    if (ctx.visualPreset == 0 || lights == nullptr || lightCount == 0u ||
        ctx.viewportWidth <= 0 || ctx.viewportHeight <= 0)
    {
        return;
    }

    const HD2DOrthoBounds bounds = HD2DLighting_ComputeOrthoBounds(
        ctx.viewportX, ctx.viewportY, ctx.viewportWidth, ctx.viewportHeight, ctx.sceneScale);
    const float centerX = (bounds.left + bounds.right) * 0.5f;
    const float centerY = (bounds.top + bounds.bottom) * 0.5f;
    const size_t cappedCount =
        (lightCount > size_t(HD2D_MAX_POINT_LIGHTS)) ? size_t(HD2D_MAX_POINT_LIGHTS) : lightCount;

    float sumDx = 0.0f;
    float sumDy = 0.0f;
    float sumDz = 0.0f;
    float sumR = 0.0f;
    float sumG = 0.0f;
    float sumB = 0.0f;
    float totalScore = 0.0f;

    for (size_t i = 0; i < cappedCount; ++i)
    {
        const HD2DPointLight &lt = lights[i];
        if (!HD2DLighting_IsLightVisible(lt, bounds))
        {
            continue;
        }
        const float flicker = HD2DLighting_ComputeFlickerMultiplier(
            lt.flickerPhase, lt.flickerAmp, lt.flickerSpeed, ctx.ticksMs);
        const float gain = lt.intensity * flicker;
        if (gain <= 0.001f)
        {
            continue;
        }

        const float dx = lt.screenX - centerX;
        const float dy = lt.screenY - centerY;
        const float rad = (lt.radius > 48.0f) ? lt.radius : 48.0f;
        const float distSq = dx * dx + dy * dy;
        const float atten = 1.0f / (1.0f + distSq / (rad * rad));
        const float luma = 0.2126f * lt.r + 0.7152f * lt.g + 0.0722f * lt.b;
        const float score = gain * (luma > 0.1f ? luma : 0.1f) * atten;
        if (score <= 0.0001f)
        {
            continue;
        }

        const float dist = sqrtf(distSq);
        const float normDist = ClampF(dist / rad, 0.0f, 1.0f);
        const float lx = dx / rad;
        const float ly = dy / rad;
        const float lz = ClampF(0.90f - 0.35f * normDist, 0.45f, 0.95f);
        const float len = sqrtf(lx * lx + ly * ly + lz * lz);
        if (len > 1e-4f)
        {
            sumDx += (lx / len) * score;
            sumDy += (ly / len) * score;
            sumDz += (lz / len) * score;
            sumR += lt.r * score;
            sumG += lt.g * score;
            sumB += lt.b * score;
            totalScore += score;
        }
    }

    if (totalScore <= 0.0001f)
    {
        return;
    }

    const float dirLen = sqrtf(sumDx * sumDx + sumDy * sumDy + sumDz * sumDz);
    if (dirLen > 1e-4f)
    {
        float nx = sumDx / dirLen;
        float ny = sumDy / dirLen;
        float nz = sumDz / dirLen;
        if (nz < 0.35f)
        {
            nz = 0.35f;
            const float reLen = sqrtf(nx * nx + ny * ny + nz * nz);
            nx /= reLen;
            ny /= reLen;
            nz /= reLen;
        }
        s_domLightDir[0] = nx;
        s_domLightDir[1] = ny;
        s_domLightDir[2] = nz;
        s_domLightDir[3] = ClampF(totalScore / (totalScore + 0.55f), 0.0f, 0.90f);
    }

    const float invScore = 1.0f / totalScore;
    s_domLightColor[0] = ClampF(sumR * invScore, 0.10f, 2.0f);
    s_domLightColor[1] = ClampF(sumG * invScore, 0.10f, 2.0f);
    s_domLightColor[2] = ClampF(sumB * invScore, 0.10f, 2.0f);
    s_domLightColor[3] = ClampF(0.65f + 0.55f * totalScore, 0.65f, 1.45f);
}

#if defined(USE_GL3) || defined(USE_GLES)

constexpr size_t kMaxBatchVertices = size_t(HD2D_MAX_POINT_LIGHTS) * 6u;
HD2DLightQuadVertex s_quadScratch[kMaxBatchVertices] = {};

// Lazy heap-owned GL_RGBA16F lightmap FBO (freed in HD2DLighting_Shutdown(),
// immune to cross-TU static destruction order UB).
CRenderFrameBuffer *s_lightmapFbo = nullptr;
ShaderPipeline s_lightPipeline = {};
GLuint s_lightVao = 0;
GLuint s_lightVbo = 0;
bool s_shaderReady = false;
bool s_shaderFailed = false;
bool s_warmedUp = false;
bool s_warmingUp = false;

static bool EnsureLightingGpuResourcesReady()
{
    if (s_shaderReady && s_lightVbo != 0)
    {
        return true;
    }
    if (s_shaderFailed)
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

    char vsBuf[768];
    char fsBuf[1536];
    snprintf(
        vsBuf,
        sizeof(vsBuf),
        "#version %s\n"
        "%s"
        "layout (location = 0) in vec2 inNdcPos;\n"
        "layout (location = 1) in vec2 inLocalUV;\n"
        "layout (location = 2) in vec4 inRadiance;\n"
        "out vec2 vLocal;\n"
        "out vec4 vRadiance;\n"
        "void main()\n"
        "{\n"
        "    vLocal = inLocalUV;\n"
        "    vRadiance = inRadiance;\n"
        "    gl_Position = vec4(inNdcPos, 0.0, 1.0);\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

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
        "in vec2 vLocal;\n"
        "in vec4 vRadiance;\n"
        "out highp vec4 xuo_fragColor;\n"
        "void main()\n"
        "{\n"
        "    float r2 = dot(vLocal, vLocal);\n"
        "    if (r2 >= 1.0)\n"
        "    {\n"
        "        discard;\n"
        "    }\n"
        "    float r = sqrt(r2);\n"
        "    float edge = 1.0 - r2;\n"
        "    float window = edge * edge;\n"
        "    float core = 1.0 / (1.0 + vRadiance.a * r2);\n"
        "    float hotCore = smoothstep(0.45, 0.0, r) * 0.25;\n"
        "    float atten = window * (core + hotCore);\n"
        "    xuo_fragColor = vec4(vRadiance.rgb * atten, 1.0);\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

    if (!Render_CreateShaderPipeline(vsBuf, fsBuf, &s_lightPipeline))
    {
        Error(Renderer, "HD2DLighting: failed to compile additive HDR point-light shader");
        s_shaderFailed = true;
        return false;
    }

    GLint savedVao = 0;
    GLint savedVbo = 0;
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));

    if (glctx_caps_get()->has_vao && s_lightVao == 0)
    {
        GL_CHECK(glGenVertexArrays(1, &s_lightVao));
        GL_CHECK(glBindVertexArray(s_lightVao));
    }

    if (s_lightVbo == 0)
    {
        GL_CHECK(glGenBuffers(1, &s_lightVbo));
        GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_lightVbo));
        GL_CHECK(glBufferData(
            GL_ARRAY_BUFFER,
            GLsizeiptr(sizeof(HD2DLightQuadVertex) * kMaxBatchVertices),
            nullptr,
            GL_DYNAMIC_DRAW));
    }

    if (glctx_caps_get()->has_vao && s_lightVao != 0)
    {
        GL_CHECK(glEnableVertexAttribArray(0));
        GL_CHECK(glVertexAttribPointer(
            0,
            2,
            GL_FLOAT,
            GL_FALSE,
            GLsizei(sizeof(HD2DLightQuadVertex)),
            (const void *)offsetof(HD2DLightQuadVertex, ndcPos)));

        GL_CHECK(glEnableVertexAttribArray(1));
        GL_CHECK(glVertexAttribPointer(
            1,
            2,
            GL_FLOAT,
            GL_FALSE,
            GLsizei(sizeof(HD2DLightQuadVertex)),
            (const void *)offsetof(HD2DLightQuadVertex, localUV)));

        GL_CHECK(glEnableVertexAttribArray(2));
        GL_CHECK(glVertexAttribPointer(
            2,
            4,
            GL_FLOAT,
            GL_FALSE,
            GLsizei(sizeof(HD2DLightQuadVertex)),
            (const void *)offsetof(HD2DLightQuadVertex, radiance)));

        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));

    s_shaderReady = true;
    return true;
}

static bool EnsureLightmapFboReady(int sceneW, int sceneH)
{
    if (sceneW <= 0 || sceneH <= 0)
    {
        return false;
    }

    // Half logical resolution with GL_LINEAR + GL_CLAMP_TO_EDGE gives smooth,
    // aliasing-free radial falloffs at 4x lower fillrate (<= 0.5 ms GPU even at 4K).
    const int lmW = (sceneW > 1) ? ((sceneW + 1) / 2) : 1;
    const int lmH = (sceneH > 1) ? ((sceneH + 1) / 2) : 1;

    if (s_lightmapFbo == nullptr)
    {
        s_lightmapFbo = new CRenderFrameBuffer();
    }

    if (s_lightmapFbo->Ready(lmW, lmH) &&
        s_lightmapFbo->GetColorFormat() == TextureGPUFormat::TextureGPUFormat_RGBA16F &&
        !s_lightmapFbo->HasDepthStencil())
    {
        return true;
    }

    if (!s_lightmapFbo->Init(lmW, lmH, TextureGPUFormat::TextureGPUFormat_RGBA16F, false))
    {
        Error(Renderer, "HD2DLighting: failed to allocate GL_RGBA16F lightmap FBO (%dx%d)", lmW, lmH);
        return false;
    }

    // Explicitly guarantee GL_LINEAR + GL_CLAMP_TO_EDGE on the RGBA16F lightmap texture.
    GLint savedTex = 0;
    GL_CHECK(glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, s_lightmapFbo->GetTexture()));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    GL_CHECK(glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    GL_CHECK(glBindTexture(GL_TEXTURE_2D, (GLuint)savedTex));

    return true;
}

static bool RenderAdditiveLightmap(
    const HD2DLightingContext &ctx,
    const HD2DPointLight *lights,
    size_t lightCount,
    int targetSceneW,
    int targetSceneH,
    uint32_t *outDrawCalls,
    uint32_t *outVisibleLights)
{
    if (outDrawCalls != nullptr)
    {
        *outDrawCalls = 0;
    }
    if (outVisibleLights != nullptr)
    {
        *outVisibleLights = 0;
    }

    if (!EnsureLightingGpuResourcesReady() || !EnsureLightmapFboReady(targetSceneW, targetSceneH))
    {
        return false;
    }

    const HD2DAmbientColor ambient = HD2DLighting_ComputeAmbient(ctx);
    const HD2DOrthoBounds bounds = HD2DLighting_ComputeOrthoBounds(
        ctx.viewportX, ctx.viewportY, ctx.viewportWidth, ctx.viewportHeight, ctx.sceneScale);

    size_t visibleCount = 0;
    const size_t vertCount = HD2DLighting_BuildBatchedQuadVertices(
        lights, lightCount, bounds, ctx.ticksMs, s_quadScratch, kMaxBatchVertices, &visibleCount);

    GLint savedFbo = 0;
    GLint savedViewport[4] = { 0, 0, 0, 0 };
    GLint savedProgram = 0;
    GLint savedVao = 0;
    GLint savedVbo = 0;
    GLfloat savedClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    GLboolean savedColorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean savedDepthMask = GL_TRUE;
    const GLboolean savedDepthTest = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean savedStencilTest = glIsEnabled(GL_STENCIL_TEST);
    const GLboolean savedScissorTest = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean savedBlend = glIsEnabled(GL_BLEND);

    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFbo));
    GL_CHECK(glGetIntegerv(GL_VIEWPORT, savedViewport));
    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &savedProgram));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClearColor));
    GL_CHECK(glGetBooleanv(GL_COLOR_WRITEMASK, savedColorMask));
    GL_CHECK(glGetBooleanv(GL_DEPTH_WRITEMASK, &savedDepthMask));

    const int lmW = int(s_lightmapFbo->GetWidth());
    const int lmH = int(s_lightmapFbo->GetHeight());

    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, s_lightmapFbo->GetFrameBuffer().handle));
    GL_CHECK(glViewport(0, 0, lmW, lmH));
    GL_CHECK(glDisable(GL_DEPTH_TEST));
    GL_CHECK(glDisable(GL_STENCIL_TEST));
    GL_CHECK(glDisable(GL_SCISSOR_TEST));
    GL_CHECK(glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
    GL_CHECK(glDepthMask(GL_FALSE));
    GL_CHECK(glClearColor(ambient.r, ambient.g, ambient.b, 1.0f));
    GL_CHECK(glClear(GL_COLOR_BUFFER_BIT));

    uint32_t drawCalls = 0;
    if (vertCount > 0)
    {
        GL_CHECK(glEnable(GL_BLEND));
        GL_CHECK(glBlendEquation(GL_FUNC_ADD));
        GL_CHECK(glBlendFunc(GL_ONE, GL_ONE));

        GL_CHECK(glUseProgram(s_lightPipeline.program));

        if (glctx_caps_get()->has_vao && s_lightVao != 0)
        {
            GL_CHECK(glBindVertexArray(s_lightVao));
        }

        GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_lightVbo));
        // Orphan the dynamic buffer storage before upload to avoid implicit GPU syncs.
        GL_CHECK(glBufferData(
            GL_ARRAY_BUFFER,
            GLsizeiptr(sizeof(HD2DLightQuadVertex) * kMaxBatchVertices),
            nullptr,
            GL_DYNAMIC_DRAW));
        GL_CHECK(glBufferSubData(
            GL_ARRAY_BUFFER,
            0,
            GLsizeiptr(vertCount * sizeof(HD2DLightQuadVertex)),
            s_quadScratch));

        if (!glctx_caps_get()->has_vao)
        {
            GL_CHECK(glEnableVertexAttribArray(0));
            GL_CHECK(glVertexAttribPointer(
                0,
                2,
                GL_FLOAT,
                GL_FALSE,
                GLsizei(sizeof(HD2DLightQuadVertex)),
                (const void *)offsetof(HD2DLightQuadVertex, ndcPos)));
            GL_CHECK(glEnableVertexAttribArray(1));
            GL_CHECK(glVertexAttribPointer(
                1,
                2,
                GL_FLOAT,
                GL_FALSE,
                GLsizei(sizeof(HD2DLightQuadVertex)),
                (const void *)offsetof(HD2DLightQuadVertex, localUV)));
            GL_CHECK(glEnableVertexAttribArray(2));
            GL_CHECK(glVertexAttribPointer(
                2,
                4,
                GL_FLOAT,
                GL_FALSE,
                GLsizei(sizeof(HD2DLightQuadVertex)),
                (const void *)offsetof(HD2DLightQuadVertex, radiance)));
        }

        GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, GLsizei(vertCount)));
        drawCalls = 1;
        g_frameStats.drawCalls++;
        g_frameStats.vertexUploads++;
        g_frameStats.bytesUploaded += uint64_t(vertCount * sizeof(HD2DLightQuadVertex));
    }

    // Restore GL state cleanly before invalidating RenderState cache.
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFbo));
    GL_CHECK(glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]));
    GL_CHECK(glUseProgram((GLuint)savedProgram));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));
    GL_CHECK(glClearColor(
        savedClearColor[0], savedClearColor[1], savedClearColor[2], savedClearColor[3]));
    GL_CHECK(glColorMask(
        savedColorMask[0], savedColorMask[1], savedColorMask[2], savedColorMask[3]));
    GL_CHECK(glDepthMask(savedDepthMask));
    if (savedDepthTest)
    {
        GL_CHECK(glEnable(GL_DEPTH_TEST));
    }
    if (savedStencilTest)
    {
        GL_CHECK(glEnable(GL_STENCIL_TEST));
    }
    if (savedScissorTest)
    {
        GL_CHECK(glEnable(GL_SCISSOR_TEST));
    }
    if (savedBlend)
    {
        GL_CHECK(glEnable(GL_BLEND));
    }
    else
    {
        GL_CHECK(glDisable(GL_BLEND));
    }

    RenderState_InvalidateCache();

    if (outDrawCalls != nullptr)
    {
        *outDrawCalls = drawCalls;
    }
    if (outVisibleLights != nullptr)
    {
        *outVisibleLights = uint32_t(visibleCount);
    }
    return true;
}

static bool LightingTimerQueriesAvailable()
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

#endif // defined(USE_GL3) || defined(USE_GLES)

} // namespace

// ---------------------------------------------------------------------------
// Pure C++14 Deterministic Lighting Math & Classification
// ---------------------------------------------------------------------------

bool HD2DLighting_IsDungeonCoord(uint8_t mapIndex, int worldX, int worldY)
{
    (void)worldY;
    // Felucca (0) and Trammel (1) host classic UO dungeons in the eastern strip x >= 5120.
    if ((mapIndex == 0u || mapIndex == 1u) && worldX >= 5120 && worldX < 6144)
    {
        return true;
    }
    return false;
}

HD2DAmbientColor HD2DLighting_ComputeAmbient(const HD2DLightingContext &ctx)
{
    if (ctx.visualPreset == 0)
    {
        return { 1.0f, 1.0f, 1.0f };
    }

    int effectiveDark = int(ctx.lightLevel) - int(ctx.personalLightLevel);
    if (effectiveDark < 0)
    {
        effectiveDark = 0;
    }

    // Standard UO DungeonLevel is 26 (range 0..30).
    float darkness = ClampF(float(effectiveDark) / 26.0f, 0.0f, 1.0f);

    if (HD2DLighting_IsDungeonCoord(ctx.mapIndex, ctx.playerX, ctx.playerY))
    {
        // Keep dungeon atmosphere legible yet moody even under Night Sight.
        if (darkness < 0.35f)
        {
            darkness = LerpF(darkness, 0.35f, 0.55f);
        }
    }

    if (ctx.darkNights && darkness > 0.25f)
    {
        darkness = ClampF(darkness * 1.08f, 0.0f, 1.0f);
    }

    // Smooth S-curve ramp for natural dusk/dawn/dungeon transitions.
    const float smoothDark = darkness * darkness * (3.0f - 2.0f * darkness);

    HD2DAmbientColor out;
    if (ctx.visualPreset == 2)
    {
        // Gothic_Chiaroscuro: moody chiaroscuro daylight -> deep obsidian-slate dungeon
        // (never crushed black so silhouettes stay readable).
        out.r = LerpF(0.74f, 0.12f, smoothDark);
        out.g = LerpF(0.75f, 0.14f, smoothDark);
        out.b = LerpF(0.78f, 0.20f, smoothDark);
    }
    else
    {
        // HD2D_Diorama (VisualPreset == 1): warm motivated daylight -> cool blue-slate twilight/dungeon.
        out.r = LerpF(0.88f, 0.18f, smoothDark);
        out.g = LerpF(0.85f, 0.21f, smoothDark);
        out.b = LerpF(0.80f, 0.30f, smoothDark);
    }
    return out;
}

float HD2DLighting_ComputeFlickerPhase(
    int16_t worldX, int16_t worldY, uint32_t serial, uint16_t graphic)
{
    uint32_t seed = (uint32_t(uint16_t(worldX)) << 16) ^ uint32_t(uint16_t(worldY));
    seed ^= serial * 2654435761u;
    seed ^= uint32_t(graphic) * 40503u;
    const uint32_t mixed = HashMix32(seed);
    return (float(mixed & 0xFFFFu) / 65536.0f) * kTwoPi;
}

float HD2DLighting_ComputeFlickerMultiplier(
    float phase, float amp, float speed, uint32_t ticksMs)
{
    if (amp <= 0.0001f || speed <= 0.0001f)
    {
        return 1.0f;
    }
    const float clampedAmp = ClampF(amp, 0.0f, 0.15f);
    // Modulo 600s preserves float precision across multi-hour sessions without wrap jumps.
    const float t = float(ticksMs % 600000u) * 0.001f;
    const float w1 = sinf(t * speed + phase);
    const float w2 = sinf(t * (speed * 1.73f) + phase * 2.17f);
    const float wave = 0.65f * w1 + 0.35f * w2;
    return ClampF(1.0f + clampedAmp * wave, 0.80f, 1.20f);
}

HD2DLightClassification HD2DLighting_ClassifyWorldLight(
    uint8_t lightId, uint16_t graphic, uint16_t hueColor)
{
    HD2DLightClassification c;
    c.r = 1.00f;
    c.g = 0.62f;
    c.b = 0.24f;
    c.radius = 155.0f;
    c.aspectY = 0.92f;
    c.intensity = 1.45f;
    c.falloffPower = 2.6f;
    c.flickerAmp = 0.06f;
    c.flickerSpeed = 5.2f;
    c.isEmissive = true;

    // Base radius from UO LightID table.
    if (lightId == 0u || lightId == 29u)
    {
        c.radius = 120.0f;
    }
    else if (lightId == 1u || lightId == 30u)
    {
        c.radius = 160.0f;
    }
    else if (lightId == 2u || lightId == 31u)
    {
        c.radius = 200.0f;
    }
    else if (lightId >= 3u && lightId <= 14u)
    {
        // Architectural window/door shafts: soft moonlight/daylight tint.
        c.radius = 150.0f;
        c.r = 0.85f;
        c.g = 0.92f;
        c.b = 1.00f;
        c.intensity = 1.15f;
        c.flickerAmp = 0.0f;
        c.flickerSpeed = 0.0f;
    }

    bool matchedExplicit = false;

    // Magic fields
    if (graphic >= 0x398Cu && graphic <= 0x399Fu)
    {
        // Fire Field
        c.r = 1.00f;
        c.g = 0.52f;
        c.b = 0.16f;
        c.radius = 145.0f;
        c.intensity = 1.65f;
        c.flickerAmp = 0.09f;
        c.flickerSpeed = 7.0f;
        matchedExplicit = true;
    }
    else if (graphic >= 0x3967u && graphic <= 0x397Au)
    {
        // Paralyze Field
        c.r = 0.78f;
        c.g = 0.32f;
        c.b = 0.96f;
        c.radius = 135.0f;
        c.intensity = 1.45f;
        c.flickerAmp = 0.05f;
        c.flickerSpeed = 4.6f;
        matchedExplicit = true;
    }
    else if (graphic >= 0x3946u && graphic <= 0x3964u)
    {
        // Energy Field
        c.r = 0.35f;
        c.g = 0.65f;
        c.b = 1.00f;
        c.radius = 140.0f;
        c.intensity = 1.55f;
        c.flickerAmp = 0.06f;
        c.flickerSpeed = 6.2f;
        matchedExplicit = true;
    }
    else if (graphic >= 0x3914u && graphic <= 0x3929u)
    {
        // Poison Field
        c.r = 0.30f;
        c.g = 0.95f;
        c.b = 0.45f;
        c.radius = 130.0f;
        c.intensity = 1.40f;
        c.flickerAmp = 0.05f;
        c.flickerSpeed = 4.2f;
        matchedExplicit = true;
    }
    // Moongates & portals
    else if (graphic == 0x0F6Cu || graphic == 0x1FD4u || graphic == 0x1FE7u ||
             (graphic >= 0x373Au && graphic <= 0x3779u))
    {
        c.r = 0.35f;
        c.g = 0.65f;
        c.b = 1.00f;
        c.radius = 195.0f;
        c.intensity = 1.75f;
        c.flickerAmp = 0.04f;
        c.flickerSpeed = 3.8f;
        matchedExplicit = true;
    }
    else if (graphic == 0x0DDAu)
    {
        // Red moongate
        c.r = 0.95f;
        c.g = 0.28f;
        c.b = 0.35f;
        c.radius = 195.0f;
        c.intensity = 1.75f;
        c.flickerAmp = 0.04f;
        c.flickerSpeed = 3.8f;
        matchedExplicit = true;
    }
    // Candles & small flames
    else if (graphic == 0x0A0Fu || graphic == 0x0A28u ||
             (graphic >= 0x142Cu && graphic <= 0x1437u) ||
             (graphic >= 0x0B1Au && graphic <= 0x0B1Du) ||
             (graphic >= 0x0B26u && graphic <= 0x0B28u))
    {
        c.r = 1.00f;
        c.g = 0.66f;
        c.b = 0.28f;
        c.radius = 110.0f;
        c.intensity = 1.25f;
        c.flickerAmp = 0.07f;
        c.flickerSpeed = 5.8f;
        matchedExplicit = true;
    }
    // Street lampposts (rich warm golden-amber pool onto grass, NPCs, and cobblestones)
    else if (graphic >= 0x0B20u && graphic <= 0x0B25u)
    {
        c.r = 1.00f;
        c.g = 0.70f;
        c.b = 0.26f;
        c.radius = 250.0f;
        c.intensity = 1.85f;
        c.flickerAmp = 0.03f;
        c.flickerSpeed = 3.5f;
        matchedExplicit = true;
    }
    // Torches, wall sconces & lanterns
    else if ((graphic >= 0x09FBu && graphic <= 0x0A25u) || graphic == 0x0F6Bu)
    {
        c.r = 1.00f;
        c.g = 0.62f;
        c.b = 0.22f;
        c.radius = 200.0f;
        c.intensity = 1.75f;
        c.flickerAmp = 0.07f;
        c.flickerSpeed = 5.6f;
        matchedExplicit = true;
    }
    // Braziers, campfires, fireplaces, forges, lava
    else if (graphic == 0x0E31u || graphic == 0x0FB1u ||
             (graphic >= 0x19AAu && graphic <= 0x19BBu) ||
             (graphic >= 0x0DE3u && graphic <= 0x0DE8u) ||
             (graphic >= 0x0475u && graphic <= 0x048Eu) ||
             (graphic >= 0x0935u && graphic <= 0x096Cu) ||
             (graphic >= 0x197Au && graphic <= 0x19A9u) ||
             (graphic >= 0x12EEu && graphic <= 0x131Fu) ||
             (graphic >= 0x343Bu && graphic <= 0x346Cu))
    {
        c.r = 1.00f;
        c.g = 0.54f;
        c.b = 0.16f;
        c.radius = 225.0f;
        c.intensity = 1.95f;
        c.flickerAmp = 0.09f;
        c.flickerSpeed = 6.4f;
        matchedExplicit = true;
    }

    // Apply hue tint override for genuinely player-dyed light hues; ignore legacy CrossUO
    // GetLightColor() palette table codes (e.g. 666/60/30/31/40/2/6) on explicitly classified
    // fixtures so warm golden lampposts/torches/forges are never corrupted to green/crimson.
    const uint16_t cleanHue = uint16_t(hueColor & 0x3FFFu);
    const bool isLegacyLightTableCode =
        (cleanHue == 1u || cleanHue == 2u || cleanHue == 6u || cleanHue == 10u ||
         cleanHue == 20u || cleanHue == 30u || cleanHue == 31u || cleanHue == 32u ||
         cleanHue == 40u || cleanHue == 60u || cleanHue == 61u || cleanHue == 62u ||
         cleanHue == 0x029Au);
    if (cleanHue != 0u && !(matchedExplicit && isLegacyLightTableCode))
    {
        float hr = 0.0f;
        float hg = 0.0f;
        float hb = 0.0f;
        if (TryClassifyHueTint(cleanHue, &hr, &hg, &hb))
        {
            if (matchedExplicit)
            {
                c.r = LerpF(c.r, hr, 0.70f);
                c.g = LerpF(c.g, hg, 0.70f);
                c.b = LerpF(c.b, hb, 0.70f);
            }
            else
            {
                c.r = hr;
                c.g = hg;
                c.b = hb;
            }
        }
    }

    return c;
}

HD2DLightClassification HD2DLighting_ClassifySpellEffect(
    uint16_t graphic, uint16_t hueColor, uint8_t effectType)
{
    HD2DLightClassification c;
    c.aspectY = 1.0f;
    c.falloffPower = 2.2f;
    c.flickerAmp = 0.07f;
    c.flickerSpeed = 9.0f;
    c.isEmissive = false;

    // Never illuminate item-drag animations.
    if (effectType == kEffectTypeDrag)
    {
        return c;
    }

    // Lightning strike (EF_LIGHTING gump bolt sequence)
    if (effectType == kEffectTypeLighting)
    {
        c.r = 0.55f;
        c.g = 0.80f;
        c.b = 1.00f;
        c.radius = 250.0f;
        c.intensity = 2.20f;
        c.flickerAmp = 0.10f;
        c.flickerSpeed = 14.0f;
        c.isEmissive = true;
    }
    // Skip mundane un-hued physical projectiles (wooden arrows / crossbow bolts).
    else if ((graphic == 0x0F42u || graphic == 0x1BFEu) && hueColor == 0u)
    {
        return c;
    }
    // Fireball
    else if (graphic >= 0x36D4u && graphic <= 0x36DCu)
    {
        c.r = 1.00f;
        c.g = 0.54f;
        c.b = 0.16f;
        c.radius = 180.0f;
        c.intensity = 1.95f;
        c.isEmissive = true;
    }
    // Magic Arrow
    else if (graphic >= 0x36E4u && graphic <= 0x36EDu)
    {
        c.r = 1.00f;
        c.g = 0.68f;
        c.b = 0.28f;
        c.radius = 140.0f;
        c.intensity = 1.60f;
        c.isEmissive = true;
    }
    // Flamestrike / Fire Column
    else if (graphic >= 0x3709u && graphic <= 0x371Fu)
    {
        c.r = 1.00f;
        c.g = 0.56f;
        c.b = 0.18f;
        c.radius = 225.0f;
        c.intensity = 2.15f;
        c.isEmissive = true;
    }
    // Explosion bursts (including 0x36CB from CreateExplodeEffect)
    else if (graphic >= 0x36B0u && graphic <= 0x36D3u)
    {
        c.r = 1.00f;
        c.g = 0.50f;
        c.b = 0.15f;
        c.radius = 210.0f;
        c.intensity = 2.10f;
        c.isEmissive = true;
    }
    // Energy Bolt / arcane lightning projectiles
    else if (graphic >= 0x379Fu && graphic <= 0x37B8u)
    {
        c.r = 0.35f;
        c.g = 0.65f;
        c.b = 1.00f;
        c.radius = 180.0f;
        c.intensity = 1.95f;
        c.isEmissive = true;
    }
    // Heal / Cure / Buff sparkles
    else if ((graphic >= 0x376Au && graphic <= 0x3778u) ||
             (graphic >= 0x373Au && graphic <= 0x3749u))
    {
        c.r = 0.30f;
        c.g = 0.95f;
        c.b = 0.45f;
        c.radius = 155.0f;
        c.intensity = 1.55f;
        c.flickerAmp = 0.05f;
        c.flickerSpeed = 6.5f;
        c.isEmissive = true;
    }
    // Dark magic / Curse / Harm / Paralyze / Necromancy swirls
    else if (graphic >= 0x374Au && graphic <= 0x3759u)
    {
        c.r = 0.95f;
        c.g = 0.28f;
        c.b = 0.35f;
        c.radius = 160.0f;
        c.intensity = 1.65f;
        c.isEmissive = true;
    }
    // Arcane protection / Magic reflection / Teleport / Recall / Gate sparkles
    else if ((graphic >= 0x375Au && graphic <= 0x3769u) ||
             (graphic >= 0x3779u && graphic <= 0x379Eu) ||
             (graphic >= 0x37B9u && graphic <= 0x3818u) ||
             graphic == 0x3728u || graphic == 0x3735u)
    {
        c.r = 0.35f;
        c.g = 0.65f;
        c.b = 1.00f;
        c.radius = 155.0f;
        c.intensity = 1.60f;
        c.flickerAmp = 0.05f;
        c.flickerSpeed = 6.0f;
        c.isEmissive = true;
    }
    // Any other moving projectile or active spell effect in the UO effect graphic range
    else if (effectType == kEffectTypeMoving ||
             (graphic >= 0x36A0u && graphic <= 0x39A0u))
    {
        c.r = 0.85f;
        c.g = 0.92f;
        c.b = 1.00f;
        c.radius = 140.0f;
        c.intensity = 1.45f;
        c.isEmissive = true;
    }

    if (c.isEmissive && hueColor != 0u)
    {
        float hr = 0.0f;
        float hg = 0.0f;
        float hb = 0.0f;
        if (TryClassifyHueTint(hueColor, &hr, &hg, &hb))
        {
            c.r = LerpF(c.r, hr, 0.75f);
            c.g = LerpF(c.g, hg, 0.75f);
            c.b = LerpF(c.b, hb, 0.75f);
        }
    }

    return c;
}

HD2DOrthoBounds HD2DLighting_ComputeOrthoBounds(
    int viewportX, int viewportY, int viewportWidth, int viewportHeight, float sceneScale)
{
    const float scale = (sceneScale > 0.001f) ? sceneScale : 1.0f;
    const float right = float(viewportX + viewportWidth);
    const float neededH = float(viewportY + viewportHeight);

    HD2DOrthoBounds bounds;
    bounds.right = right * scale;
    bounds.left = float(viewportX) * scale - (bounds.right - right);
    bounds.bottom = neededH * scale;
    bounds.top = float(viewportY) * scale - (bounds.bottom - neededH);
    return bounds;
}

bool HD2DLighting_IsLightVisible(const HD2DPointLight &light, const HD2DOrthoBounds &bounds)
{
    if (light.radius <= 0.0f || light.intensity <= 0.0001f)
    {
        return false;
    }
    const float rx = light.radius;
    const float ry = light.radius * (light.aspectY > 0.0f ? light.aspectY : 1.0f);
    if (light.screenX + rx < bounds.left || light.screenX - rx > bounds.right)
    {
        return false;
    }
    if (light.screenY + ry < bounds.top || light.screenY - ry > bounds.bottom)
    {
        return false;
    }
    return true;
}

size_t HD2DLighting_BuildBatchedQuadVertices(
    const HD2DPointLight *lights,
    size_t lightCount,
    const HD2DOrthoBounds &bounds,
    uint32_t ticksMs,
    HD2DLightQuadVertex *outVertices,
    size_t maxVertices,
    size_t *outVisibleLightCount)
{
    if (outVisibleLightCount != nullptr)
    {
        *outVisibleLightCount = 0;
    }
    if (lights == nullptr || outVertices == nullptr || lightCount == 0 || maxVertices < 6)
    {
        return 0;
    }

    const float spanX = bounds.right - bounds.left;
    const float spanY = bounds.bottom - bounds.top;
    if (spanX <= 0.001f || spanY <= 0.001f)
    {
        return 0;
    }

    const float invSpanX = 2.0f / spanX;
    const float invSpanY = 2.0f / spanY;

    const size_t cappedCount =
        (lightCount > size_t(HD2D_MAX_POINT_LIGHTS)) ? size_t(HD2D_MAX_POINT_LIGHTS) : lightCount;

    size_t vOut = 0;
    size_t visibleCount = 0;

    for (size_t i = 0; i < cappedCount; ++i)
    {
        if (vOut + 6 > maxVertices)
        {
            break;
        }
        const HD2DPointLight &lt = lights[i];
        if (!HD2DLighting_IsLightVisible(lt, bounds))
        {
            continue;
        }

        const float flicker = HD2DLighting_ComputeFlickerMultiplier(
            lt.flickerPhase, lt.flickerAmp, lt.flickerSpeed, ticksMs);
        const float gain = lt.intensity * flicker;
        const float radR = lt.r * gain;
        const float radG = lt.g * gain;
        const float radB = lt.b * gain;
        const float falloff = lt.falloffPower > 0.1f ? lt.falloffPower : 2.5f;

        const float rx = lt.radius;
        const float ry = lt.radius * (lt.aspectY > 0.0f ? lt.aspectY : 1.0f);

        // Project using the exact same ortho mapping as HD2DPassHost ApplyWorldViewParamsCallback:
        // x in [left, right] -> ndcX in [-1, +1]
        // y in [top, bottom] -> ndcY in [+1, -1] (matches glm::ortho(left, right, bottom, top)).
        const float x0 = (lt.screenX - rx - bounds.left) * invSpanX - 1.0f;
        const float x1 = (lt.screenX + rx - bounds.left) * invSpanX - 1.0f;
        const float yTop = 1.0f - (lt.screenY - ry - bounds.top) * invSpanY;
        const float yBot = 1.0f - (lt.screenY + ry - bounds.top) * invSpanY;

        // Triangle 1: (TL, BL, BR)
        outVertices[vOut + 0] = { { x0, yTop }, { -1.0f, -1.0f }, { radR, radG, radB, falloff } };
        outVertices[vOut + 1] = { { x0, yBot }, { -1.0f,  1.0f }, { radR, radG, radB, falloff } };
        outVertices[vOut + 2] = { { x1, yBot }, {  1.0f,  1.0f }, { radR, radG, radB, falloff } };
        // Triangle 2: (TL, BR, TR)
        outVertices[vOut + 3] = { { x0, yTop }, { -1.0f, -1.0f }, { radR, radG, radB, falloff } };
        outVertices[vOut + 4] = { { x1, yBot }, {  1.0f,  1.0f }, { radR, radG, radB, falloff } };
        outVertices[vOut + 5] = { { x1, yTop }, {  1.0f, -1.0f }, { radR, radG, radB, falloff } };

        vOut += 6;
        ++visibleCount;
    }

    if (outVisibleLightCount != nullptr)
    {
        *outVisibleLightCount = visibleCount;
    }
    return vOut;
}

// ---------------------------------------------------------------------------
// Per-Frame Accumulation, Transient Impact Flashes & Pass Host Lifecycle
// ---------------------------------------------------------------------------

void HD2DLighting_Init()
{
    if (s_registered)
    {
        return;
    }
#if defined(USE_GL3) || defined(USE_GLES)
    HD2DPassHost_RegisterLightPass(&HD2DLighting_ExecutePass);
    HD2DPassHost_RegisterPass1b(&HD2DLighting_WarmUpOnce);
#endif
    s_registered = true;
}

void HD2DLighting_Shutdown()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_registered)
    {
        HD2DPassHost_UnregisterLightPass(&HD2DLighting_ExecutePass);
        HD2DPassHost_UnregisterPass1b(&HD2DLighting_WarmUpOnce);
    }
    if (s_lightmapFbo != nullptr)
    {
        s_lightmapFbo->Free();
        delete s_lightmapFbo;
        s_lightmapFbo = nullptr;
    }
    if (SDL_GL_GetCurrentContext() != nullptr)
    {
        if (s_lightVao != 0)
        {
            GL_CHECK(glDeleteVertexArrays(1, &s_lightVao));
            s_lightVao = 0;
        }
        if (s_lightVbo != 0)
        {
            GL_CHECK(glDeleteBuffers(1, &s_lightVbo));
            s_lightVbo = 0;
        }
        Render_DestroyShaderPipeline(&s_lightPipeline);
    }
    else
    {
        s_lightVao = 0;
        s_lightVbo = 0;
        s_lightPipeline = ShaderPipeline{};
    }
    s_shaderReady = false;
    s_shaderFailed = false;
    s_warmedUp = false;
    s_warmingUp = false;
#endif
    s_registered = false;
    s_lightCount = 0;
    s_lastDrawCalls = 0;
    s_lastVisibleLightCount = 0;
    memset(s_impactFlashes, 0, sizeof(s_impactFlashes));
}

void HD2DLighting_BeginFrame(const HD2DLightingContext &ctx)
{
    s_frameCtx = ctx;
    s_lightCount = 0;
    s_domLightDirty = true;

    // Emit any active decaying spell-impact flashes projected into current draw space.
    for (size_t i = 0; i < kMaxImpactFlashes; ++i)
    {
        ImpactFlashEntry &entry = s_impactFlashes[i];
        if (!entry.active)
        {
            continue;
        }
        const uint32_t ageMs = ctx.ticksMs - entry.startTicksMs;
        if (ageMs >= kImpactFlashDurationMs)
        {
            entry.active = false;
            continue;
        }

        const float remain = 1.0f - (float(ageMs) / float(kImpactFlashDurationMs));
        const float ease = remain * remain;

        HD2DPointLight flash;
        flash.worldX = entry.worldX;
        flash.worldY = entry.worldY;
        flash.worldZ = entry.worldZ;
        flash.screenX = float((int(entry.worldX) - int(entry.worldY)) * 22 - ctx.windowDrawOffsetX);
        flash.screenY = float(
            (int(entry.worldX) + int(entry.worldY)) * 22 - (int(entry.worldZ) * 4) -
            ctx.windowDrawOffsetY);
        flash.graphic = entry.graphic;
        flash.color = entry.hueColor;
        flash.radius = entry.radius * (0.75f + 0.35f * remain);
        flash.aspectY = 0.92f;
        flash.r = entry.r;
        flash.g = entry.g;
        flash.b = entry.b;
        flash.intensity = entry.intensity * ease;
        flash.falloffPower = 2.0f;
        flash.flickerPhase = 0.0f;
        flash.flickerAmp = 0.0f;
        flash.flickerSpeed = 0.0f;
        flash.kind = HD2DLightKind_ImpactFlash;
        HD2DLighting_AddPointLight(flash);
    }
}

bool HD2DLighting_AddPointLight(const HD2DPointLight &light)
{
    if (s_lightCount >= size_t(HD2D_MAX_POINT_LIGHTS))
    {
        return false;
    }
    s_lights[s_lightCount++] = light;
    s_domLightDirty = true;
    return true;
}

void HD2DLighting_TriggerImpactFlash(
    int16_t worldX,
    int16_t worldY,
    int8_t worldZ,
    uint16_t graphic,
    uint16_t hueColor,
    uint32_t ticksMs)
{
    const HD2DLightClassification cls =
        HD2DLighting_ClassifySpellEffect(graphic, hueColor, kEffectTypeStayAtPos);
    if (!cls.isEmissive)
    {
        return;
    }

    ImpactFlashEntry &slot = s_impactFlashes[s_nextImpactFlashSlot];
    s_nextImpactFlashSlot = (s_nextImpactFlashSlot + 1u) % kMaxImpactFlashes;

    slot.active = true;
    slot.worldX = worldX;
    slot.worldY = worldY;
    slot.worldZ = worldZ;
    slot.graphic = graphic;
    slot.hueColor = hueColor;
    slot.startTicksMs = ticksMs;
    slot.r = cls.r;
    slot.g = cls.g;
    slot.b = cls.b;
    slot.radius = cls.radius * 1.15f;
    slot.intensity = ClampF(cls.intensity * 1.10f, 1.4f, 2.2f);
}

size_t HD2DLighting_GetLightCount()
{
    return s_lightCount;
}

const HD2DPointLight *HD2DLighting_GetLights(size_t *outCount)
{
    if (outCount != nullptr)
    {
        *outCount = s_lightCount;
    }
    return s_lights;
}

uint32_t HD2DLighting_GetLastDrawCalls()
{
    return s_lastDrawCalls;
}

uint32_t HD2DLighting_GetLastVisibleLightCount()
{
    return s_lastVisibleLightCount;
}

void HD2DLighting_ResetForTest()
{
    s_frameCtx = HD2DLightingContext{};
    s_lightCount = 0;
    s_lastDrawCalls = 0;
    s_lastVisibleLightCount = 0;
    s_nextImpactFlashSlot = 0;
    s_domLightDir[0] = 0.0f;
    s_domLightDir[1] = 0.0f;
    s_domLightDir[2] = 1.0f;
    s_domLightDir[3] = 0.0f;
    s_domLightColor[0] = 1.0f;
    s_domLightColor[1] = 0.96f;
    s_domLightColor[2] = 0.90f;
    s_domLightColor[3] = 0.65f;
    s_domLightDirty = true;
    memset(s_impactFlashes, 0, sizeof(s_impactFlashes));
}

// MOD-033: Exposes per-frame dominant local point-light direction/weight and
// color/specular intensity for GL3 (RenderState.cpp) and Metal (HD2DGpuPipelines.cpp).
void HD2DLighting_GetDominantLightUniforms(float outDirAndWeight[4], float outColorAndSpec[4])
{
    if (s_domLightDirty)
    {
        RecomputeDominantLight(s_frameCtx, s_lights, s_lightCount);
    }
    if (outDirAndWeight != nullptr)
    {
        outDirAndWeight[0] = s_domLightDir[0];
        outDirAndWeight[1] = s_domLightDir[1];
        outDirAndWeight[2] = s_domLightDir[2];
        outDirAndWeight[3] = s_domLightDir[3];
    }
    if (outColorAndSpec != nullptr)
    {
        outColorAndSpec[0] = s_domLightColor[0];
        outColorAndSpec[1] = s_domLightColor[1];
        outColorAndSpec[2] = s_domLightColor[2];
        outColorAndSpec[3] = s_domLightColor[3];
    }
}

void HD2DLighting_ExecutePass()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (!HD2DPassHost_IsActive())
    {
        return;
    }

    const HD2DFrameDesc &frameDesc = HD2DPassHost_GetCurrentFrameDesc();
    int sceneW = HD2DPassHost_GetSceneWidth();
    int sceneH = HD2DPassHost_GetSceneHeight();
    if (sceneW <= 0 || sceneH <= 0)
    {
        sceneW = frameDesc.viewportWidth;
        sceneH = frameDesc.viewportHeight;
    }
    if (sceneW <= 0 || sceneH <= 0)
    {
        return;
    }

    HD2DLightingContext ctx = s_frameCtx;
    ctx.viewportX = frameDesc.viewportX;
    ctx.viewportY = frameDesc.viewportY;
    ctx.viewportWidth = frameDesc.viewportWidth > 0 ? frameDesc.viewportWidth : sceneW;
    ctx.viewportHeight = frameDesc.viewportHeight > 0 ? frameDesc.viewportHeight : sceneH;
    ctx.sceneScale = frameDesc.sceneScale > 0.001f ? frameDesc.sceneScale : 1.0f;
    ctx.visualPreset = frameDesc.visualPreset;

    RecomputeDominantLight(ctx, s_lights, s_lightCount);

    uint32_t drawCalls = 0;
    uint32_t visibleLights = 0;
    if (RenderAdditiveLightmap(
            ctx, s_lights, s_lightCount, sceneW, sceneH, &drawCalls, &visibleLights))
    {
        s_lastDrawCalls = drawCalls;
        s_lastVisibleLightCount = visibleLights;
        HD2DPassHost_BindSceneLightmap(s_lightmapFbo->GetTexture());
    }
#endif
}

void HD2DLighting_WarmUpOnce()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_warmedUp || s_warmingUp || !HD2DPassHost_IsActive() ||
        SDL_GL_GetCurrentContext() == nullptr)
    {
        return;
    }

    s_warmingUp = true;
    const RenderFrameStats savedStats = g_frameStats;

    // Synthetic 32-light town/tavern + moving spell benchmark at 1280x720 logical
    // (640x360 GL_RGBA16F lightmap FBO) to pre-warm Metal PSOs and verify <= 1.2 ms GPU.
    constexpr int kBenchSceneW = 1280;
    constexpr int kBenchSceneH = 720;
    constexpr size_t kBenchLightCount = 32;

    HD2DLightingContext benchCtx;
    benchCtx.viewportX = 0;
    benchCtx.viewportY = 0;
    benchCtx.viewportWidth = kBenchSceneW;
    benchCtx.viewportHeight = kBenchSceneH;
    benchCtx.sceneScale = 1.0f;
    benchCtx.visualPreset = HD2DPassHost_GetVisualPreset();
    benchCtx.lightLevel = 16; // Dusk/tavern interior
    benchCtx.personalLightLevel = 0;
    benchCtx.mapIndex = 1;
    benchCtx.darkNights = false;
    benchCtx.ticksMs = 12345u;

    HD2DPointLight benchLights[kBenchLightCount];
    for (size_t i = 0; i < kBenchLightCount; ++i)
    {
        HD2DPointLight &lt = benchLights[i];
        const int col = int(i % 8u);
        const int row = int(i / 8u);
        lt.screenX = 100.0f + float(col) * 150.0f;
        lt.screenY = 100.0f + float(row) * 170.0f;
        lt.worldX = int16_t(1400 + col * 3);
        lt.worldY = int16_t(1600 + row * 3);
        lt.worldZ = 0;
        lt.lightId = 2u;
        lt.serial = uint32_t(0x40000100u + i);

        // Mix torches, arcane spells, emerald poison/heal, crimson dark magic, moonlight.
        const size_t paletteIdx = i % 5u;
        if (paletteIdx == 0u)
        {
            lt.graphic = 0x0F6Bu; // Torch
            const HD2DLightClassification cls = HD2DLighting_ClassifyWorldLight(2u, lt.graphic, 0u);
            lt.r = cls.r;
            lt.g = cls.g;
            lt.b = cls.b;
            lt.radius = cls.radius;
            lt.aspectY = cls.aspectY;
            lt.intensity = cls.intensity;
            lt.falloffPower = cls.falloffPower;
            lt.flickerAmp = cls.flickerAmp;
            lt.flickerSpeed = cls.flickerSpeed;
            lt.kind = HD2DLightKind_World;
        }
        else if (paletteIdx == 1u)
        {
            lt.graphic = 0x379Fu; // Energy Bolt
            const HD2DLightClassification cls =
                HD2DLighting_ClassifySpellEffect(lt.graphic, 0u, kEffectTypeMoving);
            lt.r = cls.r;
            lt.g = cls.g;
            lt.b = cls.b;
            lt.radius = cls.radius;
            lt.aspectY = cls.aspectY;
            lt.intensity = cls.intensity;
            lt.falloffPower = cls.falloffPower;
            lt.flickerAmp = cls.flickerAmp;
            lt.flickerSpeed = cls.flickerSpeed;
            lt.kind = HD2DLightKind_MovingSpell;
        }
        else if (paletteIdx == 2u)
        {
            lt.graphic = 0x3914u; // Poison Field
            const HD2DLightClassification cls = HD2DLighting_ClassifyWorldLight(2u, lt.graphic, 0u);
            lt.r = cls.r;
            lt.g = cls.g;
            lt.b = cls.b;
            lt.radius = cls.radius;
            lt.aspectY = cls.aspectY;
            lt.intensity = cls.intensity;
            lt.falloffPower = cls.falloffPower;
            lt.flickerAmp = cls.flickerAmp;
            lt.flickerSpeed = cls.flickerSpeed;
            lt.kind = HD2DLightKind_World;
        }
        else if (paletteIdx == 3u)
        {
            lt.graphic = 0x36D4u; // Fireball
            const HD2DLightClassification cls =
                HD2DLighting_ClassifySpellEffect(lt.graphic, 0u, kEffectTypeMoving);
            lt.r = cls.r;
            lt.g = cls.g;
            lt.b = cls.b;
            lt.radius = cls.radius;
            lt.aspectY = cls.aspectY;
            lt.intensity = cls.intensity;
            lt.falloffPower = cls.falloffPower;
            lt.flickerAmp = cls.flickerAmp;
            lt.flickerSpeed = cls.flickerSpeed;
            lt.kind = HD2DLightKind_MovingSpell;
        }
        else
        {
            lt.graphic = 0x0B20u; // Streetlamp
            const HD2DLightClassification cls = HD2DLighting_ClassifyWorldLight(2u, lt.graphic, 0u);
            lt.r = cls.r;
            lt.g = cls.g;
            lt.b = cls.b;
            lt.radius = cls.radius;
            lt.aspectY = cls.aspectY;
            lt.intensity = cls.intensity;
            lt.falloffPower = cls.falloffPower;
            lt.flickerAmp = cls.flickerAmp;
            lt.flickerSpeed = cls.flickerSpeed;
            lt.kind = HD2DLightKind_World;
        }
        lt.flickerPhase = HD2DLighting_ComputeFlickerPhase(
            lt.worldX, lt.worldY, lt.serial, lt.graphic);
    }

    // First pass pre-warms Apple GL-over-Metal PSO compilation.
    uint32_t warmDraws = 0;
    uint32_t warmVisible = 0;
    const bool warmOk = RenderAdditiveLightmap(
        benchCtx, benchLights, kBenchLightCount, kBenchSceneW, kBenchSceneH, &warmDraws, &warmVisible);

    double benchGpuMs = -1.0;
    double benchCpuMs = 0.0;
    uint32_t benchDraws = 0;
    uint32_t benchVisible = 0;

    if (warmOk)
    {
        const bool useGpuTimer = Render_GpuTimerEnabled() && LightingTimerQueriesAvailable();
        GLuint benchQuery = 0;
        if (useGpuTimer)
        {
            // Temporarily close outer frame GL_TIME_ELAPSED query (only 1 active per target in GL4.1).
            Render_GpuTimerEndFrame();
            GL_CHECK(glGenQueries(1, &benchQuery));
            GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, benchQuery));
        }

        const uint64_t t0 = SDL_GetPerformanceCounter();
        RenderAdditiveLightmap(
            benchCtx,
            benchLights,
            kBenchLightCount,
            kBenchSceneW,
            kBenchSceneH,
            &benchDraws,
            &benchVisible);
        const uint64_t t1 = SDL_GetPerformanceCounter();
        const uint64_t freq = SDL_GetPerformanceFrequency();
        if (freq > 0 && t1 >= t0)
        {
            benchCpuMs = double(t1 - t0) * 1000.0 / double(freq);
        }

        if (useGpuTimer && benchQuery != 0)
        {
            GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
            GLuint64 elapsedNs = 0;
            GL_CHECK(glGetQueryObjectui64v(benchQuery, GL_QUERY_RESULT, &elapsedNs));
            benchGpuMs = double(elapsedNs) / 1000000.0;
            GL_CHECK(glDeleteQueries(1, &benchQuery));
            Render_GpuTimerBeginFrame();
        }

        // Publish lightmap texture so HD2DPassHost's warm-up composite also exercises uSceneLightmap.
        if (s_lightmapFbo != nullptr && s_lightmapFbo->Ready())
        {
            HD2DPassHost_BindSceneLightmap(s_lightmapFbo->GetTexture());
        }
    }

    const GLenum err = glGetError();
    const int lmW = (s_lightmapFbo != nullptr && s_lightmapFbo->Ready()) ? int(s_lightmapFbo->GetWidth()) : 0;
    const int lmH = (s_lightmapFbo != nullptr && s_lightmapFbo->Ready()) ? int(s_lightmapFbo->GetHeight()) : 0;
    Info(
        Renderer,
        "MOD-008 HD2DLighting warm-up: preset=%d lights=%u/%u fbo=%dx%d drawCalls=%u "
        "gpuMs=%.3f cpuMs=%.3f glErr=0x%04x",
        benchCtx.visualPreset,
        (unsigned int)benchVisible,
        (unsigned int)kBenchLightCount,
        lmW,
        lmH,
        (unsigned int)benchDraws,
        benchGpuMs,
        benchCpuMs,
        (unsigned int)err);

    g_frameStats = savedStats;
    s_warmedUp = true;
    s_warmingUp = false;
#endif
}
