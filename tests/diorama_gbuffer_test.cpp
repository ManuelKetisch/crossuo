// SPDX-License-Identifier: AGPL-3.0-or-later

#include <cmath>
#include <cstdio>
#include <string>

#include "Assistant/core/modernconfig.h"
#include "Renderer/GPU/DioramaGBuffer.h"
#include "Renderer/GPU/MotionVectorPass.h"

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

void TestGBufferLayoutAndBudget()
{
    EXPECT_TRUE(DioramaGBuffer_GetTotalBytesPerPixel() == 29u);
    EXPECT_TRUE(DioramaGBuffer_GetTotalBytesPerPixel() == kDioramaGBufferBytesPerPixel);
    EXPECT_TRUE(DioramaGBuffer_GetGeometryMrtCount() == 4u);
    EXPECT_TRUE(DioramaGBuffer_GetColorTargetCount() == 6u);

    // 2560 x 1440 x 29 B/px = 106,905,600 bytes (~106.9 MB).
    const uint64_t bytes1440p = DioramaGBuffer_ComputeFootprintBytes(2560u, 1440u);
    EXPECT_TRUE(bytes1440p == 106905600ull);
    EXPECT_TRUE(bytes1440p == kDioramaGBuffer1440pBytes);
    EXPECT_TRUE(DioramaGBuffer_ComputeFootprintBytes(0u, 1440u) == 0ull);
    EXPECT_TRUE(DioramaGBuffer_ComputeFootprintBytes(2560u, 0u) == 0ull);

    // Verify every target format & byte budget matches PRD §8.1 + ADR-006.
    const DioramaGBufferTargetSpec &albedo =
        DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Albedo);
    const DioramaGBufferTargetSpec &normal =
        DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::WorldNormal);
    const DioramaGBufferTargetSpec &orm = DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Orm);
    const DioramaGBufferTargetSpec &emissive =
        DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Emissive);
    const DioramaGBufferTargetSpec &depth =
        DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::Depth);
    const DioramaGBufferTargetSpec &motion =
        DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::MotionVectors);
    const DioramaGBufferTargetSpec &reactive =
        DioramaGBuffer_GetTargetSpec(DioramaGBufferTarget::ReactiveMask);

    EXPECT_TRUE(albedo.format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM && albedo.bytesPerPixel == 4u);
    EXPECT_TRUE(
        (normal.format == SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM ||
         normal.format == SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT) &&
        normal.bytesPerPixel == 4u);
    EXPECT_TRUE(orm.format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM && orm.bytesPerPixel == 4u);
    EXPECT_TRUE(
        emissive.format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT &&
        emissive.bytesPerPixel == 8u);
    EXPECT_TRUE(
        depth.format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT && depth.bytesPerPixel == 4u &&
        depth.isDepth);
    EXPECT_TRUE(
        motion.format == SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT && motion.bytesPerPixel == 4u &&
        motion.supportsComputeWrite);
    EXPECT_TRUE(
        reactive.format == SDL_GPU_TEXTUREFORMAT_R8_UNORM && reactive.bytesPerPixel == 1u &&
        reactive.supportsComputeWrite);

    // Reactive mask roundtrip (upright animated 2D sprites + transparent VFX).
    const uint8_t flags =
        uint8_t(kDioramaReactiveFlag_UprightSprite | kDioramaReactiveFlag_TransparentVfx);
    const float encoded = DioramaGBuffer_EncodeReactiveMask(flags);
    EXPECT_TRUE(encoded > 0.0f && encoded <= 1.0f);
    EXPECT_TRUE(DioramaGBuffer_DecodeReactiveMask(encoded) == flags);
    EXPECT_TRUE(DioramaGBuffer_DecodeReactiveMask(0.0f) == 0u);
    EXPECT_TRUE(DioramaGBuffer_DecodeReactiveMask(1.0f) == 255u);
}

void TestGBufferLazyAllocationAndRelease()
{
    DioramaGBuffer gb;
    SDL_GPUDevice *fakeDevice = reinterpret_cast<SDL_GPUDevice *>(uintptr_t(0x1));

    // Unallocated initially -> 0 bytes.
    EXPECT_TRUE(!gb.IsAllocated());
    EXPECT_TRUE(gb.GetAllocatedBytes() == 0ull);
    EXPECT_TRUE(gb.GetAlbedo() == nullptr);

    // Classic (0) and Tier A (1) MUST retain 0 MB allocated.
    EXPECT_TRUE(!gb.EnsureAllocated(fakeDevice, 2560u, 1440u, kDioramaRendererTierClassic));
    EXPECT_TRUE(!gb.IsAllocated());
    EXPECT_TRUE(gb.GetAllocatedBytes() == 0ull);

    EXPECT_TRUE(!gb.EnsureAllocated(fakeDevice, 2560u, 1440u, kDioramaRendererTierA_HD2D));
    EXPECT_TRUE(!gb.IsAllocated());
    EXPECT_TRUE(gb.GetAllocatedBytes() == 0ull);

    // Null device rejected cleanly even for Tier B.
    EXPECT_TRUE(!gb.EnsureAllocated(nullptr, 2560u, 1440u, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(!gb.IsAllocated());
    EXPECT_TRUE(gb.GetAllocatedBytes() == 0ull);

    // Tier B (2) lazily allocates all 7 targets.
    EXPECT_TRUE(gb.EnsureAllocated(fakeDevice, 1280u, 720u, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(gb.IsAllocated());
    EXPECT_TRUE(gb.GetWidth() == 1280u && gb.GetHeight() == 720u);
    EXPECT_TRUE(gb.GetAllocatedBytes() == 1280ull * 720ull * 29ull);
    EXPECT_TRUE(gb.GetResizeGeneration() == 1u);
    EXPECT_TRUE(gb.GetAlbedo() != nullptr);
    EXPECT_TRUE(gb.GetWorldNormal() != nullptr);
    EXPECT_TRUE(gb.GetOrm() != nullptr);
    EXPECT_TRUE(gb.GetEmissive() != nullptr);
    EXPECT_TRUE(gb.GetDepth() != nullptr);
    EXPECT_TRUE(gb.GetMotionVectors() != nullptr);
    EXPECT_TRUE(gb.GetReactiveMask() != nullptr);

    // Same size -> no-op (generation unchanged).
    EXPECT_TRUE(gb.EnsureAllocated(fakeDevice, 1280u, 720u, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(gb.GetResizeGeneration() == 1u);

    // Resize to 1440p -> updates footprint to exact 106,905,600 bytes.
    EXPECT_TRUE(gb.EnsureAllocated(fakeDevice, 2560u, 1440u, kDioramaRendererTierB_Diorama));
    EXPECT_TRUE(gb.GetWidth() == 2560u && gb.GetHeight() == 1440u);
    EXPECT_TRUE(gb.GetAllocatedBytes() == 106905600ull);
    EXPECT_TRUE(gb.GetResizeGeneration() == 2u);

    // Verify MRT descriptor helpers.
    SDL_GPUColorTargetInfo geomTargets[kDioramaGBufferGeometryMrtCount] = {};
    EXPECT_TRUE(gb.FillGeometryColorTargets(geomTargets, true) == 4u);
    EXPECT_TRUE(geomTargets[0].texture == gb.GetAlbedo());
    EXPECT_TRUE(geomTargets[1].texture == gb.GetWorldNormal());
    EXPECT_TRUE(geomTargets[2].texture == gb.GetOrm());
    EXPECT_TRUE(geomTargets[3].texture == gb.GetEmissive());

    SDL_GPUColorTargetInfo allColor[kDioramaGBufferColorTargetCount] = {};
    EXPECT_TRUE(gb.FillAllColorTargets(allColor, true) == 6u);
    SDL_GPUDepthStencilTargetInfo depthTarget = gb.MakeDepthTarget(true);
    EXPECT_TRUE(depthTarget.texture == gb.GetDepth());
    EXPECT_NEAR(depthTarget.clear_depth, 1.0f, 1e-6f);

    // Leaving Tier B (switching back to Tier A or Classic) releases to 0 bytes immediately!
    EXPECT_TRUE(!gb.EnsureAllocated(fakeDevice, 2560u, 1440u, kDioramaRendererTierA_HD2D));
    EXPECT_TRUE(!gb.IsAllocated());
    EXPECT_TRUE(gb.GetAllocatedBytes() == 0ull);
    EXPECT_TRUE(gb.GetAlbedo() == nullptr);
}

void TestOrthographicMotionVectors()
{
    DioramaOrthoCameraState camPrev;
    camPrev.viewportX = 0;
    camPrev.viewportY = 0;
    camPrev.viewportWidth = 1280;
    camPrev.viewportHeight = 720;
    camPrev.sceneScale = 1.0f;
    camPrev.nearZ = -1024;
    camPrev.farZ = 1024;
    camPrev.worldOriginPxX = 100.0f;
    camPrev.worldOriginPxY = 200.0f;

    // 1. Static world object under stationary camera -> exact (0, 0).
    {
        const glm::vec3 staticObj(500.0f, 400.0f, 12.0f);
        const glm::vec2 velUV =
            DioramaMotion_ComputePointVelocityUV(camPrev, camPrev, staticObj, staticObj, false);
        const glm::vec2 velPx = DioramaMotion_ComputePointVelocityPx(
            camPrev, camPrev, staticObj, staticObj, 1280u, 720u, false);
        EXPECT_NEAR(velUV.x, 0.0f, 1e-6f);
        EXPECT_NEAR(velUV.y, 0.0f, 1e-6f);
        EXPECT_NEAR(velPx.x, 0.0f, 1e-5f);
        EXPECT_NEAR(velPx.y, 0.0f, 1e-5f);
    }

    // 2. Panning camera (+22 px right, -14 px up) -> static world object shifts (-22, +14) px.
    {
        DioramaOrthoCameraState camCurr = camPrev;
        camCurr.worldOriginPxX += 22.0f;
        camCurr.worldOriginPxY -= 14.0f;

        const glm::vec3 staticObj(640.0f, 360.0f, 0.0f);
        const glm::vec2 velPx = DioramaMotion_ComputePointVelocityPx(
            camPrev, camCurr, staticObj, staticObj, 1280u, 720u, false);
        EXPECT_NEAR(velPx.x, -22.0f, 1e-4f);
        EXPECT_NEAR(velPx.y, 14.0f, 1e-4f);

        // At 2x Retina target (2560x1440), pixel delta scales cleanly to (-44, +28) px.
        const glm::vec2 velPx2x = DioramaMotion_ComputePointVelocityPx(
            camPrev, camCurr, staticObj, staticObj, 2560u, 1440u, false);
        EXPECT_NEAR(velPx2x.x, -44.0f, 1e-4f);
        EXPECT_NEAR(velPx2x.y, 28.0f, 1e-4f);

        // Verify matrix reprojection identity matches shader path:
        // prevClip = (prevVP * inverse(currVP)) * currClip -> currUV - prevUV == velUV.
        const glm::mat4 prevVP = DioramaMotion_BuildOrthoViewProj(camPrev);
        const glm::mat4 currVP = DioramaMotion_BuildOrthoViewProj(camCurr);
        const glm::mat4 reproj = prevVP * glm::inverse(currVP);
        const glm::vec4 currClip = currVP * glm::vec4(staticObj, 1.0f);
        const glm::vec4 prevClip = reproj * currClip;
        const glm::vec2 currUV(currClip.x * 0.5f + 0.5f, 0.5f - currClip.y * 0.5f);
        const glm::vec2 prevUV(prevClip.x * 0.5f + 0.5f, 0.5f - prevClip.y * 0.5f);
        const glm::vec2 shaderVelPx = (currUV - prevUV) * glm::vec2(1280.0f, 720.0f);
        EXPECT_NEAR(shaderVelPx.x, -22.0f, 1e-4f);
        EXPECT_NEAR(shaderVelPx.y, 14.0f, 1e-4f);
    }

    // 3. Stepping mobile with FloatOffset delta under stationary camera -> exact pixel delta.
    {
        const glm::vec2 prevFloat(2.5f, -1.0f);
        const glm::vec2 currFloat(10.5f, 5.0f);
        const glm::vec2 tileDelta(0.0f, 0.0f);
        const glm::vec2 stepUV =
            DioramaMotion_ComputeMobileStepVelocityUV(camPrev, prevFloat, currFloat, tileDelta);
        const glm::vec2 stepPx = stepUV * glm::vec2(1280.0f, 720.0f);
        EXPECT_NEAR(stepPx.x, 8.0f, 1e-4f);
        EXPECT_NEAR(stepPx.y, 6.0f, 1e-4f);
    }

    // 4. Combined camera pan (+20, -10) AND stepping mobile FloatOffset (+8, +6) -> (-12, +16) px.
    {
        DioramaOrthoCameraState camCurr = camPrev;
        camCurr.worldOriginPxX += 20.0f;
        camCurr.worldOriginPxY -= 10.0f;

        const glm::vec3 prevWorld(500.0f, 400.0f, 0.0f);
        const glm::vec3 currWorld(508.0f, 406.0f, 0.0f);
        const glm::vec2 directPx = DioramaMotion_ComputePointVelocityPx(
            camPrev, camCurr, prevWorld, currWorld, 1280u, 720u, false);
        EXPECT_NEAR(directPx.x, -12.0f, 1e-4f);
        EXPECT_NEAR(directPx.y, 16.0f, 1e-4f);

        const glm::vec2 camOnlyUV =
            DioramaMotion_ComputePointVelocityUV(camPrev, camCurr, currWorld, currWorld, false);
        const glm::vec2 mobStepUV = DioramaMotion_ComputeMobileStepVelocityUV(
            camPrev, glm::vec2(0.0f, 0.0f), glm::vec2(8.0f, 6.0f), glm::vec2(0.0f, 0.0f));
        const glm::vec2 combinedPx = (camOnlyUV + mobStepUV) * glm::vec2(1280.0f, 720.0f);
        EXPECT_NEAR(combinedPx.x, -12.0f, 1e-4f);
        EXPECT_NEAR(combinedPx.y, 16.0f, 1e-4f);
    }

    // 5. History reset zeroes velocity and triggers on every ADR-006 §3 #2 discontinuity.
    {
        DioramaOrthoCameraState camCurr = camPrev;
        camCurr.worldOriginPxX += 10.0f;
        const glm::vec2 zeroVel = DioramaMotion_ComputePointVelocityPx(
            camPrev, camCurr, glm::vec3(500.f, 400.f, 0.f), glm::vec3(500.f, 400.f, 0.f), 1280u,
            720u, true);
        EXPECT_NEAR(zeroVel.x, 0.0f, 1e-6f);
        EXPECT_NEAR(zeroVel.y, 0.0f, 1e-6f);

        // Continuous small pan -> no reset.
        EXPECT_TRUE(
            DioramaMotion_DetectHistoryReset(camPrev, camCurr, true, false) ==
            DioramaHistoryReset_None);

        // Teleport distance jump.
        DioramaOrthoCameraState teleportCam = camPrev;
        teleportCam.worldOriginPxX += 400.0f;
        EXPECT_TRUE(
            (DioramaMotion_DetectHistoryReset(camPrev, teleportCam, true, false) &
             DioramaHistoryReset_Teleport) != 0u);

        // Zoom change.
        DioramaOrthoCameraState zoomCam = camPrev;
        zoomCam.sceneScale = 1.25f;
        EXPECT_TRUE(
            (DioramaMotion_DetectHistoryReset(camPrev, zoomCam, true, false) &
             DioramaHistoryReset_ZoomChanged) != 0u);

        // RendererTier switch.
        DioramaOrthoCameraState tierCam = camPrev;
        tierCam.rendererTier = kDioramaRendererTierA_HD2D;
        EXPECT_TRUE(
            (DioramaMotion_DetectHistoryReset(camPrev, tierCam, true, false) &
             DioramaHistoryReset_RendererTierChanged) != 0u);

        // Roof cutaway change (GetMaxDrawZ / g_NoDrawRoof).
        DioramaOrthoCameraState roofCam = camPrev;
        roofCam.maxDrawZ = 20;
        roofCam.noDrawRoof = true;
        EXPECT_TRUE(
            (DioramaMotion_DetectHistoryReset(camPrev, roofCam, true, false) &
             DioramaHistoryReset_RoofCutawayChanged) != 0u);
    }

    // 6. MotionVectorPass stateful lifecycle in headless mode.
    {
        MotionVectorPass pass;
        SDL_GPUDevice *fakeDevice = reinterpret_cast<SDL_GPUDevice *>(uintptr_t(0x1));
        SDL_GPUCommandBuffer *fakeCmd = reinterpret_cast<SDL_GPUCommandBuffer *>(uintptr_t(0x2));
        SDL_GPUSampler *fakeSampler = reinterpret_cast<SDL_GPUSampler *>(uintptr_t(0x3));

        DioramaGBuffer gb;
        EXPECT_TRUE(gb.EnsureAllocated(fakeDevice, 1280u, 720u, kDioramaRendererTierB_Diorama));
        EXPECT_TRUE(pass.Init(fakeDevice));
        EXPECT_TRUE(pass.IsReady());

        // Frame 1 -> FirstFrame reset.
        const uint32_t f1 = pass.BeginFrame(camPrev, 1280u, 720u);
        EXPECT_TRUE((f1 & DioramaHistoryReset_FirstFrame) != 0u);
        EXPECT_TRUE(pass.WasHistoryResetThisFrame());
        EXPECT_TRUE(pass.Execute(fakeCmd, gb, fakeSampler));

        // Frame 2 -> continuous pan, no reset.
        DioramaOrthoCameraState cam2 = camPrev;
        cam2.worldOriginPxX += 16.0f;
        const uint32_t f2 = pass.BeginFrame(cam2, 1280u, 720u);
        EXPECT_TRUE(f2 == DioramaHistoryReset_None);
        EXPECT_TRUE(!pass.WasHistoryResetThisFrame());

        DioramaMobileMotionInput mob;
        mob.minU = 0.45f;
        mob.minV = 0.45f;
        mob.maxU = 0.55f;
        mob.maxV = 0.55f;
        mob.currFloatOffsetPxX = 4.0f;
        EXPECT_TRUE(pass.AddMobileMotion(mob));
        EXPECT_TRUE(pass.GetMobileMotionCount() == 1u);
        EXPECT_TRUE(pass.Execute(fakeCmd, gb, fakeSampler));

        // Explicit reset triggers on Frame 3.
        pass.RequestHistoryReset();
        const uint32_t f3 = pass.BeginFrame(cam2, 1280u, 720u);
        EXPECT_TRUE((f3 & DioramaHistoryReset_Explicit) != 0u);

        pass.Shutdown(fakeDevice);
        gb.Release(fakeDevice);
    }
}

void TestModernConfigTierBExtensions()
{
    // 1. Defaults preserve Classic RendererTier=0 and MMpx UpscalerMode=1.
    xuoassist::ModernConfig defaults;
    EXPECT_TRUE(defaults.RendererTier == 0);
    EXPECT_TRUE(defaults.UpscalerMode == 1);

    // 2. Legacy 12-field INI without RendererTier/UpscalerMode parses cleanly with defaults.
    const char *legacyIni =
        "[Modern]\n"
        "ModernHudEnabled=false\n"
        "VisualPreset=1\n"
        "DoFEnabled=true\n"
        "DoFIntensity=40\n"
        "UpscaleFilter=2\n"
        "RetinaHiDpi=false\n"
        "SmoothCamera=true\n"
        "ModernFct=false\n"
        "MicroShake=false\n"
        "SpatialAudio=false\n"
        "WasdEnabled=false\n"
        "ContextualInteractEnabled=false\n";
    xuoassist::ModernConfig legacyCfg;
    EXPECT_TRUE(xuoassist::ModernConfig_ParseIni(legacyIni, legacyCfg));
    EXPECT_TRUE(legacyCfg.VisualPreset == 1);
    EXPECT_TRUE(legacyCfg.DoFIntensity == 40);
    EXPECT_TRUE(legacyCfg.RendererTier == 0);
    EXPECT_TRUE(legacyCfg.UpscalerMode == 1);

    // 3. Explicit numeric & named Tier B + UpscalerMode parsing and clamping.
    const char *tierBIni =
        "[Modern]\n"
        "RendererTier = TierB_Diorama\n"
        "UpscalerMode = FSR\n";
    xuoassist::ModernConfig tierBCfg;
    EXPECT_TRUE(xuoassist::ModernConfig_ParseIni(tierBIni, tierBCfg));
    EXPECT_TRUE(tierBCfg.RendererTier == 2);
    EXPECT_TRUE(tierBCfg.UpscalerMode == 3);

    const char *clampIni =
        "RendererTier = 99\n"
        "UpscalerMode = -5\n";
    xuoassist::ModernConfig clamped;
    EXPECT_TRUE(xuoassist::ModernConfig_ParseIni(clampIni, clamped));
    EXPECT_TRUE(clamped.RendererTier == 2);
    EXPECT_TRUE(clamped.UpscalerMode == 0);

    // 4. Serialize + re-parse roundtrip preserves RendererTier & UpscalerMode.
    const std::string serialized = xuoassist::ModernConfig_SerializeIni(tierBCfg);
    EXPECT_TRUE(serialized.find("RendererTier=2") != std::string::npos);
    EXPECT_TRUE(serialized.find("UpscalerMode=3") != std::string::npos);
    xuoassist::ModernConfig reparsed;
    EXPECT_TRUE(xuoassist::ModernConfig_ParseIni(serialized, reparsed));
    EXPECT_TRUE(reparsed.RendererTier == 2);
    EXPECT_TRUE(reparsed.UpscalerMode == 3);
}

} // namespace

int main()
{
    TestGBufferLayoutAndBudget();
    TestGBufferLazyAllocationAndRelease();
    TestOrthographicMotionVectors();
    TestModernConfigTierBExtensions();
    if (g_Failures != 0)
    {
        std::fprintf(stderr, "diorama_gbuffer_test: %d failure(s)\n", g_Failures);
        return 1;
    }
    std::printf("diorama_gbuffer_test: all tests passed\n");
    return 0;
}
