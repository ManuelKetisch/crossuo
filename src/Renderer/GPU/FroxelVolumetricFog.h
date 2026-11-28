// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>
#include <SDL3/SDL_gpu.h>
#include <glm/glm.hpp>

#include "DioramaGBuffer.h"
#include "MotionVectorPass.h"
#include "ShadowMapPass.h"

// ---------------------------------------------------------------------------
// MOD-041 / ADR-006: Compute Froxel Volumetric Dungeon Fog & Orthographic God-Rays
//
// Features:
//   1. Aspect-derived orthographic 3D froxel grid (160x90x64 at 16:9, derived
//      dynamically from viewport aspect ratio) distributed strictly linearly
//      over UO orthographic depth [-1024, 1024] (NOT perspective exponential Z).
//   2. 3 compute kernels in shaders/froxel_fog.metal:
//      - froxel_inject_cs: sun god-rays (sampling ShadowMapPass sun depth),
//        local torch/spell point lights (shared 32 B DioramaPointLight SSBO),
//        dungeon height-fog density, Henyey-Greenstein phase function, and
//        orthographic temporal reprojection with ping-pong 3D RGBA16F history.
//      - froxel_accumulate_cs: front-to-back transmittance/in-scattering
//        ray-march integration along linear Z slices [0 .. 63].
//      - froxel_bilateral_upsample_cs: half-res depth-aware bilateral upsample
//        preserving sharp diorama cliffs/walls and upright sprite edges.
//   3. Mandatory ADR-006 §3 #2 discontinuity history reset: accepts
//      MotionVectorPass history-reset bitmask (teleport, map change, zoom,
//      viewport resize, RendererTier switch, roof cutaway MaxDrawZ/NoDrawRoof)
//      and immediately forces temporalWeight = 0.0 (100% fresh injection).
//   4. Lazy allocation strictly on RendererTier == 2 (0 B when inactive;
//      ~29.5 MB @ 1440p 16:9; combined Shadow + Froxel <= 110 MB).
//   5. Shader bytecode injection seam: Init(device, metallibData, metallibSize).
// ---------------------------------------------------------------------------

static constexpr uint32_t kDioramaFroxelBaseHeight = 90u;
static constexpr uint32_t kDioramaFroxelMinWidth = 96u;
static constexpr uint32_t kDioramaFroxelMaxWidth = 224u;
static constexpr uint32_t kDioramaFroxelDepthSlices = 64u;
static constexpr uint32_t kDioramaFroxelBytesPerVoxel = 8u; // R16G16B16A16_FLOAT
static constexpr uint64_t kDioramaShadowAndFroxelMaxVramBytes = 110ull * 1000ull * 1000ull;

struct DioramaFroxelGridDims
{
    uint32_t width = 160u;
    uint32_t height = kDioramaFroxelBaseHeight;
    uint32_t depth = kDioramaFroxelDepthSlices;
    uint32_t halfResWidth = 0u;
    uint32_t halfResHeight = 0u;
};

struct DioramaFroxelFogSettings
{
    glm::vec3 fogAlbedo = glm::vec3(0.68f, 0.76f, 0.88f);
    glm::vec3 sunColor = glm::vec3(1.0f, 0.94f, 0.82f);
    float sunIntensity = 1.6f;
    float baseDensity = 0.0012f;
    float dungeonHeightDensity = 0.0024f;
    float heightFalloffBaseZ = 0.0f;
    float heightFalloffRate = 0.008f;
    float anisotropyG = 0.62f;       // Henyey-Greenstein forward scattering g in [-0.95, 0.95]
    float temporalBlendWeight = 0.85f;
    float ambientFogIntensity = 0.14f;
    float bilateralDepthSigma = 0.015f;
    float bilateralSpatialSigma = 1.25f;
    bool dungeonMode = false;
};

// Pure CPU math & budget helpers (zero SDL3 link dependencies; safe under XUO_HEADLESS_UNIT_TEST).

// Computes aspect-derived orthographic froxel grid dimensions (160x90x64 at 16:9)
// and matching half-resolution bilateral output dimensions.
DioramaFroxelGridDims FroxelVolumetricFog_ComputeGridDims(
    uint32_t viewportWidth, uint32_t viewportHeight);

// Linear orthographic depth slice conversions over [nearZ, farZ] (default [-1024, 1024]).
float FroxelVolumetricFog_SliceToLinearZ(
    float sliceIndex,
    uint32_t depthSlices = kDioramaFroxelDepthSlices,
    float nearZ = -1024.0f,
    float farZ = 1024.0f);

float FroxelVolumetricFog_LinearZToSlice(
    float linearZ,
    uint32_t depthSlices = kDioramaFroxelDepthSlices,
    float nearZ = -1024.0f,
    float farZ = 1024.0f);

// Evaluates normalized Henyey-Greenstein phase function HG(cosTheta, g).
float FroxelVolumetricFog_HenyeyGreenstein(float cosTheta, float g);

// Mandatory ADR-006 §3 #2 temporal blend weight gate:
// Returns 0.0 immediately if ANY history-reset bit is set or history is invalid.
float FroxelVolumetricFog_ComputeTemporalBlendWeight(
    uint32_t historyResetFlags, bool hasValidHistory, float baseBlendWeight = 0.85f);

// Depth-aware bilateral upsample weight preserving sharp diorama/sprite edges.
float FroxelVolumetricFog_ComputeBilateralWeight(
    float centerDepth01,
    float sampleDepth01,
    float spatialDistSq,
    float sigmaDepth = 0.015f,
    float sigmaSpatial = 1.25f);

// Computes exact VRAM footprint (2x ping-pong 3D RGBA16F + 1x accum 3D RGBA16F +
// 1x half-res 2D RGBA16F + point-light SSBO). Returns 0 B when inactive.
uint64_t FroxelVolumetricFog_ComputeVramBytes(
    uint32_t viewportWidth, uint32_t viewportHeight, bool active);

class FroxelVolumetricFog
{
public:
    FroxelVolumetricFog();
    ~FroxelVolumetricFog();

    FroxelVolumetricFog(const FroxelVolumetricFog &) = delete;
    FroxelVolumetricFog &operator=(const FroxelVolumetricFog &) = delete;

    // Initializes the 3 compute pipelines and samplers from caller-supplied
    // offline-compiled Metal bytecode (froxel_fog.metallib).
    bool Init(SDL_GPUDevice *device, const uint8_t *metallibData, size_t metallibSize);

    // Lazily allocates 3D froxel volumes + half-res bilateral output ONLY when
    // rendererTier == 2. Resizes cleanly and invalidates temporal history on resize.
    bool EnsureAllocated(
        SDL_GPUDevice *device, uint32_t viewportWidth, uint32_t viewportHeight, int rendererTier);

    // Releases GPU textures (0 B) while keeping compute pipelines alive.
    void ReleaseResources(SDL_GPUDevice *device);

    // Full cleanup of textures, buffers, samplers, and pipelines.
    void Shutdown(SDL_GPUDevice *device);

    bool IsReady() const { return m_initialized; }
    bool IsAllocated() const { return m_allocated; }
    bool HasValidHistory() const { return m_hasValidHistory; }
    void InvalidateHistory()
    {
        m_hasValidHistory = false;
        m_hasPrevCamera = false;
    }

    uint64_t GetAllocatedBytes() const { return m_allocated ? m_allocatedBytes : 0ull; }
    const DioramaFroxelGridDims &GetGridDims() const { return m_dims; }
    float GetLastTemporalWeight() const { return m_lastTemporalWeight; }

    SDL_GPUTexture *GetAccumulatedVolume() const { return m_allocated ? m_accumVolume : nullptr; }
    SDL_GPUTexture *GetHalfResFogTexture() const { return m_allocated ? m_halfResFogTex : nullptr; }

    // Stages dynamic point lights (torches + MOD-042 spell VFX emitters) for
    // Copy-Before-Render upload into the compute readonly storage buffer.
    void StagePointLights(const DioramaPointLight *lights, uint32_t count);
    bool HasPendingLightUpload() const { return m_lightUploadDirty; }
    bool UploadStagedPointLights(SDL_GPUDevice *device, SDL_GPUCopyPass *copyPass);

    // Executes all 3 compute passes (inject+reproject -> ray-march accumulate ->
    // half-res depth-aware bilateral upsample). Automatically hoists pending
    // light uploads into a copy pass strictly before compute if needed.
    bool Execute(
        SDL_GPUDevice *device,
        SDL_GPUCommandBuffer *cmdBuf,
        const DioramaGBuffer &gbuffer,
        const ShadowMapPass &shadowPass,
        const DioramaOrthoCameraState &cam,
        uint32_t historyResetFlags,
        const DioramaFroxelFogSettings &settings,
        float timeSeconds,
        float worldDepthRef = 0.0f);

private:
    SDL_GPUComputePipeline *m_injectPipeline;
    SDL_GPUComputePipeline *m_accumulatePipeline;
    SDL_GPUComputePipeline *m_bilateralPipeline;
    SDL_GPUSampler *m_linearClampSampler;
    SDL_GPUSampler *m_nearestClampSampler;
    SDL_GPUBuffer *m_lightStorageBuffer;
    SDL_GPUTransferBuffer *m_lightTransferBuffer;

    SDL_GPUTexture *m_froxelHistory[2];
    SDL_GPUTexture *m_accumVolume;
    SDL_GPUTexture *m_halfResFogTex;
    SDL_GPUTexture *m_fallbackDepthTex;

    DioramaFroxelGridDims m_dims;
    uint32_t m_viewportWidth;
    uint32_t m_viewportHeight;
    uint32_t m_historyWriteIndex;
    uint64_t m_allocatedBytes;
    float m_lastTemporalWeight;
    DioramaOrthoCameraState m_prevCam;
    float m_prevWorldDepthRef;
    bool m_hasPrevCamera;
    bool m_initialized;
    bool m_allocated;
    bool m_hasValidHistory;
    bool m_fallbackDepthCleared;

    std::vector<DioramaPointLight> m_stagedLights;
    std::vector<DioramaPointLight> m_uploadedLights;
    uint32_t m_uploadedLightCount;
    bool m_uploadedLightsValid;
    bool m_lightUploadDirty;
};
