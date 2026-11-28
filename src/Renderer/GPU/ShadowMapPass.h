// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>
#include <SDL3/SDL_gpu.h>
#include <glm/glm.hpp>

#include "DioramaGBuffer.h"
#include "DioramaWorldPass.h"
#include "MotionVectorPass.h"

// ---------------------------------------------------------------------------
// MOD-041 / ADR-006: Real 3D Orthographic Shadow Maps (Sun + Local Torch Atlas)
//
// Features:
//   1. Tightly-fitted 2048x2048 D32_FLOAT orthographic sun shadow map (16 MiB)
//      with world-space texel-snapping (ComputeTexelSnappedOrthoSunMatrix) so
//      isometric camera panning produces zero shadow swimming.
//   2. 2048x2048 D32_FLOAT dual-paraboloid local torch shadow atlas (16 MiB)
//      partitioned into a 4x4 grid of 512x512 tiles, supporting up to 8 full
//      360-degree omnidirectional local shadow-casting torches/braziers
//      (2 hemispheres per torch = 16 tiles total).
//   3. Directly consumes DioramaWorldPass::GetActiveDrawChunks() without
//      duplicating world meshes or vertex/index buffers.
//   4. Lazy allocation strictly on RendererTier == 2 (0 B when inactive;
//      32 MiB = 33,554,432 B when active).
//   5. Shader bytecode injection seam: Init(device, metallibData, metallibSize)
//      has zero compile-time dependency on build-dir ShaderCross headers.
// ---------------------------------------------------------------------------

static constexpr uint32_t kDioramaSunShadowMapSize = 2048u;
static constexpr uint32_t kDioramaTorchShadowAtlasSize = 2048u;
static constexpr uint32_t kDioramaTorchAtlasGridCols = 4u;
static constexpr uint32_t kDioramaTorchAtlasGridRows = 4u;
static constexpr uint32_t kDioramaTorchAtlasTileSize =
    kDioramaTorchShadowAtlasSize / kDioramaTorchAtlasGridCols; // 512
static constexpr uint32_t kDioramaMaxShadowTorches = 8u;       // 8 * 2 hemispheres = 16 tiles
static constexpr uint32_t kDioramaMaxPointLights = 128u;

// Shared 32-byte POD dynamic point light struct (used by MOD-041 shadows/froxels/PBR
// and MOD-042 spell VFX light emitters).
struct DioramaPointLight
{
    float worldX = 0.0f;
    float worldY = 0.0f;
    float worldZ = 0.0f;
    float radius = 0.0f;
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float intensity = 0.0f;
};
static_assert(sizeof(DioramaPointLight) == 32u, "DioramaPointLight must stay 32 bytes");

struct DioramaSunShadowConfig
{
    // Unit direction pointing TOWARD the sun in diorama metric-3D space (+X East, +Y South, +Z Up).
    // Negative Y puts the sun in the Northern sky so buildings, roofs, and trees cast clean
    // diagonal shadows forward into visible courtyards, streets, and grass.
    glm::vec3 sunDirection = glm::vec3(-0.56f, -0.44f, 0.70f);
    // Half-width/height of the orthographic shadow frustum in logical UO pixels.
    float orthoHalfExtentPx = 1152.0f;
    // Half-depth of the orthographic shadow frustum along the light view axis.
    float orthoDepthRangePx = 1280.0f;
    // Slope/normal shadow receiver bias parameters for FroxelVolumetricFog & DeferredPbrLighting.
    float normalBiasPx = 1.25f;
    float depthBias = 0.0008f;
    float pcfRadiusTexels = 1.50f;
    bool castProxyShadows = true;
};

struct DioramaSunShadowState
{
    glm::mat4 lightView = glm::mat4(1.0f);
    glm::mat4 lightProj = glm::mat4(1.0f);
    glm::mat4 lightViewProj = glm::mat4(1.0f);
    glm::vec3 sunDirection = glm::vec3(0.0f, 0.0f, 1.0f);
    float worldTexelSizePx = 1.0f;
    float orthoHalfExtentPx = 1152.0f;
    float normalBiasPx = 1.5f;
    float depthBias = 0.0012f;
    float pcfRadiusTexels = 1.25f;
    uint32_t resolution = kDioramaSunShadowMapSize;
};

struct DioramaShadowTileRect
{
    uint32_t pixelX = 0u;
    uint32_t pixelY = 0u;
    uint32_t pixelW = 0u;
    uint32_t pixelH = 0u;
    float uvMinX = 0.0f;
    float uvMinY = 0.0f;
    float uvScaleX = 0.0f;
    float uvScaleY = 0.0f;
};

struct DioramaTorchShadowSlot
{
    int32_t sourceLightIndex = -1;
    float worldX = 0.0f;
    float worldY = 0.0f;
    float worldZ = 0.0f;
    float radius = 0.0f;
    float priorityScore = 0.0f;
    DioramaShadowTileRect frontTile; // +Z paraboloid hemisphere
    DioramaShadowTileRect backTile;  // -Z paraboloid hemisphere
};

// Pure CPU math & budget helpers (zero SDL3 link dependencies; safe under XUO_HEADLESS_UNIT_TEST).

// Computes a texel-snapped orthographic sun view-projection matrix centered near
// the active diorama camera viewport so fractional camera panning causes zero
// shadow-edge swimming.
DioramaSunShadowState ComputeTexelSnappedOrthoSunMatrix(
    const DioramaOrthoCameraState &cam,
    const DioramaSunShadowConfig &config,
    uint32_t shadowMapResolution = kDioramaSunShadowMapSize);

// Computes pixel + UV rect for a single 4x4 tile index [0..15] in the torch shadow atlas.
DioramaShadowTileRect ShadowMapPass_GetTorchAtlasTileRect(
    uint32_t tileIndex, uint32_t atlasSize = kDioramaTorchShadowAtlasSize);

// Prioritizes and packs up to kDioramaMaxShadowTorches local point lights into
// non-overlapping dual-paraboloid tile pairs in the torch shadow atlas.
uint32_t ShadowMapPass_SelectTorchShadowCasters(
    const DioramaPointLight *lights,
    uint32_t lightCount,
    const glm::vec3 &cameraFocusWorldPx,
    DioramaTorchShadowSlot outSlots[kDioramaMaxShadowTorches],
    uint32_t maxSlots = kDioramaMaxShadowTorches,
    uint32_t atlasSize = kDioramaTorchShadowAtlasSize);

// Evaluates dual-paraboloid atlas UV and normalized linear distance depth for a
// sample position relative to a shadow-casting torch slot. Returns false if outside radius.
bool ShadowMapPass_ComputeDualParaboloidUV(
    const DioramaTorchShadowSlot &slot,
    const glm::vec3 &sampleWorldPx,
    glm::vec2 *outAtlasUv,
    float *outLinearDepth,
    bool *outIsFrontHemisphere = nullptr);

// Computes receiver normal-offset + slope bias for PCF shadow sampling.
float ShadowMapPass_ComputeSlopeDepthBias(
    float baseBias, float ndotl, float maxSlopeBias = 0.0045f);

// Returns exact GPU VRAM bytes for ShadowMapPass when active (0 B when inactive).
uint64_t ShadowMapPass_ComputeVramBytes(
    bool active,
    uint32_t sunSize = kDioramaSunShadowMapSize,
    uint32_t torchAtlasSize = kDioramaTorchShadowAtlasSize);

class ShadowMapPass
{
public:
    ShadowMapPass();
    ~ShadowMapPass();

    ShadowMapPass(const ShadowMapPass &) = delete;
    ShadowMapPass &operator=(const ShadowMapPass &) = delete;

    // Initializes shadow shaders & depth-only graphics pipelines from caller-supplied
    // offline-compiled Metal bytecode (diorama_shadows.metallib).
    bool Init(SDL_GPUDevice *device, const uint8_t *metallibData, size_t metallibSize);

    // Lazily allocates sun + torch D32_FLOAT targets ONLY when rendererTier == 2.
    // Releases textures (0 B) when rendererTier != 2.
    bool EnsureAllocated(SDL_GPUDevice *device, int rendererTier);

    // Releases shadow textures while keeping pipelines alive (0 B VRAM).
    void ReleaseResources(SDL_GPUDevice *device);

    // Full cleanup of textures, shaders, and pipelines.
    void Shutdown(SDL_GPUDevice *device);

    bool IsReady() const { return m_initialized; }
    bool IsAllocated() const { return m_allocated; }
    uint64_t GetAllocatedBytes() const { return m_allocated ? m_allocatedBytes : 0ull; }

    SDL_GPUTexture *GetSunShadowMap() const { return m_allocated ? m_sunShadowTex : nullptr; }
    SDL_GPUTexture *GetTorchShadowAtlas() const { return m_allocated ? m_torchAtlasTex : nullptr; }

    const DioramaSunShadowState &GetSunShadowState() const { return m_sunState; }
    uint32_t GetActiveTorchShadowCount() const { return m_activeTorchCount; }
    const DioramaTorchShadowSlot *GetActiveTorchShadowSlots() const { return m_torchSlots; }

    // Renders the sun orthographic shadow map and active local torch shadow atlas tiles
    // directly from DioramaWorldPass::GetActiveDrawChunks().
    bool Execute(
        SDL_GPUDevice *device,
        SDL_GPUCommandBuffer *cmdBuf,
        const std::vector<DioramaGpuChunkDrawRef> &activeChunks,
        const DioramaOrthoCameraState &cam,
        float worldDepthRef,
        const DioramaSunShadowConfig &sunConfig,
        const DioramaPointLight *lights,
        uint32_t lightCount);

    uint32_t GetLastSunDrawCalls() const { return m_lastSunDrawCalls; }
    uint32_t GetLastTorchDrawCalls() const { return m_lastTorchDrawCalls; }

private:
    struct CachedTorchSlotState
    {
        bool valid = false;
        int32_t qWorldX = 0;
        int32_t qWorldY = 0;
        int32_t qWorldZ = 0;
        int32_t qRadius = 0;
        uint64_t chunksHash = 0ull;
        bool castProxy = true;
        uint64_t lastUsedFrame = 0ull;
    };

    SDL_GPUShader *m_sunVs;
    SDL_GPUShader *m_depthClearVs;
    SDL_GPUShader *m_depthFs;
    SDL_GPUShader *m_torchVs;
    SDL_GPUShader *m_torchFs;
    SDL_GPUGraphicsPipeline *m_sunPipeline;
    SDL_GPUGraphicsPipeline *m_depthClearPipeline;
    SDL_GPUGraphicsPipeline *m_torchPipeline;
    SDL_GPUTexture *m_sunShadowTex;
    SDL_GPUTexture *m_torchAtlasTex;
    uint64_t m_allocatedBytes;
    bool m_initialized;
    bool m_allocated;

    DioramaSunShadowState m_sunState;
    DioramaTorchShadowSlot m_torchSlots[kDioramaMaxShadowTorches];
    uint32_t m_activeTorchCount;
    uint32_t m_lastSunDrawCalls;
    uint32_t m_lastTorchDrawCalls;

    bool m_sunShadowValid;
    glm::mat4 m_cachedSunViewProj;
    uint64_t m_cachedSunChunksHash;
    bool m_cachedSunCastProxy;

    CachedTorchSlotState m_cachedTorchSlots[kDioramaMaxShadowTorches];
    bool m_torchAtlasInitialized;
    uint64_t m_shadowFrameCounter;
};
