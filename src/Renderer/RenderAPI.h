// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Everton Fernando Patitucci da Silva

#pragma once

#include <vector>
#include <external/gfx/gfx.h>

#if defined(USE_GL1)
// legacy GL1 frame entry points, formerly methods of the pre-migration
// engine class (removed by the renderer migration)
void Render_GL1BeginDraw();
void Render_GL1EndDraw();
void Render_GL1Uninstall();
#endif // #if defined(USE_GL1)

#include "../SDL_wrapper.h"


#if defined(USE_GL3)
#define OGL_DEBUGCONTEXT_ENABLED
#endif // #if defined(USE_GL)

#include "RenderTypes.h"
#include "RenderCommands.h"
#include "Debug/OGLDebugMarker.h"
extern RenderCmdList *g_renderCmdList;

// per-frame renderer statistics (instrumentation)
struct RenderFrameStats
{
    uint64_t drawCalls = 0;      // glDraw* issued
    uint64_t vertexUploads = 0;  // vertex data uploads to the GPU
    uint64_t bytesUploaded = 0;  // vertex bytes uploaded
    uint64_t textureBinds = 0;   // tracked texture binds that reached GL
    uint64_t stateChanges = 0;   // tracked state changes that reached GL
    uint64_t batchFlushes = 0;   // merged quad batches submitted
    uint64_t batchedQuads = 0;   // quads merged into batches
    // High-resolution frame-time aggregates over the reporting window
    uint32_t frameSamples = 0;   // number of frame samples recorded
    double frameAvgMs = 0.0;     // mean wall frame-to-frame period (ms)
    double frameP95Ms = 0.0;     // 95th percentile wall frame period (ms)
    double frameMaxMs = 0.0;     // maximum wall frame period (ms)
    double cpuFrameAvgMs = 0.0;  // mean active CPU frame work excl. sleep/swap wait (ms)
    double cpuFrameP95Ms = 0.0;  // 95th percentile active CPU frame work (ms)
    double cpuFrameMaxMs = 0.0;  // maximum active CPU frame work (ms)
    // Optional GPU timer query aggregates (populated when XUO_GPU_TIMER=1)
    uint32_t gpuSamples = 0;     // number of completed non-blocking GPU timer samples
    double gpuFrameAvgMs = 0.0;  // mean GPU frame time (ms)
    double gpuFrameP95Ms = 0.0;  // 95th percentile GPU frame time (ms)
    double gpuFrameMaxMs = 0.0;  // maximum GPU frame time (ms)
    double gpuLastFrameMs = 0.0; // most recent completed GPU frame time (ms)
};

extern RenderFrameStats g_frameStats;
void Render_GetFrameStats(RenderFrameStats *stats);
void Render_ResetFrameStats();
#if defined(USE_GL3) || defined(USE_GLES)
void Render_RecordWallFrameMs(double frameMs);
void Render_RecordCpuFrameMs(double cpuMs);
double Render_ConsumeSwapWaitMs();
void Render_PopulateCpuFrameStats(RenderFrameStats *stats);
void Render_ResetCpuFrameStats();
bool Render_GpuTimerEnabled();
void Render_GpuTimerBeginFrame();
void Render_GpuTimerEndFrame();
void Render_PopulateGpuFrameStats(RenderFrameStats *stats);
void Render_ResetGpuFrameStats();
void RenderState_InvalidateCache();
bool Render_WarmUpShaderPipelines();
#endif

// Frame debug dumping
void RenderDebug_EnableDump();
void RenderDebug_StartFrame();
void RenderDebug_EndFrame();
void RenderDebug_ProcessFrame(RenderCmdList *cmdList);

// TODO fix it
bool HACKRender_SetViewParams(const SetViewParamsCmd &cmd);
bool HACKRender_GetFrameBuffer(RenderCmdList *cmdList, frame_buffer_t *currFb);

bool Render_Init(SDL_Window *window);
void Render_Shutdown();
void Render_SwapBuffers();

RenderState Render_DefaultState();
void Render_ResetCmdList(RenderCmdList *cmdList, RenderState state);

bool Render_CreateShaderPipeline(
    const char *vertexShaderSource, const char *fragmentShaderSource, ShaderPipeline *pipeline);
bool Render_DestroyShaderPipeline(ShaderPipeline *pipeline);
uint32_t Render_GetUniformId(ShaderPipeline *pipeline, const char *uniform);

texture_handle_t Render_CreateTexture2D(
    uint32_t width,
    uint32_t height,
    TextureGPUFormat gpuFormat,
    void *pixels,
    TextureFormat pixelsFormat);
bool Render_DestroyTexture(texture_handle_t texture);

frame_buffer_t Render_CreateFrameBuffer(uint32_t width, uint32_t height);
#if defined(USE_GL3) || defined(USE_GLES)
frame_buffer_t Render_CreateFrameBuffer(
    uint32_t width,
    uint32_t height,
    TextureGPUFormat colorFormat,
    bool withDepthStencil = false);
#endif
bool Render_DestroyFrameBuffer(frame_buffer_t fb);

void Render_PushScissor(int x, int y, uint32_t w, uint32_t h);
void Render_PopScissor();

//!Install the provider that offsets scissor boxes authored while a gump pass is
//!active. The gump layer owns the coordinate-space knowledge (see
//!CGump::GetDrawOriginOffset) and the renderer applies it to every push, so a
//!gump draw call site cannot clip into the wrong space by forgetting it.
//!The provider adds to *x / *y in place; pass nullptr to disable.
void Render_SetScissorOriginProvider(void (*provider)(int *x, int *y));

//#if defined(USE_GL3) || defined(USE_GLES)
// GL3/GLES helpers for draw mode (replaces shader pipeline system in GL2)
//void Render_SetDrawMode(int drawMode);
//int Render_GetDrawMode();
//#endif

bool RenderAdd_SetTexture(RenderCmdList *cmdList, const SetTextureCmd &cmd);
bool RenderAdd_SetFrameBuffer(RenderCmdList *cmdList, const SetFrameBufferCmd &cmd);
bool RenderAdd_DrawQuad(RenderCmdList *cmdList, const DrawQuadCmd &cmd);
bool RenderAdd_DrawRotatedQuad(RenderCmdList *cmdList, const DrawRotatedQuadCmd &cmd);
bool RenderAdd_DrawCharacterSitting(RenderCmdList *cmdList, const DrawCharacterSittingCmd &cmd);
bool RenderAdd_DrawLandTile(RenderCmdList *cmdList, const DrawLandTileCmd &cmd);
bool RenderAdd_DrawShadow(RenderCmdList *cmdList, const DrawShadowCmd &cmd);
bool RenderAdd_DrawCircle(RenderCmdList *cmdList, const DrawCircleCmd &cmd);
bool RenderAdd_DrawUntexturedQuad(RenderCmdList *cmdList, const DrawUntexturedQuadCmd &cmd);
bool RenderAdd_DrawLine(RenderCmdList *cmdList, const DrawLineCmd &cmd);

bool RenderAdd_SetAlphaTest(RenderCmdList *cmdList, const AlphaTestCmd &cmd);
bool RenderAdd_DisableAlphaTest(RenderCmdList *cmdList);
bool RenderAdd_SetDrawMode(RenderCmdList *cmdList, const SetDrawModeCmd &cmd);
bool RenderAdd_SetBlend(RenderCmdList *cmdList, const BlendStateCmd &cmd);
bool RenderAdd_DisableBlend(RenderCmdList *cmdList);
bool RenderAdd_SetStencil(RenderCmdList *cmdList, const StencilStateCmd &cmd);
bool RenderAdd_DisableStencil(RenderCmdList *cmdList);
bool RenderAdd_EnableStencil(RenderCmdList *cmdList);
bool RenderAdd_SetDepth(RenderCmdList *cmdList, const DepthStateCmd &cmd);
bool RenderAdd_DisableDepth(RenderCmdList *cmdList);
bool RenderAdd_EnableDepth(RenderCmdList *cmdList);
bool RenderAdd_SetDepthMask(RenderCmdList *cmdList, const DepthMaskCmd &cmd);
bool RenderAdd_CustomPass(RenderCmdList *cmdList, const CustomPassCmd &cmd);
bool RenderAdd_SetColorMask(RenderCmdList *cmdList, const SetColorMaskCmd &cmd);
bool RenderAdd_SetColor(RenderCmdList *cmdList, const SetColorCmd &cmd);
bool RenderAdd_SetClearColor(RenderCmdList *cmdList, const SetClearColorCmd &cmd);
bool RenderAdd_SetColorPalette(RenderCmdList *cmdList, const SetColorPaletteCmd &cmd);
bool RenderAdd_SetCircleTrans(RenderCmdList *cmdList, const SetCircleTransCmd &cmd);
texture_handle_t Render_ArtArrayTexture();
RenderArrayPlacement Render_ArtArrayPlace(texture_handle_t srcTexture, uint32_t width, uint32_t height);
// releases a layer whose sprite was destroyed (CRenderTexture::Clear); the layer
// is reused by the next placement so revisited areas don't grow the array
void Render_ArtArrayRelease(int layer);

// ---------------------------------------------------------------------------
// Phase 4 / MOD-031 (ADR-003): Strictly 3-Array Fixed-Capacity Tiered LRU
// HD Texture Array Buckets (128^2, 256^2, 512^2) + 4x4 Block Padding Math
// ---------------------------------------------------------------------------
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif
#ifndef GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT 0x8C4F
#endif

struct CRenderTexture;

enum HDArrayChannel : uint8_t
{
    HDArrayChannel_Albedo = 0,   // Unit 1: Albedo + Alpha
    HDArrayChannel_Normal = 1,   // Unit 2: _n tangent-space normal (DXT5nm / ASTC)
    HDArrayChannel_Emissive = 2, // Unit 3: _e emissive RGB + scalar roughness/AO in alpha
    HDArrayChannel_Count = 3,    // LOCKED strictly to 3 paired arrays (NO 4th _orm array!)
};

static_assert(
    HDArrayChannel_Count == 3,
    "ADR-003 locks HD arrays strictly to 3 maps: albedo, _n, _e");

enum HDArrayTier : int8_t
{
    HDArrayTier_Invalid = -1,
    HDArrayTier_128 = 0, // 128 x 128
    HDArrayTier_256 = 1, // 256 x 256
    HDArrayTier_512 = 2, // 512 x 512
    HDArrayTier_Count = 3,
};

enum HDArrayBudgetMode : uint8_t
{
    HDArrayBudgetMode_TierA_Compressed = 0,    // BC3/DXT5nm or ASTC 4x4, mipped (~1.07 GB)
    HDArrayBudgetMode_TierB_Compressed = 1,    // Downsized for Tier B + HD (704 MiB / ~738 MB mipped)
    HDArrayBudgetMode_TierA_RGBA8Fallback = 2, // Uncompressed RGBA8, base mip only (~1.01 GB)
};

static constexpr uint64_t HD_ARRAY_TIER_A_VRAM_CAP_BYTES = 1500000000ULL; // 1.5 GB hard ceiling
static constexpr uint64_t HD_ARRAY_TIER_B_VRAM_CAP_BYTES = 750000000ULL;  // ~738 MB mipped ceiling

struct HDArrayTierSpec
{
    uint32_t bucketSize = 0;
    uint32_t layers = 0;
    uint32_t mipLevels = 1;
    uint32_t bytesPerTexel = 1;
    bool compressed = true;
    uint64_t baseBytesPerArray = 0;
    uint64_t mippedBytesPerArray = 0;
};

struct HDArrayBudgetPlan
{
    HDArrayBudgetMode mode = HDArrayBudgetMode_TierA_Compressed;
    uint32_t maxArrayLayers = 2048;
    HDArrayTierSpec tiers[HDArrayTier_Count] = {};
    uint64_t totalBaseBytesAll3Arrays = 0;
    uint64_t totalMippedBytesAll3Arrays = 0;
    uint64_t hardVramCapBytes = HD_ARRAY_TIER_A_VRAM_CAP_BYTES;
};

struct HDArrayBlockPadding
{
    uint32_t unpaddedWidth = 0;
    uint32_t unpaddedHeight = 0;
    uint32_t paddedWidth = 0;
    uint32_t paddedHeight = 0;
    uint32_t bucketSize = 0;
    float uScalePadded = 1.0f; // unpaddedWidth / paddedWidth
    float vScalePadded = 1.0f; // unpaddedHeight / paddedHeight
    float artU = 1.0f;         // unpaddedWidth / bucketSize
    float artV = 1.0f;         // unpaddedHeight / bucketSize
};

struct HDMipLevelUpload
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t paddedWidth = 0;
    uint32_t paddedHeight = 0;
    const void *data = nullptr;
    uint32_t dataSize = 0;
};

struct HDArrayUploadDesc
{
    uint32_t logicalWidth = 0;
    uint32_t logicalHeight = 0;
    uint32_t physicalWidth = 0;
    uint32_t physicalHeight = 0;
    float texScale = 1.0f;
    bool compressed = false;
    uint32_t internalFormatAlbedo = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    uint32_t internalFormatNormal = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    uint32_t internalFormatEmissive = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    uint32_t mipCount = 1;
    const HDMipLevelUpload *albedoMips = nullptr;
    const HDMipLevelUpload *normalMips = nullptr;
    const HDMipLevelUpload *emissiveMips = nullptr;
};

struct HDArrayPlacement
{
    int8_t tier = HDArrayTier_Invalid;
    int layer = -1;
    uint32_t generation = 0;
    texture_handle_t albedoArray = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t normalArray = RENDER_TEXTUREHANDLE_INVALID;
    texture_handle_t emissiveArray = RENDER_TEXTUREHANDLE_INVALID;
    float artU = 1.0f;
    float artV = 1.0f;
    bool usedStandaloneFallback = false;
};

struct HDArrayTelemetry
{
    HDArrayBudgetMode mode = HDArrayBudgetMode_TierA_Compressed;
    uint32_t maxArrayLayers = 0;
    uint32_t allocatedTiersMask = 0;
    uint32_t tierCapacity[HDArrayTier_Count] = { 0, 0, 0 };
    uint32_t tierActive[HDArrayTier_Count] = { 0, 0, 0 };
    uint64_t evictions = 0;
    uint64_t sameFramePinSkips = 0;
    uint64_t standaloneFallbacks = 0;
    uint64_t trackedArrayVramBytes = 0;
    uint64_t trackedStandaloneVramBytes = 0;
    uint64_t hardVramCapBytes = HD_ARRAY_TIER_A_VRAM_CAP_BYTES;
};

// Pure C++14 HD bucket math & LRU policy helpers (usable directly in renderer & L1 tests)
inline uint32_t HDArray_BucketSizeForTier(int8_t tier)
{
    static const uint32_t kSizes[HDArrayTier_Count] = { 128u, 256u, 512u };
    return (tier >= 0 && tier < HDArrayTier_Count) ? kSizes[tier] : 0u;
}

inline int8_t HDArray_SelectTierForSize(uint32_t physicalWidth, uint32_t physicalHeight)
{
    if (physicalWidth == 0u || physicalHeight == 0u)
    {
        return HDArrayTier_Invalid;
    }
    const uint32_t maxDim = (physicalWidth > physicalHeight) ? physicalWidth : physicalHeight;
    if (maxDim <= 128u)
    {
        return HDArrayTier_128;
    }
    if (maxDim <= 256u)
    {
        return HDArrayTier_256;
    }
    if (maxDim <= 512u)
    {
        return HDArrayTier_512;
    }
    return HDArrayTier_Invalid; // > 512px -> standalone 2D fallback
}

inline uint32_t HDArray_AlignBlock4(uint32_t dim)
{
    return (dim == 0u) ? 0u : ((dim + 3u) & ~3u);
}

inline uint32_t HDArray_CalcMipCount(uint32_t size)
{
    uint32_t levels = 1u;
    while (size > 1u)
    {
        size >>= 1u;
        ++levels;
    }
    return levels;
}

inline uint64_t HDArray_CalcBC3LevelBytes(uint32_t width, uint32_t height)
{
    const uint64_t blocksX = (uint64_t(width) + 3ULL) / 4ULL;
    const uint64_t blocksY = (uint64_t(height) + 3ULL) / 4ULL;
    return ((blocksX > 0ULL ? blocksX : 1ULL) * (blocksY > 0ULL ? blocksY : 1ULL)) * 16ULL;
}

// Clamps compressed mip upload dimensions so every mip level is 4x4 block-aligned
// (or equal to the full bucket mip dimension when bucketMipDim < 4), preventing
// GL_INVALID_OPERATION on glCompressedTexSubImage3D (ADR-003 §3.6 #4).
inline uint64_t HDArray_ActiveHardVramCapBytes(HDArrayBudgetMode mode)
{
    return (mode == HDArrayBudgetMode_TierB_Compressed) ? HD_ARRAY_TIER_B_VRAM_CAP_BYTES
                                                        : HD_ARRAY_TIER_A_VRAM_CAP_BYTES;
}

// Computes uncompressed upload rect inside a GL_LINEAR bucket layer, always
// guaranteeing at least a +4px edge-clamped gutter when src < bucketSize so
// bilinear filtering and 4-tap 4x box prefiltering never bleed into stale/empty
// bucket padding on 4px-aligned sprites (e.g. 176x176 land or 176x248 walls).
inline void HDArray_CalcUncompressedGutterRect(
    uint32_t srcW,
    uint32_t srcH,
    uint32_t bucketSize,
    uint32_t &outUploadW,
    uint32_t &outUploadH)
{
    uint32_t w = HDArray_AlignBlock4(srcW);
    uint32_t h = HDArray_AlignBlock4(srcH);
    const uint32_t minGutterW = srcW + 4u;
    const uint32_t minGutterH = srcH + 4u;
    if (w < minGutterW && srcW < bucketSize)
    {
        w = minGutterW;
    }
    if (h < minGutterH && srcH < bucketSize)
    {
        h = minGutterH;
    }
    if (w > bucketSize)
    {
        w = bucketSize;
    }
    if (h > bucketSize)
    {
        h = bucketSize;
    }
    outUploadW = w;
    outUploadH = h;
}

// Writes a valid constant 16-byte BC3/DXT5 block for neutral channel defaults
// (ADR-003 §3.1): transparent black for albedo, flat normal (0,0,1) in DXT5nm
// (Alpha=0x80, Green=32/63, Blue=1.0) for _n, and zero emissive (0,0,0,1) for _e.
inline void HDArray_MakeNeutralBC3Block(HDArrayChannel channel, uint8_t outBlock[16])
{
    for (int i = 0; i < 16; ++i)
    {
        outBlock[i] = 0u;
    }
    if (channel == HDArrayChannel_Normal)
    {
        // DXT5nm: X in Alpha (0x80 ~= 0.5 -> 0.0), Y in Green (G6=32 ~= 0.5 -> 0.0), B5=31 (1.0)
        // RGB565(16, 32, 31) = 0x841F -> little-endian { 0x1F, 0x84 }
        outBlock[0] = 0x80u;
        outBlock[1] = 0x80u;
        outBlock[8] = 0x1Fu;
        outBlock[9] = 0x84u;
        outBlock[10] = 0x1Fu;
        outBlock[11] = 0x84u;
    }
    else if (channel == HDArrayChannel_Emissive)
    {
        // Zero emissive RGB=(0,0,0) with Alpha=1.0 (0xFF)
        outBlock[0] = 0xFFu;
        outBlock[1] = 0xFFu;
    }
}

// Returns neutral RGBA8 pixel (0xAABBGGRR) for omitted channels (ADR-003 §3.1).
inline uint32_t HDArray_NeutralRgba8Pixel(HDArrayChannel channel)
{
    if (channel == HDArrayChannel_Normal)
    {
        return 0xFFFF8080u; // R=128, G=128, B=255, A=255 -> flat normal (0, 0, 1)
    }
    if (channel == HDArrayChannel_Emissive)
    {
        return 0xFF000000u; // R=0, G=0, B=0, A=255 -> zero emissive (0, 0, 0, 1)
    }
    return 0x00000000u;
}

inline void HDArray_CalcCompressedMipUploadRect(
    uint32_t mipWidth,
    uint32_t mipHeight,
    uint32_t bucketMipDim,
    uint32_t &outUploadW,
    uint32_t &outUploadH)
{
    const uint32_t safeBucket = (bucketMipDim > 0u) ? bucketMipDim : 1u;
    const uint32_t alignedW = HDArray_AlignBlock4(mipWidth > 0u ? mipWidth : 1u);
    const uint32_t alignedH = HDArray_AlignBlock4(mipHeight > 0u ? mipHeight : 1u);
    outUploadW = (alignedW < safeBucket) ? alignedW : safeBucket;
    outUploadH = (alignedH < safeBucket) ? alignedH : safeBucket;
}

inline HDArrayBlockPadding HDArray_ComputeBlockPadding(
    uint32_t unpaddedW, uint32_t unpaddedH, uint32_t bucketSize = 0u)
{
    HDArrayBlockPadding pad = {};
    pad.unpaddedWidth = unpaddedW;
    pad.unpaddedHeight = unpaddedH;
    pad.paddedWidth = HDArray_AlignBlock4(unpaddedW);
    pad.paddedHeight = HDArray_AlignBlock4(unpaddedH);
    if (bucketSize > 0u)
    {
        if (pad.paddedWidth > bucketSize)
        {
            pad.paddedWidth = bucketSize;
        }
        if (pad.paddedHeight > bucketSize)
        {
            pad.paddedHeight = bucketSize;
        }
    }
    pad.bucketSize = (bucketSize > 0u) ? bucketSize : ((pad.paddedWidth > pad.paddedHeight) ? pad.paddedWidth : pad.paddedHeight);
    pad.uScalePadded = (pad.paddedWidth > 0u) ? (float(unpaddedW) / float(pad.paddedWidth)) : 1.0f;
    pad.vScalePadded = (pad.paddedHeight > 0u) ? (float(unpaddedH) / float(pad.paddedHeight)) : 1.0f;
    pad.artU = (pad.bucketSize > 0u) ? (float(unpaddedW) / float(pad.bucketSize)) : 1.0f;
    pad.artV = (pad.bucketSize > 0u) ? (float(unpaddedH) / float(pad.bucketSize)) : 1.0f;
    return pad;
}

inline HDArrayBudgetPlan HDArray_BuildBudgetPlan(HDArrayBudgetMode mode, uint32_t maxArrayLayers)
{
    static const uint32_t kTierA_CompressedLayers[HDArrayTier_Count] = { 2048u, 1536u, 512u };
    static const uint32_t kTierB_CompressedLayers[HDArrayTier_Count] = { 1024u, 1024u, 384u };
    static const uint32_t kTierA_RGBA8Layers[HDArrayTier_Count] = { 1024u, 512u, 128u };

    HDArrayBudgetPlan plan = {};
    plan.mode = mode;
    plan.maxArrayLayers = maxArrayLayers;

    const bool compressed = (mode != HDArrayBudgetMode_TierA_RGBA8Fallback);
    const uint32_t *desiredLayers = kTierA_CompressedLayers;
    if (mode == HDArrayBudgetMode_TierB_Compressed)
    {
        desiredLayers = kTierB_CompressedLayers;
        plan.hardVramCapBytes = HD_ARRAY_TIER_B_VRAM_CAP_BYTES;
    }
    else if (mode == HDArrayBudgetMode_TierA_RGBA8Fallback)
    {
        desiredLayers = kTierA_RGBA8Layers;
        plan.hardVramCapBytes = HD_ARRAY_TIER_A_VRAM_CAP_BYTES;
    }
    else
    {
        plan.hardVramCapBytes = HD_ARRAY_TIER_A_VRAM_CAP_BYTES;
    }

    for (int i = 0; i < HDArrayTier_Count; ++i)
    {
        HDArrayTierSpec &spec = plan.tiers[i];
        spec.bucketSize = HDArray_BucketSizeForTier(int8_t(i));
        spec.layers = (desiredLayers[i] < maxArrayLayers) ? desiredLayers[i] : maxArrayLayers;
        spec.compressed = compressed;
        spec.bytesPerTexel = compressed ? 1u : 4u;
        spec.mipLevels = compressed ? HDArray_CalcMipCount(spec.bucketSize) : 1u;

        const uint64_t basePerLayer = compressed
                                          ? HDArray_CalcBC3LevelBytes(spec.bucketSize, spec.bucketSize)
                                          : (uint64_t(spec.bucketSize) * uint64_t(spec.bucketSize) * 4ULL);
        spec.baseBytesPerArray = basePerLayer * uint64_t(spec.layers);

        if (compressed)
        {
            uint64_t mipBytesPerLayer = 0ULL;
            uint32_t mipDim = spec.bucketSize;
            for (uint32_t m = 0; m < spec.mipLevels; ++m)
            {
                mipBytesPerLayer += HDArray_CalcBC3LevelBytes(mipDim, mipDim);
                if (mipDim > 1u)
                {
                    mipDim >>= 1u;
                }
            }
            spec.mippedBytesPerArray = mipBytesPerLayer * uint64_t(spec.layers);
        }
        else
        {
            spec.mippedBytesPerArray = spec.baseBytesPerArray;
        }

        plan.totalBaseBytesAll3Arrays += spec.baseBytesPerArray * uint64_t(HDArrayChannel_Count);
        plan.totalMippedBytesAll3Arrays += spec.mippedBytesPerArray * uint64_t(HDArrayChannel_Count);
    }

    return plan;
}

// Pure C++14 LRU slot manager enforcing both ADR-003 §3.2 safety invariants:
// 1. Owner back-pointer + generation invalidation on eviction (never stale layer aliasing).
// 2. Same-frame eviction pinning (never evicts a slot used in currentFrame; signals 2D fallback).
struct HDArrayLruSlot
{
    void *owner = nullptr;
    uint32_t generation = 0;
    uint64_t lastUsedFrame = 0;
    uint64_t lastUsedTick = 0;
    bool occupied = false;
};

typedef void (*HDArrayOwnerEvictFn)(void *owner, int8_t tier, int layer, uint32_t generation);

class HDArrayLruTier
{
public:
    void Init(int8_t tierIndex, uint32_t capacity)
    {
        m_tierIndex = tierIndex;
        m_capacity = capacity;
        m_activeCount = 0;
        m_tickCounter = 0;
        m_evictions = 0;
        m_sameFramePinSkips = 0;
        m_slots.clear();
        m_slots.resize(capacity);
    }

    uint32_t Capacity() const { return m_capacity; }
    uint32_t ActiveCount() const { return m_activeCount; }
    uint64_t Evictions() const { return m_evictions; }
    uint64_t SameFramePinSkips() const { return m_sameFramePinSkips; }

    bool AllocateOrEvict(
        void *newOwner,
        uint64_t currentFrame,
        HDArrayOwnerEvictFn onEvict,
        int &outLayer,
        uint32_t &outGeneration,
        bool &outEvicted)
    {
        outLayer = -1;
        outGeneration = 0;
        outEvicted = false;
        if (m_capacity == 0u || newOwner == nullptr)
        {
            return false;
        }

        // Fast path: find an unoccupied slot
        for (uint32_t i = 0; i < m_capacity; ++i)
        {
            HDArrayLruSlot &slot = m_slots[i];
            if (!slot.occupied)
            {
                slot.owner = newOwner;
                slot.occupied = true;
                slot.generation = NextGeneration(slot.generation);
                slot.lastUsedFrame = currentFrame;
                slot.lastUsedTick = ++m_tickCounter;
                ++m_activeCount;
                outLayer = int(i);
                outGeneration = slot.generation;
                return true;
            }
        }

        // Full tier: pick oldest LRU slot NOT pinned to currentFrame
        int victimIndex = -1;
        uint64_t oldestTick = ~0ULL;
        for (uint32_t i = 0; i < m_capacity; ++i)
        {
            const HDArrayLruSlot &slot = m_slots[i];
            if (slot.lastUsedFrame >= currentFrame)
            {
                continue; // Same-frame eviction pin!
            }
            if (victimIndex < 0 || slot.lastUsedTick < oldestTick)
            {
                victimIndex = int(i);
                oldestTick = slot.lastUsedTick;
            }
        }

        if (victimIndex < 0)
        {
            // Every slot in this tier is pinned in currentFrame -> caller uses standalone 2D fallback
            ++m_sameFramePinSkips;
            return false;
        }

        HDArrayLruSlot &victim = m_slots[size_t(victimIndex)];
        void *oldOwner = victim.owner;
        const uint32_t oldGen = victim.generation;
        victim.owner = nullptr;
        victim.occupied = false;
        if (m_activeCount > 0u)
        {
            --m_activeCount;
        }
        ++m_evictions;
        if (onEvict != nullptr && oldOwner != nullptr)
        {
            onEvict(oldOwner, m_tierIndex, victimIndex, oldGen);
        }

        victim.owner = newOwner;
        victim.occupied = true;
        victim.generation = NextGeneration(oldGen);
        victim.lastUsedFrame = currentFrame;
        victim.lastUsedTick = ++m_tickCounter;
        ++m_activeCount;
        outLayer = victimIndex;
        outGeneration = victim.generation;
        outEvicted = true;
        return true;
    }

    bool Touch(int layer, const void *owner, uint32_t generation, uint64_t currentFrame)
    {
        if (layer < 0 || uint32_t(layer) >= m_capacity || owner == nullptr || generation == 0u)
        {
            return false;
        }
        HDArrayLruSlot &slot = m_slots[size_t(layer)];
        if (!slot.occupied || slot.owner != owner || slot.generation != generation)
        {
            return false;
        }
        slot.lastUsedFrame = currentFrame;
        slot.lastUsedTick = ++m_tickCounter;
        return true;
    }

    bool Release(int layer, const void *owner, uint32_t generation)
    {
        if (layer < 0 || uint32_t(layer) >= m_capacity || owner == nullptr || generation == 0u)
        {
            return false;
        }
        HDArrayLruSlot &slot = m_slots[size_t(layer)];
        if (!slot.occupied || slot.owner != owner || slot.generation != generation)
        {
            return false;
        }
        slot.owner = nullptr;
        slot.occupied = false;
        slot.generation = NextGeneration(slot.generation);
        slot.lastUsedFrame = 0;
        slot.lastUsedTick = 0;
        if (m_activeCount > 0u)
        {
            --m_activeCount;
        }
        return true;
    }

    void InvalidateAll(HDArrayOwnerEvictFn onEvict)
    {
        for (uint32_t i = 0; i < m_capacity; ++i)
        {
            HDArrayLruSlot &slot = m_slots[i];
            if (slot.occupied)
            {
                void *oldOwner = slot.owner;
                const uint32_t oldGen = slot.generation;
                slot.owner = nullptr;
                slot.occupied = false;
                slot.generation = NextGeneration(oldGen);
                slot.lastUsedFrame = 0;
                slot.lastUsedTick = 0;
                if (onEvict != nullptr && oldOwner != nullptr)
                {
                    onEvict(oldOwner, m_tierIndex, int(i), oldGen);
                }
            }
        }
        m_activeCount = 0;
    }

    void Reset()
    {
        m_slots.clear();
        m_capacity = 0;
        m_activeCount = 0;
    }

private:
    static uint32_t NextGeneration(uint32_t gen)
    {
        uint32_t next = gen + 1u;
        return (next == 0u) ? 1u : next;
    }

    int8_t m_tierIndex = HDArrayTier_Invalid;
    uint32_t m_capacity = 0;
    uint32_t m_activeCount = 0;
    uint64_t m_tickCounter = 0;
    uint64_t m_evictions = 0;
    uint64_t m_sameFramePinSkips = 0;
    std::vector<HDArrayLruSlot> m_slots;
};

#if defined(USE_GL3) || defined(USE_GLES)
void Render_HDArraySetBudgetMode(HDArrayBudgetMode mode);
HDArrayBudgetMode Render_HDArrayGetBudgetMode();
void Render_HDArrayShutdown();
void Render_HDArrayGetTelemetry(HDArrayTelemetry *outTelemetry);
bool Render_IsArtArrayTexture(texture_handle_t tex);
void Render_GetPairedMaterialArrays(
    texture_handle_t albedoArray,
    texture_handle_t &outNormalArray,
    texture_handle_t &outEmissiveArray);
HDArrayPlacement Render_HDArrayUpload(CRenderTexture *owner, const HDArrayUploadDesc &desc);
void Render_HDArrayTouch(int8_t tier, int layer, CRenderTexture *owner, uint32_t generation);
void Render_HDArrayRelease(int8_t tier, int layer, CRenderTexture *owner, uint32_t generation);
texture_handle_t Render_CreateTexture2DRGBA8(
    uint32_t width, uint32_t height, const void *rgbaPixels);
texture_handle_t Render_CreateTexture2DCompressed(
    uint32_t width,
    uint32_t height,
    uint32_t internalFormat,
    const HDMipLevelUpload *mips,
    uint32_t mipCount);
void Render_HDTrackStandaloneVram(int64_t deltaBytes);
bool Render_HDArrayCanAllocateVram(uint64_t neededBytes);
#endif
int Render_GetCurrentDrawMode();
bool RenderAdd_ClearRT(RenderCmdList *cmdList, const ClearRTCmd &cmd);

bool RenderAdd_SetShaderUniform(RenderCmdList *cmdList, const ShaderUniformCmd &cmd);
bool RenderAdd_SetShaderLargeUniform(RenderCmdList *cmdList, const ShaderLargeUniformCmd &cmd);
bool RenderAdd_SetShaderPipeline(RenderCmdList *cmdList, ShaderPipeline *pipeline);
bool RenderAdd_DisableShaderPipeline(RenderCmdList *cmdList);
bool RenderAdd_FlushState(RenderCmdList *cmdList);
bool RenderAdd_SetViewParams(RenderCmdList *cmdList, const SetViewParamsCmd &cmd);
bool RenderAdd_SetModelViewTranslation(
    RenderCmdList *cmdList, const SetModelViewTranslationCmd &cmd);
bool RenderAdd_SetScissor(RenderCmdList *cmdList, const SetScissorCmd &cmd);
bool RenderAdd_DisableScissor(RenderCmdList *cmdList);
bool RenderAdd_GetFrameBufferPixels(RenderCmdList *cmdList, const GetFrameBufferPixelsCmd &cmd);

bool RenderDraw_Execute(RenderCmdList *cmdList);
