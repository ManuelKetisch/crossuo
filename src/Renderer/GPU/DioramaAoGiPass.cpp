// SPDX-License-Identifier: AGPL-3.0-or-later

#include "DioramaAoGiPass.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#endif

namespace {

// Byte-exact match to AoGiUniforms in shaders/diorama_gtao_gi.metal.
struct AoGiGpuUniforms
{
    float invViewProj[16];
    float halfSizeAndInv[4];
    float fullSizeAndInv[4];
    float params[4];
    float misc[4];
};

// Byte-exact match to AoGiBilateralUniforms in shaders/diorama_gtao_gi.metal.
struct AoGiBilateralGpuUniforms
{
    float invViewProj[16];
    float halfSizeAndInv[4];
    float sigmas[4];
    float axisAndPad[4]; // xy = separable blur direction (1,0) or (0,1), zw = reserved
};

static constexpr uint32_t kDioramaAoGiMaxDim = 768u;

static inline float ClampF(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

#ifndef XUO_HEADLESS_UNIT_TEST
static inline uint32_t DivRoundUp(uint32_t n, uint32_t d)
{
    return (n + d - 1u) / d;
}
#endif

} // namespace

glm::vec3 DioramaAoGi_ToMetric3D(const glm::vec3 &worldPos, float worldDepthRef)
{
    const float hPx =
        (worldPos.z * 22.0f - (worldPos.y - worldDepthRef * 22.0f) - 27.94f) * 0.9478673f;
    return glm::vec3(worldPos.x, worldPos.y + hPx, hPx);
}

float DioramaAoGi_ComputePcssPenumbraTexels(
    float receiverDepth,
    float avgBlockerDepth,
    float lightSizeTexels,
    float minRadiusTexels,
    float maxRadiusTexels)
{
    const float safeMin = std::max(minRadiusTexels, 0.25f);
    const float safeMax = std::max(maxRadiusTexels, safeMin);
    if (avgBlockerDepth >= receiverDepth)
    {
        return safeMin;
    }
    const float blockerDist = std::max(receiverDepth - avgBlockerDepth, 0.0f);
    // Orthographic sun light: penumbra width scales linearly with receiver-to-blocker distance.
    const float penumbra = safeMin + blockerDist * std::max(lightSizeTexels, 0.0f);
    return ClampF(penumbra, safeMin, safeMax);
}

void DioramaAoGi_ComputeTargetDims(
    uint32_t fullWidth, uint32_t fullHeight, uint32_t *outWidth, uint32_t *outHeight)
{
    if (fullWidth == 0u || fullHeight == 0u)
    {
        if (outWidth != nullptr) *outWidth = 0u;
        if (outHeight != nullptr) *outHeight = 0u;
        return;
    }
    uint32_t w = std::max(1u, (fullWidth + 1u) / 2u);
    uint32_t h = std::max(1u, (fullHeight + 1u) / 2u);
    const uint32_t maxSide = std::max(w, h);
    if (maxSide > kDioramaAoGiMaxDim)
    {
        const double scale = double(kDioramaAoGiMaxDim) / double(maxSide);
        w = std::max(1u, uint32_t(std::floor(double(w) * scale + 0.5)));
        h = std::max(1u, uint32_t(std::floor(double(h) * scale + 0.5)));
    }
    if (outWidth != nullptr) *outWidth = w;
    if (outHeight != nullptr) *outHeight = h;
}

uint64_t DioramaAoGi_ComputeVramBytes(uint32_t fullWidth, uint32_t fullHeight, bool active)
{
    if (!active || fullWidth == 0u || fullHeight == 0u)
    {
        return 0ull;
    }
    uint32_t halfW = 0u;
    uint32_t halfH = 0u;
    DioramaAoGi_ComputeTargetDims(fullWidth, fullHeight, &halfW, &halfH);
    // Two adaptive half-res RGBA16F textures (8 bytes/texel): ping-pong raw + bilateral denoised.
    return uint64_t(halfW) * uint64_t(halfH) * 8ull * 2ull;
}

DioramaAoGiPass::DioramaAoGiPass()
    : m_gtaoGiPipeline(nullptr)
    , m_bilateralPipeline(nullptr)
    , m_nearestSampler(nullptr)
    , m_linearSampler(nullptr)
    , m_rawTex(nullptr)
    , m_filteredTex(nullptr)
    , m_halfWidth(0u)
    , m_halfHeight(0u)
    , m_fullWidth(0u)
    , m_fullHeight(0u)
    , m_frameIndex(0u)
    , m_allocatedBytes(0ull)
    , m_initialized(false)
    , m_allocated(false)
{
}

DioramaAoGiPass::~DioramaAoGiPass()
{
    m_gtaoGiPipeline = nullptr;
    m_bilateralPipeline = nullptr;
    m_nearestSampler = nullptr;
    m_linearSampler = nullptr;
    m_rawTex = nullptr;
    m_filteredTex = nullptr;
    m_allocatedBytes = 0ull;
    m_initialized = false;
    m_allocated = false;
}

bool DioramaAoGiPass::Init(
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
        return false;
    }

    SDL_GPUComputePipelineCreateInfo mainInfo = {};
    mainInfo.code = metallibData;
    mainInfo.code_size = metallibSize;
    mainInfo.entrypoint = "gtao_ssgi_cs";
    mainInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    mainInfo.num_samplers = 3u;
    mainInfo.num_readonly_storage_textures = 0u;
    mainInfo.num_readonly_storage_buffers = 0u;
    mainInfo.num_readwrite_storage_textures = 1u;
    mainInfo.num_readwrite_storage_buffers = 0u;
    mainInfo.num_uniform_buffers = 1u;
    mainInfo.threadcount_x = 8u;
    mainInfo.threadcount_y = 8u;
    mainInfo.threadcount_z = 1u;
    m_gtaoGiPipeline = SDL_CreateGPUComputePipeline(device, &mainInfo);

    SDL_GPUComputePipelineCreateInfo bilatInfo = mainInfo;
    bilatInfo.entrypoint = "gtao_ssgi_bilateral_cs";
    m_bilateralPipeline = SDL_CreateGPUComputePipeline(device, &bilatInfo);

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

    if (m_gtaoGiPipeline == nullptr || m_bilateralPipeline == nullptr ||
        m_nearestSampler == nullptr || m_linearSampler == nullptr)
    {
        Error(Renderer, "DioramaAoGiPass: compute pipeline/sampler creation failed: %s", SDL_GetError());
        Shutdown(device);
        return false;
    }

    m_initialized = true;
    Info(Renderer, "Tier B DioramaAoGiPass initialized (GTAO + 1-bounce SSGI, metallib=%zu B)", metallibSize);
    return true;
#else
    m_initialized = true;
    return true;
#endif
}

bool DioramaAoGiPass::EnsureAllocated(
    SDL_GPUDevice *device, uint32_t fullWidth, uint32_t fullHeight, int rendererTier)
{
    if (rendererTier != kDioramaRendererTierB_Diorama || fullWidth == 0u || fullHeight == 0u)
    {
        ReleaseResources(device);
        return false;
    }

    uint32_t halfW = 0u;
    uint32_t halfH = 0u;
    DioramaAoGi_ComputeTargetDims(fullWidth, fullHeight, &halfW, &halfH);
    if (m_allocated && m_halfWidth == halfW && m_halfHeight == halfH &&
        m_fullWidth == fullWidth && m_fullHeight == fullHeight)
    {
        return true;
    }

    ReleaseResources(device);

#ifndef XUO_HEADLESS_UNIT_TEST
    if (device == nullptr)
    {
        return false;
    }

    SDL_GPUTextureCreateInfo texInfo = {};
    texInfo.type = SDL_GPU_TEXTURETYPE_2D;
    texInfo.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    texInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    texInfo.width = halfW;
    texInfo.height = halfH;
    texInfo.layer_count_or_depth = 1u;
    texInfo.num_levels = 1u;
    texInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;

    m_rawTex = SDL_CreateGPUTexture(device, &texInfo);
    m_filteredTex = SDL_CreateGPUTexture(device, &texInfo);
    if (m_rawTex == nullptr || m_filteredTex == nullptr)
    {
        Error(Renderer, "DioramaAoGiPass: failed to create half-res textures (%ux%u): %s", halfW, halfH, SDL_GetError());
        ReleaseResources(device);
        return false;
    }
#endif

    m_halfWidth = halfW;
    m_halfHeight = halfH;
    m_fullWidth = fullWidth;
    m_fullHeight = fullHeight;
    m_allocatedBytes = DioramaAoGi_ComputeVramBytes(fullWidth, fullHeight, true);
    m_allocated = true;
    return true;
}

void DioramaAoGiPass::ReleaseResources(SDL_GPUDevice *device)
{
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        if (m_rawTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_rawTex);
        }
        if (m_filteredTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_filteredTex);
        }
    }
#else
    (void)device;
#endif
    m_rawTex = nullptr;
    m_filteredTex = nullptr;
    m_halfWidth = 0u;
    m_halfHeight = 0u;
    m_fullWidth = 0u;
    m_fullHeight = 0u;
    m_allocatedBytes = 0ull;
    m_allocated = false;
}

void DioramaAoGiPass::Shutdown(SDL_GPUDevice *device)
{
    ReleaseResources(device);
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        if (m_gtaoGiPipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(device, m_gtaoGiPipeline);
        }
        if (m_bilateralPipeline != nullptr)
        {
            SDL_ReleaseGPUComputePipeline(device, m_bilateralPipeline);
        }
        if (m_nearestSampler != nullptr)
        {
            SDL_ReleaseGPUSampler(device, m_nearestSampler);
        }
        if (m_linearSampler != nullptr)
        {
            SDL_ReleaseGPUSampler(device, m_linearSampler);
        }
    }
#endif
    m_gtaoGiPipeline = nullptr;
    m_bilateralPipeline = nullptr;
    m_nearestSampler = nullptr;
    m_linearSampler = nullptr;
    m_initialized = false;
}

bool DioramaAoGiPass::Execute(
    SDL_GPUDevice *device,
    SDL_GPUCommandBuffer *cmdBuf,
    const DioramaGBuffer &gbuffer,
    SDL_GPUTexture *sceneColorTex,
    const DioramaOrthoCameraState &cam,
    float worldDepthRef,
    const DioramaAoGiSettings &settings)
{
    if (!m_initialized || !m_allocated || device == nullptr || cmdBuf == nullptr ||
        !gbuffer.IsAllocated() || sceneColorTex == nullptr)
    {
        return false;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    SDL_GPUTexture *gDepth = gbuffer.GetDepth();
    SDL_GPUTexture *gNormal = gbuffer.GetWorldNormal();
    if (gDepth == nullptr || gNormal == nullptr || m_rawTex == nullptr || m_filteredTex == nullptr)
    {
        return false;
    }

    const glm::mat4 viewProj = DioramaMotion_BuildOrthoViewProj(cam);
    const glm::mat4 invViewProj = glm::inverse(viewProj);
    const uint32_t groupsX = DivRoundUp(m_halfWidth, 8u);
    const uint32_t groupsY = DivRoundUp(m_halfHeight, 8u);

    // Pass 1: Adaptive Half-Res Horizon GTAO + 1-Bounce Diffuse SSGI -> m_filteredTex (raw)
    {
        SDL_GPUStorageTextureReadWriteBinding outBind = {};
        outBind.texture = m_filteredTex;
        outBind.mip_level = 0u;
        outBind.layer = 0u;
        outBind.cycle = true;

        SDL_GPUComputePass *pass =
            SDL_BeginGPUComputePass(cmdBuf, &outBind, 1u, nullptr, 0u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_gtaoGiPipeline);

        SDL_GPUTextureSamplerBinding samplers[3] = {};
        samplers[0] = { gDepth, m_nearestSampler };
        samplers[1] = { gNormal, m_nearestSampler };
        samplers[2] = { sceneColorTex, m_linearSampler };
        SDL_BindGPUComputeSamplers(pass, 0u, samplers, 3u);

        const float resScale =
            (cam.viewportWidth > 0)
                ? ClampF(float(m_fullWidth) / float(cam.viewportWidth), 0.5f, 4.0f)
                : 1.0f;

        AoGiGpuUniforms u = {};
        std::memcpy(u.invViewProj, glm::value_ptr(invViewProj), sizeof(u.invViewProj));
        u.halfSizeAndInv[0] = float(m_halfWidth);
        u.halfSizeAndInv[1] = float(m_halfHeight);
        u.halfSizeAndInv[2] = 1.0f / float(m_halfWidth);
        u.halfSizeAndInv[3] = 1.0f / float(m_halfHeight);
        u.fullSizeAndInv[0] = float(m_fullWidth);
        u.fullSizeAndInv[1] = float(m_fullHeight);
        u.fullSizeAndInv[2] = 1.0f / float(m_fullWidth);
        u.fullSizeAndInv[3] = 1.0f / float(m_fullHeight);
        u.params[0] = worldDepthRef;
        u.params[1] = settings.radiusPx * resScale;
        u.params[2] = settings.aoStrength;
        u.params[3] = settings.giStrength;
        u.misc[0] = settings.maxMetricDistPx;
        u.misc[1] = float(m_frameIndex++);
        u.misc[2] = settings.giRadianceCap;
        u.misc[3] = 0.0f;

        SDL_PushGPUComputeUniformData(cmdBuf, 0u, &u, uint32_t(sizeof(u)));
        SDL_DispatchGPUCompute(pass, groupsX, groupsY, 1u);
        SDL_EndGPUComputePass(pass);
    }

    // Pass 2A & 2B: Separable 5-tap Horizontal + 5-tap Vertical Depth- & Normal-Aware Bilateral
    // Denoise (10 taps total vs 25 taps 2D = 2.5x faster, zero extra VRAM via ping-pong!).
    AoGiBilateralGpuUniforms bilatU = {};
    std::memcpy(bilatU.invViewProj, glm::value_ptr(invViewProj), sizeof(bilatU.invViewProj));
    bilatU.halfSizeAndInv[0] = float(m_halfWidth);
    bilatU.halfSizeAndInv[1] = float(m_halfHeight);
    bilatU.halfSizeAndInv[2] = 1.0f / float(m_halfWidth);
    bilatU.halfSizeAndInv[3] = 1.0f / float(m_halfHeight);
    bilatU.sigmas[0] = worldDepthRef;
    bilatU.sigmas[1] = settings.bilateralHeightSigmaPx;
    bilatU.sigmas[2] = settings.bilateralSpatialSigma;
    bilatU.sigmas[3] = settings.bilateralNormalPower;

    for (int axis = 0; axis < 2; ++axis)
    {
        SDL_GPUTexture *srcAoGi = (axis == 0) ? m_filteredTex : m_rawTex;
        SDL_GPUTexture *dstAoGi = (axis == 0) ? m_rawTex : m_filteredTex;

        SDL_GPUStorageTextureReadWriteBinding outBind = {};
        outBind.texture = dstAoGi;
        outBind.mip_level = 0u;
        outBind.layer = 0u;
        outBind.cycle = true;

        SDL_GPUComputePass *pass =
            SDL_BeginGPUComputePass(cmdBuf, &outBind, 1u, nullptr, 0u);
        if (pass == nullptr)
        {
            return false;
        }
        SDL_BindGPUComputePipeline(pass, m_bilateralPipeline);

        SDL_GPUTextureSamplerBinding samplers[3] = {};
        samplers[0] = { srcAoGi, m_nearestSampler };
        samplers[1] = { gDepth, m_nearestSampler };
        samplers[2] = { gNormal, m_nearestSampler };
        SDL_BindGPUComputeSamplers(pass, 0u, samplers, 3u);

        bilatU.axisAndPad[0] = (axis == 0) ? 1.0f : 0.0f;
        bilatU.axisAndPad[1] = (axis == 0) ? 0.0f : 1.0f;
        bilatU.axisAndPad[2] = 0.0f;
        bilatU.axisAndPad[3] = 0.0f;

        SDL_PushGPUComputeUniformData(cmdBuf, 0u, &bilatU, uint32_t(sizeof(bilatU)));
        SDL_DispatchGPUCompute(pass, groupsX, groupsY, 1u);
        SDL_EndGPUComputePass(pass);
    }
    return true;
#else
    (void)gbuffer;
    (void)sceneColorTex;
    (void)cam;
    (void)worldDepthRef;
    (void)settings;
    ++m_frameIndex;
    return true;
#endif
}
