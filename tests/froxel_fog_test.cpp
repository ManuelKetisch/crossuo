// SPDX-License-Identifier: AGPL-3.0-or-later

#include <cmath>
#include <cstdio>
#include <stdint.h>
#include <vector>

#include "Renderer/GPU/DeferredPbrLighting.h"
#include "Renderer/GPU/DioramaAoGiPass.h"
#include "Renderer/GPU/FroxelVolumetricFog.h"
#include "Renderer/GPU/ShadowMapPass.h"

namespace {

int g_Failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do                                                                                         \
    {                                                                                          \
        if (!(cond))                                                                           \
        {                                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++g_Failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_NEAR(actual, expected, eps)                                                     \
    do                                                                                         \
    {                                                                                          \
        const float _a = (actual);                                                             \
        const float _e = (expected);                                                           \
        if (std::fabs(_a - _e) > (eps))                                                        \
        {                                                                                      \
            std::fprintf(                                                                      \
                stderr,                                                                        \
                "FAIL %s:%d: %s = %.6f (expected %.6f +/- %.6f)\n",                            \
                __FILE__,                                                                      \
                __LINE__,                                                                      \
                #actual,                                                                       \
                double(_a),                                                                    \
                double(_e),                                                                    \
                double(eps));                                                                  \
            ++g_Failures;                                                                      \
        }                                                                                      \
    } while (0)

static DioramaOrthoCameraState MakeTestCamera(
    int32_t vpW, int32_t vpH, float originX, float originY, float scale = 1.0f)
{
    DioramaOrthoCameraState cam;
    cam.viewportX = 0;
    cam.viewportY = 0;
    cam.viewportWidth = vpW;
    cam.viewportHeight = vpH;
    cam.sceneScale = scale;
    cam.nearZ = -1024;
    cam.farZ = 1024;
    cam.worldOriginPxX = originX;
    cam.worldOriginPxY = originY;
    cam.rendererTier = kDioramaRendererTierB_Diorama;
    return cam;
}

void TestFroxelGridAspectAndLinearDepth()
{
    // 16:9 (1440p & 1080p) -> 160 x 90 x 64
    const DioramaFroxelGridDims d1440 = FroxelVolumetricFog_ComputeGridDims(2560u, 1440u);
    EXPECT_TRUE(d1440.width == 160u);
    EXPECT_TRUE(d1440.height == 90u);
    EXPECT_TRUE(d1440.depth == 64u);
    EXPECT_TRUE(d1440.halfResWidth == 1280u);
    EXPECT_TRUE(d1440.halfResHeight == 720u);

    const DioramaFroxelGridDims d1080 = FroxelVolumetricFog_ComputeGridDims(1920u, 1080u);
    EXPECT_TRUE(d1080.width == 160u && d1080.height == 90u && d1080.depth == 64u);

    // 16:10 -> 144 x 90 x 64
    const DioramaFroxelGridDims d1610 = FroxelVolumetricFog_ComputeGridDims(2560u, 1600u);
    EXPECT_TRUE(d1610.width == 144u && d1610.height == 90u && d1610.depth == 64u);

    // 4:3 -> 120 x 90 x 64
    const DioramaFroxelGridDims d43 = FroxelVolumetricFog_ComputeGridDims(1600u, 1200u);
    EXPECT_TRUE(d43.width == 120u && d43.height == 90u && d43.depth == 64u);

    // 21:9 ultrawide -> 216 x 90 x 64 (multiple of 8, clamped <= 224)
    const DioramaFroxelGridDims d219 = FroxelVolumetricFog_ComputeGridDims(3440u, 1440u);
    EXPECT_TRUE((d219.width % 8u) == 0u);
    EXPECT_TRUE(d219.width >= 208u && d219.width <= kDioramaFroxelMaxWidth);
    EXPECT_TRUE(d219.height == 90u && d219.depth == 64u);

    // Strictly linear orthographic depth mapping over [-1024, 1024] (32.0 UO units per slice).
    const float expectedStep = 2048.0f / 64.0f;
    for (uint32_t s = 0u; s < 63u; ++s)
    {
        const float z0 = FroxelVolumetricFog_SliceToLinearZ(float(s), 64u, -1024.0f, 1024.0f);
        const float z1 = FroxelVolumetricFog_SliceToLinearZ(float(s + 1u), 64u, -1024.0f, 1024.0f);
        EXPECT_NEAR(z1 - z0, expectedStep, 1e-4f);

        const float backSlice = FroxelVolumetricFog_LinearZToSlice(z0, 64u, -1024.0f, 1024.0f);
        EXPECT_NEAR(backSlice, float(s) + 0.5f, 1e-3f);
    }

    // Henyey-Greenstein phase function checks.
    const float iso = FroxelVolumetricFog_HenyeyGreenstein(0.25f, 0.0f);
    EXPECT_NEAR(iso, 1.0f / (4.0f * 3.14159265359f), 1e-4f);
    const float fwd = FroxelVolumetricFog_HenyeyGreenstein(0.95f, 0.62f);
    const float bwd = FroxelVolumetricFog_HenyeyGreenstein(-0.95f, 0.62f);
    EXPECT_TRUE(fwd > iso * 3.0f);
    EXPECT_TRUE(fwd > bwd * 10.0f);
}

void TestSunOrthoTexelSnappingInvariance()
{
    DioramaSunShadowConfig cfg;
    cfg.sunDirection = glm::vec3(-0.42f, -0.52f, 0.74f);
    cfg.orthoHalfExtentPx = 1200.0f;
    cfg.orthoDepthRangePx = 1536.0f;

    const DioramaOrthoCameraState baseCam = MakeTestCamera(1280, 720, 4096.0f, 2048.0f, 1.0f);
    const DioramaSunShadowState baseState =
        ComputeTexelSnappedOrthoSunMatrix(baseCam, cfg, kDioramaSunShadowMapSize);
    EXPECT_TRUE(baseState.worldTexelSizePx > 0.0f);

    const glm::vec3 testWorldPoints[3] = {
        glm::vec3(4500.25f, 2310.75f, 12.0f),
        glm::vec3(4720.0f, 2405.5f, -48.0f),
        glm::vec3(4310.5f, 2190.0f, 64.0f),
    };

    const float panOffsets[5][2] = {
        { 0.13f, -0.37f },
        { 1.71f, 2.49f },
        { -17.83f, 43.21f },
        { 128.64f, -91.19f },
        { 0.01f, 0.01f },
    };

    for (int p = 0; p < 5; ++p)
    {
        const DioramaOrthoCameraState pannedCam = MakeTestCamera(
            1280, 720, 4096.0f + panOffsets[p][0], 2048.0f + panOffsets[p][1], 1.0f);
        const DioramaSunShadowState pannedState =
            ComputeTexelSnappedOrthoSunMatrix(pannedCam, cfg, kDioramaSunShadowMapSize);

        for (int i = 0; i < 3; ++i)
        {
            const glm::vec4 c0 = baseState.lightViewProj * glm::vec4(testWorldPoints[i], 1.0f);
            const glm::vec4 c1 = pannedState.lightViewProj * glm::vec4(testWorldPoints[i], 1.0f);

            const float texX0 = (c0.x * 0.5f + 0.5f) * float(kDioramaSunShadowMapSize);
            const float texY0 = (0.5f - c0.y * 0.5f) * float(kDioramaSunShadowMapSize);
            const float texX1 = (c1.x * 0.5f + 0.5f) * float(kDioramaSunShadowMapSize);
            const float texY1 = (0.5f - c1.y * 0.5f) * float(kDioramaSunShadowMapSize);

            const float dx = texX1 - texX0;
            const float dy = texY1 - texY0;
            const float fracX = std::fabs(dx - std::floor(dx + 0.5f));
            const float fracY = std::fabs(dy - std::floor(dy + 0.5f));

            // Shadow texel shift MUST be strictly an integer number of texels (zero swimming).
            EXPECT_TRUE(fracX < 2e-3f);
            EXPECT_TRUE(fracY < 2e-3f);
        }
    }

    // Slope depth bias increases smoothly at grazing angles and respects clamp.
    const float biasPerp = ShadowMapPass_ComputeSlopeDepthBias(0.0012f, 1.0f, 0.0045f);
    const float biasGrazing = ShadowMapPass_ComputeSlopeDepthBias(0.0012f, 0.1f, 0.0045f);
    EXPECT_NEAR(biasPerp, 0.0012f, 1e-6f);
    EXPECT_TRUE(biasGrazing > biasPerp && biasGrazing <= 0.0045f);
}

void TestTorchShadowAtlasPackingAndPrioritization()
{
    std::vector<DioramaPointLight> lights;
    // 0: invalid zero-radius light (must be ignored)
    DioramaPointLight invalid0 = { 500.0f, 500.0f, 0.0f, 0.0f, 1.0f, 0.8f, 0.4f, 5.0f };
    lights.push_back(invalid0);
    // 1: invalid zero-intensity light (must be ignored)
    DioramaPointLight invalid1 = { 500.0f, 500.0f, 0.0f, 200.0f, 1.0f, 0.8f, 0.4f, 0.0f };
    lights.push_back(invalid1);
    // 2..15: 14 valid lights at increasing distance from camera focus (500, 500, 0)
    for (int i = 0; i < 14; ++i)
    {
        DioramaPointLight l;
        l.worldX = 500.0f + float(i) * 90.0f;
        l.worldY = 500.0f + float(i % 3) * 20.0f;
        l.worldZ = 10.0f;
        l.radius = 240.0f;
        l.r = 1.0f;
        l.g = 0.65f;
        l.b = 0.25f;
        l.intensity = 3.0f;
        lights.push_back(l);
    }

    DioramaTorchShadowSlot slots[kDioramaMaxShadowTorches];
    const uint32_t count = ShadowMapPass_SelectTorchShadowCasters(
        lights.data(),
        static_cast<uint32_t>(lights.size()),
        glm::vec3(500.0f, 500.0f, 0.0f),
        slots);

    EXPECT_TRUE(count == kDioramaMaxShadowTorches);
    // Closest valid light is index 2, followed by descending priority scores.
    EXPECT_TRUE(slots[0].sourceLightIndex == 2);
    for (uint32_t i = 1u; i < count; ++i)
    {
        EXPECT_TRUE(slots[i - 1u].priorityScore >= slots[i].priorityScore);
    }

    // Collect all 16 tiles (front + back per torch) and prove ZERO overlap and exact atlas bounds.
    std::vector<DioramaShadowTileRect> allTiles;
    for (uint32_t i = 0u; i < count; ++i)
    {
        allTiles.push_back(slots[i].frontTile);
        allTiles.push_back(slots[i].backTile);
    }
    EXPECT_TRUE(allTiles.size() == 16u);
    for (size_t a = 0u; a < allTiles.size(); ++a)
    {
        const DioramaShadowTileRect &ra = allTiles[a];
        EXPECT_TRUE(ra.pixelW == kDioramaTorchAtlasTileSize);
        EXPECT_TRUE(ra.pixelH == kDioramaTorchAtlasTileSize);
        EXPECT_TRUE(ra.pixelX + ra.pixelW <= kDioramaTorchShadowAtlasSize);
        EXPECT_TRUE(ra.pixelY + ra.pixelH <= kDioramaTorchShadowAtlasSize);
        EXPECT_TRUE(ra.uvMinX >= 0.0f && ra.uvMinX + ra.uvScaleX <= 1.0001f);
        EXPECT_TRUE(ra.uvMinY >= 0.0f && ra.uvMinY + ra.uvScaleY <= 1.0001f);

        for (size_t b = a + 1u; b < allTiles.size(); ++b)
        {
            const DioramaShadowTileRect &rb = allTiles[b];
            const bool disjointX =
                (ra.pixelX + ra.pixelW <= rb.pixelX) || (rb.pixelX + rb.pixelW <= ra.pixelX);
            const bool disjointY =
                (ra.pixelY + ra.pixelH <= rb.pixelY) || (rb.pixelY + rb.pixelH <= ra.pixelY);
            EXPECT_TRUE(disjointX || disjointY);
        }
    }

    // Dual-paraboloid front (+Z) and back (-Z) hemisphere UV projection checks.
    glm::vec2 uvFront(0.0f);
    float depthFront = 0.0f;
    bool isFront = false;
    const bool okFront = ShadowMapPass_ComputeDualParaboloidUV(
        slots[0],
        glm::vec3(slots[0].worldX + 40.0f, slots[0].worldY - 20.0f, slots[0].worldZ + 60.0f),
        &uvFront,
        &depthFront,
        &isFront);
    EXPECT_TRUE(okFront && isFront);
    EXPECT_TRUE(uvFront.x >= slots[0].frontTile.uvMinX &&
                uvFront.x <= slots[0].frontTile.uvMinX + slots[0].frontTile.uvScaleX);
    EXPECT_TRUE(uvFront.y >= slots[0].frontTile.uvMinY &&
                uvFront.y <= slots[0].frontTile.uvMinY + slots[0].frontTile.uvScaleY);
    EXPECT_TRUE(depthFront > 0.0f && depthFront < 1.0f);

    glm::vec2 uvBack(0.0f);
    float depthBack = 0.0f;
    bool isFrontBack = true;
    const bool okBack = ShadowMapPass_ComputeDualParaboloidUV(
        slots[0],
        glm::vec3(slots[0].worldX - 30.0f, slots[0].worldY + 15.0f, slots[0].worldZ - 50.0f),
        &uvBack,
        &depthBack,
        &isFrontBack);
    EXPECT_TRUE(okBack && !isFrontBack);
    EXPECT_TRUE(uvBack.x >= slots[0].backTile.uvMinX &&
                uvBack.x <= slots[0].backTile.uvMinX + slots[0].backTile.uvScaleX);
    EXPECT_TRUE(uvBack.y >= slots[0].backTile.uvMinY &&
                uvBack.y <= slots[0].backTile.uvMinY + slots[0].backTile.uvScaleY);

    // Out-of-radius sample returns false.
    glm::vec2 uvFar(0.0f);
    float depthFar = 0.0f;
    const bool okFar = ShadowMapPass_ComputeDualParaboloidUV(
        slots[0],
        glm::vec3(slots[0].worldX + 500.0f, slots[0].worldY, slots[0].worldZ),
        &uvFar,
        &depthFar);
    EXPECT_TRUE(!okFar);
}

void TestFroxelHistoryResetAllSixTriggers()
{
    // Continuous frame with valid history preserves configured temporal blend weight.
    EXPECT_NEAR(
        FroxelVolumetricFog_ComputeTemporalBlendWeight(DioramaHistoryReset_None, true, 0.85f),
        0.85f,
        1e-5f);

    // Invalid history forces 0.0 even with None flags.
    EXPECT_NEAR(
        FroxelVolumetricFog_ComputeTemporalBlendWeight(DioramaHistoryReset_None, false, 0.85f),
        0.0f,
        1e-6f);

    // Mandatory ADR-006 §3 #2: ALL 6 discontinuity triggers + FirstFrame + Explicit -> 0.0!
    const uint32_t triggers[8] = {
        DioramaHistoryReset_Teleport,
        DioramaHistoryReset_MapChanged,
        DioramaHistoryReset_ZoomChanged,
        DioramaHistoryReset_ViewportResized,
        DioramaHistoryReset_RendererTierChanged,
        DioramaHistoryReset_RoofCutawayChanged,
        DioramaHistoryReset_FirstFrame,
        DioramaHistoryReset_Explicit,
    };
    for (int i = 0; i < 8; ++i)
    {
        const float w = FroxelVolumetricFog_ComputeTemporalBlendWeight(triggers[i], true, 0.85f);
        EXPECT_NEAR(w, 0.0f, 1e-6f);
    }
}

void TestBilateralUpsampleWeights()
{
    const float wCenter = FroxelVolumetricFog_ComputeBilateralWeight(0.40f, 0.40f, 0.0f, 0.015f, 1.25f);
    EXPECT_NEAR(wCenter, 1.0f, 1e-6f);

    const float wNearSameDepth =
        FroxelVolumetricFog_ComputeBilateralWeight(0.40f, 0.40f, 1.0f, 0.015f, 1.25f);
    EXPECT_TRUE(wNearSameDepth > 0.5f && wNearSameDepth < 1.0f);

    // Sharp diorama cliff/sprite edge (0.20 vs 0.55) must suppress fog bleed to near zero.
    const float wEdgeDiscontinuity =
        FroxelVolumetricFog_ComputeBilateralWeight(0.20f, 0.55f, 1.0f, 0.015f, 1.25f);
    EXPECT_TRUE(wEdgeDiscontinuity < 1e-6f);
}

void TestGgxPbrAndSpecularRoughnessAA()
{
    // 1. ADR-006 §3 #1 Geometric Specular Roughness AA
    const float rFlat = ComputeGeometricSpecularRoughnessAA(
        0.12f, glm::vec3(0.0f), glm::vec3(0.0f), 0.25f, 0.18f);
    EXPECT_NEAR(rFlat, 0.12f, 1e-5f);

    const float rMildBevel = ComputeGeometricSpecularRoughnessAA(
        0.12f, glm::vec3(0.25f, 0.0f, 0.0f), glm::vec3(0.0f, 0.25f, 0.0f), 0.25f, 0.18f);
    const float rSharpBevel = ComputeGeometricSpecularRoughnessAA(
        0.12f, glm::vec3(0.90f, 0.0f, 0.0f), glm::vec3(0.0f, 0.90f, 0.0f), 0.25f, 0.18f);

    EXPECT_TRUE(rMildBevel > rFlat + 0.05f);
    EXPECT_TRUE(rSharpBevel > rMildBevel);
    EXPECT_TRUE(rSharpBevel <= 1.0f);
    // Clamped variance ceiling check: sqrt(0.12^2 + 0.18) ~= 0.4409
    EXPECT_NEAR(rSharpBevel, std::sqrt(0.12f * 0.12f + 0.18f), 1e-4f);

    // Verify specular firefly suppression on glossy bevels!
    const glm::vec3 n(0.0f, 0.0f, 1.0f);
    const glm::vec3 v(0.0f, 0.0f, 1.0f);
    const glm::vec3 l(0.0f, 0.0f, 1.0f); // exact mirror half-vector peak
    const DioramaPbrDirectEval rawPeak = DeferredPbr_EvaluateDirectGGX(
        glm::vec3(0.8f), 0.08f, 0.0f, n, v, l, glm::vec3(2.0f),
        glm::vec3(0.0f), glm::vec3(0.0f));
    const DioramaPbrDirectEval aaPeak = DeferredPbr_EvaluateDirectGGX(
        glm::vec3(0.8f), 0.08f, 0.0f, n, v, l, glm::vec3(2.0f),
        glm::vec3(0.85f, 0.0f, 0.0f), glm::vec3(0.0f, 0.85f, 0.0f));
    EXPECT_TRUE(aaPeak.filteredRoughness > rawPeak.filteredRoughness);
    EXPECT_TRUE(aaPeak.specular.x < rawPeak.specular.x * 0.15f);

    // 2. Energy conservation: pure metal has strictly zero diffuse; dielectric has diffuse + Fresnel.
    const DioramaPbrDirectEval metalEval = DeferredPbr_EvaluateDirectGGX(
        glm::vec3(0.95f, 0.78f, 0.32f), 0.35f, 1.0f, n, v, glm::normalize(glm::vec3(0.2f, 0.3f, 0.9f)),
        glm::vec3(1.5f));
    EXPECT_NEAR(metalEval.diffuse.x, 0.0f, 1e-6f);
    EXPECT_NEAR(metalEval.diffuse.y, 0.0f, 1e-6f);
    EXPECT_NEAR(metalEval.diffuse.z, 0.0f, 1e-6f);
    EXPECT_TRUE(metalEval.specular.x > 0.0f && metalEval.specular.x > metalEval.specular.z);

    const DioramaPbrDirectEval dielEval = DeferredPbr_EvaluateDirectGGX(
        glm::vec3(0.6f, 0.6f, 0.6f), 0.70f, 0.0f, n, v, glm::normalize(glm::vec3(0.2f, 0.3f, 0.9f)),
        glm::vec3(1.5f));
    EXPECT_TRUE(dielEval.diffuse.x > 0.0f && dielEval.specular.x > 0.0f);
    EXPECT_NEAR(dielEval.totalRadiance.x, dielEval.diffuse.x + dielEval.specular.x, 1e-5f);

    // Fresnel Schlick grazing reflection exceeds normal incidence.
    const glm::vec3 fNormal = DeferredPbr_FresnelSchlick(1.0f, glm::vec3(0.04f));
    const glm::vec3 fGrazing = DeferredPbr_FresnelSchlick(0.05f, glm::vec3(0.04f));
    EXPECT_NEAR(fNormal.x, 0.04f, 1e-5f);
    EXPECT_TRUE(fGrazing.x > 0.75f && fGrazing.x <= 1.0f);

    // Back-facing light yields zero radiance.
    const DioramaPbrDirectEval backEval = DeferredPbr_EvaluateDirectGGX(
        glm::vec3(0.8f), 0.5f, 0.0f, n, v, glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(2.0f));
    EXPECT_NEAR(backEval.totalRadiance.x, 0.0f, 1e-6f);

    // Point-light attenuation monotonicity & exact radius cutoff.
    const float a0 = DeferredPbr_ComputePointLightAttenuation(0.0f, 200.0f);
    const float aMid = DeferredPbr_ComputePointLightAttenuation(100.0f, 200.0f);
    const float aEdge = DeferredPbr_ComputePointLightAttenuation(200.0f, 200.0f);
    EXPECT_NEAR(a0, 1.0f, 1e-5f);
    EXPECT_TRUE(aMid > 0.0f && aMid < a0);
    EXPECT_NEAR(aEdge, 0.0f, 1e-6f);
}

void TestVramBudgetsAndHeadlessLifecycle()
{
    // 0 B when inactive
    EXPECT_TRUE(ShadowMapPass_ComputeVramBytes(false) == 0ull);
    EXPECT_TRUE(FroxelVolumetricFog_ComputeVramBytes(2560u, 1440u, false) == 0ull);

    // Active VRAM strictly <= 110 MB at 1440p, 4K, and 21:9 ultrawide.
    const uint64_t shadowBytes = ShadowMapPass_ComputeVramBytes(true);
    EXPECT_TRUE(shadowBytes == 33554432ull); // 2048*2048*4 * 2 = 32 MiB

    const uint64_t froxel1440 = FroxelVolumetricFog_ComputeVramBytes(2560u, 1440u, true);
    const uint64_t froxel4K = FroxelVolumetricFog_ComputeVramBytes(3840u, 2160u, true);
    const uint64_t froxel219 = FroxelVolumetricFog_ComputeVramBytes(3440u, 1440u, true);

    EXPECT_TRUE(shadowBytes + froxel1440 <= kDioramaShadowAndFroxelMaxVramBytes);
    EXPECT_TRUE(shadowBytes + froxel4K <= kDioramaShadowAndFroxelMaxVramBytes);
    EXPECT_TRUE(shadowBytes + froxel219 <= kDioramaShadowAndFroxelMaxVramBytes);

    // Headless lifecycle test with dummy non-null handles (zero libSDL3 calls).
    SDL_GPUDevice *dummyDevice = reinterpret_cast<SDL_GPUDevice *>(uintptr_t(0x1u));
    SDL_GPUCommandBuffer *dummyCmd = reinterpret_cast<SDL_GPUCommandBuffer *>(uintptr_t(0x2u));
    SDL_GPUCopyPass *dummyCopy = reinterpret_cast<SDL_GPUCopyPass *>(uintptr_t(0x3u));
    const uint8_t dummyMetallib[4] = { 'M', 'T', 'L', 'B' };

    ShadowMapPass shadows;
    EXPECT_TRUE(shadows.Init(dummyDevice, dummyMetallib, sizeof(dummyMetallib)));
    EXPECT_TRUE(!shadows.EnsureAllocated(dummyDevice, kDioramaRendererTierClassic));
    EXPECT_TRUE(shadows.GetAllocatedBytes() == 0ull);
    EXPECT_TRUE(!shadows.EnsureAllocated(dummyDevice, kDioramaRendererTierA_HD2D));
    EXPECT_TRUE(shadows.GetAllocatedBytes() == 0ull);

    EXPECT_TRUE(shadows.EnsureAllocated(dummyDevice, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(shadows.IsAllocated());
    EXPECT_TRUE(shadows.GetAllocatedBytes() == shadowBytes);

    std::vector<DioramaGpuChunkDrawRef> emptyChunks;
    DioramaPointLight torch = { 640.0f, 360.0f, 16.0f, 220.0f, 1.0f, 0.7f, 0.3f, 2.5f };
    DioramaSunShadowConfig sunCfg;
    const DioramaOrthoCameraState cam = MakeTestCamera(1280, 720, 0.0f, 0.0f, 1.0f);
    EXPECT_TRUE(shadows.Execute(dummyDevice, dummyCmd, emptyChunks, cam, 0.0f, sunCfg, &torch, 1u));
    EXPECT_TRUE(shadows.GetActiveTorchShadowCount() == 1u);

    // Switch back to Tier A -> 0 B released immediately.
    EXPECT_TRUE(!shadows.EnsureAllocated(dummyDevice, kDioramaRendererTierA_HD2D));
    EXPECT_TRUE(!shadows.IsAllocated() && shadows.GetAllocatedBytes() == 0ull);
    shadows.Shutdown(dummyDevice);

    FroxelVolumetricFog fog;
    EXPECT_TRUE(fog.Init(dummyDevice, dummyMetallib, sizeof(dummyMetallib)));
    EXPECT_TRUE(!fog.EnsureAllocated(dummyDevice, 2560u, 1440u, kDioramaRendererTierClassic));
    EXPECT_TRUE(fog.GetAllocatedBytes() == 0ull);
    EXPECT_TRUE(fog.EnsureAllocated(dummyDevice, 2560u, 1440u, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(fog.IsAllocated() && fog.GetAllocatedBytes() == froxel1440);
    EXPECT_TRUE(!fog.HasValidHistory());
    fog.StagePointLights(&torch, 1u);
    EXPECT_TRUE(fog.HasPendingLightUpload());
    EXPECT_TRUE(fog.UploadStagedPointLights(dummyDevice, dummyCopy));
    EXPECT_TRUE(!fog.HasPendingLightUpload());
    // Resize invalidates history and updates aspect-derived grid cleanly.
    EXPECT_TRUE(fog.EnsureAllocated(dummyDevice, 1600u, 1200u, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(fog.GetGridDims().width == 120u && !fog.HasValidHistory());
    fog.Shutdown(dummyDevice);
    EXPECT_TRUE(fog.GetAllocatedBytes() == 0ull);

    DeferredPbrLighting pbr;
    EXPECT_TRUE(pbr.Init(
        dummyDevice, dummyMetallib, sizeof(dummyMetallib), SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT));
    EXPECT_TRUE(pbr.IsReady());
    pbr.StagePointLights(&torch, 1u);
    EXPECT_TRUE(pbr.UploadStagedPointLights(dummyDevice, dummyCopy));
    EXPECT_TRUE(pbr.GetAllocatedBytes() < 8192ull); // ~4 KB light SSBO + 1x1 fallbacks
    pbr.Shutdown(dummyDevice);
    EXPECT_TRUE(!pbr.IsReady() && pbr.GetAllocatedBytes() == 0ull);

    std::printf(
        "VRAM summary: Shadow=%.2f MB, Froxel(1440p)=%.2f MB, Combined(1440p)=%.2f MB (<= 110 MB)\n",
        double(shadowBytes) / 1e6,
        double(froxel1440) / 1e6,
        double(shadowBytes + froxel1440) / 1e6);
}

void TestGtaoPcssAndMetric3D()
{
    // Exact UO metric 3D reconstruction at Britain coordinates (worldDepthRef = 3130):
    const float ref = 3130.0f;
    // Ground at (1450, 1680, z=0) and 5 tiles south (1455, 1680, z=0) must both have H_px == 0.
    const glm::vec3 groundA = DioramaAoGi_ToMetric3D(
        glm::vec3((1450.0f - 1680.0f) * 22.0f, 3130.0f * 22.0f, 1.27f), ref);
    const glm::vec3 groundB = DioramaAoGi_ToMetric3D(
        glm::vec3((1455.0f - 1680.0f) * 22.0f, 3135.0f * 22.0f, 6.27f), ref);
    EXPECT_NEAR(groundA.z, 0.0f, 0.05f);
    EXPECT_NEAR(groundB.z, 0.0f, 0.05f);

    // Cliff top at z=10 recovers exact +40 px elevation.
    const glm::vec3 cliffTop = DioramaAoGi_ToMetric3D(
        glm::vec3((1450.0f - 1680.0f) * 22.0f, 3130.0f * 22.0f - 40.0f, 1.37f), ref);
    EXPECT_NEAR(cliffTop.z, 40.0f, 0.10f);
    EXPECT_NEAR(cliffTop.y, groundA.y, 0.15f);

    // PCSS penumbra radius grows monotonically with blocker distance and clamps cleanly.
    const float pContact = DioramaAoGi_ComputePcssPenumbraTexels(0.50f, 0.499f, 260.0f, 0.85f, 11.5f);
    const float pMid = DioramaAoGi_ComputePcssPenumbraTexels(0.50f, 0.485f, 260.0f, 0.85f, 11.5f);
    const float pFar = DioramaAoGi_ComputePcssPenumbraTexels(0.50f, 0.300f, 260.0f, 0.85f, 11.5f);
    EXPECT_TRUE(pContact >= 0.85f && pContact < pMid);
    EXPECT_TRUE(pMid > 3.0f && pMid < pFar);
    EXPECT_NEAR(pFar, 11.5f, 1e-5f);

    // GTAO + SSGI strict 0 B inactive VRAM and headless Tier B lifecycle.
    EXPECT_TRUE(DioramaAoGi_ComputeVramBytes(2560u, 1440u, false) == 0ull);
    const uint64_t aogi1440 = DioramaAoGi_ComputeVramBytes(2560u, 1440u, true);
    EXPECT_TRUE(aogi1440 > 0ull && aogi1440 <= 16ull * 1024ull * 1024ull);

    SDL_GPUDevice *dummyDevice = reinterpret_cast<SDL_GPUDevice *>(uintptr_t(0x1u));
    const uint8_t dummyMetallib[4] = { 'M', 'T', 'L', 'B' };
    DioramaAoGiPass aoGi;
    EXPECT_TRUE(aoGi.Init(dummyDevice, dummyMetallib, sizeof(dummyMetallib)));
    EXPECT_TRUE(!aoGi.EnsureAllocated(dummyDevice, 2560u, 1440u, kDioramaRendererTierClassic));
    EXPECT_TRUE(aoGi.GetAllocatedBytes() == 0ull);
    EXPECT_TRUE(!aoGi.EnsureAllocated(dummyDevice, 2560u, 1440u, kDioramaRendererTierA_HD2D));
    EXPECT_TRUE(aoGi.GetAllocatedBytes() == 0ull);
    EXPECT_TRUE(aoGi.EnsureAllocated(dummyDevice, 2560u, 1440u, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(aoGi.IsAllocated() && aoGi.GetAllocatedBytes() == aogi1440);
    aoGi.ReleaseResources(dummyDevice);
    EXPECT_TRUE(!aoGi.IsAllocated() && aoGi.GetAllocatedBytes() == 0ull);
    aoGi.Shutdown(dummyDevice);
}

} // namespace

int main()
{
    TestFroxelGridAspectAndLinearDepth();
    TestSunOrthoTexelSnappingInvariance();
    TestTorchShadowAtlasPackingAndPrioritization();
    TestFroxelHistoryResetAllSixTriggers();
    TestBilateralUpsampleWeights();
    TestGgxPbrAndSpecularRoughnessAA();
    TestVramBudgetsAndHeadlessLifecycle();
    TestGtaoPcssAndMetric3D();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "froxel_fog_test: %d failure(s)\n", g_Failures);
        return 1;
    }
    std::printf("froxel_fog_test: ALL PASS\n");
    return 0;
}
