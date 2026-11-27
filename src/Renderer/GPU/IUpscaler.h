// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <memory>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <SDL3/SDL_gpu.h>
#else
struct SDL_GPUDevice;
struct SDL_GPUCommandBuffer;
struct SDL_GPUTexture;
#endif

// ---------------------------------------------------------------------------
// MOD-043 / ADR-006 (Option B Ratified):
// Temporal-Ready Dual-Mode IUpscaler Contract & Factory Registry
//
// Ratified Policy:
//   - Zero patches to vendored SDL3 3.4.21 (SDL_gpu_metal.m / SDL_gpu.h untouched).
//   - RendererTier == 0 (Classic) or 1 (Tier A): auto-selects 1x crisp pixel-art
//     upscaling (MMpx / UpscaleFilter) with 0 B Tier B upscaler VRAM.
//   - RendererTier == 2 (Tier B Diorama):
//       * UpscalerMode == 0 (Off)     -> Native 1x (no Tier B compute upscale)
//       * UpscalerMode == 1 (MMpx)    -> MMpx crisp pixel-art upscaler
//       * UpscalerMode == 2 (MetalFX) -> Probes MetalFX factory; under ADR-006
//                                        Option B cleanly falls back to pure-SDL_GPU
//                                        compute FSR 1.0 EASU+RCAS with explicit reason.
//       * UpscalerMode == 3 (FSR)     -> Pure-SDL_GPU compute FSR 1.0 (Pre-EASU AA +
//                                        EASU + Conservative RCAS).
//       * UpscalerMode == 4 (DLSS)    -> Probes DLSS factory (unavailable on macOS/Metal),
//                                        cleanly falls back to FSR 1.0 EASU+RCAS.
//   - Camera remains un-jittered (jitter = (0, 0)); upright 2D/HD sprites composite
//     at output resolution post-upscale (ADR-006 §2.3 / RSK-12).
// ---------------------------------------------------------------------------

enum class UpscalerBackendKind : uint8_t
{
    Native1x = 0,
    MMpx = 1,
    FSR1 = 2,
    MetalFX = 3,
    DLSS = 4,
    Count = 5,
};

// Matches xuoassist::ModernUpscalerMode integer contract in modernconfig.h.
static constexpr int kUpscalerConfigMode_Off = 0;
static constexpr int kUpscalerConfigMode_MMpx = 1;
static constexpr int kUpscalerConfigMode_MetalFX = 2;
static constexpr int kUpscalerConfigMode_FSR = 3;
static constexpr int kUpscalerConfigMode_DLSS = 4;

// Matches DioramaGBuffer / xuoassist::ModernRendererTier values.
static constexpr int kUpscalerRendererTier_Classic = 0;
static constexpr int kUpscalerRendererTier_TierA = 1;
static constexpr int kUpscalerRendererTier_TierB = 2;

// Mandatory ADR-006 §3 #1 conservative RCAS sharpness guard preventing diagonal ringing.
static constexpr float kFsr1DefaultRcasSharpness = 0.25f;
static constexpr float kFsr1MaxConservativeRcasSharpness = 0.50f;
static constexpr float kFsr1RcasMaxLobeLimit = 0.1875f; // AMD FSR 1.0 RCAS limit (3/16)

// Hard unified-memory Tier B VRAM budget (ADR-006 §3 #4).
static constexpr uint64_t kTierBHardVramBudgetBytes = 2ull * 1000ull * 1000ull * 1000ull; // 2.0 GB
static constexpr uint64_t kTierBDownsizedHdArtBytes = 704ull * 1024ull * 1024ull;        // 704 MiB (~738 MB)

// Temporal-ready upscaler dispatch descriptor (carries depth, motion vectors,
// reactive mask, and jitter metadata so future MetalFX/FSR2/3 backends plug in
// behind RegisterUpscalerFactory without breaking callers).
struct UpscalerDispatchDesc
{
    SDL_GPUTexture *inputColor = nullptr;
    SDL_GPUTexture *outputColor = nullptr;   // Optional caller storage target; null -> internal managed target
    SDL_GPUTexture *depthTexture = nullptr;  // Temporal-ready seam (D32_FLOAT)
    SDL_GPUTexture *motionVectors = nullptr; // Temporal-ready seam (RG16F)
    SDL_GPUTexture *reactiveMask = nullptr;  // Temporal-ready seam (R8_UNORM)

    uint32_t inputWidth = 0u;
    uint32_t inputHeight = 0u;
    uint32_t outputWidth = 0u;
    uint32_t outputHeight = 0u;

    float sharpness = kFsr1DefaultRcasSharpness; // [0.0 .. 0.50] conservatively clamped
    bool resetHistory = false;
    float jitterX = 0.0f; // Must stay 0.0f for un-jittered orthographic camera (ADR-006 §2.3)
    float jitterY = 0.0f;

    bool enablePreEasuAA = true;               // Mandatory ADR-006 §3 #1 pre-EASU spatial AA
    bool enableRcas = true;                    // Conservative RCAS sharpening pass
    bool inputIsHdrLinear = true;              // Enables reversible Karis perceptual transform
    bool unJitteredPostUpscaleSprites = true;  // ADR-006 / RSK-12 upright sprite compositing contract
};

struct UpscalerResolutionResult
{
    UpscalerBackendKind requestedBackend = UpscalerBackendKind::MMpx;
    UpscalerBackendKind effectiveBackend = UpscalerBackendKind::MMpx;
    bool fellBack = false;
    bool usesTierBComputeUpscaler = false;
    const char *effectiveName = "MMpx";
    const char *statusReason = "";
};

struct Fsr1EasuConstants
{
    float con0[4]; // xy = input/output scale, zw = 0.5*(input/output) - 0.5
    float con1[4]; // xy = 1/inputSize, zw = (1, -1)/inputSize
    float con2[4]; // xy = (-1, 2)/inputSize, zw = (1, 2)/inputSize
    float con3[4]; // x = 0, y = 4/inputH, z = outputW, w = outputH
};

struct Fsr1RcasConstants
{
    float requestedSharpness = kFsr1DefaultRcasSharpness;
    float clampedSharpness = kFsr1DefaultRcasSharpness; // Clamped to [0.0, 0.50] per ADR-006 §3 #1
    float rcasLobeScale = 0.0f;                         // clampedSharpness * kFsr1RcasMaxLobeLimit
    float attenuationStops = 1.5f;                      // Equivalent AMD stops (2.0 = off, 0.0 = max)
    bool preEasuAaEnabled = true;
};

struct TierBSpriteCompositeContract
{
    bool cameraUnjittered = false;
    bool spritesAtOutputRes = false;
    bool upscalerRunsBeforeSprites = false;
    bool valid = false;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    uint32_t dioramaWidth = 0u;
    uint32_t dioramaHeight = 0u;
    uint32_t outputWidth = 0u;
    uint32_t outputHeight = 0u;
};

struct TierBVramBreakdown
{
    uint64_t hdArt3ArrayBytes = 0ull;
    uint64_t chunkCacheBytes = 0ull;
    uint64_t gbufferBytes = 0ull;
    uint64_t shadowAndFroxelBytes = 0ull;
    uint64_t particleAndBloomBytes = 0ull;
    uint64_t upscalerAndSwapchainBytes = 0ull;
    uint64_t totalBytes = 0ull;
    bool within2GbBudget = false;
};

class IUpscaler
{
public:
    virtual ~IUpscaler() = default;

    virtual UpscalerBackendKind GetKind() const = 0;
    virtual const char *GetName() const = 0;
    virtual bool IsAvailable() const = 0;
    virtual const char *GetAvailabilityReason() const = 0;

    virtual bool Init(SDL_GPUDevice *device) = 0;
    virtual bool Execute(
        SDL_GPUDevice *device,
        SDL_GPUCommandBuffer *cmdBuf,
        const UpscalerDispatchDesc &desc) = 0;

    virtual SDL_GPUTexture *GetOutputTexture() const { return nullptr; }
    virtual uint64_t GetAllocatedBytes() const { return 0ull; }
    virtual void ReleaseResources(SDL_GPUDevice *device) = 0;
    virtual void Shutdown(SDL_GPUDevice *device) = 0;
};

using UpscalerFactoryFn = std::unique_ptr<IUpscaler> (*)();

// Factory registration & lookup seam (pure C++14, zero SDL3 link dependency).
bool RegisterUpscalerFactory(UpscalerBackendKind kind, UpscalerFactoryFn factoryFn);
void UnregisterUpscalerFactory(UpscalerBackendKind kind);
bool HasUpscalerFactory(UpscalerBackendKind kind);
std::unique_ptr<IUpscaler> CreateUpscaler(UpscalerBackendKind kind);
bool ProbeUpscalerAvailability(UpscalerBackendKind kind, const char **outReason = nullptr);

// Explicit builtin registration hooks (prevent static-archive dead-stripping on macOS ld64).
void UpscalerFSR_RegisterFactory();
void UpscalerDLSS_RegisterFactory();

// Selection & fallback policy (pure C++14, zero SDL3 link dependency).
const char *UpscalerBackendKind_Name(UpscalerBackendKind kind);
UpscalerBackendKind Upscaler_ConfigModeToBackend(int requestedUpscalerMode);
UpscalerResolutionResult ResolveEffectiveUpscaler(
    int rendererTier, int requestedUpscalerMode, bool isGpuBackend);

// Pure C++14 FSR 1.0 EASU/RCAS, RSK-12 sprite contract, and VRAM budget helpers.
Fsr1EasuConstants Fsr1_ComputeEasuConstants(
    uint32_t inputWidth, uint32_t inputHeight, uint32_t outputWidth, uint32_t outputHeight);
Fsr1RcasConstants Fsr1_ComputeRcasConstants(
    float requestedSharpness, bool enablePreEasuAA = true);
// Pure C++14 reference evaluator mirroring fsr1_rcas.metal's 5-tap cross filter,
// Karis perceptual transform, noise guard, and AMD min(mn4,e)/max(mx4,e) bounds.
void Fsr1_EvaluateRcasSample(
    const float e[3],
    const float b[3],
    const float d[3],
    const float f[3],
    const float h[3],
    float requestedSharpness,
    bool isHdrLinear,
    bool enableNoiseGuard,
    float outRgb[3]);
TierBSpriteCompositeContract Upscaler_VerifyPostUpscaleSpriteContract(
    const UpscalerDispatchDesc &desc);
uint64_t UpscalerFSR_ComputeVramBytes(
    uint32_t inputWidth,
    uint32_t inputHeight,
    uint32_t outputWidth,
    uint32_t outputHeight,
    uint32_t bytesPerPixel,
    bool allocateOutputTexture,
    bool active);
TierBVramBreakdown Upscaler_ComputeTierBVramBreakdown(
    uint64_t hdArt3ArrayBytes,
    uint64_t chunkCacheBytes,
    uint64_t gbufferBytes,
    uint64_t shadowAndFroxelBytes,
    uint64_t particleAndBloomBytes,
    uint64_t upscalerAndSwapchainBytes);
