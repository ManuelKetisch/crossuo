// SPDX-License-Identifier: AGPL-3.0-or-later

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <glm/ext/matrix_clip_space.hpp>

#include "Renderer/GPU/GpuParticleCompute.h"

// ---------------------------------------------------------------------------
// Global operator new/delete instrumentation to enforce ZERO per-tick heap
// allocations across steady-state emit / upload / simulate / render / lights.
// ---------------------------------------------------------------------------
namespace {

bool g_trackAllocations = false;
uint64_t g_trackedAllocCount = 0ull;

int g_failures = 0;

void Check(bool cond, const char *expr, int line)
{
    if (!cond)
    {
        std::fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
        ++g_failures;
    }
}

void CheckNear(float actual, float expected, float eps, const char *label, int line)
{
    if (std::fabs(actual - expected) > eps)
    {
        std::fprintf(
            stderr,
            "FAIL [line %d]: %s actual=%.6f expected=%.6f eps=%.6f\n",
            line,
            label,
            double(actual),
            double(expected),
            double(eps));
        ++g_failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define CHECK_NEAR(a, b, eps) CheckNear((a), (b), (eps), #a " ~= " #b, __LINE__)

} // namespace

void *operator new(size_t size)
{
    if (g_trackAllocations)
    {
        ++g_trackedAllocCount;
    }
    void *p = std::malloc(size > 0u ? size : 1u);
    if (p == nullptr)
    {
        std::abort();
    }
    return p;
}

void *operator new[](size_t size)
{
    if (g_trackAllocations)
    {
        ++g_trackedAllocCount;
    }
    void *p = std::malloc(size > 0u ? size : 1u);
    if (p == nullptr)
    {
        std::abort();
    }
    return p;
}

void operator delete(void *p) noexcept
{
    std::free(p);
}

void operator delete[](void *p) noexcept
{
    std::free(p);
}

void operator delete(void *p, size_t) noexcept
{
    std::free(p);
}

void operator delete[](void *p, size_t) noexcept
{
    std::free(p);
}

namespace {

void TestStructLayoutAndPacking()
{
    CHECK(sizeof(GpuParticleRecord) == 64u);
    CHECK(alignof(GpuParticleRecord) == 16u);
    CHECK(sizeof(SDL_GPUIndirectDrawCommand) == 16u);
    CHECK(sizeof(GpuParticleLightRecord) == 32u);
    CHECK(alignof(GpuParticleLightRecord) == 16u);

    const uint32_t packedColor = GpuParticle_PackUnorm4x8(1.0f, 0.5f, 0.25f, 0.75f);
    float rgba[4] = {};
    GpuParticle_UnpackUnorm4x8(packedColor, rgba);
    CHECK_NEAR(rgba[0], 1.0f, 0.005f);
    CHECK_NEAR(rgba[1], 0.5f, 0.005f);
    CHECK_NEAR(rgba[2], 0.25f, 0.005f);
    CHECK_NEAR(rgba[3], 0.75f, 0.005f);

    const uint32_t packedSizes = GpuParticle_PackSizes(12.5f, 48.0f);
    float s0 = 0.0f;
    float s1 = 0.0f;
    GpuParticle_UnpackSizes(packedSizes, s0, s1);
    CHECK_NEAR(s0, 12.5f, 0.01f);
    CHECK_NEAR(s1, 48.0f, 0.01f);

    const uint32_t packedEmFlags = GpuParticle_PackEmissiveAndFlags(
        5.5f, kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_DepthBounce);
    float em = 0.0f;
    uint32_t fl = 0u;
    GpuParticle_UnpackEmissiveAndFlags(packedEmFlags, em, fl);
    CHECK_NEAR(em, 5.5f, 0.005f);
    CHECK(fl == (kGpuParticleFlag_AdditiveBlend | kGpuParticleFlag_DepthBounce));
}

void TestOrthoDepthConversionMatchesGlm()
{
    const glm::mat4 proj = glm::orthoZO(0.0f, 1280.0f, 720.0f, 0.0f, -1024.0f, 1024.0f);
    const float testZs[5] = { -1024.0f, -256.0f, 0.0f, 128.0f, 1024.0f };
    for (int i = 0; i < 5; ++i)
    {
        const float z = testZs[i];
        const glm::vec4 clip = proj * glm::vec4(640.0f, 360.0f, z, 1.0f);
        const float glmDepth = clip.z / clip.w;
        const float helperDepth = GpuParticle_WorldZToDepthZO(z, -1024.0f, 1024.0f);
        CHECK_NEAR(helperDepth, glmDepth, 1e-5f);
        const float roundTripZ = GpuParticle_DepthZOToWorldZ(helperDepth, -1024.0f, 1024.0f);
        CHECK_NEAR(roundTripZ, z, 1e-3f);
    }
}

void TestDepthBouncePhysics()
{
    // Drop an ember onto an orthographic floor at worldZ = 10.0.
    GpuParticleSpawnParams params = {};
    params.worldX = 100.0f;
    params.worldY = 200.0f;
    params.worldZ = 14.0f;
    params.velX = 80.0f;
    params.velY = -40.0f;
    params.velZ = -100.0f;
    params.gravityZ = -200.0f;
    params.drag = 0.0f;
    params.restitution = 0.5f;
    params.friction = 0.25f;
    params.lifetime = 0.20f;
    params.flags = kGpuParticleFlag_DepthBounce | kGpuParticleFlag_AdditiveBlend;

    GpuParticleRecord p = GpuParticle_MakeRecord(params);
    const float floorDepthZO = GpuParticle_WorldZToDepthZO(10.0f, -1024.0f, 1024.0f);

    // Step 0.05s: vz becomes -110, nextZ = 14 - 5.5 = 8.5 <= 10.0 -> bounce!
    const GpuParticlePhysicsStepResult r1 =
        GpuParticle_StepPhysicsWithDepthBounce(p, 0.05f, floorDepthZO, -1024.0f, 1024.0f);
    CHECK(r1.alive);
    CHECK(r1.bounced);
    CHECK_NEAR(p.posAndAge[2], 10.05f, 1e-3f);
    CHECK_NEAR(p.velAndMaxLife[2], 55.0f, 1e-2f);  // -(-110) * 0.5
    CHECK_NEAR(p.velAndMaxLife[0], 60.0f, 1e-2f);  // 80 * (1 - 0.25)
    CHECK_NEAR(p.velAndMaxLife[1], -30.0f, 1e-2f); // -40 * (1 - 0.25)

    // Next step moves upward away from floor -> no bounce.
    const GpuParticlePhysicsStepResult r2 =
        GpuParticle_StepPhysicsWithDepthBounce(p, 0.05f, floorDepthZO, -1024.0f, 1024.0f);
    CHECK(r2.alive);
    CHECK(!r2.bounced);
    CHECK(p.posAndAge[2] > 10.05f);

    // Advance past lifetime -> expires cleanly.
    const GpuParticlePhysicsStepResult r3 =
        GpuParticle_StepPhysicsWithDepthBounce(p, 0.10f, floorDepthZO, -1024.0f, 1024.0f);
    CHECK(!r3.alive);
    CHECK(!r3.bounced);
    CHECK_NEAR(p.velAndMaxLife[3], 0.0f, 1e-6f);

    // Particle without DepthBounce flag passes through floor without bouncing.
    params.flags = kGpuParticleFlag_AdditiveBlend;
    GpuParticleRecord noBounce = GpuParticle_MakeRecord(params);
    const GpuParticlePhysicsStepResult r4 =
        GpuParticle_StepPhysicsWithDepthBounce(noBounce, 0.05f, floorDepthZO, -1024.0f, 1024.0f);
    CHECK(r4.alive);
    CHECK(!r4.bounced);
    CHECK(noBounce.posAndAge[2] < 10.0f);
}

void TestLazyVramBudgetAndRingWraparound()
{
    GpuParticleCompute *engine = new GpuParticleCompute();
    SDL_GPUDevice *dummyDev = reinterpret_cast<SDL_GPUDevice *>(uintptr_t(0x1000));
    SDL_GPUCommandBuffer *dummyCmd = reinterpret_cast<SDL_GPUCommandBuffer *>(uintptr_t(0x2000));

    CHECK(engine->Init(
        dummyDev,
        nullptr,
        0u,
        nullptr,
        0u,
        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT));
    CHECK(engine->IsInitialized());
    CHECK(!engine->IsAllocated());
    CHECK(engine->GetAllocatedBytes() == 0ull);

    // Classic (0) and Tier A (1) MUST retain strictly 0 B allocated.
    CHECK(!engine->EnsureAllocated(dummyDev, kDioramaRendererTierClassic));
    CHECK(engine->GetAllocatedBytes() == 0ull);
    CHECK(!engine->EnsureAllocated(dummyDev, kDioramaRendererTierA_HD2D));
    CHECK(engine->GetAllocatedBytes() == 0ull);

    // Tier B (2) allocates <= 140 MB.
    CHECK(engine->EnsureAllocated(dummyDev, kDioramaRendererTierB_Diorama));
    CHECK(engine->IsAllocated());
    const uint64_t activeBytes = engine->GetAllocatedBytes();
    CHECK(activeBytes > 0ull);
    CHECK(activeBytes == GpuParticle_ComputeActiveVramBytes());
    CHECK(activeBytes <= kGpuParticleVramBudgetBytes);

    // Ring buffer wraparound across > 100,000 spawned particles.
    // 25 frames * 4,096 spawns = 102,400 -> cursor wraps to 2,400.
    for (uint32_t frame = 0u; frame < 25u; ++frame)
    {
        const uint32_t emitted =
            engine->EmitPreset(GpuParticlePreset::FireballEmbers, 100.0f, 200.0f, 20.0f, 5000u, false);
        CHECK(emitted == kMaxGpuSpawnsPerFrame);
        CHECK(engine->GetPendingSpawnCount() == kMaxGpuSpawnsPerFrame);
        CHECK(engine->UploadPendingSpawns(dummyCmd));
        CHECK(engine->GetPendingSpawnCount() == 0u);
        CHECK(engine->GetLastUploadedSpawnCount() == kMaxGpuSpawnsPerFrame);
    }
    CHECK(engine->GetRingCursor() == (25u * kMaxGpuSpawnsPerFrame) % kMaxGpuParticles);

    // Redundant empty UploadPendingSpawns() before Simulate() MUST NOT clobber uploaded count.
    CHECK(engine->UploadPendingSpawns(dummyCmd));
    CHECK(engine->GetLastUploadedSpawnCount() == kMaxGpuSpawnsPerFrame);

    // Switching back to Tier A or calling Release() drops VRAM to strictly 0 B and resets ring cursor.
    CHECK(!engine->EnsureAllocated(dummyDev, kDioramaRendererTierA_HD2D));
    CHECK(!engine->IsAllocated());
    CHECK(engine->GetAllocatedBytes() == 0ull);
    CHECK(engine->GetRingCursor() == 0u);

    engine->Shutdown(dummyDev);
    delete engine;
}

void TestLocalizedPbrLightPoolDecayAndCapping()
{
    GpuParticleCompute *engine = new GpuParticleCompute();
    engine->SetRandomSeed(42u);

    // Emit 80 lights (> 64 cap) with ascending intensity so bright ones evict dim ones.
    for (uint32_t i = 0u; i < 80u; ++i)
    {
        CHECK(engine->EmitPointLight(
            float(i) * 10.0f, 0.0f, 12.0f, 150.0f, 1.0f, 0.5f, 0.1f, 1.0f + float(i) * 0.1f, 1.0f, 0.0f));
    }
    engine->TickLights(0.0f);
    CHECK(engine->GetActiveLightCount() == kMaxGpuParticleLights);

    // Verify all 64 surviving lights are the higher-intensity ones (>= 2.6f).
    const GpuParticleLightRecord *lights = engine->GetActiveLights();
    float minIntensity = 1e9f;
    for (uint32_t i = 0u; i < engine->GetActiveLightCount(); ++i)
    {
        if (lights[i].intensity < minIntensity)
        {
            minIntensity = lights[i].intensity;
        }
    }
    CHECK(minIntensity >= 2.55f);

    // A weaker incoming light MUST NOT evict any of the 64 brighter active lights.
    CHECK(!engine->EmitPointLight(0.0f, 0.0f, 12.0f, 150.0f, 1.0f, 1.0f, 1.0f, 0.5f, 1.0f, 0.0f));
    engine->TickLights(0.0f);
    CHECK(engine->GetActiveLightCount() == kMaxGpuParticleLights);
    for (uint32_t i = 0u; i < engine->GetActiveLightCount(); ++i)
    {
        CHECK(engine->GetActiveLights()[i].intensity >= 2.55f);
    }

    // Advance 0.5s in 0.1s steps -> quadratic decay (1 - 0.5)^2 = 0.25x.
    const float initialFirst = lights[0].intensity;
    for (int step = 0; step < 5; ++step)
    {
        engine->TickLights(0.1f);
    }
    CHECK(engine->GetActiveLightCount() == kMaxGpuParticleLights);
    CHECK_NEAR(engine->GetActiveLights()[0].intensity, initialFirst * 0.25f, 1e-3f);

    // Advance another 0.6s in 0.1s steps -> all lights expire.
    for (int step = 0; step < 6; ++step)
    {
        engine->TickLights(0.1f);
    }
    CHECK(engine->GetActiveLightCount() == 0u);

    delete engine;
}

void TestZeroPerTickHeapAllocations()
{
    GpuParticleCompute *engine = new GpuParticleCompute();
    SDL_GPUDevice *dummyDev = reinterpret_cast<SDL_GPUDevice *>(uintptr_t(0x1000));
    SDL_GPUCommandBuffer *dummyCmd = reinterpret_cast<SDL_GPUCommandBuffer *>(uintptr_t(0x2000));
    SDL_GPURenderPass *dummyPass = reinterpret_cast<SDL_GPURenderPass *>(uintptr_t(0x3000));

    CHECK(engine->Init(
        dummyDev,
        nullptr,
        0u,
        nullptr,
        0u,
        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT));
    CHECK(engine->EnsureAllocated(dummyDev, kDioramaRendererTierB_Diorama));

    DioramaOrthoCameraState cam = {};
    cam.viewportWidth = 2560;
    cam.viewportHeight = 1440;
    cam.sceneScale = 1.0f;
    cam.nearZ = -1024;
    cam.farZ = 1024;

    // Steady-state 1,000-tick loop across all spell presets + lights + upload + sim + render.
    g_trackedAllocCount = 0ull;
    g_trackAllocations = true;
    for (uint32_t tick = 0u; tick < 1000u; ++tick)
    {
        const GpuParticlePreset preset =
            static_cast<GpuParticlePreset>(tick % static_cast<uint32_t>(GpuParticlePreset::Count));
        engine->EmitPreset(preset, float(tick), float(tick) * 0.5f, 16.0f, 32u, true);
        engine->TickLights(0.016f);
        CHECK(engine->UploadPendingSpawns(dummyCmd));
        CHECK(engine->Simulate(dummyCmd, cam, 0.016f, nullptr, nullptr));
        CHECK(engine->Render(dummyPass, dummyCmd, cam, 2560u, 1440u, nullptr, nullptr, 24.0f));
    }
    g_trackAllocations = false;

    CHECK(g_trackedAllocCount == 0ull);
    engine->Shutdown(dummyDev);
    delete engine;
}

void TestWorldFixtureAnchorsAndArchetypes()
{
    // 1. Enclosed Glass Street Lampposts (0x0B20..0x0B25): glass crown ~74-78 px above base
    //    -> offsetY around -55..-58 px (NEVER near 0 or -6 on the iron shaft!).
    const WorldFixtureAnchor lamp20 = GpuParticle_ResolveWorldFixtureAnchor(0x0B20u, 1u, 0u, 22.0f, 100.0f);
    CHECK(lamp20.archetype == WorldFixtureArchetype::EnclosedLantern);
    CHECK(!lamp20.isCompactFixture);
    CHECK_NEAR(lamp20.offsetY, -55.0f, 1.5f);
    CHECK(lamp20.elevationAboveBasePx >= 72.0f && lamp20.elevationAboveBasePx <= 80.0f);

    const WorldFixtureAnchor lamp22 = GpuParticle_ResolveWorldFixtureAnchor(0x0B22u, 1u, 0u, 22.0f, 100.0f);
    CHECK(lamp22.archetype == WorldFixtureArchetype::EnclosedLantern);
    CHECK_NEAR(lamp22.offsetY, -58.0f, 1.5f);

    const WorldFixtureAnchor lamp24 = GpuParticle_ResolveWorldFixtureAnchor(0x0B24u, 1u, 0u, 26.0f, 103.0f);
    CHECK(lamp24.archetype == WorldFixtureArchetype::EnclosedLantern);
    CHECK_NEAR(lamp24.offsetY, -56.2f, 1.5f);

    // 2. Hanging glass lantern (0x0A15): compact enclosed lantern at glass height (-8.2 px).
    const WorldFixtureAnchor hangLantern = GpuParticle_ResolveWorldFixtureAnchor(0x0A15u, 1u, 0u, 44.0f, 44.0f);
    CHECK(hangLantern.archetype == WorldFixtureArchetype::EnclosedLantern);
    CHECK(hangLantern.isCompactFixture);
    CHECK_NEAR(hangLantern.offsetY, -8.16f, 1.5f);
    CHECK(hangLantern.offsetX > 5.0f);

    // 3. Tall pedestal brazier (0x19AA, 92 px) vs tripod brazier (0x0E31, 49 px) vs wall torch (0x0A07).
    const WorldFixtureAnchor tallBrazier = GpuParticle_ResolveWorldFixtureAnchor(0x19AAu, 1u, 0u, 44.0f, 92.0f);
    CHECK(tallBrazier.archetype == WorldFixtureArchetype::OpenFire);
    CHECK_NEAR(tallBrazier.offsetY, -60.96f, 2.0f);

    const WorldFixtureAnchor tripodBrazier = GpuParticle_ResolveWorldFixtureAnchor(0x0E31u, 1u, 0u, 25.0f, 49.0f);
    CHECK(tripodBrazier.archetype == WorldFixtureArchetype::OpenFire);
    CHECK_NEAR(tripodBrazier.offsetY, -19.2f, 2.0f);

    const WorldFixtureAnchor wallTorch = GpuParticle_ResolveWorldFixtureAnchor(0x0A07u, 1u, 0u, 44.0f, 44.0f);
    CHECK(wallTorch.archetype == WorldFixtureArchetype::OpenFire);
    CHECK_NEAR(wallTorch.offsetY, -15.2f, 2.0f);

    // 4. Campfire (0x0DE3) and Stone Fireplace (0x0953).
    const WorldFixtureAnchor campfire = GpuParticle_ResolveWorldFixtureAnchor(0x0DE3u, 1u, 0u, 44.0f, 27.0f);
    CHECK(campfire.archetype == WorldFixtureArchetype::OpenFire);
    CHECK(campfire.offsetY >= -2.0f && campfire.offsetY <= 6.0f);

    const WorldFixtureAnchor fireplace = GpuParticle_ResolveWorldFixtureAnchor(0x0953u, 1u, 0u, 22.0f, 84.0f);
    CHECK(fireplace.archetype == WorldFixtureArchetype::OpenFire);
    CHECK(fireplace.offsetY >= -12.0f && fireplace.offsetY <= -2.0f);

    // 5. Candles & Candelabras: serene Candle archetype with accurate wick height.
    const WorldFixtureAnchor smallCandle = GpuParticle_ResolveWorldFixtureAnchor(0x0A28u, 1u, 0u, 44.0f, 21.0f);
    CHECK(smallCandle.archetype == WorldFixtureArchetype::Candle);
    CHECK(smallCandle.offsetY >= 0.0f && smallCandle.offsetY <= 6.0f);

    const WorldFixtureAnchor candelabra = GpuParticle_ResolveWorldFixtureAnchor(0x0A27u, 1u, 0u, 44.0f, 42.0f);
    CHECK(candelabra.archetype == WorldFixtureArchetype::Candle);
    CHECK_NEAR(candelabra.offsetY, -16.12f, 2.0f);

    // 6. Moongate (0x0F6C): ArcanePortal centered at 40% from top of 109px oval (~-45 px).
    const WorldFixtureAnchor moongate = GpuParticle_ResolveWorldFixtureAnchor(0x0F6Cu, 2u, 0u, 44.0f, 109.0f);
    CHECK(moongate.archetype == WorldFixtureArchetype::ArcanePortal);
    CHECK_NEAR(moongate.offsetY, -45.4f, 2.0f);

    // 7. Architectural window light shafts (lightId 3..14) and non-world spells MUST NOT emit fixture VFX.
    const WorldFixtureAnchor windowShaft = GpuParticle_ResolveWorldFixtureAnchor(0x0B20u, 5u, 0u, 22.0f, 100.0f);
    CHECK(windowShaft.archetype == WorldFixtureArchetype::None);
    const WorldFixtureAnchor spellLight = GpuParticle_ResolveWorldFixtureAnchor(0x0B20u, 1u, 1u, 22.0f, 100.0f);
    CHECK(spellLight.archetype == WorldFixtureArchetype::None);
}

void TestOrbitalLanternMothStaysOnCrown()
{
    const float postBaseY = 400.0f;
    const WorldFixtureAnchor lamp = GpuParticle_ResolveWorldFixtureAnchor(0x0B20u, 1u, 0u, 22.0f, 100.0f);
    const float crownX = 640.0f + lamp.offsetX;
    const float crownY = postBaseY + lamp.offsetY; // ~345.0 px

    const float rx = 11.0f;
    const float ry = 6.0f;
    const float omega = 2.4f;
    const float phi = 0.8f;

    GpuParticleSpawnParams params = {};
    params.worldX = crownX + rx * std::cos(phi);
    params.worldY = crownY + ry * std::sin(phi + 0.52f);
    params.worldZ = 16.0f;
    params.velX = -rx * omega * std::sin(phi);
    params.velY = ry * omega * std::cos(phi + 0.52f);
    params.velZ = 0.0f;
    params.gravityZ = rx;
    params.drag = ry;
    params.restitution = omega;
    params.friction = phi;
    params.lifetime = 3.2f;
    params.flags = kGpuParticleFlag_OrbitalMoth | kGpuParticleFlag_AdditiveBlend;

    GpuParticleRecord moth = GpuParticle_MakeRecord(params);
    CHECK_NEAR(moth.physicsParams[0], rx, 1e-4f);
    CHECK_NEAR(moth.physicsParams[1], ry, 1e-4f);
    CHECK_NEAR(moth.physicsParams[2], omega, 1e-4f);
    CHECK_NEAR(moth.physicsParams[3], phi, 1e-4f);

    float minX = moth.posAndAge[0];
    float maxX = moth.posAndAge[0];
    float minY = moth.posAndAge[1];
    float maxY = moth.posAndAge[1];

    // Step 180 frames (3.0s at 60 FPS): moth MUST orbit gracefully around crown and NEVER drop to shaft!
    for (int step = 0; step < 180; ++step)
    {
        const GpuParticlePhysicsStepResult r =
            GpuParticle_StepPhysicsWithDepthBounce(moth, 1.0f / 60.0f, 0.5f, -1024.0f, 1024.0f);
        CHECK(r.alive);
        CHECK(!r.bounced);
        if (moth.posAndAge[0] < minX) minX = moth.posAndAge[0];
        if (moth.posAndAge[0] > maxX) maxX = moth.posAndAge[0];
        if (moth.posAndAge[1] < minY) minY = moth.posAndAge[1];
        if (moth.posAndAge[1] > maxY) maxY = moth.posAndAge[1];
    }

    // Must actively orbit across both axes while staying strictly bounded around the glass head.
    CHECK((maxX - minX) >= 14.0f);
    CHECK((maxY - minY) >= 8.0f);
    CHECK(minX >= crownX - 18.0f && maxX <= crownX + 18.0f);
    CHECK(minY >= crownY - 14.0f && maxY <= crownY + 14.0f);
    CHECK(maxY < postBaseY - 35.0f); // Strictly above iron shaft & base!
}

void TestWorldFixtureEmissionAndZeroAlloc()
{
    GpuParticleCompute *engine = new GpuParticleCompute();
    engine->SetRandomSeed(1337u);
    SDL_GPUDevice *dummyDev = reinterpret_cast<SDL_GPUDevice *>(uintptr_t(0x1000));
    SDL_GPUCommandBuffer *dummyCmd = reinterpret_cast<SDL_GPUCommandBuffer *>(uintptr_t(0x2000));
    CHECK(engine->Init(
        dummyDev,
        nullptr,
        0u,
        nullptr,
        0u,
        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT));
    CHECK(engine->EnsureAllocated(dummyDev, kDioramaRendererTierB_Diorama));

    DioramaOrthoCameraState cam = {};
    cam.viewportX = 0;
    cam.viewportY = 0;
    cam.viewportWidth = 1280;
    cam.viewportHeight = 720;
    cam.sceneScale = 1.0f;
    cam.nearZ = -1024;
    cam.farZ = 1024;
    cam.worldOriginPxX = 1000.0f;
    cam.worldOriginPxY = 2000.0f;

    // 1. Window light shafts alone MUST emit zero particles.
    GpuWorldFixtureLightInput windowOnly = {};
    windowOnly.screenX = 640.0f;
    windowOnly.screenY = 360.0f;
    windowOnly.lightId = 6u;
    windowOnly.graphic = 0x0B20u;
    windowOnly.lightKind = 0u;
    uint32_t winEmitted = 0u;
    for (int t = 0; t < 60; ++t)
    {
        winEmitted += engine->EmitWorldFixtureParticles(&windowOnly, 1u, cam, 0.0f, 1.0f / 60.0f);
    }
    CHECK(winEmitted == 0u);

    // 2. Dense Britain scene (including lamppost whose base is slightly below viewport bottom
    //    while its glass lantern crown at screenY - 55 is still inside the viewport!).
    GpuWorldFixtureLightInput fixtures[5] = {};
    fixtures[0].screenX = 400.0f;
    fixtures[0].screenY = 740.0f; // Base 20px below bottom, glass crown at 685px (visible!)
    fixtures[0].graphic = 0x0B20u;
    fixtures[0].lightId = 1u;

    fixtures[1].screenX = 600.0f;
    fixtures[1].screenY = 360.0f;
    fixtures[1].graphic = 0x19AAu; // Tall brazier
    fixtures[1].lightId = 1u;

    fixtures[2].screenX = 720.0f;
    fixtures[2].screenY = 360.0f;
    fixtures[2].graphic = 0x0A27u; // Candelabra
    fixtures[2].lightId = 1u;

    fixtures[3].screenX = 820.0f;
    fixtures[3].screenY = 400.0f;
    fixtures[3].graphic = 0x0F6Cu; // Moongate
    fixtures[3].lightId = 2u;
    fixtures[3].r = 0.35f;
    fixtures[3].g = 0.65f;
    fixtures[3].b = 1.00f;

    fixtures[4] = windowOnly;

    uint32_t totalEmitted = 0u;
    g_trackedAllocCount = 0ull;
    g_trackAllocations = true;
    for (int tick = 0; tick < 120; ++tick)
    {
        totalEmitted += engine->EmitWorldFixtureParticles(fixtures, 5u, cam, 120.0f, 1.0f / 60.0f);
        CHECK(engine->UploadPendingSpawns(dummyCmd));
        CHECK(engine->Simulate(dummyCmd, cam, 1.0f / 60.0f, nullptr, nullptr));
    }
    g_trackAllocations = false;

    CHECK(g_trackedAllocCount == 0ull);
    CHECK(totalEmitted >= 12u);

    engine->Shutdown(dummyDev);
    delete engine;
}

} // namespace

int main()
{
    TestStructLayoutAndPacking();
    TestOrthoDepthConversionMatchesGlm();
    TestDepthBouncePhysics();
    TestLazyVramBudgetAndRingWraparound();
    TestLocalizedPbrLightPoolDecayAndCapping();
    TestZeroPerTickHeapAllocations();
    TestWorldFixtureAnchorsAndArchetypes();
    TestOrbitalLanternMothStaysOnCrown();
    TestWorldFixtureEmissionAndZeroAlloc();

    if (g_failures == 0)
    {
        std::printf(
            "gpu_particles_test: ALL PASSED (max=%u, activeVRAM=%llu B / %.2f MiB, 0 per-tick heap allocs)\n",
            kMaxGpuParticles,
            static_cast<unsigned long long>(GpuParticle_ComputeActiveVramBytes()),
            double(GpuParticle_ComputeActiveVramBytes()) / (1024.0 * 1024.0));
        return 0;
    }

    std::fprintf(stderr, "gpu_particles_test: %d FAILURE(S)\n", g_failures);
    return 1;
}
