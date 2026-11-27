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

} // namespace

int main()
{
    TestStructLayoutAndPacking();
    TestOrthoDepthConversionMatchesGlm();
    TestDepthBouncePhysics();
    TestLazyVramBudgetAndRingWraparound();
    TestLocalizedPbrLightPoolDecayAndCapping();
    TestZeroPerTickHeapAllocations();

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
