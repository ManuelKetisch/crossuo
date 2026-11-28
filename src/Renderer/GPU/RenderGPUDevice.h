// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_video.h>
#include "../RenderAPI.h"
#include "../RenderTypes.h"

struct RenderCmdList;
struct CRenderTexture;

// ---------------------------------------------------------------------------
// Backend selection (XUO_RENDER=gpu|metal)
// ---------------------------------------------------------------------------
bool Render_IsGPUBackendRequested();
bool Render_IsGPUBackend();
const char *Render_GetRequestedGPUDriver();

// ---------------------------------------------------------------------------
// Extensibility hooks for MOD-030 (HD2DGpuPipelines + imgui_impl_sdlgpu3)
// ---------------------------------------------------------------------------
using RenderGPUPreRenderPassFn = void (*)(SDL_GPUCommandBuffer *cmdBuf, void *userData);
using RenderGPUSwapchainOverlayFn = void (*)(
    SDL_GPUCommandBuffer *cmdBuf,
    SDL_GPURenderPass *swapchainPass,
    uint32_t width,
    uint32_t height,
    void *userData);
using RenderGPUHD2DWorldFn = void (*)(SDL_GPUCommandBuffer *cmdBuf, void *userData);

void RenderGPUDevice_RegisterPreRenderPassHook(RenderGPUPreRenderPassFn fn, void *userData);
void RenderGPUDevice_RegisterSwapchainOverlayHook(RenderGPUSwapchainOverlayFn fn, void *userData);
void RenderGPUDevice_RegisterHD2DWorldHook(RenderGPUHD2DWorldFn fn, void *userData);

// ---------------------------------------------------------------------------
// Device & swapchain lifecycle
// ---------------------------------------------------------------------------
bool RenderGPUDevice_Init(SDL_Window *window);
void RenderGPUDevice_Shutdown();
bool RenderGPUDevice_ConfigureSwapchain(bool vsync);
bool RenderGPUDevice_IsVsyncActive();
void RenderGPUDevice_OnEndFrame();
void RenderGPUDevice_SetDeferTextureDestroy(bool defer);

// Accessors for RenderGPUExecute and MOD-030
SDL_GPUDevice *RenderGPUDevice_GetDevice();
SDL_Window *RenderGPUDevice_GetWindow();
SDL_GPUTextureFormat RenderGPUDevice_GetSwapchainFormat();
SDL_GPUTextureFormat RenderGPUDevice_GetDepthStencilFormat();
SDL_GPUCommandBuffer *RenderGPUDevice_GetActiveCommandBuffer();
SDL_GPUTexture *RenderGPUDevice_GetCurrentSwapchainTexture();
uint32_t RenderGPUDevice_GetSwapchainWidth();
uint32_t RenderGPUDevice_GetSwapchainHeight();
SDL_GPUTexture *RenderGPUDevice_GetSwapchainDepthStencilTexture();
bool RenderGPUDevice_EnsureSwapchainDepthStencil(uint32_t width, uint32_t height);

void RenderGPUDevice_SetActiveFrameState(
    SDL_GPUCommandBuffer *cmdBuf,
    SDL_GPUTexture *swapchainTex,
    uint32_t swapchainW,
    uint32_t swapchainH);
void RenderGPUDevice_ClearActiveFrameState();
void RenderGPUDevice_MarkSwapchainCleared(bool color, bool depth, bool stencil);
void RenderGPUDevice_GetSwapchainCleared(bool *outColor, bool *outDepth, bool *outStencil);

void RenderGPUDevice_InvokePreRenderPassHook(SDL_GPUCommandBuffer *cmdBuf);
void RenderGPUDevice_InvokeSwapchainOverlayHook(
    SDL_GPUCommandBuffer *cmdBuf,
    SDL_GPURenderPass *swapchainPass,
    uint32_t width,
    uint32_t height);
void RenderGPUDevice_InvokeHD2DWorldHook(SDL_GPUCommandBuffer *cmdBuf);

// Capability queries
bool RenderGPUDevice_SupportsASTC4x4();
bool RenderGPUDevice_SupportsBC3();

// Default textures & samplers
SDL_GPUSampler *RenderGPUDevice_GetNearestSampler();
SDL_GPUSampler *RenderGPUDevice_GetLinearSampler();
SDL_GPUSampler *RenderGPUDevice_GetSampler(bool linear, bool repeatU, bool repeatV);
SDL_GPUTexture *RenderGPUDevice_GetDefaultTexture2D();
SDL_GPUTexture *RenderGPUDevice_GetWhiteTexture2D();
SDL_GPUTexture *RenderGPUDevice_GetDummyTexture2DArray();
texture_handle_t RenderGPUDevice_GetDefaultTextureHandle();
texture_handle_t RenderGPUDevice_GetWhiteTextureHandle();

// ---------------------------------------------------------------------------
// Texture & framebuffer resource registry
// ---------------------------------------------------------------------------
struct RenderGPUTextureInfo
{
    SDL_GPUTexture *texture = nullptr;
    SDL_GPUTextureType type = SDL_GPU_TEXTURETYPE_2D;
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t layers = 1;
    uint32_t mipLevels = 1;
    bool linearFilter = false;
    bool isRenderTarget = false;
};

struct RenderGPUFramebufferInfo
{
    texture_handle_t colorTexHandle = RENDER_TEXTUREHANDLE_INVALID;
    SDL_GPUTexture *colorTexture = nullptr;
    SDL_GPUTexture *depthStencilTexture = nullptr;
    SDL_GPUTextureFormat colorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    uint32_t width = 0;
    uint32_t height = 0;
    bool hasDepthStencil = false;
};

bool RenderGPUDevice_GetTextureInfo(texture_handle_t handle, RenderGPUTextureInfo *outInfo);
SDL_GPUTexture *RenderGPUDevice_GetTexture(texture_handle_t handle);
bool RenderGPUDevice_GetFramebufferInfo(
    framebuffer_handle_t handle, RenderGPUFramebufferInfo *outInfo);

texture_handle_t RenderGPUDevice_CreateTexture2D(
    uint32_t width,
    uint32_t height,
    TextureGPUFormat gpuFormat,
    const void *pixels,
    TextureFormat pixelsFormat);
texture_handle_t RenderGPUDevice_CreateTexture2DRGBA8(
    uint32_t width, uint32_t height, const void *rgbaPixels);
texture_handle_t RenderGPUDevice_CreateTexture2DCompressed(
    uint32_t width,
    uint32_t height,
    uint32_t internalFormat,
    const HDMipLevelUpload *mips,
    uint32_t mipCount);
bool RenderGPUDevice_DestroyTexture(texture_handle_t texture);

frame_buffer_t RenderGPUDevice_CreateFrameBuffer(
    uint32_t width, uint32_t height, TextureGPUFormat colorFormat, bool withDepthStencil);
bool RenderGPUDevice_DestroyFrameBuffer(frame_buffer_t fb);

// ---------------------------------------------------------------------------
// Stock 1x Art Array & MOD-031 Tiered 3-Array HD Uploads
// ---------------------------------------------------------------------------
texture_handle_t RenderGPUDevice_ArtArrayTexture();
RenderArrayPlacement RenderGPUDevice_ArtArrayPlace(
    texture_handle_t srcTexture, uint32_t width, uint32_t height);
void RenderGPUDevice_ArtArrayRelease(int layer);

void RenderGPUDevice_HDArraySetBudgetMode(HDArrayBudgetMode mode);
HDArrayBudgetMode RenderGPUDevice_HDArrayGetBudgetMode();
void RenderGPUDevice_HDArrayShutdown();
void RenderGPUDevice_HDArrayGetTelemetry(HDArrayTelemetry *outTelemetry);
bool RenderGPUDevice_IsArtArrayTexture(texture_handle_t tex);
void RenderGPUDevice_GetPairedMaterialArrays(
    texture_handle_t albedoArray,
    texture_handle_t &outNormalArray,
    texture_handle_t &outEmissiveArray);
HDArrayPlacement RenderGPUDevice_HDArrayUpload(
    CRenderTexture *owner, const HDArrayUploadDesc &desc);
void RenderGPUDevice_HDArrayTouch(
    int8_t tier, int layer, CRenderTexture *owner, uint32_t generation);
void RenderGPUDevice_HDArrayRelease(
    int8_t tier, int layer, CRenderTexture *owner, uint32_t generation);
void RenderGPUDevice_HDTrackStandaloneVram(int64_t deltaBytes);
bool RenderGPUDevice_HDArrayCanAllocateVram(uint64_t neededBytes);

// ---------------------------------------------------------------------------
// Phase 1 Copy-Pass Ring Staging (MUST run strictly BEFORE any RenderPass)
// ---------------------------------------------------------------------------
bool RenderGPUDevice_HasPendingCopies();
void RenderGPUDevice_FlushPendingCopies(SDL_GPUCopyPass *copyPass);
SDL_GPUBuffer *RenderGPUDevice_UploadFrameVertices(
    SDL_GPUCopyPass *copyPass, const void *data, uint32_t byteSize);
SDL_GPUBuffer *RenderGPUDevice_UploadFrameIndices(
    SDL_GPUCopyPass *copyPass, const void *data, uint32_t byteSize);

// Swap-wait timing telemetry (shared with XUO_FPS_LOG)
void RenderGPUDevice_AddSwapWaitMs(double ms);
double RenderGPUDevice_ConsumeSwapWaitMs();
