// SPDX-License-Identifier: AGPL-3.0-or-later

#include "IUpscaler.h"

#include <cmath>

namespace {

static constexpr size_t kBackendSlotCount = static_cast<size_t>(UpscalerBackendKind::Count);
static UpscalerFactoryFn s_Factories[kBackendSlotCount] = {};

static inline float ClampF(float v, float lo, float hi)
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

static inline size_t KindToSlot(UpscalerBackendKind kind)
{
    const size_t idx = static_cast<size_t>(kind);
    return (idx < kBackendSlotCount) ? idx : kBackendSlotCount;
}

} // namespace

bool RegisterUpscalerFactory(UpscalerBackendKind kind, UpscalerFactoryFn factoryFn)
{
    const size_t slot = KindToSlot(kind);
    if (slot >= kBackendSlotCount || factoryFn == nullptr)
    {
        return false;
    }
    s_Factories[slot] = factoryFn;
    return true;
}

void UnregisterUpscalerFactory(UpscalerBackendKind kind)
{
    const size_t slot = KindToSlot(kind);
    if (slot < kBackendSlotCount)
    {
        s_Factories[slot] = nullptr;
    }
}

bool HasUpscalerFactory(UpscalerBackendKind kind)
{
    const size_t slot = KindToSlot(kind);
    return (slot < kBackendSlotCount) && (s_Factories[slot] != nullptr);
}

std::unique_ptr<IUpscaler> CreateUpscaler(UpscalerBackendKind kind)
{
    const size_t slot = KindToSlot(kind);
    if (slot >= kBackendSlotCount || s_Factories[slot] == nullptr)
    {
        return std::unique_ptr<IUpscaler>();
    }
    return s_Factories[slot]();
}

bool ProbeUpscalerAvailability(UpscalerBackendKind kind, const char **outReason)
{
    std::unique_ptr<IUpscaler> instance = CreateUpscaler(kind);
    if (!instance)
    {
        if (outReason != nullptr)
        {
            switch (kind)
            {
                case UpscalerBackendKind::MetalFX:
                    *outReason =
                        "MetalFX disabled under ADR-006 Option B (zero-patch SDL3); "
                        "falling back to pure-SDL_GPU FSR 1.0 EASU+RCAS";
                    break;
                case UpscalerBackendKind::DLSS:
                    *outReason =
                        "NVIDIA DLSS unavailable on macOS/Metal; "
                        "falling back to pure-SDL_GPU FSR 1.0 EASU+RCAS";
                    break;
                case UpscalerBackendKind::FSR1:
                    *outReason = "Pure-SDL_GPU Compute FSR 1.0 factory not registered";
                    break;
                case UpscalerBackendKind::MMpx:
                    *outReason = "Built-in MMpx crisp pixel-art upscaler";
                    break;
                case UpscalerBackendKind::Native1x:
                default:
                    *outReason = "Native 1x output";
                    break;
            }
        }
        return (kind == UpscalerBackendKind::Native1x || kind == UpscalerBackendKind::MMpx);
    }

    const bool available = instance->IsAvailable();
    if (outReason != nullptr)
    {
        const char *reason = instance->GetAvailabilityReason();
        *outReason = (reason != nullptr && reason[0] != '\0') ? reason : instance->GetName();
    }
    return available;
}

const char *UpscalerBackendKind_Name(UpscalerBackendKind kind)
{
    switch (kind)
    {
        case UpscalerBackendKind::Native1x:
            return "Native 1x";
        case UpscalerBackendKind::MMpx:
            return "MMpx";
        case UpscalerBackendKind::FSR1:
            return "FSR 1.0 (Compute)";
        case UpscalerBackendKind::MetalFX:
            return "MetalFX";
        case UpscalerBackendKind::DLSS:
            return "DLSS";
        default:
            return "Unknown";
    }
}

UpscalerBackendKind Upscaler_ConfigModeToBackend(int requestedUpscalerMode)
{
    switch (requestedUpscalerMode)
    {
        case kUpscalerConfigMode_Off:
            return UpscalerBackendKind::Native1x;
        case kUpscalerConfigMode_MMpx:
            return UpscalerBackendKind::MMpx;
        case kUpscalerConfigMode_MetalFX:
            return UpscalerBackendKind::MetalFX;
        case kUpscalerConfigMode_FSR:
            return UpscalerBackendKind::FSR1;
        case kUpscalerConfigMode_DLSS:
            return UpscalerBackendKind::DLSS;
        default:
            return UpscalerBackendKind::MMpx;
    }
}

UpscalerResolutionResult ResolveEffectiveUpscaler(
    int rendererTier, int requestedUpscalerMode, bool isGpuBackend)
{
    UpscalerResolutionResult res;
    res.requestedBackend = Upscaler_ConfigModeToBackend(requestedUpscalerMode);

    if (!isGpuBackend)
    {
        res.effectiveBackend = (res.requestedBackend == UpscalerBackendKind::Native1x)
                                   ? UpscalerBackendKind::Native1x
                                   : UpscalerBackendKind::MMpx;
        res.fellBack = (res.effectiveBackend != res.requestedBackend);
        res.usesTierBComputeUpscaler = false;
        res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
        res.statusReason =
            "GL3 backend uses crisp pixel-art UpscaleFilter (Tier B compute upscaling requires Metal/SDL_GPU)";
        return res;
    }

    // Classic (0) and Tier A HD-2D (1) auto-select 1x crisp pixel-art upscaling
    // (MMpx / PixelUpscaler) with strictly 0 B Tier B upscaler VRAM overhead.
    if (rendererTier != kUpscalerRendererTier_TierB)
    {
        res.effectiveBackend = UpscalerBackendKind::MMpx;
        res.fellBack = (res.requestedBackend != UpscalerBackendKind::MMpx &&
                        res.requestedBackend != UpscalerBackendKind::Native1x);
        res.usesTierBComputeUpscaler = false;
        res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
        res.statusReason =
            (rendererTier == kUpscalerRendererTier_Classic)
                ? "Classic tier auto-selects 1x crisp pixel-art upscaling (MMpx / UpscaleFilter)"
                : "Tier A HD-2D auto-selects 1x crisp pixel-art upscaling (respects UpscaleFilter)";
        return res;
    }

    // Tier B (3D PBR Diorama, RendererTier == 2):
    if (res.requestedBackend == UpscalerBackendKind::Native1x)
    {
        res.effectiveBackend = UpscalerBackendKind::Native1x;
        res.fellBack = false;
        res.usesTierBComputeUpscaler = false;
        res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
        res.statusReason = "Native 1x Tier B output (upscaler disabled)";
        return res;
    }

    if (res.requestedBackend == UpscalerBackendKind::MMpx)
    {
        res.effectiveBackend = UpscalerBackendKind::MMpx;
        res.fellBack = false;
        res.usesTierBComputeUpscaler = false;
        res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
        res.statusReason = "MMpx crisp pixel-art upscaler";
        return res;
    }

    if (res.requestedBackend == UpscalerBackendKind::MetalFX)
    {
        const char *probeReason = nullptr;
        if (HasUpscalerFactory(UpscalerBackendKind::MetalFX) &&
            ProbeUpscalerAvailability(UpscalerBackendKind::MetalFX, &probeReason))
        {
            res.effectiveBackend = UpscalerBackendKind::MetalFX;
            res.fellBack = false;
            res.usesTierBComputeUpscaler = true;
            res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
            res.statusReason = (probeReason != nullptr) ? probeReason : "Apple MetalFX active";
            return res;
        }

        res.effectiveBackend = UpscalerBackendKind::FSR1;
        res.fellBack = true;
        res.usesTierBComputeUpscaler = true;
        res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
        res.statusReason =
            (probeReason != nullptr)
                ? probeReason
                : "MetalFX disabled under ADR-006 Option B (zero-patch SDL3); "
                  "using pure-SDL_GPU FSR 1.0 EASU+RCAS";
        return res;
    }

    if (res.requestedBackend == UpscalerBackendKind::DLSS)
    {
        const char *probeReason = nullptr;
        if (HasUpscalerFactory(UpscalerBackendKind::DLSS) &&
            ProbeUpscalerAvailability(UpscalerBackendKind::DLSS, &probeReason))
        {
            res.effectiveBackend = UpscalerBackendKind::DLSS;
            res.fellBack = false;
            res.usesTierBComputeUpscaler = true;
            res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
            res.statusReason = (probeReason != nullptr) ? probeReason : "NVIDIA DLSS active";
            return res;
        }

        res.effectiveBackend = UpscalerBackendKind::FSR1;
        res.fellBack = true;
        res.usesTierBComputeUpscaler = true;
        res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
        res.statusReason =
            (probeReason != nullptr)
                ? probeReason
                : "NVIDIA DLSS unavailable on macOS/Metal; "
                  "falling back to pure-SDL_GPU FSR 1.0 EASU+RCAS";
        return res;
    }

    // Requested UpscalerBackendKind::FSR1 (pure-SDL_GPU compute EASU + conservative RCAS).
    res.effectiveBackend = UpscalerBackendKind::FSR1;
    res.fellBack = false;
    res.usesTierBComputeUpscaler = true;
    res.effectiveName = UpscalerBackendKind_Name(res.effectiveBackend);
    res.statusReason =
        "Pure-SDL_GPU Compute FSR 1.0 (Pre-EASU Spatial AA + EASU + Conservative RCAS)";
    return res;
}

Fsr1EasuConstants Fsr1_ComputeEasuConstants(
    uint32_t inputWidth, uint32_t inputHeight, uint32_t outputWidth, uint32_t outputHeight)
{
    Fsr1EasuConstants c = {};
    const float inW = float((inputWidth > 0u) ? inputWidth : 1u);
    const float inH = float((inputHeight > 0u) ? inputHeight : 1u);
    const float outW = float((outputWidth > 0u) ? outputWidth : 1u);
    const float outH = float((outputHeight > 0u) ? outputHeight : 1u);

    const float scaleX = inW / outW;
    const float scaleY = inH / outH;
    const float invInW = 1.0f / inW;
    const float invInH = 1.0f / inH;

    // Exact AMD FidelityFX FSR 1.0 EASU coordinate transform constants.
    c.con0[0] = scaleX;
    c.con0[1] = scaleY;
    c.con0[2] = 0.5f * scaleX - 0.5f;
    c.con0[3] = 0.5f * scaleY - 0.5f;

    c.con1[0] = invInW;
    c.con1[1] = invInH;
    c.con1[2] = invInW;
    c.con1[3] = -invInH;

    c.con2[0] = -invInW;
    c.con2[1] = 2.0f * invInH;
    c.con2[2] = invInW;
    c.con2[3] = 2.0f * invInH;

    c.con3[0] = 0.0f;
    c.con3[1] = 4.0f * invInH;
    c.con3[2] = outW;
    c.con3[3] = outH;
    return c;
}

Fsr1RcasConstants Fsr1_ComputeRcasConstants(float requestedSharpness, bool enablePreEasuAA)
{
    Fsr1RcasConstants c;
    c.requestedSharpness = requestedSharpness;
    // Mandatory ADR-006 §3 #1 conservative sharpness clamp [0.0 .. 0.50] to prevent
    // 45-degree isometric diagonal ringing artifacts under pure-SDL_GPU FSR 1.0.
    const float sanitized = (std::isnan(requestedSharpness) || std::isinf(requestedSharpness))
                                ? kFsr1DefaultRcasSharpness
                                : requestedSharpness;
    c.clampedSharpness = ClampF(sanitized, 0.0f, kFsr1MaxConservativeRcasSharpness);
    c.rcasLobeScale = c.clampedSharpness * kFsr1RcasMaxLobeLimit;
    c.attenuationStops = 2.0f * (1.0f - c.clampedSharpness);
    c.preEasuAaEnabled = enablePreEasuAA;
    return c;
}

void Fsr1_EvaluateRcasSample(
    const float e[3],
    const float b[3],
    const float d[3],
    const float f[3],
    const float h[3],
    float requestedSharpness,
    bool isHdrLinear,
    bool enableNoiseGuard,
    float outRgb[3])
{
    if (e == nullptr || b == nullptr || d == nullptr || f == nullptr || h == nullptr ||
        outRgb == nullptr)
    {
        return;
    }

    auto sanitize = [](float v, float hi) -> float {
        const float clean = (std::isnan(v) || std::isinf(v)) ? 0.0f : v;
        return ClampF(clean, 0.0f, hi);
    };
    auto toPerceptual = [&](const float inC[3], float outP[3]) {
        const float hi = isHdrLinear ? 65504.0f : 1.0f;
        const float r = sanitize(inC[0], hi);
        const float g = sanitize(inC[1], hi);
        const float bl = sanitize(inC[2], hi);
        if (!isHdrLinear)
        {
            outP[0] = r;
            outP[1] = g;
            outP[2] = bl;
            return;
        }
        const float m = (r > g) ? ((r > bl) ? r : bl) : ((g > bl) ? g : bl);
        const float inv = 1.0f / (1.0f + m);
        outP[0] = r * inv;
        outP[1] = g * inv;
        outP[2] = bl * inv;
    };
    auto fromPerceptual = [&](const float inP[3], float outC[3]) {
        const float peak = isHdrLinear ? 0.999f : 1.0f;
        const float r = ClampF(inP[0], 0.0f, peak);
        const float g = ClampF(inP[1], 0.0f, peak);
        const float bl = ClampF(inP[2], 0.0f, peak);
        if (!isHdrLinear)
        {
            outC[0] = r;
            outC[1] = g;
            outC[2] = bl;
            return;
        }
        const float m = (r > g) ? ((r > bl) ? r : bl) : ((g > bl) ? g : bl);
        const float denom = ((1.0f - m) > 1e-4f) ? (1.0f - m) : 1e-4f;
        outC[0] = sanitize(r / denom, 65504.0f);
        outC[1] = sanitize(g / denom, 65504.0f);
        outC[2] = sanitize(bl / denom, 65504.0f);
    };

    float pE[3], pB[3], pD[3], pF[3], pH[3];
    toPerceptual(e, pE);
    toPerceptual(b, pB);
    toPerceptual(d, pD);
    toPerceptual(f, pF);
    toPerceptual(h, pH);

    const Fsr1RcasConstants rcasC = Fsr1_ComputeRcasConstants(requestedSharpness, true);
    const float clampedSharp = rcasC.clampedSharpness;
    if (clampedSharp <= 1e-4f)
    {
        fromPerceptual(pE, outRgb);
        return;
    }

    auto luma = [](const float p[3]) -> float { return p[2] * 0.5f + (p[0] * 0.5f + p[1]); };
    const float bL = luma(pB);
    const float dL = luma(pD);
    const float eL = luma(pE);
    const float fL = luma(pF);
    const float hL = luma(pH);

    float noiseDamp = 1.0f;
    if (enableNoiseGuard)
    {
        float nz = 0.25f * (bL + dL + fL + hL) - eL;
        float maxL5 = bL;
        if (dL > maxL5) maxL5 = dL;
        if (eL > maxL5) maxL5 = eL;
        if (fL > maxL5) maxL5 = fL;
        if (hL > maxL5) maxL5 = hL;
        float minL5 = bL;
        if (dL < minL5) minL5 = dL;
        if (eL < minL5) minL5 = eL;
        if (fL < minL5) minL5 = fL;
        if (hL < minL5) minL5 = hL;
        const float span = ((maxL5 - minL5) > 1e-4f) ? (maxL5 - minL5) : 1e-4f;
        nz = ClampF(std::fabs(nz) / span, 0.0f, 1.0f);
        noiseDamp = -0.5f * nz + 1.0f;
    }

    const float peak = isHdrLinear ? 0.999f : 1.0f;
    float lobeRGB[3] = { 0.0f, 0.0f, 0.0f };
    for (int ch = 0; ch < 3; ++ch)
    {
        float mn4 = pB[ch];
        if (pD[ch] < mn4) mn4 = pD[ch];
        if (pF[ch] < mn4) mn4 = pF[ch];
        if (pH[ch] < mn4) mn4 = pH[ch];

        float mx4 = pB[ch];
        if (pD[ch] > mx4) mx4 = pD[ch];
        if (pF[ch] > mx4) mx4 = pF[ch];
        if (pH[ch] > mx4) mx4 = pH[ch];

        const float mn5 = (mn4 < pE[ch]) ? mn4 : pE[ch];
        const float mx5 = (mx4 > pE[ch]) ? mx4 : pE[ch];

        const float minDenom = (4.0f * mx4 > 1e-4f) ? (4.0f * mx4) : 1e-4f;
        const float maxDenom = (4.0f * mn4 - 4.0f * peak < -1e-4f) ? (4.0f * mn4 - 4.0f * peak) : -1e-4f;
        const float hitMin = mn5 / minDenom;
        const float hitMax = (peak - mx5) / maxDenom;
        lobeRGB[ch] = (-hitMin > hitMax) ? -hitMin : hitMax;
    }

    float maxLobe = lobeRGB[0];
    if (lobeRGB[1] > maxLobe) maxLobe = lobeRGB[1];
    if (lobeRGB[2] > maxLobe) maxLobe = lobeRGB[2];
    const float negLobe = (maxLobe < 0.0f) ? maxLobe : 0.0f;
    const float clampedLobe = (negLobe > -kFsr1RcasMaxLobeLimit) ? negLobe : -kFsr1RcasMaxLobeLimit;
    const float effSharp = isHdrLinear ? clampedSharp : ClampF(clampedSharp * 1.85f, 0.0f, 0.92f);
    const float lobe = clampedLobe * effSharp * noiseDamp;

    const float denom = (4.0f * lobe + 1.0f > 1e-4f) ? (4.0f * lobe + 1.0f) : 1e-4f;
    const float rcpL = 1.0f / denom;
    float pSafe[3];
    for (int ch = 0; ch < 3; ++ch)
    {
        const float pSharp = (pE[ch] + lobe * (pB[ch] + pD[ch] + pF[ch] + pH[ch])) * rcpL;
        pSafe[ch] = ClampF(pSharp, 0.0f, peak);
    }
    fromPerceptual(pSafe, outRgb);
}

TierBSpriteCompositeContract Upscaler_VerifyPostUpscaleSpriteContract(
    const UpscalerDispatchDesc &desc)
{
    TierBSpriteCompositeContract c;
    c.jitterX = desc.jitterX;
    c.jitterY = desc.jitterY;
    c.dioramaWidth = desc.inputWidth;
    c.dioramaHeight = desc.inputHeight;
    c.outputWidth = desc.outputWidth;
    c.outputHeight = desc.outputHeight;

    c.cameraUnjittered = (std::fabs(desc.jitterX) < 1e-6f) && (std::fabs(desc.jitterY) < 1e-6f);
    c.upscalerRunsBeforeSprites = desc.unJitteredPostUpscaleSprites;
    c.spritesAtOutputRes = desc.unJitteredPostUpscaleSprites && (desc.outputWidth > 0u) &&
                           (desc.outputHeight > 0u) && (desc.outputWidth >= desc.inputWidth) &&
                           (desc.outputHeight >= desc.inputHeight);
    c.valid = c.cameraUnjittered && c.upscalerRunsBeforeSprites && c.spritesAtOutputRes;
    return c;
}

uint64_t UpscalerFSR_ComputeVramBytes(
    uint32_t inputWidth,
    uint32_t inputHeight,
    uint32_t outputWidth,
    uint32_t outputHeight,
    uint32_t bytesPerPixel,
    bool allocateOutputTexture,
    bool active)
{
    if (!active || inputWidth == 0u || inputHeight == 0u || outputWidth == 0u ||
        outputHeight == 0u || bytesPerPixel == 0u)
    {
        return 0ull;
    }
    const uint64_t bpp = uint64_t(bytesPerPixel);
    const uint64_t preAaBytes = uint64_t(inputWidth) * uint64_t(inputHeight) * bpp;
    const uint64_t easuBytes = uint64_t(outputWidth) * uint64_t(outputHeight) * bpp;
    const uint64_t rcasOutBytes =
        allocateOutputTexture ? (uint64_t(outputWidth) * uint64_t(outputHeight) * bpp) : 0ull;
    return preAaBytes + easuBytes + rcasOutBytes;
}

TierBVramBreakdown Upscaler_ComputeTierBVramBreakdown(
    uint64_t hdArt3ArrayBytes,
    uint64_t chunkCacheBytes,
    uint64_t gbufferBytes,
    uint64_t shadowAndFroxelBytes,
    uint64_t particleAndBloomBytes,
    uint64_t upscalerAndSwapchainBytes)
{
    TierBVramBreakdown b;
    b.hdArt3ArrayBytes = hdArt3ArrayBytes;
    b.chunkCacheBytes = chunkCacheBytes;
    b.gbufferBytes = gbufferBytes;
    b.shadowAndFroxelBytes = shadowAndFroxelBytes;
    b.particleAndBloomBytes = particleAndBloomBytes;
    b.upscalerAndSwapchainBytes = upscalerAndSwapchainBytes;
    b.totalBytes = hdArt3ArrayBytes + chunkCacheBytes + gbufferBytes + shadowAndFroxelBytes +
                   particleAndBloomBytes + upscalerAndSwapchainBytes;
    b.within2GbBudget = (b.totalBytes <= kTierBHardVramBudgetBytes);
    return b;
}
