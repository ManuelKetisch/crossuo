// SPDX-License-Identifier: AGPL-3.0-or-later

#include "RenderGPUDevice.h"
#include "../RenderTexture.h"
#include <external/gfx/gfx.h>
#include <common/logging/logging.h>

#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <vector>

#ifndef GL_COMPRESSED_RGBA_ASTC_4x4_KHR
#define GL_COMPRESSED_RGBA_ASTC_4x4_KHR 0x93B0
#endif
#ifndef GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR
#define GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR 0x93D0
#endif

namespace {

// 8x8 magenta/transparent missing checkerboard and solid white fallback
static const uint32_t kMissingTextureRgba8[64] = {
    0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu,
    0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u,
    0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu,
    0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u,
    0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu,
    0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u,
    0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu,
    0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u, 0xffff00ffu, 0x00000000u,
};

static const uint32_t kWhiteTextureRgba8[64] = {
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
};

struct TextureSlot
{
    SDL_GPUTexture *texture = nullptr;
    SDL_GPUTextureType type = SDL_GPU_TEXTURETYPE_2D;
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t layers = 1;
    uint32_t mipLevels = 1;
    uint32_t generation = 1;
    bool linearFilter = false;
    bool isRenderTarget = false;
    bool alive = false;
};

struct FramebufferSlot
{
    texture_handle_t colorTexHandle = RENDER_TEXTUREHANDLE_INVALID;
    SDL_GPUTexture *depthStencilTexture = nullptr;
    SDL_GPUTextureFormat colorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    uint32_t width = 0;
    uint32_t height = 0;
    bool hasDepthStencil = false;
    bool alive = false;
};

struct PendingTextureUpload
{
    texture_handle_t handle = RENDER_TEXTUREHANDLE_INVALID;
    uint32_t generation = 0;
    uint32_t mipLevel = 0;
    uint32_t layer = 0;
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t dataOffset = 0;
    uint32_t dataSize = 0;
    bool cycle = false;
};

struct PendingTextureCopy
{
    texture_handle_t srcHandle = RENDER_TEXTUREHANDLE_INVALID;
    uint32_t srcGeneration = 0;
    uint32_t srcLayer = 0;
    texture_handle_t dstHandle = RENDER_TEXTUREHANDLE_INVALID;
    uint32_t dstGeneration = 0;
    uint32_t dstLayer = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t d = 1;
};

struct GPUBufferRing
{
    SDL_GPUBuffer *gpuBuffer = nullptr;
    SDL_GPUTransferBuffer *transferBuffer = nullptr;
    uint32_t capacity = 0;
    SDL_GPUBufferUsageFlags usage = 0;

    void Release(SDL_GPUDevice *device)
    {
        if (device != nullptr)
        {
            if (gpuBuffer != nullptr)
            {
                SDL_ReleaseGPUBuffer(device, gpuBuffer);
            }
            if (transferBuffer != nullptr)
            {
                SDL_ReleaseGPUTransferBuffer(device, transferBuffer);
            }
        }
        gpuBuffer = nullptr;
        transferBuffer = nullptr;
        capacity = 0;
    }

    bool EnsureCapacity(SDL_GPUDevice *device, uint32_t requiredBytes)
    {
        if (device == nullptr || requiredBytes == 0u)
        {
            return false;
        }
        if (capacity >= requiredBytes && gpuBuffer != nullptr && transferBuffer != nullptr)
        {
            return true;
        }

        uint32_t newCap = (capacity > 0u) ? capacity : (2u * 1024u * 1024u);
        while (newCap < requiredBytes)
        {
            if (newCap > (UINT32_MAX / 2u))
            {
                newCap = requiredBytes;
                break;
            }
            newCap *= 2u;
        }

        SDL_GPUBufferCreateInfo bufInfo = {};
        bufInfo.usage = usage;
        bufInfo.size = newCap;
        SDL_GPUBuffer *newBuf = SDL_CreateGPUBuffer(device, &bufInfo);
        if (newBuf == nullptr)
        {
            Error(Renderer, "SDL_GPU: SDL_CreateGPUBuffer(%u) failed: %s", newCap, SDL_GetError());
            return false;
        }

        SDL_GPUTransferBufferCreateInfo xferInfo = {};
        xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        xferInfo.size = newCap;
        SDL_GPUTransferBuffer *newXfer = SDL_CreateGPUTransferBuffer(device, &xferInfo);
        if (newXfer == nullptr)
        {
            SDL_ReleaseGPUBuffer(device, newBuf);
            Error(
                Renderer,
                "SDL_GPU: SDL_CreateGPUTransferBuffer(%u) failed: %s",
                newCap,
                SDL_GetError());
            return false;
        }

        Release(device);
        gpuBuffer = newBuf;
        transferBuffer = newXfer;
        capacity = newCap;
        return true;
    }
};

struct GPUHDTierBucket
{
    bool allocated = false;
    bool failed = false;
    bool compressed = true;
    uint32_t bucketSize = 0;
    uint32_t mipLevels = 1;
    uint32_t layers = 0;
    texture_handle_t arrays[HDArrayChannel_Count] = {
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
    };
    SDL_GPUTextureFormat formats[HDArrayChannel_Count] = {
        SDL_GPU_TEXTUREFORMAT_INVALID,
        SDL_GPU_TEXTUREFORMAT_INVALID,
        SDL_GPU_TEXTUREFORMAT_INVALID,
    };
    uint32_t glInternalFormats[HDArrayChannel_Count] = { 0u, 0u, 0u };
    uint64_t allocatedVramBytes = 0;
    HDArrayLruTier lru;
};

struct GPUDeviceState
{
    bool requestedChecked = false;
    bool requested = false;
    const char *requestedDriver = nullptr;
    bool active = false;
    bool shutdown = false;

    SDL_GPUDevice *device = nullptr;
    SDL_Window *window = nullptr;
    SDL_GPUTextureFormat swapchainFormat = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    SDL_GPUTextureFormat depthStencilFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    bool vsyncActive = true;
    bool supportsASTC4x4 = false;
    bool supportsBC3 = false;

    // Active frame state (valid during RenderGPUExecute_Execute)
    SDL_GPUCommandBuffer *activeCmdBuf = nullptr;
    SDL_GPUTexture *activeSwapchainTex = nullptr;
    uint32_t activeSwapchainW = 0;
    uint32_t activeSwapchainH = 0;

    // Swapchain matching depth-stencil target
    SDL_GPUTexture *swapchainDepthStencil = nullptr;
    uint32_t swapchainDepthW = 0;
    uint32_t swapchainDepthH = 0;

    // Default samplers indexed by wrapMode = (repeatU ? 1 : 0) | (repeatV ? 2 : 0)
    SDL_GPUSampler *nearestSamplers[4] = {};
    SDL_GPUSampler *linearSamplers[4] = {};
    texture_handle_t defaultTexHandle = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t whiteTexHandle = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t dummyArrayHandle = RENDER_TEXTUREHANDLE_INVALID;

    // Resource handle tables (1-based: slot 0 is unused sentinel)
    std::vector<TextureSlot> textures;
    std::vector<uint32_t> freeTextureSlots;
    std::vector<FramebufferSlot> framebuffers;
    std::vector<uint32_t> freeFramebufferSlots;

    // Pending Phase 1 copy-pass queues
    std::vector<uint8_t> uploadStagingBytes;
    std::vector<PendingTextureUpload> pendingUploads;
    std::vector<PendingTextureCopy> pendingCopies;
    SDL_GPUTransferBuffer *texTransferBuffer = nullptr;
    uint32_t texTransferCapacity = 0;

    // Ring vertex/index staging buffers
    GPUBufferRing vertexRing;
    GPUBufferRing indexRing;

    // Stock 1x 256x256 art array
    static constexpr uint32_t kStockArtLayerSize = 256u;
    static constexpr uint32_t kStockArtInitialLayers = 256u;
    static constexpr uint32_t kStockArtMaxLayers = 2048u;
    texture_handle_t artArrayHandle = RENDER_TEXTUREHANDLE_INVALID;
    uint32_t artArrayCap = 0;
    uint32_t artArrayUsed = 0;
    bool artArrayDisabled = false;
    std::vector<int> artArrayFree;
    std::vector<texture_handle_t> retiredTextures;
    bool deferTextureDestroy = false;

    // MOD-031 Tiered 3-Array HD Buckets
    HDArrayBudgetMode hdMode = HDArrayBudgetMode_TierA_Compressed;
    bool hdModeEnvChecked = false;
    uint32_t hdMaxArrayLayers = 2048u;
    uint64_t hdCurrentFrameId = 1u;
    GPUHDTierBucket hdBuckets[HDArrayTier_Count];
    uint64_t hdTrackedArrayVramBytes = 0;
    uint64_t hdTrackedStandaloneVramBytes = 0;
    uint64_t hdStandaloneFallbacks = 0;

    // MOD-030 extensibility hooks
    RenderGPUPreRenderPassFn preRenderPassHook = nullptr;
    void *preRenderPassUserData = nullptr;
    RenderGPUSwapchainOverlayFn swapchainOverlayHook = nullptr;
    void *swapchainOverlayUserData = nullptr;
    RenderGPUHD2DWorldFn hd2dWorldHook = nullptr;
    void *hd2dWorldUserData = nullptr;
    bool swapchainColorCleared = false;
    bool swapchainDepthCleared = false;
    bool swapchainStencilCleared = false;

    // Timing stats
    double swapWaitMs = 0.0;
};

static GPUDeviceState s_gpu;

static bool EnvFlagEnabled(const char *name)
{
    const char *v = getenv(name);
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}

static bool ArtArrayLogEnabled()
{
    static const bool enabled = getenv("XUO_ART_ARRAY_LOG") != nullptr;
    return enabled;
}

static bool ArtArrayOffByEnv()
{
    static const bool off = getenv("XUO_ART_ARRAY_OFF") != nullptr;
    return off;
}

static uint32_t Align16(uint32_t v)
{
    return (v + 15u) & ~15u;
}

static void CheckRequestedBackendOnce()
{
    if (s_gpu.requestedChecked)
    {
        return;
    }
    s_gpu.requestedChecked = true;
    const char *env = getenv("XUO_RENDER");
    if (env == nullptr || env[0] == '\0')
    {
        s_gpu.requested = false;
        s_gpu.requestedDriver = nullptr;
        return;
    }
    if (strcmp(env, "gpu") == 0 || strcmp(env, "sdlgpu") == 0)
    {
        s_gpu.requested = true;
        s_gpu.requestedDriver = nullptr;
    }
    else if (strcmp(env, "metal") == 0)
    {
        s_gpu.requested = true;
        s_gpu.requestedDriver = "metal";
    }
    else if (strcmp(env, "vulkan") == 0)
    {
        s_gpu.requested = true;
        s_gpu.requestedDriver = "vulkan";
    }
    else
    {
        s_gpu.requested = false;
        s_gpu.requestedDriver = nullptr;
    }
}

static texture_handle_t AllocTextureSlot(const TextureSlot &slotInit)
{
    if (s_gpu.textures.empty())
    {
        s_gpu.textures.push_back(TextureSlot{}); // slot 0 unused
    }

    uint32_t idx = 0;
    if (!s_gpu.freeTextureSlots.empty())
    {
        idx = s_gpu.freeTextureSlots.back();
        s_gpu.freeTextureSlots.pop_back();
        const uint32_t prevGen = s_gpu.textures[idx].generation;
        s_gpu.textures[idx] = slotInit;
        s_gpu.textures[idx].generation = (prevGen + 1u == 0u) ? 1u : (prevGen + 1u);
        s_gpu.textures[idx].alive = true;
    }
    else
    {
        idx = uint32_t(s_gpu.textures.size());
        s_gpu.textures.push_back(slotInit);
        s_gpu.textures[idx].generation = 1u;
        s_gpu.textures[idx].alive = true;
    }
    return idx;
}

static TextureSlot *GetLiveTextureSlot(texture_handle_t handle)
{
    if (handle == RENDER_TEXTUREHANDLE_INVALID || handle == 0u ||
        handle >= s_gpu.textures.size())
    {
        return nullptr;
    }
    TextureSlot &slot = s_gpu.textures[handle];
    return slot.alive ? &slot : nullptr;
}

static void EnqueueTextureUpload(
    texture_handle_t handle,
    uint32_t mipLevel,
    uint32_t layer,
    uint32_t x,
    uint32_t y,
    uint32_t w,
    uint32_t h,
    const void *data,
    uint32_t byteSize,
    bool cycle)
{
    TextureSlot *slot = GetLiveTextureSlot(handle);
    if (slot == nullptr || data == nullptr || byteSize == 0u || w == 0u || h == 0u)
    {
        return;
    }

    const uint32_t alignedOffset = Align16(uint32_t(s_gpu.uploadStagingBytes.size()));
    s_gpu.uploadStagingBytes.resize(size_t(alignedOffset) + size_t(byteSize));
    memcpy(s_gpu.uploadStagingBytes.data() + alignedOffset, data, byteSize);

    PendingTextureUpload req = {};
    req.handle = handle;
    req.generation = slot->generation;
    req.mipLevel = mipLevel;
    req.layer = layer;
    req.x = x;
    req.y = y;
    req.w = w;
    req.h = h;
    req.dataOffset = alignedOffset;
    req.dataSize = byteSize;
    req.cycle = cycle;
    s_gpu.pendingUploads.push_back(req);
}

static void EnqueueTextureCopy(
    texture_handle_t srcHandle,
    uint32_t srcLayer,
    texture_handle_t dstHandle,
    uint32_t dstLayer,
    uint32_t w,
    uint32_t h,
    uint32_t d)
{
    TextureSlot *src = GetLiveTextureSlot(srcHandle);
    TextureSlot *dst = GetLiveTextureSlot(dstHandle);
    if (src == nullptr || dst == nullptr || w == 0u || h == 0u || d == 0u)
    {
        return;
    }

    PendingTextureCopy cp = {};
    cp.srcHandle = srcHandle;
    cp.srcGeneration = src->generation;
    cp.srcLayer = srcLayer;
    cp.dstHandle = dstHandle;
    cp.dstGeneration = dst->generation;
    cp.dstLayer = dstLayer;
    cp.w = w;
    cp.h = h;
    cp.d = d;
    s_gpu.pendingCopies.push_back(cp);
}

static SDL_GPUTextureFormat SelectDepthStencilFormat(SDL_GPUDevice *device)
{
    // ADR-001b §3.3: Apple Silicon Metal requires D32_FLOAT_S8_UINT (never D24_UNORM_S8_UINT).
    static const SDL_GPUTextureFormat kCandidates[] = {
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT,
        SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT,
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        SDL_GPU_TEXTUREFORMAT_D16_UNORM,
    };
    for (size_t i = 0; i < sizeof(kCandidates) / sizeof(kCandidates[0]); ++i)
    {
        if (SDL_GPUTextureSupportsFormat(
                device,
                kCandidates[i],
                SDL_GPU_TEXTURETYPE_2D,
                SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        {
            return kCandidates[i];
        }
    }
    return SDL_GPU_TEXTUREFORMAT_D16_UNORM;
}

static SDL_GPUTextureFormat MapCompressedFormat(uint32_t glInternalFormat, SDL_GPUTextureType type)
{
    SDL_GPUTextureFormat fmt = SDL_GPU_TEXTUREFORMAT_INVALID;
    switch (glInternalFormat)
    {
        case GL_COMPRESSED_RGBA_ASTC_4x4_KHR:
            fmt = SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM;
            break;
        case GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR:
            fmt = SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB;
            break;
        case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT:
            fmt = SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM_SRGB;
            break;
        case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
        case 0u:
            fmt = SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
            break;
        default:
            fmt = SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
            break;
    }

    if (s_gpu.device != nullptr &&
        SDL_GPUTextureSupportsFormat(s_gpu.device, fmt, type, SDL_GPU_TEXTUREUSAGE_SAMPLER))
    {
        return fmt;
    }
    return SDL_GPU_TEXTUREFORMAT_INVALID;
}

// Writes a valid constant 16-byte ASTC 4x4 void-extent block for omitted HD channels.
static void MakeNeutralASTC4x4Block(HDArrayChannel channel, uint8_t outBlock[16])
{
    // ASTC 2D void-extent block header:
    // bits [0..8] = 0b111111100 (0xFC, 0xFD), bits [9] = 0 (LDR), bits [10..11] = 11
    // bits [12..63] = all 1s (no extent coordinates), bytes [8..15] = UNORM16 R, G, B, A.
    outBlock[0] = 0xFCu;
    outBlock[1] = 0xFDu;
    outBlock[2] = 0xFFu;
    outBlock[3] = 0xFFu;
    outBlock[4] = 0xFFu;
    outBlock[5] = 0xFFu;
    outBlock[6] = 0xFFu;
    outBlock[7] = 0xFFu;

    uint16_t r = 0u;
    uint16_t g = 0u;
    uint16_t b = 0u;
    uint16_t a = 0u;
    if (channel == HDArrayChannel_Normal)
    {
        r = 0x8080u;
        g = 0x8080u;
        b = 0xFFFFu;
        a = 0xFFFFu;
    }
    else if (channel == HDArrayChannel_Emissive)
    {
        r = 0u;
        g = 0u;
        b = 0u;
        a = 0xFFFFu;
    }
    outBlock[8] = uint8_t(r & 0xFFu);
    outBlock[9] = uint8_t(r >> 8u);
    outBlock[10] = uint8_t(g & 0xFFu);
    outBlock[11] = uint8_t(g >> 8u);
    outBlock[12] = uint8_t(b & 0xFFu);
    outBlock[13] = uint8_t(b >> 8u);
    outBlock[14] = uint8_t(a & 0xFFu);
    outBlock[15] = uint8_t(a >> 8u);
}

static bool IsASTCFormat(SDL_GPUTextureFormat fmt)
{
    return fmt == SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM ||
           fmt == SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB;
}

static void GPUHDArray_ApplyEnvModeIfUnset()
{
    if (s_gpu.hdModeEnvChecked)
    {
        return;
    }
    s_gpu.hdModeEnvChecked = true;
    const char *envMode = getenv("XUO_HD_ARRAY_MODE");
    if (envMode == nullptr || envMode[0] == '\0')
    {
        return;
    }
    if (strcmp(envMode, "tier_b") == 0 || strcmp(envMode, "tierb") == 0)
    {
        s_gpu.hdMode = HDArrayBudgetMode_TierB_Compressed;
    }
    else if (strcmp(envMode, "rgba8") == 0 || strcmp(envMode, "fallback") == 0)
    {
        s_gpu.hdMode = HDArrayBudgetMode_TierA_RGBA8Fallback;
    }
    else if (strcmp(envMode, "tier_a") == 0 || strcmp(envMode, "tiera") == 0)
    {
        s_gpu.hdMode = HDArrayBudgetMode_TierA_Compressed;
    }
}

static void GPUHDArray_OnOwnerEvict(void *owner, int8_t tier, int layer, uint32_t generation)
{
    (void)tier;
    (void)layer;
    (void)generation;
    auto *tex = static_cast<CRenderTexture *>(owner);
    if (tex != nullptr)
    {
        tex->InvalidateHDArraySlot();
    }
}

static bool GPUHDArray_AllocateTier(
    int8_t tier, bool wantCompressed, const uint32_t desiredFormats[HDArrayChannel_Count])
{
    if (tier < 0 || tier >= HDArrayTier_Count || s_gpu.shutdown || s_gpu.device == nullptr ||
        s_gpu.hdMaxArrayLayers == 0u)
    {
        return false;
    }

    GPUHDArray_ApplyEnvModeIfUnset();
    if (s_gpu.hdMode == HDArrayBudgetMode_TierA_RGBA8Fallback && wantCompressed)
    {
        return false;
    }

    SDL_GPUTextureFormat resolvedGpuFormats[HDArrayChannel_Count] = {
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
    };
    uint32_t resolvedGlFormats[HDArrayChannel_Count] = { GL_RGBA8, GL_RGBA8, GL_RGBA8 };

    if (wantCompressed)
    {
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            const uint32_t reqGl =
                (desiredFormats[ch] != 0u) ? desiredFormats[ch]
                                           : uint32_t(GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
            const SDL_GPUTextureFormat gpuFmt =
                MapCompressedFormat(reqGl, SDL_GPU_TEXTURETYPE_2D_ARRAY);
            if (gpuFmt == SDL_GPU_TEXTUREFORMAT_INVALID)
            {
                return false;
            }
            resolvedGpuFormats[ch] = gpuFmt;
            resolvedGlFormats[ch] = reqGl;
        }
    }

    GPUHDTierBucket &bucket = s_gpu.hdBuckets[tier];
    if (bucket.allocated)
    {
        if (bucket.compressed != wantCompressed)
        {
            return false;
        }
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            if (bucket.formats[ch] != resolvedGpuFormats[ch])
            {
                return false;
            }
        }
        return true;
    }
    if (bucket.failed)
    {
        return false;
    }

    const HDArrayBudgetMode effectiveMode =
        wantCompressed ? ((s_gpu.hdMode == HDArrayBudgetMode_TierB_Compressed)
                              ? HDArrayBudgetMode_TierB_Compressed
                              : HDArrayBudgetMode_TierA_Compressed)
                       : HDArrayBudgetMode_TierA_RGBA8Fallback;
    const HDArrayBudgetPlan plan = HDArray_BuildBudgetPlan(effectiveMode, s_gpu.hdMaxArrayLayers);
    const HDArrayTierSpec &spec = plan.tiers[tier];
    if (spec.layers == 0u || spec.bucketSize == 0u)
    {
        bucket.failed = true;
        return false;
    }

    const uint64_t activeHardCap = HDArray_ActiveHardVramCapBytes(s_gpu.hdMode);
    const uint64_t tierBytesAll3 = spec.mippedBytesPerArray * uint64_t(HDArrayChannel_Count);
    if (s_gpu.hdTrackedArrayVramBytes + s_gpu.hdTrackedStandaloneVramBytes + tierBytesAll3 >
        activeHardCap)
    {
        Warning(
            Renderer,
            "SDL_GPU HD array tier %u (%ux%u x %u) exceeds VRAM cap; falling back to 2D",
            (unsigned int)tier,
            (unsigned int)spec.bucketSize,
            (unsigned int)spec.bucketSize,
            (unsigned int)spec.layers);
        bucket.failed = true;
        return false;
    }

    texture_handle_t created[HDArrayChannel_Count] = {
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
        RENDER_TEXTUREHANDLE_INVALID,
    };
    bool ok = true;
    for (int ch = 0; ch < HDArrayChannel_Count && ok; ++ch)
    {
        SDL_GPUTextureCreateInfo texInfo = {};
        texInfo.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
        texInfo.format = resolvedGpuFormats[ch];
        texInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        texInfo.width = spec.bucketSize;
        texInfo.height = spec.bucketSize;
        texInfo.layer_count_or_depth = spec.layers;
        texInfo.num_levels = spec.mipLevels;
        texInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;

        SDL_GPUTexture *tex = SDL_CreateGPUTexture(s_gpu.device, &texInfo);
        if (tex == nullptr)
        {
            ok = false;
            break;
        }

        TextureSlot slot = {};
        slot.texture = tex;
        slot.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
        slot.format = resolvedGpuFormats[ch];
        slot.width = spec.bucketSize;
        slot.height = spec.bucketSize;
        slot.layers = spec.layers;
        slot.mipLevels = spec.mipLevels;
        slot.linearFilter = true;
        slot.isRenderTarget = false;
        created[ch] = AllocTextureSlot(slot);
    }

    if (!ok)
    {
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            if (created[ch] != RENDER_TEXTUREHANDLE_INVALID)
            {
                RenderGPUDevice_DestroyTexture(created[ch]);
            }
        }
        bucket.failed = true;
        return false;
    }

    bucket.allocated = true;
    bucket.compressed = wantCompressed;
    bucket.bucketSize = spec.bucketSize;
    bucket.mipLevels = spec.mipLevels;
    bucket.layers = spec.layers;
    bucket.allocatedVramBytes = tierBytesAll3;
    for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
    {
        bucket.arrays[ch] = created[ch];
        bucket.formats[ch] = resolvedGpuFormats[ch];
        bucket.glInternalFormats[ch] = resolvedGlFormats[ch];
    }
    bucket.lru.Init(tier, spec.layers);
    s_gpu.hdTrackedArrayVramBytes += tierBytesAll3;
    return true;
}

static bool CreateDefaultTexturesAndSamplers()
{
    for (uint32_t i = 0u; i < 4u; ++i)
    {
        const SDL_GPUSamplerAddressMode addrU = ((i & 1u) != 0u)
                                                    ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT
                                                    : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        const SDL_GPUSamplerAddressMode addrV = ((i & 2u) != 0u)
                                                    ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT
                                                    : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;

        SDL_GPUSamplerCreateInfo nearestInfo = {};
        nearestInfo.min_filter = SDL_GPU_FILTER_NEAREST;
        nearestInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
        nearestInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        nearestInfo.address_mode_u = addrU;
        nearestInfo.address_mode_v = addrV;
        nearestInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        nearestInfo.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
        nearestInfo.max_anisotropy = 1.0f;
        nearestInfo.min_lod = 0.0f;
        nearestInfo.max_lod = 0.0f;
        s_gpu.nearestSamplers[i] = SDL_CreateGPUSampler(s_gpu.device, &nearestInfo);
        if (s_gpu.nearestSamplers[i] == nullptr)
        {
            Error(Renderer, "SDL_GPU: failed to create nearest sampler[%u]: %s", i, SDL_GetError());
            return false;
        }

        SDL_GPUSamplerCreateInfo linearInfo = {};
        linearInfo.min_filter = SDL_GPU_FILTER_LINEAR;
        linearInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
        linearInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        linearInfo.address_mode_u = addrU;
        linearInfo.address_mode_v = addrV;
        linearInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        linearInfo.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
        linearInfo.max_anisotropy = 1.0f;
        linearInfo.min_lod = 0.0f;
        linearInfo.max_lod = 1000.0f;
        s_gpu.linearSamplers[i] = SDL_CreateGPUSampler(s_gpu.device, &linearInfo);
        if (s_gpu.linearSamplers[i] == nullptr)
        {
            Error(Renderer, "SDL_GPU: failed to create linear sampler[%u]: %s", i, SDL_GetError());
            return false;
        }
    }

    s_gpu.defaultTexHandle = RenderGPUDevice_CreateTexture2DRGBA8(8, 8, kMissingTextureRgba8);
    s_gpu.whiteTexHandle = RenderGPUDevice_CreateTexture2DRGBA8(8, 8, kWhiteTextureRgba8);
    if (s_gpu.defaultTexHandle == RENDER_TEXTUREHANDLE_INVALID ||
        s_gpu.whiteTexHandle == RENDER_TEXTUREHANDLE_INVALID)
    {
        Error(Renderer, "SDL_GPU: failed to create default/white fallback textures");
        return false;
    }

    // 1x1x1 dummy 2D array texture so fragment sampler slot 1 always has a valid 2D_ARRAY bound
    SDL_GPUTextureCreateInfo arrInfo = {};
    arrInfo.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
    arrInfo.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    arrInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    arrInfo.width = 1;
    arrInfo.height = 1;
    arrInfo.layer_count_or_depth = 1;
    arrInfo.num_levels = 1;
    arrInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture *dummyArr = SDL_CreateGPUTexture(s_gpu.device, &arrInfo);
    if (dummyArr == nullptr)
    {
        Error(Renderer, "SDL_GPU: failed to create dummy 2D array texture: %s", SDL_GetError());
        return false;
    }
    TextureSlot dummySlot = {};
    dummySlot.texture = dummyArr;
    dummySlot.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
    dummySlot.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    dummySlot.width = 1;
    dummySlot.height = 1;
    dummySlot.layers = 1;
    dummySlot.mipLevels = 1;
    dummySlot.linearFilter = false;
    s_gpu.dummyArrayHandle = AllocTextureSlot(dummySlot);
    const uint32_t transparentZero = 0x00000000u;
    EnqueueTextureUpload(s_gpu.dummyArrayHandle, 0, 0, 0, 0, 1, 1, &transparentZero, 4u, false);
    return true;
}

} // namespace

bool Render_IsGPUBackendRequested()
{
    CheckRequestedBackendOnce();
    return s_gpu.requested;
}

bool Render_IsGPUBackend()
{
    return s_gpu.active;
}

const char *Render_GetRequestedGPUDriver()
{
    CheckRequestedBackendOnce();
    return s_gpu.requestedDriver;
}

void RenderGPUDevice_RegisterPreRenderPassHook(RenderGPUPreRenderPassFn fn, void *userData)
{
    s_gpu.preRenderPassHook = fn;
    s_gpu.preRenderPassUserData = userData;
}

void RenderGPUDevice_RegisterSwapchainOverlayHook(RenderGPUSwapchainOverlayFn fn, void *userData)
{
    s_gpu.swapchainOverlayHook = fn;
    s_gpu.swapchainOverlayUserData = userData;
}

void RenderGPUDevice_RegisterHD2DWorldHook(RenderGPUHD2DWorldFn fn, void *userData)
{
    s_gpu.hd2dWorldHook = fn;
    s_gpu.hd2dWorldUserData = userData;
}

bool RenderGPUDevice_Init(SDL_Window *window)
{
    if (window == nullptr)
    {
        Error(Renderer, "SDL_GPU: RenderGPUDevice_Init called with null window");
        return false;
    }
    if (s_gpu.active && s_gpu.device != nullptr)
    {
        return true;
    }

    s_gpu.shutdown = false;
    const bool debugMode = EnvFlagEnabled("XUO_GL_VALIDATE") || EnvFlagEnabled("MTL_DEBUG_LAYER");
    const SDL_GPUShaderFormat formats =
        SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_METALLIB | SDL_GPU_SHADERFORMAT_SPIRV;
    const char *preferredDriver = Render_GetRequestedGPUDriver();

    SDL_GPUDevice *device = SDL_CreateGPUDevice(formats, debugMode, preferredDriver);
    if (device == nullptr)
    {
        Error(
            Renderer,
            "SDL_GPU: SDL_CreateGPUDevice(driver=%s, debug=%d) failed: %s",
            preferredDriver != nullptr ? preferredDriver : "auto",
            debugMode ? 1 : 0,
            SDL_GetError());
        return false;
    }

    if (!SDL_ClaimWindowForGPUDevice(device, window))
    {
        Error(Renderer, "SDL_GPU: SDL_ClaimWindowForGPUDevice failed: %s", SDL_GetError());
        SDL_DestroyGPUDevice(device);
        return false;
    }

    s_gpu.device = device;
    s_gpu.window = window;
    s_gpu.swapchainFormat = SDL_GetGPUSwapchainTextureFormat(device, window);
    s_gpu.depthStencilFormat = SelectDepthStencilFormat(device);
    s_gpu.supportsASTC4x4 =
        SDL_GPUTextureSupportsFormat(
            device,
            SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM,
            SDL_GPU_TEXTURETYPE_2D,
            SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
        SDL_GPUTextureSupportsFormat(
            device,
            SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM,
            SDL_GPU_TEXTURETYPE_2D_ARRAY,
            SDL_GPU_TEXTUREUSAGE_SAMPLER);
    s_gpu.supportsBC3 =
        SDL_GPUTextureSupportsFormat(
            device,
            SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM,
            SDL_GPU_TEXTURETYPE_2D,
            SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
        SDL_GPUTextureSupportsFormat(
            device,
            SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM,
            SDL_GPU_TEXTURETYPE_2D_ARRAY,
            SDL_GPU_TEXTUREUSAGE_SAMPLER);

    s_gpu.vertexRing.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
    s_gpu.indexRing.usage = SDL_GPU_BUFFERUSAGE_INDEX;
    s_gpu.hdCurrentFrameId = 1u;
    s_gpu.hdMaxArrayLayers = 2048u;
    GPUHDArray_ApplyEnvModeIfUnset();

    if (!CreateDefaultTexturesAndSamplers())
    {
        RenderGPUDevice_Shutdown();
        return false;
    }

    // Default to VSYNC (Main.cpp will re-configure for uncapped benchmarks).
    RenderGPUDevice_ConfigureSwapchain(true);

    s_gpu.active = true;

    const char *driverName = SDL_GetGPUDeviceDriver(device);
    const SDL_PropertiesID props = SDL_GetGPUDeviceProperties(device);
    const char *deviceName =
        (props != 0) ? SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, "unknown")
                     : "unknown";
    Info(Renderer, "Graphics Successfully Initialized (SDL_GPU)");
    Info(
        Renderer,
        "SDL_GPU Backend: driver=%s device=%s debug=%d swapchainFmt=%d depthStencilFmt=%d "
        "astc4x4=%d bc3=%d",
        driverName != nullptr ? driverName : "unknown",
        deviceName != nullptr ? deviceName : "unknown",
        debugMode ? 1 : 0,
        (int)s_gpu.swapchainFormat,
        (int)s_gpu.depthStencilFormat,
        s_gpu.supportsASTC4x4 ? 1 : 0,
        s_gpu.supportsBC3 ? 1 : 0);

    return true;
}

void RenderGPUDevice_Shutdown()
{
    if (s_gpu.device == nullptr)
    {
        s_gpu.active = false;
        s_gpu.shutdown = true;
        return;
    }

    s_gpu.shutdown = true;
    s_gpu.deferTextureDestroy = false;
    RenderGPUDevice_HDArrayShutdown();

    SDL_WaitForGPUIdle(s_gpu.device);

    s_gpu.uploadStagingBytes.clear();
    s_gpu.pendingUploads.clear();
    s_gpu.pendingCopies.clear();

    for (size_t i = 0; i < s_gpu.retiredTextures.size(); ++i)
    {
        RenderGPUDevice_DestroyTexture(s_gpu.retiredTextures[i]);
    }
    s_gpu.retiredTextures.clear();

    for (size_t i = 1; i < s_gpu.framebuffers.size(); ++i)
    {
        FramebufferSlot &fb = s_gpu.framebuffers[i];
        if (fb.alive)
        {
            if (fb.depthStencilTexture != nullptr)
            {
                SDL_ReleaseGPUTexture(s_gpu.device, fb.depthStencilTexture);
                fb.depthStencilTexture = nullptr;
            }
            fb.alive = false;
        }
    }
    s_gpu.framebuffers.clear();
    s_gpu.freeFramebufferSlots.clear();

    for (size_t i = 1; i < s_gpu.textures.size(); ++i)
    {
        TextureSlot &slot = s_gpu.textures[i];
        if (slot.alive && slot.texture != nullptr)
        {
            SDL_ReleaseGPUTexture(s_gpu.device, slot.texture);
            slot.texture = nullptr;
            slot.alive = false;
        }
    }
    s_gpu.textures.clear();
    s_gpu.freeTextureSlots.clear();

    s_gpu.defaultTexHandle = RENDER_TEXTUREHANDLE_INVALID;
    s_gpu.whiteTexHandle = RENDER_TEXTUREHANDLE_INVALID;
    s_gpu.dummyArrayHandle = RENDER_TEXTUREHANDLE_INVALID;
    s_gpu.artArrayHandle = RENDER_TEXTUREHANDLE_INVALID;
    s_gpu.artArrayCap = 0;
    s_gpu.artArrayUsed = 0;
    s_gpu.artArrayFree.clear();

    if (s_gpu.swapchainDepthStencil != nullptr)
    {
        SDL_ReleaseGPUTexture(s_gpu.device, s_gpu.swapchainDepthStencil);
        s_gpu.swapchainDepthStencil = nullptr;
        s_gpu.swapchainDepthW = 0;
        s_gpu.swapchainDepthH = 0;
    }

    if (s_gpu.texTransferBuffer != nullptr)
    {
        SDL_ReleaseGPUTransferBuffer(s_gpu.device, s_gpu.texTransferBuffer);
        s_gpu.texTransferBuffer = nullptr;
        s_gpu.texTransferCapacity = 0;
    }

    s_gpu.vertexRing.Release(s_gpu.device);
    s_gpu.indexRing.Release(s_gpu.device);

    for (uint32_t i = 0u; i < 4u; ++i)
    {
        if (s_gpu.nearestSamplers[i] != nullptr)
        {
            SDL_ReleaseGPUSampler(s_gpu.device, s_gpu.nearestSamplers[i]);
            s_gpu.nearestSamplers[i] = nullptr;
        }
        if (s_gpu.linearSamplers[i] != nullptr)
        {
            SDL_ReleaseGPUSampler(s_gpu.device, s_gpu.linearSamplers[i]);
            s_gpu.linearSamplers[i] = nullptr;
        }
    }

    if (s_gpu.window != nullptr)
    {
        SDL_ReleaseWindowFromGPUDevice(s_gpu.device, s_gpu.window);
    }

    SDL_DestroyGPUDevice(s_gpu.device);
    s_gpu.device = nullptr;
    s_gpu.window = nullptr;
    // Keep s_gpu.active latched if this process ran on SDL_GPU so late static
    // destructors after atexit never fall through to uninitialized GL entry points.
    s_gpu.activeCmdBuf = nullptr;
    s_gpu.activeSwapchainTex = nullptr;
}

bool RenderGPUDevice_ConfigureSwapchain(bool vsync)
{
    if (s_gpu.device == nullptr || s_gpu.window == nullptr)
    {
        return false;
    }

    SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;
    if (!vsync)
    {
        if (SDL_WindowSupportsGPUPresentMode(
                s_gpu.device, s_gpu.window, SDL_GPU_PRESENTMODE_IMMEDIATE))
        {
            mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
        }
        else if (SDL_WindowSupportsGPUPresentMode(
                     s_gpu.device, s_gpu.window, SDL_GPU_PRESENTMODE_MAILBOX))
        {
            mode = SDL_GPU_PRESENTMODE_MAILBOX;
        }
    }

    const bool ok = SDL_SetGPUSwapchainParameters(
        s_gpu.device, s_gpu.window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode);
    if (ok)
    {
        s_gpu.swapchainFormat = SDL_GetGPUSwapchainTextureFormat(s_gpu.device, s_gpu.window);
        s_gpu.vsyncActive = (mode == SDL_GPU_PRESENTMODE_VSYNC);
    }
    else
    {
        Warning(Renderer, "SDL_GPU: SDL_SetGPUSwapchainParameters failed: %s", SDL_GetError());
    }
    return ok;
}

bool RenderGPUDevice_IsVsyncActive()
{
    return s_gpu.vsyncActive;
}

void RenderGPUDevice_SetDeferTextureDestroy(bool defer)
{
    s_gpu.deferTextureDestroy = defer;
}

void RenderGPUDevice_OnEndFrame()
{
    s_gpu.hdCurrentFrameId++;

    if (!s_gpu.deferTextureDestroy && !s_gpu.retiredTextures.empty())
    {
        for (size_t i = 0; i < s_gpu.retiredTextures.size(); ++i)
        {
            RenderGPUDevice_DestroyTexture(s_gpu.retiredTextures[i]);
        }
        s_gpu.retiredTextures.clear();
    }
}

SDL_GPUDevice *RenderGPUDevice_GetDevice()
{
    return s_gpu.device;
}

SDL_Window *RenderGPUDevice_GetWindow()
{
    return s_gpu.window;
}

SDL_GPUTextureFormat RenderGPUDevice_GetSwapchainFormat()
{
    return s_gpu.swapchainFormat;
}

SDL_GPUTextureFormat RenderGPUDevice_GetDepthStencilFormat()
{
    return s_gpu.depthStencilFormat;
}

SDL_GPUCommandBuffer *RenderGPUDevice_GetActiveCommandBuffer()
{
    return s_gpu.activeCmdBuf;
}

SDL_GPUTexture *RenderGPUDevice_GetCurrentSwapchainTexture()
{
    return s_gpu.activeSwapchainTex;
}

uint32_t RenderGPUDevice_GetSwapchainWidth()
{
    return s_gpu.activeSwapchainW;
}

uint32_t RenderGPUDevice_GetSwapchainHeight()
{
    return s_gpu.activeSwapchainH;
}

SDL_GPUTexture *RenderGPUDevice_GetSwapchainDepthStencilTexture()
{
    return s_gpu.swapchainDepthStencil;
}

bool RenderGPUDevice_EnsureSwapchainDepthStencil(uint32_t width, uint32_t height)
{
    if (s_gpu.device == nullptr || width == 0u || height == 0u)
    {
        return false;
    }
    if (s_gpu.swapchainDepthStencil != nullptr && s_gpu.swapchainDepthW == width &&
        s_gpu.swapchainDepthH == height)
    {
        return true;
    }
    if (s_gpu.swapchainDepthStencil != nullptr)
    {
        SDL_ReleaseGPUTexture(s_gpu.device, s_gpu.swapchainDepthStencil);
        s_gpu.swapchainDepthStencil = nullptr;
        s_gpu.swapchainDepthW = 0;
        s_gpu.swapchainDepthH = 0;
    }

    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = s_gpu.depthStencilFormat;
    info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;

    SDL_GPUTexture *tex = SDL_CreateGPUTexture(s_gpu.device, &info);
    if (tex == nullptr)
    {
        Error(
            Renderer,
            "SDL_GPU: failed to create swapchain depth-stencil (%ux%u fmt=%d): %s",
            width,
            height,
            (int)s_gpu.depthStencilFormat,
            SDL_GetError());
        return false;
    }
    s_gpu.swapchainDepthStencil = tex;
    s_gpu.swapchainDepthW = width;
    s_gpu.swapchainDepthH = height;
    return true;
}

void RenderGPUDevice_SetActiveFrameState(
    SDL_GPUCommandBuffer *cmdBuf,
    SDL_GPUTexture *swapchainTex,
    uint32_t swapchainW,
    uint32_t swapchainH)
{
    s_gpu.activeCmdBuf = cmdBuf;
    s_gpu.activeSwapchainTex = swapchainTex;
    s_gpu.activeSwapchainW = swapchainW;
    s_gpu.activeSwapchainH = swapchainH;
    s_gpu.swapchainColorCleared = false;
    s_gpu.swapchainDepthCleared = false;
    s_gpu.swapchainStencilCleared = false;
}

void RenderGPUDevice_ClearActiveFrameState()
{
    s_gpu.activeCmdBuf = nullptr;
    s_gpu.activeSwapchainTex = nullptr;
    s_gpu.activeSwapchainW = 0;
    s_gpu.activeSwapchainH = 0;
    s_gpu.swapchainColorCleared = false;
    s_gpu.swapchainDepthCleared = false;
    s_gpu.swapchainStencilCleared = false;
}

void RenderGPUDevice_MarkSwapchainCleared(bool color, bool depth, bool stencil)
{
    if (color)
    {
        s_gpu.swapchainColorCleared = true;
    }
    if (depth)
    {
        s_gpu.swapchainDepthCleared = true;
    }
    if (stencil)
    {
        s_gpu.swapchainStencilCleared = true;
    }
}

void RenderGPUDevice_GetSwapchainCleared(bool *outColor, bool *outDepth, bool *outStencil)
{
    if (outColor != nullptr)
    {
        *outColor = s_gpu.swapchainColorCleared;
    }
    if (outDepth != nullptr)
    {
        *outDepth = s_gpu.swapchainDepthCleared;
    }
    if (outStencil != nullptr)
    {
        *outStencil = s_gpu.swapchainStencilCleared;
    }
}

void RenderGPUDevice_InvokePreRenderPassHook(SDL_GPUCommandBuffer *cmdBuf)
{
    if (s_gpu.preRenderPassHook != nullptr)
    {
        s_gpu.preRenderPassHook(cmdBuf, s_gpu.preRenderPassUserData);
    }
}

void RenderGPUDevice_InvokeSwapchainOverlayHook(
    SDL_GPUCommandBuffer *cmdBuf,
    SDL_GPURenderPass *swapchainPass,
    uint32_t width,
    uint32_t height)
{
    if (s_gpu.swapchainOverlayHook != nullptr)
    {
        s_gpu.swapchainOverlayHook(
            cmdBuf, swapchainPass, width, height, s_gpu.swapchainOverlayUserData);
    }
}

void RenderGPUDevice_InvokeHD2DWorldHook(SDL_GPUCommandBuffer *cmdBuf)
{
    if (s_gpu.hd2dWorldHook != nullptr)
    {
        s_gpu.hd2dWorldHook(cmdBuf, s_gpu.hd2dWorldUserData);
    }
}

bool RenderGPUDevice_SupportsASTC4x4()
{
    return s_gpu.supportsASTC4x4;
}

bool RenderGPUDevice_SupportsBC3()
{
    return s_gpu.supportsBC3;
}

SDL_GPUSampler *RenderGPUDevice_GetNearestSampler()
{
    return s_gpu.nearestSamplers[0];
}

SDL_GPUSampler *RenderGPUDevice_GetLinearSampler()
{
    return s_gpu.linearSamplers[0];
}

SDL_GPUSampler *RenderGPUDevice_GetSampler(bool linear, bool repeatU, bool repeatV)
{
    const uint32_t idx = (repeatU ? 1u : 0u) | (repeatV ? 2u : 0u);
    return linear ? s_gpu.linearSamplers[idx] : s_gpu.nearestSamplers[idx];
}

SDL_GPUTexture *RenderGPUDevice_GetDefaultTexture2D()
{
    return RenderGPUDevice_GetTexture(s_gpu.defaultTexHandle);
}

SDL_GPUTexture *RenderGPUDevice_GetWhiteTexture2D()
{
    return RenderGPUDevice_GetTexture(s_gpu.whiteTexHandle);
}

SDL_GPUTexture *RenderGPUDevice_GetDummyTexture2DArray()
{
    return RenderGPUDevice_GetTexture(s_gpu.dummyArrayHandle);
}

texture_handle_t RenderGPUDevice_GetDefaultTextureHandle()
{
    return s_gpu.defaultTexHandle;
}

texture_handle_t RenderGPUDevice_GetWhiteTextureHandle()
{
    return s_gpu.whiteTexHandle;
}

bool RenderGPUDevice_GetTextureInfo(texture_handle_t handle, RenderGPUTextureInfo *outInfo)
{
    TextureSlot *slot = GetLiveTextureSlot(handle);
    if (slot == nullptr || outInfo == nullptr)
    {
        return false;
    }
    outInfo->texture = slot->texture;
    outInfo->type = slot->type;
    outInfo->format = slot->format;
    outInfo->width = slot->width;
    outInfo->height = slot->height;
    outInfo->layers = slot->layers;
    outInfo->mipLevels = slot->mipLevels;
    outInfo->linearFilter = slot->linearFilter;
    outInfo->isRenderTarget = slot->isRenderTarget;
    return true;
}

SDL_GPUTexture *RenderGPUDevice_GetTexture(texture_handle_t handle)
{
    TextureSlot *slot = GetLiveTextureSlot(handle);
    return (slot != nullptr) ? slot->texture : nullptr;
}

bool RenderGPUDevice_GetFramebufferInfo(
    framebuffer_handle_t handle, RenderGPUFramebufferInfo *outInfo)
{
    if (handle == RENDER_FRAMEBUFFER_INVALID || handle == 0u ||
        handle >= s_gpu.framebuffers.size() || outInfo == nullptr)
    {
        return false;
    }
    const FramebufferSlot &fb = s_gpu.framebuffers[handle];
    if (!fb.alive)
    {
        return false;
    }
    outInfo->colorTexHandle = fb.colorTexHandle;
    outInfo->colorTexture = RenderGPUDevice_GetTexture(fb.colorTexHandle);
    outInfo->depthStencilTexture = fb.depthStencilTexture;
    outInfo->colorFormat = fb.colorFormat;
    outInfo->width = fb.width;
    outInfo->height = fb.height;
    outInfo->hasDepthStencil = fb.hasDepthStencil;
    return outInfo->colorTexture != nullptr;
}

texture_handle_t RenderGPUDevice_CreateTexture2D(
    uint32_t width,
    uint32_t height,
    TextureGPUFormat gpuFormat,
    const void *pixels,
    TextureFormat pixelsFormat)
{
    if (s_gpu.shutdown || s_gpu.device == nullptr || width == 0u || height == 0u)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    const SDL_GPUTextureFormat fmt =
        (gpuFormat == TextureGPUFormat::TextureGPUFormat_RGBA16F)
            ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
            : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = fmt;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;

    SDL_GPUTexture *tex = SDL_CreateGPUTexture(s_gpu.device, &info);
    if (tex == nullptr)
    {
        Error(
            Renderer,
            "SDL_GPU: SDL_CreateGPUTexture(%ux%u) failed: %s",
            width,
            height,
            SDL_GetError());
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    TextureSlot slot = {};
    slot.texture = tex;
    slot.type = SDL_GPU_TEXTURETYPE_2D;
    slot.format = fmt;
    slot.width = width;
    slot.height = height;
    slot.layers = 1;
    slot.mipLevels = 1;
    slot.linearFilter = (gpuFormat == TextureGPUFormat::TextureGPUFormat_RGBA16F);
    const texture_handle_t handle = AllocTextureSlot(slot);

    if (pixels != nullptr && fmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)
    {
        const size_t pixelCount = size_t(width) * size_t(height);
        std::vector<uint8_t> rgba(pixelCount * 4u);
        if (pixelsFormat == TextureFormat::TextureFormat_Unsigned_A1_BGR5)
        {
            // ARGB1555: bit15=A, 14-10=R, 9-5=G, 4-0=B
            const auto *src = static_cast<const uint16_t *>(pixels);
            for (size_t i = 0; i < pixelCount; ++i)
            {
                const uint32_t c = src[i];
                rgba[i * 4u + 0u] = uint8_t((((c >> 10u) & 0x1fu) * 255u + 15u) / 31u);
                rgba[i * 4u + 1u] = uint8_t((((c >> 5u) & 0x1fu) * 255u + 15u) / 31u);
                rgba[i * 4u + 2u] = uint8_t(((c & 0x1fu) * 255u + 15u) / 31u);
                rgba[i * 4u + 3u] = (c & 0x8000u) != 0u ? 0xffu : 0x00u;
            }
        }
        else if (!glctx_caps_get()->is_es)
        {
            // Desktop CrossUO callers pack TextureFormat_Unsigned_RGBA8 for GL_BGRA +
            // GL_UNSIGNED_INT_8_8_8_8 (bytes in memory: A, R, G, B -> convert to R, G, B, A).
            const auto *src = static_cast<const uint8_t *>(pixels);
            for (size_t i = 0; i < pixelCount; ++i)
            {
                rgba[i * 4u + 0u] = src[i * 4u + 1u];
                rgba[i * 4u + 1u] = src[i * 4u + 2u];
                rgba[i * 4u + 2u] = src[i * 4u + 3u];
                rgba[i * 4u + 3u] = src[i * 4u + 0u];
            }
        }
        else
        {
            memcpy(rgba.data(), pixels, pixelCount * 4u);
        }

        EnqueueTextureUpload(
            handle, 0, 0, 0, 0, width, height, rgba.data(), uint32_t(rgba.size()), false);
    }

    return handle;
}

texture_handle_t RenderGPUDevice_CreateTexture2DRGBA8(
    uint32_t width, uint32_t height, const void *rgbaPixels)
{
    if (s_gpu.shutdown || s_gpu.device == nullptr || width == 0u || height == 0u)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;

    SDL_GPUTexture *tex = SDL_CreateGPUTexture(s_gpu.device, &info);
    if (tex == nullptr)
    {
        Error(
            Renderer,
            "SDL_GPU: SDL_CreateGPUTexture(RGBA8 %ux%u) failed: %s",
            width,
            height,
            SDL_GetError());
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    TextureSlot slot = {};
    slot.texture = tex;
    slot.type = SDL_GPU_TEXTURETYPE_2D;
    slot.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    slot.width = width;
    slot.height = height;
    slot.layers = 1;
    slot.mipLevels = 1;
    slot.linearFilter = true;
    const texture_handle_t handle = AllocTextureSlot(slot);

    if (rgbaPixels != nullptr)
    {
        const uint32_t byteSize = width * height * 4u;
        EnqueueTextureUpload(handle, 0, 0, 0, 0, width, height, rgbaPixels, byteSize, false);
    }
    return handle;
}

texture_handle_t RenderGPUDevice_CreateTexture2DCompressed(
    uint32_t width,
    uint32_t height,
    uint32_t internalFormat,
    const HDMipLevelUpload *mips,
    uint32_t mipCount)
{
    if (s_gpu.shutdown || s_gpu.device == nullptr || width == 0u || height == 0u ||
        mips == nullptr || mipCount == 0u)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    const SDL_GPUTextureFormat gpuFmt =
        MapCompressedFormat(internalFormat, SDL_GPU_TEXTURETYPE_2D);
    if (gpuFmt == SDL_GPU_TEXTUREFORMAT_INVALID)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    const uint32_t baseW =
        (mips[0].paddedWidth > 0u) ? mips[0].paddedWidth : HDArray_AlignBlock4(width);
    const uint32_t baseH =
        (mips[0].paddedHeight > 0u) ? mips[0].paddedHeight : HDArray_AlignBlock4(height);

    uint32_t maxChainMips = 1u;
    uint32_t maxDim = (baseW > baseH) ? baseW : baseH;
    while (maxDim > 1u)
    {
        maxDim >>= 1u;
        ++maxChainMips;
    }

    uint32_t validMips = 0u;
    for (uint32_t m = 0; m < mipCount && validMips < maxChainMips; ++m)
    {
        if (mips[m].data == nullptr || mips[m].dataSize == 0u)
        {
            break;
        }
        ++validMips;
    }
    if (validMips == 0u)
    {
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = gpuFmt;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = baseW;
    info.height = baseH;
    info.layer_count_or_depth = 1;
    info.num_levels = validMips;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;

    SDL_GPUTexture *tex = SDL_CreateGPUTexture(s_gpu.device, &info);
    if (tex == nullptr)
    {
        Error(
            Renderer,
            "SDL_GPU: SDL_CreateGPUTexture(compressed %ux%u fmt=%d) failed: %s",
            baseW,
            baseH,
            (int)gpuFmt,
            SDL_GetError());
        return RENDER_TEXTUREHANDLE_INVALID;
    }

    TextureSlot slot = {};
    slot.texture = tex;
    slot.type = SDL_GPU_TEXTURETYPE_2D;
    slot.format = gpuFmt;
    slot.width = baseW;
    slot.height = baseH;
    slot.layers = 1;
    slot.mipLevels = validMips;
    slot.linearFilter = true;
    const texture_handle_t handle = AllocTextureSlot(slot);

    uint32_t mipW = baseW;
    uint32_t mipH = baseH;
    for (uint32_t m = 0; m < validMips; ++m)
    {
        const HDMipLevelUpload &mip = mips[m];
        uint32_t uploadW = (mip.paddedWidth > 0u) ? mip.paddedWidth : mipW;
        uint32_t uploadH = (mip.paddedHeight > 0u) ? mip.paddedHeight : mipH;
        if (uploadW > mipW)
        {
            uploadW = mipW;
        }
        if (uploadH > mipH)
        {
            uploadH = mipH;
        }
        EnqueueTextureUpload(
            handle, m, 0, 0, 0, uploadW, uploadH, mip.data, mip.dataSize, false);
        if (mipW > 1u)
        {
            mipW >>= 1u;
        }
        if (mipH > 1u)
        {
            mipH >>= 1u;
        }
    }

    return handle;
}

bool RenderGPUDevice_DestroyTexture(texture_handle_t texture)
{
    TextureSlot *slot = GetLiveTextureSlot(texture);
    if (slot == nullptr)
    {
        return false;
    }
    if (s_gpu.deferTextureDestroy && !s_gpu.shutdown)
    {
        s_gpu.retiredTextures.push_back(texture);
        return true;
    }
    if (s_gpu.device != nullptr && slot->texture != nullptr)
    {
        SDL_ReleaseGPUTexture(s_gpu.device, slot->texture);
    }
    slot->texture = nullptr;
    slot->alive = false;
    s_gpu.freeTextureSlots.push_back(texture);
    return true;
}

frame_buffer_t RenderGPUDevice_CreateFrameBuffer(
    uint32_t width, uint32_t height, TextureGPUFormat colorFormat, bool withDepthStencil)
{
    frame_buffer_t result = {};
    if (s_gpu.shutdown || s_gpu.device == nullptr || width == 0u || height == 0u)
    {
        return result;
    }

    const SDL_GPUTextureFormat gpuColorFmt =
        (colorFormat == TextureGPUFormat::TextureGPUFormat_RGBA16F)
            ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
            : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

    SDL_GPUTextureCreateInfo colorInfo = {};
    colorInfo.type = SDL_GPU_TEXTURETYPE_2D;
    colorInfo.format = gpuColorFmt;
    colorInfo.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    colorInfo.width = width;
    colorInfo.height = height;
    colorInfo.layer_count_or_depth = 1;
    colorInfo.num_levels = 1;
    colorInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;

    SDL_GPUTexture *colorTex = SDL_CreateGPUTexture(s_gpu.device, &colorInfo);
    if (colorTex == nullptr)
    {
        Error(
            Renderer,
            "SDL_GPU: failed to create FBO color texture (%ux%u): %s",
            width,
            height,
            SDL_GetError());
        return result;
    }

    SDL_GPUTexture *dsTex = nullptr;
    if (withDepthStencil)
    {
        SDL_GPUTextureCreateInfo dsInfo = {};
        dsInfo.type = SDL_GPU_TEXTURETYPE_2D;
        dsInfo.format = s_gpu.depthStencilFormat;
        dsInfo.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        dsInfo.width = width;
        dsInfo.height = height;
        dsInfo.layer_count_or_depth = 1;
        dsInfo.num_levels = 1;
        dsInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
        dsTex = SDL_CreateGPUTexture(s_gpu.device, &dsInfo);
        if (dsTex == nullptr)
        {
            SDL_ReleaseGPUTexture(s_gpu.device, colorTex);
            Error(
                Renderer,
                "SDL_GPU: failed to create FBO depth-stencil texture (%ux%u): %s",
                width,
                height,
                SDL_GetError());
            return result;
        }
    }

    TextureSlot texSlot = {};
    texSlot.texture = colorTex;
    texSlot.type = SDL_GPU_TEXTURETYPE_2D;
    texSlot.format = gpuColorFmt;
    texSlot.width = width;
    texSlot.height = height;
    texSlot.layers = 1;
    texSlot.mipLevels = 1;
    texSlot.linearFilter = (colorFormat == TextureGPUFormat::TextureGPUFormat_RGBA16F);
    texSlot.isRenderTarget = true;
    const texture_handle_t texHandle = AllocTextureSlot(texSlot);

    if (s_gpu.framebuffers.empty())
    {
        s_gpu.framebuffers.push_back(FramebufferSlot{}); // slot 0 unused (default swapchain)
    }
    uint32_t fbIdx = 0u;
    if (!s_gpu.freeFramebufferSlots.empty())
    {
        fbIdx = s_gpu.freeFramebufferSlots.back();
        s_gpu.freeFramebufferSlots.pop_back();
    }
    else
    {
        fbIdx = uint32_t(s_gpu.framebuffers.size());
        s_gpu.framebuffers.push_back(FramebufferSlot{});
    }

    FramebufferSlot &fb = s_gpu.framebuffers[fbIdx];
    fb.colorTexHandle = texHandle;
    fb.depthStencilTexture = dsTex;
    fb.colorFormat = gpuColorFmt;
    fb.width = width;
    fb.height = height;
    fb.hasDepthStencil = withDepthStencil;
    fb.alive = true;

    result.texture = texHandle;
    result.handle = fbIdx;
    result.depthStencilRbo = withDepthStencil ? fbIdx : RENDER_RENDERBUFFER_INVALID;
    return result;
}

bool RenderGPUDevice_DestroyFrameBuffer(frame_buffer_t fb)
{
    if (fb.handle == RENDER_FRAMEBUFFER_INVALID || fb.handle == 0u ||
        fb.handle >= s_gpu.framebuffers.size())
    {
        return false;
    }
    FramebufferSlot &slot = s_gpu.framebuffers[fb.handle];
    if (!slot.alive)
    {
        return false;
    }
    if (s_gpu.device != nullptr && slot.depthStencilTexture != nullptr)
    {
        SDL_ReleaseGPUTexture(s_gpu.device, slot.depthStencilTexture);
    }
    slot.depthStencilTexture = nullptr;
    if (slot.colorTexHandle != RENDER_TEXTUREHANDLE_INVALID)
    {
        RenderGPUDevice_DestroyTexture(slot.colorTexHandle);
        slot.colorTexHandle = RENDER_TEXTUREHANDLE_INVALID;
    }
    slot.alive = false;
    s_gpu.freeFramebufferSlots.push_back(fb.handle);
    return true;
}

texture_handle_t RenderGPUDevice_ArtArrayTexture()
{
    return s_gpu.artArrayHandle;
}

void RenderGPUDevice_ArtArrayRelease(int layer)
{
    if (layer < 0 || uint32_t(layer) >= s_gpu.artArrayUsed)
    {
        return;
    }
    s_gpu.artArrayFree.push_back(layer);
}

RenderArrayPlacement RenderGPUDevice_ArtArrayPlace(
    texture_handle_t srcTexture, uint32_t width, uint32_t height)
{
    RenderArrayPlacement place = {};
    place.layer = -1;
    place.texture = srcTexture;
    place.u = 1.0f;
    place.v = 1.0f;

    if (s_gpu.artArrayDisabled || ArtArrayOffByEnv() || s_gpu.shutdown || s_gpu.device == nullptr ||
        width == 0u || height == 0u || width > GPUDeviceState::kStockArtLayerSize ||
        height > GPUDeviceState::kStockArtLayerSize)
    {
        return place;
    }

    TextureSlot *srcSlot = GetLiveTextureSlot(srcTexture);
    if (srcSlot == nullptr || srcSlot->type != SDL_GPU_TEXTURETYPE_2D ||
        srcSlot->format != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)
    {
        return place;
    }

    if (s_gpu.artArrayHandle == RENDER_TEXTUREHANDLE_INVALID)
    {
        uint32_t initialLayers = GPUDeviceState::kStockArtInitialLayers;
        const char *envLayers = getenv("XUO_ART_ARRAY_LAYERS");
        if (envLayers != nullptr && atoi(envLayers) > 0)
        {
            initialLayers = uint32_t(atoi(envLayers));
        }
        if (initialLayers > GPUDeviceState::kStockArtMaxLayers)
        {
            initialLayers = GPUDeviceState::kStockArtMaxLayers;
        }

        SDL_GPUTextureCreateInfo info = {};
        info.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        info.width = GPUDeviceState::kStockArtLayerSize;
        info.height = GPUDeviceState::kStockArtLayerSize;
        info.layer_count_or_depth = initialLayers;
        info.num_levels = 1;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;

        SDL_GPUTexture *arrTex = SDL_CreateGPUTexture(s_gpu.device, &info);
        if (arrTex == nullptr)
        {
            s_gpu.artArrayDisabled = true;
            Warning(Renderer, "SDL_GPU: stock art array allocation failed: %s", SDL_GetError());
            return place;
        }

        TextureSlot slot = {};
        slot.texture = arrTex;
        slot.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
        slot.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        slot.width = GPUDeviceState::kStockArtLayerSize;
        slot.height = GPUDeviceState::kStockArtLayerSize;
        slot.layers = initialLayers;
        slot.mipLevels = 1;
        slot.linearFilter = false;
        s_gpu.artArrayHandle = AllocTextureSlot(slot);
        s_gpu.artArrayCap = initialLayers;
        s_gpu.artArrayUsed = 0;
    }

    if (s_gpu.artArrayFree.empty() && s_gpu.artArrayUsed >= s_gpu.artArrayCap)
    {
        if (s_gpu.artArrayCap >= GPUDeviceState::kStockArtMaxLayers)
        {
            return place;
        }

        const uint32_t newCap =
            std::min(s_gpu.artArrayCap * 2u, GPUDeviceState::kStockArtMaxLayers);
        SDL_GPUTextureCreateInfo info = {};
        info.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        info.width = GPUDeviceState::kStockArtLayerSize;
        info.height = GPUDeviceState::kStockArtLayerSize;
        info.layer_count_or_depth = newCap;
        info.num_levels = 1;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;

        SDL_GPUTexture *newTex = SDL_CreateGPUTexture(s_gpu.device, &info);
        if (newTex == nullptr)
        {
            s_gpu.artArrayDisabled = true;
            return place;
        }

        TextureSlot slot = {};
        slot.texture = newTex;
        slot.type = SDL_GPU_TEXTURETYPE_2D_ARRAY;
        slot.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        slot.width = GPUDeviceState::kStockArtLayerSize;
        slot.height = GPUDeviceState::kStockArtLayerSize;
        slot.layers = newCap;
        slot.mipLevels = 1;
        slot.linearFilter = false;
        const texture_handle_t newHandle = AllocTextureSlot(slot);

        for (uint32_t l = 0; l < s_gpu.artArrayUsed; ++l)
        {
            EnqueueTextureCopy(
                s_gpu.artArrayHandle,
                l,
                newHandle,
                l,
                GPUDeviceState::kStockArtLayerSize,
                GPUDeviceState::kStockArtLayerSize,
                1u);
        }

        s_gpu.retiredTextures.push_back(s_gpu.artArrayHandle);
        s_gpu.artArrayHandle = newHandle;
        s_gpu.artArrayCap = newCap;
        if (ArtArrayLogEnabled())
        {
            fprintf(
                stderr,
                "[artarray-gpu] grow cap=%u used=%u\n",
                (unsigned int)s_gpu.artArrayCap,
                (unsigned int)s_gpu.artArrayUsed);
        }
    }

    int layer = -1;
    if (!s_gpu.artArrayFree.empty())
    {
        layer = s_gpu.artArrayFree.back();
        s_gpu.artArrayFree.pop_back();
    }
    else
    {
        layer = int(s_gpu.artArrayUsed++);
    }

    EnqueueTextureCopy(srcTexture, 0, s_gpu.artArrayHandle, uint32_t(layer), width, height, 1u);

    // Clear 1px transparent border around (width, height) in copy pass for rim-lighting safety
    if (width < GPUDeviceState::kStockArtLayerSize || height < GPUDeviceState::kStockArtLayerSize)
    {
        static const uint32_t kZeroRow[GPUDeviceState::kStockArtLayerSize] = {};
        const uint32_t borderW =
            (width < GPUDeviceState::kStockArtLayerSize) ? (width + 1u)
                                                         : GPUDeviceState::kStockArtLayerSize;
        const uint32_t borderH =
            (height < GPUDeviceState::kStockArtLayerSize) ? (height + 1u)
                                                          : GPUDeviceState::kStockArtLayerSize;
        if (width < GPUDeviceState::kStockArtLayerSize)
        {
            EnqueueTextureUpload(
                s_gpu.artArrayHandle,
                0,
                uint32_t(layer),
                width,
                0,
                1u,
                borderH,
                kZeroRow,
                borderH * 4u,
                false);
        }
        if (height < GPUDeviceState::kStockArtLayerSize)
        {
            EnqueueTextureUpload(
                s_gpu.artArrayHandle,
                0,
                uint32_t(layer),
                0,
                height,
                borderW,
                1u,
                kZeroRow,
                borderW * 4u,
                false);
        }
    }

    place.layer = layer;
    place.texture = s_gpu.artArrayHandle;
    place.u = float(width) / float(GPUDeviceState::kStockArtLayerSize);
    place.v = float(height) / float(GPUDeviceState::kStockArtLayerSize);
    return place;
}

void RenderGPUDevice_HDArraySetBudgetMode(HDArrayBudgetMode mode)
{
    s_gpu.hdModeEnvChecked = true;
    if (s_gpu.hdMode == mode)
    {
        return;
    }
    RenderGPUDevice_HDArrayShutdown();
    s_gpu.hdMode = mode;
}

HDArrayBudgetMode RenderGPUDevice_HDArrayGetBudgetMode()
{
    GPUHDArray_ApplyEnvModeIfUnset();
    return s_gpu.hdMode;
}

void RenderGPUDevice_HDArrayShutdown()
{
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        GPUHDTierBucket &b = s_gpu.hdBuckets[i];
        b.lru.InvalidateAll(GPUHDArray_OnOwnerEvict);
        b.lru.Reset();
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            if (b.arrays[ch] != RENDER_TEXTUREHANDLE_INVALID)
            {
                RenderGPUDevice_DestroyTexture(b.arrays[ch]);
                b.arrays[ch] = RENDER_TEXTUREHANDLE_INVALID;
            }
            b.formats[ch] = SDL_GPU_TEXTUREFORMAT_INVALID;
            b.glInternalFormats[ch] = 0u;
        }
        b.allocated = false;
        b.failed = false;
        b.bucketSize = 0;
        b.mipLevels = 1;
        b.layers = 0;
        b.allocatedVramBytes = 0;
    }
    s_gpu.hdTrackedArrayVramBytes = 0;
}

void RenderGPUDevice_HDArrayGetTelemetry(HDArrayTelemetry *outTelemetry)
{
    if (outTelemetry == nullptr)
    {
        return;
    }
    GPUHDArray_ApplyEnvModeIfUnset();
    HDArrayTelemetry t = {};
    t.mode = s_gpu.hdMode;
    t.maxArrayLayers = s_gpu.hdMaxArrayLayers;
    t.standaloneFallbacks = s_gpu.hdStandaloneFallbacks;
    t.trackedArrayVramBytes = s_gpu.hdTrackedArrayVramBytes;
    t.trackedStandaloneVramBytes = s_gpu.hdTrackedStandaloneVramBytes;
    t.hardVramCapBytes = HDArray_ActiveHardVramCapBytes(s_gpu.hdMode);
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        const GPUHDTierBucket &b = s_gpu.hdBuckets[i];
        if (b.allocated)
        {
            t.allocatedTiersMask |= (1u << i);
            t.tierCapacity[i] = b.layers;
            t.tierActive[i] = b.lru.ActiveCount();
            t.evictions += b.lru.Evictions();
            t.sameFramePinSkips += b.lru.SameFramePinSkips();
        }
    }
    *outTelemetry = t;
}

bool RenderGPUDevice_IsArtArrayTexture(texture_handle_t tex)
{
    if (tex == RENDER_TEXTUREHANDLE_INVALID || tex == 0u)
    {
        return false;
    }
    if (tex == s_gpu.artArrayHandle)
    {
        return true;
    }
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        if (s_gpu.hdBuckets[i].allocated &&
            s_gpu.hdBuckets[i].arrays[HDArrayChannel_Albedo] == tex)
        {
            return true;
        }
    }
    return false;
}

void RenderGPUDevice_GetPairedMaterialArrays(
    texture_handle_t albedoArray,
    texture_handle_t &outNormalArray,
    texture_handle_t &outEmissiveArray)
{
    outNormalArray = RENDER_TEXTUREHANDLE_INVALID;
    outEmissiveArray = RENDER_TEXTUREHANDLE_INVALID;
    if (albedoArray == RENDER_TEXTUREHANDLE_INVALID || albedoArray == 0u)
    {
        return;
    }
    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        const GPUHDTierBucket &b = s_gpu.hdBuckets[i];
        if (b.allocated && b.arrays[HDArrayChannel_Albedo] == albedoArray)
        {
            outNormalArray = b.arrays[HDArrayChannel_Normal];
            outEmissiveArray = b.arrays[HDArrayChannel_Emissive];
            return;
        }
    }
}

HDArrayPlacement RenderGPUDevice_HDArrayUpload(
    CRenderTexture *owner, const HDArrayUploadDesc &desc)
{
    HDArrayPlacement place = {};
    place.usedStandaloneFallback = true;

    if (owner == nullptr || s_gpu.shutdown || s_gpu.device == nullptr || ArtArrayOffByEnv() ||
        desc.physicalWidth == 0u || desc.physicalHeight == 0u || desc.mipCount == 0u ||
        desc.albedoMips == nullptr || desc.albedoMips[0].data == nullptr)
    {
        s_gpu.hdStandaloneFallbacks++;
        return place;
    }

    const int8_t tier = HDArray_SelectTierForSize(desc.physicalWidth, desc.physicalHeight);
    if (tier == HDArrayTier_Invalid)
    {
        s_gpu.hdStandaloneFallbacks++;
        return place;
    }

    const uint32_t desiredFormats[HDArrayChannel_Count] = {
        desc.internalFormatAlbedo,
        desc.internalFormatNormal,
        desc.internalFormatEmissive,
    };
    if (!GPUHDArray_AllocateTier(tier, desc.compressed, desiredFormats))
    {
        s_gpu.hdStandaloneFallbacks++;
        return place;
    }

    GPUHDTierBucket &bucket = s_gpu.hdBuckets[tier];
    const HDMipLevelUpload *channelMips[HDArrayChannel_Count] = {
        desc.albedoMips,
        desc.normalMips,
        desc.emissiveMips,
    };

    if (bucket.compressed)
    {
        const uint32_t providedLevels =
            (desc.mipCount < bucket.mipLevels) ? desc.mipCount : bucket.mipLevels;
        for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
        {
            const HDMipLevelUpload *mips = channelMips[ch];
            if (mips == nullptr || mips[0].data == nullptr)
            {
                continue;
            }
            uint32_t bucketMipDim = bucket.bucketSize;
            for (uint32_t m = 0; m < providedLevels; ++m)
            {
                const HDMipLevelUpload &mip = mips[m];
                uint32_t uploadW = 0;
                uint32_t uploadH = 0;
                HDArray_CalcCompressedMipUploadRect(
                    (mip.paddedWidth > 0u) ? mip.paddedWidth : mip.width,
                    (mip.paddedHeight > 0u) ? mip.paddedHeight : mip.height,
                    bucketMipDim,
                    uploadW,
                    uploadH);
                // Both BC3 and ASTC 4x4 are 16 bytes per 4x4 block.
                const uint64_t expectedBytes = HDArray_CalcBC3LevelBytes(uploadW, uploadH);
                if (mip.data == nullptr || uint64_t(mip.dataSize) != expectedBytes)
                {
                    s_gpu.hdStandaloneFallbacks++;
                    return place;
                }
                if (bucketMipDim > 1u)
                {
                    bucketMipDim >>= 1u;
                }
            }
        }
    }

    int layer = -1;
    uint32_t generation = 0;
    bool evicted = false;
    if (!bucket.lru.AllocateOrEvict(
            owner, s_gpu.hdCurrentFrameId, GPUHDArray_OnOwnerEvict, layer, generation, evicted))
    {
        s_gpu.hdStandaloneFallbacks++;
        return place;
    }

    const HDArrayBlockPadding pad =
        HDArray_ComputeBlockPadding(desc.physicalWidth, desc.physicalHeight, bucket.bucketSize);

    for (int ch = 0; ch < HDArrayChannel_Count; ++ch)
    {
        const HDArrayChannel channel = HDArrayChannel(ch);
        const HDMipLevelUpload *mips = channelMips[ch];
        const bool hasChannelData = (mips != nullptr && mips[0].data != nullptr);
        const texture_handle_t arrHandle = bucket.arrays[ch];

        if (bucket.compressed)
        {
            const uint32_t providedLevels =
                hasChannelData
                    ? ((desc.mipCount < bucket.mipLevels) ? desc.mipCount : bucket.mipLevels)
                    : 0u;
            uint32_t bucketMipDim = bucket.bucketSize;
            uint32_t mipW = desc.physicalWidth;
            uint32_t mipH = desc.physicalHeight;
            for (uint32_t m = 0; m < bucket.mipLevels; ++m)
            {
                if (m < providedLevels)
                {
                    const HDMipLevelUpload &mip = mips[m];
                    uint32_t uploadW = 0;
                    uint32_t uploadH = 0;
                    HDArray_CalcCompressedMipUploadRect(
                        (mip.paddedWidth > 0u) ? mip.paddedWidth : mip.width,
                        (mip.paddedHeight > 0u) ? mip.paddedHeight : mip.height,
                        bucketMipDim,
                        uploadW,
                        uploadH);
                    EnqueueTextureUpload(
                        arrHandle,
                        m,
                        uint32_t(layer),
                        0,
                        0,
                        uploadW,
                        uploadH,
                        mip.data,
                        mip.dataSize,
                        false);
                }
                else
                {
                    uint32_t uploadW = 0;
                    uint32_t uploadH = 0;
                    HDArray_CalcCompressedMipUploadRect(mipW, mipH, bucketMipDim, uploadW, uploadH);
                    const uint64_t byteCount = HDArray_CalcBC3LevelBytes(uploadW, uploadH);
                    const size_t numBlocks = size_t(byteCount / 16ULL);
                    uint8_t block[16];
                    if (IsASTCFormat(bucket.formats[ch]))
                    {
                        MakeNeutralASTC4x4Block(channel, block);
                    }
                    else
                    {
                        HDArray_MakeNeutralBC3Block(channel, block);
                    }
                    std::vector<uint8_t> buf(size_t(byteCount), 0u);
                    for (size_t b = 0; b < numBlocks; ++b)
                    {
                        memcpy(buf.data() + b * 16u, block, 16u);
                    }
                    EnqueueTextureUpload(
                        arrHandle,
                        m,
                        uint32_t(layer),
                        0,
                        0,
                        uploadW,
                        uploadH,
                        buf.data(),
                        uint32_t(byteCount),
                        false);
                }

                if (bucketMipDim > 1u)
                {
                    bucketMipDim >>= 1u;
                }
                if (mipW > 1u)
                {
                    mipW >>= 1u;
                }
                if (mipH > 1u)
                {
                    mipH >>= 1u;
                }
            }
        }
        else
        {
            const uint32_t srcW = desc.physicalWidth;
            const uint32_t srcH = desc.physicalHeight;
            uint32_t dstW = 0;
            uint32_t dstH = 0;
            HDArray_CalcUncompressedGutterRect(srcW, srcH, bucket.bucketSize, dstW, dstH);

            if (!hasChannelData)
            {
                const uint32_t fillPixel = HDArray_NeutralRgba8Pixel(channel);
                std::vector<uint32_t> neutral(size_t(dstW) * size_t(dstH), fillPixel);
                EnqueueTextureUpload(
                    arrHandle,
                    0,
                    uint32_t(layer),
                    0,
                    0,
                    dstW,
                    dstH,
                    neutral.data(),
                    uint32_t(neutral.size() * 4u),
                    false);
            }
            else if (dstW == srcW && dstH == srcH)
            {
                EnqueueTextureUpload(
                    arrHandle,
                    0,
                    uint32_t(layer),
                    0,
                    0,
                    srcW,
                    srcH,
                    mips[0].data,
                    srcW * srcH * 4u,
                    false);
            }
            else
            {
                std::vector<uint32_t> padded(size_t(dstW) * size_t(dstH), 0u);
                const auto *src = static_cast<const uint32_t *>(mips[0].data);
                for (uint32_t y = 0; y < dstH; ++y)
                {
                    const uint32_t sy = (y < srcH) ? y : (srcH - 1u);
                    const uint32_t *srcRow = src + size_t(sy) * size_t(srcW);
                    uint32_t *dstRow = padded.data() + size_t(y) * size_t(dstW);
                    for (uint32_t x = 0; x < dstW; ++x)
                    {
                        const uint32_t sx = (x < srcW) ? x : (srcW - 1u);
                        dstRow[x] = srcRow[sx];
                    }
                }
                EnqueueTextureUpload(
                    arrHandle,
                    0,
                    uint32_t(layer),
                    0,
                    0,
                    dstW,
                    dstH,
                    padded.data(),
                    uint32_t(padded.size() * 4u),
                    false);
            }
        }
    }

    place.tier = tier;
    place.layer = layer;
    place.generation = generation;
    place.albedoArray = bucket.arrays[HDArrayChannel_Albedo];
    place.normalArray = bucket.arrays[HDArrayChannel_Normal];
    place.emissiveArray = bucket.arrays[HDArrayChannel_Emissive];
    place.artU = pad.artU;
    place.artV = pad.artV;
    place.usedStandaloneFallback = false;
    return place;
}

void RenderGPUDevice_HDArrayTouch(
    int8_t tier, int layer, CRenderTexture *owner, uint32_t generation)
{
    if (tier < 0 || tier >= HDArrayTier_Count || !s_gpu.hdBuckets[tier].allocated)
    {
        return;
    }
    s_gpu.hdBuckets[tier].lru.Touch(layer, owner, generation, s_gpu.hdCurrentFrameId);
}

void RenderGPUDevice_HDArrayRelease(
    int8_t tier, int layer, CRenderTexture *owner, uint32_t generation)
{
    if (tier < 0 || tier >= HDArrayTier_Count || !s_gpu.hdBuckets[tier].allocated)
    {
        return;
    }
    s_gpu.hdBuckets[tier].lru.Release(layer, owner, generation);
}

void RenderGPUDevice_HDTrackStandaloneVram(int64_t deltaBytes)
{
    if (deltaBytes >= 0)
    {
        s_gpu.hdTrackedStandaloneVramBytes += uint64_t(deltaBytes);
    }
    else
    {
        const uint64_t sub = uint64_t(-deltaBytes);
        s_gpu.hdTrackedStandaloneVramBytes =
            (s_gpu.hdTrackedStandaloneVramBytes > sub)
                ? (s_gpu.hdTrackedStandaloneVramBytes - sub)
                : 0ULL;
    }
}

bool RenderGPUDevice_HDArrayCanAllocateVram(uint64_t neededBytes)
{
    GPUHDArray_ApplyEnvModeIfUnset();
    const uint64_t cap = HDArray_ActiveHardVramCapBytes(s_gpu.hdMode);
    const uint64_t used = s_gpu.hdTrackedArrayVramBytes + s_gpu.hdTrackedStandaloneVramBytes;
    return used <= cap && neededBytes <= (cap - used);
}

bool RenderGPUDevice_HasPendingCopies()
{
    return !s_gpu.pendingUploads.empty() || !s_gpu.pendingCopies.empty();
}

void RenderGPUDevice_FlushPendingCopies(SDL_GPUCopyPass *copyPass)
{
    if (copyPass == nullptr || s_gpu.device == nullptr)
    {
        return;
    }

    if (!s_gpu.pendingUploads.empty() && !s_gpu.uploadStagingBytes.empty())
    {
        const uint32_t needed = uint32_t(s_gpu.uploadStagingBytes.size());
        if (s_gpu.texTransferCapacity < needed || s_gpu.texTransferBuffer == nullptr)
        {
            uint32_t newCap =
                (s_gpu.texTransferCapacity > 0u) ? s_gpu.texTransferCapacity : (2u * 1024u * 1024u);
            while (newCap < needed)
            {
                if (newCap > (UINT32_MAX / 2u))
                {
                    newCap = needed;
                    break;
                }
                newCap *= 2u;
            }
            SDL_GPUTransferBufferCreateInfo xferInfo = {};
            xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            xferInfo.size = newCap;
            SDL_GPUTransferBuffer *newXfer = SDL_CreateGPUTransferBuffer(s_gpu.device, &xferInfo);
            if (newXfer != nullptr)
            {
                if (s_gpu.texTransferBuffer != nullptr)
                {
                    SDL_ReleaseGPUTransferBuffer(s_gpu.device, s_gpu.texTransferBuffer);
                }
                s_gpu.texTransferBuffer = newXfer;
                s_gpu.texTransferCapacity = newCap;
            }
            else
            {
                Error(
                    Renderer,
                    "SDL_GPU: SDL_CreateGPUTransferBuffer(tex staging %u bytes) failed: %s",
                    newCap,
                    SDL_GetError());
            }
        }

        if (s_gpu.texTransferBuffer != nullptr && s_gpu.texTransferCapacity >= needed)
        {
            void *mapped = SDL_MapGPUTransferBuffer(s_gpu.device, s_gpu.texTransferBuffer, true);
            if (mapped != nullptr)
            {
                memcpy(mapped, s_gpu.uploadStagingBytes.data(), needed);
                SDL_UnmapGPUTransferBuffer(s_gpu.device, s_gpu.texTransferBuffer);

                for (size_t i = 0; i < s_gpu.pendingUploads.size(); ++i)
                {
                    const PendingTextureUpload &u = s_gpu.pendingUploads[i];
                    TextureSlot *slot = GetLiveTextureSlot(u.handle);
                    if (slot == nullptr || slot->generation != u.generation ||
                        slot->texture == nullptr)
                    {
                        continue; // Texture destroyed before copy pass ran
                    }

                    SDL_GPUTextureTransferInfo src = {};
                    src.transfer_buffer = s_gpu.texTransferBuffer;
                    src.offset = u.dataOffset;
                    src.pixels_per_row = 0;
                    src.rows_per_layer = 0;

                    SDL_GPUTextureRegion dst = {};
                    dst.texture = slot->texture;
                    dst.mip_level = u.mipLevel;
                    dst.layer = u.layer;
                    dst.x = u.x;
                    dst.y = u.y;
                    dst.z = 0;
                    dst.w = u.w;
                    dst.h = u.h;
                    dst.d = 1;

                    SDL_UploadToGPUTexture(copyPass, &src, &dst, u.cycle);
                }
            }
            else
            {
                Error(
                    Renderer,
                    "SDL_GPU: SDL_MapGPUTransferBuffer(tex staging %u bytes) failed: %s",
                    needed,
                    SDL_GetError());
            }
        }
    }

    for (size_t i = 0; i < s_gpu.pendingCopies.size(); ++i)
    {
        const PendingTextureCopy &cp = s_gpu.pendingCopies[i];
        TextureSlot *srcSlot = GetLiveTextureSlot(cp.srcHandle);
        TextureSlot *dstSlot = GetLiveTextureSlot(cp.dstHandle);
        if (srcSlot == nullptr || dstSlot == nullptr || srcSlot->generation != cp.srcGeneration ||
            dstSlot->generation != cp.dstGeneration || srcSlot->texture == nullptr ||
            dstSlot->texture == nullptr)
        {
            continue;
        }

        SDL_GPUTextureLocation srcLoc = {};
        srcLoc.texture = srcSlot->texture;
        srcLoc.mip_level = 0;
        srcLoc.layer = cp.srcLayer;
        srcLoc.x = 0;
        srcLoc.y = 0;
        srcLoc.z = 0;

        SDL_GPUTextureLocation dstLoc = {};
        dstLoc.texture = dstSlot->texture;
        dstLoc.mip_level = 0;
        dstLoc.layer = cp.dstLayer;
        dstLoc.x = 0;
        dstLoc.y = 0;
        dstLoc.z = 0;

        SDL_CopyGPUTextureToTexture(copyPass, &srcLoc, &dstLoc, cp.w, cp.h, cp.d, false);
    }

    s_gpu.uploadStagingBytes.clear();
    s_gpu.pendingUploads.clear();
    s_gpu.pendingCopies.clear();
}

SDL_GPUBuffer *RenderGPUDevice_UploadFrameVertices(
    SDL_GPUCopyPass *copyPass, const void *data, uint32_t byteSize)
{
    if (copyPass == nullptr || s_gpu.device == nullptr || data == nullptr || byteSize == 0u)
    {
        return nullptr;
    }
    if (!s_gpu.vertexRing.EnsureCapacity(s_gpu.device, byteSize))
    {
        return nullptr;
    }

    void *mapped = SDL_MapGPUTransferBuffer(s_gpu.device, s_gpu.vertexRing.transferBuffer, true);
    if (mapped == nullptr)
    {
        return nullptr;
    }
    memcpy(mapped, data, byteSize);
    SDL_UnmapGPUTransferBuffer(s_gpu.device, s_gpu.vertexRing.transferBuffer);

    SDL_GPUTransferBufferLocation src = {};
    src.transfer_buffer = s_gpu.vertexRing.transferBuffer;
    src.offset = 0;

    SDL_GPUBufferRegion dst = {};
    dst.buffer = s_gpu.vertexRing.gpuBuffer;
    dst.offset = 0;
    dst.size = byteSize;

    SDL_UploadToGPUBuffer(copyPass, &src, &dst, true);
    g_frameStats.vertexUploads++;
    g_frameStats.bytesUploaded += byteSize;
    return s_gpu.vertexRing.gpuBuffer;
}

SDL_GPUBuffer *RenderGPUDevice_UploadFrameIndices(
    SDL_GPUCopyPass *copyPass, const void *data, uint32_t byteSize)
{
    if (copyPass == nullptr || s_gpu.device == nullptr || data == nullptr || byteSize == 0u)
    {
        return nullptr;
    }
    if (!s_gpu.indexRing.EnsureCapacity(s_gpu.device, byteSize))
    {
        return nullptr;
    }

    void *mapped = SDL_MapGPUTransferBuffer(s_gpu.device, s_gpu.indexRing.transferBuffer, true);
    if (mapped == nullptr)
    {
        return nullptr;
    }
    memcpy(mapped, data, byteSize);
    SDL_UnmapGPUTransferBuffer(s_gpu.device, s_gpu.indexRing.transferBuffer);

    SDL_GPUTransferBufferLocation src = {};
    src.transfer_buffer = s_gpu.indexRing.transferBuffer;
    src.offset = 0;

    SDL_GPUBufferRegion dst = {};
    dst.buffer = s_gpu.indexRing.gpuBuffer;
    dst.offset = 0;
    dst.size = byteSize;

    SDL_UploadToGPUBuffer(copyPass, &src, &dst, true);
    return s_gpu.indexRing.gpuBuffer;
}

void RenderGPUDevice_AddSwapWaitMs(double ms)
{
    s_gpu.swapWaitMs += ms;
}

double RenderGPUDevice_ConsumeSwapWaitMs()
{
    const double ms = s_gpu.swapWaitMs;
    s_gpu.swapWaitMs = 0.0;
    return ms;
}
