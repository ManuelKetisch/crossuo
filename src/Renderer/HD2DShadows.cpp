// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HD2DShadows.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h> // abs
#include <string.h> // memset, memcpy

#if defined(USE_GL3) || defined(USE_GLES)
#include "HD2DLighting.h"
#include "RenderAPI.h"
#define RENDERER_INTERNAL
#include "RenderInternal.h"
#include "RenderFrameBuffer.h"
#include "../Globals.h"
#include "../ScreenStages/GameScreen.h"
#include <xuocore/uodata.h>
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
#endif

namespace {

constexpr int kMaxSurfaceZDelta = 12;

// Tiledata flag bitmasks matching MulStaticTile2::Flags (RenderStaticObject.h)
constexpr uint64_t kFlagTranslucent = 0x0000000000000008ULL;
constexpr uint64_t kFlagWall        = 0x0000000000000010ULL;
constexpr uint64_t kFlagImpassable  = 0x0000000000000040ULL;
constexpr uint64_t kFlagWet         = 0x0000000000000080ULL;
constexpr uint64_t kFlagInternal    = 0x0000000000010000ULL;
constexpr uint64_t kFlagFoliage     = 0x0000000000020000ULL;
constexpr uint64_t kFlagRoof        = 0x0000000010000000ULL;
constexpr uint64_t kFlag2NoShadow   = (uint64_t(0x10u) << 32);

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
        v[0] = -0.6666667f;
        v[1] = -0.6666667f;
        v[2] = 0.3333333f;
    }
}

static inline void Normalize2(float v[2])
{
    const float lenSq = v[0] * v[0] + v[1] * v[1];
    if (lenSq > 1e-8f)
    {
        const float inv = 1.0f / sqrtf(lenSq);
        v[0] *= inv;
        v[1] *= inv;
    }
    else
    {
        v[0] = 0.70710678f;
        v[1] = -0.70710678f;
    }
}

bool s_registered = false;
bool s_pass1cRimActive = false;
bool s_pass1bRanThisFrame = false;
uint32_t s_lastDrawCalls = 0;
uint32_t s_lastCasterCount = 0;

#if defined(USE_GL3) || defined(USE_GLES)

bool s_frameSunRimCached = false;
HD2DSunAndRimState s_frameSunRimState = {};

HD2DShadowVertex s_dirScratch[HD2D_MAX_SHADOW_VERTICES] = {};
HD2DShadowVertex s_aoScratch[HD2D_MAX_SHADOW_VERTICES] = {};

ShaderPipeline s_shadowPipeline = {};
uint32_t s_uProjectionId = RENDER_SHADERUNIFORMID_INVALID;
uint32_t s_uPassModeId = RENDER_SHADERUNIFORMID_INVALID;
GLuint s_shadowVao = 0;
GLuint s_shadowVbo = 0;
bool s_gpuReady = false;
bool s_gpuFailed = false;
bool s_warmedUp = false;
bool s_warmingUp = false;

static bool RuntimeStaticCasterFilter(uint32_t spriteId, uint8_t kind)
{
    if (kind == HD2DShadowCasterKind_Mobile)
    {
        return true;
    }
    if (spriteId == 0u || spriteId >= g_Data.m_Static.size())
    {
        return false;
    }
    const MulStaticTile2 &tile = g_Data.m_Static[spriteId];
    return HD2DShadows_ShouldCastStaticShadow(tile.Flags, tile.Height);
}

static HD2DShadowContext BuildRuntimeContext()
{
    const HD2DFrameDesc &desc = HD2DPassHost_GetCurrentFrameDesc();

    HD2DShadowContext ctx;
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

    // Sample nearby visible point lights around the player for subtle rim-light color motivation.
    size_t lightCount = 0;
    const HD2DPointLight *lights = HD2DLighting_GetLights(&lightCount);
    if (lights != nullptr && lightCount > 0)
    {
        float sumW = 0.0f;
        float sumR = 0.0f;
        float sumG = 0.0f;
        float sumB = 0.0f;
        for (size_t i = 0; i < lightCount; ++i)
        {
            const HD2DPointLight &lt = lights[i];
            const float dx = float(int(lt.worldX) - ctx.playerX);
            const float dy = float(int(lt.worldY) - ctx.playerY);
            const float distSq = dx * dx + dy * dy;
            if (distSq > 144.0f) // > 12 tiles away
            {
                continue;
            }
            const float w = ClampF(lt.intensity, 0.25f, 2.2f) / (1.0f + distSq * 0.12f);
            sumR += lt.r * w;
            sumG += lt.g * w;
            sumB += lt.b * w;
            sumW += w;
        }
        if (sumW > 0.001f)
        {
            ctx.nearLightR = ClampF(sumR / sumW, 0.0f, 1.0f);
            ctx.nearLightG = ClampF(sumG / sumW, 0.0f, 1.0f);
            ctx.nearLightB = ClampF(sumB / sumW, 0.0f, 1.0f);
            ctx.nearLightWeight = ClampF(sumW * 0.45f, 0.0f, 1.0f);
        }
    }

    return ctx;
}

static bool EnsureShadowGpuResourcesReady()
{
    if (s_gpuReady && s_shadowVbo != 0)
    {
        return true;
    }
    if (s_gpuFailed)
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

    char vsBuf[1024];
    char fsBuf[2048];
    snprintf(
        vsBuf,
        sizeof(vsBuf),
        "#version %s\n"
        "%s"
        "layout (location = 0) in vec3 inPos;\n"
        "layout (location = 1) in vec2 inLocalUV;\n"
        "layout (location = 2) in vec4 inParams;\n"
        "uniform mat4 uProjection;\n"
        "out vec2 vLocal;\n"
        "out vec4 vParams;\n"
        "void main()\n"
        "{\n"
        "    vLocal = inLocalUV;\n"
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
        "in vec2 vLocal;\n"
        "in vec4 vParams;\n"
        "out highp vec4 xuo_fragColor;\n"
        "float sanitize01(float x)\n"
        "{\n"
        "    float clean = (isnan(x) || isinf(x)) ? 0.0 : x;\n"
        "    return clamp(clean, 0.0, 1.0);\n"
        "}\n"
        "void main()\n"
        "{\n"
        "    if (uPassMode == 0)\n"
        "    {\n"
        "        // Soft-feathered directional shadow silhouette (stencil-once prevents double-darkening)\n"
        "        float ex = vLocal.x;\n"
        "        float ey = (vLocal.y - 0.5) * 2.0;\n"
        "        float d2 = ex * ex + ey * ey;\n"
        "        if (d2 >= 1.0)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        float radialSoft = 1.0 - smoothstep(0.30, 1.0, d2);\n"
        "        float tipFade = 1.0 - smoothstep(0.55, 1.0, vLocal.y) * 0.45;\n"
        "        float alpha = sanitize01(vParams.a * radialSoft * tipFade);\n"
        "        if (alpha <= 0.002)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        xuo_fragColor = vec4(vParams.rgb, alpha);\n"
        "    }\n"
        "    else\n"
        "    {\n"
        "        // Soft radial ground contact AO ellipse (Diablo IV grounding)\n"
        "        float r2 = dot(vLocal, vLocal);\n"
        "        if (r2 >= 1.0)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        float edge = 1.0 - r2;\n"
        "        float falloff = edge * edge;\n"
        "        float alpha = sanitize01(vParams.a * falloff);\n"
        "        if (alpha <= 0.002)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        xuo_fragColor = vec4(vParams.rgb, alpha);\n"
        "    }\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

    if (!Render_CreateShaderPipeline(vsBuf, fsBuf, &s_shadowPipeline))
    {
        Error(Renderer, "HD2DShadows: failed to compile Pass 1b shadow/contact-AO shader");
        s_gpuFailed = true;
        return false;
    }

    s_uProjectionId = Render_GetUniformId(&s_shadowPipeline, "uProjection");
    s_uPassModeId = Render_GetUniformId(&s_shadowPipeline, "uPassMode");
    if (s_uProjectionId == RENDER_SHADERUNIFORMID_INVALID ||
        s_uPassModeId == RENDER_SHADERUNIFORMID_INVALID)
    {
        Error(Renderer, "HD2DShadows: missing uProjection or uPassMode uniform location");
        Render_DestroyShaderPipeline(&s_shadowPipeline);
        s_gpuFailed = true;
        return false;
    }

    GLint savedVao = 0;
    GLint savedVbo = 0;
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));

    if (glctx_caps_get()->has_vao && s_shadowVao == 0)
    {
        GL_CHECK(glGenVertexArrays(1, &s_shadowVao));
        GL_CHECK(glBindVertexArray(s_shadowVao));
    }

    if (s_shadowVbo == 0)
    {
        GL_CHECK(glGenBuffers(1, &s_shadowVbo));
        GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_shadowVbo));
        GL_CHECK(glBufferData(
            GL_ARRAY_BUFFER,
            GLsizeiptr(sizeof(HD2DShadowVertex) * HD2D_MAX_SHADOW_VERTICES),
            nullptr,
            GL_DYNAMIC_DRAW));
    }

    if (glctx_caps_get()->has_vao && s_shadowVao != 0)
    {
        GL_CHECK(glEnableVertexAttribArray(0));
        GL_CHECK(glVertexAttribPointer(
            0,
            3,
            GL_FLOAT,
            GL_FALSE,
            GLsizei(sizeof(HD2DShadowVertex)),
            (const void *)offsetof(HD2DShadowVertex, pos)));

        GL_CHECK(glEnableVertexAttribArray(1));
        GL_CHECK(glVertexAttribPointer(
            1,
            2,
            GL_FLOAT,
            GL_FALSE,
            GLsizei(sizeof(HD2DShadowVertex)),
            (const void *)offsetof(HD2DShadowVertex, localUV)));

        GL_CHECK(glEnableVertexAttribArray(2));
        GL_CHECK(glVertexAttribPointer(
            2,
            4,
            GL_FLOAT,
            GL_FALSE,
            GLsizei(sizeof(HD2DShadowVertex)),
            (const void *)offsetof(HD2DShadowVertex, params)));

        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));

    s_gpuReady = true;
    return true;
}

static void BindShadowAttribsNoVao()
{
    GL_CHECK(glEnableVertexAttribArray(0));
    GL_CHECK(glVertexAttribPointer(
        0,
        3,
        GL_FLOAT,
        GL_FALSE,
        GLsizei(sizeof(HD2DShadowVertex)),
        (const void *)offsetof(HD2DShadowVertex, pos)));
    GL_CHECK(glEnableVertexAttribArray(1));
    GL_CHECK(glVertexAttribPointer(
        1,
        2,
        GL_FLOAT,
        GL_FALSE,
        GLsizei(sizeof(HD2DShadowVertex)),
        (const void *)offsetof(HD2DShadowVertex, localUV)));
    GL_CHECK(glEnableVertexAttribArray(2));
    GL_CHECK(glVertexAttribPointer(
        2,
        4,
        GL_FLOAT,
        GL_FALSE,
        GLsizei(sizeof(HD2DShadowVertex)),
        (const void *)offsetof(HD2DShadowVertex, params)));
}

static uint32_t SubmitShadowAndAoDraws(
    const float projectionMat[16],
    const HD2DShadowVertex *dirVerts,
    size_t dirVertCount,
    const HD2DShadowVertex *aoVerts,
    size_t aoVertCount,
    bool enableDepthTest)
{
    if (dirVertCount == 0 && aoVertCount == 0)
    {
        return 0u;
    }
    if (!EnsureShadowGpuResourcesReady())
    {
        return 0u;
    }

    GLint savedProgram = 0;
    GLint savedVao = 0;
    GLint savedVbo = 0;
    GLboolean savedColorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean savedDepthMask = GL_TRUE;
    GLint savedDepthFunc = GL_LEQUAL;
    GLint savedStencilMask = 0xFF;
    GLint savedClearStencil = 0;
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
    GL_CHECK(glGetBooleanv(GL_COLOR_WRITEMASK, savedColorMask));
    GL_CHECK(glGetBooleanv(GL_DEPTH_WRITEMASK, &savedDepthMask));
    GL_CHECK(glGetIntegerv(GL_DEPTH_FUNC, &savedDepthFunc));
    GL_CHECK(glGetIntegerv(GL_STENCIL_WRITEMASK, &savedStencilMask));
    GL_CHECK(glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &savedClearStencil));
    GL_CHECK(glGetIntegerv(GL_BLEND_SRC_RGB, &savedBlendSrc));
    GL_CHECK(glGetIntegerv(GL_BLEND_DST_RGB, &savedBlendDst));
    GL_CHECK(glGetIntegerv(GL_BLEND_EQUATION_RGB, &savedBlendEq));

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
    GL_CHECK(glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    GL_CHECK(glUseProgram(s_shadowPipeline.program));
    const GLint projLoc = GLint(s_shadowPipeline.uniforms[s_uProjectionId].location);
    const GLint modeLoc = GLint(s_shadowPipeline.uniforms[s_uPassModeId].location);
    GL_CHECK(glUniformMatrix4fv(projLoc, 1, GL_FALSE, projectionMat));

    if (glctx_caps_get()->has_vao && s_shadowVao != 0)
    {
        GL_CHECK(glBindVertexArray(s_shadowVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_shadowVbo));

    // Pack directional shadows and contact AO into a single VBO upload sized strictly
    // to the active vertex count (avoiding twice-per-frame full-capacity orphaning).
    const size_t totalVerts = dirVertCount + aoVertCount;
    const size_t dirBytes = dirVertCount * sizeof(HD2DShadowVertex);
    const size_t aoBytes = aoVertCount * sizeof(HD2DShadowVertex);
    const size_t totalBytes = totalVerts * sizeof(HD2DShadowVertex);
    GL_CHECK(glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(totalBytes), nullptr, GL_DYNAMIC_DRAW));
    if (dirBytes > 0 && dirVerts != nullptr)
    {
        GL_CHECK(glBufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(dirBytes), dirVerts));
    }
    if (aoBytes > 0 && aoVerts != nullptr)
    {
        GL_CHECK(glBufferSubData(GL_ARRAY_BUFFER, GLintptr(dirBytes), GLsizeiptr(aoBytes), aoVerts));
    }
    if (!glctx_caps_get()->has_vao)
    {
        BindShadowAttribsNoVao();
    }
    g_frameStats.vertexUploads++;
    g_frameStats.bytesUploaded += uint64_t(totalBytes);

    uint32_t drawCalls = 0u;

    // Draw Call 1: Stencil-Once Masked Batched Directional Shadows.
    // Clears stencil cleanly without touching color or depth, then accepts only
    // stencil == 0 fragments and increments to 1 so overlapping shadows NEVER double-darken.
    if (dirVertCount > 0 && dirVerts != nullptr)
    {
        GL_CHECK(glStencilMask(0xFF));
        GL_CHECK(glClearStencil(0));
        GL_CHECK(glClear(GL_STENCIL_BUFFER_BIT));
        GL_CHECK(glEnable(GL_STENCIL_TEST));
        GL_CHECK(glStencilFunc(GL_EQUAL, 0, 0xFF));
        GL_CHECK(glStencilOp(GL_KEEP, GL_KEEP, GL_INCR));

        GL_CHECK(glUniform1i(modeLoc, 0));
        GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, GLsizei(dirVertCount)));
        ++drawCalls;
        g_frameStats.drawCalls++;

        GL_CHECK(glDisable(GL_STENCIL_TEST));
    }

    // Draw Call 2: Soft Radial Ground Contact AO Ellipses (stencil disabled).
    if (aoVertCount > 0 && aoVerts != nullptr)
    {
        GL_CHECK(glDisable(GL_STENCIL_TEST));
        GL_CHECK(glUniform1i(modeLoc, 1));
        GL_CHECK(glDrawArrays(GL_TRIANGLES, GLsizei(dirVertCount), GLsizei(aoVertCount)));
        ++drawCalls;
        g_frameStats.drawCalls++;
    }

    // Restore GL state strictly before invalidating RenderState cache.
    GL_CHECK(glStencilMask(0xFF));
    GL_CHECK(glStencilFunc(GL_ALWAYS, 0, 0xFF));
    GL_CHECK(glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP));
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
    GL_CHECK(glUseProgram((GLuint)savedProgram));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));

    RenderState_InvalidateCache();
    return drawCalls;
}

static const HD2DPass1aSurface *WarmupFlatSurfaceLookup(int16_t x, int16_t y, int8_t refZ)
{
    static HD2DPass1aSurface s_surf;
    s_surf.tileX = x;
    s_surf.tileY = y;
    s_surf.surfaceZ = refZ;
    s_surf.maxPass1aPriorityZ = float(refZ);
    const float cy = 32.0f;
    s_surf.screenCornerY[0] = cy - 22.0f;
    s_surf.screenCornerY[1] = cy;
    s_surf.screenCornerY[2] = cy;
    s_surf.screenCornerY[3] = cy + 22.0f;
    return &s_surf;
}

static void RunWarmUpSelfTestOnce()
{
    if (s_warmedUp || s_warmingUp || SDL_GL_GetCurrentContext() == nullptr)
    {
        return;
    }

    s_warmingUp = true;
    const RenderFrameStats savedStats = g_frameStats;

    GLint savedFbo = 0;
    GLint savedViewport[4] = { 0, 0, 0, 0 };
    GLfloat savedClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    GLint savedProgram = 0;
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFbo));
    GL_CHECK(glGetIntegerv(GL_VIEWPORT, savedViewport));
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClearColor));
    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &savedProgram));

    bool shaderOk = EnsureShadowGpuResourcesReady();
    bool stencilOnceOk = false;
    bool depthPassOk = false;
    bool drawBudgetOk = false;
    bool sunUniformOk = false;
    uint32_t singleRgb = 0u;
    uint32_t overlapRgb = 0u;
    uint32_t depthFloorRgb = 0u;
    uint32_t depthBalconyRgb = 0u;
    uint32_t testDraws = 0u;

    // 1. Verify stencil-once overlap invariance, real Pass 1a depth passing + +20 Z balcony
    //    occlusion (enableDepthTest = true), and <= 4 draw calls on an offscreen RGBA8 + D24S8 FBO.
    if (shaderOk)
    {
        CRenderFrameBuffer scratch;
        if (scratch.Init(64, 64, TextureGPUFormat::TextureGPUFormat_RGBA8, true))
        {
            float ortho[16];
            HD2DShadows_ComputeOrthoMatrix(0, 0, 64, 64, 1.0f, -1024, 1024, ortho);

            // Helper: solid depth-writing Pass 1a floor quad (localUV=(0, 0.5) => d2=0, never discarded)
            auto makePass1aFloorQuad = [](HD2DShadowVertex *dst, float x0, float x1, float zDepth) {
                const float c = 0.8f;
                dst[0] = { { x0,  0.0f, zDepth }, { 0.0f, 0.5f }, { c, c, c, 1.0f } };
                dst[1] = { { x1,  0.0f, zDepth }, { 0.0f, 0.5f }, { c, c, c, 1.0f } };
                dst[2] = { { x0, 64.0f, zDepth }, { 0.0f, 0.5f }, { c, c, c, 1.0f } };
                dst[3] = { { x1,  0.0f, zDepth }, { 0.0f, 0.5f }, { c, c, c, 1.0f } };
                dst[4] = { { x1, 64.0f, zDepth }, { 0.0f, 0.5f }, { c, c, c, 1.0f } };
                dst[5] = { { x0, 64.0f, zDepth }, { 0.0f, 0.5f }, { c, c, c, 1.0f } };
            };

            auto drawPass1aDepthPrepass = [&](const HD2DShadowVertex *verts, size_t vertCount) {
                GLint savedProg = 0;
                GLint savedVao = 0;
                GLint savedVbo = 0;
                GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &savedProg));
                if (glctx_caps_get()->has_vao)
                {
                    GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &savedVao));
                }
                GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo));

                GL_CHECK(glDisable(GL_BLEND));
                GL_CHECK(glDisable(GL_STENCIL_TEST));
                GL_CHECK(glEnable(GL_DEPTH_TEST));
                GL_CHECK(glDepthMask(GL_TRUE));
                GL_CHECK(glDepthFunc(GL_ALWAYS));
                GL_CHECK(glUseProgram(s_shadowPipeline.program));
                const GLint projLoc = GLint(s_shadowPipeline.uniforms[s_uProjectionId].location);
                const GLint modeLoc = GLint(s_shadowPipeline.uniforms[s_uPassModeId].location);
                GL_CHECK(glUniformMatrix4fv(projLoc, 1, GL_FALSE, ortho));
                GL_CHECK(glUniform1i(modeLoc, 0));
                if (glctx_caps_get()->has_vao && s_shadowVao != 0)
                {
                    GL_CHECK(glBindVertexArray(s_shadowVao));
                }
                GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_shadowVbo));
                GL_CHECK(glBufferData(
                    GL_ARRAY_BUFFER,
                    GLsizeiptr(vertCount * sizeof(HD2DShadowVertex)),
                    verts,
                    GL_DYNAMIC_DRAW));
                if (!glctx_caps_get()->has_vao)
                {
                    BindShadowAttribsNoVao();
                }
                GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, GLsizei(vertCount)));
                GL_CHECK(glDepthFunc(GL_LEQUAL));

                GL_CHECK(glUseProgram((GLuint)savedProg));
                if (glctx_caps_get()->has_vao)
                {
                    GL_CHECK(glBindVertexArray((GLuint)savedVao));
                }
                GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));
            };

            const float pass1aGroundDepth = 1.270f;
            const float pass1aBalconyDepth = 1.470f; // +20 Z balcony (+0.20 closer in eye Z)
            const float pass1bGroundDepth = HD2DPassHost_ComputePass1bDepth(0, 0, 0.0f, 0.0f); // 1.272f

            HD2DShadowVertex fullGroundFloor[6];
            makePass1aFloorQuad(fullGroundFloor, 0.0f, 64.0f, pass1aGroundDepth);

            HD2DShadowVertex splitFloorAndBalcony[12];
            makePass1aFloorQuad(splitFloorAndBalcony, 0.0f, 32.0f, pass1aGroundDepth);
            makePass1aFloorQuad(splitFloorAndBalcony + 6, 32.0f, 64.0f, pass1aBalconyDepth);

            // Build 1 shadow quad covering center (32, 32) and 2 identical overlapping shadow quads.
            auto makeCenteredShadowQuad = [&](HD2DShadowVertex *dst, float alpha) {
                const float z = pass1bGroundDepth;
                const float r = 0.04f, g = 0.05f, b = 0.09f;
                dst[0] = { {  8.0f,  8.0f, z }, { -1.0f, 0.0f }, { r, g, b, alpha } };
                dst[1] = { { 56.0f,  8.0f, z }, {  1.0f, 0.0f }, { r, g, b, alpha } };
                dst[2] = { {  8.0f, 56.0f, z }, { -1.0f, 1.0f }, { r, g, b, alpha } };
                dst[3] = { { 56.0f,  8.0f, z }, {  1.0f, 0.0f }, { r, g, b, alpha } };
                dst[4] = { { 56.0f, 56.0f, z }, {  1.0f, 1.0f }, { r, g, b, alpha } };
                dst[5] = { {  8.0f, 56.0f, z }, { -1.0f, 1.0f }, { r, g, b, alpha } };
            };

            HD2DShadowVertex singleQuad[6];
            HD2DShadowVertex overlapQuads[12];
            makeCenteredShadowQuad(singleQuad, 0.44f);
            makeCenteredShadowQuad(overlapQuads, 0.44f);
            makeCenteredShadowQuad(overlapQuads + 6, 0.44f);

            GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, scratch.GetFrameBuffer().handle));
            GL_CHECK(glViewport(0, 0, 64, 64));

            // Pass A: single shadow quad over Pass 1a ground floor with enableDepthTest = true
            GL_CHECK(glClearColor(0.0f, 0.0f, 0.0f, 1.0f));
            GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
            drawPass1aDepthPrepass(fullGroundFloor, 6);
            SubmitShadowAndAoDraws(ortho, singleQuad, 6, nullptr, 0, true);
            uint8_t pxSingle[4] = { 0, 0, 0, 0 };
            GL_CHECK(glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxSingle));
            singleRgb = (uint32_t(pxSingle[0]) << 16) | (uint32_t(pxSingle[1]) << 8) | uint32_t(pxSingle[2]);

            // Pass B: two identical overlapping shadow quads with stencil-once & enableDepthTest = true
            GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
            drawPass1aDepthPrepass(fullGroundFloor, 6);
            SubmitShadowAndAoDraws(ortho, overlapQuads, 12, nullptr, 0, true);
            uint8_t pxOverlap[4] = { 0, 0, 0, 0 };
            GL_CHECK(glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxOverlap));
            overlapRgb = (uint32_t(pxOverlap[0]) << 16) | (uint32_t(pxOverlap[1]) << 8) | uint32_t(pxOverlap[2]);

            // Verify darkened relative to 0.8 (204) AND identical between 1 and 2 overlapping shadows!
            const bool actuallyDarkened = (pxSingle[0] < 150 && pxSingle[0] > 90);
            const bool noDoubleDarken =
                (abs(int(pxSingle[0]) - int(pxOverlap[0])) <= 1 &&
                 abs(int(pxSingle[1]) - int(pxOverlap[1])) <= 1 &&
                 abs(int(pxSingle[2]) - int(pxOverlap[2])) <= 1);
            stencilOnceOk = actuallyDarkened && noDoubleDarken;

            // Pass B2: split ground floor (x<32, z=1.270) vs +20 Z overhanging balcony (x>=32, z=1.470)
            // with enableDepthTest = true: shadow at 1.272 MUST pass on ground floor AND fail on balcony!
            GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
            drawPass1aDepthPrepass(splitFloorAndBalcony, 12);
            SubmitShadowAndAoDraws(ortho, singleQuad, 6, nullptr, 0, true);
            uint8_t pxFloor[4] = { 0, 0, 0, 0 };
            uint8_t pxBalc[4] = { 0, 0, 0, 0 };
            GL_CHECK(glReadPixels(20, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxFloor));
            GL_CHECK(glReadPixels(44, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxBalc));
            depthFloorRgb = (uint32_t(pxFloor[0]) << 16) | (uint32_t(pxFloor[1]) << 8) | uint32_t(pxFloor[2]);
            depthBalconyRgb = (uint32_t(pxBalc[0]) << 16) | (uint32_t(pxBalc[1]) << 8) | uint32_t(pxBalc[2]);
            depthPassOk = (pxFloor[0] < 150 && pxFloor[0] > 90 && pxBalc[0] >= 200);

            // Pass C: full batched shadow + contact AO submission for 8 synthetic casters -> must be <= 4 draws (2).
            HD2DShadowCaster synthCasters[8] = {};
            for (int i = 0; i < 8; ++i)
            {
                synthCasters[i].worldX = float(10 + (i % 4));
                synthCasters[i].worldY = float(10 + (i / 4));
                synthCasters[i].worldZ = 0.0f;
                synthCasters[i].halfWidth = 14.0f;
                synthCasters[i].height = 48.0f;
                synthCasters[i].spriteId = 1u;
                synthCasters[i].kind = (i % 2 == 0) ? HD2DShadowCasterKind_Mobile
                                                    : HD2DShadowCasterKind_TreeFoliage;
            }
            HD2DShadowContext synthCtx;
            synthCtx.visualPreset = HD2DPassHost_GetVisualPreset();
            synthCtx.serverHour = 16;
            synthCtx.serverMinute = 30;
            synthCtx.lightLevel = 4;
            synthCtx.worldDepthRef = 20.0f;
            synthCtx.viewportWidth = 64;
            synthCtx.viewportHeight = 64;
            synthCtx.windowDrawOffsetX = -32;
            synthCtx.windowDrawOffsetY = 440 - 32;
            const HD2DSunAndRimState synthSun = HD2DShadows_ComputeSunAndRim(synthCtx);
            const HD2DShadowBatchCounts counts = HD2DShadows_BuildBatches(
                synthCasters,
                8,
                synthCtx,
                synthSun,
                &WarmupFlatSurfaceLookup,
                nullptr,
                s_dirScratch,
                HD2D_MAX_SHADOW_VERTICES,
                s_aoScratch,
                HD2D_MAX_SHADOW_VERTICES);

            GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
            drawPass1aDepthPrepass(fullGroundFloor, 6);
            testDraws = SubmitShadowAndAoDraws(
                ortho,
                s_dirScratch,
                counts.directionalVertices,
                s_aoScratch,
                counts.contactAoVertices,
                true);
            drawBudgetOk = (testDraws == 2u && counts.acceptedCasters == 8u);

            scratch.Free();
        }
    }

    // 2. Verify dynamic sun uniform & rim-light uniforms on _pProg shift cleanly across time of day.
    HD2DShadowContext morningCtx;
    morningCtx.visualPreset = 1;
    morningCtx.serverHour = 7;
    morningCtx.lightLevel = 4;
    HD2DShadowContext duskCtx;
    duskCtx.visualPreset = 1;
    duskCtx.serverHour = 18;
    duskCtx.lightLevel = 8;
    HD2DShadowContext classicCtx;
    classicCtx.visualPreset = 0;

    const HD2DSunAndRimState sMorn = HD2DShadows_ComputeSunAndRim(morningCtx);
    const HD2DSunAndRimState sDusk = HD2DShadows_ComputeSunAndRim(duskCtx);
    const HD2DSunAndRimState sClassic = HD2DShadows_ComputeSunAndRim(classicCtx);

    if (_pProg != 0 && _uSunDir >= 0 && _uRimLight >= 0)
    {
        GL_CHECK(glUseProgram(_pProg));
        GL_CHECK(glUniform3f(_uSunDir, sMorn.sunDir[0], sMorn.sunDir[1], sMorn.sunDir[2]));
        GL_CHECK(glUniform4f(
            _uRimLight, sMorn.rimLight[0], sMorn.rimLight[1], sMorn.rimLight[2], sMorn.rimLight[3]));
        GL_CHECK(glUniform3f(_uSunDir, sDusk.sunDir[0], sDusk.sunDir[1], sDusk.sunDir[2]));
        GL_CHECK(glUniform4f(
            _uRimLight, sDusk.rimLight[0], sDusk.rimLight[1], sDusk.rimLight[2], sDusk.rimLight[3]));
        // Restore Classic default cleanly (RenderState_SetupCachedState will re-sync on next draw).
        GL_CHECK(glUniform3f(_uSunDir, sClassic.sunDir[0], sClassic.sunDir[1], sClassic.sunDir[2]));
        GL_CHECK(glUniform4f(_uRimLight, 0.0f, 0.0f, 0.0f, 0.0f));
        sunUniformOk = (sMorn.sunDir[0] > 0.2f && sDusk.sunDir[0] < -0.2f &&
                        sClassic.sunDir[0] == -1.0f && sClassic.rimLight[3] == 0.0f);
    }

    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFbo));
    GL_CHECK(glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]));
    GL_CHECK(glClearColor(
        savedClearColor[0], savedClearColor[1], savedClearColor[2], savedClearColor[3]));
    GL_CHECK(glUseProgram((GLuint)savedProgram));
    RenderState_InvalidateCache();

    const GLenum err = glGetError();
    Info(
        Renderer,
        "MOD-010 HD2DShadows warm-up: preset=%d shader=%d stencilOnce=%d (1x=0x%06x 2x=0x%06x) "
        "depthPass=%d (floor=0x%06x balc=0x%06x) draws=%u budgetOk=%d sunUniform=%d "
        "sunMornX=%.2f sunDuskX=%.2f glErr=0x%04x",
        HD2DPassHost_GetVisualPreset(),
        shaderOk ? 1 : 0,
        stencilOnceOk ? 1 : 0,
        (unsigned int)singleRgb,
        (unsigned int)overlapRgb,
        depthPassOk ? 1 : 0,
        (unsigned int)depthFloorRgb,
        (unsigned int)depthBalconyRgb,
        (unsigned int)testDraws,
        drawBudgetOk ? 1 : 0,
        sunUniformOk ? 1 : 0,
        sMorn.sunDir[0],
        sDusk.sunDir[0],
        (unsigned int)err);

    g_frameStats = savedStats;
    s_warmedUp = true;
    s_warmingUp = false;
}

#endif // defined(USE_GL3) || defined(USE_GLES)

} // namespace

// ---------------------------------------------------------------------------
// Pure C++14 Deterministic Math & Batch Builders
// ---------------------------------------------------------------------------

bool HD2DShadows_IsDungeonCoord(uint8_t mapIndex, int worldX, int worldY)
{
    (void)worldY;
    return (mapIndex == 0u || mapIndex == 1u) && worldX >= 5120 && worldX < 6144;
}

bool HD2DShadows_ShouldCastStaticShadow(uint64_t tileFlags, uint8_t tileHeight)
{
    if ((tileFlags & (kFlagWet | kFlagTranslucent | kFlagInternal | kFlagRoof | kFlag2NoShadow)) != 0ULL)
    {
        return false;
    }
    // Skip non-impassable low-height foliage overhang leaf strips (multi-tile tree canopies)
    // in Tier A Pass 1b so wide trees don't stamp a row of 7 overlapping elliptical ground blobs.
    if ((tileFlags & kFlagFoliage) != 0ULL && (tileFlags & kFlagImpassable) == 0ULL &&
        tileHeight <= 4u)
    {
        return false;
    }
    if ((tileFlags & (kFlagWall | kFlagFoliage)) != 0ULL)
    {
        return true;
    }
    return tileHeight > 0u;
}

HD2DSunAndRimState HD2DShadows_ComputeSunAndRim(const HD2DShadowContext &ctx)
{
    HD2DSunAndRimState out;
    if (ctx.visualPreset == 0)
    {
        // Classic 1997 parity: exact original hardcoded terrain sun vector, rim & shadows disabled.
        out.sunDir[0] = -1.0f;
        out.sunDir[1] = -1.0f;
        out.sunDir[2] = 0.5f;
        out.shadowDir[0] = 0.70710678f;
        out.shadowDir[1] = -0.70710678f;
        out.shadowLengthScale = 0.0f;
        out.shadowOpacity = 0.0f;
        out.contactAoOpacity = 0.0f;
        out.rimLight[0] = 0.0f;
        out.rimLight[1] = 0.0f;
        out.rimLight[2] = 0.0f;
        out.rimLight[3] = 0.0f;
        out.isNight = false;
        out.isDungeon = false;
        return out;
    }

    const bool isGothic = (ctx.visualPreset == 2);
    const bool isDungeon = HD2DShadows_IsDungeonCoord(ctx.mapIndex, ctx.playerX, ctx.playerY);
    out.isDungeon = isDungeon;

    // Resolve solar time in hours [0, 24). When server time hasn't arrived yet (00:00),
    // infer a pleasant solar angle from g_LightLevel so daylight never looks like midnight.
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

    // 1. Directional sun/moon vector + projected shadow direction & length
    // Sun arcs across the Northern sky (sunDir.y < 0) from East/NE (morning) to West/NW
    // (afternoon/dusk) so both Tier B 3D PCSS shadows and Pass 1b mobile shadows project
    // diagonally forward (+Y South-West / South-East) across visible courtyards, roads & grass
    // instead of hiding behind building roofs.
    float sunElevationFactor = 0.5f;
    if (isDungeon)
    {
        out.sunDir[0] = -0.48f;
        out.sunDir[1] = -0.42f;
        out.sunDir[2] = 0.77f;
        Normalize3(out.sunDir);
        out.shadowDir[0] = 0.76f;
        out.shadowDir[1] = 0.44f;
        Normalize2(out.shadowDir);
        out.shadowLengthScale = 0.40f;
        sunElevationFactor = 0.80f;
    }
    else if (isNight)
    {
        const float nightHours = (timeHours >= 19.5f) ? (timeHours - 19.5f) : (timeHours + 4.5f);
        const float nightT = ClampF(nightHours / 10.0f, 0.0f, 1.0f);
        const float azAngle = LerpF(0.45f, 2.65f, nightT);
        out.sunDir[0] = cosf(azAngle) * 0.72f;
        out.sunDir[1] = -0.42f;
        out.sunDir[2] = 0.54f;
        Normalize3(out.sunDir);
        out.shadowDir[0] = -out.sunDir[0];
        out.shadowDir[1] = ClampF(-out.sunDir[1] * 0.78f, 0.28f, 0.48f);
        Normalize2(out.shadowDir);
        out.shadowLengthScale = 0.66f;
        sunElevationFactor = 0.45f;
    }
    else
    {
        const float dayT = ClampF((timeHours - 5.5f) / 14.0f, 0.0f, 1.0f);
        const float azAngle = LerpF(0.25f, 2.85f, dayT);
        const float sinAz = ClampF(sinf(azAngle), 0.0f, 1.0f);
        out.sunDir[0] = cosf(azAngle) * 0.86f;
        out.sunDir[1] = -0.38f - 0.16f * sinAz;
        out.sunDir[2] = 0.42f + 0.26f * sinAz;
        Normalize3(out.sunDir);

        out.shadowDir[0] = -out.sunDir[0];
        out.shadowDir[1] = ClampF(-out.sunDir[1] * 0.75f, 0.26f, 0.52f);
        Normalize2(out.shadowDir);

        // Dramatic golden-hour shadows at dawn/dusk; balanced crisp shadows around midday.
        out.shadowLengthScale = LerpF(0.88f, 0.54f, sinAz);
        sunElevationFactor = sinAz;
    }

    // 2. Shadow & Contact AO density/tint per preset
    if (isGothic)
    {
        out.shadowTint[0] = 0.02f;
        out.shadowTint[1] = 0.03f;
        out.shadowTint[2] = 0.06f;
        out.shadowOpacity = isDungeon ? 0.30f : (isNight ? 0.34f : 0.44f);

        out.contactAoTint[0] = 0.01f;
        out.contactAoTint[1] = 0.01f;
        out.contactAoTint[2] = 0.02f;
        out.contactAoOpacity = isDungeon ? 0.64f : 0.58f;
    }
    else
    {
        out.shadowTint[0] = 0.05f;
        out.shadowTint[1] = 0.06f;
        out.shadowTint[2] = 0.11f;
        out.shadowOpacity = isDungeon ? 0.24f : (isNight ? 0.28f : 0.36f);

        out.contactAoTint[0] = 0.02f;
        out.contactAoTint[1] = 0.02f;
        out.contactAoTint[2] = 0.03f;
        out.contactAoOpacity = isDungeon ? 0.56f : 0.50f;
    }

    // 3. Ambient-temperature silhouette rim lighting (Octopath Traveler II diorama separation)
    float rimR = 0.96f;
    float rimG = 0.90f;
    float rimB = 0.78f;
    float rimStrength = isGothic ? 0.19f : 0.24f;

    if (isDungeon)
    {
        rimR = isGothic ? 0.36f : 0.42f;
        rimG = isGothic ? 0.42f : 0.50f;
        rimB = isGothic ? 0.58f : 0.68f;
        rimStrength = (isGothic ? 0.16f : 0.18f) + 0.08f * ClampF(ctx.nearLightWeight, 0.0f, 1.0f);
    }
    else if (isNight)
    {
        rimR = isGothic ? 0.44f : 0.48f;
        rimG = isGothic ? 0.58f : 0.68f;
        rimB = isGothic ? 0.84f : 1.00f;
        rimStrength = isGothic ? 0.18f : 0.22f;
    }
    else
    {
        // Golden hour (low sun) -> warm amber; midday (high sun) -> crisp ivory daylight.
        const float goldenT = ClampF((0.65f - sunElevationFactor) / 0.45f, 0.0f, 1.0f);
        const float dayR = isGothic ? 0.86f : 1.00f;
        const float dayG = isGothic ? 0.88f : 0.94f;
        const float dayB = isGothic ? 0.92f : 0.80f;
        const float goldR = isGothic ? 0.92f : 1.00f;
        const float goldG = isGothic ? 0.66f : 0.76f;
        const float goldB = isGothic ? 0.36f : 0.42f;
        rimR = LerpF(dayR, goldR, goldenT);
        rimG = LerpF(dayG, goldG, goldenT);
        rimB = LerpF(dayB, goldB, goldenT);
        rimStrength = LerpF(isGothic ? 0.18f : 0.22f, isGothic ? 0.22f : 0.27f, goldenT);
    }

    // Subtle nearby point-light tint motivation (torches / spells).
    const float lightBlend = ClampF(ctx.nearLightWeight * 0.55f, 0.0f, 0.55f);
    if (lightBlend > 0.001f)
    {
        rimR = LerpF(rimR, ClampF(ctx.nearLightR, 0.0f, 1.0f), lightBlend);
        rimG = LerpF(rimG, ClampF(ctx.nearLightG, 0.0f, 1.0f), lightBlend);
        rimB = LerpF(rimB, ClampF(ctx.nearLightB, 0.0f, 1.0f), lightBlend);
    }

    out.rimLight[0] = rimR;
    out.rimLight[1] = rimG;
    out.rimLight[2] = rimB;
    out.rimLight[3] = ClampF(rimStrength, 0.0f, 0.30f);
    return out;
}

void HD2DShadows_ComputeOrthoMatrix(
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

    // Column-major OpenGL orthographic matrix matching glm::ortho(l, r, b, t, zNear, zFar).
    outMat4[0] = 2.0f / (scaledRight - scaledLeft);
    outMat4[5] = 2.0f / (scaledTop - scaledBottom);
    outMat4[10] = -2.0f / (zFar - zNear);
    outMat4[12] = -(scaledRight + scaledLeft) / (scaledRight - scaledLeft);
    outMat4[13] = -(scaledTop + scaledBottom) / (scaledTop - scaledBottom);
    outMat4[14] = -(zFar + zNear) / (zFar - zNear);
    outMat4[15] = 1.0f;
}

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
    size_t maxAoVerts)
{
    HD2DShadowBatchCounts counts;
    if (casters == nullptr || casterCount == 0 || surfaceLookup == nullptr ||
        ctx.visualPreset == 0)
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
        const float pad = 140.0f;
        cullMinX = scaledLeft - pad;
        cullMaxX = scaledRight + pad;
        cullMinY = scaledTop - pad;
        cullMaxY = scaledBottom + pad;
    }

    const float dirX = sunState.shadowDir[0];
    const float dirY = sunState.shadowDir[1];
    const float perpX = -dirY;
    const float perpY = dirX;
    const bool emitDir = (outDirVerts != nullptr && sunState.shadowOpacity > 0.001f);
    const bool emitAo = (outAoVerts != nullptr && sunState.contactAoOpacity > 0.001f);

    for (size_t i = 0; i < casterCount; ++i)
    {
        const HD2DShadowCaster &c = casters[i];
        if (c.halfWidth <= 0.0f || c.height <= 0.0f)
        {
            continue;
        }

        // In Tier B Diorama mode, real 2048x2048 metric-3D PCSS shadow maps + GTAO handle
        // all static buildings, walls, roofs, props, and trees — NEVER stamp fake 2D Pass 1b
        // elliptical blobs on static architecture or trees! Keep ONLY grounded mobiles
        // (Elijah, NPCs, creatures) and subtle contact AO under dynamic ground items.
        if (ctx.tierBActive &&
            (c.kind == HD2DShadowCasterKind_Static || c.kind == HD2DShadowCasterKind_TreeFoliage))
        {
            ++counts.skippedFlags;
            continue;
        }

        if (staticFilter != nullptr && c.kind != HD2DShadowCasterKind_Mobile)
        {
            if (!staticFilter(c.spriteId, c.kind))
            {
                ++counts.skippedFlags;
                continue;
            }
        }

        // Walking mobile tile advancement matching ComputeWorldObjectDepthKey so moving
        // feet shadows/AO step onto their destination diagonal without clipping mid-step.
        int16_t tileX = int16_t(floorf(c.worldX + 0.5f));
        int16_t tileY = int16_t(floorf(c.worldY + 0.5f));
        const int refZInt = ClampI(int(floorf(c.worldZ + 0.5f)), -128, 127);
        const int8_t refZ = int8_t(refZInt);

        if (c.kind == HD2DShadowCasterKind_Mobile)
        {
            const float fdx = c.worldX - floorf(c.worldX);
            const float fdy = c.worldY - floorf(c.worldY);
            // Positive screen-Y offset corresponds to (fdx + fdy) > 0; check destination diagonal
            if (fdx > 0.02f || fdy > 0.02f)
            {
                const int16_t destX = int16_t(floorf(c.worldX) + (fdx > 0.02f ? 1.0f : 0.0f));
                const int16_t destY = int16_t(floorf(c.worldY) + (fdy > 0.02f ? 1.0f : 0.0f));
                if (destX + destY > tileX + tileY)
                {
                    const HD2DPass1aSurface *destSurf = surfaceLookup(destX, destY, refZ);
                    if (destSurf != nullptr && abs(refZInt - int(destSurf->surfaceZ)) <= kMaxSurfaceZDelta)
                    {
                        tileX = destX;
                        tileY = destY;
                    }
                }
            }
        }

        const HD2DPass1aSurface *surf = surfaceLookup(tileX, tileY, refZ);
        if (surf == nullptr || abs(refZInt - int(surf->surfaceZ)) > kMaxSurfaceZDelta)
        {
            ++counts.skippedNoSurface;
            continue;
        }

        const float tileCenterX = float(int(tileX) - int(tileY)) * 22.0f - float(ctx.windowDrawOffsetX);
        const float surfCenterY =
            0.25f * (surf->screenCornerY[0] + surf->screenCornerY[1] + surf->screenCornerY[2] +
                     surf->screenCornerY[3]);
        const float baseX = (c.worldX - c.worldY) * 22.0f - float(ctx.windowDrawOffsetX);
        const float fracDX = c.worldX - float(tileX);
        const float fracDY = c.worldY - float(tileY);
        // Anchor mobile contact AO & shadow base squarely under character boots/robe hem.
        const float footBiasY = (c.kind == HD2DShadowCasterKind_Mobile) ? 4.0f : 0.0f;
        const float baseY = surfCenterY + (fracDX + fracDY) * 22.0f + footBiasY;

        if (doCull &&
            (baseX < cullMinX || baseX > cullMaxX || baseY < cullMinY || baseY > cullMaxY))
        {
            continue;
        }

        const float baseDepth = HD2DPassHost_ComputePass1bDepth(
            tileX, tileY, ctx.worldDepthRef, surf->maxPass1aPriorityZ);

        // Resolves exact Pass 1b depth for any point landing on a same-level neighbor floor
        // tile (|refZ - neighborZ| <= 12), capped to +2.02 diagonals so forward-diagonal
        // shadows glide smoothly over South/SE/SW tile seams while still staying strictly
        // behind overhanging +20 Z balconies (+4.20 diagonals at the same screen pixel).
        auto resolveSameLevelGroundDepth = [&](float px, float py) -> float {
            const float dxC = px - tileCenterX;
            const float dyC = py - surfCenterY;
            const float dTileX = (dxC + dyC) / 44.0f;
            const float dTileY = (dyC - dxC) / 44.0f;
            const int16_t nx = int16_t(int(tileX) + int(floorf(dTileX + 0.5f)));
            const int16_t ny = int16_t(int(tileY) + int(floorf(dTileY + 0.5f)));
            if (nx + ny <= tileX + tileY)
            {
                return baseDepth;
            }
            const HD2DPass1aSurface *nSurf = surfaceLookup(nx, ny, refZ);
            if (nSurf != nullptr && abs(refZInt - int(nSurf->surfaceZ)) <= kMaxSurfaceZDelta)
            {
                const float nDepth = HD2DPassHost_ComputePass1bDepth(
                    nx, ny, ctx.worldDepthRef, nSurf->maxPass1aPriorityZ);
                const float maxAllowed = baseDepth + 2.02f;
                const float clampedDepth = (nDepth < maxAllowed) ? nDepth : maxAllowed;
                return (clampedDepth > baseDepth) ? clampedDepth : baseDepth;
            }
            return baseDepth;
        };

        ++counts.acceptedCasters;

        // 1. Batched soft-feathered directional shadow quad
        //    In Tier B, emit directional Pass 1b shadows ONLY for mobiles (items get Contact AO only).
        const bool wantDirForCaster =
            emitDir && (!ctx.tierBActive || c.kind == HD2DShadowCasterKind_Mobile);
        if (wantDirForCaster && counts.directionalVertices + 6u <= maxDirVerts)
        {
            float baseHalfW = 12.0f;
            float tipScale = 0.65f;
            float lenMul = 0.80f;
            float minLen = 12.0f;
            float maxLen = 74.0f;
            float dirOpacityMul = 0.86f;
            if (c.kind == HD2DShadowCasterKind_Mobile)
            {
                baseHalfW = ClampF(c.halfWidth * 0.64f, 10.0f, 15.5f);
                tipScale = 0.55f;
                lenMul = 0.92f;
                minLen = 22.0f;
                maxLen = 58.0f;
                dirOpacityMul = 0.94f;
            }
            else if (c.kind == HD2DShadowCasterKind_TreeFoliage)
            {
                // Graceful tapered foliage shadow in Tier A (never giant bloated oval balloons).
                baseHalfW = ClampF(c.halfWidth * 0.34f, 9.0f, 18.0f);
                tipScale = 0.62f;
                lenMul = 0.62f;
                minLen = 14.0f;
                maxLen = 62.0f;
                dirOpacityMul = 0.72f;
            }
            else if (c.kind == HD2DShadowCasterKind_Item)
            {
                baseHalfW = ClampF(c.halfWidth * 0.44f, 6.5f, 12.5f);
                tipScale = 0.72f;
                lenMul = 0.75f;
                minLen = 10.0f;
                maxLen = 42.0f;
                dirOpacityMul = 0.80f;
            }
            else
            {
                baseHalfW = ClampF(c.halfWidth * 0.44f, 8.0f, 17.5f);
                tipScale = 0.68f;
                lenMul = 0.80f;
                minLen = 12.0f;
                maxLen = 74.0f;
                dirOpacityMul = 0.86f;
            }

            const float tipHalfW = baseHalfW * tipScale;
            const float rawLen =
                ClampF(c.height * sunState.shadowLengthScale * lenMul, minLen, maxLen);

            // Ray-clamp shadow length against matching Pass 1a floor surfaces (|refZ - surfZ| <= 12)
            // so shadows cast from elevated balconies NEVER spill over ledges onto lower ground.
            float clampedLen = 0.0f;
            const float kRayStep = 11.0f;
            bool hitLedge = false;
            for (float d = kRayStep; d < rawLen; d += kRayStep)
            {
                const float sDx = dirX * d;
                const float sDy = dirY * d;
                const float dwX = (sDx + sDy) / 44.0f;
                const float dwY = (sDy - sDx) / 44.0f;
                const int16_t stX = int16_t(floorf(c.worldX + dwX + 0.5f));
                const int16_t stY = int16_t(floorf(c.worldY + dwY + 0.5f));
                const HD2DPass1aSurface *stepSurf = surfaceLookup(stX, stY, refZ);
                if (stepSurf == nullptr || abs(refZInt - int(stepSurf->surfaceZ)) > kMaxSurfaceZDelta)
                {
                    hitLedge = true;
                    break;
                }
                clampedLen = d;
            }
            if (!hitLedge)
            {
                const float sDx = dirX * rawLen;
                const float sDy = dirY * rawLen;
                const float dwX = (sDx + sDy) / 44.0f;
                const float dwY = (sDy - sDx) / 44.0f;
                const int16_t stX = int16_t(floorf(c.worldX + dwX + 0.5f));
                const int16_t stY = int16_t(floorf(c.worldY + dwY + 0.5f));
                const HD2DPass1aSurface *tipSurf = surfaceLookup(stX, stY, refZ);
                if (tipSurf != nullptr && abs(refZInt - int(tipSurf->surfaceZ)) <= kMaxSurfaceZDelta)
                {
                    clampedLen = rawLen;
                }
            }

            if (clampedLen >= 8.0f)
            {
                const float dxScr = dirX * clampedLen;
                const float dyScr = dirY * clampedLen;
                const float tipX = baseX + dxScr;
                const float tipY = baseY + dyScr;

                const float blX = baseX - perpX * baseHalfW;
                const float blY = baseY - perpY * baseHalfW;
                const float brX = baseX + perpX * baseHalfW;
                const float brY = baseY + perpY * baseHalfW;
                const float tlX = tipX - perpX * tipHalfW;
                const float tlY = tipY - perpY * tipHalfW;
                const float trX = tipX + perpX * tipHalfW;
                const float trY = tipY + perpY * tipHalfW;

                float quadDepth = baseDepth;
                const float dSamples[5] = {
                    resolveSameLevelGroundDepth(blX, blY),
                    resolveSameLevelGroundDepth(brX, brY),
                    resolveSameLevelGroundDepth(baseX + dxScr * 0.5f, baseY + dyScr * 0.5f),
                    resolveSameLevelGroundDepth(tlX, tlY),
                    resolveSameLevelGroundDepth(trX, trY),
                };
                for (int ds = 0; ds < 5; ++ds)
                {
                    if (dSamples[ds] > quadDepth)
                    {
                        quadDepth = dSamples[ds];
                    }
                }

                const float sr = sunState.shadowTint[0];
                const float sg = sunState.shadowTint[1];
                const float sb = sunState.shadowTint[2];
                const float sa = ClampF(sunState.shadowOpacity * dirOpacityMul, 0.0f, 0.72f);

                const HD2DShadowVertex vBL = {
                    { blX, blY, quadDepth }, { -1.0f, 0.0f }, { sr, sg, sb, sa }
                };
                const HD2DShadowVertex vBR = {
                    { brX, brY, quadDepth }, { 1.0f, 0.0f }, { sr, sg, sb, sa }
                };
                const HD2DShadowVertex vTL = {
                    { tlX, tlY, quadDepth }, { -1.0f, 1.0f }, { sr, sg, sb, sa }
                };
                const HD2DShadowVertex vTR = {
                    { trX, trY, quadDepth }, { 1.0f, 1.0f }, { sr, sg, sb, sa }
                };

                const size_t idx = counts.directionalVertices;
                outDirVerts[idx + 0] = vBL;
                outDirVerts[idx + 1] = vBR;
                outDirVerts[idx + 2] = vTL;
                outDirVerts[idx + 3] = vBR;
                outDirVerts[idx + 4] = vTR;
                outDirVerts[idx + 5] = vTL;
                counts.directionalVertices += 6u;
            }
        }

        // 2. Batched ground Contact AO ellipse (2:1 isometric footprint under feet/base)
        if (emitAo && counts.contactAoVertices + 6u <= maxAoVerts)
        {
            float rx = 14.0f;
            float kindOpacityMul = 0.82f;
            if (c.kind == HD2DShadowCasterKind_Mobile)
            {
                // Unmistakable, grounded soft contact ellipse right under Elijah & NPCs' feet.
                rx = ClampF(c.halfWidth * 0.95f, 14.0f, 21.0f);
                kindOpacityMul = 1.24f;
            }
            else if (c.kind == HD2DShadowCasterKind_Item)
            {
                rx = ClampF(c.halfWidth * 0.50f, 7.5f, 13.0f);
                kindOpacityMul = 0.74f;
            }
            else
            {
                rx = ClampF(c.halfWidth * 0.46f, 9.5f, 16.0f);
                kindOpacityMul = 0.82f;
            }
            const float ry = rx * 0.48f;
            const float ar = sunState.contactAoTint[0];
            const float ag = sunState.contactAoTint[1];
            const float ab = sunState.contactAoTint[2];
            const float aa = ClampF(sunState.contactAoOpacity * kindOpacityMul, 0.0f, 0.76f);

            float aoDepth = baseDepth;
            const float aoSamples[3] = {
                resolveSameLevelGroundDepth(baseX - rx, baseY + ry),
                resolveSameLevelGroundDepth(baseX + rx, baseY + ry),
                resolveSameLevelGroundDepth(baseX, baseY + ry),
            };
            for (int as = 0; as < 3; ++as)
            {
                if (aoSamples[as] > aoDepth)
                {
                    aoDepth = aoSamples[as];
                }
            }

            const HD2DShadowVertex aTL = { { baseX - rx, baseY - ry, aoDepth },
                                           { -1.0f, -1.0f },
                                           { ar, ag, ab, aa } };
            const HD2DShadowVertex aTR = { { baseX + rx, baseY - ry, aoDepth },
                                           { 1.0f, -1.0f },
                                           { ar, ag, ab, aa } };
            const HD2DShadowVertex aBL = { { baseX - rx, baseY + ry, aoDepth },
                                           { -1.0f, 1.0f },
                                           { ar, ag, ab, aa } };
            const HD2DShadowVertex aBR = { { baseX + rx, baseY + ry, aoDepth },
                                           { 1.0f, 1.0f },
                                           { ar, ag, ab, aa } };

            const size_t idx = counts.contactAoVertices;
            outAoVerts[idx + 0] = aBL;
            outAoVerts[idx + 1] = aBR;
            outAoVerts[idx + 2] = aTL;
            outAoVerts[idx + 3] = aBR;
            outAoVerts[idx + 4] = aTR;
            outAoVerts[idx + 5] = aTL;
            counts.contactAoVertices += 6u;
        }
    }

    return counts;
}

// ---------------------------------------------------------------------------
// Lifecycle, Pass 1b Callback & Default-Shader Uniform Sync
// ---------------------------------------------------------------------------

void HD2DShadows_Init()
{
    if (s_registered)
    {
        return;
    }
#if defined(USE_GL3) || defined(USE_GLES)
    HD2DPassHost_RegisterPass1b(&HD2DShadows_ExecutePass);
#endif
    s_registered = true;
}

void HD2DShadows_Shutdown()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_registered)
    {
        HD2DPassHost_UnregisterPass1b(&HD2DShadows_ExecutePass);
    }
    if (SDL_GL_GetCurrentContext() != nullptr)
    {
        if (s_shadowVao != 0)
        {
            GL_CHECK(glDeleteVertexArrays(1, &s_shadowVao));
            s_shadowVao = 0;
        }
        if (s_shadowVbo != 0)
        {
            GL_CHECK(glDeleteBuffers(1, &s_shadowVbo));
            s_shadowVbo = 0;
        }
        Render_DestroyShaderPipeline(&s_shadowPipeline);
    }
    else
    {
        s_shadowVao = 0;
        s_shadowVbo = 0;
        s_shadowPipeline = ShaderPipeline{};
    }
    s_uProjectionId = RENDER_SHADERUNIFORMID_INVALID;
    s_uPassModeId = RENDER_SHADERUNIFORMID_INVALID;
    s_gpuReady = false;
    s_gpuFailed = false;
    s_warmedUp = false;
    s_warmingUp = false;
    s_frameSunRimCached = false;
#endif
    s_registered = false;
    s_pass1cRimActive = false;
    s_pass1bRanThisFrame = false;
    s_lastDrawCalls = 0u;
    s_lastCasterCount = 0u;
}

void HD2DShadows_OnEndFrame()
{
    s_pass1cRimActive = false;
    s_pass1bRanThisFrame = false;
#if defined(USE_GL3) || defined(USE_GLES)
    s_frameSunRimCached = false;
#endif
}

void HD2DShadows_SetPass1cRimActive(bool active)
{
    s_pass1cRimActive = active;
}

bool HD2DShadows_IsPass1cRimActive()
{
    return s_pass1cRimActive;
}

bool HD2DShadows_NeedsFallbackStaticCaster()
{
    if (!HD2DPassHost_IsActive() || s_pass1bRanThisFrame)
    {
        return false;
    }
    size_t count = 0;
    HD2DPassHost_GetShadowCasters(&count);
    return count == 0u;
}

void HD2DShadows_GetActiveDefaultUniforms(
    bool depthEnabled, bool inSceneFbo, float outSunDir[3], float outRimLight[4])
{
    if (outSunDir != nullptr)
    {
        outSunDir[0] = -1.0f;
        outSunDir[1] = -1.0f;
        outSunDir[2] = 0.5f;
    }
    if (outRimLight != nullptr)
    {
        outRimLight[0] = 0.0f;
        outRimLight[1] = 0.0f;
        outRimLight[2] = 0.0f;
        outRimLight[3] = 0.0f;
    }

#if defined(USE_GL3) || defined(USE_GLES)
    // Short-circuit Classic mode AND all post-Scene-FBO UI/gump/text draws in O(1).
    if (!inSceneFbo || !HD2DPassHost_IsActive())
    {
        return;
    }

    if (!s_frameSunRimCached)
    {
        const HD2DShadowContext ctx = BuildRuntimeContext();
        s_frameSunRimState = HD2DShadows_ComputeSunAndRim(ctx);
        s_frameSunRimCached = true;
    }

    if (outSunDir != nullptr)
    {
        outSunDir[0] = s_frameSunRimState.sunDir[0];
        outSunDir[1] = s_frameSunRimState.sunDir[1];
        outSunDir[2] = s_frameSunRimState.sunDir[2];
    }

    if (outRimLight != nullptr && depthEnabled && s_pass1cRimActive)
    {
        outRimLight[0] = s_frameSunRimState.rimLight[0];
        outRimLight[1] = s_frameSunRimState.rimLight[1];
        outRimLight[2] = s_frameSunRimState.rimLight[2];
        outRimLight[3] = s_frameSunRimState.rimLight[3];
    }
#else
    (void)depthEnabled;
    (void)inSceneFbo;
#endif
}

uint32_t HD2DShadows_GetLastDrawCalls()
{
    return s_lastDrawCalls;
}

uint32_t HD2DShadows_GetLastCasterCount()
{
    return s_lastCasterCount;
}

void HD2DShadows_ExecutePass()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (!HD2DPassHost_IsActive() || g_renderCmdList == nullptr)
    {
        return;
    }

    if (!s_warmedUp)
    {
        RunWarmUpSelfTestOnce();
    }

    s_pass1bRanThisFrame = true;

    const HD2DShadowContext ctx = BuildRuntimeContext();
    const HD2DSunAndRimState sunState = HD2DShadows_ComputeSunAndRim(ctx);
    // Refresh per-frame cached sun/rim state right after Pre-Pass point lights are populated.
    s_frameSunRimState = sunState;
    s_frameSunRimCached = true;

    size_t casterCount = 0;
    const HD2DShadowCaster *casters = HD2DPassHost_GetShadowCasters(&casterCount);
    if (casters == nullptr || casterCount == 0)
    {
        s_lastDrawCalls = 0u;
        s_lastCasterCount = 0u;
        // Pass 1c upright sprites start immediately after Pass 1b finishes.
        s_pass1cRimActive = true;
        return;
    }

    const HD2DShadowBatchCounts counts = HD2DShadows_BuildBatches(
        casters,
        casterCount,
        ctx,
        sunState,
        &HD2DPassHost_FindPass1aSurface,
        &RuntimeStaticCasterFilter,
        s_dirScratch,
        HD2D_MAX_SHADOW_VERTICES,
        s_aoScratch,
        HD2D_MAX_SHADOW_VERTICES);

    const uint32_t draws = SubmitShadowAndAoDraws(
        g_renderCmdList->state.projection,
        s_dirScratch,
        counts.directionalVertices,
        s_aoScratch,
        counts.contactAoVertices,
        true);

    s_lastDrawCalls = draws;
    s_lastCasterCount = uint32_t(counts.acceptedCasters);
    // Pass 1c upright world sprites begin immediately after Pass 1b completes.
    s_pass1cRimActive = true;
#endif
}
