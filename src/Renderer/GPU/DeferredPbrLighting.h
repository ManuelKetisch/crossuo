// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>
#include <SDL3/SDL_gpu.h>
#include <glm/glm.hpp>

#include "DioramaGBuffer.h"
#include "DioramaAoGiPass.h"
#include "FroxelVolumetricFog.h"
#include "MotionVectorPass.h"
#include "ShadowMapPass.h"

// ---------------------------------------------------------------------------
// MOD-041 / ADR-006: Deferred Cook-Torrance GGX PBR Lighting Pass
//
// Features:
//   1. Reads all MOD-039 DioramaGBuffer targets (Albedo, WorldNormal, ORM,
//      Emissive, Depth) + ShadowMapPass (sun ortho shadow + dual-paraboloid
//      torch atlas) + FroxelVolumetricFog (half-res bilateral scattering /
//      transmittance) + dynamic DioramaPointLight array (torches + MOD-042
//      spell VFX light emitters).
//   2. Full energy-conserving Cook-Torrance GGX PBR (D_GGX, G_Smith,
//      F_Schlick, hemisphere IBL ambient with AO, sun PCF soft shadows,
//      local torch/spell point lights, wetness response, HDR emissive, and
//      volumetric fog composition).
//   3. Mandatory ADR-006 §3 #1 Normal-Derivative Specular Roughness AA
//      (Tokuyoshi-Kaplanyan dfdx/dfdy geometric specular antialiasing) in both
//      deferred_pbr.metal and pure C++ helper ComputeGeometricSpecularRoughnessAA
//      so thin diorama bevels never shimmer under pure-SDL_GPU FSR 1.0!
//   4. Fullscreen triangle pass outputting lit HDR linear color directly into
//      sceneFb / caller-provided output texture (0 MB extra target VRAM).
//   5. Shader bytecode injection seam:
//      Init(device, metallibData, metallibSize, outputFormat).
// ---------------------------------------------------------------------------

struct DioramaDeferredLightingParams
{
    glm::vec3 sunColor = glm::vec3(1.00f, 0.92f, 0.78f);
    float sunIntensity = 4.65f;
    glm::vec3 skyAmbientColor = glm::vec3(0.28f, 0.42f, 0.66f);
    glm::vec3 groundAmbientColor = glm::vec3(0.25f, 0.21f, 0.17f);
    float ambientIntensity = 0.62f;
    float emissiveIntensity = 1.0f;
    float specularAaVarianceScale = 0.25f;
    float specularAaMaxVariance = 0.18f;
    float fogContribution = 1.0f;
    bool enableSunShadows = true;
    bool enableTorchShadows = true;
    bool enableFroxelFog = true;
};

struct DioramaPbrDirectEval
{
    glm::vec3 diffuse = glm::vec3(0.0f);
    glm::vec3 specular = glm::vec3(0.0f);
    glm::vec3 totalRadiance = glm::vec3(0.0f);
    float filteredRoughness = 0.5f;
};

// Pure CPU PBR & ADR-006 §3 #1 Specular Roughness AA helpers
// (zero SDL3 link dependencies; safe under XUO_HEADLESS_UNIT_TEST).

// Mandatory ADR-006 §3 #1 Geometric Specular Antialiasing (Tokuyoshi-Kaplanyan):
// Widens GGX perceptual roughness proportionally to screen-space normal curvature
// (dfdx/dfdy) to suppress sub-pixel specular fireflies before FSR 1.0 EASU+RCAS.
float ComputeGeometricSpecularRoughnessAA(
    float baseRoughness,
    const glm::vec3 &dndx,
    const glm::vec3 &dndy,
    float varianceScale = 0.25f,
    float maxVariance = 0.18f);

float DeferredPbr_DistributionGGX(float ndoth, float roughness);
float DeferredPbr_GeometrySmith(float ndotv, float ndotl, float roughness);
glm::vec3 DeferredPbr_FresnelSchlick(float cosTheta, const glm::vec3 &f0);

// Evaluates energy-conserving Cook-Torrance GGX direct lighting for one light.
DioramaPbrDirectEval DeferredPbr_EvaluateDirectGGX(
    const glm::vec3 &albedoLinear,
    float baseRoughness,
    float metallic,
    const glm::vec3 &normal,
    const glm::vec3 &viewDir,
    const glm::vec3 &lightDir,
    const glm::vec3 &lightRadiance,
    const glm::vec3 &dndx = glm::vec3(0.0f),
    const glm::vec3 &dndy = glm::vec3(0.0f),
    float specularAaVarianceScale = 0.25f,
    float specularAaMaxVariance = 0.18f);

// Smooth finite-radius physical point-light distance attenuation.
float DeferredPbr_ComputePointLightAttenuation(float distancePx, float radiusPx);

class DeferredPbrLighting
{
public:
    DeferredPbrLighting();
    ~DeferredPbrLighting();

    DeferredPbrLighting(const DeferredPbrLighting &) = delete;
    DeferredPbrLighting &operator=(const DeferredPbrLighting &) = delete;

    // Initializes fullscreen deferred PBR graphics pipeline, samplers, light SSBO,
    // and tiny 1x1 fallback textures from caller-supplied offline Metal bytecode.
    bool Init(
        SDL_GPUDevice *device,
        const uint8_t *metallibData,
        size_t metallibSize,
        SDL_GPUTextureFormat outputFormat = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);

    void Shutdown(SDL_GPUDevice *device);

    bool IsReady() const { return m_initialized; }
    SDL_GPUTextureFormat GetOutputFormat() const { return m_outputFormat; }
    uint64_t GetAllocatedBytes() const { return m_initialized ? m_allocatedBytes : 0ull; }

    // Stages dynamic point lights (torches + MOD-042 spell VFX emitters) for
    // Copy-Before-Render upload into the fragment readonly storage buffer.
    void StagePointLights(const DioramaPointLight *lights, uint32_t count);
    bool HasPendingLightUpload() const { return m_lightUploadDirty; }
    bool UploadStagedPointLights(SDL_GPUDevice *device, SDL_GPUCopyPass *copyPass);

    // Executes the fullscreen triangle deferred PBR lighting pass into outputColorTex.
    // When sceneAlbedoOverride is non-null, samples the real textured UO scene color
    // (gamma-encoded RGBA16F with HDR emissives) as the PBR albedo instead of G-Buffer's
    // flat vertex color, while consuming full 3D G-Buffer normals/ORM/depth, shadows & fog.
    bool Execute(
        SDL_GPUDevice *device,
        SDL_GPUCommandBuffer *cmdBuf,
        const DioramaGBuffer &gbuffer,
        const ShadowMapPass *shadowPass,
        const FroxelVolumetricFog *froxelFog,
        const DioramaOrthoCameraState &cam,
        const DioramaDeferredLightingParams &params,
        SDL_GPUTexture *outputColorTex,
        uint32_t outputWidth,
        uint32_t outputHeight,
        SDL_GPUTexture *sceneAlbedoOverride = nullptr,
        const DioramaAoGiPass *aoGiPass = nullptr,
        float worldDepthRef = 0.0f);

private:
    SDL_GPUShader *m_vs;
    SDL_GPUShader *m_fs;
    SDL_GPUGraphicsPipeline *m_pipeline;
    SDL_GPUSampler *m_nearestSampler;
    SDL_GPUSampler *m_linearSampler;
    SDL_GPUBuffer *m_lightStorageBuffer;
    SDL_GPUTransferBuffer *m_lightTransferBuffer;
    SDL_GPUTexture *m_fallbackDepthTex;
    SDL_GPUTexture *m_fallbackFogTex;
    SDL_GPUTextureFormat m_outputFormat;
    uint64_t m_allocatedBytes;
    bool m_initialized;
    bool m_fallbacksCleared;

    std::vector<DioramaPointLight> m_stagedLights;
    uint32_t m_uploadedLightCount;
    bool m_lightUploadDirty;
    bool m_everUploadedLights;
};
