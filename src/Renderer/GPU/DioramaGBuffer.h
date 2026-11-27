// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <SDL3/SDL_gpu.h>

// ---------------------------------------------------------------------------
// MOD-039 / ADR-006: Tier B PBR Material G-Buffer (7 Targets, 29 B/px)
//
// Exact 7-target layout (PRD §8.1 — 106,905,600 B ~= 106.9 MB at 2560x1440):
//   0. Albedo        : R8G8B8A8_UNORM      (4 B/px)
//   1. WorldNormal   : R10G10B10A2_UNORM   (4 B/px; xyz=world normal, a=shading class)
//   2. ORM           : R8G8B8A8_UNORM      (4 B/px; R=AO, G=Roughness, B=Metallic, A=Wetness)
//                      Populated from DioramaMaterialTable or _e alpha/unused channels
//                      (strictly NO 4th _orm HD texture array — ADR-003/ADR-006).
//   3. Emissive      : R16G16B16A16_FLOAT  (8 B/px; HDR linear emissive radiance)
//   4. Depth         : D32_FLOAT           (4 B/px; orthographic linear depth)
//   5. MotionVectors : R16G16_FLOAT        (4 B/px; 2D UV velocity currUV - prevUV)
//   6. ReactiveMask  : R8_UNORM            (1 B/px; upright sprite & VFX reactive flags)
//
// Lazy Allocation Contract:
//   GPU textures are allocated ONLY when RendererTier == 2 (TierB_Diorama).
//   Classic (0) and Tier A HD-2D (1) retain strictly 0 bytes (0 MB) allocated.
// ---------------------------------------------------------------------------

enum class DioramaGBufferTarget : uint8_t
{
    Albedo = 0,
    WorldNormal = 1,
    Orm = 2,
    Emissive = 3,
    Depth = 4,
    MotionVectors = 5,
    ReactiveMask = 6,
    Count = 7,
};

static constexpr uint32_t kDioramaGBufferTargetCount = 7u;
static constexpr uint32_t kDioramaGBufferGeometryMrtCount = 4u; // Albedo, WorldNormal, ORM, Emissive
static constexpr uint32_t kDioramaGBufferColorTargetCount = 6u; // All targets except Depth
static constexpr uint32_t kDioramaGBufferBytesPerPixel = 29u;
static constexpr uint64_t kDioramaGBuffer1440pBytes = 2560ull * 1440ull * 29ull; // 106,905,600 B

static constexpr int kDioramaRendererTierClassic = 0;
static constexpr int kDioramaRendererTierA_HD2D = 1;
static constexpr int kDioramaRendererTierB_Diorama = 2;

// Reactive / upright-sprite mask flag bits packed into the R8_UNORM ReactiveMask target.
static constexpr uint8_t kDioramaReactiveFlag_None = 0x00u;
static constexpr uint8_t kDioramaReactiveFlag_WaterSurface = 0x20u;
static constexpr uint8_t kDioramaReactiveFlag_TransparentVfx = 0x40u;
static constexpr uint8_t kDioramaReactiveFlag_UprightSprite = 0x80u;

struct DioramaGBufferTargetSpec
{
    DioramaGBufferTarget target;
    const char *name;
    SDL_GPUTextureFormat format;
    SDL_GPUTextureUsageFlags usage;
    uint32_t bytesPerPixel;
    bool isDepth;
    bool isGeometryMrt;
    bool supportsComputeWrite;
};

// Pure CPU layout queries (zero SDL3 link dependencies; safe under XUO_HEADLESS_UNIT_TEST).
const DioramaGBufferTargetSpec &DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget target);
uint32_t DioramaGBuffer_GetTotalBytesPerPixel();
uint64_t DioramaGBuffer_ComputeFootprintBytes(uint32_t width, uint32_t height);
uint32_t DioramaGBuffer_GetGeometryMrtCount();
uint32_t DioramaGBuffer_GetColorTargetCount();
float DioramaGBuffer_EncodeReactiveMask(uint8_t flags);
uint8_t DioramaGBuffer_DecodeReactiveMask(float unormValue);

class DioramaGBuffer
{
public:
    DioramaGBuffer();
    ~DioramaGBuffer();

    DioramaGBuffer(const DioramaGBuffer &) = delete;
    DioramaGBuffer &operator=(const DioramaGBuffer &) = delete;

    // Allocates or resizes all 7 targets ONLY when rendererTier == 2 (TierB_Diorama).
    // If rendererTier != 2 or width/height == 0, releases any active allocation and returns false.
    bool EnsureAllocated(
        SDL_GPUDevice *device, uint32_t width, uint32_t height, int rendererTier);

    // Releases all 7 GPU textures cleanly and resets footprint to 0 bytes.
    void Release(SDL_GPUDevice *device);

    bool IsAllocated() const { return m_allocated; }
    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }
    uint64_t GetAllocatedBytes() const { return m_allocated ? m_allocatedBytes : 0ull; }
    uint32_t GetResizeGeneration() const { return m_resizeGeneration; }

    SDL_GPUTexture *GetTexture(DioramaGBufferTarget target) const;
    SDL_GPUTexture *GetAlbedo() const { return GetTexture(DioramaGBufferTarget::Albedo); }
    SDL_GPUTexture *GetWorldNormal() const { return GetTexture(DioramaGBufferTarget::WorldNormal); }
    SDL_GPUTexture *GetOrm() const { return GetTexture(DioramaGBufferTarget::Orm); }
    SDL_GPUTexture *GetEmissive() const { return GetTexture(DioramaGBufferTarget::Emissive); }
    SDL_GPUTexture *GetDepth() const { return GetTexture(DioramaGBufferTarget::Depth); }
    SDL_GPUTexture *GetMotionVectors() const
    {
        return GetTexture(DioramaGBufferTarget::MotionVectors);
    }
    SDL_GPUTexture *GetReactiveMask() const
    {
        return GetTexture(DioramaGBufferTarget::ReactiveMask);
    }

    // Fills the 4 primary PBR geometry MRT descriptors (Albedo, WorldNormal, ORM, Emissive).
    uint32_t FillGeometryColorTargets(
        SDL_GPUColorTargetInfo outTargets[kDioramaGBufferGeometryMrtCount], bool clear) const;

    // Fills all 6 color targets (Albedo, WorldNormal, ORM, Emissive, MotionVectors, ReactiveMask).
    uint32_t FillAllColorTargets(
        SDL_GPUColorTargetInfo outTargets[kDioramaGBufferColorTargetCount], bool clear) const;

    // Builds the D32_FLOAT depth target descriptor for Tier B geometry/clear passes.
    SDL_GPUDepthStencilTargetInfo MakeDepthTarget(bool clear) const;

    // Helper: issues an SDL_GPURenderPass clearing all 6 color targets + D32_FLOAT depth.
    // No-op in headless unit tests.
    bool ClearAll(SDL_GPUCommandBuffer *cmdBuf) const;

private:
    SDL_GPUTexture *m_textures[kDioramaGBufferTargetCount];
    uint32_t m_width;
    uint32_t m_height;
    uint64_t m_allocatedBytes;
    uint32_t m_resizeGeneration;
    bool m_allocated;
};
