// SPDX-License-Identifier: AGPL-3.0-or-later

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "Assistant/core/modernconfig.h"
#include "Renderer/GPU/IUpscaler.h"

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

class StubAvailableUpscaler final : public IUpscaler
{
public:
    explicit StubAvailableUpscaler(UpscalerBackendKind kind, const char *name)
        : m_executed(0u), m_kind(kind), m_name(name)
    {
    }

    UpscalerBackendKind GetKind() const override { return m_kind; }
    const char *GetName() const override { return m_name; }
    bool IsAvailable() const override { return true; }
    const char *GetAvailabilityReason() const override { return "Test stub available"; }
    bool Init(SDL_GPUDevice *) override { return true; }
    bool Execute(SDL_GPUDevice *, SDL_GPUCommandBuffer *, const UpscalerDispatchDesc &) override
    {
        ++m_executed;
        return true;
    }
    void ReleaseResources(SDL_GPUDevice *) override {}
    void Shutdown(SDL_GPUDevice *) override {}

    uint32_t m_executed;

private:
    UpscalerBackendKind m_kind;
    const char *m_name;
};

class StubUnavailableDlss final : public IUpscaler
{
public:
    UpscalerBackendKind GetKind() const override { return UpscalerBackendKind::DLSS; }
    const char *GetName() const override { return "NVIDIA DLSS"; }
    bool IsAvailable() const override { return false; }
    const char *GetAvailabilityReason() const override
    {
        return "NVIDIA DLSS unavailable on macOS/Metal; falling back to pure-SDL_GPU FSR 1.0";
    }
    bool Init(SDL_GPUDevice *) override { return false; }
    bool Execute(SDL_GPUDevice *, SDL_GPUCommandBuffer *, const UpscalerDispatchDesc &) override
    {
        return false;
    }
    void ReleaseResources(SDL_GPUDevice *) override {}
    void Shutdown(SDL_GPUDevice *) override {}
};

std::unique_ptr<IUpscaler> MakeCustomMetalFXStub()
{
    return std::unique_ptr<IUpscaler>(
        new StubAvailableUpscaler(UpscalerBackendKind::MetalFX, "MockMetalFX"));
}

std::unique_ptr<IUpscaler> MakeUnavailableDlssStub()
{
    return std::unique_ptr<IUpscaler>(new StubUnavailableDlss());
}

void TestFactoryRegistrationAndDispatchSeam()
{
    UnregisterUpscalerFactory(UpscalerBackendKind::MetalFX);
    EXPECT_TRUE(!HasUpscalerFactory(UpscalerBackendKind::MetalFX));
    EXPECT_TRUE(!CreateUpscaler(UpscalerBackendKind::MetalFX));

    // Reject null factory cleanly
    EXPECT_TRUE(!RegisterUpscalerFactory(UpscalerBackendKind::MetalFX, nullptr));

    // Register custom MetalFX plugin via RegisterUpscalerFactory seam
    EXPECT_TRUE(RegisterUpscalerFactory(UpscalerBackendKind::MetalFX, &MakeCustomMetalFXStub));
    EXPECT_TRUE(HasUpscalerFactory(UpscalerBackendKind::MetalFX));

    std::unique_ptr<IUpscaler> up = CreateUpscaler(UpscalerBackendKind::MetalFX);
    EXPECT_TRUE(up != nullptr);
    EXPECT_TRUE(up->GetKind() == UpscalerBackendKind::MetalFX);
    EXPECT_TRUE(up->IsAvailable());
    EXPECT_TRUE(std::strcmp(up->GetName(), "MockMetalFX") == 0);

    UpscalerDispatchDesc desc;
    desc.inputWidth = 2560u;
    desc.inputHeight = 1440u;
    desc.outputWidth = 3840u;
    desc.outputHeight = 2160u;
    EXPECT_TRUE(up->Execute(nullptr, nullptr, desc));

    // When registered & available, ResolveEffectiveUpscaler selects it cleanly.
    const UpscalerResolutionResult withPlugin = ResolveEffectiveUpscaler(
        static_cast<int>(xuoassist::ModernRendererTier::TierB_Diorama),
        static_cast<int>(xuoassist::ModernUpscalerMode::MetalFX),
        true);
    EXPECT_TRUE(withPlugin.effectiveBackend == UpscalerBackendKind::MetalFX);
    EXPECT_TRUE(!withPlugin.fellBack);
    EXPECT_TRUE(withPlugin.usesTierBComputeUpscaler);

    // Clean up custom registration so default ADR-006 Option B behavior holds for subsequent tests.
    UnregisterUpscalerFactory(UpscalerBackendKind::MetalFX);
    EXPECT_TRUE(!HasUpscalerFactory(UpscalerBackendKind::MetalFX));
}

void TestClassicAndTierAAutoSelectMmpx()
{
    const int tiers[2] = {
        static_cast<int>(xuoassist::ModernRendererTier::Classic),
        static_cast<int>(xuoassist::ModernRendererTier::TierA_HD2D),
    };
    const int modes[5] = {
        static_cast<int>(xuoassist::ModernUpscalerMode::Off),
        static_cast<int>(xuoassist::ModernUpscalerMode::MMpx),
        static_cast<int>(xuoassist::ModernUpscalerMode::MetalFX),
        static_cast<int>(xuoassist::ModernUpscalerMode::FSR),
        static_cast<int>(xuoassist::ModernUpscalerMode::DLSS),
    };

    for (int t = 0; t < 2; ++t)
    {
        for (int m = 0; m < 5; ++m)
        {
            const UpscalerResolutionResult res = ResolveEffectiveUpscaler(tiers[t], modes[m], true);
            EXPECT_TRUE(res.effectiveBackend == UpscalerBackendKind::MMpx);
            EXPECT_TRUE(!res.usesTierBComputeUpscaler);
            EXPECT_TRUE(res.statusReason != nullptr && res.statusReason[0] != '\0');
        }
    }

    // Non-GPU (GL3) backend must never engage Tier B compute upscaler.
    const UpscalerResolutionResult gl3TierB = ResolveEffectiveUpscaler(
        static_cast<int>(xuoassist::ModernRendererTier::TierB_Diorama),
        static_cast<int>(xuoassist::ModernUpscalerMode::FSR),
        false);
    EXPECT_TRUE(!gl3TierB.usesTierBComputeUpscaler);
    EXPECT_TRUE(gl3TierB.effectiveBackend == UpscalerBackendKind::MMpx);
    EXPECT_TRUE(gl3TierB.fellBack);
}

void TestTierBOptionBFallbacksAndFsrSelection()
{
    const int tierB = static_cast<int>(xuoassist::ModernRendererTier::TierB_Diorama);

    // MetalFX request under ADR-006 Option B -> pure-SDL_GPU FSR 1.0 fallback with explicit reason.
    UnregisterUpscalerFactory(UpscalerBackendKind::MetalFX);
    const UpscalerResolutionResult mfx = ResolveEffectiveUpscaler(
        tierB, static_cast<int>(xuoassist::ModernUpscalerMode::MetalFX), true);
    EXPECT_TRUE(mfx.requestedBackend == UpscalerBackendKind::MetalFX);
    EXPECT_TRUE(mfx.effectiveBackend == UpscalerBackendKind::FSR1);
    EXPECT_TRUE(mfx.fellBack);
    EXPECT_TRUE(mfx.usesTierBComputeUpscaler);
    EXPECT_TRUE(std::strstr(mfx.statusReason, "ADR-006") != nullptr);

    // DLSS request -> probes UpscalerDLSS (unavailable on macOS) and falls back to FSR 1.0.
    EXPECT_TRUE(RegisterUpscalerFactory(UpscalerBackendKind::DLSS, &MakeUnavailableDlssStub));
    const char *dlssReason = nullptr;
    EXPECT_TRUE(!ProbeUpscalerAvailability(UpscalerBackendKind::DLSS, &dlssReason));
    EXPECT_TRUE(dlssReason != nullptr && std::strstr(dlssReason, "DLSS") != nullptr);

    const UpscalerResolutionResult dlss = ResolveEffectiveUpscaler(
        tierB, static_cast<int>(xuoassist::ModernUpscalerMode::DLSS), true);
    EXPECT_TRUE(dlss.requestedBackend == UpscalerBackendKind::DLSS);
    EXPECT_TRUE(dlss.effectiveBackend == UpscalerBackendKind::FSR1);
    EXPECT_TRUE(dlss.fellBack);
    EXPECT_TRUE(dlss.usesTierBComputeUpscaler);
    EXPECT_TRUE(std::strstr(dlss.statusReason, "DLSS") != nullptr);

    // Direct FSR 1.0 request -> pure-SDL_GPU FSR 1.0 without fallback.
    const UpscalerResolutionResult fsr = ResolveEffectiveUpscaler(
        tierB, static_cast<int>(xuoassist::ModernUpscalerMode::FSR), true);
    EXPECT_TRUE(fsr.requestedBackend == UpscalerBackendKind::FSR1);
    EXPECT_TRUE(fsr.effectiveBackend == UpscalerBackendKind::FSR1);
    EXPECT_TRUE(!fsr.fellBack);
    EXPECT_TRUE(fsr.usesTierBComputeUpscaler);

    // Tier B + Off -> Native 1x (no compute upscale).
    const UpscalerResolutionResult off = ResolveEffectiveUpscaler(
        tierB, static_cast<int>(xuoassist::ModernUpscalerMode::Off), true);
    EXPECT_TRUE(off.effectiveBackend == UpscalerBackendKind::Native1x);
    EXPECT_TRUE(!off.fellBack);
    EXPECT_TRUE(!off.usesTierBComputeUpscaler);

    // Tier B + MMpx -> MMpx pixel-art path (no compute upscale).
    const UpscalerResolutionResult mmpx = ResolveEffectiveUpscaler(
        tierB, static_cast<int>(xuoassist::ModernUpscalerMode::MMpx), true);
    EXPECT_TRUE(mmpx.effectiveBackend == UpscalerBackendKind::MMpx);
    EXPECT_TRUE(!mmpx.fellBack);
    EXPECT_TRUE(!mmpx.usesTierBComputeUpscaler);
}

void TestFsr1EasuAndConservativeRcasClamping()
{
    // 1440p -> 4K EASU constants (1.5x upscale -> scale = 2/3)
    const Fsr1EasuConstants c = Fsr1_ComputeEasuConstants(2560u, 1440u, 3840u, 2160u);
    EXPECT_NEAR(c.con0[0], 2560.0f / 3840.0f, 1e-5f);
    EXPECT_NEAR(c.con0[1], 1440.0f / 2160.0f, 1e-5f);
    EXPECT_NEAR(c.con0[2], 0.5f * (2560.0f / 3840.0f) - 0.5f, 1e-5f);
    EXPECT_NEAR(c.con0[3], 0.5f * (1440.0f / 2160.0f) - 0.5f, 1e-5f);
    EXPECT_NEAR(c.con1[0], 1.0f / 2560.0f, 1e-7f);
    EXPECT_NEAR(c.con1[1], 1.0f / 1440.0f, 1e-7f);
    EXPECT_NEAR(c.con3[2], 3840.0f, 1e-3f);
    EXPECT_NEAR(c.con3[3], 2160.0f, 1e-3f);

    // Mandatory ADR-006 §3 #1 conservative RCAS clamping (<= 0.50 stops) & Pre-EASU AA flag
    const Fsr1RcasConstants defC = Fsr1_ComputeRcasConstants(kFsr1DefaultRcasSharpness, true);
    EXPECT_NEAR(defC.clampedSharpness, 0.25f, 1e-5f);
    EXPECT_TRUE(defC.preEasuAaEnabled);
    EXPECT_NEAR(defC.rcasLobeScale, 0.25f * kFsr1RcasMaxLobeLimit, 1e-6f);

    const Fsr1RcasConstants overC = Fsr1_ComputeRcasConstants(1.0f, true);
    EXPECT_NEAR(overC.clampedSharpness, kFsr1MaxConservativeRcasSharpness, 1e-5f);
    EXPECT_TRUE(overC.clampedSharpness <= 0.50001f);

    const Fsr1RcasConstants negC = Fsr1_ComputeRcasConstants(-0.5f, true);
    EXPECT_NEAR(negC.clampedSharpness, 0.0f, 1e-5f);

    const Fsr1RcasConstants nanC = Fsr1_ComputeRcasConstants(std::nanf(""), true);
    EXPECT_NEAR(nanC.clampedSharpness, kFsr1DefaultRcasSharpness, 1e-5f);

    // Major #1 regression guard: isolated HDR firefly (e=20.0, neighbors=0.2) must stay
    // strictly bounded (no 500x blow-up near from_perceptual's 1/(1-m) pole!).
    {
        const float e[3] = { 20.0f, 20.0f, 20.0f };
        const float n[3] = { 0.2f, 0.2f, 0.2f };
        float out[3] = {};
        Fsr1_EvaluateRcasSample(e, n, n, n, n, 0.50f, true, true, out);
        EXPECT_TRUE(!std::isnan(out[0]) && !std::isinf(out[0]));
        EXPECT_TRUE(out[0] >= 20.0f && out[0] <= 30.0f);
        EXPECT_NEAR(out[0], out[1], 1e-4f);
        EXPECT_NEAR(out[1], out[2], 1e-4f);

        // Even with noise guard disabled and max conservative sharpness (0.50), stays bounded.
        float outNoGuard[3] = {};
        Fsr1_EvaluateRcasSample(e, n, n, n, n, 1.0f, true, false, outNoGuard);
        EXPECT_TRUE(outNoGuard[0] >= 20.0f && outNoGuard[0] <= 45.0f);
    }

    // Major #1 regression guard: dark center pixel (e=0.0, bright neighbors=1.0) must clamp
    // hitMin to 0 and produce exact 0.0 with zero negative ringing!
    {
        const float e[3] = { 0.0f, 0.0f, 0.0f };
        const float n[3] = { 1.0f, 1.0f, 1.0f };
        float out[3] = {};
        Fsr1_EvaluateRcasSample(e, n, n, n, n, 0.50f, true, false, out);
        EXPECT_NEAR(out[0], 0.0f, 1e-6f);
        EXPECT_NEAR(out[1], 0.0f, 1e-6f);
        EXPECT_NEAR(out[2], 0.0f, 1e-6f);
    }

    // Normal midtone edge sharpens gently without overshoot or NaN, and SDR sharpness=0.50
    // produces strictly stronger crispness than sharpness=0.0 while keeping 0.0/1.0 zero-ringing.
    {
        const float e[3] = { 0.60f, 0.55f, 0.50f };
        const float n[3] = { 0.30f, 0.30f, 0.30f };
        float outOff[3] = {};
        float outDef[3] = {};
        float outMax[3] = {};
        Fsr1_EvaluateRcasSample(e, n, n, n, n, 0.0f, false, true, outOff);
        Fsr1_EvaluateRcasSample(e, n, n, n, n, 0.25f, false, true, outDef);
        Fsr1_EvaluateRcasSample(e, n, n, n, n, kFsr1MaxConservativeRcasSharpness, false, true, outMax);
        EXPECT_NEAR(outOff[0], e[0], 1e-5f);
        EXPECT_TRUE(outDef[0] > e[0] && outDef[0] <= 1.0f);
        EXPECT_TRUE(outMax[0] > outDef[0] && outMax[0] <= 1.0f);

        // SDR dark center (e=0, neighbors=1) and bright peak (e=1, neighbors=0) stay clamped cleanly.
        const float darkE[3] = { 0.0f, 0.0f, 0.0f };
        const float brightN[3] = { 1.0f, 1.0f, 1.0f };
        float darkOut[3] = {};
        float brightOut[3] = {};
        Fsr1_EvaluateRcasSample(darkE, brightN, brightN, brightN, brightN, 0.50f, false, false, darkOut);
        Fsr1_EvaluateRcasSample(brightN, darkE, darkE, darkE, darkE, 0.50f, false, false, brightOut);
        EXPECT_NEAR(darkOut[0], 0.0f, 1e-6f);
        EXPECT_NEAR(brightOut[0], 1.0f, 1e-6f);
    }
}

void TestTierBLiveModeSwitchingAndNative1xContract()
{
    const int tierB = static_cast<int>(xuoassist::ModernRendererTier::TierB_Diorama);

    // Register builtin factories so live switching exercises the exact production registry.
    UpscalerFSR_RegisterFactory();
    UpscalerDLSS_RegisterFactory();
    UnregisterUpscalerFactory(UpscalerBackendKind::MetalFX);

    const int switchOrder[6] = {
        static_cast<int>(xuoassist::ModernUpscalerMode::FSR),
        static_cast<int>(xuoassist::ModernUpscalerMode::Off),
        static_cast<int>(xuoassist::ModernUpscalerMode::MMpx),
        static_cast<int>(xuoassist::ModernUpscalerMode::MetalFX),
        static_cast<int>(xuoassist::ModernUpscalerMode::DLSS),
        static_cast<int>(xuoassist::ModernUpscalerMode::FSR),
    };
    const UpscalerBackendKind expectedBackends[6] = {
        UpscalerBackendKind::FSR1,
        UpscalerBackendKind::Native1x,
        UpscalerBackendKind::MMpx,
        UpscalerBackendKind::FSR1,
        UpscalerBackendKind::FSR1,
        UpscalerBackendKind::FSR1,
    };
    const bool expectedCompute[6] = { true, false, false, true, true, true };
    const bool expectedFallback[6] = { false, false, false, true, true, false };

    for (int i = 0; i < 6; ++i)
    {
        const UpscalerResolutionResult res = ResolveEffectiveUpscaler(tierB, switchOrder[i], true);
        EXPECT_TRUE(res.effectiveBackend == expectedBackends[i]);
        EXPECT_TRUE(res.usesTierBComputeUpscaler == expectedCompute[i]);
        EXPECT_TRUE(res.fellBack == expectedFallback[i]);
        EXPECT_TRUE(res.effectiveName != nullptr && res.effectiveName[0] != '\0');
        EXPECT_TRUE(res.statusReason != nullptr && res.statusReason[0] != '\0');
    }

    // Verify FSR1 factory executes cleanly for both 2x Retina upscale (Pre-AA + EASU + RCAS)
    // and 1:1 native display (Native AA + RCAS fast path) and releases resources cleanly.
    std::unique_ptr<IUpscaler> fsr = CreateUpscaler(UpscalerBackendKind::FSR1);
    EXPECT_TRUE(fsr != nullptr);
    EXPECT_TRUE(fsr->IsAvailable());

    int dummyDevice = 0;
    int dummyCmd = 0;
    int dummyTex = 0;
    SDL_GPUDevice *devPtr = reinterpret_cast<SDL_GPUDevice *>(&dummyDevice);
    SDL_GPUCommandBuffer *cmdPtr = reinterpret_cast<SDL_GPUCommandBuffer *>(&dummyCmd);
    SDL_GPUTexture *texPtr = reinterpret_cast<SDL_GPUTexture *>(&dummyTex);

    EXPECT_TRUE(fsr->Init(devPtr));

    UpscalerDispatchDesc desc2x;
    desc2x.inputColor = texPtr;
    desc2x.inputWidth = 962u;
    desc2x.inputHeight = 689u;
    desc2x.outputWidth = 1924u;
    desc2x.outputHeight = 1378u;
    desc2x.sharpness = kFsr1MaxConservativeRcasSharpness;
    desc2x.enablePreEasuAA = true;
    desc2x.enableRcas = true;
    desc2x.inputIsHdrLinear = false;
    EXPECT_TRUE(fsr->Execute(devPtr, cmdPtr, desc2x));

    UpscalerDispatchDesc desc1x = desc2x;
    desc1x.outputWidth = 962u;
    desc1x.outputHeight = 689u;
    EXPECT_TRUE(fsr->Execute(devPtr, cmdPtr, desc1x));

    fsr->ReleaseResources(devPtr);
    EXPECT_TRUE(fsr->GetAllocatedBytes() == 0ull);
    fsr->Shutdown(devPtr);
}

void TestUnjitteredPostUpscaleSpriteContract()
{
    UpscalerDispatchDesc good;
    good.inputWidth = 2560u;
    good.inputHeight = 1440u;
    good.outputWidth = 3840u;
    good.outputHeight = 2160u;
    good.jitterX = 0.0f;
    good.jitterY = 0.0f;
    good.unJitteredPostUpscaleSprites = true;

    const TierBSpriteCompositeContract ok = Upscaler_VerifyPostUpscaleSpriteContract(good);
    EXPECT_TRUE(ok.cameraUnjittered);
    EXPECT_TRUE(ok.spritesAtOutputRes);
    EXPECT_TRUE(ok.upscalerRunsBeforeSprites);
    EXPECT_TRUE(ok.valid);

    // Jittered camera violates RSK-12 SelectObject & crisp upright sprite contract.
    UpscalerDispatchDesc jittered = good;
    jittered.jitterX = 0.25f;
    const TierBSpriteCompositeContract badJitter = Upscaler_VerifyPostUpscaleSpriteContract(jittered);
    EXPECT_TRUE(!badJitter.cameraUnjittered);
    EXPECT_TRUE(!badJitter.valid);

    // Pre-upscale sprites violate post-upscale output-resolution clarity contract.
    UpscalerDispatchDesc preSprites = good;
    preSprites.unJitteredPostUpscaleSprites = false;
    const TierBSpriteCompositeContract badOrder = Upscaler_VerifyPostUpscaleSpriteContract(preSprites);
    EXPECT_TRUE(!badOrder.spritesAtOutputRes);
    EXPECT_TRUE(!badOrder.valid);
}

void TestTierBUnifiedMemoryVramBudgetAndModernConfigRoundTrip()
{
    // Inactive upscaler MUST allocate strictly 0 B (Classic 0 & Tier A 1).
    EXPECT_TRUE(UpscalerFSR_ComputeVramBytes(2560u, 1440u, 3840u, 2160u, 8u, true, false) == 0ull);

    // Active 1440p -> 4K HDR FSR 1.0 intermediate footprint:
    // preAA (2560*1440*8 = 29.49 MB) + easu (3840*2160*8 = 66.36 MB) + rcasOut (66.36 MB) = 162.20 MB
    const uint64_t fsr4kBytes =
        UpscalerFSR_ComputeVramBytes(2560u, 1440u, 3840u, 2160u, 8u, true, true);
    EXPECT_TRUE(fsr4kBytes == 162201600ull);

    // Full worst-case 4K Tier B breakdown (ADR-006 §3 #4 <= 2.0 GB):
    //   HD Art 3-array downsized buckets : 704 MiB (~738.2 MB)
    //   8x8 Chunk LRU cache              : 256 MiB (~268.4 MB)
    //   1440p 7-target G-Buffer          : 106.9 MB
    //   Shadows (33.6 MB) + Froxel (29.5 MB) : ~63.1 MB (<= 110 MB)
    //   100k Particles (~7.3 MB) + Bloom/DoF (~90 MB) : ~97.3 MB (<= 140 MB)
    //   FSR 1.0 4K HDR (162.2 MB) + Swapchain/ImGui (40 MB) : ~202.2 MB (<= 220 MB)
    const TierBVramBreakdown vram = Upscaler_ComputeTierBVramBreakdown(
        kTierBDownsizedHdArtBytes,
        256ull * 1024ull * 1024ull,
        2560ull * 1440ull * 29ull,
        63100000ull,
        97300000ull,
        fsr4kBytes + 40000000ull);
    EXPECT_TRUE(vram.within2GbBudget);
    EXPECT_TRUE(vram.totalBytes <= kTierBHardVramBudgetBytes);
    EXPECT_TRUE(vram.totalBytes > 1400000000ull && vram.totalBytes < 1600000000ull);

    // Verify modernconfig RendererTier & UpscalerMode round-trip persistence.
    xuoassist::ModernConfig cfg;
    xuoassist::ModernConfig_ResetDefaults(cfg);
    EXPECT_TRUE(cfg.RendererTier == 0);
    EXPECT_TRUE(cfg.UpscalerMode == 1);

    cfg.RendererTier = static_cast<int>(xuoassist::ModernRendererTier::TierB_Diorama);
    cfg.UpscalerMode = static_cast<int>(xuoassist::ModernUpscalerMode::FSR);
    const std::string ini = xuoassist::ModernConfig_SerializeIni(cfg);

    xuoassist::ModernConfig parsed;
    xuoassist::ModernConfig_ResetDefaults(parsed);
    EXPECT_TRUE(xuoassist::ModernConfig_ParseIni(ini, parsed));
    EXPECT_TRUE(parsed.RendererTier == 2);
    EXPECT_TRUE(parsed.UpscalerMode == 3);
}

} // namespace

int main()
{
    TestFactoryRegistrationAndDispatchSeam();
    TestClassicAndTierAAutoSelectMmpx();
    TestTierBOptionBFallbacksAndFsrSelection();
    TestFsr1EasuAndConservativeRcasClamping();
    TestTierBLiveModeSwitchingAndNative1xContract();
    TestUnjitteredPostUpscaleSpriteContract();
    TestTierBUnifiedMemoryVramBudgetAndModernConfigRoundTrip();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "upscaler_test FAILED (%d failures)\n", g_Failures);
        return 1;
    }
    std::printf("upscaler_test PASSED (all 7 suites)\n");
    return 0;
}
