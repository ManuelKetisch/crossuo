// SPDX-License-Identifier: AGPL-3.0-or-later

#include "HD2DPassHost.h"
#include "HD2DTelegraphs.h"
#include "HD2DWater.h"
#include <external/gfx/hd2d_upscale.h>

#include <stdlib.h> // abs
#include <string.h> // memcpy, memset

#if defined(USE_GL3) || defined(USE_GLES)
#include "RenderAPI.h"
#define RENDERER_INTERNAL
#include "RenderInternal.h"
#include "RenderFrameBuffer.h"
#include <external/gfx/gfx.h>
#include <external/gfx/glctx.h>
#include <external/gfx/hd2d_post_tonemap.h>
#include <external/gfx/hd2d_post_dof.h>
#include <external/gfx/hd2d_particles.h>
#include <common/logging/logging.h>
#include <glm/gtc/type_ptr.hpp>
#include <glm/ext/matrix_clip_space.hpp>
#include <stdio.h>
#include "../Constants.h"
#include "../Globals.h"
#include "../ScreenStages/GameScreen.h"
#include "../Managers/ConfigManager.h"
#include <xuocore/uodata.h>
#if defined(XUO_ASSISTANT)
#include "../Assistant/core/modernconfig.h"
#endif
#if defined(XUO_SDL_GPU)
#include "GPU/RenderGPUDevice.h"
#include "GPU/HD2DGpuPipelines.h"
#endif
#endif

namespace {

// ---------------------------------------------------------------------------
// Zero-heap-churn per-frame data structures (pure C++14, testable standalone)
// ---------------------------------------------------------------------------
constexpr size_t kMaxPass1bCallbacks = 16;
constexpr size_t kMaxLightCallbacks = 16;
constexpr size_t kMaxShadowCasters = 4096;
constexpr size_t kMaxPass1aSurfaces = 16384;
constexpr size_t kTileBucketCount = 32768; // Power of two; mask = count - 1
constexpr size_t kTileBucketMask = kTileBucketCount - 1;
constexpr int kPass1aMaxZDelta = 12;

using PassCallbackFn = void (*)();

PassCallbackFn s_pass1bCallbacks[kMaxPass1bCallbacks] = {};
size_t s_pass1bCount = 0;

PassCallbackFn s_lightCallbacks[kMaxLightCallbacks] = {};
size_t s_lightCount = 0;

HD2DShadowCaster s_shadowCasters[kMaxShadowCasters] = {};
size_t s_shadowCasterCount = 0;

struct TileSurfaceBucket
{
    uint32_t generation;
    int16_t tileX;
    int16_t tileY;
    int32_t headIndex;
};

TileSurfaceBucket s_tileBuckets[kTileBucketCount] = {};
HD2DPass1aSurface s_surfaces[kMaxPass1aSurfaces] = {};
int32_t s_surfaceNext[kMaxPass1aSurfaces] = {};
size_t s_surfaceCount = 0;
uint32_t s_frameGeneration = 1;

uint32_t s_sceneLightmapTex = 0;
uint32_t s_preTonemapTex = 0;
bool s_preTonemapLinearLit = false;
HD2DFrameDesc s_currentFrameDesc = {};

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

static TileSurfaceBucket *FindOrInsertTileBucket(int16_t x, int16_t y, bool allowInsert)
{
    uint32_t slot = HashTileXY(x, y) & uint32_t(kTileBucketMask);
    for (size_t probe = 0; probe < kTileBucketCount; ++probe)
    {
        TileSurfaceBucket &bucket = s_tileBuckets[slot];
        if (bucket.generation != s_frameGeneration)
        {
            if (!allowInsert)
            {
                return nullptr;
            }
            bucket.generation = s_frameGeneration;
            bucket.tileX = x;
            bucket.tileY = y;
            bucket.headIndex = -1;
            return &bucket;
        }
        if (bucket.tileX == x && bucket.tileY == y)
        {
            return &bucket;
        }
        slot = (slot + 1u) & uint32_t(kTileBucketMask);
    }
    return nullptr;
}

#if defined(USE_GL3) || defined(USE_GLES)

// ---------------------------------------------------------------------------
// GL3/GLES Offscreen HDR Scene FBO & MOD-009 Karis/Tent Bloom + ACES State
// Lazy heap-owned FBO pointer eliminates cross-TU static destruction order UB
// while keeping zero per-frame heap allocations.
// ---------------------------------------------------------------------------
CRenderFrameBuffer *s_sceneFbo = nullptr;
hd2d_post_tonemap_t s_postTonemap = {};
hd2d_post_dof_t s_postDof = {};
hd2d_particles_gpu_t s_particlesGpu = {};
hd2d_upscale_t s_upscale = {};
bool s_worldPassActive = false;
bool s_warmedUp = false;
bool s_warmingUp = false;

HD2DWorldViewDispatchArgs s_worldViewArgs = {};

struct CompositeDispatchArgs
{
    HD2DFrameDesc desc;
};

CompositeDispatchArgs s_compositeArgs = {};
CompositeDispatchArgs s_particlesArgs = {};

#if defined(XUO_SDL_GPU)
HD2DGpuSceneContext s_gpuSceneCtx = {};
HD2DGpuCompositeDispatchArgs s_gpuCompositeArgs = {};

static bool GpuStaticCasterFilter(uint32_t spriteId, uint8_t kind)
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

static void PopulateGpuSceneContext(const HD2DFrameDesc &desc, HD2DGpuSceneContext *outCtx)
{
    if (outCtx == nullptr)
    {
        return;
    }
    outCtx->frameDesc = desc;
    outCtx->serverHour = g_ServerTimeHour;
    outCtx->serverMinute = g_ServerTimeMinute;
    outCtx->lightLevel = g_LightLevel;
    outCtx->personalLightLevel = g_PersonalLightLevel;
    outCtx->mapIndex = g_CurrentMap;
    outCtx->darkNights = g_ConfigManager.DarkNights;
    outCtx->ticksMs = g_Ticks;
    outCtx->playerX = g_RenderBounds.PlayerX;
    outCtx->playerY = g_RenderBounds.PlayerY;
    outCtx->windowDrawOffsetX = g_RenderBounds.WindowDrawOffsetX;
    outCtx->windowDrawOffsetY = g_RenderBounds.WindowDrawOffsetY;
    outCtx->effectiveVisualViewRange = g_ConfigManager.GetEffectiveVisualViewRange();
    outCtx->upscaleFilter = HD2DPassHost_GetUpscaleFilter();
    outCtx->reflectionsEnabled = HD2DWater_AreReflectionsEnabled();
    outCtx->staticCasterFilter = &GpuStaticCasterFilter;
#if defined(XUO_ASSISTANT)
    outCtx->dofEnabled = xuoassist::g_ModernConfig.DoFEnabled;
    outCtx->dofIntensity = xuoassist::g_ModernConfig.DoFIntensity;
#else
    outCtx->dofEnabled = false;
    outCtx->dofIntensity = 0;
#endif
}
#endif

static bool PostTonemapTimerProcsAvailable();

static bool EnsureParticlesReady()
{
    if (s_particlesGpu.initialized)
    {
        return true;
    }
    if (s_particlesGpu.failed)
    {
        return false;
    }
    if (!hd2d_particles_gpu_init(&s_particlesGpu))
    {
        Error(Renderer, "HD2DPassHost: failed to initialize MOD-013 GPU particle renderer");
        return false;
    }
    return true;
}

static bool RunSynthetic1000ParticleBench(int *outDraws, double *outGpuMs)
{
    if (outDraws != nullptr) *outDraws = 0;
    if (outGpuMs != nullptr) *outGpuMs = -1.0;

    const char *envDebug = getenv("XUO_DEBUG_SCREEN");
    const char *envTimer = getenv("XUO_GPU_TIMER");
    const bool debugOn = (envDebug != nullptr && envDebug[0] != '\0' && envDebug[0] != '0');
    const bool timerOn = (envTimer != nullptr && envTimer[0] != '\0' && envTimer[0] != '0');
    if (!debugOn && !timerOn)
    {
        return false;
    }
    if (!s_particlesGpu.initialized)
    {
        return false;
    }

    constexpr int kBenchW = 1280;
    constexpr int kBenchH = 720;
    constexpr int kBenchIters = 8;

    CRenderFrameBuffer benchFbo;
    if (!benchFbo.Init(kBenchW, kBenchH, TextureGPUFormat::TextureGPUFormat_RGBA16F, false))
    {
        return false;
    }

    hd2d_particle_pool_t *benchPool = new hd2d_particle_pool_t();
    hd2d_particles_pool_init(benchPool);

    // Populate exactly 1,000 active particles spanning all 6 kinds (750 alpha + 250 additive HDR).
    for (int i = 0; i < 1000; ++i)
    {
        hd2d_particle_t p = {};
        p.x = float((i * 73) % kBenchW);
        p.y = float((i * 41) % kBenchH);
        p.age = 0.35f;
        p.lifetime = 1.0f;
        if (i < 250)
        {
            p.kind = uint8_t(HD2D_PARTICLE_RAIN_STREAK);
            p.vx = -120.0f;
            p.vy = 160.0f;
            p.size_x = 1.2f;
            p.size_y = 9.0f;
            p.r = 0.74f;
            p.g = 0.85f;
            p.b = 0.98f;
            p.a = 0.50f;
            p.flags = HD2D_PARTICLE_FLAG_ORIENT_VEL;
        }
        else if (i < 400)
        {
            p.kind = uint8_t(HD2D_PARTICLE_RAIN_SPLASH);
            p.size_x = 8.0f;
            p.size_y = 4.5f;
            p.r = 0.75f;
            p.g = 0.86f;
            p.b = 0.98f;
            p.a = 0.45f;
        }
        else if (i < 600)
        {
            p.kind = uint8_t(HD2D_PARTICLE_SNOW);
            p.size_x = 2.6f;
            p.size_y = 2.6f;
            p.r = 0.95f;
            p.g = 0.98f;
            p.b = 1.00f;
            p.a = 0.75f;
        }
        else if (i < 750)
        {
            p.kind = uint8_t(HD2D_PARTICLE_DUST_MOTE);
            p.size_x = 3.2f;
            p.size_y = 3.2f;
            p.r = 0.78f;
            p.g = 0.72f;
            p.b = 0.62f;
            p.a = 0.22f;
        }
        else if (i < 875)
        {
            p.kind = uint8_t(HD2D_PARTICLE_EMBER);
            p.size_x = 2.8f;
            p.size_y = 2.8f;
            p.r = 2.20f;
            p.g = 1.15f;
            p.b = 0.30f;
            p.a = 0.95f;
        }
        else
        {
            p.kind = uint8_t(HD2D_PARTICLE_SPELL_SPARK);
            p.vx = 40.0f;
            p.vy = -55.0f;
            p.size_x = 2.2f;
            p.size_y = 5.5f;
            p.r = 1.80f;
            p.g = 2.30f;
            p.b = 2.60f;
            p.a = 1.00f;
            p.flags = HD2D_PARTICLE_FLAG_ORIENT_VEL;
        }
        hd2d_particles_pool_spawn(benchPool, &p);
    }

    hd2d_particle_render_pass_t pass = {};
    pass.target_fbo = benchFbo.GetFrameBuffer().handle;
    pass.target_use_current = 0;
    pass.target_width = kBenchW;
    pass.target_height = kBenchH;
    pass.viewport_x = 0.0f;
    pass.viewport_y = 0.0f;
    pass.viewport_width = float(kBenchW);
    pass.viewport_height = float(kBenchH);
    pass.scene_scale = 1.0f;

    hd2d_particle_render_result_t res = {};

    // Two unmeasured warm-up iterations.
    hd2d_particles_gpu_render(&s_particlesGpu, benchPool, &pass, &res);
    hd2d_particles_gpu_render(&s_particlesGpu, benchPool, &pass, &res);

    double gpuMs = 0.0;
    if (timerOn && PostTonemapTimerProcsAvailable())
    {
        const bool outerTimer = Render_GpuTimerEnabled();
        if (outerTimer)
        {
            Render_GpuTimerEndFrame();
        }

        GLuint query = 0;
        GL_CHECK(glGenQueries(1, &query));
        GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, query));
        for (int i = 0; i < kBenchIters; ++i)
        {
            hd2d_particles_gpu_render(&s_particlesGpu, benchPool, &pass, &res);
        }
        GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
        GLuint64 elapsedNs = 0;
        GL_CHECK(glGetQueryObjectui64v(query, GL_QUERY_RESULT, &elapsedNs));
        GL_CHECK(glDeleteQueries(1, &query));
        gpuMs = double(elapsedNs) / (double(kBenchIters) * 1000000.0);

        if (outerTimer)
        {
            Render_GpuTimerBeginFrame();
        }
    }

    delete benchPool;
    benchFbo.Free();

    if (outDraws != nullptr) *outDraws = res.draw_calls;
    if (outGpuMs != nullptr) *outGpuMs = gpuMs;
    return true;
}

static void ParticlesPassCallback(void *userData)
{
    const CompositeDispatchArgs *args = static_cast<const CompositeDispatchArgs *>(userData);
    if (args == nullptr || !s_particlesGpu.initialized || s_sceneFbo == nullptr ||
        !s_sceneFbo->Ready() || args->desc.ghostTint || args->desc.deathScreen)
    {
        return;
    }

    const hd2d_particle_pool_t *pool = hd2d_particles_global_pool();
    if (pool == nullptr || pool->count == 0u)
    {
        return;
    }

    hd2d_particle_render_pass_t pass = {};
    pass.target_fbo = s_sceneFbo->GetFrameBuffer().handle;
    pass.target_use_current = 1;
    pass.target_width = int(s_sceneFbo->GetWidth());
    pass.target_height = int(s_sceneFbo->GetHeight());
    pass.viewport_x = float(args->desc.viewportX);
    pass.viewport_y = float(args->desc.viewportY);
    pass.viewport_width = float(args->desc.viewportWidth);
    pass.viewport_height = float(args->desc.viewportHeight);
    pass.scene_scale = (args->desc.sceneScale != 0.0f) ? args->desc.sceneScale : 1.0f;

    hd2d_particle_render_result_t res = {};
    if (hd2d_particles_gpu_render(&s_particlesGpu, pool, &pass, &res) && res.draw_calls > 0)
    {
        g_frameStats.drawCalls += uint64_t(res.draw_calls);
        g_frameStats.vertexUploads += 1u;
        g_frameStats.bytesUploaded += uint64_t(res.uploaded_bytes);
    }
    RenderState_InvalidateCache();
}

static bool EnsurePostTonemapReady(int width, int height)
{
    if (width <= 0 || height <= 0)
    {
        return false;
    }
    if (s_postTonemap.initialized)
    {
        return hd2d_post_tonemap_resize(&s_postTonemap, width, height) != 0;
    }
    if (s_postTonemap.failed)
    {
        return false;
    }
    if (!hd2d_post_tonemap_init(&s_postTonemap, width, height))
    {
        Error(
            Renderer,
            "HD2DPassHost: failed to initialize MOD-009 Karis/tent bloom + ACES tonemap (%dx%d)",
            width,
            height);
        return false;
    }
    return true;
}

static bool EnsurePostDofReady(int width, int height)
{
    if (width <= 0 || height <= 0)
    {
        return false;
    }
    if (s_postDof.initialized)
    {
        return hd2d_post_dof_resize(&s_postDof, width, height) != 0;
    }
    if (s_postDof.failed)
    {
        return false;
    }
    if (!hd2d_post_dof_init(&s_postDof, width, height))
    {
        Error(
            Renderer,
            "HD2DPassHost: failed to initialize MOD-011 DoF/haze/horizon fog (%dx%d)",
            width,
            height);
        return false;
    }
    return true;
}

static bool EnsureUpscaleReady()
{
    if (s_upscale.initialized)
    {
        return true;
    }
    if (s_upscale.failed)
    {
        return false;
    }
    if (!hd2d_upscale_init(&s_upscale))
    {
        Error(Renderer, "HD2DPassHost: failed to initialize MOD-014 pixel-art upscaler");
        return false;
    }
    return true;
}

struct RetinaBenchMetrics
{
    double pipelineMs[HD2D_UPSCALE_FILTER_COUNT] = { -1.0, -1.0, -1.0 };
    double passOnlyMs[HD2D_UPSCALE_FILTER_COUNT] = { -1.0, -1.0, -1.0 };
};

static bool RunOneRetinaUpscaleBench(
    int srcW, int srcH, int dstW, int dstH, RetinaBenchMetrics *outMetrics)
{
    if (outMetrics == nullptr || !s_upscale.initialized || !s_postTonemap.initialized ||
        !s_postDof.initialized)
    {
        return false;
    }

    constexpr int kPipeIters = 6;
    constexpr int kPassIters = 8;

    CRenderFrameBuffer benchScene;
    CRenderFrameBuffer benchTarget;
    if (!benchScene.Init(srcW, srcH, TextureGPUFormat::TextureGPUFormat_RGBA16F, false) ||
        !benchTarget.Init(dstW, dstH, TextureGPUFormat::TextureGPUFormat_RGBA8, false))
    {
        benchTarget.Free();
        benchScene.Free();
        return false;
    }

    // Seed HDR scene with non-trivial bright values (> 1.15 bloom threshold) so
    // DoF/haze + Karis bloom + ACES + upscaling execute full production math.
    GLint savedFb = 0;
    GLfloat savedClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFb));
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClear));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, benchScene.GetFrameBuffer().handle));
    GL_CHECK(glClearColor(2.4f, 1.5f, 0.6f, 1.0f));
    GL_CHECK(glClear(GL_COLOR_BUFFER_BIT));
    GL_CHECK(glClearColor(savedClear[0], savedClear[1], savedClear[2], savedClear[3]));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFb));

    if (!hd2d_post_dof_resize(&s_postDof, srcW, srcH) ||
        !hd2d_post_tonemap_resize(&s_postTonemap, srcW, srcH) ||
        !hd2d_upscale_ensure_source(&s_upscale, srcW, srcH))
    {
        hd2d_upscale_release_source(&s_upscale);
        benchTarget.Free();
        benchScene.Free();
        return false;
    }

    const int preset = HD2DPassHost_GetVisualPreset();

    hd2d_dof_pass_t dofPass;
    memset(&dofPass, 0, sizeof(dofPass));
    dofPass.scene_tex = benchScene.GetTexture();
    dofPass.lightmap_tex = _whiteTex;
    dofPass.fallback_white_tex = _whiteTex;
    dofPass.scene_width = srcW;
    dofPass.scene_height = srcH;
    hd2d_dof_compute_ortho_view(
        0.0f,
        0.0f,
        float(srcW),
        float(srcH),
        1.0f,
        &dofPass.ortho_span_x,
        &dofPass.ortho_span_y,
        &dofPass.focus_u,
        &dofPass.focus_v);
    dofPass.params = hd2d_dof_default_params(preset, 1, 60, 0);
    dofPass.params.focus_y = dofPass.focus_v;
    dofPass.params.has_lightmap = 1;

    hd2d_tonemap_pass_t tmPass;
    memset(&tmPass, 0, sizeof(tmPass));
    tmPass.lightmap_tex = 0u;
    tmPass.fallback_white_tex = _whiteTex;
    tmPass.target_fbo = s_upscale.src_fbo;
    tmPass.scene_width = srcW;
    tmPass.scene_height = srcH;
    tmPass.dst_x = 0;
    tmPass.dst_y = 0;
    tmPass.dst_width = srcW;
    tmPass.dst_height = srcH;
    tmPass.params = hd2d_tonemap_default_params(preset, 0.0f, 0, 0);
    tmPass.params.scene_is_linear = 1;

    hd2d_upscale_pass_t upPass;
    memset(&upPass, 0, sizeof(upPass));
    upPass.src_tex = s_upscale.src_tex;
    upPass.src_width = srcW;
    upPass.src_height = srcH;
    upPass.target_fbo = benchTarget.GetFrameBuffer().handle;
    upPass.dst_x = 0;
    upPass.dst_y = 0;
    upPass.dst_width = dstW;
    upPass.dst_height = dstH;

    const bool outerTimer = Render_GpuTimerEnabled();
    if (outerTimer)
    {
        Render_GpuTimerEndFrame();
    }

    GLuint query = 0;
    GL_CHECK(glGenQueries(1, &query));

    for (int f = 0; f < HD2D_UPSCALE_FILTER_COUNT; ++f)
    {
        upPass.filter = f;
        hd2d_dof_result_t dofRes = {};

        // Unmeasured warm-up iterations for Metal PSO settling.
        for (int w = 0; w < 2; ++w)
        {
            hd2d_post_dof_execute(&s_postDof, &dofPass, &dofRes);
            tmPass.scene_tex = dofRes.output_tex ? dofRes.output_tex : benchScene.GetTexture();
            hd2d_post_tonemap_execute(&s_postTonemap, &tmPass);
            hd2d_upscale_execute(&s_upscale, &upPass, nullptr);
        }

        // Full Phase 1 post+upscale pipeline GPU time (DoF/Haze + Bloom/ACES + Upscale).
        GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, query));
        for (int i = 0; i < kPipeIters; ++i)
        {
            hd2d_post_dof_execute(&s_postDof, &dofPass, &dofRes);
            tmPass.scene_tex = dofRes.output_tex ? dofRes.output_tex : benchScene.GetTexture();
            hd2d_post_tonemap_execute(&s_postTonemap, &tmPass);
            hd2d_upscale_execute(&s_upscale, &upPass, nullptr);
        }
        GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
        GLuint64 pipeNs = 0;
        GL_CHECK(glGetQueryObjectui64v(query, GL_QUERY_RESULT, &pipeNs));
        outMetrics->pipelineMs[f] = double(pipeNs) / (double(kPipeIters) * 1000000.0);

        // Standalone upscale pass GPU time.
        GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, query));
        for (int i = 0; i < kPassIters; ++i)
        {
            hd2d_upscale_execute(&s_upscale, &upPass, nullptr);
        }
        GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
        GLuint64 passNs = 0;
        GL_CHECK(glGetQueryObjectui64v(query, GL_QUERY_RESULT, &passNs));
        outMetrics->passOnlyMs[f] = double(passNs) / (double(kPassIters) * 1000000.0);
    }

    GL_CHECK(glDeleteQueries(1, &query));

    if (outerTimer)
    {
        Render_GpuTimerBeginFrame();
    }

    // Free all temporary benchmark FBOs immediately so zero 1440p/4K VRAM is retained.
    hd2d_upscale_release_source(&s_upscale);
    benchTarget.Free();
    benchScene.Free();
    return true;
}

static bool RunSyntheticRetinaUpscaleBench(
    RetinaBenchMetrics *out1440p, RetinaBenchMetrics *out4k)
{
    const char *envTimer = getenv("XUO_GPU_TIMER");
    if (envTimer == nullptr || envTimer[0] == '\0' || envTimer[0] == '0')
    {
        return false;
    }
    if (!PostTonemapTimerProcsAvailable() || !s_upscale.initialized ||
        !s_postTonemap.initialized || !s_postDof.initialized)
    {
        return false;
    }

    const bool ok1440p = RunOneRetinaUpscaleBench(1280, 720, 2560, 1440, out1440p);
    const bool ok4k = RunOneRetinaUpscaleBench(1920, 1080, 3840, 2160, out4k);

    // Shrink persistent post pyramids back to 64x64 immediately after benchmarking.
    EnsurePostTonemapReady(64, 64);
    EnsurePostDofReady(64, 64);
    hd2d_upscale_release_source(&s_upscale);
    return ok1440p && ok4k;
}

static bool PostTonemapTimerProcsAvailable()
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

static bool RunSynthetic1440pTonemapBench(double *outGpuMs, int *outMips)
{
    if (outGpuMs != nullptr)
    {
        *outGpuMs = -1.0;
    }
    if (outMips != nullptr)
    {
        *outMips = 0;
    }
    const char *envTimer = getenv("XUO_GPU_TIMER");
    if (envTimer == nullptr || envTimer[0] == '\0' || envTimer[0] == '0')
    {
        return false;
    }
    if (!PostTonemapTimerProcsAvailable() || !s_postTonemap.initialized)
    {
        return false;
    }

    constexpr int kBenchW = 2560;
    constexpr int kBenchH = 1440;
    constexpr int kBenchIters = 8;

    CRenderFrameBuffer benchScene;
    CRenderFrameBuffer benchTarget;
    if (!benchScene.Init(kBenchW, kBenchH, TextureGPUFormat::TextureGPUFormat_RGBA16F, false) ||
        !benchTarget.Init(kBenchW, kBenchH, TextureGPUFormat::TextureGPUFormat_RGBA8, false))
    {
        benchTarget.Free();
        benchScene.Free();
        return false;
    }

    // Seed benchScene with a bright HDR color (> 1.15 threshold) so Karis bloom work is non-trivial.
    GLint savedFb = 0;
    GLfloat savedClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFb));
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClear));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, benchScene.GetFrameBuffer().handle));
    GL_CHECK(glClearColor(2.4f, 1.5f, 0.6f, 1.0f));
    GL_CHECK(glClear(GL_COLOR_BUFFER_BIT));
    GL_CHECK(glClearColor(savedClear[0], savedClear[1], savedClear[2], savedClear[3]));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFb));

    if (!hd2d_post_tonemap_resize(&s_postTonemap, kBenchW, kBenchH))
    {
        benchTarget.Free();
        benchScene.Free();
        return false;
    }
    if (outMips != nullptr)
    {
        *outMips = s_postTonemap.mip_count;
    }

    hd2d_tonemap_pass_t pass;
    memset(&pass, 0, sizeof(pass));
    pass.scene_tex = benchScene.GetTexture();
    pass.lightmap_tex = _whiteTex;
    pass.fallback_white_tex = _whiteTex;
    pass.target_fbo = benchTarget.GetFrameBuffer().handle;
    pass.scene_width = kBenchW;
    pass.scene_height = kBenchH;
    pass.dst_x = 0;
    pass.dst_y = 0;
    pass.dst_width = kBenchW;
    pass.dst_height = kBenchH;
    pass.params = hd2d_tonemap_default_params(HD2DPassHost_GetVisualPreset(), 0.0f, 1, 0);

    // Pause outer frame GL_TIME_ELAPSED query if active (OpenGL forbids nested queries).
    const bool outerTimer = Render_GpuTimerEnabled();
    if (outerTimer)
    {
        Render_GpuTimerEndFrame();
    }

    // Two unmeasured warm-up iterations at 1440p before timing.
    hd2d_post_tonemap_execute(&s_postTonemap, &pass);
    hd2d_post_tonemap_execute(&s_postTonemap, &pass);

    GLuint query = 0;
    GL_CHECK(glGenQueries(1, &query));
    GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, query));
    for (int i = 0; i < kBenchIters; ++i)
    {
        hd2d_post_tonemap_execute(&s_postTonemap, &pass);
    }
    GL_CHECK(glEndQuery(GL_TIME_ELAPSED));

    GLuint64 elapsedNs = 0;
    GL_CHECK(glGetQueryObjectui64v(query, GL_QUERY_RESULT, &elapsedNs));
    GL_CHECK(glDeleteQueries(1, &query));

    if (outerTimer)
    {
        Render_GpuTimerBeginFrame();
    }

    benchTarget.Free();
    benchScene.Free();

    if (outGpuMs != nullptr)
    {
        *outGpuMs = double(elapsedNs) / (double(kBenchIters) * 1000000.0);
    }
    return true;
}

static bool RunSynthetic1440pDofBench(
    double *outOnGpuMs,
    double *outOffGpuMs,
    int *outOnBlurPasses,
    int *outOffBlurPasses)
{
    if (outOnGpuMs != nullptr) *outOnGpuMs = -1.0;
    if (outOffGpuMs != nullptr) *outOffGpuMs = -1.0;
    if (outOnBlurPasses != nullptr) *outOnBlurPasses = -1;
    if (outOffBlurPasses != nullptr) *outOffBlurPasses = -1;

    const char *envTimer = getenv("XUO_GPU_TIMER");
    if (envTimer == nullptr || envTimer[0] == '\0' || envTimer[0] == '0')
    {
        return false;
    }
    if (!PostTonemapTimerProcsAvailable() || !s_postDof.initialized)
    {
        return false;
    }

    constexpr int kBenchW = 2560;
    constexpr int kBenchH = 1440;
    constexpr int kBenchIters = 8;

    CRenderFrameBuffer benchScene;
    if (!benchScene.Init(kBenchW, kBenchH, TextureGPUFormat::TextureGPUFormat_RGBA16F, false))
    {
        return false;
    }

    // Seed benchScene with a non-void HDR color so haze, horizon fog, and DoF blur all run.
    GLint savedFb = 0;
    GLfloat savedClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    GL_CHECK(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &savedFb));
    GL_CHECK(glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClear));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, benchScene.GetFrameBuffer().handle));
    GL_CHECK(glClearColor(0.65f, 0.50f, 0.35f, 1.0f));
    GL_CHECK(glClear(GL_COLOR_BUFFER_BIT));
    GL_CHECK(glClearColor(savedClear[0], savedClear[1], savedClear[2], savedClear[3]));
    GL_CHECK(glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)savedFb));

    if (!hd2d_post_dof_resize(&s_postDof, kBenchW, kBenchH))
    {
        benchScene.Free();
        return false;
    }

    hd2d_dof_pass_t passOn;
    memset(&passOn, 0, sizeof(passOn));
    passOn.scene_tex = benchScene.GetTexture();
    passOn.lightmap_tex = _whiteTex;
    passOn.fallback_white_tex = _whiteTex;
    passOn.scene_width = kBenchW;
    passOn.scene_height = kBenchH;
    hd2d_dof_compute_ortho_view(
        0.0f,
        0.0f,
        float(kBenchW),
        float(kBenchH),
        1.0f,
        &passOn.ortho_span_x,
        &passOn.ortho_span_y,
        &passOn.focus_u,
        &passOn.focus_v);
    passOn.params = hd2d_dof_default_params(HD2DPassHost_GetVisualPreset(), 1, 60, 0);
    passOn.params.has_lightmap = 1;

    hd2d_dof_pass_t passOff = passOn;
    passOff.params = hd2d_dof_default_params(HD2DPassHost_GetVisualPreset(), 1, 0, 0);
    passOff.params.has_lightmap = 1;

    const bool outerTimer = Render_GpuTimerEnabled();
    if (outerTimer)
    {
        Render_GpuTimerEndFrame();
    }

    hd2d_dof_result_t resOn = {};
    hd2d_dof_result_t resOff = {};

    // Warm up & time DoF ON (60%) at 1440p.
    hd2d_post_dof_execute(&s_postDof, &passOn, &resOn);
    hd2d_post_dof_execute(&s_postDof, &passOn, &resOn);

    GLuint query = 0;
    GL_CHECK(glGenQueries(1, &query));
    GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, query));
    for (int i = 0; i < kBenchIters; ++i)
    {
        hd2d_post_dof_execute(&s_postDof, &passOn, &resOn);
    }
    GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
    GLuint64 elapsedOnNs = 0;
    GL_CHECK(glGetQueryObjectui64v(query, GL_QUERY_RESULT, &elapsedOnNs));

    // Warm up & time DoF OFF (0% -> blur skipped) at 1440p.
    hd2d_post_dof_execute(&s_postDof, &passOff, &resOff);
    hd2d_post_dof_execute(&s_postDof, &passOff, &resOff);

    GL_CHECK(glBeginQuery(GL_TIME_ELAPSED, query));
    for (int i = 0; i < kBenchIters; ++i)
    {
        hd2d_post_dof_execute(&s_postDof, &passOff, &resOff);
    }
    GL_CHECK(glEndQuery(GL_TIME_ELAPSED));
    GLuint64 elapsedOffNs = 0;
    GL_CHECK(glGetQueryObjectui64v(query, GL_QUERY_RESULT, &elapsedOffNs));
    GL_CHECK(glDeleteQueries(1, &query));

    if (outerTimer)
    {
        Render_GpuTimerBeginFrame();
    }

    benchScene.Free();

    if (outOnGpuMs != nullptr)
    {
        *outOnGpuMs = double(elapsedOnNs) / (double(kBenchIters) * 1000000.0);
    }
    if (outOffGpuMs != nullptr)
    {
        *outOffGpuMs = double(elapsedOffNs) / (double(kBenchIters) * 1000000.0);
    }
    if (outOnBlurPasses != nullptr)
    {
        *outOnBlurPasses = resOn.blur_passes;
    }
    if (outOffBlurPasses != nullptr)
    {
        *outOffBlurPasses = resOff.blur_passes;
    }
    return true;
}

static bool EnsureSceneFboReady(int width, int height)
{
    if (width <= 0 || height <= 0)
    {
        return false;
    }

    if (s_sceneFbo == nullptr)
    {
        s_sceneFbo = new CRenderFrameBuffer();
    }

    if (s_sceneFbo->Ready(width, height) &&
        s_sceneFbo->GetColorFormat() == TextureGPUFormat::TextureGPUFormat_RGBA16F &&
        s_sceneFbo->HasDepthStencil())
    {
        return true;
    }

    if (!s_sceneFbo->Init(width, height, TextureGPUFormat::TextureGPUFormat_RGBA16F, true))
    {
        Error(
            Renderer,
            "HD2DPassHost: failed to allocate GL_RGBA16F + depth24/stencil8 Scene FBO (%dx%d)",
            width,
            height);
        return false;
    }

    return true;
}

static void ApplyWorldViewParamsCallback(void *userData)
{
    const HD2DWorldViewDispatchArgs *args =
        static_cast<const HD2DWorldViewDispatchArgs *>(userData);
    if (args == nullptr || s_sceneFbo == nullptr || !s_sceneFbo->Ready() ||
        g_renderCmdList == nullptr)
    {
        return;
    }

    const HD2DFrameDesc &desc = args->desc;
    const int fboW = int(s_sceneFbo->GetWidth());
    const int fboH = int(s_sceneFbo->GetHeight());
    if (fboW <= 0 || fboH <= 0 || desc.viewportWidth <= 0 || desc.viewportHeight <= 0)
    {
        return;
    }

    // Match RenderState_SetViewParams()'s exact backbuffer world-space ortho box
    // for all (viewportX, viewportY, sceneScale), while aiming glViewport and
    // uViewport at (0, 0, fboW, fboH) inside the Scene FBO.
    const int sceneX = desc.viewportX;
    const int sceneY = desc.viewportY;
    const int sceneW = desc.viewportWidth;
    const int sceneH = desc.viewportHeight;
    const int right = sceneX + sceneW;
    const int neededH = sceneY + sceneH;
    const float scale = (desc.sceneScale != 0.0f) ? desc.sceneScale : 1.0f;

    const float scaledRight = float(right) * scale;
    const float scaledLeft = float(sceneX) * scale - (scaledRight - float(right));
    const float scaledBottom = float(neededH) * scale;
    const float scaledTop = float(sceneY) * scale - (scaledBottom - float(neededH));

    const glm::mat4 projection = glm::ortho(
        scaledLeft,
        scaledRight,
        scaledBottom,
        scaledTop,
        float(args->nearZ),
        float(args->farZ));

    RenderState &st = g_renderCmdList->state;
    st.viewport.left = sceneX;
    st.viewport.right = right;
    st.viewport.bottom = 0;
    st.viewport.top = sceneY;
    st.viewport.nearZ = args->nearZ;
    st.viewport.farZ = args->farZ;
    st.viewport.sceneHeight = sceneH;
    st.viewport.scale = scale;
    st.viewport.proj_flipped_y = false;
    st.pixelScale = desc.usePhysicalRes ? hd2d_pixel_scale_clamp(desc.pixelScale) : 1.0f;
    st.appliedViewportPixelScale = st.pixelScale;
    st.viewportUniform[0] = 0.0f;
    st.viewportUniform[1] = 0.0f;
    memcpy(st.projection, glm::value_ptr(projection), sizeof(st.projection));

    GL_CHECK(glViewport(0, 0, fboW, fboH));
    if (st.pipeline.program == RENDER_SHADERPROGRAM_INVALID || st.pipeline.program == 0 ||
        st.pipeline.program == (shaderprogram_handle_t)_pProg)
    {
        GL_CHECK(glUseProgram(_pProg));
        st.currentProgram = (uint32_t)_pProg;
        GL_CHECK(glUniformMatrix4fv(_uProjectionView, 1, GL_FALSE, st.projection));
        GL_CHECK(glUniform2f(_uViewport, 0.0f, 0.0f));
    }
}

static void ComputeTargetFboSize(const HD2DFrameDesc &desc, int *outW, int *outH)
{
    int w = desc.viewportWidth;
    int h = desc.viewportHeight;
    if (desc.usePhysicalRes && desc.pixelScale > 0.0f)
    {
        w = int(float(w) * desc.pixelScale + 0.5f);
        h = int(float(h) * desc.pixelScale + 0.5f);
    }
    if (w < 1)
    {
        w = 0;
    }
    if (h < 1)
    {
        h = 0;
    }
    *outW = w;
    *outH = h;
}

static void CompositeBlitPassCallback(void *userData)
{
    const CompositeDispatchArgs *args = static_cast<const CompositeDispatchArgs *>(userData);
    if (args == nullptr || !s_postTonemap.initialized || s_sceneFbo == nullptr ||
        !s_sceneFbo->Ready())
    {
        s_sceneLightmapTex = 0;
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return;
    }

    const texture_handle_t sceneTex = s_sceneFbo->GetTexture();
    const bool hasPreTonemap =
        (s_preTonemapTex != 0 && s_preTonemapTex != RENDER_TEXTUREHANDLE_INVALID);
    const uint32_t inputTex = hasPreTonemap ? s_preTonemapTex : uint32_t(sceneTex);
    if (inputTex == 0 || inputTex == RENDER_TEXTUREHANDLE_INVALID)
    {
        s_sceneLightmapTex = 0;
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return;
    }

    const int vpX = args->desc.viewportX;
    const int vpW = args->desc.viewportWidth;
    const int vpH = args->desc.viewportHeight;
    const int vpY = args->desc.windowHeight - (args->desc.viewportY + args->desc.viewportHeight);
    if (vpW <= 0 || vpH <= 0)
    {
        s_sceneLightmapTex = 0;
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return;
    }

    bool isLinearLit = hasPreTonemap && s_preTonemapLinearLit;
    bool hasLightmap =
        (!isLinearLit && s_sceneLightmapTex != 0 &&
         s_sceneLightmapTex != RENDER_TEXTUREHANDLE_INVALID);
    const bool ghostOrDeath = args->desc.ghostTint || args->desc.deathScreen;
    const float ghostAmount =
        args->desc.ghostTint ? 0.90f : (args->desc.deathScreen ? 0.75f : 0.0f);

    uint32_t compositeInputTex = inputTex;

    // MOD-011: Play-Plane Tilt-Shift DoF, Atmospheric Depth Haze & Horizon Fog-of-War.
    // Linearizes + multiplies lightmap once, applies haze/horizon fog, optionally runs
    // half-res separable DoF blur when enabled & intensity > 0, and publishes the linear
    // HDR output to MOD-009 via HD2DPassHost_BindPreTonemapInput(outTex, true).
    if (s_postDof.initialized)
    {
        bool dofEnabled = false;
        int dofIntensity = 0;
#if defined(XUO_ASSISTANT)
        dofEnabled = xuoassist::g_ModernConfig.DoFEnabled;
        dofIntensity = xuoassist::g_ModernConfig.DoFIntensity;
#endif
        hd2d_dof_pass_t dofPass;
        memset(&dofPass, 0, sizeof(dofPass));
        dofPass.scene_tex = compositeInputTex;
        dofPass.lightmap_tex = hasLightmap ? s_sceneLightmapTex : 0u;
        dofPass.fallback_white_tex = _whiteTex;
        dofPass.scene_width = int(s_sceneFbo->GetWidth());
        dofPass.scene_height = int(s_sceneFbo->GetHeight());
        hd2d_dof_compute_ortho_view(
            float(args->desc.viewportX),
            float(args->desc.viewportY),
            float(vpW),
            float(vpH),
            (args->desc.sceneScale != 0.0f) ? args->desc.sceneScale : 1.0f,
            &dofPass.ortho_span_x,
            &dofPass.ortho_span_y,
            &dofPass.focus_u,
            &dofPass.focus_v);
        dofPass.params = hd2d_dof_default_params(
            args->desc.visualPreset,
            dofEnabled ? 1 : 0,
            dofIntensity,
            ghostOrDeath ? 1 : 0);
        // Align horizon edge-fog fade to the active visual view range (18 stock; 24-28 when negotiated).
        const int effectiveViewTiles = g_ConfigManager.GetEffectiveVisualViewRange();
        const float fogEndTiles = static_cast<float>(
            (effectiveViewTiles < MIN_VIEW_RANGE)
                ? MIN_VIEW_RANGE
                : ((effectiveViewTiles > MAX_VISUAL_VIEW_RANGE) ? MAX_VISUAL_VIEW_RANGE
                                                                : effectiveViewTiles));
        dofPass.params.horizon_end_tiles = fogEndTiles;
        dofPass.params.horizon_start_tiles =
            (fogEndTiles > 4.5f) ? (fogEndTiles - 4.5f) : (fogEndTiles * 0.75f);
        dofPass.params.focus_y = dofPass.focus_v;
        dofPass.params.has_lightmap = hasLightmap ? 1 : 0;
        dofPass.params.scene_is_linear = isLinearLit ? 1 : 0;

        hd2d_dof_result_t dofRes = {};
        if (hd2d_post_dof_execute(&s_postDof, &dofPass, &dofRes) && dofRes.output_tex != 0)
        {
            if (dofRes.draw_calls > 0)
            {
                g_frameStats.drawCalls += uint64_t(dofRes.draw_calls);
            }
            HD2DPassHost_BindPreTonemapInput(dofRes.output_tex, true);
            compositeInputTex = HD2DPassHost_GetPreTonemapInputTexture();
            isLinearLit = HD2DPassHost_IsPreTonemapInputLinearLit();
            hasLightmap = false;
        }
    }

    const int sceneW = int(s_sceneFbo->GetWidth());
    const int sceneH = int(s_sceneFbo->GetHeight());
    const float pixelScale = hd2d_pixel_scale_clamp(args->desc.pixelScale);
    int physDst[4] = { vpX, vpY, vpW, vpH };
    hd2d_pixel_scale_rect(vpX, vpY, vpW, vpH, pixelScale, physDst);

    const bool needsUpscale =
        !hd2d_upscale_is_passthrough(sceneW, sceneH, physDst[2], physDst[3]) &&
        s_upscale.initialized && hd2d_upscale_ensure_source(&s_upscale, sceneW, sceneH);

    hd2d_tonemap_pass_t pass;
    memset(&pass, 0, sizeof(pass));
    pass.scene_tex = compositeInputTex;
    pass.lightmap_tex = hasLightmap ? s_sceneLightmapTex : 0u;
    pass.fallback_white_tex = _whiteTex;
    pass.scene_width = sceneW;
    pass.scene_height = sceneH;
    if (needsUpscale)
    {
        pass.target_fbo = s_upscale.src_fbo;
        pass.dst_x = 0;
        pass.dst_y = 0;
        pass.dst_width = sceneW;
        pass.dst_height = sceneH;
    }
    else
    {
        pass.target_fbo = HD2D_POST_TARGET_CURRENT_FBO;
        pass.dst_x = physDst[0];
        pass.dst_y = physDst[1];
        pass.dst_width = physDst[2];
        pass.dst_height = physDst[3];
    }
    pass.params = hd2d_tonemap_default_params(
        args->desc.visualPreset, ghostAmount, hasLightmap ? 1 : 0, ghostOrDeath ? 1 : 0);
    pass.params.scene_is_linear = isLinearLit ? 1 : 0;

    const int draws = hd2d_post_tonemap_execute(&s_postTonemap, &pass);
    if (draws > 0)
    {
        g_frameStats.drawCalls += uint64_t(draws);
    }

    if (needsUpscale)
    {
        hd2d_upscale_pass_t upPass;
        memset(&upPass, 0, sizeof(upPass));
        upPass.src_tex = s_upscale.src_tex;
        upPass.src_width = sceneW;
        upPass.src_height = sceneH;
        upPass.target_fbo = HD2D_UPSCALE_TARGET_CURRENT_FBO;
        upPass.dst_x = physDst[0];
        upPass.dst_y = physDst[1];
        upPass.dst_width = physDst[2];
        upPass.dst_height = physDst[3];
        upPass.filter = HD2DPassHost_GetUpscaleFilter();

        hd2d_upscale_result_t upRes = {};
        if (hd2d_upscale_execute(&s_upscale, &upPass, &upRes) && upRes.draw_calls > 0)
        {
            g_frameStats.drawCalls += uint64_t(upRes.draw_calls);
        }
    }

    // Ensure depth writes are restored cleanly before RenderDraw_CustomPass state sync.
    GL_CHECK(glDepthMask(GL_TRUE));

    // Clear per-frame lightmap and pre-tonemap handles at composite execution time.
    s_sceneLightmapTex = 0;
    s_preTonemapTex = 0;
    s_preTonemapLinearLit = false;

    // Force-restore the exact backbuffer viewport + projection into RenderState so
    // RenderDraw_CustomPass()'s post-pass state sync restores backbuffer coordinates cleanly.
    // Mark currentProgram invalid first so RenderState_FlushState rebinds _pProg.
    RenderState_InvalidateCache();
    if (g_renderCmdList != nullptr)
    {
        if (g_renderCmdList->state.framebuffer.handle == RENDER_FRAMEBUFFER_INVALID ||
            g_renderCmdList->state.framebuffer.handle == 0)
        {
            g_renderCmdList->state.pixelScale = pixelScale;
        }
        g_renderCmdList->state.currentProgram = RENDER_SHADERPROGRAM_INVALID;
        RenderState_SetViewParams(
            &g_renderCmdList->state,
            args->desc.viewportX,
            args->desc.viewportY,
            args->desc.viewportWidth,
            args->desc.viewportHeight,
            args->desc.windowWidth,
            args->desc.windowHeight,
            args->desc.cameraNearZ,
            args->desc.cameraFarZ,
            args->desc.sceneScale,
            false,
            true);
    }
}

static void Pass1bCallbackAdapter(void *userData)
{
    const size_t idx = (size_t)(uintptr_t)userData;
    if (idx < s_pass1bCount && s_pass1bCallbacks[idx] != nullptr)
    {
        GL_CHECK(glDepthMask(GL_FALSE));
        s_pass1bCallbacks[idx]();
    }
}

static void LightPassCallbackAdapter(void *userData)
{
    const size_t idx = (size_t)(uintptr_t)userData;
    if (idx < s_lightCount && s_lightCallbacks[idx] != nullptr)
    {
        s_lightCallbacks[idx]();
    }
}

static bool s_warmupPass1bRan = false;
static void WarmupPass1bProbe()
{
    s_warmupPass1bRan = true;
}

#endif // defined(USE_GL3) || defined(USE_GLES)

} // namespace

// ---------------------------------------------------------------------------
// Locked Cross-Slice ABI Implementations
// ---------------------------------------------------------------------------

void HD2DPassHost_RegisterPass1b(void (*fn)())
{
    if (fn == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < s_pass1bCount; ++i)
    {
        if (s_pass1bCallbacks[i] == fn)
        {
            return;
        }
    }
    if (s_pass1bCount < kMaxPass1bCallbacks)
    {
        s_pass1bCallbacks[s_pass1bCount++] = fn;
    }
}

void HD2DPassHost_UnregisterPass1b(void (*fn)())
{
    if (fn == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < s_pass1bCount; ++i)
    {
        if (s_pass1bCallbacks[i] == fn)
        {
            for (size_t j = i; j + 1 < s_pass1bCount; ++j)
            {
                s_pass1bCallbacks[j] = s_pass1bCallbacks[j + 1];
            }
            s_pass1bCallbacks[--s_pass1bCount] = nullptr;
            return;
        }
    }
}

size_t HD2DPassHost_GetPass1bCount()
{
    return s_pass1bCount;
}

const HD2DShadowCaster *HD2DPassHost_GetShadowCasters(size_t *outCount)
{
    if (outCount != nullptr)
    {
        *outCount = s_shadowCasterCount;
    }
    return s_shadowCasters;
}

const HD2DPass1aSurface *HD2DPassHost_FindPass1aSurface(int16_t x, int16_t y, int8_t refZ)
{
    const TileSurfaceBucket *bucket = FindOrInsertTileBucket(x, y, false);
    if (bucket == nullptr)
    {
        return nullptr;
    }

    int32_t bestIdx = -1;
    int bestDiff = kPass1aMaxZDelta + 1;
    float bestPriorityZ = -1e30f;

    for (int32_t idx = bucket->headIndex; idx >= 0; idx = s_surfaceNext[idx])
    {
        const HD2DPass1aSurface &surf = s_surfaces[idx];
        const int diff = abs(int(refZ) - int(surf.surfaceZ));
        if (diff > kPass1aMaxZDelta)
        {
            continue;
        }
        if (diff < bestDiff ||
            (diff == bestDiff &&
             (surf.maxPass1aPriorityZ > bestPriorityZ ||
              (surf.maxPass1aPriorityZ == bestPriorityZ && bestIdx >= 0 &&
               surf.surfaceZ > s_surfaces[bestIdx].surfaceZ))))
        {
            bestDiff = diff;
            bestPriorityZ = surf.maxPass1aPriorityZ;
            bestIdx = idx;
        }
    }

    return (bestIdx >= 0) ? &s_surfaces[bestIdx] : nullptr;
}

void HD2DPassHost_RegisterLightPass(void (*fn)())
{
    if (fn == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < s_lightCount; ++i)
    {
        if (s_lightCallbacks[i] == fn)
        {
            return;
        }
    }
    if (s_lightCount < kMaxLightCallbacks)
    {
        s_lightCallbacks[s_lightCount++] = fn;
    }
}

void HD2DPassHost_UnregisterLightPass(void (*fn)())
{
    if (fn == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < s_lightCount; ++i)
    {
        if (s_lightCallbacks[i] == fn)
        {
            for (size_t j = i; j + 1 < s_lightCount; ++j)
            {
                s_lightCallbacks[j] = s_lightCallbacks[j + 1];
            }
            s_lightCallbacks[--s_lightCount] = nullptr;
            return;
        }
    }
}

void HD2DPassHost_BindSceneLightmap(uint32_t texId)
{
    s_sceneLightmapTex = texId;
}

// ---------------------------------------------------------------------------
// Per-Frame Pre-Pass & Pass 1a Recording + Depth Math
// ---------------------------------------------------------------------------

void HD2DPassHost_ClearFrameData()
{
    HD2DWater_ClearFrameData();
    s_shadowCasterCount = 0;
    s_surfaceCount = 0;
    s_sceneLightmapTex = 0;
    s_preTonemapTex = 0;
    s_preTonemapLinearLit = false;
    ++s_frameGeneration;
    if (s_frameGeneration == 0u)
    {
        memset(s_tileBuckets, 0, sizeof(s_tileBuckets));
        s_frameGeneration = 1u;
    }
}

void HD2DPassHost_AddShadowCaster(const HD2DShadowCaster &caster)
{
    if (s_shadowCasterCount < kMaxShadowCasters)
    {
        s_shadowCasters[s_shadowCasterCount++] = caster;
    }
}

void HD2DPassHost_RecordPass1aSurface(
    int16_t tileX,
    int16_t tileY,
    int8_t surfaceZ,
    float priorityZ,
    const float screenCornerY[4])
{
    TileSurfaceBucket *bucket = FindOrInsertTileBucket(tileX, tileY, true);
    if (bucket == nullptr)
    {
        return;
    }

    for (int32_t idx = bucket->headIndex; idx >= 0; idx = s_surfaceNext[idx])
    {
        HD2DPass1aSurface &existing = s_surfaces[idx];
        if (existing.surfaceZ == surfaceZ)
        {
            if (priorityZ >= existing.maxPass1aPriorityZ)
            {
                existing.maxPass1aPriorityZ = priorityZ;
                if (screenCornerY != nullptr)
                {
                    memcpy(existing.screenCornerY, screenCornerY, sizeof(existing.screenCornerY));
                }
            }
            return;
        }
    }

    if (s_surfaceCount >= kMaxPass1aSurfaces)
    {
        return;
    }

    const int32_t newIdx = int32_t(s_surfaceCount++);
    HD2DPass1aSurface &entry = s_surfaces[newIdx];
    entry.tileX = tileX;
    entry.tileY = tileY;
    entry.surfaceZ = surfaceZ;
    entry.maxPass1aPriorityZ = priorityZ;
    if (screenCornerY != nullptr)
    {
        memcpy(entry.screenCornerY, screenCornerY, sizeof(entry.screenCornerY));
    }
    else
    {
        memset(entry.screenCornerY, 0, sizeof(entry.screenCornerY));
    }

    s_surfaceNext[newIdx] = bucket->headIndex;
    bucket->headIndex = newIdx;
}

float HD2DPassHost_ComputePass1bDepth(
    int16_t tileX, int16_t tileY, float worldDepthRef, float maxPass1aPriorityZ)
{
    return (float(int(tileX) + int(tileY)) - worldDepthRef) +
           (127.0f + maxPass1aPriorityZ) * 0.01f + 0.002f;
}

// ---------------------------------------------------------------------------
// Active Preset & Pass Host Lifecycle
// ---------------------------------------------------------------------------

int HD2DPassHost_GetVisualPreset()
{
#if (defined(USE_GL3) || defined(USE_GLES)) && defined(XUO_ASSISTANT)
    return xuoassist::g_ModernConfig.VisualPreset;
#else
    return 0;
#endif
}

bool HD2DPassHost_IsActive()
{
#if defined(USE_GL3) || defined(USE_GLES)
    return HD2DPassHost_GetVisualPreset() != 0;
#else
    return false;
#endif
}

int HD2DPassHost_GetUpscaleFilter()
{
#if (defined(USE_GL3) || defined(USE_GLES)) && defined(XUO_ASSISTANT)
    return hd2d_upscale_sanitize_filter(xuoassist::g_ModernConfig.UpscaleFilter);
#else
    return HD2D_UPSCALE_SHARP_BILINEAR;
#endif
}

uint32_t HD2DPassHost_GetSceneColorTexture()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_sceneFbo != nullptr && s_sceneFbo->Ready())
    {
        return s_sceneFbo->GetTexture();
    }
#endif
    return 0;
}

uint32_t HD2DPassHost_GetSceneLightmapTexture()
{
    return s_sceneLightmapTex;
}

int HD2DPassHost_GetSceneWidth()
{
#if defined(USE_GL3) || defined(USE_GLES)
    return (s_sceneFbo != nullptr && s_sceneFbo->Ready()) ? int(s_sceneFbo->GetWidth()) : 0;
#else
    return 0;
#endif
}

int HD2DPassHost_GetSceneHeight()
{
#if defined(USE_GL3) || defined(USE_GLES)
    return (s_sceneFbo != nullptr && s_sceneFbo->Ready()) ? int(s_sceneFbo->GetHeight()) : 0;
#else
    return 0;
#endif
}

const HD2DFrameDesc &HD2DPassHost_GetCurrentFrameDesc()
{
    return s_currentFrameDesc;
}

void HD2DPassHost_BindPreTonemapInput(uint32_t texId, bool isLinearLit)
{
    s_preTonemapTex = texId;
    s_preTonemapLinearLit = (texId != 0) && isLinearLit;
}

uint32_t HD2DPassHost_GetPreTonemapInputTexture()
{
    return s_preTonemapTex;
}

bool HD2DPassHost_IsPreTonemapInputLinearLit()
{
    return s_preTonemapLinearLit;
}

bool HD2DPassHost_BeginFrame(const HD2DFrameDesc &desc)
{
    s_currentFrameDesc = desc;
#if defined(USE_GL3) || defined(USE_GLES)
    if (desc.visualPreset == 0 || g_renderCmdList == nullptr)
    {
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return false;
    }

    int targetW = 0;
    int targetH = 0;
    ComputeTargetFboSize(desc, &targetW, &targetH);
    if (targetW <= 0 || targetH <= 0)
    {
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return false;
    }

    if (!EnsureSceneFboReady(targetW, targetH))
    {
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return false;
    }

#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        if (!HD2DGpuPipelines_Init() ||
            !HD2DGpuPipelines_EnsureTargets(uint32_t(targetW), uint32_t(targetH)))
        {
            s_preTonemapTex = 0;
            s_preTonemapLinearLit = false;
            return false;
        }
        PopulateGpuSceneContext(desc, &s_gpuSceneCtx);
        s_warmedUp = true;
        return true;
    }
#endif

    if (!EnsurePostTonemapReady(targetW, targetH))
    {
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return false;
    }

    // Initialize/resize MOD-011 DoF/haze/horizon fog (non-fatal fallback if unavailable).
    EnsurePostDofReady(targetW, targetH);

    // Initialize MOD-013 GPU-batched particle renderer (non-fatal fallback if unavailable).
    EnsureParticlesReady();

    // Initialize MOD-014 crisp pixel-art upscaler (non-fatal fallback if unavailable).
    EnsureUpscaleReady();

    s_warmedUp = true;
    return true;
#else
    return false;
#endif
}

bool HD2DPassHost_BeginWorldPass(const HD2DFrameDesc &desc)
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_sceneFbo == nullptr || !s_sceneFbo->Ready() || g_renderCmdList == nullptr)
    {
        return false;
    }

    if (!s_sceneFbo->Use())
    {
        return false;
    }

    s_currentFrameDesc = desc;
    HD2DPassHost_RestoreWorldViewParams(desc.cameraNearZ, desc.cameraFarZ);

    RenderAdd_SetClearColor(g_renderCmdList, SetClearColorCmd{ g_ColorBlack });
    RenderAdd_ClearRT(g_renderCmdList, ClearRTCmd{ ClearRT::ClearRT_All });

    s_worldPassActive = true;
    return true;
#else
    (void)desc;
    return false;
#endif
}

void HD2DPassHost_RestoreWorldViewParams(int nearZ, int farZ)
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_sceneFbo == nullptr || !s_sceneFbo->Ready() || g_renderCmdList == nullptr)
    {
        return;
    }

    s_worldViewArgs.desc = s_currentFrameDesc;
    s_worldViewArgs.nearZ = nearZ;
    s_worldViewArgs.farZ = farZ;

    CustomPassCmd viewCmd;
    viewCmd.callback = &ApplyWorldViewParamsCallback;
    viewCmd.userData = &s_worldViewArgs;
    viewCmd.label = "HD2D_SetWorldViewParams";
    viewCmd.invalidateState = false;
    RenderAdd_CustomPass(g_renderCmdList, viewCmd);
#else
    (void)nearZ;
    (void)farZ;
#endif
}

void HD2DPassHost_RunPass1b()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (g_renderCmdList == nullptr)
    {
        return;
    }

#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        PopulateGpuSceneContext(s_currentFrameDesc, &s_gpuSceneCtx);

        RenderAdd_SetDepth(g_renderCmdList, DepthStateCmd{ DepthFunc::DepthFunc_LessOrEqual });
        RenderAdd_SetDepthMask(g_renderCmdList, DepthMaskCmd{ false });

        CustomPassCmd gpuPass1b;
        gpuPass1b.callback = nullptr;
        gpuPass1b.userData = &s_gpuSceneCtx;
        gpuPass1b.label = "HD2D_Pass1b_GPU";
        gpuPass1b.invalidateState = true;
        RenderAdd_CustomPass(g_renderCmdList, gpuPass1b);

        RenderAdd_SetDepthMask(g_renderCmdList, DepthMaskCmd{ true });
        RenderAdd_DisableStencil(g_renderCmdList);
        RenderAdd_DisableBlend(g_renderCmdList);
        RenderAdd_SetDepth(g_renderCmdList, DepthStateCmd{ DepthFunc::DepthFunc_LessOrEqual });
        return;
    }
#endif

    if (s_pass1bCount == 0)
    {
        return;
    }

    RenderAdd_SetDepth(g_renderCmdList, DepthStateCmd{ DepthFunc::DepthFunc_LessOrEqual });
    RenderAdd_SetDepthMask(g_renderCmdList, DepthMaskCmd{ false });

    const size_t count = s_pass1bCount;
    for (size_t i = 0; i < count; ++i)
    {
        if (s_pass1bCallbacks[i] == nullptr)
        {
            continue;
        }
        CustomPassCmd passCmd;
        passCmd.callback = &Pass1bCallbackAdapter;
        passCmd.userData = (void *)(uintptr_t)i;
        passCmd.label = "HD2D_Pass1b";
        passCmd.invalidateState = true;
        RenderAdd_CustomPass(g_renderCmdList, passCmd);
    }

    RenderAdd_SetDepthMask(g_renderCmdList, DepthMaskCmd{ true });
    RenderAdd_DisableStencil(g_renderCmdList);
    RenderAdd_DisableBlend(g_renderCmdList);
    RenderAdd_SetDepth(g_renderCmdList, DepthStateCmd{ DepthFunc::DepthFunc_LessOrEqual });
#endif
}

bool HD2DPassHost_RunLightPass()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (g_renderCmdList == nullptr)
    {
        return false;
    }

#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        PopulateGpuSceneContext(s_currentFrameDesc, &s_gpuSceneCtx);
        CustomPassCmd gpuLight;
        gpuLight.callback = nullptr;
        gpuLight.userData = &s_gpuSceneCtx;
        gpuLight.label = "HD2D_LightPass_GPU";
        gpuLight.invalidateState = true;
        RenderAdd_CustomPass(g_renderCmdList, gpuLight);
        return true;
    }
#endif

    if (s_lightCount == 0)
    {
        return false;
    }

    const size_t count = s_lightCount;
    for (size_t i = 0; i < count; ++i)
    {
        if (s_lightCallbacks[i] == nullptr)
        {
            continue;
        }
        CustomPassCmd passCmd;
        passCmd.callback = &LightPassCallbackAdapter;
        passCmd.userData = (void *)(uintptr_t)i;
        passCmd.label = "HD2D_LightPass";
        passCmd.invalidateState = true;
        RenderAdd_CustomPass(g_renderCmdList, passCmd);
    }
    return true;
#else
    return false;
#endif
}

void HD2DPassHost_EndWorldAndComposite(const HD2DFrameDesc &desc)
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (!s_worldPassActive || s_sceneFbo == nullptr || g_renderCmdList == nullptr)
    {
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return;
    }

#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        PopulateGpuSceneContext(desc, &s_gpuSceneCtx);
        if (!desc.ghostTint && !desc.deathScreen && hd2d_particles_global_pool()->count > 0u)
        {
            CustomPassCmd gpuParticles;
            gpuParticles.callback = nullptr;
            gpuParticles.userData = &s_gpuSceneCtx;
            gpuParticles.label = "HD2D_Particles_GPU";
            gpuParticles.invalidateState = true;
            RenderAdd_CustomPass(g_renderCmdList, gpuParticles);
        }

        const uint32_t sceneFbHandle = s_sceneFbo->GetFrameBuffer().handle;
        s_sceneFbo->Release(false);
        s_worldPassActive = false;

        const SetViewParamsCmd restoreView{ desc.viewportX,
                                            desc.viewportY,
                                            desc.viewportWidth,
                                            desc.viewportHeight,
                                            desc.windowWidth,
                                            desc.windowHeight,
                                            desc.cameraNearZ,
                                            desc.cameraFarZ,
                                            desc.sceneScale,
                                            false };
        RenderAdd_SetViewParams(g_renderCmdList, restoreView);

        s_gpuCompositeArgs.sceneCtx = &s_gpuSceneCtx;
        s_gpuCompositeArgs.sceneFbHandle = sceneFbHandle;

        CustomPassCmd gpuComposite;
        gpuComposite.callback = nullptr;
        gpuComposite.userData = &s_gpuCompositeArgs;
        gpuComposite.label = "HD2D_Composite_GPU";
        gpuComposite.invalidateState = true;
        RenderAdd_CustomPass(g_renderCmdList, gpuComposite);

        s_sceneLightmapTex = 0;
        s_preTonemapTex = 0;
        s_preTonemapLinearLit = false;
        return;
    }
#endif

    if (!desc.ghostTint && !desc.deathScreen && s_particlesGpu.initialized &&
        hd2d_particles_global_pool()->count > 0u)
    {
        s_particlesArgs = CompositeDispatchArgs{};
        s_particlesArgs.desc = desc;

        CustomPassCmd particlesCmd;
        particlesCmd.callback = &ParticlesPassCallback;
        particlesCmd.userData = &s_particlesArgs;
        particlesCmd.label = "HD2D_Particles";
        particlesCmd.invalidateState = true;
        RenderAdd_CustomPass(g_renderCmdList, particlesCmd);
    }

    s_sceneFbo->Release(false);
    s_worldPassActive = false;

    const SetViewParamsCmd restoreView{ desc.viewportX,
                                        desc.viewportY,
                                        desc.viewportWidth,
                                        desc.viewportHeight,
                                        desc.windowWidth,
                                        desc.windowHeight,
                                        desc.cameraNearZ,
                                        desc.cameraFarZ,
                                        desc.sceneScale,
                                        false };
    RenderAdd_SetViewParams(g_renderCmdList, restoreView);

    s_compositeArgs = CompositeDispatchArgs{};
    s_compositeArgs.desc = desc;

    CustomPassCmd compositeCmd;
    compositeCmd.callback = &CompositeBlitPassCallback;
    compositeCmd.userData = &s_compositeArgs;
    compositeCmd.label = desc.ghostTint ? "HD2D_CompositeGhost" : "HD2D_CompositeBlit";
    compositeCmd.invalidateState = true;
    RenderAdd_CustomPass(g_renderCmdList, compositeCmd);
#else
    (void)desc;
#endif
}

void HD2DPassHost_WarmUpIfNeeded()
{
#if defined(USE_GL3) || defined(USE_GLES)
    if (s_warmedUp || s_warmingUp || !HD2DPassHost_IsActive() || g_renderCmdList == nullptr)
    {
        return;
    }
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        s_warmingUp = true;
        HD2DGpuPipelines_WarmUpIfNeeded();
        s_warmedUp = true;
        s_warmingUp = false;
        return;
    }
#endif
    if (SDL_GL_GetCurrentContext() == nullptr)
    {
        return;
    }

    s_warmingUp = true;
    const RenderFrameStats savedStats = g_frameStats;

    const bool fboInitOk = EnsureSceneFboReady(32, 32);
    const bool fboResizeOk = fboInitOk && EnsureSceneFboReady(64, 64);
    const bool postInitOk = EnsurePostTonemapReady(32, 32);
    const bool postResizeOk = postInitOk && EnsurePostTonemapReady(64, 64);
    const bool dofInitOk = EnsurePostDofReady(32, 32);
    const bool dofResizeOk = dofInitOk && EnsurePostDofReady(64, 64);
    const bool particlesInitOk = EnsureParticlesReady();
    const bool upscaleInitOk = EnsureUpscaleReady();
    const bool shaderOk = postResizeOk;

    // Exercise Pass 1a surface lookup & Pass 1b depth formula.
    HD2DPassHost_ClearFrameData();
    const float corners[4] = { 100.0f, 122.0f, 122.0f, 144.0f };
    HD2DPassHost_RecordPass1aSurface(100, 200, 0, 0.0f, corners);
    HD2DPassHost_RecordPass1aSurface(100, 200, 0, 2.0f, corners);
    const HD2DPass1aSurface *surf = HD2DPassHost_FindPass1aSurface(100, 200, 4);
    const float pass1bDepth =
        surf != nullptr ? HD2DPassHost_ComputePass1bDepth(100, 200, 300.0f, surf->maxPass1aPriorityZ)
                        : 0.0f;
    const bool surfaceOk =
        (surf != nullptr && surf->surfaceZ == 0 && surf->maxPass1aPriorityZ == 2.0f &&
         pass1bDepth > 1.291f && pass1bDepth < 1.293f);

    // Exercise Pass 1b + Karis/tent bloom + ACES composite across Diorama, Gothic_Chiaroscuro,
    // lightmap-bound, and ghost-tint paths into a scratch target so Apple GL-over-Metal PSOs
    // are pre-warmed without disturbing the window backbuffer.
    bool pass1bOk = false;
    bool compositeOk = false;
    bool gothicOk = false;
    bool ghostOk = false;
    double bench1440pGpuMs = -1.0;
    int bench1440pMips = 0;
    double benchDofOnGpuMs = -1.0;
    double benchDofOffGpuMs = -1.0;
    int benchDofOnBlurPasses = -1;
    int benchDofOffBlurPasses = -1;
    bool benchParticlesRan = false;
    int benchParticlesDraws = 0;
    double benchParticlesGpuMs = -1.0;
    bool upscalePassthroughOk = false;
    bool benchRetinaRan = false;
    RetinaBenchMetrics benchRetina1440p;
    RetinaBenchMetrics benchRetina4k;

    if (shaderOk && fboResizeOk)
    {
        CRenderFrameBuffer scratchTarget;
        if (scratchTarget.Init(64, 64, TextureGPUFormat::TextureGPUFormat_RGBA8, false) &&
            scratchTarget.Use())
        {
            HD2DFrameDesc warmDesc;
            warmDesc.viewportX = 0;
            warmDesc.viewportY = 0;
            warmDesc.viewportWidth = 64;
            warmDesc.viewportHeight = 64;
            warmDesc.windowWidth = 64;
            warmDesc.windowHeight = 64;
            warmDesc.sceneScale = 1.0f;
            warmDesc.visualPreset = HD2D_VISUAL_PRESET_DIORAMA;

            s_warmupPass1bRan = false;
            HD2DWater_Init();
            HD2DTelegraphs_Init();
            HD2DPassHost_RegisterPass1b(&WarmupPass1bProbe);
            if (HD2DPassHost_BeginWorldPass(warmDesc))
            {
                HD2DPassHost_RunPass1b();
                pass1bOk = s_warmupPass1bRan;
                RenderAdd_DisableDepth(g_renderCmdList);
                HD2DPassHost_BindSceneLightmap(_whiteTex);
                HD2DPassHost_EndWorldAndComposite(warmDesc);
                compositeOk = true;
            }
            HD2DPassHost_UnregisterPass1b(&WarmupPass1bProbe);

            // Warm up Gothic_Chiaroscuro (VisualPreset=2) grading path.
            warmDesc.visualPreset = HD2D_VISUAL_PRESET_GOTHIC_CHIAROSCURO;
            if (HD2DPassHost_BeginWorldPass(warmDesc))
            {
                RenderAdd_DisableDepth(g_renderCmdList);
                HD2DPassHost_EndWorldAndComposite(warmDesc);
                gothicOk = true;
            }

            // Warm up the ghost-tint (bloom-bypassed) path.
            warmDesc.visualPreset = HD2DPassHost_GetVisualPreset();
            warmDesc.ghostTint = true;
            if (HD2DPassHost_BeginWorldPass(warmDesc))
            {
                RenderAdd_DisableDepth(g_renderCmdList);
                HD2DPassHost_EndWorldAndComposite(warmDesc);
                ghostOk = true;
            }

            scratchTarget.Release(false);
        }
        scratchTarget.Free();

        // Pre-warm MOD-011 blur & combine PSOs at 64x64 even when DoF is disabled or XUO_GPU_TIMER=0.
        if (s_postDof.initialized && s_sceneFbo != nullptr && s_sceneFbo->Ready())
        {
            hd2d_dof_pass_t warmDof;
            memset(&warmDof, 0, sizeof(warmDof));
            warmDof.scene_tex = s_sceneFbo->GetTexture();
            warmDof.lightmap_tex = _whiteTex;
            warmDof.fallback_white_tex = _whiteTex;
            warmDof.scene_width = int(s_sceneFbo->GetWidth());
            warmDof.scene_height = int(s_sceneFbo->GetHeight());
            hd2d_dof_compute_ortho_view(
                0.0f,
                0.0f,
                64.0f,
                64.0f,
                1.0f,
                &warmDof.ortho_span_x,
                &warmDof.ortho_span_y,
                &warmDof.focus_u,
                &warmDof.focus_v);
            warmDof.params = hd2d_dof_default_params(HD2D_VISUAL_PRESET_DIORAMA, 1, 60, 0);
            warmDof.params.has_lightmap = 1;
            hd2d_post_dof_execute(&s_postDof, &warmDof, nullptr);
        }

        // Optional synthetic 2560x1440 bloom+ACES GPU timing when XUO_GPU_TIMER=1.
        if (RunSynthetic1440pTonemapBench(&bench1440pGpuMs, &bench1440pMips))
        {
            // Shrink bloom pyramid back to 64x64 immediately so no 1440p VRAM is retained.
            EnsurePostTonemapReady(64, 64);
        }

        // Optional synthetic 2560x1440 MOD-011 DoF+Haze+HorizonFog GPU timing when XUO_GPU_TIMER=1.
        if (RunSynthetic1440pDofBench(
                &benchDofOnGpuMs,
                &benchDofOffGpuMs,
                &benchDofOnBlurPasses,
                &benchDofOffBlurPasses))
        {
            // Shrink DoF targets back to 64x64 immediately so no 1440p VRAM is retained.
            EnsurePostDofReady(64, 64);
        }

        // Optional 1,000-particle MOD-013 GPU benchmark when XUO_DEBUG_SCREEN or XUO_GPU_TIMER is set.
        if (particlesInitOk)
        {
            benchParticlesRan =
                RunSynthetic1000ParticleBench(&benchParticlesDraws, &benchParticlesGpuMs);
        }

        // Pre-warm all 3 MOD-014 upscale PSOs (64x64 -> 128x128) and verify 1:1 auto-bypass
        // even when XUO_GPU_TIMER=0 so first Retina frame never stalls on Metal PSO compilation.
        if (upscaleInitOk && hd2d_upscale_ensure_source(&s_upscale, 64, 64))
        {
            CRenderFrameBuffer warmUpTarget;
            if (warmUpTarget.Init(128, 128, TextureGPUFormat::TextureGPUFormat_RGBA8, false))
            {
                hd2d_upscale_pass_t upPass;
                memset(&upPass, 0, sizeof(upPass));
                upPass.src_tex = s_upscale.src_tex;
                upPass.src_width = 64;
                upPass.src_height = 64;
                upPass.target_fbo = warmUpTarget.GetFrameBuffer().handle;
                upPass.dst_x = 0;
                upPass.dst_y = 0;
                upPass.dst_width = 128;
                upPass.dst_height = 128;
                for (int f = 0; f < HD2D_UPSCALE_FILTER_COUNT; ++f)
                {
                    upPass.filter = f;
                    hd2d_upscale_execute(&s_upscale, &upPass, nullptr);
                }

                // Verify 1:1 auto-bypass selects passthrough even when MMpx is requested.
                upPass.dst_width = 64;
                upPass.dst_height = 64;
                upPass.filter = HD2D_UPSCALE_MMPX;
                hd2d_upscale_result_t bypassRes = {};
                if (hd2d_upscale_execute(&s_upscale, &upPass, &bypassRes))
                {
                    upscalePassthroughOk =
                        (bypassRes.passthrough == 1 &&
                         bypassRes.filter_used == HD2D_UPSCALE_NEAREST);
                }
                warmUpTarget.Free();
            }
            hd2d_upscale_release_source(&s_upscale);
        }

        // Phase 1 Milestone Telemetry (strictly XUO_GPU_TIMER-gated & freed immediately):
        // Measure full Phase 1 post+upscale pipeline at 1440p and 4K Retina for ADR-001b.
        if (upscaleInitOk)
        {
            benchRetinaRan =
                RunSyntheticRetinaUpscaleBench(&benchRetina1440p, &benchRetina4k);
        }

        // Pre-warm MOD-024 Pass 1b ground telegraph shader and verify 4-shape batching + depth occlusion.
        HD2DTelegraphs_WarmUpOnce();

        // Restore clean 2D baseline render state so warm-up never leaks depth,
        // stencil, blend, clear-color, or color state onto subsequent 2D UI.
        RenderAdd_DisableDepth(g_renderCmdList);
        RenderAdd_SetDepthMask(g_renderCmdList, DepthMaskCmd{ true });
        RenderAdd_DisableStencil(g_renderCmdList);
        RenderAdd_DisableBlend(g_renderCmdList);
        RenderAdd_SetClearColor(g_renderCmdList, SetClearColorCmd{ g_ColorBlack });
        RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });
        RenderAdd_FlushState(g_renderCmdList);
    }

    HD2DPassHost_ClearFrameData();
    g_frameStats = savedStats;
    s_warmedUp = true;
    s_warmingUp = false;

    const bool depthRestoredOk = !g_renderCmdList->state.depth.enabled;
    const GLenum err = glGetError();
    Info(
        Renderer,
        "MOD-007/009 HD2DPassHost warm-up: preset=%d fbo=%dx%d bloomMips=%d shader=%d resize=%d "
        "pass1b=%d composite=%d gothic=%d ghostTint=%d surfaceLookup=%d depthRestored=%d "
        "bench1440pMips=%d bench1440pGpuMs=%.3f glErr=0x%04x",
        HD2DPassHost_GetVisualPreset(),
        HD2DPassHost_GetSceneWidth(),
        HD2DPassHost_GetSceneHeight(),
        s_postTonemap.mip_count,
        shaderOk ? 1 : 0,
        (fboResizeOk && postResizeOk) ? 1 : 0,
        pass1bOk ? 1 : 0,
        compositeOk ? 1 : 0,
        gothicOk ? 1 : 0,
        ghostOk ? 1 : 0,
        surfaceOk ? 1 : 0,
        depthRestoredOk ? 1 : 0,
        bench1440pMips,
        bench1440pGpuMs,
        (unsigned int)err);
    Info(
        Renderer,
        "MOD-011 HD2DPassHost DoF/Haze warm-up: init=%d resize=%d dofOn1440pGpuMs=%.3f "
        "dofOnBlurPasses=%d dofOff1440pGpuMs=%.3f dofOffBlurPasses=%d glErr=0x%04x",
        dofInitOk ? 1 : 0,
        dofResizeOk ? 1 : 0,
        benchDofOnGpuMs,
        benchDofOnBlurPasses,
        benchDofOffGpuMs,
        benchDofOffBlurPasses,
        (unsigned int)err);
    if (benchParticlesRan)
    {
        Info(
            Renderer,
            "MOD-013 HD2DParticles warm-up: count=1000 draws=%d (<=2) gpuMs=%.3f (<=0.4) glErr=0x%04x",
            benchParticlesDraws,
            benchParticlesGpuMs,
            (unsigned int)err);
    }
    {
        const int activeFilter = HD2DPassHost_GetUpscaleFilter();
        const float activeScale = Render_GetDefaultPixelScale();
        const double active1440p =
            benchRetinaRan ? benchRetina1440p.pipelineMs[activeFilter] : -1.0;
        const double active4k = benchRetinaRan ? benchRetina4k.pipelineMs[activeFilter] : -1.0;
        Info(
            Renderer,
            "MOD-014 HD2DUpscale warm-up: filter=%s scale=%.2f 1440pGpuMs=%.3f 4kGpuMs=%.3f "
            "nearest(1440p=%.3f 4k=%.3f) sharpBilinear(1440p=%.3f 4k=%.3f) "
            "mmpx(1440p=%.3f 4k=%.3f) passOnly(nearest=%.3f/%.3f sb=%.3f/%.3f mmpx=%.3f/%.3f) "
            "init=%d passthrough=%d glErr=0x%04x",
            hd2d_upscale_filter_name(activeFilter),
            activeScale,
            active1440p,
            active4k,
            benchRetina1440p.pipelineMs[HD2D_UPSCALE_NEAREST],
            benchRetina4k.pipelineMs[HD2D_UPSCALE_NEAREST],
            benchRetina1440p.pipelineMs[HD2D_UPSCALE_SHARP_BILINEAR],
            benchRetina4k.pipelineMs[HD2D_UPSCALE_SHARP_BILINEAR],
            benchRetina1440p.pipelineMs[HD2D_UPSCALE_MMPX],
            benchRetina4k.pipelineMs[HD2D_UPSCALE_MMPX],
            benchRetina1440p.passOnlyMs[HD2D_UPSCALE_NEAREST],
            benchRetina4k.passOnlyMs[HD2D_UPSCALE_NEAREST],
            benchRetina1440p.passOnlyMs[HD2D_UPSCALE_SHARP_BILINEAR],
            benchRetina4k.passOnlyMs[HD2D_UPSCALE_SHARP_BILINEAR],
            benchRetina1440p.passOnlyMs[HD2D_UPSCALE_MMPX],
            benchRetina4k.passOnlyMs[HD2D_UPSCALE_MMPX],
            upscaleInitOk ? 1 : 0,
            upscalePassthroughOk ? 1 : 0,
            (unsigned int)err);
    }
#endif
}

void HD2DPassHost_Shutdown()
{
    HD2DTelegraphs_Shutdown();
    HD2DWater_Shutdown();
    HD2DPassHost_ClearFrameData();
    s_pass1bCount = 0;
    s_lightCount = 0;
    memset(s_pass1bCallbacks, 0, sizeof(s_pass1bCallbacks));
    memset(s_lightCallbacks, 0, sizeof(s_lightCallbacks));
    s_currentFrameDesc = HD2DFrameDesc{};
#if defined(USE_GL3) || defined(USE_GLES)
#if defined(XUO_SDL_GPU)
    if (Render_IsGPUBackend())
    {
        hd2d_particles_pool_clear(hd2d_particles_global_pool());
        if (s_sceneFbo != nullptr)
        {
            s_sceneFbo->Free();
            delete s_sceneFbo;
            s_sceneFbo = nullptr;
        }
        HD2DGpuPipelines_Shutdown();
        s_worldPassActive = false;
        s_warmedUp = false;
        s_warmingUp = false;
        return;
    }
#endif
    hd2d_upscale_destroy(&s_upscale);
    hd2d_particles_gpu_destroy(&s_particlesGpu);
    hd2d_particles_pool_clear(hd2d_particles_global_pool());
    hd2d_post_dof_destroy(&s_postDof);
    hd2d_post_tonemap_destroy(&s_postTonemap);
    if (s_sceneFbo != nullptr)
    {
        s_sceneFbo->Free();
        delete s_sceneFbo;
        s_sceneFbo = nullptr;
    }
    s_worldPassActive = false;
    s_warmedUp = false;
    s_warmingUp = false;
#endif
}
