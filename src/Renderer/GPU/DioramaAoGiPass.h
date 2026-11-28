// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <SDL3/SDL_gpu.h>
#include <glm/glm.hpp>

#include "DioramaGBuffer.h"
#include "MotionVectorPass.h"

// ---------------------------------------------------------------------------
// Tier B Half-Resolution Ground-Truth Ambient Occlusion (GTAO) +
// 1-Bounce Screen-Space Global Illumination (SSGI) Compute Pass.
//
// Invariants:
//   - Lazily allocated strictly when RendererTier == 2 (0 bytes on Classic/Tier A).
//   - Two half-res RGBA16F textures (raw + edge-preserving bilateral denoised):
//       RGB = 1-bounce linear diffuse GI radiance
//       A   = GTAO visibility [0.50..1.0]
//   - Reconstructs exact UO metric 3D elevation (H_px = 4 * tileZ) from D32_FLOAT
//     depth so open flat ground and gentle road grades have zero false occlusion
//     while wall/floor corners, doorways, pillars, and cliff bases receive crisp
//     crevice AO and warm indirect bounce lighting.
// ---------------------------------------------------------------------------

struct DioramaAoGiSettings
{
    float radiusPx = 30.0f;
    float aoStrength = 0.82f;
    float giStrength = 0.72f;
    float maxMetricDistPx = 46.0f;
    float giRadianceCap = 3.5f;
    float bilateralHeightSigmaPx = 6.0f;
    float bilateralSpatialSigma = 1.35f;
    float bilateralNormalPower = 4.0f;
};

// Pure CPU math & VRAM helpers (safe under XUO_HEADLESS_UNIT_TEST).
void DioramaAoGi_ComputeTargetDims(
    uint32_t fullWidth, uint32_t fullHeight, uint32_t *outWidth, uint32_t *outHeight);
glm::vec3 DioramaAoGi_ToMetric3D(const glm::vec3 &worldPos, float worldDepthRef);
float DioramaAoGi_ComputePcssPenumbraTexels(
    float receiverDepth,
    float avgBlockerDepth,
    float lightSizeTexels,
    float minRadiusTexels,
    float maxRadiusTexels);
uint64_t DioramaAoGi_ComputeVramBytes(uint32_t fullWidth, uint32_t fullHeight, bool active);

class DioramaAoGiPass
{
public:
    DioramaAoGiPass();
    ~DioramaAoGiPass();

    DioramaAoGiPass(const DioramaAoGiPass &) = delete;
    DioramaAoGiPass &operator=(const DioramaAoGiPass &) = delete;

    bool Init(SDL_GPUDevice *device, const uint8_t *metallibData, size_t metallibSize);
    bool EnsureAllocated(SDL_GPUDevice *device, uint32_t fullWidth, uint32_t fullHeight, int rendererTier);
    void ReleaseResources(SDL_GPUDevice *device);
    void Shutdown(SDL_GPUDevice *device);

    bool IsReady() const { return m_initialized; }
    bool IsAllocated() const { return m_allocated; }
    uint32_t GetHalfWidth() const { return m_halfWidth; }
    uint32_t GetHalfHeight() const { return m_halfHeight; }
    uint64_t GetAllocatedBytes() const { return m_allocated ? m_allocatedBytes : 0ull; }
    SDL_GPUTexture *GetOutputTexture() const { return m_filteredTex; }

    bool Execute(
        SDL_GPUDevice *device,
        SDL_GPUCommandBuffer *cmdBuf,
        const DioramaGBuffer &gbuffer,
        SDL_GPUTexture *sceneColorTex,
        const DioramaOrthoCameraState &cam,
        float worldDepthRef,
        const DioramaAoGiSettings &settings);

private:
    SDL_GPUComputePipeline *m_gtaoGiPipeline;
    SDL_GPUComputePipeline *m_bilateralPipeline;
    SDL_GPUSampler *m_nearestSampler;
    SDL_GPUSampler *m_linearSampler;
    SDL_GPUTexture *m_rawTex;
    SDL_GPUTexture *m_filteredTex;
    uint32_t m_halfWidth;
    uint32_t m_halfHeight;
    uint32_t m_fullWidth;
    uint32_t m_fullHeight;
    uint32_t m_frameIndex;
    uint64_t m_allocatedBytes;
    bool m_initialized;
    bool m_allocated;
};
