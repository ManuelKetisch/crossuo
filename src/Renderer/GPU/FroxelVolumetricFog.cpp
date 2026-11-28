// SPDX-License-Identifier: AGPL-3.0-or-later

#include "FroxelVolumetricFog.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#endif

namespace {

static constexpr float kPiF = 3.14159265359f;

// Byte-exact match to FroxelInjectUniforms in shaders/froxel_fog.metal.
struct FroxelInjectGpuUniforms
{
    float invViewProj[16];
    float sunLightViewProj[16];
    float gridDims[4];        // x = W, y = H, z = D, w = sliceThicknessPx
    float sunDirAndBias[4];   // xyz = unit sun dir, w = depthBias
    float sunColorAndInt[4];  // rgb = sun color, w = sun intensity
    float fogAlbedoAndG[4];   // rgb = fog albedo, w = Henyey-Greenstein g
    float densityParams[4];   // x = baseDensity, y = heightDensity, z = heightBaseZ, w = heightFalloff
    float temporalAndMisc[4]; // x = temporalWeight, y = lightCount, z = timeSec, w = ambientInt
    float orthoZAndFlags[4];  // x = nearZ, y = farZ, z = sunShadowValid, w = dungeonMode
    float metricAndReproj[4]; // x = worldDepthRef, y = deltaDepth01, z = camMotionU, w = camMotionV
};

// Byte-exact match to FroxelAccumulateUniforms in shaders/froxel_fog.metal.
struct FroxelAccumulateGpuUniforms
{
    float gridDims[4];    // x = W, y = H, z = D, w = sliceThicknessPx
    float nearFarMisc[4]; // x = nearZ, y = farZ, z = 0, w = 0
};

// Byte-exact match to FroxelBilateralUniforms in shaders/froxel_fog.metal.
struct FroxelBilateralGpuUniforms
{
    float halfSizeAndInv[4]; // xy = (halfW, halfH), zw = (1/halfW, 1/halfH)
    float fullSizeAndInv[4]; // xy = (fullW, fullH), zw = (1/fullW, 1/fullH)
    float gridAndSigmas[4];  // x = gridD, y = depthSigma, z = spatialSigma, w = 0
};

static inline float ClampFloat(float v, float lo, float hi)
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

static inline uint32_t RoundToMultipleOf8(uint32_t value)
{
    return ((value + 4u) / 8u) * 8u;
}

} // namespace

DioramaFroxelGridDims FroxelVolumetricFog_ComputeGridDims(
    uint32_t viewportWidth, uint32_t viewportHeight)
{
    DioramaFroxelGridDims dims;
    dims.height = kDioramaFroxelBaseHeight;
    dims.depth = kDioramaFroxelDepthSlices;

    if (viewportWidth == 0u || viewportHeight == 0u)
    {
        dims.width = 160u;
        dims.halfResWidth = 0u;
        dims.halfResHeight = 0u;
        return dims;
    }

    const float aspect = ClampFloat(float(viewportWidth) / float(viewportHeight), 1.0f, 2.5f);
    const uint32_t rawWidth = static_cast<uint32_t>(std::floor(float(dims.height) * aspect + 0.5f));
    const uint32_t aligned = RoundToMultipleOf8(rawWidth);
    dims.width = std::max(kDioramaFroxelMinWidth, std::min(kDioramaFroxelMaxWidth, aligned));
    dims.halfResWidth = (viewportWidth + 1u) / 2u;
    dims.halfResHeight = (viewportHeight + 1u) / 2u;
    return dims;
}

float FroxelVolumetricFog_SliceToLinearZ(
    float sliceIndex, uint32_t depthSlices, float nearZ, float farZ)
{
    const float safeDepth = (depthSlices > 0u) ? float(depthSlices) : float(kDioramaFroxelDepthSlices);
    const float t = ClampFloat((sliceIndex + 0.5f) / safeDepth, 0.0f, 1.0f);
    return nearZ + t * (farZ - nearZ);
}

float FroxelVolumetricFog_LinearZToSlice(
    float linearZ, uint32_t depthSlices, float nearZ, float farZ)
{
    const float safeDepth = (depthSlices > 0u) ? float(depthSlices) : float(kDioramaFroxelDepthSlices);
    const float span = farZ - nearZ;
    if (std::fabs(span) < 1e-4f)
    {
        return 0.0f;
    }
    const float t = ClampFloat((linearZ - nearZ) / span, 0.0f, 1.0f);
    return t * safeDepth;
}

float FroxelVolumetricFog_HenyeyGreenstein(float cosTheta, float g)
{
    const float gc = ClampFloat(g, -0.95f, 0.95f);
    const float g2 = gc * gc;
    const float ct = ClampFloat(cosTheta, -1.0f, 1.0f);
    const float denom = std::max(1.0f + g2 - 2.0f * gc * ct, 1e-4f);
    return (1.0f - g2) / (4.0f * kPiF * denom * std::sqrt(denom));
}

float FroxelVolumetricFog_ComputeTemporalBlendWeight(
    uint32_t historyResetFlags, bool hasValidHistory, float baseBlendWeight)
{
    // Mandatory ADR-006 §3 #2 invariant: ANY discontinuity bit or invalid history
    // immediately forces 100% fresh froxel injection (temporalWeight = 0.0).
    if (!hasValidHistory || historyResetFlags != DioramaHistoryReset_None)
    {
        return 0.0f;
    }
    return ClampFloat(baseBlendWeight, 0.0f, 0.95f);
}

float FroxelVolumetricFog_ComputeBilateralWeight(
    float centerDepth01,
    float sampleDepth01,
    float spatialDistSq,
    float sigmaDepth,
    float sigmaSpatial)
{
    const float safeDepthSigma = std::max(sigmaDepth, 1e-4f);
    const float safeSpatialSigma = std::max(sigmaSpatial, 1e-4f);
    const float dDiff = sampleDepth01 - centerDepth01;
    const float wDepth = std::exp(-(dDiff * dDiff) / (2.0f * safeDepthSigma * safeDepthSigma));
    const float wSpatial =
        std::exp(-std::max(spatialDistSq, 0.0f) / (2.0f * safeSpatialSigma * safeSpatialSigma));
    return wDepth * wSpatial;
}

uint64_t FroxelVolumetricFog_ComputeVramBytes(
    uint32_t viewportWidth, uint32_t viewportHeight, bool active)
{
    if (!active || viewportWidth == 0u || viewportHeight == 0u)
    {
        return 0ull;
    }
    const DioramaFroxelGridDims dims = FroxelVolumetricFog_ComputeGridDims(viewportWidth, viewportHeight);
    const uint64_t singleVolBytes = uint64_t(dims.width) * uint64_t(dims.height) *
                                    uint64_t(dims.depth) * uint64_t(kDioramaFroxelBytesPerVoxel);
    // 2x ping-pong history 3D volumes + 1x accumulated 3D volume
    const uint64_t threeVolumesBytes = singleVolBytes * 3ull;
    // 1x half-res bilateral output (RGBA16F = 8 B/px)
    const uint64_t halfResBytes = uint64_t(dims.halfResWidth) * uint64_t(dims.halfResHeight) *
                                  uint64_t(kDioramaFroxelBytesPerVoxel);
    // Point-light readonly storage buffer
    const uint64_t lightBufBytes = uint64_t(kDioramaMaxPointLights) * uint64_t(sizeof(DioramaPointLight));
    return threeVolumesBytes + halfResBytes + lightBufBytes;
}

FroxelVolumetricFog::FroxelVolumetricFog()
    : m_injectPipeline(nullptr)
    , m_accumulatePipeline(nullptr)
    , m_bilateralPipeline(nullptr)
    , m_linearClampSampler(nullptr)
    , m_nearestClampSampler(nullptr)
    , m_lightStorageBuffer(nullptr)
    , m_lightTransferBuffer(nullptr)
    , m_accumVolume(nullptr)
    , m_halfResFogTex(nullptr)
    , m_fallbackDepthTex(nullptr)
    , m_viewportWidth(0u)
    , m_viewportHeight(0u)
    , m_historyWriteIndex(0u)
    , m_allocatedBytes(0ull)
    , m_lastTemporalWeight(0.0f)
    , m_prevCam()
    , m_prevWorldDepthRef(0.0f)
    , m_hasPrevCamera(false)
    , m_initialized(false)
    , m_allocated(false)
    , m_hasValidHistory(false)
    , m_fallbackDepthCleared(false)
    , m_uploadedLightCount(0u)
    , m_uploadedLightsValid(false)
    , m_lightUploadDirty(true)
{
    m_froxelHistory[0] = nullptr;
    m_froxelHistory[1] = nullptr;
}

FroxelVolumetricFog::~FroxelVolumetricFog()
{
    m_injectPipeline = nullptr;
    m_accumulatePipeline = nullptr;
    m_bilateralPipeline = nullptr;
    m_linearClampSampler = nullptr;
    m_nearestClampSampler = nullptr;
    m_lightStorageBuffer = nullptr;
    m_lightTransferBuffer = nullptr;
    m_froxelHistory[0] = nullptr;
    m_froxelHistory[1] = nullptr;
    m_accumVolume = nullptr;
    m_halfResFogTex = nullptr;
    m_fallbackDepthTex = nullptr;
    m_allocatedBytes = 0ull;
    m_initialized = false;
    m_allocated = false;
    m_hasValidHistory = false;
}

bool FroxelVolumetricFog::Init(
    SDL_GPUDevice *device, const uint8_t *metallibData, size_t metallibSize)
{
    if (m_initialized)
    {
        return true;
    }
    if (device == nullptr || metallibData == nullptr || metallibSize == 0u)
    {
        return false;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
    if ((supported & SDL_GPU_SHADERFORMAT_METALLIB) == 0u)
    {
        Warning(
            Renderer,
            "FroxelVolumetricFog: SDL_GPU device does not advertise METALLIB format (formats=0x%x)",
            supported);
        return false;
    }

    // Kernel 1: froxel_inject_cs
    SDL_GPUComputePipelineCreateInfo injectInfo = {};
    injectInfo.code = metallibData;
    injectInfo.code_size = metallibSize;
    injectInfo.entrypoint = "froxel_inject_cs";
    injectInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    injectInfo.num_samplers = 3u;
    injectInfo.num_readonly_storage_textures = 0u;
    injectInfo.num_readonly_storage_buffers = 1u;
    injectInfo.num_readwrite_storage_textures = 1u;
    injectInfo.num_readwrite_storage_buffers = 0u;
    injectInfo.num_uniform_buffers = 1u;
    injectInfo.threadcount_x = 8u;
    injectInfo.threadcount_y = 8u;
    injectInfo.threadcount_z = 4u;
    m_injectPipeline = SDL_CreateGPUComputePipeline(device, &injectInfo);

    // Kernel 2: froxel_accumulate_cs
    SDL_GPUComputePipelineCreateInfo accumInfo = {};
    accumInfo.code = metallibData;
    accumInfo.code_size = metallibSize;
    accumInfo.entrypoint = "froxel_accumulate_cs";
    accumInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    accumInfo.num_samplers = 0u;
    accumInfo.num_readonly_storage_textures = 1u;
    accumInfo.num_readonly_storage_buffers = 0u;
    accumInfo.num_readwrite_storage_textures = 1u;
    accumInfo.num_readwrite_storage_buffers = 0u;
    accumInfo.num_uniform_buffers = 1u;
    accumInfo.threadcount_x = 8u;
    accumInfo.threadcount_y = 8u;
    accumInfo.threadcount_z = 1u;
    m_accumulatePipeline = SDL_CreateGPUComputePipeline(device, &accumInfo);

    // Kernel 3: froxel_bilateral_upsample_cs
    SDL_GPUComputePipelineCreateInfo bilatInfo = {};
    bilatInfo.code = metallibData;
    bilatInfo.code_size = metallibSize;
    bilatInfo.entrypoint = "froxel_bilateral_upsample_cs";
    bilatInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    bilatInfo.num_samplers = 2u;
    bilatInfo.num_readonly_storage_textures = 0u;
    bilatInfo.num_readonly_storage_buffers = 0u;
    bilatInfo.num_readwrite_storage_textures = 1u;
    bilatInfo.num_readwrite_storage_buffers = 0u;
    bilatInfo.num_uniform_buffers = 1u;
    bilatInfo.threadcount_x = 8u;
    bilatInfo.threadcount_y = 8u;
    bilatInfo.threadcount_z = 1u;
    m_bilateralPipeline = SDL_CreateGPUComputePipeline(device, &bilatInfo);

    if (m_injectPipeline == nullptr || m_accumulatePipeline == nullptr ||
        m_bilateralPipeline == nullptr)
    {
        Error(
            Renderer,
            "FroxelVolumetricFog: SDL_CreateGPUComputePipeline failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    SDL_GPUSamplerCreateInfo linInfo = {};
    linInfo.min_filter = SDL_GPU_FILTER_LINEAR;
    linInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
    linInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    linInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    linInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    linInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    m_linearClampSampler = SDL_CreateGPUSampler(device, &linInfo);

    SDL_GPUSamplerCreateInfo nearInfo = linInfo;
    nearInfo.min_filter = SDL_GPU_FILTER_NEAREST;
    nearInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
    m_nearestClampSampler = SDL_CreateGPUSampler(device, &nearInfo);

    const uint32_t lightBufBytes = uint32_t(kDioramaMaxPointLights * sizeof(DioramaPointLight));
    SDL_GPUBufferCreateInfo bufInfo = {};
    bufInfo.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
    bufInfo.size = lightBufBytes;
    m_lightStorageBuffer = SDL_CreateGPUBuffer(device, &bufInfo);

    SDL_GPUTransferBufferCreateInfo xferInfo = {};
    xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    xferInfo.size = lightBufBytes;
    m_lightTransferBuffer = SDL_CreateGPUTransferBuffer(device, &xferInfo);

    SDL_GPUTextureCreateInfo fallbackDepthInfo = {};
    fallbackDepthInfo.type = SDL_GPU_TEXTURETYPE_2D;
    fallbackDepthInfo.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    fallbackDepthInfo.usage =
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    fallbackDepthInfo.width = 1u;
    fallbackDepthInfo.height = 1u;
    fallbackDepthInfo.layer_count_or_depth = 1u;
    fallbackDepthInfo.num_levels = 1u;
    fallbackDepthInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
    m_fallbackDepthTex = SDL_CreateGPUTexture(device, &fallbackDepthInfo);

    if (m_linearClampSampler == nullptr || m_nearestClampSampler == nullptr ||
        m_lightStorageBuffer == nullptr || m_lightTransferBuffer == nullptr ||
        m_fallbackDepthTex == nullptr)
    {
        Error(
            Renderer,
            "FroxelVolumetricFog: sampler/buffer/fallback creation failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    m_initialized = true;
    m_fallbackDepthCleared = false;
    m_lightUploadDirty = true;
    Info(
        Renderer,
        "MOD-041 FroxelVolumetricFog initialized (metallib=%zu B, linear Z slices=%u)",
        metallibSize,
        kDioramaFroxelDepthSlices);
    return true;
#else
    m_initialized = true;
    m_fallbackDepthCleared = false;
    m_lightUploadDirty = true;
    return true;
#endif
}

bool FroxelVolumetricFog::EnsureAllocated(
    SDL_GPUDevice *device, uint32_t viewportWidth, uint32_t viewportHeight, int rendererTier)
{
    if (rendererTier != kDioramaRendererTierB_Diorama || viewportWidth == 0u || viewportHeight == 0u)
    {
        ReleaseResources(device);
        return false;
    }
    if (device == nullptr)
    {
        return false;
    }

    const DioramaFroxelGridDims targetDims =
        FroxelVolumetricFog_ComputeGridDims(viewportWidth, viewportHeight);
    if (m_allocated && m_viewportWidth == viewportWidth && m_viewportHeight == viewportHeight &&
        m_dims.width == targetDims.width && m_dims.height == targetDims.height &&
        m_dims.depth == targetDims.depth)
    {
        return true;
    }

    ReleaseResources(device);

#ifndef XUO_HEADLESS_UNIT_TEST
    SDL_GPUTextureCreateInfo volInfo = {};
    volInfo.type = SDL_GPU_TEXTURETYPE_3D;
    volInfo.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    volInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                    SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ |
                    SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    volInfo.width = targetDims.width;
    volInfo.height = targetDims.height;
    volInfo.layer_count_or_depth = targetDims.depth;
    volInfo.num_levels = 1u;
    volInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;

    m_froxelHistory[0] = SDL_CreateGPUTexture(device, &volInfo);
    m_froxelHistory[1] = SDL_CreateGPUTexture(device, &volInfo);
    m_accumVolume = SDL_CreateGPUTexture(device, &volInfo);

    SDL_GPUTextureCreateInfo halfInfo = {};
    halfInfo.type = SDL_GPU_TEXTURETYPE_2D;
    halfInfo.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    halfInfo.usage =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    halfInfo.width = targetDims.halfResWidth;
    halfInfo.height = targetDims.halfResHeight;
    halfInfo.layer_count_or_depth = 1u;
    halfInfo.num_levels = 1u;
    halfInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
    m_halfResFogTex = SDL_CreateGPUTexture(device, &halfInfo);

    if (m_froxelHistory[0] == nullptr || m_froxelHistory[1] == nullptr ||
        m_accumVolume == nullptr || m_halfResFogTex == nullptr)
    {
        Error(
            Renderer,
            "FroxelVolumetricFog: texture allocation (%ux%ux%u + %ux%u) failed: %s",
            targetDims.width,
            targetDims.height,
            targetDims.depth,
            targetDims.halfResWidth,
            targetDims.halfResHeight,
            SDL_GetError());
        ReleaseResources(device);
        return false;
    }
#else
    m_froxelHistory[0] = reinterpret_cast<SDL_GPUTexture *>(uintptr_t(0x201u));
    m_froxelHistory[1] = reinterpret_cast<SDL_GPUTexture *>(uintptr_t(0x202u));
    m_accumVolume = reinterpret_cast<SDL_GPUTexture *>(uintptr_t(0x203u));
    m_halfResFogTex = reinterpret_cast<SDL_GPUTexture *>(uintptr_t(0x204u));
#endif

    m_dims = targetDims;
    m_viewportWidth = viewportWidth;
    m_viewportHeight = viewportHeight;
    m_historyWriteIndex = 0u;
    m_allocatedBytes = FroxelVolumetricFog_ComputeVramBytes(viewportWidth, viewportHeight, true);
    m_allocated = true;
    m_hasValidHistory = false; // Mandatory history reset after allocation/resize (ADR-006 §3 #2)
    m_hasPrevCamera = false;
    m_prevWorldDepthRef = 0.0f;
    return true;
}

void FroxelVolumetricFog::ReleaseResources(SDL_GPUDevice *device)
{
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        if (m_froxelHistory[0] != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_froxelHistory[0]);
        }
        if (m_froxelHistory[1] != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_froxelHistory[1]);
        }
        if (m_accumVolume != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_accumVolume);
        }
        if (m_halfResFogTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_halfResFogTex);
        }
    }
#else
    (void)device;
#endif
    m_froxelHistory[0] = nullptr;
    m_froxelHistory[1] = nullptr;
    m_accumVolume = nullptr;
    m_halfResFogTex = nullptr;
    m_viewportWidth = 0u;
    m_viewportHeight = 0u;
    m_historyWriteIndex = 0u;
    m_allocatedBytes = 0ull;
    m_lastTemporalWeight = 0.0f;
    m_prevWorldDepthRef = 0.0f;
    m_hasPrevCamera = false;
    m_allocated = false;
    m_hasValidHistory = false;
}

void FroxelVolumetricFog::Shutdown(SDL_GPUDevice *device)
{
    ReleaseResources(device);
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        if (m_injectPipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(device, m_injectPipeline);
        }
        if (m_accumulatePipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(device, m_accumulatePipeline);
        }
        if (m_bilateralPipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(device, m_bilateralPipeline);
        }
        if (m_linearClampSampler != nullptr)
        {
            SDL_ReleaseGPUSampler(device, m_linearClampSampler);
        }
        if (m_nearestClampSampler != nullptr)
        {
            SDL_ReleaseGPUSampler(device, m_nearestClampSampler);
        }
        if (m_lightStorageBuffer != nullptr)
        {
            SDL_ReleaseGPUBuffer(device, m_lightStorageBuffer);
        }
        if (m_lightTransferBuffer != nullptr)
        {
            SDL_ReleaseGPUTransferBuffer(device, m_lightTransferBuffer);
        }
        if (m_fallbackDepthTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_fallbackDepthTex);
        }
    }
#endif
    m_injectPipeline = nullptr;
    m_accumulatePipeline = nullptr;
    m_bilateralPipeline = nullptr;
    m_linearClampSampler = nullptr;
    m_nearestClampSampler = nullptr;
    m_lightStorageBuffer = nullptr;
    m_lightTransferBuffer = nullptr;
    m_fallbackDepthTex = nullptr;
    m_stagedLights.clear();
    m_uploadedLights.clear();
    m_uploadedLightCount = 0u;
    m_uploadedLightsValid = false;
    m_lightUploadDirty = true;
    m_fallbackDepthCleared = false;
    m_initialized = false;
}

void FroxelVolumetricFog::StagePointLights(const DioramaPointLight *lights, uint32_t count)
{
    const uint32_t clamped =
        (lights != nullptr) ? std::min(count, kDioramaMaxPointLights) : 0u;
    m_stagedLights.clear();
    if (clamped > 0u)
    {
        m_stagedLights.reserve(clamped);
        for (uint32_t i = 0u; i < clamped; ++i)
        {
            if (lights[i].radius > 1e-3f && lights[i].intensity > 1e-4f)
            {
                m_stagedLights.push_back(lights[i]);
            }
        }
    }
    if (m_uploadedLightsValid && !m_lightUploadDirty &&
        m_stagedLights.size() == m_uploadedLights.size() &&
        (m_stagedLights.empty() ||
         std::memcmp(
             m_stagedLights.data(),
             m_uploadedLights.data(),
             m_stagedLights.size() * sizeof(DioramaPointLight)) == 0))
    {
        return;
    }
    m_lightUploadDirty = true;
}

bool FroxelVolumetricFog::UploadStagedPointLights(SDL_GPUDevice *device, SDL_GPUCopyPass *copyPass)
{
    if (!m_initialized || device == nullptr || copyPass == nullptr)
    {
        return false;
    }

    const uint32_t count = static_cast<uint32_t>(
        std::min<size_t>(m_stagedLights.size(), kDioramaMaxPointLights));
    const uint32_t uploadCount = (count > 0u) ? count : 1u;
    const uint32_t uploadBytes = uint32_t(uploadCount * sizeof(DioramaPointLight));

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_lightTransferBuffer == nullptr || m_lightStorageBuffer == nullptr)
    {
        return false;
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, m_lightTransferBuffer, true);
    if (mapped == nullptr)
    {
        return false;
    }
    if (count > 0u)
    {
        std::memcpy(mapped, m_stagedLights.data(), count * sizeof(DioramaPointLight));
    }
    else
    {
        std::memset(mapped, 0, sizeof(DioramaPointLight));
    }
    SDL_UnmapGPUTransferBuffer(device, m_lightTransferBuffer);

    SDL_GPUTransferBufferLocation src = {};
    src.transfer_buffer = m_lightTransferBuffer;
    src.offset = 0u;
    SDL_GPUBufferRegion dst = {};
    dst.buffer = m_lightStorageBuffer;
    dst.offset = 0u;
    dst.size = uploadBytes;
    SDL_UploadToGPUBuffer(copyPass, &src, &dst, true);
#else
    (void)uploadBytes;
#endif

    m_uploadedLights = m_stagedLights;
    m_uploadedLightCount = count;
    m_uploadedLightsValid = true;
    m_lightUploadDirty = false;
    return true;
}

bool FroxelVolumetricFog::Execute(
    SDL_GPUDevice *device,
    SDL_GPUCommandBuffer *cmdBuf,
    const DioramaGBuffer &gbuffer,
    const ShadowMapPass &shadowPass,
    const DioramaOrthoCameraState &cam,
    uint32_t historyResetFlags,
    const DioramaFroxelFogSettings &settings,
    float timeSeconds,
    float worldDepthRef)
{
    if (!m_initialized || !m_allocated || device == nullptr || cmdBuf == nullptr ||
        !gbuffer.IsAllocated())
    {
        return false;
    }

    // Evaluate ADR-006 §3 #2 discontinuity history-reset gate.
    const float temporalWeight = FroxelVolumetricFog_ComputeTemporalBlendWeight(
        historyResetFlags, m_hasValidHistory, settings.temporalBlendWeight);
    m_lastTemporalWeight = temporalWeight;

    const uint32_t writeIdx = m_historyWriteIndex & 1u;
    const uint32_t readIdx = writeIdx ^ 1u;

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_injectPipeline == nullptr || m_accumulatePipeline == nullptr ||
        m_bilateralPipeline == nullptr || m_froxelHistory[0] == nullptr ||
        m_froxelHistory[1] == nullptr || m_accumVolume == nullptr || m_halfResFogTex == nullptr)
    {
        return false;
    }

    SDL_GPUTexture *gDepth = gbuffer.GetDepth();
    SDL_GPUTexture *gMotion = gbuffer.GetMotionVectors();
    if (gDepth == nullptr || gMotion == nullptr)
    {
        return false;
    }

    // Copy-Before-Render/Compute hoisting for staged point lights.
    if (m_lightUploadDirty)
    {
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmdBuf);
        if (cp != nullptr)
        {
            UploadStagedPointLights(device, cp);
            SDL_EndGPUCopyPass(cp);
        }
    }

    const glm::mat4 viewProj = DioramaMotion_BuildOrthoViewProj(cam);
    const glm::mat4 invViewProj = glm::inverse(viewProj);
    const DioramaSunShadowState &sunState = shadowPass.GetSunShadowState();
    const bool sunShadowValid = shadowPass.IsAllocated() && (shadowPass.GetSunShadowMap() != nullptr);
    if (!sunShadowValid && !m_fallbackDepthCleared && m_fallbackDepthTex != nullptr)
    {
        SDL_GPUDepthStencilTargetInfo clearDepth = {};
        clearDepth.texture = m_fallbackDepthTex;
        clearDepth.clear_depth = 1.0f;
        clearDepth.load_op = SDL_GPU_LOADOP_CLEAR;
        clearDepth.store_op = SDL_GPU_STOREOP_STORE;
        clearDepth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        clearDepth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        SDL_GPURenderPass *clearPass = SDL_BeginGPURenderPass(cmdBuf, nullptr, 0u, &clearDepth);
        if (clearPass != nullptr)
        {
            SDL_EndGPURenderPass(clearPass);
            m_fallbackDepthCleared = true;
        }
    }
    SDL_GPUTexture *sunShadowTex =
        sunShadowValid ? shadowPass.GetSunShadowMap() : m_fallbackDepthTex;

    const float nearZ = float(cam.nearZ);
    const float farZ = (cam.farZ != cam.nearZ) ? float(cam.farZ) : (nearZ + 2048.0f);
    const float zSpan = farZ - nearZ;
    const float sliceThicknessPx =
        std::fabs(zSpan) / float(std::max(m_dims.depth, 1u));

    // Exact orthographic 3D temporal reprojection offsets for static world volume:
    //   - camVelUV = currUV - prevUV for any static world point (immune to mobile sprite velocity)
    //   - deltaDepth01 = (currRef - prevRef) / (farZ - nearZ) compensates worldDepthRef tile steps
    //     so prevW = currW - deltaDepth01 maps to the exact same physical metric-3D slice.
    glm::vec2 camVelUV(0.0f, 0.0f);
    float deltaDepth01 = 0.0f;
    if (temporalWeight > 0.0f && m_hasPrevCamera)
    {
        camVelUV = DioramaMotion_ComputePointVelocityUV(
            m_prevCam, cam, glm::vec3(0.0f), glm::vec3(0.0f), false);
        if (std::fabs(zSpan) > 1e-4f)
        {
            deltaDepth01 = (worldDepthRef - m_prevWorldDepthRef) / zSpan;
        }
    }

    // -----------------------------------------------------------------------
    // Pass 1: froxel_inject_cs (8x8x4)
    // -----------------------------------------------------------------------
    {
        SDL_GPUStorageTextureReadWriteBinding rwTex = {};
        rwTex.texture = m_froxelHistory[writeIdx];
        rwTex.mip_level = 0u;
        rwTex.layer = 0u;
        rwTex.cycle = false;

        SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, &rwTex, 1u, nullptr, 0u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_injectPipeline);

        SDL_GPUTextureSamplerBinding samplers[3] = {};
        samplers[0].texture = sunShadowTex;
        samplers[0].sampler = m_nearestClampSampler;
        samplers[1].texture = m_froxelHistory[readIdx];
        samplers[1].sampler = m_linearClampSampler;
        samplers[2].texture = gMotion;
        samplers[2].sampler = m_linearClampSampler;
        SDL_BindGPUComputeSamplers(pass, 0u, samplers, 3u);

        SDL_BindGPUComputeStorageBuffers(pass, 0u, &m_lightStorageBuffer, 1u);

        FroxelInjectGpuUniforms u = {};
        std::memcpy(u.invViewProj, glm::value_ptr(invViewProj), sizeof(u.invViewProj));
        std::memcpy(
            u.sunLightViewProj,
            glm::value_ptr(sunState.lightViewProj),
            sizeof(u.sunLightViewProj));
        u.gridDims[0] = float(m_dims.width);
        u.gridDims[1] = float(m_dims.height);
        u.gridDims[2] = float(m_dims.depth);
        u.gridDims[3] = sliceThicknessPx;
        u.sunDirAndBias[0] = sunState.sunDirection.x;
        u.sunDirAndBias[1] = sunState.sunDirection.y;
        u.sunDirAndBias[2] = sunState.sunDirection.z;
        u.sunDirAndBias[3] = sunState.depthBias;
        u.sunColorAndInt[0] = settings.sunColor.r;
        u.sunColorAndInt[1] = settings.sunColor.g;
        u.sunColorAndInt[2] = settings.sunColor.b;
        u.sunColorAndInt[3] = settings.sunIntensity;
        u.fogAlbedoAndG[0] = settings.fogAlbedo.r;
        u.fogAlbedoAndG[1] = settings.fogAlbedo.g;
        u.fogAlbedoAndG[2] = settings.fogAlbedo.b;
        u.fogAlbedoAndG[3] = settings.anisotropyG;
        u.densityParams[0] = settings.baseDensity;
        u.densityParams[1] = settings.dungeonHeightDensity;
        u.densityParams[2] = settings.heightFalloffBaseZ;
        u.densityParams[3] = settings.heightFalloffRate;
        u.temporalAndMisc[0] = temporalWeight;
        u.temporalAndMisc[1] = float(m_uploadedLightCount);
        u.temporalAndMisc[2] = timeSeconds;
        u.temporalAndMisc[3] = settings.ambientFogIntensity;
        u.orthoZAndFlags[0] = nearZ;
        u.orthoZAndFlags[1] = farZ;
        u.orthoZAndFlags[2] = sunShadowValid ? 1.0f : 0.0f;
        u.orthoZAndFlags[3] = settings.dungeonMode ? 1.0f : 0.0f;
        u.metricAndReproj[0] = worldDepthRef;
        u.metricAndReproj[1] = deltaDepth01;
        u.metricAndReproj[2] = camVelUV.x;
        u.metricAndReproj[3] = camVelUV.y;
        SDL_PushGPUComputeUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));

        SDL_DispatchGPUCompute(
            pass,
            (m_dims.width + 7u) / 8u,
            (m_dims.height + 7u) / 8u,
            (m_dims.depth + 3u) / 4u);
        SDL_EndGPUComputePass(pass);
    }

    // -----------------------------------------------------------------------
    // Pass 2: froxel_accumulate_cs (8x8x1 front-to-back linear-Z ray march)
    // -----------------------------------------------------------------------
    {
        SDL_GPUStorageTextureReadWriteBinding rwTex = {};
        rwTex.texture = m_accumVolume;
        rwTex.mip_level = 0u;
        rwTex.layer = 0u;
        rwTex.cycle = true;

        SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, &rwTex, 1u, nullptr, 0u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_accumulatePipeline);

        SDL_GPUTexture *inVol = m_froxelHistory[writeIdx];
        SDL_BindGPUComputeStorageTextures(pass, 0u, &inVol, 1u);

        FroxelAccumulateGpuUniforms u = {};
        u.gridDims[0] = float(m_dims.width);
        u.gridDims[1] = float(m_dims.height);
        u.gridDims[2] = float(m_dims.depth);
        u.gridDims[3] = sliceThicknessPx;
        u.nearFarMisc[0] = nearZ;
        u.nearFarMisc[1] = farZ;
        SDL_PushGPUComputeUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));

        SDL_DispatchGPUCompute(pass, (m_dims.width + 7u) / 8u, (m_dims.height + 7u) / 8u, 1u);
        SDL_EndGPUComputePass(pass);
    }

    // -----------------------------------------------------------------------
    // Pass 3: froxel_bilateral_upsample_cs (8x8x1 half-res depth-aware output)
    // -----------------------------------------------------------------------
    {
        SDL_GPUStorageTextureReadWriteBinding rwTex = {};
        rwTex.texture = m_halfResFogTex;
        rwTex.mip_level = 0u;
        rwTex.layer = 0u;
        rwTex.cycle = true;

        SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, &rwTex, 1u, nullptr, 0u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_bilateralPipeline);

        SDL_GPUTextureSamplerBinding samplers[2] = {};
        samplers[0].texture = m_accumVolume;
        samplers[0].sampler = m_linearClampSampler;
        samplers[1].texture = gDepth;
        samplers[1].sampler = m_nearestClampSampler;
        SDL_BindGPUComputeSamplers(pass, 0u, samplers, 2u);

        FroxelBilateralGpuUniforms u = {};
        u.halfSizeAndInv[0] = float(m_dims.halfResWidth);
        u.halfSizeAndInv[1] = float(m_dims.halfResHeight);
        u.halfSizeAndInv[2] = 1.0f / float(std::max(m_dims.halfResWidth, 1u));
        u.halfSizeAndInv[3] = 1.0f / float(std::max(m_dims.halfResHeight, 1u));
        u.fullSizeAndInv[0] = float(gbuffer.GetWidth());
        u.fullSizeAndInv[1] = float(gbuffer.GetHeight());
        u.fullSizeAndInv[2] = 1.0f / float(std::max(gbuffer.GetWidth(), 1u));
        u.fullSizeAndInv[3] = 1.0f / float(std::max(gbuffer.GetHeight(), 1u));
        u.gridAndSigmas[0] = float(m_dims.depth);
        u.gridAndSigmas[1] = settings.bilateralDepthSigma;
        u.gridAndSigmas[2] = settings.bilateralSpatialSigma;
        SDL_PushGPUComputeUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));

        SDL_DispatchGPUCompute(
            pass,
            (m_dims.halfResWidth + 7u) / 8u,
            (m_dims.halfResHeight + 7u) / 8u,
            1u);
        SDL_EndGPUComputePass(pass);
    }
#else
    (void)shadowPass;
    (void)timeSeconds;
    (void)readIdx;
#endif

    m_prevCam = cam;
    m_prevWorldDepthRef = worldDepthRef;
    m_hasPrevCamera = true;
    m_historyWriteIndex = writeIdx ^ 1u;
    m_hasValidHistory = true;
    return true;
}
