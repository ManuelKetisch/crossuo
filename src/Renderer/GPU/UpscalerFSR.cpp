// SPDX-License-Identifier: AGPL-3.0-or-later

#include "IUpscaler.h"

#include <cstring>

#ifndef XUO_HEADLESS_UNIT_TEST
#include <common/logging/logging.h>
#if defined(XUO_DIORAMA_HAS_FSR1_METALLIB)
#include "diorama_fsr1_metal.h"
#endif
#endif

namespace {

// Byte-exact match to Fsr1PreAAUniforms in shaders/fsr1_easu.metal.
struct Fsr1PreAAGpuUniforms
{
    float sizeAndInv[4]; // xy = (inputW, inputH), zw = (1/inputW, 1/inputH)
    float params[4];     // x = inputIsHdrLinear, y = edgeThreshold, z = edgeThresholdMin, w = subpixQuality
};

// Byte-exact match to Fsr1EasuUniforms in shaders/fsr1_easu.metal.
struct Fsr1EasuGpuUniforms
{
    float con0[4];
    float con1[4];
    float con2[4];
    float con3[4];
    float inputAndFlags[4]; // xy = (inputW, inputH), z = inputIsHdrLinear, w = 0
};

// Byte-exact match to Fsr1RcasUniforms in shaders/fsr1_rcas.metal.
struct Fsr1RcasGpuUniforms
{
    float sizeAndInv[4]; // xy = (outputW, outputH), zw = (1/outputW, 1/outputH)
    float rcasParams[4]; // x = clampedSharpness [0..0.50], y = inputIsHdrLinear, z = enableNoiseGuard, w = 0
};

#ifndef XUO_HEADLESS_UNIT_TEST
static uint32_t FormatBytesPerPixel(SDL_GPUTextureFormat fmt)
{
    switch (fmt)
    {
        case SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT:
            return 8u;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM:
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM:
        default:
            return 4u;
    }
}

static SDL_GPUTexture *CreateComputeStorageTexture2D(
    SDL_GPUDevice *device, uint32_t width, uint32_t height, SDL_GPUTextureFormat fmt)
{
    if (device == nullptr || width == 0u || height == 0u)
    {
        return nullptr;
    }
    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = fmt;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;

    SDL_GPUTexture *tex = SDL_CreateGPUTexture(device, &info);
    if (tex == nullptr)
    {
        Error(
            Renderer,
            "UpscalerFSR: SDL_CreateGPUTexture(%ux%u fmt=%d) failed: %s",
            width,
            height,
            int(fmt),
            SDL_GetError());
    }
    return tex;
}
#endif

class UpscalerFSR final : public IUpscaler
{
public:
    UpscalerFSR()
        : m_preAaPipeline(nullptr)
        , m_easuPipeline(nullptr)
        , m_rcasPipeline(nullptr)
        , m_linearClampSampler(nullptr)
        , m_preAaTex(nullptr)
        , m_easuTex(nullptr)
        , m_rcasOutTex(nullptr)
        , m_lastOutputTex(nullptr)
#ifndef XUO_HEADLESS_UNIT_TEST
        , m_texFormat(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT)
#endif
        , m_inputWidth(0u)
        , m_inputHeight(0u)
        , m_outputWidth(0u)
        , m_outputHeight(0u)
        , m_hasPreAaTex(false)
        , m_hasEasuTex(false)
        , m_hasRcasOutTex(false)
        , m_allocatedBytes(0ull)
        , m_initialized(false)
    {
    }

    ~UpscalerFSR() override
    {
        m_preAaPipeline = nullptr;
        m_easuPipeline = nullptr;
        m_rcasPipeline = nullptr;
        m_linearClampSampler = nullptr;
        m_preAaTex = nullptr;
        m_easuTex = nullptr;
        m_rcasOutTex = nullptr;
        m_lastOutputTex = nullptr;
        m_allocatedBytes = 0ull;
        m_initialized = false;
    }

    UpscalerBackendKind GetKind() const override { return UpscalerBackendKind::FSR1; }
    const char *GetName() const override { return "FSR 1.0 (Compute)"; }
    bool IsAvailable() const override
    {
#if defined(XUO_DIORAMA_HAS_FSR1_METALLIB) || defined(XUO_HEADLESS_UNIT_TEST)
        return true;
#else
        return false;
#endif
    }

    const char *GetAvailabilityReason() const override
    {
        return "Pure-SDL_GPU Compute FSR 1.0 (Pre-EASU Spatial AA + EASU + Conservative RCAS)";
    }

    bool Init(SDL_GPUDevice *device) override
    {
        if (m_initialized)
        {
            return true;
        }
        if (device == nullptr)
        {
            return false;
        }

#ifndef XUO_HEADLESS_UNIT_TEST
#if defined(XUO_DIORAMA_HAS_FSR1_METALLIB)
        const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(device);
        if ((supported & SDL_GPU_SHADERFORMAT_METALLIB) == 0u)
        {
            Warning(
                Renderer,
                "UpscalerFSR: SDL_GPU device does not advertise METALLIB format (formats=0x%x)",
                supported);
            return false;
        }

        // Kernel 1: Mandatory ADR-006 §3 #1 Perceptual Pre-EASU Spatial AA (fsr1_pre_aa_cs)
        SDL_GPUComputePipelineCreateInfo preAaInfo = {};
        preAaInfo.code = kFsr1EasuMetallib;
        preAaInfo.code_size = kFsr1EasuMetallib_size;
        preAaInfo.entrypoint = "fsr1_pre_aa_cs";
        preAaInfo.format = SDL_GPU_SHADERFORMAT_METALLIB;
        preAaInfo.num_samplers = 1u;
        preAaInfo.num_readonly_storage_textures = 0u;
        preAaInfo.num_readonly_storage_buffers = 0u;
        preAaInfo.num_readwrite_storage_textures = 1u;
        preAaInfo.num_readwrite_storage_buffers = 0u;
        preAaInfo.num_uniform_buffers = 1u;
        preAaInfo.threadcount_x = 8u;
        preAaInfo.threadcount_y = 8u;
        preAaInfo.threadcount_z = 1u;
        m_preAaPipeline = SDL_CreateGPUComputePipeline(device, &preAaInfo);

        // Kernel 2: AMD FidelityFX FSR 1.0 EASU (fsr1_easu_cs)
        SDL_GPUComputePipelineCreateInfo easuInfo = preAaInfo;
        easuInfo.entrypoint = "fsr1_easu_cs";
        m_easuPipeline = SDL_CreateGPUComputePipeline(device, &easuInfo);

        // Kernel 3: AMD FidelityFX FSR 1.0 Conservative RCAS (fsr1_rcas_cs)
        SDL_GPUComputePipelineCreateInfo rcasInfo = preAaInfo;
        rcasInfo.code = kFsr1RcasMetallib;
        rcasInfo.code_size = kFsr1RcasMetallib_size;
        rcasInfo.entrypoint = "fsr1_rcas_cs";
        m_rcasPipeline = SDL_CreateGPUComputePipeline(device, &rcasInfo);

        SDL_GPUSamplerCreateInfo smpInfo = {};
        smpInfo.min_filter = SDL_GPU_FILTER_LINEAR;
        smpInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
        smpInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        smpInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        smpInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        smpInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        m_linearClampSampler = SDL_CreateGPUSampler(device, &smpInfo);

        if (m_preAaPipeline == nullptr || m_easuPipeline == nullptr || m_rcasPipeline == nullptr ||
            m_linearClampSampler == nullptr)
        {
            Error(Renderer, "UpscalerFSR: failed to create FSR 1.0 compute pipelines: %s", SDL_GetError());
            Shutdown(device);
            return false;
        }

        m_initialized = true;
        return true;
#else
        return false;
#endif
#else
        m_initialized = true;
        return true;
#endif
    }

    bool Execute(
        SDL_GPUDevice *device,
        SDL_GPUCommandBuffer *cmdBuf,
        const UpscalerDispatchDesc &desc) override
    {
        if (device == nullptr || cmdBuf == nullptr || desc.inputColor == nullptr ||
            desc.inputWidth == 0u || desc.inputHeight == 0u || desc.outputWidth == 0u ||
            desc.outputHeight == 0u)
        {
            return false;
        }
        if (!m_initialized && !Init(device))
        {
            return false;
        }

#ifndef XUO_HEADLESS_UNIT_TEST
        if (m_preAaPipeline == nullptr || m_easuPipeline == nullptr || m_rcasPipeline == nullptr ||
            m_linearClampSampler == nullptr)
        {
            return false;
        }

        const SDL_GPUTextureFormat desiredFmt = desc.inputIsHdrLinear
                                                    ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
                                                    : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        // At 1:1 native resolution (input == output) with Pre-AA or RCAS active, skip the
        // redundant 12-tap EASU pass to run pure Native AA + Conservative RCAS with lower VRAM.
        const bool isNative1to1 =
            (desc.inputWidth == desc.outputWidth && desc.inputHeight == desc.outputHeight);
        const bool runEasu = !isNative1to1 || (!desc.enablePreEasuAA && !desc.enableRcas);
        const bool preAaWritesCallerOut =
            desc.enablePreEasuAA && !runEasu && !desc.enableRcas && (desc.outputColor != nullptr);
        const bool needPreAaTex = desc.enablePreEasuAA && !preAaWritesCallerOut;
        const bool needEasuTex = runEasu && (desc.enableRcas || desc.outputColor == nullptr);
        const bool needRcasOutTex = desc.enableRcas && (desc.outputColor == nullptr);

        if (!EnsureIntermediateTextures(
                device,
                desc.inputWidth,
                desc.inputHeight,
                desc.outputWidth,
                desc.outputHeight,
                desiredFmt,
                needPreAaTex,
                needEasuTex,
                needRcasOutTex))
        {
            return false;
        }

        SDL_GPUTexture *easuInputTex = desc.inputColor;
        m_lastOutputTex = nullptr;

        // -------------------------------------------------------------------
        // Pass 1: Mandatory ADR-006 §3 #1 Pre-EASU Perceptual Spatial AA
        // -------------------------------------------------------------------
        if (desc.enablePreEasuAA)
        {
            SDL_GPUTexture *preAaDstTex = preAaWritesCallerOut ? desc.outputColor : m_preAaTex;
            if (preAaDstTex == nullptr)
            {
                return false;
            }
            SDL_GPUStorageTextureReadWriteBinding rwTex = {};
            rwTex.texture = preAaDstTex;
            rwTex.mip_level = 0u;
            rwTex.layer = 0u;
            rwTex.cycle = (preAaDstTex == m_preAaTex);

            SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, &rwTex, 1u, nullptr, 0u);
            if (pass == nullptr)
            {
                return false;
            }
            SDL_BindGPUComputePipeline(pass, m_preAaPipeline);

            SDL_GPUTextureSamplerBinding smpBind = {};
            smpBind.texture = desc.inputColor;
            smpBind.sampler = m_linearClampSampler;
            SDL_BindGPUComputeSamplers(pass, 0u, &smpBind, 1u);

            Fsr1PreAAGpuUniforms preU = {};
            preU.sizeAndInv[0] = float(desc.inputWidth);
            preU.sizeAndInv[1] = float(desc.inputHeight);
            preU.sizeAndInv[2] = 1.0f / float(desc.inputWidth);
            preU.sizeAndInv[3] = 1.0f / float(desc.inputHeight);
            preU.params[0] = desc.inputIsHdrLinear ? 1.0f : 0.0f;
            preU.params[1] = 0.125f; // FXAA 3.11 high-quality edge threshold
            preU.params[2] = 0.0312f;
            preU.params[3] = 0.60f; // Conservative subpixel smoothing for crisp diorama edges
            SDL_PushGPUComputeUniformData(cmdBuf, 0u, &preU, uint32_t(sizeof(preU)));

            SDL_DispatchGPUCompute(
                pass, (desc.inputWidth + 7u) / 8u, (desc.inputHeight + 7u) / 8u, 1u);
            SDL_EndGPUComputePass(pass);

            easuInputTex = preAaDstTex;
            m_lastOutputTex = preAaDstTex;
        }

        // -------------------------------------------------------------------
        // Pass 2: AMD FidelityFX FSR 1.0 EASU (12-Tap Directional Upsample)
        // -------------------------------------------------------------------
        SDL_GPUTexture *easuDstTex = easuInputTex;
        if (runEasu)
        {
            easuDstTex =
                (!desc.enableRcas && desc.outputColor != nullptr) ? desc.outputColor : m_easuTex;
            if (easuDstTex == nullptr)
            {
                return false;
            }
            SDL_GPUStorageTextureReadWriteBinding rwTex = {};
            rwTex.texture = easuDstTex;
            rwTex.mip_level = 0u;
            rwTex.layer = 0u;
            rwTex.cycle = (easuDstTex == m_easuTex);

            SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, &rwTex, 1u, nullptr, 0u);
            if (pass == nullptr)
            {
                return false;
            }
            SDL_BindGPUComputePipeline(pass, m_easuPipeline);

            SDL_GPUTextureSamplerBinding smpBind = {};
            smpBind.texture = easuInputTex;
            smpBind.sampler = m_linearClampSampler;
            SDL_BindGPUComputeSamplers(pass, 0u, &smpBind, 1u);

            const Fsr1EasuConstants easuC = Fsr1_ComputeEasuConstants(
                desc.inputWidth, desc.inputHeight, desc.outputWidth, desc.outputHeight);
            Fsr1EasuGpuUniforms easuU = {};
            std::memcpy(easuU.con0, easuC.con0, sizeof(easuU.con0));
            std::memcpy(easuU.con1, easuC.con1, sizeof(easuU.con1));
            std::memcpy(easuU.con2, easuC.con2, sizeof(easuU.con2));
            std::memcpy(easuU.con3, easuC.con3, sizeof(easuU.con3));
            easuU.inputAndFlags[0] = float(desc.inputWidth);
            easuU.inputAndFlags[1] = float(desc.inputHeight);
            easuU.inputAndFlags[2] = desc.inputIsHdrLinear ? 1.0f : 0.0f;
            easuU.inputAndFlags[3] = 0.0f;
            SDL_PushGPUComputeUniformData(cmdBuf, 0u, &easuU, uint32_t(sizeof(easuU)));

            SDL_DispatchGPUCompute(
                pass, (desc.outputWidth + 7u) / 8u, (desc.outputHeight + 7u) / 8u, 1u);
            SDL_EndGPUComputePass(pass);

            m_lastOutputTex = easuDstTex;
        }

        // -------------------------------------------------------------------
        // Pass 3: AMD FidelityFX FSR 1.0 Conservative RCAS Sharpening
        // -------------------------------------------------------------------
        if (desc.enableRcas)
        {
            SDL_GPUTexture *rcasDstTex =
                (desc.outputColor != nullptr) ? desc.outputColor : m_rcasOutTex;
            if (rcasDstTex == nullptr)
            {
                return false;
            }

            SDL_GPUStorageTextureReadWriteBinding rwTex = {};
            rwTex.texture = rcasDstTex;
            rwTex.mip_level = 0u;
            rwTex.layer = 0u;
            rwTex.cycle = (rcasDstTex == m_rcasOutTex);

            SDL_GPUComputePass *pass = SDL_BeginGPUComputePass(cmdBuf, &rwTex, 1u, nullptr, 0u);
            if (pass == nullptr)
            {
                return false;
            }
            SDL_BindGPUComputePipeline(pass, m_rcasPipeline);

            SDL_GPUTextureSamplerBinding smpBind = {};
            smpBind.texture = easuDstTex;
            smpBind.sampler = m_linearClampSampler;
            SDL_BindGPUComputeSamplers(pass, 0u, &smpBind, 1u);

            const Fsr1RcasConstants rcasC =
                Fsr1_ComputeRcasConstants(desc.sharpness, desc.enablePreEasuAA);
            Fsr1RcasGpuUniforms rcasU = {};
            rcasU.sizeAndInv[0] = float(desc.outputWidth);
            rcasU.sizeAndInv[1] = float(desc.outputHeight);
            rcasU.sizeAndInv[2] = 1.0f / float(desc.outputWidth);
            rcasU.sizeAndInv[3] = 1.0f / float(desc.outputHeight);
            rcasU.rcasParams[0] = rcasC.clampedSharpness;
            rcasU.rcasParams[1] = desc.inputIsHdrLinear ? 1.0f : 0.0f;
            rcasU.rcasParams[2] = 1.0f; // Enable FSR noise guard
            rcasU.rcasParams[3] = 0.0f;
            SDL_PushGPUComputeUniformData(cmdBuf, 0u, &rcasU, uint32_t(sizeof(rcasU)));

            SDL_DispatchGPUCompute(
                pass, (desc.outputWidth + 7u) / 8u, (desc.outputHeight + 7u) / 8u, 1u);
            SDL_EndGPUComputePass(pass);

            m_lastOutputTex = rcasDstTex;
        }
#endif
        return true;
    }

    SDL_GPUTexture *GetOutputTexture() const override { return m_lastOutputTex; }
    uint64_t GetAllocatedBytes() const override { return m_allocatedBytes; }

    void ReleaseResources(SDL_GPUDevice *device) override
    {
#ifndef XUO_HEADLESS_UNIT_TEST
        if (device != nullptr)
        {
            if (m_preAaTex != nullptr)
            {
                SDL_ReleaseGPUTexture(device, m_preAaTex);
            }
            if (m_easuTex != nullptr)
            {
                SDL_ReleaseGPUTexture(device, m_easuTex);
            }
            if (m_rcasOutTex != nullptr)
            {
                SDL_ReleaseGPUTexture(device, m_rcasOutTex);
            }
        }
#else
        (void)device;
#endif
        m_preAaTex = nullptr;
        m_easuTex = nullptr;
        m_rcasOutTex = nullptr;
        m_lastOutputTex = nullptr;
        m_inputWidth = 0u;
        m_inputHeight = 0u;
        m_outputWidth = 0u;
        m_outputHeight = 0u;
        m_hasPreAaTex = false;
        m_hasEasuTex = false;
        m_hasRcasOutTex = false;
        m_allocatedBytes = 0ull;
    }

    void Shutdown(SDL_GPUDevice *device) override
    {
        ReleaseResources(device);
#ifndef XUO_HEADLESS_UNIT_TEST
        if (device != nullptr)
        {
            if (m_preAaPipeline != nullptr)
            {
                SDL_ReleaseGPUComputePipeline(device, m_preAaPipeline);
            }
            if (m_easuPipeline != nullptr)
            {
                SDL_ReleaseGPUComputePipeline(device, m_easuPipeline);
            }
            if (m_rcasPipeline != nullptr)
            {
                SDL_ReleaseGPUComputePipeline(device, m_rcasPipeline);
            }
            if (m_linearClampSampler != nullptr)
            {
                SDL_ReleaseGPUSampler(device, m_linearClampSampler);
            }
        }
#endif
        m_preAaPipeline = nullptr;
        m_easuPipeline = nullptr;
        m_rcasPipeline = nullptr;
        m_linearClampSampler = nullptr;
        m_initialized = false;
    }

private:
#ifndef XUO_HEADLESS_UNIT_TEST
    bool EnsureIntermediateTextures(
        SDL_GPUDevice *device,
        uint32_t inW,
        uint32_t inH,
        uint32_t outW,
        uint32_t outH,
        SDL_GPUTextureFormat fmt,
        bool needPreAa,
        bool needEasu,
        bool needRcasOut)
    {
        const bool sameLayout =
            (m_inputWidth == inW && m_inputHeight == inH && m_outputWidth == outW &&
             m_outputHeight == outH && m_texFormat == fmt && m_hasPreAaTex == needPreAa &&
             m_hasEasuTex == needEasu && m_hasRcasOutTex == needRcasOut &&
             (!needPreAa || m_preAaTex != nullptr) && (!needEasu || m_easuTex != nullptr) &&
             (!needRcasOut || m_rcasOutTex != nullptr));
        if (sameLayout)
        {
            return true;
        }

        ReleaseResources(device);

        if (needPreAa)
        {
            m_preAaTex = CreateComputeStorageTexture2D(device, inW, inH, fmt);
            if (m_preAaTex == nullptr)
            {
                ReleaseResources(device);
                return false;
            }
        }

        if (needEasu)
        {
            m_easuTex = CreateComputeStorageTexture2D(device, outW, outH, fmt);
            if (m_easuTex == nullptr)
            {
                ReleaseResources(device);
                return false;
            }
        }

        if (needRcasOut)
        {
            m_rcasOutTex = CreateComputeStorageTexture2D(device, outW, outH, fmt);
            if (m_rcasOutTex == nullptr)
            {
                ReleaseResources(device);
                return false;
            }
        }

        m_texFormat = fmt;
        m_inputWidth = inW;
        m_inputHeight = inH;
        m_outputWidth = outW;
        m_outputHeight = outH;
        m_hasPreAaTex = needPreAa;
        m_hasEasuTex = needEasu;
        m_hasRcasOutTex = needRcasOut;

        const uint64_t bpp = uint64_t(FormatBytesPerPixel(fmt));
        const uint64_t preBytes = needPreAa ? (uint64_t(inW) * uint64_t(inH) * bpp) : 0ull;
        const uint64_t easuBytes = needEasu ? (uint64_t(outW) * uint64_t(outH) * bpp) : 0ull;
        const uint64_t rcasBytes = needRcasOut ? (uint64_t(outW) * uint64_t(outH) * bpp) : 0ull;
        m_allocatedBytes = preBytes + easuBytes + rcasBytes;
        return true;
    }

    SDL_GPUComputePipeline *m_preAaPipeline;
    SDL_GPUComputePipeline *m_easuPipeline;
    SDL_GPUComputePipeline *m_rcasPipeline;
    SDL_GPUSampler *m_linearClampSampler;
#else
    void *m_preAaPipeline;
    void *m_easuPipeline;
    void *m_rcasPipeline;
    void *m_linearClampSampler;
#endif

    SDL_GPUTexture *m_preAaTex;
    SDL_GPUTexture *m_easuTex;
    SDL_GPUTexture *m_rcasOutTex;
    SDL_GPUTexture *m_lastOutputTex;
#ifndef XUO_HEADLESS_UNIT_TEST
    SDL_GPUTextureFormat m_texFormat;
#endif
    uint32_t m_inputWidth;
    uint32_t m_inputHeight;
    uint32_t m_outputWidth;
    uint32_t m_outputHeight;
    bool m_hasPreAaTex;
    bool m_hasEasuTex;
    bool m_hasRcasOutTex;
    uint64_t m_allocatedBytes;
    bool m_initialized;
};

std::unique_ptr<IUpscaler> CreateUpscalerFSR()
{
    return std::unique_ptr<IUpscaler>(new UpscalerFSR());
}

struct UpscalerFSRAutoRegistrar
{
    UpscalerFSRAutoRegistrar() { RegisterUpscalerFactory(UpscalerBackendKind::FSR1, &CreateUpscalerFSR); }
};

static UpscalerFSRAutoRegistrar s_FsrAutoRegistrar;

} // namespace

void UpscalerFSR_RegisterFactory()
{
    RegisterUpscalerFactory(UpscalerBackendKind::FSR1, &CreateUpscalerFSR);
}
