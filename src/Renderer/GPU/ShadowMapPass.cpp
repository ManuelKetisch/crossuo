// SPDX-License-Identifier: AGPL-3.0-or-later

#include "ShadowMapPass.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#endif

namespace {

// Byte-exact match to DioramaSunShadowUniforms in shaders/diorama_shadows.metal.
struct DioramaSunShadowGpuUniforms
{
    float lightViewProj[16];
    float depthParams[4]; // x = worldDepthRef, y = normalBiasPx, z = 0, w = 0
};

// Byte-exact match to DioramaTorchShadowUniforms in shaders/diorama_shadows.metal.
struct DioramaTorchShadowGpuUniforms
{
    float lightPosAndRadius[4]; // xyz = light worldPos, w = radius
    float depthAndHemi[4];      // x = worldDepthRef, y = hemisphereSign (+1/-1), z = 0, w = 0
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

static inline float SafeScaleValue(float s)
{
    return (std::fabs(s) > 1e-4f) ? s : 1.0f;
}

struct RankedTorchCandidate
{
    int32_t lightIndex;
    float score;
    float distSq;
};

#ifndef XUO_HEADLESS_UNIT_TEST
static inline uint64_t HashMix64(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u);
    return h;
}

static inline uint64_t HashChunkRef(uint64_t h, const DioramaGpuChunkDrawRef &chunk)
{
    h = HashMix64(h, uint64_t(chunk.key.mapIndex));
    h = HashMix64(h, uint64_t(uint32_t(chunk.key.blockX)));
    h = HashMix64(h, uint64_t(uint32_t(chunk.key.blockY)));
    h = HashMix64(h, uint64_t(reinterpret_cast<uintptr_t>(chunk.vertexBuffer)));
    h = HashMix64(h, (uint64_t(chunk.opaqueIndexCount) << 32u) | uint64_t(chunk.shadowProxyIndexCount));
    return h;
}

static inline bool ChunkOverlapsTorchSphere(
    const DioramaGpuChunkDrawRef &chunk, float lx, float ly, float radius)
{
    // Derive conservative metric-3D Y bounds from screen-Y + isoDepthKey elevation so
    // upper floors and elevated cliffs (Z > 36) are never falsely culled from torch shadows.
    const float minH =
        ClampFloat((chunk.aabbMin[2] * 22.0f - chunk.aabbMax[1] - 27.94f) * 0.9478673f, -256.0f, 512.0f);
    const float maxH =
        ClampFloat((chunk.aabbMax[2] * 22.0f - chunk.aabbMin[1] - 27.94f) * 0.9478673f, -256.0f, 512.0f);
    const float loH = std::min(minH, maxH) - 16.0f;
    const float hiH = std::max(minH, maxH) + 16.0f;
    const float minMetricY = chunk.aabbMin[1] + std::min(loH, 0.0f) - 24.0f;
    const float maxMetricY = chunk.aabbMax[1] + std::max(hiH, 0.0f) + 24.0f;
    return !(lx + radius < chunk.aabbMin[0] - 24.0f || lx - radius > chunk.aabbMax[0] + 24.0f ||
             ly + radius < minMetricY || ly - radius > maxMetricY);
}

static bool ChunkOverlapsSunFrustum(
    const DioramaGpuChunkDrawRef &chunk, const glm::mat4 &lightViewProj)
{
    // Derive conservative metric-3D AABB from chunk's isometric screen-XY + isoDepthKey bounds.
    const float minH =
        ClampFloat((chunk.aabbMin[2] * 22.0f - chunk.aabbMax[1] - 27.94f) * 0.9478673f, -256.0f, 512.0f);
    const float maxH =
        ClampFloat((chunk.aabbMax[2] * 22.0f - chunk.aabbMin[1] - 27.94f) * 0.9478673f, -256.0f, 512.0f);
    const float loH = std::min(minH, maxH) - 16.0f;
    const float hiH = std::max(minH, maxH) + 16.0f;

    const glm::vec3 bMin(
        chunk.aabbMin[0] - 24.0f,
        chunk.aabbMin[1] + std::min(loH, 0.0f) - 24.0f,
        loH);
    const glm::vec3 bMax(
        chunk.aabbMax[0] + 24.0f,
        chunk.aabbMax[1] + std::max(hiH, 0.0f) + 24.0f,
        hiH);

    const glm::vec3 center = (bMin + bMax) * 0.5f;
    const glm::vec3 halfExt = (bMax - bMin) * 0.5f;

    const glm::vec4 clipC = lightViewProj * glm::vec4(center, 1.0f);
    const float extX = std::fabs(lightViewProj[0][0]) * halfExt.x +
                       std::fabs(lightViewProj[1][0]) * halfExt.y +
                       std::fabs(lightViewProj[2][0]) * halfExt.z;
    const float extY = std::fabs(lightViewProj[0][1]) * halfExt.x +
                       std::fabs(lightViewProj[1][1]) * halfExt.y +
                       std::fabs(lightViewProj[2][1]) * halfExt.z;
    const float extZ = std::fabs(lightViewProj[0][2]) * halfExt.x +
                       std::fabs(lightViewProj[1][2]) * halfExt.y +
                       std::fabs(lightViewProj[2][2]) * halfExt.z;

    if (clipC.x + extX < -1.0f || clipC.x - extX > 1.0f)
    {
        return false;
    }
    if (clipC.y + extY < -1.0f || clipC.y - extY > 1.0f)
    {
        return false;
    }
    if (clipC.z + extZ < 0.0f || clipC.z - extZ > 1.0f)
    {
        return false;
    }
    return true;
}
#endif

} // namespace

DioramaSunShadowState ComputeTexelSnappedOrthoSunMatrix(
    const DioramaOrthoCameraState &cam,
    const DioramaSunShadowConfig &config,
    uint32_t shadowMapResolution)
{
    DioramaSunShadowState state;
    const uint32_t res = (shadowMapResolution > 0u) ? shadowMapResolution : kDioramaSunShadowMapSize;
    state.resolution = res;
    state.sunDirection =
        SafeNormalize3(config.sunDirection, glm::vec3(-0.42f, -0.52f, 0.74f));

    // Derive camera world focus from orthographic viewport center + continuous world origin.
    const float vpW = (cam.viewportWidth > 0) ? float(cam.viewportWidth) : 1280.0f;
    const float vpH = (cam.viewportHeight > 0) ? float(cam.viewportHeight) : 720.0f;
    const float scale = SafeScaleValue(cam.sceneScale);
    const float camCenterX = cam.worldOriginPxX + float(cam.viewportX) + vpW * 0.5f;
    const float camCenterY = cam.worldOriginPxY + float(cam.viewportY) + vpH * 0.5f;

    // Fit orthographic half-extent cleanly around visible viewport (with safety margin)
    // while honoring caller's minimum configured extent.
    const float diagHalf = 0.5f * std::sqrt(vpW * vpW + vpH * vpH) * std::max(scale, 1.0f) * 1.15f;
    const float halfExtent =
        std::max(config.orthoHalfExtentPx > 16.0f ? config.orthoHalfExtentPx : 1152.0f, diagHalf);
    const float cfgDepth =
        (config.orthoDepthRangePx > 64.0f) ? config.orthoDepthRangePx : 1280.0f;
    const float minSafeDepth = halfExtent * 0.85f + 280.0f;
    const float depthRange = std::max(cfgDepth, minSafeDepth);

    // Stable reference up vector avoids gimbal flip when sun is directly overhead.
    const glm::vec3 upRef =
        (std::fabs(state.sunDirection.y) < 0.98f) ? glm::vec3(0.0f, 1.0f, 0.0f)
                                                  : glm::vec3(1.0f, 0.0f, 0.0f);

    // Pure-rotation light view matrix anchored at world origin (0, 0, 0).
    // Keeping the rotation independent of camera translation guarantees that
    // world-space texel-snapping below shifts the shadow grid strictly by integer
    // texels during isometric panning (zero shadow-edge swimming).
    const glm::mat4 lightView =
        glm::lookAt(state.sunDirection, glm::vec3(0.0f, 0.0f, 0.0f), upRef);

    const glm::vec4 focusLS = lightView * glm::vec4(camCenterX, camCenterY, 0.0f, 1.0f);
    const float worldSpan = 2.0f * halfExtent;
    const float texelSize = worldSpan / float(res);

    const float snappedX = std::floor(focusLS.x / texelSize) * texelSize;
    const float snappedY = std::floor(focusLS.y / texelSize) * texelSize;
    // Also snap Z in coarse light-space quanta so sub-pixel camera panning while
    // walking/running never shifts zNear/zFar or induces depth-bias shimmer.
    const float zSnap = 16.0f;
    const float centerZ = std::floor(-focusLS.z / zSnap) * zSnap;

    const glm::mat4 lightProj = glm::orthoZO(
        snappedX - halfExtent,
        snappedX + halfExtent,
        snappedY - halfExtent,
        snappedY + halfExtent,
        centerZ - depthRange,
        centerZ + depthRange);

    state.lightView = lightView;
    state.lightProj = lightProj;
    state.lightViewProj = lightProj * lightView;
    state.worldTexelSizePx = texelSize;
    state.orthoHalfExtentPx = halfExtent;
    state.normalBiasPx = config.normalBiasPx;
    state.depthBias = config.depthBias;
    state.pcfRadiusTexels = config.pcfRadiusTexels;
    return state;
}

DioramaShadowTileRect ShadowMapPass_GetTorchAtlasTileRect(uint32_t tileIndex, uint32_t atlasSize)
{
    DioramaShadowTileRect rect;
    const uint32_t safeAtlas = (atlasSize >= kDioramaTorchAtlasGridCols) ? atlasSize : kDioramaTorchShadowAtlasSize;
    const uint32_t maxTiles = kDioramaTorchAtlasGridCols * kDioramaTorchAtlasGridRows;
    const uint32_t clampedIdx = (tileIndex < maxTiles) ? tileIndex : (maxTiles - 1u);

    const uint32_t col = clampedIdx % kDioramaTorchAtlasGridCols;
    const uint32_t row = clampedIdx / kDioramaTorchAtlasGridCols;
    const uint32_t tileW = safeAtlas / kDioramaTorchAtlasGridCols;
    const uint32_t tileH = safeAtlas / kDioramaTorchAtlasGridRows;

    rect.pixelX = col * tileW;
    rect.pixelY = row * tileH;
    rect.pixelW = tileW;
    rect.pixelH = tileH;
    rect.uvScaleX = float(tileW) / float(safeAtlas);
    rect.uvScaleY = float(tileH) / float(safeAtlas);
    rect.uvMinX = float(rect.pixelX) / float(safeAtlas);
    rect.uvMinY = float(rect.pixelY) / float(safeAtlas);
    return rect;
}

uint32_t ShadowMapPass_SelectTorchShadowCasters(
    const DioramaPointLight *lights,
    uint32_t lightCount,
    const glm::vec3 &cameraFocusWorldPx,
    DioramaTorchShadowSlot outSlots[kDioramaMaxShadowTorches],
    uint32_t maxSlots,
    uint32_t atlasSize)
{
    if (lights == nullptr || lightCount == 0u || outSlots == nullptr || maxSlots == 0u)
    {
        return 0u;
    }

    const uint32_t cap = std::min(maxSlots, kDioramaMaxShadowTorches);
    std::vector<RankedTorchCandidate> candidates;
    candidates.reserve(lightCount);

    for (uint32_t i = 0u; i < lightCount; ++i)
    {
        const DioramaPointLight &l = lights[i];
        if (l.radius <= 1e-3f || l.intensity <= 1e-4f)
        {
            continue;
        }
        const float peakRgb = std::max(l.r, std::max(l.g, l.b));
        if (peakRgb <= 1e-4f)
        {
            continue;
        }
        const float dx = l.worldX - cameraFocusWorldPx.x;
        const float dy = l.worldY - cameraFocusWorldPx.y;
        const float dz = l.worldZ - cameraFocusWorldPx.z;
        const float distSq = dx * dx + dy * dy + dz * dz;
        const float importance =
            (l.intensity * peakRgb * l.radius) / (distSq + l.radius * l.radius + 64.0f);

        RankedTorchCandidate c;
        c.lightIndex = static_cast<int32_t>(i);
        c.score = importance;
        c.distSq = distSq;
        candidates.push_back(c);
    }

    std::sort(
        candidates.begin(),
        candidates.end(),
        [](const RankedTorchCandidate &a, const RankedTorchCandidate &b) {
            if (std::fabs(a.score - b.score) > 1e-7f)
            {
                return a.score > b.score;
            }
            if (std::fabs(a.distSq - b.distSq) > 1e-5f)
            {
                return a.distSq < b.distSq;
            }
            return a.lightIndex < b.lightIndex;
        });

    const uint32_t selectedCount = std::min(cap, static_cast<uint32_t>(candidates.size()));
    for (uint32_t s = 0u; s < selectedCount; ++s)
    {
        const RankedTorchCandidate &c = candidates[s];
        const DioramaPointLight &l = lights[c.lightIndex];
        DioramaTorchShadowSlot &slot = outSlots[s];
        slot.sourceLightIndex = c.lightIndex;
        slot.worldX = l.worldX;
        slot.worldY = l.worldY;
        slot.worldZ = l.worldZ;
        slot.radius = l.radius;
        slot.priorityScore = c.score;
        slot.frontTile = ShadowMapPass_GetTorchAtlasTileRect(s * 2u, atlasSize);
        slot.backTile = ShadowMapPass_GetTorchAtlasTileRect(s * 2u + 1u, atlasSize);
    }
    return selectedCount;
}

bool ShadowMapPass_ComputeDualParaboloidUV(
    const DioramaTorchShadowSlot &slot,
    const glm::vec3 &sampleWorldPx,
    glm::vec2 *outAtlasUv,
    float *outLinearDepth,
    bool *outIsFrontHemisphere)
{
    if (slot.radius <= 1e-3f || outAtlasUv == nullptr || outLinearDepth == nullptr)
    {
        return false;
    }
    const glm::vec3 rel = sampleWorldPx - glm::vec3(slot.worldX, slot.worldY, slot.worldZ);
    const float dist = std::sqrt(glm::dot(rel, rel));
    if (dist <= 1e-4f || dist > slot.radius)
    {
        return false;
    }

    const glm::vec3 dir = rel * (1.0f / dist);
    const bool isFront = (dir.z >= 0.0f);
    const float hemiZ = isFront ? dir.z : -dir.z;
    const float denom = std::max(1.0f + hemiZ, 0.05f);
    const float ndcX = dir.x / denom;
    const float ndcY = dir.y / denom;

    const float localU = ClampFloat(ndcX * 0.5f + 0.5f, 0.0f, 1.0f);
    const float localV = ClampFloat(0.5f - ndcY * 0.5f, 0.0f, 1.0f);

    const DioramaShadowTileRect &tile = isFront ? slot.frontTile : slot.backTile;
    *outAtlasUv = glm::vec2(tile.uvMinX + localU * tile.uvScaleX, tile.uvMinY + localV * tile.uvScaleY);
    *outLinearDepth = ClampFloat(dist / slot.radius, 0.0f, 1.0f);
    if (outIsFrontHemisphere != nullptr)
    {
        *outIsFrontHemisphere = isFront;
    }
    return true;
}

float ShadowMapPass_ComputeSlopeDepthBias(float baseBias, float ndotl, float maxSlopeBias)
{
    const float safeBase = std::max(baseBias, 0.0f);
    const float clampedNdotL = ClampFloat(ndotl, 0.0f, 1.0f);
    const float scaled = safeBase * (1.0f + (1.0f - clampedNdotL) * 2.5f);
    return ClampFloat(scaled, safeBase, std::max(maxSlopeBias, safeBase));
}

uint64_t ShadowMapPass_ComputeVramBytes(bool active, uint32_t sunSize, uint32_t torchAtlasSize)
{
    if (!active)
    {
        return 0ull;
    }
    const uint64_t sunBytes = uint64_t(sunSize) * uint64_t(sunSize) * 4ull;        // D32_FLOAT
    const uint64_t atlasBytes = uint64_t(torchAtlasSize) * uint64_t(torchAtlasSize) * 4ull; // D32_FLOAT
    return sunBytes + atlasBytes;
}

ShadowMapPass::ShadowMapPass()
    : m_sunVs(nullptr)
    , m_depthClearVs(nullptr)
    , m_depthFs(nullptr)
    , m_torchVs(nullptr)
    , m_torchFs(nullptr)
    , m_sunPipeline(nullptr)
    , m_depthClearPipeline(nullptr)
    , m_torchPipeline(nullptr)
    , m_sunShadowTex(nullptr)
    , m_torchAtlasTex(nullptr)
    , m_allocatedBytes(0ull)
    , m_initialized(false)
    , m_allocated(false)
    , m_activeTorchCount(0u)
    , m_lastSunDrawCalls(0u)
    , m_lastTorchDrawCalls(0u)
    , m_sunShadowValid(false)
    , m_cachedSunViewProj(1.0f)
    , m_cachedSunChunksHash(0ull)
    , m_cachedSunCastProxy(true)
    , m_torchAtlasInitialized(false)
    , m_shadowFrameCounter(0ull)
{
}

ShadowMapPass::~ShadowMapPass()
{
    m_sunVs = nullptr;
    m_depthClearVs = nullptr;
    m_depthFs = nullptr;
    m_torchVs = nullptr;
    m_torchFs = nullptr;
    m_sunPipeline = nullptr;
    m_depthClearPipeline = nullptr;
    m_torchPipeline = nullptr;
    m_sunShadowTex = nullptr;
    m_torchAtlasTex = nullptr;
    m_allocatedBytes = 0ull;
    m_initialized = false;
    m_allocated = false;
    m_sunShadowValid = false;
    m_torchAtlasInitialized = false;
}

bool ShadowMapPass::Init(SDL_GPUDevice *device, const uint8_t *metallibData, size_t metallibSize)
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
            "ShadowMapPass: SDL_GPU device does not advertise METALLIB format (formats=0x%x)",
            supported);
        return false;
    }

    SDL_GPUShaderCreateInfo sunVsInfo = {};
    sunVsInfo.code = metallibData;
    sunVsInfo.code_size = metallibSize;
    sunVsInfo.entrypoint = "vs_diorama_sun_shadow";
    sunVsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    sunVsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    sunVsInfo.num_uniform_buffers = 1u;
    m_sunVs = SDL_CreateGPUShader(device, &sunVsInfo);

    SDL_GPUShaderCreateInfo clearVsInfo = {};
    clearVsInfo.code = metallibData;
    clearVsInfo.code_size = metallibSize;
    clearVsInfo.entrypoint = "vs_diorama_depth_clear";
    clearVsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    clearVsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    m_depthClearVs = SDL_CreateGPUShader(device, &clearVsInfo);

    SDL_GPUShaderCreateInfo depthFsInfo = {};
    depthFsInfo.code = metallibData;
    depthFsInfo.code_size = metallibSize;
    depthFsInfo.entrypoint = "fs_diorama_shadow_depth";
    depthFsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    depthFsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    m_depthFs = SDL_CreateGPUShader(device, &depthFsInfo);

    SDL_GPUShaderCreateInfo torchVsInfo = {};
    torchVsInfo.code = metallibData;
    torchVsInfo.code_size = metallibSize;
    torchVsInfo.entrypoint = "vs_diorama_torch_shadow";
    torchVsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    torchVsInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    torchVsInfo.num_uniform_buffers = 1u;
    m_torchVs = SDL_CreateGPUShader(device, &torchVsInfo);

    SDL_GPUShaderCreateInfo torchFsInfo = {};
    torchFsInfo.code = metallibData;
    torchFsInfo.code_size = metallibSize;
    torchFsInfo.entrypoint = "fs_diorama_torch_shadow";
    torchFsInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
    torchFsInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    m_torchFs = SDL_CreateGPUShader(device, &torchFsInfo);

    if (m_sunVs == nullptr || m_depthClearVs == nullptr || m_depthFs == nullptr ||
        m_torchVs == nullptr || m_torchFs == nullptr)
    {
        Error(Renderer, "ShadowMapPass: SDL_CreateGPUShader failed: %s", SDL_GetError());
        Shutdown(device);
        return false;
    }

    SDL_GPUVertexBufferDescription vbDesc = {};
    vbDesc.slot = 0u;
    vbDesc.pitch = uint32_t(sizeof(DioramaWorldVertex));
    vbDesc.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    vbDesc.instance_step_rate = 0u;

    SDL_GPUVertexAttribute attrs[2] = {};
    attrs[0].location = 0u;
    attrs[0].buffer_slot = 0u;
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
    attrs[0].offset = uint32_t(offsetof(DioramaWorldVertex, pos));

    attrs[1].location = 7u;
    attrs[1].buffer_slot = 0u;
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_UINT;
    attrs[1].offset = uint32_t(offsetof(DioramaWorldVertex, materialFlags));

    SDL_GPUGraphicsPipelineCreateInfo pipInfo = {};
    pipInfo.vertex_shader = m_sunVs;
    pipInfo.fragment_shader = m_depthFs;
    pipInfo.vertex_input_state.vertex_buffer_descriptions = &vbDesc;
    pipInfo.vertex_input_state.num_vertex_buffers = 1u;
    pipInfo.vertex_input_state.vertex_attributes = attrs;
    pipInfo.vertex_input_state.num_vertex_attributes = 2u;
    pipInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;

    pipInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    pipInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    pipInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pipInfo.rasterizer_state.enable_depth_bias = true;
    pipInfo.rasterizer_state.depth_bias_constant_factor = 0.75f;
    pipInfo.rasterizer_state.depth_bias_slope_factor = 1.25f;
    pipInfo.rasterizer_state.depth_bias_clamp = 0.008f;
    pipInfo.rasterizer_state.enable_depth_clip = true;

    pipInfo.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;

    pipInfo.depth_stencil_state.enable_depth_test = true;
    pipInfo.depth_stencil_state.enable_depth_write = true;
    pipInfo.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    pipInfo.depth_stencil_state.enable_stencil_test = false;

    pipInfo.target_info.color_target_descriptions = nullptr;
    pipInfo.target_info.num_color_targets = 0u;
    pipInfo.target_info.has_depth_stencil_target = true;
    pipInfo.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;

    m_sunPipeline = SDL_CreateGPUGraphicsPipeline(device, &pipInfo);
    if (m_sunPipeline == nullptr)
    {
        Error(
            Renderer,
            "ShadowMapPass: SDL_CreateGPUGraphicsPipeline(sun) failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    pipInfo.vertex_shader = m_torchVs;
    pipInfo.fragment_shader = m_torchFs;
    m_torchPipeline = SDL_CreateGPUGraphicsPipeline(device, &pipInfo);
    if (m_torchPipeline == nullptr)
    {
        Error(
            Renderer,
            "ShadowMapPass: SDL_CreateGPUGraphicsPipeline(torch) failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    // Tile-local depth-clear pipeline (writes depth=1.0 inside scissor rect during LOADOP_LOAD
    // so static cached torch shadow atlas tiles stay resident across frames without re-rendering).
    SDL_GPUGraphicsPipelineCreateInfo clearPipInfo = {};
    clearPipInfo.vertex_shader = m_depthClearVs;
    clearPipInfo.fragment_shader = m_depthFs;
    clearPipInfo.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    clearPipInfo.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    clearPipInfo.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    clearPipInfo.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    clearPipInfo.rasterizer_state.enable_depth_clip = true;
    clearPipInfo.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    clearPipInfo.depth_stencil_state.enable_depth_test = true;
    clearPipInfo.depth_stencil_state.enable_depth_write = true;
    clearPipInfo.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
    clearPipInfo.target_info.has_depth_stencil_target = true;
    clearPipInfo.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    m_depthClearPipeline = SDL_CreateGPUGraphicsPipeline(device, &clearPipInfo);
    if (m_depthClearPipeline == nullptr)
    {
        Error(
            Renderer,
            "ShadowMapPass: SDL_CreateGPUGraphicsPipeline(depthClear) failed: %s",
            SDL_GetError());
        Shutdown(device);
        return false;
    }

    m_initialized = true;
    Info(
        Renderer,
        "MOD-041 ShadowMapPass initialized (metallib=%zu B, sun=%ux%u D32F, torchAtlas=%ux%u D32F)",
        metallibSize,
        kDioramaSunShadowMapSize,
        kDioramaSunShadowMapSize,
        kDioramaTorchShadowAtlasSize,
        kDioramaTorchShadowAtlasSize);
    return true;
#else
    m_initialized = true;
    return true;
#endif
}

bool ShadowMapPass::EnsureAllocated(SDL_GPUDevice *device, int rendererTier)
{
    if (rendererTier != kDioramaRendererTierB_Diorama)
    {
        ReleaseResources(device);
        return false;
    }
    if (device == nullptr)
    {
        return false;
    }
    if (m_allocated)
    {
        return true;
    }

#ifndef XUO_HEADLESS_UNIT_TEST
    SDL_GPUTextureCreateInfo sunInfo = {};
    sunInfo.type = SDL_GPU_TEXTURETYPE_2D;
    sunInfo.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    sunInfo.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    sunInfo.width = kDioramaSunShadowMapSize;
    sunInfo.height = kDioramaSunShadowMapSize;
    sunInfo.layer_count_or_depth = 1u;
    sunInfo.num_levels = 1u;
    sunInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;

    m_sunShadowTex = SDL_CreateGPUTexture(device, &sunInfo);
    if (m_sunShadowTex == nullptr)
    {
        Error(
            Renderer,
            "ShadowMapPass: SDL_CreateGPUTexture(sunShadow) failed: %s",
            SDL_GetError());
        ReleaseResources(device);
        return false;
    }

    SDL_GPUTextureCreateInfo atlasInfo = sunInfo;
    atlasInfo.width = kDioramaTorchShadowAtlasSize;
    atlasInfo.height = kDioramaTorchShadowAtlasSize;

    m_torchAtlasTex = SDL_CreateGPUTexture(device, &atlasInfo);
    if (m_torchAtlasTex == nullptr)
    {
        Error(
            Renderer,
            "ShadowMapPass: SDL_CreateGPUTexture(torchAtlas) failed: %s",
            SDL_GetError());
        ReleaseResources(device);
        return false;
    }
#else
    m_sunShadowTex = reinterpret_cast<SDL_GPUTexture *>(uintptr_t(0x101u));
    m_torchAtlasTex = reinterpret_cast<SDL_GPUTexture *>(uintptr_t(0x102u));
#endif

    m_allocatedBytes = ShadowMapPass_ComputeVramBytes(true);
    m_allocated = true;
    return true;
}

void ShadowMapPass::ReleaseResources(SDL_GPUDevice *device)
{
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        if (m_sunShadowTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_sunShadowTex);
        }
        if (m_torchAtlasTex != nullptr)
        {
            SDL_ReleaseGPUTexture(device, m_torchAtlasTex);
        }
    }
#else
    (void)device;
#endif
    m_sunShadowTex = nullptr;
    m_torchAtlasTex = nullptr;
    m_allocatedBytes = 0ull;
    m_allocated = false;
    m_activeTorchCount = 0u;
    m_lastSunDrawCalls = 0u;
    m_lastTorchDrawCalls = 0u;
    m_sunShadowValid = false;
    m_cachedSunViewProj = glm::mat4(1.0f);
    m_cachedSunChunksHash = 0ull;
    m_cachedSunCastProxy = true;
    m_torchAtlasInitialized = false;
    for (uint32_t i = 0u; i < kDioramaMaxShadowTorches; ++i)
    {
        m_cachedTorchSlots[i] = CachedTorchSlotState();
    }
}

void ShadowMapPass::Shutdown(SDL_GPUDevice *device)
{
    ReleaseResources(device);
#ifndef XUO_HEADLESS_UNIT_TEST
    if (device != nullptr)
    {
        if (m_sunPipeline != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(device, m_sunPipeline);
        }
        if (m_depthClearPipeline != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(device, m_depthClearPipeline);
        }
        if (m_torchPipeline != nullptr)
        {
            SDL_ReleaseGPUGraphicsPipeline(device, m_torchPipeline);
        }
        if (m_sunVs != nullptr)
        {
            SDL_ReleaseGPUShader(device, m_sunVs);
        }
        if (m_depthClearVs != nullptr)
        {
            SDL_ReleaseGPUShader(device, m_depthClearVs);
        }
        if (m_depthFs != nullptr)
        {
            SDL_ReleaseGPUShader(device, m_depthFs);
        }
        if (m_torchVs != nullptr)
        {
            SDL_ReleaseGPUShader(device, m_torchVs);
        }
        if (m_torchFs != nullptr)
        {
            SDL_ReleaseGPUShader(device, m_torchFs);
        }
    }
#endif
    m_sunPipeline = nullptr;
    m_depthClearPipeline = nullptr;
    m_torchPipeline = nullptr;
    m_sunVs = nullptr;
    m_depthClearVs = nullptr;
    m_depthFs = nullptr;
    m_torchVs = nullptr;
    m_torchFs = nullptr;
    m_initialized = false;
}

bool ShadowMapPass::Execute(
    SDL_GPUDevice *device,
    SDL_GPUCommandBuffer *cmdBuf,
    const std::vector<DioramaGpuChunkDrawRef> &activeChunks,
    const DioramaOrthoCameraState &cam,
    float worldDepthRef,
    const DioramaSunShadowConfig &sunConfig,
    const DioramaPointLight *lights,
    uint32_t lightCount)
{
    m_lastSunDrawCalls = 0u;
    m_lastTorchDrawCalls = 0u;
    m_activeTorchCount = 0u;

    if (!m_initialized || !m_allocated || device == nullptr || cmdBuf == nullptr)
    {
        return false;
    }

    ++m_shadowFrameCounter;
    m_sunState = ComputeTexelSnappedOrthoSunMatrix(cam, sunConfig, kDioramaSunShadowMapSize);

    const float vpW = (cam.viewportWidth > 0) ? float(cam.viewportWidth) : 1280.0f;
    const float vpH = (cam.viewportHeight > 0) ? float(cam.viewportHeight) : 720.0f;
    const glm::vec3 camFocus(
        cam.worldOriginPxX + float(cam.viewportX) + vpW * 0.5f,
        cam.worldOriginPxY + float(cam.viewportY) + vpH * 0.5f,
        0.0f);

    DioramaTorchShadowSlot selected[kDioramaMaxShadowTorches];
    const uint32_t selectedCount = ShadowMapPass_SelectTorchShadowCasters(
        lights, lightCount, camFocus, selected, kDioramaMaxShadowTorches, kDioramaTorchShadowAtlasSize);

#ifndef XUO_HEADLESS_UNIT_TEST
    if (m_sunPipeline == nullptr || m_depthClearPipeline == nullptr || m_torchPipeline == nullptr ||
        m_sunShadowTex == nullptr || m_torchAtlasTex == nullptr)
    {
        return false;
    }

    // -----------------------------------------------------------------------
    // Pass 1: Orthographic Texel-Snapped Sun Shadow Map (2048x2048 D32_FLOAT)
    //         Frustum-culled and cached across frames when matrix + chunks match.
    // -----------------------------------------------------------------------
    std::vector<size_t> sunVisibleChunks;
    sunVisibleChunks.reserve(activeChunks.size());
    uint64_t sunChunksHash = 0xcbf29ce484222325ull;
    for (size_t i = 0u; i < activeChunks.size(); ++i)
    {
        const DioramaGpuChunkDrawRef &chunk = activeChunks[i];
        if (chunk.vertexBuffer == nullptr || chunk.indexBuffer == nullptr)
        {
            continue;
        }
        if (!ChunkOverlapsSunFrustum(chunk, m_sunState.lightViewProj))
        {
            continue;
        }
        sunVisibleChunks.push_back(i);
        sunChunksHash = HashChunkRef(sunChunksHash, chunk);
    }

    const bool sunMatrixSame =
        m_sunShadowValid &&
        (std::memcmp(
             glm::value_ptr(m_sunState.lightViewProj),
             glm::value_ptr(m_cachedSunViewProj),
             sizeof(float) * 16u) == 0);
    const bool sunCacheHit =
        sunMatrixSame && (sunChunksHash == m_cachedSunChunksHash) &&
        (sunConfig.castProxyShadows == m_cachedSunCastProxy);

    if (!sunCacheHit)
    {
        SDL_GPUDepthStencilTargetInfo sunDepthTarget = {};
        sunDepthTarget.texture = m_sunShadowTex;
        sunDepthTarget.clear_depth = 1.0f;
        sunDepthTarget.clear_stencil = 0u;
        sunDepthTarget.load_op = SDL_GPU_LOADOP_CLEAR;
        sunDepthTarget.store_op = SDL_GPU_STOREOP_STORE;
        sunDepthTarget.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        sunDepthTarget.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        sunDepthTarget.cycle = true;

        SDL_GPURenderPass *sunPass = SDL_BeginGPURenderPass(cmdBuf, nullptr, 0u, &sunDepthTarget);
        if (sunPass == nullptr)
        {
            Error(Renderer, "ShadowMapPass: SDL_BeginGPURenderPass(sun) failed: %s", SDL_GetError());
            return false;
        }

        const SDL_GPUViewport sunVp = {
            0.0f, 0.0f, float(kDioramaSunShadowMapSize), float(kDioramaSunShadowMapSize), 0.0f, 1.0f
        };
        const SDL_Rect sunScissor = { 0, 0, int(kDioramaSunShadowMapSize), int(kDioramaSunShadowMapSize) };
        SDL_SetGPUViewport(sunPass, &sunVp);
        SDL_SetGPUScissor(sunPass, &sunScissor);

        if (!sunVisibleChunks.empty())
        {
            SDL_BindGPUGraphicsPipeline(sunPass, m_sunPipeline);

            DioramaSunShadowGpuUniforms sunU = {};
            std::memcpy(sunU.lightViewProj, glm::value_ptr(m_sunState.lightViewProj), sizeof(sunU.lightViewProj));
            sunU.depthParams[0] = worldDepthRef;
            sunU.depthParams[1] = sunConfig.normalBiasPx;
            SDL_PushGPUVertexUniformData(cmdBuf, 0u, &sunU, uint32_t(sizeof(sunU)));

            for (size_t k = 0u; k < sunVisibleChunks.size(); ++k)
            {
                const DioramaGpuChunkDrawRef &chunk = activeChunks[sunVisibleChunks[k]];
                SDL_GPUBufferBinding vbBind = { chunk.vertexBuffer, 0u };
                SDL_GPUBufferBinding ibBind = { chunk.indexBuffer, 0u };
                SDL_BindGPUVertexBuffers(sunPass, 0u, &vbBind, 1u);
                SDL_BindGPUIndexBuffer(sunPass, &ibBind, SDL_GPU_INDEXELEMENTSIZE_32BIT);

                if (chunk.opaqueIndexCount > 0u)
                {
                    SDL_DrawGPUIndexedPrimitives(sunPass, chunk.opaqueIndexCount, 1u, 0u, 0, 0u);
                    ++m_lastSunDrawCalls;
                }
                if (sunConfig.castProxyShadows && chunk.shadowProxyIndexCount > 0u)
                {
                    SDL_DrawGPUIndexedPrimitives(
                        sunPass, chunk.shadowProxyIndexCount, 1u, chunk.shadowProxyIndexOffset, 0, 0u);
                    ++m_lastSunDrawCalls;
                }
            }
        }
        SDL_EndGPURenderPass(sunPass);

        m_sunShadowValid = true;
        m_cachedSunViewProj = m_sunState.lightViewProj;
        m_cachedSunChunksHash = sunChunksHash;
        m_cachedSunCastProxy = sunConfig.castProxyShadows;
    }

    // -----------------------------------------------------------------------
    // Pass 2: Dual-Paraboloid Local Torch Shadow Atlas (2048x2048 D32_FLOAT)
    //         Persistent per-slot tile cache: static Britain lampposts render
    //         once and reuse their atlas tiles across frames (0 draws steady-state!).
    // -----------------------------------------------------------------------
    int32_t assignedSlot[kDioramaMaxShadowTorches];
    bool slotTaken[kDioramaMaxShadowTorches] = {};
    bool slotDirty[kDioramaMaxShadowTorches] = {};
    uint64_t selectedChunkHashes[kDioramaMaxShadowTorches] = {};
    int32_t qPosX[kDioramaMaxShadowTorches] = {};
    int32_t qPosY[kDioramaMaxShadowTorches] = {};
    int32_t qPosZ[kDioramaMaxShadowTorches] = {};
    int32_t qRad[kDioramaMaxShadowTorches] = {};

    for (uint32_t i = 0u; i < selectedCount; ++i)
    {
        assignedSlot[i] = -1;
        qPosX[i] = int32_t(std::floor(selected[i].worldX + 0.5f));
        qPosY[i] = int32_t(std::floor(selected[i].worldY + 0.5f));
        qPosZ[i] = int32_t(std::floor(selected[i].worldZ + 0.5f));
        qRad[i] = int32_t(std::floor(selected[i].radius + 0.5f));

        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t c = 0u; c < activeChunks.size(); ++c)
        {
            const DioramaGpuChunkDrawRef &chunk = activeChunks[c];
            if (chunk.vertexBuffer == nullptr || chunk.indexBuffer == nullptr)
            {
                continue;
            }
            if (ChunkOverlapsTorchSphere(chunk, selected[i].worldX, selected[i].worldY, selected[i].radius))
            {
                h = HashChunkRef(h, chunk);
            }
        }
        selectedChunkHashes[i] = h;
    }

    // 1. Reuse persistent atlas slots for unchanged stationary torches.
    for (uint32_t i = 0u; i < selectedCount; ++i)
    {
        for (uint32_t slotIdx = 0u; slotIdx < kDioramaMaxShadowTorches; ++slotIdx)
        {
            if (slotTaken[slotIdx])
            {
                continue;
            }
            const CachedTorchSlotState &cs = m_cachedTorchSlots[slotIdx];
            if (cs.valid && cs.qWorldX == qPosX[i] && cs.qWorldY == qPosY[i] &&
                cs.qWorldZ == qPosZ[i] && cs.qRadius == qRad[i])
            {
                assignedSlot[i] = int32_t(slotIdx);
                slotTaken[slotIdx] = true;
                slotDirty[slotIdx] =
                    (!m_torchAtlasInitialized || cs.chunksHash != selectedChunkHashes[i] ||
                     cs.castProxy != sunConfig.castProxyShadows);
                m_cachedTorchSlots[slotIdx].lastUsedFrame = m_shadowFrameCounter;
                break;
            }
        }
    }

    // 2. Assign free or LRU slots to newly visible / moved torches.
    for (uint32_t i = 0u; i < selectedCount; ++i)
    {
        if (assignedSlot[i] >= 0)
        {
            continue;
        }
        int32_t bestSlot = -1;
        for (uint32_t slotIdx = 0u; slotIdx < kDioramaMaxShadowTorches; ++slotIdx)
        {
            if (slotTaken[slotIdx])
            {
                continue;
            }
            if (!m_cachedTorchSlots[slotIdx].valid)
            {
                bestSlot = int32_t(slotIdx);
                break;
            }
            if (bestSlot < 0 ||
                m_cachedTorchSlots[slotIdx].lastUsedFrame < m_cachedTorchSlots[bestSlot].lastUsedFrame)
            {
                bestSlot = int32_t(slotIdx);
            }
        }
        if (bestSlot >= 0)
        {
            assignedSlot[i] = bestSlot;
            slotTaken[bestSlot] = true;
            slotDirty[bestSlot] = true;
        }
    }

    // Limit incremental dirty slot updates per frame (2 slots = 4 tiles) on warm atlas frames
    // so teleporting or walking into dense Britain never causes a frame-time spike.
    const uint32_t maxUpdatesThisFrame = m_torchAtlasInitialized ? 2u : kDioramaMaxShadowTorches;
    uint32_t dirtyToRenderCount = 0u;
    uint32_t dirtySelectedIndices[kDioramaMaxShadowTorches] = {};
    bool selectedReady[kDioramaMaxShadowTorches] = {};

    for (uint32_t i = 0u; i < selectedCount; ++i)
    {
        const int32_t slotIdx = assignedSlot[i];
        if (slotIdx < 0)
        {
            continue;
        }
        if (!slotDirty[slotIdx])
        {
            selectedReady[i] = true;
        }
        else if (dirtyToRenderCount < maxUpdatesThisFrame)
        {
            dirtySelectedIndices[dirtyToRenderCount++] = i;
            selectedReady[i] = true;
        }
        else
        {
            // Defer remaining dirty slots to next frame (8ms later) without exposing stale depth.
            m_cachedTorchSlots[slotIdx].valid = false;
            selectedReady[i] = false;
        }
    }

    const bool needFullClear = !m_torchAtlasInitialized;
    if (needFullClear || dirtyToRenderCount > 0u)
    {
        SDL_GPUDepthStencilTargetInfo atlasDepthTarget = {};
        atlasDepthTarget.texture = m_torchAtlasTex;
        atlasDepthTarget.clear_depth = 1.0f;
        atlasDepthTarget.clear_stencil = 0u;
        atlasDepthTarget.load_op = needFullClear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        atlasDepthTarget.store_op = SDL_GPU_STOREOP_STORE;
        atlasDepthTarget.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        atlasDepthTarget.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        atlasDepthTarget.cycle = needFullClear;

        SDL_GPURenderPass *torchPass = SDL_BeginGPURenderPass(cmdBuf, nullptr, 0u, &atlasDepthTarget);
        if (torchPass == nullptr)
        {
            Error(Renderer, "ShadowMapPass: SDL_BeginGPURenderPass(torchAtlas) failed: %s", SDL_GetError());
            return false;
        }

        for (uint32_t d = 0u; d < dirtyToRenderCount; ++d)
        {
            const uint32_t selIdx = dirtySelectedIndices[d];
            const uint32_t slotIdx = uint32_t(assignedSlot[selIdx]);
            const DioramaTorchShadowSlot &src = selected[selIdx];
            const float radius = src.radius;
            const DioramaShadowTileRect frontTile =
                ShadowMapPass_GetTorchAtlasTileRect(slotIdx * 2u, kDioramaTorchShadowAtlasSize);
            const DioramaShadowTileRect backTile =
                ShadowMapPass_GetTorchAtlasTileRect(slotIdx * 2u + 1u, kDioramaTorchShadowAtlasSize);

            for (uint32_t hemi = 0u; hemi < 2u; ++hemi)
            {
                const DioramaShadowTileRect &tile = (hemi == 0u) ? frontTile : backTile;
                const SDL_GPUViewport tileVp = {
                    float(tile.pixelX),
                    float(tile.pixelY),
                    float(tile.pixelW),
                    float(tile.pixelH),
                    0.0f,
                    1.0f
                };
                const SDL_Rect tileScissor = {
                    int(tile.pixelX), int(tile.pixelY), int(tile.pixelW), int(tile.pixelH)
                };
                SDL_SetGPUViewport(torchPass, &tileVp);
                SDL_SetGPUScissor(torchPass, &tileScissor);

                if (!needFullClear)
                {
                    SDL_BindGPUGraphicsPipeline(torchPass, m_depthClearPipeline);
                    SDL_DrawGPUPrimitives(torchPass, 3u, 1u, 0u, 0u);
                }

                if (!activeChunks.empty())
                {
                    SDL_BindGPUGraphicsPipeline(torchPass, m_torchPipeline);

                    DioramaTorchShadowGpuUniforms tu = {};
                    tu.lightPosAndRadius[0] = src.worldX;
                    tu.lightPosAndRadius[1] = src.worldY;
                    tu.lightPosAndRadius[2] = src.worldZ;
                    tu.lightPosAndRadius[3] = radius;
                    tu.depthAndHemi[0] = worldDepthRef;
                    tu.depthAndHemi[1] = (hemi == 0u) ? 1.0f : -1.0f;
                    SDL_PushGPUVertexUniformData(cmdBuf, 0u, &tu, uint32_t(sizeof(tu)));

                    for (size_t c = 0u; c < activeChunks.size(); ++c)
                    {
                        const DioramaGpuChunkDrawRef &chunk = activeChunks[c];
                        if (chunk.vertexBuffer == nullptr || chunk.indexBuffer == nullptr)
                        {
                            continue;
                        }
                        if (!ChunkOverlapsTorchSphere(chunk, src.worldX, src.worldY, radius))
                        {
                            continue;
                        }

                        SDL_GPUBufferBinding vbBind = { chunk.vertexBuffer, 0u };
                        SDL_GPUBufferBinding ibBind = { chunk.indexBuffer, 0u };
                        SDL_BindGPUVertexBuffers(torchPass, 0u, &vbBind, 1u);
                        SDL_BindGPUIndexBuffer(torchPass, &ibBind, SDL_GPU_INDEXELEMENTSIZE_32BIT);

                        if (chunk.opaqueIndexCount > 0u)
                        {
                            SDL_DrawGPUIndexedPrimitives(torchPass, chunk.opaqueIndexCount, 1u, 0u, 0, 0u);
                            ++m_lastTorchDrawCalls;
                        }
                        if (sunConfig.castProxyShadows && chunk.shadowProxyIndexCount > 0u)
                        {
                            SDL_DrawGPUIndexedPrimitives(
                                torchPass, chunk.shadowProxyIndexCount, 1u, chunk.shadowProxyIndexOffset, 0, 0u);
                            ++m_lastTorchDrawCalls;
                        }
                    }
                }
            }

            CachedTorchSlotState &cs = m_cachedTorchSlots[slotIdx];
            cs.valid = true;
            cs.qWorldX = qPosX[selIdx];
            cs.qWorldY = qPosY[selIdx];
            cs.qWorldZ = qPosZ[selIdx];
            cs.qRadius = qRad[selIdx];
            cs.chunksHash = selectedChunkHashes[selIdx];
            cs.castProxy = sunConfig.castProxyShadows;
            cs.lastUsedFrame = m_shadowFrameCounter;
        }

        SDL_EndGPURenderPass(torchPass);
        m_torchAtlasInitialized = true;
    }

    // Export all ready active torch slots with their persistent atlas tile rects.
    uint32_t outCount = 0u;
    for (uint32_t i = 0u; i < selectedCount; ++i)
    {
        if (!selectedReady[i] || assignedSlot[i] < 0)
        {
            continue;
        }
        const uint32_t slotIdx = uint32_t(assignedSlot[i]);
        DioramaTorchShadowSlot &dst = m_torchSlots[outCount++];
        dst = selected[i];
        dst.frontTile = ShadowMapPass_GetTorchAtlasTileRect(slotIdx * 2u, kDioramaTorchShadowAtlasSize);
        dst.backTile = ShadowMapPass_GetTorchAtlasTileRect(slotIdx * 2u + 1u, kDioramaTorchShadowAtlasSize);
    }
    m_activeTorchCount = outCount;
    return true;
#else
    for (uint32_t i = 0u; i < selectedCount; ++i)
    {
        m_torchSlots[i] = selected[i];
    }
    m_activeTorchCount = selectedCount;
    (void)activeChunks;
    (void)worldDepthRef;
    return true;
#endif
}
