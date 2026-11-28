// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <SDL3/SDL_gpu.h>
#include <glm/glm.hpp>

#include "DioramaGBuffer.h"
#include "MotionVectorPass.h"

// ---------------------------------------------------------------------------
// MOD-042 / ADR-006: Compute-Driven 100k GPU Particle & Spell VFX Engine
//
// Zero-CPU-readback GPU indirect-compute particle pipeline for Tier B Diorama:
//   - 100,000-particle ring buffer (64 B/particle = 6.4 MB) + alive-index
//     compaction buffer + 16 B SDL_GPUIndirectDrawCommand buffer + 256 KiB
//     per-frame spawn staging/transfer buffers (~7.0 MiB total, <= 140 MB).
//   - Strict lazy allocation: allocates GPU resources ONLY when
//     rendererTier == 2 (kDioramaRendererTierB_Diorama); 0 B when inactive.
//   - Copy-before-render hoisting: UploadPendingSpawns() runs in a copy pass
//     strictly before Simulate() compute passes and Render() graphics pass.
//   - Offline Metal bytecode injection seam in Init(...) so this module has
//     zero compile-time dependency on build-dir ShaderCross.cmake headers.
//   - Fixed-capacity 64-slot localized PBR point-light pool (32 B aligned POD)
//     for feeding MOD-041 DeferredPbrLighting & FroxelVolumetricFog.
//   - Zero per-tick heap allocations during emit / simulate / render / lights.
// ---------------------------------------------------------------------------

static constexpr uint32_t kMaxGpuParticles = 100000u;
static constexpr uint32_t kMaxGpuSpawnsPerFrame = 4096u;
static constexpr uint32_t kMaxGpuParticleLights = 64u;
static constexpr uint64_t kGpuParticleVramBudgetBytes = 140ull * 1024ull * 1024ull;

// Particle render/simulation behavior bitmask packed into GpuParticleRecord::visualPacked[3].
static constexpr uint32_t kGpuParticleFlag_None = 0u;
static constexpr uint32_t kGpuParticleFlag_VelocityStreak = 1u << 0;
static constexpr uint32_t kGpuParticleFlag_AdditiveBlend = 1u << 1;
static constexpr uint32_t kGpuParticleFlag_DepthBounce = 1u << 2;
static constexpr uint32_t kGpuParticleFlag_Turbulence = 1u << 3;
static constexpr uint32_t kGpuParticleFlag_OrbitalMoth = 1u << 4;
static constexpr uint32_t kGpuParticleFlag_ThermalCool = 1u << 5;
static constexpr uint32_t kGpuParticleFlag_SoftSmoke = 1u << 6;
static constexpr uint32_t kGpuParticleFlag_ArcaneDiamond = 1u << 7;

enum class GpuParticlePreset : uint8_t
{
    FireballEmbers = 0,
    FlamestrikeColumn = 1,
    EnergyBoltSparks = 2,
    PoisonMist = 3,
    HealBlessMotes = 4,
    TorchBrazierSparks = 5,
    WeatherRain = 6,
    WeatherSnow = 7,
    LanternMoths = 8,
    HeatSmokeWisps = 9,
    CandleWickMotes = 10,
    ArcaneMoongateWisps = 11,
    Count = 12,
};

enum class WorldFixtureArchetype : uint8_t
{
    None = 0,
    EnclosedLantern = 1,
    OpenFire = 2,
    Candle = 3,
    ArcanePortal = 4,
};

struct WorldFixtureAnchor
{
    WorldFixtureArchetype archetype = WorldFixtureArchetype::None;
    float offsetX = 0.0f;               // Logical 1x UO px offset from DrawX
    float offsetY = 0.0f;               // Logical 1x UO px offset from DrawY (negative = UP)
    float elevationAboveBasePx = 0.0f;  // True vertical height above sprite base (logical px)
    float spawnRadiusX = 4.0f;          // Horizontal emission radius (logical px)
    float spawnRadiusY = 3.0f;          // Vertical emission radius (logical px)
    float emitRateScale = 1.0f;         // Relative steady-state emission rate multiplier
    bool isCompactFixture = false;      // True for smaller hanging lanterns / hand torches / small candles
};

struct GpuWorldFixtureLightInput
{
    float screenX = 0.0f;
    float screenY = 0.0f;
    int16_t worldX = 0;
    int16_t worldY = 0;
    int8_t worldZ = 0;
    uint8_t lightId = 0;
    uint16_t graphic = 0;
    uint32_t serial = 0;
    float r = 1.0f;
    float g = 0.65f;
    float b = 0.25f;
    float intensity = 1.0f;
    uint8_t lightKind = 0; // 0 == HD2DLightKind_World
    float spriteWidthPx = 0.0f;
    float spriteHeightPx = 0.0f;
};

// 64-byte GPU particle record shared byte-for-byte with particles_sim.metal & particles_render.metal.
struct alignas(16) GpuParticleRecord
{
    float posAndAge[4];      // xyz = world pos (logical UO px, z in [-1024, 1024]), w = age (sec)
    float velAndMaxLife[4];  // xyz = velocity (px/sec), w = maxLife (sec; <= 0 means dead)
    float physicsParams[4];  // x = gravityZ, y = drag, z = restitution, w = friction
    uint32_t visualPacked[4];
    // [0] = pack_unorm4x8(colorStartRGBA)
    // [1] = pack_unorm4x8(colorEndRGBA)
    // [2] = pack_u16_size(sizeStart) | (pack_u16_size(sizeEnd) << 16)   [0..256 px]
    // [3] = pack_u16_emissive(emissiveBoost) [0..32x] | (flags << 16)
};

static_assert(sizeof(GpuParticleRecord) == 64u, "GpuParticleRecord must be 64 bytes");
static_assert(sizeof(SDL_GPUIndirectDrawCommand) == 16u, "SDL_GPUIndirectDrawCommand must be 16 bytes");

// 32-byte aligned POD point-light record fed into MOD-041 DeferredPbrLighting & FroxelVolumetricFog.
struct alignas(16) GpuParticleLightRecord
{
    float worldX;
    float worldY;
    float worldZ;
    float radius;
    float r;
    float g;
    float b;
    float intensity;
};

static_assert(sizeof(GpuParticleLightRecord) == 32u, "GpuParticleLightRecord must be 32 bytes");

struct GpuParticleSpawnParams
{
    float worldX = 0.0f;
    float worldY = 0.0f;
    float worldZ = 0.0f;
    float velX = 0.0f;
    float velY = 0.0f;
    float velZ = 0.0f;
    float gravityZ = -220.0f;
    float drag = 0.35f;
    float restitution = 0.45f;
    float friction = 0.30f;
    float colorStart[4] = { 1.0f, 0.85f, 0.45f, 1.0f };
    float colorEnd[4] = { 0.85f, 0.15f, 0.02f, 0.0f };
    float sizeStart = 6.0f;
    float sizeEnd = 1.5f;
    float lifetime = 1.0f;
    float emissiveBoost = 2.0f;
    uint32_t flags = kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_DepthBounce;
};

struct GpuParticlePhysicsStepResult
{
    bool alive = false;
    bool bounced = false;
};

// Pure CPU packing, depth-conversion, VRAM footprint, and physics helpers
// (zero SDL3 link dependencies; safe under XUO_HEADLESS_UNIT_TEST).
uint32_t GpuParticle_PackUnorm4x8(float r, float g, float b, float a);
void GpuParticle_UnpackUnorm4x8(uint32_t packed, float outRgba[4]);
uint32_t GpuParticle_PackSizes(float sizeStartPx, float sizeEndPx);
void GpuParticle_UnpackSizes(uint32_t packed, float &outSizeStartPx, float &outSizeEndPx);
uint32_t GpuParticle_PackEmissiveAndFlags(float emissiveBoost, uint32_t flags);
void GpuParticle_UnpackEmissiveAndFlags(
    uint32_t packed, float &outEmissiveBoost, uint32_t &outFlags);
GpuParticleRecord GpuParticle_MakeRecord(const GpuParticleSpawnParams &params);

// Orthographic D32_FLOAT [0..1] <-> world Z [-1024..1024] helpers matching glm::orthoZO.
float GpuParticle_WorldZToDepthZO(float worldZ, float nearZ = -1024.0f, float farZ = 1024.0f);
float GpuParticle_DepthZOToWorldZ(float depthZO, float nearZ = -1024.0f, float farZ = 1024.0f);

// Pure C++14 world-fixture classifier & logical 1x sprite anchor resolver
// matching CrossUO DrawStaticArt anchor convention: drawTop = DrawY - (H - 20).
WorldFixtureAnchor GpuParticle_ResolveWorldFixtureAnchor(
    uint16_t graphic,
    uint8_t lightId,
    uint8_t lightKind,
    float spriteWidthPx = 0.0f,
    float spriteHeightPx = 0.0f);

// Pure C++14 physics step mirroring particles_sim.metal (gravity, drag, harmonic orbital moths,
// orthographic D32F surface bounce with restitution & tangential friction, and lifetime expiry).
GpuParticlePhysicsStepResult GpuParticle_StepPhysicsWithDepthBounce(
    GpuParticleRecord &particle,
    float dt,
    float surfaceDepthZO,
    float nearZ = -1024.0f,
    float farZ = 1024.0f);

// Exact VRAM footprint of all GPU buffers allocated when Tier B is active.
uint64_t GpuParticle_ComputeActiveVramBytes();

class GpuParticleCompute
{
public:
    GpuParticleCompute();
    ~GpuParticleCompute();

    GpuParticleCompute(const GpuParticleCompute &) = delete;
    GpuParticleCompute &operator=(const GpuParticleCompute &) = delete;

    // Initializes compute + graphics pipelines from offline-compiled Metal bytecode.
    // Does NOT allocate the 100k particle GPU buffers until EnsureAllocated(..., TierB).
    bool Init(
        SDL_GPUDevice *device,
        const uint8_t *simMetallibData,
        size_t simMetallibSize,
        const uint8_t *renderMetallibData,
        size_t renderMetallibSize,
        SDL_GPUTextureFormat colorTargetFormat,
        SDL_GPUTextureFormat depthTargetFormat);

    // Releases GPU pipelines and all allocated particle buffers.
    void Shutdown(SDL_GPUDevice *device);

    // Lazy allocation contract: allocates GPU buffers ONLY when rendererTier == 2.
    // Releases buffers (0 B VRAM) and returns false when rendererTier != 2.
    bool EnsureAllocated(SDL_GPUDevice *device, int rendererTier);

    // Releases particle GPU buffers cleanly and resets VRAM footprint to 0 B.
    void Release(SDL_GPUDevice *device);

    bool IsInitialized() const { return m_initialized; }
    bool IsAllocated() const { return m_allocated; }
    uint64_t GetAllocatedBytes() const { return m_allocated ? m_allocatedBytes : 0ull; }

    // Deterministic PRNG seed setter (useful for reproducible tests).
    void SetRandomSeed(uint32_t seed);

    // Zero-allocation CPU staging API (safe to call every tick).
    bool EmitRaw(const GpuParticleSpawnParams &params);
    uint32_t EmitPreset(
        GpuParticlePreset preset,
        float worldX,
        float worldY,
        float worldZ,
        uint32_t count,
        bool emitLight = true);

    // Zero-allocation world-fixture ambient VFX emitter for Tier B Metal (lamppost moths,
    // velocity-stretched fire embers, silky rising heat wisps, candle micro-motes, moongate wisps).
    uint32_t EmitWorldFixtureParticles(
        const GpuWorldFixtureLightInput *lights,
        uint32_t lightCount,
        const DioramaOrthoCameraState &cam,
        float worldDepthRef,
        float dtSec);

    // Localized PBR point-light pool API (zero heap alloc per tick).
    bool EmitPointLight(
        float worldX,
        float worldY,
        float worldZ,
        float radius,
        float r,
        float g,
        float b,
        float intensity,
        float lifetime,
        float flickerAmp = 0.0f);
    void TickLights(float dt);
    uint32_t GetActiveLightCount() const { return m_activeLightCount; }
    const GpuParticleLightRecord *GetActiveLights() const { return m_activeLights; }

    // Staging/ring-buffer inspection helpers.
    uint32_t GetPendingSpawnCount() const { return m_pendingSpawnCount; }
    uint32_t GetRingCursor() const { return m_ringCursor; }
    uint32_t GetLastUploadedSpawnCount() const { return m_uploadedSpawnCount; }
    uint32_t GetLastUploadedStartSlot() const { return m_uploadedStartSlot; }
    void ClearPendingSpawns();

    // Copy-before-render hoisting: uploads staged spawn descriptors into GPU storage buffer.
    // Must be called BEFORE Simulate() and BEFORE any render pass in the same command buffer.
    bool UploadPendingSpawns(SDL_GPUCommandBuffer *cmdBuf);
    bool UploadPendingSpawns(SDL_GPUCopyPass *copyPass);

    // Runs compute passes: spawn -> reset indirect draw args -> simulate & compact alive list.
    bool Simulate(
        SDL_GPUCommandBuffer *cmdBuf,
        const DioramaOrthoCameraState &cam,
        float dt,
        SDL_GPUTexture *depthTex,
        SDL_GPUSampler *depthSampler);

    // Issues a single zero-CPU-readback GPU indirect instanced draw call into an active render pass.
    // Pass depthTex/depthSampler for soft-particle depth fade when depthTex is NOT simultaneously
    // bound as the render pass's writable depth attachment; pass nullptr to use hardware depth only.
    bool Render(
        SDL_GPURenderPass *renderPass,
        SDL_GPUCommandBuffer *cmdBuf,
        const DioramaOrthoCameraState &cam,
        uint32_t targetWidth,
        uint32_t targetHeight,
        SDL_GPUTexture *depthTex = nullptr,
        SDL_GPUSampler *depthSampler = nullptr,
        float softFadeWorldUnits = 24.0f);

private:
    struct InternalLightSlot
    {
        float worldX;
        float worldY;
        float worldZ;
        float radius;
        float r;
        float g;
        float b;
        float baseIntensity;
        float age;
        float lifetime;
        float flickerPhase;
        float flickerAmp;
        bool active;
    };

    float NextRand01();
    float NextRandRange(float minVal, float maxVal);

    SDL_GPUDevice *m_device;
    SDL_GPUComputePipeline *m_spawnPipeline;
    SDL_GPUComputePipeline *m_resetIndirectPipeline;
    SDL_GPUComputePipeline *m_simPipeline;
    SDL_GPUGraphicsPipeline *m_renderPipeline;

    SDL_GPUBuffer *m_particleBuffer;
    SDL_GPUBuffer *m_spawnBuffer;
    SDL_GPUBuffer *m_aliveIndexBuffer;
    SDL_GPUBuffer *m_indirectDrawBuffer;
    SDL_GPUTransferBuffer *m_spawnTransferBuffer;
    SDL_GPUTexture *m_fallbackDepthTex;
    SDL_GPUSampler *m_nearestSampler;

    SDL_GPUTextureFormat m_colorTargetFormat;
    SDL_GPUTextureFormat m_depthTargetFormat;
    bool m_hasHardwareDepthTarget;
    bool m_initialized;
    bool m_allocated;
    uint64_t m_allocatedBytes;

    uint32_t m_rngState;
    float m_simTimeSeconds;
    float m_worldFixtureAccum[5];
    uint32_t m_worldFixtureTick;

    // Pre-allocated fixed-capacity CPU staging ring & light pool (zero per-tick heap allocations).
    GpuParticleRecord m_pendingSpawns[kMaxGpuSpawnsPerFrame];
    uint32_t m_pendingSpawnCount;
    uint32_t m_ringCursor;
    uint32_t m_uploadedSpawnCount;
    uint32_t m_uploadedStartSlot;
    bool m_needsInitialPoolClear;

    InternalLightSlot m_lightSlots[kMaxGpuParticleLights];
    GpuParticleLightRecord m_activeLights[kMaxGpuParticleLights];
    uint32_t m_activeLightCount;
};
