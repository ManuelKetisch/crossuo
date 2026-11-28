// SPDX-License-Identifier: AGPL-3.0-or-later

#include "DeferredPbrLighting.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#endif

namespace {

static constexpr float kPiF = 3.14159265359f;

// Byte-exact match to DeferredPbrUniforms in shaders/deferred_pbr.metal.
struct DeferredPbrGpuUniforms
{
    float invViewProj[16];
    float sunLightViewProj[16];
    float sunDirAndBias[4];        // xyz = unit sun dir, w = depthBias
    float sunColorAndIntensity[4]; // rgb = linear sun color, w = intensity
    float skyAmbientAndInt[4];     // rgb = sky ambient, w = ambientIntensity
    float groundAmbientAndEmis[4]; // rgb = ground ambient, w = emissiveIntensity
    float shadowParams[4];         // x = invSunRes, y = pcfRadiusTexels, z = normalBiasPx, w = invTorchAtlasRes
    float aaAndFogParams[4];       // x = specAaVarScale, y = specAaMaxVar, z = fogContribution, w = lightCount
    float featureFlags[4];         // x = enableSunShadow, y = enableTorchShadow, z = enableFog, w = activeTorchCount
    float torchShadowInfo[kDioramaMaxShadowTorches][4];
    float torchFrontTile[kDioramaMaxShadowTorches][4];
    float torchBackTile[kDioramaMaxShadowTorches][4];
    uint32_t torchLightMask[4]; // 128-bit bitmask of shadow-casting point-light indices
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

static inline glm::vec3 SafeNormalize3(const glm::vec3 &v, const glm::vec3 &fallback)
{
    const float lenSq = glm::dot(v, v);
    if (lenSq > 1e-10f)
    {
        return v * (1.0f / std::sqrt(lenSq));
    }
    return fallback;
}

static inline float GeometrySchlickGGX(float ndotx, float roughness)
{
    const float r = roughness + 1.0f;
    const float k = (r * r) * 0.125f;
    return ndotx / std::max(ndotx * (1.0f - k) + k, 1e-6f);
}

} // namespace

float ComputeGeometricSpecularRoughnessAA(
    float baseRoughness,
    const glm::vec3 &dndx,
    const glm::vec3 &dndy,
    float varianceScale,
    float maxVariance)
{
    const float safeScale = std::max(varianceScale, 0.0f);
    const float safeMaxVar = std::max(maxVariance, 0.0f);
    const float variance = safeScale * (glm::dot(dndx, dndx) + glm::dot(dndy, dndy));
    const float kernelRoughness2 = std::min(2.0f * variance, safeMaxVar);
    const float r = ClampFloat(baseRoughness, 0.04f, 1.0f);
    return std::sqrt(ClampFloat(r * r + kernelRoughness2, 0.04f * 0.04f, 1.0f));
}

float DeferredPbr_DistributionGGX(float ndoth, float roughness)
{
    const float r = ClampFloat(roughness, 0.04f, 1.0f);
    const float a = r * r;
    const float a2 = a * a;
    const float c = ClampFloat(ndoth, 0.0f, 1.0f);
    const float denom = c * c * (a2 - 1.0f) + 1.0f;
    return a2 / std::max(kPiF * denom * denom, 1e-12f);
}

float DeferredPbr_GeometrySmith(float ndotv, float ndotl, float roughness)
{
    const float r = ClampFloat(roughness, 0.04f, 1.0f);
    const float nv = ClampFloat(ndotv, 0.0f, 1.0f);
    const float nl = ClampFloat(ndotl, 0.0f, 1.0f);
    return GeometrySchlickGGX(nv, r) * GeometrySchlickGGX(nl, r);
}

glm::vec3 DeferredPbr_FresnelSchlick(float cosTheta, const glm::vec3 &f0)
{
    const float m = ClampFloat(1.0f - cosTheta, 0.0f, 1.0f);
    const float m2 = m * m;
    const float m5 = m2 * m2 * m;
    return f0 + (glm::vec3(1.0f) - f0) * m5;
}

DioramaPbrDirectEval DeferredPbr_EvaluateDirectGGX(
    const glm::vec3 &albedoLinear,
    float baseRoughness,
    float metallic,
    const glm::vec3 &normal,
    const glm::vec3 &viewDir,
    const glm::vec3 &lightDir,
    const glm::vec3 &lightRadiance,
    const glm::vec3 &dndx,
    const glm::vec3 &dndy,
    float specularAaVarianceScale,
    float specularAaMaxVariance)
{
    DioramaPbrDirectEval out;
    const float filteredRoughness = ComputeGeometricSpecularRoughnessAA(
        baseRoughness, dndx, dndy, specularAaVarianceScale, specularAaMaxVariance);
    out.filteredRoughness = filteredRoughness;

    const glm::vec3 n = SafeNormalize3(normal, glm::vec3(0.0f, 0.0f, 1.0f));
    const glm::vec3 v = SafeNormalize3(viewDir, glm::vec3(0.0f, 0.0f, 1.0f));
    const glm::vec3 l = SafeNormalize3(lightDir, glm::vec3(0.0f, 0.0f, 1.0f));

    const float ndotl = std::max(glm::dot(n, l), 0.0f);
    if (ndotl <= 1e-5f)
    {
        return out;
    }

    const float ndotv = std::max(glm::dot(n, v), 1e-4f);
    const glm::vec3 h = SafeNormalize3(v + l, n);
    const float ndoth = std::max(glm::dot(n, h), 0.0f);
    const float vdoth = std::max(glm::dot(v, h), 0.0f);

    const float m = ClampFloat(metallic, 0.0f, 1.0f);
    const glm::vec3 safeAlbedo = glm::max(albedoLinear, glm::vec3(0.0f));
    const glm::vec3 f0 = glm::mix(glm::vec3(0.04f), safeAlbedo, m);

    const float d = DeferredPbr_DistributionGGX(ndoth, filteredRoughness);
    const float g = DeferredPbr_GeometrySmith(ndotv, ndotl, filteredRoughness);
    const glm::vec3 f = DeferredPbr_FresnelSchlick(vdoth, f0);

    const glm::vec3 specBrdf = (d * g * f) / std::max(4.0f * ndotv * ndotl, 1e-4f);
    const glm::vec3 kd = (glm::vec3(1.0f) - f) * (1.0f - m);
    const glm::vec3 diffBrdf = kd * safeAlbedo * (1.0f / kPiF);

    const glm::vec3 safeRad = glm::max(lightRadiance, glm::vec3(0.0f));
    out.diffuse = diffBrdf * safeRad * ndotl;
    out.specular = specBrdf * safeRad * ndotl;
    out.totalRadiance = out.diffuse + out.specular;
    return out;
}

float DeferredPbr_ComputePointLightAttenuation(float distancePx, float radiusPx)
{
    if (radiusPx <= 1e-3f || distancePx >= radiusPx)
    {
        return 0.0f;
    }
    const float d = std::max(distancePx, 0.0f);
    const float ratio = d / radiusPx;
    const float ratio2 = ratio * ratio;
    const float window = std::max(1.0f - ratio2 * ratio2, 0.0f);
    return (window * window) / (d * d * 0.000085f + 1.0f);
}

DeferredPbrLighting::DeferredPbrLighting()
    : m_vs(nullptr)
    , m_fs(nullptr)
    , m_pipeline(nullptr)
    , m_nearestSampler(nullptr)
    , m_linearSampler(nullptr)
    , m_lightStorageBuffer(nullptr)
    , m_lightTransferBuffer(nullptr)
    , m_fallbackDepthTex(nullptr)
    , m_fallbackFogTex(nullptr)
    , m_outputFormat(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT)
    , m_allocatedBytes(0ull)
    , m_initialized(false)
    , m_fallbacksCleared(false)
    , m_uploadedLightCount(0u)
    , m_lightUploadDirty(true)
    , m_everUploadedLights(false)
{
}

DeferredPbrLighting::~DeferredPbrLighting()
{
    m_vs = nullptr;
    m_fs = nullptr;
    m_pipeline = nullptr;
    m_nearestSampler = nullptr;
    m_linearSampler = nullptr;
    m_lightStorageBuffer = nullptr;
    m_lightTransferBuffer = nullptr;
    m_fallbackDepthTex = nullptr;
    m_fallbackFogTex = nullptr;
    m_allocatedBytes = 0ull;
    m_initialized = false;
    m_fallbacksCleared = false;
}

bool DeferredPbrLighting::Init(
    SDL_GPUDevice *device,
    const uint8_t *metallibData,
    size_t metallibSize,
    SDL_GPUTextureFormat outputFormat)
{
    if (m_initialized && m_outputFormat == outputFormat)
    {
        return true;
    }
    if (device == nullptr || metallibData == nullptr || metallibSize == 0u)
    {
        return false;
    }
    if (m_initialized)
    {
        Shutdown(device);
    }

    m_outputFormat = outputFormat;

#ifndef XUO_HEADLESS_UNIT_TEST
    const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
    if ((supported & SDL_GPU_SHADERFORMAT_METALLIB) == 0u)
    {
        Warning(
            Renderer,
            "DeferredPbrLighting: SDL_GPU device does not advertise METALLIB format (formats=0x%x)",
            supported);
        return false;
    }

    SDL_GPUShaderCreateInfo vsInfo = {};
    vsInfo.code = metallibData;
    vsInfo.code_size = metallibSize;
    vsInfo.entrypoint = "vs_deferred_pbr";
    vsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    vsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    m_vs = SDL_CreateGPUShader(device, &vsInfo);

    SDL_GPUShaderCreateInfo fsInfo = {};
    fsInfo.code = metallibData;
    fsInfo.code_size = metallibSize;
    fsInfo.entrypoint = "fs_deferred_pbr";
    fsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    fsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fsInfo.num_samplers = 9u;
    fsInfo.num_storage_textures = 0u;
    fsInfo.num_storage_buffers = 1u;
    fsInfo.num_uniform_buffers = 1u;
    m_fs = SDL_CreateGPUShader(device, &fsInfo);

    if (m_vs == nullptr || m_fs == nullptr)
    {
        Error(Renderer, "DeferredPbrLighting: SDL_CreateGPUShader failed: %s", SDL_GetError());
        Shutdown(device);
        return false;
    }

    SDL_GPUColorTargetDescription colorDesc = {};
    colorDesc.format = outputFormat;
    colorDesc.blend_state.enable_blend = false;

    SDL_GPUGraphicsPipelineCreateInfo pipInfo = {};
    pipInfo.vertex_shader = m_vs;
    pipInfo.fragment_shader = m_fs;
    pipInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pipInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    pipInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    pipInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pipInfo.rasterizer_state.enable_depth_clip = true;
    pipInfo.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    pipInfo.depth_stencil_state.enable_depth_test = false;
    pipInfo.depth_stencil_state.enable_depth_write = false;
    pipInfo.depth_stencil_state.enable_stencil_test = false;
    pipInfo.target_info.color_target_descriptions = &colorDesc;
    pipInfo.target_info.num_color_targets = 1u;
    pipInfo.target_info.has_depth_stencil_target = false;

    m_pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipInfo);
    if (m_pipeline == nullptr)
    {
        Error(
            Renderer,
            "DeferredPbrLighting: SDL_CreateGPUGraphicsPipeline failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    SDL_GPUSamplerCreateInfo nearInfo = {};
    nearInfo.min_filter = SDL_GPU_FILTER_NEAREST;
    nearInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
    nearInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    nearInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    nearInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    nearInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    m_nearestSampler = SDL_CreateGPUSampler(device, &nearInfo);

    SDL_GPUSamplerCreateInfo linInfo = nearInfo;
    linInfo.min_filter = SDL_GPU_FILTER_LINEAR;
    linInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
    m_linearSampler = SDL_CreateGPUSampler(device, &linInfo);

    const uint32_t lightBufBytes = uint32_t(kDioramaMaxPointLights * sizeof(DioramaPointLight));
    SDL_GPUBufferCreateInfo bufInfo = {};
    bufInfo.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
    bufInfo.size = lightBufBytes;
    m_lightStorageBuffer = SDL_CreateGPUBuffer(device, &bufInfo);

    SDL_GPUTransferBufferCreateInfo xferInfo = {};
    xferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    xferInfo.size = lightBufBytes;
    m_lightTransferBuffer = SDL_CreateGPUTransferBuffer(device, &xferInfo);

    SDL_GPUTextureCreateInfo depthInfo = {};
    depthInfo.type = SDL_GPU_TEXTURETYPE_2D;
    depthInfo.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    depthInfo.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    depthInfo.width = 1u;
    depthInfo.height = 1u;
    depthInfo.layer_count_or_depth = 1u;
    depthInfo.num_levels = 1u;
    depthInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
    m_fallbackDepthTex = SDL_CreateGPUTexture(device, &depthInfo);

    SDL_GPUTextureCreateInfo fogInfo = {};
    fogInfo.type = SDL_GPU_TEXTURETYPE_2D;
    fogInfo.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    fogInfo.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    fogInfo.width = 1u;
    fogInfo.height = 1u;
    fogInfo.layer_count_or_depth = 1u;
    fogInfo.num_levels = 1u;
    fogInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
    m_fallbackFogTex = SDL_CreateGPUTexture(device, &fogInfo);

    if (m_nearestSampler == nullptr || m_linearSampler == nullptr ||
        m_lightStorageBuffer == nullptr || m_lightTransferBuffer == nullptr ||
        m_fallbackDepthTex == nullptr || m_fallbackFogTex == nullptr)
    {
        Error(
            Renderer,
            "DeferredPbrLighting: sampler/buffer/fallback creation failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    m_allocatedBytes = uint64_t(lightBufBytes) + 12ull; // SSBO + 1x1 D32F + 1x1 RGBA16F
    m_initialized = true;
    m_fallbacksCleared = false;
    m_lightUploadDirty = true;
    Info(
        Renderer,
        "MOD-041 DeferredPbrLighting initialized (metallib=%zu B, outputFmt=%d, specAA=on)",
        metallibSize,
        int(outputFormat));
    return true;
#else
    m_allocatedBytes = uint64_t(kDioramaMaxPointLights * sizeof(DioramaPointLight)) + 12ull;
    m_initialized = true;
    m_fallbacksCleared = true;
    m_lightUploadDirty = true;
    return true;
#endif
}

void DeferredPbrLighting::Shutdown(SDL_GPUDevice *device)
{
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        if (m_pipeline != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(device, m_pipeline);
        }
        if (m_vs != nullptr)
        {
            SDL_ReleaseGPUShader(device, m_vs);
        }
        if (m_fs != nullptr)
        {
            SDL_ReleaseGPUShader(device, m_fs);
        }
        if (m_nearestSampler != nullptr)
        {
            SDL_ReleaseGPUSampler(device, m_nearestSampler);
        }
        if (m_linearSampler != nullptr)
        {
            SDL_ReleaseGPUSampler(device, m_linearSampler);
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
        if (m_fallbackFogTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_fallbackFogTex);
        }
    }
#else
    (void)device;
#endif
    m_pipeline = nullptr;
    m_vs = nullptr;
    m_fs = nullptr;
    m_nearestSampler = nullptr;
    m_linearSampler = nullptr;
    m_lightStorageBuffer = nullptr;
    m_lightTransferBuffer = nullptr;
    m_fallbackDepthTex = nullptr;
    m_fallbackFogTex = nullptr;
    m_allocatedBytes = 0ull;
    m_stagedLights.clear();
    m_uploadedLightCount = 0u;
    m_lightUploadDirty = true;
    m_everUploadedLights = false;
    m_fallbacksCleared = false;
    m_initialized = false;
}

void DeferredPbrLighting::StagePointLights(const DioramaPointLight *lights, uint32_t count)
{
    const uint32_t clamped =
        (lights != nullptr) ? std::min(count, kDioramaMaxPointLights) : 0u;
    if (m_everUploadedLights && !m_lightUploadDirty && m_stagedLights.size() == clamped)
    {
        if (clamped == 0u ||
            std::memcmp(m_stagedLights.data(), lights, clamped * sizeof(DioramaPointLight)) == 0)
        {
            return;
        }
    }
    m_stagedLights.resize(clamped);
    if (clamped > 0u)
    {
        std::memcpy(m_stagedLights.data(), lights, clamped * sizeof(DioramaPointLight));
    }
    m_lightUploadDirty = true;
}

bool DeferredPbrLighting::UploadStagedPointLights(SDL_GPUDevice *device, SDL_GPUCopyPass *copyPass)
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

    m_uploadedLightCount = count;
    m_lightUploadDirty = false;
    m_everUploadedLights = true;
    return true;
}

bool DeferredPbrLighting::Execute(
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
    SDL_GPUTexture *sceneAlbedoOverride,
    const DioramaAoGiPass *aoGiPass,
    float worldDepthRef)
{
    if (!m_initialized || device == nullptr || cmdBuf == nullptr || !gbuffer.IsAllocated() ||
        outputColorTex == nullptr || outputWidth == 0u || outputHeight == 0u)
    {
        return false;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_pipeline == nullptr)
    {
        return false;
    }

    const bool useSceneAlbedo = (sceneAlbedoOverride != nullptr);
    SDL_GPUTexture *gAlbedo = useSceneAlbedo ? sceneAlbedoOverride : gbuffer.GetAlbedo();
    SDL_GPUTexture *gNormal = gbuffer.GetWorldNormal();
    SDL_GPUTexture *gOrm = gbuffer.GetOrm();
    SDL_GPUTexture *gEmissive = gbuffer.GetEmissive();
    SDL_GPUTexture *gDepth = gbuffer.GetDepth();
    if (gAlbedo == nullptr || gNormal == nullptr || gOrm == nullptr || gEmissive == nullptr ||
        gDepth == nullptr)
    {
        return false;
    }

    // One-time initialization clear of 1x1 fallback textures so they never read
    // uninitialized memory when shadows or fog are toggled off.
    if (!m_fallbacksCleared && m_fallbackFogTex != nullptr && m_fallbackDepthTex != nullptr)
    {
        SDL_GPUColorTargetInfo clearFog = {};
        clearFog.texture = m_fallbackFogTex;
        clearFog.clear_color = SDL_FColor{ 0.0f, 0.0f, 0.0f, 1.0f };
        clearFog.load_op = SDL_GPU_LOADOP_CLEAR;
        clearFog.store_op = SDL_GPU_STOREOP_STORE;

        SDL_GPUDepthStencilTargetInfo clearDepth = {};
        clearDepth.texture = m_fallbackDepthTex;
        clearDepth.clear_depth = 1.0f;
        clearDepth.load_op = SDL_GPU_LOADOP_CLEAR;
        clearDepth.store_op = SDL_GPU_STOREOP_STORE;
        clearDepth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        clearDepth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;

        SDL_GPURenderPass *clearPass = SDL_BeginGPURenderPass(cmdBuf, &clearFog, 1u, &clearDepth);
        if (clearPass != nullptr)
        {
            SDL_EndGPURenderPass(clearPass);
            m_fallbacksCleared = true;
        }
    }

    // Copy-Before-Render hoisting for dynamic point lights.
    if (m_lightUploadDirty)
    {
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmdBuf);
        if (cp != nullptr)
        {
            UploadStagedPointLights(device, cp);
            SDL_EndGPUCopyPass(cp);
        }
    }

    const bool hasSunShadow =
        params.enableSunShadows && shadowPass != nullptr && shadowPass->IsAllocated() &&
        shadowPass->GetSunShadowMap() != nullptr;
    const bool hasTorchShadow =
        params.enableTorchShadows && shadowPass != nullptr && shadowPass->IsAllocated() &&
        shadowPass->GetTorchShadowAtlas() != nullptr && shadowPass->GetActiveTorchShadowCount() > 0u;
    const bool hasFog =
        params.enableFroxelFog && froxelFog != nullptr && froxelFog->IsAllocated() &&
        froxelFog->GetHalfResFogTexture() != nullptr;
    const bool hasAoGi =
        aoGiPass != nullptr && aoGiPass->IsAllocated() && aoGiPass->GetOutputTexture() != nullptr;

    SDL_GPUTexture *sunShadowTex = hasSunShadow ? shadowPass->GetSunShadowMap() : m_fallbackDepthTex;
    SDL_GPUTexture *torchAtlasTex =
        hasTorchShadow ? shadowPass->GetTorchShadowAtlas() : m_fallbackDepthTex;
    SDL_GPUTexture *fogTex = hasFog ? froxelFog->GetHalfResFogTexture() : m_fallbackFogTex;
    // m_fallbackFogTex is cleared to (0, 0, 0, 1) which is exact neutral (GI=0, AO=1)!
    SDL_GPUTexture *aoGiTex = hasAoGi ? aoGiPass->GetOutputTexture() : m_fallbackFogTex;

    SDL_GPUColorTargetInfo colorTarget = {};
    colorTarget.texture = outputColorTex;
    colorTarget.clear_color = SDL_FColor{ 0.0f, 0.0f, 0.0f, 1.0f };
    colorTarget.load_op = SDL_GPU_LOADOP_CLEAR;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    colorTarget.cycle = false;

    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmdBuf, &colorTarget, 1u, nullptr);
    if (pass == nullptr)
    {
        Error(
            Renderer,
            "DeferredPbrLighting: SDL_BeginGPURenderPass failed: %s",
            SDL_GetError());
        return false;
    }

    const SDL_GPUViewport vp = { 0.0f, 0.0f, float(outputWidth), float(outputHeight), 0.0f, 1.0f };
    const SDL_Rect scissor = { 0, 0, int(outputWidth), int(outputHeight) };
    SDL_SetGPUViewport(pass, &vp);
    SDL_SetGPUScissor(pass, &scissor);

    SDL_BindGPUGraphicsPipeline(pass, m_pipeline);

    SDL_GPUTextureSamplerBinding samplers[9] = {};
    samplers[0].texture = gAlbedo;
    samplers[0].sampler = m_nearestSampler;
    samplers[1].texture = gNormal;
    samplers[1].sampler = m_nearestSampler;
    samplers[2].texture = gOrm;
    samplers[2].sampler = m_nearestSampler;
    samplers[3].texture = gEmissive;
    samplers[3].sampler = m_nearestSampler;
    samplers[4].texture = gDepth;
    samplers[4].sampler = m_nearestSampler;
    samplers[5].texture = sunShadowTex;
    samplers[5].sampler = m_nearestSampler;
    samplers[6].texture = torchAtlasTex;
    samplers[6].sampler = m_nearestSampler;
    samplers[7].texture = fogTex;
    samplers[7].sampler = m_linearSampler;
    samplers[8].texture = aoGiTex;
    samplers[8].sampler = m_linearSampler;
    SDL_BindGPUFragmentSamplers(pass, 0u, samplers, 9u);

    SDL_BindGPUFragmentStorageBuffers(pass, 0u, &m_lightStorageBuffer, 1u);

    const glm::mat4 viewProj = DioramaMotion_BuildOrthoViewProj(cam);
    const glm::mat4 invViewProj = glm::inverse(viewProj);
    const DioramaSunShadowState defaultSun;
    const DioramaSunShadowState &sunState =
        (shadowPass != nullptr) ? shadowPass->GetSunShadowState() : defaultSun;

    DeferredPbrGpuUniforms u = {};
    std::memcpy(u.invViewProj, glm::value_ptr(invViewProj), sizeof(u.invViewProj));
    std::memcpy(
        u.sunLightViewProj,
        glm::value_ptr(sunState.lightViewProj),
        sizeof(u.sunLightViewProj));
    u.sunDirAndBias[0] = sunState.sunDirection.x;
    u.sunDirAndBias[1] = sunState.sunDirection.y;
    u.sunDirAndBias[2] = sunState.sunDirection.z;
    u.sunDirAndBias[3] = sunState.depthBias;
    u.sunColorAndIntensity[0] = params.sunColor.r;
    u.sunColorAndIntensity[1] = params.sunColor.g;
    u.sunColorAndIntensity[2] = params.sunColor.b;
    u.sunColorAndIntensity[3] = params.sunIntensity;
    u.skyAmbientAndInt[0] = params.skyAmbientColor.r;
    u.skyAmbientAndInt[1] = params.skyAmbientColor.g;
    u.skyAmbientAndInt[2] = params.skyAmbientColor.b;
    u.skyAmbientAndInt[3] = params.ambientIntensity;
    u.groundAmbientAndEmis[0] = params.groundAmbientColor.r;
    u.groundAmbientAndEmis[1] = params.groundAmbientColor.g;
    u.groundAmbientAndEmis[2] = params.groundAmbientColor.b;
    u.groundAmbientAndEmis[3] = params.emissiveIntensity;
    u.shadowParams[0] = 1.0f / float(std::max(sunState.resolution, 1u));
    u.shadowParams[1] = sunState.pcfRadiusTexels;
    u.shadowParams[2] = sunState.normalBiasPx;
    u.shadowParams[3] = 1.0f / float(kDioramaTorchShadowAtlasSize);
    u.aaAndFogParams[0] = params.specularAaVarianceScale;
    u.aaAndFogParams[1] = params.specularAaMaxVariance;
    u.aaAndFogParams[2] = params.fogContribution;
    u.aaAndFogParams[3] = float(m_uploadedLightCount);
    u.featureFlags[0] = hasSunShadow ? 1.0f : 0.0f;
    u.featureFlags[1] = hasTorchShadow ? 1.0f : 0.0f;
    u.featureFlags[2] = hasFog ? 1.0f : 0.0f;

    uint32_t torchCount = 0u;
    if (hasTorchShadow)
    {
        torchCount = std::min(shadowPass->GetActiveTorchShadowCount(), kDioramaMaxShadowTorches);
        const DioramaTorchShadowSlot *slots = shadowPass->GetActiveTorchShadowSlots();
        for (uint32_t s = 0u; s < torchCount; ++s)
        {
            const int32_t srcIdx = slots[s].sourceLightIndex;
            u.torchShadowInfo[s][0] = float(srcIdx);
            u.torchShadowInfo[s][1] = slots[s].radius;
            u.torchShadowInfo[s][2] = 0.0f;
            u.torchShadowInfo[s][3] = 1.0f;

            if (srcIdx >= 0 && uint32_t(srcIdx) < kDioramaMaxPointLights)
            {
                u.torchLightMask[uint32_t(srcIdx) >> 5u] |= (1u << (uint32_t(srcIdx) & 31u));
            }

            u.torchFrontTile[s][0] = slots[s].frontTile.uvMinX;
            u.torchFrontTile[s][1] = slots[s].frontTile.uvMinY;
            u.torchFrontTile[s][2] = slots[s].frontTile.uvScaleX;
            u.torchFrontTile[s][3] = slots[s].frontTile.uvScaleY;

            u.torchBackTile[s][0] = slots[s].backTile.uvMinX;
            u.torchBackTile[s][1] = slots[s].backTile.uvMinY;
            u.torchBackTile[s][2] = slots[s].backTile.uvScaleX;
            u.torchBackTile[s][3] = slots[s].backTile.uvScaleY;
        }
    }
    u.featureFlags[3] = float(torchCount);
    // Reserved .z channels of uTorchShadowInfo[0..2] carry extended Tier B lighting controls:
    //   [0][2] = sceneAlbedoOverride flag, [1][2] = worldDepthRef (metric 3D PCSS), [2][2] = GTAO+SSGI active.
    u.torchShadowInfo[0][2] = useSceneAlbedo ? 1.0f : 0.0f;
    u.torchShadowInfo[1][2] = worldDepthRef;
    u.torchShadowInfo[2][2] = hasAoGi ? 1.0f : 0.0f;

    SDL_PushGPUFragmentUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));
    SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(pass);
    return true;
#else
    (void)shadowPass;
    (void)froxelFog;
    (void)cam;
    (void)params;
    (void)sceneAlbedoOverride;
    (void)aoGiPass;
    (void)worldDepthRef;
    return true;
#endif
}
