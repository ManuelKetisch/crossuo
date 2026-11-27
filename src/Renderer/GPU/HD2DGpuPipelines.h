// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <SDL3/SDL_gpu.h>
#include "../HD2DPassHost.h"
#include "../HD2DShadows.h"
#include "../RenderTypes.h"
#include "DioramaGBuffer.h"
#include "DioramaWorldPass.h"
#include "MotionVectorPass.h"
#include "ShadowMapPass.h"
#include "FroxelVolumetricFog.h"
#include "DeferredPbrLighting.h"
#include "GpuParticleCompute.h"
#include "IUpscaler.h"

// ---------------------------------------------------------------------------
// MOD-030: Native SDL_GPU / Metal HD-2D Rendering Pipelines (ADR-001b §3.4)
//
// Metal Resource-Slot Contract (matches external/gfx/shaders/metal/*.metal):
//   Vertex stage:
//     [[buffer(0)]]     : Vertex uniform block (SDL_PushGPUVertexUniformData slot 0)
//     [[stage_in]]      : Vertex attributes (VB slot 0)
//   Fragment stage:
//     [[buffer(0)]]     : Fragment uniform block (SDL_PushGPUFragmentUniformData slot 0)
//     [[texture(0..3)]] : Sampled textures
//     [[sampler(0..3)]] : Matching samplers
// ---------------------------------------------------------------------------

struct HD2DGpuSceneContext
{
    HD2DFrameDesc frameDesc;
    uint8_t serverHour = 12;
    uint8_t serverMinute = 0;
    uint8_t lightLevel = 0;
    uint8_t personalLightLevel = 0;
    uint8_t mapIndex = 0;
    bool darkNights = false;
    uint32_t ticksMs = 0;
    int playerX = 0;
    int playerY = 0;
    int windowDrawOffsetX = 0;
    int windowDrawOffsetY = 0;
    bool dofEnabled = false;
    int dofIntensity = 0;
    int effectiveVisualViewRange = 18; // MOD-028 dynamic horizon fog-of-war range
    int upscaleFilter = 1;             // HD2D_UPSCALE_SHARP_BILINEAR
    bool reflectionsEnabled = true;
    HD2DStaticCasterFilterFn staticCasterFilter = nullptr;
};

// ---------------------------------------------------------------------------
// Phase 6 Tier B Extension Seams (MOD-039..MOD-043)
// ---------------------------------------------------------------------------
struct HD2DTierBFrameContext
{
    SDL_GPUDevice *device = nullptr;
    SDL_GPUCommandBuffer *cmdBuf = nullptr;
    SDL_GPUTexture *sceneColor = nullptr;
    SDL_GPUTexture *sceneDepthStencil = nullptr;
    SDL_GPUTexture *lightmap = nullptr;
    uint32_t sceneWidth = 0;
    uint32_t sceneHeight = 0;
    const HD2DFrameDesc *frameDesc = nullptr;
    DioramaGBuffer *gbuffer = nullptr;
    MotionVectorPass *motionPass = nullptr;
    DioramaWorldPass *worldPass = nullptr;
    ShadowMapPass *shadowPass = nullptr;
    FroxelVolumetricFog *froxelFog = nullptr;
    DeferredPbrLighting *deferredPbr = nullptr;
    GpuParticleCompute *particleCompute = nullptr;
    IUpscaler *upscaler = nullptr;
    SDL_GPUTexture *litDioramaColor = nullptr;
    int rendererTier = 0;
    int upscalerMode = 1;
    uint32_t historyResetFlags = 0;
};

using HD2DTierBPreWorldHookFn = void (*)(const HD2DTierBFrameContext &ctx, void *userData);
using HD2DTierBWorldPassHookFn = void (*)(const HD2DTierBFrameContext &ctx, void *userData);
using HD2DTierBShadowPassHookFn = void (*)(const HD2DTierBFrameContext &ctx, void *userData);
using HD2DTierBFroxelFogHookFn = void (*)(const HD2DTierBFrameContext &ctx, void *userData);
using HD2DTierBParticleComputeHookFn = void (*)(const HD2DTierBFrameContext &ctx, void *userData);
using HD2DTierBUpscalerHookFn = bool (*)(
    const HD2DTierBFrameContext &ctx,
    SDL_GPUTexture *ldrSrc,
    uint32_t srcW,
    uint32_t srcH,
    SDL_GPUTexture *dstTex,
    uint32_t dstX,
    uint32_t dstY,
    uint32_t dstW,
    uint32_t dstH,
    void *userData);

void HD2DGpuPipelines_RegisterTierBPreWorldHook(HD2DTierBPreWorldHookFn fn, void *userData);
void HD2DGpuPipelines_RegisterTierBWorldPassHook(HD2DTierBWorldPassHookFn fn, void *userData);
void HD2DGpuPipelines_RegisterTierBShadowPassHook(HD2DTierBShadowPassHookFn fn, void *userData);
void HD2DGpuPipelines_RegisterTierBFroxelFogHook(HD2DTierBFroxelFogHookFn fn, void *userData);
void HD2DGpuPipelines_RegisterTierBParticleComputeHook(
    HD2DTierBParticleComputeHookFn fn, void *userData);
void HD2DGpuPipelines_RegisterTierBUpscalerHook(HD2DTierBUpscalerHookFn fn, void *userData);

// Tier B lazy resource management, diorama world builder & motion-vector pass entry points (MOD-039..MOD-040)
int HD2DGpuPipelines_GetActiveRendererTier();
int HD2DGpuPipelines_GetActiveUpscalerMode();
bool HD2DGpuPipelines_ShouldCollectDioramaChunks();
bool HD2DGpuPipelines_IsTierBDioramaWorldActive();
bool HD2DGpuPipelines_ShouldSuppress2DTerrainAndWalls();
void HD2DGpuPipelines_SetTierBDeferredCompositeActive(bool active);
bool HD2DGpuPipelines_EnsureTierBResources(uint32_t width, uint32_t height);
void HD2DGpuPipelines_ReleaseTierBResources();
void HD2DGpuPipelines_RequestTierBHistoryReset();
DioramaGBuffer *HD2DGpuPipelines_GetDioramaGBuffer();
MotionVectorPass *HD2DGpuPipelines_GetMotionVectorPass();
DioramaWorldPass *HD2DGpuPipelines_GetDioramaWorldPass();
ShadowMapPass *HD2DGpuPipelines_GetShadowMapPass();
FroxelVolumetricFog *HD2DGpuPipelines_GetFroxelVolumetricFog();
DeferredPbrLighting *HD2DGpuPipelines_GetDeferredPbrLighting();
GpuParticleCompute *HD2DGpuPipelines_GetGpuParticleCompute();
uint64_t HD2DGpuPipelines_GetTierBGBufferBytes();
uint64_t HD2DGpuPipelines_GetTierBChunkCacheBytes();
uint64_t HD2DGpuPipelines_GetTierBTotalVramBytes();
UpscalerResolutionResult HD2DGpuPipelines_GetEffectiveUpscalerStatus();
void HD2DGpuPipelines_SetDioramaCameraCutaway(
    int32_t maxDrawZ,
    bool noDrawRoof,
    uint32_t teleportGen,
    float camFracX,
    float camFracY,
    float worldDepthRef);
void HD2DGpuPipelines_BeginDioramaVisibleChunks(
    uint8_t mapIndex, int32_t maxDrawZ, bool noDrawRoof);
bool HD2DGpuPipelines_NeedsDioramaChunkBuild(
    const DioramaChunkKey &key, uint32_t contentSignature);
void HD2DGpuPipelines_SubmitDioramaChunk(const DioramaChunkInput &input);
void HD2DGpuPipelines_EndDioramaVisibleChunks();
bool HD2DGpuPipelines_ExecuteTierBPasses(
    SDL_GPUCommandBuffer *cmdBuf,
    uint32_t width,
    uint32_t height,
    const DioramaOrthoCameraState &cam,
    SDL_GPUTexture *sceneColor = nullptr,
    SDL_GPUTexture *sceneDepthStencil = nullptr);

// ---------------------------------------------------------------------------
// Lifecycle & Shader Accessors
// ---------------------------------------------------------------------------
bool HD2DGpuPipelines_Init();
void HD2DGpuPipelines_Shutdown();
bool HD2DGpuPipelines_IsReady();
bool HD2DGpuPipelines_EnsureTargets(uint32_t sceneW, uint32_t sceneH);
void HD2DGpuPipelines_WarmUpIfNeeded();

// Offline-compiled Metal world shaders (vs_hd2d_world / fs_hd2d_world with _n/_e seam)
SDL_GPUShader *HD2DGpuPipelines_GetWorldVertexShader();
SDL_GPUShader *HD2DGpuPipelines_GetWorldFragmentShader();

// Read-only target accessors (for Tier B extensions & diagnostics)
SDL_GPUTexture *HD2DGpuPipelines_GetLightmapTexture();
SDL_GPUTexture *HD2DGpuPipelines_GetBloomMipTexture(int level);

// ---------------------------------------------------------------------------
// Per-Frame Two-Phase Staging & Execution (Called by RenderGPUExecute)
// ---------------------------------------------------------------------------
void HD2DGpuPipelines_ResetFrameStaging();
void HD2DGpuPipelines_SetSceneContext(const HD2DGpuSceneContext &ctx);
void HD2DGpuPipelines_StagePass1b(float camFracX, float camFracY);
void HD2DGpuPipelines_StageLightPass();
void HD2DGpuPipelines_StageParticles();
bool HD2DGpuPipelines_HasStagedVertices();
void HD2DGpuPipelines_UploadStagedVertices(SDL_GPUCopyPass *copyPass);

void HD2DGpuPipelines_ExecutePass1b(
    SDL_GPUCommandBuffer *cmdBuf, framebuffer_handle_t sceneFb);
void HD2DGpuPipelines_ExecuteLightPass(SDL_GPUCommandBuffer *cmdBuf);
void HD2DGpuPipelines_ExecuteParticles(
    SDL_GPUCommandBuffer *cmdBuf, framebuffer_handle_t sceneFb);
void HD2DGpuPipelines_ExecutePostAndComposite(
    SDL_GPUCommandBuffer *cmdBuf,
    framebuffer_handle_t sceneFb,
    SDL_GPUTexture *swapchainTex,
    SDL_GPUTexture *swapchainDS,
    uint32_t swapchainW,
    uint32_t swapchainH,
    const HD2DGpuSceneContext &ctx);
