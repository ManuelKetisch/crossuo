// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HD2DTelegraphs.h"
#include "../Network/ModernProtocol.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h> // abs, getenv
#include <string.h> // memset, memcpy

#if defined(USE_GL3) || defined(USE_GLES)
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
#ifndef GL_BLEND_DST_ALPHA
#define GL_BLEND_DST_ALPHA 0x80CA
#endif
#ifndef GL_BLEND_SRC_ALPHA
#define GL_BLEND_SRC_ALPHA 0x80CB
#endif
#ifndef GL_BLEND_EQUATION_RGB
#define GL_BLEND_EQUATION_RGB 0x8009
#endif
#ifndef GL_BLEND_EQUATION_ALPHA
#define GL_BLEND_EQUATION_ALPHA 0x883D
#endif
#endif

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr int kMaxBoundingTiles = 24;
constexpr float kTileCullMarginTiles = 1.05f;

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

static inline float MinF(float a, float b)
{
    return (a < b) ? a : b;
}

static inline float MaxF(float a, float b)
{
    return (a > b) ? a : b;
}

static inline uint32_t CurrentTicksMs()
{
#if defined(USE_GL3) || defined(USE_GLES)
    return g_Ticks;
#else
    return 0u;
#endif
}

static void RemoveZoneAt(HD2DTelegraphStore *store, size_t index)
{
    if (store == nullptr || index >= store->count)
    {
        return;
    }
    const size_t last = store->count - 1u;
    if (index != last)
    {
        store->zones[index] = store->zones[last];
    }
    store->zones[last] = HD2DTelegraphZone{};
    store->count = last;
}

static void ComputeZoneAngleArcVec(const HD2DTelegraphZone &zone, float outAngleArc[4])
{
    const float angleRad = float(zone.angleDeg % 360u) * kDegToRad;
    outAngleArc[0] = cosf(angleRad);
    outAngleArc[1] = sinf(angleRad);

    if (zone.shape == HD2DTelegraphShape_Cone)
    {
        if (zone.arcDeg == 0u)
        {
            // Sentinel: empty cone (cosHalfArc > 1.5 -> always outside)
            outAngleArc[2] = 2.0f;
            outAngleArc[3] = 0.0f;
        }
        else if (zone.arcDeg >= 360u)
        {
            // Sentinel: full circle cone (cosHalfArc < -1.5 -> full disk)
            outAngleArc[2] = -2.0f;
            outAngleArc[3] = 0.0f;
        }
        else
        {
            const float halfArcRad = float(zone.arcDeg) * 0.5f * kDegToRad;
            outAngleArc[2] = cosf(halfArcRad);
            outAngleArc[3] = sinf(halfArcRad);
        }
    }
    else
    {
        outAngleArc[2] = 0.0f;
        outAngleArc[3] = 0.0f;
    }
}

// ---------------------------------------------------------------------------
// Process-Wide Telegraph Store & Persistent ModernProtocol Subscriptions
// ---------------------------------------------------------------------------
HD2DTelegraphStore s_runtimeStore = {};
bool s_pass1bRegistered = false;
bool s_sawNegotiatedSession = false;
int s_lastMapIndex = -1;
ModernProtocol::HandlerId s_telegraphHandlerId = 0u;
ModernProtocol::HandlerId s_welcomeHandlerId = 0u;
ModernProtocol::HandlerId s_capsChangedHandlerId = 0u;
uint32_t s_lastDrawCalls = 0u;
uint32_t s_lastTileCount = 0u;

static void SyncRuntimeMapIndex()
{
#if defined(USE_GL3) || defined(USE_GLES)
    HD2DTelegraphs_SyncMapIndex(int(g_CurrentMap));
#endif
}

static void HandleWireGroundTelegraph(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    if (op != ModernProtocol::Op_GroundTelegraph)
    {
        return;
    }
    if (!ModernProtocol::HasCap(ModernProtocol::Cap_GroundTelegraph))
    {
        return;
    }
    s_sawNegotiatedSession = true;
    SyncRuntimeMapIndex();

    HD2DTelegraphWireMsg msg;
    if (!HD2DTelegraphs_DecodePayload(payload, payloadLen, &msg))
    {
        return;
    }

    const uint32_t nowMs = CurrentTicksMs();
    HD2DTelegraphs_TickStore(&s_runtimeStore, nowMs);
    HD2DTelegraphs_ApplyMessage(&s_runtimeStore, msg, nowMs);
}

static void HandleProtocolWelcome(const ModernProtocol::WelcomeInfo &info)
{
    (void)info;
    s_sawNegotiatedSession = true;
    s_lastMapIndex = -1;
    HD2DTelegraphs_ClearStore(&s_runtimeStore);
}

static void HandleProtocolCapsChanged(const ModernProtocol::CapsChangeInfo &info)
{
    if ((info.EnabledCapFlags & ModernProtocol::Cap_GroundTelegraph) == 0ULL ||
        (info.RevokedCapFlags & ModernProtocol::Cap_GroundTelegraph) != 0ULL)
    {
        s_lastMapIndex = -1;
        HD2DTelegraphs_ClearStore(&s_runtimeStore);
    }
}

static void SyncSessionCapRevocation()
{
    if (s_sawNegotiatedSession && !ModernProtocol::HasCap(ModernProtocol::Cap_GroundTelegraph))
    {
        HD2DTelegraphs_ClearStore(&s_runtimeStore);
        s_sawNegotiatedSession = false;
        s_lastMapIndex = -1;
        return;
    }
    SyncRuntimeMapIndex();
}

#if defined(USE_GL3) || defined(USE_GLES)

// ---------------------------------------------------------------------------
// Heap-Owned GL3/GLES Telegraph Resources (Zero Static-Destruction-Order UB)
// ---------------------------------------------------------------------------
struct HD2DTelegraphGpuState
{
    ShaderPipeline pipeline = {};
    GLint uProjectionLoc = -1;
    GLint uPassModeLoc = -1;
    GLint uTimeLoc = -1;
    GLint uPresetLoc = -1;
    GLuint vao = 0;
    GLuint vbo = 0;
    bool ready = false;
    bool failed = false;
    bool warmedUp = false;
    bool warmingUp = false;
    HD2DTelegraphVertex scratch[HD2D_MAX_TELEGRAPH_VERTICES];
};

HD2DTelegraphGpuState *s_gpu = nullptr;

static bool TelegraphTimerProcsAvailable()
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

static bool EnsureTelegraphGpuResourcesReady()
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
        s_gpu = new HD2DTelegraphGpuState();
    }

    char vsBuf[1536];
    char fsBuf[8192];
    snprintf(
        vsBuf,
        sizeof(vsBuf),
        "#version %s\n"
        "%s"
        "layout (location = 0) in vec3 inPos;\n"
        "layout (location = 1) in vec2 inWorldPos;\n"
        "layout (location = 2) in vec4 inCenterRad;\n"
        "layout (location = 3) in vec4 inAngleArc;\n"
        "layout (location = 4) in vec4 inState;\n"
        "uniform mat4 uProjection;\n"
        "out vec2 vWorldPos;\n"
        "out vec4 vCenterRad;\n"
        "out vec4 vAngleArc;\n"
        "out vec4 vState;\n"
        "void main()\n"
        "{\n"
        "    vWorldPos = inWorldPos;\n"
        "    vCenterRad = inCenterRad;\n"
        "    vAngleArc = inAngleArc;\n"
        "    vState = inState;\n"
        "    gl_Position = uProjection * vec4(inPos, 1.0);\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

    // Analytical 4-shape SDF ground telegraph shader (Circle, Cone, Line, Ring):
    // - Explicit per-component ternary NaN/Inf guards (zero mix(..., vec3(bvec3)), zero pow(neg)).
    // - sRGB-encoded HDR rim glow calibrated for MOD-009 Scene FBO (pow(raw, 2.2) * lm -> Karis bloom).
    // - Premultiplied alpha output for GL_ONE, GL_ONE_MINUS_SRC_ALPHA compositing.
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
        "uniform int uPreset;\n"
        "in vec2 vWorldPos;\n"
        "in vec4 vCenterRad;\n"
        "in vec4 vAngleArc;\n"
        "in vec4 vState;\n"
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
        "    if (uPassMode == 1)\n"
        "    {\n"
        "        // Solid diagnostic prepass helper for warm-up depth occlusion test\n"
        "        xuo_fragColor = vec4(sanitizeVec3(vCenterRad.rgb, 1.0), 1.0);\n"
        "        return;\n"
        "    }\n"
        "    vec2 p = vWorldPos - vCenterRad.xy;\n"
        "    float primary = max(vCenterRad.z, 0.05);\n"
        "    float secondary = max(vCenterRad.w, 0.0);\n"
        "    vec2 dir = vAngleArc.xy;\n"
        "    float along = p.x * dir.x + p.y * dir.y;\n"
        "    float across = -p.x * dir.y + p.y * dir.x;\n"
        "    float dist = length(p);\n"
        "    int shape = int(vState.x + 0.5);\n"
        "    int danger = int(vState.y + 0.5);\n"
        "    float progress = sanitize(vState.z, 0.0, 1.0);\n"
        "    float flash = sanitize(vState.w, 0.0, 1.0);\n"
        "    float sd = 100.0;\n"
        "    float fillCoord = 0.0;\n"
        "    if (shape == 0)\n"
        "    {\n"
        "        // Circle\n"
        "        sd = dist - primary;\n"
        "        fillCoord = clamp(dist / primary, 0.0, 1.0);\n"
        "    }\n"
        "    else if (shape == 1)\n"
        "    {\n"
        "        // Cone (0 deg = +X East clockwise in UO Y-down; local frame handles 350..10 wrap seamlessly)\n"
        "        float cosH = vAngleArc.z;\n"
        "        float sinH = vAngleArc.w;\n"
        "        if (cosH > 1.5)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        else if (cosH < -1.5)\n"
        "        {\n"
        "            sd = dist - primary;\n"
        "        }\n"
        "        else\n"
        "        {\n"
        "            vec2 q = vec2(along, abs(across));\n"
        "            vec2 c = vec2(cosH, sinH);\n"
        "            float proj = clamp(dot(q, c), 0.0, primary);\n"
        "            float dRay = length(q - c * proj);\n"
        "            float wedgeSign = ((c.x * q.y - c.y * q.x) > 0.0) ? 1.0 : -1.0;\n"
        "            sd = max(dist - primary, dRay * wedgeSign);\n"
        "        }\n"
        "        fillCoord = clamp(dist / primary, 0.0, 1.0);\n"
        "    }\n"
        "    else if (shape == 2)\n"
        "    {\n"
        "        // Line (oriented rectangle: along in [0, primary], |across| <= halfWidth)\n"
        "        float halfLen = primary * 0.5;\n"
        "        float halfW = max(secondary, 0.08);\n"
        "        vec2 q = vec2(abs(along - halfLen) - halfLen, abs(across) - halfW);\n"
        "        sd = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0);\n"
        "        fillCoord = clamp(along / primary, 0.0, 1.0);\n"
        "    }\n"
        "    else\n"
        "    {\n"
        "        // Ring (annulus between inner=secondary and outer=primary)\n"
        "        if (secondary > primary)\n"
        "        {\n"
        "            discard;\n"
        "        }\n"
        "        sd = max(dist - primary, secondary - dist);\n"
        "        fillCoord = clamp((dist - secondary) / max(primary - secondary, 0.05), 0.0, 1.0);\n"
        "    }\n"
        "    if (sd > 0.24)\n"
        "    {\n"
        "        discard;\n"
        "    }\n"
        "    float aa = sanitize(fwidth(sd), 0.018, 0.085);\n"
        "    float inside = 1.0 - smoothstep(-aa, aa, sd);\n"
        "    // Distinct high-contrast Diablo IV / PoE2 hazard palettes (sRGB-encoded HDR for Scene FBO)\n"
        "    vec3 fillCol = vec3(0.86, 0.16, 0.10);\n"
        "    vec3 rimCol  = vec3(1.38, 0.38, 0.18);\n"
        "    if (danger == 1)\n"
        "    {\n"
        "        // Lethal: Arcane Violet-Crimson\n"
        "        fillCol = vec3(0.76, 0.12, 0.86);\n"
        "        rimCol  = vec3(1.44, 0.34, 1.52);\n"
        "    }\n"
        "    else if (danger == 2)\n"
        "    {\n"
        "        // Interrupt / Warning: Blazing Amber\n"
        "        fillCol = vec3(0.96, 0.60, 0.10);\n"
        "        rimCol  = vec3(1.46, 0.98, 0.26);\n"
        "    }\n"
        "    else if (danger == 3)\n"
        "    {\n"
        "        // Heal / Ally: Radiant Emerald\n"
        "        fillCol = vec3(0.14, 0.86, 0.42);\n"
        "        rimCol  = vec3(0.36, 1.38, 0.72);\n"
        "    }\n"
        "    float gothicBoost = (uPreset == 2) ? 1.08 : 1.00;\n"
        "    float borderW = (danger == 1) ? 0.145 : 0.115;\n"
        "    float borderRing = inside * (1.0 - smoothstep(borderW - aa, borderW + aa, -sd));\n"
        "    float innerBevel = inside * exp(-abs(-sd - borderW * 1.45) * 32.0) * 0.42;\n"
        "    float outerHalo = exp(-max(sd, 0.0) * 16.0) * (1.0 - smoothstep(0.0, 0.22, sd)) * 0.36;\n"
        "    // Sweeping inner detonation fill + leading wavefront\n"
        "    float sweepFill = inside * (1.0 - smoothstep(progress - 0.06, progress + 0.02, fillCoord));\n"
        "    float sweepWave = inside * exp(-abs(fillCoord - progress) * 24.0) * smoothstep(0.02, 0.12, progress);\n"
        "    // Directional chevron cues for Cone and Line telegraphs\n"
        "    float chevron = 0.0;\n"
        "    if (shape == 1 || shape == 2)\n"
        "    {\n"
        "        float chevPhase = sin((along * 3.6 - uTime * 5.2) - abs(across) * 2.1);\n"
        "        chevron = inside * smoothstep(0.62, 0.96, chevPhase) * 0.26;\n"
        "    }\n"
        "    // Urgency pulse near detonation (> 72 pct elapsed)\n"
        "    float urgency = smoothstep(0.70, 1.0, progress);\n"
        "    float pulse = 1.0 + urgency * (0.24 * sin(uTime * 18.0));\n"
        "    // Base translucent ground wash + advancing danger fill + crisp HDR rim\n"
        "    float bodyAlpha = inside * (0.14 + 0.28 * sweepFill + 0.12 * chevron);\n"
        "    float rimAlpha = clamp(borderRing * 0.82 + sweepWave * 0.55 + innerBevel * 0.35 + outerHalo * 0.50, 0.0, 0.92);\n"
        "    float outAlpha = sanitize(max(bodyAlpha, rimAlpha), 0.0, 0.94);\n"
        "    vec3 bodyRgb = fillCol * (0.85 + 0.35 * sweepFill + 0.25 * chevron) * bodyAlpha;\n"
        "    vec3 rimRgb = rimCol * gothicBoost * pulse * (borderRing * 0.95 + sweepWave * 0.72 + innerBevel * 0.45 + outerHalo * 0.58);\n"
        "    vec3 outRgb = bodyRgb + rimRgb;\n"
        "    // Detonation HDR impact flash burst (180 ms decay)\n"
        "    if (flash > 0.001)\n"
        "    {\n"
        "        float f2 = flash * flash;\n"
        "        vec3 burstCol = mix(rimCol, vec3(1.75, 1.65, 1.50), 0.55 * flash);\n"
        "        float burstMask = inside * (0.65 + 0.35 * borderRing) + outerHalo * 0.9;\n"
        "        outRgb = outRgb * (1.0 - 0.5 * flash) + burstCol * (burstMask * f2 * 1.15);\n"
        "        outAlpha = sanitize(max(outAlpha, burstMask * f2 * 0.92), 0.0, 0.96);\n"
        "    }\n"
        "    if (outAlpha <= 0.003)\n"
        "    {\n"
        "        discard;\n"
        "    }\n"
        "    xuo_fragColor = vec4(sanitizeVec3(outRgb, 2.2), outAlpha);\n"
        "}\n",
        dialect->version,
        dialect->header_extra);

    if (!Render_CreateShaderPipeline(vsBuf, fsBuf, &s_gpu->pipeline))
    {
        Error(Renderer, "HD2DTelegraphs: failed to compile Pass 1b telegraph shader");
        s_gpu->failed = true;
        return false;
    }

    const GLuint prog = s_gpu->pipeline.program;
    s_gpu->uProjectionLoc = glGetUniformLocation(prog, "uProjection");
    s_gpu->uPassModeLoc = glGetUniformLocation(prog, "uPassMode");
    s_gpu->uTimeLoc = glGetUniformLocation(prog, "uTime");
    s_gpu->uPresetLoc = glGetUniformLocation(prog, "uPreset");
    if (s_gpu->uProjectionLoc < 0 || s_gpu->uPassModeLoc < 0)
    {
        Error(Renderer, "HD2DTelegraphs: missing core uniform locations");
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
            GLsizeiptr(sizeof(HD2DTelegraphVertex) * 64u),
            nullptr,
            GL_DYNAMIC_DRAW));
    }

    if (glctx_caps_get()->has_vao && s_gpu->vao != 0)
    {
        GL_CHECK(glEnableVertexAttribArray(0));
        GL_CHECK(glVertexAttribPointer(
            0, 3, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
            (const void *)offsetof(HD2DTelegraphVertex, pos)));

        GL_CHECK(glEnableVertexAttribArray(1));
        GL_CHECK(glVertexAttribPointer(
            1, 2, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
            (const void *)offsetof(HD2DTelegraphVertex, worldPos)));

        GL_CHECK(glEnableVertexAttribArray(2));
        GL_CHECK(glVertexAttribPointer(
            2, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
            (const void *)offsetof(HD2DTelegraphVertex, centerRad)));

        GL_CHECK(glEnableVertexAttribArray(3));
        GL_CHECK(glVertexAttribPointer(
            3, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
            (const void *)offsetof(HD2DTelegraphVertex, angleArc)));

        GL_CHECK(glEnableVertexAttribArray(4));
        GL_CHECK(glVertexAttribPointer(
            4, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
            (const void *)offsetof(HD2DTelegraphVertex, state)));

        GL_CHECK(glBindVertexArray((GLuint)savedVao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo));

    s_gpu->ready = true;
    return true;
}

static void BindTelegraphAttribsNoVao()
{
    GL_CHECK(glEnableVertexAttribArray(0));
    GL_CHECK(glVertexAttribPointer(
        0, 3, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
        (const void *)offsetof(HD2DTelegraphVertex, pos)));
    GL_CHECK(glEnableVertexAttribArray(1));
    GL_CHECK(glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
        (const void *)offsetof(HD2DTelegraphVertex, worldPos)));
    GL_CHECK(glEnableVertexAttribArray(2));
    GL_CHECK(glVertexAttribPointer(
        2, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
        (const void *)offsetof(HD2DTelegraphVertex, centerRad)));
    GL_CHECK(glEnableVertexAttribArray(3));
    GL_CHECK(glVertexAttribPointer(
        3, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
        (const void *)offsetof(HD2DTelegraphVertex, angleArc)));
    GL_CHECK(glEnableVertexAttribArray(4));
    GL_CHECK(glVertexAttribPointer(
        4, 4, GL_FLOAT, GL_FALSE, GLsizei(sizeof(HD2DTelegraphVertex)),
        (const void *)offsetof(HD2DTelegraphVertex, state)));
}

typedef void (*HD2DTelegraph_glBlendFuncSeparateFn)(GLenum, GLenum, GLenum, GLenum);
typedef void (*HD2DTelegraph_glBlendEquationSeparateFn)(GLenum, GLenum);

HD2DTelegraph_glBlendFuncSeparateFn s_blendFuncSeparate = nullptr;
HD2DTelegraph_glBlendEquationSeparateFn s_blendEquationSeparate = nullptr;
bool s_blendProcsResolved = false;

static void ResolveTelegraphBlendProcs()
{
    if (s_blendProcsResolved)
    {
        return;
    }
    void *pFunc = (void *)SDL_GL_GetProcAddress("glBlendFuncSeparate");
    void *pEq = (void *)SDL_GL_GetProcAddress("glBlendEquationSeparate");
    if (pFunc != nullptr)
    {
        memcpy(&s_blendFuncSeparate, &pFunc, sizeof(s_blendFuncSeparate));
    }
    if (pEq != nullptr)
    {
        memcpy(&s_blendEquationSeparate, &pEq, sizeof(s_blendEquationSeparate));
    }
    s_blendProcsResolved = true;
}

struct SavedTelegraphGLState
{
    GLint program = 0;
    GLint vao = 0;
    GLint vbo = 0;
    GLboolean colorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean depthMask = GL_TRUE;
    GLint stencilMask = 0xFF;
    GLint depthFunc = GL_LEQUAL;
    GLint blendSrcRgb = GL_SRC_ALPHA;
    GLint blendDstRgb = GL_ONE_MINUS_SRC_ALPHA;
    GLint blendSrcAlpha = GL_SRC_ALPHA;
    GLint blendDstAlpha = GL_ONE_MINUS_SRC_ALPHA;
    GLint blendEqRgb = GL_FUNC_ADD;
    GLint blendEqAlpha = GL_FUNC_ADD;
    GLboolean depthTest = GL_FALSE;
    GLboolean stencilTest = GL_FALSE;
    GLboolean scissorTest = GL_FALSE;
    GLboolean blend = GL_FALSE;
    GLboolean cullFace = GL_FALSE;
};

static void SaveTelegraphGLState(SavedTelegraphGLState *st)
{
    ResolveTelegraphBlendProcs();
    st->depthTest = glIsEnabled(GL_DEPTH_TEST);
    st->stencilTest = glIsEnabled(GL_STENCIL_TEST);
    st->scissorTest = glIsEnabled(GL_SCISSOR_TEST);
    st->blend = glIsEnabled(GL_BLEND);
    st->cullFace = glIsEnabled(GL_CULL_FACE);

    GL_CHECK(glGetIntegerv(GL_CURRENT_PROGRAM, &st->program));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &st->vao));
    }
    GL_CHECK(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &st->vbo));
    GL_CHECK(glGetBooleanv(GL_COLOR_WRITEMASK, st->colorMask));
    GL_CHECK(glGetBooleanv(GL_DEPTH_WRITEMASK, &st->depthMask));
    GL_CHECK(glGetIntegerv(GL_STENCIL_WRITEMASK, &st->stencilMask));
    GL_CHECK(glGetIntegerv(GL_DEPTH_FUNC, &st->depthFunc));
    GL_CHECK(glGetIntegerv(GL_BLEND_SRC_RGB, &st->blendSrcRgb));
    GL_CHECK(glGetIntegerv(GL_BLEND_DST_RGB, &st->blendDstRgb));
    GL_CHECK(glGetIntegerv(GL_BLEND_SRC_ALPHA, &st->blendSrcAlpha));
    GL_CHECK(glGetIntegerv(GL_BLEND_DST_ALPHA, &st->blendDstAlpha));
    GL_CHECK(glGetIntegerv(GL_BLEND_EQUATION_RGB, &st->blendEqRgb));
    GL_CHECK(glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &st->blendEqAlpha));
}

static void RestoreTelegraphGLState(const SavedTelegraphGLState &st)
{
    GL_CHECK(glDepthMask(st.depthMask));
    GL_CHECK(glStencilMask((GLuint)st.stencilMask));
    GL_CHECK(glDepthFunc((GLenum)st.depthFunc));
    if (st.depthTest)
    {
        GL_CHECK(glEnable(GL_DEPTH_TEST));
    }
    else
    {
        GL_CHECK(glDisable(GL_DEPTH_TEST));
    }
    if (st.stencilTest)
    {
        GL_CHECK(glEnable(GL_STENCIL_TEST));
    }
    else
    {
        GL_CHECK(glDisable(GL_STENCIL_TEST));
    }
    if (st.scissorTest)
    {
        GL_CHECK(glEnable(GL_SCISSOR_TEST));
    }
    else
    {
        GL_CHECK(glDisable(GL_SCISSOR_TEST));
    }
    if (st.cullFace)
    {
        GL_CHECK(glEnable(GL_CULL_FACE));
    }
    else
    {
        GL_CHECK(glDisable(GL_CULL_FACE));
    }
    if (s_blendEquationSeparate != nullptr)
    {
        GL_CHECK(s_blendEquationSeparate((GLenum)st.blendEqRgb, (GLenum)st.blendEqAlpha));
    }
    else
    {
        GL_CHECK(glBlendEquation((GLenum)st.blendEqRgb));
    }
    if (s_blendFuncSeparate != nullptr)
    {
        GL_CHECK(s_blendFuncSeparate(
            (GLenum)st.blendSrcRgb,
            (GLenum)st.blendDstRgb,
            (GLenum)st.blendSrcAlpha,
            (GLenum)st.blendDstAlpha));
    }
    else
    {
        GL_CHECK(glBlendFunc((GLenum)st.blendSrcRgb, (GLenum)st.blendDstRgb));
    }
    if (st.blend)
    {
        GL_CHECK(glEnable(GL_BLEND));
    }
    else
    {
        GL_CHECK(glDisable(GL_BLEND));
    }
    GL_CHECK(glColorMask(st.colorMask[0], st.colorMask[1], st.colorMask[2], st.colorMask[3]));
    GL_CHECK(glUseProgram((GLuint)st.program));
    if (glctx_caps_get()->has_vao)
    {
        GL_CHECK(glBindVertexArray((GLuint)st.vao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, (GLuint)st.vbo));
}

static uint32_t SubmitTelegraphDraw(
    const float projectionMat[16],
    float timeSeconds,
    int visualPreset,
    const HD2DTelegraphVertex *verts,
    size_t vertCount,
    bool enableDepthTest)
{
    if (vertCount == 0u || verts == nullptr)
    {
        return 0u;
    }
    if (!EnsureTelegraphGpuResourcesReady())
    {
        return 0u;
    }

    SavedTelegraphGLState saved;
    SaveTelegraphGLState(&saved);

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
    GL_CHECK(glDisable(GL_STENCIL_TEST));
    GL_CHECK(glDisable(GL_SCISSOR_TEST));
    GL_CHECK(glDisable(GL_CULL_FACE));
    GL_CHECK(glEnable(GL_BLEND));
    if (s_blendEquationSeparate != nullptr)
    {
        GL_CHECK(s_blendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD));
    }
    else
    {
        GL_CHECK(glBlendEquation(GL_FUNC_ADD));
    }
    if (s_blendFuncSeparate != nullptr)
    {
        GL_CHECK(s_blendFuncSeparate(
            GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
    }
    else
    {
        GL_CHECK(glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
    }

    GL_CHECK(glUseProgram(s_gpu->pipeline.program));
    GL_CHECK(glUniformMatrix4fv(s_gpu->uProjectionLoc, 1, GL_FALSE, projectionMat));
    GL_CHECK(glUniform1i(s_gpu->uPassModeLoc, 0));
    if (s_gpu->uTimeLoc >= 0)
    {
        GL_CHECK(glUniform1f(s_gpu->uTimeLoc, timeSeconds));
    }
    if (s_gpu->uPresetLoc >= 0)
    {
        GL_CHECK(glUniform1i(s_gpu->uPresetLoc, visualPreset));
    }

    if (glctx_caps_get()->has_vao && s_gpu->vao != 0)
    {
        GL_CHECK(glBindVertexArray(s_gpu->vao));
    }
    GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_gpu->vbo));

    const size_t totalBytes = vertCount * sizeof(HD2DTelegraphVertex);
    GL_CHECK(glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(totalBytes), nullptr, GL_DYNAMIC_DRAW));
    GL_CHECK(glBufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(totalBytes), verts));
    if (!glctx_caps_get()->has_vao)
    {
        BindTelegraphAttribsNoVao();
    }
    g_frameStats.vertexUploads++;
    g_frameStats.bytesUploaded += uint64_t(totalBytes);

    // Single batched draw call for ALL active telegraphs and all 4 shapes!
    GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, GLsizei(vertCount)));
    g_frameStats.drawCalls++;

    // Restore ALL touched GL state before invalidating RenderState cache.
    RestoreTelegraphGLState(saved);
    RenderState_InvalidateCache();
    return 1u;
}

static HD2DTelegraphContext BuildRuntimeContext()
{
    const HD2DFrameDesc &desc = HD2DPassHost_GetCurrentFrameDesc();

    HD2DTelegraphContext ctx;
    ctx.visualPreset = HD2DPassHost_GetVisualPreset();
    ctx.windowDrawOffsetX = g_RenderBounds.WindowDrawOffsetX;
    ctx.windowDrawOffsetY = g_RenderBounds.WindowDrawOffsetY;
    ctx.worldDepthRef = desc.worldDepthRef;
    ctx.viewportX = desc.viewportX;
    ctx.viewportY = desc.viewportY;
    ctx.viewportWidth = desc.viewportWidth;
    ctx.viewportHeight = desc.viewportHeight;
    ctx.sceneScale = (desc.sceneScale > 0.001f) ? desc.sceneScale : 1.0f;
    ctx.nowTicksMs = g_Ticks;
    ctx.timeSeconds = float(g_Ticks % 3600000u) * 0.001f;
    return ctx;
}

static const HD2DPass1aSurface *WarmupFlatSurfaceLookup(int16_t x, int16_t y, int8_t refZ)
{
    static HD2DPass1aSurface s_surf;
    s_surf.tileX = x;
    s_surf.tileY = y;
    s_surf.surfaceZ = refZ;
    s_surf.maxPass1aPriorityZ = float(refZ);
    const float centerY = float(int(x) + int(y)) * 22.0f + 32.0f;
    s_surf.screenCornerY[0] = centerY - 22.0f;
    s_surf.screenCornerY[1] = centerY;
    s_surf.screenCornerY[2] = centerY;
    s_surf.screenCornerY[3] = centerY + 22.0f;
    return &s_surf;
}

static void RunWarmUpSelfTestOnce()
{
    if ((s_gpu != nullptr && (s_gpu->warmedUp || s_gpu->warmingUp)) ||
        SDL_GL_GetCurrentContext() == nullptr)
    {
        return;
    }

    if (!EnsureTelegraphGpuResourcesReady())
    {
        return;
    }

    s_gpu->warmingUp = true;
    const RenderFrameStats savedStats = g_frameStats;

    GLint savedFbo = 0;
    GLint savedViewport[4] = { 0, 0, 0, 0 };
    GLfloat savedClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    SavedTelegraphGLState savedGl;
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFbo));
    GL_CHECK(glGetIntegerv(GL_VIEWPORT, savedViewport));
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClearColor));
    SaveTelegraphGLState(&savedGl);

    bool shapes4Ok = false;
    bool depthOcclOk = false;
    uint32_t batchDraws = 0u;
    uint32_t floorRgb = 0u;
    uint32_t balcRgb = 0u;
    double gpuMs = -1.0;

    CRenderFrameBuffer scratch;
    if (scratch.Init(64, 64, TextureGPUFormat::TextureGPUFormat_RGBA8, true))
    {
        float ortho[16];
        HD2DTelegraphs_ComputeOrthoMatrix(0, 0, 64, 64, 1.0f, -1024, 1024, ortho);

        auto makeSolidQuad = [](HD2DTelegraphVertex *dst,
                                float x0,
                                float y0,
                                float x1,
                                float y1,
                                float zDepth,
                                float r,
                                float g,
                                float b) {
            HD2DTelegraphVertex v = {};
            v.centerRad[0] = r;
            v.centerRad[1] = g;
            v.centerRad[2] = b;
            v.centerRad[3] = 1.0f;
            dst[0] = v; dst[0].pos[0] = x0; dst[0].pos[1] = y0; dst[0].pos[2] = zDepth;
            dst[1] = v; dst[1].pos[0] = x1; dst[1].pos[1] = y0; dst[1].pos[2] = zDepth;
            dst[2] = v; dst[2].pos[0] = x0; dst[2].pos[1] = y1; dst[2].pos[2] = zDepth;
            dst[3] = v; dst[3].pos[0] = x1; dst[3].pos[1] = y0; dst[3].pos[2] = zDepth;
            dst[4] = v; dst[4].pos[0] = x1; dst[4].pos[1] = y1; dst[4].pos[2] = zDepth;
            dst[5] = v; dst[5].pos[0] = x0; dst[5].pos[1] = y1; dst[5].pos[2] = zDepth;
        };

        auto drawDepthPrepass = [&](const HD2DTelegraphVertex *verts, size_t count) {
            GL_CHECK(glDisable(GL_BLEND));
            GL_CHECK(glDisable(GL_STENCIL_TEST));
            GL_CHECK(glDisable(GL_CULL_FACE));
            GL_CHECK(glEnable(GL_DEPTH_TEST));
            GL_CHECK(glDepthMask(GL_TRUE));
            GL_CHECK(glDepthFunc(GL_ALWAYS));
            GL_CHECK(glUseProgram(s_gpu->pipeline.program));
            GL_CHECK(glUniformMatrix4fv(s_gpu->uProjectionLoc, 1, GL_FALSE, ortho));
            GL_CHECK(glUniform1i(s_gpu->uPassModeLoc, 1));
            if (glctx_caps_get()->has_vao && s_gpu->vao != 0)
            {
                GL_CHECK(glBindVertexArray(s_gpu->vao));
            }
            GL_CHECK(glBindBuffer(GL_ARRAY_BUFFER, s_gpu->vbo));
            GL_CHECK(glBufferData(
                GL_ARRAY_BUFFER,
                GLsizeiptr(count * sizeof(HD2DTelegraphVertex)),
                verts,
                GL_DYNAMIC_DRAW));
            if (!glctx_caps_get()->has_vao)
            {
                BindTelegraphAttribsNoVao();
            }
            GL_CHECK(glDrawArrays(GL_TRIANGLES, 0, GLsizei(count)));
            GL_CHECK(glDepthFunc(GL_LEQUAL));
        };

        const float pass1aGroundDepth = 1.270f;
        const float pass1aBalconyDepth = 1.470f; // +20 Z balcony (+0.20 closer in eye Z)

        HD2DTelegraphContext testCtx;
        testCtx.visualPreset =
            (HD2DPassHost_GetVisualPreset() != 0) ? HD2DPassHost_GetVisualPreset() : 1;
        testCtx.windowDrawOffsetX = -32;
        testCtx.windowDrawOffsetY = -32;
        testCtx.worldDepthRef = 0.0f;
        testCtx.viewportWidth = 64;
        testCtx.viewportHeight = 64;
        testCtx.sceneScale = 1.0f;
        testCtx.nowTicksMs = 1500u;
        testCtx.timeSeconds = 1.5f;

        // Test 1: All 4 shapes (Circle, Cone, Line, Ring) batched into 1 draw call.
        HD2DTelegraphStore synthStore;
        HD2DTelegraphs_InitStore(&synthStore);
        const HD2DTelegraphWireMsg mCircle = {
            1u, HD2DTelegraphAction_Spawn, HD2DTelegraphShape_Circle, HD2DTelegraphDanger_Damage,
            0, 0, 0, 24u, 0u, 0u, 0u, 1500u, 3000u
        };
        const HD2DTelegraphWireMsg mCone = {
            2u, HD2DTelegraphAction_Spawn, HD2DTelegraphShape_Cone, HD2DTelegraphDanger_Lethal,
            0, 0, 0, 28u, 0u, 355u, 40u, 1200u, 3000u
        };
        const HD2DTelegraphWireMsg mLine = {
            3u, HD2DTelegraphAction_Spawn, HD2DTelegraphShape_Line, HD2DTelegraphDanger_Interrupt,
            0, 0, 0, 32u, 8u, 90u, 0u, 1000u, 2000u
        };
        const HD2DTelegraphWireMsg mRing = {
            4u, HD2DTelegraphAction_Spawn, HD2DTelegraphShape_Ring, HD2DTelegraphDanger_Heal,
            0, 0, 0, 32u, 12u, 0u, 0u, 800u, 2000u
        };
        HD2DTelegraphs_ApplyMessage(&synthStore, mCircle, 1000u);
        HD2DTelegraphs_ApplyMessage(&synthStore, mCone, 1000u);
        HD2DTelegraphs_ApplyMessage(&synthStore, mLine, 1000u);
        HD2DTelegraphs_ApplyMessage(&synthStore, mRing, 1000u);

        const HD2DTelegraphBatchCounts batch4 = HD2DTelegraphs_BuildBatch(
            synthStore,
            testCtx,
            &WarmupFlatSurfaceLookup,
            s_gpu->scratch,
            HD2D_MAX_TELEGRAPH_VERTICES);

        HD2DTelegraphVertex fullGround[6];
        makeSolidQuad(fullGround, 0.0f, 0.0f, 64.0f, 64.0f, pass1aGroundDepth, 0.30f, 0.30f, 0.30f);

        GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, scratch.GetFrameBuffer().handle));
        GL_CHECK(glViewport(0, 0, 64, 64));
        GL_CHECK(glDisable(GL_SCISSOR_TEST));
        GL_CHECK(glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
        GL_CHECK(glDepthMask(GL_TRUE));
        GL_CHECK(glStencilMask(0xFF));
        GL_CHECK(glClearColor(0.0f, 0.0f, 0.0f, 1.0f));
        GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
        drawDepthPrepass(fullGround, 6);
        batchDraws = SubmitTelegraphDraw(
            ortho,
            testCtx.timeSeconds,
            testCtx.visualPreset,
            s_gpu->scratch,
            batch4.vertices,
            true);
        shapes4Ok = (batch4.acceptedZones == 4u && batch4.vertices >= 24u && batchDraws == 1u);

        // Test 2: Real Pass 1a depth passing (x < 32 at 1.270) AND +20 Z balcony occlusion
        // (x >= 32 at 1.470) with enableDepthTest = true for a tile-(0,0) circle at 1.272.
        HD2DTelegraphStore occlStore;
        HD2DTelegraphs_InitStore(&occlStore);
        const HD2DTelegraphWireMsg mOccl = {
            99u, HD2DTelegraphAction_Spawn, HD2DTelegraphShape_Circle, HD2DTelegraphDanger_Damage,
            0, 0, 0, 16u, 0u, 0u, 0u, 1000u, 2000u
        };
        HD2DTelegraphs_ApplyMessage(&occlStore, mOccl, 1000u);

        // Emit only tile (0,0) at depth 1.272 covering (32, 32) +/- 22 px so left pixel (24, 32)
        // is on ground floor (1.270) and right pixel (40, 32) is under +20 Z balcony (1.470).
        auto singleTileLookup = [](int16_t x, int16_t y, int8_t refZ) -> const HD2DPass1aSurface * {
            if (x != 0 || y != 0)
            {
                return nullptr;
            }
            return WarmupFlatSurfaceLookup(x, y, refZ);
        };
        const HD2DTelegraphBatchCounts occlBatch = HD2DTelegraphs_BuildBatch(
            occlStore,
            testCtx,
            singleTileLookup,
            s_gpu->scratch,
            HD2D_MAX_TELEGRAPH_VERTICES);

        HD2DTelegraphVertex splitBalc[12];
        makeSolidQuad(splitBalc, 0.0f, 0.0f, 32.0f, 64.0f, pass1aGroundDepth, 0.30f, 0.30f, 0.30f);
        makeSolidQuad(splitBalc + 6, 32.0f, 0.0f, 64.0f, 64.0f, pass1aBalconyDepth, 0.55f, 0.40f, 0.25f);

        GL_CHECK(glDisable(GL_SCISSOR_TEST));
        GL_CHECK(glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
        GL_CHECK(glDepthMask(GL_TRUE));
        GL_CHECK(glStencilMask(0xFF));
        GL_CHECK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
        drawDepthPrepass(splitBalc, 12);
        SubmitTelegraphDraw(
            ortho,
            testCtx.timeSeconds,
            testCtx.visualPreset,
            s_gpu->scratch,
            occlBatch.vertices,
            true);

        uint8_t pxFloor[4] = { 0, 0, 0, 0 };
        uint8_t pxBalc[4] = { 0, 0, 0, 0 };
        GL_CHECK(glReadPixels(24, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxFloor));
        GL_CHECK(glReadPixels(40, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pxBalc));
        floorRgb = (uint32_t(pxFloor[0]) << 16) | (uint32_t(pxFloor[1]) << 8) | uint32_t(pxFloor[2]);
        balcRgb = (uint32_t(pxBalc[0]) << 16) | (uint32_t(pxBalc[1]) << 8) | uint32_t(pxBalc[2]);

        // Ground base RGB=(77, 77, 77) must be strongly crimson-tinted (R > 110, R > B + 25).
        // Balcony base RGB=(140, 102, 64) must remain 100% untouched!
        const bool floorShaded = (int(pxFloor[0]) > 110 && int(pxFloor[0]) > int(pxFloor[2]) + 25);
        const bool balcUntouched =
            (abs(int(pxBalc[0]) - 140) <= 2 && abs(int(pxBalc[1]) - 102) <= 2 &&
             abs(int(pxBalc[2]) - 64) <= 2);
        depthOcclOk = floorShaded && balcUntouched;

        // Test 3: Optional GPU timer measurement under XUO_GPU_TIMER=1 (pausing outer query safely).
        const char *envTimer = getenv("XUO_GPU_TIMER");
        if (envTimer != nullptr && envTimer[0] != '\0' && envTimer[0] != '0' &&
            TelegraphTimerProcsAvailable())
        {
            // Rebuild the 4-shape batch for realistic GPU timing.
            const HD2DTelegraphBatchCounts benchBatch = HD2DTelegraphs_BuildBatch(
                synthStore,
                testCtx,
                &WarmupFlatSurfaceLookup,
                s_gpu->scratch,
                HD2D_MAX_TELEGRAPH_VERTICES);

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
                SubmitTelegraphDraw(
                    ortho,
                    testCtx.timeSeconds + float(it) * 0.016f,
                    testCtx.visualPreset,
                    s_gpu->scratch,
                    benchBatch.vertices,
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

    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFbo));
    GL_CHECK(glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]));
    GL_CHECK(glClearColor(
        savedClearColor[0], savedClearColor[1], savedClearColor[2], savedClearColor[3]));
    RestoreTelegraphGLState(savedGl);
    RenderState_InvalidateCache();

    const GLenum err = glGetError();
    Info(
        Renderer,
        "MOD-024 HD2DTelegraphs warm-up: preset=%d shader=%d shapes4=%d draws=%u "
        "depthOccl=%d (floor=0x%06x balc=0x%06x) gpuMs=%.3f glErr=0x%04x",
        HD2DPassHost_GetVisualPreset(),
        s_gpu->ready ? 1 : 0,
        shapes4Ok ? 1 : 0,
        (unsigned int)batchDraws,
        depthOcclOk ? 1 : 0,
        (unsigned int)floorRgb,
        (unsigned int)balcRgb,
        gpuMs,
        (unsigned int)err);

    g_frameStats = savedStats;
    s_gpu->warmedUp = true;
    s_gpu->warmingUp = false;
}

#endif // defined(USE_GL3) || defined(USE_GLES)

} // namespace

// ---------------------------------------------------------------------------
// Pure C++14 Wire Codec (Exact Parity with MOD-023 TelegraphPackets.cs)
// ---------------------------------------------------------------------------

bool HD2DTelegraphs_DecodePayload(
    const uint8_t *payload, size_t payloadLen, HD2DTelegraphWireMsg *outMsg)
{
    if (payload == nullptr || outMsg == nullptr || payloadLen != HD2D_TELEGRAPH_PAYLOAD_SIZE)
    {
        return false;
    }

    const uint8_t action = payload[4];
    const uint8_t shape = payload[5];
    const uint8_t dangerType = payload[6];
    if (action > HD2DTelegraphAction_Detonate || shape > HD2DTelegraphShape_Ring ||
        dangerType > HD2DTelegraphDanger_Heal)
    {
        return false;
    }

    HD2DTelegraphWireMsg msg;
    msg.telegraphId = ModernProtocol::ReadU32BE(payload + 0);
    msg.action = action;
    msg.shape = shape;
    msg.dangerType = dangerType;
    msg.worldX = ModernProtocol::ReadI16BE(payload + 7);
    msg.worldY = ModernProtocol::ReadI16BE(payload + 9);
    msg.worldZ = static_cast<int8_t>(payload[11]);
    msg.primaryRadiusFx16 = ModernProtocol::ReadU16BE(payload + 12);

    const uint16_t rawSecondary = ModernProtocol::ReadU16BE(payload + 14);
    msg.secondaryParamFx16 =
        (shape == HD2DTelegraphShape_Ring || shape == HD2DTelegraphShape_Line) ? rawSecondary : 0u;

    msg.angleDeg = static_cast<uint16_t>(ModernProtocol::ReadU16BE(payload + 16) % 360u);

    const uint16_t rawArc = ModernProtocol::ReadU16BE(payload + 18);
    msg.arcDeg =
        (shape == HD2DTelegraphShape_Cone) ? ((rawArc > 360u) ? uint16_t(360u) : rawArc) : 0u;

    const uint32_t rawRemaining = ModernProtocol::ReadU32BE(payload + 20);
    msg.remainingMs =
        (action == HD2DTelegraphAction_Cancel || action == HD2DTelegraphAction_Detonate)
            ? 0u
            : rawRemaining;
    msg.totalDurationMs = ModernProtocol::ReadU32BE(payload + 24);

    *outMsg = msg;
    return true;
}

bool HD2DTelegraphs_DecodeFrame(
    const uint8_t *frame, size_t frameLen, HD2DTelegraphWireMsg *outMsg)
{
    if (frame == nullptr || outMsg == nullptr || frameLen != HD2D_TELEGRAPH_FRAME_SIZE)
    {
        return false;
    }
    if (frame[0] != ModernProtocol::PacketId || frame[3] != ModernProtocol::SubcommandId ||
        frame[4] != ModernProtocol::Op_GroundTelegraph)
    {
        return false;
    }
    if (ModernProtocol::ReadU16BE(frame + 1) != uint16_t(HD2D_TELEGRAPH_FRAME_SIZE))
    {
        return false;
    }
    return HD2DTelegraphs_DecodePayload(
        frame + ModernProtocol::HeaderSize, HD2D_TELEGRAPH_PAYLOAD_SIZE, outMsg);
}

// ---------------------------------------------------------------------------
// Pure C++14 Zone Store, Lifecycle & Deterministic Analytical SDF / Batching
// ---------------------------------------------------------------------------

void HD2DTelegraphs_InitStore(HD2DTelegraphStore *store)
{
    HD2DTelegraphs_ClearStore(store);
}

void HD2DTelegraphs_ClearStore(HD2DTelegraphStore *store)
{
    if (store == nullptr)
    {
        return;
    }
    store->count = 0u;
    memset(store->zones, 0, sizeof(store->zones));
}

const HD2DTelegraphZone *HD2DTelegraphs_FindZone(
    const HD2DTelegraphStore *store, uint32_t telegraphId)
{
    if (store == nullptr)
    {
        return nullptr;
    }
    for (size_t i = 0; i < store->count; ++i)
    {
        if (store->zones[i].telegraphId == telegraphId)
        {
            return &store->zones[i];
        }
    }
    return nullptr;
}

bool HD2DTelegraphs_ApplyMessage(
    HD2DTelegraphStore *store, const HD2DTelegraphWireMsg &msg, uint32_t nowTicksMs)
{
    if (store == nullptr || msg.action > HD2DTelegraphAction_Detonate ||
        msg.shape > HD2DTelegraphShape_Ring || msg.dangerType > HD2DTelegraphDanger_Heal)
    {
        return false;
    }

    size_t existingIdx = store->count;
    for (size_t i = 0; i < store->count; ++i)
    {
        if (store->zones[i].telegraphId == msg.telegraphId)
        {
            existingIdx = i;
            break;
        }
    }

    if (msg.action == HD2DTelegraphAction_Cancel)
    {
        if (existingIdx < store->count)
        {
            RemoveZoneAt(store, existingIdx);
        }
        return true;
    }

    auto populateZone = [&](HD2DTelegraphZone &z, bool isDetonate) {
        z.telegraphId = msg.telegraphId;
        z.shape = msg.shape;
        z.dangerType = msg.dangerType;
        z.worldX = msg.worldX;
        z.worldY = msg.worldY;
        z.worldZ = msg.worldZ;
        z.primaryRadiusFx16 = msg.primaryRadiusFx16;
        z.secondaryParamFx16 =
            (msg.shape == HD2DTelegraphShape_Ring || msg.shape == HD2DTelegraphShape_Line)
                ? msg.secondaryParamFx16
                : 0u;
        z.angleDeg = static_cast<uint16_t>(msg.angleDeg % 360u);
        z.arcDeg = (msg.shape == HD2DTelegraphShape_Cone)
                       ? ((msg.arcDeg > 360u) ? uint16_t(360u) : msg.arcDeg)
                       : 0u;
        if (msg.totalDurationMs > 0u || z.totalDurationMs == 0u)
        {
            z.totalDurationMs = msg.totalDurationMs;
        }
        z.lastSyncTicksMs = nowTicksMs;
        if (isDetonate)
        {
            z.detonating = true;
            z.remainingAtSyncMs = 0u;
            z.detonateStartTicksMs = nowTicksMs;
        }
        else
        {
            z.detonating = false;
            z.remainingAtSyncMs = msg.remainingMs;
            z.detonateStartTicksMs = 0u;
        }
    };

    const bool isDetonate = (msg.action == HD2DTelegraphAction_Detonate);

    if (existingIdx < store->count)
    {
        populateZone(store->zones[existingIdx], isDetonate);
        return true;
    }

    size_t insertIdx = store->count;
    if (insertIdx < HD2D_MAX_TELEGRAPH_ZONES)
    {
        store->count++;
    }
    else
    {
        // Bounded cap (64): evict oldest detonating zone first, else oldest active zone.
        size_t evictIdx = 0u;
        bool foundDetonating = false;
        uint32_t oldestAge = 0u;
        for (size_t i = 0; i < store->count; ++i)
        {
            const HD2DTelegraphZone &cand = store->zones[i];
            const uint32_t age = nowTicksMs - cand.lastSyncTicksMs;
            if (cand.detonating && !foundDetonating)
            {
                foundDetonating = true;
                evictIdx = i;
                oldestAge = age;
            }
            else if (cand.detonating == foundDetonating && age >= oldestAge)
            {
                evictIdx = i;
                oldestAge = age;
            }
        }
        insertIdx = evictIdx;
    }

    store->zones[insertIdx] = HD2DTelegraphZone{};
    populateZone(store->zones[insertIdx], isDetonate);
    return true;
}

size_t HD2DTelegraphs_TickStore(HD2DTelegraphStore *store, uint32_t nowTicksMs)
{
    if (store == nullptr || store->count == 0u)
    {
        return 0u;
    }

    size_t removed = 0u;
    size_t i = 0u;
    while (i < store->count)
    {
        const HD2DTelegraphZone &z = store->zones[i];
        bool expired = false;
        if (z.detonating)
        {
            const uint32_t flashElapsed = nowTicksMs - z.detonateStartTicksMs;
            expired = (flashElapsed >= HD2D_TELEGRAPH_DETONATE_FLASH_MS);
        }
        else
        {
            const uint32_t elapsed = nowTicksMs - z.lastSyncTicksMs;
            const uint64_t expireThreshold =
                uint64_t(z.remainingAtSyncMs) + uint64_t(HD2D_TELEGRAPH_EXPIRY_GRACE_MS);
            expired = (uint64_t(elapsed) >= expireThreshold);
        }

        if (expired)
        {
            RemoveZoneAt(store, i);
            ++removed;
        }
        else
        {
            ++i;
        }
    }
    return removed;
}

float HD2DTelegraphs_ComputeProgress(const HD2DTelegraphZone &zone, uint32_t nowTicksMs)
{
    if (zone.detonating || zone.totalDurationMs == 0u)
    {
        return 1.0f;
    }
    const uint32_t elapsed = nowTicksMs - zone.lastSyncTicksMs;
    const uint32_t remaining =
        (elapsed < zone.remainingAtSyncMs) ? (zone.remainingAtSyncMs - elapsed) : 0u;
    const float remFrac = float(remaining) / float(zone.totalDurationMs);
    return ClampF(1.0f - remFrac, 0.0f, 1.0f);
}

float HD2DTelegraphs_ComputeDetonateFlash(const HD2DTelegraphZone &zone, uint32_t nowTicksMs)
{
    if (!zone.detonating)
    {
        return 0.0f;
    }
    const uint32_t elapsed = nowTicksMs - zone.detonateStartTicksMs;
    if (elapsed >= HD2D_TELEGRAPH_DETONATE_FLASH_MS)
    {
        return 0.0f;
    }
    return ClampF(1.0f - float(elapsed) / float(HD2D_TELEGRAPH_DETONATE_FLASH_MS), 0.0f, 1.0f);
}

float HD2DTelegraphs_EvaluateSDF(
    const HD2DTelegraphZone &zone, float worldX, float worldY, float *outFillCoord)
{
    const float dx = worldX - float(zone.worldX);
    const float dy = worldY - float(zone.worldY);
    const float dist = sqrtf(dx * dx + dy * dy);
    const float primary = MaxF(float(zone.primaryRadiusFx16) * HD2D_TELEGRAPH_FX16_INV, 0.05f);
    const float secondary = float(zone.secondaryParamFx16) * HD2D_TELEGRAPH_FX16_INV;

    float angleArc[4];
    ComputeZoneAngleArcVec(zone, angleArc);
    const float dirX = angleArc[0];
    const float dirY = angleArc[1];
    const float along = dx * dirX + dy * dirY;
    const float across = -dx * dirY + dy * dirX;

    float sd = 1e6f;
    float fillCoord = 0.0f;

    switch (zone.shape)
    {
        case HD2DTelegraphShape_Circle:
        {
            sd = dist - primary;
            fillCoord = ClampF(dist / primary, 0.0f, 1.0f);
            break;
        }
        case HD2DTelegraphShape_Cone:
        {
            const float cosH = angleArc[2];
            const float sinH = angleArc[3];
            if (cosH > 1.5f)
            {
                sd = 1e6f;
            }
            else if (cosH < -1.5f)
            {
                sd = dist - primary;
            }
            else
            {
                const float qx = along;
                const float qy = fabsf(across);
                const float proj = ClampF(qx * cosH + qy * sinH, 0.0f, primary);
                const float rx = qx - cosH * proj;
                const float ry = qy - sinH * proj;
                const float dRay = sqrtf(rx * rx + ry * ry);
                const float wedgeSign = ((cosH * qy - sinH * qx) > 0.0f) ? 1.0f : -1.0f;
                sd = MaxF(dist - primary, dRay * wedgeSign);
            }
            fillCoord = ClampF(dist / primary, 0.0f, 1.0f);
            break;
        }
        case HD2DTelegraphShape_Line:
        {
            const float halfLen = primary * 0.5f;
            const float halfW = MaxF(secondary, 0.08f);
            const float qx = fabsf(along - halfLen) - halfLen;
            const float qy = fabsf(across) - halfW;
            const float ox = MaxF(qx, 0.0f);
            const float oy = MaxF(qy, 0.0f);
            sd = sqrtf(ox * ox + oy * oy) + MinF(MaxF(qx, qy), 0.0f);
            fillCoord = ClampF(along / primary, 0.0f, 1.0f);
            break;
        }
        case HD2DTelegraphShape_Ring:
        {
            if (secondary > primary)
            {
                sd = 1e6f;
                fillCoord = 0.0f;
                break;
            }
            sd = MaxF(dist - primary, secondary - dist);
            fillCoord = ClampF((dist - secondary) / MaxF(primary - secondary, 0.05f), 0.0f, 1.0f);
            break;
        }
        default:
        {
            sd = 1e6f;
            fillCoord = 0.0f;
            break;
        }
    }

    if (outFillCoord != nullptr)
    {
        *outFillCoord = fillCoord;
    }
    return sd;
}

void HD2DTelegraphs_ComputeOrthoMatrix(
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

    outMat4[0] = 2.0f / (scaledRight - scaledLeft);
    outMat4[5] = 2.0f / (scaledTop - scaledBottom);
    outMat4[10] = -2.0f / (zFar - zNear);
    outMat4[12] = -(scaledRight + scaledLeft) / (scaledRight - scaledLeft);
    outMat4[13] = -(scaledTop + scaledBottom) / (scaledTop - scaledBottom);
    outMat4[14] = -(zFar + zNear) / (zFar - zNear);
    outMat4[15] = 1.0f;
}

HD2DTelegraphBatchCounts HD2DTelegraphs_BuildBatch(
    const HD2DTelegraphStore &store,
    const HD2DTelegraphContext &ctx,
    HD2DTelegraphSurfaceLookupFn surfaceLookup,
    HD2DTelegraphVertex *outVerts,
    size_t maxVerts)
{
    HD2DTelegraphBatchCounts counts;
    if (ctx.visualPreset == 0 || store.count == 0u || surfaceLookup == nullptr ||
        outVerts == nullptr || maxVerts < 6u)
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

    for (size_t zIdx = 0; zIdx < store.count; ++zIdx)
    {
        if (counts.vertices + 6u > maxVerts)
        {
            break;
        }

        const HD2DTelegraphZone &zone = store.zones[zIdx];
        if (zone.shape == HD2DTelegraphShape_Cone && zone.arcDeg == 0u)
        {
            continue;
        }

        const float primary = float(zone.primaryRadiusFx16) * HD2D_TELEGRAPH_FX16_INV;
        const float secondary = float(zone.secondaryParamFx16) * HD2D_TELEGRAPH_FX16_INV;
        if (primary <= 0.001f)
        {
            continue;
        }
        if (zone.shape == HD2DTelegraphShape_Ring && secondary > primary)
        {
            continue;
        }

        float angleArc[4];
        ComputeZoneAngleArcVec(zone, angleArc);
        const float dirX = angleArc[0];
        const float dirY = angleArc[1];
        const float progress = HD2DTelegraphs_ComputeProgress(zone, ctx.nowTicksMs);
        const float flash = HD2DTelegraphs_ComputeDetonateFlash(zone, ctx.nowTicksMs);

        // Compute tight integer tile AABB around the telegraph shape (clamped against malformed packets).
        int minDX = 0;
        int maxDX = 0;
        int minDY = 0;
        int maxDY = 0;
        if (zone.shape == HD2DTelegraphShape_Line)
        {
            const float halfW = MaxF(secondary, 0.08f);
            const float perpX = -dirY;
            const float perpY = dirX;
            const float cx[4] = {
                -perpX * halfW,
                perpX * halfW,
                dirX * primary - perpX * halfW,
                dirX * primary + perpX * halfW
            };
            const float cy[4] = {
                -perpY * halfW,
                perpY * halfW,
                dirY * primary - perpY * halfW,
                dirY * primary + perpY * halfW
            };
            float loX = cx[0], hiX = cx[0], loY = cy[0], hiY = cy[0];
            for (int k = 1; k < 4; ++k)
            {
                loX = MinF(loX, cx[k]);
                hiX = MaxF(hiX, cx[k]);
                loY = MinF(loY, cy[k]);
                hiY = MaxF(hiY, cy[k]);
            }
            minDX = ClampI(int(floorf(loX)) - 1, -kMaxBoundingTiles, kMaxBoundingTiles);
            maxDX = ClampI(int(ceilf(hiX)) + 1, -kMaxBoundingTiles, kMaxBoundingTiles);
            minDY = ClampI(int(floorf(loY)) - 1, -kMaxBoundingTiles, kMaxBoundingTiles);
            maxDY = ClampI(int(ceilf(hiY)) + 1, -kMaxBoundingTiles, kMaxBoundingTiles);
        }
        else
        {
            const int boundR = ClampI(int(ceilf(primary)) + 1, 1, kMaxBoundingTiles);
            minDX = -boundR;
            maxDX = boundR;
            minDY = -boundR;
            maxDY = boundR;
        }

        const float centerRad[4] = {
            float(zone.worldX), float(zone.worldY), primary, secondary
        };
        const float stateVec[4] = {
            float(zone.shape), float(zone.dangerType), progress, flash
        };

        bool emittedAnyForZone = false;
        for (int dy = minDY; dy <= maxDY; ++dy)
        {
            for (int dx = minDX; dx <= maxDX; ++dx)
            {
                if (counts.vertices + 6u > maxVerts)
                {
                    break;
                }

                const int tileXInt = int(zone.worldX) + dx;
                const int tileYInt = int(zone.worldY) + dy;
                if (tileXInt < -32768 || tileXInt > 32767 || tileYInt < -32768 || tileYInt > 32767)
                {
                    continue;
                }
                const int16_t tx = int16_t(tileXInt);
                const int16_t ty = int16_t(tileYInt);

                // Coarse analytical tile culling: a tile diamond extends at most sqrt(0.5) ~= 0.71
                // tiles from its center, plus ~0.24 outer AA glow halo -> 1.05 tile conservative bound.
                const float centerSd = HD2DTelegraphs_EvaluateSDF(zone, float(tx), float(ty));
                if (centerSd > kTileCullMarginTiles)
                {
                    continue;
                }

                const HD2DPass1aSurface *surf = surfaceLookup(tx, ty, zone.worldZ);
                if (surf == nullptr)
                {
                    ++counts.skippedNoSurface;
                    continue;
                }

                // Strict vertical Z-band filter: |telegraph.z - surfaceZ| <= 12
                // so dungeon static floors match cleanly while +20 Z balconies NEVER bleed!
                if (abs(int(zone.worldZ) - int(surf->surfaceZ)) > HD2D_TELEGRAPH_MAX_Z_DELTA)
                {
                    ++counts.skippedZBand;
                    continue;
                }

                const float xCenter =
                    float(int(tx) - int(ty)) * 22.0f - float(ctx.windowDrawOffsetX);
                const float yTop = surf->screenCornerY[0];
                const float yLeft = surf->screenCornerY[1];
                const float yRight = surf->screenCornerY[2];
                const float yBottom = surf->screenCornerY[3];

                if (doCull)
                {
                    const float minY = MinF(MinF(yTop, yLeft), MinF(yRight, yBottom));
                    const float maxY = MaxF(MaxF(yTop, yLeft), MaxF(yRight, yBottom));
                    if ((xCenter + 22.0f) < cullMinX || (xCenter - 22.0f) > cullMaxX ||
                        maxY < cullMinY || minY > cullMaxY)
                    {
                        continue;
                    }
                }

                // Locked MOD-007 Pass 1b depth formula:
                // (float(tx + ty) - worldDepthRef) + (127.0f + maxPass1aPriorityZ) * 0.01f + 0.002f
                const float depthZ = HD2DPassHost_ComputePass1bDepth(
                    tx, ty, ctx.worldDepthRef, surf->maxPass1aPriorityZ);

                const float wx = float(tx);
                const float wy = float(ty);

                // Shared diamond corners centered on (tx, ty) so:
                //   Center of tile (tx, ty) == (tx, ty) (zero 0.5-tile offset vs server ContainsPoint2D)
                //   AND adjacent tiles share exact corner coordinates (100% seamless across tiles!):
                //   Top=(tx-0.5, ty-0.5), Left=(tx-0.5, ty+0.5),
                //   Right=(tx+0.5, ty-0.5), Bottom=(tx+0.5, ty+0.5).
                HD2DTelegraphVertex vTop = {};
                vTop.pos[0] = xCenter;
                vTop.pos[1] = yTop;
                vTop.pos[2] = depthZ;
                vTop.worldPos[0] = wx - 0.5f;
                vTop.worldPos[1] = wy - 0.5f;
                memcpy(vTop.centerRad, centerRad, sizeof(centerRad));
                memcpy(vTop.angleArc, angleArc, sizeof(angleArc));
                memcpy(vTop.state, stateVec, sizeof(stateVec));

                HD2DTelegraphVertex vLeft = vTop;
                vLeft.pos[0] = xCenter - 22.0f;
                vLeft.pos[1] = yLeft;
                vLeft.worldPos[0] = wx - 0.5f;
                vLeft.worldPos[1] = wy + 0.5f;

                HD2DTelegraphVertex vRight = vTop;
                vRight.pos[0] = xCenter + 22.0f;
                vRight.pos[1] = yRight;
                vRight.worldPos[0] = wx + 0.5f;
                vRight.worldPos[1] = wy - 0.5f;

                HD2DTelegraphVertex vBottom = vTop;
                vBottom.pos[0] = xCenter;
                vBottom.pos[1] = yBottom;
                vBottom.worldPos[0] = wx + 0.5f;
                vBottom.worldPos[1] = wy + 0.5f;

                const size_t idx = counts.vertices;
                outVerts[idx + 0] = vTop;
                outVerts[idx + 1] = vLeft;
                outVerts[idx + 2] = vRight;
                outVerts[idx + 3] = vLeft;
                outVerts[idx + 4] = vBottom;
                outVerts[idx + 5] = vRight;
                counts.vertices += 6u;
                ++counts.acceptedTiles;
                emittedAnyForZone = true;
            }
        }

        if (emittedAnyForZone)
        {
            ++counts.acceptedZones;
        }
    }

    return counts;
}

// ---------------------------------------------------------------------------
// Runtime Singleton, ModernProtocol Subscription & Pass 1b Integration
// ---------------------------------------------------------------------------

void HD2DTelegraphs_RegisterProtocol()
{
    if (s_telegraphHandlerId == 0u)
    {
        s_telegraphHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_GroundTelegraph, &HandleWireGroundTelegraph);
    }
    if (s_welcomeHandlerId == 0u)
    {
        s_welcomeHandlerId = ModernProtocol::RegisterWelcomeHandler(&HandleProtocolWelcome);
    }
    if (s_capsChangedHandlerId == 0u)
    {
        s_capsChangedHandlerId =
            ModernProtocol::RegisterCapsChangedHandler(&HandleProtocolCapsChanged);
    }
}

void HD2DTelegraphs_UnregisterProtocol()
{
    if (s_telegraphHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(
            ModernProtocol::Op_GroundTelegraph, s_telegraphHandlerId);
        s_telegraphHandlerId = 0u;
    }
    if (s_welcomeHandlerId != 0u)
    {
        ModernProtocol::UnregisterWelcomeHandler(s_welcomeHandlerId);
        s_welcomeHandlerId = 0u;
    }
    if (s_capsChangedHandlerId != 0u)
    {
        ModernProtocol::UnregisterCapsChangedHandler(s_capsChangedHandlerId);
        s_capsChangedHandlerId = 0u;
    }
}

void HD2DTelegraphs_Init()
{
    HD2DTelegraphs_RegisterProtocol();
    if (s_pass1bRegistered)
    {
        return;
    }
#if defined(USE_GL3) || defined(USE_GLES)
    HD2DPassHost_RegisterPass1b(&HD2DTelegraphs_ExecutePass);
#endif
    s_pass1bRegistered = true;
}

void HD2DTelegraphs_Shutdown()
{
    HD2DTelegraphs_ClearStore(&s_runtimeStore);
    s_sawNegotiatedSession = false;
    s_lastMapIndex = -1;
    HD2DTelegraphs_UnregisterProtocol();
#if defined(USE_GL3) || defined(USE_GLES)
    s_blendFuncSeparate = nullptr;
    s_blendEquationSeparate = nullptr;
    s_blendProcsResolved = false;
    if (s_pass1bRegistered)
    {
        HD2DPassHost_UnregisterPass1b(&HD2DTelegraphs_ExecutePass);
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
    s_pass1bRegistered = false;
    s_lastDrawCalls = 0u;
    s_lastTileCount = 0u;
}

void HD2DTelegraphs_ClearZones()
{
    HD2DTelegraphs_ClearStore(&s_runtimeStore);
    s_lastMapIndex = -1;
}

void HD2DTelegraphs_SyncMapIndex(int currentMapIndex)
{
    if (currentMapIndex < 0)
    {
        return;
    }
    if (s_lastMapIndex >= 0 && currentMapIndex != s_lastMapIndex)
    {
        HD2DTelegraphs_ClearStore(&s_runtimeStore);
    }
    s_lastMapIndex = currentMapIndex;
}

void HD2DTelegraphs_Tick(uint32_t nowTicksMs)
{
    SyncSessionCapRevocation();
    HD2DTelegraphs_TickStore(&s_runtimeStore, nowTicksMs);
}

bool HD2DTelegraphs_ApplyWireMessage(const HD2DTelegraphWireMsg &msg, uint32_t nowTicksMs)
{
    return HD2DTelegraphs_ApplyMessage(&s_runtimeStore, msg, nowTicksMs);
}

void HD2DTelegraphs_WarmUpOnce()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (!HD2DPassHost_IsActive() || SDL_GL_GetCurrentContext() == nullptr)
    {
        return;
    }
    RunWarmUpSelfTestOnce();
#endif
}

void HD2DTelegraphs_ExecutePass()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (!HD2DPassHost_IsActive() || g_renderCmdList == nullptr)
    {
        s_lastDrawCalls = 0u;
        s_lastTileCount = 0u;
        return;
    }

    if (s_gpu == nullptr || !s_gpu->warmedUp)
    {
        RunWarmUpSelfTestOnce();
    }

    SyncSessionCapRevocation();
    HD2DTelegraphs_TickStore(&s_runtimeStore, g_Ticks);

    if (s_runtimeStore.count == 0u || s_gpu == nullptr || !s_gpu->ready)
    {
        s_lastDrawCalls = 0u;
        s_lastTileCount = 0u;
        return;
    }

    const HD2DTelegraphContext ctx = BuildRuntimeContext();
    const HD2DTelegraphBatchCounts counts = HD2DTelegraphs_BuildBatch(
        s_runtimeStore,
        ctx,
        &HD2DPassHost_FindPass1aSurface,
        s_gpu->scratch,
        HD2D_MAX_TELEGRAPH_VERTICES);

    const uint32_t draws = SubmitTelegraphDraw(
        g_renderCmdList->state.projection,
        ctx.timeSeconds,
        ctx.visualPreset,
        s_gpu->scratch,
        counts.vertices,
        true);

    s_lastDrawCalls = draws;
    s_lastTileCount = uint32_t(counts.acceptedTiles);
#endif
}

size_t HD2DTelegraphs_GetActiveZoneCount()
{
    return s_runtimeStore.count;
}

uint32_t HD2DTelegraphs_GetLastDrawCalls()
{
    return s_lastDrawCalls;
}

uint32_t HD2DTelegraphs_GetLastTileCount()
{
    return s_lastTileCount;
}
